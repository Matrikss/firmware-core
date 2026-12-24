#include "go_fast_path.h"

#include "ag_log.h"
#include "common.h"
#include "go_ble.h"
#include "go_ble_advertisement.h"
#include "go_display_chart.h"
#include "go_runtime_policy.h"
#include "go_storage.h"
#include "go_type_helpers.hpp"
#include "gps/gps_driver.h"
#include "led/go_led.h"
#include "measurement_corrections.h"
#include "rtos.h"
#include "services/sensor_manager.h"
#include "services/wifi_manager.h"

#include <algorithm>
#include <cstring>
#include <ctime>

namespace {
constexpr const char *TAG = "fast_path";
constexpr uint32_t WIFI_RECOVERY_SCAN_TIMEOUT_MS = 10000;
constexpr uint32_t POWER_POLL_MS = 20;
// Offline SGP41 acquisition timing belongs to Go.
static constexpr uint32_t FAST_PATH_GAS_CONDITIONING_MS = 10000;
static constexpr uint32_t FAST_PATH_GAS_SAMPLE_INTERVAL_MS = 500;
static constexpr uint32_t FAST_PATH_LIGHT_SLEEP_MIN_MS = 1000;
// Leave room for waking and issuing the raw command before conditioning expires.
static constexpr uint32_t FAST_PATH_GAS_WAKE_MARGIN_MS = 100;
static constexpr uint32_t FAST_PATH_BLE_ADVERTISING_INTERVAL_US = 50000;

WifiScanBand saved_network_scan_band(WifiManager &manager) {
  WifiSavedNetwork saved[WIFI_MAX_SAVED_NETWORKS];
  const uint8_t count = manager.list_saved_networks(saved, WIFI_MAX_SAVED_NETWORKS);
  bool has_2g = false;
  bool has_5g = false;
  for (uint8_t i = 0; i < count; ++i) {
    switch (saved[i].last_band) {
    case WifiBand::Ghz2_4:
      has_2g = true;
      break;
    case WifiBand::Ghz5:
      has_5g = true;
      break;
    default:
      return WifiScanBand::Both;
    }
  }
  if (has_2g == has_5g) {
    return WifiScanBand::Both;
  }
  return has_2g ? WifiScanBand::Ghz2_4 : WifiScanBand::Ghz5;
}

enum class Phase { Prepare, Probe, Gas, WarmPM, Measure, Store, Refresh, Decide, Done };
} // namespace

MeasuresAGo GoFastPath::measures_to_ago(const Measures &m) {
  MeasuresAGo ago{};
  ago.temp_hum_a = m.temp_hum_a;
  ago.pm_a = m.pm_a;
  ago.co2 = m.co2;
  ago.tvoc_nox = m.tvoc_nox;
  ago.power = m.power;
  ago.pressure = m.pressure;
  return ago;
}

DisplayValues GoFastPath::build_fast_path_display(const MeasuresAGo &measures,
                                                  const PowerSnapshot &bms,
                                                  const GoSettings &settings, bool wifi_fallback,
                                                  int64_t utc_seconds) {
  const MeasuresAGo corrected = apply_measurement_corrections(
      measures, effective_measurement_corrections(settings, TrackingState::Idle, wifi_fallback));
  DisplayValues v{};

  if (corrected.co2.is_valid()) {
    v.home.readings.co2_ppm = corrected.co2.co2;
  }
  if (corrected.pm_a.is_pm_25_valid()) {
    v.home.readings.pm25_ugm3 = corrected.pm_a.pm_25;
  }
  if (corrected.temp_hum_a.is_temp_valid()) {
    v.home.readings.temperature_c = corrected.temp_hum_a.temperature;
  }
  if (corrected.temp_hum_a.is_hum_valid()) {
    v.home.readings.humidity_pct = corrected.temp_hum_a.humidity;
  }
  if (corrected.tvoc_nox.is_tvoc_index_valid()) {
    v.home.readings.tvoc_index = corrected.tvoc_nox.tvoc_index;
  }
  if (corrected.tvoc_nox.is_nox_index_valid()) {
    v.home.readings.nox_index = corrected.tvoc_nox.nox_index;
  }
  if (corrected.pressure.is_pressure_valid()) {
    v.home.readings.pressure_hpa = corrected.pressure.pressure;
  }
  if (corrected.pressure.is_altitude_valid()) {
    v.home.readings.altitude_m = corrected.pressure.altitude;
  }

  if (bms.battery_percentage >= 0.0f) {
    v.header.battery.pct = static_cast<uint8_t>(bms.battery_percentage);
  }
  v.header.battery.is_charging = is_bms_charging(bms.charging_status);
  v.header.battery.is_plugged_in =
      bms_power_source_has_external_input(bms.charger_status.power_source);

  v.header.locked = true;
  v.header.datetime_valid = is_utc_time_valid(utc_seconds);
  v.header.logging_active = settings.log_measurements;
  v.screen = Screen::Home;

  v.preferences.use_fahrenheit = settings.use_fahrenheit;
  v.preferences.use_feet = settings.use_feet;
  v.preferences.pm_use_usaqi = settings.pm_use_usaqi;
  v.home.pinned_chart = settings.pinned_chart;
  v.home.show_temp_hum = display_temp_hum_for_interval(settings.active_measure_interval_seconds());
  v.home.display_off = false;

  return v;
}

