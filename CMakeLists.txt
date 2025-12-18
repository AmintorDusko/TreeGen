cmake_minimum_required(VERSION 3.20)

project(treegen
    VERSION 0.1.0
    DESCRIPTION "Unlabeled rooted tree generator with constrained leaves (C++20)"
    LANGUAGES CXX
)

# ----------------------------
# Global configuration
# ----------------------------
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(TREEGEN_ENABLE_NATIVE "Enable -march=native (non-portable binary)" ON)
option(TREEGEN_ENABLE_LTO "Enable link-time optimization (if supported)" ON)
option(TREEGEN_ENABLE_SANITIZERS "Enable ASan/UBSan for debug builds (Clang/GCC)" OFF)
option(TREEGEN_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)

# ----------------------------
# Library (header-only)
# ----------------------------
add_library(treegen_headers INTERFACE)
target_include_directories(treegen_headers INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(treegen_headers INTERFACE cxx_std_20)

# ----------------------------
# Warnings
# ----------------------------
if (MSVC)
    message(STATUS "Enabling MSVC warnings")
    target_compile_options(treegen_headers INTERFACE /W4)
    if (TREEGEN_WARNINGS_AS_ERRORS)
        target_compile_options(treegen_headers INTERFACE /WX)
    endif()
else()
    message(STATUS "Enabling GCC/Clang warnings")
    target_compile_options(treegen_headers INTERFACE -Wall -Wextra -Wpedantic)
    if (TREEGEN_WARNINGS_AS_ERRORS)
        target_compile_options(treegen_headers INTERFACE -Werror)
    endif()
endif()

# ----------------------------
# Optimization / tuning
# ----------------------------
if (TREEGEN_ENABLE_NATIVE AND NOT MSVC)
    message(STATUS "Enabling -march=native")
    target_compile_options(treegen_headers INTERFACE -march=native)
endif()

# ----------------------------
# Threads
# ----------------------------
find_package(Threads REQUIRED)

# ----------------------------
# Sanitizers (intended for Debug)
# ----------------------------
if (TREEGEN_ENABLE_SANITIZERS AND NOT MSVC)
    message(STATUS "Enabling sanitizers (address/undefined)")
    target_compile_options(treegen_headers INTERFACE -fsanitize=address,undefined)
    target_link_options(treegen_headers INTERFACE -fsanitize=address,undefined)
endif()

# ----------------------------
# LTO (link-time optimization)
# ----------------------------
if (TREEGEN_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
    if (ipo_supported)
        message(STATUS "Enabling IPO/LTO")
        set_property(TARGET treegen_headers PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        message(WARNING "TREEGEN_ENABLE_LTO requested, but IPO/LTO not supported: ${ipo_error}")
    endif()
endif()

# ----------------------------
# Executable
# ----------------------------
add_executable(treegen
    src/main.cpp
)
target_link_libraries(treegen PRIVATE treegen_headers Threads::Threads)

# ----------------------------
# Tests (via main --tests)
# ----------------------------
include(CTest)
if (BUILD_TESTING)
    message(STATUS "Enabling tests")
    add_test(NAME treegen_tests COMMAND treegen --tests)
endif()
