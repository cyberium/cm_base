// SPDX-License-Identifier: MIT
// A test's own directory under the temporary directory (TMPDIR, else /tmp), removed with the object: when the test
// passes, fails, or throws (a failed BOOST_REQUIRE throws; the stack unwinds). Every test that needs a directory takes
// one of these, never a bare path it would remove at its end (skipped on a failure: the directories piled up in /tmp).
//
//   cm::test::TempDir dir{"cm_store_test"};       <temp>/cm_store_test_<pid>_<n>_<random>, created empty, owner only
//   cm::test::TempDir disk{CM_X_TEST_DIR, "j2"};  the same under a directory of the build tree (a real disk)
//   Database::open(dir / "w.db");                 a path inside it
//   start_server(dir);                            converts to std::filesystem::path const& (the directory)
//
// The conversions are refused on a temporary (`path p = TempDir{"x"};` would remove the directory at once): keep the
// object for as long as the directory is used, and declare it before the processes and objects that write in it, so
// that they stop first. A killed test process (a CTest timeout, a crash) still leaves its directory behind.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <cm/test/Process.h>

namespace cm::test
{

class TempDir
{
public:
    explicit TempDir(std::string_view prefix = "cm_test") : TempDir{std::filesystem::temp_directory_path(), prefix} {}

    // Under `parent` (created if missing): a directory of the build tree, for a test that writes for real (an fsync in
    // /tmp, a tmpfs, costs nothing).
    TempDir(std::filesystem::path const& parent, std::string_view prefix)
    {
        static std::atomic<std::uint32_t> counter{0};
        std::random_device random;
        std::filesystem::create_directories(parent);
        // A name nobody has: the process id and a counter, and a random part against a left-over directory of an
        // earlier process that had the same id. create_directory reports an existing one: take another name.
        for (;;)
        {
            m_path = parent / std::format("{}_{}_{}_{:08x}", prefix, process_id(), counter.fetch_add(1), random());
            if (std::filesystem::create_directory(m_path))
                break;
        }
        std::filesystem::permissions(m_path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    }
    TempDir(TempDir&& other) noexcept : m_path{std::exchange(other.m_path, {})} {}
    TempDir& operator=(TempDir&& other) noexcept
    {
        if (this != &other)
        {
            remove();
            m_path = std::exchange(other.m_path, {});
        }
        return *this;
    }
    TempDir(TempDir const&) = delete;
    TempDir& operator=(TempDir const&) = delete;
    ~TempDir() { remove(); }

    [[nodiscard]] std::filesystem::path const& path() const& noexcept { return m_path; }
    std::filesystem::path const& path() const&& = delete;
    operator std::filesystem::path const&() const& noexcept { return m_path; } // NOLINT(google-explicit-constructor)
    operator std::filesystem::path const&() const&& = delete;

    // A path inside the directory.
    template <typename Name>
    [[nodiscard]] std::filesystem::path operator/(Name const& name) const&
    {
        return m_path / name;
    }
    template <typename Name>
    std::filesystem::path operator/(Name const& name) const&& = delete;

    [[nodiscard]] std::string string() const& { return m_path.string(); }

private:
    void remove() noexcept
    {
        if (m_path.empty())
            return;
        std::error_code ignored;
        std::filesystem::remove_all(m_path, ignored);
    }

    std::filesystem::path m_path;
};

} // namespace cm::test