// The only awake waits are the scan window and short gaps between sensor calls.
void GoFastPath::wait_awake(uint64_t until_ms) {
  while (!_button && (!_scan || !_scan_done)) {
    const auto now = RTOS::get_time_ms();
    if (now >= until_ms) {
      break;
    }
    const auto remaining = static_cast<uint32_t>(until_ms - now);
    if (remaining <= POWER_POLL_MS) {
      // End on the final delay instead of spinning on a sub-tick remainder.
      RTOS::delay_ms(remaining);
      break;
    }
    RTOS::delay_ms(POWER_POLL_MS);
  }
}

void GoFastPath::start_scan() {
  auto &manager = _board.wifi_manager();
  if (!manager.has_saved_networks()) {
    return;
  }
  _scan = &manager;
  if (manager.initialize() != WifiStatus::Ok || manager.set_mode(WifiMode::Sta) != WifiStatus::Ok) {
    return;
  }
  WifiScanConfig config;
  config.band = saved_network_scan_band(manager);
  manager.set_on_scan_complete([this, &manager](const WifiScanEntry *results, uint16_t count) {
    if (!_scan_done) {
      manager.select_saved_network(results, count, _ssid);
      _scan_done = true; // Publish the SSID to the main task.
    }
  });
  const auto started = RTOS::get_time_ms();
  if (manager.start_scan(config) == WifiStatus::Ok) {
    _scan_deadline_ms = started + WIFI_RECOVERY_SCAN_TIMEOUT_MS;
  }
}

void GoFastPath::finish_scan(uint64_t until_ms) {
  if (!_scan) {
    return;
  }
  wait_awake(std::min(until_ms, _scan_deadline_ms));
  if (_scan->set_mode(WifiMode::Off) != WifiStatus::Ok) {
    AG_LOGW(TAG, "Wi-Fi stop failed");
  }
  _scan->set_on_scan_complete(nullptr);
  _scan = nullptr;
}

void GoFastPath::probe_gps(Result &result, const GoSettings &settings) {
  const auto interval_ms = static_cast<uint32_t>(settings.idle_interval_seconds) * 1000;
  if (_button || interval_ms == 0 || result.gps_wake_deadline_ms > RTOS::get_retained_time_ms()) {
    return;
  }
  auto &gps = _board.gps_driver();
  if (!gps.connect(GpsDriver::MODULE_DEFAULT_BAUD, &_button)) {
    return;
  }
  if (!_button && gps.request_sleep(interval_ms)) {
    result.gps_wake_deadline_ms = RTOS::get_retained_time_ms() + interval_ms;
  }
  gps.end();
}

void GoFastPath::wait_until(uint64_t until_ms, bool allow_sleep) {
  finish_scan(until_ms);
  const auto now = RTOS::get_time_ms();
  if (_button || now >= until_ms) {
    return;
  }
  if (!allow_sleep) {
    wait_awake(until_ms);
  } else if (_board.power().enter_light_sleep(static_cast<uint32_t>(until_ms - now), true)) {
    // EXT1 remembers a tap even when Power was released before the CPU woke.
    _button = true;
  }
}

