add_executable(portfolio_test portfolio_test.cpp)

target_link_libraries(portfolio_test PRIVATE finkit::portfolio
                                             GTest::gtest_main)

target_compile_definitions(
  portfolio_test
  PRIVATE FINKIT_PORTFOLIO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

gtest_discover_tests(portfolio_test)
