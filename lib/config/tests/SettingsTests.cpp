// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_config
#include <boost/test/included/unit_test.hpp>

#include <cm/config/Settings.h>
#include <cm/paths/Paths.h>
#include <cm/test/TempDir.h>

#include "../src/Database.h"
#include "../src/Text.h"

#include <sqlite3.h>

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <unistd.h>
#endif

extern std::string_view const test_documentation;

using namespace cm::config;
namespace fs = std::filesystem;

namespace
{

void put(fs::path const& file, std::string_view text)
{
    std::ofstream{file, std::ios::binary} << text;
}

Options options_of(fs::path const& file)
{
    return {.file = file, .asked = true, .environment = "CmConfigTest_", .documentation = test_documentation, .version_name = "ConfVersion"};
}

std::string error_of(cm::expected<void, std::string> const& result)
{
    return result ? std::string{} : result.error();
}

bool has(std::string const& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

std::string value_in(fs::path const& database, std::string_view name)
{
    auto const entries = database::read(database);
    BOOST_REQUIRE(entries.has_value());
    auto const* const entry = find_entry(*entries, name);
    return entry != nullptr ? entry->value : "(none)";
}

void set_variable(char const* name, char const* value)
{
#ifdef _WIN32
    _putenv_s(name, value != nullptr ? value : "");
#else
    value != nullptr ? setenv(name, value, 1) : unsetenv(name);
#endif
}

void sql(fs::path const& file, char const* text)
{
    sqlite3* base = nullptr;
    BOOST_REQUIRE(sqlite3_open(file.string().c_str(), &base) == SQLITE_OK);
    BOOST_REQUIRE(sqlite3_exec(base, text, nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(base);
}

std::optional<std::size_t> nobody(std::string const&, std::vector<std::string> const&, std::size_t)
{
    return std::nullopt;
}

// Answers with the choice that has this text, and remembers what it was asked.
struct Person
{
    std::string wanted;
    std::vector<std::string> asked{};
    std::optional<std::size_t> operator()(std::string const& question, std::vector<std::string> const& choices, std::size_t otherwise)
    {
        asked.push_back(question);
        BOOST_TEST(otherwise < choices.size());
        for (std::size_t i = 0; i < choices.size(); ++i)
            if (choices[i].find(wanted) != std::string::npos)
                return i;
        BOOST_ERROR("no choice has " + wanted);
        return std::nullopt;
    }
};

struct Place
{
    cm::test::TempDir dir{"cm_config"};
    fs::path conf = dir / "server.conf";
    fs::path db = dir / "server.db";
};

} // namespace

BOOST_AUTO_TEST_CASE(a_text)
{
    auto const parsed = parse("\xEF\xBB\xBF# comment = no\r\n[Title]\r\n\r\n  A = 1 \r\nb.C=\"  two = 2 # not a comment  \"\nEmpty =\nQ = \"\"\na = 3");
    BOOST_TEST(parsed.wrong.empty());
    auto const* const entries = &parsed.entries;
    BOOST_TEST(entries->size() == 5U);
    BOOST_TEST(find_entry(*entries, "a")->value == "3"); // the last one
    BOOST_TEST(find_entry(*entries, "B.c")->value == "  two = 2 # not a comment  ");
    BOOST_TEST(find_entry(*entries, "b.c")->quoted);
    BOOST_TEST(find_entry(*entries, "empty")->value.empty());
    BOOST_TEST(find_entry(*entries, "Q")->value.empty());
    BOOST_TEST(find_entry(*entries, "none") == nullptr);
    auto const wrong = parse("A = 1\n\nhello\n = 3\nB = 2\n");
    BOOST_TEST(wrong.entries.size() == 2U);
    BOOST_REQUIRE(wrong.wrong.size() == 2U);
    BOOST_TEST(wrong.wrong[0].number == 3U);
    BOOST_TEST(wrong.wrong[0].text == "hello");
    BOOST_TEST(wrong.wrong[1].number == 4U);
    BOOST_TEST(parse("").entries.empty());
    BOOST_TEST(parse(std::string{'P', '\0', '=', '\0', '1', '\0', '\n', '\0'}).entries.empty()); // UTF-16

    BOOST_TEST(as_number("Yes").value() == "1");
    BOOST_TEST(as_number("false").value() == "0");
    BOOST_TEST(as_number("-1").value() == "-1");
    BOOST_TEST(as_number(".5").value() == "0.5");
    BOOST_TEST(as_number("1,2").value() == "1,2"); // as before: up to the comma
    for (auto const* const text : {"", "-", "abc", "nan", "inf", "99999999999", "."})
        BOOST_TEST(!as_number(text).has_value(), text);
}

BOOST_AUTO_TEST_CASE(an_explanation)
{
    BOOST_TEST(explain(test_documentation, "port") == "    Port on which the server listens\n    Default: 8085\n             0 (any)\n");
    BOOST_TEST(explain(test_documentation, "map.los") == "    Two that go together\n    Default: 1\n");
    BOOST_TEST(explain(test_documentation, "map.height") == explain(test_documentation, "map.los"));
    BOOST_TEST(explain(test_documentation, "Rate.Health") == "    How fast it comes back\n");
    BOOST_TEST(explain(test_documentation, "Alone").empty());
    BOOST_TEST(explain(test_documentation, "").empty());
    BOOST_TEST(explain("#    Last", "Last").empty());
}

BOOST_FIXTURE_TEST_CASE(a_file_is_copied_then_deleted, Place)
{
    put(conf, "ConfVersion = 1\r\nPort = 9000\r\nLogsDir = \" a = b; c \"\r\nMine = \"é' \\ x\"\r\nPort = 9001\r\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST((settings.origin() == Origin::file));
    BOOST_TEST(settings.copy_error() == "");
    BOOST_TEST(settings.find("PORT").value() == "9001");
    BOOST_TEST(settings.find("confversion").value() == "1");
    BOOST_TEST(!settings.find("Name").has_value()); // in the documentation only: the program has its own default
    BOOST_TEST(value_in(db, "Port") == "9001");
    BOOST_TEST(value_in(db, "ConfVersion") == "2026122601"); // it has every setting of this program, set or not

    auto const before = settings.list("");
    fs::remove(conf);
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST((settings.origin() == Origin::database));
    BOOST_TEST(settings.list("") == before);
    BOOST_TEST(settings.find("Mine").value() == "é' \\ x");
    BOOST_TEST(settings.find("LogsDir").value() == " a = b; c ");
    BOOST_TEST(settings.find("ConfVersion").value() == "2026122601"); // never out of date

    // Started again, by the name of a file that is not there any more.
    Settings again;
    BOOST_TEST(error_of(again.open(options_of(conf))) == "");
    BOOST_TEST(again.list("") == before);
    BOOST_TEST(again.file() == settings.file());

    put(conf, "Port = 5\n"); // it comes back: first again
    BOOST_TEST(error_of(again.reload()) == "");
    BOOST_TEST(again.find("Port").value() == "5");
    BOOST_TEST(value_in(db, "Mine") == "(none)");
    BOOST_TEST(value_in(dir / "server.previous.db", "Mine") == "é' \\ x"); // a mistake can be undone
}

BOOST_FIXTURE_TEST_CASE(a_file_with_mistakes, Place)
{
    put(conf, "ConfVersion = 3\nthis is not a setting\nPort = abc\nmap.los = true\nmap.height =\nRate.Health = 9e99\nOld.One = 4\n"
              "Alone = a\nAlone = b\nLogsDir = x\n");
    Settings settings;
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST((settings.origin() == Origin::database));
    BOOST_TEST(!fs::exists(conf));
    BOOST_TEST(settings.find("Port").value() == "8085");
    BOOST_TEST(settings.find("map.los").value() == "1");
    BOOST_TEST(settings.find("map.height").value() == "1");
    BOOST_TEST(settings.find("Rate.Health").value() == "1.5");
    BOOST_TEST(settings.find("Old.One").value() == "4");
    BOOST_TEST(settings.find("Alone").value() == "b");
    BOOST_TEST(settings.find("LogsDir").value() == "x");
    BOOST_TEST(settings.report().size() == 6U);
    auto const said = settings.describe_origin();
    for (auto const* const part : {"line 2 is ignored, it is not a setting: this is not a setting", "Port = abc is not a number", "default value, 8085",
             "map.height =  is not", "Rate.Health = 9e99", "Alone = a is ignored", "kept: Old.One."})
        BOOST_TEST(has(said, part), said);
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.report().empty()); // said once

    BOOST_TEST(settings.change("map.los", "no").value() == "map.los = 0");
}

BOOST_FIXTURE_TEST_CASE(a_file_of_something_else, Place)
{
    std::string rubbish;
    for (int i = 0; i < 100; ++i)
        rubbish += "\x01\x1B[2J line\n";
    put(conf, rubbish);
    Settings settings;
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.find("Port").value() == "8085"); // as a new server
    BOOST_TEST(fs::exists(conf));
    BOOST_TEST(has(settings.describe_origin(), "left as it is"));
    BOOST_TEST(settings.change("Port", "3").has_value());
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.find("Port").value() == "3"); // the settings are not lost
    put(conf, rubbish + "Port = 4\n");
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.find("Port").value() == "4");
    auto const said = settings.describe_origin();
    BOOST_TEST(has(said, "and 80 others"));
    BOOST_TEST(!has(said, "\x1B"));
}