TVOCNOxData GoFastPath::sample_gas(SensorManager &sm) {
  TVOCNOxData gas{};
  const auto end = RTOS::get_time_ms() + FAST_PATH_GAS_CONDITIONING_MS;
  if (!sm.start_tvoc_nox_conditioning()) {
    return gas;
  }
  wait_until(end - FAST_PATH_GAS_WAKE_MARGIN_MS, true);
  TVOCNOxData discard{};
  if (!_button && RTOS::get_time_ms() < end && sm.read_tvoc_nox_raw(discard)) {
    wait_awake(RTOS::get_time_ms() + FAST_PATH_GAS_SAMPLE_INTERVAL_MS);
    if (!_button) {
      (void)sm.read_tvoc_nox_raw(gas);
    }
  }
  if (!sm.stop_tvoc_nox_measurement()) {
    AG_LOGW(TAG, "Gas heater shutdown failed, retrying");
    if (!sm.stop_tvoc_nox_measurement()) {
      AG_LOGE(TAG, "Gas heater shutdown retry failed");
    }
  }
  return gas;
}

void GoFastPath::store(Result &result, const GoSettings &settings) {
  const auto &ago = result.measures;
  StorageService &stor = _board.storage();
  stor.cache_measurement(ago);
  stor.backup_cache();

  _power_snapshot = _board.power().poll_bms();
  if (!_button && settings.log_measurements) {
    const bool resumed = result.measurement_log_sequence == 0 ||
                         stor.resume_measurements(result.measurement_log_sequence);
    MeasurementLogRecord record{};
    record.timestamp = time(nullptr);
    record.sensors = ago;
    record.battery_percentage = _power_snapshot.battery_percentage;
    if (!resumed || (!_button && !stor.append_measurement(record))) {
      AG_LOGE(TAG, "fast-path measurement log append failed");
    }
    if (!stor.close_measurements()) {
      AG_LOGE(TAG, "fast-path measurement log sync failed");
    }
    if (resumed) {
      result.measurement_log_sequence = stor.current_measurement_log();
    }
  }
}

void GoFastPath::refresh(Result &result, const GoSettings &settings, bool broadcast_allowed) {
  auto &disp = _board.display();
  const auto &ago = result.measures;
  const auto &power_snapshot = _power_snapshot;
  DisplayValues values =
      build_fast_path_display(ago, power_snapshot, settings, settings.wifi_enabled, time(nullptr));
  values.header.connectivity.wifi_enabled = settings.wifi_enabled;
  values.header.connectivity.wifi_connected = false;
  if (power_snapshot.ship_mode_request == ShipModeRequest::OverTemperature ||
      power_snapshot.ship_mode_request == ShipModeRequest::UnderTemperature) {
    values.screen = power_snapshot.ship_mode_request == ShipModeRequest::UnderTemperature
                        ? Screen::ShutdownTemperatureLow
                        : Screen::ShutdownTemperature;
    disp.init(values);
    result.outcome = Result::Outcome::Shutdown;
    return;
  }
  if (_button) {
    return;
  }
  // Sensor-event contract: the back LED shows the selected indicator for the
  // completed reading. The controller retains it through the following sleep.
  update_back_led_indicator(settings, ago);
  // Rendering is synchronous even when panel refresh is deferred. Keep the
  // sample buffer alive through init() and the saved display snapshot.
  float chart_samples[DISPLAY_CHART_BUF_SIZE]{};
  if (values.chart_metric() != Metric::None) {
    MeasuresAGo cache[DISPLAY_CHART_BUF_SIZE];
    const uint16_t count = _board.storage().read_cache(cache, DISPLAY_CHART_BUF_SIZE);
    const auto corrections =
        effective_measurement_corrections(settings, TrackingState::Idle, settings.wifi_enabled);
    for (uint16_t i = 0; i < count; ++i) {
      cache[i] = apply_measurement_corrections(cache[i], corrections);
    }
    populate_display_chart(values.home.chart, values.chart_metric(), cache,
                           static_cast<uint8_t>(count), chart_samples);
  }
  // Broadcast raw measurements, matching Portable BLE, while the
  // synchronous display refresh runs.
  AgBleServer *broadcast = nullptr;
  if (broadcast_allowed && !_button && power_snapshot.ship_mode_request == ShipModeRequest::None) {
    MeasuresAGo advertised = ago;
    advertised.power.battery_percentage = power_snapshot.battery_percentage;
    const auto payload =
        GoBleAdvertisement::manufacturer_data(GoBleAdvertisement::encode(advertised));
    broadcast = &_board.ble_server();
    if (!broadcast->init("") ||
        !broadcast->set_service_list_broadcast(GoBleAdvertisement::SERVICE_UUID, payload.data(),
                                               payload.size()) ||
        !broadcast->set_advertising_interval(FAST_PATH_BLE_ADVERTISING_INTERVAL_US) ||
        !broadcast->start_advertising()) {
      AG_LOGW(TAG, "fast-path: BLE broadcast setup failed");
      broadcast->deinit();
      broadcast = nullptr;
    }
  }

  if (!_button) {
    result.handoff.display_painted = disp.init(values);
  }

  if (broadcast != nullptr) {
    if (!broadcast->stop_advertising()) {
      AG_LOGW(TAG, "fast-path: BLE broadcast stop failed");
    }
    broadcast->deinit();
  }
}

