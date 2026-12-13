# The rate table of the linear profiles: scripts/phy/gen-ratetab.py makes
# it at build time from the receiver calibration in ratecal/.
set(_ratecal ${CMAKE_CURRENT_SOURCE_DIR}/ratecal/cal_110k_1500.csv
             ${CMAKE_CURRENT_SOURCE_DIR}/ratecal/cal_25k_1500.csv)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ratetab.c
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/phy/gen-ratetab.py
          -o ${CMAKE_CURRENT_BINARY_DIR}/ratetab.c ${_ratecal}
  DEPENDS ${PROJECT_SOURCE_DIR}/scripts/phy/gen-ratetab.py ${_ratecal}
  COMMENT "Generating ratetab.c"
  VERBATIM)

# Base graph 2 of the LDPC code (ldpc.c): scripts/phy/ldpc_bg2_gen.py
# makes it at build time from Table 5.3.2-3 of 3GPP TS 38.212, version
# 15.2.0. The build downloads the archive of the specification from 3GPP
# once and keeps it in FART_SPEC_DIR. A build without network (a package
# build in Yocto, for example) sets FART_SPEC_DIR, as a CMake variable or
# in the environment, to a directory that holds 38212-f20.zip already.
set(FART_SPEC_DIR "$ENV{FART_SPEC_DIR}" CACHE PATH
  "directory of the 3GPP TS 38.212 archive (default: spec/ in the build directory)")
if(FART_SPEC_DIR)
  set(_spec_dir ${FART_SPEC_DIR})
else()
  set(_spec_dir ${PROJECT_BINARY_DIR}/spec)
endif()
set(_ts38212_url https://www.3gpp.org/ftp/Specs/archive/38_series/38.212/38212-f20.zip)
set(_ts38212_sha256 74f51f41d940f0a3bdca28ee5d55ab44de13bb367a759590e2b9147e681f047b)
set(_ts38212 ${_spec_dir}/38212-f20.zip)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ldpc_bg2.inc
  COMMAND ${CMAKE_COMMAND} -DURL=${_ts38212_url} -DSHA256=${_ts38212_sha256}
          -DFILE=${_ts38212} -P ${PROJECT_SOURCE_DIR}/scripts/phy/fetch-spec.cmake
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/phy/ldpc_bg2_gen.py
          ${_ts38212} ${CMAKE_CURRENT_BINARY_DIR}/ldpc_bg2.inc
  DEPENDS ${PROJECT_SOURCE_DIR}/scripts/phy/ldpc_bg2_gen.py
          ${PROJECT_SOURCE_DIR}/scripts/phy/fetch-spec.cmake
  COMMENT "Generating ldpc_bg2.inc from 3GPP TS 38.212"
  VERBATIM)
# The tests that read the table directly depend on this target too.
add_custom_target(fart_ldpc_bg2 DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/ldpc_bg2.inc)

add_library(fart_phy STATIC phy.c cgmsk.c lphy.c
                            frontend.c dpd.c
                            ldpc.c ldpc_kern.c softber.c harq.c pfec.c
                            crc.c payload.c
                            ${CMAKE_CURRENT_BINARY_DIR}/ratetab.c
                            ${CMAKE_CURRENT_BINARY_DIR}/ldpc_bg2.inc)
add_dependencies(fart_phy fart_ldpc_bg2)
target_include_directories(fart_phy PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_include_directories(fart_phy PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(fart_phy PUBLIC fart_fe fart_dsp m)
# No fused multiply-add, as in the front end (fe/CMakeLists.txt): the
# back end, its estimates and the transmitter give the same bits on every
# CPU.
target_compile_options(fart_phy PRIVATE -ffp-contract=off)

# The LDPC decoder kernel works on integers: the portable and the vector
# version give the same result with any flags.
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  set_source_files_properties(ldpc_kern.c ldpc.c PROPERTIES COMPILE_FLAGS "-O3")
endif()
# The interleaver works on integers too.
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  set_source_files_properties(payload.c PROPERTIES COMPILE_FLAGS "-O3")
endif()
if(FART_PHY_NO_VECTOR)
  target_compile_definitions(fart_phy PRIVATE FART_PHY_NO_VECTOR)
endif()
