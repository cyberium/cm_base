// SPDX-License-Identifier: MIT
#include <cm/store/Tables.h>

#include <cm/store/Database.h>

#include "TablesSql.h"
#include "Text.h"

#include <algorithm>
#include <set>
#include <utility>

namespace cm::store
{

namespace
{

// Longest text a MySQL index can hold: 3072 bytes, 4 per utf8mb4 character.
constexpr std::uint32_t max_indexed_text = 768;
constexpr std::uint32_t max_indexed_blob = 3072;
constexpr std::size_t max_name = 63; // PostgreSQL cuts a longer one without a word; MySQL refuses more than 64

std::string name_of(std::string_view name)
{
    std::string out{"\""};
    for (char const c : name)
        out += c == '"' ? std::string{"\"\""} : std::string{c};
    return out + "\"";
}

std::string literal(std::string_view text)
{
    std::string out{"'"};
    for (char const c : text)
        out += c == '\'' ? std::string{"''"} : std::string{c};
    return out + "'";
}

std::string number(std::int64_t value)
{
    return std::to_string(value);
}

std::string number(double value)
{
    auto text = std::to_string(value);
    return text;
}

std::string join(std::vector<std::string> const& parts, std::string_view separator)
{
    std::string out;
    for (auto const& part : parts)
    {
        if (!out.empty())
            out += separator;
        out += part;
    }
    return out;
}

std::string names_of(std::vector<std::string> const& columns)
{
    std::vector<std::string> quoted;
    for (auto const& column : columns)
        quoted.push_back(name_of(column));
    return join(quoted, ", ");
}

// The conditions of a column's checks, in SQL every engine reads. `with_length`: also its length (where its type does not
// bound it: SQLite, and the blobs of PostgreSQL).
std::vector<std::string> conditions(Column const& column, bool with_length)
{
    std::vector<std::string> out;
    auto const name = name_of(column.name);
    if (column.min && column.max)
        out.push_back(detail::concat(name, " BETWEEN ", number(*column.min), " AND ", number(*column.max)));
    else if (column.min)
        out.push_back(detail::concat(name, " >= ", number(*column.min)));
    if (!column.allowed.empty())
    {
        std::vector<std::string> values;
        for (auto const& value : column.allowed)
            values.push_back(literal(value));
        out.push_back(detail::concat(name, " IN (", join(values, ", "), ")"));
    }
    if (column.is_not_empty)
        out.push_back(detail::concat(name, " <> ''"));
    if (column.length > 0 && (column.is_exact_length || with_length))
        out.push_back(detail::concat("LENGTH(", name, ")", column.is_exact_length ? " = " : " <= ",
            std::to_string(column.length)));
    return out;
}

// SQLite: a table whose key is not one integer column (that one is the rowid) is WITHOUT ROWID; one without a key keeps
// its rowid.
bool without_rowid(Table const& table)
{
    if (!table.key.empty())
        return true;
    auto const key = std::ranges::find_if(table.columns, &Column::is_primary_key);
    return key != table.columns.end() && key->type != ColumnType::integer;
}

std::string default_sql(Column const& column, bool mysql_expression)
{
    if (!column.default_)
        return {};
    std::string value;
    if (auto const* integer = std::get_if<std::int64_t>(&*column.default_))
        value = number(*integer);
    else if (auto const* real = std::get_if<double>(&*column.default_))
        value = number(*real);
    else
        value = literal(std::get<std::string>(*column.default_));
    // MySQL: a TEXT or BLOB takes an expression only.
    return mysql_expression ? detail::concat(" DEFAULT (", value, ")") : detail::concat(" DEFAULT ", value);
}

// --- SQLite ---

std::string sqlite_column(Column const& column)
{
    static constexpr std::string_view types[] = {"INTEGER", "REAL", "TEXT", "BLOB"};
    auto out = detail::concat(name_of(column.name), " ", types[static_cast<int>(column.type)]);
    if (column.is_primary_key)
        out += column.is_auto_increment ? " PRIMARY KEY AUTOINCREMENT" : " PRIMARY KEY";
    if (!column.is_nullable)
        out += " NOT NULL";
    out += default_sql(column, false);
    if (column.is_unique)
        out += " UNIQUE";
    if (auto const checks = conditions(column, true); !checks.empty())
        out += detail::concat(" CHECK (", join(checks, " AND "), ")");
    if (column.reference)
    {
        out += detail::concat(" REFERENCES ", name_of(column.reference->table), " (", name_of(column.reference->column), ")");
        if (column.reference->on_delete == OnDelete::cascade)
            out += " ON DELETE CASCADE";
        else if (column.reference->on_delete == OnDelete::set_null)
            out += " ON DELETE SET NULL";
    }
    return out;
}

std::string sqlite_table(Table const& table, std::string_view name)
{
    std::vector<std::string> parts;
    for (auto const& column : table.columns)
        parts.push_back(sqlite_column(column));
    if (!table.key.empty())
        parts.push_back(detail::concat("PRIMARY KEY (", names_of(table.key), ")"));
    for (auto const& check : table.checks)
        parts.push_back(detail::concat("CHECK (", check, ")"));
    return detail::concat("CREATE TABLE ", name_of(name), " (\n    ", join(parts, ",\n    "), "\n) STRICT",
        without_rowid(table) ? ", WITHOUT ROWID" : "");
}

// --- MySQL ---

std::string mysql_type(Column const& column)
{
    switch (column.type)
    {
    case ColumnType::integer: return "BIGINT";
    case ColumnType::real: return "DOUBLE";
    case ColumnType::text: return column.length > 0 ? detail::concat("VARCHAR(", std::to_string(column.length), ")") : "LONGTEXT";
    case ColumnType::blob: return column.length > 0 ? detail::concat("VARBINARY(", std::to_string(column.length), ")") : "LONGBLOB";
    }
    return "BIGINT";
}

bool mysql_long(Column const& column)
{
    return (column.type == ColumnType::text || column.type == ColumnType::blob) && column.length == 0;
}

// --- PostgreSQL ---

// A blob's default: its bytes in hexadecimal (a backslash would mean something else).
std::string bytea_literal(std::string_view bytes)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out{"'\\x"};
    for (char const c : bytes)
    {
        auto const byte = static_cast<unsigned char>(c);
        out += digits[byte >> 4U];
        out += digits[byte & 0xFU];
    }
    return out + "'";
}

} // namespace

