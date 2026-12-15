# airgradient-common

Shared measurement types, validation, air-quality helpers, and platform
abstractions used by components and products.

## Status

Implemented and used by shared components and product firmware. Pure data
transforms and selected RTOS behavior have native host coverage.

## Scope

Owns measurement representations and invalid sentinels, correction transforms,
air-quality classification and colors, RTOS wrappers, retained uptime, logging,
device-model selection, and small platform utilities.

Sensor acquisition belongs to `airgradient-sensors`. Products own scheduling,
which measurement view to display or transmit, persistence policy, and hardware
wiring. Keep new capability-specific services in their own components.

## Directory Layout

```text
components/airgradient-common/
  include/                    public types and platform interfaces
  tests/                      native transform and RTOS tests
  air_quality.cpp             classification and palette helpers
  measurement_corrections.cpp derived measurement views
  rtos.cpp                    firmware backend and host seams
  retained_uptime.cpp          session uptime across retained sleep
  common.cpp                  identity and platform helpers
  ag_i2c.cpp                  ESP-IDF I2C helpers
  Kconfig
```

## Public Includes

| Header | Responsibility |
|---|---|
| [`measures_types.h`](include/measures_types.h) | Measurement groups, units, sentinels, field validation |
| [`measurement_corrections.h`](include/measurement_corrections.h) | Correction configuration, validation, derived views |
| [`air_quality.h`](include/air_quality.h), [`rgb.h`](include/rgb.h) | Classification and unscaled colors |
| [`rtos.h`](include/rtos.h) | Timing, tasks, queues, notifications, synchronization |
| [`periodic_timer.h`](include/periodic_timer.h) | Periodic callbacks and the wait until each is due |
| [`retained_uptime.h`](include/retained_uptime.h) | Completed session uptime minutes |
| [`common.h`](include/common.h), [`ag_log.h`](include/ag_log.h) | Identity, formatting, reset, logging |
| [`device_model.h`](include/device_model.h) | Build-selected device model |
| [`ag_i2c.h`](include/ag_i2c.h) | Hardware-dependent I2C helpers |

Include the header for the capability needed; concrete hardware helpers are
not substitutes for product BSP ownership.

## Design

### Measurement Validity

`Measures`, `MeasuresBasic`, and `MeasuresAGo` compose field groups with default
invalid values. A default-constructed measurement is not a successful zero
reading. Validate each consumed field using its specific helper, such as
`is_temp_valid()` or `is_pm_25_valid()`. A combined `is_valid()` can reject a
group whose other fields remain usable.

Callers that average samples must keep separate valid-sample counts per field.
The shared types do not perform acquisition or averaging. See the
[sensor component](../airgradient-sensors/README.md) for those operations.

### Corrections and Air Quality

