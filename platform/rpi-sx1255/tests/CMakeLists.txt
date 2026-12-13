# The RF path helper fart-rpi-ctl against the stand-in of libsx1255 of the
# LinHT tests (platform/linht/tests/hwstub): the observed bursts, without
# the hardware.
add_executable(fart-rpi-ctl-stub
  ${CMAKE_CURRENT_SOURCE_DIR}/../ctl/fart-rpi-ctl.c
  ${PROJECT_SOURCE_DIR}/platform/linht/tests/hwstub/hwstub.c)
target_include_directories(fart-rpi-ctl-stub BEFORE PRIVATE
  ${PROJECT_SOURCE_DIR}/platform/linht/tests/hwstub
  ${PROJECT_SOURCE_DIR}/platform/linht/ctl)
target_link_libraries(fart-rpi-ctl-stub PRIVATE m)
if(Python3_Interpreter_FOUND)
  add_test(NAME rpi_ctl_stub COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_rpi_ctl.py
    $<TARGET_FILE:fart-rpi-ctl-stub>)
endif()
