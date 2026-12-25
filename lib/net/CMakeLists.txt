# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmBoost.cmake") # Asio
find_package(Threads REQUIRED)

add_library(cm_net STATIC src/Connection.cpp src/LocalUser.cpp src/Server.cpp)
add_library(cm::net ALIAS cm_net)
target_include_directories(cm_net PUBLIC include)
target_compile_features(cm_net PUBLIC cxx_std_20)
target_link_libraries(cm_net PUBLIC cm::bytes cm::boost Threads::Threads PRIVATE cm_warnings)

cm_add_test(cm_net_tests SOURCES tests/NetTests.cpp LIBS cm::net)
