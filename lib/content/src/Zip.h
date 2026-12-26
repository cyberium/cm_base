// SPDX-License-Identifier: MIT
// The one database of a zip.
#pragma once

#include <cm/bytes/Expected.h>

#include <filesystem>
#include <string>

namespace cm::content
{

// Writes in `target` the only .sqlite or .db file of the zip, wherever it is inside. Its size and its checksum are verified.
[[nodiscard]] cm::expected<void, std::string> unzip_database(std::filesystem::path const& zip, std::filesystem::path const& target);

} // namespace cm::content
