# fart-channeld: the virtual RF medium. The engine is a static library so
# the tests can link the configuration parser directly.
# The front end fault model (fart/frontend.h) and the RF corrections that
# it uses (fart/rf.h) are two files without other dependencies: the
# medium compiles them in, and does not need the PHY.
add_library(fart_channeld_core STATIC config.c medium.c chan.c
            ${PROJECT_SOURCE_DIR}/src/phy/frontend.c
            ${PROJECT_SOURCE_DIR}/src/phy/fe/rf.c)
target_include_directories(fart_channeld_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fart_channeld_core PUBLIC m)

add_executable(fart-channeld main.c)
target_link_libraries(fart-channeld PRIVATE fart_channeld_core)

# libfartchannel: one link of the medium as a shared library (chansim.h),
# for simulations outside the medium, for example from Python with ctypes.
# The same sources as the medium, so both give the same samples.
add_library(fartchannel SHARED chan.c chansim.c config.c
            ${PROJECT_SOURCE_DIR}/src/phy/frontend.c
            ${PROJECT_SOURCE_DIR}/src/phy/fe/rf.c)
target_include_directories(fartchannel PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fartchannel PRIVATE m)
set_target_properties(fartchannel PROPERTIES VERSION 1 SOVERSION 1
  C_VISIBILITY_PRESET default)
