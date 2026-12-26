// SPDX-License-Identifier: MIT
#include <cm/config/Settings.h>

#include "Database.h"
#include "Text.h"

#include <cm/paths/Paths.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <ostream>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace cm::config
{

namespace fs = std::filesystem;

struct Settings::Values
{
    std::vector<Entry> entries;                         // as they were read
    std::unordered_map<std::string, std::string> found; // by name in lower case, those of the environment included
};

namespace
{

bool is_there(fs::path const& file)
{
    std::error_code error;
    return fs::exists(file, error);
}

fs::path whole(fs::path const& file)
{
    std::error_code error;
    auto const out = fs::absolute(file, error);
    return error ? file : out.lexically_normal();
}

fs::path with_extension(fs::path file, char const* extension)
{
    return file.replace_extension(extension);
}

// The version of the settings. 0 when it is not a number, or absent.
long long number(std::string const& text)
{
    return std::strtoll(text.c_str(), nullptr, 10);
}

// server.db, "previous": server.previous.db
fs::path copy_name(fs::path const& database, std::string const& what)
{
    auto name = database.stem();
    name += "." + what;
    name += database.extension();
    return database.parent_path() / name;
}

std::optional<std::string> from_environment(std::string const& prefix, std::string_view name)
{
    if (prefix.empty())
        return std::nullopt;
    auto variable = prefix + std::string{name};
    std::ranges::replace(variable, '.', '_');
    auto const* const value = std::getenv(variable.c_str());
    return value != nullptr ? std::optional<std::string>{value} : std::nullopt;
}

std::vector<Entry> documented(std::string_view documentation)
{
    return parse(documentation).value_or(std::vector<Entry>{});
}

void remove_entry(std::vector<Entry>& entries, std::string_view name)
{
    std::erase_if(entries, [wanted = lower(name)](Entry const& entry) { return lower(entry.name) == wanted; });
}

// What the database keeps of a file: one value for each name, the last. Its version too, which says how old these settings are,
// and the names that are known and that it does not have.
std::vector<Entry> to_copy(std::vector<Entry> const& entries, std::vector<Entry> const& known)
{
    std::vector<Entry> out;
    for (auto const& entry : entries)
        if (find_entry(entries, entry.name) == &entry)
            out.push_back(entry);
    for (auto const& entry : known)
        if (find_entry(out, entry.name) == nullptr)
            out.push_back({entry.name, "", false, false});
    return out;
}

bool same(std::vector<Entry> const& a, std::vector<Entry> const& b)
{
    return std::ranges::equal(a, b, [](Entry const& x, Entry const& y) { return x.name == y.name && x.value == y.value && x.set == y.set; });
}

} // namespace

Settings::Settings() : m_values(std::make_shared<Values const>()) {}
Settings::~Settings() = default;

cm::expected<void, std::string> Settings::open(Options options)
{
    m_options = std::move(options);
    m_copy_error.clear();
    m_database.clear();
    m_origin = Origin::file;
    auto const given = cm::paths::find(m_options.file, m_options.beside);
    m_file = whole(given);
    if (m_options.documentation.empty())
        return read();

    if (!m_options.database.empty())
    {
        m_database = whole(m_options.database);
        return is_there(m_database) ? read() : make();
    }
    if (file_is_used())
    {
        m_database = with_extension(m_file, ".db");
        return read();
    }
    auto const program = cm::paths::executable_dir();
    m_database = whole(cm::paths::find(with_extension(m_options.file, ".db"), m_options.beside));
    if (auto const made_there = with_extension(program / m_options.file.filename(), ".db"); !m_options.asked && !is_there(m_database) && is_there(made_there))
        m_database = made_there; // by the end of this function, another time
    if (is_there(m_database))
    {
        m_file = with_extension(m_database, ".conf");
        return read();
    }
    if (m_options.asked) // most likely a mistake in its name
        return cm::unexpected("Could not find the configuration file " + m_file.string() + ", nor " + m_database.string() + ".");

    // Where the file is after an installation, else beside the program.
    auto const installed = (program / m_options.file).lexically_normal();
    std::error_code error;
    m_file = fs::is_directory(installed.parent_path(), error) ? installed : program / installed.filename();
    m_database = with_extension(m_file, ".db");
    return make();
}

bool Settings::file_is_used() const
{
    return m_options.database.empty() && is_there(m_file);
}

cm::expected<void, std::string> Settings::make()
{
    if (auto const written = database::write(m_database, documented(m_options.documentation), {}); !written)
        return cm::unexpected("There is no configuration, and " + m_database.string() + " cannot be made: " + written.error() + ".");
    auto done = read();
    if (done)
        m_origin = Origin::new_database;
    return done;
}

cm::expected<void, std::string> Settings::start(Options options, Ask const& ask)
{
    m_done.clear();
    auto opened = open(std::move(options));
    if (m_database.empty() || (!opened && (file_is_used() || !is_there(m_database))))
        return opened;

    auto const copy = find_copy();
    auto const back = "Go back to the settings of before the last update";
    auto const what = "\n\nWhat do you want to do?";
    if (!opened)
    {
        std::vector<std::string> choices{"Stop here, and change nothing", "Start again with the default settings"};
        if (!copy.empty())
            choices.emplace_back(back);
        auto const answer = ask(opened.error().substr(0, opened.error().find('\n')) + "\n\nWhatever you choose, the present file is kept." + what, choices, copy.empty() ? 0 : 2);
        if (answer == 0U || (!answer && copy.empty()))
            return opened;
        auto const done = answer == 1U ? reset() : restore();
        if (!done)
            return cm::unexpected(done.error());
        m_done = *done;
        return read();
    }
    if (m_later)
    {
        if (!copy.empty() && ask("These settings were last used by a newer version of this program:\n\n  " + m_database.string() + what,
                                 {"Keep them: what this version does not know is ignored", back}, 0) == 1U)
        {
            auto const done = restore();
            if (!done)
                return cm::unexpected(done.error());
            m_done = *done;
            return read();
        }
        // They are those of this version from now on.
        if (auto entries = database::read(m_database); entries)
        {
            auto const known = documented(m_options.documentation);
            remove_entry(*entries, m_options.version_name);
            entries->push_back(*find_entry(known, m_options.version_name));
            static_cast<void>(database::write(m_database, *entries, copy_name(m_database, "previous")));
        }
        return opened;
    }
    if (m_origin == Origin::file && m_copy_error.empty() && !database::was_asked(m_database, "file"))
    {
        auto const old_name = m_file.filename().string();
        auto const new_name = m_database.filename().string();
        auto const answer = ask("Your settings have a new place. They were copied, nothing is lost:\n\n  before:  " + m_file.string() + "\n  now:     " +
                                    m_database.string() + what,
            {"Use " + new_name + " from now on (recommended). " + old_name + " is renamed " + old_name + ".old", "Keep using " + old_name}, 1);
        database::set_asked(m_database, "file");
        if (answer == 0U)
        {
            auto const done = put_file_aside();
            m_done = done ? *done : done.error();
        }
    }
    return opened;
}

cm::expected<std::string, std::string> Settings::put_file_aside()
{
    if (m_database.empty() || !file_is_used())
        return cm::unexpected(std::string{"There is no configuration file in use."});
    if (auto const done = read(); !done) // what it has now is copied
        return cm::unexpected(done.error());
    if (!m_copy_error.empty())
        return cm::unexpected("The settings could not be copied in " + m_database.string() + ": " + m_copy_error + ".");
    auto kept = m_file;
    kept += ".old";
    for (int i = 2; is_there(kept); ++i)
    {
        kept = m_file;
        kept += ".old" + std::to_string(i);
    }
    std::error_code error;
    fs::rename(m_file, kept, error);
    if (error)
        return cm::unexpected(m_file.string() + " cannot be renamed: " + error.message() + ". It is still used first.");
    auto out = m_database.string() + " is used from now on. The old file is kept: " + kept.string() + ".";
    if (auto const done = read(); !done)
        return cm::unexpected(done.error());
    return out;
}

cm::expected<void, std::string> Settings::reload()
{
    m_done.clear();
    return read();
}

cm::expected<void, std::string> Settings::read()
{
    auto values = std::make_shared<Values>();
    auto const known = documented(m_options.documentation);
    m_added.clear();
    m_saved.clear();
    m_later = false;
    auto const from_file = m_database.empty() || file_is_used();
    if (from_file)
    {
        std::ifstream in{m_file, std::ios::binary};
        std::string const text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        if (!in.is_open() || in.bad())
            return cm::unexpected("Could not read the configuration file " + m_file.string() + ".");
        auto entries = parse(text);
        if (!entries)
            return cm::unexpected("In the configuration file " + m_file.string() + ", line " + std::to_string(entries.error()) + " has no \"=\".");
        values->entries = std::move(*entries);

        m_copy_error.clear();
        if (!m_database.empty())
        {
            auto const copy = to_copy(values->entries, known);
            auto const before = is_there(m_database) ? database::read(m_database) : cm::unexpected(std::string{});
            if (!before || !same(*before, copy))
                if (auto const written = database::write(m_database, copy, copy_name(m_database, "previous")); !written)
                    m_copy_error = written.error();
        }
    }
    else
    {
        auto entries = database::read(m_database);
        if (!entries)
            return cm::unexpected("The settings of " + m_database.string() + " cannot be used: " + entries.error() + ".\n" +
                                  "The option --reset begins again with the default values.");
        values->entries = std::move(*entries);
        // Those of a later program than the one that wrote the database: with their documented values, as in a new one.
        for (auto const& entry : known)
            if (find_entry(values->entries, entry.name) == nullptr)
            {
                values->entries.push_back(entry);
                m_added.push_back(entry.name);
            }
        auto const* const version = m_options.version_name.empty() ? nullptr : find_entry(known, m_options.version_name);
        auto const* const old = version != nullptr ? find_entry(values->entries, version->name) : nullptr;
        m_later = old != nullptr && number(old->value) > number(version->value);
        if (auto const older = old != nullptr && number(old->value) < number(version->value); older || !m_added.empty())
        {
            if (older)
            {
                remove_entry(values->entries, version->name);
                values->entries.push_back(*version);
            }
            // Not written, they are still used, and added again another time.
            auto const saved = copy_name(m_database, "before-" + (version != nullptr ? version->value : std::string{"update"}));
            if (database::write(m_database, values->entries, saved))
                m_saved = saved;
        }
    }

    for (auto const& entry : values->entries)
        if (entry.set)
            values->found[lower(entry.name)] = from_environment(m_options.environment, entry.name).value_or(entry.value);
    m_origin = from_file ? Origin::file : Origin::database;
    std::lock_guard const lock{m_mutex};
    m_values = std::move(values);
    return {};
}

std::optional<std::string> Settings::find(std::string_view name) const
{
    auto const values = [this] {
        std::lock_guard const lock{m_mutex};
        return m_values;
    }();
    if (auto const found = values->found.find(lower(name)); found != values->found.end())
        return found->second;
    return from_environment(m_options.environment, name);
}

bool Settings::is_set(std::string_view name) const
{
    std::lock_guard const lock{m_mutex};
    return m_values->found.contains(lower(name));
}

std::string Settings::describe_origin() const
{
    std::string out = m_done.empty() ? "" : m_done + "\n";
    if (m_origin == Origin::new_database)
        return out + "There was no configuration: " + m_database.string() + " is made, with the default values.";
    if (m_origin == Origin::database)
    {
        out += "Using the configuration of " + m_database.string() + ".";
        for (auto const& name : m_added)
            out += "\nNew setting: " + name + " = " + find(name).value_or("");
        if (!m_saved.empty())
            out += "\nThe settings of before are kept in " + m_saved.string() + ".";
        return out;
    }
    out += "Using the configuration file " + m_file.string() + ".";
    if (!m_database.empty() && !m_copy_error.empty())
        out += "\nIts settings could not be copied in " + m_database.string() + ": " + m_copy_error + ".";
    return out;
}

std::string Settings::list(std::string_view part) const
{
    auto const values = [this] {
        std::lock_guard const lock{m_mutex};
        return m_values;
    }();
    auto const known = documented(m_options.documentation);
    auto const wanted = lower(part);
    // Those that are used, then those that could be.
    std::vector<Entry const*> chosen;
    auto const choose = [&](Entry const& entry) {
        auto const name = lower(entry.name);
        if (name.find(wanted) != std::string::npos && (m_options.version_name.empty() || name != lower(m_options.version_name)))
            chosen.push_back(&entry);
    };
    for (auto const& entry : values->entries)
        if (find_entry(values->entries, entry.name) == &entry)
            choose(entry);
    for (auto const& entry : known)
        if (find_entry(values->entries, entry.name) == nullptr)
            choose(entry);
    // A whole name is this setting, even when others have it inside theirs.
    if (auto const exact = std::ranges::find_if(chosen, [&](Entry const* entry) { return lower(entry->name) == wanted; }); exact != chosen.end())
        chosen = {*exact};
    if (chosen.empty())
        return "No setting has \"" + std::string{part} + "\" in its name.\n";

    std::string out;
    for (auto const* const entry : chosen)
        out += entry->name + (is_set(entry->name) ? " = " + entry->value : " (not set, the program chooses)") + "\n";
    if (chosen.size() == 1)
    {
        if (auto const* const documented_one = find_entry(known, chosen.front()->name))
            out += "    [default: " + (documented_one->value.empty() ? "\"\"" : documented_one->value) + "]\n";
        out += explain(m_options.documentation, chosen.front()->name);
    }
    return out;
}

std::string Settings::show() const
{
    auto const values = [this] {
        std::lock_guard const lock{m_mutex};
        return m_values;
    }();
    auto const known = documented(m_options.documentation);
    std::string out = describe_origin() + "\n";
    std::string changed;
    std::size_t same_count = 0;
    std::size_t left_count = 0;
    for (auto const& entry : values->entries)
    {
        if (lower(entry.name) == lower(m_options.version_name) || find_entry(values->entries, entry.name) != &entry)
            continue;
        if (!entry.set)
        {
            ++left_count;
            continue;
        }
        auto const value = find(entry.name).value_or(""); // that of the environment too: the one that is used
        if (auto const* const standard = find_entry(known, entry.name); standard != nullptr && standard->value == value)
            ++same_count;
        else
            changed += "  " + entry.name + " = " + (m_options.shown ? m_options.shown(entry.name, value) : value) + "\n";
    }
    out += changed.empty() ? "Every setting has its default value.\n" : "Settings that are not the default ones:\n" + changed;
    if (!changed.empty())
        out += "With their default value: " + std::to_string(same_count) + ".\n";
    if (left_count != 0)
        out += "Not set, the program chooses: " + std::to_string(left_count) + ".\n";
    return out;
}

cm::expected<std::string, std::string> Settings::change(std::string_view name, std::string_view value)
{
    if (m_database.empty() || file_is_used())
        return cm::unexpected(m_file.string() + " is used first.");
    name = trim(name);
    value = clean_value(value);
    if (name.empty())
        return cm::unexpected(std::string{"A setting has a name."});
    auto const known = documented(m_options.documentation);
    auto const* const entry = find_entry(known, name);
    if (entry != nullptr && !entry->quoted && is_number(entry->value) && !is_number(value))
        return cm::unexpected(entry->name + " is a number, " + entry->value + " by default.");
    auto const written_name = entry != nullptr ? entry->name : std::string{name};
    if (auto const done = database::set(m_database, written_name, value); !done)
        return cm::unexpected(m_database.string() + " cannot be changed: " + done.error() + ".");
    return written_name + " = " + std::string{value} + (entry != nullptr ? "" : "\nThis is not a known setting: check its name.");
}

fs::path Settings::find_copy() const
{
    auto const known = documented(m_options.documentation);
    auto const version_of = [&](std::vector<Entry> const& entries) {
        auto const* const entry = find_entry(entries, m_options.version_name);
        return entry != nullptr ? number(entry->value) : 0;
    };
    auto const begin = m_database.stem().string() + ".before-";
    fs::path best;
    std::pair<long long, fs::file_time_type> best_age;
    std::error_code error;
    for (fs::directory_iterator file{m_database.parent_path(), error}, end; !error && file != end; file.increment(error))
    {
        auto const& path = file->path();
        if (!path.filename().string().starts_with(begin) || path.extension() != m_database.extension())
            continue;
        auto const entries = database::read(path);
        if (!entries || version_of(*entries) > version_of(known))
            continue;
        std::error_code ignored;
        std::pair const age{version_of(*entries), fs::last_write_time(path, ignored)};
        if (best.empty() || age > best_age)
            best = path, best_age = age;
    }
    return best;
}

cm::expected<std::string, std::string> Settings::restore()
{
    if (m_database.empty() || file_is_used())
        return cm::unexpected(m_file.string() + " is used first.");
    auto const copy = find_copy();
    if (copy.empty())
        return cm::unexpected("There is no copy made before an update that this version can use beside " + m_database.string() + ".");
    auto const entries = database::read(copy);
    if (!entries)
        return cm::unexpected(copy.string() + " cannot be used: " + entries.error() + ".");
    if (auto const done = database::replace(m_database, *entries, copy_name(m_database, "previous")); !done)
        return cm::unexpected(m_database.string() + " cannot be changed: " + done.error() + ".");
    return "The settings of " + copy.string() + " are back. Those that were used are in " + copy_name(m_database, "previous").string() + ".";
}

cm::expected<std::string, std::string> Settings::reset()
{
    if (m_database.empty() || file_is_used())
        return cm::unexpected(m_file.string() + " is used first.");
    if (auto const done = database::replace(m_database, documented(m_options.documentation), copy_name(m_database, "previous")); !done)
        return cm::unexpected(m_database.string() + " cannot be changed: " + done.error() + ".");
    return m_database.string() + " has the default values now. The settings that were used are in " + copy_name(m_database, "previous").string() + ".";
}

bool Settings::run(std::span<std::string const> changes, std::string const* listed, std::ostream& out, Ask const& ask)
{
    bool good = true;
    if (!changes.empty() && !m_database.empty() && file_is_used())
    {
        auto const old_name = m_file.filename().string();
        auto const new_name = m_database.filename().string();
        auto const answer = ask("This program still uses " + m_file.string() + ".\nA change in " + new_name + " would have no effect.\n\nWhat do you want to do?",
            {"Use " + new_name + " from now on, and make this change. " + old_name + " is renamed " + old_name + ".old", "Cancel"}, 1);
        auto const done = answer == 0U ? put_file_aside() : cm::expected<std::string, std::string>{cm::unexpected(m_file.string() + " is used first: nothing is changed.")};
        out << (done ? *done : done.error()) << '\n';
        if (!done)
            return false;
    }
    for (std::string_view const wanted : changes)
    {
        auto const equals = wanted.find('=');
        auto const done = equals == std::string_view::npos ? cm::expected<std::string, std::string>{cm::unexpected(std::string{"Write it name=value."})}
                                                           : change(wanted.substr(0, equals), wanted.substr(equals + 1));
        out << (done ? *done : done.error()) << '\n';
        good = good && done.has_value();
    }
    if (!changes.empty())
        static_cast<void>(reload());
    if (listed != nullptr)
        out << list(*listed);
    return good;
}

} // namespace cm::config