// Interactive `Orchestrator::update_back_led_indicator()` equivalent for the
// sleep-broadcast wake cycle: apply the persisted indicator selection to the
// completed reading and load the persisted brightness without an extra
// render, mirroring the timer-wake boot restore. The controller keeps the
// color while the device sleeps.
void GoFastPath::update_back_led_indicator(const GoSettings &settings,
                                           const MeasuresAGo &measures) {
  LedService &led = _board.led_service();
  if (!led.init(/*preserve_output=*/true) || !led.start()) {
    AG_LOGW(TAG, "fast-path: back LED service unavailable");
    return;
  }
  led.back_restore_brightness(settings.back_led_brightness);
  switch (settings.back_led_indicator) {
  case BackLedIndicator::Aqi:
    if (measures.pm_a.is_pm_25_valid()) {
      led.back_update_aqi(measures.pm_a.pm_25);
    } else {
      led.back_clear_aqi();
    }
    return;
  case BackLedIndicator::Co2:
    if (measures.co2.is_valid()) {
      led.back_update_co2(measures.co2.co2);
    } else {
      led.back_off();
    }
    return;
  }
}

void GoFastPath::Result::unlock(const RtcDisplaySnapshot *snapshot) {
  outcome = Outcome::Promote;
  sensors_warm = false;
  handoff.initial_lock_state = LockState::Unlocked;
  handoff.suppress_wake_press = true;
  handoff.display_snapshot = snapshot;
}

void GoFastPath::paint_unlocked(Result &result) {
  // A complete sample may already be on the panel. Never initialize its worker twice.
  const auto settings = _board.load_settings();
  auto home = build_fast_path_display(result.measures, _power_snapshot, settings,
                                      settings.wifi_enabled, time(nullptr));
  home.header.locked = false;
  home.header.connectivity.wifi_enabled = settings.wifi_enabled;
  home.snackbar_text = "Unlocked";
  auto &display = _board.display();
  result.handoff.display_painted =
      result.handoff.display_painted ? display.update(home, true) : display.init(home, true);
}

