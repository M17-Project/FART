add_executable(fart-phytest phytest.c dpdsim.c fesplit.c)
target_include_directories(fart-phytest PRIVATE ${PROJECT_SOURCE_DIR}/tests/phy)
target_link_libraries(fart-phytest fart_phy)

# Coding, bit error rate estimate and Chase combining.
add_executable(fart-fectest fectest.c)
target_include_directories(fart-fectest PRIVATE ${PROJECT_SOURCE_DIR}/tests/phy
                                                ${PROJECT_SOURCE_DIR}/src/phy)
target_link_libraries(fart-fectest fart_phy fart_mac)

# Prototype: rate selection over the profiles of a group, real PHY in the loop.
add_executable(fart-ratesim ratesim.c)
target_include_directories(fart-ratesim PRIVATE ${PROJECT_SOURCE_DIR}/tests/phy)
target_link_libraries(fart-ratesim fart_phy m)