BOOST_FIXTURE_TEST_CASE(a_file_that_did_not_change_is_not_copied_again, Place)
{
    put(conf, "Port = 1\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    auto const old = fs::last_write_time(db) - std::chrono::hours{1};
    fs::last_write_time(db, old);
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST((fs::last_write_time(db) == old));
    put(conf, "Port = 2\n");
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST(value_in(db, "Port") == "2");
}

BOOST_FIXTURE_TEST_CASE(nothing_at_all, Place)
{
    Settings settings;
    BOOST_TEST(has(error_of(settings.open(options_of(conf))), "Could not find")); // a wrong name
    BOOST_TEST(!fs::exists(db));

    // Not asked for: made beside this program, since the folder of the file is not there.
    auto const name = dir.path().filename().string();
    auto options = options_of(fs::path{"no-such-folder"} / (name + ".conf"));
    options.asked = false;
    auto const made = cm::paths::executable_dir() / (name + ".db");
    BOOST_TEST(error_of(settings.open(options)) == "");
    BOOST_TEST((settings.origin() == Origin::new_database));
    BOOST_TEST(settings.database() == made);
    BOOST_TEST(settings.find("Port").value() == "8085");
    BOOST_TEST(settings.find("Alone").value() == "yes");
    BOOST_TEST(value_in(made, "ConfVersion") == "2026122601");
#ifndef _WIN32
    BOOST_TEST((fs::status(made).permissions() == (fs::perms::owner_read | fs::perms::owner_write)));
#endif
    BOOST_TEST(settings.change("Port", "9").has_value());
    Settings again;
    BOOST_TEST(error_of(again.open(options)) == "");
    BOOST_TEST((again.origin() == Origin::database));
    BOOST_TEST(again.find("Port").value() == "9"); // found again, not made again
    fs::remove(made);
}

BOOST_FIXTURE_TEST_CASE(changes, Place)
{
    put(conf, "Port = 1\nMine = \"a\"\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    fs::remove(conf);
    BOOST_TEST(error_of(settings.reload()) == "");

    BOOST_TEST(settings.change(" port ", " 7 ").value() == "Port = 7");
    BOOST_TEST(settings.find("Port").value() == "1"); // until it is read again
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(settings.find("Port").value() == "7");
    BOOST_TEST(!settings.change("Port", "seven").has_value());
    BOOST_TEST(!settings.change("Port", "").has_value());
    BOOST_TEST(!settings.change("", "1").has_value());
    BOOST_TEST(settings.change("Rate.Health", "2.5").has_value());
    BOOST_TEST(settings.change("Name", "a text").has_value()); // its default is "42", with quotes
    BOOST_TEST(settings.change("LogsDir", "").has_value());
    BOOST_TEST(has(settings.change("Prot", "1").value(), "not a known"));

    std::ostringstream out;
    std::string const listed = "port";
    std::vector<std::string> const wanted{"Port=8", "LogsDir=\"x = y\""};
    BOOST_TEST(settings.run(wanted, &listed, out));
    BOOST_TEST(out.str() == "Port = 8\nLogsDir = x = y\nPort = 8\n    [default: 8085]\n    Port on which the server listens\n    Default: 8085\n             0 (any)\n");
    std::vector<std::string> const wrong{"Port", "Port=9"};
    BOOST_TEST(!settings.run(wrong, nullptr, out));
    BOOST_TEST(value_in(db, "Port") == "9"); // the good one is done
}

// An update of the program: a setting more, one less, another default value.
BOOST_FIXTURE_TEST_CASE(a_program_with_other_settings, Place)
{
    put(conf, "ConfVersion = 1\nPort = 9000\nOld = 5\n");
    auto options = options_of(conf);
    options.documentation = "ConfVersion = 1\nPort = 8085\nOld = 0\nLeft = \"7\"\n";
    {
        Settings before;
        BOOST_TEST(error_of(before.open(options)) == "");
    }
    fs::remove(conf);

    options.documentation = "ConfVersion = 2\n#    New\n#        What it does\nNew = 3\nPort = 1\nLeft = \"7\"\n";
    Settings after;
    BOOST_TEST(error_of(after.open(options)) == "");
    BOOST_TEST(after.find("Port").value() == "9000"); // what was chosen stays
    BOOST_TEST(after.find("Old").value() == "5");
    BOOST_TEST(after.find("ConfVersion").value() == "2");
    BOOST_TEST(!after.find("Left").has_value()); // it was not in the file: still left to the program
    BOOST_TEST(after.find("New").value() == "3"); // it could not be
    auto const saved = dir / "server.before-2.db";
    BOOST_TEST(after.saved() == saved);
    BOOST_TEST(has(after.describe_origin(), "server.before-2.db"));
    BOOST_TEST(value_in(saved, "Port") == "9000");
    BOOST_TEST(value_in(saved, "New") == "(none)");
    BOOST_TEST(value_in(saved, "ConfVersion") == "1");
#ifndef _WIN32
    BOOST_TEST((fs::status(saved).permissions() == (fs::perms::owner_read | fs::perms::owner_write)));
#endif
    BOOST_TEST(after.added() == std::vector<std::string>{"New"}, boost::test_tools::per_element());
    BOOST_TEST(has(after.describe_origin(), "New setting: New = 3"));
    BOOST_TEST(value_in(db, "New") == "3");
    BOOST_TEST(value_in(db, "ConfVersion") == "2");
    BOOST_TEST(after.list("new") == "New = 3\n    [default: 3]\n    What it does\n");
    BOOST_TEST(after.change("new", "4").value() == "New = 4");
    BOOST_TEST(error_of(after.reload()) == "");
    BOOST_TEST(after.find("New").value() == "4");
    BOOST_TEST(after.added().empty()); // said once
    BOOST_TEST(after.saved().empty());
    BOOST_TEST(after.change("Left", "").has_value());
    BOOST_TEST(error_of(after.reload()) == "");
    BOOST_TEST(after.find("Left").value().empty()); // empty is a value

    // The program of before again: nothing is lost.
    options.documentation = "ConfVersion = 1\nPort = 8085\nOld = 0\nLeft = \"7\"\n";
    Settings back;
    BOOST_TEST(error_of(back.open(options)) == "");
    BOOST_TEST(back.find("New").value() == "4");
    BOOST_TEST(back.find("Port").value() == "9000");
    BOOST_TEST(value_in(db, "ConfVersion") == "2"); // left as it is

    BOOST_TEST(back.change("Port", "9009").has_value());
    BOOST_TEST(has(back.restore().value(), "server.before-2.db"));
    BOOST_TEST(error_of(back.reload()) == "");
    BOOST_TEST(back.find("Port").value() == "9000");
    BOOST_TEST(!back.find("New").has_value());
    BOOST_TEST(value_in(dir / "server.previous.db", "Port") == "9009");

    // A database that the old program cannot even read.
    sql(db, "PRAGMA user_version = 9");
    Settings refused;
    auto const why = error_of(refused.open(options));
    BOOST_TEST(has(why, "later version"));
    BOOST_TEST(has(why, "--reset"));
    BOOST_TEST(refused.restore().has_value());
    BOOST_TEST(error_of(refused.reload()) == "");
    BOOST_TEST(refused.find("Port").value() == "9000");

    put(db, "damaged");
    BOOST_TEST(refused.reset().has_value());
    BOOST_TEST(error_of(refused.reload()) == "");
    BOOST_TEST(refused.find("Port").value() == "8085");
    fs::remove(saved);
    BOOST_TEST(!refused.restore().has_value()); // no copy: nothing is touched
    BOOST_TEST(refused.find("Port").value() == "8085");
    put(conf, "Port = 1\n");
    BOOST_TEST(has(refused.reset().error(), "is used first"));
}

BOOST_FIXTURE_TEST_CASE(a_file_is_imported, Place)
{
    Person none{"?"};
    put(conf, "Port = 7\n");
    Settings settings;
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(none))) == "");
    BOOST_TEST((settings.origin() == Origin::database));
    BOOST_TEST(settings.find("Port").value() == "7");
    BOOST_TEST(!fs::exists(conf));
    BOOST_TEST(fs::exists(dir / "server.conf.old"));
    BOOST_TEST(has(settings.describe_origin(), "renamed server.conf.old."));
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(none))) == "");
    BOOST_TEST(!has(settings.describe_origin(), "renamed"));

    // Another one, while the server runs: none of the old ones is lost.
    put(conf, "Port = 8\n");
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(settings.find("Port").value() == "8");
    put(conf, "Port = 9\n");
    BOOST_TEST(settings.change("Rate.Health", "2").has_value());
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(settings.find("Port").value() == "9");
    BOOST_TEST(settings.find("Rate.Health").value() == "2");
    for (auto const* const name : {"server.conf.old", "server.conf.old1", "server.conf.old2"})
        BOOST_TEST(fs::exists(dir / name));
    BOOST_TEST(!fs::exists(dir / "server.conf.old3"));

    // For a command too.
    put(conf, "Port = 10\n");
    Settings command;
    BOOST_TEST(error_of(command.open(options_of(conf))) == "");
    BOOST_TEST(fs::exists(conf)); // to read them changes nothing
    std::ostringstream out;
    std::vector<std::string> const change{"Name=x"};
    BOOST_TEST(command.run(change, nullptr, out));
    BOOST_TEST(has(out.str(), "was found"));
    BOOST_TEST(value_in(db, "Port") == "10");
    BOOST_TEST(value_in(db, "Name") == "x");
    BOOST_TEST(none.asked.empty());
}

