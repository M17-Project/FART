# Small signal processing blocks (fart/dsp.h): FFT, Welch PSD, and the FIR
# interpolator and decimator of fart_fe on the heap.
add_library(fart_dsp STATIC fir.c fft.c psd.c)
target_include_directories(fart_dsp PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fart_dsp PUBLIC fart_fe m)
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  set_source_files_properties(fft.c PROPERTIES COMPILE_FLAGS "-O3")
endif()
