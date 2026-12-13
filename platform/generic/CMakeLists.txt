# The example configurations of a router with two radios load in fartd.
foreach(name bh ap)
  add_test(NAME generic_config_${name} COMMAND fartd --check-config
    -c ${CMAKE_CURRENT_SOURCE_DIR}/examples/rru2/fartd-${name}.ini)
endforeach()
