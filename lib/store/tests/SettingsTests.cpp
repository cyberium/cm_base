// SPDX-License-Identifier: MIT
// Settings: defaults with an empty table, stored values, checks, unknown rows.
#include <boost/test/unit_test.hpp>

#include <cm/store/Settings.h>

#include "TempDir.h"

#include <array>
#include <string>
#include <string_view>

using namespace cm::store;
using cm::store::test::explain;

namespace
{

constexpr std::array<std::string_view, 3> levels{"error", "info", "debug"};

constexpr SettingDef port{.key = "net.port",
    .type = SettingType::integer,
    .default_value = "3724",
    .description = "Port",
    .min = 1,
    .max = 65535};
constexpr SettingDef verbose{
    .key = "log.verbose", .type = SettingType::boolean, .default_value = "false", .description = "Verbose"};
constexpr SettingDef level{.key = "log.level",
    .type = SettingType::text,
    .default_value = "info",
    .description = "Level",
    .choices = levels};
constexpr SettingDef address{
    .key = "net.address", .type = SettingType::text, .default_value = "0.0.0.0", .description = "Address"};

constexpr std::array<SettingDef, 4> defs{port, verbose, level, address};

Database with_table()
{
    auto db = Database::open_in_memory();
    BOOST_REQUIRE(db.has_value());
    BOOST_REQUIRE(db->execute_script(
                        "CREATE TABLE setting (setting_key TEXT PRIMARY KEY NOT NULL, value TEXT NOT NULL, updated_at INTEGER "
                        "NOT NULL) STRICT, WITHOUT ROWID")
                      .has_value());
    return std::move(*db);
}

} // namespace

BOOST_AUTO_TEST_SUITE(settings)

BOOST_AUTO_TEST_CASE(empty_table_gives_the_defaults)
{
    auto db = with_table();
    auto const settings = Settings::load(db, defs);
    BOOST_REQUIRE_MESSAGE(settings.has_value(), explain(settings));
    BOOST_TEST(settings->integer(port) == 3724);
    BOOST_TEST(!settings->boolean(verbose));
    BOOST_TEST(settings->text(level) == "info");
    BOOST_TEST(settings->text(address) == "0.0.0.0");
    auto const entries = settings->entries();
    BOOST_REQUIRE(entries.size() == 4u);
    BOOST_TEST(entries[0].def->key == "net.port");
    BOOST_TEST(entries[0].is_default);
    BOOST_TEST(!entries[0].updated_at.has_value());
    BOOST_TEST(settings->unknown_keys().empty());
}

BOOST_AUTO_TEST_CASE(stored_values_override_and_are_normalised)
{
    auto db = with_table();
    BOOST_REQUIRE(db.exec("INSERT INTO setting VALUES ('net.port', '4000', 10), ('log.verbose', 'YES', 11), "
                          "('log.level', 'debug', 12), ('gone.setting', 'x', 13)")
                      .has_value());
    auto const settings = Settings::load(db, defs);
    BOOST_REQUIRE_MESSAGE(settings.has_value(), explain(settings));
    BOOST_TEST(settings->integer(port) == 4000);
    BOOST_TEST(settings->boolean(verbose));
    BOOST_TEST(settings->text(level) == "debug");
    BOOST_TEST(settings->text(address) == "0.0.0.0");
    BOOST_REQUIRE(settings->unknown_keys().size() == 1u);
    BOOST_TEST(settings->unknown_keys()[0] == "gone.setting");
    auto const entries = settings->entries();
    BOOST_TEST(!entries[1].is_default);
    BOOST_TEST(entries[1].value == "true");
    BOOST_TEST(entries[1].updated_at.value_or(0) == 11);
}

BOOST_AUTO_TEST_CASE(invalid_stored_value_stops_the_load)
{
    for (auto const* row : {"('net.port', '70000', 1)", "('net.port', '12ab', 1)", "('net.port', '', 1)",
             "('log.verbose', 'maybe', 1)", "('log.level', 'loud', 1)"})
    {
        auto db = with_table();
        BOOST_REQUIRE(db.execute_script(std::string{"INSERT INTO setting VALUES "} + row).has_value());
        auto const settings = Settings::load(db, defs);
        BOOST_REQUIRE_MESSAGE(!settings.has_value(), row);
        BOOST_TEST(static_cast<int>(settings.error().kind) == static_cast<int>(ErrorKind::invalid_setting));
    }
}

