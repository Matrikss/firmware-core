/**
 * AirGradient OneOpenAir — Named correction settings
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#ifndef OOA_CORRECTIONS_H
#define OOA_CORRECTIONS_H

#include "measurement_corrections.h"

#include <string>

// Preserve the wire name, including the batch identifier, in settings and config responses.
struct Pm25CorrectionSettings {
  std::string algorithm = "none";
  Pm25Correction correction{};

  bool operator==(const Pm25CorrectionSettings &) const = default;
};

struct LinearCorrectionSettings {
  std::string algorithm = "none";
  LinearCorrection correction{};

  bool operator==(const LinearCorrectionSettings &) const = default;
};

struct CorrectionSettings {
  Pm25CorrectionSettings pm25{};
  LinearCorrectionSettings temperature{};
  LinearCorrectionSettings humidity{};

  bool operator==(const CorrectionSettings &) const = default;
};

// Validate names and coefficients before deriving shared calculation settings.
// The name is authoritative; any existing correction.algorithm is replaced in the output.
// On failure, leave out unchanged. Names are case-sensitive; PM batch names use the slr_ prefix.
bool resolve_pm25_correction(const Pm25CorrectionSettings &settings, Pm25Correction &out);
bool resolve_linear_correction(const LinearCorrectionSettings &settings, LinearCorrection &out);
bool resolve_measurement_corrections(const CorrectionSettings &settings,
                                     MeasurementCorrections &out);

// Derive Indoor measurements on demand from raw readings and resolved settings.
Measures apply_corrections(const Measures &raw, const CorrectionSettings &settings);

#endif // OOA_CORRECTIONS_H
