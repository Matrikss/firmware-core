#pragma once

#include "go_board.h"
#include "go_display.h"
#include "go_power.h"
#include "go_settings.h"
#include "measures_types.h"

#include <atomic>

/// Runs synchronously on the main task until sleep, shutdown or promotion.
class GoFastPath {
public:
  struct Result {
    enum class Outcome { Sleep, Promote, Shutdown };
    Outcome outcome;
    BootHandoff handoff;
    MeasuresAGo measures;
    uint32_t measurement_log_sequence;
    uint32_t sleep_duration_ms;    ///< Valid when outcome == Sleep
    bool sensors_warm;             ///< RTC persistence before sleep
    uint64_t gps_wake_deadline_ms; ///< Updated by either inactive GPS sleep request

    void unlock(const RtcDisplaySnapshot *snapshot);
  };

  GoFastPath(GoBoard &board, volatile bool &button) : _board(board), _button(button) {}

  /// boot_ms includes board setup time in the measurement and sleep schedule.
  Result run(const RtcAppState &state, uint32_t boot_ms, const RtcDisplaySnapshot *snapshot);
  void paint_unlocked(Result &result);

private:
  GoBoard &_board;
  volatile bool &_button;
  WifiManager *_scan = nullptr;
  uint64_t _scan_deadline_ms = 0;
  std::atomic<bool> _scan_done{false};
  char _ssid[33]{};
  PowerSnapshot _power_snapshot{};

  static MeasuresAGo measures_to_ago(const Measures &m);
  static DisplayValues build_fast_path_display(const MeasuresAGo &measures,
                                               const PowerSnapshot &bms, const GoSettings &settings,
                                               bool wifi_fallback, int64_t utc_seconds);

  void wait_awake(uint64_t until_ms);
  void start_scan();
  void finish_scan(uint64_t until_ms);
  void probe_gps(Result &result, const GoSettings &settings);
  void wait_until(uint64_t until_ms, bool allow_sleep);
  TVOCNOxData sample_gas(SensorManager &sm);
  void store(Result &result, const GoSettings &settings);
  void refresh(Result &result, const GoSettings &settings, bool broadcast_allowed);
  void update_back_led_indicator(const GoSettings &settings, const MeasuresAGo &measures);

#ifdef TEST_HOST
  friend class GoFastPathTestAccess;
#endif
};
