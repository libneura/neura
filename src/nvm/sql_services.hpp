#pragma once

// The SQL host services of Std.Data.Sql (docs/design/Backend030.md, "SQL",
// and docs/runtime/Sql.md): neura.sql.*. Like the application services they
// are part of every runner's registry, so that an image that uses SQL binds
// anywhere and replays without a database. The services hold no connection
// themselves: each call is handed to an SqlExchange, which a request worker
// forwards to neura-server-host and the command-line runner answers with an
// in-process engine. Without an exchange, or without the sql capability
// group, every call answers error 14.

#include "host.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace neura::nvm {

// The operation numbers, which are also the SQL operation numbers of the
// worker channel's Call frame (operation 2).
enum class SqlOperation : std::uint32_t {
    Pool = 1,
    Acquire = 2,
    Release = 3,
    Begin = 4,
    Commit = 5,
    Rollback = 6,
    Execute = 7,
    Query = 8,
    OpenCursor = 9,
    Fetch = 10,
    CloseCursor = 11,
    BeginWith = 12,
    ExecuteBatch = 13,
    InTransaction = 14,
};

inline constexpr std::uint32_t sql_operation_count = 14;

// Two waits of neura.sql.acquire that also announce when the lease ends:
// after its first statement (Pool.execute, query_one, query_page), or with
// the commit of its transaction (Pool.begin). They wait the pool's S-10 like
// every value that is not positive, so a host that does not know them
// serves them as 0. The announcement only lets the host reset the
// connection earlier; it grants nothing.
inline constexpr std::int64_t sql_acquire_for_statement = INT64_MIN + 1;
inline constexpr std::int64_t sql_acquire_for_transaction = INT64_MIN + 2;

// The answer of one SQL call: the completion and, for a failure, the detail
// text (a constraint, column or type name, or the database's message, never
// row data). The library reads the detail with neura.sql.detail.
struct SqlAnswer {
    HostCompletion completion;
    std::string detail;
};

class SqlExchange {
public:
    virtual ~SqlExchange() = default;
    // Arguments arrive as the service's signature describes them, already
    // checked against it by the NVM.
    virtual SqlAnswer call(SqlOperation operation, const std::vector<HostValue>& arguments) = 0;
};

// The value encoding of parameters and rows. A host call cannot carry a list
// of tuples (E0801), so the values of a parameter list or of a page of rows
// cross as four parallel lists:
//   kinds  List<uint8>   one kind per value
//   bits   List<uint64>  Bool 0 or 1, Int the int64 bits, Float the float64
//                        bits, Text and Bytes the index into texts or blobs
//   texts  List<string>  the Text values, in order
//   blobs  List<List<uint8>> the Bytes values, in order
// A page of rows lists its values row by row; the row count is the value
// count divided by the column count.
namespace sql_kind {
inline constexpr std::uint8_t null = 0;
inline constexpr std::uint8_t boolean = 1;
inline constexpr std::uint8_t integer = 2;
inline constexpr std::uint8_t real = 3;
inline constexpr std::uint8_t text = 4;
inline constexpr std::uint8_t bytes = 5;
} // namespace sql_kind

// neura.sql.pool(string name) -> void                          NotFound when the host has no such pool
// neura.sql.acquire(string pool, int64 wait_nanos) -> int64    0 or less waits the pool's S-10;
//                                                              see sql_acquire_for_statement
// neura.sql.release(int64 connection) -> void
// neura.sql.begin / commit / rollback(int64 connection) -> void
// neura.sql.in_transaction(int64 connection) -> bool            whether the host has a transaction open on it;
//                                                              the database is not asked
// neura.sql.begin_with(int64 connection, int32 isolation, bool durable) -> void
//                                                              isolation: 0 the database's default, 1 read
//                                                              committed, 2 repeatable read, 3 serializable
// neura.sql.execute(int64 connection, string sql, values) -> int64 affected rows
// neura.sql.execute_batch(int64 connection, List<string> sqls, List<uint64> counts, values, bool commit)
//     -> [List<uint64> affected rows, uint32 error, string detail, int64 failed statement or -1]
//     `values` holds the parameters of all statements, `counts` how many each one takes. A statement that
//     fails is an answer, not a failed call: `affected` then ends before it, and `error` is not 0.
// neura.sql.query(int64 connection, string sql, values, int32 limit)
//     -> [List<string> columns, values, bool more]
// neura.sql.open_cursor(int64 connection, string sql, values) -> [int64 cursor, List<string> columns]
// neura.sql.fetch(int64 cursor, int32 max) -> [values, bool more]
// neura.sql.close_cursor(int64 cursor) -> void
// neura.sql.detail() -> string                                 the detail of the last failed call
//
// `values` stands for the four lists above, as four parameters or four
// tuple fields. All version 1 with a uint32 error. The services do not
// overlap: a call holds up the other tasks of its execution until it ends.
class SqlServices {
public:
    SqlServices(SqlExchange* exchange, bool granted);
    SqlServices(const SqlServices&) = delete;
    SqlServices& operator=(const SqlServices&) = delete;
    void register_all(HostRegistry& registry);
    void reset(SqlExchange* exchange, bool granted);

private:
    struct State;
    std::vector<std::unique_ptr<HostService>> services_;
    std::shared_ptr<State> state_;
};

} // namespace neura::nvm
