// SPDX-License-Identifier: MIT
#include <cm/link/test/Ports.h>

#include <cm/net/ServerPort.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

#if defined(__unix__)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace cm::link::test
{

namespace
{

constexpr PortRange default_ephemeral{32768, 60999};
constexpr PortRange default_test{20000, 32000};

std::mutex& picking()
{
    static std::mutex mutex;
    return mutex;
}

std::mt19937& generator()
{
    static std::mt19937 random{[] {
        std::random_device device;
        auto const now = static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#if defined(__unix__)
        return device() ^ now ^ (static_cast<std::uint32_t>(::getpid()) << 16U);
#else
        return device() ^ now;
#endif
    }()};
    return random;
}

#if defined(__unix__)
// The lock files of this process's ports: open until it ends (the kernel drops the locks then, even after a crash).
std::vector<int>& held_locks()
{
    static std::vector<int> fds;
    return fds;
}

enum class Lock
{
    taken,      // ours now
    elsewhere,  // another test process holds it (or this one did already)
    unavailable // no lock directory: go on without
};

Lock lock_port(std::uint16_t port)
{
    std::error_code ec;
    auto const dir = std::filesystem::temp_directory_path(ec) / "cm_test_ports";
    if (ec)
        return Lock::unavailable;
    std::filesystem::create_directories(dir, ec);
    auto const file = (dir / std::to_string(port)).string();
    int const fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0)
        return Lock::unavailable;
    // flock() belongs to the open file description: a second open of the same file, even in this process, is refused.
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
    {
        ::close(fd);
        return Lock::elsewhere;
    }
    held_locks().push_back(fd);
    return Lock::taken;
}

void unlock_last()
{
    ::close(held_locks().back()); // closing the descriptor releases the lock
    held_locks().pop_back();
}
#endif

} // namespace

PortRange ephemeral_ports()
{
    std::ifstream in{"/proc/sys/net/ipv4/ip_local_port_range"};
    unsigned first = 0;
    unsigned last = 0;
    if (!(in >> first >> last) || first == 0 || first > last || last > 65535)
        return default_ephemeral;
    return {static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(last)};
}

PortRange test_ports()
{
    auto const ephemeral = ephemeral_ports();
    if (default_test.last < ephemeral.first || default_test.first > ephemeral.last)
        return default_test;
    // The default overlaps the ephemeral range (an unusual set-up): the widest gap outside it, above the system ports.
    PortRange const below{1024, static_cast<std::uint16_t>(std::max<int>(1024, ephemeral.first - 1))};
    PortRange const above{static_cast<std::uint16_t>(std::min<int>(65535, ephemeral.last + 1)), 65535};
    auto const width = [](PortRange r) { return r.last > r.first ? r.last - r.first : 0; };
    auto const best = width(below) >= width(above) ? below : above;
    return width(best) >= 100 ? best : default_test;
}

bool port_is_free(std::uint16_t port)
{
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor{io};
    boost::system::error_code error;
    acceptor.open(boost::asio::ip::tcp::v4(), error);
    if (error)
        return false;
    // No SO_REUSEADDR: a port with a listener, or connections still in TIME_WAIT, counts as taken.
#ifdef _WIN32
    acceptor.set_option(net::ServerPort{true}, error); // else, a listener on one address does not count
#endif
    acceptor.bind({boost::asio::ip::address_v4::any(), port}, error);
    return !error;
}

std::uint16_t pick_port()
{
    std::lock_guard const guard{picking()};
    auto const range = test_ports();
    std::uniform_int_distribution<unsigned> draw{range.first, range.last};
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        auto const port = static_cast<std::uint16_t>(draw(generator()));
#if defined(__unix__)
        auto const lock = lock_port(port);
        if (lock == Lock::elsewhere)
            continue;
        if (port_is_free(port))
            return port;
        if (lock == Lock::taken)
            unlock_last();
#else
        if (port_is_free(port))
            return port;
#endif
    }
    return 0; // nothing free in 1000 draws: the caller's start fails and says so
}

bool address_in_use(std::string_view text)
{
    return text.find("ddress already in use") != std::string_view::npos ||
           text.find("EADDRINUSE") != std::string_view::npos;
}

std::optional<std::uint16_t> listening_port(std::string_view text, std::string_view marker)
{
    auto const at = text.find(marker);
    if (at == std::string_view::npos)
        return std::nullopt;
    auto rest = text.substr(at + marker.size());
    auto const end = rest.find_first_of(" ,;)\t\r\n");
    auto const address = rest.substr(0, end);
    auto const colon = address.rfind(':');
    if (colon == std::string_view::npos)
        return std::nullopt;
    auto const digits = address.substr(colon + 1);
    unsigned value = 0;
    auto const [ptr, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (error != std::errc{} || ptr != digits.data() + digits.size() || value == 0 || value > 65535)
        return std::nullopt;
    return static_cast<std::uint16_t>(value);
}

bool says_listening(std::string_view text, std::uint16_t port, std::string_view marker)
{
    for (auto at = text.find(marker); at != std::string_view::npos; at = text.find(marker, at + 1))
    {
        if (listening_port(text.substr(at), marker) == port)
            return true;
    }
    return false;
}

std::optional<std::uint16_t> wait_for_port(std::function<std::string()> const& read,
    std::function<std::optional<std::uint16_t>(std::string_view)> const& found, std::function<bool()> const& alive,
    std::chrono::milliseconds timeout)
{
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (true)
    {
        bool const running = alive();
        if (auto const port = found(read()))
            return port;
        if (!running || std::chrono::steady_clock::now() >= deadline)
            return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
}

std::string read_text(std::filesystem::path const& file)
{
    std::ifstream in{file, std::ios::binary};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::optional<std::uint16_t> start_on_a_free_port(
    std::function<StartOutcome(std::uint16_t)> const& start, std::uint16_t first, int attempts)
{
    for (int attempt = 0; attempt < attempts; ++attempt)
    {
        auto const port = attempt == 0 && first != 0 ? first : pick_port();
        if (port == 0)
            return std::nullopt;
        switch (start(port))
        {
        case StartOutcome::started:
            return port;
        case StartOutcome::address_in_use:
            continue;
        case StartOutcome::failed:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace cm::link::test
