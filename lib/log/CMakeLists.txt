# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmSpdlog.cmake")
find_package(Threads REQUIRED)

add_library(cm_log STATIC src/LineEditor.cpp src/Log.cpp src/Output.cpp src/Prompt.cpp src/Writers.cpp)
add_library(cm::log ALIAS cm_log)
target_include_directories(cm_log PUBLIC include)
target_compile_features(cm_log PUBLIC cxx_std_20)
target_link_libraries(cm_log PUBLIC Threads::Threads PRIVATE spdlog::spdlog cm_warnings)

cm_add_test(cm_log_tests SOURCES tests/LogTests.cpp tests/ConsoleTests.cpp LIBS cm::log spdlog::spdlog)
if(TARGET cm_log_tests)
    target_include_directories(cm_log_tests PRIVATE src) # a file over several days
endif()
