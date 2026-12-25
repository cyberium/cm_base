// SPDX-License-Identifier: MIT
// Migrations: new database, reopening, upgrade with backup, newer database refused, failures rolled back.
#include <boost/test/unit_test.hpp>

#include "../src/Text.h"
#include "TempDir.h"

#include <cm/store/Migrations.h>
#include <cm/store/Tables.h>

#include <array>
#include <chrono>
#include <thread>
#include <filesystem>
#include <string>
#include <vector>

using namespace cm::store;
using cm::store::test::explain;
using cm::store::test::TempDir;

namespace
{

constexpr std::uint32_t test_app = 0x54455354; // "TEST"
constexpr std::int64_t now = 1'800'000'000;     // 2027-01-15T08:00:00Z

// Two programs start on one file at the same time: the version is read again under the write lock, so the second
// does not apply a migration the first applied meanwhile (each insert here would count twice).
cm::expected<void, Error> slow_insert(Database& db)
{
    std::this_thread::sleep_for(std::chrono::milliseconds{400});
    auto const done = db.exec("INSERT INTO hit (n) VALUES (1)");
    if (!done)
        return cm::unexpected(done.error());
    return {};
}

std::vector<Migration> racing_migrations()
{
    return {
        {1, "hits", {create_table(table("hit", {integer("n")}))}},
        {2, "one hit, slowly", {step(slow_insert)}},
    };
}

std::vector<Migration> all_migrations()
{
    return {
        {1, "people", {create_table(table("person", {integer("id").auto_increment(), text("name")}))}},
        {2, "pets", {create_table(table("pet", {integer("id").auto_increment(), integer("owner").references("person", "id")}))}},
        {3, "ages", {add_column("person", integer("age").default_value(0))}},
    };
}

Schema schema_of(std::vector<Migration> migrations, std::size_t count, std::uint32_t application = test_app)
{
    migrations.resize(std::min(count, migrations.size()));
    return Schema{application, std::move(migrations)};
}

Schema schema_up_to(std::size_t count)
{
    return schema_of(all_migrations(), count);
}

MigrationOptions options(std::string_view version = "test 1.0")
{
    return MigrationOptions{version, now, true};
}

std::vector<std::filesystem::path> backups_in(std::filesystem::path const& dir)
{
    std::vector<std::filesystem::path> out;
    for (auto const& entry : std::filesystem::directory_iterator{dir})
    {
        if (entry.path().filename().string().find(".backup-") != std::string::npos)
            out.push_back(entry.path());
    }
    return out;
}

Database open(std::filesystem::path const& file)
{
    auto db = Database::open(file);
    BOOST_REQUIRE(db.has_value());
    return std::move(*db);
}

} // namespace

BOOST_AUTO_TEST_SUITE(migrations)

BOOST_AUTO_TEST_CASE(new_database_gets_every_migration_without_backup)
{
    TempDir dir;
    auto db = open(dir / "app.db");
    BOOST_TEST(schema_version(db).value_or(99) == 0u);

    auto const report = migrate(db, schema_up_to(3), options());
    BOOST_REQUIRE_MESSAGE(report.has_value(), explain(report));
    BOOST_TEST(report->from == 0u);
    BOOST_TEST(report->to == 3u);
    BOOST_TEST(!report->backup.has_value());
    BOOST_TEST(backups_in(dir.path()).empty());

    BOOST_TEST(schema_version(db).value_or(0) == 3u);
    BOOST_TEST(db.scalar_int64("PRAGMA application_id")->value_or(0) == test_app);
    auto row = db.query("SELECT binary_version, updated_at FROM schema_version");
    BOOST_REQUIRE(row.has_value());
    BOOST_REQUIRE(row->next().value_or(false));
    BOOST_TEST(row->text(0) == "test 1.0");
    BOOST_TEST(row->int64(1) == now);
    BOOST_TEST(db.table_exists("pet").value_or(false));
    BOOST_TEST(db.scalar_int64("PRAGMA foreign_keys")->value_or(0) == 1); // back on
}

BOOST_AUTO_TEST_CASE(reopening_an_up_to_date_database_changes_nothing)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(3), options()).has_value());
        BOOST_REQUIRE(db.exec("INSERT INTO person (name) VALUES ('Ann')").has_value());
    }
    auto db = open(dir / "app.db");
    auto const report = migrate(db, schema_up_to(3), options("test 2.0"));
    BOOST_REQUIRE(report.has_value());
    BOOST_TEST(report->from == 3u);
    BOOST_TEST(report->to == 3u);
    BOOST_TEST(!report->backup.has_value());
    BOOST_TEST(backups_in(dir.path()).empty());
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM person")->value_or(0) == 1);
    // Not rewritten: still the binary that migrated it.
    auto row = db.query("SELECT binary_version FROM schema_version");
    BOOST_REQUIRE(row.has_value() && row->next().value_or(false));
    BOOST_TEST(row->text(0) == "test 1.0");
}

