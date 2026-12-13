# fart-field-ui: keypad UI for FART on the LinHT 160x128 display.
#
# The core (parsers, state, event log) has no dependencies and is always
# built for the host tests. The program needs raylib and is built only
# with -DFART_FIELD_UI=ON (default ON on aarch64, the LinHT).
# It also builds alone (cmake -S platform/linht/field-ui).
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  cmake_minimum_required(VERSION 3.16)
  project(fart_field_ui LANGUAGES C)
  set(CMAKE_C_STANDARD 11)
  set(CMAKE_C_EXTENSIONS ON)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
  endif()
  add_compile_options(-Wall -Wextra -Wshadow -Wno-unused-parameter)
endif()
add_library(fart_field_ui_core STATIC
  src/app.c src/fieldlog.c src/json.c src/model.c src/input.c src/radio.c
  src/role.c
  src/linkq.c src/backlight.c src/wfall.c src/wfall_app.c)
target_include_directories(fart_field_ui_core PUBLIC src)
target_link_libraries(fart_field_ui_core PUBLIC m)
# The link logic of the UI without the display (link state, probe, link
# quality GOOD / POOR / BUSY), one JSON line per poll: for the simulation
# (tests/linkq_sim.py) and next to the UI on the units.
add_executable(fart-field-linkq dev/linkq-mon.c src/ctlc.c src/pinger.c)
target_link_libraries(fart-field-linkq PRIVATE fart_field_ui_core)

# The bitmap font: dev/psf2c.py makes the C header from the PSF console
# font in assets/ at build time, in the build directory.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_fu_gen ${CMAKE_CURRENT_BINARY_DIR}/gen)
add_custom_command(
  OUTPUT ${_fu_gen}/font6x12.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${_fu_gen}
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dev/psf2c.py
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/Lat15-Terminus12x6.psf.gz
          -o ${_fu_gen}/font6x12.h
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/dev/psf2c.py
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/Lat15-Terminus12x6.psf.gz
  COMMENT "Generating font6x12.h"
  VERBATIM)

# The screen recorder: the UI (main.c, ui.c) built against dev/rec/raylib.h
# instead of raylib. It draws nothing and --screenshot FILE writes the
# frame as JSON (dev/rec/rec.c). dev/screens.sh records the screens of
# the operator's manual with it, so it is built everywhere, raylib or not.
# The drawing part (ui.c with the recorder) is a library of its own, so
# that tests/test_field_ui_draw.c can draw frames without main.c.
add_library(fart_field_ui_rec_draw STATIC src/ui.c src/wfall_ui.c dev/rec/rec.c
  ${_fu_gen}/font6x12.h)
target_include_directories(fart_field_ui_rec_draw BEFORE PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/dev/rec)
target_include_directories(fart_field_ui_rec_draw PRIVATE ${_fu_gen})
target_link_libraries(fart_field_ui_rec_draw PUBLIC fart_field_ui_core)
add_executable(fart-field-ui-rec src/main.c src/ctlc.c
  src/pinger.c src/tone.c src/led.c src/sysbus.c)
target_compile_definitions(fart-field-ui-rec PRIVATE FU_DESKTOP)
target_link_libraries(fart-field-ui-rec PRIVATE fart_field_ui_rec_draw
  pthread)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  set(_fu_default ON)
  set(_fu_desktop OFF)
else()
  set(_fu_default OFF)
  set(_fu_desktop ON)
endif()
option(FART_FIELD_UI "Build fart-field-ui (needs raylib)" ${_fu_default})
option(FART_FIELD_UI_DESKTOP
  "fart-field-ui: window and PC keyboard (host) instead of DRM and evdev"
  ${_fu_desktop})

if(NOT FART_FIELD_UI)
  return()
endif()

# raylib: pkg-config first (static host build), then a plain library.
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
  pkg_check_modules(RAYLIB QUIET raylib)
endif()
if(RAYLIB_FOUND)
  find_library(RAYLIB_LIB NAMES raylib HINTS ${RAYLIB_LIBRARY_DIRS})
  if(RAYLIB_LIB MATCHES "\\.a$")
    set(RAYLIB_LINK ${RAYLIB_STATIC_LDFLAGS})
  else()
    set(RAYLIB_LINK ${RAYLIB_LDFLAGS})
  endif()
  set(RAYLIB_INC ${RAYLIB_INCLUDE_DIRS})
else()
  find_library(RAYLIB_LIB raylib)
  find_path(RAYLIB_INC raylib.h)
  set(RAYLIB_LINK ${RAYLIB_LIB})
endif()
if(NOT RAYLIB_LIB OR (NOT RAYLIB_INC AND NOT RAYLIB_FOUND))
  message(STATUS "fart-field-ui: raylib not found, not built")
  return()
endif()

add_executable(fart-field-ui src/main.c src/ui.c src/wfall_ui.c src/ctlc.c src/pinger.c
  src/tone.c src/led.c src/sysbus.c ${_fu_gen}/font6x12.h)
target_include_directories(fart-field-ui PRIVATE ${RAYLIB_INC} ${_fu_gen})
target_link_libraries(fart-field-ui PRIVATE fart_field_ui_core ${RAYLIB_LINK}
  pthread)
# Battery and GNSS from linht-chargerd and linht-gnssd on the system
# D-Bus (sd-bus). Without libsystemd the UI shows them as "--".
find_library(FU_SYSTEMD_LIB systemd)
find_path(FU_SYSTEMD_INCLUDE systemd/sd-bus.h)
if(FU_SYSTEMD_LIB AND FU_SYSTEMD_INCLUDE)
  target_compile_definitions(fart-field-ui PRIVATE FU_HAVE_SDBUS)
  target_include_directories(fart-field-ui PRIVATE ${FU_SYSTEMD_INCLUDE})
  target_link_libraries(fart-field-ui PRIVATE ${FU_SYSTEMD_LIB})
  message(STATUS "fart-field-ui: battery and GNSS over D-Bus (sd-bus)")
else()
  message(STATUS "fart-field-ui: no libsystemd, no battery and GNSS")
endif()
# Green LED of the link state: liblinht-ctrl (LinHT image only). Without
# it the UI builds and runs without the LED.
find_library(FU_LINHT_CTRL_LIB linht-ctrl)
find_path(FU_LINHT_CTRL_INCLUDE liblinht-ctrl.h)
if(FU_LINHT_CTRL_LIB AND FU_LINHT_CTRL_INCLUDE AND NOT FART_FIELD_UI_DESKTOP)
  target_compile_definitions(fart-field-ui PRIVATE FU_HAVE_LINHT_CTRL)
  target_include_directories(fart-field-ui PRIVATE ${FU_LINHT_CTRL_INCLUDE})
  target_link_libraries(fart-field-ui PRIVATE ${FU_LINHT_CTRL_LIB})
  find_library(FU_GPIOD_LIB gpiod)
  if(FU_GPIOD_LIB)
    target_link_libraries(fart-field-ui PRIVATE ${FU_GPIOD_LIB})
  endif()
  message(STATUS "fart-field-ui: green LED with liblinht-ctrl")
else()
  message(STATUS "fart-field-ui: no green LED (liblinht-ctrl missing)")
endif()
target_compile_definitions(fart-field-ui PRIVATE
  $<$<BOOL:${FART_FIELD_UI_DESKTOP}>:FU_DESKTOP>)

install(TARGETS fart-field-ui fart-field-linkq RUNTIME DESTINATION bin)
# The bitmap font is built in (font6x12.h); its licence goes along.
install(FILES assets/font6x12-OFL.txt DESTINATION share/field-ui)
