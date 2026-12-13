"""Connected-device checks for Go's standard Battery Service."""

from __future__ import annotations

import pytest
from bleak import BleakClient

import ago_protocol as proto


class TestBatteryService:
    @pytest.mark.parametrize("uuid", [proto.BATTERY_LEVEL_UUID, proto.BATTERY_LEVEL_STATUS_UUID])
    def test_characteristic_and_subscription_descriptor(self, ago_client: BleakClient, uuid: str):
        service = ago_client.services.get_service(proto.BATTERY_SERVICE_UUID)
        assert service is not None, "Battery Service missing from the connected GATT table"
        characteristic = service.get_characteristic(uuid)
        assert characteristic is not None, f"Battery characteristic {uuid} missing"
        assert {"read", "notify"} <= set(characteristic.properties)
        assert not {"write", "write-without-response"} & set(characteristic.properties)
        assert any(descriptor.uuid == proto.CCCD_UUID for descriptor in characteristic.descriptors)

    async def test_battery_level(self, ago_client: BleakClient):
        value = await ago_client.read_gatt_char(proto.BATTERY_LEVEL_UUID)
        assert len(value) == 1, "No valid battery percentage is available"
        assert 0 <= value[0] <= 100

    async def test_battery_level_status(self, ago_client: BleakClient):
        value = await ago_client.read_gatt_char(proto.BATTERY_LEVEL_STATUS_UUID)
        assert len(value) == 3, f"Unexpected Battery Level Status length: {len(value)}"
        assert value[0] == 0, "Go does not include optional Battery Level Status fields"
        power = int.from_bytes(value[1:], "little")
        assert power & 1, "Go's installed battery must be present"
        assert ((power >> 1) & 3) != 3, "Wired power contains a reserved value"
        assert ((power >> 3) & 3) == 0, "Go has no wireless power input"
        assert power & 0xFF80 == 0, "Unsupported and reserved fields must remain zero"