BOOST_FIXTURE_TEST_CASE(nobody_to_answer, Place)
{
    put(conf, "Port = 7\n");
    Settings settings;
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.find("Port").value() == "7");

    put(db, "damaged");
    BOOST_TEST(has(error_of(settings.start(options_of(conf), nobody)), "--reset")); // no copy: it stops
    BOOST_TEST(fs::file_size(db) == 7U);
    BOOST_REQUIRE(database::write(dir / "server.before-9.db", {{"Port", "5"}}, {}).has_value());
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == "");
    BOOST_TEST(settings.find("Port").value() == "5");
    BOOST_TEST(has(settings.describe_origin(), "are back"));
}

BOOST_FIXTURE_TEST_CASE(an_older_program_asks, Place)
{
    auto const later = "ConfVersion = 3000000000\nPort = 6\n";
    BOOST_REQUIRE(database::write(db, {{"ConfVersion", "3000000000"}, {"Port", "6"}}, {}).has_value());
    Settings settings;
    Person keep{"Keep"};
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(keep))) == ""); // no copy: nothing to choose
    BOOST_TEST(keep.asked.empty());
    BOOST_TEST(settings.find("Port").value() == "6");

    BOOST_REQUIRE(database::write(db, parse(later).entries, dir / "x").has_value());
    BOOST_REQUIRE(database::write(dir / "server.before-3000000000.db", {{"ConfVersion", "1"}, {"Port", "5"}}, {}).has_value());
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(keep))) == "");
    BOOST_TEST(keep.asked.size() == 1U);
    BOOST_TEST(settings.find("Port").value() == "6");
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(keep))) == "");
    BOOST_TEST(keep.asked.size() == 1U);

    BOOST_REQUIRE(database::write(db, parse(later).entries, dir / "x").has_value());
    Person back{"Go back"};
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(back))) == "");
    BOOST_TEST(settings.find("Port").value() == "5");

    sql(db, "PRAGMA user_version = 9");
    Person stop{"Stop"};
    BOOST_TEST(has(error_of(settings.start(options_of(conf), std::ref(stop))), "later version"));
    Person again{"Start again"};
    BOOST_TEST(error_of(settings.start(options_of(conf), std::ref(again))) == "");
    BOOST_TEST(settings.find("Port").value() == "8085");
}

