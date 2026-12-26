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
    return parse(documentation).entries;
}

void remove_entry(std::vector<Entry>& entries, std::string_view name)
{
    std::erase_if(entries, [wanted = lower(name)](Entry const& entry) { return lower(entry.name) == wanted; });
}

// What the database keeps of a file: one value for each name, the last, and the names that are known and that it does not have.
// With all of them, it is up to date: its version is that of the documentation.
std::vector<Entry> to_copy(std::vector<Entry> const& entries, std::vector<Entry> const& known, std::string_view version_name)
{
    std::vector<Entry> out;
    for (auto const& entry : entries)
        if (find_entry(entries, entry.name) == &entry)
            out.push_back(entry);
    for (auto const& entry : known)
        if (find_entry(out, entry.name) == nullptr)
            out.push_back({entry.name, "", false, false});
    if (auto const* const version = version_name.empty() ? nullptr : find_entry(known, version_name))
    {
        remove_entry(out, version_name);
        out.push_back(*version);
    }
    return out;
}

// For the log: one line, not too long, and nothing that a terminal would obey.
std::string printable(std::string text)
{
    std::erase_if(text, [](char c) { return static_cast<unsigned char>(c) < ' ' || c == '\x7F'; });
    return text.size() <= 60 ? text : text.substr(0, 57) + "...";
}

// Makes the settings of a file usable, however old or damaged it is, and says what was wrong.
std::vector<std::string> repair(Parsed& file, std::vector<Entry> const& known, std::string_view version_name)
{
    std::vector<std::string> said;
    for (auto const& line : file.wrong)
        said.push_back("line " + std::to_string(line.number) + " is ignored, it is not a setting: " + printable(line.text));
    std::string strangers;
    for (auto& entry : file.entries)
    {
        if (find_entry(file.entries, entry.name) != &entry)
        {
            said.push_back(printable(entry.name) + " = " + printable(entry.value) + " is ignored: this setting is there again below");
            continue;
        }
        auto const* const documented_one = find_entry(known, entry.name);
        if (documented_one == nullptr)
            strangers += (strangers.empty() ? "" : ", ") + printable(entry.name);
        else if (!documented_one->quoted && is_number(documented_one->value) && lower(entry.name) != lower(version_name))
        {
            auto const usable = as_number(entry.value);
            if (!usable)
                said.push_back(entry.name + " = " + printable(entry.value) + " is not a number that can be used: it takes its default value, " + documented_one->value);
            entry.value = usable.value_or(documented_one->value);
        }
    }
    if (!strangers.empty())
        said.push_back("not known by this version, but kept: " + strangers);
    return said;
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
    return m_options.database.empty() && !m_file_is_useless && is_there(m_file);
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
    import_file();
    return opened;
}

void Settings::import_file()
{
    // Its settings were copied when it was read.
    if (m_database.empty() || m_origin != Origin::file || !m_copy_error.empty())
        return;
    auto kept = m_file;
    kept += ".old";
    for (int i = 1; is_there(kept); ++i)
    {
        kept = m_file;
        kept += ".old" + std::to_string(i);
    }
    std::error_code error;
    fs::rename(m_file, kept, error);
    if (error)
    {
        m_copy_error = "it cannot be renamed " + kept.filename().string() + ": " + error.message();
        return;
    }
    auto report = std::move(m_report);
    if (read())
        m_done = "The configuration file " + m_file.string() + " was found. Its settings are now in " + m_database.string() +
                 ", which is used from now on. The file is not needed any more: it was renamed " + kept.filename().string() + ".";
    m_report = std::move(report);
}

cm::expected<void, std::string> Settings::reload()
{
    m_done.clear();
    auto done = read();
    if (done)
        import_file();
    return done;
}

cm::expected<void, std::string> Settings::read()
{
    auto values = std::make_shared<Values>();
    auto const known = documented(m_options.documentation);
    m_added.clear();
    m_saved.clear();
    m_later = false;
    m_report.clear();
    m_file_is_useless = false;
    auto from_file = m_database.empty() || file_is_used();
    if (from_file)
    {
        std::ifstream in{m_file, std::ios::binary};
        std::string const text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        if (!in.is_open() || in.bad())
            return cm::unexpected("Could not read the configuration file " + m_file.string() + ".");
        auto parsed = parse(text);
        if (m_database.empty())
        {
            if (!parsed.wrong.empty())
                return cm::unexpected("In the configuration file " + m_file.string() + ", line " + std::to_string(parsed.wrong.front().number) + " has no \"=\".");
        }
        else if (std::ranges::none_of(parsed.entries, [&](Entry const& entry) { return find_entry(known, entry.name) != nullptr; }))
        {
            m_report.push_back("no setting of this program could be read in " + m_file.string() + ": this file is left as it is, and not used");
            m_file_is_useless = true;
            from_file = false;
            if (!is_there(m_database))
                if (auto const made = database::write(m_database, known, {}); !made)
                    return cm::unexpected(m_database.string() + " cannot be made: " + made.error() + ".");
        }
        else
            m_report = repair(parsed, known, m_options.version_name);
        values->entries = std::move(parsed.entries);
    }
    if (from_file)
    {
        m_copy_error.clear();
        if (!m_database.empty())
        {
            auto const copy = to_copy(values->entries, known, m_options.version_name);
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
        out += "There was no configuration: " + m_database.string() + " is made, with the default values.";
    else if (m_origin == Origin::database)
        out += "Using the configuration of " + m_database.string() + ".";
    else
        out += "Using the configuration file " + m_file.string() + ".";
    if (!m_database.empty() && !m_copy_error.empty())
        out += "\nIt will be read again at each start, because its settings could not be moved to " + m_database.string() + ": " + m_copy_error + ".";
    for (auto const& name : m_added)
        out += "\nNew setting: " + name + " = " + find(name).value_or("");
    if (!m_saved.empty())
        out += "\nThe settings of before are kept in " + m_saved.string() + ".";
    if (!m_report.empty())
    {
        constexpr std::size_t enough = 20; // a file of something else has thousands of wrong lines
        out += "\nIn the configuration file, this needs your attention:";
        for (std::size_t i = 0; i < std::min(enough, m_report.size()); ++i)
            out += "\n  - " + m_report[i] + ".";
        if (m_report.size() > enough)
            out += "\n  - and " + std::to_string(m_report.size() - enough) + " others.";
    }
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
    if (m_database.empty())
        return cm::unexpected("These settings are in a file: change " + m_file.string() + ".");
    if (file_is_used()) // it came after the start, or could not be renamed
    {
        if (auto const done = reload(); !done)
            return cm::unexpected(done.error());
        if (file_is_used())
            return cm::unexpected(describe_origin());
    }
    name = trim(name);
    value = clean_value(value);
    if (name.empty())
        return cm::unexpected(std::string{"A setting has a name."});
    auto const known = documented(m_options.documentation);
    auto const* const entry = find_entry(known, name);
    std::string number_text;
    if (entry != nullptr && !entry->quoted && is_number(entry->value))
    {
        number_text = as_number(value).value_or("");
        if (!is_number(number_text))
            return cm::unexpected(entry->name + " is a number, " + entry->value + " by default.");
        value = number_text;
    }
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

bool Settings::run(std::span<std::string const> changes, std::string const* listed, std::ostream& out)
{
    bool good = true;
    if (!changes.empty() && file_is_used())
    {
        import_file();
        out << describe_origin() << '\n';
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
