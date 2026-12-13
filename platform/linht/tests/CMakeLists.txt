# Host tests of the LinHT platform. None needs the hardware.

# configs/fartd.ini: it loads, and the MAC timing of each profile.
add_executable(test_daemon_linht_config test_linht_config.c)
target_link_libraries(test_daemon_linht_config PRIVATE fart_daemon)
target_compile_definitions(test_daemon_linht_config PRIVATE
  SOURCE_DIR="${PROJECT_SOURCE_DIR}")
# ... and with the radio.ini that the field UI writes for a profile of the
# other sample rate.
if(TARGET fart_field_ui_core)
  target_link_libraries(test_daemon_linht_config PRIVATE fart_field_ui_core)
  target_compile_definitions(test_daemon_linht_config PRIVATE FU_CORE)
endif()
add_test(NAME daemon_linht_config COMMAND test_daemon_linht_config)

# Field UI core: control socket parsing, logger status, events, keys and
# the ping/perf bookkeeping. No raylib needed.
if(TARGET fart_field_ui_core)
  add_executable(test_field_ui test_field_ui.c)
  target_link_libraries(test_field_ui PRIVATE fart_field_ui_core)
  target_compile_definitions(test_field_ui PRIVATE
    FU_TEST_LINK_CONF="${CMAKE_CURRENT_SOURCE_DIR}/../configs/link.conf")
  add_test(NAME field_ui COMMAND test_field_ui)
  # Link quality GOOD / POOR / BUSY: synthetic status sequences and a
  # recording of field-ui/dev/linkq-sim-docker.sh (profile 8).
  add_executable(test_field_ui_linkq test_linkq.c)
  target_link_libraries(test_field_ui_linkq PRIVATE fart_field_ui_core)
  target_compile_definitions(test_field_ui_linkq PRIVATE
    FU_TEST_LINKQ_REC="${CMAKE_CURRENT_SOURCE_DIR}/data/linkq-p8-sim.txt")
  add_test(NAME field_ui_linkq COMMAND test_field_ui_linkq)
  # The waterfall module through its interface, against a fake fartd.
  add_executable(test_field_ui_wfall test_wfall_app.c)
  target_link_libraries(test_field_ui_wfall PRIVATE fart_field_ui_core)
  add_test(NAME field_ui_wfall COMMAND test_field_ui_wfall)
endif()
# A frame is drawn only when it differs from the one on the screen.
if(TARGET fart_field_ui_rec_draw)
  add_executable(test_field_ui_draw test_field_ui_draw.c)
  target_link_libraries(test_field_ui_draw PRIVATE fart_field_ui_rec_draw)
  add_test(NAME field_ui_draw COMMAND test_field_ui_draw)
endif()

# Python 3 tests of the scripts.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  # field-log/: NMEA, haversine, monitor and control parsers, link
  # budget, logger session files, analysis. Python 3 stdlib.
  add_test(NAME field_scripts
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_field.py)
  # Two-unit field test: schedule, interlock, verdicts (no fartd). The
  # end-to-end run needs root: field-test/field-test-sim-docker.sh.
  add_test(NAME field_test COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_field_test.py)
  # Link mode (link/fart-link.py): addresses, DHCP routes, networkd
  # drop-in, firewall, route sync, set up and tear down (no root). The
  # run with fartd in network namespaces: link/link-sim-docker.sh.
  add_test(NAME link_mode COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_link.py)
  # Installer (package/): configuration merge, and install, upgrade,
  # re-run, dry run, rollback and uninstall in a directory tree with a
  # stand-in of systemctl. fartd and fart-pa-test of this build check the
  # files after the upgrade from release v2026.11.24.
  add_test(NAME linht_package COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_package.py)
  set(package_env FARTD=$<TARGET_FILE:fartd>)
  if(TARGET fart-pa-test)
    list(APPEND package_env FART_PA_TEST=$<TARGET_FILE:fart-pa-test>)
  endif()
  set_tests_properties(linht_package PROPERTIES ENVIRONMENT "${package_env}")
  # The screens of the operator's manual: the field UI with the screen
  # recorder against the fake fartd (field-ui/dev/screens.sh), drawn by
  # docs/manual-operator/gen-screens.py, which checks that every screen of
  # the manual is recorded and that fartd answered on each.
  if(TARGET fart-field-ui-rec)
    add_test(NAME field_ui_screens COMMAND sh -c
      "rm -rf screens && \"$0\" \"$1\" screens/json >/dev/null && \"$2\" \"$3\" screens/json screens/tex"
      ${CMAKE_CURRENT_SOURCE_DIR}/../field-ui/dev/screens.sh
      $<TARGET_FILE:fart-field-ui-rec>
      ${Python3_EXECUTABLE}
      ${PROJECT_SOURCE_DIR}/docs/manual-operator/gen-screens.py)
    # about 40 UI and fake fartd processes at once: alone, so that they do
    # not take the CPU from the timing of the end-to-end tests
    set_tests_properties(field_ui_screens PROPERTIES RUN_SERIAL TRUE)
    # Every new fartd gets the transmitter, HELLO and PA level of the UI,
    # also when the old fartd answers after the restart command and the
    # UI never sees fartd down, as on a LinHT: the UI against the
    # restart of the fake fartd. A new role of SET restarts fartd with the
    # role command under the same guard, and the network of a client
    # changes without a restart.
    add_test(NAME field_ui_restart COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/test_field_ui_restart.py
      $<TARGET_FILE:fart-field-ui-rec>)
    set_tests_properties(field_ui_restart PROPERTIES TIMEOUT 120)
    # The waterfall tunes only with "scan" and changes the setting only
    # after "yes" on leaving; a busy channel asks before the link goes on:
    # the UI against the fake fartd, the commands it got and radio.ini.
    add_test(NAME field_ui_waterfall COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/test_field_ui_waterfall.py
      $<TARGET_FILE:fart-field-ui-rec>)
    set_tests_properties(field_ui_waterfall PROPERTIES TIMEOUT 120)
  endif()
endif()

# The RF path helper fart-linht-ctl against a stand-in of libsx1255 and
# liblinht-ctrl (hwstub/): protocol, transmit range, frequency change, PA
# interlock and drive limit, without the hardware.
add_executable(fart-linht-ctl-stub
  ${CMAKE_CURRENT_SOURCE_DIR}/../ctl/fart-linht-ctl.c
  hwstub/hwstub.c)
target_include_directories(fart-linht-ctl-stub BEFORE PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/hwstub)
target_link_libraries(fart-linht-ctl-stub PRIVATE linht_charger m)
if(Python3_Interpreter_FOUND)
  add_test(NAME linht_ctl_stub COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_linht_ctl.py
    $<TARGET_FILE:fart-linht-ctl-stub>)
endif()
