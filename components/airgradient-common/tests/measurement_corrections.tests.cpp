#include "measurement_corrections.h"

#include <limits>
#include <type_traits>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace {

static_assert(std::is_trivially_copyable<Pm25Correction>::value);
static_assert(std::is_trivially_copyable<LinearCorrection>::value);
static_assert(std::is_trivially_copyable<MeasurementCorrections>::value);

constexpr Pm25CorrectionAlgorithm PM_ALGORITHMS[] = {
    Pm25CorrectionAlgorithm::None,
    Pm25CorrectionAlgorithm::Epa2021,
    Pm25CorrectionAlgorithm::CustomViaPm25Raw,
    Pm25CorrectionAlgorithm::FactoryCalibration,
    Pm25CorrectionAlgorithm::CustomViaPm03Count,
    Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count,
    Pm25CorrectionAlgorithm::Pms5003Batch,
};

constexpr Pm25CorrectionAlgorithm COUNT_ALGORITHMS[] = {
    Pm25CorrectionAlgorithm::CustomViaPm03Count,
    Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count,
    Pm25CorrectionAlgorithm::Pms5003Batch,
};

MeasuresAGo valid_measures() {
  MeasuresAGo measures{};
  measures.temp_hum_a.temperature = 20.0f;
  measures.temp_hum_a.humidity = 50.0f;
  measures.pm_a.pm_01 = 1.0f;
  measures.pm_a.pm_25 = 10.0f;
  measures.pm_a.pm_10 = 20.0f;
  measures.pm_a.pm_03_pc = 1000.0f;
  measures.co2.co2 = 500;
  measures.tvoc_nox.tvoc_index = 100;
  measures.tvoc_nox.nox_index = 50;
  measures.pressure.pressure = 1000.0f;
  return measures;
}

} // namespace

TEST_CASE("correction equality compares every calculation setting", "[correction]") {
  const MeasurementCorrections original;
  auto changed = original;
  CHECK(changed.pm25 == original.pm25);
  CHECK(changed.temperature == original.temperature);
  CHECK(measurement_corrections_equal(changed, original));
  SECTION("PM algorithm") { changed.pm25.algorithm = Pm25CorrectionAlgorithm::Epa2021; }
  SECTION("PM scale") { changed.pm25.scaling_factor = 0.03f; }
  SECTION("PM intercept") { changed.pm25.intercept = -1.0f; }
  SECTION("PM EPA adjustment") { changed.pm25.use_epa2021 = true; }
  SECTION("temperature algorithm") {
    changed.temperature.algorithm = LinearCorrectionAlgorithm::Custom;
  }
  SECTION("temperature scale") { changed.temperature.scaling_factor = 0.9f; }
  SECTION("temperature intercept") { changed.temperature.intercept = -2.0f; }
  SECTION("humidity algorithm") { changed.humidity.algorithm = LinearCorrectionAlgorithm::Custom; }
  SECTION("humidity scale") { changed.humidity.scaling_factor = 1.1f; }
  SECTION("humidity intercept") { changed.humidity.intercept = 3.0f; }
  CHECK_FALSE(measurement_corrections_equal(changed, original));
}

TEST_CASE("identity correction preserves valid measurements and unrelated fields", "[correction]") {
  MeasuresAGo raw = valid_measures();
  raw.power.battery_voltage = 3.7f;

  const MeasuresAGo corrected = apply_measurement_corrections(raw, MeasurementCorrections{});

  REQUIRE(corrected.temp_hum_a.temperature == raw.temp_hum_a.temperature);
  REQUIRE(corrected.temp_hum_a.humidity == raw.temp_hum_a.humidity);
  REQUIRE(corrected.pm_a.pm_25 == raw.pm_a.pm_25);
  REQUIRE(corrected.pm_a.pm_01 == raw.pm_a.pm_01);
  REQUIRE(corrected.power.battery_voltage == raw.power.battery_voltage);
  REQUIRE(corrected.co2.co2 == raw.co2.co2);
}

