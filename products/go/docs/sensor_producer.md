# Sensor Producer

`SensorProducer` runs sensor I/O on a dedicated RTOS task. During interactive
operation, [SensorLifecycle](sensor_lifecycle.md) requests work by task
notification. The worker calls the shared `SensorManager` and posts typed
events to the orchestrator queue. The [board](../main/go_hardware_board.cpp)
selects and wires the sensors.

## Files

| File | Purpose |
|---|---|
| [`products/go/main/sensor/go_sensor_producer.h`](../main/sensor/go_sensor_producer.h) | `SensorProducer` class declaration, `Config` struct |
| [`products/go/main/sensor/go_sensor_producer.cpp`](../main/sensor/go_sensor_producer.cpp) | Task loop, notification handling, event posting |

## Dependencies

| Dependency | Source | Usage |
|---|---|---|
| `SensorManager` | `airgradient-sensors` (`services/sensor_manager.h`) | Blocking multi-iteration sensor averaging |
| `Sensors` struct | `airgradient-sensors` (`services/sensor_manager.h`) | HAL pointer table injected into `SensorManager` by wiring layer |
| `MeasuresAGo` | `airgradient-common` (`measures_types.h`) | Averaging result, wrapped by `SensorEventData` |
| `RTOS` | `airgradient-common` (`rtos.h`) | `task_create()`, `task_delete()`, `queue_send()`, `task_notify_send()`, `task_notify_wait()` |
| `go_events.h` | product | `SensorEventData`, `MeasurementOrigin`, measurement and PM boundary events |
| `Co2CalibrationResult` | `airgradient-sensors` (`sensor_manager.h`) | Completion payload for asynchronous CO2 calibration |

## Public API

| Method | Purpose |
|---|---|
| `start()` / `stop(sleep_pm)` | Manage the producer task and PM shutdown policy |
| `request_measurement(iterations, groups, origin = MeasurementOrigin::Scheduled)` | Request readings tagged as scheduled or manual refresh |
| `request_prepare()` | Wake PM, schedule PM-only warmup steps, and report preparation boundaries |
| `request_pm_sleep()` | Sleep PM and report completion before SensorLifecycle isolates the bus |
| `request_self_test()` | Run the Hardware Test sensor sweep |

See [`go_sensor_producer.h`](../main/sensor/go_sensor_producer.h) for full signatures
and calibration/settings requests.

## AGo Sensor Wiring

The wiring layer (`go_hardware_board.cpp`) populates a `Sensors` struct and passes it to
`SensorManager`. `SensorProducer` never touches this struct directly.

| `Sensors` field | Driver | Notes |
|---|---|---|
| `temp_hum` | `SHT40` | Dedicated temperature + humidity sensor |
| `co2` | `S12`, `SCD4x`, or `STCC4` | Probed in order at boot; first detected wins |
| `pms_a` | `SPS30` | Single particulate matter sensor |
| `pms_b` | `nullptr` | No second PM sensor on AGo |
| `tvoc_nox` | `SGP41` | TVOC + NOx sensor |
| `pressure` | `DPS368` (V1), `SPL07-003` (V2) | Barometric pressure + altitude sensor |
| `o3_no2` | `nullptr` | No AlphaSense electrodes on AGo |

`temp_hum_a` uses the product fallback order `DEDICATED` → `CO2` →
`PRESSURE`. SHT40 is probed during sensor initialization. If it is unavailable,
SCD4x/STCC4 CO2-integrated T/RH can supply temperature and humidity; S12 cannot.
The selected pressure sensor is the final temperature-only fallback.

Battery management is handled separately by `PowerService` via the
`airgradient-bms` component and is not part of the `Sensors` struct.
Battery data comes from `PowerService::poll_bms()`, not from `SensorManager`.

## Configuration

`SensorProducer::Config` fields:

| Field | Default | Notes |
|---|---|---|
| `task_stack_size` | `4096` | RTOS task stack in bytes; tune at integration time |
| `task_priority` | `5` | Below input task; above idle |
| `co2_abc_days` | `7` | Automatic background calibration period applied before sensor warmup; `-1` disables it |
| `tvoc_learning_offset` | `12` | VOC gas-index learning-time offset in whole hours |
| `nox_learning_offset` | `12` | NOx gas-index learning-time offset in whole hours |

