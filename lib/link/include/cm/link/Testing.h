// SPDX-License-Identifier: MIT
// Test hooks of a Connection: never used by a program, only by tests and benches (fault injection).
#pragma once

#include <cm/link/Connection.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace cm::link
{

struct ConnectionTesting
{
    static void set_send_filter(const std::shared_ptr<Connection>& connection,
                                std::function<bool(std::uint16_t opcode)> filter)
    {
        connection->post([connection, filter = std::move(filter)]() mutable {
            connection->m_send_filter = std::move(filter);
        });
    }

    static void set_duplicate_filter(const std::shared_ptr<Connection>& connection,
                                     std::function<bool(std::uint16_t opcode)> filter)
    {
        connection->post([connection, filter = std::move(filter)]() mutable {
            connection->m_duplicate_filter = std::move(filter);
        });
    }

    static void set_clock_skew(const std::shared_ptr<Connection>& connection, std::chrono::microseconds skew)
    {
        connection->post([connection, skew] { connection->m_clock_skew = skew; });
    }
};

namespace testing
{

// Drops whole messages before they are encrypted, as if the network lost them without cutting the link: the filter
// sees each message once, when its first frame is about to be written (in queue order), and true drops it. The
// library's own frames go through it too (the opcode tells them apart).
inline void set_send_filter(const std::shared_ptr<Connection>& connection,
                            std::function<bool(std::uint16_t opcode)> filter)
{
    ConnectionTesting::set_send_filter(connection, std::move(filter));
}

// Sends whole messages twice, as if the network replayed them: the filter sees each message once, when its first
// frame is about to be written, and true queues an identical copy right behind it (a request's copy carries the same
// request id: its second reply is ignored as late). Only for the application's messages.
inline void set_duplicate_filter(const std::shared_ptr<Connection>& connection,
                                 std::function<bool(std::uint16_t opcode)> filter)
{
    ConnectionTesting::set_duplicate_filter(connection, std::move(filter));
}

// Shifts the clock this side announces in its heartbeats (and compares with): the peer sees an offset of `skew`.
inline void set_clock_skew(const std::shared_ptr<Connection>& connection, std::chrono::microseconds skew)
{
    ConnectionTesting::set_clock_skew(connection, skew);
}

} // namespace testing

} // namespace cm::link
