# The role.ini of the web UI (tools/web) against the one of the field UI,
# both loaded by the configuration parser of fartd.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_executable(role_ini_settings role_ini_settings.c)
  target_link_libraries(role_ini_settings PRIVATE fart_daemon)
  if(TARGET fart_field_ui_core)
    target_link_libraries(role_ini_settings PRIVATE fart_field_ui_core)
    target_compile_definitions(role_ini_settings PRIVATE FU_CORE)
  endif()
  add_test(NAME web_role_ini COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_role_ini.py
    $<TARGET_FILE:role_ini_settings>)
  set_tests_properties(web_role_ini PROPERTIES ENVIRONMENT PYTHONDONTWRITEBYTECODE=1)
endif()
