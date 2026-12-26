# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.25)

project(cm_base
    VERSION 0.1.0
    DESCRIPTION "What the CMaNGOS programs have in common"
    LANGUAGES CXX)

# Built alone, or taken by another project with FetchContent: it then names the parts it wants. A part only looks for, or
# downloads, what it needs itself.
option(CM_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(CM_FUZZ "Build the fuzzers (Clang)" OFF)
set(CM_BASE_ALL_PARTS bytes config content crypto link log net paths store)
if(PROJECT_IS_TOP_LEVEL)
    set(CM_BASE_PARTS "${CM_BASE_ALL_PARTS}" CACHE STRING "Parts to build")
else()
    set(CM_BASE_PARTS "log;paths" CACHE STRING "Parts to build: ${CM_BASE_ALL_PARTS}")
endif()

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

# The parts that others need, before them.
if("link" IN_LIST CM_BASE_PARTS)
    list(PREPEND CM_BASE_PARTS net)
endif()
if("config" IN_LIST CM_BASE_PARTS)
    list(PREPEND CM_BASE_PARTS paths)
endif()
foreach(part config content crypto link net store)
    if(part IN_LIST CM_BASE_PARTS)
        list(PREPEND CM_BASE_PARTS bytes)
    endif()
endforeach()
list(REMOVE_DUPLICATES CM_BASE_PARTS)
foreach(part IN LISTS CM_BASE_PARTS)
    add_subdirectory(lib/${part})
endforeach()