namespace detail
{

std::string postgresql_type(Column const& column)
{
    switch (column.type)
    {
    case ColumnType::integer: return "BIGINT";
    case ColumnType::real: return "DOUBLE PRECISION";
    case ColumnType::text: return column.length > 0 ? concat("VARCHAR(", std::to_string(column.length), ")") : "TEXT";
    case ColumnType::blob: return "BYTEA";
    }
    return "BIGINT";
}

std::string postgresql_default(Column const& column)
{
    if (!column.default_)
        return {};
    if (auto const* bytes = std::get_if<std::string>(&*column.default_); bytes != nullptr && column.type == ColumnType::blob)
        return bytea_literal(*bytes);
    return default_sql(column, false).substr(std::string_view{" DEFAULT "}.size());
}

std::string postgresql_column(Column const& column)
{
    auto out = concat(name_of(column.name), " ", postgresql_type(column), column.is_nullable ? " NULL" : " NOT NULL");
    if (auto const value = postgresql_default(column); !value.empty())
        out += concat(" DEFAULT ", value);
    if (column.is_auto_increment)
        out += " GENERATED BY DEFAULT AS IDENTITY"; // by default: an import gives ids (Database::continue_ids)
    return out;
}

std::string key_name(Table const& table)
{
    return concat("pk_", table.name);
}

std::string mysql_column(Column const& column)
{
    auto out = detail::concat(name_of(column.name), " ", mysql_type(column), column.is_nullable ? " NULL" : " NOT NULL");
    out += default_sql(column, mysql_long(column));
    if (column.is_auto_increment)
        out += " AUTO_INCREMENT";
    return out;
}

std::vector<NamedConstraint> named_constraints(Engine engine, Table const& table)
{
    std::vector<NamedConstraint> out;
    for (auto const& column : table.columns)
    {
        if (column.is_unique)
            out.push_back({NamedConstraint::Kind::unique, concat("uq_", table.name, "_", column.name),
                concat("UNIQUE (", name_of(column.name), ")")});
        // VARCHAR(n) bounds a text: no length check there. MySQL refuses a check on an AUTO_INCREMENT column.
        bool const with_length = engine == Engine::postgresql && column.type == ColumnType::blob;
        if (auto const checks = conditions(column, with_length); !checks.empty() && !column.is_auto_increment)
            out.push_back({NamedConstraint::Kind::check, concat("ck_", table.name, "_", column.name),
                concat("CHECK (", join(checks, " AND "), ")")});
    }
    for (std::size_t i = 0; i < table.checks.size(); ++i)
        out.push_back({NamedConstraint::Kind::check, concat("ck_", table.name, "_", std::to_string(i + 1)),
            concat("CHECK (", table.checks[i], ")")});
    for (auto const& column : table.columns)
    {
        if (!column.reference)
            continue;
        auto definition = concat("FOREIGN KEY (", name_of(column.name), ") REFERENCES ", name_of(column.reference->table),
            " (", name_of(column.reference->column), ")");
        if (column.reference->on_delete == OnDelete::cascade)
            definition += " ON DELETE CASCADE";
        else if (column.reference->on_delete == OnDelete::set_null)
            definition += " ON DELETE SET NULL";
        out.push_back({NamedConstraint::Kind::foreign_key, concat("fk_", table.name, "_", column.name), std::move(definition)});
    }
    return out;
}

std::string key_columns(Table const& table)
{
    if (!table.key.empty())
        return names_of(table.key);
    for (auto const& column : table.columns)
        if (column.is_primary_key)
            return name_of(column.name);
    return {};
}

std::string sqlite_create(Table const& table, std::string_view name)
{
    return sqlite_table(table, name);
}

std::string sqlite_column_sql(Column const& column)
{
    return sqlite_column(column);
}

std::string sql_name(std::string_view name)
{
    return name_of(name);
}

} // namespace detail

