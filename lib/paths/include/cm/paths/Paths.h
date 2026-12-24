// SPDX-License-Identifier: MIT
// Where the files of a program are, whatever folder it is started from.
#pragma once

#include <filesystem>

namespace cm::paths
{

// The program that runs, symbolic links resolved (Linux, Windows, macOS). Empty when the system does not say.
[[nodiscard]] std::filesystem::path executable();
// Its folder.
[[nodiscard]] std::filesystem::path executable_dir();

// Looks for a file, or a folder, that comes with the program. The first of these that exists:
//   `name` as it is given (relative: from the current folder);
//   the file of that name in the folder `beside`, when one is given: next to the main configuration, for example;
//   `name` from the folder of the program.
// `name` as it is given when there is none, and always when it is absolute.
[[nodiscard]] std::filesystem::path find(std::filesystem::path const& name, std::filesystem::path const& beside = {});

} // namespace cm::paths
