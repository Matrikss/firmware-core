/**
 * AirGradient OneOpenAir — Correction name tests
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <limits>

#include "ooa_corrections.h"

namespace {

TEST_CASE("OneOpenAir resolves PM wire names without losing batch identity",
          "[oneopenair][corrections]") {
  const struct {
    const char *name;
    Pm25CorrectionAlgorithm algorithm;
  } cases[] = {{"none", Pm25CorrectionAlgorithm::None},
               {"epa_2021", Pm25CorrectionAlgorithm::Epa2021},
               {"custom", Pm25CorrectionAlgorithm::CustomViaPm03Count},
               {"factory_calibration", Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count},
               {"custom_via_pm25_raw", Pm25CorrectionAlgorithm::CustomViaPm25Raw},
               {"slr_PMS5003_20231030", Pm25CorrectionAlgorithm::Pms5003Batch},
               {"slr_future_batch", Pm25CorrectionAlgorithm::Pms5003Batch}};
  for (const auto &entry : cases) {
    CAPTURE(entry.name);
    const Pm25CorrectionSettings settings{
        entry.name, {static_cast<Pm25CorrectionAlgorithm>(255), 0.02838f, -2.5f, true}};
    Pm25Correction resolved;
    REQUIRE(resolve_pm25_correction(settings, resolved));
    CHECK(resolved.algorithm == entry.algorithm);
    CHECK(resolved.scaling_factor == settings.correction.scaling_factor);
    CHECK(resolved.intercept == settings.correction.intercept);
    CHECK(resolved.use_epa2021);
    CHECK(settings.algorithm == entry.name);
  }
}

TEST_CASE("OneOpenAir factory and custom names select their intended measurement inputs",
          "[oneopenair][corrections]") {
  PMData raw;
  raw.pm_25 = 80.0f;
  raw.pm_03_pc = 1000;
  const auto name = GENERATE("factory_calibration", "custom", "custom_via_pm25_raw");
  Pm25Correction resolved;
  REQUIRE(resolve_pm25_correction({name, {Pm25CorrectionAlgorithm::None, 0.04f, 0.0f, false}},
                                  resolved));
  const float expected = std::string(name) == "custom_via_pm25_raw" ? 3.2f : 40.0f;
  CHECK(apply_pm25_correction(raw, {}, resolved) == Catch::Approx(expected));
}

TEST_CASE("OneOpenAir resolves Indoor temperature and humidity names",
          "[oneopenair][corrections]") {
  CorrectionSettings settings;
  settings.temperature = {"custom", {LinearCorrectionAlgorithm::None, 1.1f, -2.0f}};
  settings.humidity = {"custom", {LinearCorrectionAlgorithm::None, 0.9f, 3.0f}};
  MeasurementCorrections resolved;
  REQUIRE(resolve_measurement_corrections(settings, resolved));
  CHECK(resolved.pm25.algorithm == Pm25CorrectionAlgorithm::None);
  CHECK(resolved.temperature.algorithm == LinearCorrectionAlgorithm::Custom);
  CHECK(resolved.temperature.scaling_factor == 1.1f);
  CHECK(resolved.temperature.intercept == -2.0f);
  CHECK(resolved.humidity.algorithm == LinearCorrectionAlgorithm::Custom);
  CHECK(resolved.humidity.scaling_factor == 0.9f);
  CHECK(resolved.humidity.intercept == 3.0f);
  REQUIRE(resolve_measurement_corrections({}, resolved));
  CHECK(measurement_corrections_equal(resolved, {}));
}

TEST_CASE("OneOpenAir rejects unsupported PM names without changing the resolved value",
          "[oneopenair][corrections]") {
  const auto name =
      GENERATE(std::string(""), std::string("unknown"), std::string("Factory_Calibration"),
               std::string("SLR_PMS5003_20231030"), std::string("slr"),
               std::string("custom_via_pm03_count"), std::string("slr_batch") + '\0' + "suffix");
  Pm25Correction resolved{Pm25CorrectionAlgorithm::Epa2021, 2.0f, 3.0f, true};
  CHECK_FALSE(resolve_pm25_correction({name}, resolved));
  CHECK(resolved.algorithm == Pm25CorrectionAlgorithm::Epa2021);
  CHECK(resolved.scaling_factor == 2.0f);
  CHECK(resolved.intercept == 3.0f);
  CHECK(resolved.use_epa2021);
}

TEST_CASE("OneOpenAir rejects unsupported Indoor linear correction names",
          "[oneopenair][corrections]") {
  const auto name = GENERATE("", "Custom", "factory_calibration", "ag_pms5003t_2024", "epa_2021");
  LinearCorrection resolved{LinearCorrectionAlgorithm::Custom, 2.0f, -3.0f};
  CHECK_FALSE(resolve_linear_correction({name}, resolved));
  CHECK(resolved.algorithm == LinearCorrectionAlgorithm::Custom);
  CHECK(resolved.scaling_factor == 2.0f);
  CHECK(resolved.intercept == -3.0f);
}

TEST_CASE("OneOpenAir rejects nonfinite correction coefficients even when disabled",
          "[oneopenair][corrections]") {
  const auto invalid =
      GENERATE(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
               -std::numeric_limits<float>::infinity());
  CorrectionSettings settings;
  SECTION("PM scale") { settings.pm25.correction.scaling_factor = invalid; }
  SECTION("PM intercept") { settings.pm25.correction.intercept = invalid; }
  SECTION("temperature scale") { settings.temperature.correction.scaling_factor = invalid; }
  SECTION("temperature intercept") { settings.temperature.correction.intercept = invalid; }
  SECTION("humidity scale") { settings.humidity.correction.scaling_factor = invalid; }
  SECTION("humidity intercept") { settings.humidity.correction.intercept = invalid; }
  MeasurementCorrections resolved;
  resolved.pm25.algorithm = Pm25CorrectionAlgorithm::Epa2021;
  const auto before = resolved;
  CHECK_FALSE(resolve_measurement_corrections(settings, resolved));
  CHECK(measurement_corrections_equal(resolved, before));
}

TEST_CASE("OneOpenAir correction resolution is complete before publishing its output",
          "[oneopenair][corrections]") {
  CorrectionSettings settings;
  settings.pm25 = {"factory_calibration", {Pm25CorrectionAlgorithm::None, 0.03f, -1.0f, true}};
  settings.temperature = {"custom", {LinearCorrectionAlgorithm::None, 1.0f, -2.0f}};
  settings.humidity.algorithm = "unsupported";
  MeasurementCorrections resolved;
  CHECK_FALSE(resolve_measurement_corrections(settings, resolved));
  CHECK(measurement_corrections_equal(resolved, {}));
}

} // namespace
