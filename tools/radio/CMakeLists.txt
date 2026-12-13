# Tools for the radio backends.
#   fart-alsa-tat   measure the T/R turnaround of the alsa backend
if(FART_HAVE_ALSA)
  add_executable(fart-alsa-tat fart-alsa-tat.c)
  target_link_libraries(fart-alsa-tat PRIVATE fart_radio m)
  install(TARGETS fart-alsa-tat RUNTIME DESTINATION bin)
endif()
