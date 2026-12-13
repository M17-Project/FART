# otxcal: online TX DC calibration (README.md). The folder builds on its
# own (cmake -S lib/otxcal -B build-otxcal) or inside another project
# (add_subdirectory). Nothing here uses the rest of the FART tree.
cmake_minimum_required(VERSION 3.16)
project(otxcal LANGUAGES C)

set(OTXCAL_TAPS 3 CACHE STRING "TX taps per regressor of otxcal (1 or 3)")

add_library(otxcal STATIC otxcal.c)
target_include_directories(otxcal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(otxcal PUBLIC OTX_TAPS=${OTXCAL_TAPS})
set_target_properties(otxcal PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON
                                        C_EXTENSIONS OFF)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  # Single precision only, as on a Cortex-M33 with FPv5-SP.
  target_compile_options(otxcal PRIVATE -Wall -Wextra -Wshadow
    -Werror=double-promotion -Werror=float-conversion -ffp-contract=off)
endif()
if(NOT WIN32)
  target_link_libraries(otxcal PUBLIC m)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(CTest)
endif()
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
