#pragma once

#include "go_board.h"
#include "go_display.h"
#include "go_power.h"
#include "go_types.h"

class GoApp {
public:
  explicit GoApp(GoBoard &board);

  /// Main entry point.  Selects boot path and runs.
  /// Never returns on target.
  void run();

private:
  // --- Boot paths ---
  bool detect_charging_only_boot(BmsStatus &status, bool requested = false);
  void run_charging_only(const BmsStatus &initial_status);
  void run_fast_path(const RtcAppState &state);
  void run_button_wake_path(const RtcAppState &state);
  void run_interactive(WakeCause cause, RtcAppState boot_state, BootHandoff handoff);

  /// Dedicated factory fuel-gauge learning path. Entered from run() before
  /// select_boot_path() when a learning run is armed/resumed. Brings up the
  /// core, constructs FgLearningRunner, and hands off. Never returns on target.
  void run_factory_learning_path(const RtcAppState &state);

  /// Try BMS initialization twice to recover transient communication failures.
  bool init_bms_with_retry();
  bool prepare_gps_for_sleep(RtcAppState &state);

  GoBoard &_board;

#ifdef TEST_HOST
  friend class GoAppTestAccess;
#endif
};

// ---------------------------------------------------------------------------
// Boot path selection
// ---------------------------------------------------------------------------

enum class BootPath { FastPath, ButtonWake, Interactive, ChargingOnly };

BootPath select_boot_path(WakeCause cause, const RtcAppState &state, bool charging_only_eligible);

// ---------------------------------------------------------------------------
// Pure utility functions
// ---------------------------------------------------------------------------

/// Build DisplayValues for button-wake early paint (snapshot-based).
DisplayValues build_wake_values(const RtcDisplaySnapshot &snapshot, bool snapshot_valid,
                                int64_t utc_seconds = 0);

/// Build DisplayValues for the cold-boot splash (Screen::Info, "Booting...").
/// Used when Interactive boot has no snapshot and no fast-path measurement.
DisplayValues build_boot_splash_values(LockState lock_state);

/// Splash text. Kept in sync with the UIManager seed via show_info().
inline constexpr const char *BOOT_SPLASH_TEXT = "Getting Ready";
