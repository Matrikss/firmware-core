#pragma once

#include <cstdint>
#include <optional>

struct GoSettings;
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
    bool paused = false;
  };

  uint32_t next_timeout_ms(uint32_t now, Policy policy) const;
  void check_timers(uint32_t now, Policy policy);
  void rebase(uint32_t now) { _last_measurement_ms = now; }
  uint32_t elapsed_ms(uint32_t now) const { return now - _last_measurement_ms; }
  void interval_changed(Policy policy);
  void restart_schedule();
  void request_scheduled();
  /// Any normal result also completes pending refreshes. Returns true for shake feedback.
  bool measurement_done();
  void check_pm_recovery(bool valid);

  void prepare_pm();
  void on_pm_event(EventType event, Policy policy);
  void sleep_pm_if_idle(Policy policy);
  bool blocks_sleep() const;
  bool should_hold_pm(uint32_t sleep_ms) const;
  void stop_for_sleep(bool hold_pm);
  void isolate_pm_bus();
  void pause();
  void resume();

  enum class Progress { Waiting, Preparing, Measuring };
  Progress refresh_progress() const;
  bool shake_pending() const { return _shake_pending; }
  void request_shake() { _shake_pending = true; }
  bool clear_shake();
  bool ble_refresh_busy() const;
  void request_ble_refresh();
  bool clear_ble_refresh();
  /// Called after acknowledging a request or releasing a sensor test.
  void try_refresh(Policy policy);

  bool try_start_test();
  void test_done();
  void apply_sensor_settings(const GoSettings &previous, const GoSettings &current);
  void request_calibration();
  void calibration_done() { _co2_calibration_pending = false; }
  bool calibration_pending() const { return _co2_calibration_pending; }

private:
#ifdef TEST_HOST
  friend class OrchestratorTestAccess;
#endif
  SensorProducer &_producer;
  PowerService &_power;
  enum class PmState : uint8_t { Preparing, Ready, Sleeping, Asleep };
  enum class Operation : uint8_t { Idle, Measurement, SelfTest };
  PmState _pm_state = PmState::Preparing;
  Operation _operation = Operation::Idle;
  uint32_t _last_measurement_ms = 0;
  uint32_t _pm_first_fail_ms = 0;
  bool _co2_calibration_pending = false;

  // Both callers can wait for the same read. Only a shake owns UI feedback.
  bool _shake_pending = false;
  bool _ble_refresh_pending = false;
  std::optional<uint32_t> _ble_hold_deadline_ms; // Zero is valid at uptime rollover.
  bool _recheck_pm_sleep_after_prepare = false;

  bool can_measure() const { return _operation == Operation::Idle && _pm_state == PmState::Ready; }
  bool refresh_pending() const { return _shake_pending || _ble_refresh_pending; }
  uint32_t measurement_deadline_ms(Policy policy) const {
    return _last_measurement_ms + policy.interval_ms;
  }
  uint32_t prepare_deadline_ms(Policy policy) const;
  bool request_if_due(uint32_t now, Policy policy);
  bool can_sleep_pm(Policy policy) const;
  void request_pm_sleep();
  void start_measurement(MeasurementOrigin origin);
};
