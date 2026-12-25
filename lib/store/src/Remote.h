// SPDX-License-Identifier: MIT
// What Database and Statement ask of an engine that is a server. (SQLite, a library in the process, is served by
// Database.cpp itself.)
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Database.h>
#include <cm/store/Error.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace cm::store::detail
{

class RemoteStatement
{
public:
    virtual ~RemoteStatement() = default;
    virtual void bind(int index, std::int64_t value) = 0;
    virtual void bind(int index, double value) = 0;
    virtual void bind(int index, std::string_view value) = 0;
    virtual void bind(int index, std::span<const std::uint8_t> value) = 0;
    virtual void bind_null(int index) = 0;
    [[nodiscard]] virtual cm::expected<bool, Error> next() = 0;
    [[nodiscard]] virtual cm::expected<int, Error> run() = 0;
    virtual void reset() noexcept = 0;
    [[nodiscard]] virtual int column_count() const noexcept = 0;
    [[nodiscard]] virtual ColumnKind kind(int column) const noexcept = 0;
    [[nodiscard]] virtual std::int64_t int64(int column) const noexcept = 0;
    [[nodiscard]] virtual double real(int column) const noexcept = 0;
    [[nodiscard]] virtual std::string_view text(int column) const noexcept = 0;
    [[nodiscard]] virtual std::span<const std::uint8_t> blob(int column) const noexcept = 0;
};

class RemoteDatabase
{
public:
    virtual ~RemoteDatabase() = default;
    [[nodiscard]] virtual Engine engine() const noexcept = 0;
    [[nodiscard]] virtual cm::expected<std::unique_ptr<RemoteStatement>, Error> prepare(std::string_view sql) = 0;
    // One statement without parameters nor rows.
    [[nodiscard]] virtual cm::expected<void, Error> execute(std::string_view sql) = 0;
    [[nodiscard]] virtual cm::expected<void, Error> begin() = 0;
    [[nodiscard]] virtual cm::expected<void, Error> commit() = 0;
    virtual void rollback() noexcept = 0;
    [[nodiscard]] virtual bool in_transaction() const noexcept = 0;
    [[nodiscard]] virtual std::int64_t last_insert_id() noexcept = 0;
    virtual void set_long_work(bool on) noexcept = 0;
};

[[nodiscard]] cm::expected<std::shared_ptr<RemoteDatabase>, Error> connect_mysql(ServerOptions const& options);
// Only in a build with PostgreSQL (CM_STORE_HAS_POSTGRESQL).
[[nodiscard]] cm::expected<std::shared_ptr<RemoteDatabase>, Error> connect_postgresql(ServerOptions const& options);

} // namespace cm::store::detail
