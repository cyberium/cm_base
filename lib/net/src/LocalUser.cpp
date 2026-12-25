// SPDX-License-Identifier: MIT
#include <cm/net/LocalUser.h>

#include <array>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
#else
#include <pwd.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace cm::net
{

#ifdef _WIN32

namespace
{

struct Handle
{
    HANDLE value = nullptr;
    Handle() = default;
    Handle(Handle const&) = delete;
    Handle& operator=(Handle const&) = delete;
    ~Handle()
    {
        if (value != nullptr)
            ::CloseHandle(value);
    }
};

// TOKEN_USER of a process; empty when it is out of reach, which is so for another user's.
std::vector<unsigned char> user_of(HANDLE process)
{
    Handle token;
    DWORD size = 0;
    if (!::OpenProcessToken(process, TOKEN_QUERY, &token.value))
        return {};
    ::GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> out(size);
    if (size == 0 || !::GetTokenInformation(token.value, TokenUser, out.data(), size, &size))
        return {};
    return out;
}

} // namespace

bool is_same_user(Connection& connection) noexcept
{
    try
    {
        ULONG id = 0;
        DWORD size = 0;
        if (::WSAIoctl(connection.socket().native_handle(), SIO_AF_UNIX_GETPEERPID, nullptr, 0, &id, sizeof id, &size, nullptr, nullptr) != 0)
            return false;
        Handle process;
        process.value = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (process.value == nullptr)
            return false;
        auto const theirs = user_of(process.value);
        auto const ours = user_of(::GetCurrentProcess());
        return !theirs.empty() && !ours.empty() &&
               ::EqualSid(reinterpret_cast<TOKEN_USER const*>(theirs.data())->User.Sid, reinterpret_cast<TOKEN_USER const*>(ours.data())->User.Sid) != 0;
    }
    catch (...)
    {
        return false;
    }
}

std::string user_name()
{
    std::array<wchar_t, 257> name{};
    auto size = static_cast<DWORD>(name.size());
    std::array<char, 1024> out{};
    if (!::GetUserNameW(name.data(), &size) ||
        ::WideCharToMultiByte(CP_UTF8, 0, name.data(), -1, out.data(), static_cast<int>(out.size()), nullptr, nullptr) <= 1)
        return "an unknown user";
    return out.data();
}

#else

bool is_same_user(Connection& connection) noexcept
{
    int const fd = connection.socket().native_handle();
#ifdef __linux__
    ucred who{};
    socklen_t size = sizeof who;
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &size) == 0 && who.uid == ::geteuid();
#else
    uid_t user = 0;
    gid_t group = 0;
    return ::getpeereid(fd, &user, &group) == 0 && user == ::geteuid();
#endif
}

std::string user_name()
{
    std::array<char, 1024> buffer{};
    passwd entry{};
    passwd* found = nullptr;
    if (::getpwuid_r(::geteuid(), &entry, buffer.data(), buffer.size(), &found) == 0 && found != nullptr && found->pw_name != nullptr &&
        *found->pw_name != '\0')
        return found->pw_name;
    return "uid " + std::to_string(::geteuid());
}

#endif

} // namespace cm::net
