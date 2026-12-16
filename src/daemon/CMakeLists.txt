# fartd: the station daemon. The parts are a static library so that the
# tests can link the configuration parser.
add_library(fart_daemon STATIC cca.c config.c profile.c log.c station.c ctl.c ipnet.c ipfwd.c lan6.c uplink.c
  radio_sel.c iqtap.c burstlog.c switch.c nodeaddr.c txdpd.c spectrum.c busy.c rec.c
  txlevel.c authkeys.c rxsleep.c testmsdu.c tun.c ipbind.c backend.c backend_virtual.c
  backend_split.c txobs.c rxthread.c)
target_include_directories(fart_daemon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/include)
if(FART_HAVE_ALSA)
  target_sources(fart_daemon PRIVATE backend_alsa.c)
endif()
# The entries of the platforms in the table of the radio backends
# (backend.c): the top CMakeLists.txt writes the list after the platforms.
target_include_directories(fart_daemon PRIVATE ${CMAKE_BINARY_DIR}/backends)
target_link_libraries(fart_daemon PUBLIC fart_radio fart_phy fart_mac fart_net
  fart_monitor fart_crypto fart_dsp otxcal Threads::Threads m)

add_executable(fartd main.c)
target_link_libraries(fartd PRIVATE fart_daemon)
target_compile_definitions(fartd PRIVATE FART_VERSION="${FART_VERSION}")
