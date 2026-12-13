# fart-keygen: make the Ed25519 key pair of a station.
add_executable(fart-keygen main.c)
target_link_libraries(fart-keygen PRIVATE fart_crypto)
