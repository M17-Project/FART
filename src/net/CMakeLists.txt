add_library(fart_net STATIC ipmap.c ip6map.c iphc.c ula.c ra.c qos.c)
target_include_directories(fart_net PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fart_net PUBLIC m)
