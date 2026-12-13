# Tests of otxcal: synthetic bursts made in C (synth.c), the double build
# of the same source (otx_double.c), and two vectors of the numpy reference
# model.
add_library(otxcal_double STATIC otx_double.c)
target_include_directories(otxcal_double PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_definitions(otxcal_double PRIVATE OTX_TAPS=${OTXCAL_TAPS})
target_link_libraries(otxcal_double PUBLIC m)

add_executable(test_otxcal test_otxcal.c synth.c)
target_link_libraries(test_otxcal PRIVATE otxcal otxcal_double)
add_test(NAME otxcal COMMAND test_otxcal ${CMAKE_CURRENT_SOURCE_DIR}/vectors)
set_tests_properties(otxcal PROPERTIES TIMEOUT 120 LABELS "otxcal")
