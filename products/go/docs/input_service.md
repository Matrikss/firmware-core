# Input Service

An RTOS worker turns CAP1203 touch-pad and physical-button activity into typed
`InputPress` events for the orchestrator. Board configuration selects the touch
channels and either native interrupts or expander polling.

## Files

| File | Purpose |
|---|---|
| [go_input.h](../main/go_input.h) | `GoInputConfig`, `InputService`, gesture state |
| [go_input.cpp](../main/go_input.cpp) | Interrupts, polling, gestures, health checks |
| [board_config.h](../main/board_config.h) | Per-board sensitivity and pad thresholds |
| [go_hardware_board.cpp](../main/go_hardware_board.cpp) | Channel mapping and CAP1203 configuration |

## Dependencies

| Dependency | Source | Usage |
|---|---|---|
| `CapTouchSensor` | [airgradient-touch](../../../components/airgradient-touch/README.md) | Read pad and noise flags, acknowledge interrupts, reinitialize the controller |
| `gpio::Hal` | `airgradient-gpio` | Native button interrupts and selected touch-INT backend |
| `RTOS` | `airgradient-common` | Worker, queues, timing, stop handshake |
| `go_events.h` | product | `InputPress` event and payload |

## Public API

`InputService::Config` aliases `GoInputConfig`. Both interactive boot paths use
`GoHardwareBoard::input_config()`; dependencies and borrowed GPIO backends must
outlive the service.

| Method | Behavior |
|---|---|
| `start()` | Create the worker and register native interrupt handlers |
| `stop()` | Join the worker and remove its interrupt handlers |
| `pause()` / `resume()` | Suppress or resume event posting |

### Board Configuration

| Setting | V1 | V2 |
|---|---|---|
| Touch INT | GPIO1, falling-edge interrupt | TCA6408A P4, polled every 20 ms |
| `touch_gpio` | `nullptr` (native backend) | Borrowed expander HAL |
| `delta_sense` (gain) | `1` (64×) | `4` (8×) |
| Select (`TouchEnter`) channel and threshold | CH1, 64 | CH3, 20 |
| Up channel and threshold | CH2, 64 | CH1, 28 |
| Down channel and threshold | CH3, 64 | CH2, 25 |
| Physical buttons | Power GPIO5, Boot GPIO28 | Same as V1 |

`V1_TOUCH_TUNING` and `V2_TOUCH_TUNING` specify one gain for all three pads
and a detection threshold in delta counts for each pad. Thresholds follow
the Select, Up, Down order. `new_touch_sensor()` maps them to physical
channels using `input_config()`.

`touch_poll_ms = 0` selects interrupts. A nonzero value caps the worker's
queue wait and enables touch-INT level reads in task context. V2 requires
`init_buses()` before starting input. It registers no expander interrupt
handler; physical buttons continue to use native interrupts on both boards.

### Timing Defaults

| Field | Default | Purpose |
|---|---|---|
| `debounce_ms` | `500` | Debounce directional touches and physical-button presses |
| `long_press_ms` | `2000` | Physical-button long press |
| `touch_long_press_ms` | `1000` | Select long press |
| `touch_double_tap_window_ms` | `100` | Select double-tap window |
| `touch_watchdog_ms` | `5000` | INT health checks and release checks after retry exhaustion |
| `suppress_button_wake` | `false` | Discard the wake press of the Power button |

See [GoInputConfig](../main/go_input.h) for pin, channel, and worker settings.

## Behavior

### Touch Processing

V1's interrupt handler queues a notification. V2 processes touch when the
polled INT level is LOW. On both boards the worker reads the latched state
and acknowledges the interrupt in task context. It discards samples from
noisy channels, so a noisy Select sample still allows a clean Up or Down
event. The worker skips manual recalibration on noise to avoid recalibrating
a pad under a finger.

Only Up and Down have hardware repeat enabled. They emit debounced
`ShortPress` events. Select uses separate gesture timers.

### Select Gestures

