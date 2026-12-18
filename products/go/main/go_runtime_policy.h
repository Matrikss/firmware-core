#pragma once

#include "go_settings.h"

// A retained station stays connected while BLE owns network services.
struct GoRuntimePolicy {
  static constexpr int TEMP_HUM_CORRECTION_BYPASS_MIN_SECONDS = 300;

  const GoSettings &settings;
  TrackingState tracking = TrackingState::Idle;
  bool wifi_fallback = false;
  bool wifi_connected = false;

  bool tracking_active() const { return tracking != TrackingState::Idle; }
  // Tracking and connected Wi-Fi share the configured Tracking Interval.
  // Zero means only the regular Idle schedule is active.
  int live_interval_seconds() const {
    const bool live = tracking_active() || (wifi_connected && !wifi_fallback);
    return live ? settings.tracking_interval_seconds : 0;
  }
  int interval_seconds() const {
    const int live = live_interval_seconds();
    return live ? live : settings.idle_interval_seconds;
  }
  bool gps_active() const {
    return settings.gps_mode == GpsMode::OnWhenTracking && tracking_active();
  }
  bool wifi_allowed() const { return settings.wifi_enabled && !tracking_active(); }
  bool sleep_allowed() const {
    return !tracking_active() && (!settings.wifi_enabled || wifi_fallback);
  }
  bool bypass_temp_hum_corrections() const {
    return sleep_allowed() &&
           settings.idle_interval_seconds >= TEMP_HUM_CORRECTION_BYPASS_MIN_SECONDS;
  }
};
