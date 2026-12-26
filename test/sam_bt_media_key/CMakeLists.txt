cmake_minimum_required(VERSION 3.16)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(sam_bt_media_key_tests CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
  enable_testing()
endif()

# Plain asserts, no gtest: this target must build standalone
# (cmake -S test/sam_bt_media_key) without fetching anything. The
# parser is header-only in SamBtAudio.h, so no firmware sources or
# stubs are needed.
add_executable(SamBtMediaKeyTest SamBtMediaKeyTest.cpp)
target_include_directories(SamBtMediaKeyTest PRIVATE ${REPO_ROOT}/src)
target_compile_options(SamBtMediaKeyTest PRIVATE -UNDEBUG -Wall -Wextra)
add_test(NAME SamBtMediaKeyTest COMMAND SamBtMediaKeyTest)
