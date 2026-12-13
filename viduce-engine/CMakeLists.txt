cmake_minimum_required(VERSION 3.25)

set(CMAKE_C_COMPILER "/usr/bin/clang")
set(CMAKE_CXX_COMPILER "/usr/bin/clang++")

project(viduce_engine)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(BUILD_TESTING "" OFF)
if (NOT CMAKE_BUILD_TYPE MATCHES "Release")
    set(BUILD_TESTING ON)
    enable_testing()
endif()

# Sanitizer for the engine's tests and demo. `address` instruments only those;
# `thread` instruments all engine code (but not deps) so that races inside
# libraries are caught. Build with `thread` to run the tests labelled `tsan`.
set(VIDUCE_SANITIZER "address" CACHE STRING "Sanitizer to build with: address or thread")
set_property(CACHE VIDUCE_SANITIZER PROPERTY STRINGS address thread)
if (NOT VIDUCE_SANITIZER MATCHES "^(address|thread)$")
    message(FATAL_ERROR "VIDUCE_SANITIZER must be address or thread, got '${VIDUCE_SANITIZER}'")
endif()

add_subdirectory(deps)

if (VIDUCE_SANITIZER STREQUAL "thread")
    add_compile_options(-fsanitize=thread)
    add_link_options(-fsanitize=thread)
endif()

add_subdirectory(src)
if (BUILD_TESTING)
    add_subdirectory(test)
endif()
