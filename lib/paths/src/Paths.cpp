// SPDX-License-Identifier: MIT
#include <cm/paths/Paths.h>

#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#elif defined(__APPLE__)
#include <cstdint>
#include <mach-o/dyld.h>
#include <string>
#endif

namespace cm::paths
{

namespace fs = std::filesystem;

fs::path executable()
{
    std::error_code error;
#if defined(_WIN32)
    std::wstring buffer(MAX_PATH, L'\0');
    while (true)
    {
        auto const size = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (size == 0 || buffer.size() > 32768) // the longest path Windows has
            return {};
        if (size < buffer.size())
        {
            buffer.resize(size);
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    fs::path const given{buffer};
    auto const real = fs::canonical(given, error);
    return error ? given : real;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size); // the size it needs
    std::string buffer(size, '\0');
    if (::_NSGetExecutablePath(buffer.data(), &size) != 0)
        return {};
    auto const real = fs::canonical(buffer.c_str(), error);
    return error ? fs::path{} : real;
#else
    auto const real = fs::read_symlink("/proc/self/exe", error);
    return error ? fs::path{} : real;
#endif
}

fs::path executable_dir()
{
    return executable().parent_path();
}

fs::path find(fs::path const& name, fs::path const& beside)
{
    std::error_code error;
    if (name.empty() || name.is_absolute() || fs::exists(name, error))
        return name;
    if (!beside.empty())
        if (auto const file = beside / name.filename(); fs::exists(file, error))
            return file;
    if (auto const dir = executable_dir(); !dir.empty())
        if (auto const file = (dir / name).lexically_normal(); fs::exists(file, error))
            return file;
    return name;
}

} // namespace cm::paths