BOOST_AUTO_TEST_CASE(upgrade_backs_up_first)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(1), options("test 1.0")).has_value());
        BOOST_REQUIRE(db.exec("INSERT INTO person (name) VALUES ('Ann')").has_value());
    }
    auto db = open(dir / "app.db");
    auto const report = migrate(db, schema_up_to(3), options("test 3.0"));
    BOOST_REQUIRE_MESSAGE(report.has_value(), explain(report));
    BOOST_TEST(report->from == 1u);
    BOOST_TEST(report->to == 3u);
    BOOST_REQUIRE(report->backup.has_value());
    BOOST_TEST(report->backup->filename().string() == "app.backup-v1-20270115T080000Z.db");
    BOOST_TEST(backups_in(dir.path()).size() == 1u);
#ifndef _WIN32
    // As private as the database: it holds the same data.
    auto const mode = std::filesystem::status(*report->backup).permissions();
    BOOST_TEST(static_cast<unsigned>(mode & std::filesystem::perms::all) == 0600u);
#endif
    BOOST_TEST(db.scalar_int64("SELECT age FROM person")->value_or(-1) == 0);

    // The backup is the database as it was: schema 1, with its data.
    auto backup = open(*report->backup);
    BOOST_TEST(schema_version(backup).value_or(0) == 1u);
    BOOST_TEST(backup.scalar_int64("SELECT count(*) FROM person")->value_or(0) == 1);
    BOOST_TEST(!backup.table_exists("pet").value_or(true));
}

BOOST_AUTO_TEST_CASE(two_starts_at_once_apply_a_migration_once)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_of(racing_migrations(), 1), options()).has_value());
    }
    Schema const both = schema_of(racing_migrations(), 2);
    cm::expected<MigrationReport, Error> first;
    cm::expected<MigrationReport, Error> second;
    std::thread one{[&] {
        auto db = open(dir / "app.db");
        first = migrate(db, both, options());
    }};
    std::this_thread::sleep_for(std::chrono::milliseconds{100}); // inside the first one's slow migration
    {
        auto db = open(dir / "app.db");
        second = migrate(db, both, options());
    }
    one.join();
    BOOST_REQUIRE_MESSAGE(first.has_value(), explain(first));
    BOOST_REQUIRE_MESSAGE(second.has_value(), explain(second));
    BOOST_TEST(second->to == 2u);
    auto db = open(dir / "app.db");
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM hit")->value_or(-1) == 1);
    BOOST_TEST(schema_version(db).value_or(0) == 2u);
}

BOOST_AUTO_TEST_CASE(second_backup_of_the_same_second_gets_another_name)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(1), options()).has_value());
    }
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(2), options()).has_value());
    }
    auto db = open(dir / "app.db");
    // Pretend the binary went back to schema 1 then forward again within the same second.
    BOOST_REQUIRE(db.backup_to(dir / "app.backup-v2-20270115T080000Z.db").has_value());
    auto const report = migrate(db, schema_up_to(3), options());
    BOOST_REQUIRE(report.has_value());
    BOOST_REQUIRE(report->backup.has_value());
    BOOST_TEST(report->backup->filename().string() == "app.backup-v2-20270115T080000Z-2.db");
}

BOOST_AUTO_TEST_CASE(newer_database_is_refused_and_untouched)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(3), options("test 3.0")).has_value());
    }
    auto db = open(dir / "app.db");
    auto const report = migrate(db, schema_up_to(2), options("test 2.0"));
    BOOST_REQUIRE(!report.has_value());
    BOOST_TEST(static_cast<int>(report.error().kind) == static_cast<int>(ErrorKind::schema_too_new));
    BOOST_TEST(report.error().message.find('3') != std::string::npos);
    BOOST_TEST(schema_version(db).value_or(0) == 3u);
    BOOST_TEST(backups_in(dir.path()).empty());
}

BOOST_AUTO_TEST_CASE(failed_migration_is_rolled_back)
{
    TempDir dir;
    {
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(1), options()).has_value());
    }
    auto broken = all_migrations();
    broken[2] = {3, "broken", {add_column("person", integer("age").nullable()), sql("CREATE TABLE oops (;")}};
    auto db = open(dir / "app.db");
    auto const report = migrate(db, Schema{test_app, broken}, options());
    BOOST_REQUIRE(!report.has_value());
    BOOST_TEST(static_cast<int>(report.error().kind) == static_cast<int>(ErrorKind::migration_failed));
    BOOST_TEST(report.error().message.find("migration 3") != std::string::npos);
    // Migration 2 stays applied, 3 left nothing behind.
    BOOST_TEST(schema_version(db).value_or(0) == 2u);
    BOOST_TEST(db.table_exists("pet").value_or(false));
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM pragma_table_info('person') WHERE name = 'age'")->value_or(1) ==
               0);
    BOOST_TEST(db.scalar_int64("PRAGMA foreign_keys")->value_or(0) == 1);
    BOOST_TEST(!db.in_transaction());
}

