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
option(OME_HEADER_CHECK "Check that every public header compiles on its own" ON)

if(OME_SANITIZE)
  if(MSVC)
    message(FATAL_ERROR "OME_SANITIZE needs GCC or Clang")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

function(ome_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4)
  else()
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
  endif()
endfunction()

# ---- contracts: shared vocabulary, frozen after P1 (header-only) -----------
add_library(ome_contracts INTERFACE)
target_include_directories(ome_contracts INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ome_contracts INTERFACE cxx_std_20)

# ---- Lane E: engine ----------------------------------------------------------
add_library(ome_core
  src/core/order_book.cpp
  src/core/matching_engine.cpp
)
target_link_libraries(ome_core PUBLIC ome_contracts)
ome_warnings(ome_core)

# ---- every public header must compile on its own (and twice) ---------------
if(OME_HEADER_CHECK)
  file(GLOB_RECURSE OME_PUBLIC_HEADERS CONFIGURE_DEPENDS
       ${CMAKE_CURRENT_SOURCE_DIR}/include/ome/*.hpp)
  set(OME_HEADER_CHECK_SOURCES)
  foreach(header ${OME_PUBLIC_HEADERS})
    file(RELATIVE_PATH rel ${CMAKE_CURRENT_SOURCE_DIR}/include ${header})
    string(MAKE_C_IDENTIFIER ${rel} id)
    set(tu ${CMAKE_CURRENT_BINARY_DIR}/header_check/${id}.cpp)
    file(CONFIGURE OUTPUT ${tu}
         CONTENT "#include \"${rel}\"\n#include \"${rel}\"\n")
    list(APPEND OME_HEADER_CHECK_SOURCES ${tu})
  endforeach()
  add_library(ome_header_check OBJECT ${OME_HEADER_CHECK_SOURCES})
  target_link_libraries(ome_header_check PRIVATE ome_contracts)
  ome_warnings(ome_header_check)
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
  include(GoogleTest)

  add_executable(ome_contracts_tests
    tests/unit/contracts/strong_type_test.cpp
    tests/unit/contracts/event_sink_test.cpp
  )
  target_link_libraries(ome_contracts_tests PRIVATE ome_contracts GTest::gtest_main)
  gtest_discover_tests(ome_contracts_tests)

  add_executable(ome_core_tests
    tests/unit/core/price_level_test.cpp
    tests/unit/core/order_book_test.cpp
    tests/unit/core/matching_engine_test.cpp
  )
  target_link_libraries(ome_core_tests PRIVATE ome_core GTest::gtest_main)
  gtest_discover_tests(ome_core_tests)
endif()