// --- Column ----------------------------------------------------------------------------------------------------

Column::Column(std::string column_name, ColumnType column_type, std::uint32_t column_length)
    : name(std::move(column_name)), type(column_type), length(column_length)
{
}

Column& Column::nullable()
{
    is_nullable = true;
    return *this;
}

Column& Column::default_value(std::int64_t value)
{
    default_ = value;
    return *this;
}

Column& Column::default_value(double value)
{
    default_ = value;
    return *this;
}

Column& Column::default_value(std::string_view text)
{
    default_ = std::string{text};
    return *this;
}

Column& Column::between(std::int64_t low, std::int64_t high)
{
    min = low;
    max = high;
    return *this;
}

Column& Column::at_least(std::int64_t low)
{
    min = low;
    max.reset();
    return *this;
}

Column& Column::one_of(std::initializer_list<std::string_view> texts)
{
    allowed.assign(texts.begin(), texts.end());
    return *this;
}

Column& Column::not_empty()
{
    is_not_empty = true;
    return *this;
}

Column& Column::exact_length()
{
    is_exact_length = true;
    return *this;
}

Column& Column::unique()
{
    is_unique = true;
    return *this;
}

Column& Column::primary_key()
{
    is_primary_key = true;
    return *this;
}

Column& Column::auto_increment()
{
    is_primary_key = true;
    is_auto_increment = true;
    return *this;
}

Column& Column::references(std::string table_name, std::string column_name, OnDelete on_delete)
{
    reference = Reference{std::move(table_name), std::move(column_name), on_delete};
    return *this;
}

Column integer(std::string name)
{
    return Column{std::move(name), ColumnType::integer};
}

Column real(std::string name)
{
    return Column{std::move(name), ColumnType::real};
}

Column text(std::string name, std::uint32_t max_length)
{
    return Column{std::move(name), ColumnType::text, max_length};
}

Column blob(std::string name, std::uint32_t max_size)
{
    return Column{std::move(name), ColumnType::blob, max_size};
}

