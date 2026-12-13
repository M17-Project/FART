# Control tools of the LinHT handheld.
#   fart-linht-ctl   RF path helper; needs libsx1255 and liblinht-ctrl
#                    (LinHT image only). With libsystemd it also holds the
#                    quiet lease of linht-chargerd (linht_charger.c).
# Quiet lease of the charger daemon (sd-bus). Without libsystemd the
# helper builds without it and says so at start.
find_library(SYSTEMD_LIB systemd)
find_path(SYSTEMD_INCLUDE systemd/sd-bus.h)
add_library(linht_charger STATIC linht_charger.c)
target_link_libraries(linht_charger PRIVATE m)
if(SYSTEMD_LIB AND SYSTEMD_INCLUDE)
  target_compile_definitions(linht_charger PUBLIC FART_LINHT_CHARGER_DBUS)
  target_include_directories(linht_charger PUBLIC ${SYSTEMD_INCLUDE})
  target_link_libraries(linht_charger PUBLIC ${SYSTEMD_LIB})
  message(STATUS "fart-linht-ctl: charger quiet lease with sd-bus")
else()
  message(STATUS "fart-linht-ctl: charger quiet lease not built (no libsystemd)")
endif()
if(BUILD_TESTING)
  add_executable(test_linht_charger test_linht_charger.c)
  target_link_libraries(test_linht_charger PRIVATE linht_charger m)
  add_test(NAME linht_charger COMMAND test_linht_charger)
endif()

find_library(SX1255_LIB sx1255)
find_library(LINHT_CTRL_LIB linht-ctrl)
find_path(SX1255_INCLUDE sx1255.h)
find_path(LINHT_CTRL_INCLUDE liblinht-ctrl.h)
if(SX1255_LIB AND LINHT_CTRL_LIB AND SX1255_INCLUDE AND LINHT_CTRL_INCLUDE)
  add_executable(fart-linht-ctl fart-linht-ctl.c)
  target_include_directories(fart-linht-ctl PRIVATE ${SX1255_INCLUDE}
    ${LINHT_CTRL_INCLUDE})
  target_link_libraries(fart-linht-ctl PRIVATE ${SX1255_LIB}
    ${LINHT_CTRL_LIB} linht_charger m)
  # A static liblinht-ctrl needs libgpiod on the link line.
  find_library(GPIOD_LIB gpiod)
  if(GPIOD_LIB)
    target_link_libraries(fart-linht-ctl PRIVATE ${GPIOD_LIB})
  endif()
  install(TARGETS fart-linht-ctl RUNTIME DESTINATION bin)
  message(STATUS "fart-linht-ctl: built")
else()
  message(STATUS "fart-linht-ctl: not built (libsx1255 or liblinht-ctrl missing)")
endif()
