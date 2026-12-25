// SPDX-License-Identifier: MIT
// The ports of the test servers (lib/link/testing): drawn outside the ephemeral range, free, reserved per process; the
// "listening on" lines; a start tried again on another port when its address is in use.
#include <cm/link/test/Ports.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/test/unit_test.hpp>

#include <set>
#include <vector>

using namespace cm::link::test;

BOOST_AUTO_TEST_SUITE(ports)

BOOST_AUTO_TEST_CASE(picked_ports_are_outside_the_ephemeral_range_free_and_never_twice)
{
    auto const ephemeral = ephemeral_ports();
    auto const range = test_ports();
    BOOST_TEST(ephemeral.first <= ephemeral.last);
    BOOST_TEST((range.last < ephemeral.first || range.first > ephemeral.last));
    std::set<std::uint16_t> seen;
    for (int i = 0; i < 20; ++i)
    {
        auto const port = pick_port();
        BOOST_REQUIRE(port != 0);
        BOOST_TEST(port >= range.first);
        BOOST_TEST(port <= range.last);
        BOOST_TEST(seen.insert(port).second); // reserved for this process: never handed out again
        // Free: a server can listen on it.
        boost::asio::io_context io;
        boost::asio::ip::tcp::acceptor acceptor{io, {boost::asio::ip::make_address("127.0.0.1"), port}};
        BOOST_TEST(!port_is_free(port)); // and a listener makes it taken
    }
}

BOOST_AUTO_TEST_CASE(listening_lines_are_read)
{
    BOOST_TEST(listening_port("x cm_login 0.1.0 listening on 127.0.0.1:23456 (data: /d)").value_or(0) == 23456U);
    BOOST_TEST(listening_port("link listening on 0.0.0.0:3726, the centre's key k", "link listening on ").value_or(0) ==
               3726U);
    BOOST_TEST(listening_port("listening on :::4000\n").value_or(0) == 4000U);
    BOOST_TEST(!listening_port("listening on 127.0.0.1:0 failed").has_value());
    BOOST_TEST(!listening_port("listening on 127.0.0.1:99999").has_value());
    BOOST_TEST(!listening_port("nothing here").has_value());
    auto const text = "link server listening on 127.0.0.1:20001, key k\ncm_login listening on 127.0.0.1:2000 (data)";
    BOOST_TEST(says_listening(text, 20001));
    BOOST_TEST(says_listening(text, 2000));
    BOOST_TEST(!says_listening(text, 200));
    BOOST_TEST(!says_listening(text, 2000, "link server listening on "));
    BOOST_TEST(address_in_use("login server: cannot bind 127.0.0.1:1: Address already in use"));
    BOOST_TEST(!address_in_use("login server: cannot bind 127.0.0.1:1: Permission denied"));
}

BOOST_AUTO_TEST_CASE(a_start_refused_for_its_address_is_tried_again_elsewhere)
{
    std::vector<std::uint16_t> tried;
    auto const port = start_on_a_free_port(
        [&](std::uint16_t candidate) {
            tried.push_back(candidate);
            return tried.size() < 3 ? StartOutcome::address_in_use : StartOutcome::started;
        },
        7);
    BOOST_REQUIRE(tried.size() == 3U);
    BOOST_TEST(tried[0] == 7U); // the port prepared first
    BOOST_TEST(port.value_or(0) == tried[2]);
    BOOST_TEST(!start_on_a_free_port([](std::uint16_t) { return StartOutcome::failed; }).has_value());
    int starts = 0;
    BOOST_TEST(!start_on_a_free_port(
        [&](std::uint16_t) {
            ++starts;
            return StartOutcome::address_in_use;
        },
        0, 4)
            .has_value());
    BOOST_TEST(starts == 4);
}

BOOST_AUTO_TEST_SUITE_END()
