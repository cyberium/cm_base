# SPDX-License-Identifier: MIT
add_library(cm_paths STATIC src/Paths.cpp)
add_library(cm::paths ALIAS cm_paths)
target_include_directories(cm_paths PUBLIC include)
target_compile_features(cm_paths PUBLIC cxx_std_20)
target_link_libraries(cm_paths PRIVATE cm_warnings)

cm_add_test(cm_paths_tests SOURCES tests/PathsTests.cpp LIBS cm::paths)
