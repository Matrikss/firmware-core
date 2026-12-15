#include "go_sensor_lifecycle.h"

#include "ag_log.h"
#include "go_power.h"
#include "go_sensor_producer.h"
#include "rtos.h"

#include <algorithm>
#include <cinttypes>

static constexpr const char *TAG = "Orchestrator";
static constexpr uint32_t PM_RECOVERY_TIMEOUT_MS = 30000;
static constexpr uint32_t BLE_REFRESH_PM_HOLD_MS = 30000;
static constexpr uint32_t MAX_REASONABLE_TIMEOUT_MS = 3600000;

uint32_t SensorLifecycle::next_timeout_ms(uint32_t now, Policy policy, bool paused) const {
  const auto until = [now](uint32_t deadline) {
    return static_cast<int32_t>(deadline - now) <= 0 ? 0u : deadline - now;
  };
  uint32_t next = _ble_pm_hold_active ? until(_ble_pm_hold_deadline_ms) : UINT32_MAX;
  if (!paused) {
    const uint32_t deadline = _last_measurement_ms + policy.interval_ms;
    if (!_measurement_pending && _pm_state == PmState::Ready) {
      next = std::min(next, until(deadline));
    }
    if (_pm_state == PmState::Asleep) {
      next = std::min(next, until(deadline - CONFIG_SENSOR_WARMUP_DURATION_MS));
    }
  }
  return next;
}

void SensorLifecycle::check_timers(uint32_t now, Policy policy, bool paused) {
  if (_ble_pm_hold_active && static_cast<int32_t>(now - _ble_pm_hold_deadline_ms) >= 0) {
    _ble_pm_hold_active = false;
    _recheck_pm_sleep_after_prepare = _pm_state == PmState::Preparing;
    sleep_pm_if_idle(policy);
  }
  if (paused) {
    return;
  }
  if (_pm_state == PmState::Asleep) {
    uint32_t prepare_deadline =
        _last_measurement_ms + policy.interval_ms - CONFIG_SENSOR_WARMUP_DURATION_MS;
    if ((now - prepare_deadline) < MAX_REASONABLE_TIMEOUT_MS) {
      AG_LOGI(TAG, "PM pre-wake: powering on and requesting prepare");
      prepare_pm();
    }
  }
  if (elapsed_ms(now) >= policy.interval_ms && !_measurement_pending &&
      _pm_state == PmState::Ready) {
    request_scheduled();
    rebase(now);
  }
}

void SensorLifecycle::interval_changed(Policy policy) {
  rebase(static_cast<uint32_t>(RTOS::get_time_ms()));
  if (_power.should_sleep_pm_sensor(policy.interval_ms)) {
    if (!_measurement_pending && !_refresh_pending && !_ble_refresh_pending &&
        !_ble_pm_hold_active && !policy.peripheral_test && _pm_state == PmState::Ready) {
      _producer.request_pm_sleep();
      _pm_state = PmState::Sleeping;
    }
  } else {
    prepare_pm();
  }
  try_refresh(policy);
}

void SensorLifecycle::restart_schedule() {
  rebase(static_cast<uint32_t>(RTOS::get_time_ms()));
  prepare_pm();
  request_scheduled();
}

void SensorLifecycle::request_scheduled() { start_measurement(MeasurementOrigin::Scheduled); }

void SensorLifecycle::start_measurement(MeasurementOrigin origin) {
  AG_LOGI(TAG, "measurement requested: %s",
          origin == MeasurementOrigin::Refresh ? "refresh" : "scheduled");
  _measurement_pending = true;
  _producer.request_measurement(1, SensorGroup::All, origin);
}

void SensorLifecycle::measurement_done() {
  _measurement_pending = false;
  _ble_refresh_pending = false;
}

void SensorLifecycle::check_pm_recovery(bool valid) {
  if (valid) {
    _pm_first_fail_ms = 0;
    return;
  }
  const uint32_t now = static_cast<uint32_t>(RTOS::get_time_ms());
  if (_pm_first_fail_ms == 0) {
    _pm_first_fail_ms = now ? now : 1;
  } else if (now - _pm_first_fail_ms >= PM_RECOVERY_TIMEOUT_MS) {
    _pm_first_fail_ms = 0;
    AG_LOGW(TAG, "PM invalid for %" PRIu32 " ms -> power-cycle recovery", PM_RECOVERY_TIMEOUT_MS);
    _power.recover_pm_sensor();
    _pm_state = PmState::Asleep;
    prepare_pm();
  }
}

void SensorLifecycle::prepare_pm() {
  if (_pm_state != PmState::Asleep) {
    return;
  }
  _power.set_pm_power(true);
  _pm_state = PmState::Preparing;
  _producer.request_prepare();
}