// --- Table, Index, Model -------------------------------------------------------------------------------------------

Table& Table::primary_key(std::initializer_list<std::string_view> names)
{
    key.assign(names.begin(), names.end());
    return *this;
}

Table& Table::check(std::string sql)
{
    checks.push_back(std::move(sql));
    return *this;
}

Column const* Table::column(std::string_view wanted) const noexcept
{
    auto const found = std::ranges::find(columns, wanted, &Column::name);
    return found != columns.end() ? &*found : nullptr;
}

Table table(std::string name, std::vector<Column> columns)
{
    return Table{std::move(name), std::move(columns), {}, {}};
}

Index index(std::string name, std::string table_name, std::initializer_list<std::string_view> columns)
{
    return Index{std::move(name), std::move(table_name), {columns.begin(), columns.end()}, false};
}

Index unique_index(std::string name, std::string table_name, std::initializer_list<std::string_view> columns)
{
    return Index{std::move(name), std::move(table_name), {columns.begin(), columns.end()}, true};
}

Table const* Model::table(std::string_view wanted) const noexcept
{
    auto const found = std::ranges::find(tables, wanted, &Table::name);
    return found != tables.end() ? &*found : nullptr;
}

Index const* Model::index(std::string_view wanted) const noexcept
{
    auto const found = std::ranges::find(indexes, wanted, &Index::name);
    return found != indexes.end() ? &*found : nullptr;
}

// --- Operations ------------------------------------------------------------------------------------------------

Operation create_table(Table table)
{
    return CreateTable{std::move(table)};
}

Operation drop_table(std::string table)
{
    return DropTable{std::move(table)};
}

Operation rename_table(std::string from, std::string to)
{
    return RenameTable{std::move(from), std::move(to)};
}

Operation add_column(std::string table, Column column)
{
    return AddColumn{std::move(table), std::move(column)};
}

Operation change_table(Table table)
{
    return ChangeTable{std::move(table), {}, ChangeTable::Shortcut::none, {}};
}

// The shortcuts carry their change; the model gives the table it applies to.
Operation change_column(std::string table, Column column)
{
    ChangeTable change;
    change.table.name = std::move(table);
    change.table.columns.push_back(std::move(column));
    change.shortcut = ChangeTable::Shortcut::change_column;
    return change;
}

Operation drop_column(std::string table, std::string column)
{
    ChangeTable change;
    change.table.name = std::move(table);
    change.shortcut = ChangeTable::Shortcut::drop_column;
    change.column = std::move(column);
    return change;
}

Operation rename_column(std::string table, std::string from, std::string to)
{
    ChangeTable change;
    change.table.name = std::move(table);
    change.shortcut = ChangeTable::Shortcut::rename_column;
    change.renamed.emplace_back(std::move(to), std::move(from));
    return change;
}

Operation create_index(Index index)
{
    return CreateIndex{std::move(index)};
}

Operation drop_index(std::string name)
{
    return DropIndex{std::move(name)};
}

Operation step(StepFunction run)
{
    return Step{std::move(run)};
}

Operation sql(std::string sqlite, std::string mysql, std::string postgresql)
{
    return RawSql{std::move(sqlite), std::move(mysql), std::move(postgresql)};
}

