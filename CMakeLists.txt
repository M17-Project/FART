cmake_minimum_required(VERSION 3.16)
project(fart LANGUAGES C)

# The version that fartd --version prints and the man pages show. The LinHT
# installer sets it to its own version (platform/linht/package/build.sh),
# which is the release tag with the short commit hash for a release.
set(FART_VERSION "dev" CACHE STRING "version of the programs")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON) # GNU11: complex, M_PI, etc.
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wshadow -Wno-unused-parameter)

find_package(Threads REQUIRED)
# The build runs Python 3 to generate the rate table (scripts/phy/gen-ratetab.py) and the man pages.
find_package(Python3 REQUIRED COMPONENTS Interpreter)

include(CTest)

# Vendored libraries (Monocypher).
add_subdirectory(third_party/monocypher)
# Libraries of FART that build on their own and can be copied into another
# project (lib/<name>/README.md): the online TX DC calibration.
add_subdirectory(lib/otxcal)

# A radio backend of a platform (src/daemon/backend.h, platform/README.md):
#   fart_radio_backend(ENTRY SOURCE...)
# compiles the sources into fartd and puts the const struct fd_backend
# ENTRY that they define into the table of the backends.
function(fart_radio_backend entry)
  set_property(GLOBAL APPEND PROPERTY FART_RADIO_BACKENDS ${entry})
  target_sources(fart_daemon PRIVATE ${ARGN})
endfunction()

# Each layer is a static library, and the daemons link the layers together.
# Layer CMake files live next to the sources.
add_subdirectory(src)
add_subdirectory(tools)
# Board support (platform/<board>/, see platform/README.md). The core
# above never uses anything from there.
add_subdirectory(platform)
# The table of the radio backends gets the entries of the platforms.
get_property(backends GLOBAL PROPERTY FART_RADIO_BACKENDS)
set(backends_h "/* Made by CMakeLists.txt: the radio backends of the platforms. */\n")
foreach(entry IN LISTS backends)
  string(APPEND backends_h "FD_PLATFORM_BACKEND(${entry})\n")
endforeach()
file(WRITE ${CMAKE_BINARY_DIR}/backends/fd_backends_platform.h.new "${backends_h}")
configure_file(${CMAKE_BINARY_DIR}/backends/fd_backends_platform.h.new
  ${CMAKE_BINARY_DIR}/backends/fd_backends_platform.h COPYONLY)
# The man pages: one per program of docs/manual-operator/tools/ and
# fartd.ini(5), made from those pages and the documentation tables that the
# programs compile (docs/README.md).
set(man_dir ${CMAKE_BINARY_DIR}/man)
set(man_stamp ${CMAKE_BINARY_DIR}/man.stamp)
set(man_gen ${PROJECT_SOURCE_DIR}/docs/manual-operator/gen-reference.py)
file(GLOB tool_pages CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/docs/manual-operator/tools/*.def)
add_custom_command(OUTPUT ${man_stamp}
  COMMAND ${CMAKE_COMMAND} -E remove_directory ${man_dir}
  COMMAND ${Python3_EXECUTABLE} ${man_gen} man ${man_dir} ${FART_VERSION}
  COMMAND ${CMAKE_COMMAND} -E touch ${man_stamp}
  DEPENDS ${man_gen} ${tool_pages} src/daemon/ctl_cmds.def src/daemon/ctl_fields.def
    src/daemon/config_keys.def src/daemon/profile_keys.def
    src/daemon/fartd_opts.def tools/fartctl/fartctl_opts.def
  COMMENT "man pages")
add_custom_target(man ALL DEPENDS ${man_stamp})
install(DIRECTORY ${man_dir}/ DESTINATION share/man)
install(TARGETS fartd fartctl RUNTIME DESTINATION bin)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