void SensorLifecycle::on_pm_event(EventType event, Policy policy) {
  if (event == EventType::PmPreparationStarted) {
    _pm_state = PmState::Preparing;
  } else if (event == EventType::PmPrepared) {
    _pm_state = PmState::Ready;
  } else {
    _pm_state = PmState::Asleep;
    _power.set_pm_power(false);
    if (policy.peripheral_test || !_power.should_sleep_pm_sensor(policy.interval_ms)) {
      prepare_pm();
    }
  }
  try_refresh(policy);
  if (_recheck_pm_sleep_after_prepare && _pm_state == PmState::Ready) {
    _recheck_pm_sleep_after_prepare = false;
    sleep_pm_if_idle(policy);
  }
}

void SensorLifecycle::sleep_pm_if_idle(Policy policy) {
  if (policy.peripheral_test || _measurement_pending || _refresh_pending || _ble_refresh_pending ||
      _ble_pm_hold_active) {
    return;
  }
  const uint32_t now = static_cast<uint32_t>(RTOS::get_time_ms());
  const int32_t until_regular =
      static_cast<int32_t>(_last_measurement_ms + policy.interval_ms - now);
  const uint32_t remaining_ms = until_regular > 0 ? until_regular : 0;
  if (_pm_state == PmState::Ready && _power.should_sleep_pm_sensor(remaining_ms)) {
    _producer.request_pm_sleep();
    _pm_state = PmState::Sleeping;
  }
}

bool SensorLifecycle::blocks_sleep() const {
  return _measurement_pending || _pm_state == PmState::Sleeping || _pm_state == PmState::Preparing;
}

bool SensorLifecycle::should_hold_pm(uint32_t sleep_ms) const {
  return _pm_state == PmState::Ready && _power.should_hold_pm_sensor(sleep_ms);
}

void SensorLifecycle::stop_for_sleep(bool hold_pm) {
  // An already sleeping sensor has an isolated bus.
  _producer.stop(!hold_pm && _pm_state != PmState::Asleep);
}

void SensorLifecycle::pause() {
  clear_shake();
  clear_ble_refresh();
  _producer.stop(true);
  _co2_calibration_pending = false;
  _measurement_pending = false;
  _sensor_test_pending = false;
  _pm_state = PmState::Asleep;
  _recheck_pm_sleep_after_prepare = false;
}

void SensorLifecycle::resume() {
  _power.set_pm_power(true);
  _producer.start();
  _pm_state = PmState::Preparing;
}

void SensorLifecycle::start_refresh_measurement(Policy policy) {
  const uint32_t now = static_cast<uint32_t>(RTOS::get_time_ms());
  // A scheduled reading due after BLE warmup serves both requests once.
  if (_ble_refresh_pending && elapsed_ms(now) >= policy.interval_ms) {
    request_scheduled();
    rebase(now);
  } else {
    start_measurement(MeasurementOrigin::Refresh);
  }
}

void SensorLifecycle::try_refresh(Policy policy) {
  if (!_refresh_pending && !_ble_refresh_pending) {
    return;
  }
  // A pending measurement serves the refresh. A test must finish first.
  if (!_measurement_pending) {
    if (_pm_state == PmState::Ready) {
      start_refresh_measurement(policy);
    } else {
      prepare_pm();
    }
  }
}

SensorLifecycle::Progress SensorLifecycle::refresh_progress() const {
  if (_pm_state == PmState::Preparing) {
    return Progress::Preparing;
  }
  return _measurement_pending ? Progress::Measuring : Progress::Waiting;
}

void SensorLifecycle::request_ble_refresh() {
  _ble_refresh_pending = true;
  _ble_pm_hold_active = true;
  _recheck_pm_sleep_after_prepare = false;
  _ble_pm_hold_deadline_ms = static_cast<uint32_t>(RTOS::get_time_ms()) + BLE_REFRESH_PM_HOLD_MS;
}

bool SensorLifecycle::clear_ble_refresh() {
  const bool active = _ble_refresh_pending || _ble_pm_hold_active;
  if (active && _pm_state == PmState::Preparing) {
    _recheck_pm_sleep_after_prepare = true;
  }
  _ble_refresh_pending = false;
  _ble_pm_hold_active = false;
  return active;
}

bool SensorLifecycle::try_start_test() {
  if (_pm_state != PmState::Ready || _measurement_pending) {
    return false;
  }
  _measurement_pending = true;
  _sensor_test_pending = true;
  _producer.request_self_test();
  return true;
}

void SensorLifecycle::test_done() {
  _measurement_pending = false;
  _sensor_test_pending = false;
}

void SensorLifecycle::request_calibration() {
  _co2_calibration_pending = true;
  _producer.request_co2_calibration();
}
