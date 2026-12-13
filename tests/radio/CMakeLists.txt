# Harness shared with tests/channeld: starts fart-channeld from the test.
add_library(fart_test_chanharness STATIC harness.c)
target_include_directories(fart_test_chanharness PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(fart_test_chanharness PUBLIC
  CHANNELD_BIN="$<TARGET_FILE:fart-channeld>")
target_link_libraries(fart_test_chanharness PUBLIC fart_radio m)
add_dependencies(fart_test_chanharness fart-channeld)

add_executable(test_radio_virtual test_virtual.c)
target_link_libraries(test_radio_virtual PRIVATE fart_test_chanharness)
add_test(NAME radio_virtual COMMAND test_radio_virtual)
set_tests_properties(radio_virtual PROPERTIES TIMEOUT 30 LABELS "radio")

# The helper process of the radio control and the requests through the
# table of the control object.
add_executable(test_radio_ctl_cmd test_ctl_cmd.c)
target_link_libraries(test_radio_ctl_cmd PRIVATE fart_radio)
add_test(NAME radio_ctl_cmd COMMAND test_radio_ctl_cmd)
set_tests_properties(radio_ctl_cmd PROPERTIES TIMEOUT 30 LABELS "radio")

# Start time of the bursts in the TX queue of the alsa backend, on a model
# of the queue (no libasound needed).
add_executable(test_radio_alsa_sched test_alsa_sched.c)
target_include_directories(test_radio_alsa_sched PRIVATE
  ${PROJECT_SOURCE_DIR}/src/radio)
target_compile_definitions(test_radio_alsa_sched PRIVATE
  FART_ALSA_PERIOD_US=${FART_ALSA_PERIOD_US}
  FART_ALSA_RX_BUFFER_US=${FART_ALSA_RX_BUFFER_US})
add_test(NAME radio_alsa_sched COMMAND test_radio_alsa_sched)
set_tests_properties(radio_alsa_sched PROPERTIES TIMEOUT 30 LABELS "radio")

# ALSA period and capture buffer that the build fixes: the generic
# defaults, and the values of the LinHT from its initial cache file.
file(STRINGS ${PROJECT_SOURCE_DIR}/platform/linht/linht.cmake linht_alsa
  REGEX "^set\\(FART_ALSA_[A-Z_]+_US [0-9]+")
foreach(line IN LISTS linht_alsa)
  string(REGEX MATCH "^set\\((FART_ALSA_[A-Z_]+_US) ([0-9]+)" _ "${line}")
  set(linht_${CMAKE_MATCH_1} ${CMAKE_MATCH_2})
endforeach()
if(NOT linht_FART_ALSA_PERIOD_US OR NOT linht_FART_ALSA_RX_BUFFER_US)
  message(FATAL_ERROR "platform/linht/linht.cmake: no FART_ALSA_* values")
endif()
add_executable(test_radio_alsa_tuning test_alsa_tuning.c)
target_include_directories(test_radio_alsa_tuning PRIVATE
  ${PROJECT_SOURCE_DIR}/src/radio)
target_compile_definitions(test_radio_alsa_tuning PRIVATE
  FART_ALSA_PERIOD_US=${FART_ALSA_GENERIC_PERIOD_US}
  FART_ALSA_RX_BUFFER_US=${FART_ALSA_GENERIC_RX_BUFFER_US})
add_test(NAME radio_alsa_tuning COMMAND test_radio_alsa_tuning)
add_executable(test_radio_alsa_tuning_linht test_alsa_tuning.c)
target_include_directories(test_radio_alsa_tuning_linht PRIVATE
  ${PROJECT_SOURCE_DIR}/src/radio)
target_compile_definitions(test_radio_alsa_tuning_linht PRIVATE
  TUNING_LINHT=1
  FART_ALSA_PERIOD_US=${linht_FART_ALSA_PERIOD_US}
  FART_ALSA_RX_BUFFER_US=${linht_FART_ALSA_RX_BUFFER_US})
add_test(NAME radio_alsa_tuning_linht COMMAND test_radio_alsa_tuning_linht)
set_tests_properties(radio_alsa_tuning radio_alsa_tuning_linht PROPERTIES
  TIMEOUT 30 LABELS "radio")

# The T/R keying rules of the backends with a real transceiver.
add_executable(test_radio_keying test_keying.c)
target_include_directories(test_radio_keying PRIVATE
  ${PROJECT_SOURCE_DIR}/src/radio)
target_link_libraries(test_radio_keying PRIVATE fart_radio Threads::Threads)
add_test(NAME radio_keying COMMAND test_radio_keying)
set_tests_properties(radio_keying PROPERTIES TIMEOUT 30 LABELS "radio")

# The split backend against a front end process that the test plays: a
# setting changed between two blocks reaches the next block.
add_executable(test_radio_split test_split.c)
target_link_libraries(test_radio_split PRIVATE fart_radio)
add_test(NAME radio_split COMMAND test_radio_split)
set_tests_properties(radio_split PROPERTIES TIMEOUT 30 LABELS "radio")

# The alsa backend after lost samples (overrun, underrun, a station that
# does not take its blocks): src/radio/alsa.c itself, built here against
# a model of libasound (fake_asound/), so it runs without a sound card
# and on a build without the alsa backend.
add_executable(test_radio_alsa_xrun test_alsa_xrun.c
  fake_asound/fake_asound.c ${PROJECT_SOURCE_DIR}/src/radio/alsa.c)
target_include_directories(test_radio_alsa_xrun BEFORE PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/fake_asound ${PROJECT_SOURCE_DIR}/src/radio)
target_compile_definitions(test_radio_alsa_xrun PRIVATE
  FART_HAVE_ALSA=1
  FART_ALSA_PERIOD_US=${FART_ALSA_GENERIC_PERIOD_US}
  FART_ALSA_RX_BUFFER_US=${FART_ALSA_GENERIC_RX_BUFFER_US})
target_link_libraries(test_radio_alsa_xrun PRIVATE fart_radio
  Threads::Threads)
add_test(NAME radio_alsa_xrun COMMAND test_radio_alsa_xrun)
set_tests_properties(radio_alsa_xrun PROPERTIES TIMEOUT 60 LABELS "radio")
