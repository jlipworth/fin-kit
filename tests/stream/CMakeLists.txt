add_executable(stream_test stream_test.cpp)

target_link_libraries(stream_test PRIVATE finkit::stream GTest::gtest_main)

# They share a Redis server and change its settings
gtest_discover_tests(stream_test PROPERTIES RESOURCE_LOCK redis)
