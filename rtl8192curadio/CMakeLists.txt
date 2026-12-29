# SPDX-License-Identifier: GPL-2.0-only
cmake_minimum_required(VERSION 3.20)
project(rtl8192curadio CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
add_compile_options(/W4 /permissive- /utf-8)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../radiocommon ${CMAKE_CURRENT_BINARY_DIR}/radiocommon)

# The firmware travels inside the program: a plugin is then one file.
set(FIRMWARE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(FIRMWARE_TEXT "// Generated from firmware/ by CMakeLists.txt.\n#pragma once\n#include <array>\n#include <cstdint>\nnamespace rtl8192cu {\n")
foreach(ITEM Tsmc:TMSC UmcA:A UmcB:B)
  string(REPLACE ":" ";" ITEM "${ITEM}")
  list(GET ITEM 0 NAME)
  list(GET ITEM 1 SUFFIX)
  set(FILE "${CMAKE_CURRENT_SOURCE_DIR}/firmware/rtl8192cufw_${SUFFIX}.bin")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FILE}")
  file(READ "${FILE}" HEX_TEXT HEX)
  string(LENGTH "${HEX_TEXT}" HEX_LENGTH)
  math(EXPR SIZE "${HEX_LENGTH} / 2")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," HEX_TEXT "${HEX_TEXT}")
  string(APPEND FIRMWARE_TEXT "inline constexpr std::array<uint8_t, ${SIZE}> kFirmware${NAME} = {${HEX_TEXT}};\n")
endforeach()
string(APPEND FIRMWARE_TEXT "} // namespace rtl8192cu\n")
file(GENERATE OUTPUT "${FIRMWARE_DIR}/firmware_data.h" CONTENT "${FIRMWARE_TEXT}")

add_library(rtl8192cu STATIC src/chip.cpp)
target_include_directories(rtl8192cu PUBLIC src "${FIRMWARE_DIR}")

add_executable(nekodrop-radio-rtl8192cu src/radio_main.cpp src/usb_device.cpp)
target_link_libraries(nekodrop-radio-rtl8192cu PRIVATE rtl8192cu radiocommon winusb setupapi advapi32)

add_executable(test-rtl8192cu tests/test_radio.cpp)
target_link_libraries(test-rtl8192cu PRIVATE rtl8192cu)
enable_testing()
add_test(NAME rtl8192cu COMMAND test-rtl8192cu)
