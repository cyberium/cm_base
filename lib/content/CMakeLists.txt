# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmBoost.cmake") # Asio, Beast
include("${PROJECT_SOURCE_DIR}/cmake/CmSqlite.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/CmZlib.cmake")
find_package(OpenSSL 3 REQUIRED GLOBAL)
find_package(Threads REQUIRED)

add_library(cm_content STATIC src/Base.cpp src/Content.cpp src/Custom.cpp src/Download.cpp src/Zip.cpp)
add_library(cm::content ALIAS cm_content)
target_include_directories(cm_content PUBLIC include)
target_compile_features(cm_content PUBLIC cxx_std_20)
target_link_libraries(cm_content PUBLIC cm::bytes
    PRIVATE cm::boost cm::sqlite cm::zlib OpenSSL::SSL OpenSSL::Crypto Threads::Threads cm_warnings)
if(WIN32)
    target_link_libraries(cm_content PRIVATE crypt32 ws2_32) # for OpenSSL and Asio
endif()
if(MSVC)
    target_compile_options(cm_content PRIVATE /bigobj)
endif()

cm_add_test(cm_content_tests SOURCES tests/ContentTests.cpp LIBS cm::content cm::sqlite cm::zlib OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
