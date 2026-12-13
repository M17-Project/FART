# The Cortex-M33 front end of the LinHT (README.md). The firmware is
# built with arm-none-eabi-gcc by firmware/Makefile and the kernel module
# by kmod/Makefile; this file builds the A55 side, which any Linux host
# can build and test.
#   fart-m33        runs the firmware from the A55 and writes its events
#   linht_m33       the record rings of the shared region (m33_ring.c), the
#                   table of NPU networks (m33_npu.c), the observation of
#                   an own burst as the firmware runs it (m33_obs.c) and
#                   the sample path of the backend linht-m33 (radio_m33.c),
#                   which uses the keyer and the backend interface of
#                   src/radio
add_library(linht_m33 STATIC m33_ring.c m33_npu.c m33_obs.c radio_m33.c)
target_include_directories(linht_m33 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(linht_m33 PRIVATE ${PROJECT_SOURCE_DIR}/src/radio)
target_link_libraries(linht_m33 PUBLIC fart_fe fart_radio otxcal)

add_executable(fart-m33 fart-m33.c)
target_link_libraries(fart-m33 PRIVATE linht_m33 m)

if(BUILD_TESTING)
  add_executable(test_m33_ring tests/test_m33_ring.c)
  target_link_libraries(test_m33_ring PRIVATE linht_m33)
  add_test(NAME m33_ring COMMAND test_m33_ring)
  add_executable(test_m33_npu tests/test_m33_npu.c)
  target_link_libraries(test_m33_npu PRIVATE linht_m33)
  add_test(NAME m33_npu COMMAND test_m33_npu)
  add_executable(test_m33_obs tests/test_m33_obs.c
    ${PROJECT_SOURCE_DIR}/lib/otxcal/tests/synth.c)
  target_include_directories(test_m33_obs PRIVATE ${PROJECT_SOURCE_DIR}/lib/otxcal/tests)
  target_link_libraries(test_m33_obs PRIVATE linht_m33 m)
  add_test(NAME m33_obs COMMAND test_m33_obs)
  set_tests_properties(m33_obs PROPERTIES LABELS otxcal)
  add_executable(test_radio_m33 tests/test_radio_m33.c)
  target_link_libraries(test_radio_m33 PRIVATE linht_m33 Threads::Threads)
  add_test(NAME radio_m33 COMMAND test_radio_m33)
  set_tests_properties(radio_m33 PROPERTIES LABELS radio TIMEOUT 60)
endif()