## Usage

[`GoApp`](../main/go_app.cpp) starts the producer during interactive boot.
The manager and central event queue must outlive the worker. Call `start()`
only when stopped because it does not guard against duplicate workers.

Once the event loop takes over, `SensorLifecycle` sends requests, stops the
producer for sleep or a service pause, and restarts it on resume. See
[Power and Service Handoffs](sensor_lifecycle.md#power-and-service-handoffs)
for PM handling and [Shutdown Behavior](#shutdown-behavior) for worker cleanup.

## Event Output

`SensorProducer` posts `EventType::SensorDataReady` to the orchestrator queue
once per measurement cycle, after `start_measures()` returns.

For CO2 calibration, `handle_calibration()` calls the blocking
`SensorManager::calibrate_co2()` and attempts one zero-wait
`Co2CalibrationDone` carrying `Success`, `Unsupported`, or `Failed`; a full
central queue drops the completion without retry. The orchestrator maps a
delivered completion to the on-device snackbar and, when connected, the BLE
Config command result.

The event union contains `SensorEventData sensor_data`, with two members:

| Member | Meaning |
|---|---|
| `measures` | `MeasuresAGo` result; unavailable sensor fields retain invalid sentinels |
| `origin` | `MeasurementOrigin::Scheduled` (default) or `MeasurementOrigin::Refresh`, copied from the request |

`SensorLifecycle` supplies the origin when requesting a reading. Reusing a
scheduled measurement for a shake or BLE refresh preserves `Scheduled`.
The orchestrator uses the origin to decide which
[consumers receive the sample](orchestrator.md#measurement-results).

At startup, the producer posts `PmPreparationStarted`, calls `pm_wake()` and
blocking `warmup()` to condition the gas sensor, then posts `PmPrepared`.
Subsequent `request_prepare()` calls report the same boundaries while scheduling
PM-only warmup steps alongside gas sampling. `request_pm_sleep()` cancels any
active preparation and posts `PmSensorAsleep` after the sleep call. These events
report operation boundaries, not guaranteed sensor validity. Measurement and
PM boundary posts wait for central queue space. Calibration completion keeps
its existing zero-wait delivery.

## Iteration Count and Sensor Groups

`SensorLifecycle` requests one iteration of `SensorGroup::All` per reading.
The manager skips its two-second inter-iteration delay for a single iteration.

The `SensorGroup` parameter controls which sensor categories are polled:

| Group | Sensors |
|---|---|
| `PM` | `pms_a`, `pms_b` |
| `Other` | `temp_hum`, `co2`, `o3_no2`, `pressure` |
| `TvocNox` | `tvoc_nox` (SGP41 read + algorithm step when configured) |
| `All` | All of the above (default) |

The task encodes requests into the `uint32_t` notification: iterations in
bits 0–7, group mask in bits 8–15, and `NOTIFY_REFRESH` in bit 16 when origin
is `Refresh`. An unset origin bit means `Scheduled`. On decode, zero iterations
defaults to 1, and `SensorGroup::None` defaults to `All`.

Six sentinel values use the remaining notification space:

| Sentinel | Value | Purpose |
|---|---|---|
| `NOTIFY_CALIBRATION` | `UINT32_MAX` | CO2 background calibration |
| `NOTIFY_PREPARE` | `UINT32_MAX - 1` | PM sensor warmup after power cycle |
| `NOTIFY_PM_SLEEP` | `UINT32_MAX - 2` | Put the PM sensor to sleep, then post `PmSensorAsleep` |
| `NOTIFY_SELF_TEST` | `UINT32_MAX - 3` | Run one all-sensor self-test and post `SensorTestDone` |
| `NOTIFY_CO2_ABC_PERIOD` | `UINT32_MAX - 4` | Apply `Config::co2_abc_days` |
| `NOTIFY_TVOC_NOX_LEARNING_OFFSETS` | `UINT32_MAX - 5` | Apply `Config` gas-index learning offsets |

The producer applies the configured ABC period before normal sensor warmup.
At runtime `SensorLifecycle::apply_sensor_settings()` forwards changes to the
producer, which applies them and posts `Co2AbcPeriodDone` to the orchestrator.
S12 and SCD41 persist the setting in sensor EEPROM only when the requested
period differs from the current period or the sensor's automatic calibration is
disabled.

The producer configures the SGP41 VOC and NOx algorithms with their independent
learning offsets before enabling the sampler. Runtime changes yield a
`TvocNoxLearningOffsetDone` event. Applying an offset preserves every other
Sensirion tuning parameter and does not reset either algorithm, so it does not
introduce a new 45-second blackout.

## Internal Architecture

### Task Loop

After warmup, the producer enables a gas-index sampler when an SGP41
sensor is wired and `configure_tvoc_nox_index()` succeeds. The sampler
converts the indefinite `task_notify_wait` into a timeout-driven loop so
the Sensirion algorithm is fed at a fixed cadence (Kconfig-configurable,
default 10 s) independent of the measurement interval.

```mermaid
flowchart TD
    Startup[Startup warmup and sampler configuration] --> Wait
    Wait[Wait for notification or earliest active deadline] --> Running{Still running?}
    Running -->|No| Exit[Exit loop]
    Running -->|Yes| Notify{Notification received?}
    Notify -->|Yes| Dispatch[Dispatch handler]
    Notify -->|No| Gas
    Dispatch --> Gas{Gas sample due?}
    Gas -->|Yes| Sample[Read gas and update cached indexes]
    Gas -->|No| PM
    Sample --> PM[Advance due PM warmup step or report completion]
    PM --> Wait
```

While PM preparation is active, the wait timeout includes its next discard-read
or iteration-completion deadline, even when no gas sensor is wired. If both
sensors are due, the gas sample runs first.

#### PM Preparation Handlers

`handle_prepare()` wakes PM, sets the remaining iteration count using the same
duration / interval calculation as `SensorManager::warmup()`, and schedules the
first step. It ignores duplicate prepare requests while warmup is active.
The task loop calls `warmup_step(false)` once per iteration, discarding PM
readings without repeating SGP41 conditioning or advancing its algorithm.
After the final iteration's pacing interval, it posts `PmPrepared` exactly once.
Failed discard reads do not abort preparation.

| Symbol | Default | Purpose |
|---|---|---|
| `CONFIG_SENSOR_WARMUP_DURATION_MS` | `10000` | Divided by the warmup interval to determine the iteration count |
| `CONFIG_SENSOR_WARMUP_INTERVAL_MS` | `1000` | Interval between PM discard reads during preparation |

Sleep cancels active preparation without posting `PmPrepared`. Restarting the
producer clears pending preparation and performs the normal startup warmup.

#### `handle_measurement(notify_value)`

When the sampler is active, the `TvocNox` bit is stripped from the
requested group mask so measurement notifications never read SGP41 at an
irregular cadence. After `start_measures()` returns, the cached TVOC/NOx
from the most recent sampler tick is spliced into the result before posting
`SensorDataReady`. When the sampler is inactive, the original mask is
preserved so `All`/`TvocNox` still reads raw SGP41 values.

The latest valid `temp_hum_a` from each measurement is cached for
compensation push.

For measurements requesting PM, the producer caches the complete PM snapshot
when PM2.5 is valid. If a later result has invalid PM2.5, it reuses that snapshot
while its age is less than 120 seconds, measured from completion of the last
valid measurement. Failures do not extend the deadline. Scheduled and refresh
measurements share this cache; requests omitting PM and hardware self-tests do
not use it. The cache starts empty and does not persist across reboot or deep
sleep.

CO2 uses an independent cache with the same 120-second lifetime and refresh
behavior. Measurements requesting the `Other` group update it only when
`CO2Data::is_valid()` passes; invalid results reuse the unexpired reading.
Requests omitting `Other` and hardware self-tests do not use the CO2 cache.

#### `handle_calibration()`

Calls `SensorManager::calibrate_co2()` synchronously on the producer task, then
posts the result to the central queue with zero wait. `Unsupported` means no CO2
sensor is selected or the selected driver does not support manual calibration.
S12 and SCD4x support it; the current STCC4 driver does not.

#### `handle_sampler_tick()`

Pushes cached temp/hum compensation to the SGP41 driver (if available),
then calls `start_measures(1, TvocNox)` and caches the result in
`_last_tvoc_nox`. Missed ticks are skipped, not replayed.

#### Timer-Wake Fast Path

`GoFastPath` uses `SensorManager` directly on the main task. It schedules
conditioning and two raw gas reads (first discarded), turns the heater off,
then reads `PM | Other` once. Successful gas reads populate `tvoc_raw` and
`nox_raw`. Both index fields are invalid because this path acquires raw signals
without running the continuous index algorithm. Failed raw readings are also
invalid. The display therefore shows dashes for TVOC and NOx in this cycle
while the raw signals stay available to the sleep-cycle BLE broadcast and the
local API. See [Value Formatting](display_service.md#value-formatting) for
display selection and [Fast-Path
Boot](hardware_init.md#fast-path-boot) for acquisition timing and heater
cleanup when Power interrupts conditioning.

After a completed cycle, `refresh()` also renders the back LED with the
persisted indicator selection and brightness for the reading. See the
[LED service](led_service.md) for that contract.

### Request Delivery

All commands share one task-notification slot. A new request overwrites any
unconsumed measurement, prepare, sleep, self-test, calibration, or settings
request. While a handler blocks, only the latest notification remains for
the next iteration. Callers cannot assume one completion per request.

[SensorLifecycle](sensor_lifecycle.md#measurements-and-refreshes) coordinates
scheduled readings, manual refreshes, and peripheral sweeps before notifying
the producer. The worker ignores duplicate preparation requests once PM
warmup is active.

PM preparation after startup advances between command handlers, allowing
gas-index sampler ticks throughout warmup. Refresh results use the latest
sampler cache when the sampler is active. CO2 calibration remains blocking.

### Task Duration

Sensor reads and averaging block the producer task. Multi-iteration requests
include the configured pacing delays; a single iteration skips that delay but
still incurs driver I/O latency. During this time the orchestrator can continue
processing other events (GPS fixes, button presses, timers).  This is the primary reason for the independent task —
`SensorManager::start_measures()` is inherently blocking.

## Shutdown Behavior

`stop(sleep_pm)` clears `_running` and, when `sleep_pm` is true, calls
`SensorManager::pm_sleep()` synchronously on the caller. It wakes the worker,
waits 10 ms, then deletes the task without a completion handshake. It finally
stops the gas heater, after the worker can no longer issue gas reads.

The 10 ms grace period does not prove that an in-flight driver call or blocking
queue send finished. Callers must coordinate shutdown with sensor work; this
implementation is not a general cancellation-safe join. The task entry parks
after `run()` returns so only `stop()` deletes it, avoiding double deletion.
A later `start()` creates a new task and reruns startup conditioning.

## Initialization Order

The wiring layer must follow this sequence:

1. Initialise I2C/UART buses.
2. Construct concrete driver instances (`SHT40` when present, CO2, SPS30, SGP41).
3. Call `driver.init()` on each.
4. Populate a `Sensors` struct (unused pointers set to `nullptr`).
5. Construct `SensorManager(sensors)`.
6. Construct `SensorProducer(sensor_manager, event_queue, config)`.
7. Call `sensor_producer.start()`.

## Task Ownership and Errors

After startup, `SensorLifecycle` calls the producer from the orchestrator
task. The producer owns normal sensor I/O. Runtime ABC and gas-learning
setters also update fields in `_config` that the worker reads. The volatile
`_running` flag provides no mutual exclusion. Keep requests on the same
calling task.

Measurement and PM-boundary events wait indefinitely for central queue space.
The orchestrator must continue draining that queue during normal operation.
Calibration, self-test, ABC, and gas-learning completion events use zero-wait
sends and can be lost when the queue is full. A completed operation therefore
does not guarantee that its UI acknowledgement is delivered.

## Verification

[`go_sensor_producer.tests.cpp`](../tests/go_sensor_producer.tests.cpp) uses
mock sensor HALs, RTOS test doubles, and friend access to exercise handlers and
the task loop. Coverage includes origin tags, calibration, PM/CO2 cache expiry,
PM preparation, gas sampling, and shutdown heater handling.
[Sensor Lifecycle verification](sensor_lifecycle.md#verification) covers
request coordination and admission. See the
[host-test workflow](../../../tests/README.md). Host tests do not prove
safe cancellation of target I/O or physical sensor warmup and power behavior.
