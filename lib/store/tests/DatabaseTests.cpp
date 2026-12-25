// SPDX-License-Identifier: MIT
// Opening, statements, bound values, transactions, backups.
#define BOOST_TEST_MODULE cm_store_lib
#include <boost/test/included/unit_test.hpp>

#include "TempDir.h"

#include <cm/store/Database.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace cm::store;
using cm::store::test::TempDir;

namespace
{

Database memory()
{
    auto db = Database::open_in_memory();
    BOOST_REQUIRE(db.has_value());
    return std::move(*db);
}

enum class Colour : std::uint8_t
{
    red = 1,
    blue = 7,
};

} // namespace

BOOST_AUTO_TEST_SUITE(database)

BOOST_AUTO_TEST_CASE(file_database_uses_wal_and_foreign_keys)
{
    TempDir dir;
    auto db = Database::open(dir / "a.db");
    BOOST_REQUIRE(db.has_value());
    BOOST_TEST(db->path() == dir / "a.db");

    auto mode = db->query("PRAGMA journal_mode");
    BOOST_REQUIRE(mode.has_value());
    BOOST_REQUIRE(mode->next().value_or(false));
    BOOST_TEST(mode->text(0) == "wal");
    BOOST_TEST(db->scalar_int64("PRAGMA foreign_keys")->value_or(0) == 1);
}

#ifndef _WIN32
BOOST_AUTO_TEST_CASE(new_file_is_private)
{
    TempDir dir;
    auto const file = dir / "secret.db";
    auto db = Database::open(file);
    BOOST_REQUIRE(db.has_value());
    BOOST_REQUIRE(db->execute_script("CREATE TABLE t (x INTEGER)").has_value());
    auto const perms = std::filesystem::status(file).permissions();
    using std::filesystem::perms;
    BOOST_TEST(((perms & (perms::group_all | perms::others_all)) == perms::none));
    BOOST_TEST(((perms & perms::owner_read) != perms::none));
}
#endif

BOOST_AUTO_TEST_CASE(missing_file_without_create_fails)
{
    TempDir dir;
    auto const db = Database::open(dir / "absent.db", OpenOptions{.create = false});
    BOOST_REQUIRE(!db.has_value());
    BOOST_TEST(static_cast<int>(db.error().kind) == static_cast<int>(ErrorKind::cannot_open));
}

BOOST_AUTO_TEST_CASE(file_that_is_not_a_database_is_refused)
{
    TempDir dir;
    auto const file = dir / "text.db";
    {
        std::ofstream out{file};
        out << "This is not a SQLite database, but it is long enough to have a header of sorts.\n";
    }
    auto const db = Database::open(file);
    BOOST_REQUIRE(!db.has_value());
    BOOST_TEST(static_cast<int>(db.error().kind) == static_cast<int>(ErrorKind::not_our_database));
}

