# Monocypher: Ed25519 signatures (RFC 8032) for the signed control frames.
#
# Vendored, not changed:
#   version  4.0.2
#   source   https://monocypher.org/download/monocypher-4.0.2.tar.gz
#   sha512   bf275d4c53ff94af6cdc723a4e002e9f080f4d1436c86c76bb37870b34807f1d
#            7b32331d8ff8a1aeb369e946f3769021e03e63efac25b82efc5abf54dc084714
#   files    src/monocypher.[ch], src/optional/monocypher-ed25519.[ch],
#            LICENCE.md
#   licence  BSD-2-Clause OR CC0-1.0 (see LICENCE.md)
#
# To update: replace the five files with the files of the new release and
# change the version and the checksum above. tests/crypto checks the RFC
# 8032 test vectors against the new code.
#
# -DFART_SYSTEM_MONOCYPHER=ON links a system library in place of these
# files. The library must have the Ed25519 part (monocypher-ed25519.h),
# which the upstream makefile builds by default.
option(FART_SYSTEM_MONOCYPHER "Link the system Monocypher library" OFF)

if(FART_SYSTEM_MONOCYPHER)
  find_library(MONOCYPHER_LIB monocypher REQUIRED)
  find_path(MONOCYPHER_INCLUDE monocypher-ed25519.h REQUIRED)
  add_library(monocypher INTERFACE)
  target_include_directories(monocypher SYSTEM INTERFACE ${MONOCYPHER_INCLUDE})
  target_link_libraries(monocypher INTERFACE ${MONOCYPHER_LIB})
else()
  add_library(monocypher STATIC monocypher.c monocypher-ed25519.c)
  target_include_directories(monocypher SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  # Third-party code: the warning options of the project do not apply.
  target_compile_options(monocypher PRIVATE -w)
endif()