TEST_CASE("invalid raw target fields become their invalid sentinels", "[correction]") {
  MeasuresAGo raw = valid_measures();
  raw.temp_hum_a.temperature = std::numeric_limits<float>::quiet_NaN();
  raw.temp_hum_a.humidity = std::numeric_limits<float>::infinity();
  raw.pm_a.pm_25 = std::numeric_limits<float>::quiet_NaN();

  const MeasuresAGo corrected = apply_measurement_corrections(raw, MeasurementCorrections{});

  REQUIRE(corrected.temp_hum_a.temperature == MeasuresInvalid::TEMPERATURE);
  REQUIRE(corrected.temp_hum_a.humidity == MeasuresInvalid::HUMIDITY);
  REQUIRE(corrected.pm_a.pm_25 == MeasuresInvalid::PM);
}

TEST_CASE("custom linear corrections apply before range validation", "[correction]") {
  MeasuresAGo raw = valid_measures();
  MeasurementCorrections corrections{};
  corrections.temperature.algorithm = LinearCorrectionAlgorithm::Custom;
  corrections.temperature.scaling_factor = 1.5f;
  corrections.temperature.intercept = -2.0f;
  corrections.humidity.algorithm = LinearCorrectionAlgorithm::Custom;
  corrections.humidity.scaling_factor = 0.5f;
  corrections.humidity.intercept = 10.0f;

  MeasuresAGo corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.temp_hum_a.temperature == Catch::Approx(28.0f));
  REQUIRE(corrected.temp_hum_a.humidity == Catch::Approx(35.0f));

  corrections.temperature.intercept = 200.0f;
  corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.temp_hum_a.temperature == MeasuresInvalid::TEMPERATURE);
}

TEST_CASE("custom humidity correction validates the corrected range", "[correction]") {
  const MeasuresAGo raw = valid_measures();
  MeasurementCorrections corrections{};
  corrections.humidity.algorithm = LinearCorrectionAlgorithm::Custom;
  corrections.humidity.scaling_factor = 0.0f;

  for (float humidity : {-1.0f, 0.0f, 100.0f, 101.0f}) {
    CAPTURE(humidity);
    corrections.humidity.intercept = humidity;
    const auto corrected = apply_measurement_corrections(raw, corrections);
    if (humidity == 0.0f || humidity == 100.0f) {
      CHECK(corrected.temp_hum_a.is_hum_valid());
      CHECK(corrected.temp_hum_a.humidity == humidity);
    } else {
      CHECK_FALSE(corrected.temp_hum_a.is_hum_valid());
      CHECK(corrected.temp_hum_a.humidity == MeasuresInvalid::HUMIDITY);
    }
    CHECK(corrected.temp_hum_a.temperature == raw.temp_hum_a.temperature);
    CHECK(corrected.pm_a.pm_25 == raw.pm_a.pm_25);
    CHECK(raw.temp_hum_a.humidity == 50.0f);
  }
}

TEST_CASE("custom PM correction handles zero, clamp, and EPA ordering", "[correction]") {
  MeasuresAGo raw = valid_measures();
  MeasurementCorrections corrections{};
  corrections.pm25.algorithm = Pm25CorrectionAlgorithm::CustomViaPm25Raw;
  corrections.pm25.scaling_factor = 2.0f;
  corrections.pm25.intercept = 5.0f;

  MeasuresAGo corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.pm_a.pm_25 == Catch::Approx(25.0f));

  raw.pm_a.pm_25 = 0.0f;
  corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.pm_a.pm_25 == 0.0f);

  corrections.pm25.intercept = -100.0f;
  raw.pm_a.pm_25 = 10.0f;
  corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.pm_a.pm_25 == 0.0f);

  raw.pm_a.pm_25 = 10.0f;
  corrections.pm25.intercept = 0.0f;
  corrections.pm25.scaling_factor = 1.0f;
  corrections.pm25.use_epa2021 = true;
  corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.pm_a.pm_25 == Catch::Approx(0.524f * 10.0f - 0.0862f * 50.0f + 5.75f));
}

