# fartd tests. The end-to-end tests run fart-channeld (free-run) and three
# fartd without TUN, so they need no privileges.
add_executable(test_daemon_config test_config.c)
target_link_libraries(test_daemon_config PRIVATE fart_daemon)
target_compile_definitions(test_daemon_config PRIVATE
  SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME daemon_config COMMAND test_daemon_config)

# fartd --version prints the version of the build (FART_VERSION) and,
# with the alsa backend, its period and capture buffer.
string(REPLACE "." "\\." fartd_version_re "${FART_VERSION}")
if(FART_HAVE_ALSA)
  string(APPEND fartd_version_re "\nalsa backend: period "
    "${FART_ALSA_PERIOD_US} us, capture buffer ${FART_ALSA_RX_BUFFER_US} us")
endif()
add_test(NAME daemon_version COMMAND fartd --version)
set_tests_properties(daemon_version PROPERTIES
  PASS_REGULAR_EXPRESSION "^fartd ${fartd_version_re}\n$")

# fartd --check-config reads the configuration and stops: 0 for a good
# file, 2 and the error for an unknown key.
add_test(NAME daemon_check_config COMMAND fartd --check-config
  -c ${PROJECT_SOURCE_DIR}/configs/node-a.ini)
add_test(NAME daemon_check_config_bad COMMAND sh -c
  "\"$0\" --check-config -c \"$1\" -o radio.no_such_key=1 2>&1; echo status $?"
  $<TARGET_FILE:fartd> ${PROJECT_SOURCE_DIR}/configs/node-a.ini)
set_tests_properties(daemon_check_config_bad PROPERTIES
  PASS_REGULAR_EXPRESSION "^fartd: unknown key 'no_such_key' in \\[radio\\]\nstatus 2\n$")

# Profile parameter sets ([profile N] sections).
add_executable(test_daemon_profile test_profile.c)
target_link_libraries(test_daemon_profile PRIVATE fart_daemon)
add_test(NAME daemon_profile COMMAND test_daemon_profile)

# Carrier sense: noise floor, impulsive noise, weak bursts.
add_executable(test_daemon_cca test_cca.c)
target_link_libraries(test_daemon_cca PRIVATE fart_daemon)
add_test(NAME daemon_cca COMMAND test_daemon_cca)
set_tests_properties(daemon_cca PROPERTIES TIMEOUT 120 LABELS "daemon")

# Spectrum of the received samples, the busy channel detector with the
# carrier sense, and the I/Q recordings.
foreach(t spectrum busy rec)
  add_executable(test_daemon_${t} test_${t}.c)
  target_link_libraries(test_daemon_${t} PRIVATE fart_daemon)
  add_test(NAME daemon_${t} COMMAND test_daemon_${t})
  set_tests_properties(daemon_${t} PROPERTIES TIMEOUT 120 LABELS "daemon")
endforeach()

# Online TX DC calibration with a simulated loop.
add_executable(test_daemon_txobs test_txobs.c)
target_link_libraries(test_daemon_txobs PRIVATE fart_daemon)
target_include_directories(test_daemon_txobs PRIVATE
  ${PROJECT_SOURCE_DIR}/src/radio)
add_test(NAME daemon_txobs COMMAND test_daemon_txobs)
set_tests_properties(daemon_txobs PROPERTIES TIMEOUT 60 LABELS "daemon")

# The uplink of a hotspot and the NAT of a client (uplink.c) with a fake
# netfilter program and a fake /proc/sys.
add_executable(test_daemon_uplink test_uplink.c)
target_link_libraries(test_daemon_uplink PRIVATE fart_daemon)
add_test(NAME daemon_uplink COMMAND test_daemon_uplink)
set_tests_properties(daemon_uplink PROPERTIES TIMEOUT 60 LABELS "daemon")

# Test MSDUs of the traffic generator: seeded payload and MPDU parser.
add_executable(test_daemon_testmsdu test_testmsdu.c)
target_link_libraries(test_daemon_testmsdu PRIVATE fart_daemon)
add_test(NAME daemon_testmsdu COMMAND test_daemon_testmsdu)

# IP addresses and the stations that may use them (ipbind.h): claims of
# an address and the source address of a received datagram.
add_executable(test_daemon_ipbind test_ipbind.c)
target_link_libraries(test_daemon_ipbind PRIVATE fart_daemon)
add_test(NAME daemon_ipbind COMMAND test_daemon_ipbind)

