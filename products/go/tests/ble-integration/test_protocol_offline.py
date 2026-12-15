"""Offline wire-format checks: no device fixtures, scanning, or BLE connection."""

import asyncio
import struct

import cbor2
import pytest

import ago_protocol as proto
import test_measures as measures_tests
import test_refresh as refresh_tests
from conftest import NotificationCollector
from test_history import TestHistoryList as _HistoryListTests, _collect_download, _list_sessions
from test_measurement_history import _collect_pass, _download, _list_logs
from test_measurement_history import test_list_measurement_logs as _test_list_measurement_logs
from test_refresh import _refresh_once
from test_status_notify import _ensure_tracking_idle
from test_tracking_duration import _assert_unchanged, _next_tracking_status


@pytest.mark.parametrize("tracking,measures_first", [(0, False), (0, True), (1, False), (2, False)])
async def test_measures_fixture_refreshes_only_while_idle(tracking, measures_first):
    reading = cbor2.dumps({"ts": 42, "tvocr": 12345, "noxr": 23456})
    callbacks, stopped, writes = {}, [], []

    class Client:
        async def read_gatt_char(self, uuid):
            assert uuid == proto.CHAR_STATUS_UUID
            return cbor2.dumps({"trk": tracking})

        async def start_notify(self, uuid, callback):
            callbacks[uuid] = callback
            if tracking and uuid == proto.CHAR_MEASURES_UUID:
                callback(None, reading)

        async def stop_notify(self, uuid):
            stopped.append(uuid)
            del callbacks[uuid]

        async def write_gatt_char(self, uuid, data, response):
            assert uuid == proto.CHAR_CONFIG_UUID and response is True
            writes.append(cbor2.loads(data))
            replies = [
                (proto.CHAR_CONFIG_UUID, cbor2.dumps({"type": "cmd_result", "cmd": "refresh", "ok": True})),
                (proto.CHAR_MEASURES_UUID, reading),
            ]
            for target, payload in reversed(replies) if measures_first else replies:
                callbacks[target](None, payload)

    assert await measures_tests.measures_payload.__wrapped__(Client(), 0.01) == reading
    assert writes == ([{"op": "cmd", "cmd": "refresh"}] if tracking == 0 else [])
    assert set(stopped) == ({proto.CHAR_CONFIG_UUID, proto.CHAR_MEASURES_UUID}
                            if tracking == 0 else {proto.CHAR_MEASURES_UUID})
    assert callbacks == {}


@pytest.mark.parametrize("fault", ["missing_result", "missing_reading", "busy", "subscribe_config"])
async def test_measures_fixture_cleans_up_after_refresh_failure(fault):
    callbacks = {}

    class Client:
        async def read_gatt_char(self, uuid):
            assert uuid == proto.CHAR_STATUS_UUID
            return cbor2.dumps({"trk": 0})

        async def start_notify(self, uuid, callback):
            if fault == "subscribe_config" and uuid == proto.CHAR_CONFIG_UUID:
                raise RuntimeError("Config subscription failed")
            callbacks[uuid] = callback

        async def stop_notify(self, uuid):
            del callbacks[uuid]

        async def write_gatt_char(self, uuid, data, response):
            if fault != "missing_result":
                result = {"type": "cmd_result", "cmd": "refresh", "ok": True}
                if fault == "busy":
                    result.update(ok=False, err="busy")
                callbacks[proto.CHAR_CONFIG_UUID](None, cbor2.dumps(result))

    expected = {"busy": AssertionError, "subscribe_config": RuntimeError}.get(fault, asyncio.TimeoutError)
    with pytest.raises(expected):
        await measures_tests.measures_payload.__wrapped__(Client(), 0.01)
    assert callbacks == {}


@pytest.mark.parametrize("measures_first", [False, True])
async def test_refresh_accepts_either_notification_delivery_order(measures_first):
    config, measures = NotificationCollector(), NotificationCollector()
    reading = {"ts": 42, "pm1": 1.0, "pm25": 2.5, "pm10": 10.0}

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            assert uuid == proto.CHAR_CONFIG_UUID and response is True
            assert cbor2.loads(data) == {"op": "cmd", "cmd": "refresh"}
            replies = [
                (config, {"type": "cmd_result", "cmd": "refresh", "ok": True}),
                (measures, reading),
            ]
            for collector, payload in reversed(replies) if measures_first else replies:
                collector.callback(None, cbor2.dumps(payload))

    assert await _refresh_once(Client(), config, measures, 0.01) == reading
    assert config.drain_pending() == []
    assert measures.drain_pending() == []


