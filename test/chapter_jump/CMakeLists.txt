add_executable(ChapterJumpTest
  ChapterJumpTest.cpp
)

target_link_libraries(ChapterJumpTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(ChapterJumpTest)