BOOST_AUTO_TEST_CASE(set_checks_and_stores)
{
    auto db = with_table();
    auto settings = Settings::load(db, defs);
    BOOST_REQUIRE(settings.has_value());

    BOOST_TEST(!settings->set(db, "net.port", "0", 5).has_value());
    BOOST_TEST(!settings->set(db, "net.port", " 80", 5).has_value());
    BOOST_TEST(!settings->set(db, "net.port", "+80", 5).has_value());
    BOOST_TEST(!settings->set(db, "log.level", "INFO", 5).has_value());
    BOOST_TEST(!settings->set(db, "no.such", "1", 5).has_value());
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM setting")->value_or(-1) == 0);

    BOOST_REQUIRE(settings->set(db, "net.port", "8085", 5).has_value());
    BOOST_REQUIRE(settings->set(db, "log.verbose", "On", 6).has_value());
    BOOST_REQUIRE(settings->set(db, "net.address", "it's 'quoted'", 7).has_value());
    BOOST_TEST(settings->integer(port) == 8085);
    BOOST_TEST(settings->boolean(verbose));
    BOOST_REQUIRE(settings->set(db, "net.port", "8086", 8).has_value()); // replaces

    auto const reloaded = Settings::load(db, defs);
    BOOST_REQUIRE(reloaded.has_value());
    BOOST_TEST(reloaded->integer(port) == 8086);
    BOOST_TEST(reloaded->boolean(verbose));
    BOOST_TEST(reloaded->text(address) == "it's 'quoted'");
    BOOST_TEST(db.scalar_int64("SELECT updated_at FROM setting WHERE setting_key = 'net.port'")->value_or(0) == 8);
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM setting WHERE value = 'true'")->value_or(0) == 1);

    BOOST_REQUIRE(settings->reset(db, "net.port").has_value());
    BOOST_TEST(settings->integer(port) == 3724);
    BOOST_TEST(Settings::load(db, defs)->integer(port) == 3724);
    BOOST_TEST(!settings->reset(db, "no.such").has_value());
}

BOOST_AUTO_TEST_CASE(normalise_follows_the_type)
{
    BOOST_TEST(normalise_setting(port, "65535").value_or("") == "65535");
    BOOST_TEST(!normalise_setting(port, "65536").has_value());
    BOOST_TEST(!normalise_setting(port, "99999999999999999999").has_value());
    BOOST_TEST(normalise_setting(verbose, "0").value_or("") == "false");
    BOOST_TEST(normalise_setting(verbose, "TRUE").value_or("") == "true");
    BOOST_TEST(normalise_setting(level, "error").value_or("") == "error");
    BOOST_TEST(!normalise_setting(address, std::string_view{"a\0b", 3}).has_value());
    BOOST_TEST(to_string(SettingType::boolean) == "boolean");
}

BOOST_AUTO_TEST_CASE(bad_definitions_are_caught)
{
    auto db = with_table();
    constexpr SettingDef bad_default{
        .key = "x", .type = SettingType::integer, .default_value = "ten", .description = "", .min = 0, .max = 99};
    constexpr std::array<SettingDef, 1> one_bad{bad_default};
    BOOST_TEST(!Settings::load(db, one_bad).has_value());
    // A boolean default must be written as stored ("true", not "yes").
    constexpr SettingDef loose_default{
        .key = "y", .type = SettingType::boolean, .default_value = "yes", .description = ""};
    constexpr std::array<SettingDef, 1> loose{loose_default};
    BOOST_TEST(!Settings::load(db, loose).has_value());
    constexpr std::array<SettingDef, 2> twice{port, port};
    BOOST_TEST(!Settings::load(db, twice).has_value());
}

BOOST_AUTO_TEST_CASE(definition_not_loaded_gives_its_default)
{
    auto db = with_table();
    constexpr std::array<SettingDef, 1> only_port{port};
    BOOST_REQUIRE(db.exec("INSERT INTO setting VALUES ('log.level', 'debug', 1)").has_value());
    auto const settings = Settings::load(db, only_port);
    BOOST_REQUIRE(settings.has_value());
    BOOST_TEST(settings->text(level) == "info");
    BOOST_TEST(settings->find("log.level") == nullptr);
    BOOST_TEST(settings->find("net.port") != nullptr);
}

BOOST_AUTO_TEST_CASE(missing_table_is_an_error)
{
    auto db = Database::open_in_memory();
    BOOST_REQUIRE(db.has_value());
    BOOST_TEST(!Settings::load(*db, defs).has_value());
}

BOOST_AUTO_TEST_SUITE_END()
