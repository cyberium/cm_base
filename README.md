# cm_base

What the CMaNGOS programs have in common, so that it is written once. C++20, MIT.

| Part | Target | What |
|---|---|---|
| `log` | `cm::log` | the log of a server: a coloured screen, files that rotate, other destinations; who writes a line never waits. And its console: a line to type commands, always under the log |
| `paths` | `cm::paths` | where the files of a program are, whatever folder it is started from |
| `config` | `cm::config` | the settings of a server: its configuration file, or a small database in its place; to see and change them |
| `content` | `cm::content` | a published SQLite database, the world of a server: downloaded, replaced when the server needs another one, with the changes of its user made again |
| `bytes` | `cm::bytes` | binary messages read and written within their limits, `cm::expected` |
| `crypto` | `cm::crypto` | SRP6, HMAC, authenticator codes, random numbers |
| `store` | `cm::store` | one database class for SQLite, MySQL, MariaDB and PostgreSQL, and its asynchronous form; tables described once in C++, migrations; settings |
| `net` | `cm::net` | a network server with coroutines, on Asio: connections, time limits, slow clients, a clean stop; bytes only |
| `link` | `cm::link` | an encrypted link between two servers (TLS 1.3, pinned keys), which comes back by itself |

Each part is a library of its own. A program takes the ones it wants:

    set(CM_BASE_PARTS log)
    FetchContent_Declare(cm_base ...)
    FetchContent_MakeAvailable(cm_base)
    target_link_libraries(server PRIVATE cm::log)

`log` uses [spdlog](https://github.com/gabime/spdlog), downloaded when CMake runs, or that of the system with
`-DSYSTEM_SPDLOG=ON`. How to use it: `lib/log/include/cm/log/Log.h`.

## What it needs

CMake 3.25, and GCC 14, Clang 19 or Visual Studio 2022. Then, for each part:

| Part | Libraries |
|---|---|
| `log` | spdlog, downloaded |
| `paths`, `bytes` | |
| `config` | SQLite |
| `content` | OpenSSL 3, Boost, SQLite, zlib |
| `crypto` | OpenSSL 3 |
| `net` | Boost |
| `link` | OpenSSL 3, Boost |
| `store` | OpenSSL 3, Boost, SQLite; libpq for PostgreSQL, if it is there |

Boost (1.83), SQLite (3.37) and zlib (1.2.11) are those of the system when they are recent enough, else downloaded when CMake runs.
Without libpq 12 or newer, everything else works and a `postgresql://` address is refused; CMake says so, with the command
that installs it. `-DPostgreSQL_ROOT=<folder>`: one kept elsewhere; `-DCM_STORE_POSTGRESQL=ON` makes it an error, `OFF` does
not look for it.

Not tried yet: `store` with MySQL or PostgreSQL on Windows, Oracle's MySQL 8.

## Databases

| Engine | Versions | Address |
|---|---|---|
| SQLite | 3.37 | a file |
| MySQL, MariaDB | 8.0.16, 10.5 | `mysql://user:password@host:3306/database` |
| PostgreSQL | 15, database in UTF8 | `postgresql://user:password@host:5432/database` |

The characters `: / @ %` of a user or a password are written `%3A %2F %40 %25`. The SQL is the same for the three:

- name the columns: no `SELECT *`, no `INSERT INTO t VALUES (...)`;
- `Database::upsert()` instead of `ON CONFLICT` or `ON DUPLICATE KEY`; `LOWER()` to compare without case;
- a condition is not a number: `WHERE ?1 = 1`, not `WHERE ?1`;
- after writing rows with ids of their own in an `auto_increment` column, call `Database::continue_ids()`.

A server does not call a `Database` from the thread that serves people: it asks an `AsyncDatabase`, which has a thread of its
own.

    auto const account = co_await db.run([&](Database& base) { return find_account(base, name); });

Tables and migrations: `Tables.h` and `Migrations.h` of `lib/store/include/cm/store/`. A version that was released is never
edited; a change is a new version.

## Changing it from a core

The cores download cm_base in their build folder: never change it there, it is lost with that folder. Clone it beside them
instead, and configure again (Visual Studio: "Delete Cache and Reconfigure"):

    projects/
      cm_base/          <- git clone
      mangos-classic/
      mangos-tbc/
      mangos-wotlk/

The cores then use this folder without any option, all three the same, and say so at the end of their configuration. Its
targets are in the solution of the servers. `-DUSE_LOCAL_CM_BASE=OFF` goes back to the version the core asks for: to try
before a push.

## Building it alone

    cmake --preset release            # or debug-asan, tsan
    cmake --build build/release
    ctest --preset release

The tests use the headers of Boost. Those of `store` on a server run when its address is given; the account must be allowed to
create databases (each test makes its own, and drops it):

    CM_TEST_MYSQL=mysql://user:password@127.0.0.1:3306/ \
    CM_TEST_POSTGRESQL=postgresql://user:password@127.0.0.1:5432/ ctest --preset release