BOOST_AUTO_TEST_CASE(values_round_trip)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (i INTEGER, r REAL, s TEXT, b BLOB, n INTEGER)").has_value());

    std::array<std::uint8_t, 4> const blob{0x00, 0xFF, 0x10, 0x00};
    std::string const text = "it's \"quoted\"; DROP TABLE t; --";
    std::optional<std::int64_t> const none;
    auto const inserted = db.exec(
        "INSERT INTO t (i, r, s, b, n) VALUES (?1, ?2, ?3, ?4, ?5)", std::int64_t{-5'000'000'000}, 2.5, text, blob, none);
    BOOST_REQUIRE(inserted.has_value());
    BOOST_TEST(*inserted == 1);
    BOOST_TEST(db.last_insert_id() == 1);

    auto row = db.query("SELECT i, r, s, b, n FROM t");
    BOOST_REQUIRE(row.has_value());
    BOOST_REQUIRE(row->next().value_or(false));
    BOOST_TEST(row->column_count() == 5);
    BOOST_TEST(row->int64(0) == -5'000'000'000);
    BOOST_TEST(row->real(1) == 2.5);
    BOOST_TEST(row->text(2) == text);
    auto const read_blob = row->fixed_blob<4>(3);
    BOOST_REQUIRE(read_blob.has_value());
    BOOST_TEST(*read_blob == blob);
    BOOST_TEST(!row->fixed_blob<3>(3).has_value());
    BOOST_TEST(row->is_null(4));
    BOOST_TEST(!row->optional_int64(4).has_value());
    BOOST_TEST(!row->next().value_or(true));

    // The text was a value, not SQL: the table is still there.
    BOOST_TEST(db.table_exists("t").value_or(false));
}

BOOST_AUTO_TEST_CASE(empty_text_and_blob_are_not_null)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (s TEXT NOT NULL, b BLOB NOT NULL)").has_value());
    std::string_view const empty_view;
    std::vector<std::uint8_t> const empty_blob;
    BOOST_REQUIRE(db.exec("INSERT INTO t VALUES (?1, ?2)", empty_view, empty_blob).has_value());
    auto row = db.query("SELECT s, b, typeof(s), typeof(b) FROM t");
    BOOST_REQUIRE(row.has_value());
    BOOST_REQUIRE(row->next().value_or(false));
    BOOST_TEST(row->text(0).empty());
    BOOST_TEST(row->blob(1).empty());
    BOOST_TEST(row->text(2) == "text");
    BOOST_TEST(row->text(3) == "blob");
}

BOOST_AUTO_TEST_CASE(other_bindable_types)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (a, b, c, d, e, f)").has_value());
    std::optional<std::uint32_t> const some{42};
    std::uint32_t const big = 0xFFFF'FFFF;
    BOOST_REQUIRE(db.exec("INSERT INTO t VALUES (?1, ?2, ?3, ?4, ?5, ?6)", true, Colour::blue, some, big, "literal",
                        std::nullopt)
                      .has_value());
    auto row = db.query("SELECT a, b, c, d, e, f FROM t");
    BOOST_REQUIRE(row.has_value());
    BOOST_REQUIRE(row->next().value_or(false));
    BOOST_TEST(row->int64(0) == 1);
    BOOST_TEST(row->int64(1) == 7);
    BOOST_TEST(row->int64(2) == 42);
    BOOST_TEST(row->int64(3) == 0xFFFF'FFFF);
    BOOST_TEST(row->text(4) == "literal");
    BOOST_TEST(row->is_null(5));
}

BOOST_AUTO_TEST_CASE(statement_is_reusable)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (x INTEGER)").has_value());
    auto insert = db.prepare("INSERT INTO t VALUES (?1)");
    BOOST_REQUIRE(insert.has_value());
    for (std::int64_t i = 1; i <= 3; ++i)
    {
        BOOST_REQUIRE(insert->bind_all(i).has_value());
        BOOST_REQUIRE(insert->run().has_value());
        insert->reset();
    }
    BOOST_TEST(db.scalar_int64("SELECT sum(x) FROM t")->value_or(0) == 6);
}

BOOST_AUTO_TEST_CASE(errors_are_reported)
{
    auto db = memory();
    auto const missing = db.prepare("SELECT * FROM nowhere");
    BOOST_REQUIRE(!missing.has_value());
    BOOST_TEST(static_cast<int>(missing.error().kind) == static_cast<int>(ErrorKind::sql));
    BOOST_TEST(missing.error().message.find("nowhere") != std::string::npos);
    BOOST_TEST(!describe(missing.error()).empty());

    // Two statements in one prepare are refused rather than half run.
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (x INTEGER PRIMARY KEY, y TEXT NOT NULL CHECK (y <> ''))")
                      .has_value());
    BOOST_TEST(!db.prepare("SELECT 1; SELECT 2").has_value());
    BOOST_TEST(db.prepare("SELECT 1;  ").has_value());

    // Double-quoted strings are refused (a typo would otherwise become a string).
    BOOST_TEST(!db.prepare("SELECT * FROM t WHERE y = \"abc\"").has_value());

    auto const duplicate = db.exec("INSERT INTO t VALUES (1, 'a'), (1, 'b')");
    BOOST_REQUIRE(!duplicate.has_value());
    BOOST_TEST(static_cast<int>(duplicate.error().kind) == static_cast<int>(ErrorKind::constraint));
    auto const check = db.exec("INSERT INTO t VALUES (2, '')");
    BOOST_REQUIRE(!check.has_value());
    BOOST_TEST(static_cast<int>(check.error().kind) == static_cast<int>(ErrorKind::constraint));

    // Too many parameters for the statement.
    BOOST_TEST(!db.exec("INSERT INTO t VALUES (?1, ?2)", 3, "c", 4).has_value());
}

BOOST_AUTO_TEST_CASE(foreign_keys_are_enforced)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script(R"sql(
        CREATE TABLE parent (id INTEGER PRIMARY KEY);
        CREATE TABLE child (parent_id INTEGER NOT NULL REFERENCES parent(id));
    )sql")
                      .has_value());
    auto const orphan = db.exec("INSERT INTO child VALUES (9)");
    BOOST_REQUIRE(!orphan.has_value());
    BOOST_TEST(static_cast<int>(orphan.error().kind) == static_cast<int>(ErrorKind::constraint));
}