TEST_CASE("EPA correction uses exact branch boundaries and raw humidity", "[correction][epa]") {
  MeasurementCorrections corrections{};
  corrections.pm25.algorithm = Pm25CorrectionAlgorithm::Epa2021;
  corrections.humidity = {LinearCorrectionAlgorithm::Custom, 0.0f, 25.0f};

  // Reference values calculated with decimal arithmetic at 50% raw humidity.
  const struct {
    float raw;
    float expected;
  } cases[] = {
      {0.0f, 0.0f},
      {10.0f, 6.68f},
      {29.999f, 17.159476f},
      {30.0f, 17.16f},
      {30.001f, 17.160917013f},
      {49.999f, 40.738559013f},
      {50.0f, 40.74f},
      {50.001f, 40.740786f},
      {209.999f, 166.499214f},
      {210.0f, 166.5f},
      {210.001f, 166.501193014f},
      {259.999f, 242.122523840f},
      {260.0f, 242.1244f},
      {260.001f, 242.125549681f},
      {500.0f, 568.966f},
  };
  for (const auto &test : cases) {
    CAPTURE(test.raw);
    MeasuresAGo raw = valid_measures();
    raw.pm_a.pm_25 = test.raw;
    const MeasuresAGo corrected = apply_measurement_corrections(raw, corrections);
    CHECK(corrected.pm_a.pm_25 == Catch::Approx(test.expected).epsilon(0.000001));
    CHECK(corrected.temp_hum_a.humidity == 25.0f);
    CHECK(raw.temp_hum_a.humidity == 50.0f);
  }

  MeasuresAGo raw = valid_measures();
  raw.pm_a.pm_25 = 10.0f;
  raw.temp_hum_a.humidity = MeasuresInvalid::HUMIDITY;
  const MeasuresAGo corrected = apply_measurement_corrections(raw, corrections);
  REQUIRE(corrected.pm_a.pm_25 == raw.pm_a.pm_25);
}

TEST_CASE("factory PM calibration applies linear correction with field validation",
          "[correction][factory]") {
  MeasuresAGo raw = valid_measures();
  MeasurementCorrections corrections{};
  corrections.pm25.algorithm = Pm25CorrectionAlgorithm::FactoryCalibration;
  corrections.pm25.scaling_factor = 2.0f;
  corrections.pm25.intercept = 5.0f;
  REQUIRE(are_measurement_corrections_valid(corrections));

  SECTION("linear result preserves raw and unrelated measurements") {
    const MeasuresAGo corrected = apply_measurement_corrections(raw, corrections);
    CHECK(corrected.pm_a.pm_25 == Catch::Approx(25.0f));
    CHECK(raw.pm_a.pm_25 == 10.0f);
    CHECK(corrected.pm_a.pm_01 == raw.pm_a.pm_01);
    CHECK(corrected.pm_a.pm_10 == raw.pm_a.pm_10);
    CHECK(corrected.temp_hum_a.temperature == raw.temp_hum_a.temperature);
    CHECK(corrected.temp_hum_a.humidity == raw.temp_hum_a.humidity);
  }
  SECTION("zero stays zero") {
    raw.pm_a.pm_25 = 0.0f;
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == 0.0f);
  }
  SECTION("negative result is clamped") {
    corrections.pm25.intercept = -100.0f;
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == 0.0f);
  }
  SECTION("linear correction does not require humidity") {
    raw.temp_hum_a.humidity = MeasuresInvalid::HUMIDITY;
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == Catch::Approx(25.0f));
  }
  SECTION("optional EPA stage follows the linear correction") {
    corrections.pm25.use_epa2021 = true;
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 ==
          Catch::Approx(0.524f * 25.0f - 0.0862f * 50.0f + 5.75f));
    raw.temp_hum_a.humidity = MeasuresInvalid::HUMIDITY;
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == raw.pm_a.pm_25);
  }
  SECTION("invalid raw values remain invalid") {
    for (float pm25 : {MeasuresInvalid::PM, std::numeric_limits<float>::quiet_NaN()}) {
      raw.pm_a.pm_25 = pm25;
      CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == MeasuresInvalid::PM);
    }
  }
  SECTION("positive infinity is unavailable") {
    raw.pm_a.pm_25 = std::numeric_limits<float>::infinity();
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == MeasuresInvalid::PM);
  }
  SECTION("overflow is unavailable") {
    corrections.pm25.scaling_factor = std::numeric_limits<float>::max();
    CHECK(apply_measurement_corrections(raw, corrections).pm_a.pm_25 == MeasuresInvalid::PM);
  }
}

