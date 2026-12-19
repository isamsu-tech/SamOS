cmake_minimum_required(VERSION 3.16)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(samos_ota_tests CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
  enable_testing()
endif()

find_package(OpenSSL REQUIRED)
add_executable(SamOtaTest
  SamOtaTest.cpp
  ${REPO_ROOT}/src/network/OtaUpdater.cpp
  ${REPO_ROOT}/src/network/FirmwareBoardTag.cpp
)
target_include_directories(SamOtaTest PRIVATE
  stubs
  ${REPO_ROOT}
  ${REPO_ROOT}/lib/JsonParser
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/include
)
target_compile_definitions(SamOtaTest PRIVATE SAMOS_LEGACY_PRODUCT=1 CROSSPOINT_VERSION="1.1.0-dev")
target_link_libraries(SamOtaTest PRIVATE OpenSSL::Crypto)
target_compile_options(SamOtaTest PRIVATE -UNDEBUG)
add_test(NAME SamOtaTest COMMAND SamOtaTest)

add_executable(HttpDownloaderTrustTest
  HttpDownloaderTrustTest.cpp
  ${REPO_ROOT}/src/network/HttpDownloader.cpp
)
target_include_directories(HttpDownloaderTrustTest PRIVATE stubs ${REPO_ROOT})
target_compile_definitions(HttpDownloaderTrustTest PRIVATE SAMOS_LEGACY_PRODUCT=1 CROSSPOINT_VERSION="1.1.0-dev")
target_compile_options(HttpDownloaderTrustTest PRIVATE -UNDEBUG)
add_test(NAME HttpDownloaderTrustTest COMMAND HttpDownloaderTrustTest)
