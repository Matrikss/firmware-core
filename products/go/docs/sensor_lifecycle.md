# Sensor Lifecycle

`SensorLifecycle` coordinates interactive sensor work on the AirGradient Go
orchestrator task. It decides when to request a reading, prepare or sleep the
particulate matter (PM) sensor, and reuse a reading for a refresh. The
[orchestrator](orchestrator.md#sensor-scheduling) supplies the intervals,
admits requests, and distributes results. The
[timer-wake fast path](sensor_producer.md#timer-wake-fast-path) acquires
its own sample independently of the interactive loop.

## Files

| File | Purpose |
|---|---|
| [`go_sensor_lifecycle.h`](../main/sensor/go_sensor_lifecycle.h) | Policy inputs, lifecycle operations, and pending work |
| [`go_sensor_lifecycle.cpp`](../main/sensor/go_sensor_lifecycle.cpp) | Deadlines, PM transitions, refresh handling, and sensor commands |
| [`go_orchestrator.cpp`](../main/go_orchestrator.cpp) | Event dispatch, policy selection, and user feedback |

## Dependencies

`Orchestrator` owns one `SensorLifecycle` and calls it synchronously. The
lifecycle borrows two services that must outlive it. It has no task or queue
of its own.

- [SensorProducer](sensor_producer.md) executes sensor commands on its worker
  and posts results to the orchestrator's event queue.
- [PowerService](power_management.md#pm-sensor-sleep) supplies PM sleep and
  warm-hold decisions, controls bus isolation, and performs power recovery.

## Scheduling

`Orchestrator::sensor_policy()` supplies the Idle Interval and an optional
live interval, plus the recording, logging, Peripheral Test and service pause
states. The [runtime policy](orchestrator.md#runtime-policy) selects the saved
Tracking Interval for live readings. A zero live interval disables that schedule.

| Operating State | Regular Schedule | Live Schedule |
|---|---|---|
| Idle without a Wi-Fi connection, including fallback | Idle Interval | Disabled |
| Idle with Wi-Fi connected | Idle Interval if logging is enabled | Tracking Interval |
| Recording or Paused | Idle Interval if logging is enabled | Tracking Interval |

The earlier deadline controls PM preparation and sleep. When both schedules
are due, one request advances both. Otherwise the other deadline stays
unchanged. Each scheduled reading updates live values and chart history once.
Only a regular reading can write a measurement log entry. Only a live reading
requested while Recording can add a route point.

`next_timeout_ms()` contributes the nearest sensor deadline to the event loop.
`check_timers()` handles an expired BLE hold first, then checks preparation and
measurement deadlines. A due deadline contributes zero delay. With no deadline
the lifecycle returns `UINT32_MAX`, so the loop can wait for another event.

| Condition | Next Sensor Action |
|---|---|
| BLE refresh hold armed | Reconsider PM sleep at expiry, even if the reading already completed |
| PM asleep | Begin preparation one warmup period before the scheduled reading |
| PM ready and no measurement or sweep outstanding | Request one scheduled reading when either schedule is due |
| PM preparing or entering sleep, or a read or sweep in progress | Wait for the corresponding producer event |
| Sensing paused | Suppress pre-wake and scheduled readings |

Both schedules use elapsed uptime. Each interval starts when the request goes
out. A late reading does not trigger catch-up samples. Other events affect
the schedules as follows.

- **Boot.** A completed fast-path measurement supplies its original start time.
  Otherwise interactive startup requests a reading and sets a fresh baseline.
  A [GPS restart](gps_service.md#starting-tracking-while-gps-sleeps) restores
  the remaining wait for the regular reading. An unfinished log request is
  due immediately because its result did not survive the reset.
- **Wi-Fi connection.** Offline scheduled readings also set the start time
  for the next live interval. For example, if Wi-Fi connects five seconds
  after an Idle reading and the Tracking Interval is ten seconds, the next
  live reading is due in five seconds. An overdue reading waits only for
  sensor availability.
- **Wi-Fi loss or disable.** With logging off, the Idle Interval runs from
  the latest scheduled live request. With logging on, the regular deadline
  stays in place across connection changes.
- **Interval edit.** `interval_changed()` restarts only the affected schedule,
  reevaluates PM sleep and retries pending refreshes. Changing Tracking
  Interval while connected leaves the next log entry on schedule. Enabling
  logging starts a full Idle Interval if the live schedule is active.
  Otherwise it keeps the existing regular deadline.
- **Tracking transition.** `tracking_changed()` requests a fresh reading on
  Start or Stop without moving an enabled log deadline. The request waits for
  any outstanding read or sweep and for PM readiness. On Stop, an outstanding
  read can supply the display update. Pause and Resume keep both schedules.
- **Service resume.** After provisioning or an interrupted OTA transfer,
  the orchestrator requests a fresh reading and restarts the periodic timers.

## Measurements and Refreshes

`PmState` tracks preparation and sleep. `Operation` tracks whether the
lifecycle is idle, measuring, or running a self-test. PM can be ready while
a measurement or self-test is in progress. Shake and BLE requests can wait
for the same result. The orchestrator acknowledges an accepted request
before calling `try_refresh()`.

| State at Refresh | Behavior |
|---|---|
| Measurement outstanding | Reuse its result and keep its original `Scheduled` or `Refresh` origin |
| Self-test outstanding | Wait for `SensorTestDone` before serving a pending shake |
| PM asleep | Connect the bus and request preparation |
| PM entering sleep or preparing | Retry on PM events, waiting for readiness |
| Ready and idle, BLE pending, either schedule due | Issue one `Scheduled` request and advance each due schedule |
| Ready and idle otherwise | Issue a `Refresh` request and leave both schedules unchanged |

For example, if the regular deadline passes during BLE warmup, the scheduled
reading also satisfies the app. A shake alone starts a refresh as soon as PM
is ready. If a regular reading becomes due during that refresh, it waits for
the result and remains due.

The lifecycle saves the log and route destinations when it requests the
reading. Pause and Stop cancel a pending route write. Changing the logging
preference cancels a pending log write. On `SensorDataReady`,
`measurement_done()` returns the destinations once, clears pending refreshes
and reports whether the orchestrator should clear shake feedback. This also
applies to invalid readings. The [BLE PM hold](power_management.md#ble-refresh-hold)
can outlast the reading. Cancelling BLE leaves a pending shake or scheduled
read intact. If the hold ends during preparation, the lifecycle reevaluates
sleep after serving pending work.

## Diagnostics and Calibration

`try_start_test()` starts the [Peripheral Test](hardware_test.md#peripheral-test)
sweep only when PM is ready and the operation is idle. Leaving the screen
does not release a running sweep. Only `test_done()` or stopping the worker
releases it. A normal measurement result cannot complete the sweep.

`request_calibration()` marks CO2 calibration pending for BLE refresh and
idle-disconnect decisions. Completion or a service pause clears that state.
`apply_sensor_settings()` forwards changed CO2 ABC periods and gas learning
offsets after settings activation. The producer uses a single
[notification slot](sensor_producer.md#request-delivery), so overlapping
commands can replace each other. Calibration and self-test completions can
also be [lost if the event queue is full](sensor_producer.md#task-ownership-and-errors).

## Power and Service Handoffs

- **Between readings.** After distributing a result, the orchestrator tries
  any waiting sweep before calling `sleep_pm_if_idle()`. The lifecycle checks
  time remaining to the next scheduled reading. If a Wi-Fi transition or
  interval edit moves that reading later during warmup, the lifecycle checks
  sleep eligibility again when PM is ready. It isolates the PM bus only
  after `PmSensorAsleep`. See the [PM sleep cycle](power_management.md#cycle)
  and [PM recovery](power_management.md#pmid-and-sensor-recovery).
- **Provisioning and OTA.** `pause()` cancels refreshes and the BLE hold,
  stops the producer with PM sleep enabled, and clears outstanding work.
  `resume()` reconnects the bus and starts the producer in preparation.
  See [Service Pause and Resume](orchestrator.md#service-pause-and-resume)
  for the order of worker shutdown, bus isolation, and restart.
- **MCU sleep.** `blocks_sleep()` covers measurements, sweeps, and PM
  transitions. The orchestrator decides when Go can enter deep sleep.
  `should_hold_pm()` and `stop_for_sleep()` preserve the
  [warm-hold decision](power_management.md#pm-sensor-warm-hold) and avoid
  sending another sleep command to an isolated sensor.

## Verification

The `[SensorLifecycle]` cases in
[`go_orchestrator.tests.cpp`](../tests/go_orchestrator.tests.cpp)
exercise PM pre-wake and BLE warmup across uptime rollover, a sweep that
outlives its screen, and pause/resume with pending refreshes. The orchestrator
cases cover Wi-Fi connection changes on battery and USB, interval edits
during warmup, shared readings, file continuity, GPS restart, PM recovery
and sleep handoff. See the
[host-test workflow](../../../tests/README.md). Actual warmup, bus isolation,
and power transitions require device verification.