TEST_CASE("correction configuration validation rejects invalid enums", "[correction][validation]") {
  MeasurementCorrections corrections{};
  REQUIRE(are_measurement_corrections_valid(corrections));

  corrections.pm25.algorithm = static_cast<Pm25CorrectionAlgorithm>(99);
  REQUIRE_FALSE(are_measurement_corrections_valid(corrections));

  corrections = MeasurementCorrections{};
  corrections.temperature.algorithm = static_cast<LinearCorrectionAlgorithm>(99);
  REQUIRE_FALSE(are_measurement_corrections_valid(corrections));
}

TEST_CASE("PM correction algorithm identities retain persisted values", "[correction]") {
  CHECK(static_cast<int>(Pm25CorrectionAlgorithm::None) == 0);
  CHECK(static_cast<int>(Pm25CorrectionAlgorithm::Epa2021) == 1);
  CHECK(static_cast<int>(Pm25CorrectionAlgorithm::CustomViaPm25Raw) == 2);
  CHECK(static_cast<int>(Pm25CorrectionAlgorithm::FactoryCalibration) == 3);
  for (const auto algorithm : PM_ALGORITHMS) {
    CHECK(is_pm25_correction_valid({algorithm}));
  }
}

TEST_CASE("custom and factory count corrections use counts per 0.1 L", "[correction][count]") {
  auto raw = valid_measures();
  for (const auto algorithm : {Pm25CorrectionAlgorithm::CustomViaPm03Count,
                               Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count}) {
    CAPTURE(algorithm);
    Pm25Correction correction{algorithm, 0.02838f, 2.0f, false};
    CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == Catch::Approx(30.38f));

    // Legacy ONE applies the linear transform at every valid count, including below 100.
    for (const float count : {0.0f, 50.0f, 99.0f, 100.0f, 1000.0f}) {
      CAPTURE(count);
      raw.pm_a.pm_03_pc = count;
      correction.scaling_factor = 0.1f;
      CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) ==
            Catch::Approx(count * 0.1f + 2.0f));
    }

    correction = {algorithm, 0.02f, 0.0f, true};
    CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == Catch::Approx(11.92f));
    correction.intercept = -100.0f;
    CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == 0.0f);

    // A valid raw PM2.5 zero does not suppress a correction derived from valid counts.
    raw.pm_a.pm_25 = 0.0f;
    correction = {algorithm, 0.02f, 0.0f, false};
    CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == Catch::Approx(20.0f));
    raw = valid_measures();
  }
}

TEST_CASE("batch correction switches at the calculated 31 ug/m3 threshold", "[correction][batch]") {
  auto raw = valid_measures();
  raw.pm_a.pm_25 = 80.0f;
  const Pm25Correction correction{Pm25CorrectionAlgorithm::Pms5003Batch, 0.5f, 1.0f, false};
  const struct {
    float count;
    float expected;
  } cases[] = {{0.0f, 1.0f}, {59.0f, 30.5f}, {60.0f, 80.0f}, {61.0f, 80.0f}};
  for (const auto &test : cases) {
    CAPTURE(test.count);
    raw.pm_a.pm_03_pc = test.count;
    CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == test.expected);
  }

  auto with_epa = correction;
  with_epa.use_epa2021 = true;
  raw.pm_a.pm_03_pc = 60.0f;
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, with_epa) == Catch::Approx(64.32f));
  raw.pm_a.pm_03_pc = 20.0f;
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, with_epa) == Catch::Approx(7.204f));
  with_epa.intercept = -100.0f;
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, with_epa) == 0.0f);
}

