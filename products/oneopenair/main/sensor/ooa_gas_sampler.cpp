/**
 * AirGradient OneOpenAir — SGP41 acquisition
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */
#include "ooa_gas_sampler.h"

#include <algorithm>

#include "ag_log.h"

namespace {
constexpr char TAG[] = "GasSampler";
constexpr uint32_t CONDITIONING_MS = 10000;
constexpr uint32_t QUEUE_DEPTH = 6; // Buffer up to six unread gas samples.
constexpr uint32_t TASK_STACK_BYTES = 4096;
constexpr uint32_t TASK_PRIORITY = 6; // Above the general sensor producer.
constexpr uint32_t MIN_WAIT_MS = 10;  // One scheduler tick.
} // namespace

GasSampler::GasSampler(TVOCNOxSensor &sensor) : _sensor(sensor) {}

GasSampler::~GasSampler() { stop(); }

bool GasSampler::start(int tvoc_learning_offset, int nox_learning_offset) {
  if (_task) {
    return true;
  }

  _samples = RTOS::queue_create(QUEUE_DEPTH, sizeof(GasSample));
  if (!_samples) {
    return false;
  }

  _ambient_mutex.emplace();
  if (!_ambient_mutex->is_valid() || !_stopped.create()) {
    release_resources();
    return false;
  }

  if (!begin_sampling(tvoc_learning_offset, nox_learning_offset)) {
    stop();
    return false;
  }
  const bool started =
      RTOS::task_create(task_entry, "gas_sampler", TASK_STACK_BYTES, this, TASK_PRIORITY, &_task);
  if (!started) {
    stop();
    return false;
  }
  return true;
}

void GasSampler::stop() {
  if (_task) {
    RTOS::task_notify_send(_task, 0);
    _stopped.take();
    _task = nullptr;
  }
  if (_samples && !_sensor.stop_measurement()) {
    AG_LOGW(TAG, "Failed to stop gas measurement");
  }
  release_resources();
}

void GasSampler::release_resources() {
  RTOS::queue_delete(_samples);
  _samples = nullptr;
  _ambient_mutex.reset();
  _stopped.destroy();
}

void GasSampler::task_entry(void *arg) {
  auto &sampler = *static_cast<GasSampler *>(arg);
  for (;;) {
    const auto remaining_ms = sampler.sample_due();
    const auto wait_ms = std::max(MIN_WAIT_MS, remaining_ms);
    uint32_t signal = 0;
    if (RTOS::task_notify_wait(&signal, wait_ms)) {
      break;
    }
  }
  sampler._stopped.give();
  RTOS::task_delete(nullptr);
}

bool GasSampler::begin_sampling(int tvoc_learning_offset, int nox_learning_offset) {
  if (!_samples) {
    return false;
  }
  const bool configured =
      _gas_index.configure(SAMPLE_INTERVAL_MS, tvoc_learning_offset, nox_learning_offset);
  if (!configured) {
    return false;
  }
  if (!_sensor.start_conditioning()) {
    return false;
  }
  _next_read_ms = RTOS::get_time_ms() + CONDITIONING_MS;
  return true;
}

uint32_t GasSampler::sample_due() {
  if (!_samples) {
    return SAMPLE_INTERVAL_MS;
  }
  const auto now = RTOS::get_time_ms();
  if (now < _next_read_ms) {
    return static_cast<uint32_t>(_next_read_ms - now);
  }

  _ambient_mutex->lock();
  const auto ambient = _ambient;
  _ambient_mutex->unlock();
  if (ambient.is_valid()) {
    _sensor.set_compensation(ambient.temperature, ambient.humidity);
  }

  const auto sampled_at_ms = RTOS::get_time_ms();
  TVOCNOxData raw{};
  TVOCNOxData data{};
  if (_sensor.read(raw)) {
    data = _gas_index.process(raw);
  }
  const GasSample sample{sampled_at_ms, data};
  if (!RTOS::queue_send(_samples, &sample)) {
    AG_LOGW(TAG, "Gas sample queue full, dropped reading");
  }

  // Stay on the original cadence even when a bus read or scheduling delay spans a deadline.
  const auto end_ms = RTOS::get_time_ms();
  const auto wait_ms = SAMPLE_INTERVAL_MS - (end_ms - _next_read_ms) % SAMPLE_INTERVAL_MS;
  _next_read_ms = end_ms + wait_ms;
  return static_cast<uint32_t>(wait_ms);
}

void GasSampler::set_compensation(const TempHumData &ambient) {
  if (!_ambient_mutex) {
    return;
  }
  _ambient_mutex->lock();
  _ambient = ambient;
  _ambient_mutex->unlock();
}

bool GasSampler::receive(GasSample &sample, uint32_t timeout_ms) {
  return _samples && RTOS::queue_receive(_samples, &sample, timeout_ms);
}
