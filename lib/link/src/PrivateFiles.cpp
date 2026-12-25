// SPDX-License-Identifier: MIT
#include <cm/link/PrivateFiles.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <aclapi.h>
#include <sddl.h>
#else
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
    return std::format("{} {}: {}", what, path.string(), std::system_category().message(error));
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

namespace
{

std::string windows_error(std::string_view what, std::filesystem::path const& path)
{
    return system_error(what, path, static_cast<int>(::GetLastError()));
}

struct Freed
{
    void operator()(void* memory) const noexcept { ::LocalFree(memory); }
};
template <class T>
using Local = std::unique_ptr<T, Freed>;

// The user of this program, as text; empty when the system does not say.
std::wstring user_sid()
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    std::array<unsigned char, 256> buffer{};
    DWORD size = 0;
    wchar_t* text = nullptr;
    bool const known = ::GetTokenInformation(token, TokenUser, buffer.data(), static_cast<DWORD>(buffer.size()), &size) != 0 &&
                       ::ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER const*>(buffer.data())->User.Sid, &text) != 0;
    ::CloseHandle(token);
    Local<wchar_t> const owned{text};
    return known ? std::wstring{text} : std::wstring{};
}

// This user, the system and the administrators, nobody else; what is made in such a folder is the same.
Local<void> owner_only()
{
    auto const user = user_sid();
    PSECURITY_DESCRIPTOR out = nullptr;
    if (!user.empty())
        ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            (L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + user + L")").c_str(), SDDL_REVISION_1, &out, nullptr);
    return Local<void>{out};
}

} // namespace

cm::expected<void, std::string> write_private(std::filesystem::path const& path, std::string_view content)
{
    auto temporary = path;
    temporary += std::format(".tmp{}", ::GetCurrentProcessId());
    ::DeleteFileW(temporary.c_str()); // left by a crash
    auto const rights = owner_only();
    SECURITY_ATTRIBUTES attributes{sizeof attributes, rights.get(), FALSE};
    if (!rights)
        return cm::unexpected(windows_error("cannot protect", temporary));
    HANDLE const file = ::CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return cm::unexpected(windows_error("cannot create", temporary));
    DWORD written = 0;
    bool const whole = ::WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) != 0 &&
                       written == content.size() && ::FlushFileBuffers(file) != 0;
    auto const wrong = whole ? std::string{} : windows_error("cannot write", temporary);
    ::CloseHandle(file);
    if (!whole || !::MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        auto const why = whole ? windows_error("cannot rename to", path) : wrong;
        ::DeleteFileW(temporary.c_str());
        return cm::unexpected(why);
    }
    return {};
}

bool open_to_others(std::filesystem::path const& path)
{
    PACL list = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &list, nullptr, &descriptor) != ERROR_SUCCESS)
        return false; // it does not exist
    Local<void> const owned{descriptor};
    if (list == nullptr)
        return true; // everybody
    auto const user = user_sid();
    for (DWORD i = 0; i < list->AceCount; ++i)
    {
        void* entry = nullptr;
        if (!::GetAce(list, i, &entry) || static_cast<ACE_HEADER const*>(entry)->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        PSID const who = &static_cast<ACCESS_ALLOWED_ACE*>(entry)->SidStart;
        wchar_t* text = nullptr;
        ::ConvertSidToStringSidW(who, &text);
        Local<wchar_t> const owned_text{text};
        if (!::IsWellKnownSid(who, WinLocalSystemSid) && !::IsWellKnownSid(who, WinBuiltinAdministratorsSid) &&
            !::IsWellKnownSid(who, WinCreatorOwnerSid) && (text == nullptr || user != text))
            return true;
    }
    return false;
}

bool make_private(std::filesystem::path const& path)
{
    auto const rights = owner_only();
    BOOL present = FALSE;
    BOOL by_default = FALSE;
    PACL list = nullptr;
    return rights && ::GetSecurityDescriptorDacl(rights.get(), &present, &list, &by_default) != 0 &&
           ::SetNamedSecurityInfoW(const_cast<wchar_t*>(path.c_str()), SE_FILE_OBJECT,
               DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, list, nullptr) == ERROR_SUCCESS;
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
    auto const rights = owner_only();
    SECURITY_ATTRIBUTES attributes{sizeof attributes, rights.get(), FALSE};
    if (!rights || (!::CreateDirectoryW(dir.c_str(), &attributes) && ::GetLastError() != ERROR_ALREADY_EXISTS))
        return cm::unexpected(windows_error("cannot create", dir));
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
#ifdef _WIN32
    if (auto const* local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0')
        return std::filesystem::path{local} / "cmangos" / "game-server-invitation";
#endif
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, before any thread could change the environment
    if (auto const* state = std::getenv("XDG_STATE_HOME"); state != nullptr && *state == '/')
        return std::filesystem::path{state} / "cmangos" / "game-server-invitation";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): as above
    if (auto const* home = std::getenv("HOME"); home != nullptr && *home == '/')
        return std::filesystem::path{home} / ".local" / "state" / "cmangos" / "game-server-invitation";
    return {};
}

} // namespace cm::link::files
