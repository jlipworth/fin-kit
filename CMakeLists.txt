cmake_minimum_required(VERSION 3.28)
project(
  finkit
  VERSION 0.2.0
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# C++20 modules support
set(CMAKE_CXX_SCAN_FOR_MODULES ON)

# Default to an optimized build when a single-config generator is used without
# an explicit CMAKE_BUILD_TYPE (an empty build type compiles with no -O level).
get_property(_finkit_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT _finkit_multi_config AND NOT CMAKE_BUILD_TYPE)
  message(STATUS "CMAKE_BUILD_TYPE not set; defaulting to Release")
  set(CMAKE_BUILD_TYPE
      Release
      CACHE STRING "Build type" FORCE)
endif()

option(FINKIT_NATIVE_ARCH
       "Tune for the build machine's CPU (-march=native); not portable" OFF)
option(FINKIT_LTO "Enable ThinLTO for Release builds (Clang only)" OFF)

# Defines BUILD_TESTING (default ON) and calls enable_testing() when it is set
include(CTest)

# Homebrew paths for macOS (Boost only - QuantLib must be built with LLVM
# libc++)
if(APPLE)
  execute_process(
    COMMAND brew --prefix
    OUTPUT_VARIABLE HOMEBREW_PREFIX
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  list(APPEND CMAKE_PREFIX_PATH "${HOMEBREW_PREFIX}")

  # Boost headers for QuantLib (brew install boost)
  execute_process(
    COMMAND brew --prefix boost
    OUTPUT_VARIABLE BOOST_PREFIX
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  set(BOOST_ROOT "${BOOST_PREFIX}")
endif()

# QuantLib built with LLVM libc++ (see scripts/build-quantlib.sh) IMPORTANT:
# Homebrew's QuantLib uses system libc++ which is ABI-incompatible with LLVM's
# libc++. We must use a custom build.
set(QUANTLIB_ROOT
    "$ENV{HOME}/.local/quantlib-llvm"
    CACHE PATH "QuantLib install prefix")
list(PREPEND CMAKE_PREFIX_PATH "${QUANTLIB_ROOT}")
find_package(QuantLib 1.40 REQUIRED)

# Boost headers (required by QuantLib)
find_package(Boost REQUIRED)

# QuantLib's installed config exports the Homebrew prefix include directory it
# was built against. That leaks every Homebrew header (e.g. a newer fmt than
# Conan's) ahead of Conan packages and breaks linking. Keep only QuantLib's own
# headers and take Boost from its keg-only include directory instead.
if(APPLE AND HOMEBREW_PREFIX)
  get_target_property(_quantlib_includes QuantLib::QuantLib
                      INTERFACE_INCLUDE_DIRECTORIES)
  list(REMOVE_ITEM _quantlib_includes "${HOMEBREW_PREFIX}/include")
  set_target_properties(
    QuantLib::QuantLib
    PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_quantlib_includes}"
               INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "")
  target_link_libraries(QuantLib::QuantLib INTERFACE Boost::boost)
endif()

# Conan-installed packages
find_package(libpqxx REQUIRED)
find_package(redis++ REQUIRED)
find_package(spdlog REQUIRED)
find_package(fmt REQUIRED)
find_package(tomlplusplus REQUIRED)
find_package(Eigen3 REQUIRED)

# spdlog must use Conan's fmt rather than its bundled copy. Conan only supplies
# this definition per configuration, which module dependency scanning can miss,
# so define it once here for every consumer.
target_compile_definitions(spdlog::spdlog INTERFACE SPDLOG_FMT_EXTERNAL)

# Skip Eigen's runtime assertions outside Debug, even if NDEBUG is not defined
target_compile_definitions(Eigen3::Eigen
                           INTERFACE $<$<NOT:$<CONFIG:Debug>>:EIGEN_NO_DEBUG>)

# GoogleTest via FetchContent
if(BUILD_TESTING)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.14.0)
  # cmake-lint: disable=C0103
  set(gtest_force_shared_crt
      ON
      CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

# Project-local build flags. Everything from here on applies only to targets
# created below, so third-party code (GoogleTest above) is unaffected.
add_library(finkit_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(finkit_warnings INTERFACE -Wall -Wextra -Wpedantic
                                                   -Werror=return-type)
endif()
link_libraries(finkit_warnings)

# Applied to all fin-kit targets at once: C++20 module interfaces and their
# importers must agree on target features.
if(FINKIT_NATIVE_ARCH)
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-march=native FINKIT_HAS_MARCH_NATIVE)
  if(NOT FINKIT_HAS_MARCH_NATIVE)
    message(FATAL_ERROR "FINKIT_NATIVE_ARCH: compiler rejects -march=native")
  endif()
  add_compile_options(-march=native)
endif()

if(FINKIT_LTO)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "FINKIT_LTO requires Clang (ThinLTO)")
  endif()
  # CMake maps this to -flto=thin on Clang and archives with llvm-ar
  if(NOT CMAKE_CXX_COMPILER_AR OR NOT CMAKE_CXX_COMPILER_RANLIB)
    message(
      FATAL_ERROR "FINKIT_LTO needs llvm-ar and llvm-ranlib (on Debian and "
                  "Ubuntu, install the llvm-<version> package)")
  endif()
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  if(NOT APPLE)
    # GNU ld cannot read LLVM bitcode without a plugin
    add_link_options($<$<CONFIG:Release>:-fuse-ld=lld>)
  endif()
endif()

# Source modules
add_subdirectory(src/core)
add_subdirectory(src/data)
add_subdirectory(src/types)
add_subdirectory(src/portfolio)
add_subdirectory(src/bootstrap)
add_subdirectory(src/basis)
add_subdirectory(src/stats)
add_subdirectory(src/valuation)
add_subdirectory(src/trading)
add_subdirectory(src/risk)
add_subdirectory(src/curves)
add_subdirectory(src/analysis)
add_subdirectory(src/backtest)
add_subdirectory(src/viz)

# Applications
add_subdirectory(apps)

# Services
add_subdirectory(services)

# Tests
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

# Scratch/validation scripts (untracked, optional)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/scratch/CMakeLists.txt")
  add_subdirectory(scratch)
endif()
