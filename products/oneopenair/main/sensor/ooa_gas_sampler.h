/**
 * AirGradient OneOpenAir — SGP41 acquisition
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */
#pragma once

#include <optional>

#include "rtos.h"
#include "hal/tvoc_nox_sensor.h"
#include "services/gas_index_processor.h"

struct GasSample {
  uint64_t sampled_at_ms;
  TVOCNOxData data;
};

// Start/stop belong to the producer task. Only the worker reads while sampling is active.
class GasSampler {
public:
  static constexpr uint32_t SAMPLE_INTERVAL_MS = 1000;
  explicit GasSampler(TVOCNOxSensor &sensor);
  ~GasSampler();
  bool start(int tvoc_learning_offset, int nox_learning_offset);
  void stop();

  // Sensor producer side.
  void set_compensation(const TempHumData &ambient);
  bool receive(GasSample &sample, uint32_t timeout_ms);

  // Configure while stopped. Call sample_due only after successful conditioning startup.
  bool begin_sampling(int tvoc_learning_offset = GasIndexProcessor::DEFAULT_LEARNING_OFFSET_HOURS,
                      int nox_learning_offset = GasIndexProcessor::DEFAULT_LEARNING_OFFSET_HOURS);
  uint32_t sample_due();

private:
#ifdef TEST_HOST
  friend class SensorProducerTestAccess;
#endif
  static void task_entry(void *arg);
  void release_resources();

  TVOCNOxSensor &_sensor;
  GasIndexProcessor _gas_index;
  RtosQueueHandle _samples = nullptr;
  RtosTaskHandle _task = nullptr;
  RtosBinarySemaphore _stopped;
  std::optional<RtosMutex> _ambient_mutex;
  TempHumData _ambient{};
  uint64_t _next_read_ms = 0;
};
