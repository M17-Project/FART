add_library(fart_mac STATIC mac.c frame.c harq.c addr.c qos.c rate.c relay.c)
target_include_directories(fart_mac PUBLIC ${PROJECT_SOURCE_DIR}/include
                                    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(fart_mac PUBLIC m)
