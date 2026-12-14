# Sensor Producer

`SensorProducer` publishes the rolling averages for one sensor in each
`SensorDataReady` event. It borrows the board’s initialized sensor interfaces
and owns the averaging windows, runtime command queue, and optional SGP41 gas
sampler. It calls the sensor interfaces in `Sensors` directly.
[Board and sensor selection](board.md#one-gen-10) · [Producer](../main/sensor/ooa_sensor_producer.cpp) · [Event payload](../main/ooa_types.h)

## Startup Configuration

Call `start(config)` once with the restored sensor settings. It copies the
configuration before creating the worker; the producer and borrowed drivers
live for the application lifetime. Invalid configuration or failure to create
the command queue or task returns `false`.
[Producer interface](../main/sensor/ooa_sensor_producer.h) ·
[Persistent settings](settings.md)

| Field | Default | Accepted Values |
|---|---|---|
| `co2_abc_days` | 8 | 0 disables ABC, otherwise 1–200 days |
| `tvoc_learning_offset` | 12 | 1–1000 hours |
| `nox_learning_offset` | 12 | 1–1000 hours |

The worker applies ABC and starts gas acquisition with both learning offsets
before entering the sampling loop. These are direct calls on the producer
task, without queued commands or completion events. Startup outcomes are
logged by `SensorProducer`; a setting failure does not prevent other sensors
from being sampled. A successful `start()` reports task creation, not the
outcome of those sensor operations.

## Sampling and Publication

| Sensor | Sampling and Publication Interval | Valid Samples per Field | Published Measurements |
|---|---|---|---|
| SGP41 | 1 s after conditioning | 12 | VOC and NOx raw signals and indices |
| SPS30 or PMS5003 | 2 s | 6 | PM mass concentrations and particle counts supported by the driver |
| Senseair S8/S88 | 4 s | 3 | CO₂ in ppm |
| SHT40 | 6 s | 2 | Temperature in °C and relative humidity in percent |
| SPL07-003 | 6 s | 2 | Pressure in hPa and altitude in metres |

Each sensor publishes on its own interval. A missed deadline produces at
most one event when the producer next runs. Missing sensors have no active
timer. [Sampling schedule](../main/sensor/ooa_sensor_producer.h) · [Periodic timer](../../../components/airgradient-common/include/periodic_timer.h)

PM, temperature, and humidity events carry uncorrected averages. Consumers
derive corrected copies when needed; the producer does not apply presentation
corrections to readings or gas compensation inputs.
[Raw and corrected display readings](display.md#raw-and-corrected-readings)

## Rolling Averages and Missing Readings

Each field keeps its most recent valid samples, up to the count in the table.
At publication, the producer averages only samples **younger than 60 seconds**
from acquisition. Each field uses its own count and can publish from its
first valid sample. A failed read adds nothing. An out-of-range or nonfinite
field leaves its own window intact, and valid fields from the same read still
contribute. The producer rounds CO₂, raw gas signals, and gas indices to the
nearest integer at publication. Half units round up. Other fields retain
their fractional averages.
[Measurement window](../main/sensor/ooa_measurement_window.h) · [Field validity](../../../components/airgradient-common/README.md#measurement-validity)

For example, if the only valid PM2.5 readings are 10 and 30 µg/m³ taken
40 seconds apart, the producer publishes 20 µg/m³. On the first scheduled
poll where the older reading is at least 60 seconds old, it publishes
30 µg/m³ if there have been no further valid readings. Once both expire,
the next poll publishes the field’s unavailable value. Expiry is evaluated
on the regular publication interval. [Producer tests](../tests/ooa_sensor_producer.tests.cpp)

## Gas Startup and Acquisition

When an SGP41 is present, the producer configures both gas-index algorithms
for 1 Hz with the requested learning offsets and starts conditioning before
launching the dedicated gas task. That task waits 10 s before its first read,
then reads at 1 Hz. It uses the latest raw SHT40 reading with both temperature
and humidity valid for compensation. Each valid raw gas signal
advances its own index algorithm. Raw values can reach consumers during
the initial roughly 45 s algorithm blackout. Each index stays unavailable
until its algorithm produces a nonzero value. Missed or invalid samples
can delay one index independently of the other.
[Gas sampler](../main/sensor/ooa_gas_sampler.cpp) · [Shared gas-index processor](../../../components/airgradient-sensors/README.md#gas-index-algorithm)

The sampler queues each timestamped read attempt. On its 1 s publication
interval, the producer drains the queue and emits one gas event with the
averages. Gas publication begins when the first attempt arrives. Subsequent
polls continue to evaluate sample age even if the gas task falls silent.
If the sampler fails to start or conditioning fails, the other sensors
continue on their own schedules. [Producer](../main/sensor/ooa_sensor_producer.cpp)

## Runtime Requests and Results

The producer exposes three nonblocking request methods. Each copies its values
into a four-entry FIFO queue. `true` means the request was queued; `false`
means the queue is unavailable or full, or the supplied settings are outside
the ranges above. Rejected requests produce no completion event. The producer
handles accepted commands sequentially on its sampling task.

| Request | Completion Event | Result Field |
|---|---|---|
| `request_co2_calibration()` | `Co2CalibrationDone` | `co2_cal_result` |
| `request_co2_abc_period(days)` | `Co2AbcPeriodDone` | `co2_abc_result` |
| `request_tvoc_nox_learning_offsets(tvoc, nox)` | `TvocNoxLearningOffsetDone` | `tvoc_nox_learning_offset_result` |

Completion events carry a `uint8_t` result: `0` is `Success`, `1` is
`Unsupported`, and `2` is `Failed`, matching the corresponding shared result
enums. An absent or incapable sensor reports `Unsupported`. Completion
delivery waits for space in the application event queue. The orchestrator
currently logs these results; UI and network request producers and result
presentation are not connected. Requests apply sensor settings without
persisting them.
[Events](../main/ooa_events.h) ·
[Result enums](../../../components/airgradient-sensors/services/sensor_manager.h) ·
[Settings update responsibility](settings.md#updating-settings)

### Manual CO₂ Calibration

The producer requests the sensor's default baseline calibration. S8 uses
400 ppm and requires five minutes in clean air beforehand; the product does
not perform that preparation wait.
[S8 calibration contract](../../../components/airgradient-sensors/README.md#s8-calibration-and-abc)

After the sensor accepts the command, the producer logs that calibration has
started and clears its CO₂ averaging window. It then waits five seconds
before each completion check, up to twelve checks. Sensor I/O adds to the
maximum 60 seconds of delays. Rejected commands and timeouts report `Failed`;
an acknowledgement reports `Success`. There is no separate progress event.

Calibration blocks the producer's sampling and command handling until it
finishes. The gas task continues acquiring independently, subject to its queue
capacity, and the orchestrator continues handling events and the watchdog.
After calibration, normal sampling resumes without mixing pre-calibration
CO₂ samples into the new average.

### Automatic Baseline Calibration

The producer maps product value `0` to the sensor interface's disabled value
`-1`; enabled periods pass through as days. S8 converts days to hours when
writing its ABC period. `Success` reports a successful setter call, without
an independent readback by the producer.

### TVOC/NOx Learning Changes

A learning request stops the gas task cooperatively and waits until it has
finished accessing the sensor. The sampler then stops measurement and discards
its queued samples. The producer clears all four gas averaging windows,
reconfigures both algorithms, restarts conditioning, and starts the gas task
again. The board's sensor initialization is not repeated.

`Success` means the new algorithms are configured, conditioning has started,
and the gas task was created. New reads still wait for the 10 s conditioning
period, and indices undergo the algorithm blackout again. This prevents old
queued readings and averages from being published under the new settings.
A restart failure reports `Failed` and leaves gas acquisition stopped; other
sensors continue and a later request can retry. A heater-stop failure is
logged, while the restart is still attempted.

## Queue Pressure

The gas queue holds six unread attempts. If it fills, the sampler logs and
drops the incoming attempt. If the application event queue fills, the producer
logs and drops the sensor publication; command completion events wait for
space. The averaging windows retain the accepted
samples for the next scheduled publication. [Gas sampler](../main/sensor/ooa_gas_sampler.cpp) · [Producer tests](../tests/ooa_sensor_producer.tests.cpp)

## Verification

[Producer tests](../tests/ooa_sensor_producer.tests.cpp) use fake sensors and
RTOS controls to cover startup settings without completion events, command
ordering and rejection, calibration success and timeout, ABC conversion,
cooperative gas stop/restart, stale-sample removal, and restart failures.
They also cover acquisition cadence, per-field averaging, and expiry.
[Host test commands](../README.md#build-and-test)

Host tests do not verify physical calibration accuracy or sensor command
acknowledgements. S8 manual calibration and ABC readback, and SGP41 runtime
restart and conditioning, require checks on the device.
