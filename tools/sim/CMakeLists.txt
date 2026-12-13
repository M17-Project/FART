# Frame-level MAC simulator: a reusable library and the fart-macsim tool.
add_library(fart_macsim_lib STATIC macsim.c model.c flows.c)
target_include_directories(fart_macsim_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
                           PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(fart_macsim_lib PUBLIC fart_mac fart_crypto m)

add_executable(fart-macsim main.c)
target_link_libraries(fart-macsim fart_macsim_lib fart_phy fart_monitor)

# Silent hotspot and client probing: airtime, join latency over seeds.
add_executable(fart-wakesim wakesim.c)
target_link_libraries(fart-wakesim fart_mac fart_crypto fart_phy m)
target_include_directories(fart-wakesim PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
