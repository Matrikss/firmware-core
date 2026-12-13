#include "services/ble_battery_service.h"
#include "fake_ble.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <limits>

TEST_CASE("BAS registers readable and notifiable standard characteristics", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server, AgBleProperty::READ_AUTHEN));
  REQUIRE(server.services.size() == 1);
  const auto &service = server.services.at("180F");
  CHECK(service.started);
  REQUIRE(service.characteristics.size() == 2);
  for (const auto &entry : service.characteristics) {
    CHECK(entry.second.properties ==
          (AgBleProperty::READ | AgBleProperty::NOTIFY | AgBleProperty::READ_AUTHEN));
  }
  CHECK(server.advertised_services.empty());
  CHECK(server.battery_level().value.empty());
  // No optional fields; installed battery, both power sources unknown.
  CHECK(server.battery_status().value == std::vector<uint8_t>{0x00, 0x15, 0x00});
}

TEST_CASE("BAS reports registration failure", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  SECTION("service") { server.fail_service = "180F"; }
  SECTION("level") { server.fail_characteristic = "2A19"; }
  SECTION("status") { server.fail_characteristic = "2BED"; }
  SECTION("start") { server.service_start_ok = false; }
  CHECK_FALSE(battery.init(server));
  battery.reset();
  server.deinit();
  battery.update(BleBatteryState{}, true);
}

TEST_CASE("BAS publishes valid percentages without wrapping or fabricating invalid values",
          "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server));
  auto &level = server.battery_level();
  level.subscribed = true;
  BleBatteryState state;

  SECTION("valid range and truncation") {
    const float percentage = GENERATE(0.0f, 1.0f, 42.9f, 99.9f, 100.0f);
    state.percentage = percentage;
    battery.update(state, true);
    CHECK(level.value == std::vector<uint8_t>{static_cast<uint8_t>(percentage)});
    REQUIRE(level.notifications.size() == 1);
    CHECK(level.notifications.back() == level.value);
  }
  SECTION("unavailable before first sample and after a valid sample") {
    const float invalid =
        GENERATE(-1.0f, -0.1f, 100.1f, 255.0f, std::numeric_limits<float>::infinity(),
                 std::numeric_limits<float>::quiet_NaN());
    state.percentage = invalid;
    battery.update(state, true);
    CHECK(level.value.empty());
    CHECK(level.notify_attempts == 0);
    state.percentage = 47;
    battery.update(state, true);
    state.percentage = invalid;
    battery.update(state, true);
    CHECK(level.value == std::vector<uint8_t>{47});
    CHECK(level.notifications.size() == 1);
  }
}

TEST_CASE("BAS encodes power states and notifies each characteristic independently", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server));
  auto &level = server.battery_level();
  auto &status = server.battery_status();
  level.subscribed = status.subscribed = true;
  BleBatteryState state;
  state.percentage = 50;
  state.wired_power = BleBatteryExternalPower::No;
  state.wireless_power = BleBatteryExternalPower::No;
  state.charge_state = BleBatteryChargeState::DischargingActive;
  battery.update(state, true);
  CHECK(status.value == std::vector<uint8_t>{0x00, 0x41, 0x00});
  battery.update(state, true);
  CHECK(level.notifications.size() == 1);
  CHECK(status.notifications.size() == 1);

  state.percentage = 51;
  battery.update(state, true);
  CHECK(level.notifications.size() == 2);
  CHECK(status.notifications.size() == 1);

  state.wired_power = BleBatteryExternalPower::Yes;
  state.charge_state = BleBatteryChargeState::Charging;
  battery.update(state, true);
  CHECK(status.value == std::vector<uint8_t>{0x00, 0x23, 0x00});
  CHECK(level.notifications.size() == 2);
  CHECK(status.notifications.size() == 2);

  state.charge_state = BleBatteryChargeState::DischargingInactive;
  battery.update(state, true);
  CHECK(status.value == std::vector<uint8_t>{0x00, 0x63, 0x00});
  CHECK(status.notifications.size() == 3);

  state.present = false;
  battery.update(state, true);
  CHECK(level.value == std::vector<uint8_t>{0});
  CHECK(status.value == std::vector<uint8_t>{0x00, 0x02, 0x00});
}

TEST_CASE("BAS notifications are best effort and never retried", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server));
  auto &level = server.battery_level();
  auto &status = server.battery_status();
  BleBatteryState state;
  state.percentage = 50;
  battery.update(state, true); // No subscribers yet.
  CHECK(level.notifications.empty());
  CHECK(level.value == std::vector<uint8_t>{50});
  CHECK(level.notify_attempts == 1);
  CHECK(status.notify_attempts == 1);
  level.subscribed = status.subscribed = true;
  battery.update(state, true);
  CHECK(level.notifications.empty());
  CHECK(level.notify_attempts == 1);
  CHECK(status.notify_attempts == 1);

  level.notify_ok = false;
  state.percentage = 49;
  battery.update(state, true);
  CHECK(level.notify_attempts == 2);
  CHECK(level.notifications.empty());
  CHECK(level.value == std::vector<uint8_t>{49});

  level.notify_ok = true;
  battery.update(state, true);
  CHECK(level.notify_attempts == 2);
  CHECK(level.notifications.empty());

  state.percentage = 48;
  battery.update(state, true);
  REQUIRE(level.notifications.size() == 1);
  CHECK(level.notifications.back() == std::vector<uint8_t>{48});
}

TEST_CASE("BAS refreshes reads while disconnected and sends current values on reconnect", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server));
  auto &level = server.battery_level();
  auto &status = server.battery_status();
  level.subscribed = status.subscribed = true;
  BleBatteryState state;
  state.percentage = 80;
  battery.update(state, true);
  state.percentage = 79;
  state.wired_power = BleBatteryExternalPower::Yes;
  battery.update(state, false);
  CHECK(level.value == std::vector<uint8_t>{79});
  CHECK(level.notifications.size() == 1);
  battery.update(state, false); // Authentication has not completed.
  CHECK(level.notifications.size() == 1);
  battery.update(state, true);
  REQUIRE(level.notifications.size() == 2);
  CHECK(level.notifications.back() == std::vector<uint8_t>{79});
  CHECK(status.notifications.size() == 2);
  battery.update(state, false);
  battery.update(state, true); // An unchanged reconnect needs only a Read.
  CHECK(level.notifications.size() == 2);
  CHECK(status.notifications.size() == 2);

  battery.reset();
  server.deinit();
  battery.update(state, true); // Safe after the GATT objects were destroyed.
  REQUIRE(battery.init(server));
  CHECK(server.battery_level().value.empty());
  battery.update(state, false);
  CHECK(server.battery_level().value == std::vector<uint8_t>{79});
}

TEST_CASE("BAS retries storage failure before notifying the new value", "[bas]") {
  FakeBleServer server;
  BleBatteryService battery;
  REQUIRE(battery.init(server));
  auto &level = server.battery_level();
  auto &status = server.battery_status();
  level.subscribed = status.subscribed = true;
  BleBatteryState state;
  state.percentage = 80;
  battery.update(state, true);
  level.store_ok = status.store_ok = false;
  state.percentage = 79;
  state.wired_power = BleBatteryExternalPower::Yes;
  battery.update(state, true);
  CHECK(level.notifications.size() == 1);
  CHECK(status.notifications.size() == 1);
  level.store_ok = status.store_ok = true;
  battery.update(state, true);
  CHECK(level.notifications.back() == std::vector<uint8_t>{79});
  CHECK(level.notifications.size() == 2);
  CHECK(status.notifications.size() == 2);
}
