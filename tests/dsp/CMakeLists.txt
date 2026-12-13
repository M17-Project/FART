# FIR design, interpolator, decimator and PSD (fart/dsp.h).
add_executable(test_dsp test_dsp.c)
target_link_libraries(test_dsp fart_dsp)
add_test(NAME dsp COMMAND test_dsp)
