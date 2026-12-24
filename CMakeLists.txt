# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.25)

project(cm_base
    VERSION 0.1.0
    DESCRIPTION "What the CMaNGOS programs have in common"
    LANGUAGES CXX)

# Built alone, or taken by another project with FetchContent: it then names the parts it wants. A part only looks for, or
# downloads, what it needs itself.
option(CM_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
set(CM_BASE_PARTS "log;paths" CACHE STRING "Parts to build: log, paths")

option(CM_COVERAGE "Measure what the tests cover (GCC, gcov)" OFF)
if(CM_COVERAGE)
    add_compile_options(--coverage -O0)
    add_link_options(--coverage)
    add_compile_definitions(CM_COVERAGE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    enable_testing()
endif()

include(cmake/CmHelpers.cmake)

foreach(part IN LISTS CM_BASE_PARTS)
    add_subdirectory(lib/${part})
endforeach()
