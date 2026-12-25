add_executable(basis_test basis_test.cpp)

target_link_libraries(basis_test PRIVATE finkit::basis GTest::gtest_main)

gtest_discover_tests(basis_test)
