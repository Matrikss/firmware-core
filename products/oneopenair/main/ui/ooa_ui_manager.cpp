/**
 * AirGradient OneOpenAir — UI manager
 *
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include "ooa_ui_manager.h"

#include <cmath>

namespace {

// Plot settings per trend view: decimals kept in Plot::points and the axis
// step in shown units.
struct PlotFormat {
  uint8_t decimals;
  uint16_t axis_step;
};
constexpr uint64_t MS_PER_MINUTE = 60 * 1000;
constexpr PlotFormat CO2_PLOT{0, 100};
constexpr PlotFormat PM25_PLOT{0, 5};
constexpr PlotFormat TEMP_PLOT{1, 1};
constexpr PlotFormat RH_PLOT{0, 5};

Screen screen_for(ui_model::View view) {
  switch (view) {
  case ui_model::View::Co2:
    return Screen::Co2Glance;
  case ui_model::View::Pm25:
    return Screen::Pm25Glance;
  case ui_model::View::Co2Trend:
    return Screen::Co2Trend;
  case ui_model::View::Pm25Trend:
    return Screen::Pm25Trend;
  case ui_model::View::TempTrend:
    return Screen::TempTrend;
  case ui_model::View::RhTrend:
    return Screen::RhTrend;
  case ui_model::View::System:
    return Screen::System;
  case ui_model::View::Summary:
  case ui_model::View::Count:
    break;
  }
  return Screen::Summary;
}

const char *level_name(ui_model::View view, const Measures &readings) {
  switch (view) {
  case ui_model::View::Co2:
    if (readings.co2.is_valid()) {
      const auto category = air_quality::co2_to_category(readings.co2.co2);
      return ui_model::level_name(category);
    }
    break;
  case ui_model::View::Pm25:
    if (readings.pm_a.is_pm_25_valid()) {
      const int aqi = air_quality::pm25_to_us_aqi(readings.pm_a.pm_25);
      const auto category = air_quality::us_aqi_to_category(aqi);
      return ui_model::level_name(category);
    }
    break;
  default:
    break;
  }
  return "";
}

} // namespace

void UIManager::close_buckets(uint64_t now_ms) {
  if (_bucket_end_ms == 0) {
    _bucket_end_ms = now_ms + BUCKET_MS;
    return;
  }
  // After a long pause, at most one span of gaps is needed.
  int closed = 0;
  while (now_ms >= _bucket_end_ms && closed < Trend::POINTS) {
    for (Trend &trend : _trends) {
      trend.close_bucket();
    }
    _bucket_end_ms += BUCKET_MS;
    ++closed;
  }
  if (now_ms >= _bucket_end_ms) {
    _bucket_end_ms = now_ms + BUCKET_MS;
  }
}

void UIManager::set_device_info(const DeviceInfo &device) { _device = device; }

void UIManager::add_sample(const SensorData &sample, uint64_t now_ms) {
  close_buckets(now_ms);
  switch (sample.type) {
  case SensorType::CO2:
    if (sample.co2.is_valid()) {
      trend(Metric::Co2).add(static_cast<float>(sample.co2.co2));
    }
    break;
  case SensorType::PM:
    if (sample.pm.is_pm_25_valid() && std::isfinite(sample.pm.pm_25)) {
      trend(Metric::Pm25).add(sample.pm.pm_25);
    }
    if (sample.pm.is_pm_03_pc_valid() && std::isfinite(sample.pm.pm_03_pc)) {
      trend(Metric::Pm03Count).add(sample.pm.pm_03_pc);
    }
    break;
  case SensorType::TempHum:
    if (sample.temp_hum.is_temp_valid()) {
      trend(Metric::Temp).add(sample.temp_hum.temperature);
    }
    if (sample.temp_hum.is_hum_valid()) {
      trend(Metric::Rh).add(sample.temp_hum.humidity);
    }
    break;
  case SensorType::Gas:
  case SensorType::Pressure:
    break;
  }
}

int16_t UIManager::make_plot_point(Metric metric, int index, float scale,
                                   const CorrectionSettings &corrections,
                                   bool display_compensated_values) const {
  float value;
  if (!trend(metric).at(index, value)) {
    return Plot::GAP;
  }
  if (display_compensated_values) {
    if (metric == Metric::Pm25) {
      PMData pm{.pm_25 = value};
      TempHumData ambient;
      float input;
      // All histories share the bucket clock, including gaps and ring-buffer rollover.
      if (trend(Metric::Pm03Count).at(index, input)) {
        pm.pm_03_pc = input;
      }
      if (trend(Metric::Rh).at(index, input)) {
        ambient.humidity = input;
      }
      pm.pm_25 = apply_pm25_correction(pm, ambient, corrections.pm25.correction);
      if (!pm.is_pm_25_valid()) {
        return Plot::GAP;
      }
      value = pm.pm_25;
    } else if (metric == Metric::Temp || metric == Metric::Rh) {
      const bool is_temperature = metric == Metric::Temp;
      TempHumData raw;
      if (is_temperature) {
        raw.temperature = value;
      } else {
        raw.humidity = value;
      }
      const auto corrected = apply_temp_hum_corrections(raw, corrections.temperature.correction,
                                                        corrections.humidity.correction);
      if (is_temperature) {
        if (!corrected.is_temp_valid()) {
          return Plot::GAP;
        }
        value = corrected.temperature;
      } else {
        if (!corrected.is_hum_valid()) {
          return Plot::GAP;
        }
        value = corrected.humidity;
      }
    }
  }
  const float rounded = std::round(value * scale);
  if (std::isfinite(rounded) && rounded > Plot::GAP && rounded <= INT16_MAX) {
    return static_cast<int16_t>(rounded);
  }
  return Plot::GAP;
}

Plot UIManager::make_plot(Metric metric, const CorrectionSettings &corrections,
                          bool display_compensated_values) const {
  PlotFormat format{};
  switch (metric) {
  case Metric::Co2:
    format = CO2_PLOT;
    break;
  case Metric::Pm25:
    format = PM25_PLOT;
    break;
  case Metric::Temp:
    format = TEMP_PLOT;
    break;
  case Metric::Rh:
    format = RH_PLOT;
    break;
  case Metric::Pm03Count:
  case Metric::Count:
    return {};
  }
  Plot plot;
  plot.decimals = format.decimals;
  plot.axis_step = format.axis_step;
  plot.span_min = PLOT_SPAN_MIN;
  const auto &history = trend(metric);
  plot.count = static_cast<uint8_t>(history.size());
  const float scale = std::pow(10.0f, format.decimals);
  for (int i = 0; i < plot.count; ++i) {
    plot.points[i] = make_plot_point(metric, i, scale, corrections, display_compensated_values);
  }
  return plot;
}

DisplayUpdate UIManager::build_update(const Measures &raw_readings,
                                      const CorrectionSettings &corrections,
                                      bool display_compensated_values, uint64_t now_ms,
                                      ui_model::Redraw redraw) const {
  DisplayUpdate update{};
  DisplayValues &values = update.values;
  values.screen = screen_for(_state.view);
  if (display_compensated_values) {
    values.readings = apply_corrections(raw_readings, corrections);
  } else {
    values.readings = raw_readings;
  }
  values.page = static_cast<uint8_t>(_state.view);
  values.page_count = static_cast<uint8_t>(ui_model::VIEW_COUNT);
  switch (_state.view) {
  case ui_model::View::Co2:
  case ui_model::View::Pm25: {
    const auto level = level_name(_state.view, values.readings);
    values.data = GlanceData{level};
    break;
  }
  case ui_model::View::Co2Trend: {
    const auto plot = make_plot(Metric::Co2, corrections, display_compensated_values);
    values.data = TrendData{plot};
    break;
  }
  case ui_model::View::Pm25Trend: {
    const auto plot = make_plot(Metric::Pm25, corrections, display_compensated_values);
    values.data = TrendData{plot};
    break;
  }
  case ui_model::View::TempTrend: {
    const auto plot = make_plot(Metric::Temp, corrections, display_compensated_values);
    values.data = TrendData{plot};
    break;
  }
  case ui_model::View::RhTrend: {
    const auto plot = make_plot(Metric::Rh, corrections, display_compensated_values);
    values.data = TrendData{plot};
    break;
  }
  case ui_model::View::System: {
    const auto uptime_min = static_cast<uint32_t>(now_ms / MS_PER_MINUTE);
    SystemData system{_device, uptime_min};
    ui_model::sensor_status(system.sensors, sizeof(system.sensors), raw_readings);
    values.data = system;
    break;
  }
  case ui_model::View::Summary:
  case ui_model::View::Count:
    break;
  }
  switch (redraw) {
  case ui_model::Redraw::None:
    break;
  case ui_model::Redraw::Partial:
    update.refresh = {Refresh::Partial, true};
    break;
  case ui_model::Redraw::Fast:
    update.refresh = {Refresh::Fast, true};
    break;
  case ui_model::Redraw::Full:
    update.refresh = {Refresh::Full, true};
    break;
  }
  return update;
}

ui_model::Result UIManager::handle_touch(const TouchEvent &touch) {
  switch (touch.action) {
  case TouchAction::Pressed:
    if (touch.pad == TouchPad::Left) {
      return ui_model::handle(_state, ui_model::Input::Left);
    }
    if (touch.pad == TouchPad::Right) {
      return ui_model::handle(_state, ui_model::Input::Right);
    }
    break;
  case TouchAction::ShortPress:
    if (touch.pad == TouchPad::Select) {
      return ui_model::handle(_state, ui_model::Input::Middle);
    }
    break;
  case TouchAction::LongPress:
    if (touch.pad == TouchPad::Select) {
      return ui_model::handle(_state, ui_model::Input::Hold);
    }
    break;
  }
  return {};
}
