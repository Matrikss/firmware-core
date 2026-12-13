add_library(ble_battery_test_support
    ../services/ble_battery_service.cpp
)
target_include_directories(ble_battery_test_support PUBLIC ..)
target_compile_definitions(ble_battery_test_support PUBLIC TEST_HOST)

add_executable(ble_battery_tests ble_battery_service.tests.cpp)
target_link_libraries(ble_battery_tests PRIVATE ble_battery_test_support Catch2::Catch2WithMain)
catch_discover_tests(ble_battery_tests)
