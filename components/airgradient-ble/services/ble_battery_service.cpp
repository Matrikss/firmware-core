/**
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include "ble_battery_service.h"

#include "hal/ble_server.h"

#include <cmath>

namespace {

constexpr const char *BATTERY_SERVICE_UUID = "180F";
constexpr const char *BATTERY_LEVEL_UUID = "2A19";
constexpr const char *BATTERY_LEVEL_STATUS_UUID = "2BED";
constexpr float MAX_BATTERY_PERCENTAGE = 100.0f;

// GATT Specification Supplement, Battery Level Status, Power State field.
constexpr uint16_t BATTERY_PRESENT = 1u << 0;
constexpr unsigned WIRED_POWER_SHIFT = 1;
constexpr unsigned WIRELESS_POWER_SHIFT = 3;
constexpr unsigned CHARGE_STATE_SHIFT = 5;
constexpr uint8_t NO_OPTIONAL_FIELDS = 0;

uint16_t encode_power_state(const BleBatteryState &state) {
  const auto charge = state.present ? state.charge_state : BleBatteryChargeState::Unknown;
  // Charge level/type are unsupported (Unknown); no fault is inferred.
  return (state.present ? BATTERY_PRESENT : 0) |
         (static_cast<uint16_t>(state.wired_power) << WIRED_POWER_SHIFT) |
         (static_cast<uint16_t>(state.wireless_power) << WIRELESS_POWER_SHIFT) |
         (static_cast<uint16_t>(charge) << CHARGE_STATE_SHIFT);
}

} // namespace

bool BleBatteryService::init(AgBleServer &server, uint16_t security_properties) {
  reset();
  auto *service = server.add_service(BATTERY_SERVICE_UUID);
  if (service == nullptr) {
    return false;
  }
  const uint16_t properties = AgBleProperty::READ | AgBleProperty::NOTIFY | security_properties;
  _level_char = service->add_characteristic(BATTERY_LEVEL_UUID, properties);
  _status_char = service->add_characteristic(BATTERY_LEVEL_STATUS_UUID, properties);
  if (_level_char == nullptr || _status_char == nullptr) {
    return false;
  }
  // No numeric percentage is fabricated before the caller supplies a sample.
  update(BleBatteryState{}, false);
  return _status_valid && service->start();
}

void BleBatteryService::update(const BleBatteryState &state, bool notify) {
  if (_level_char == nullptr || _status_char == nullptr) {
    return;
  }

  const float percentage = state.present ? state.percentage : 0.0f;
  if (std::isfinite(percentage) && percentage >= 0.0f && percentage <= MAX_BATTERY_PERCENTAGE) {
    const auto level = static_cast<uint8_t>(percentage);
    if ((!_level_valid || level != _level) && _level_char->set_value(&level, sizeof(level))) {
      _level = level;
      _level_valid = true;
    }
  }

  const uint16_t power_state = encode_power_state(state);
  if (!_status_valid || power_state != _power_state) {
    // Flags followed by a little-endian uint16 Power State, with no optional fields.
    const uint8_t status[] = {NO_OPTIONAL_FIELDS, static_cast<uint8_t>(power_state),
                              static_cast<uint8_t>(power_state >> 8)};
    if (_status_char->set_value(status, sizeof(status))) {
      _power_state = power_state;
      _status_valid = true;
    }
  }

  if (!notify) {
    return;
  }
  if (_level_valid && (!_level_notified || _level != _notified_level)) {
    _level_char->notify();
    _notified_level = _level;
    _level_notified = true;
  }
  if (_status_valid && (!_status_notified || _power_state != _notified_power_state)) {
    _status_char->notify();
    _notified_power_state = _power_state;
    _status_notified = true;
  }
}

void BleBatteryService::reset() {
  _level_char = nullptr;
  _status_char = nullptr;
  _level_valid = false;
  _status_valid = false;
  _level_notified = false;
  _status_notified = false;
}
