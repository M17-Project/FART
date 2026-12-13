# fart-channeld tests. Each one starts its own medium in a temp directory.
add_executable(test_channeld_config test_config.c)
target_link_libraries(test_channeld_config PRIVATE fart_channeld_core
  fart_test_chanharness)
target_compile_definitions(test_channeld_config PRIVATE
  SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME channeld_config COMMAND test_channeld_config)

# A listen() that waits, preloaded into fart-channeld by channeld_listen.
# No sanitizer in the shim: it is loaded before the runtime.
add_library(test_slow_listen SHARED slow_listen.c)
set_source_files_properties(slow_listen.c PROPERTIES
  COMPILE_OPTIONS "-fno-sanitize=all")

add_executable(test_channeld_medium test_medium.c)
target_link_libraries(test_channeld_medium PRIVATE fart_test_chanharness)
target_compile_definitions(test_channeld_medium PRIVATE
  SOURCE_DIR="${PROJECT_SOURCE_DIR}"
  SLOW_LISTEN_LIB="$<TARGET_FILE:test_slow_listen>")
add_dependencies(test_channeld_medium test_slow_listen)
foreach(t halfduplex mixing gain hidden cfo delay_fir joinleave determinism
          tap realtime control fading doppler timeout noise impulse qrm reload
          listen)
  add_test(NAME channeld_${t} COMMAND test_channeld_medium ${t})
  set_tests_properties(channeld_${t} PROPERTIES TIMEOUT 60 LABELS "channeld")
endforeach()

# Throughput of the medium in free-run mode with 4 station threads.
add_executable(bench_channeld bench.c)
target_link_libraries(bench_channeld PRIVATE fart_test_chanharness Threads::Threads)
add_test(NAME channeld_bench COMMAND bench_channeld 4 20000)
set_tests_properties(channeld_bench PROPERTIES TIMEOUT 120 LABELS "channeld;bench")

# libfartchannel against the medium, bit for bit, and its own properties.
add_executable(test_channeld_chansim test_chansim.c)
target_link_libraries(test_channeld_chansim PRIVATE fartchannel
  fart_test_chanharness)
foreach(t medium_all medium_ge medium_rayleigh fir noise errors)
  add_test(NAME channeld_chansim_${t} COMMAND test_channeld_chansim ${t})
  set_tests_properties(channeld_chansim_${t} PROPERTIES TIMEOUT 60
    LABELS "channeld")
endforeach()
