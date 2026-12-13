# fart-rpi-ctl, the RF path helper of the SX1255 HAT. It needs libsx1255 of
# the branch fast-turnaround (sx1255_set_mode()) and libgpiod, so on a host
# without them it is not built.
find_library(RPI_SX1255_LIB sx1255)
find_path(RPI_SX1255_INCLUDE sx1255.h)
find_library(RPI_GPIOD_LIB gpiod)
# The stock libsx1255 has no sx1255_set_mode(), so the helper is then not
# built. sw/README.md of the HAT repository and package/build.sh here show
# how to build the library.
if(RPI_SX1255_INCLUDE)
  include(CheckSymbolExists)
  set(CMAKE_REQUIRED_INCLUDES ${RPI_SX1255_INCLUDE})
  check_symbol_exists(SX1255_MODE_DRIVER sx1255.h RPI_SX1255_FAST)
  unset(CMAKE_REQUIRED_INCLUDES)
endif()
if(RPI_SX1255_LIB AND RPI_SX1255_FAST AND RPI_GPIOD_LIB)
  add_executable(fart-rpi-ctl fart-rpi-ctl.c)
  # sx1255_obs.h, the observation shared with fart-linht-ctl
  target_include_directories(fart-rpi-ctl PRIVATE ${RPI_SX1255_INCLUDE}
    ${PROJECT_SOURCE_DIR}/platform/linht/ctl)
  target_link_libraries(fart-rpi-ctl PRIVATE ${RPI_SX1255_LIB}
    ${RPI_GPIOD_LIB} m)
  install(TARGETS fart-rpi-ctl RUNTIME DESTINATION bin)
  message(STATUS "fart-rpi-ctl: built")
else()
  message(STATUS "fart-rpi-ctl: not built (libsx1255 of the branch fast-turnaround or libgpiod missing)")
endif()
