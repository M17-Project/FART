foreach(area dsp crypto phy radio channeld mac net monitor daemon uplink web)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${area}/CMakeLists.txt)
    add_subdirectory(${area})
  endif()
endforeach()

# The core (src/, include/) uses nothing from platform/ and names no board
# in its code (scripts/check-core-independent.py, platform/README.md).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME core_independent COMMAND ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/scripts/check-core-independent.py
    ${PROJECT_SOURCE_DIR})
  add_test(NAME core_independent_selftest COMMAND ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/scripts/check-core-independent.py --self-test)
  # The algorithm libraries use the C standard library only
  # (scripts/check-portable.py): no operating system call in them.
  add_test(NAME portable_libs COMMAND ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/scripts/check-portable.py ${CMAKE_NM}
    $<TARGET_FILE:fart_fe> $<TARGET_FILE:fart_phy> $<TARGET_FILE:fart_dsp>
    $<TARGET_FILE:fart_mac> $<TARGET_FILE:fart_net>
    $<TARGET_FILE:fart_crypto>)
  add_test(NAME portable_libs_selftest COMMAND ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/scripts/check-portable.py --self-test)
  # The files and the notes of a release (scripts/release.py, CONTRIBUTING.md).
  add_test(NAME release_script COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_release.py)
  # The web UI (tools/web): the parser, the whitelist and the files that the settings page writes.
  add_test(NAME web_ui COMMAND ${Python3_EXECUTABLE} -m unittest -q test_fart_web
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/tools/web)
  set_tests_properties(web_ui PROPERTIES ENVIRONMENT PYTHONDONTWRITEBYTECODE=1)
  # Every command, output field and configuration key is documented, and
  # the operator's manual names only what exists (docs/README.md).
  set(doc_help_programs $<TARGET_FILE:fart-channeld> $<TARGET_FILE:fart-keygen>)
  foreach(t fart-pa-test)
    if(TARGET ${t})
      list(APPEND doc_help_programs $<TARGET_FILE:${t}>)
    endif()
  endforeach()
  add_test(NAME doc_reference COMMAND ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/docs/manual-operator/gen-reference.py check
    ${doc_help_programs})
endif()