TEST_CASE("unavailable raw PM2.5 cannot be repaired by any correction", "[correction][invalid]") {
  auto raw = valid_measures();
  for (const auto algorithm : PM_ALGORITHMS) {
    const Pm25Correction correction{algorithm, 0.0f, 10.0f, true};
    for (const float value :
         {MeasuresInvalid::PM, -0.1f, std::numeric_limits<float>::quiet_NaN(),
          std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
      CAPTURE(algorithm, value);
      raw.pm_a.pm_25 = value;
      CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == MeasuresInvalid::PM);
    }
  }
}

TEST_CASE("count corrections require valid counts before math or fallback",
          "[correction][count][invalid]") {
  auto raw = valid_measures();
  raw.temp_hum_a.humidity = MeasuresInvalid::HUMIDITY;
  for (const auto algorithm : COUNT_ALGORITHMS) {
    const Pm25Correction correction{algorithm, 0.0f, 40.0f, true};
    for (const float count :
         {MeasuresInvalid::PM, -0.1f, std::numeric_limits<float>::quiet_NaN(),
          std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
      CAPTURE(algorithm, count);
      raw.pm_a.pm_03_pc = count;
      CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == MeasuresInvalid::PM);
    }
  }
  // SPS30-style readings remain usable by algorithms that do not consume PM0.3 counts.
  const Pm25Correction linear{Pm25CorrectionAlgorithm::CustomViaPm25Raw, 2.0f, 5.0f, false};
  raw.pm_a.pm_03_pc = MeasuresInvalid::PM;
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, linear) == 25.0f);
}

TEST_CASE("EPA missing humidity falls back to original raw PM2.5", "[correction][epa]") {
  auto raw = valid_measures();
  for (const auto algorithm : PM_ALGORITHMS) {
    for (const float humidity :
         {MeasuresInvalid::HUMIDITY, 101.0f, std::numeric_limits<float>::quiet_NaN(),
          std::numeric_limits<float>::infinity()}) {
      CAPTURE(algorithm, humidity);
      raw.temp_hum_a.humidity = humidity;
      const Pm25Correction correction{algorithm, 2.0f, 5.0f, true};
      CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == raw.pm_a.pm_25);
    }
  }
  raw.temp_hum_a = {MeasuresInvalid::TEMPERATURE, 50.0f};
  const Pm25Correction epa{Pm25CorrectionAlgorithm::Epa2021};
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, epa) == Catch::Approx(6.68f));
  // The optional EPA flag does not activate an identity correction.
  const Pm25Correction none{Pm25CorrectionAlgorithm::None, 1.0f, 0.0f, true};
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, none) == raw.pm_a.pm_25);
}

TEST_CASE("PM arithmetic overflow cannot become zero or a fallback reading",
          "[correction][invalid]") {
  auto raw = valid_measures();
  for (const auto algorithm : PM_ALGORITHMS) {
    if (algorithm == Pm25CorrectionAlgorithm::None ||
        algorithm == Pm25CorrectionAlgorithm::Epa2021) {
      continue;
    }
    for (const float scale :
         {std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()}) {
      CAPTURE(algorithm, scale);
      const Pm25Correction correction{algorithm, scale, 0.0f, true};
      REQUIRE(is_pm25_correction_valid(correction));
      for (const float humidity : {50.0f, MeasuresInvalid::HUMIDITY}) {
        raw.temp_hum_a.humidity = humidity;
        CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, correction) == MeasuresInvalid::PM);
      }
    }
  }
  raw.pm_a.pm_25 = std::numeric_limits<float>::max();
  raw.temp_hum_a.humidity = 50.0f;
  CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, {Pm25CorrectionAlgorithm::Epa2021}) ==
        MeasuresInvalid::PM);
}

