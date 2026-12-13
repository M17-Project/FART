# fart-uplink, the NAT script of fartd ([net] netfilter_cmd), against a
# fake nft.
add_test(NAME uplink_script
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_fart_uplink.sh ${PROJECT_SOURCE_DIR}
  ${CMAKE_CURRENT_BINARY_DIR})