BOOST_AUTO_TEST_CASE(broken_foreign_key_fails_the_migration)
{
    auto memory = Database::open_in_memory();
    BOOST_REQUIRE(memory.has_value());
    auto& db = *memory;
    BOOST_REQUIRE(migrate(db, schema_up_to(1), options()).has_value());

    // A migration that leaves an orphan behind (foreign keys are off while migrating).
    auto orphaning = schema_up_to(1);
    orphaning.migrations.push_back({2, "orphan pets",
        {create_table(table("pet", {integer("id").auto_increment(), integer("owner").references("person", "id")})),
            sql("INSERT INTO pet (owner) VALUES (42)")}});
    auto const report = migrate(db, orphaning, options());
    BOOST_REQUIRE(!report.has_value());
    BOOST_TEST(report.error().message.find("pet") != std::string::npos);
    BOOST_TEST(schema_version(db).value_or(0) == 1u);
    BOOST_TEST(!db.table_exists("pet").value_or(true));
}

BOOST_AUTO_TEST_CASE(code_step_runs_in_the_migration)
{
    auto migrations = schema_up_to(1);
    migrations.migrations.push_back({2, "seed", {step([](Database& db) -> cm::expected<void, Error> {
        auto const done = db.exec("INSERT INTO person (name) VALUES (?1)", "seeded");
        if (!done)
            return cm::unexpected(done.error());
        return {};
    })}});
    auto db = Database::open_in_memory();
    BOOST_REQUIRE(db.has_value());
    BOOST_REQUIRE(migrate(*db, migrations, options()).has_value());
    BOOST_TEST(db->scalar_int64("SELECT count(*) FROM person WHERE name = 'seeded'")->value_or(0) == 1);
}

BOOST_AUTO_TEST_CASE(foreign_databases_are_refused)
{
    TempDir dir;
    {
        // Tables, but no schema_version: someone else's database.
        auto db = open(dir / "other.db");
        BOOST_REQUIRE(db.execute_script("CREATE TABLE account (id INTEGER)").has_value());
        auto const report = migrate(db, schema_up_to(1), options());
        BOOST_REQUIRE(!report.has_value());
        BOOST_TEST(static_cast<int>(report.error().kind) == static_cast<int>(ErrorKind::not_our_database));
    }
    {
        // Another program's id.
        auto db = open(dir / "app.db");
        BOOST_REQUIRE(migrate(db, schema_up_to(1), options()).has_value());
        auto const report = migrate(db, schema_of(all_migrations(), 1, 0x4F544852), options());
        BOOST_REQUIRE(!report.has_value());
        BOOST_TEST(static_cast<int>(report.error().kind) == static_cast<int>(ErrorKind::not_our_database));
    }
}

BOOST_AUTO_TEST_CASE(badly_numbered_lists_are_refused)
{
    auto db = Database::open_in_memory();
    BOOST_REQUIRE(db.has_value());
    Schema const gap{test_app, {{1, "a", {create_table(table("a", {integer("x")}))}},
                                   {3, "c", {create_table(table("c", {integer("x")}))}}}};
    BOOST_TEST(!migrate(*db, gap, options()).has_value());
    BOOST_TEST(!migrate(*db, schema_of(all_migrations(), 3, 0), options()).has_value());
    // An operation that does not fit the tables: refused before anything is done.
    Schema const wrong{test_app, {{1, "a", {add_column("nothing", integer("x").nullable())}}}};
    auto const refused = migrate(*db, wrong, options());
    BOOST_REQUIRE(!refused.has_value());
    BOOST_TEST(refused.error().message.find("no table nothing") != std::string::npos, refused.error().message);
    BOOST_TEST(!db->table_exists("a").value_or(true));
    BOOST_TEST(latest_version(schema_up_to(3)) == 3u);
    BOOST_TEST(latest_version(Schema{}) == 0u);
}

// The backup's time stamp is computed by hand.
BOOST_AUTO_TEST_CASE(utc_stamps_of_backups)
{
    using cm::store::detail::utc_stamp;
    BOOST_TEST(utc_stamp(0) == "19700101T000000Z");
    BOOST_TEST(utc_stamp(951'782'400) == "20000229T000000Z");   // a leap day of a century year
    BOOST_TEST(utc_stamp(1'709'251'199) == "20240229T235959Z"); // the last second of a leap day
    BOOST_TEST(utc_stamp(4'102'444'799) == "20991231T235959Z");
    BOOST_TEST(utc_stamp(-1) == "19691231T235959Z");
    BOOST_TEST(cm::store::detail::hex32(0x434D4155) == "0x434d4155");
    BOOST_TEST(cm::store::detail::hex32(7) == "0x00000007");
}

BOOST_AUTO_TEST_SUITE_END()
