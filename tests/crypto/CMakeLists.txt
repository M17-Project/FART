add_executable(test_crypto test_crypto.c)
target_include_directories(test_crypto PRIVATE ${PROJECT_SOURCE_DIR}/tests/mac)
target_link_libraries(test_crypto fart_crypto)
target_compile_definitions(test_crypto PRIVATE SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME crypto COMMAND test_crypto)

# fart-keygen: make a key, read it back, refuse to replace it.
add_test(NAME crypto_keygen
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_keygen.sh $<TARGET_FILE:fart-keygen>)