BOOST_FIXTURE_TEST_CASE(another_database, Place)
{
    put(conf, "Port = 7\n");
    auto options = options_of(conf);
    options.database = dir / "test.db";
    Settings settings;
    Person nothing{"?"};
    BOOST_TEST(error_of(settings.start(options, std::ref(nothing))) == "");
    BOOST_TEST((settings.origin() == Origin::new_database));
    BOOST_TEST(settings.find("Port").value() == "8085");
    BOOST_TEST(settings.change("Port", "4").has_value());
    BOOST_TEST(error_of(settings.start(options, std::ref(nothing))) == "");
    BOOST_TEST(settings.find("Port").value() == "4");
    BOOST_TEST(settings.reset().has_value());
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(settings.find("Port").value() == "8085");
    BOOST_TEST(!fs::exists(db)); // the others are not touched
    BOOST_TEST(fs::exists(conf));
}

BOOST_FIXTURE_TEST_CASE(a_summary, Place)
{
    put(conf, "ConfVersion = 2026122601\nPort = 7\nLogsDir = \"\"\nMine = secret\n");
    auto options = options_of(conf);
    options.shown = [](std::string const& name, std::string const& value) { return name == "Mine" ? "***" : value; };
    Settings settings;
    BOOST_TEST(error_of(settings.open(options)) == "");
    fs::remove(conf);
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(settings.show() == "Using the configuration of " + db.string() +
                                      ".\nSettings that are not the default ones:\n  Port = 7\n  Mine = ***\nWith their default value: 1.\n"
                                      "Not set, the program chooses: 5.\n");
    BOOST_TEST(settings.reset().has_value());
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(has(settings.show(), "Every setting has its default value."));
}

