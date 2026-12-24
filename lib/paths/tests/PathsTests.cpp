// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_paths
#include <boost/test/included/unit_test.hpp>

#include <cm/paths/Paths.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace
{

// Folders of its own, and another current folder.
struct Places
{
    Places()
        : before(fs::current_path()),
          root(fs::canonical(fs::temp_directory_path()) / ("cm_paths_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        fs::create_directories(root / "here");
        fs::create_directories(root / "conf");
        fs::current_path(root / "here");
    }
    ~Places()
    {
        std::error_code ec;
        fs::current_path(before, ec);
        fs::remove_all(root, ec);
    }
    static void make(fs::path const& file) { std::ofstream{file} << "x"; }
    fs::path before;
    fs::path root;
};

} // namespace

BOOST_AUTO_TEST_CASE(the_program_that_runs)
{
    Places const places;
    BOOST_TEST(cm::paths::executable().is_absolute());
    BOOST_TEST(cm::paths::executable().stem() == "cm_paths_tests");
    BOOST_TEST(fs::exists(cm::paths::executable()));
    BOOST_TEST(cm::paths::executable_dir() == cm::paths::executable().parent_path());
}

BOOST_AUTO_TEST_CASE(the_first_that_exists)
{
    Places const places;
    auto const conf = places.root / "conf";
    std::string const name = places.root.filename().string() + ".conf"; // nobody else's
    auto const mine = cm::paths::executable_dir() / name;

    BOOST_TEST(cm::paths::find(name, conf) == name); // nowhere: as given
    Places::make(mine);
    BOOST_TEST(cm::paths::find(name, conf) == mine);
    BOOST_TEST(cm::paths::find(fs::path{"no such folder"} / name, conf) == fs::path{"no such folder"} / name);
    BOOST_TEST(cm::paths::find(fs::path{".."} / cm::paths::executable_dir().filename() / name) == mine);
    Places::make(conf / name);
    BOOST_TEST(cm::paths::find(name, conf) == conf / name);
    BOOST_TEST(cm::paths::find(fs::path{"../etc"} / name, conf) == conf / name);
    BOOST_TEST(cm::paths::find(name) == mine);
    Places::make(name);
    BOOST_TEST(cm::paths::find(name, conf) == name);
    fs::remove(mine);

    auto const missing = places.root / "missing" / name;
    BOOST_TEST(cm::paths::find(missing, conf) == missing); // absolute: that one or none
    BOOST_TEST(cm::paths::find({}, conf).empty());
    fs::create_directories(conf / "modules");
    BOOST_TEST(cm::paths::find("modules", conf) == conf / "modules"); // a folder too
}
