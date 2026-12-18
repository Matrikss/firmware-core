#include "go_sensor_lifecycle.h"

#include "ag_log.h"
#include "go_power.h"
#include "go_sensor_producer.h"
#include "go_settings.h"
#include "rtos.h"

#include <algorithm>
#include <cinttypes>
#include <utility>

// Preserve the existing serial log tag for measurement and recovery events.
static constexpr const char *TAG = "Orchestrator";
static constexpr uint32_t PM_RECOVERY_TIMEOUT_MS = 30000;
static constexpr uint32_t BLE_REFRESH_PM_HOLD_MS = 30000;

static uint32_t time_until_ms(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(deadline - now) <= 0 ? 0u : deadline - now;
}

SensorLifecycle::SensorLifecycle(SensorProducer &producer, PowerService &power)
    : _producer(producer), _power(power) {}

bool SensorLifecycle::can_measure() const {
  return _operation == Operation::Idle && _pm_state == PmState::Ready;
}

void SensorLifecycle::rebase(uint32_t now) {
  _last_regular_ms = now;
  _last_live_ms = now;
}

uint32_t SensorLifecycle::elapsed_ms(uint32_t now) const { return now - _last_regular_ms; }

uint32_t SensorLifecycle::regular_remaining_ms(uint32_t now, Policy policy) const {
  if (policy.live_interval_ms && !policy.log_measurements) {
    return UINT32_MAX;
  }
  return time_until_ms(now, _last_regular_ms + policy.idle_interval_ms);
}

uint32_t SensorLifecycle::log_remaining_ms(uint32_t now, Policy policy) const {
  // A reset discards an unfinished acquisition. Retry that entry on boot.
  return policy.log_measurements && !_pending.log ? regular_remaining_ms(now, policy) : 0;
}

uint32_t SensorLifecycle::live_remaining_ms(uint32_t now, Policy policy) const {
  return policy.live_interval_ms ? time_until_ms(now, _last_live_ms + policy.live_interval_ms)
                                 : UINT32_MAX;
}

uint32_t SensorLifecycle::next_measurement_ms(uint32_t now, Policy policy) const {
  return _transition_pending
             ? 0
             : std::min(regular_remaining_ms(now, policy), live_remaining_ms(now, policy));
}

uint32_t SensorLifecycle::next_timeout_ms(uint32_t now, Policy policy) const {
  uint32_t next = _ble_hold_deadline_ms ? time_until_ms(now, *_ble_hold_deadline_ms) : UINT32_MAX;
  if (policy.paused) {
    return next;
  }
  if (_pm_state == PmState::Asleep) {
    const auto remaining = next_measurement_ms(now, policy);
    return std::min(next, remaining > CONFIG_SENSOR_WARMUP_DURATION_MS
                              ? remaining - CONFIG_SENSOR_WARMUP_DURATION_MS
                              : 0u);
  }
  if (can_measure()) {
    return std::min(next, next_measurement_ms(now, policy));
  }
  return next;
}

void SensorLifecycle::check_timers(uint32_t now, Policy policy) {
  if (_ble_hold_deadline_ms && time_until_ms(now, *_ble_hold_deadline_ms) == 0) {
    _ble_hold_deadline_ms.reset();
    sleep_pm_if_idle(policy);
  }
  if (policy.paused) {
    return;
  }
  if (_pm_state == PmState::Asleep &&
      next_measurement_ms(now, policy) <= CONFIG_SENSOR_WARMUP_DURATION_MS) {
    AG_LOGI(TAG, "PM pre-wake: powering on and requesting prepare");
    prepare_pm();
  }
  if (can_measure()) {
    request_if_due(now, policy);
  }
}

bool SensorLifecycle::request_if_due(uint32_t now, Policy policy) {
  const bool regular = regular_remaining_ms(now, policy) == 0;
  const bool live =
      policy.live_interval_ms && (_transition_pending || live_remaining_ms(now, policy) == 0);
  if (!_transition_pending && !regular && !live) {
    return false;
  }
  // With logging off, return to Idle relative to the latest live sample.
  if (regular || !policy.log_measurements) {
    _last_regular_ms = now;
  }
  // Offline readings also anchor the next live deadline on connection.
  if (live || !policy.live_interval_ms) {
    _last_live_ms = now;
  }
  _transition_pending = false;
  _pending.log = regular && policy.log_measurements;
  _pending.route = live && policy.recording;
  start_measurement(MeasurementOrigin::Scheduled);
  return true;
}

