# SPDX-License-Identifier: MIT
# cm::zlib: that of the project that takes cm_base (CM_ZLIB_TARGET), else that of the system, else downloaded.
# CMAKE_DISABLE_FIND_PACKAGE_ZLIB=ON: always downloaded.
include_guard(GLOBAL)

add_library(cm_zlib INTERFACE)
add_library(cm::zlib ALIAS cm_zlib)

set(CM_ZLIB_TARGET "" CACHE STRING "The target of the zlib to use, instead of looking for one")
if(CM_ZLIB_TARGET)
    target_link_libraries(cm_zlib INTERFACE ${CM_ZLIB_TARGET})
    return()
endif()

find_package(ZLIB 1.2.11 QUIET GLOBAL)
if(ZLIB_FOUND)
    target_link_libraries(cm_zlib INTERFACE ZLIB::ZLIB)
    return()
endif()

message(STATUS "zlib: 1.2.11 or newer not found, 1.3.1 is downloaded, only once")
enable_language(C)
include(FetchContent)
# Its own CMake files change with each version: its sources are enough.
FetchContent_Declare(cm_zlib_files
    URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.xz
    URL_HASH SHA256=38ef96b8dfe510d42707d9c781877914792541133e1870841463bfa73f883e32
    DOWNLOAD_EXTRACT_TIMESTAMP OFF
    SOURCE_SUBDIR nothing-to-build)
FetchContent_MakeAvailable(cm_zlib_files)
set(CM_ZLIB_SOURCES adler32 compress crc32 deflate inffast inflate inftrees trees zutil)
list(TRANSFORM CM_ZLIB_SOURCES REPLACE "(.+)" "${cm_zlib_files_SOURCE_DIR}/\\1.c")
add_library(cm_zlib_code STATIC ${CM_ZLIB_SOURCES})
target_include_directories(cm_zlib_code SYSTEM PUBLIC "${cm_zlib_files_SOURCE_DIR}")
target_link_libraries(cm_zlib INTERFACE cm_zlib_code)
