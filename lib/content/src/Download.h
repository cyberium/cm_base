// SPDX-License-Identifier: MIT
// A file of the web, for a program that is starting: it waits.
#pragma once

#include <cm/bytes/Expected.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace cm::content
{

struct DownloadLimits
{
    std::uint64_t size = 0;                              // more is an error
    std::chrono::milliseconds silence{30000};            // nothing comes for this long
    std::optional<std::chrono::milliseconds> whole{};    // for everything
};

struct DownloadError
{
    std::string text;
    bool missing = false; // the server answered that it does not have it
};

// Gives the bytes to `take` as they come; it returns false to stop. http or https; the certificate of the server
// is not verified. `from`: what was already taken of this file, when the download goes on after a cut.
[[nodiscard]] cm::expected<void, DownloadError> download(std::string const& address, DownloadLimits const& limits, std::function<bool(std::string_view)> const& take,
    std::uint64_t from = 0);

} // namespace cm::content