namespace detail
{

// A shortcut (change_column, drop_column, rename_column) made into the whole table as it becomes.
cm::expected<ChangeTable, std::string> resolve(Model const& model, ChangeTable const& change)
{
    using Shortcut = ChangeTable::Shortcut;
    if (change.shortcut == Shortcut::none)
        return change;
    auto const* table = model.table(change.table.name);
    if (table == nullptr)
        return cm::unexpected(concat("no table ", change.table.name));
    ChangeTable out{*table, {}, Shortcut::none, {}};
    auto const column_named = [&](std::string_view name) -> cm::expected<std::vector<Column>::iterator, std::string> {
        auto found = std::ranges::find(out.table.columns, name, &Column::name);
        if (found == out.table.columns.end())
            return cm::unexpected(concat("no column ", name, " in ", table->name));
        return found;
    };
    switch (change.shortcut)
    {
    case Shortcut::change_column:
    {
        auto const found = column_named(change.table.columns.at(0).name);
        if (!found)
            return cm::unexpected(found.error());
        **found = change.table.columns.at(0);
        break;
    }
    case Shortcut::drop_column:
    {
        auto const found = column_named(change.column);
        if (!found)
            return cm::unexpected(found.error());
        out.table.columns.erase(*found);
        break;
    }
    case Shortcut::rename_column:
    {
        auto const& [to, from] = change.renamed.at(0);
        auto const found = column_named(from);
        if (!found)
            return cm::unexpected(found.error());
        (*found)->name = to;
        for (auto& key : out.table.key)
            if (key == from)
                key = to;
        out.renamed.emplace_back(to, from);
        break;
    }
    case Shortcut::none:
        break;
    }
    return out;
}

} // namespace detail

// --- SQL -------------------------------------------------------------------------------------------------------

std::string create_table_sql(Engine engine, Table const& table)
{
    if (engine == Engine::sqlite)
        return sqlite_table(table, table.name);
    bool const mysql = engine == Engine::mysql;
    std::vector<std::string> parts;
    for (auto const& column : table.columns)
        parts.push_back(mysql ? detail::mysql_column(column) : detail::postgresql_column(column));
    if (auto const key = detail::key_columns(table); !key.empty())
        parts.push_back(detail::concat(mysql ? "" : detail::concat("CONSTRAINT ", name_of(detail::key_name(table)), " "),
            "PRIMARY KEY (", key, ")"));
    for (auto const& constraint : detail::named_constraints(engine, table))
        parts.push_back(detail::concat("CONSTRAINT ", name_of(constraint.name), " ", constraint.definition));
    return detail::concat("CREATE TABLE ", name_of(table.name), " (\n    ", join(parts, ",\n    "),
        mysql ? "\n) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin" : "\n)");
}

std::string create_index_sql(Engine, Index const& index)
{
    return detail::concat("CREATE ", index.unique ? "UNIQUE " : "", "INDEX ", name_of(index.name), " ON ",
        name_of(index.table), " (", names_of(index.columns), ")");
}

std::string create_sql(Engine engine, Model const& model)
{
    std::string out;
    for (auto const& table : model.tables)
        out += create_table_sql(engine, table) + ";\n";
    for (auto const& index : model.indexes)
        out += create_index_sql(engine, index) + ";\n";
    return out;
}

// --- The model -------------------------------------------------------------------------------------------------

