// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace cm::test
{

[[nodiscard]] inline long process_id()
{
#ifdef _WIN32
    return ::_getpid();
#else
    return ::getpid();
#endif
}

} // namespace cm::test