The latched state can still show a press after the finger lifts. When Select
is involved, the worker checks the settled state after acknowledgement.
Only a clean press starts the hold timer.

- The worker buffers a tap on release. If no second press starts within
  100 ms, it emits `ShortPress`.
- A second press starting within that window qualifies for `DoublePress`
  on release. Holding the second press can still produce a long press.
- At one second the worker checks whether Select is still pressed. A clean
  hold emits one `LongPress` and consumes any buffered tap. Release is silent.
  A clean release on the first check recovers a missed release interrupt
  using the usual single- or double-tap rules.

### Uncertain Select Readings

A failed I2C read, failed acknowledgement, or noise on Select leaves its
state unknown. The worker never substitutes a latched press for a failed
settled read. If acknowledgement failed, it must succeed before the worker
can use a fresh reading.

If a gesture is active or a latched press needs confirmation, the worker
schedules up to three retries 70 ms apart. The queue wait tracks the next
retry even when the hold deadline has passed. A clean interrupt can resolve
the state sooner. The 20 ms V2 polling cycle does not consume retries early.

| Result | Action |
|---|---|
| Clean reading before the hold deadline | Continue the gesture or process the release normally |
| Still pressed at or after the deadline | Emit `LongPress` once |
| Released after uncertainty spans the deadline | Discard the gesture and any buffered tap because the release time is unknown |
| All three retries fail | Discard the gesture and any buffered tap, then wait for a clean release |

After a long press or cancellation, only a clean release allows a new
gesture. If the release interrupt is lost after retry exhaustion, the worker
checks again at the watchdog interval.

### Physical Buttons

Both buttons are active-low and use interrupts on both edges. The worker reads
the current level: press arms a timer, release emits `ShortPress`, and a held
button emits `LongPress` at the threshold without another event on release.
Power GPIO5 also connects to charger `/QON`; see
[Power Management](power_management.md) for shutdown and hold-to-restart behavior.

### Touch Recovery

Both boards enable [maximum-duration recalibration](../../../components/airgradient-touch/README.md#cap1203-maximum-duration-recalibration).
The CAP1203 recalibrates a continuously active pad after about 5.6 seconds.
This limits repeats from a stuck touch. Holding Up or Down can therefore
stop scrolling until the user lifts their finger and presses again.

Separately, the worker checks INT every five seconds through the selected
GPIO backend. If INT is LOW, it clears the CAP1203 latch and checks again.
If INT stays LOW, it reinitializes the controller. V2 reads INT through
the I2C expander.

### Sleep and Wake

`start()` and `stop()` do not change CAP1203 power mode. Touch remains active
in ESP sleep but is not a wake source. Interactive boot initializes CAP1203
and clears stale interrupts. The timer-wake fast path leaves it alone.

On a [timer unlock](hardware_init.md#button-detection-during-fast-path),
Go removes the temporary Power ISR before starting `InputService`. Input
events can queue while interactive boot waits for the display to finish.

Button wake and timer unlock both enable one-shot Power press suppression
for 500 ms after interrupt setup. A suppressed press arms no long-press timer, so its
release also emits no event. Expiry prevents a stale flag from swallowing a
later press. Touch events are never suppressed by this flag.

## Edge Cases / Errors

- If the initial CAP1203 read fails, the worker still attempts to clear INT.
  It emits no event from that sample and retries an active Select gesture.
- A failed expander level read does not count as an asserted touch interrupt.
- Event posting is nonblocking; a full queue drops the event.
- `pause()` suppresses event delivery while the worker continues processing.

## Verification

[Host tests](../tests/go_input.tests.cpp) cover both channel mappings, gesture
timing, polling, wake suppression, and touch recovery with mocked hardware.
They exercise noisy and failed reads around the hold deadline, cancellation
during a second tap, and missed releases after retry exhaustion. See the
[host-test workflow](../../../tests/README.md). Physical sensitivity,
prolonged-contact recalibration, interrupt wiring, and expander timing
require device verification.
