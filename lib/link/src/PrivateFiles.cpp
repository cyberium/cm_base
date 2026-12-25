// SPDX-License-Identifier: MIT
#include <cm/link/PrivateFiles.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace cm::link::files
{

namespace
{

std::string system_error(std::string_view what, std::filesystem::path const& path, int error)
{
    return std::format("{} {}: {}", what, path.string(), std::generic_category().message(error));
}

} // namespace

#ifndef _WIN32

cm::expected<void, std::string> write_private(std::filesystem::path const& path, std::string_view content)
{
    auto temporary = path;
    temporary += std::format(".tmp{}", ::getpid());
    ::unlink(temporary.c_str()); // left by a crash of this pid's predecessor
    int const fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return cm::unexpected(system_error("cannot create", temporary, errno));
    auto const fail = [&](std::string_view what) {
        auto const error = errno;
        ::close(fd);
        ::unlink(temporary.c_str());
        return cm::unexpected(system_error(what, temporary, error));
    };
    std::size_t written = 0;
    while (written < content.size())
    {
        auto const n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return fail("cannot write");
        written += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0)
        return fail("cannot sync");
    if (::close(fd) != 0)
    {
        auto const error = errno;
        ::unlink(temporary.c_str());
        return cm::unexpected(system_error("cannot write", temporary, error));
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0)
    {
        auto const error = errno;
        ::unlink(temporary.c_str());
        return cm::unexpected(system_error("cannot rename to", path, error));
    }
    return {};
}

bool open_to_others(std::filesystem::path const& path)
{
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 && (info.st_mode & 077) != 0;
}

bool make_private(std::filesystem::path const& path)
{
    return ::chmod(path.c_str(), 0600) == 0;
}

cm::expected<void, std::string> make_private_dir(std::filesystem::path const& dir)
{
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec))
        return {};
    if (dir.has_parent_path() && dir.parent_path() != dir)
    {
        if (auto const parent = make_private_dir(dir.parent_path()); !parent)
            return parent;
    }
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
        return cm::unexpected(system_error("cannot create", dir, errno));
    return {};
}

#else

cm::expected<void, std::string> write_private(std::filesystem::path const& path, std::string_view content)
{
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out)
            return cm::unexpected(std::format("cannot write {}", temporary.string()));
    }
    std::error_code ec;
    std::filesystem::rename(temporary, path, ec);
    if (ec)
        return cm::unexpected(std::format("cannot rename to {}: {}", path.string(), ec.message()));
    return {};
}

bool open_to_others(std::filesystem::path const&)
{
    return false;
}

bool make_private(std::filesystem::path const&)
{
    return true;
}

cm::expected<void, std::string> make_private_dir(std::filesystem::path const& dir)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return cm::unexpected(std::format("cannot create {}: {}", dir.string(), ec.message()));
    return {};
}

#endif

cm::expected<std::string, std::string> read(std::filesystem::path const& path, std::size_t max_size)
{
    std::ifstream in{path, std::ios::binary};
    if (!in)
        return cm::unexpected(std::format("cannot open {}", path.string()));
    std::string content(max_size + 1, '\0');
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    auto const size = static_cast<std::size_t>(in.gcount());
    if (in.bad())
        return cm::unexpected(std::format("cannot read {}", path.string()));
    if (size > max_size)
        return cm::unexpected(std::format("{} is too large", path.string()));
    content.resize(size);
    return content;
}

std::filesystem::path local_invitation_path()
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, before any thread could change the environment
    if (auto const* state = std::getenv("XDG_STATE_HOME"); state != nullptr && *state == '/')
        return std::filesystem::path{state} / "cmangos" / "game-server-invitation";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): as above
    if (auto const* home = std::getenv("HOME"); home != nullptr && *home == '/')
        return std::filesystem::path{home} / ".local" / "state" / "cmangos" / "game-server-invitation";
    return {};
}

} // namespace cm::link::files
