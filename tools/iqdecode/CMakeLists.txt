# fart-iq-decode: run the PHY receiver over an I/Q capture file.
add_executable(fart-iq-decode fart-iq-decode.c)
target_link_libraries(fart-iq-decode PRIVATE fart_phy m)
install(TARGETS fart-iq-decode RUNTIME DESTINATION bin)
