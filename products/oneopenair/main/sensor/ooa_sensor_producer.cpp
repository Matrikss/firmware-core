/**
 * AirGradient OneOpenAir — Sensor sampling
 *
 * Schedules each sensor independently and publishes its readings to the event queue.
 *
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include "ooa_sensor_producer.h"

#include <algorithm>
#include <cmath>

#include "ag_log.h"
#include "ooa_events.h"
#include "services/sensor_manager.h"

namespace {
constexpr char TAG[] = "SensorProducer";
constexpr uint32_t TASK_STACK_BYTES = 4096;
constexpr uint32_t TASK_PRIORITY = 5;
constexpr uint32_t MIN_TASK_WAIT_MS = 10; // One tick with the product's 100 Hz scheduler.
constexpr uint32_t COMMAND_QUEUE_DEPTH = 4;
constexpr uint32_t CALIBRATION_CHECK_INTERVAL_MS = 5000;
constexpr int CALIBRATION_MAX_ATTEMPTS = 12;
constexpr int MAX_ABC_DAYS = 200;
constexpr int MIN_LEARNING_HOURS = 1;
constexpr int MAX_LEARNING_HOURS = 1000;

bool learning_offsets_valid(int tvoc, int nox) {
  const bool tvoc_valid = tvoc >= MIN_LEARNING_HOURS && tvoc <= MAX_LEARNING_HOURS;
  const bool nox_valid = nox >= MIN_LEARNING_HOURS && nox <= MAX_LEARNING_HOURS;
  return tvoc_valid && nox_valid;
}

} // namespace

SensorProducer::SensorProducer(RtosQueueHandle events, const Sensors &sensors)
    : _events(events), _sensors(sensors), _gas_timer([this] { sample_gas(); }),
      _co2_timer([this] { sample_co2(); }), _pm_timer([this] { sample_pm(); }),
      _temp_hum_timer([this] { sample_temp_hum(); }),
      _pressure_timer([this] { sample_pressure(); }) {
  if (sensors.tvoc_nox) {
    _gas.emplace(*sensors.tvoc_nox);
  }
}

SensorProducer::~SensorProducer() { RTOS::queue_delete(_commands); }

bool SensorProducer::start(const Config &config) {
  if (_commands) {
    return true;
  }
  if (config.co2_abc_days < 0 || config.co2_abc_days > MAX_ABC_DAYS) {
    return false;
  }
  if (!learning_offsets_valid(config.tvoc_learning_offset, config.nox_learning_offset)) {
    return false;
  }
  _config = config;
  _commands = RTOS::queue_create(COMMAND_QUEUE_DEPTH, sizeof(Command));
  if (!_commands) {
    return false;
  }
  if (!RTOS::task_create(task_entry, "sensor_producer", TASK_STACK_BYTES, this, TASK_PRIORITY,
                         nullptr)) {
    RTOS::queue_delete(_commands);
    _commands = nullptr;
    return false;
  }
  return true;
}

bool SensorProducer::request_co2_calibration() {
  const Command command{.type = CommandType::CalibrateCo2};
  return RTOS::queue_send(_commands, &command);
}

bool SensorProducer::request_co2_abc_period(int days) {
  if (days < 0 || days > MAX_ABC_DAYS) {
    return false;
  }
  const Command command{.type = CommandType::SetCo2AbcPeriod, .days = days};
  return RTOS::queue_send(_commands, &command);
}

bool SensorProducer::request_tvoc_nox_learning_offsets(int tvoc_learning_offset,
                                                       int nox_learning_offset) {
  if (!learning_offsets_valid(tvoc_learning_offset, nox_learning_offset)) {
    return false;
  }
  const Command command{.type = CommandType::SetTvocNoxLearningOffsets,
                        .tvoc_learning_offset = tvoc_learning_offset,
                        .nox_learning_offset = nox_learning_offset};
  return RTOS::queue_send(_commands, &command);
}

void SensorProducer::task_entry(void *arg) { static_cast<SensorProducer *>(arg)->run(); }

void SensorProducer::run() {
  apply_startup_settings();
  begin_sampling();
  for (;;) {
    process_next_sample();
  }
}

void SensorProducer::apply_startup_settings() {
  const auto abc_result = set_co2_abc_period_days(_config.co2_abc_days);
  if (abc_result == Co2AbcPeriodResult::Failed) {
    AG_LOGW(TAG, "Failed to apply startup CO2 ABC period: %d days", _config.co2_abc_days);
  } else {
    AG_LOGI(TAG, "Startup CO2 ABC period: result=%u", static_cast<unsigned>(abc_result));
  }

  if (!_gas) {
    return;
  }
  const auto learning_result =
      set_tvoc_nox_learning_offsets(_config.tvoc_learning_offset, _config.nox_learning_offset);
  if (learning_result == TvocNoxLearningOffsetResult::Failed) {
    AG_LOGW(TAG, "Failed to apply startup TVOC/NOx learning offsets");
  } else {
    AG_LOGI(TAG, "Startup TVOC/NOx learning offsets applied");
  }
}

void SensorProducer::begin_sampling() {
  const auto now = RTOS::get_time_ms();
  if (_gas) {
    (void)_gas_timer.start(GasSampler::SAMPLE_INTERVAL_MS, now);
  }
  if (_sensors.co2) {
    (void)_co2_timer.start(CO2_INTERVAL_MS, now);
  }
  if (_sensors.pms_a) {
    (void)_pm_timer.start(PM_INTERVAL_MS, now);
  }
  if (_sensors.temp_hum) {
    (void)_temp_hum_timer.start(TEMP_HUM_INTERVAL_MS, now);
  }
  if (_sensors.pressure) {
    (void)_pressure_timer.start(PRESSURE_INTERVAL_MS, now);
  }
}

void SensorProducer::process_next_sample() {
  const auto timeout_ms = std::max(MIN_TASK_WAIT_MS, sample_due());
  Command command{};
  if (_commands && RTOS::queue_receive(_commands, &command, timeout_ms)) {
    handle_command(command);
  }
}

void SensorProducer::handle_command(const Command &command) {
  Event event{};
  switch (command.type) {
  case CommandType::CalibrateCo2: {
    const auto result = calibrate_co2();
    event.type = EventType::Co2CalibrationDone;
    event.co2_cal_result = static_cast<uint8_t>(result);
    break;
  }
  case CommandType::SetCo2AbcPeriod: {
    const auto result = set_co2_abc_period_days(command.days);
    event.type = EventType::Co2AbcPeriodDone;
    event.co2_abc_result = static_cast<uint8_t>(result);
    break;
  }
  case CommandType::SetTvocNoxLearningOffsets: {
    const auto result =
        set_tvoc_nox_learning_offsets(command.tvoc_learning_offset, command.nox_learning_offset);
    event.type = EventType::TvocNoxLearningOffsetDone;
    event.tvoc_nox_learning_offset_result = static_cast<uint8_t>(result);
    break;
  }
  }
  if (!RTOS::queue_send(_events, &event, UINT32_MAX)) {
    AG_LOGW(TAG, "Sensor command result not delivered");
  }
}

Co2CalibrationResult SensorProducer::calibrate_co2() {
  if (!_sensors.co2 || !_sensors.co2->supports_calibration()) {
    return Co2CalibrationResult::Unsupported;
  }
  if (!_sensors.co2->do_baseline_calibration()) {
    return Co2CalibrationResult::Failed;
  }

  AG_LOGI(TAG, "CO2 baseline calibration started");
  _co2.clear();
  for (int attempt = 0; attempt < CALIBRATION_MAX_ATTEMPTS; ++attempt) {
    RTOS::delay_ms(CALIBRATION_CHECK_INTERVAL_MS);
    if (_sensors.co2->is_baseline_calibration_done()) {
      return Co2CalibrationResult::Success;
    }
  }
  return Co2CalibrationResult::Failed;
}

Co2AbcPeriodResult SensorProducer::set_co2_abc_period_days(int days) {
  if (!_sensors.co2 || !_sensors.co2->supports_abc_period_configuration()) {
    return Co2AbcPeriodResult::Unsupported;
  }
  AG_LOGI(TAG, "Applying CO2 ABC period: %d days", days);
  const int sensor_days = days == 0 ? -1 : days;
  if (!_sensors.co2->set_abc_period_days(sensor_days)) {
    return Co2AbcPeriodResult::Failed;
  }
  return Co2AbcPeriodResult::Success;
}

TvocNoxLearningOffsetResult SensorProducer::set_tvoc_nox_learning_offsets(int tvoc_learning_offset,
                                                                          int nox_learning_offset) {
  if (!_gas) {
    return TvocNoxLearningOffsetResult::Unsupported;
  }
  _gas->stop();
  _tvoc_index.clear();
  _tvoc_raw.clear();
  _nox_index.clear();
  _nox_raw.clear();
  if (!_gas->start(tvoc_learning_offset, nox_learning_offset)) {
    return TvocNoxLearningOffsetResult::Failed;
  }
  return TvocNoxLearningOffsetResult::Success;
}

uint32_t SensorProducer::sample_due() {
  // A bus read may block. Check each subsequent sensor against a fresh clock.
  for (auto *timer : {&_temp_hum_timer, &_co2_timer, &_pm_timer, &_pressure_timer, &_gas_timer}) {
    timer->run_if_due(RTOS::get_time_ms());
  }
  const auto now = RTOS::get_time_ms();
  return std::min({_temp_hum_timer.remaining_ms(now), _co2_timer.remaining_ms(now),
                   _pm_timer.remaining_ms(now), _pressure_timer.remaining_ms(now),
                   _gas_timer.remaining_ms(now)});
}

void SensorProducer::sample_co2() {
  const auto sampled_at_ms = RTOS::get_time_ms();
  CO2Data data{};
  if (!_sensors.co2->read(data)) {
    data = {};
  }
  _co2.add(sampled_at_ms, data.co2, data.is_valid());
  const auto now = RTOS::get_time_ms();
  const CO2Data averaged_co2{.co2 = static_cast<int>(std::round(_co2.average(now)))};
  publish({.type = SensorType::CO2, .co2 = averaged_co2});
}

void SensorProducer::sample_pm() {
  const auto sampled_at_ms = RTOS::get_time_ms();
  PMData data{};
  if (!_sensors.pms_a->read(data)) {
    data = {};
  }
  _pm_01.add(sampled_at_ms, data.pm_01, data.is_pm_01_valid());
  _pm_25.add(sampled_at_ms, data.pm_25, data.is_pm_25_valid());
  _pm_10.add(sampled_at_ms, data.pm_10, data.is_pm_10_valid());
  _pm_01_sp.add(sampled_at_ms, data.pm_01_sp, data.is_pm_01_sp_valid());
  _pm_25_sp.add(sampled_at_ms, data.pm_25_sp, data.is_pm_25_sp_valid());
  _pm_10_sp.add(sampled_at_ms, data.pm_10_sp, data.is_pm_10_sp_valid());
  _pm_03_pc.add(sampled_at_ms, data.pm_03_pc, data.is_pm_03_pc_valid());
  _pm_05_pc.add(sampled_at_ms, data.pm_05_pc, data.is_pm_05_pc_valid());
  _pm_01_pc.add(sampled_at_ms, data.pm_01_pc, data.is_pm_01_pc_valid());
  _pm_25_pc.add(sampled_at_ms, data.pm_25_pc, data.is_pm_25_pc_valid());
  _pm_5_pc.add(sampled_at_ms, data.pm_5_pc, data.is_pm_5_pc_valid());
  _pm_10_pc.add(sampled_at_ms, data.pm_10_pc, data.is_pm_10_pc_valid());
  const auto now = RTOS::get_time_ms();
  const PMData averaged_pm{
      .pm_01 = _pm_01.average(now),
      .pm_25 = _pm_25.average(now),
      .pm_10 = _pm_10.average(now),
      .pm_01_sp = _pm_01_sp.average(now),
      .pm_25_sp = _pm_25_sp.average(now),
      .pm_10_sp = _pm_10_sp.average(now),
      .pm_03_pc = _pm_03_pc.average(now),
      .pm_05_pc = _pm_05_pc.average(now),
      .pm_01_pc = _pm_01_pc.average(now),
      .pm_25_pc = _pm_25_pc.average(now),
      .pm_5_pc = _pm_5_pc.average(now),
      .pm_10_pc = _pm_10_pc.average(now),
  };
  publish({.type = SensorType::PM, .pm = averaged_pm});
}

void SensorProducer::sample_temp_hum() {
  const auto sampled_at_ms = RTOS::get_time_ms();
  TempHumData data{};
  if (!_sensors.temp_hum->read(data)) {
    data = {};
  } else if (_gas && data.is_valid()) {
    _gas->set_compensation(data);
  }
  _temperature.add(sampled_at_ms, data.temperature, data.is_temp_valid());
  _humidity.add(sampled_at_ms, data.humidity, data.is_hum_valid());
  const auto now = RTOS::get_time_ms();
  const TempHumData averaged_temp_hum{
      .temperature = _temperature.average(now),
      .humidity = _humidity.average(now),
  };
  publish({.type = SensorType::TempHum, .temp_hum = averaged_temp_hum});
}

void SensorProducer::sample_pressure() {
  const auto sampled_at_ms = RTOS::get_time_ms();
  PressureData data{};
  if (!_sensors.pressure->read(data)) {
    data = {};
  }
  _pressure.add(sampled_at_ms, data.pressure, data.is_pressure_valid());
  _altitude.add(sampled_at_ms, data.altitude, data.is_altitude_valid());
  const auto now = RTOS::get_time_ms();
  const PressureData averaged_pressure{
      .pressure = _pressure.average(now),
      .altitude = _altitude.average(now),
  };
  publish({.type = SensorType::Pressure, .pressure = averaged_pressure});
}

void SensorProducer::sample_gas() {
  GasSample sample{};
  while (_gas->receive(sample, 0)) {
    _gas_started_sampling = true;
    _tvoc_index.add(sample.sampled_at_ms, sample.data.tvoc_index,
                    sample.data.is_tvoc_index_valid());
    _tvoc_raw.add(sample.sampled_at_ms, sample.data.tvoc_raw, sample.data.is_tvoc_raw_valid());
    _nox_index.add(sample.sampled_at_ms, sample.data.nox_index, sample.data.is_nox_index_valid());
    _nox_raw.add(sample.sampled_at_ms, sample.data.nox_raw, sample.data.is_nox_raw_valid());
  }
  if (!_gas_started_sampling) {
    return;
  }
  const auto now = RTOS::get_time_ms();
  const TVOCNOxData averaged_gas{
      .tvoc_index = static_cast<int>(std::round(_tvoc_index.average(now))),
      .tvoc_raw = static_cast<int>(std::round(_tvoc_raw.average(now))),
      .nox_index = static_cast<int>(std::round(_nox_index.average(now))),
      .nox_raw = static_cast<int>(std::round(_nox_raw.average(now))),
  };
  publish({.type = SensorType::Gas, .gas = averaged_gas});
}

void SensorProducer::publish(const SensorData &reading) {
  const Event event{.type = EventType::SensorDataReady, .sensor_data = reading};
  if (!RTOS::queue_send(_events, &event)) {
    AG_LOGW(TAG, "Event queue full, dropped sensor reading");
  }
}
