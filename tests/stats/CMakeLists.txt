add_executable(stats_test stats_test.cpp)

target_link_libraries(stats_test PRIVATE finkit::stats GTest::gtest_main)

gtest_discover_tests(stats_test)
