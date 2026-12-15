/**
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#ifndef AG_BLE_BATTERY_SERVICE_H
#define AG_BLE_BATTERY_SERVICE_H

#include <cstdint>

class AgBleServer;
class AgBleCharacteristic;

enum class BleBatteryExternalPower : uint8_t { No = 0, Yes = 1, Unknown = 2 };
enum class BleBatteryChargeState : uint8_t {
  Unknown = 0,
  Charging = 1,
  DischargingActive = 2,
  DischargingInactive = 3,
};

struct BleBatteryState {
  float percentage = -1.0f;
  bool present = true;
  BleBatteryExternalPower wired_power = BleBatteryExternalPower::Unknown;
  BleBatteryExternalPower wireless_power = BleBatteryExternalPower::Unknown;
  BleBatteryChargeState charge_state = BleBatteryChargeState::Unknown;
};

// Single-battery BAS 1.1 service. The caller owns power sampling and serializes
// all calls on its application task. GATT pointers belong to the BLE server.
class BleBatteryService {
public:
  // Register before advertising. Security flags supplement READ | NOTIFY.
  // On failure the caller must tear down the server and call reset().
  bool init(AgBleServer &server, uint16_t security_properties = 0);

  // Refresh readable values and notify changes when the link is usable.
  // Invalid percentages retain the last valid value; until the first valid
  // sample, Battery Level is empty and is never notified. BAS has no unknown
  // percentage encoding. Fractional valid percentages are truncated.
  // Notification delivery is best effort: a failed attempt is not retried.
  void update(const BleBatteryState &state, bool notify);

  void reset();

private:
  AgBleCharacteristic *_level_char = nullptr;
  AgBleCharacteristic *_status_char = nullptr;
  uint8_t _level = 0;
  uint16_t _power_state = 0;
  // Last attempted notifications, regardless of delivery. Keeping these
  // separate from the readable values also covers changes while disconnected.
  uint8_t _notified_level = 0;
  uint16_t _notified_power_state = 0;
  bool _level_valid = false;
  bool _status_valid = false;
  bool _level_notified = false;
  bool _status_notified = false;
};

#endif // AG_BLE_BATTERY_SERVICE_H
