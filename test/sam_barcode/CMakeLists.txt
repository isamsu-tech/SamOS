cmake_minimum_required(VERSION 3.16)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(sam_barcode_tests CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
  enable_testing()
endif()

# Plain asserts, no gtest: this target must build standalone
# (cmake -S test/sam_barcode) without fetching anything. The stubs
# directory comes first so SamBarcode.cpp picks up the host
# GfxRenderer/fontIds instead of the firmware ones.
add_executable(SamBarcodeTest
  SamBarcodeTest.cpp
  ${REPO_ROOT}/src/sam/SamBarcode.cpp
)
target_include_directories(SamBarcodeTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/src
)
target_compile_definitions(SamBarcodeTest PRIVATE SAMOS_PRODUCT=1)
target_compile_options(SamBarcodeTest PRIVATE -UNDEBUG -Wall -Wextra)
add_test(NAME SamBarcodeTest COMMAND SamBarcodeTest)
