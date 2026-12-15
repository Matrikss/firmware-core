#pragma once

#include <cstdint>

class PowerService;
class SensorProducer;
enum class EventType : uint8_t;
enum class MeasurementOrigin : uint8_t;

/// Interactive sensor coordination, driven synchronously by the Go orchestrator.
class SensorLifecycle {
public:
  SensorLifecycle(SensorProducer &producer, PowerService &power)
      : _producer(producer), _power(power) {}

  // Product policy stays with the caller. Take a fresh snapshot for each event.
  struct Policy {
    uint32_t interval_ms;
    bool peripheral_test;
  };

  uint32_t next_timeout_ms(uint32_t now, Policy policy, bool paused) const;
  void check_timers(uint32_t now, Policy policy, bool paused);
  void rebase(uint32_t now) { _last_measurement_ms = now; }
  uint32_t elapsed_ms(uint32_t now) const { return now - _last_measurement_ms; }
  void interval_changed(Policy policy);
  void restart_schedule();
  void request_scheduled();
  void measurement_done();
  void check_pm_recovery(bool valid);

  void prepare_pm();
  void on_pm_event(EventType event, Policy policy);
  void sleep_pm_if_idle(Policy policy);
  bool blocks_sleep() const;
  bool should_hold_pm(uint32_t sleep_ms) const;
  void stop_for_sleep(bool hold_pm);
  void pause();
  void resume();

  enum class Progress { Waiting, Preparing, Measuring };
  Progress refresh_progress() const;
  bool shake_pending() const { return _refresh_pending; }
  void request_shake() { _refresh_pending = true; }
  void clear_shake() { _refresh_pending = false; }
  bool ble_refresh_busy() const {
    return _ble_refresh_pending || _sensor_test_pending || _co2_calibration_pending;
  }
  void request_ble_refresh();
  bool clear_ble_refresh();
  void try_refresh(Policy policy);

  bool try_start_test();
  void test_done();
  void request_calibration();
  void calibration_done() { _co2_calibration_pending = false; }
  bool calibration_pending() const { return _co2_calibration_pending; }

private:
#ifdef TEST_HOST
  friend class OrchestratorTestAccess;
#endif
  SensorProducer &_producer;
  PowerService &_power;
  enum class PmState { Preparing, Ready, Sleeping, Asleep };
  PmState _pm_state = PmState::Preparing;
  uint32_t _last_measurement_ms = 0;
  uint32_t _pm_first_fail_ms = 0;
  bool _measurement_pending = false;
  bool _sensor_test_pending = false;
  bool _co2_calibration_pending = false;
  bool _refresh_pending = false;
  bool _ble_refresh_pending = false;
  bool _ble_pm_hold_active = false;
  uint32_t _ble_pm_hold_deadline_ms = 0;
  bool _recheck_pm_sleep_after_prepare = false;

  void start_measurement(MeasurementOrigin origin);
  void start_refresh_measurement(Policy policy);
};
