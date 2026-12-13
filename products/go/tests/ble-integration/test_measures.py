"""Tests for the Measures characteristic (read + notify, CBOR payload).

Module-scoped fixtures capture a notification payload and a read payload once.
All tests validate different aspects of those captured payloads — no per-test
BLE I/O.
"""

from __future__ import annotations

import pytest_asyncio
from bleak import BleakClient

import ago_protocol as proto
from conftest import NotificationCollector


# ---------------------------------------------------------------------------
# Module-scoped fixtures: read once, subscribe once
# ---------------------------------------------------------------------------

@pytest_asyncio.fixture(scope="module")
async def measures_read_payload(ago_client: BleakClient) -> bytes:
    """Read the Measures characteristic once and return the raw bytes."""
    data = await ago_client.read_gatt_char(proto.CHAR_MEASURES_UUID)
    return bytes(data)


@pytest_asyncio.fixture(scope="module")
async def measures_payload(
    ago_client: BleakClient,
    ago_notify_timeout: float,
) -> bytes:
    """Request a live reading while Idle, or await the tracking cadence."""
    collector = NotificationCollector("Measures")
    await ago_client.start_notify(proto.CHAR_MEASURES_UUID, collector.callback)
    try:
        status = proto.decode_cbor(bytes(await ago_client.read_gatt_char(proto.CHAR_STATUS_UUID)))
        if status["trk"] == proto.TRACKING_STATES["idle"]:
            config = NotificationCollector("Config")
            await ago_client.start_notify(proto.CHAR_CONFIG_UUID, config.callback)
            try:
                await ago_client.write_gatt_char(
                    proto.CHAR_CONFIG_UUID, proto.encode_command("refresh"), response=True,
                )
                result = proto.decode_cbor(await config.wait_for(ago_notify_timeout))
                assert result == {"type": "cmd_result", "cmd": "refresh", "ok": True}, result
            finally:
                await ago_client.stop_notify(proto.CHAR_CONFIG_UUID)
        # Measures may already be queued before the refresh acknowledgement arrives.
        return await collector.wait_for(timeout=ago_notify_timeout)
    finally:
        await ago_client.stop_notify(proto.CHAR_MEASURES_UUID)


# ---------------------------------------------------------------------------
# Tests — Read access
# ---------------------------------------------------------------------------

def _assert_raw_gas_fields(payload: dict) -> None:
    # Raw signals are optional independently of their indices; live zero is valid.
    for key in ("tvocr", "noxr"):
        if key in payload:
            assert type(payload[key]) is int and 0 <= payload[key] <= 65535, payload


class TestMeasuresRead:
    """Verify the Measures characteristic is readable and returns valid CBOR."""

    def test_read_returns_data(self, measures_read_payload: bytes):
        """Reading the Measures characteristic must return a non-empty payload."""
        assert len(measures_read_payload) > 0, "Read returned empty payload"

    def test_read_cbor_decode(self, measures_read_payload: bytes):
        """The read payload must be valid CBOR that decodes to a map."""
        ok, result = proto.decode_cbor_safe(measures_read_payload)
        assert ok, f"CBOR decode failed: {result}"
        assert isinstance(result, dict), f"Expected CBOR map, got {type(result).__name__}"

    def test_read_timestamp_present(self, measures_read_payload: bytes):
        """The read payload must contain the 'ts' key."""
        payload = proto.decode_cbor(measures_read_payload)
        assert "ts" in payload, f"'ts' key missing from read payload: {payload.keys()}"

    def test_read_known_keys_only(self, measures_read_payload: bytes):
        """All keys in the read payload must be from the known set."""
        payload = proto.decode_cbor(measures_read_payload)
        unknown = set(payload.keys()) - proto.MEASURES_ALL_KEYS
        assert not unknown, f"Unknown keys in read payload: {unknown}"

    def test_read_raw_gas_fields(self, measures_read_payload: bytes):
        _assert_raw_gas_fields(proto.decode_cbor(measures_read_payload))


# ---------------------------------------------------------------------------
# Tests — Notify access
# ---------------------------------------------------------------------------

class TestMeasures:
    """Verify Measures notifications arrive and contain valid CBOR payloads."""

    def test_receives_notification(self, measures_payload: bytes):
        """At least one Measures notification must arrive within the timeout.

        The fixture requests refresh while Idle. Recording and Paused use
        their scheduled measurements, with the configured response timeout.
        """
        assert len(measures_payload) > 0, "Received empty notification"

    def test_cbor_decode(self, measures_payload: bytes):
        """The notification payload must be valid CBOR that decodes to a map."""
        ok, result = proto.decode_cbor_safe(measures_payload)
        assert ok, f"CBOR decode failed: {result}"
        assert isinstance(result, dict), f"Expected CBOR map, got {type(result).__name__}"

    def test_timestamp_always_present(self, measures_payload: bytes):
        """Every Measures notification must contain the 'ts' key (unix epoch)."""
        payload = proto.decode_cbor(measures_payload)
        assert "ts" in payload, f"'ts' key missing from Measures payload: {payload.keys()}"
        assert isinstance(payload["ts"], int), (
            f"'ts' must be uint, got {type(payload['ts']).__name__}: {payload['ts']}"
        )

    def test_known_keys_only(self, measures_payload: bytes):
        """All keys in the Measures payload must be from the known set."""
        payload = proto.decode_cbor(measures_payload)
        unknown = set(payload.keys()) - proto.MEASURES_ALL_KEYS
        assert not unknown, f"Unknown keys in Measures payload: {unknown}"

    def test_field_types(self, measures_payload: bytes):
        """Each field in the Measures payload must have the expected CBOR type."""
        payload = proto.decode_cbor(measures_payload)

        for key, value in payload.items():
            expected_types = proto.MEASURES_FIELD_TYPES.get(key)
            if expected_types is None:
                continue  # unknown key checked in separate test
            assert isinstance(value, expected_types), (
                f"Measures['{key}']: expected {expected_types}, "
                f"got {type(value).__name__} = {value!r}"
            )

    def test_raw_gas_fields(self, measures_payload: bytes):
        _assert_raw_gas_fields(proto.decode_cbor(measures_payload))

    def test_gps_field_grouping(self, measures_payload: bytes):
        """GPS fields must follow the grouping rules from the protocol spec.

        - If any GPS field is present, 'fix' and 'sat' must also be present.
        - 'lat', 'lon', 'alt' are individually conditional but only appear
          when the fix/sat group is present.
        """
        payload = proto.decode_cbor(measures_payload)

        present_gps = set(payload.keys()) & proto.MEASURES_GPS_ALL

        if not present_gps:
            # No GPS fields at all is valid (device idle or GPS off)
            return

        # If any GPS field is present, the fix/sat group must be present
        missing_group = proto.MEASURES_GPS_FIX_GROUP - set(payload.keys())
        assert not missing_group, (
            f"GPS fields present ({present_gps}) but fix/sat group incomplete: "
            f"missing {missing_group}"
        )

        # Position fields should not appear without the fix/sat group
        present_position = set(payload.keys()) & proto.MEASURES_GPS_POSITION
        if present_position:
            assert proto.MEASURES_GPS_FIX_GROUP <= set(payload.keys()), (
                f"GPS position fields {present_position} present without "
                f"fix/sat group"
            )
