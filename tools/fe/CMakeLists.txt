# fart-fe: the front end of a station in a second process, on the virtual
# medium (the backend virtual-split of fartd, src/radio/split.c).
add_executable(fart-fe fart-fe.c)
target_link_libraries(fart-fe PRIVATE fart_radio fart_phy fart_dsp fart_fe m)
install(TARGETS fart-fe RUNTIME DESTINATION bin)