@pytest.mark.parametrize("fault", ["missing_result", "missing_reading", "busy", "missing_pm"])
async def test_refresh_does_not_accept_incomplete_or_failed_exchange(fault):
    config, measures = NotificationCollector(), NotificationCollector()

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            result = {"type": "cmd_result", "cmd": "refresh", "ok": True}
            if fault == "busy":
                result.update(ok=False, err="busy")
            if fault != "missing_result":
                config.callback(None, cbor2.dumps(result))
            if fault != "missing_reading":
                reading = {"ts": 42}
                if fault != "missing_pm":
                    reading.update(pm1=1.0, pm25=2.5, pm10=10.0)
                measures.callback(None, cbor2.dumps(reading))

    expected = asyncio.TimeoutError if fault in ("missing_result", "missing_reading") else AssertionError
    with pytest.raises(expected):
        await _refresh_once(Client(), config, measures, 0.01)


@pytest.mark.parametrize("case", ["repeated", "busy"])
@pytest.mark.parametrize("response_timeout", [30, 500])
@pytest.mark.parametrize("extra_reading", [False, True])
async def test_refresh_silence_checks_have_short_windows(case, response_timeout, extra_reading):
    reading = cbor2.dumps({"ts": 42, "pm1": 1.0, "pm25": 2.5, "pm10": 10.0})
    response_waits, silence_waits = [], []

    class Collector(NotificationCollector):
        async def wait_for(self, timeout):
            pending = self.drain_pending()
            if pending:
                assert len(pending) == 1
                response_waits.append(timeout)
                return pending[0]
            # Simulate an observation window without making the offline suite sleep.
            silence_waits.append(timeout)
            if extra_reading:
                return reading
            raise asyncio.TimeoutError

    config, measures, history = Collector(), Collector(), Collector()

    class Client:
        async def read_gatt_char(self, uuid):
            if uuid == proto.CHAR_CONFIG_UUID:
                return cbor2.dumps({"log_m": True, "idle_int": 300})
            assert uuid == proto.CHAR_STATUS_UUID
            return cbor2.dumps({"trk": 0})

        async def write_gatt_char(self, uuid, data, response):
            command = cbor2.loads(data)
            if uuid == proto.CHAR_HISTORY_UUID:
                assert command == {"op": "list", "kind": "measurements", "after": 0}
                history.callback(None, b"\x00" + cbor2.dumps({
                    "type": "list", "kind": "measurements", "ver": 2, "next": 0, "logs": [],
                }))
            else:
                assert uuid == proto.CHAR_CONFIG_UUID
                assert command == {"op": "cmd", "cmd": "refresh"}
                config.callback(None, cbor2.dumps({"type": "cmd_result", "cmd": "refresh", "ok": True}))
                measures.callback(None, reading)

    async def settings(key, value):
        assert (key, value) == ("log_m", True)

    async def command(name, error=None):
        assert name == "refresh"
        if error is not None:
            assert error == "busy"
            # First request finishes after the second request has been rejected.
            measures.callback(None, reading)

    async def run_case():
        deadline = asyncio.get_running_loop().time() + 280
        if case == "repeated":
            await refresh_tests.test_repeated_refreshes_are_live_only(
                deadline, settings, Client(), config, measures, history, response_timeout,
            )
        else:
            await refresh_tests.test_pending_refresh_returns_busy(
                deadline, command, config, measures, response_timeout,
            )

    if extra_reading:
        with pytest.raises(pytest.fail.Exception, match="DID NOT RAISE"):
            await run_case()
    else:
        await run_case()
        assert response_waits and all(wait == response_timeout for wait in response_waits)
        assert silence_waits and all(0 < wait <= 5 for wait in silence_waits)


@pytest.mark.parametrize("name", ["", " walk=🌳 ", "🌳" * 8])
def test_history_set_name_encoding(name):
    assert cbor2.loads(proto.encode_history_set_name(10042, name)) == {
        "op": "set_name", "session": 10042, "name": name,
    }


@pytest.mark.parametrize("fault", [None, "oversized_page", "repeated_page", "duplicate_id",
                                  "entry_version", "missing_ver", "wrong_ver"])
