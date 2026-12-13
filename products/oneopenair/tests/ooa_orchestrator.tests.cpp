/**
 * AirGradient OneOpenAir — Orchestrator tests
 *
 * Checks event delivery and watchdog timing while the event queue is busy or idle.
 *
 * AirGradient
 * https://airgradient.com
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <limits>
#include <string>

#include "ooa_event_queue_fixture.h"
#include "ooa_display_service_test_access.h"
#include "display/ooa_display_service.h"
#include "led/ooa_led_service.h"
#include "ooa_orchestrator.h"
#include "ooa_settings.h"
#include "fake_config_store.h"
#include "periodic_timer.h"
#include "sensor/ooa_sensor_producer.h"
#include "services/sensor_manager.h"
#include "touch/ooa_touch_service.h"

namespace {

struct CorrectionFixture : EventQueueFixture {
  Sensors sensors{};
  SensorProducer producer{events, sensors};
  PeriodicTimer watchdog{[] {}};
  LedService leds;
  const gpio::Operations gpio_ops{};
  TouchService touch{gpio::Hal{gpio_ops}};
  DisplayService display;
  FakeConfigStore store;
  Settings settings{store};
  Orchestrator orchestrator{events, {producer, touch, leds, display, watchdog}, settings};

  CorrectionFixture() {
    DisplayServiceTestAccess::attach_worker(display);
    REQUIRE(watchdog.start(1000, rtos.now_ms));
  }

  void publish(const SensorData &sample) {
    const Event event{.type = EventType::SensorDataReady, .sensor_data = sample};
    REQUIRE(RTOS::queue_send(events, &event));
    REQUIRE(orchestrator.process_next_event());
  }

  const DisplayValues &shown() const { return DisplayServiceTestAccess::latest(display); }

  void press(TouchPad pad) {
    const Event event{.type = EventType::TouchChanged, .touch = {pad, TouchAction::Pressed}};
    REQUIRE(RTOS::queue_send(events, &event));
    REQUIRE(orchestrator.process_next_event());
  }

  void show(ui_model::View view) {
    while (shown().page != static_cast<uint8_t>(view)) {
      press(TouchPad::Right);
    }
  }

  Plot plot(ui_model::View view) {
    show(view);
    return std::get<TrendData>(shown().data).plot;
  }

  void close_bucket(uint64_t now_ms) {
    rtos.now_ms = now_ms;
    publish({.type = SensorType::Pressure, .pressure = {1000.0f}});
  }
};

SettingsData correction_settings(bool display_corrected = true) {
  SettingsData target;
  target.display_compensated_values = display_corrected;
  target.corrections.pm25.algorithm = "custom_via_pm25_raw";
  target.corrections.pm25.correction.scaling_factor = 2.0f;
  target.corrections.temperature.algorithm = "custom";
  target.corrections.temperature.correction.intercept = -2.0f;
  target.corrections.humidity.algorithm = "custom";
  target.corrections.humidity.correction.intercept = 5.0f;
  return target;
}

TEST_CASE_METHOD(EventQueueFixture,
                 "OneOpenAir handles sensor and touch events and feeds the watchdog when due",
                 "[oneopenair][orchestrator]") {
  unsigned feeds = 0;
  PeriodicTimer timer([&feeds] { ++feeds; });
  Sensors sensors{};
  SensorProducer sensor_producer(events, sensors);
  LedService led_service;
  const gpio::Operations gpio_ops{};
  TouchService touch_service(gpio::Hal{gpio_ops});
  DisplayService display_service;
  FakeConfigStore store;
  Settings settings(store);
  Orchestrator orchestrator(
      events, {sensor_producer, touch_service, led_service, display_service, timer}, settings);
  REQUIRE(timer.start(100, rtos.now_ms));
  const Event event{.type = EventType::SensorDataReady,
                    .sensor_data = {.type = SensorType::Pressure, .pressure = {1001.0f}}};
  REQUIRE(RTOS::queue_send(events, &event));
  rtos.now_ms = 40;

  REQUIRE(orchestrator.process_next_event());
  CHECK(rtos.last_timeout_ms == 60);
  CHECK(feeds == 0);
  CHECK_FALSE(orchestrator.process_next_event());
  CHECK(rtos.last_timeout_ms == 60);
  CHECK(feeds == 1);

  rtos.now_ms = 200;
  REQUIRE(RTOS::queue_send(events, &event));
  REQUIRE(orchestrator.process_next_event());
  CHECK(rtos.last_timeout_ms == 0);
  CHECK(feeds == 2);

  const Event touch{.type = EventType::TouchChanged,
                    .touch = {TouchPad::Select, TouchAction::Pressed}};
  REQUIRE(RTOS::queue_send(events, &touch));
  rtos.now_ms = 300;
  REQUIRE(orchestrator.process_next_event());
  CHECK(feeds == 3);
}

TEST_CASE_METHOD(CorrectionFixture,
                 "OneOpenAir applies saved corrections and preserves raw readings",
                 "[oneopenair][orchestrator][corrections]") {
  const bool compensated = GENERATE(false, true);
  Settings writer(store);
  REQUIRE(writer.update(SettingsSource::Local, correction_settings(compensated)) ==
          SettingsUpdateResult::Applied);
  REQUIRE(settings.load() == ConfigStoreResult::OK);
  (void)orchestrator.start();
  CHECK_FALSE(shown().readings.pm_a.is_pm_25_valid());
  publish(
      {.type = SensorType::PM,
       .pm = {
           .pm_01 = 1.0f, .pm_25 = 5.0f, .pm_10 = 20.0f, .pm_25_sp = 8.0f, .pm_03_pc = 1000.0f}});
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 40.0f}});
  publish({.type = SensorType::CO2, .co2 = {600}});
  publish({.type = SensorType::Gas, .gas = {50, 12345, 2, 23456}});
  publish({.type = SensorType::Pressure, .pressure = {1000.0f, 100.0f}});

  const auto &readings = shown().readings;
  CHECK(readings.pm_a.pm_01 == 1.0f);
  CHECK(readings.pm_a.pm_10 == 20.0f);
  CHECK(readings.pm_a.pm_25_sp == 8.0f);
  CHECK(readings.pm_a.pm_03_pc == 1000.0f);
  CHECK(readings.co2.co2 == 600);
  CHECK(readings.tvoc_nox.tvoc_index == 50);
  CHECK(readings.tvoc_nox.tvoc_raw == 12345);
  CHECK(readings.tvoc_nox.nox_index == 2);
  CHECK(readings.tvoc_nox.nox_raw == 23456);
  CHECK(readings.pressure.pressure == 1000.0f);
  CHECK(readings.pressure.altitude == 100.0f);
  CHECK_FALSE(readings.pm_b.is_pm_25_valid());
  CHECK(shown().readings.pm_a.pm_25 == (compensated ? 10.0f : 5.0f));
  CHECK(shown().readings.temp_hum_a.temperature == (compensated ? 20.0f : 22.0f));
  CHECK(shown().readings.temp_hum_a.humidity == (compensated ? 45.0f : 40.0f));
  show(ui_model::View::Pm25);
  CHECK(std::string(std::get<GlanceData>(shown().data).level) ==
        (compensated ? "Moderate" : "Good"));

  auto target = settings.data();
  target.display_compensated_values = !compensated;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  press(TouchPad::Right);
  CHECK(shown().readings.pm_a.pm_25 == (compensated ? 5.0f : 10.0f));
  CHECK(shown().readings.temp_hum_a.temperature == (compensated ? 22.0f : 20.0f));
  CHECK(shown().readings.temp_hum_a.humidity == (compensated ? 40.0f : 45.0f));
}

TEST_CASE_METHOD(CorrectionFixture, "OneOpenAir recalculates EPA PM from raw humidity events",
                 "[oneopenair][orchestrator][corrections]") {
  auto target = correction_settings();
  target.corrections.pm25.algorithm = "epa_2021";
  target.corrections.humidity.correction.scaling_factor = 0.5f;
  target.corrections.humidity.correction.intercept = 0.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 20.0f}});
  CHECK(shown().readings.pm_a.pm_25 == 20.0f);
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 50.0f}});
  CHECK(shown().readings.pm_a.pm_25 == Catch::Approx(11.92f));
  CHECK(shown().readings.temp_hum_a.humidity == 25.0f);
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 70.0f}});
  CHECK(shown().readings.pm_a.pm_25 == Catch::Approx(10.196f));
  publish({.type = SensorType::TempHum, .temp_hum = {.temperature = 22.0f}});
  CHECK(shown().readings.pm_a.pm_25 == 20.0f); // Shared EPA fallback when humidity expires.
  CHECK_FALSE(shown().readings.temp_hum_a.is_hum_valid());
}

TEST_CASE_METHOD(CorrectionFixture, "OneOpenAir count corrections require both PM mass and counts",
                 "[oneopenair][orchestrator][corrections]") {
  auto target = correction_settings();
  target.corrections.pm25.algorithm =
      GENERATE("custom", "factory_calibration", "slr_PMS5003_20231030");
  target.corrections.pm25.correction.scaling_factor = 0.02f;
  target.corrections.pm25.correction.intercept = 1.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  // SPS30 has valid mass readings but no PM0.3 count.
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  CHECK_FALSE(shown().readings.pm_a.is_pm_25_valid());
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f, .pm_03_pc = 1000.0f}});
  CHECK(shown().readings.pm_a.pm_25 == Catch::Approx(21.0f));
  publish({.type = SensorType::PM, .pm = {.pm_03_pc = 1000.0f}});
  CHECK_FALSE(shown().readings.pm_a.is_pm_25_valid());
}

TEST_CASE_METHOD(CorrectionFixture,
                 "OneOpenAir corrections preserve field-specific invalid readings",
                 "[oneopenair][orchestrator][corrections]") {
  auto target = correction_settings();
  target.corrections.pm25.correction.intercept = 10.0f;
  target.corrections.temperature.correction.intercept = 50.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  const auto invalid_pm = GENERATE(MeasuresInvalid::PM, std::numeric_limits<float>::quiet_NaN(),
                                   std::numeric_limits<float>::infinity());
  publish({.type = SensorType::PM, .pm = {.pm_25 = invalid_pm}});
  CHECK(shown().readings.pm_a.pm_25 == MeasuresInvalid::PM);
  publish({.type = SensorType::TempHum, .temp_hum = {.humidity = 40.0f}});
  CHECK_FALSE(shown().readings.temp_hum_a.is_temp_valid());
  CHECK(shown().readings.temp_hum_a.humidity == 45.0f);
  publish({.type = SensorType::TempHum, .temp_hum = {.temperature = 20.0f}});
  CHECK(shown().readings.temp_hum_a.temperature == 70.0f);
  CHECK_FALSE(shown().readings.temp_hum_a.is_hum_valid());
  publish({.type = SensorType::TempHum, .temp_hum = {100.0f, 98.0f}});
  CHECK_FALSE(shown().readings.temp_hum_a.is_temp_valid());
  CHECK_FALSE(shown().readings.temp_hum_a.is_hum_valid());
  target.display_compensated_values = false;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  press(TouchPad::Right);
  CHECK(shown().readings.temp_hum_a.temperature == 100.0f);
  CHECK(shown().readings.temp_hum_a.humidity == 98.0f);
}

TEST_CASE_METHOD(CorrectionFixture, "OneOpenAir uses runtime corrections on the next redraw",
                 "[oneopenair][orchestrator][corrections]") {
  REQUIRE(settings.update(SettingsSource::Local, correction_settings()) ==
          SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 40.0f}});
  REQUIRE(shown().readings.pm_a.pm_25 == 20.0f);
  auto target = settings.data();
  target.corrections.pm25.correction.scaling_factor = 3.0f;
  target.corrections.temperature.correction.intercept = -4.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  const auto notifications = rtos.task_notifications;
  REQUIRE_FALSE(orchestrator.process_next_event());
  CHECK(rtos.task_notifications == notifications);
  CHECK(shown().readings.pm_a.pm_25 == 20.0f);
  press(TouchPad::Right);
  CHECK(rtos.task_notifications == notifications + 1); // Immediate display request.
  CHECK(shown().readings.pm_a.pm_25 == 30.0f);
  CHECK(shown().readings.temp_hum_a.temperature == 18.0f);
  publish({.type = SensorType::CO2, .co2 = {600}});
  press(TouchPad::Right);
  CHECK(shown().readings.pm_a.pm_25 ==
        30.0f); // Never apply the factor to an already corrected value.
}

TEST_CASE_METHOD(CorrectionFixture, "Rejected settings do not change OneOpenAir measurement views",
                 "[oneopenair][orchestrator][corrections]") {
  REQUIRE(settings.update(SettingsSource::Local, correction_settings()) ==
          SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  auto target = settings.data();
  auto expected = SettingsUpdateResult::Invalid;
  SECTION("invalid correction") { target.corrections.pm25.algorithm = "unknown"; }
  SECTION("failed storage") {
    target.corrections.pm25.correction.scaling_factor = 3.0f;
    store.commit_should_fail = true;
    expected = SettingsUpdateResult::StorageError;
  }
  REQUIRE(settings.update(SettingsSource::Local, target) == expected);
  const auto notifications = rtos.task_notifications;
  REQUIRE_FALSE(orchestrator.process_next_event());
  CHECK(rtos.task_notifications == notifications);
  CHECK(shown().readings.pm_a.pm_25 == 20.0f);
  press(TouchPad::Right);
  CHECK(shown().readings.pm_a.pm_25 == 20.0f);
}

TEST_CASE_METHOD(CorrectionFixture,
                 "System sensor health uses raw measurements when corrections are unavailable",
                 "[oneopenair][orchestrator][corrections]") {
  auto target = correction_settings();
  target.corrections.pm25.algorithm = "factory_calibration";
  target.corrections.temperature.correction.intercept = 200.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 40.0f}});
  publish({.type = SensorType::CO2, .co2 = {600}});
  publish({.type = SensorType::Gas, .gas = {.tvoc_raw = 12345}});
  publish({.type = SensorType::Pressure, .pressure = {1000.0f}});
  show(ui_model::View::System);
  CHECK_FALSE(shown().readings.pm_a.is_pm_25_valid());
  CHECK_FALSE(shown().readings.temp_hum_a.is_temp_valid());
  CHECK(std::string(std::get<SystemData>(shown().data).sensors) == "All OK");
  publish({.type = SensorType::PM, .pm = {}});
  CHECK(std::string(std::get<SystemData>(shown().data).sensors) == "Check PM2.5");
}

TEST_CASE_METHOD(CorrectionFixture,
                 "OneOpenAir corrects trends using each history point's raw inputs",
                 "[oneopenair][orchestrator][corrections]") {
  const bool compensated = GENERATE(false, true);
  auto target = correction_settings(compensated);
  target.corrections.pm25.algorithm = "epa_2021";
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 50.0f}});
  publish({.type = SensorType::PM, .pm = {.pm_25 = 20.0f}});
  rtos.now_ms = UIManager::BUCKET_MS / 2;
  publish({.type = SensorType::TempHum, .temp_hum = {22.0f, 70.0f}});
  REQUIRE(shown().readings.pm_a.pm_25 == Catch::Approx(compensated ? 10.196f : 20.0f));
  close_bucket(UIManager::BUCKET_MS);
  const auto pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 1);
  CHECK(pm.points[0] == (compensated ? 11 : 20)); // Raw PM20 and raw RH60 for this point.
  const auto temperature = plot(ui_model::View::TempTrend);
  REQUIRE(temperature.count == 1);
  CHECK(temperature.points[0] == (compensated ? 200 : 220));
  const auto humidity = plot(ui_model::View::RhTrend);
  REQUIRE(humidity.count == 1);
  CHECK(humidity.points[0] == (compensated ? 65 : 60));
}

TEST_CASE_METHOD(CorrectionFixture, "Correction changes preserve history and open samples",
                 "[oneopenair][orchestrator][corrections]") {
  REQUIRE(settings.update(SettingsSource::Local, correction_settings()) ==
          SettingsUpdateResult::Applied);
  publish({.type = SensorType::CO2, .co2 = {600}});
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f, .pm_03_pc = 1000.0f}});
  publish({.type = SensorType::TempHum, .temp_hum = {20.0f, 40.0f}});
  close_bucket(UIManager::BUCKET_MS);
  REQUIRE(plot(ui_model::View::Co2Trend).count == 1);
  REQUIRE(plot(ui_model::View::Pm25Trend).count == 1);
  REQUIRE(plot(ui_model::View::TempTrend).count == 1);
  REQUIRE(plot(ui_model::View::RhTrend).count == 1);
  rtos.now_ms = UIManager::BUCKET_MS + 1;
  publish({.type = SensorType::CO2, .co2 = {700}});
  publish({.type = SensorType::PM, .pm = {.pm_25 = 20.0f, .pm_03_pc = 1000.0f}});
  publish({.type = SensorType::TempHum, .temp_hum = {30.0f, 50.0f}});
  auto target = settings.data();
  int16_t expected_pm[] = {20, 40};
  int16_t expected_temp[] = {180, 280};
  int16_t expected_rh[] = {45, 55};
  SECTION("PM correction changes") {
    target.corrections.pm25.correction.scaling_factor = 3.0f;
    expected_pm[0] = 30;
    expected_pm[1] = 60;
  }
  SECTION("temperature correction changes") {
    target.corrections.temperature.correction.intercept = -4.0f;
    expected_temp[0] = 160;
    expected_temp[1] = 260;
  }
  SECTION("humidity correction changes without changing raw humidity for PM") {
    target.corrections.humidity.correction.intercept = 10.0f;
    expected_rh[0] = 50;
    expected_rh[1] = 60;
  }
  SECTION("selection changes") {
    target.display_compensated_values = false;
    expected_pm[0] = 10;
    expected_pm[1] = 20;
    expected_temp[0] = 200;
    expected_temp[1] = 300;
    expected_rh[0] = 40;
    expected_rh[1] = 50;
  }
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  ++rtos.now_ms;
  press(TouchPad::Right);
  CHECK(plot(ui_model::View::Pm25Trend).count == 1);
  CHECK(plot(ui_model::View::Pm25Trend).points[0] == expected_pm[0]);
  CHECK(plot(ui_model::View::TempTrend).count == 1);
  CHECK(plot(ui_model::View::TempTrend).points[0] == expected_temp[0]);
  CHECK(plot(ui_model::View::RhTrend).count == 1);
  CHECK(plot(ui_model::View::RhTrend).points[0] == expected_rh[0]);
  CHECK(plot(ui_model::View::Co2Trend).points[0] == 600);

  close_bucket(2 * UIManager::BUCKET_MS);
  const auto pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 2);
  CHECK(pm.points[0] == expected_pm[0]);
  CHECK(pm.points[1] == expected_pm[1]);
  const auto temperature = plot(ui_model::View::TempTrend);
  REQUIRE(temperature.count == 2);
  CHECK(temperature.points[0] == expected_temp[0]);
  CHECK(temperature.points[1] == expected_temp[1]);
  const auto humidity = plot(ui_model::View::RhTrend);
  REQUIRE(humidity.count == 2);
  CHECK(humidity.points[0] == expected_rh[0]);
  CHECK(humidity.points[1] == expected_rh[1]);
  const auto co2 = plot(ui_model::View::Co2Trend);
  REQUIRE(co2.count == 2);
  CHECK(co2.points[1] == 700);
}

TEST_CASE_METHOD(CorrectionFixture,
                 "OneOpenAir recalculates retained trends when the display selection changes",
                 "[oneopenair][orchestrator][corrections]") {
  REQUIRE(settings.update(SettingsSource::Local, correction_settings(false)) ==
          SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  close_bucket(UIManager::BUCKET_MS);
  auto target = settings.data();
  target.corrections.pm25.correction.scaling_factor = 3.0f;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  press(TouchPad::Right);
  CHECK(shown().readings.pm_a.pm_25 == 10.0f);
  auto pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 1);
  CHECK(pm.points[0] == 10);
  target.display_compensated_values = true;
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  press(TouchPad::Right);
  CHECK(shown().readings.pm_a.pm_25 == 30.0f);
  CHECK(plot(ui_model::View::Pm25Trend).count == 1);
  CHECK(plot(ui_model::View::Pm25Trend).points[0] == 30);
  close_bucket(2 * UIManager::BUCKET_MS);
  pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 2);
  CHECK(pm.points[0] == 30);
  CHECK(pm.points[1] == Plot::GAP); // Display refresh is not a new measurement.
  publish({.type = SensorType::PM, .pm = {.pm_25 = 20.0f}});
  close_bucket(3 * UIManager::BUCKET_MS);
  pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 3);
  CHECK(pm.points[0] == 30);
  CHECK(pm.points[1] == Plot::GAP);
  CHECK(pm.points[2] == 60);
}

TEST_CASE_METHOD(CorrectionFixture, "OneOpenAir records gaps for unavailable corrected PM values",
                 "[oneopenair][orchestrator][corrections]") {
  auto target = correction_settings();
  target.corrections.pm25.algorithm = "custom";
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  publish({.type = SensorType::PM, .pm = {.pm_25 = 10.0f}});
  close_bucket(UIManager::BUCKET_MS);
  const auto pm = plot(ui_model::View::Pm25Trend);
  REQUIRE(pm.count == 1);
  CHECK(pm.points[0] == Plot::GAP);
  CHECK_FALSE(shown().readings.pm_a.is_pm_25_valid());
  target.corrections.pm25.algorithm = "none";
  REQUIRE(settings.update(SettingsSource::Local, target) == SettingsUpdateResult::Applied);
  press(TouchPad::Right);
  CHECK(plot(ui_model::View::Pm25Trend).points[0] == 10);
}

} // namespace
