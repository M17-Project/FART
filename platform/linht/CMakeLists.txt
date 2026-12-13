# LinHT handheld (NXP i.MX93, SX1255, GRF5604 PA, BQ25792 charger,
# keypad and 160x128 display). See the operator's manual, chapter "The LinHT hardware".
#   field-ui/   fart-field-ui, the keypad UI (core library always)
#   ctl/        fart-linht-ctl, the RF path helper
#   patest/     standalone PA test (fart-pa-test, fart-pa-safe)
#   m33/        the front end on the Cortex-M33: firmware, kernel module,
#               the A55 side of the backend linht-m33, fart-m33
#   backends/   the radio backends of fartd (fart_radio_backend()):
#               linht-hwd (the A55 with ALSA, needs libasound) and
#               linht-m33 (the M33), both with fart-linht-ctl as the owner
#               of the RF path
#   tests/      host tests of the configuration, the scripts and the UI
foreach(part field-ui ctl patest m33)
  add_subdirectory(${part})
endforeach()
if(FART_HAVE_ALSA)
  fart_radio_backend(fd_backend_linht_hwd backends/backend_hwd.c)
endif()
fart_radio_backend(fd_backend_linht_m33 backends/backend_m33.c)
target_link_libraries(fart_daemon PUBLIC linht_m33)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
