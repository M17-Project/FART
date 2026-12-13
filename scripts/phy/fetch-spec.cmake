# SPDX-License-Identifier: GPL-3.0-or-later
#
# Makes sure that FILE holds the archive of a specification with the
# SHA-256 hash SHA256, and downloads it from URL when it does not:
#
#   cmake -DURL=... -DSHA256=... -DFILE=... -P fetch-spec.cmake
#
# A copy that is already there with the right hash is used as it is, so a
# build without network works when FILE was put there before
# (FART_SPEC_DIR, src/phy/CMakeLists.txt).
foreach(var URL SHA256 FILE)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "fetch-spec.cmake: ${var} is not set")
  endif()
endforeach()

if(EXISTS "${FILE}")
  file(SHA256 "${FILE}" have)
  if(have STREQUAL SHA256)
    return()
  endif()
  message(STATUS "${FILE} has the hash ${have}, not ${SHA256}: downloading it again")
endif()

get_filename_component(dir "${FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${dir}")
message(STATUS "Downloading ${URL}")
file(DOWNLOAD "${URL}" "${FILE}.part" TLS_VERIFY ON STATUS status)
list(GET status 0 code)
if(code EQUAL 0)
  file(SHA256 "${FILE}.part" have)
  if(NOT have STREQUAL SHA256)
    set(code 1)
    set(why "the hash is ${have}, not ${SHA256}")
  endif()
else()
  list(GET status 1 why)
endif()
if(NOT code EQUAL 0)
  file(REMOVE "${FILE}.part")
  message(FATAL_ERROR "Could not download ${URL}: ${why}. For a build "
    "without network, put this file with the SHA-256 hash ${SHA256} into "
    "the directory FART_SPEC_DIR (now ${dir}).")
endif()
file(RENAME "${FILE}.part" "${FILE}")