void SensorLifecycle::interval_changed(Policy policy, bool regular_changed, bool live_changed) {
  const uint32_t now = static_cast<uint32_t>(RTOS::get_time_ms());
  if (regular_changed) {
    _last_regular_ms = now;
  }
  if (live_changed) {
    _last_live_ms = now;
  }
  if (_power.should_sleep_pm_sensor(next_measurement_ms(now, policy))) {
    if (_pm_state == PmState::Preparing) {
      _recheck_pm_sleep_after_prepare = true;
    } else if (can_sleep_pm(policy)) {
      request_pm_sleep();
    }
  } else {
    prepare_pm();
  }
  try_refresh(policy);
}

void SensorLifecycle::tracking_changed(Policy policy, bool active) {
  cancel_pending_route();
  const auto now = static_cast<uint32_t>(RTOS::get_time_ms());
  if (!active) {
    _last_live_ms = now;
    if (!policy.log_measurements) {
      _last_regular_ms = now;
    }
    // An outstanding read already supplies the return-to-Idle display update.
    if (_operation == Operation::Measurement) {
      _transition_pending = false;
      return;
    }
  }
  // Never overwrite a read or sweep. Retry on the next timer check after it completes.
  _transition_pending = true;
  prepare_pm();
  if (can_measure()) {
    request_if_due(now, policy);
  }
}

void SensorLifecycle::cancel_pending_route() { _pending.route = false; }

void SensorLifecycle::start_schedule(Policy policy, uint32_t log_remaining_ms) {
  // Startup queues one read behind producer warmup, including on a GPS restart.
  const auto now = static_cast<uint32_t>(RTOS::get_time_ms());
  rebase(now);
  if (log_remaining_ms > policy.idle_interval_ms) {
    log_remaining_ms = 0;
  }
  if (log_remaining_ms != 0) {
    _last_regular_ms -= policy.idle_interval_ms - log_remaining_ms;
  }
  _pending.log = policy.log_measurements && log_remaining_ms == 0;
  _pending.route = policy.recording;
  start_measurement(MeasurementOrigin::Scheduled);
}

void SensorLifecycle::start_measurement(MeasurementOrigin origin) {
  AG_LOGI(TAG, "measurement requested: %s",
          origin == MeasurementOrigin::Refresh ? "refresh" : "scheduled");
  _operation = Operation::Measurement;
  _producer.request_measurement(1, SensorGroup::All, origin);
}

SensorLifecycle::Completion SensorLifecycle::measurement_done() {
  if (_operation == Operation::Measurement) {
    _operation = Operation::Idle;
  }
  _ble_refresh_pending = false;
  _pending.shake = clear_shake();
  return std::exchange(_pending, Completion{});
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
  switch (event) {
  case EventType::PmPreparationStarted:
    _pm_state = PmState::Preparing;
    break;
  case EventType::PmPrepared:
    _pm_state = PmState::Ready;
    break;
  case EventType::PmSensorAsleep: {
    // Only isolate the bus after the producer has completed the sleep command.
    _pm_state = PmState::Asleep;
    isolate_pm_bus();
    const auto now = static_cast<uint32_t>(RTOS::get_time_ms());
    if (policy.peripheral_test ||
        !_power.should_sleep_pm_sensor(next_measurement_ms(now, policy))) {
      prepare_pm();
    }
    break;
  }
  default:
    return;
  }
  try_refresh(policy);
  if (_recheck_pm_sleep_after_prepare && _pm_state == PmState::Ready) {
    _recheck_pm_sleep_after_prepare = false;
    sleep_pm_if_idle(policy);
  }
}

bool SensorLifecycle::can_sleep_pm(Policy policy) const {
  return can_measure() && !policy.peripheral_test && !refresh_pending() && !_ble_hold_deadline_ms;
}

