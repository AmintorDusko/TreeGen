cmake_minimum_required(VERSION 3.20)

project(treegen
    VERSION 0.1.0
    DESCRIPTION "Unlabeled rooted tree generator with constrained leaves (C++20)"
    LANGUAGES CXX
)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Default build type for single-config generators
if (NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    message(STATUS "CMAKE_BUILD_TYPE not set; defaulting to Release")
endif()

# ------------------------------------------------------------
# Options
# ------------------------------------------------------------
option(TREEGEN_WARNINGS_AS_ERRORS "Treat warnings as errors (developer option)" OFF)
option(TREEGEN_ENABLE_LTO         "Enable IPO/LTO for non-Debug builds when supported" ON)
option(TREEGEN_ENABLE_NATIVE      "Enable -march=native (non-portable, non-Debug only)" ON)
option(TREEGEN_ENABLE_SANITIZERS  "Enable ASan/UBSan in Debug (Clang/GCC only)" ON)

# ------------------------------------------------------------
# Dependencies
# ------------------------------------------------------------
find_package(Threads REQUIRED)

# ------------------------------------------------------------
# Header-only interface target
# ------------------------------------------------------------
add_library(treegen_headers INTERFACE)
target_include_directories(treegen_headers INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(treegen_headers INTERFACE cxx_std_20)

# ------------------------------------------------------------
# Executable
# ------------------------------------------------------------
add_executable(treegen src/main.cpp)
target_link_libraries(treegen PRIVATE treegen_headers Threads::Threads)

# ------------------------------------------------------------
# Warnings
# ------------------------------------------------------------
if (MSVC)
    message(STATUS "Enabling MSVC warnings")
    target_compile_options(treegen PRIVATE
        /W4
        /permissive-
        /Zc:__cplusplus
        $<$<BOOL:${TREEGEN_WARNINGS_AS_ERRORS}>:/WX>
    )
else()
    message(STATUS "Enabling GCC/Clang warnings")
    target_compile_options(treegen PRIVATE
        -Wall -Wextra -Wpedantic
        $<$<BOOL:${TREEGEN_WARNINGS_AS_ERRORS}>:-Werror>
    )
endif()

# Debug/non-Debug policy
if (MSVC)
    target_compile_options(treegen PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/O2>
    )
else()
    target_compile_options(treegen PRIVATE
        $<$<CONFIG:Debug>:-Og>
        $<$<CONFIG:Debug>:-g3>
        $<$<NOT:$<CONFIG:Debug>>:-O3>
        $<$<NOT:$<CONFIG:Debug>>:-DNDEBUG> # disable asserts in non-Debug builds
    )
endif()

# Optional non-Debug CPU tuning (opt-in for portability)
if (TREEGEN_ENABLE_NATIVE AND NOT MSVC)
    target_compile_options(treegen PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:-march=native>
    )
endif()

# Debug sanitizers (Clang/GCC)
if (TREEGEN_ENABLE_SANITIZERS AND NOT MSVC)
    target_compile_options(treegen PRIVATE
        $<$<CONFIG:Debug>:-fsanitize=address,undefined>
        $<$<CONFIG:Debug>:-fno-omit-frame-pointer>
    )
    target_link_options(treegen PRIVATE
        $<$<CONFIG:Debug>:-fsanitize=address,undefined>
    )
endif()

# IPO/LTO for non-Debug builds
if (TREEGEN_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT treegen_ipo_ok OUTPUT treegen_ipo_err)
    if (treegen_ipo_ok)
        set_property(TARGET treegen PROPERTY
            INTERPROCEDURAL_OPTIMIZATION $<$<NOT:$<CONFIG:Debug>>:TRUE>
        )
        message(STATUS "IPO/LTO enabled for non-Debug configurations")
    else()
        message(WARNING "IPO/LTO requested but not supported: ${treegen_ipo_err}")
    endif()
endif()

# ----------------------------
# Tests (via main --tests)
# ----------------------------
include(CTest)
if (BUILD_TESTING)
    message(STATUS "Enabling tests")
    add_test(NAME treegen_tests COMMAND treegen --tests)
endif()
