// SPDX-License-Identifier: MIT
// Programs of different protocol versions on one link (Version.h). Until the protocol has a second version, these
// tests make one: `Growing` has a field that came with version 2, `Newer` is a message of version 2.
#include "Support.h"

#include <cm/link/Registry.h>
#include <cm/link/msg/Session.h>

#include <boost/pfr.hpp>

#include <fstream>
#include <map>
#include <string>
#include <type_traits>

using namespace cm::link;
using namespace cm::link::test;

namespace
{

struct Growing
{
    static constexpr Opcode opcode{0xF101};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = Growing;

    std::uint32_t old_field = 0;
    std::string new_field; // version 2

    static void fields(auto& self, auto& io)
    {
        io.u32(self.old_field);
        if (io.version() >= 2)
            io.string(self.new_field, 32);
    }
    bool operator==(const Growing&) const = default;
};

struct Newer
{
    static constexpr Opcode opcode{0xF102};
    static constexpr MessageClass message_class = MessageClass::action;
    static constexpr std::uint16_t since = 2;

    std::uint32_t value = 0;

    static void fields(auto& self, auto& io) { io.u32(self.value); }
};

struct Two
{
    std::uint16_t version = 0;
    std::string error; // no link
    Growing at_server;
    Growing at_client;
    bool newer_sent = false;
    bool newer_received = false;
};

// Links a client and a server that speak these versions, and exchanges the messages above.
Two talk(VersionRange server_versions, VersionRange client_versions)
{
    boost::asio::io_context io;
    Two two;
    TestServer server{io};
    server.options.versions = server_versions;
    server.on_accept = [&](std::shared_ptr<Connection> connection) {
        connection->on<Growing>([&](Growing message, Responder<Growing> reply) {
            two.at_server = message;
            (void)reply.reply(Growing{message.old_field + 1, "server"});
        });
        connection->on<Newer>([&](Newer) { two.newer_received = true; });
    };
    server.listen();
    auto const key = new_key();
    auto options = server.client_options(key);
    options.versions = client_versions;
    auto const client = connect_once(io, tls_for(key), options);
    if (!client)
    {
        BOOST_TEST((client.error().code == Errc::version_mismatch));
        two.error = client.error().message;
        return two;
    }
    two.version = (*client)->version();
    BOOST_TEST(server.accepted.front()->version() == two.version);
    auto const sent = (*client)->notify(Newer{1});
    two.newer_sent = sent.has_value();
    if (!sent)
        BOOST_TEST((sent.error().code == Errc::not_supported));
    bool answered = false;
    (*client)->request(Growing{41, "client"}, [&](cm::expected<Growing, Error> reply) {
        BOOST_REQUIRE(reply.has_value());
        two.at_client = *reply;
        answered = true;
    });
    BOOST_REQUIRE(run_until(io, [&] { return answered; }));
    (*client)->close();
    run_for(io, std::chrono::milliseconds{60});
    return two;
}

// Fills every member with a value that never changes from one build to the next.
template <class T>
void fill(T& value, unsigned& counter)
{
    if constexpr (std::is_same_v<T, std::string>)
        value = "s" + std::to_string(++counter);
    else if constexpr (std::is_same_v<T, bool>)
        value = true;
    else if constexpr (std::is_enum_v<T>)
        value = static_cast<T>(1);
    else if constexpr (std::is_arithmetic_v<T>)
        value = static_cast<T>(++counter % 3 + 1);
    else if constexpr (requires { value.resize(2); })
    {
        value.resize(2);
        for (auto& element : value)
            fill(element, counter);
    }
    else if constexpr (requires { value.begin(); })
        for (auto& element : value)
            fill(element, counter);
    else
        boost::pfr::for_each_field(value, [&](auto& field) { fill(field, counter); });
}

template <class... T>
std::map<std::string, std::string> wire_of(TypeList<T...>, std::uint16_t version)
{
    std::map<std::string, std::string> all;
    auto const add = [&]<class M>(std::type_identity<M>) {
        M value{};
        unsigned counter = 0;
        fill(value, counter);
        auto const bytes = encode(value, version);
        BOOST_REQUIRE(bytes.has_value());
        std::string hex;
        for (auto const byte : *bytes)
        {
            hex += "0123456789abcdef"[byte >> 4];
            hex += "0123456789abcdef"[byte & 15];
        }
        all.emplace(type_name<M>(), hex);
    };
    (add(std::type_identity<T>{}), ...);
    return all;
}

} // namespace

BOOST_AUTO_TEST_SUITE(versions)

BOOST_AUTO_TEST_CASE(the_same_version_uses_everything)
{
    auto const two = talk({1, 2}, {1, 2});
    BOOST_TEST(two.version == 2);
    BOOST_TEST((two.at_server == Growing{41, "client"}));
    BOOST_TEST((two.at_client == Growing{42, "server"}));
    BOOST_TEST(two.newer_sent);
    BOOST_TEST(two.newer_received);
}

// An updated cm_auth with an old game server, and the reverse: the link opens at the old version, the new field stays
// at its default, the new message is not sent.
BOOST_AUTO_TEST_CASE(either_side_may_be_updated_first)
{
    for (auto const& two : {talk({1, 2}, {1, 1}), talk({1, 1}, {1, 2})})
    {
        BOOST_TEST(two.version == 1);
        BOOST_TEST((two.at_server == Growing{41, ""}));
        BOOST_TEST((two.at_client == Growing{42, ""}));
        BOOST_TEST(!two.newer_sent);
        BOOST_TEST(!two.newer_received);
    }
}

BOOST_AUTO_TEST_CASE(without_a_common_version_both_programs_are_named)
{
    auto const old_client = talk({3, 4}, {1, 2});
    BOOST_TEST(old_client.error.find("link test server speaks protocol 3 to 4, link test client speaks 1 to 2: update "
                                     "link test client") != std::string::npos);
    auto const old_server = talk({1, 2}, {3, 3});
    BOOST_TEST(old_server.error.find("link test server speaks protocol 1 to 2, link test client speaks 3: update link "
                                     "test server") != std::string::npos);
}

// The bytes of every message, recorded once per version: an old program still reads them. A mismatch means the
// protocol changed under a version already in use: see Version.h, do not touch the file. While version 1 is not
// released, write the file again with CM_WRITE_GOLDEN=1.
BOOST_AUTO_TEST_CASE(the_bytes_of_each_version_never_change)
{
    for (std::uint16_t version = oldest_protocol_version; version <= protocol_version; ++version)
    {
        auto const file = std::string{CM_LINK_GOLDEN_DIR} + "/v" + std::to_string(version) + ".txt";
        auto const now = wire_of(AllPayloads{}, version);
        if (std::getenv("CM_WRITE_GOLDEN") != nullptr)
        {
            std::ofstream out{file};
            for (auto const& [name, hex] : now)
                out << name << ' ' << hex << '\n';
        }
        std::ifstream in{file};
        BOOST_REQUIRE_MESSAGE(in.good(), file);
        std::size_t count = 0;
        for (std::string name, hex; in >> name >> hex; ++count)
        {
            BOOST_TEST_INFO(name);
            BOOST_REQUIRE(now.contains(name));
            BOOST_TEST(now.at(name) == hex);
        }
        BOOST_TEST(count > 0u);
        if (version == protocol_version)
            BOOST_TEST(count == now.size());
    }
}

BOOST_AUTO_TEST_SUITE_END()
