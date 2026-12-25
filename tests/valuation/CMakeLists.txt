add_executable(valuation_test bond_test.cpp swap_test.cpp)

target_link_libraries(
  valuation_test PRIVATE finkit::valuation finkit::bootstrap GTest::gtest_main)

gtest_discover_tests(valuation_test)