BOOST_FIXTURE_TEST_CASE(a_list, Place)
{
    put(conf, "ConfVersion = 1\nMap = 3\nMine = 1\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST(settings.list("MAP") == "Map = 3\n"); // a whole name
    BOOST_TEST(settings.list("map.") == "map.los (not set, the program chooses)\nmap.height (not set, the program chooses)\n");
    BOOST_TEST(has(settings.list("zzz"), "No setting"));
    BOOST_TEST(!has(settings.list(""), "ConfVersion"));
    BOOST_TEST(has(settings.list("logsdir"), "[default: \"\"]"));
}

BOOST_FIXTURE_TEST_CASE(the_environment_is_used_and_never_written, Place)
{
    put(conf, "Port = 1\nRate.Health = 1\n");
    set_variable("CmConfigTest_Rate_Health", "3");
    set_variable("CmConfigTest_Absent", "4");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST(settings.find("Rate.Health").value() == "3");
    BOOST_TEST(settings.find("Absent").value() == "4");
    BOOST_TEST(!settings.is_set("Absent"));
    BOOST_TEST(value_in(db, "Rate.Health") == "1");
    set_variable("CmConfigTest_Rate_Health", nullptr);
    set_variable("CmConfigTest_Absent", nullptr);
}

BOOST_FIXTURE_TEST_CASE(a_database_that_cannot_be_used, Place)
{
    put(conf, "Port = 1\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    fs::remove(conf);
    BOOST_TEST(error_of(settings.reload()) == "");

    sql(db, "PRAGMA user_version = 9");
    BOOST_TEST(has(error_of(settings.reload()), "later version"));
    BOOST_TEST(settings.find("Port").value() == "1"); // those of before
    BOOST_TEST(!settings.change("Port", "2").has_value());
    put(conf, "Port = 3\n"); // the file is used, the database of a later server is left
    BOOST_TEST(error_of(settings.reload()) == "");
    BOOST_TEST(has(settings.copy_error(), "later version"));
    BOOST_TEST(has(settings.describe_origin(), "could not be moved"));
    fs::remove(conf);

    put(db, std::string(5000, 'x'));
    BOOST_TEST(has(error_of(settings.reload()), "cannot be used"));
    put(db, "");
    BOOST_TEST(has(error_of(settings.reload()), "cannot be used"));

}

BOOST_FIXTURE_TEST_CASE(a_folder_that_cannot_be_written, Place)
{
#ifndef _WIN32
    if (geteuid() == 0)
        return; // root writes anywhere
    put(conf, "Port = 1\n");
    fs::permissions(dir.path(), fs::perms::owner_read | fs::perms::owner_exec);
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    BOOST_TEST(settings.find("Port").value() == "1");
    BOOST_TEST(settings.copy_error() != "");
    BOOST_TEST(error_of(settings.start(options_of(conf), nobody)) == ""); // it starts, with the file
    BOOST_TEST(fs::exists(conf));
    BOOST_TEST(!settings.change("Port", "2").has_value());
    BOOST_TEST(has(settings.describe_origin(), "at each start"));
    fs::permissions(dir.path(), fs::perms::owner_all);
#endif
}

BOOST_FIXTURE_TEST_CASE(a_file_alone, Place)
{
    put(conf, "Port = 1\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open({.file = conf})) == "");
    BOOST_TEST(settings.find("Port").value() == "1");
    BOOST_TEST(!fs::exists(db));
    BOOST_TEST(settings.database().empty());
    BOOST_TEST(!settings.change("Port", "2").has_value());
    fs::remove(conf);
    BOOST_TEST(error_of(settings.reload()) != "");
    BOOST_TEST(settings.find("Port").value() == "1");
}

BOOST_FIXTURE_TEST_CASE(other_threads_read_during_a_reload, Place)
{
    put(conf, "Port = 1\n");
    Settings settings;
    BOOST_TEST(error_of(settings.open(options_of(conf))) == "");
    std::atomic<bool> over{false};
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&] {
            while (!over)
                if (auto const port = settings.find("Port"); port != "1" && port != "2")
                    ++wrong;
        });
    for (int i = 0; i < 20; ++i)
    {
        put(dir / "next", i % 2 != 0 ? "Port = 1\n" : "Port = 2\n");
        fs::rename(dir / "next", conf);
        BOOST_TEST(error_of(settings.reload()) == "");
    }
    over = true;
    for (auto& thread : threads)
        thread.join();
    BOOST_TEST(wrong == 0);
}