BOOST_AUTO_TEST_CASE(transactions_commit_and_roll_back)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (x INTEGER)").has_value());
    {
        auto tx = db.begin();
        BOOST_REQUIRE(tx.has_value());
        BOOST_TEST(db.in_transaction());
        BOOST_TEST(!db.begin().has_value()); // no nesting
        BOOST_REQUIRE(db.exec("INSERT INTO t VALUES (1)").has_value());
        BOOST_REQUIRE(tx->commit().has_value());
        BOOST_TEST(!tx->commit().has_value());
    }
    {
        auto tx = db.begin();
        BOOST_REQUIRE(tx.has_value());
        BOOST_REQUIRE(db.exec("INSERT INTO t VALUES (2)").has_value());
        // Destroyed without commit: rolled back.
    }
    BOOST_TEST(!db.in_transaction());
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM t")->value_or(-1) == 1);

    auto const failed = db.transaction([&]() -> cm::expected<void, Error> {
        if (auto const inserted = db.exec("INSERT INTO t VALUES (3)"); !inserted)
            return cm::unexpected(inserted.error());
        return cm::unexpected(Error{ErrorKind::sql, 0, "give up"});
    });
    BOOST_TEST(!failed.has_value());
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM t")->value_or(-1) == 1);

    auto const value = db.transaction([&]() -> cm::expected<int, Error> {
        if (auto const inserted = db.exec("INSERT INTO t VALUES (4)"); !inserted)
            return cm::unexpected(inserted.error());
        return 7;
    });
    BOOST_REQUIRE(value.has_value());
    BOOST_TEST(*value == 7);
    BOOST_TEST(db.scalar_int64("SELECT count(*) FROM t")->value_or(-1) == 2);
}

BOOST_AUTO_TEST_CASE(two_connections_share_the_file)
{
    TempDir dir;
    auto writer = Database::open(dir / "shared.db");
    BOOST_REQUIRE(writer.has_value());
    BOOST_REQUIRE(writer->execute_script("CREATE TABLE t (x INTEGER)").has_value());
    auto reader = Database::open(dir / "shared.db", OpenOptions{.busy_timeout = std::chrono::milliseconds{50}});
    BOOST_REQUIRE(reader.has_value());

    auto tx = writer->begin();
    BOOST_REQUIRE(tx.has_value());
    BOOST_REQUIRE(writer->exec("INSERT INTO t VALUES (1)").has_value());
    // WAL: the reader is not blocked and does not see the open transaction...
    BOOST_TEST(reader->scalar_int64("SELECT count(*) FROM t")->value_or(-1) == 0);
    // ...and a second writer waits, then gives up as busy.
    auto const blocked = reader->begin();
    BOOST_REQUIRE(!blocked.has_value());
    BOOST_TEST(static_cast<int>(blocked.error().kind) == static_cast<int>(ErrorKind::busy));
    BOOST_REQUIRE(tx->commit().has_value());
    BOOST_TEST(reader->scalar_int64("SELECT count(*) FROM t")->value_or(-1) == 1);
}

BOOST_AUTO_TEST_CASE(backup_copies_the_database)
{
    TempDir dir;
    auto db = Database::open(dir / "main.db");
    BOOST_REQUIRE(db.has_value());
    BOOST_REQUIRE(db->execute_script("CREATE TABLE t (x INTEGER); INSERT INTO t VALUES (5);").has_value());
    BOOST_REQUIRE(db->backup_to(dir / "copy.db").has_value());
    auto const again = db->backup_to(dir / "copy.db");
    BOOST_REQUIRE(!again.has_value());
    BOOST_TEST(static_cast<int>(again.error().kind) == static_cast<int>(ErrorKind::backup_failed));

    auto copy = Database::open(dir / "copy.db");
    BOOST_REQUIRE(copy.has_value());
    BOOST_TEST(copy->scalar_int64("SELECT x FROM t")->value_or(0) == 5);
}

BOOST_AUTO_TEST_CASE(moved_database_keeps_working)
{
    auto db = memory();
    BOOST_REQUIRE(db.execute_script("CREATE TABLE t (x INTEGER)").has_value());
    Database moved = std::move(db);
    BOOST_REQUIRE(moved.exec("INSERT INTO t VALUES (1)").has_value());
    auto other = memory();
    other = std::move(moved);
    BOOST_TEST(other.scalar_int64("SELECT count(*) FROM t")->value_or(0) == 1);
}

BOOST_AUTO_TEST_SUITE_END()
