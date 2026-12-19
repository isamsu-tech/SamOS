add_executable(VerticalTextTest
  VerticalTextTest.cpp
)

target_link_libraries(VerticalTextTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(VerticalTextTest)
