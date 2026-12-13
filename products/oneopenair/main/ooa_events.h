/**
 * AirGradient OneOpenAir — Application events
 *
 * Defines the tagged payloads copied through the event queue.
 *
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#ifndef OOA_EVENTS_H
#define OOA_EVENTS_H

#include <cstdint>
#include <type_traits>

#include "ooa_types.h"

enum class EventType : uint8_t {
  SensorDataReady,
  TouchChanged,
  Co2CalibrationDone,
  Co2AbcPeriodDone,
  TvocNoxLearningOffsetDone,
};

struct TouchEvent {
  TouchPad pad;
  TouchAction action;
};

struct Event {
  EventType type;
  union {
    SensorData sensor_data;
    TouchEvent touch;
    uint8_t co2_cal_result;                  // Co2CalibrationResult
    uint8_t co2_abc_result;                  // Co2AbcPeriodResult
    uint8_t tvoc_nox_learning_offset_result; // TvocNoxLearningOffsetResult
  };
};

static_assert(std::is_trivially_copyable_v<Event>, "The RTOS queue copies events by value");

#endif // OOA_EVENTS_H
