add_executable(sam_engines_test
  SamEnginesTest.cpp
  ${REPO_ROOT}/lib/ZhuyinIme/ZhuyinIme.c
  ${REPO_ROOT}/lib/ZhConvert/ZhConvert.c
  ${REPO_ROOT}/src/activities/apps/pomodoro/extra_pomodoro.c
)
target_include_directories(sam_engines_test PRIVATE
  ${REPO_ROOT}/lib/ZhuyinIme
  ${REPO_ROOT}/lib/ZhConvert
  ${REPO_ROOT}/src/activities/apps/pomodoro
)
target_link_libraries(sam_engines_test PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(sam_engines_test)