Correction transforms are pure functions that preserve their raw inputs. The
field-level APIs work with the measurement groups in any product's container.
Products own algorithm selection, settings persistence, and which consumers
receive raw or corrected data. See the
[correction interface](include/measurement_corrections.h) and
[Go's consumer policy](../../products/go/docs/measurement_corrections.md#consumer-ownership).

| API | Contract |
|---|---|
| `apply_pm25_correction()` | Returns corrected PM2.5 from `PMData`, raw ambient `TempHumData`, and a `Pm25Correction`. |
| `apply_temp_hum_corrections()` | Returns a `TempHumData` with temperature and humidity corrected and validated independently. |
| `apply_measurement_corrections()` | Wraps the field-level functions for `MeasuresAGo`; copies the input and replaces only PM2.5, temperature, and humidity. |

PM corrections use mass concentration or PM0.3 count as their calculation
input. Mass concentrations are in µg/m³; `pm_03_pc` is in particles per 0.1 L.

| PM Algorithm | Calculation |
|---|---|
| `None` | Preserve valid raw `pm_25`; ignore `use_epa2021`. |
| `Epa2021` | Apply the piecewise EPA formula to raw `pm_25`, using raw ambient humidity. |
| `CustomViaPm25Raw`, `FactoryCalibration` | Apply scale × raw `pm_25` + intercept; an exact raw zero remains zero. |
| `CustomViaPm03Count`, `FactoryCalibrationViaPm03Count` | Apply scale × raw `pm_03_pc` + intercept at every valid count, including zero and counts below 100. |
| `Pms5003Batch` | Calculate scale × raw `pm_03_pc` + intercept. Use that result below 31 µg/m³; at or above 31, use raw `pm_25`. |

`FactoryCalibration` retains its raw-PM2.5 meaning and persisted enum value.
`FactoryCalibrationViaPm03Count` selects the count-based calculation explicitly.
The two input units require different coefficients. Existing PM algorithm IDs
must not be renumbered.

The linear and batch PM algorithms can apply EPA after their first calculation
when `use_epa2021` is true. Finite negative PM results are floored at zero before
EPA and again after it. EPA preserves zero and uses raw humidity, independently
of humidity presentation correction. If humidity is unavailable, the entire
EPA-enabled correction falls back to the original raw PM2.5, rather than the
intermediate linear or batch result.

Temperature and humidity each support `None` and `Custom`. Custom uses
scale × raw + intercept, with temperature in Celsius and humidity in percent.
Unit conversion and presentation rounding belong to the caller.

Validate settings with `is_pm25_correction_valid()`,
`is_linear_correction_valid()`, or `are_measurement_corrections_valid()` before
accepting them. These helpers require known algorithms and finite scale and
intercept values, including for inactive coefficients. The transforms also
check their settings and inputs:

- Every PM algorithm requires finite, valid raw `pm_25`. Count algorithms also
  require finite, valid `pm_03_pc`. Missing counts produce `MeasuresInvalid::PM`,
  even when a batch or humidity fallback could otherwise return raw PM2.5.
  SPS30 leaves this count unavailable; see the
  [sensor field mapping](../airgradient-sensors/README.md#sps30-particle-count-mapping).
- Nonfinite intermediate or final PM results become `MeasuresInvalid::PM`
  before clamping or fallback can turn them into valid readings.
- Temperature and humidity use their own field validators. Invalid raw values,
  invalid settings, nonfinite results, or results outside the field's range
  produce that field's invalid sentinel. Humidity is not clamped into range.
- A failure in one corrected field does not invalidate the other fields.
  Unrelated fields in the `MeasuresAGo` wrapper remain unchanged.

The `air_quality` namespace provides pure, hardware-independent helpers:

| API | Contract |
|---|---|
| `pm25_to_us_aqi(float)` | PM2.5 to US AQI using the 2024 breakpoints; negative/NaN input returns `INVALID_AQI` |
| `us_aqi_to_category(int)` | Negative values are invalid; values above 500 remain hazardous |
| `co2_to_category(int)` | Uses `CO2Data::is_valid()`; categories are independent of the US AQI scale |
| `category_to_rgb(category)` | Unscaled 8-bit `Rgb` channels; invalid/unknown categories return black |

Brightness and indicator source selection belong to the product. For Go's
presentation, see the [LED service](../../products/go/docs/led_service.md).

### RTOS and Retained Time

Firmware timing calls use the default `FreeRTOS` implementation. Host tests
that call `RTOS::delay_ms()` or `RTOS::get_time_ms()` must install an instance
with `RTOS::set_instance()` and clear it before destroying the mock. Task
creation is a stub under `TEST_HOST`; host tests do not run firmware tasks.
Queue and timing seams are described in [`rtos.h`](include/rtos.h).

`RtosMutex` owns its underlying mutex; check `is_valid()` after construction.
Locking waits indefinitely on firmware. Host synchronization behavior is not
proof of task scheduling, interrupt safety, or hardware race freedom.

`RTOS::get_time_ms()` measures the current boot. Retained time uses the RTC
clock across deep sleep. `retained_uptime` keeps the session start in retained
memory and reports completed minutes, saturating at the `uint32_t` maximum.
Uninitialized state or a backward clock restarts the session. This is uptime,
not wall-clock time or persisted history across loss of the RTC domain.

### Periodic Callbacks

Give each independently scheduled operation a `PeriodicTimer`. Its owning task
calls `start(interval_ms, now_ms)` to schedule the first callback one interval
ahead. Pass monotonic milliseconds from `RTOS::get_time_ms()`. On wake, call
`run_if_due(now_ms)` on each timer. A late timer invokes its callback once in
the calling task and skips missed periods while preserving its original cadence.

After servicing the callbacks, sample the clock again and take the minimum
`remaining_ms(now_ms)` across the timers as the task's queue or notification
timeout. Zero means work is due now. Stopped timers return `UINT32_MAX`, so
the task can wait indefinitely when all timers are stopped. When converting
a positive wait to RTOS ticks, allow at least one tick so the task blocks.

## Usage

```cpp
MeasuresBasic measures{};
// Acquisition fills whichever fields are available.
if (measures.temp_hum_a.is_temp_valid()) {
    consume_temperature(measures.temp_hum_a.temperature);
}
```

## Configuration

The `AG_DEVICE_MODEL` Kconfig choice selects one model for shared endpoint and
model behavior. Product defaults should select the intended member.

| Symbol | Default | Purpose |
|---|---|---|
| `CONFIG_AG_DEVICE_MODEL_ONE_OPEN_AIR` | `y` | One / Open Air model |
| `CONFIG_AG_DEVICE_MODEL_MAX` | `n` | Max model |
| `CONFIG_AG_DEVICE_MODEL_GO` | `n` | Go model |

## Dependencies

Firmware uses ESP-IDF FreeRTOS, timers, system and heap services, application
metadata, drivers, and RTC support. Pure measurement headers and selected
implementations compile with `TEST_HOST`; I2C hardware helpers require ESP-IDF.
See [`CMakeLists.txt`](CMakeLists.txt) for the build boundary.

## Tests

Run through the [host-test workflow](../../tests/README.md). Component tests
cover [air quality](tests/air_quality.tests.cpp),
[corrections](tests/measurement_corrections.tests.cpp),
[periodic callbacks](tests/periodic_timer.tests.cpp), and
[RTOS/retained uptime](tests/rtos.tests.cpp). Hardware-dependent utilities and
actual FreeRTOS scheduling require firmware or hardware verification.

Correction tests check numerical reference values, EPA and batch boundaries,
count units, missing-input fallbacks, independent field validity, nonfinite
coefficients and arithmetic overflow, raw-data preservation, and agreement
between the field-level APIs and the `MeasuresAGo` wrapper. They verify the
transforms, not the physical accuracy of supplied calibration coefficients.
