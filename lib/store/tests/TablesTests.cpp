// SPDX-License-Identifier: MIT
// Tables described in C++: their SQL, the checks of the operations, and a history using every operation, run on each
// engine from every version: rows kept, ids never given twice, and the structure the same as a database made at once.
#include <boost/test/unit_test.hpp>

#include <cm/store/Database.h>
#include <cm/store/Migrations.h>
#include <cm/store/Tables.h>
#include <cm/test/Server.h>

#include <array>
#include <functional>
#include <list>
#include <set>
#include <string>
#include <vector>

using namespace cm::store;

namespace
{

template <Engine engine>
boost::test_tools::assertion_result has_server(boost::unit_test::test_unit_id)
{
    return !cm::test::server_url(engine).empty();
}

template <class T>
T must(cm::expected<T, Error> value)
{
    if (!value)
        BOOST_FAIL(describe(value.error()));
    return std::move(*value);
}

template <class T>
void ok(cm::expected<T, Error> const& done, std::string_view what)
{
    if (!done)
        BOOST_FAIL(std::string{what} + ": " + describe(done.error()));
}

constexpr std::uint32_t test_app = 0x54424C53; // "TBLS"

// Seven versions, every operation at least once.
Schema history()
{
    return Schema{test_app,
        {
            {1, "people, pets, links",
                {
                    create_table(table("people", {integer("id").auto_increment(), text("name", 32).unique().not_empty(),
                                                     integer("level").between(0, 3).default_value(0),
                                                     text("note").nullable()})),
                    create_table(table("pet", {integer("id").auto_increment(),
                                                  integer("owner").references("people", "id", OnDelete::cascade),
                                                  text("kind", 16).one_of({"cat", "dog"}).default_value("cat")})),
                    create_table(table("link", {integer("a").references("people", "id", OnDelete::cascade),
                                                   integer("b").references("people", "id", OnDelete::cascade)})
                                     .primary_key({"a", "b"})
                                     .check("a <> b")),
                    create_index(index("pet_by_owner", "pet", {"owner"})),
                }},
            {2, "scores and tags",
                {
                    add_column("people", integer("score").at_least(0).default_value(0)),
                    add_column("pet", blob("tag", 4).exact_length().nullable()),
                }},
            {3, "level 4, species",
                {
                    change_column("people", integer("level").between(0, 4).default_value(0)),
                    rename_column("pet", "kind", "species"),
                }},
            {4, "codes instead of notes",
                {
                    drop_column("people", "note"),
                    add_column("people", text("code", 8).unique().nullable()),
                }},
            {5, "pets are animals",
                {
                    rename_table("pet", "animal"),
                    create_index(index("animal_by_species", "animal", {"species"})),
                    drop_index("pet_by_owner"),
                }},
            {6, "weighted links",
                {
                    change_table(table("link", {integer("a").references("people", "id", OnDelete::cascade),
                                                   integer("b").references("people", "id", OnDelete::cascade),
                                                   integer("weight").between(1, 9).default_value(1)})
                                     .primary_key({"a", "b"})
                                     .check("a <> b")),
                }},
            {7, "no more links", {drop_table("link")}},
        }};
}

// Rows written at version `version`, with the names the tables had then.
void fill(Database& db, std::uint32_t version)
{
    if (version == 0)
        return;
    ok(db.exec("INSERT INTO people (name, level) VALUES ('ann', 2), ('bob', 3), ('gone', 1)"), "people");
    auto const pets = version >= 5 ? "animal" : "pet";
    auto const kind = version >= 3 ? "species" : "kind";
    ok(db.exec(std::string{"INSERT INTO "} + pets + " (owner, " + kind + ") SELECT id, 'dog' FROM people WHERE name = 'ann'"),
        "pets");
    if (version >= 2)
        ok(db.exec(std::string{"UPDATE "} + pets + " SET tag = ?1", std::array<std::uint8_t, 4>{1, 2, 3, 4}), "tag");
    if (version <= 6)
        ok(db.exec("INSERT INTO link (a, b) SELECT x.id, y.id FROM people x, people y WHERE x.name = 'ann' AND "
                     "y.name = 'bob'"),
            "link");
    // The highest id given goes: it is never given again.
    ok(db.exec("DELETE FROM people WHERE name = 'gone'"), "gone");
}

void check_rows(Database& db, std::uint32_t from)
{
    BOOST_TEST_CONTEXT("from version " << from)
    {
        if (from == 0)
        {
            BOOST_TEST(must(db.scalar_int64("SELECT COUNT(*) FROM people")).value() == 0);
            return;
        }
        BOOST_TEST(must(db.scalar_int64("SELECT COUNT(*) FROM people")).value() == 2);
        BOOST_TEST(must(db.scalar_int64("SELECT level FROM people WHERE name = 'bob'")).value() == 3);
        BOOST_TEST(must(db.scalar_int64("SELECT COUNT(*) FROM animal a JOIN people p ON p.id = a.owner WHERE "
                                        "p.name = 'ann' AND a.species = 'dog'"))
                       .value() == 1);
        if (from >= 2)
            BOOST_TEST(must(db.scalar_int64("SELECT LENGTH(tag) FROM animal")).value() == 4);
        // Ids: ann 1, bob 2, gone 3 (deleted): the next one is 4.
        ok(db.exec("INSERT INTO people (name, level) VALUES ('new', 4)"), "new");
        BOOST_TEST(must(db.scalar_int64("SELECT id FROM people WHERE name = 'new'")).value() == 4);
    }
}

// The lines found in one structure only ("- " expected, "+ " found): empty when they are the same.
std::string differences(std::string const& expected, std::string const& found)
{
    auto const lines = [](std::string const& text) {
        std::multiset<std::string> out;
        std::size_t start = 0;
        while (start < text.size())
        {
            auto const end = text.find('\n', start);
            out.insert(text.substr(start, end - start));
            start = end == std::string::npos ? text.size() : end + 1;
        }
        return out;
    };
    auto const want = lines(expected);
    auto const got = lines(found);
    std::string out;
    for (auto const& line : want)
        if (!got.contains(line))
            out += "- " + line + "\n";
    for (auto const& line : got)
        if (!want.contains(line))
            out += "+ " + line + "\n";
    return out;
}

// The same history on one engine: a database from every version, filled, then brought to the last one.
void every_version(std::function<Database()> const& make)
{
    auto const schema = history();
    auto const model = model_of(schema);
    BOOST_REQUIRE_MESSAGE(model.has_value(), (model ? "" : model.error()));
    MigrationOptions const options{"test", 1'800'000'000, true};

    auto made_at_once = make();
    ok(made_at_once.execute_script(create_sql(made_at_once.engine(), *model)), "create_sql");
    auto const expected = must(structure_of(made_at_once));
    BOOST_TEST(expected.find("animal") != std::string::npos);

    auto const latest = latest_version(schema);
    for (std::uint32_t from = 0; from <= latest; ++from)
    {
        auto db = make();
        if (from > 0)
        {
            Schema up_to = schema;
            up_to.migrations.resize(from);
            auto const reached = migrate(db, up_to, options);
            BOOST_REQUIRE_MESSAGE(reached.has_value(), "to " << from << ": " << (reached ? "" : describe(reached.error())));
        }
        fill(db, from);
        auto const report = migrate(db, schema, options);
        BOOST_REQUIRE_MESSAGE(report.has_value(), "from " << from << ": " << (report ? "" : describe(report.error())));
        BOOST_TEST(report->to == latest);
        BOOST_TEST_CONTEXT("from version " << from)
        {
            auto const different = differences(expected, must(structure_of(db)));
            BOOST_TEST(different.empty(), "made at once (-) and migrated (+) differ:\n" << different);
        }
        check_rows(db, from);
    }
}

} // namespace

BOOST_AUTO_TEST_SUITE(tables)

BOOST_AUTO_TEST_CASE(the_sql_of_each_engine)
{
    auto const people = table("people", {integer("id").auto_increment(), text("name", 32).unique().not_empty(),
                                            integer("level").between(0, 3).default_value(0), text("note").nullable(),
                                            blob("key", 32).exact_length()});
    auto const sqlite = create_table_sql(Engine::sqlite, people);
    BOOST_TEST(sqlite.find("\"id\" INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL") != std::string::npos, sqlite);
    BOOST_TEST(sqlite.find("\"name\" TEXT NOT NULL UNIQUE CHECK (\"name\" <> '' AND LENGTH(\"name\") <= 32)") !=
                   std::string::npos,
        sqlite);
    BOOST_TEST(sqlite.find("\"level\" INTEGER NOT NULL DEFAULT 0 CHECK (\"level\" BETWEEN 0 AND 3)") != std::string::npos,
        sqlite);
    BOOST_TEST(sqlite.find(") STRICT") != std::string::npos);
    BOOST_TEST(sqlite.find("WITHOUT ROWID") == std::string::npos); // an integer key: the rowid
    auto const mysql = create_table_sql(Engine::mysql, people);
    BOOST_TEST(mysql.find("\"id\" BIGINT NOT NULL AUTO_INCREMENT") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("\"name\" VARCHAR(32) NOT NULL") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("\"note\" LONGTEXT NULL") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("\"key\" VARBINARY(32) NOT NULL") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("CONSTRAINT \"uq_people_name\" UNIQUE (\"name\")") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("CONSTRAINT \"ck_people_level\" CHECK (\"level\" BETWEEN 0 AND 3)") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("CONSTRAINT \"ck_people_key\" CHECK (LENGTH(\"key\") = 32)") != std::string::npos, mysql);
    BOOST_TEST(mysql.find("ENGINE=InnoDB") != std::string::npos);
    auto const postgresql = create_table_sql(Engine::postgresql, people);
    BOOST_TEST(postgresql.find("\"id\" BIGINT NOT NULL GENERATED BY DEFAULT AS IDENTITY") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("\"name\" VARCHAR(32) NOT NULL") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("\"note\" TEXT NULL") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("\"key\" BYTEA NOT NULL") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("CONSTRAINT \"pk_people\" PRIMARY KEY (\"id\")") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("CONSTRAINT \"ck_people_key\" CHECK (LENGTH(\"key\") = 32)") != std::string::npos, postgresql);
    BOOST_TEST(postgresql.find("ENGINE") == std::string::npos);

    auto const pair = table("pair", {text("a", 8), text("b", 8)}).primary_key({"a", "b"});
    BOOST_TEST(create_table_sql(Engine::sqlite, pair).find("WITHOUT ROWID") != std::string::npos);
    BOOST_TEST(create_table_sql(Engine::mysql, pair).find("PRIMARY KEY (\"a\", \"b\")") != std::string::npos);
}

// Mistakes of the program are found before anything is done, with what is wrong.
BOOST_AUTO_TEST_CASE(operations_that_do_not_fit_are_refused)
{
    auto const refused = [](std::vector<Operation> operations, std::string_view says) {
        Schema schema{test_app, {{1, "base", {create_table(table("t", {integer("id").auto_increment(), text("name", 8),
                                                                   integer("x").nullable()})),
                                                 create_index(index("t_by_x", "t", {"x"}))}}}};
        schema.migrations.push_back({2, "wrong", std::move(operations)});
        auto const model = model_of(schema);
        BOOST_TEST_CONTEXT(says)
        {
            BOOST_REQUIRE(!model.has_value());
            BOOST_TEST(model.error().find(says) != std::string::npos, model.error());
            BOOST_TEST(model.error().find("migration 2") != std::string::npos, model.error());
        }
    };
    refused({add_column("nothing", integer("y").nullable())}, "no table nothing");
    refused({add_column("t", integer("y"))}, "needs a default or to be nullable");
    refused({add_column("t", integer("name").nullable())}, "exists already");
    refused({drop_column("t", "x")}, "index t_by_x uses it");
    refused({drop_column("t", "missing")}, "no column missing");
    refused({create_table(table("u", {text("k").primary_key()}))}, "needs a length");
    refused({create_table(table("u", {integer("id").auto_increment().between(1, 5)}))}, "no range on an auto_increment");
    refused({create_table(table("u", {integer("t_id").references("t", "name")}))}, "which is no key");
    refused({create_table(table("u", {integer("t_id").references("t", "id", OnDelete::set_null)}))}, "needs a nullable");
    refused({change_table(table("t", {integer("x").nullable(), integer("id").auto_increment(), text("name", 8)}))},
        "keep their order");
    refused({drop_table("t"), create_table(table("t", {integer("a")})), drop_table("nothing")}, "no table nothing");
    refused({create_table(table("backup_v1_t", {integer("a")}))}, "reserved");
    refused({create_index(index("t_by_x", "t", {"name"}))}, "taken");
}

BOOST_AUTO_TEST_CASE(every_operation_on_sqlite)
{
    every_version([] { return must(Database::open_in_memory()); });
}

// What SQLite does not do in place: a table with a column added by hand is not made again (it would lose it).
BOOST_AUTO_TEST_CASE(unknown_columns_are_not_lost)
{
    auto db = must(Database::open_in_memory());
    Schema schema = history();
    schema.migrations.resize(2);
    BOOST_REQUIRE(migrate(db, schema, MigrationOptions{"test", 1, false}).has_value());
    ok(db.execute_script("ALTER TABLE people ADD COLUMN by_hand INTEGER"), "by hand");
    auto const report = migrate(db, history(), MigrationOptions{"test", 1, false});
    BOOST_REQUIRE(!report.has_value());
    BOOST_TEST(report.error().message.find("by_hand") != std::string::npos, report.error().message);
    BOOST_TEST(schema_version(db).value_or(0) == 2u);
    BOOST_TEST(must(db.scalar_int64("SELECT COUNT(*) FROM pragma_table_info('people') WHERE name = 'by_hand'")).value() == 1);
}

BOOST_AUTO_TEST_CASE(every_operation_on_mysql, *boost::unit_test::precondition(has_server<Engine::mysql>))
{
    std::list<cm::test::ServerDatabase> places;
    every_version([&] { return must(Database::connect(places.emplace_back(Engine::mysql).options())); });
}

BOOST_AUTO_TEST_CASE(every_operation_on_postgresql, *boost::unit_test::precondition(has_server<Engine::postgresql>))
{
    std::list<cm::test::ServerDatabase> places;
    every_version([&] { return must(Database::connect(places.emplace_back(Engine::postgresql).options())); });
}

BOOST_AUTO_TEST_SUITE_END()
