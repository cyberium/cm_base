// SPDX-License-Identifier: MIT
// A failure message read when it is printed, not when the assertion begins.
//
// Boost.Test builds a message as an argument of the call that also evaluates the condition, and GCC evaluates that
// message first: in BOOST_TEST_REQUIRE(eventually(...), process.log()), the log is read before the wait, and a failure
// shows it as it was when the wait began. Wrap it instead:
//   BOOST_TEST_REQUIRE(eventually(...), cm::test::lazy([&] { return process.log(); }));
// Boost.Test keeps the object until the assertion is reported, and streams it only then (only on failure, at the
// default log level).
#pragma once

#include <ostream>
#include <utility>

namespace cm::test
{

template <typename Function>
struct Lazy
{
    Function function;

    friend std::ostream& operator<<(std::ostream& out, Lazy const& lazy) { return out << lazy.function(); }
};

template <typename Function>
Lazy<Function> lazy(Function function)
{
    return Lazy<Function>{std::move(function)};
}

} // namespace cm::test
