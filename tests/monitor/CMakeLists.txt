add_executable(test_monitor test_monitor.c)
target_include_directories(test_monitor PRIVATE ${PROJECT_SOURCE_DIR}/tests/mac)
target_link_libraries(test_monitor fart_monitor m)
add_test(NAME monitor COMMAND test_monitor)
