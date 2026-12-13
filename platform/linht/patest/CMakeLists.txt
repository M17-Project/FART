# Standalone PA test: the engine and its host tests always, the runner
# where fartd's PHY is built (it uses the airtime of the profiles) and
# fart-pa-safe only with liblinht-ctrl.
add_library(fart_patest STATIC patest_sched.c patest_ini.c patest_abort.c
  patest_run.c)
target_include_directories(fart_patest PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fart_patest PRIVATE -Werror)
target_link_libraries(fart_patest PUBLIC m)
add_executable(fart-pa-test fart-pa-test.c)
target_compile_options(fart-pa-test PRIVATE -Werror)
target_link_libraries(fart-pa-test PRIVATE fart_patest fart_phy
  fart_field_ui_core m)
install(TARGETS fart-pa-test RUNTIME DESTINATION bin)
if(BUILD_TESTING)
  add_executable(test_patest test_patest.c)
  target_compile_options(test_patest PRIVATE -Werror)
  target_link_libraries(test_patest PRIVATE fart_patest m)
  add_test(NAME patest COMMAND test_patest)
endif()
find_library(LINHT_CTRL_LIB linht-ctrl)
find_path(LINHT_CTRL_INCLUDE liblinht-ctrl.h)
if(LINHT_CTRL_LIB AND LINHT_CTRL_INCLUDE)
  add_executable(fart-pa-safe fart-pa-safe.c)
  target_include_directories(fart-pa-safe PRIVATE ${LINHT_CTRL_INCLUDE})
  target_link_libraries(fart-pa-safe PRIVATE ${LINHT_CTRL_LIB})
  find_library(GPIOD_LIB gpiod)
  if(GPIOD_LIB)
    target_link_libraries(fart-pa-safe PRIVATE ${GPIOD_LIB})
  endif()
  install(TARGETS fart-pa-safe RUNTIME DESTINATION bin)
endif()
if(BUILD_TESTING AND TARGET fartd AND TARGET fart-channeld)
  add_test(NAME patest_dry_e2e
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/run_patest_dry.sh
            ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
  set_tests_properties(patest_dry_e2e PROPERTIES TIMEOUT 120 LABELS "slow")
endif()
