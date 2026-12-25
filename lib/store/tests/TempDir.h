// SPDX-License-Identifier: MIT
// A fresh directory for one test, removed with it (cm/test/TempDir.h); and explain(), the message of a failed result.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Error.h>
#include <cm/test/TempDir.h>

#include <string>

namespace cm::store::test
{

struct TempDir : cm::test::TempDir
{
    TempDir() : cm::test::TempDir{"cm_store_test"} {}
};

// The error of a result, for a test message; empty on success. BOOST_REQUIRE_MESSAGE evaluates its message even when
// the check passes, and error() on a value is undefined.
template <class T>
std::string explain(cm::expected<T, Error> const& result)
{
    return result ? std::string{} : describe(result.error());
}

} // namespace cm::store::test