TEST_CASE("nonfinite coefficients are rejected by validation and transforms",
          "[correction][validation]") {
  const auto raw = valid_measures();
  for (const float value :
       {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()}) {
    for (const bool invalid_scale : {false, true}) {
      CAPTURE(value, invalid_scale);
      for (const auto algorithm : PM_ALGORITHMS) {
        CAPTURE(algorithm);
        MeasurementCorrections corrections{};
        corrections.pm25 = {algorithm, invalid_scale ? value : 1.0f, invalid_scale ? 0.0f : value,
                            false};
        CHECK_FALSE(is_pm25_correction_valid(corrections.pm25));
        CHECK_FALSE(are_measurement_corrections_valid(corrections));
        CHECK(apply_pm25_correction(raw.pm_a, raw.temp_hum_a, corrections.pm25) ==
              MeasuresInvalid::PM);
      }
      for (const auto algorithm :
           {LinearCorrectionAlgorithm::None, LinearCorrectionAlgorithm::Custom}) {
        const LinearCorrection invalid{algorithm, invalid_scale ? value : 1.0f,
                                       invalid_scale ? 0.0f : value};
        CHECK_FALSE(is_linear_correction_valid(invalid));
        MeasurementCorrections corrections{};
        corrections.temperature = invalid;
        CHECK_FALSE(are_measurement_corrections_valid(corrections));
        const auto temperature = apply_temp_hum_corrections(raw.temp_hum_a, invalid, {});
        CHECK(temperature.temperature == MeasuresInvalid::TEMPERATURE);
        CHECK(temperature.humidity == raw.temp_hum_a.humidity);
        corrections = {};
        corrections.humidity = invalid;
        CHECK_FALSE(are_measurement_corrections_valid(corrections));
        const auto humidity = apply_temp_hum_corrections(raw.temp_hum_a, {}, invalid);
        CHECK(humidity.temperature == raw.temp_hum_a.temperature);
        CHECK(humidity.humidity == MeasuresInvalid::HUMIDITY);
      }
    }
  }
}

