#pragma once

// The provider entry points of the SQL engine. Internal to src/sql.

#include "sql/sql_engine.hpp"

namespace neura::sql {

// Must precede any use of SQLite, including the host's session database.
bool bound_sqlite_memory();
// Opens a connection of `config` (whose URL starts with sqlite:), or
// returns a failure.
Status open_sqlite(const PoolConfig& config, const Wait& wait, std::unique_ptr<Connection>& connection);
// The same for postgresql:// URLs and key=value strings. In a build without
// NEURA_ENABLE_POSTGRES it answers Unsupported. When `wait` ends after the
// server was reached, the unfinished connection is left in `connecting`; a
// call that is given one goes on with it. It is empty after every other end.
Status open_postgres(const PoolConfig& config, const Wait& wait, std::unique_ptr<Connecting>& connecting,
                     std::unique_ptr<Connection>& connection);
// Checks a PostgreSQL connection string without connecting: it parses, it
// holds no password, and it lowers sslmode only for a loopback host.
Status check_postgres_url(const PoolConfig& config);
// Removes every PG* environment variable, so libpq takes no connection
// parameter from the environment (see postgres_connection.cpp). The engine
// calls it once when it is built with a PostgreSQL pool. A no-op in a build
// without the provider.
void forget_postgres_environment();

// The fields of a PostgreSQL error result, and the Status the provider
// answers for them. 57014 (query canceled) is Cancelled here; the provider
// answers TimedOut or Cancelled from its wait instead.
struct PostgresError {
    std::string state;
    std::string message;
    std::string constraint;
    std::string column;
};
Status classify_postgres_error(const PostgresError& error);

// Whether the URL names an SQLite database.
inline bool is_sqlite_url(std::string_view url) { return url.starts_with("sqlite:"); }

// Milliseconds left until the deadline, at least 1 and at most INT32_MAX;
// 0 when it has passed.
int milliseconds_left(const Wait& wait);

// The detail of a call refused because of an open cursor. Std.Data.Sql tells by
// this text that a refused commit or rollback left the transaction open, so it
// is part of the service contract (docs/runtime/Sql.md, Host services).
inline constexpr std::string_view one_cursor_detail = "a cursor is open on this connection; close it first";

} // namespace neura::sql
