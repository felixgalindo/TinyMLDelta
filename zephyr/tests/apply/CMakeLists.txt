# ztest suite for the TinyMLDelta Zephyr port. This repository is added as a
# Zephyr module here, so the suite builds without a west manifest entry.
#
# License: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(tinymldelta_apply_test)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../fixtures)

# The port conformance program (docs/porting-guide.md), run through this port.
set(TMD_CONFORMANCE ${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/conformance)
target_sources(app PRIVATE ${TMD_CONFORMANCE}/tmd_conformance.c)
target_include_directories(app PRIVATE ${TMD_CONFORMANCE})
