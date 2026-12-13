/**
 * AirGradient measurement correction transforms.
 */

#include "measurement_corrections.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr float EPA_PM25_LOW_SLOPE = 0.524f;
constexpr float EPA_PM25_HIGH_SLOPE = 0.786f;
constexpr float EPA_HUMIDITY_COEFFICIENT = 0.0862f;
constexpr float EPA_LOW_INTERCEPT = 5.75f;
constexpr float EPA_HIGH_INTERCEPT = 2.966f;
constexpr float EPA_VERY_HIGH_SLOPE = 0.69f;
constexpr float EPA_QUADRATIC_COEFFICIENT = 8.84e-4f;
constexpr float PM25_LOW_BOUNDARY = 30.0f;
constexpr float PM25_MID_BOUNDARY = 50.0f;
constexpr float PM25_HIGH_BOUNDARY = 210.0f;
constexpr float PM25_VERY_HIGH_BOUNDARY = 260.0f;
constexpr float PM25_INTERPOLATION_SCALE = 0.05f;
constexpr float PM25_HIGH_INTERPOLATION_OFFSET = 1.5f;
constexpr float PM25_VERY_HIGH_INTERPOLATION_SCALE = 0.02f;
constexpr float PM25_VERY_HIGH_INTERPOLATION_OFFSET = 4.2f;
constexpr float PM25_BATCH_CORRECTION_LIMIT = 31.0f;

bool is_pm25_algorithm_valid(Pm25CorrectionAlgorithm algorithm) {
  switch (algorithm) {
  case Pm25CorrectionAlgorithm::None:
  case Pm25CorrectionAlgorithm::Epa2021:
  case Pm25CorrectionAlgorithm::CustomViaPm25Raw:
  case Pm25CorrectionAlgorithm::FactoryCalibration:
  case Pm25CorrectionAlgorithm::CustomViaPm03Count:
  case Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count:
  case Pm25CorrectionAlgorithm::Pms5003Batch:
    return true;
  }
  return false;
}

bool is_linear_algorithm_valid(LinearCorrectionAlgorithm algorithm) {
  switch (algorithm) {
  case LinearCorrectionAlgorithm::None:
  case LinearCorrectionAlgorithm::Custom:
    return true;
  }
  return false;
}

float epa_2021_pm25(float pm25, float humidity) {
  if (pm25 == 0.0f) {
    return 0.0f;
  }

  const float clamped_humidity =
      std::clamp(humidity, MeasuresRange::MIN_VALID_HUM, MeasuresRange::MAX_VALID_HUM);
  if (pm25 < PM25_LOW_BOUNDARY) {
    return EPA_PM25_LOW_SLOPE * pm25 - EPA_HUMIDITY_COEFFICIENT * clamped_humidity +
           EPA_LOW_INTERCEPT;
  }

  if (pm25 < PM25_MID_BOUNDARY) {
    const float x = PM25_INTERPOLATION_SCALE * pm25 - PM25_HIGH_INTERPOLATION_OFFSET;
    return (EPA_PM25_HIGH_SLOPE * x + EPA_PM25_LOW_SLOPE * (1.0f - x)) * pm25 -
           EPA_HUMIDITY_COEFFICIENT * clamped_humidity + EPA_LOW_INTERCEPT;
  }

  if (pm25 < PM25_HIGH_BOUNDARY) {
    return EPA_PM25_HIGH_SLOPE * pm25 - EPA_HUMIDITY_COEFFICIENT * clamped_humidity +
           EPA_LOW_INTERCEPT;
  }

  if (pm25 < PM25_VERY_HIGH_BOUNDARY) {
    const float y = PM25_VERY_HIGH_INTERPOLATION_SCALE * pm25 - PM25_VERY_HIGH_INTERPOLATION_OFFSET;
    return (EPA_VERY_HIGH_SLOPE * y + EPA_PM25_HIGH_SLOPE * (1.0f - y)) * pm25 -
           EPA_HUMIDITY_COEFFICIENT * clamped_humidity * (1.0f - y) + EPA_HIGH_INTERCEPT * y +
           EPA_LOW_INTERCEPT * (1.0f - y) + EPA_QUADRATIC_COEFFICIENT * pm25 * pm25 * y;
  }

  return EPA_HIGH_INTERCEPT + EPA_VERY_HIGH_SLOPE * pm25 + EPA_QUADRATIC_COEFFICIENT * pm25 * pm25;
}

float correct_linear_value(float raw, const LinearCorrection &correction) {
  if (correction.algorithm == LinearCorrectionAlgorithm::None) {
    return raw;
  }

  return correction.scaling_factor * raw + correction.intercept;
}

} // namespace

bool is_pm25_correction_valid(const Pm25Correction &correction) {
  return is_pm25_algorithm_valid(correction.algorithm) &&
         std::isfinite(correction.scaling_factor) && std::isfinite(correction.intercept);
}

