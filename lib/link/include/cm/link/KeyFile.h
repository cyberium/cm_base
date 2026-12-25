// SPDX-License-Identifier: MIT
// A program's own key pair (Ed25519), kept in a file only its owner may read (PKCS#8 PEM): made at first start, then
// never replaced, since the other side pins it.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Keys.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace cm::link
{

struct KeyFile
{
    KeyPair key;
    bool created = false;              // made by this call
    std::vector<std::string> warnings; // e.g. the file was open to other users (made private again)
};

// Reads <file>, or makes a new key pair and writes it there when the file does not exist. A file that exists but
// cannot be read as an Ed25519 key is an error: it is never replaced.
[[nodiscard]] cm::expected<KeyFile, std::string> load_or_create_key(std::filesystem::path const& file);

} // namespace cm::link