namespace
{

bool reserved(std::string_view name)
{
    return name.empty() || name == "schema_version" || name.starts_with("backup_v") || name.starts_with("_new_") ||
           name.starts_with("sqlite_");
}

cm::expected<void, std::string> check_column(Model const& model, Table const& table, Column const& column)
{
    auto const where = detail::concat(table.name, ".", column.name);
    auto const fail = [&](std::string_view why) { return cm::unexpected(detail::concat(where, ": ", why)); };
    if (column.name.empty())
        return fail("a column needs a name");
    if (column.is_auto_increment && column.type != ColumnType::integer)
        return fail("auto_increment is for an integer");
    if (column.is_auto_increment && (column.min || column.max))
        return fail("no range on an auto_increment column (MySQL refuses a check there)");
    if ((column.min || column.max) && column.type != ColumnType::integer)
        return fail("between and at_least are for integers");
    if (!column.allowed.empty() && column.type != ColumnType::text)
        return fail("one_of is for texts");
    if (column.is_not_empty && column.type != ColumnType::text && column.type != ColumnType::blob)
        return fail("not_empty is for texts and blobs");
    if (column.is_exact_length && column.length == 0)
        return fail("exact_length needs a length");
    if (column.is_primary_key && column.is_nullable)
        return fail("a primary key cannot be null");
    bool const indexed = column.is_primary_key || column.is_unique;
    if (indexed && column.type == ColumnType::text && (column.length == 0 || column.length > max_indexed_text))
        return fail(detail::concat("a key or unique text needs a length of 1 to ", std::to_string(max_indexed_text)));
    if (indexed && column.type == ColumnType::blob && (column.length == 0 || column.length > max_indexed_blob))
        return fail(detail::concat("a key or unique blob needs a length of 1 to ", std::to_string(max_indexed_blob)));
    if (column.default_)
    {
        bool const integral = std::holds_alternative<std::int64_t>(*column.default_);
        bool const floating = std::holds_alternative<double>(*column.default_);
        bool const textual = std::holds_alternative<std::string>(*column.default_);
        if ((column.type == ColumnType::integer && !integral) || (column.type == ColumnType::real && !floating && !integral) ||
            ((column.type == ColumnType::text || column.type == ColumnType::blob) && !textual))
            return fail("its default is not of its type");
    }
    if (column.reference)
    {
        auto const& reference = *column.reference;
        Table const* target = reference.table == table.name ? &table : model.table(reference.table);
        if (target == nullptr)
            return fail(detail::concat("it refers to ", reference.table, ", which does not exist"));
        auto const* to = target->column(reference.column);
        if (to == nullptr)
            return fail(detail::concat("it refers to ", reference.table, ".", reference.column, ", which does not exist"));
        bool const keyed = to->is_primary_key || to->is_unique ||
                           (target->key.size() == 1 && target->key.front() == reference.column);
        if (!keyed)
            return fail(detail::concat("it refers to ", reference.table, ".", reference.column, ", which is no key"));
        if (to->type != column.type)
            return fail("it refers to a column of another type");
        if (reference.on_delete == OnDelete::set_null && !column.is_nullable)
            return fail("ON DELETE SET NULL needs a nullable column");
    }
    for (auto const* prefix : {"ck_", "uq_", "fk_"})
        if (std::string{prefix}.size() + table.name.size() + 1 + column.name.size() > max_name)
            return fail("the name of its constraint would be longer than 63 characters");
    return {};
}

cm::expected<void, std::string> check_table(Model const& model, Table const& table)
{
    if (reserved(table.name))
        return cm::unexpected(detail::concat("the table name '", table.name, "' is reserved"));
    if (detail::key_name(table).size() > max_name)
        return cm::unexpected(detail::concat(table.name, ": the name of a table has 60 characters at most"));
    if (table.columns.empty())
        return cm::unexpected(detail::concat(table.name, ": a table needs columns"));
    std::set<std::string, std::less<>> seen;
    int keys = 0;
    for (auto const& column : table.columns)
    {
        if (!seen.insert(column.name).second)
            return cm::unexpected(detail::concat(table.name, ": two columns ", column.name));
        if (column.is_primary_key)
            ++keys;
        if (auto const checked = check_column(model, table, column); !checked)
            return checked;
    }
    if (keys > 1 || (keys == 1 && !table.key.empty()))
        return cm::unexpected(detail::concat(table.name, ": one primary key (several columns: Table::primary_key)"));
    for (auto const& name : table.key)
    {
        auto const* column = table.column(name);
        if (column == nullptr)
            return cm::unexpected(detail::concat(table.name, ": its key names ", name, ", which is not a column"));
        if (column->is_nullable)
            return cm::unexpected(detail::concat(table.name, ".", name, ": a primary key cannot be null"));
        if (column->type == ColumnType::text && (column->length == 0 || column->length > max_indexed_text))
            return cm::unexpected(detail::concat(table.name, ".", name, ": a key text needs a length"));
        if (column->type == ColumnType::blob && (column->length == 0 || column->length > max_indexed_blob))
            return cm::unexpected(detail::concat(table.name, ".", name, ": a key blob needs a length"));
    }
    return {};
}

cm::expected<void, std::string> check_index(Model const& model, Index const& index)
{
    // PostgreSQL: a table and an index cannot share a name.
    if (index.name.empty() || model.index(index.name) != nullptr || model.table(index.name) != nullptr)
        return cm::unexpected(detail::concat("index '", index.name, "': no name, or the name is taken"));
    if (index.name.size() > max_name)
        return cm::unexpected(detail::concat("index ", index.name, ": a name has 63 characters at most"));
    auto const* table = model.table(index.table);
    if (table == nullptr)
        return cm::unexpected(detail::concat("index ", index.name, ": no table ", index.table));
    if (index.columns.empty())
        return cm::unexpected(detail::concat("index ", index.name, ": no column"));
    for (auto const& name : index.columns)
    {
        auto const* column = table->column(name);
        if (column == nullptr)
            return cm::unexpected(detail::concat("index ", index.name, ": no column ", name, " in ", index.table));
        if (column->type == ColumnType::text && (column->length == 0 || column->length > max_indexed_text))
            return cm::unexpected(detail::concat("index ", index.name, ": ", name, " needs a length (MySQL)"));
        if (column->type == ColumnType::blob && (column->length == 0 || column->length > max_indexed_blob))
            return cm::unexpected(detail::concat("index ", index.name, ": ", name, " needs a length (MySQL)"));
    }
    return {};
}

// Whether another table refers to `table` (`column`: to that column only).
std::optional<std::string> referred_by(Model const& model, std::string_view table, std::string_view column = {})
{
    for (auto const& other : model.tables)
    {
        if (other.name == table)
            continue;
        for (auto const& candidate : other.columns)
            if (candidate.reference && candidate.reference->table == table &&
                (column.empty() || candidate.reference->column == column))
                return detail::concat(other.name, ".", candidate.name);
    }
    return std::nullopt;
}

cm::expected<void, std::string> change_model(Model& model, ChangeTable const& requested)
{
    auto resolved = detail::resolve(model, requested);
    if (!resolved)
        return cm::unexpected(resolved.error());
    auto const& change = *resolved;
    auto const found = std::ranges::find(model.tables, change.table.name, &Table::name);
    if (found == model.tables.end())
        return cm::unexpected(detail::concat("no table ", change.table.name, " to change"));
    Table const& before = *found;
    auto const old_name = [&](std::string const& now) {
        for (auto const& [to, from] : change.renamed)
            if (to == now)
                return from;
        return now;
    };
    // Kept columns keep their order; new ones come after them, with a value for the rows already there.
    std::size_t last_kept = 0;
    bool seen_new = false;
    std::set<std::string, std::less<>> kept;
    for (auto const& column : change.table.columns)
    {
        auto const from = old_name(column.name);
        auto const* old = before.column(from);
        if (old == nullptr)
        {
            if (from != column.name)
                return cm::unexpected(detail::concat(before.name, ": no column ", from, " to rename"));
            seen_new = true;
            if (!column.is_nullable && !column.default_)
                return cm::unexpected(detail::concat(before.name, ".", column.name,
                    ": a new column needs a default or to be nullable (the rows already there need a value)"));
            continue;
        }
        if (seen_new)
            return cm::unexpected(detail::concat(before.name, ": new columns go after the kept ones (", column.name, ")"));
        auto const position = static_cast<std::size_t>(old - before.columns.data());
        if (!kept.empty() && position < last_kept)
            return cm::unexpected(detail::concat(before.name, ": kept columns keep their order (", column.name, ")"));
        last_kept = position;
        kept.insert(from);
        if (old->is_auto_increment != column.is_auto_increment)
            return cm::unexpected(detail::concat(before.name, ".", column.name,
                ": auto_increment cannot change (make a new table and copy the rows in a step)"));
    }
    for (auto const& column : before.columns)
    {
        if (kept.contains(column.name))
            continue;
        if (auto const user = referred_by(model, before.name, column.name))
            return cm::unexpected(detail::concat(before.name, ".", column.name, ": cannot go, ", *user, " refers to it"));
        for (auto const& index : model.indexes)
            if (index.table == before.name && std::ranges::find(index.columns, column.name) != index.columns.end())
                return cm::unexpected(detail::concat(before.name, ".", column.name, ": cannot go, index ", index.name,
                    " uses it (drop the index first)"));
    }
    bool const was_auto = std::ranges::any_of(before.columns, &Column::is_auto_increment);
    if (was_auto && detail::key_columns(before) != detail::key_columns(change.table) && change.renamed.empty())
        return cm::unexpected(detail::concat(before.name, ": the key of an auto_increment table cannot change"));
    if (auto const checked = check_table(model, change.table); !checked)
        return checked;
    // Indexes and references follow renamed columns.
    for (auto const& [to, from] : change.renamed)
    {
        for (auto& index : model.indexes)
            if (index.table == before.name)
                std::ranges::replace(index.columns, from, to);
        for (auto& other : model.tables)
            for (auto& column : other.columns)
                if (column.reference && column.reference->table == before.name && column.reference->column == from)
                    column.reference->column = to;
    }
    *found = change.table;
    return {};
}

} // namespace

