// SPDX-License-Identifier: MIT
#include <cm/store/Settings.h>


#include "Text.h"

#include <algorithm>
#include <charconv>
#include <set>
#include <string>

namespace cm::store
{

namespace
{

Error invalid(std::string_view key, std::string_view message)
{
    return Error{ErrorKind::invalid_setting, 0, detail::concat(key, ": ", message)};
}

bool equals_ignoring_case(std::string_view a, std::string_view b) noexcept
{
    return std::ranges::equal(a, b, [](char x, char y) {
        auto const lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        return lower(x) == lower(y);
    });
}

std::optional<std::int64_t> parse_integer(std::string_view text) noexcept
{
    std::int64_t value = 0;
    auto const* end = text.data() + text.size();
    auto const [ptr, ec] = std::from_chars(text.data(), end, value); // NOLINT(bugprone-suspicious-stringview-data-usage)
    if (text.empty() || ec != std::errc{} || ptr != end)
        return std::nullopt;
    return value;
}

std::optional<bool> parse_boolean(std::string_view text) noexcept
{
    for (std::string_view const word : {"true", "1", "yes", "on"})
    {
        if (equals_ignoring_case(text, word))
            return true;
    }
    for (std::string_view const word : {"false", "0", "no", "off"})
    {
        if (equals_ignoring_case(text, word))
            return false;
    }
    return std::nullopt;
}

} // namespace

std::string_view to_string(SettingType type) noexcept
{
    switch (type)
    {
    case SettingType::integer:
        return "integer";
    case SettingType::boolean:
        return "boolean";
    case SettingType::text:
        return "text";
    }
    return "unknown";
}

cm::expected<std::string, Error> normalise_setting(SettingDef const& def, std::string_view value)
{
    switch (def.type)
    {
    case SettingType::integer:
    {
        auto const number = parse_integer(value);
        if (!number)
            return cm::unexpected(invalid(def.key, detail::concat("'", value, "' is not an integer")));
        if (*number < def.min || *number > def.max)
            return cm::unexpected(
                invalid(def.key, detail::concat(std::to_string(*number), " is outside ", std::to_string(def.min), "..",
                                       std::to_string(def.max))));
        return std::to_string(*number);
    }
    case SettingType::boolean:
    {
        auto const flag = parse_boolean(value);
        if (!flag)
            return cm::unexpected(invalid(def.key, detail::concat("'", value, "' is not true or false")));
        return std::string{*flag ? "true" : "false"};
    }
    case SettingType::text:
    {
        if (!def.choices.empty() && std::ranges::find(def.choices, value) == def.choices.end())
        {
            std::string allowed;
            for (auto const choice : def.choices)
                allowed += detail::concat(allowed.empty() ? "" : ", ", choice);
            return cm::unexpected(invalid(def.key, detail::concat("'", value, "' is not one of: ", allowed)));
        }
        if (value.find('\0') != std::string_view::npos)
            return cm::unexpected(invalid(def.key, "the value contains a NUL character"));
        return std::string{value};
    }
    }
    return cm::unexpected(invalid(def.key, "unknown type"));
}

cm::expected<Settings, Error> Settings::load(Database& db, std::span<const SettingDef> defs)
{
    Settings settings{defs};
    std::set<std::string_view> keys;
    for (auto const& def : defs)
    {
        if (!keys.insert(def.key).second)
            return cm::unexpected(invalid(def.key, "defined twice"));
        if (auto const checked = normalise_setting(def, def.default_value); !checked || *checked != def.default_value)
            return cm::unexpected(invalid(def.key, "its default does not fit its own definition"));
    }

    auto rows = db.query("SELECT setting_key, value, updated_at FROM setting ORDER BY setting_key");
    if (!rows)
        return cm::unexpected(std::move(rows).error());
    while (true)
    {
        auto const row = rows->next();
        if (!row)
            return cm::unexpected(row.error());
        if (!*row)
            break;
        auto key = rows->text(0);
        auto value = rows->text(1);
        auto const* def = settings.find(key);
        if (def == nullptr)
        {
            settings.m_unknown.push_back(key);
            continue;
        }
        auto normalised = normalise_setting(*def, value);
        if (!normalised)
            return cm::unexpected(
                invalid(def->key, detail::concat("stored value refused: ", normalised.error().message)));
        settings.m_stored.insert_or_assign(std::move(key), Stored{std::move(*normalised), rows->int64(2)});
    }
    return settings;
}

SettingDef const* Settings::find(std::string_view key) const noexcept
{
    auto const it = std::ranges::find(m_defs, key, &SettingDef::key);
    return it == m_defs.end() ? nullptr : &*it;
}

std::string_view Settings::value_of(SettingDef const& def) const noexcept
{
    auto const* known = find(def.key);
    if (known == nullptr || known->type != def.type)
        return def.default_value;
    auto const it = m_stored.find(def.key);
    return it == m_stored.end() ? known->default_value : std::string_view{it->second.value};
}

std::int64_t Settings::integer(SettingDef const& def) const
{
    if (auto const value = parse_integer(value_of(def)))
        return *value;
    return parse_integer(def.default_value).value_or(0);
}

bool Settings::boolean(SettingDef const& def) const
{
    if (auto const value = parse_boolean(value_of(def)))
        return *value;
    return parse_boolean(def.default_value).value_or(false);
}

std::string Settings::text(SettingDef const& def) const
{
    return std::string{value_of(def)};
}

std::vector<Settings::Entry> Settings::entries() const
{
    std::vector<Entry> out;
    out.reserve(m_defs.size());
    for (auto const& def : m_defs)
    {
        Entry entry{&def, std::string{def.default_value}, true, std::nullopt};
        if (auto const it = m_stored.find(def.key); it != m_stored.end())
        {
            entry.value = it->second.value;
            entry.is_default = false;
            entry.updated_at = it->second.updated_at;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

cm::expected<Settings::Change, Error> Settings::write(
    Database& db, std::string_view key, std::optional<std::string_view> value, std::int64_t now) const
{
    auto const* def = find(key);
    if (def == nullptr)
        return cm::unexpected(invalid(key, "unknown setting"));
    Change change{std::string{def->key}, std::nullopt, now};
    if (!value)
    {
        if (auto const deleted = db.exec("DELETE FROM setting WHERE setting_key = ?", def->key); !deleted)
            return cm::unexpected(deleted.error());
        return change;
    }
    auto normalised = normalise_setting(*def, *value);
    if (!normalised)
        return cm::unexpected(normalised.error());
    if (auto const written = db.upsert("setting", "setting_key", "value, updated_at", def->key, *normalised, now); !written)
        return cm::unexpected(written.error());
    change.value = std::move(*normalised);
    return change;
}

void Settings::apply(Change change)
{
    if (change.value)
        m_stored.insert_or_assign(std::move(change.key), Stored{std::move(*change.value), change.at});
    else
        m_stored.erase(change.key);
}

cm::expected<void, Error> Settings::set(Database& db, std::string_view key, std::string_view value, std::int64_t now)
{
    auto change = write(db, key, value, now);
    if (!change)
        return cm::unexpected(std::move(change).error());
    apply(std::move(*change));
    return {};
}

cm::expected<void, Error> Settings::reset(Database& db, std::string_view key)
{
    auto change = write(db, key, std::nullopt, 0);
    if (!change)
        return cm::unexpected(std::move(change).error());
    apply(std::move(*change));
    return {};
}

} // namespace cm::store
