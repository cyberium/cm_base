# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmSqlite.cmake")

add_library(cm_config STATIC src/Database.cpp src/Settings.cpp src/Terminal.cpp src/Text.cpp)
add_library(cm::config ALIAS cm_config)
target_include_directories(cm_config PUBLIC include)
target_compile_features(cm_config PUBLIC cxx_std_20)
target_link_libraries(cm_config PUBLIC cm::bytes PRIVATE cm::paths cm::sqlite cm_warnings)

cm_add_test(cm_config_tests SOURCES tests/SettingsTests.cpp LIBS cm::config cm::paths cm::sqlite)
cm_embed_text(cm_config_tests test_documentation "${CMAKE_CURRENT_SOURCE_DIR}/tests/server.conf.dist")
