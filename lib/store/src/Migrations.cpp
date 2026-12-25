// SPDX-License-Identifier: MIT
#include <cm/store/Migrations.h>

#include "TablesSql.h"
#include "Text.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>
#include <system_error>

namespace cm::store
{

namespace
{

constexpr std::string_view schema_version_table = R"sql(
CREATE TABLE schema_version (
    id             INTEGER PRIMARY KEY CHECK (id = 1),
    version        INTEGER NOT NULL CHECK (version >= 1),
    binary_version TEXT NOT NULL,
    updated_at     INTEGER NOT NULL
) STRICT;
)sql";

constexpr std::string_view postgresql_version_table =
    "CREATE TABLE schema_version (id BIGINT NOT NULL PRIMARY KEY CHECK (id = 1), version BIGINT NOT NULL CHECK (version >= 1), "
    "application_id BIGINT NOT NULL, binary_version TEXT NOT NULL, updated_at BIGINT NOT NULL)";

cm::expected<std::uint32_t, Error> read_application_id(Database& db)
{
    auto const id = db.scalar_int64("PRAGMA application_id");
    if (!id)
        return cm::unexpected(id.error());
    return static_cast<std::uint32_t>(id->value_or(0));
}

cm::expected<bool, Error> has_tables(Database& db)
{
    auto const found = db.scalar_int64("SELECT 1 FROM sqlite_schema LIMIT 1");
    if (!found)
        return cm::unexpected(found.error());
    return found->has_value();
}

cm::expected<void, Error> check_list(Schema const& schema)
{
    if (schema.application_id == 0)
        return cm::unexpected(Error{ErrorKind::migration_failed, 0, "the schema has no application id"});
    std::uint32_t expected = 1;
    for (auto const& migration : schema.migrations)
    {
        if (migration.number != expected)
            return cm::unexpected(Error{ErrorKind::migration_failed, 0,
                detail::concat("migrations must be numbered 1, 2, 3...: found ", std::to_string(migration.number),
                    " where ", std::to_string(expected), " was expected")});
        ++expected;
    }
    if (auto const model = model_of(schema); !model)
        return cm::unexpected(Error{ErrorKind::migration_failed, 0,
            detail::concat("the migrations of this program are wrong: ", model.error())});
    return {};
}

// "<dir>/<stem>.backup-v<from>-<UTC time>.db", with a counter if that name is taken.
std::filesystem::path backup_path(std::filesystem::path const& file, std::uint32_t from, std::int64_t now)
{
    auto const base =
        detail::concat(file.stem().string(), ".backup-v", std::to_string(from), "-", detail::utc_stamp(now));
    auto candidate = file.parent_path() / (base + ".db");
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(candidate, ec) && n < 1000; ++n)
        candidate = file.parent_path() / detail::concat(base, "-", std::to_string(n), ".db");
    return candidate;
}

// Runs the operations of a migration, `model` following them (the structure before each operation).
cm::expected<void, Error> run_operations(Database& db, Migration const& migration, Model& model)
{
    for (auto const& operation : migration.operations)
    {
        if (auto const done = detail::execute(db, model, operation); !done)
            return done;
        if (auto const followed = apply_to_model(model, operation); !followed)
            return cm::unexpected(Error{ErrorKind::migration_failed, 0, followed.error()});
    }
    return {};
}

// The model after a migration that another program applied.
void follow(Migration const& migration, Model& model)
{
    for (auto const& operation : migration.operations)
        (void)apply_to_model(model, operation);
}

// Foreign keys are off while migrating on SQLite (tables may be rebuilt): all are checked before committing.
cm::expected<void, Error> check_foreign_keys(Database& db)
{
    auto check = db.query("PRAGMA foreign_key_check");
    if (!check)
        return cm::unexpected(std::move(check).error());
    auto const row = check->next();
    if (!row)
        return cm::unexpected(row.error());
    if (*row)
        return cm::unexpected(Error{ErrorKind::constraint, 0,
            detail::concat("a row of table ", check->text_view(0), " breaks a foreign key")});
    return {};
}

