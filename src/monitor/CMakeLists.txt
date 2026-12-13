# MAC monitor: UDP export of the MPDUs for Wireshark (tools/wireshark).
add_library(fart_monitor STATIC monitor.c)
target_include_directories(fart_monitor PUBLIC ${PROJECT_SOURCE_DIR}/include)
