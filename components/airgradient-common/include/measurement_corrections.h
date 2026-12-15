/**
 * AirGradient measurement correction types and transforms.
 */

#ifndef MEASUREMENT_CORRECTIONS_H
#define MEASUREMENT_CORRECTIONS_H

#include <cstdint>

#include "measures_types.h"

enum class Pm25CorrectionAlgorithm : uint8_t {
  // Existing values are persisted by Go; append new algorithms without renumbering.
  None = 0,
  Epa2021 = 1,
  CustomViaPm25Raw = 2,
  FactoryCalibration = 3, // Uses raw PM2.5, unlike legacy ONE's count-based factory correction.
  CustomViaPm03Count = 4,
  FactoryCalibrationViaPm03Count = 5,
  Pms5003Batch = 6,
};

enum class LinearCorrectionAlgorithm : uint8_t {
  None,
  Custom,
};

struct Pm25Correction {
  Pm25CorrectionAlgorithm algorithm = Pm25CorrectionAlgorithm::None;
  float scaling_factor = 1.0f;
  float intercept = 0.0f;
  bool use_epa2021 = false;

  bool operator==(const Pm25Correction &other) const {
    return algorithm == other.algorithm && scaling_factor == other.scaling_factor &&
           intercept == other.intercept && use_epa2021 == other.use_epa2021;
  }
};

struct LinearCorrection {
  LinearCorrectionAlgorithm algorithm = LinearCorrectionAlgorithm::None;
  float scaling_factor = 1.0f;
  float intercept = 0.0f;

  bool operator==(const LinearCorrection &other) const {
    return algorithm == other.algorithm && scaling_factor == other.scaling_factor &&
           intercept == other.intercept;
  }
};

struct MeasurementCorrections {
  Pm25Correction pm25{};
  LinearCorrection temperature{};
  LinearCorrection humidity{};
};

bool is_pm25_correction_valid(const Pm25Correction &correction);
bool is_linear_correction_valid(const LinearCorrection &correction);
bool are_measurement_corrections_valid(const MeasurementCorrections &corrections);
bool measurement_corrections_equal(const MeasurementCorrections &lhs,
                                   const MeasurementCorrections &rhs);

/// Derive PM2.5 without modifying raw. Count algorithms use pm_03_pc in particles per 0.1 L.
/// Invalid raw PM2.5, required counts, settings or results return MeasuresInvalid::PM.
/// EPA uses raw ambient humidity; unavailable humidity falls back to the original raw PM2.5.
float apply_pm25_correction(const PMData &raw, const TempHumData &ambient,
                            const Pm25Correction &correction);

/// Correct each field independently; invalid inputs, settings or results remain unavailable.
TempHumData apply_temp_hum_corrections(const TempHumData &raw, const LinearCorrection &temperature,
                                       const LinearCorrection &humidity);

/// Return a derived view of @p raw. Storage and cloud callers must retain @p raw.
MeasuresAGo apply_measurement_corrections(const MeasuresAGo &raw,
                                          const MeasurementCorrections &corrections);

#endif // MEASUREMENT_CORRECTIONS_H
