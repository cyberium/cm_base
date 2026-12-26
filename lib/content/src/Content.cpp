// SPDX-License-Identifier: MIT
#include <cm/content/Content.h>

#include "Base.h"
#include "Custom.h"
#include "Download.h"
#include "Zip.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <thread>

namespace cm::content
{

namespace fs = std::filesystem;

namespace
{

using Result = cm::expected<void, std::string>;

constexpr std::uint64_t largest_zip = std::uint64_t{4} << 30U;

// In the database, by install(): one row.
struct Installed
{
    std::string schema, content, date;
    bool downloaded = false; // its zip was not put there by the user
    std::string offered;     // the content that was refused, or that nobody answered about
};

struct State
{
    bool there = false;
    std::string schema, content; // empty: it is not such a database
    std::string error;           // why it cannot be used
    std::optional<Installed> installed;
};

// What is published for a schema.
struct Published
{
    std::string schema, content, date, sha256;
    std::uint64_t size = 0;
};

fs::path with(fs::path const& file, std::string_view suffix)
{
    auto name = file;
    name += suffix;
    return name;
}

bool is_there(fs::path const& file)
{
    std::error_code ignored;
    return fs::exists(file, ignored);
}

void delete_file(fs::path const& file)
{
    std::error_code ignored;
    fs::remove(file, ignored);
}

State state_of(fs::path const& database)
{
    State state;
    state.there = is_there(database);
    if (!state.there)
        return state;
    Base base;
    if (!base.open(database, SQLITE_OPEN_READWRITE)
        || !base.run("PRAGMA table_info(db_version)", {}, [&](sqlite3_stmt* row) {
               auto const name = text_of(row, 1);
               if (name.starts_with("required_"))
                   state.schema = name.substr(9);
               else if (name.starts_with("content_"))
                   state.content = name.substr(8);
           }))
        state.error = base.error();
    else if (state.schema.empty())
        state.error = "it has no version";
    else if (base.text("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'content_installed'") == "1")
        static_cast<void>(base.run("SELECT schema, content, date, downloaded, offered FROM content_installed", {}, [&](sqlite3_stmt* row) {
            state.installed = Installed{text_of(row, 0), text_of(row, 1), text_of(row, 2), sqlite3_column_int(row, 3) != 0, text_of(row, 4)};
        }));
    return state;
}

std::string megabytes(std::uint64_t size)
{
    return std::to_string((size + 500'000) / 1'000'000) + " MB";
}

class Preparation
{
public:
    explicit Preparation(Options options) : o{std::move(options)}
    {
        auto const ending = o.address.ends_with('/') ? "" : "/";
        m_published = o.address + ending + o.published_name + "-" + o.schema;
        m_zip = o.database.parent_path() / (o.published_name + "-" + o.schema + ".zip");
        m_new = with(o.database, ".new");
        m_ready = with(o.database, ".ready");
    }

    Result run()
    {
        // The program was stopped during a replacement. After its first steps, m_ready may be one that was kept: it is again.
        if (is_there(m_ready))
            if (auto done = move_file(m_ready, is_there(o.database) ? kept_name(o.schema) : o.database); !done)
                return done;
        delete_file(m_new);
        delete_file(with(m_zip, ".part"));

        auto const state = state_of(o.database);
        if (o.action == Action::repair)
        {
            info("A clean " + o.kind + " is about to be installed.");
            if (auto done = install(state, false); !done)
                return done;
        }
        else if (o.action == Action::restore)
        {
            auto const kept = newest_kept();
            if (kept.empty())
                return cm::unexpected("No " + o.kind + " of version " + o.schema + " was kept beside " + file() + ". Nothing was changed." + kept_versions());
            if (auto done = take_back(state, kept); !done)
                return done;
        }
        else if (!state.there || state.schema != o.schema)
        {
            if (auto done = replace_unusable(state); !done)
                return done;
        }
        else if (o.action == Action::update || state.installed)
            look_for_newer(state);

        // The world can be used, whatever happens to the changes.
        set_damaged_aside(o);
        for (auto const& step : {&import_files, &make_changes})
        {
            if (step == &make_changes)
                undo_changes();
            if (auto const done = step(o); !done)
                problem(done.error() + " The " + o.kind + " is used without them.");
        }
        return {};
    }

    std::string describe()
    {
        std::string text;
        auto const add = [&](std::string const& name, std::string const& value) { text += name + std::string(name.size() < 12 ? 12 - name.size() : 1, ' ') + value + "\n"; };
        auto const size = [](fs::path const& path) {
            std::error_code failure;
            auto const bytes = fs::file_size(path, failure);
            return failure ? std::string{"?"} : megabytes(bytes);
        };
        auto const state = state_of(o.database);
        add(o.kind, file() + (state.there ? " (" + size(o.database) + ")" : ": it does not exist, it is installed when the program starts"));
        add("needed", o.schema);
        if (state.there)
        {
            add("version", state.schema.empty() ? "none" : state.schema + (state.schema == o.schema ? "" : ": not the one that is needed"));
            add("content", state.content + (state.installed && !state.installed->date.empty() ? ", of " + state.installed->date : ""));
            add("installed", state.installed ? "by this program" : "by hand");
            Base base;
            auto const check = base.open(o.database, SQLITE_OPEN_READWRITE) ? base.text("PRAGMA quick_check(1)") : std::nullopt;
            add("file", state.error.empty() && check == "ok" ? "good" : "DAMAGED: " + (state.error.empty() ? check.value_or(base.error()) : state.error));
        }
        add("zip", is_there(m_zip) ? utf8(m_zip) + " (" + size(m_zip) + ")" : "none");
        if (o.address.empty())
            add("published", "nothing may be downloaded");
        else if (auto const published = read_published(o.look_limit); published)
            add("published", published->content + ", of " + published->date + ", at " + o.address);
        else
            add("published", published.error());
        for (auto const& [path, kept] : all_kept())
            add("kept", utf8(path) + " (" + size(path) + "), version " + (kept.error.empty() ? kept.schema + ", content " + kept.content : "unknown: " + kept.error));
        auto const changes = list_changes(custom_database(o.database), o.kind);
        if (!changes)
            add("changes", changes.error());
        else
            for (auto const& change : *changes)
                add("change", change.name + (change.active ? "" : ", off") + (change.error.empty() ? "" : ": NOT MADE, " + change.error));
        return text;
    }

private:
    [[nodiscard]] std::string file() const { return utf8(o.database); }
    void info(std::string const& text) const { o.say(Level::info, text); }
    void problem(std::string const& text) const { o.say(Level::problem, text); }

    // What is said when nothing can be done here.
    [[nodiscard]] std::string advice(std::string_view action) const
    {
        return o.command.empty() ? "" : " " + o.command + " " + std::string{action};
    }

    [[nodiscard]] fs::path kept_name(std::string const& schema) const
    {
        auto name = o.database.parent_path() / o.database.stem();
        name += ".before-" + (schema.empty() ? "install" : schema);
        name += o.database.extension();
        return free_name(name);
    }

    // The latest used first.
    [[nodiscard]] std::vector<std::pair<fs::path, State>> all_kept() const
    {
        std::vector<std::pair<fs::path, State>> found;
        std::error_code failure;
        auto const folder = o.database.parent_path().empty() ? fs::path{"."} : o.database.parent_path();
        for (fs::directory_iterator one{folder, failure}, end; !failure && one != end; one.increment(failure))
            if (auto const& path = one->path(); utf8(path.stem()).starts_with(utf8(o.database.stem()) + ".before-") && path.extension() == o.database.extension())
                found.emplace_back(o.database.parent_path() / path.filename(), state_of(path));
        auto const age = [](auto const& one) {
            std::error_code ignored;
            return fs::last_write_time(one.first, ignored);
        };
        std::ranges::sort(found, [&](auto const& a, auto const& b) { return age(a) > age(b); });
        return found;
    }

    // Of the version of this program, and whole. Empty when there is none.
    [[nodiscard]] fs::path newest_kept() const
    {
        for (auto const& [path, state] : all_kept())
            if (Base base; state.schema == o.schema && state.error.empty() && base.open(path, SQLITE_OPEN_READWRITE) && base.text("PRAGMA quick_check(1)") == "ok")
                return path;
        return {};
    }

    [[nodiscard]] std::string kept_versions() const
    {
        std::string text;
        for (auto const& [path, state] : all_kept())
            text += "\n  " + utf8(path.filename()) + ": version " + (state.schema.empty() ? "unknown" : state.schema);
        return text.empty() ? "" : " Those that are there are for another version of this program, which takes its own back when it starts:" + text;
    }

    // One that was kept takes the place of the present one, which is kept.
    Result take_back(State const& present, fs::path const& kept)
    {
        if (auto done = move_file(kept, m_ready); !done)
            return done;
        fs::path aside;
        auto done = present.there ? set_aside(present, aside) : Result{};
        if (done)
            done = move_file(m_ready, o.database);
        if (!done)
        {
            if (!aside.empty())
                static_cast<void>(move_file(aside, o.database));
            static_cast<void>(move_file(m_ready, kept));
            return done;
        }
        // It is not offered again at once.
        if (Base base; present.schema == o.schema && base.open(o.database, SQLITE_OPEN_READWRITE))
            static_cast<void>(base.run("UPDATE content_installed SET offered = ?", {present.content}));
        info("The " + o.kind + " of " + utf8(kept) + " is back in " + file() + "." + (aside.empty() ? "" : " The one that was there is kept in " + utf8(aside) + "."));
        return {};
    }

    Result replace_unusable(State const& state)
    {
        if (!state.there)
        {
            // The address of a server that was not written whole must not become the name of a file.
            auto const extension = o.database.extension();
            if (extension != ".db" && extension != ".sqlite")
                return cm::unexpected(file() + " does not exist. To have the " + o.kind + " installed there, give the file a name that ends with .db or .sqlite.");
            info("There is no " + o.kind + " in " + file() + " yet: it is about to be installed.");
        }
        else if (state.installed && state.error.empty())
        {
            info("This program needs another version of the " + o.kind + ": " + o.schema + ", and " + file() + " has " + state.schema + ".");
            // After a return to an older program, or to a newer one again: what its user had is better than a new one.
            if (auto const kept = newest_kept(); !kept.empty())
            {
                if (auto done = take_back(state, kept); done)
                    return done;
                else
                    problem(done.error());
            }
        }
        else
        {
            // Somebody made it, or damaged it: only that person knows what is in it.
            auto const reason = state.error.empty() ? "Its version is " + state.schema + ", and this program needs " + o.schema + "." : "It cannot be used: " + state.error + ".";
            auto const answer = o.ask ? o.ask("There is a problem with the " + o.kind + ":\n\n  " + file() + "\n\n" + reason
                                                  + "\n\nThe published one can take its place. Yours is not deleted, it is only renamed.\n\nWhat do you want to do?",
                                            {"Stop here, and change nothing", "Install the published " + o.kind}, 0)
                                      : std::nullopt;
            if (answer != 1U)
                return cm::unexpected("The " + o.kind + " of " + file() + " is not the one of this program. " + reason + " Nothing was changed."
                                      + (o.command.empty() ? "" : " To install the published one, and keep yours:" + advice("repair")));
        }
        return install(state, false);
    }

    // Never an error: what is there can be used.
    void look_for_newer(State const& state)
    {
        if (o.address.empty())
            return;
        auto const published = read_published(o.look_limit);
        if (!published)
        {
            if (o.action == Action::update)
                problem("No newer " + o.kind + " can be looked for: " + published.error());
            return;
        }
        auto const installed = state.installed.value_or(Installed{});
        if (published->content == state.content || published->date < installed.date)
        {
            if (o.action == Action::update)
                info("The " + o.kind + " is already the newest: " + state.content + ".");
            return;
        }
        auto const what = published->content + ", of " + published->date;
        bool take = o.action == Action::update;
        if (!take && installed.offered != published->content && o.ask)
        {
            auto const answer = o.ask("A newer content of the " + o.kind + " is published: " + what + " (" + megabytes(published->size) + ").\nYou have "
                                          + state.content + ".\n\nYour changes of the folder custom/" + o.kind
                                          + " are made again in the new one. Those that were made another way,\nin the game for example, stay in the old one, which is kept.\n\nWhat do you want to do?",
                {"Install it now", "Keep the present one"}, 1);
            take = answer == 0U;
            if (!take)
            {
                Base base;
                if (!base.open(o.database, SQLITE_OPEN_READWRITE) || !base.run("UPDATE content_installed SET offered = ?", {published->content}))
                    problem(file() + " cannot be written: " + base.error() + ".");
            }
        }
        if (!take)
            info("A newer content of the " + o.kind + " is published: " + what + ". To install it:" + advice("update"));
        else if (auto done = install(state, true); !done)
            problem("The " + o.kind + " was not updated, the present one is used. " + done.error());
    }

    void undo_changes()
    {
        auto const undone = has_undone_changes(o);
        if (!undone || !*undone)
            return; // an error is said by make_changes()
        auto const state = state_of(o.database);
        if (!state.installed)
        {
            problem("A change that is not active any more is still in " + file() + ": this program did not install it, and cannot take it out." + (o.command.empty() ? "" : " To install a clean one:" + advice("repair")));
            return;
        }
        info("A change is not active any more: a clean " + o.kind + " is about to take the place of the present one.");
        if (auto done = install(state, false); !done)
            problem("The present " + o.kind + " is used, with this change. " + done.error());
    }

    cm::expected<Published, std::string> read_published(std::optional<std::chrono::milliseconds> limit)
    {
        std::string text;
        DownloadLimits const limits{.size = 65536, .silence = o.silence_limit, .whole = limit};
        auto const done = download(m_published + ".txt", limits, [&](std::string_view part) { return text.append(part), true; });
        if (!done && done.error().missing)
            return cm::unexpected("The " + o.kind + " of version " + o.schema + " is not published yet at " + o.address + ". If this program is very recent, try again in a few hours.");
        if (!done)
            return cm::unexpected(m_published + ".txt cannot be read: " + done.error().text + ".");

        Published published;
        std::string size;
        text = clean(text);
        for (std::string_view rest = text; !rest.empty();)
        {
            auto const line = rest.substr(0, rest.find('\n'));
            rest.remove_prefix(std::min(line.size() + 1, rest.size()));
            auto const equals = line.find(" = ");
            if (equals == std::string_view::npos)
                continue;
            auto const name = line.substr(0, equals);
            auto const value = line.substr(equals + 3);
            for (auto const& [known, target] : {std::pair{"schema", &published.schema}, {"content", &published.content}, {"date", &published.date},
                     {"size", &size}, {"sha256", &published.sha256}})
                if (name == known)
                    *target = value;
        }
        auto const read = std::from_chars(size.data(), size.data() + size.size(), published.size);
        if (published.schema != o.schema || published.sha256.size() != 64 || read.ec != std::errc{} || published.size == 0 || published.size > largest_zip)
            return cm::unexpected(m_published + ".txt is not what this program expects.");
        return published;
    }

    // The zip, whole and verified, beside the database.
    cm::expected<Published, std::string> fetch()
    {
        if (o.address.empty())
            return cm::unexpected("The " + o.kind + " " + o.schema + " is needed, and nothing may be downloaded. Put " + utf8(m_zip.filename()) + " beside " + file() + ", and start again.");
        auto const by_hand = " You may also get this file yourself, with a browser or on another computer: " + m_published + ".zip. Put it beside " + file() + ", and start again.";
        auto published = read_published(std::nullopt);
        if (!published)
            return cm::unexpected(published.error() + by_hand);
        info("Downloading the " + o.kind + " " + published->content + ", of " + published->date + " (" + megabytes(published->size) + ")...");

        auto const part = with(m_zip, ".part");
        std::ofstream out{part, std::ios::binary | std::ios::trunc};
        Sha256 hash;
        std::uint64_t size = 0;
        auto const take = [&](std::string_view bytes) {
            hash.add(bytes);
            size += bytes.size();
            if (o.progress)
                o.progress(size, published->size);
            return out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())).good();
        };
        DownloadLimits const limits{.size = published->size, .silence = o.silence_limit};
        auto done = download(m_published + ".zip", limits, take);
        // A connection that is cut goes on where it was, as long as something comes.
        for (int useless = 0; !done && out && useless < 3;)
        {
            info("The download was cut: " + done.error().text + ". It goes on...");
            std::this_thread::sleep_for(o.retry_after);
            auto const before = size;
            done = download(m_published + ".zip", limits, take, size);
            useless = size > before ? 0 : useless + 1;
        }
        out.close();
        std::string error;
        if (!out)
            error = utf8(part) + " cannot be written: is the disk full?";
        else if (!done)
            error = m_published + ".zip cannot be downloaded: " + done.error().text + "." + by_hand;
        else if (size != published->size || hash.hex() != published->sha256)
        {
            error = m_published + ".zip did not arrive as it was published." + by_hand;
            m_published_again = true; // it may have been published again in the meantime
        }
        else if (auto moved = move_file(part, m_zip); !moved)
            error = moved.error();
        if (error.empty())
            return published;
        delete_file(part);
        return cm::unexpected(error);
    }

    // The database of the zip, verified, in m_ready.
    Result unpack(std::string const& date, bool downloaded)
    {
        delete_file(m_new);
        if (auto done = unzip_database(m_zip, m_new); !done)
            return done;
        auto const state = state_of(m_new);
        auto const wrong = [&](std::string const& why) { return cm::unexpected("The database of " + utf8(m_zip) + " cannot be used: " + why + "."); };
        if (!state.error.empty())
            return wrong(state.error);
        if (state.schema != o.schema)
            return wrong("its version is " + state.schema + ", and this program needs " + o.schema);
        {
            Base base;
            if (!base.open(m_new, SQLITE_OPEN_READWRITE))
                return wrong(base.error());
            if (auto const check = base.text("PRAGMA quick_check(1)"); check != "ok")
                return wrong(check.value_or(base.error()));
            if (!base.execute("BEGIN; DROP TABLE IF EXISTS content_installed; DROP TABLE IF EXISTS custom_change_made;"
                              "CREATE TABLE content_installed (schema TEXT NOT NULL, content TEXT NOT NULL, date TEXT NOT NULL, downloaded INTEGER NOT NULL, offered TEXT NOT NULL DEFAULT '')")
                || !base.run("INSERT INTO content_installed (schema, content, date, downloaded) VALUES (?, ?, ?, ?)", {state.schema, state.content, date, downloaded ? "1" : "0"})
                || !base.execute("COMMIT; PRAGMA journal_mode = DELETE"))
                return wrong(base.error());
        }
        delete_file(m_ready);
        return move_file(m_new, m_ready);
    }

    Result install(State const& old, bool newest)
    {
        std::error_code failure;
        if (auto const folder = o.database.parent_path(); !folder.empty() && !fs::create_directories(folder, failure) && failure)
            return cm::unexpected("The folder " + utf8(folder) + " cannot be made: " + failure.message() + ".");

        // The one of the same schema that is already here was downloaded by us, or put there for us.
        bool const same = old.installed && old.installed->schema == o.schema;
        auto date = same ? old.installed->date : std::string{};
        bool downloaded = same && old.installed->downloaded;
        bool ready = false;
        if (!newest && is_there(m_zip))
        {
            info("Installing the " + o.kind + " of " + utf8(m_zip) + "...");
            auto done = unpack(date, downloaded);
            if (!done && o.address.empty())
                return clean_up(done);
            if (!done)
                problem(done.error() + " It is downloaded again.");
            ready = done.has_value();
        }
        if (!ready)
        {
            auto published = fetch();
            if (!published && m_published_again)
            {
                info(published.error() + " It is tried once more.");
                published = fetch();
            }
            if (!published)
                return clean_up(cm::unexpected(published.error()));
            info("Installing the " + o.kind + "...");
            downloaded = true;
            if (auto done = unpack(published->date, downloaded); !done)
                return clean_up(done);
        }

        fs::path kept;
        if (old.there)
        {
            if (auto done = set_aside(old, kept); !done)
                return clean_up(done);
        }
        if (auto done = move_file(m_ready, o.database); !done)
        {
            if (!kept.empty())
                static_cast<void>(move_file(kept, o.database));
            return clean_up(done);
        }
        if (old.installed && old.installed->downloaded && old.installed->schema != o.schema)
            delete_file(o.database.parent_path() / (o.published_name + "-" + old.installed->schema + ".zip"));
        info("The " + o.kind + " is installed: " + file() + ", version " + o.schema + ".");
        if (!kept.empty())
            info("The one that was there is kept in " + utf8(kept) + ": what was changed in it another way than by your files is only there."
                 + (o.command.empty() || old.schema != o.schema ? "" : " If something is wrong with the new one, this puts it back:" + advice("restore") + "."));
        return {};
    }

    Result clean_up(Result result) const
    {
        delete_file(m_new);
        delete_file(with(m_new, "-journal"));
        if (is_there(o.database))
            delete_file(m_ready);
        return result;
    }

    Result set_aside(State const& old, fs::path& kept)
    {
        if (old.error.empty())
        {
            // All of it in one file, which only works when nobody else has it open.
            Base base;
            if (!base.open(o.database, SQLITE_OPEN_READWRITE))
                return cm::unexpected(file() + " cannot be used: " + base.error() + ".");
            sqlite3_busy_timeout(base.get(), 1000);
            if (base.text("PRAGMA journal_mode = DELETE") != "delete" || !base.execute("BEGIN EXCLUSIVE; COMMIT"))
                return cm::unexpected(file() + " cannot be replaced: another program uses it. Is a server still running?");
            base.close();
            // Everything is in the file now. The SQLite of macOS leaves these two there.
            for (auto const* const suffix : {"-wal", "-shm"})
                delete_file(with(o.database, suffix));
        }
        kept = kept_name(old.schema);
        if (auto done = move_file(o.database, kept); !done)
        {
            kept.clear();
            return done;
        }
        // Of a damaged one: they are part of it, and must not be taken for those of the new one.
        for (auto const* const suffix : {"-wal", "-shm", "-journal"})
            if (is_there(with(o.database, suffix)))
                if (auto done = move_file(with(o.database, suffix), with(kept, suffix)); !done)
                {
                    static_cast<void>(move_file(kept, o.database));
                    return done;
                }
        return {};
    }

    Options o;
    std::string m_published;
    fs::path m_zip, m_new, m_ready;
    bool m_published_again = false;
};

} // namespace

cm::expected<void, std::string> prepare(Options const& options)
{
    auto complete = options;
    if (!complete.say)
        complete.say = [](Level, std::string const&) {};
    return Preparation{std::move(complete)}.run();
}

std::string describe(Options const& options)
{
    auto complete = options;
    complete.say = [](Level, std::string const&) {};
    return Preparation{std::move(complete)}.describe();
}

} // namespace cm::content
