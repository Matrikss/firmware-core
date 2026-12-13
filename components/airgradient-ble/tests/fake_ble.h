#pragma once

#include "hal/ble_server.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

class FakeBleCharacteristic : public AgBleCharacteristic {
public:
  bool set_value(const uint8_t *data, size_t len) override {
    if (!store_ok) {
      return false;
    }
    value.assign(data, data + len);
    return true;
  }
  bool notify() override { return notify(value.data(), value.size()); }
  bool notify(const uint8_t *data, size_t len) override {
    ++notify_attempts;
    if (!subscribed || !notify_ok) {
      return false;
    }
    notifications.emplace_back(data, data + len);
    return true;
  }
  void set_write_callback(AgBleWriteCallback callback) override { write = std::move(callback); }

  uint16_t properties = 0;
  bool subscribed = false;
  bool store_ok = true;
  bool notify_ok = true;
  unsigned notify_attempts = 0;
  std::vector<uint8_t> value;
  std::vector<std::vector<uint8_t>> notifications;
  AgBleWriteCallback write;
};

class FakeBleGattService : public AgBleGattService {
public:
  AgBleCharacteristic *add_characteristic(const char *uuid, uint16_t properties) override {
    if (fail_characteristic == uuid) {
      return nullptr;
    }
    auto &characteristic = characteristics[uuid];
    characteristic.properties = properties;
    return &characteristic;
  }
  bool start() override {
    started = start_ok;
    return started;
  }

  std::map<std::string, FakeBleCharacteristic> characteristics;
  std::string fail_characteristic;
  bool start_ok = true;
  bool started = false;
};

class FakeBleServer : public AgBleServer {
public:
  bool init(const char *) override { return true; }
  void deinit() override {
    ++deinit_count;
    services.clear();
    authenticated = false;
    advertising = false;
  }
  bool set_security(AgBleIoCapability, uint8_t) override { return true; }
  bool delete_all_bonds() override { return true; }
  AgBleGattService *add_service(const char *uuid) override {
    if (fail_service == uuid) {
      return nullptr;
    }
    auto &service = services[uuid];
    service.fail_characteristic = fail_characteristic;
    service.start_ok = service_start_ok;
    return &service;
  }
  bool set_advertising_name(const char *) override { return true; }
  bool add_advertised_service_uuid(const char *uuid) override {
    advertised_services.emplace_back(uuid);
    return true;
  }
  bool set_manufacturer_data(const uint8_t *, size_t) override { return true; }
  bool set_advertising_interval(uint32_t) override { return true; }
  bool start_advertising() override {
    advertising = true;
    return true;
  }
  bool stop_advertising() override {
    advertising = false;
    return true;
  }
  void set_connect_callback(AgBleConnectCallback callback) override {
    connect = std::move(callback);
  }
  void set_disconnect_callback(AgBleDisconnectCallback callback) override {
    disconnect = std::move(callback);
  }
  void set_passkey_display_callback(AgBlePasskeyDisplayCallback) override {}
  void set_auth_complete_callback(AgBleAuthCompleteCallback) override {}
  bool is_peer_authenticated() const override { return authenticated; }

  FakeBleCharacteristic &battery_level() { return services.at("180F").characteristics.at("2A19"); }
  FakeBleCharacteristic &battery_status() { return services.at("180F").characteristics.at("2BED"); }

  std::map<std::string, FakeBleGattService> services;
  std::vector<std::string> advertised_services;
  std::string fail_service;
  std::string fail_characteristic;
  bool service_start_ok = true;
  bool authenticated = false;
  bool advertising = false;
  unsigned deinit_count = 0;
  AgBleConnectCallback connect;
  AgBleDisconnectCallback disconnect;
};
