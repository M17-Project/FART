# Radio backends.
#   virtual     fart-channeld, always built
#   split       the front end in a second process (fart-fe), always built

# The sample loop of the alsa backend, fixed when fartd is built
# (alsa_sched.h): the ALSA period and the capture buffer, as times in
# microseconds at every radio rate. The right values depend on the PCM
# driver and the DMA engine of the board, so a platform sets them in its
# initial cache file (cmake -C), as the README of the platforms says.
# The generic defaults are what the backend did before the values came
# from the build: a period of 256 frames at 250 kS/s (1024 us) and a
# capture buffer of 64 such periods.
set(FART_ALSA_GENERIC_PERIOD_US 1024 CACHE INTERNAL
  "generic default of FART_ALSA_PERIOD_US")
set(FART_ALSA_GENERIC_RX_BUFFER_US 65536 CACHE INTERNAL
  "generic default of FART_ALSA_RX_BUFFER_US")
set(FART_ALSA_PERIOD_US ${FART_ALSA_GENERIC_PERIOD_US} CACHE STRING
  "alsa backend: ALSA period, us (the platform sets it)")
set(FART_ALSA_RX_BUFFER_US ${FART_ALSA_GENERIC_RX_BUFFER_US} CACHE STRING
  "alsa backend: capture buffer, us, at least 4 periods (the platform sets it)")
foreach(v FART_ALSA_PERIOD_US FART_ALSA_RX_BUFFER_US)
  if(NOT ${v} MATCHES "^[1-9][0-9]*$" OR ${v} GREATER 1000000)
    message(FATAL_ERROR "${v}=${${v}}: expected microseconds 1..1000000")
  endif()
endforeach()
message(STATUS "alsa backend: period ${FART_ALSA_PERIOD_US} us, capture "
  "buffer ${FART_ALSA_RX_BUFFER_US} us")

# keying.c: the T/R keying rules of every backend with a real
# transceiver (alsa, and a backend of a platform).
add_library(fart_radio STATIC radio.c virtual.c ctl_cmd.c keying.c split.c)
target_compile_definitions(fart_radio PUBLIC
  FART_ALSA_PERIOD_US=${FART_ALSA_PERIOD_US}
  FART_ALSA_RX_BUFFER_US=${FART_ALSA_RX_BUFFER_US})
target_include_directories(fart_radio PUBLIC ${PROJECT_SOURCE_DIR}/include)
# virtual: the resampling filters for a station below the medium rate
target_link_libraries(fart_radio PUBLIC fart_dsp Threads::Threads m)

#   alsa        the I2S PCM devices of an I/Q transceiver directly, full
#               duplex, for a short T/R turnaround (LinHT, Raspberry Pi
#               SX1255 HAT); needs libasound.
#               FART_WITH_ALSA = AUTO (default), ON or OFF.
set(FART_WITH_ALSA AUTO CACHE STRING "ALSA radio backend: AUTO, ON, OFF")
set_property(CACHE FART_WITH_ALSA PROPERTY STRINGS AUTO ON OFF)

set(FART_HAVE_ALSA OFF)
if(NOT FART_WITH_ALSA STREQUAL "OFF")
  find_library(ASOUND_LIB asound)
  find_path(ASOUND_INCLUDE alsa/asoundlib.h)
  if(ASOUND_LIB AND ASOUND_INCLUDE)
    set(FART_HAVE_ALSA ON)
  elseif(FART_WITH_ALSA STREQUAL "ON")
    message(FATAL_ERROR "FART_WITH_ALSA=ON but libasound was not found")
  endif()
endif()
set(FART_HAVE_ALSA ${FART_HAVE_ALSA} CACHE INTERNAL "alsa backend is built")
message(STATUS "Radio backend alsa: ${FART_HAVE_ALSA}")
if(FART_HAVE_ALSA)
  target_sources(fart_radio PRIVATE alsa.c)
  target_compile_definitions(fart_radio PUBLIC FART_HAVE_ALSA=1)
  target_include_directories(fart_radio PRIVATE ${ASOUND_INCLUDE})
  target_link_libraries(fart_radio PUBLIC ${ASOUND_LIB} fart_dsp
    Threads::Threads m)
endif()
