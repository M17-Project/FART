foreach(t airtime loopback channel burst linear eqgain float)
  add_executable(test_phy_${t} test_phy_${t}.c)
  target_link_libraries(test_phy_${t} fart_phy)
  add_test(NAME phy_${t} COMMAND test_phy_${t})
endforeach()

# LDPC code, PHY header, bit error rate estimate, chase
# combining. The test reads internal headers of the PHY.
add_executable(test_phy_ldpc test_phy_ldpc.c)
target_link_libraries(test_phy_ldpc fart_phy fart_mac)
# It also reads the base graph that the build made (ldpc_bg2.inc).
target_include_directories(test_phy_ldpc PRIVATE ${PROJECT_SOURCE_DIR}/src/phy
  ${PROJECT_BINARY_DIR}/src/phy)
add_dependencies(test_phy_ldpc fart_ldpc_bg2)
add_test(NAME phy_ldpc COMMAND test_phy_ldpc)

# HARQ with incremental redundancy: circular buffer of the LDPC code,
# redundancy version in the PHY header, combining across RVs and
# profiles, buffer limits.
add_executable(test_phy_harq_ir test_phy_harq_ir.c)
target_link_libraries(test_phy_harq_ir fart_phy fart_mac)
target_include_directories(test_phy_harq_ir PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
add_test(NAME phy_harq_ir COMMAND test_phy_harq_ir)

# Front end of a zero-IF transceiver (fart/frontend.h): fault model,
# corrections, carrier function of the burst receivers, low IF.
add_executable(test_phy_frontend test_phy_frontend.c)
target_link_libraries(test_phy_frontend fart_phy)
add_test(NAME phy_frontend COMMAND test_phy_frontend)

# SNR estimate of the burst receiver in white and in coloured noise.
add_executable(test_phy_snr test_phy_snr.c)
target_link_libraries(test_phy_snr fart_phy)
add_test(NAME phy_snr COMMAND test_phy_snr)

# Coding of the burst profiles (CRC-32, convolutional codes, interleaver)
# against golden vectors of liquid-dsp 1.6.0 (tools/fecref).
add_executable(test_phy_conv test_phy_conv.c)
target_link_libraries(test_phy_conv fart_phy)
target_include_directories(test_phy_conv PRIVATE ${PROJECT_SOURCE_DIR}/src/phy
                                                 ${PROJECT_SOURCE_DIR}/tools/fecref)
add_test(NAME phy_conv COMMAND test_phy_conv
         ${CMAKE_CURRENT_SOURCE_DIR}/data/conv_golden.txt)

# The Viterbi decoder with two 16 bit metrics per word of the cores with
# the DSP extension, emulated, against the 32 bit decoder.
add_executable(test_phy_vitpair test_phy_vitpair.c)
target_link_libraries(test_phy_vitpair fart_phy)
target_include_directories(test_phy_vitpair PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
add_test(NAME phy_vitpair COMMAND test_phy_vitpair)

add_executable(test_phy_tap test_phy_tap.c)
target_link_libraries(test_phy_tap fart_phy)
add_test(NAME phy_tap COMMAND test_phy_tap)

add_executable(test_phy_capture test_phy_capture.c)
target_link_libraries(test_phy_capture fart_phy)
add_test(NAME phy_capture COMMAND test_phy_capture)

# Streaming receiver and transmitter of profile 1: the same results in
# blocks of any size and with the streaming off; vector Viterbi decoder.
add_executable(test_phy_stream test_phy_stream.c)
target_link_libraries(test_phy_stream fart_phy)
target_include_directories(test_phy_stream PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
add_test(NAME phy_stream COMMAND test_phy_stream)

# Lookup table predistortion (fart/dpd.h): table file, measured PA table,
# alignment of an observation, learning through an observation receiver
# and through the Rapp PA of the RF fault model.
add_executable(test_phy_dpd test_phy_dpd.c)
target_link_libraries(test_phy_dpd fart_phy)
add_test(NAME phy_dpd COMMAND test_phy_dpd)

# Stages cond and txcond of the front end (fart/fe.h) against independent
# reference implementations in the tests.
add_executable(test_fe_cond test_fe_cond.c)
target_link_libraries(test_fe_cond fart_dsp fart_fe m)
add_test(NAME fe_cond COMMAND test_fe_cond)
add_executable(test_fe_txcond test_fe_txcond.c)
target_link_libraries(test_fe_txcond fart_dsp fart_fe m)
add_test(NAME fe_txcond COMMAND test_fe_txcond)

# A receiver takes its memory at the creation, and no malloc() after it.
add_executable(test_phy_mem test_phy_mem.c)
target_link_libraries(test_phy_mem fart_phy
  "-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free")
add_test(NAME phy_mem COMMAND test_phy_mem)

# Events of the receiver front end (fart/fe.h): order, burst numbers,
# chunks of soft bits, gap and capture.
# Golden event streams of the linear front end: a change that must not
# change a bit keeps data/fe_golden.txt. The recordings are made without
# fused multiply-add, as the library, so the inputs are the same bits with
# any compiler. On a machine with another libm than the CI the test is
# skipped (see the test).
add_executable(test_fe_golden test_fe_golden.c)
target_link_libraries(test_fe_golden fart_phy)
target_include_directories(test_fe_golden PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
target_compile_options(test_fe_golden PRIVATE -ffp-contract=off)
add_test(NAME fe_golden COMMAND test_fe_golden
         ${CMAKE_CURRENT_SOURCE_DIR}/data/fe_golden.txt)
set_tests_properties(fe_golden PROPERTIES SKIP_RETURN_CODE 77)

# Symbols and waveform of the linear transmitter against the plain way to
# make them, equal bit for bit.
add_executable(test_fe_synth test_fe_synth.c)
target_link_libraries(test_fe_synth fart_phy)
target_include_directories(test_fe_synth PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
add_test(NAME fe_synth COMMAND test_fe_synth)

# Soft bits of the demapper against the plain max-log rule, equal bit for
# bit, so without fused operations, like the library.
add_executable(test_fe_soft test_fe_soft.c)
target_link_libraries(test_fe_soft fart_phy)
target_include_directories(test_fe_soft PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
target_compile_options(test_fe_soft PRIVATE -ffp-contract=off)
add_test(NAME fe_soft COMMAND test_fe_soft)

# Warm start of the header training of the linear front end: when it
# trains from the stored channel, trains cold again or forgets it.
add_executable(test_fe_warm test_fe_warm.c)
target_link_libraries(test_fe_warm fart_phy)
target_include_directories(test_fe_warm PRIVATE ${PROJECT_SOURCE_DIR}/src/phy)
add_test(NAME fe_warm COMMAND test_fe_warm)

add_executable(test_fe_events test_fe_events.c)
target_link_libraries(test_fe_events fart_phy)
add_test(NAME fe_events COMMAND test_fe_events)

# Wire format of the front end events (fart/fe_proto.h), and the front end
# and the back end in two processes over a pipe against one process
# (fart-phytest fe-split): equal bit for bit.
add_executable(test_fe_proto test_fe_proto.c)
target_link_libraries(test_fe_proto fart_fe)
add_test(NAME fe_proto COMMAND test_fe_proto)
add_test(NAME fe_split COMMAND fart-phytest fe-split --frames 40 --cc
         --capture 3)

# Stage table of the front end (fart_fe_set_stage()): default, a copy of
# the C demapper, failing stages, a second demapper, a det stage.
add_executable(test_fe_stage test_fe_stage.c)
target_link_libraries(test_fe_stage fart_phy)
add_test(NAME fe_stage COMMAND test_fe_stage)
