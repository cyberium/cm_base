// SPDX-License-Identifier: MIT
// Ports for the test servers, without races between the tests that run at once (ctest -j, several build directories).
//
// A port "bound, released, then given to the server" is a race: meanwhile anyone may take it, most often the kernel
// for an outgoing connection (an ephemeral port) or for a bind(0). So:
//   - a server that can listen on port 0 and say its port (its own "listening on <host>:<port>" line, its status)
//     does so, and the test waits for that line, not for a successful connection (which may reach another server);
//   - otherwise, pick_port(): a port outside the kernel's ephemeral range (never handed to a connection nor a bind(0)),
//     free now, and reserved for this test process until it ends (a lock file), so that no other test picks it, even
//     while its server stops and starts again on it;
//   - and the server is started again on another port when it reports its address in use anyway (a program outside
//     the tests took it): start_on_a_free_port().
//
// A test tool, never part of a program: the library cm::link_testing (lib/link/testing), next to the fault proxy.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace cm::link::test
{

struct PortRange
{
    std::uint16_t first = 0;
    std::uint16_t last = 0; // included
};

// The kernel's ephemeral range (/proc/sys/net/ipv4/ip_local_port_range); 32768-60999 when it cannot be read.
[[nodiscard]] PortRange ephemeral_ports();
// Where pick_port() draws: 20000-32000, or the widest gap outside the ephemeral range when that one overlaps it.
[[nodiscard]] PortRange test_ports();

// True when nothing is bound to `port` on any IPv4 address (bound without SO_REUSEADDR, then released).
[[nodiscard]] bool port_is_free(std::uint16_t port);

// A port for a test server: at random in test_ports(), free now, reserved for this process until it ends (other test
// processes calling pick_port() skip it; this one never gets it twice). Lock files: <tmp>/cm_test_ports/<port>.
[[nodiscard]] std::uint16_t pick_port();

// The text says the address was in use ("Address already in use", EADDRINUSE).
[[nodiscard]] bool address_in_use(std::string_view text);

// The port of the first "<marker><host>:<port>" in `text` (marker: "listening on " by default); nothing if absent.
[[nodiscard]] std::optional<std::uint16_t> listening_port(std::string_view text,
    std::string_view marker = "listening on ");

// `text` says "<marker><host>:<port>" for exactly that port (not a longer number that starts with it).
[[nodiscard]] bool says_listening(std::string_view text, std::uint16_t port, std::string_view marker = "listening on ");

// Waits until `read()` (a console, a log) holds what `found` looks for: its answer, or nothing once `alive()` is false
// (the server ended; read once more) or the time ran out.
[[nodiscard]] std::optional<std::uint16_t> wait_for_port(std::function<std::string()> const& read,
    std::function<std::optional<std::uint16_t>(std::string_view)> const& found, std::function<bool()> const& alive,
    std::chrono::milliseconds timeout);

// The text of a file (empty if missing): a console written by a child process.
[[nodiscard]] std::string read_text(std::filesystem::path const& file);

enum class StartOutcome
{
    started,        // listening on that port
    address_in_use, // the port was taken meanwhile: try another
    failed,         // anything else: give up
};

// Starts a server until a start is not refused for an address in use: on `first` (a port picked before, written in
// its settings; 0: none), then on pick_port() ports, `attempts` starts at most. `start(port)` starts it there and says
// how it went (a start refused must leave nothing running). The port it listens on, or nothing.
[[nodiscard]] std::optional<std::uint16_t> start_on_a_free_port(
    std::function<StartOutcome(std::uint16_t)> const& start, std::uint16_t first = 0, int attempts = 8);

} // namespace cm::link::test
