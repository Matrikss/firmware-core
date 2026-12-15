/**
 * AirGradient OneOpenAir — Display worker test access
 *
 * CC BY-SA 4.0 Attribution-ShareAlike 4.0 International License
 */

#ifndef OOA_DISPLAY_SERVICE_TEST_ACCESS_H
#define OOA_DISPLAY_SERVICE_TEST_ACCESS_H

#include <catch2/catch_test_macros.hpp>

#include "display/ooa_display_service.h"

class DisplayServiceTestAccess {
public:
  // Host RTOS tasks are stepped synchronously.
  static void attach_worker(DisplayService &service) {
    REQUIRE(service._finished.create());
    service._task = &service;
  }
  static uint32_t step(DisplayService &service) { return service.refresh_if_due(); }
  static const DisplayValues &latest(const DisplayService &service) { return service._latest; }
};

#endif // OOA_DISPLAY_SERVICE_TEST_ACCESS_H
