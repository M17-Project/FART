# libfartfe, the front end (fart/fe.h, fart/fe_proto.h, fart/rf.h): the
# receiver from the stage cond to demap, the energy detector, and the
# transmitter from the stage mod over txrf to txcond. They also run on
# the Cortex-M33 of the LinHT
# (scripts/fe-m33/build.sh, the job fe-m33 of the CI). Its code calls no
# malloc() and has no double: every object lives in a block of memory of
# its caller, and an implicit double or a narrowing from double is an
# error here. It reads no clock, and it uses only libm in single
# precision and the memory functions of libc.
add_library(fart_fe STATIC fir.c cond.c kernels.c carrier.c conv.c geom.c
                           profiles.c lburst.c lfe.c gburst.c gfe.c fe.c
                           proto.c energy.c mod.c rf.c txcond.c)
target_include_directories(fart_fe PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fart_fe PUBLIC m)
# No fused multiply-add: gcc for the A55 fuses a product with its sum
# wherever it can, gcc for x86-64 and for the M33 does not. Without it the
# front end gives the same bits on every CPU, and the portable and the
# vector detector kernels give the same bits too.
target_compile_options(fart_fe PRIVATE -Werror=double-promotion
                                       -Werror=float-conversion
                                       -ffp-contract=off)
# The filters, the detector kernels and the Viterbi decoder: -O3.
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  set_source_files_properties(fir.c kernels.c conv.c lburst.c
                              PROPERTIES COMPILE_FLAGS "-O3")
endif()
option(FART_PHY_NO_VECTOR "Use only the portable C detector kernels" OFF)
if(FART_PHY_NO_VECTOR)
  target_compile_definitions(fart_fe PRIVATE FART_PHY_NO_VECTOR)
endif()
