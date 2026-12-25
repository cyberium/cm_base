# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmBoost.cmake") # Asio, Boost.MySQL
include("${PROJECT_SOURCE_DIR}/cmake/CmSqlite.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/CmPostgresql.cmake")
find_package(OpenSSL 3 REQUIRED GLOBAL)
find_package(Threads REQUIRED)
cm_find_libpq(CM_LIBPQ) # empty: built without PostgreSQL

add_library(cm_store STATIC src/AsyncDatabase.cpp src/Database.cpp src/Migrations.cpp src/Mysql.cpp src/Operations.cpp
    src/Settings.cpp src/Structure.cpp src/Tables.cpp)
add_library(cm::store ALIAS cm_store)
target_include_directories(cm_store PUBLIC include)
target_compile_features(cm_store PUBLIC cxx_std_20)
target_link_libraries(cm_store PUBLIC cm::bytes cm::boost cm::sqlite Threads::Threads
    PRIVATE OpenSSL::SSL OpenSSL::Crypto cm_warnings)
if(CM_LIBPQ)
    target_sources(cm_store PRIVATE src/Postgres.cpp)
    target_link_libraries(cm_store PRIVATE ${CM_LIBPQ})
    target_compile_definitions(cm_store PRIVATE CM_STORE_HAS_POSTGRESQL)
    # For a program that ships libpq (Windows).
    set_target_properties(cm_store PROPERTIES CM_LIBPQ_LIBRARY_DIRS "${PostgreSQL_LIBRARY_DIRS}")
endif()

cm_add_test(cm_store_tests
    SOURCES tests/AsyncDatabaseTests.cpp tests/DatabaseTests.cpp tests/MigrationTests.cpp tests/ServerTests.cpp
            tests/SettingsTests.cpp tests/TablesTests.cpp
    LIBS cm::store)
