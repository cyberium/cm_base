# SPDX-License-Identifier: MIT
include_guard(GLOBAL)

# Warnings for our own code.
add_library(cm_warnings INTERFACE)
if(MSVC)
    target_compile_options(cm_warnings INTERFACE /W4 /permissive- /utf-8)
    target_compile_definitions(cm_warnings INTERFACE _CRT_SECURE_NO_WARNINGS) # std::getenv, std::localtime
else()
    target_compile_options(cm_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wnon-virtual-dtor
        -Wold-style-cast -Wcast-align -Wimplicit-fallthrough)
endif()
# Errors for us only: a newer compiler must not stop those who just build a server.
option(CM_WARNINGS_AS_ERRORS "Warnings of cm_base are errors" ${PROJECT_IS_TOP_LEVEL})
if(CM_WARNINGS_AS_ERRORS)
    target_compile_options(cm_warnings INTERFACE $<IF:$<BOOL:${MSVC}>,/WX,-Werror>)
endif()

# cm_add_test(<name> SOURCES <files...> [LIBS <targets...>]): a test program, with Boost.Test (its headers only).
function(cm_add_test name)
    if(NOT CM_TESTS)
        return()
    endif()
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    find_package(Boost 1.83 CONFIG REQUIRED)
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS} Boost::headers cm_warnings)
    target_compile_definitions(${name} PRIVATE BOOST_ALL_NO_LIB) # its headers only
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()