TEST_CASE("temperature and humidity validate their own raw and corrected fields",
          "[correction][invalid]") {
  const LinearCorrection constant{LinearCorrectionAlgorithm::Custom, 0.0f, 25.0f};
  for (const float value :
       {MeasuresInvalid::TEMPERATURE, MeasuresRange::MIN_VALID_TEMP - 1.0f,
        MeasuresRange::MAX_VALID_TEMP + 1.0f, std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
    const TempHumData raw{value, 50.0f};
    const auto corrected = apply_temp_hum_corrections(raw, constant, constant);
    CHECK(corrected.temperature == MeasuresInvalid::TEMPERATURE);
    CHECK(corrected.humidity == 25.0f);
  }
  for (const float value :
       {MeasuresInvalid::HUMIDITY, 101.0f, std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
    const TempHumData raw{20.0f, value};
    const auto corrected = apply_temp_hum_corrections(raw, constant, constant);
    CHECK(corrected.temperature == 25.0f);
    CHECK(corrected.humidity == MeasuresInvalid::HUMIDITY);
  }
  for (const float value : {MeasuresRange::MIN_VALID_TEMP, MeasuresRange::MAX_VALID_TEMP}) {
    CHECK(apply_temp_hum_corrections({value, 50.0f}, {}, {}).temperature == value);
    const LinearCorrection correction{LinearCorrectionAlgorithm::Custom, 0.0f, value};
    CHECK(apply_temp_hum_corrections({20.0f, 50.0f}, correction, {}).temperature == value);
  }
  const LinearCorrection overflow{LinearCorrectionAlgorithm::Custom,
                                  std::numeric_limits<float>::max(), 0.0f};
  const auto corrected = apply_temp_hum_corrections({20.0f, 50.0f}, overflow, overflow);
  CHECK(corrected.temperature == MeasuresInvalid::TEMPERATURE);
  CHECK(corrected.humidity == MeasuresInvalid::HUMIDITY);
}

TEST_CASE("unknown algorithms invalidate only their own fields", "[correction][invalid]") {
  const auto raw = valid_measures();
  MeasurementCorrections corrections{};
  corrections.pm25.algorithm = static_cast<Pm25CorrectionAlgorithm>(99);
  const auto pm = apply_measurement_corrections(raw, corrections);
  CHECK(pm.pm_a.pm_25 == MeasuresInvalid::PM);
  CHECK(pm.temp_hum_a.temperature == raw.temp_hum_a.temperature);
  CHECK(pm.temp_hum_a.humidity == raw.temp_hum_a.humidity);

  corrections = {};
  corrections.temperature.algorithm = static_cast<LinearCorrectionAlgorithm>(99);
  const auto temperature = apply_measurement_corrections(raw, corrections);
  CHECK(temperature.temp_hum_a.temperature == MeasuresInvalid::TEMPERATURE);
  CHECK(temperature.temp_hum_a.humidity == raw.temp_hum_a.humidity);
  CHECK(temperature.pm_a.pm_25 == raw.pm_a.pm_25);

  corrections = {};
  corrections.humidity.algorithm = static_cast<LinearCorrectionAlgorithm>(99);
  CHECK_FALSE(are_measurement_corrections_valid(corrections));
  const auto humidity = apply_measurement_corrections(raw, corrections);
  CHECK(humidity.temp_hum_a.temperature == raw.temp_hum_a.temperature);
  CHECK(humidity.temp_hum_a.humidity == MeasuresInvalid::HUMIDITY);
  CHECK(humidity.pm_a.pm_25 == raw.pm_a.pm_25);
}

TEST_CASE("field corrections and the Go wrapper agree without modifying raw data", "[correction]") {
  auto raw = valid_measures();
  const float PMData::*unchanged_pm_fields[] = {
      &PMData::pm_01,    &PMData::pm_10,    &PMData::pm_01_sp, &PMData::pm_25_sp,
      &PMData::pm_10_sp, &PMData::pm_03_pc, &PMData::pm_05_pc, &PMData::pm_01_pc,
      &PMData::pm_25_pc, &PMData::pm_5_pc,  &PMData::pm_10_pc,
  };
  raw.power.battery_voltage = 3.7f;
  for (const auto algorithm : PM_ALGORITHMS) {
    CAPTURE(algorithm);
    MeasurementCorrections corrections{};
    corrections.pm25 = {algorithm, 0.02f, 5.0f, true};
    corrections.temperature = {LinearCorrectionAlgorithm::Custom, 1.5f, -2.0f};
    corrections.humidity = {LinearCorrectionAlgorithm::Custom, 0.5f, 10.0f};
    const auto corrected = apply_measurement_corrections(raw, corrections);
    const auto temp_hum =
        apply_temp_hum_corrections(raw.temp_hum_a, corrections.temperature, corrections.humidity);
    CHECK(corrected.pm_a.pm_25 ==
          apply_pm25_correction(raw.pm_a, raw.temp_hum_a, corrections.pm25));
    CHECK(corrected.temp_hum_a.temperature == temp_hum.temperature);
    CHECK(corrected.temp_hum_a.humidity == temp_hum.humidity);
    for (const auto field : unchanged_pm_fields) {
      CHECK(corrected.pm_a.*field == raw.pm_a.*field);
    }
    CHECK(corrected.co2.co2 == raw.co2.co2);
    CHECK(corrected.tvoc_nox.tvoc_index == raw.tvoc_nox.tvoc_index);
    CHECK(corrected.tvoc_nox.nox_index == raw.tvoc_nox.nox_index);
    CHECK(corrected.pressure.pressure == raw.pressure.pressure);
    CHECK(corrected.power.battery_voltage == raw.power.battery_voltage);
    CHECK(raw.pm_a.pm_25 == 10.0f);
    CHECK(raw.pm_a.pm_03_pc == 1000.0f);
    CHECK(raw.temp_hum_a.temperature == 20.0f);
    CHECK(raw.temp_hum_a.humidity == 50.0f);
  }
}