async def test_history_list_collects_three_routes_per_page(fault):
    collector = NotificationCollector()
    routes = [{"id": i, "pts": 0, "ts": 0, "name": "🌳" * 8} for i in range(10001, 10005)]
    routes[-1].pop("name")
    if fault == "duplicate_id":
        routes[-1]["id"] = routes[0]["id"]
    elif fault == "entry_version":
        routes[-1]["ver"] = 2

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            assert uuid == proto.CHAR_HISTORY_UUID and response
            assert cbor2.loads(data) == {"op": "list"}
            for page, entries in enumerate((routes[:3], routes[3:]), start=1):
                payload = {
                    "type": "sessions", "ver": 2, "pg": 1 if fault == "repeated_page" else page,
                    "tpg": 2, "cnt": 4, "sessions": routes if fault == "oversized_page" else entries,
                }
                if fault == "missing_ver":
                    del payload["ver"]
                elif fault == "wrong_ver":
                    payload["ver"] = 1
                collector.callback(None, bytes([proto.HISTORY_TAG_CBOR]) + cbor2.dumps(payload))

    if fault is None:
        assert await _list_sessions(Client(), collector, 1) == routes
    else:
        with pytest.raises(AssertionError):
            await _list_sessions(Client(), collector, 1)


async def test_history_list_test_consumes_all_pages_before_next_test():
    collector = NotificationCollector()
    routes = [{"id": i + 1, "pts": 0, "ts": 0} for i in range(74)]
    senders = []

    async def send_pages():
        for offset in range(0, len(routes), 3):
            reply = {"type": "sessions", "ver": 2, "sessions": routes[offset:offset + 3],
                     "pg": offset // 3 + 1, "tpg": 25, "cnt": 74}
            collector.callback(None, b"\x00" + cbor2.dumps(reply))
            await asyncio.sleep(0)

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            assert cbor2.loads(data) == {"op": "list"}
            senders.append(asyncio.create_task(send_pages()))

    try:
        tests = _HistoryListTests()
        await tests.test_list_sessions(Client(), collector, 1)
        assert collector.count == 25
        assert collector.drain_pending() == []
        await tests.test_session_entry_format(Client(), collector, 1)
        assert collector.count == 50
        assert collector.drain_pending() == []
    finally:
        await asyncio.gather(*senders)


@pytest.mark.parametrize("config_first", [False, True])
async def test_cleanup_consumes_delayed_stop_replies(config_first):
    config, status = NotificationCollector(), NotificationCollector()
    wrote_stop = asyncio.Event()

    class Client:
        async def read_gatt_char(self, uuid):
            assert uuid == proto.CHAR_STATUS_UUID
            return cbor2.dumps({"tracking": not wrote_stop.is_set()})

        async def write_gatt_char(self, uuid, data, response):
            assert uuid == proto.CHAR_CONFIG_UUID and response
            assert cbor2.loads(data) == {"op": "cmd", "cmd": "stop_tracking"}
            wrote_stop.set()

    cleanup = asyncio.create_task(_ensure_tracking_idle(Client(), config, status, 1))
    await asyncio.wait_for(wrote_stop.wait(), 1)
    # Status is already readable as idle while both notifications are in flight.
    assert not cleanup.done()
    replies = [
        (config, {"type": "cmd_result", "cmd": "stop_tracking", "ok": True}),
        (status, {"tracking": False, "session": 0, "trk": 0, "stop": 1, "rem_min": None}),
    ]
    for collector, payload in replies if config_first else reversed(replies):
        collector.callback(None, cbor2.dumps(payload))
    await cleanup
    assert config.drain_pending() == []
    assert status.drain_pending() == []


@pytest.mark.parametrize("extra", [None, "charging", "config_delta", "duplicate_result", "tracking"])
async def test_unchanged_check_ignores_consumed_notifications_but_rejects_extras(extra):
    status = {"tracking": True, "session": 42, "trk": 1, "stop": 0, "rem_min": None}
    config = {"gps_mode": "off"}
    result = {"type": "cmd_result", "cmd": "tracking_duration", "ok": True}
    statuses, results = NotificationCollector(), NotificationCollector()

    class Client:
        async def read_gatt_char(self, uuid):
            assert uuid in (proto.CHAR_STATUS_UUID, proto.CHAR_CONFIG_UUID)
            return cbor2.dumps(status if uuid == proto.CHAR_STATUS_UUID else config)

    # Normal command/transition replies have already been validated by the test.
    statuses.callback(None, cbor2.dumps(status))
    results.callback(None, cbor2.dumps(result))
    assert await _next_tracking_status(statuses, 0.01) == status
    assert proto.decode_cbor(await results.wait_for(0.01)) == result
    if extra == "charging":
        statuses.callback(None, cbor2.dumps({"charging": "fast", "bat_pct": 75, "bat_v": 4.0}))
    elif extra == "config_delta":
        results.callback(None, cbor2.dumps({"type": "config", **config}))
    elif extra == "duplicate_result":
        results.callback(None, cbor2.dumps(result))
    elif extra == "tracking":
        statuses.callback(None, cbor2.dumps(status))

    if extra in (None, "charging"):
        await _assert_unchanged(Client(), statuses, results, status, config)
    else:
        with pytest.raises(AssertionError):
            await _assert_unchanged(Client(), statuses, results, status, config)


@pytest.mark.parametrize("arguments", [{}, {"duration_min": 0}, {"duration_min": 1},
                                      {"duration_min": 1440}, {"duration_min": None}])
def test_command_duration_encoding(arguments):
    # Explicit zero/null must not be silently omitted by the helper.
    assert cbor2.loads(proto.encode_command("start_tracking", **arguments)) == {
        "op": "cmd", "cmd": "start_tracking", **arguments,
    }


@pytest.mark.parametrize("stop", [0, 1, 2])
async def test_tracking_collector_skips_charging_delta(stop):
    collector = NotificationCollector()
    status = {"tracking": False, "session": 0, "trk": 0, "stop": stop, "rem_min": None}
    collector.callback(None, cbor2.dumps({"charging": "fast", "bat_pct": 75, "bat_v": 4.0}))
    collector.callback(None, cbor2.dumps(status))
    assert await _next_tracking_status(collector, 0.01) == status
    with pytest.raises(asyncio.TimeoutError):
        await _next_tracking_status(collector, 0.01)


@pytest.mark.parametrize("stop", [True, False, "user", 1.0, -1, 3])
async def test_tracking_collector_rejects_invalid_stop(stop):
    collector = NotificationCollector()
    collector.callback(None, cbor2.dumps({"tracking": False, "session": 0, "trk": 0, "stop": stop, "rem_min": None}))
    with pytest.raises(AssertionError):
        await _next_tracking_status(collector, 0.01)


async def test_tracking_collector_rejects_old_status_shape():
    collector = NotificationCollector()
    collector.callback(None, cbor2.dumps({"tracking": False, "session": 0, "trk": 0, "stop": 0}))
    with pytest.raises(AssertionError):
        await _next_tracking_status(collector, 0.01)


@pytest.mark.parametrize("gas", [
    {}, {"tvoc": 120, "nox": 5}, {"tvocr": 0}, {"noxr": 65535},
    {"tvocr": 25000, "noxr": 18000},
    {"tvoc": 120, "nox": 5, "tvocr": 25000, "noxr": 18000},
])
def test_live_gas_fields_are_independent_and_allow_zero(gas):
    payload = cbor2.dumps({"ts": 42, **gas})
    measures_tests.TestMeasuresRead().test_read_known_keys_only(payload)
    measures_tests.TestMeasuresRead().test_read_raw_gas_fields(payload)
    measures_tests.TestMeasures().test_known_keys_only(payload)
    measures_tests.TestMeasures().test_field_types(payload)
    measures_tests.TestMeasures().test_raw_gas_fields(payload)


@pytest.mark.parametrize("key", ["tvocr", "noxr"])
@pytest.mark.parametrize("value", [-1, 65536, True, 1.0, None])
def test_live_raw_gas_checks_reject_invalid_values(key, value):
    payload = cbor2.dumps({"ts": 42, key: value})
    with pytest.raises(AssertionError):
        measures_tests.TestMeasuresRead().test_read_raw_gas_fields(payload)
    with pytest.raises(AssertionError):
        measures_tests.TestMeasures().test_raw_gas_fields(payload)


def measurement_bytes(timestamp=0, tvoc_raw=25000, nox_raw=0):
    # Construct individual fields independently of the decoder's struct layout.
    return (
        timestamp.to_bytes(8, "little", signed=True)
        + b"".join(struct.pack("<f", value) for value in (-1001.0, 45.5, 1.0, 2.5, 10.0))
        + b"".join(value.to_bytes(2, "little", signed=True) for value in (450, -1, 123))
        + struct.pack("<f", 1013.25) + bytes([255])
        + tvoc_raw.to_bytes(2, "little") + nox_raw.to_bytes(2, "little")
    )


@pytest.mark.parametrize("timestamp", [0, 2**40, -1])
def test_measurement_wire_offsets_and_signed_utc(timestamp):
    raw = bytes([1]) + (258).to_bytes(2, "little") + measurement_bytes(timestamp)
    tag, (index, points) = proto.parse_history_notification(raw, kind="measurements")
    assert tag == proto.HISTORY_TAG_BINARY
    assert index == 258
    assert points == [{
        "timestamp": timestamp, "temperature": -1001.0, "humidity": 45.5,
        "pm_01": 1.0, "pm_25": 2.5, "pm_10": 10.0, "co2": 450,
        "tvoc_index": -1, "nox_index": 123, "pressure": 1013.25,
        "battery_percentage": 255, "tvoc_raw": 25000, "nox_raw": 0,
    }]


def test_multiple_measurements_and_routes():
    raw = b"\x01\x07\x00" + measurement_bytes(1) + measurement_bytes(2)
    _, (index, points) = proto.parse_history_notification(raw, kind="measurements")
    assert index == 7
    assert [point["timestamp"] for point in points] == [1, 2]
    route = struct.pack("<IddfB5f3hfB2H", 123, 1.5, -2.5, 100, 3,
                        25, 40, 1, 2, 3, 400, 5, 6, 1000, 80, 0, 65535)
    _, (index, points) = proto.parse_history_notification(b"\x01\x00\x00" + route)
    assert index == 0
    assert set(points[0]) == set(proto.ROUTE_POINT_FIELDS)
    assert points[0]["latitude"] == 1.5
    assert points[0]["battery_percentage"] == 80
    assert points[0]["tvoc_raw"] == 0
    assert points[0]["nox_raw"] == 65535
    with pytest.raises(ValueError):
        proto.parse_history_notification(raw)  # No implicit measurement detection.


@pytest.mark.parametrize("kind", [None, "measurements"])
def test_four_record_batches_keep_raw_values_with_their_records(kind):
    signals = [(0, 65535), (25000, 0), (1, 256), (65535, 18000)]
    records = []
    for timestamp, (tvoc_raw, nox_raw) in enumerate(signals):
        record = measurement_bytes(timestamp, tvoc_raw, nox_raw)
        if kind is None:
            record = struct.pack("<IddfB", timestamp, 1.5, -2.5, 100, 3) + record[8:]
        records.append(record)
    notification = b"\x01\x04\x00" + b"".join(records)
    assert len(notification) == (175 if kind == "measurements" else 243)
    _, (index, points) = proto.parse_history_notification(notification, kind=kind)
    assert index == 4
    assert [point["timestamp"] for point in points] == list(range(4))
    assert [(point["tvoc_raw"], point["nox_raw"]) for point in points] == signals


@pytest.mark.parametrize("data", [b"", b"\x02", b"\x01", b"\x01\x00", b"\x01\x00\x00",
                                      b"\x01\x00\x00" + measurement_bytes()[:-1]])
def test_malformed_history_is_rejected(data):
    with pytest.raises(ValueError):
        proto.parse_history_notification(data, kind="measurements")


@pytest.mark.parametrize("kind", [None, "measurements"])
@pytest.mark.parametrize("ver", [1, 3])
def test_unsupported_history_version(kind, ver):
    with pytest.raises(ValueError, match="Unsupported"):
        proto.parse_history_notification(b"\x01\x00\x00" + measurement_bytes(),
                                         kind=kind, ver=ver)


def test_measurement_commands_keep_route_defaults():
    assert cbor2.loads(proto.encode_measurement_list(42)) == {
        "op": "list", "kind": "measurements", "after": 42,
    }
    assert cbor2.loads(proto.encode_measurement_start(42)) == {
        "op": "start", "kind": "measurements", "session": 42,
    }
    assert cbor2.loads(proto.encode_measurement_delete(42)) == {
        "op": "delete", "kind": "measurements", "session": 42,
    }
    assert cbor2.loads(proto.encode_history_list()) == {"op": "list"}
    assert cbor2.loads(proto.encode_history_start(42)) == {"op": "start", "session": 42}
    assert cbor2.loads(proto.encode_history_fill([0, 2])) == {"op": "fill", "pts": [0, 2]}
    assert cbor2.loads(proto.encode_config_set(log_m=True)) == {"op": "set", "log_m": True}
    assert "log_m" in proto.CONFIG_READ_KEYS
    assert proto.CONFIG_FIELD_TYPES["log_m"] == (bool,)


async def test_collector_keeps_gaps_and_does_not_accept_timeout_as_done():
    collector = NotificationCollector()
    collector.callback(None, b"\x01\x01\x00" + measurement_bytes())
    collector.callback(None, b"\x00" + cbor2.dumps({"type": "done", "sent": 3}))
    records = await _collect_pass(collector, 0.01, 3, {0, 1, 2})
    assert set(records) == {1}  # Device sent count is not receipt coverage.
    with pytest.raises(asyncio.TimeoutError):
        await _collect_pass(collector, 0.01, 3, {0})


@pytest.mark.parametrize("first,total", [(3, 3), (0, 0)])
async def test_collector_rejects_records_outside_snapshot(first, total):
    collector = NotificationCollector()
    collector.callback(None, b"\x01" + first.to_bytes(2, "little") + measurement_bytes())
    with pytest.raises(AssertionError):
        await _collect_pass(collector, 0.01, total, set(range(total)))


async def test_download_uses_started_count_and_checks_format():
    collector = NotificationCollector()

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            assert uuid == proto.CHAR_HISTORY_UUID and response is True
            assert cbor2.loads(data) == {"op": "start", "kind": "measurements", "session": 42}

    started = {"type": "started", "session": 42, "kind": "measurements",
               "total": 1, "ver": 2, "pt_size": 43}
    collector.callback(None, b"\x00" + cbor2.dumps(started))
    collector.callback(None, b"\x01\x00\x00" + measurement_bytes())
    collector.callback(None, b"\x00" + cbor2.dumps({"type": "done", "sent": 1}))
    total, records = await _download(Client(), collector, 0.01, 42)
    assert total == 1 and set(records) == {0}
    started["ver"] = 3
    collector.callback(None, b"\x00" + cbor2.dumps(started))
    with pytest.raises(AssertionError):
        await _download(Client(), collector, 0.01, 42)


@pytest.mark.parametrize("fault", [None, "entry_version", "missing_ver", "wrong_ver"])
async def test_measurement_list_checks_top_level_version_including_empty_page(fault):
    collector = NotificationCollector()
    entry = {"session": 42, "count": 4, "first_ts": 0, "last_ts": 123}

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            after = cbor2.loads(data)["after"]
            reply = {"type": "list", "kind": "measurements", "ver": 2,
                     "next": 42 if after == 0 else 0, "logs": [dict(entry)] if after == 0 else []}
            if fault == "entry_version" and reply["logs"]:
                reply["logs"][0]["version"] = 2
            elif fault == "missing_ver" and after:
                del reply["ver"]
            elif fault == "wrong_ver" and after:
                reply["ver"] = 1
            collector.callback(None, b"\x00" + cbor2.dumps(reply))

    if fault is None:
        assert await _list_logs(Client(), collector, 0.01) == [entry]
        await _test_list_measurement_logs(Client(), collector, 0.01)
    else:
        with pytest.raises(AssertionError):
            await _list_logs(Client(), collector, 0.01)


@pytest.mark.parametrize("fault", [None, "missing_ver", "wrong_ver", "wrong_size"])
async def test_route_download_checks_started_format(fault):
    collector = NotificationCollector()
    started = {"type": "started", "session": 42, "total": 0, "ver": 2, "pt_size": 60}
    if fault == "missing_ver":
        del started["ver"]
    elif fault == "wrong_ver":
        started["ver"] = 1
    elif fault == "wrong_size":
        started["pt_size"] = 56
    collector.callback(None, b"\x00" + cbor2.dumps(started))
    done = {"type": "done", "sent": 0}
    collector.callback(None, b"\x00" + cbor2.dumps(done))
    if fault is None:
        assert await _collect_download(collector, 0.01) == (started, [], done)
    else:
        with pytest.raises(AssertionError):
            await _collect_download(collector, 0.01)
