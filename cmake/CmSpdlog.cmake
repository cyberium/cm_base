# SPDX-License-Identifier: MIT
# spdlog::spdlog: downloaded, or that of the system with -DSYSTEM_SPDLOG=ON.
include_guard(GLOBAL)

option(SYSTEM_SPDLOG "Use the spdlog of the system instead of downloading it" OFF)
if(SYSTEM_SPDLOG)
    find_package(spdlog 1.12 REQUIRED CONFIG)
    return()
endif()

include(FetchContent)
set(SPDLOG_INSTALL OFF)
set(SPDLOG_SYSTEM_INCLUDES ON)
set(SPDLOG_PREVENT_CHILD_FD ON) # a program the server starts does not keep its files
set(SPDLOG_DISABLE_DEFAULT_LOGGER ON)
if(WIN32)
    set(SPDLOG_WCHAR_CONSOLE ON) # UTF-8 text is shown as it is
    set(SPDLOG_WCHAR_SUPPORT ON) # needed by the former
endif()
FetchContent_Declare(spdlog
    URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
    DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_MakeAvailable(spdlog)