# Lookup table predistortion of the station ([radio] tx_dpd, fartctl dpd).
add_executable(test_daemon_dpd test_dpd.c)
target_link_libraries(test_daemon_dpd PRIVATE fart_daemon)
add_test(NAME daemon_dpd COMMAND test_daemon_dpd)

foreach(s basic saturated collision cut keys ipclaim hotspotsrc hotspot silent leave stopoff roles netsel runtime stream cfo
          profile active respprof rate rategrant txbusy busy scan rxsleep burstlog)
  add_test(NAME daemon_e2e_${s}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_e2e.sh ${CMAKE_BINARY_DIR} ${s})
  set_tests_properties(daemon_e2e_${s} PROPERTIES TIMEOUT 180
    LABELS "daemon;e2e")
endforeach()

# A station with a new key: trust refuses it, fartctl replace puts it in
# the place of the old key (keychange), and not in the place of the key
# of another callsign (keysteal).
foreach(s keychange keysteal)
  add_test(NAME daemon_e2e_${s}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_e2e.sh ${CMAKE_BINARY_DIR} ${s})
  set_tests_properties(daemon_e2e_${s} PROPERTIES TIMEOUT 180
    LABELS "daemon;e2e")
endforeach()

# The split station: the frames of two stations with the backend virtual
# and with virtual-split (the front end in fart-fe) are equal, on a linear
# profile at the medium rate, on the GMSK profile 1 at a quarter of it, and
# on the 25 kHz profile 4 with the warm start, whose stored channels get
# their station from fartd (SOURCE records to fart-fe).
foreach(p 8 1 4)
  add_test(NAME daemon_split_p${p}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_split.sh ${CMAKE_BINARY_DIR} ${p})
  set_tests_properties(daemon_split_p${p} PROPERTIES TIMEOUT 180
    LABELS "daemon;e2e")
endforeach()

# The TX level over a restart ([txpower] index = last, level_file).
add_test(NAME daemon_txlevel
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_txlevel.sh ${CMAKE_BINARY_DIR})
set_tests_properties(daemon_txlevel PROPERTIES TIMEOUT 120 LABELS "daemon;e2e")

# Node addresses: two stations start with one address and resolve it.
foreach(s auto hidden fixed copy)
  add_test(NAME daemon_addr_${s}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_addr.sh ${CMAKE_BINARY_DIR} ${s})
  set_tests_properties(daemon_addr_${s} PROPERTIES TIMEOUT 180
    LABELS "daemon;e2e")
endforeach()

# Goodput under impulsive noise: old and new carrier sense.
add_test(NAME daemon_e2e_cca
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_cca.sh ${CMAKE_BINARY_DIR} check)
set_tests_properties(daemon_e2e_cca PROPERTIES TIMEOUT 300
  LABELS "daemon;e2e")

# TX DC calibration against a medium with an LO leakage model
# (scripts/phy/lo-cal.py): the coherent steps and the level-only search.
# Capture of the receiver ([phy] capture_db) in the network: two links side
# by side on the free-run medium, capture off and on (scripts/sim-capture.py).
find_program(FART_PYTHON3 python3)
if(FART_PYTHON3)
  add_test(NAME daemon_e2e_capture
    COMMAND ${FART_PYTHON3} ${PROJECT_SOURCE_DIR}/scripts/sim-capture.py
            --build ${CMAKE_BINARY_DIR} --check)
  set_tests_properties(daemon_e2e_capture PROPERTIES TIMEOUT 300
    LABELS "daemon;e2e")
endif()

foreach(s coherent search)
  add_test(NAME daemon_lo_cal_${s}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_lo_cal.sh ${CMAKE_BINARY_DIR}
            ${PROJECT_SOURCE_DIR} ${s})
  set_tests_properties(daemon_lo_cal_${s} PROPERTIES TIMEOUT 180
    LABELS "daemon;e2e" RUN_SERIAL TRUE)
endforeach()

# Prints why fartd feeds silence to the PHY during its own bursts.
add_executable(bench_phy_gap bench_phy_gap.c)
target_link_libraries(bench_phy_gap PRIVATE fart_phy)
add_test(NAME daemon_phy_gap_cost COMMAND bench_phy_gap)
set_tests_properties(daemon_phy_gap_cost PROPERTIES LABELS "daemon;bench")

# Decoder of the linear profiles in a thread of its own ([phy] rx_thread):
# the same frames, order and estimates as without it.
add_executable(test_rxthread test_rxthread.c)
target_link_libraries(test_rxthread fart_daemon)
add_test(NAME daemon_rxthread COMMAND test_rxthread)
set_tests_properties(daemon_rxthread PROPERTIES LABELS daemon)
