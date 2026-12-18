cmake_minimum_required(VERSION 3.20)
project(ome LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(OME_BUILD_TESTS "Build unit tests" ON)
option(OME_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

if(OME_SANITIZE)
  if(MSVC)
    message(FATAL_ERROR "OME_SANITIZE needs GCC or Clang")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

# ---- engine library --------------------------------------------------------
add_library(ome
  src/order_book.cpp
  src/matching_engine.cpp
)
target_include_directories(ome PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(NOT MSVC)
  target_compile_options(ome PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()

# ---- tests -----------------------------------------------------------------
if(OME_BUILD_TESTS)
  enable_testing()
  find_package(GTest QUIET)
  if(NOT GTest_FOUND)
    include(FetchContent)
    FetchContent_Declare(
      googletest
      GIT_REPOSITORY https://github.com/google/googletest.git
      GIT_TAG        v1.15.2
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
  endif()

  add_executable(ome_tests
    tests/unit/price_level_test.cpp
    tests/unit/order_book_test.cpp
    tests/unit/matching_engine_test.cpp
  )
  target_link_libraries(ome_tests PRIVATE ome GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(ome_tests)
endif()
