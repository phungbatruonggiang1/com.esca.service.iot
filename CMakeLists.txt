cmake_minimum_required(VERSION 3.16)
project(esca-iot VERSION 0.1.0 LANGUAGES CXX)

# The connectivity services of the ESCA platform (SDD-22, SDD-23):
#   esca-iotd   things, profiles, polling, rules, uplink   vn.sparc.esca.Iot1
#   esca-bled   BLE central and set-up peripheral         vn.sparc.esca.Ble1

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(ESCACORE REQUIRED IMPORTED_TARGET esca-core)

add_compile_options(-Wall -Wextra)

add_library(iot-logic STATIC
    src/iot/expr.cpp src/iot/profile.cpp src/iot/adapters.cpp
    src/iot/scheduler.cpp src/iot/rules.cpp src/iot/mqtt.cpp)
target_include_directories(iot-logic PUBLIC src/iot)
target_link_libraries(iot-logic PUBLIC nlohmann_json::nlohmann_json Threads::Threads)

add_executable(esca-iotd src/iot/main.cpp)
target_link_libraries(esca-iotd PRIVATE iot-logic PkgConfig::ESCACORE)
add_library(ble-logic STATIC src/ble/logic.cpp)
target_include_directories(ble-logic PUBLIC src/ble)
add_executable(esca-bled src/ble/main.cpp)
target_link_libraries(esca-bled PRIVATE ble-logic PkgConfig::ESCACORE)
install(TARGETS esca-iotd esca-bled RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

install(DIRECTORY data/systemd/ DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system)
install(DIRECTORY data/dbus/ DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/system.d)
install(DIRECTORY data/defaults/ DESTINATION ${CMAKE_INSTALL_DATADIR}/esca)

option(ESCA_IOT_TESTS "Build the tests" ON)
if(ESCA_IOT_TESTS)
    add_executable(iot-test test/iot_test.cpp)
    target_link_libraries(iot-test PRIVATE iot-logic)
    add_executable(ble-test test/ble_test.cpp)
    target_link_libraries(ble-test PRIVATE ble-logic)
    enable_testing()
    add_test(NAME iot-test COMMAND iot-test)
    add_test(NAME ble-test COMMAND ble-test)
endif()
