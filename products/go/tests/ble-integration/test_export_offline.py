"""CSV exporter checks using simulated BLE notifications; no device required."""

import csv
import importlib.util
from pathlib import Path
import struct

import cbor2
import pytest


def _load_exporter(name):
    path = Path(__file__).resolve().parents[4] / "scripts" / f"{name}.py"
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


routes = _load_exporter("ago_export_routes")
measurements = _load_exporter("ago_export_measurements")


def _record(kind, index, tvoc_raw, nox_raw):
    sensors = struct.pack("<5f3hfB", 25, 40, 1, 2, 3, 400, -1, 42, 1013.25, 255)
    raw = tvoc_raw.to_bytes(2, "little") + nox_raw.to_bytes(2, "little")
    if kind == "routes":
        prefix = struct.pack("<IddfB", 42 + index, 1.5, -2.5, 100, 3)
    else:
        prefix = (2**40 + index).to_bytes(8, "little", signed=True)
    return prefix + sensors + raw


def _control(payload):
    return b"\x00" + cbor2.dumps(payload)


@pytest.mark.parametrize("kind", ["routes", "measurements"])
async def test_export_recovers_raw_records_and_writes_csv(kind, tmp_path):
    signals = [(0, 65535), (65535, 0), (1, 256), (25000, 18000), (65535, 1)]
    records = [_record(kind, i, *signal) for i, signal in enumerate(signals)]
    size = 60 if kind == "routes" else 43
    assert all(len(record) == size for record in records)
    commands = []

    class Client:
        is_connected = True

        async def write_gatt_char(self, uuid, data, response):
            assert uuid == routes.CHAR_HISTORY_UUID and response is True
            command = cbor2.loads(data)
            commands.append(command)
            if command["op"] == "start":
                started = {"type": "started", "session": 42, "total": 5, "ver": 2, "pt_size": size}
                if kind == "measurements":
                    assert command["kind"] == "measurements"
                    started["kind"] = "measurements"
                notify(None, _control(started))
                # Lose the last packet to exercise fill with the appended raw fields.
                notify(None, b"\x01\x00\x00" + b"".join(records[:4]))
                notify(None, _control({"type": "done", "sent": 5}))
            elif command["op"] == "fill":
                assert command["pts"] == [4]
                notify(None, b"\x01\x04\x00" + records[4])
                notify(None, _control({"type": "done", "sent": 1}))
            else:
                assert command == {"op": "end"}
                notify(None, _control({"type": "ended"}))

    client = Client()
    if kind == "routes":
        collector = routes._NotificationCollector()
        notify = collector.callback
        points = await routes._download_session(client, collector, 42, 0.1)
        path = routes._write_csv(42, points, tmp_path)
    else:
        history = measurements.History(client, cbor2, 0.1, 512)
        notify = history.notify
        points = await history.download(42)
        path = tmp_path / "measurements.csv"
        measurements.write_csv(path, 42, points, overwrite=False)

    assert [command["op"] for command in commands] == ["start", "fill", "end"]
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        assert reader.fieldnames[-2:] == ["tvoc_raw", "nox_raw"]
        rows = list(reader)
    assert len(rows) == 5
    for index, (row, (tvoc_raw, nox_raw)) in enumerate(zip(rows, signals)):
        assert None not in row, "CSV header and row lengths differ"
        assert row["tvoc_raw"] == (str(tvoc_raw) if tvoc_raw else "")
        assert row["nox_raw"] == (str(nox_raw) if nox_raw else "")
        assert row["tvoc_index"] == "" and row["nox_index"] == "42"
        assert row["pressure_hpa"] == "1013.25" and row["battery_pct"] == ""
        assert int(row["timestamp"]) == (42 if kind == "routes" else 2**40) + index


@pytest.mark.parametrize("kind", ["routes", "measurements"])
@pytest.mark.parametrize("empty", [False, True])
@pytest.mark.parametrize("ver", [None, 1, 2])
async def test_export_list_requires_top_level_version(kind, empty, ver):
    entry = ({"id": 42, "pts": 5, "ts": 42} if kind == "routes" else
             {"session": 42, "count": 5, "first_ts": 0, "last_ts": 42})

    class Client:
        async def write_gatt_char(self, uuid, data, response):
            command = cbor2.loads(data)
            if kind == "routes":
                reply = {"type": "sessions", "sessions": [] if empty else [entry],
                         "pg": 1, "tpg": 1, "cnt": 0 if empty else 1}
            else:
                end = empty or command["after"] == 42
                reply = {"type": "list", "kind": "measurements",
                         "logs": [] if end else [entry], "next": 0 if end else 42}
            if ver is not None:
                reply["ver"] = ver
            notify(None, _control(reply))

    client = Client()
    if kind == "routes":
        collector = routes._NotificationCollector()
        notify = collector.callback
        run = routes._list_sessions(client, collector, 0.1)
    else:
        history = measurements.History(client, cbor2, 0.1, 512)
        notify = history.notify
        run = history.list_logs()
    if ver == 2:
        assert await run == ([] if empty else [entry])
    else:
        with pytest.raises(RuntimeError, match="Unsupported.*export version"):
            await run


@pytest.mark.parametrize("kind", ["routes", "measurements"])
@pytest.mark.parametrize("fault", ["legacy", "wrong_ver", "wrong_size"])
async def test_export_rejects_unsupported_started_before_decoding(kind, fault):
    started = {"type": "started", "session": 42, "total": 1, "ver": 2,
               "pt_size": 60 if kind == "routes" else 43}
    if kind == "measurements":
        started["kind"] = "measurements"
    if fault == "legacy":
        del started["ver"]
        started["pt_size"] -= 4
        if kind == "measurements":
            started["version"] = 1
    elif fault == "wrong_ver":
        started["ver"] = 3
    else:
        started["pt_size"] -= 4

    class Client:
        is_connected = True

        async def write_gatt_char(self, uuid, data, response):
            command = cbor2.loads(data)
            if command["op"] == "start":
                notify(None, _control(started))
                notify(None, b"\x01\x00\x00invalid")
            else:
                assert command == {"op": "end"}
                notify(None, _control({"type": "ended"}))

    client = Client()
    if kind == "routes":
        collector = routes._NotificationCollector()
        notify = collector.callback
        run = routes._download_session(client, collector, 42, 0.1)
    else:
        history = measurements.History(client, cbor2, 0.1, 512)
        notify = history.notify
        run = history.download(42)
    with pytest.raises(RuntimeError, match="Unsupported.*download format"):
        await run