void SensorLifecycle::sleep_pm_if_idle(Policy policy) {
  if (_pm_state == PmState::Preparing) {
    _recheck_pm_sleep_after_prepare = true;
    return;
  }
  if (!can_sleep_pm(policy)) {
    return;
  }
  const uint32_t now = static_cast<uint32_t>(RTOS::get_time_ms());
  if (_power.should_sleep_pm_sensor(next_measurement_ms(now, policy))) {
    request_pm_sleep();
  }
}

void SensorLifecycle::request_pm_sleep() {
  _producer.request_pm_sleep();
  _pm_state = PmState::Sleeping;
}

void SensorLifecycle::isolate_pm_bus() { _power.set_pm_power(false); }

bool SensorLifecycle::blocks_sleep() const {
  return _operation != Operation::Idle || _pm_state == PmState::Sleeping ||
         _pm_state == PmState::Preparing;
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
  _transition_pending = false;
  _pending = {};
  _co2_calibration_pending = false;
  _operation = Operation::Idle;
  _pm_state = PmState::Asleep;
  _recheck_pm_sleep_after_prepare = false;
}

void SensorLifecycle::resume() {
  _power.set_pm_power(true);
  _producer.start();
  _pm_state = PmState::Preparing;
}

bool SensorLifecycle::refresh_pending() const { return _shake_pending || _ble_refresh_pending; }

void SensorLifecycle::try_refresh(Policy policy) {
  // A pending measurement serves both callers. A test must finish first.
  if (!refresh_pending() || _operation != Operation::Idle) {
    return;
  }
  if (_pm_state != PmState::Ready) {
    prepare_pm();
    return;
  }
  // Only BLE can promote the read to a scheduled measurement after warmup.
  if (_ble_refresh_pending && request_if_due(static_cast<uint32_t>(RTOS::get_time_ms()), policy)) {
    return;
  }
  start_measurement(MeasurementOrigin::Refresh);
}

void SensorLifecycle::request_shake() { _shake_pending = true; }

bool SensorLifecycle::clear_shake() { return std::exchange(_shake_pending, false); }

SensorLifecycle::Progress SensorLifecycle::refresh_progress() const {
  if (_pm_state == PmState::Preparing) {
    return Progress::Preparing;
  }
  return _operation == Operation::Idle ? Progress::Waiting : Progress::Measuring;
}

bool SensorLifecycle::ble_refresh_busy() const {
  return _ble_refresh_pending || _operation == Operation::SelfTest || _co2_calibration_pending;
}

void SensorLifecycle::request_ble_refresh() {
  _ble_refresh_pending = true;
  _recheck_pm_sleep_after_prepare = false;
  _ble_hold_deadline_ms = static_cast<uint32_t>(RTOS::get_time_ms()) + BLE_REFRESH_PM_HOLD_MS;
}

bool SensorLifecycle::clear_ble_refresh() {
  const bool active = _ble_refresh_pending || _ble_hold_deadline_ms.has_value();
  if (active && _pm_state == PmState::Preparing) {
    _recheck_pm_sleep_after_prepare = true;
  }
  _ble_refresh_pending = false;
  _ble_hold_deadline_ms.reset();
  return active;
}

bool SensorLifecycle::try_start_test() {
  if (!can_measure()) {
    return false;
  }
  _operation = Operation::SelfTest;
  _producer.request_self_test();
  return true;
}

void SensorLifecycle::test_done() { _operation = Operation::Idle; }

void SensorLifecycle::apply_sensor_settings(const GoSettings &previous, const GoSettings &current) {
  if (previous.log_measurements != current.log_measurements) {
    _pending.log = false;
  }
  if (previous.co2_abc_days != current.co2_abc_days) {
    _producer.request_co2_abc_period(current.co2_abc_days);
  }
  if (previous.tvoc_learning_offset != current.tvoc_learning_offset ||
      previous.nox_learning_offset != current.nox_learning_offset) {
    _producer.request_tvoc_nox_learning_offsets(current.tvoc_learning_offset,
                                                current.nox_learning_offset);
  }
}

void SensorLifecycle::request_calibration() {
  _co2_calibration_pending = true;
  _producer.request_co2_calibration();
}

void SensorLifecycle::calibration_done() { _co2_calibration_pending = false; }
