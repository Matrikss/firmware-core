/**
 * AirGradient OneOpenAir — Correction persistence tests
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <limits>
#include <vector>

#include "fake_config_store.h"
#include "ooa_settings.h"

namespace {

class CorrectionStore : public FakeConfigStore {
public:
  std::string read_error_key;
  std::string write_error_key;
  bool fail_commit_once = false;
  std::vector<std::string> writes;

  ConfigStoreResult get_string(const char *key, std::string &out) override {
    return read_error_key == key ? ConfigStoreResult::ERROR : FakeConfigStore::get_string(key, out);
  }
  ConfigStoreResult get_float(const char *key, float &out) override {
    return read_error_key == key ? ConfigStoreResult::ERROR : FakeConfigStore::get_float(key, out);
  }
  ConfigStoreResult get_bool(const char *key, bool &out) override {
    return read_error_key == key ? ConfigStoreResult::ERROR : FakeConfigStore::get_bool(key, out);
  }
  ConfigStoreResult set_string(const char *key, const std::string &value) override {
    return fail_write(key) ? ConfigStoreResult::ERROR : FakeConfigStore::set_string(key, value);
  }
  ConfigStoreResult set_float(const char *key, float value) override {
    return fail_write(key) ? ConfigStoreResult::ERROR : FakeConfigStore::set_float(key, value);
  }
  ConfigStoreResult set_bool(const char *key, bool value) override {
    return fail_write(key) ? ConfigStoreResult::ERROR : FakeConfigStore::set_bool(key, value);
  }
  ConfigStoreResult commit() override {
    if (fail_commit_once) {
      fail_commit_once = false;
      ++commit_count;
      return ConfigStoreResult::ERROR;
    }
    return FakeConfigStore::commit();
  }

private:
  bool fail_write(const char *key) {
    writes.emplace_back(key);
    if (write_error_key != key) {
      return false;
    }
    write_error_key.clear();
    return true;
  }
};

SettingsData corrected_settings() {
  SettingsData settings;
  settings.display_brightness = 42;
  settings.corrections.pm25 = {"slr_PMS5003_20231030",
                               {Pm25CorrectionAlgorithm::Pms5003Batch, 0.02838f, -1.5f, true}};
  settings.corrections.temperature = {"custom", {LinearCorrectionAlgorithm::Custom, 1.02f, -2.0f}};
  settings.corrections.humidity = {"custom", {LinearCorrectionAlgorithm::Custom, 0.93f, 3.0f}};
  return settings;
}

void default_group(SettingsData &settings, const char *key) {
  switch (key[3]) {
  case 'p':
    settings.corrections.pm25 = {};
    break;
  case 't':
    settings.corrections.temperature = {};
    break;
  case 'h':
    settings.corrections.humidity = {};
    break;
  }
}

TEST_CASE("OneOpenAir restores exact correction names and coefficients after boot",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  auto saved = corrected_settings();
  saved.corrections.pm25.algorithm =
      GENERATE("none", "epa_2021", "custom", "factory_calibration", "custom_via_pm25_raw",
               "slr_PMS5003_20231030", "slr_future_batch");
  const auto source = GENERATE(SettingsSource::Local, SettingsSource::Cloud);
  REQUIRE(settings.update(source, saved) == SettingsUpdateResult::Applied);
  CHECK(store._strings.at("mc_pa") == saved.corrections.pm25.algorithm);
  CHECK(store._strings.at("mc_ta") == "custom");
  CHECK(store._strings.at("mc_ha") == "custom");
  CHECK(store._floats.at("mc_ps") == saved.corrections.pm25.correction.scaling_factor);
  CHECK(store._floats.at("mc_pi") == saved.corrections.pm25.correction.intercept);
  CHECK(store._bools.at("mc_pe"));
  CHECK(store._ints.count("mc_pa") == 0);
  CHECK(store.commit_count == 1);
  store.writes.clear();
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(settings.data()));
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 1);
  MeasurementCorrections before;
  MeasurementCorrections after;
  REQUIRE(resolve_measurement_corrections(saved.corrections, before));
  REQUIRE(resolve_measurement_corrections(restarted.data().corrections, after));
  CHECK(measurement_corrections_equal(before, after));
}

TEST_CASE("OneOpenAir saves default coefficients on the first algorithm-only update",
          "[oneopenair][settings][corrections]") {
  FakeConfigStore store;
  Settings settings(store);
  SettingsData target;
  target.corrections.pm25.algorithm = "factory_calibration";
  target.corrections.temperature.algorithm = "custom";
  target.corrections.humidity.algorithm = "custom";
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  CHECK(settings.data().corrections.pm25.correction.algorithm ==
        Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count);
  CHECK(settings.data().corrections.temperature.correction.algorithm ==
        LinearCorrectionAlgorithm::Custom);
  CHECK(settings.data().corrections.humidity.correction.algorithm ==
        LinearCorrectionAlgorithm::Custom);
  CHECK(store._floats.size() == 6);
  CHECK(store._floats.at("mc_ps") == 1.0f);
  CHECK(store._floats.at("mc_pi") == 0.0f);
  CHECK_FALSE(store._bools.at("mc_pe"));
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(settings.data()));
}

TEST_CASE("OneOpenAir derives changed correction enums from names at runtime",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  REQUIRE(settings.update(SettingsSource::Local, corrected_settings()) ==
          SettingsUpdateResult::Applied);
  auto target = settings.data();
  target.corrections.pm25.algorithm = "factory_calibration";
  target.corrections.temperature.algorithm = "none";
  target.corrections.humidity.algorithm = "none";
  REQUIRE(settings.update(SettingsSource::Cloud, target) == SettingsUpdateResult::Applied);
  const auto &active = settings.data().corrections;
  CHECK(active.pm25.correction.algorithm ==
        Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count);
  CHECK(active.temperature.correction.algorithm == LinearCorrectionAlgorithm::None);
  CHECK(active.humidity.correction.algorithm == LinearCorrectionAlgorithm::None);
  CHECK(active.pm25.correction.scaling_factor == target.corrections.pm25.correction.scaling_factor);
  CHECK(active.pm25.correction.intercept == target.corrections.pm25.correction.intercept);
  CHECK(active.pm25.correction.use_epa2021 == target.corrections.pm25.correction.use_epa2021);
  CHECK(active.temperature.correction.intercept ==
        target.corrections.temperature.correction.intercept);
  CHECK(active.humidity.correction.intercept == target.corrections.humidity.correction.intercept);
  CHECK(target.corrections.pm25.correction.algorithm == Pm25CorrectionAlgorithm::Pms5003Batch);
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(settings.data()));
  store.writes.clear();
  CHECK(settings.update(SettingsSource::Cloud, target) == SettingsUpdateResult::Unchanged);
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 2);
}

TEST_CASE("OneOpenAir ignores enum-only edits when names and coefficients are unchanged",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  store.set_int("cc", static_cast<int>(ConfigurationControl::Cloud));
  Settings settings(store);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  const auto before = settings.data();
  auto target = before;
  target.corrections.pm25.correction.algorithm = Pm25CorrectionAlgorithm::FactoryCalibration;
  target.corrections.temperature.correction.algorithm = LinearCorrectionAlgorithm::Custom;
  target.corrections.humidity.correction.algorithm = static_cast<LinearCorrectionAlgorithm>(255);
  // An effective no-op still bypasses ownership checks, as other unchanged settings do.
  CHECK(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Unchanged);
  CHECK(settings.equals(before));
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 0);
}

TEST_CASE("OneOpenAir persists batch-name-only changes and skips identical updates",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  auto target = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  store.writes.clear();
  target.corrections.pm25.algorithm = "slr_PMS5003_20240101";
  REQUIRE(settings.update(SettingsSource::Cloud, target) == SettingsUpdateResult::Applied);
  CHECK(store.writes == std::vector<std::string>{"mc_pa", "mc_ps", "mc_pi", "mc_pe"});
  CHECK(store.commit_count == 2);
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(target));
  store.writes.clear();
  CHECK(settings.update(SettingsSource::Cloud, target) == SettingsUpdateResult::Unchanged);
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 2);
}

TEST_CASE("OneOpenAir writes only the correction group that changed",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  auto target = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  store.writes.clear();
  target.corrections.temperature.correction.intercept = -4.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  CHECK(store.writes == std::vector<std::string>{"mc_ta", "mc_ts", "mc_ti"});
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(target));
}

TEST_CASE("OneOpenAir defaults an incomplete correction group without changing its siblings",
          "[oneopenair][settings][corrections]") {
  const auto key = GENERATE("mc_pa", "mc_ps", "mc_pi", "mc_pe", "mc_ta", "mc_ts", "mc_ti", "mc_ha",
                            "mc_hs", "mc_hi");
  CorrectionStore store;
  Settings settings(store);
  auto expected = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, expected) == SettingsUpdateResult::Applied);
  REQUIRE(store.erase(key) == ConfigStoreResult::OK);
  store.writes.clear();
  default_group(expected, key);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  CHECK(settings.equals(expected));
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 1);
}

TEST_CASE("OneOpenAir defaults invalid stored correction groups independently",
          "[oneopenair][settings][corrections]") {
  const auto key =
      GENERATE("mc_pa", "mc_ps", "mc_pi", "mc_ta", "mc_ts", "mc_ti", "mc_ha", "mc_hs", "mc_hi");
  CorrectionStore store;
  Settings settings(store);
  auto expected = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, expected) == SettingsUpdateResult::Applied);
  if (key[4] == 'a') {
    store.set_string(key, "unsupported");
  } else {
    store.set_float(key, std::numeric_limits<float>::infinity());
  }
  store.writes.clear();
  default_group(expected, key);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  CHECK(settings.equals(expected));
  CHECK(store.writes.empty());
}

TEST_CASE("OneOpenAir requires stored correction names to be strings",
          "[oneopenair][settings][corrections]") {
  FakeConfigStore store;
  store.set_int("mc_pa", static_cast<int>(Pm25CorrectionAlgorithm::FactoryCalibration));
  store.set_float("mc_ps", 0.03f);
  store.set_float("mc_pi", -1.0f);
  store.set_bool("mc_pe", true);
  Settings settings(store);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  CHECK(settings.data().corrections == CorrectionSettings{});
}

TEST_CASE("OneOpenAir reports correction read failures and restores other groups",
          "[oneopenair][settings][corrections]") {
  const auto key = GENERATE("mc_pa", "mc_ps", "mc_pi", "mc_pe", "mc_ta", "mc_ts", "mc_ti", "mc_ha",
                            "mc_hs", "mc_hi");
  CorrectionStore store;
  Settings settings(store);
  auto expected = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, expected) == SettingsUpdateResult::Applied);
  store.read_error_key = key;
  store.writes.clear();
  default_group(expected, key);
  REQUIRE(settings.load() == ConfigStoreResult::ERROR);
  CHECK(settings.equals(expected));
  CHECK(store.writes.empty());
}

TEST_CASE("A missing correction name does not hide a later coefficient read error",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  store.read_error_key = "mc_ps";
  Settings settings(store);
  CHECK(settings.load() == ConfigStoreResult::ERROR);
  CHECK(settings.equals(SettingsData{}));
}

TEST_CASE("OneOpenAir rejects invalid correction updates before any settings are written",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  const auto before = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, before) == SettingsUpdateResult::Applied);
  store.writes.clear();
  auto target = before;
  target.country = "DE";
  SECTION("unknown PM name") { target.corrections.pm25.algorithm = "unsupported"; }
  SECTION("empty PM name") { target.corrections.pm25.algorithm.clear(); }
  SECTION("batch name with embedded NUL") { target.corrections.pm25.algorithm += '\0'; }
  SECTION("unsupported temperature correction") {
    target.corrections.temperature.algorithm = "ag_pms5003t_2024";
  }
  SECTION("unsupported humidity correction") { target.corrections.humidity.algorithm = "unknown"; }
  SECTION("nonfinite PM coefficient") {
    target.corrections.pm25.correction.intercept = std::numeric_limits<float>::quiet_NaN();
  }
  SECTION("nonfinite temperature coefficient") {
    target.corrections.temperature.correction.scaling_factor =
        std::numeric_limits<float>::infinity();
  }
  SECTION("nonfinite humidity coefficient") {
    target.corrections.humidity.correction.intercept = -std::numeric_limits<float>::infinity();
  }
  CHECK(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Invalid);
  CHECK(settings.equals(before));
  CHECK(store.writes.empty());
  CHECK(store.commit_count == 1);
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(before));
}

TEST_CASE("OneOpenAir correction updates follow configuration ownership",
          "[oneopenair][settings][corrections]") {
  const auto control = GENERATE(ConfigurationControl::Local, ConfigurationControl::Cloud,
                                ConfigurationControl::Both);
  const auto source = GENERATE(SettingsSource::Local, SettingsSource::Cloud);
  CorrectionStore store;
  store.set_int("cc", static_cast<int>(control));
  Settings settings(store);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  auto target = settings.data();
  target.corrections = corrected_settings().corrections;
  const bool allowed =
      control == ConfigurationControl::Both ||
      (control == ConfigurationControl::Local && source == SettingsSource::Local) ||
      (control == ConfigurationControl::Cloud && source == SettingsSource::Cloud);
  CHECK(settings.update(source, target) ==
        (allowed ? SettingsUpdateResult::Applied : SettingsUpdateResult::Forbidden));
  CHECK(store.commit_count == (allowed ? 1 : 0));
  CHECK(settings.data().corrections == (allowed ? target.corrections : CorrectionSettings{}));
  if (!allowed) {
    CHECK(store.writes.empty());
  }
}

TEST_CASE("OneOpenAir restores corrections after failed writes or commit and accepts retry",
          "[oneopenair][settings][corrections]") {
  const auto failure = GENERATE("mc_pa", "mc_ps", "mc_pi", "mc_pe", "mc_ta", "mc_ts", "mc_ti",
                                "mc_ha", "mc_hs", "mc_hi", "commit");
  CorrectionStore store;
  Settings settings(store);
  const auto before = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, before) == SettingsUpdateResult::Applied);
  auto target = before;
  target.country = "DE";
  target.corrections.pm25 = {
      "factory_calibration",
      {Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count, 0.04f, -3.0f, false}};
  target.corrections.temperature.correction.intercept = -5.0f;
  target.corrections.humidity.correction.intercept = 5.0f;
  if (std::string(failure) == "commit") {
    store.fail_commit_once = true;
  } else {
    store.write_error_key = failure;
  }
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::StorageError);
  CHECK(settings.equals(before));
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(before));
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(target));
}

TEST_CASE("OneOpenAir reset clears saved corrections and persists complete defaults",
          "[oneopenair][settings][corrections]") {
  FakeConfigStore store;
  Settings settings(store);
  REQUIRE(settings.update(SettingsSource::Local, corrected_settings()) ==
          SettingsUpdateResult::Applied);
  REQUIRE(settings.reset() == SettingsUpdateResult::Applied);
  CHECK(store._strings.at("mc_pa") == "none");
  CHECK(store._strings.at("mc_ta") == "none");
  CHECK(store._strings.at("mc_ha") == "none");
  CHECK(store._floats.at("mc_ps") == 1.0f);
  CHECK(store._floats.at("mc_pi") == 0.0f);
  CHECK_FALSE(store._bools.at("mc_pe"));
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(SettingsData{}));
}

TEST_CASE("A failed correction reset restores the active and saved calibration",
          "[oneopenair][settings][corrections]") {
  CorrectionStore store;
  Settings settings(store);
  const auto before = corrected_settings();
  REQUIRE(settings.update(SettingsSource::Local, before) == SettingsUpdateResult::Applied);
  SECTION("coefficient write failure") { store.write_error_key = "mc_pi"; }
  SECTION("commit failure") { store.fail_commit_once = true; }
  CHECK(settings.reset() == SettingsUpdateResult::StorageError);
  CHECK(settings.equals(before));
  Settings restarted(store);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(before));
  REQUIRE(settings.reset() == SettingsUpdateResult::Applied);
  REQUIRE(restarted.load() == ConfigStoreResult::OK);
  CHECK(restarted.equals(SettingsData{}));
}

} // namespace