// One migration in its own write transaction (SQLite, PostgreSQL). False: another program applied it meanwhile (two
// starts on one file), so it is not applied twice.
cm::expected<bool, Error> apply(Database& db, Migration const& migration, std::uint32_t application_id,
    MigrationOptions const& options, Model& model)
{
    bool const postgresql = db.engine() == Engine::postgresql;
    auto const failed = [&migration](Error error) {
        error.message =
            detail::concat("migration ", std::to_string(migration.number), " (", migration.name, "): ", error.message);
        error.kind = ErrorKind::migration_failed;
        return cm::unexpected(std::move(error));
    };

    auto tx = db.begin();
    if (!tx)
        return failed(std::move(tx).error());
    // Read again under the write lock: the number read before may be old.
    auto const now_at = schema_version(db);
    if (!now_at)
        return failed(now_at.error());
    if (*now_at >= migration.number)
    {
        follow(migration, model);
        return false;
    }
    if (*now_at != migration.number - 1)
        return failed(Error{ErrorKind::migration_failed, 0,
            detail::concat("the database is at schema ", std::to_string(*now_at), ", not ",
                std::to_string(migration.number - 1))});
    if (migration.number == 1)
    {
        if (auto const created = db.execute_script(postgresql ? postgresql_version_table : schema_version_table); !created)
            return failed(created.error());
    }
    Model working = model;
    if (auto const done = run_operations(db, migration, working); !done)
        return failed(done.error());
    if (!postgresql)
        if (auto const checked = check_foreign_keys(db); !checked)
            return failed(checked.error());
    auto const recorded =
        postgresql ? db.upsert("schema_version", "id", "version, application_id, binary_version, updated_at", 1,
                         migration.number, application_id, options.binary_version, options.now)
                   : db.upsert("schema_version", "id", "version, binary_version, updated_at", 1, migration.number,
                         options.binary_version, options.now);
    if (!recorded)
        return failed(recorded.error());
    if (auto const committed = tx->commit(); !committed)
        return failed(committed.error());
    model = std::move(working);
    return true;
}

} // namespace

