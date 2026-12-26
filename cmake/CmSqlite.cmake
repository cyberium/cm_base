# SPDX-License-Identifier: MIT
# cm::sqlite: SQLite 3.37 or newer. That of the project that takes cm_base (CM_SQLITE_TARGET), else that of the system, else
# downloaded. CMAKE_DISABLE_FIND_PACKAGE_SQLite3=ON: always downloaded.
include_guard(GLOBAL)

add_library(cm_sqlite INTERFACE)
add_library(cm::sqlite ALIAS cm_sqlite)

# A program has only one SQLite: two would not see the locks of each other.
set(CM_SQLITE_TARGET "" CACHE STRING "The target of the SQLite to use, instead of looking for one")
if(CM_SQLITE_TARGET)
    target_link_libraries(cm_sqlite INTERFACE ${CM_SQLITE_TARGET})
    return()
endif()

find_package(SQLite3 3.37 QUIET GLOBAL)
if(SQLite3_FOUND)
    target_link_libraries(cm_sqlite INTERFACE SQLite::SQLite3)
    return()
endif()

message(STATUS "SQLite: 3.37 or newer not found, 3.55.0 is downloaded, only once")
enable_language(C)
find_package(Threads REQUIRED)
include(FetchContent)
FetchContent_Declare(cm_sqlite_files
    URL https://sqlite.org/2026/sqlite-amalgamation-3550000.zip
    URL_HASH SHA3_256=d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214
    DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_MakeAvailable(cm_sqlite_files)
add_library(cm_sqlite_code STATIC "${cm_sqlite_files_SOURCE_DIR}/sqlite3.c")
target_include_directories(cm_sqlite_code SYSTEM PUBLIC "${cm_sqlite_files_SOURCE_DIR}")
target_compile_definitions(cm_sqlite_code PRIVATE SQLITE_OMIT_LOAD_EXTENSION)
target_link_libraries(cm_sqlite_code PRIVATE Threads::Threads $<$<PLATFORM_ID:Linux,FreeBSD>:m>)
target_link_libraries(cm_sqlite INTERFACE cm_sqlite_code)