GoFastPath::Result GoFastPath::run(const RtcAppState &state, uint32_t boot_ms,
                                   const RtcDisplaySnapshot *snapshot) {
  Result result{};
  result.measurement_log_sequence = state.measurement_log_sequence;
  result.outcome = Result::Outcome::Promote;
  result.handoff.initial_lock_state = LockState::Locked;
  const auto settings = _board.load_settings();
  const bool gps_active = settings.onboarding_done && GoRuntimePolicy{settings}.gps_active();
  const bool probe = settings.onboarding_done && !gps_active;
  result.gps_wake_deadline_ms = gps_active ? 0 : state.gps_wake_deadline_ms;
  auto &power = _board.power();
  SensorManager *sm = nullptr;
  TVOCNOxData gas{};
  uint64_t pm_ready_ms = 0;
  bool pm_sleep_attempted = false;
  bool deep_sleep = false;
  bool wifi_found = false;
  const auto decide = [&] {
    const auto awake_ms = static_cast<uint32_t>(RTOS::get_time_ms()) - boot_ms;
    return power.decide_sleep(settings, LockState::Locked, TrackingState::Idle, awake_ms,
                              settings.wifi_enabled);
  };
  const auto sleep_pm = [&] {
    pm_sleep_attempted = true;
    if (!sm->pm_sleep()) {
      AG_LOGW(TAG, "PM sleep failed; next cycle requires full preparation");
    }
  };

  Phase phase = Phase::Prepare;
  while (phase != Phase::Done) {
    // A completed sample always reaches the battery safety check.
    if (_button && phase != Phase::Store && phase != Phase::Refresh) {
      break;
    }
    switch (phase) {
    case Phase::Prepare: {
      if (settings.wifi_enabled) {
        start_scan();
      }
      if (!_button) {
        power.set_pm_power(true);
        const bool warm = state.has_flag(RtcAppFlag::SensorsWarm);
        sm = &_board.sensors(warm);
        pm_ready_ms = warm ? 0 : RTOS::get_time_ms() + CONFIG_SENSOR_WARMUP_DURATION_MS;
      }
      phase = Phase::Probe;
      break;
    }
    case Phase::Probe:
      if (probe) {
        probe_gps(result, settings);
      }
      phase = Phase::Gas;
      break;
    case Phase::Gas:
      gas = sample_gas(*sm);
      phase = Phase::WarmPM;
      break;
    case Phase::WarmPM: {
      const auto now = RTOS::get_time_ms();
      if (now < pm_ready_ms) {
        wait_until(pm_ready_ms, pm_ready_ms - now >= FAST_PATH_LIGHT_SLEEP_MIN_MS);
      }
      phase = Phase::Measure;
      break;
    }
    case Phase::Measure: {
      auto measures = sm->start_measures(1, SensorGroup::PM | SensorGroup::Other);
      measures.tvoc_nox = gas;
      result.measures = measures_to_ago(measures);
      result.handoff.measurement_completed = true;
      result.handoff.measurement_started_ms = boot_ms;
      const auto &ago = result.measures;
      AG_LOGI(TAG,
              "fast-path: temp=%.1f hum=%.1f pm25=%.1f co2=%d tvoc=%d nox=%d "
              "tvoc_raw=%d nox_raw=%d pres=%.1f",
              ago.temp_hum_a.temperature, ago.temp_hum_a.humidity, ago.pm_a.pm_25, ago.co2.co2,
              ago.tvoc_nox.tvoc_index, ago.tvoc_nox.nox_index, ago.tvoc_nox.tvoc_raw,
              ago.tvoc_nox.nox_raw, ago.pressure.pressure);

      finish_scan(0);
      wifi_found = _scan_done && _ssid[0] != 0;
      const auto preliminary = decide();
      deep_sleep = !wifi_found && preliminary.type == PowerService::SleepType::Deep;
      if (!_button && deep_sleep && !power.should_hold_pm_sensor(preliminary.duration_ms)) {
        sleep_pm();
      }
      phase = Phase::Store;
      break;
    }
    case Phase::Store:
      store(result, settings);
      phase = Phase::Refresh;
      break;
    case Phase::Refresh:
      refresh(result, settings, deep_sleep);
      phase = result.outcome == Result::Outcome::Shutdown ? Phase::Done : Phase::Decide;
      break;
    case Phase::Decide: {
      auto decision = decide();
      if (!wifi_found && decision.type == PowerService::SleepType::Deep) {
        if (probe && result.gps_wake_deadline_ms <= RTOS::get_retained_time_ms()) {
          probe_gps(result, settings);
          decision = decide();
        }
        if (!_button && decision.type == PowerService::SleepType::Deep) {
          result.sensors_warm =
              !pm_sleep_attempted && power.should_hold_pm_sensor(decision.duration_ms);
          if (!result.sensors_warm && !pm_sleep_attempted) {
            sleep_pm();
          }
          result.outcome = Result::Outcome::Sleep;
          result.sleep_duration_ms = decision.duration_ms;
        }
      }
      phase = Phase::Done;
      break;
    }
    case Phase::Done:
      break;
    }
  }
  finish_scan(0);
  if (_scan_done && _ssid[0]) {
    result.handoff.wifi_state = BootWifiState::NetworkFound;
    std::memcpy(result.handoff.wifi_ssid, _ssid, sizeof(_ssid));
  }
  if (_button && result.outcome != Result::Outcome::Shutdown) {
    result.unlock(snapshot);
  }
  return result;
}