cm::expected<std::uint32_t, Error> schema_version(Database& db)
{
    auto const exists = db.table_exists("schema_version");
    if (!exists)
        return cm::unexpected(exists.error());
    if (!*exists)
        return 0u;
    auto const version = db.scalar_int64("SELECT version FROM schema_version WHERE id = 1");
    if (!version)
        return cm::unexpected(version.error());
    auto const number = version->value_or(0);
    if (number < 1 || number > 0xFFFF'FFFF)
        return cm::unexpected(Error{ErrorKind::not_our_database, 0, "schema_version holds no valid number"});
    return static_cast<std::uint32_t>(number);
}

std::uint32_t latest_version(Schema const& schema) noexcept
{
    return schema.migrations.empty() ? 0 : schema.migrations.back().number;
}

cm::expected<Model, std::string> model_of(Schema const& schema, std::optional<std::uint32_t> version)
{
    Model model;
    for (auto const& migration : schema.migrations)
    {
        if (version && migration.number > *version)
            break;
        for (std::size_t i = 0; i < migration.operations.size(); ++i)
            if (auto const done = apply_to_model(model, migration.operations[i]); !done)
                return cm::unexpected(detail::concat("migration ", std::to_string(migration.number), " (",
                    migration.name, "), operation ", std::to_string(i + 1), ": ", done.error()));
    }
    return model;
}

namespace
{

// --- MySQL ------------------------------------------------------------------------------------------------------
//
// MySQL commits each change of structure by itself: a migration that fails in the middle cannot be undone. So every
// table is first copied inside the database (backup_v<version>_<table>), and schema_version says that a migration is
// under way: a program that finds it so refuses to start, and names the copies.

constexpr std::string_view mysql_version_table =
    "CREATE TABLE schema_version (id INTEGER NOT NULL PRIMARY KEY, version BIGINT NOT NULL, "
    "migrating_to BIGINT NOT NULL DEFAULT 0, application_id BIGINT NOT NULL, binary_version VARCHAR(255) NOT NULL, "
    "updated_at BIGINT NOT NULL) ENGINE=InnoDB";

cm::expected<std::vector<std::string>, Error> mysql_tables(Database& db)
{
    std::vector<std::string> out;
    auto statement = db.query("SELECT table_name FROM information_schema.tables WHERE table_schema = DATABASE() "
                              "AND table_type = 'BASE TABLE' ORDER BY table_name");
    if (!statement)
        return cm::unexpected(std::move(statement).error());
    while (true)
    {
        auto const row = statement->next();
        if (!row)
            return cm::unexpected(row.error());
        if (!*row)
            return out;
        out.push_back(statement->text(0));
    }
}

cm::expected<void, Error> drop_tables(Database& db, std::vector<std::string> const& tables)
{
    if (auto const off = db.execute_script("SET FOREIGN_KEY_CHECKS = 0"); !off)
        return off;
    for (auto const& table : tables)
        if (auto const dropped = db.execute_script(detail::concat("DROP TABLE \"", table, "\"")); !dropped)
            return dropped;
    return db.execute_script("SET FOREIGN_KEY_CHECKS = 1");
}

cm::expected<void, Error> mysql_backup(Database& db, std::vector<std::string> const& tables, std::string const& prefix)
{
    // The copies of the migration before this one are not needed any more.
    for (auto const& table : tables)
        if (table.starts_with("backup_v"))
            if (auto const dropped = db.execute_script(detail::concat("DROP TABLE \"", table, "\"")); !dropped)
                return dropped;
    for (auto const& table : tables)
    {
        if (table.starts_with("backup_v"))
            continue;
        auto const copy = prefix + table;
        if (auto const made = db.execute_script(detail::concat("CREATE TABLE \"", copy, "\" LIKE \"", table, "\"")); !made)
            return made;
        if (auto const filled = db.exec(detail::concat("INSERT INTO \"", copy, "\" SELECT * FROM \"", table, "\"")); !filled)
            return cm::unexpected(filled.error());
    }
    return {};
}

cm::expected<MigrationReport, Error> migrate_mysql(
    Database& db, Schema const& schema, MigrationOptions const& options, std::uint32_t latest)
{
    auto const tables = mysql_tables(db);
    if (!tables)
        return cm::unexpected(tables.error());
    std::int64_t current = 0;
    if (std::find(tables->begin(), tables->end(), "schema_version") != tables->end())
    {
        auto row = db.query("SELECT version, migrating_to, application_id FROM schema_version WHERE id = 1");
        if (!row)
            return cm::unexpected(std::move(row).error());
        auto const found = row->next();
        if (!found)
            return cm::unexpected(found.error());
        if (!*found || row->int64(2) != static_cast<std::int64_t>(schema.application_id))
            return cm::unexpected(Error{ErrorKind::not_our_database, 0, "the database belongs to another program"});
        current = row->int64(0);
        if (auto const target = row->int64(1); target != 0 && current != 0)
            return cm::unexpected(Error{ErrorKind::migration_failed, 0,
                detail::concat("an update of the database to schema ", std::to_string(target),
                    " did not end: its tables as they were are in backup_v", std::to_string(current),
                    "_<table>. Put them back (or restore your own backup), then set schema_version.migrating_to to 0")});
    }
    else if (!tables->empty())
        return cm::unexpected(Error{ErrorKind::not_our_database, 0,
            "the database has tables but no schema_version: not created by this program"});
    if (current > static_cast<std::int64_t>(latest))
        return cm::unexpected(Error{ErrorKind::schema_too_new, 0,
            detail::concat("the database is at schema ", std::to_string(current), ", newer than this binary's ",
                std::to_string(latest), ": use a newer binary")});
    // The first start stopped before its end: there was nothing yet, it starts again.
    if (current == 0 && !tables->empty())
        if (auto const dropped = drop_tables(db, *tables); !dropped)
            return cm::unexpected(dropped.error());
    MigrationReport report{static_cast<std::uint32_t>(current), static_cast<std::uint32_t>(current), std::nullopt, {}};
    if (current == static_cast<std::int64_t>(latest))
        return report;

    if (current > 0 && options.backup)
    {
        report.backup_tables = detail::concat("backup_v", std::to_string(current), "_");
        if (auto const saved = mysql_backup(db, *tables, report.backup_tables); !saved)
            return cm::unexpected(Error{ErrorKind::backup_failed, saved.error().sqlite_code, saved.error().message});
    }
    if (current == 0)
    {
        if (auto const made = db.execute_script(mysql_version_table); !made)
            return cm::unexpected(made.error());
        if (auto const written = db.exec("INSERT INTO schema_version (id, version, application_id, binary_version, updated_at) "
                                         "VALUES (1, 0, ?, ?, ?)",
                schema.application_id, options.binary_version, options.now);
            !written)
            return cm::unexpected(written.error());
    }
    auto model = model_of(schema, static_cast<std::uint32_t>(current)).value_or(Model{});
    for (auto const& migration : schema.migrations)
    {
        if (static_cast<std::int64_t>(migration.number) <= current)
            continue;
        cm::expected<void, Error> result;
        if (auto const marked = db.exec("UPDATE schema_version SET migrating_to = ? WHERE id = 1", migration.number); !marked)
            result = cm::unexpected(marked.error());
        if (result)
            result = run_operations(db, migration, model);
        if (result)
            if (auto const done = db.exec("UPDATE schema_version SET version = ?, migrating_to = 0, binary_version = ?, "
                                          "updated_at = ? WHERE id = 1",
                    migration.number, options.binary_version, options.now);
                !done)
                result = cm::unexpected(done.error());
        if (!result)
            return cm::unexpected(Error{ErrorKind::migration_failed, result.error().sqlite_code,
                detail::concat("migration ", std::to_string(migration.number), " (", migration.name, "): ",
                    result.error().message)});
        report.to = migration.number;
    }
    return report;
}

// --- PostgreSQL ---------------------------------------------------------------------------------------------------

cm::expected<std::vector<std::string>, Error> postgresql_names(Database& db, std::string_view sql)
{
    std::vector<std::string> out;
    auto statement = db.query(sql);
    if (!statement)
        return cm::unexpected(std::move(statement).error());
    while (true)
    {
        auto const row = statement->next();
        if (!row)
            return cm::unexpected(row.error());
        if (!*row)
            return out;
        out.push_back(statement->text(0));
    }
}

// Copies the tables in a schema of their own; the copies of the migration before this one go. All or nothing.
cm::expected<void, Error> postgresql_backup(Database& db, std::vector<std::string> const& tables, std::string const& schema)
{
    return db.transaction([&]() -> cm::expected<void, Error> {
        auto const older = postgresql_names(db, "SELECT nspname FROM pg_namespace WHERE nspname ~ '^backup_v[0-9]+$'");
        if (!older)
            return cm::unexpected(older.error());
        for (auto const& name : *older)
            if (auto const dropped = db.execute_script(detail::concat("DROP SCHEMA \"", name, "\" CASCADE")); !dropped)
                return dropped;
        if (auto const made = db.execute_script(detail::concat("CREATE SCHEMA ", schema)); !made)
            return made;
        for (auto const& table : tables)
        {
            auto const name = detail::sql_name(table);
            if (auto const copied = db.execute_script(detail::concat("CREATE TABLE ", schema, ".", name, " AS TABLE ", name));
                !copied)
                return copied;
        }
        return {};
    });
}

cm::expected<MigrationReport, Error> migrate_postgresql(
    Database& db, Schema const& schema, MigrationOptions const& options, std::uint32_t latest)
{
    auto const tables = postgresql_names(db, "SELECT table_name FROM information_schema.tables WHERE table_schema = "
                                             "current_schema() AND table_type = 'BASE TABLE' ORDER BY table_name");
    if (!tables)
        return cm::unexpected(tables.error());
    auto const current = schema_version(db);
    if (!current)
        return cm::unexpected(current.error());
    if (*current > 0)
    {
        auto const owner = db.scalar_int64("SELECT application_id FROM schema_version WHERE id = 1");
        if (!owner)
            return cm::unexpected(owner.error());
        if (owner->value_or(0) != static_cast<std::int64_t>(schema.application_id))
            return cm::unexpected(Error{ErrorKind::not_our_database, 0, "the database belongs to another program"});
    }
    else if (!tables->empty())
        return cm::unexpected(Error{ErrorKind::not_our_database, 0,
            "the database has tables but no schema_version: not created by this program"});
    if (*current > latest)
        return cm::unexpected(Error{ErrorKind::schema_too_new, 0,
            detail::concat("the database is at schema ", std::to_string(*current), ", newer than this binary's ",
                std::to_string(latest), ": use a newer binary")});
    MigrationReport report{*current, *current, std::nullopt, {}};
    if (*current == latest)
        return report;
    if (*current > 0 && options.backup)
    {
        auto const place = detail::concat("backup_v", std::to_string(*current));
        if (auto const saved = postgresql_backup(db, *tables, place); !saved)
            return cm::unexpected(Error{ErrorKind::backup_failed, saved.error().sqlite_code, saved.error().message});
        report.backup_tables = place + ".";
    }
    auto model = model_of(schema, *current).value_or(Model{});
    for (auto const& migration : schema.migrations)
    {
        if (migration.number <= *current)
            continue;
        if (auto const applied = apply(db, migration, schema.application_id, options, model); !applied)
            return cm::unexpected(applied.error());
        report.to = migration.number;
    }
    return report;
}

} // namespace

cm::expected<MigrationReport, Error> migrate(Database& db, Schema const& schema, MigrationOptions const& options)
{
    if (auto const valid = check_list(schema); !valid)
        return cm::unexpected(valid.error());
    if (db.in_transaction())
        return cm::unexpected(Error{ErrorKind::sql, 0, "cannot migrate inside a transaction"});
    if (db.engine() != Engine::sqlite)
    {
        // Long work from the lock to its release: no time limit on a copy of a big table, and no connection made again
        // silently (the lock and FOREIGN_KEY_CHECKS belong to the session).
        struct LongWork
        {
            Database& db;
            explicit LongWork(Database& database) : db(database) { db.set_long_work(true); }
            LongWork(LongWork const&) = delete;
            LongWork& operator=(LongWork const&) = delete;
            ~LongWork() { db.set_long_work(false); }
        } const long_work{db};
        // One program at a time.
        auto const locked = db.lock("cm_migrate", std::chrono::seconds{30});
        if (!locked)
            return cm::unexpected(locked.error());
        if (!*locked)
            return cm::unexpected(Error{ErrorKind::busy, 0, "another program is updating this database"});
        auto report = db.engine() == Engine::mysql ? migrate_mysql(db, schema, options, latest_version(schema))
                                                   : migrate_postgresql(db, schema, options, latest_version(schema));
        db.unlock("cm_migrate");
        return report;
    }

    auto const application_id = read_application_id(db);
    if (!application_id)
        return cm::unexpected(application_id.error());
    auto const current = schema_version(db);
    if (!current)
        return cm::unexpected(current.error());
    auto const latest = latest_version(schema);
    MigrationReport report{*current, *current, std::nullopt, {}};

    if (*application_id != 0 && *application_id != schema.application_id)
        return cm::unexpected(Error{ErrorKind::not_our_database, 0,
            detail::concat("the database belongs to another program (application id ", detail::hex32(*application_id),
                ")")});
    if (*current == 0)
    {
        auto const tables = has_tables(db);
        if (!tables)
            return cm::unexpected(tables.error());
        if (*tables)
            return cm::unexpected(Error{ErrorKind::not_our_database, 0,
                "the database has tables but no schema_version: not created by this program"});
    }
    else if (*application_id == 0)
    {
        return cm::unexpected(Error{ErrorKind::not_our_database, 0, "the database has no application id"});
    }
    if (*current > latest)
        return cm::unexpected(Error{ErrorKind::schema_too_new, 0,
            detail::concat("the database is at schema ", std::to_string(*current), ", newer than this binary's ",
                std::to_string(latest), ": use a newer binary")});
    if (*current == latest)
        return report;

    if (*current > 0 && options.backup && !db.path().empty())
    {
        auto target = backup_path(db.path(), *current, options.now);
        if (auto const saved = db.backup_to(target); !saved)
            return cm::unexpected(saved.error());
        report.backup = std::move(target);
    }
    if (*current == 0)
    {
        // Marks the file as this program's. Written in the header, outside any transaction.
        auto const marked = db.execute_script(detail::concat("PRAGMA application_id = ",
            std::to_string(static_cast<std::int32_t>(schema.application_id))));
        if (!marked)
            return cm::unexpected(marked.error());
    }

    if (auto const off = db.execute_script("PRAGMA foreign_keys = OFF"); !off)
        return cm::unexpected(off.error());
    cm::expected<void, Error> result;
    auto model = model_of(schema, *current).value_or(Model{});
    for (auto const& migration : schema.migrations)
    {
        if (migration.number <= *current)
            continue;
        auto const applied = apply(db, migration, schema.application_id, options, model);
        if (!applied)
        {
            result = cm::unexpected(applied.error());
            break;
        }
        report.to = migration.number;
    }
    if (auto const on = db.execute_script("PRAGMA foreign_keys = ON"); !on && result)
        result = on;
    if (!result)
        return cm::unexpected(result.error());
    return report;
}

} // namespace cm::store
