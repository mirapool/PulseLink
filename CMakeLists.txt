cmake_minimum_required(VERSION 3.16)
project(clocklink LANGUAGES CXX)

if(NOT APPLE)
  message(FATAL_ERROR "clocklink is macOS-only (CoreMIDI)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Ableton Link SDK: third_party/link by default (see README), or -DLINK_DIR=...
set(LINK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/link" CACHE PATH "Ableton Link SDK checkout")
if(NOT EXISTS "${LINK_DIR}/AbletonLinkConfig.cmake")
  message(FATAL_ERROR
    "Ableton Link SDK not found at ${LINK_DIR}.\n"
    "Fetch it with:\n"
    "  git clone --branch Link-4.1.1 --recurse-submodules https://github.com/Ableton/link.git third_party/link")
endif()
include("${LINK_DIR}/AbletonLinkConfig.cmake")

find_library(COREMIDI CoreMIDI REQUIRED)
find_library(COREFOUNDATION CoreFoundation REQUIRED)

add_executable(clocklink
  src/main.cpp
  src/Bridge.cpp
  src/MidiInput.cpp
)
target_link_libraries(clocklink PRIVATE Ableton::Link ${COREMIDI} ${COREFOUNDATION})
target_compile_options(clocklink PRIVATE -Wall -Wextra)

# Virtual MIDI clock source for testing without DP.
add_executable(clocksim tools/clocksim.cpp)
target_link_libraries(clocksim PRIVATE ${COREMIDI} ${COREFOUNDATION})
target_compile_options(clocksim PRIVATE -Wall -Wextra)

# Unit test for the tempo estimator.
enable_testing()
add_executable(test_tempo tests/test_tempo.cpp)
target_include_directories(test_tempo PRIVATE src)
add_test(NAME tempo COMMAND test_tempo)

add_executable(test_bridge tests/test_bridge.cpp src/Bridge.cpp)
target_include_directories(test_bridge PRIVATE src)
target_link_libraries(test_bridge PRIVATE Ableton::Link ${COREMIDI} ${COREFOUNDATION})
add_test(NAME bridge COMMAND test_bridge)
