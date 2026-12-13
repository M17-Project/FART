foreach(t frame unit agg sim ber qos resp rate harq)
  add_executable(test_mac_${t} test_mac_${t}.c)
  target_include_directories(test_mac_${t} PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
  target_link_libraries(test_mac_${t} fart_mac)
  add_test(NAME mac_${t} COMMAND test_mac_${t})
endforeach()
target_link_libraries(test_mac_sim fart_macsim_lib)

# Hotspot mode and signed control frames, with real Ed25519 keys.
add_executable(test_mac_hotspot test_mac_hotspot.c)
target_include_directories(test_mac_hotspot PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_hotspot fart_mac fart_crypto)
add_test(NAME mac_hotspot COMMAND test_mac_hotspot)

add_executable(test_mac_roles test_mac_roles.c)
target_include_directories(test_mac_roles PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_roles fart_mac fart_crypto)
add_test(NAME mac_roles COMMAND test_mac_roles)

# Strangers, public key on request, replay state across a restart.
add_executable(test_mac_keys test_mac_keys.c)
target_include_directories(test_mac_keys PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_keys fart_mac fart_crypto)
add_test(NAME mac_keys COMMAND test_mac_keys)

# The pin of a verified station: forged frames in every policy mode.
add_executable(test_mac_pinning test_mac_pinning.c)
target_include_directories(test_mac_pinning PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_pinning fart_mac fart_crypto)
add_test(NAME mac_pinning COMMAND test_mac_pinning)

# Node addresses: callsign hash, claims, conflicts of two stations.
add_executable(test_mac_addr test_mac_addr.c)
target_include_directories(test_mac_addr PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_addr fart_mac fart_crypto)
add_test(NAME mac_addr COMMAND test_mac_addr)

# Prints how long two stations share one address.
add_executable(addr_bench addr_bench.c)
target_include_directories(addr_bench PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(addr_bench fart_mac fart_crypto)
add_test(NAME mac_addr_bench COMMAND addr_bench 30)
# Silent hotspot and client probing.
add_executable(test_mac_deadline test_mac_deadline.c)
target_include_directories(test_mac_deadline PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_deadline fart_mac fart_crypto)
add_test(NAME mac_deadline COMMAND test_mac_deadline)

add_executable(test_mac_silent test_mac_silent.c)
target_include_directories(test_mac_silent PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_silent fart_mac fart_crypto)
add_test(NAME mac_silent COMMAND test_mac_silent)

# Prints the airtime of the signed control frames on the real PHY.
add_executable(hotspot_airtime hotspot_airtime.c)
target_include_directories(hotspot_airtime PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(hotspot_airtime fart_mac fart_crypto fart_phy)
add_test(NAME mac_hotspot_airtime COMMAND hotspot_airtime)

# Prints the airtime of IPv6 configuration on the radio link: neighbour
# discovery and DHCPv6-PD against the IPV6 element of the ACCEPT.
add_executable(ip6_airtime ip6_airtime.c)
target_include_directories(ip6_airtime PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(ip6_airtime fart_mac fart_crypto fart_phy fart_net)
add_test(NAME mac_ip6_airtime COMMAND ip6_airtime)

# Silent hotspot simulation (tools/sim/wakesim.c), a few seeds each.
foreach(c "idle;--duration;600" "join;--seeds;20" "multi;--seeds;5;--clients;8"
          "vanish;--seeds;5" "walkin;--seeds;5;--scan-max-ms;10000")
  list(GET c 0 name)
  list(REMOVE_AT c 0)
  add_test(NAME mac_wakesim_${name}
    COMMAND $<TARGET_FILE:fart-wakesim> --check ${c} ${name})
endforeach()

# Channel access: idle times, ordered slots, the open slot.
add_executable(test_mac_access test_mac_access.c)
target_include_directories(test_mac_access PRIVATE ${PROJECT_SOURCE_DIR}/src/mac
                                                   ${PROJECT_SOURCE_DIR}/tools/sim)
target_link_libraries(test_mac_access fart_macsim_lib)
add_test(NAME mac_access COMMAND test_mac_access)

# Relay through the hotspot and COPE network coding.
add_executable(test_mac_relay test_mac_relay.c)
target_include_directories(test_mac_relay PRIVATE ${PROJECT_SOURCE_DIR}/src/mac)
target_link_libraries(test_mac_relay fart_mac fart_crypto)
add_test(NAME mac_relay COMMAND test_mac_relay)