bool is_linear_correction_valid(const LinearCorrection &correction) {
  return is_linear_algorithm_valid(correction.algorithm) &&
         std::isfinite(correction.scaling_factor) && std::isfinite(correction.intercept);
}

bool are_measurement_corrections_valid(const MeasurementCorrections &corrections) {
  return is_pm25_correction_valid(corrections.pm25) &&
         is_linear_correction_valid(corrections.temperature) &&
         is_linear_correction_valid(corrections.humidity);
}

bool measurement_corrections_equal(const MeasurementCorrections &lhs,
                                   const MeasurementCorrections &rhs) {
  return lhs.pm25.algorithm == rhs.pm25.algorithm &&
         lhs.pm25.scaling_factor == rhs.pm25.scaling_factor &&
         lhs.pm25.intercept == rhs.pm25.intercept && lhs.pm25.use_epa2021 == rhs.pm25.use_epa2021 &&
         lhs.temperature.algorithm == rhs.temperature.algorithm &&
         lhs.temperature.scaling_factor == rhs.temperature.scaling_factor &&
         lhs.temperature.intercept == rhs.temperature.intercept &&
         lhs.humidity.algorithm == rhs.humidity.algorithm &&
         lhs.humidity.scaling_factor == rhs.humidity.scaling_factor &&
         lhs.humidity.intercept == rhs.humidity.intercept;
}

float apply_pm25_correction(const PMData &raw, const TempHumData &ambient,
                            const Pm25Correction &correction) {
  if (!raw.is_pm_25_valid() || !std::isfinite(raw.pm_25) || !is_pm25_correction_valid(correction)) {
    return MeasuresInvalid::PM;
  }

  float corrected_pm25 = raw.pm_25;
  switch (correction.algorithm) {
  case Pm25CorrectionAlgorithm::None:
    return raw.pm_25;
  case Pm25CorrectionAlgorithm::Epa2021:
    break;
  case Pm25CorrectionAlgorithm::CustomViaPm25Raw:
  case Pm25CorrectionAlgorithm::FactoryCalibration:
    if (raw.pm_25 != 0.0f) {
      corrected_pm25 = correction.scaling_factor * raw.pm_25 + correction.intercept;
    }
    break;
  case Pm25CorrectionAlgorithm::CustomViaPm03Count:
  case Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count:
  case Pm25CorrectionAlgorithm::Pms5003Batch:
    if (!raw.is_pm_03_pc_valid() || !std::isfinite(raw.pm_03_pc)) {
      return MeasuresInvalid::PM;
    }
    corrected_pm25 = correction.scaling_factor * raw.pm_03_pc + correction.intercept;
    // Validate before the batch fallback so overflow cannot masquerade as a valid reading.
    if (!std::isfinite(corrected_pm25)) {
      return MeasuresInvalid::PM;
    }
    if (correction.algorithm == Pm25CorrectionAlgorithm::Pms5003Batch &&
        corrected_pm25 >= PM25_BATCH_CORRECTION_LIMIT) {
      corrected_pm25 = raw.pm_25;
    }
    break;
  }

  if (!std::isfinite(corrected_pm25)) {
    return MeasuresInvalid::PM;
  }
  corrected_pm25 = std::max(0.0f, corrected_pm25);

  if (correction.algorithm == Pm25CorrectionAlgorithm::Epa2021 || correction.use_epa2021) {
    if (!ambient.is_hum_valid()) {
      return raw.pm_25;
    }
    corrected_pm25 = epa_2021_pm25(corrected_pm25, ambient.humidity);
  }

  return std::isfinite(corrected_pm25) ? std::max(0.0f, corrected_pm25) : MeasuresInvalid::PM;
}

TempHumData apply_temp_hum_corrections(const TempHumData &raw, const LinearCorrection &temperature,
                                       const LinearCorrection &humidity) {
  TempHumData corrected{};
  if (raw.is_temp_valid() && is_linear_correction_valid(temperature)) {
    const float value = correct_linear_value(raw.temperature, temperature);
    if (std::isfinite(value) && value >= MeasuresRange::MIN_VALID_TEMP &&
        value <= MeasuresRange::MAX_VALID_TEMP) {
      corrected.temperature = value;
    }
  }
  if (raw.is_hum_valid() && is_linear_correction_valid(humidity)) {
    const float value = correct_linear_value(raw.humidity, humidity);
    if (std::isfinite(value) && value >= MeasuresRange::MIN_VALID_HUM &&
        value <= MeasuresRange::MAX_VALID_HUM) {
      corrected.humidity = value;
    }
  }
  return corrected;
}

MeasuresAGo apply_measurement_corrections(const MeasuresAGo &raw,
                                          const MeasurementCorrections &corrections) {
  MeasuresAGo corrected = raw;
  corrected.temp_hum_a =
      apply_temp_hum_corrections(raw.temp_hum_a, corrections.temperature, corrections.humidity);
  corrected.pm_a.pm_25 = apply_pm25_correction(raw.pm_a, raw.temp_hum_a, corrections.pm25);
  return corrected;
}