cm::expected<void, std::string> apply_to_model(Model& model, Operation const& operation)
{
    return std::visit(
        [&](auto const& op) -> cm::expected<void, std::string> {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, CreateTable>)
            {
                if (model.table(op.table.name) != nullptr)
                    return cm::unexpected(detail::concat("table ", op.table.name, " exists already"));
                if (auto const checked = check_table(model, op.table); !checked)
                    return checked;
                model.tables.push_back(op.table);
            }
            else if constexpr (std::is_same_v<T, DropTable>)
            {
                auto const found = std::ranges::find(model.tables, op.table, &Table::name);
                if (found == model.tables.end())
                    return cm::unexpected(detail::concat("no table ", op.table, " to drop"));
                if (auto const user = referred_by(model, op.table))
                    return cm::unexpected(detail::concat("table ", op.table, " cannot go, ", *user, " refers to it"));
                model.tables.erase(found);
                std::erase_if(model.indexes, [&](Index const& index) { return index.table == op.table; });
            }
            else if constexpr (std::is_same_v<T, RenameTable>)
            {
                auto const found = std::ranges::find(model.tables, op.from, &Table::name);
                if (found == model.tables.end())
                    return cm::unexpected(detail::concat("no table ", op.from, " to rename"));
                if (model.table(op.to) != nullptr || reserved(op.to))
                    return cm::unexpected(detail::concat("table ", op.to, " exists already, or is reserved"));
                found->name = op.to;
                for (auto& table : model.tables)
                    for (auto& column : table.columns)
                        if (column.reference && column.reference->table == op.from)
                            column.reference->table = op.to;
                for (auto& index : model.indexes)
                    if (index.table == op.from)
                        index.table = op.to;
                if (auto const checked = check_table(model, *found); !checked)
                    return checked;
            }
            else if constexpr (std::is_same_v<T, AddColumn>)
            {
                auto const found = std::ranges::find(model.tables, op.table, &Table::name);
                if (found == model.tables.end())
                    return cm::unexpected(detail::concat("no table ", op.table, " to add ", op.column.name, " to"));
                if (found->column(op.column.name) != nullptr)
                    return cm::unexpected(detail::concat(op.table, ".", op.column.name, " exists already"));
                if (op.column.is_primary_key)
                    return cm::unexpected(detail::concat(op.table, ".", op.column.name, ": a key is not added (change_table)"));
                if (!op.column.is_nullable && !op.column.default_)
                    return cm::unexpected(detail::concat(op.table, ".", op.column.name,
                        ": a new column needs a default or to be nullable (the rows already there need a value)"));
                auto changed = *found;
                changed.columns.push_back(op.column);
                if (auto const checked = check_table(model, changed); !checked)
                    return checked;
                *found = std::move(changed);
            }
            else if constexpr (std::is_same_v<T, ChangeTable>)
                return change_model(model, op);
            else if constexpr (std::is_same_v<T, CreateIndex>)
            {
                if (auto const checked = check_index(model, op.index); !checked)
                    return checked;
                model.indexes.push_back(op.index);
            }
            else if constexpr (std::is_same_v<T, DropIndex>)
            {
                auto const found = std::ranges::find(model.indexes, op.name, &Index::name);
                if (found == model.indexes.end())
                    return cm::unexpected(detail::concat("no index ", op.name, " to drop"));
                model.indexes.erase(found);
            }
            return {};
        },
        operation);
}

} // namespace cm::store
