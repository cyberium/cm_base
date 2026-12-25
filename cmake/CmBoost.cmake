# SPDX-License-Identifier: MIT
# cm::boost: the headers of Boost, 1.83 or newer. That of the project that takes cm_base (CM_BOOST_TARGET), else that of the
# system (or of Boost_ROOT), else downloaded. CMAKE_DISABLE_FIND_PACKAGE_Boost=ON: always downloaded.
include_guard(GLOBAL)

add_library(cm_boost INTERFACE)
add_library(cm::boost ALIAS cm_boost)
target_compile_definitions(cm_boost INTERFACE BOOST_ALL_NO_LIB) # Visual Studio: nothing linked by itself
if(WIN32)
    # Asio and Boost.Test include windows.h: Windows 10, without the macros min and max nor the old winsock.h
    target_compile_definitions(cm_boost INTERFACE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# A target of the project that takes cm_base, which has the headers and what they need: the same Boost for all.
set(CM_BOOST_TARGET "" CACHE STRING "The target of the Boost to use, instead of looking for one")
if(CM_BOOST_TARGET)
    target_link_libraries(cm_boost INTERFACE ${CM_BOOST_TARGET})
    return()
endif()

if(NOT TARGET Boost::headers)
    find_package(Boost 1.83 CONFIG QUIET GLOBAL)
    # Boost.MySQL needs a library from 1.85 on.
    if(Boost_FOUND AND Boost_VERSION VERSION_GREATER_EQUAL 1.85)
        find_package(Boost 1.85 CONFIG QUIET GLOBAL OPTIONAL_COMPONENTS charconv)
    endif()
endif()
if(TARGET Boost::headers)
    target_link_libraries(cm_boost INTERFACE Boost::headers)
    if(TARGET Boost::charconv)
        target_link_libraries(cm_boost INTERFACE Boost::charconv)
    endif()
    return()
endif()

message(STATUS "Boost: 1.83 or newer not found, 1.93.0 is downloaded, only once")
include(FetchContent)
# Its headers are in one folder; it has CMake files, but we want the headers and one library.
FetchContent_Declare(cm_boost_files
    URL https://github.com/boostorg/boost/releases/download/boost-1.93.0/boost-1.93.0-b2-nodocs.tar.xz
    URL_HASH SHA256=1baff5ff15cf3a36b09711761b2487bab4ad8a32b752419e60ea0c99ee04320f
    DOWNLOAD_EXTRACT_TIMESTAMP OFF
    SOURCE_SUBDIR nothing-to-build)
FetchContent_MakeAvailable(cm_boost_files)
target_include_directories(cm_boost SYSTEM INTERFACE "${cm_boost_files_SOURCE_DIR}")

file(GLOB CM_CHARCONV_SOURCES "${cm_boost_files_SOURCE_DIR}/libs/charconv/src/*.cpp")
add_library(cm_boost_charconv STATIC EXCLUDE_FROM_ALL ${CM_CHARCONV_SOURCES})
target_include_directories(cm_boost_charconv SYSTEM PUBLIC "${cm_boost_files_SOURCE_DIR}")
target_compile_definitions(cm_boost_charconv PUBLIC BOOST_ALL_NO_LIB BOOST_CHARCONV_STATIC_LINK PRIVATE BOOST_CHARCONV_SOURCE)
target_compile_features(cm_boost_charconv PUBLIC cxx_std_20)
target_link_libraries(cm_boost INTERFACE cm_boost_charconv)
