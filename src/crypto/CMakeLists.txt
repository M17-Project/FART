# Signatures of the control frames: a small wrapper around Monocypher.
add_library(fart_crypto STATIC crypto.c)
target_include_directories(fart_crypto PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fart_crypto PRIVATE monocypher)
