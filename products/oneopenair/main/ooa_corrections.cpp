/**
 * AirGradient OneOpenAir — Correction name resolution
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include "ooa_corrections.h"

bool resolve_pm25_correction(const Pm25CorrectionSettings &settings, Pm25Correction &out) {
  Pm25Correction resolved = settings.correction;
  const auto &name = settings.algorithm;
  if (name == "none") {
    resolved.algorithm = Pm25CorrectionAlgorithm::None;
  } else if (name == "epa_2021") {
    resolved.algorithm = Pm25CorrectionAlgorithm::Epa2021;
  } else if (name == "custom") {
    resolved.algorithm = Pm25CorrectionAlgorithm::CustomViaPm03Count;
  } else if (name == "factory_calibration") {
    // ONE factory calibration uses particle counts; the existing GO enum uses PM2.5 mass.
    resolved.algorithm = Pm25CorrectionAlgorithm::FactoryCalibrationViaPm03Count;
  } else if (name == "custom_via_pm25_raw") {
    resolved.algorithm = Pm25CorrectionAlgorithm::CustomViaPm25Raw;
  } else if (name.starts_with("slr_") && name.find('\0') == std::string::npos) {
    // Legacy ONE selects the batch formula by prefix and uses the supplied coefficients.
    resolved.algorithm = Pm25CorrectionAlgorithm::Pms5003Batch;
  } else {
    return false;
  }
  if (!is_pm25_correction_valid(resolved)) {
    return false;
  }
  out = resolved;
  return true;
}

bool resolve_linear_correction(const LinearCorrectionSettings &settings, LinearCorrection &out) {
  LinearCorrection resolved = settings.correction;
  if (settings.algorithm == "none") {
    resolved.algorithm = LinearCorrectionAlgorithm::None;
  } else if (settings.algorithm == "custom") {
    resolved.algorithm = LinearCorrectionAlgorithm::Custom;
  } else {
    return false;
  }
  if (!is_linear_correction_valid(resolved)) {
    return false;
  }
  out = resolved;
  return true;
}

bool resolve_measurement_corrections(const CorrectionSettings &settings,
                                     MeasurementCorrections &out) {
  MeasurementCorrections resolved;
  if (!resolve_pm25_correction(settings.pm25, resolved.pm25) ||
      !resolve_linear_correction(settings.temperature, resolved.temperature) ||
      !resolve_linear_correction(settings.humidity, resolved.humidity)) {
    return false;
  }
  out = resolved;
  return true;
}

Measures apply_corrections(const Measures &raw, const CorrectionSettings &settings) {
  Measures corrected = raw;
  corrected.pm_a.pm_25 = apply_pm25_correction(raw.pm_a, raw.temp_hum_a, settings.pm25.correction);
  corrected.temp_hum_a = apply_temp_hum_corrections(raw.temp_hum_a, settings.temperature.correction,
                                                    settings.humidity.correction);
  return corrected;
}
