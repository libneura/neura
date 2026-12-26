// The SQLite provider: SQLite 3.54.1 compiled in from the pinned
// amalgamation, in WAL mode with foreign keys on. Placeholders are $1, $2,
// ...; SQLite takes them as named parameters, so the provider binds each by
// its name and rejects any other form. A statement's busy timeout is the
// time left until its deadline, and a progress handler interrupts it at the
// deadline or when its session is cancelled. A connection reaches no file but
// its own database (no ATTACH, VACUUM INTO or path pragma; defensive mode, no
// trusted schema, no extensions), and one that a statement left with session
// state is closed instead of being lent again. On sqlite::memory:, closing
// the connection would lose the database, so such a statement is refused.

#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "platform/blocking_hook.hpp"
#include "sql/sql_providers.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace neura::sql {

namespace host_error = nvm::host_error;

bool sqlite_available() { return true; }

namespace {

// The wait the progress handler of a connection checks.
struct Watch {
    const Wait* wait = nullptr;
};

// The busy timeout: the time left until the deadline, or 60 s for a
// statement without one (neura run and neura test).
int busy_milliseconds(const Wait& wait) {
    if (wait.deadline == Clock::time_point::max()) return 60'000;
    return std::max(1, milliseconds_left(wait));
}

int on_progress(void* context) {
    const auto* watch = static_cast<Watch*>(context);
    if (!watch->wait) return 0;
    return watch->wait->expired() || watch->wait->cancel_requested() ? 1 : 0;
}

bool equal_ascii_case(const char* text, std::string_view name) {
    if (!text) return false;
    std::size_t i = 0;
    for (; text[i] != '\0'; ++i) {
        if (i == name.size()) return false;
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != name[i]) return false;
    }
    return i == name.size();
}

// Pragmas that take an argument and only read: they leave no session state.
// Pragmas whose setting reaches past the connection: SQLite's memory bounds
// are the whole process's, so lowering them would starve every other pool
// and raising them would undo the host's bound; mmap_size maps the database
// file outside SQLite's counted memory; threads starts host threads for
// sorts; temp_store has no effect in this build (SQLITE_TEMP_STORE=3) and is
// refused so that nothing suggests otherwise. Reading them is allowed.
bool process_pragma(const char* name) {
    for (const std::string_view setting : {"hard_heap_limit", "soft_heap_limit", "mmap_size", "threads", "temp_store"}) {
        if (equal_ascii_case(name, setting)) return true;
    }
    return false;
}

bool reading_pragma(const char* name) {
    for (const std::string_view reader : {"table_info", "table_xinfo", "table_list", "index_info", "index_xinfo",
                                          "index_list", "foreign_key_list", "foreign_key_check", "integrity_check",
                                          "quick_check"}) {
        if (equal_ascii_case(name, reader)) return true;
    }
    return false;
}

// What the authorizer of one connection knows and records.
struct Guard {
    // Set by the authorizer when a statement left session state.
    bool session_changed = false;
    // A sqlite::memory: connection: session state is refused, not recorded.
    bool memory = false;
    // Set while a plain VACUUM (no INTO) steps: its internal attach is let
    // through.
    bool vacuuming = false;
    // Migration scripts run inside a host-owned transaction. Reject an
    // explicit COMMIT (including END) before it can escape that transaction.
    bool script = false;
    // The lease is read-only (PRAGMA query_only=1): a statement cannot
    // switch that off.
    bool read_only = false;
    // The provider's own statement: query_only on or off, not session state.
    bool host = false;
    // Why the authorizer refused the statement being prepared, when the
    // refusal is not the plain "not authorized".
    std::string refusal;
};

constexpr std::string_view memory_session_refusal =
    "a sqlite::memory: pool cannot keep session state: the statement would leave state on its one connection, "
    "and closing that connection would lose the database";

// The authorizer of every pooled connection (docs/runtime/Sql.md, "Files and
// session state"). A database file is reached only through the pool's own
// URL: ATTACH and DETACH are refused, which also refuses VACUUM INTO, since
// SQLite runs VACUUM and VACUUM INTO as an ATTACH, and so are the pragmas
// that name a directory or file. SQLite gives the authorizer the attached
// file's name and nothing more: plain VACUUM attaches '' as a transient
// database, but so do ATTACH '' and VACUUM INTO ''. So plain VACUUM is told
// apart from the compiled statement (see plain_vacuum), and only while it
// steps is an attach of '' allowed. A statement that leaves session state on
// the connection (a pragma that writes, a temporary table, index, view or
// trigger, a virtual table in temp) marks it, and the pool then closes the
// connection instead of lending it again; on sqlite::memory: it is refused.
int authorize(void* context, int action, const char* first, const char* second, const char* database,
              const char*) {
    auto* guard = static_cast<Guard*>(context);
    const auto session_state = [guard] {
        if (guard->memory) {
            guard->refusal = memory_session_refusal;
            return SQLITE_DENY;
        }
        guard->session_changed = true;
        return SQLITE_OK;
    };
    switch (action) {
    case SQLITE_TRANSACTION:
        if (guard->script) {
            guard->refusal = "a migration cannot control its own transaction";
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    case SQLITE_ATTACH:
        return guard->vacuuming && first != nullptr && first[0] == '\0' ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_DETACH:
        return SQLITE_DENY;
    case SQLITE_PRAGMA:
        if (guard->host) return SQLITE_OK;
        if (equal_ascii_case(first, "query_only") && second != nullptr) {
            if (guard->read_only) {
                guard->refusal = "a read-only (GET or HEAD) request cannot change query_only";
                return SQLITE_DENY;
            }
        }
        if (equal_ascii_case(first, "temp_store_directory") || equal_ascii_case(first, "data_store_directory") ||
            equal_ascii_case(first, "lock_proxy_file")) {
            return SQLITE_DENY;
        }
        if (second != nullptr && process_pragma(first)) return SQLITE_DENY;
        if (second != nullptr && !reading_pragma(first)) return session_state();
        return SQLITE_OK;
    case SQLITE_CREATE_TEMP_INDEX:
    case SQLITE_CREATE_TEMP_TABLE:
    case SQLITE_CREATE_TEMP_TRIGGER:
    case SQLITE_CREATE_TEMP_VIEW:
        return session_state();
    case SQLITE_CREATE_TABLE:
    case SQLITE_CREATE_INDEX:
    case SQLITE_CREATE_TRIGGER:
    case SQLITE_CREATE_VIEW:
    case SQLITE_CREATE_VTABLE:
        // CREATE TABLE temp.name: an ordinary create in the temp schema.
        if (equal_ascii_case(database, "temp")) return session_state();
        return SQLITE_OK;
    default:
        return SQLITE_OK;
    }
}

// Skips white space and SQL comments; fails closed on anything else.
std::size_t skip_blank(std::string_view sql, std::size_t at) {
    while (at < sql.size()) {
        const char c = sql[at];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            ++at;
        } else if (sql.substr(at, 2) == "--") {
            const auto end = sql.find('\n', at);
            at = end == std::string_view::npos ? sql.size() : end + 1;
        } else if (sql.substr(at, 2) == "/*") {
            const auto end = sql.find("*/", at + 2);
            at = end == std::string_view::npos ? sql.size() : end + 2;
        } else {
            break;
        }
    }
    return at;
}

// Whether a prepared statement is a plain VACUUM, with or without a schema
// name and without INTO. The text must start with the keyword VACUUM, and the
// compiled program must hold an OP_Vacuum whose INTO register (P2) is 0:
// SQLite's own parse decides the rest, so comments, case, quoting and
// parameters cannot make VACUUM INTO pass as plain.
bool plain_vacuum(sqlite3_stmt* statement) {
    const char* text = sqlite3_sql(statement);
    if (!text) return false;
    const std::string_view sql(text);
    const auto at = skip_blank(sql, 0);
    if (sql.size() - at < 6) return false;
    for (std::size_t i = 0; i < 6; ++i) {
        char c = sql[at + i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != "vacuum"[i]) return false;
    }
    if (sqlite3_stmt_explain(statement, 1) != SQLITE_OK) return false;
    bool vacuum = false;
    bool into = false;
    while (sqlite3_step(statement) == SQLITE_ROW) {
        const auto* opcode = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
        if (opcode && std::strcmp(opcode, "Vacuum") == 0) {
            vacuum = true;
            if (sqlite3_column_int64(statement, 3) != 0) into = true;
        }
    }
    sqlite3_reset(statement);
    if (sqlite3_stmt_explain(statement, 0) != SQLITE_OK) return false;
    return vacuum && !into;
}

class SqliteConnection;

class SqliteCursor final : public Cursor {
public:
    SqliteCursor(SqliteConnection& connection, sqlite3_stmt* statement, std::vector<std::string> columns)
        : connection_(connection), statement_(statement), columns_(std::move(columns)) {}
    ~SqliteCursor() override;

    const std::vector<std::string>& columns() const override { return columns_; }
    Status fetch(std::size_t max, std::size_t budget, const Wait& wait, std::vector<Value>& values,
                 bool& more) override;

private:
    SqliteConnection& connection_;
    sqlite3_stmt* statement_;
    std::vector<std::string> columns_;
    bool started_ = false;
    bool pending_ = false; // A row was stepped to and not yet returned.
    bool done_ = false;
};

class SqliteConnection final : public Connection {
public:
    SqliteConnection(sqlite3* db, bool memory) : db_(db) {
        guard_.memory = memory;
        sqlite3_progress_handler(db_, 1000, on_progress, &watch_);
    }
    ~SqliteConnection() override { sqlite3_close_v2(db_); }

    Status execute(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait,
                   std::int64_t& affected) override {
        platform::before_blocking();
        sqlite3_stmt* statement = nullptr;
        if (auto status = prepare(sql, parameters, wait, statement); !status.ok()) return status;
        const bool read_only = sqlite3_stmt_readonly(statement) != 0;
        int code;
        do {
            code = step(statement, wait);
        } while (code == SQLITE_ROW);
        Status status;
        if (code != SQLITE_DONE) status = failure(code, wait);
        forget(statement);
        sqlite3_finalize(statement);
        if (status.ok()) affected = read_only ? 0 : sqlite3_changes64(db_);
        return status;
    }

    Status open(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait,
                std::unique_ptr<Cursor>& cursor) override {
        sqlite3_stmt* statement = nullptr;
        if (auto status = prepare(sql, parameters, wait, statement); !status.ok()) return status;
        std::vector<std::string> columns;
        const int count = sqlite3_column_count(statement);
        for (int i = 0; i < count; ++i) {
            const char* name = sqlite3_column_name(statement, i);
            columns.emplace_back(name ? name : "");
        }
        cursor = std::make_unique<SqliteCursor>(*this, statement, std::move(columns));
        return Status::success();
    }

    // Every SQLite transaction is serializable, and every commit is synced
    // to disk (the bundled library's default for WAL), so the options ask
    // for nothing more.
    Status begin(const TransactionOptions&, const Wait& wait) override {
        // IMMEDIATE takes the write lock at once, so a transaction never
        // fails later on upgrading a read lock (docs/runtime/Sql.md). A
        // read-only lease never writes, and query_only refuses IMMEDIATE.
        platform::before_blocking();
        return run(guard_.read_only ? "BEGIN DEFERRED" : "BEGIN IMMEDIATE", wait);
    }

    Status set_read_only(const Wait& wait) override {
        guard_.host = true;
        auto status = run("PRAGMA query_only=1", wait);
        guard_.host = false;
        if (status.ok()) guard_.read_only = true;
        return status;
    }

    Status commit(const Wait& wait) override {
        platform::before_blocking();
        auto status = run("COMMIT", wait);
        if (!status.ok() && !sqlite3_get_autocommit(db_)) {
            // A failed COMMIT (a deferred constraint, a busy reader) leaves
            // the transaction open; it ends rolled back, as on PostgreSQL.
            Wait cleanup;
            cleanup.deadline = Clock::now() + std::chrono::seconds(5);
            (void)run("ROLLBACK", cleanup);
            if (status.code == host_error::other) status.code = host_error::outcome_unknown;
        }
        return status;
    }

    Status rollback(const Wait& wait) override {
        if (sqlite3_get_autocommit(db_)) return Status::success(); // SQLite already rolled it back.
        platform::before_blocking();
        return run("ROLLBACK", wait);
    }

    Status execute_script(std::string_view sql, const Wait& wait) override {
        guard_.refusal.clear();
        watch_.wait = &wait;
        sqlite3_busy_timeout(db_, busy_milliseconds(wait));
        char* message = nullptr;
        const std::string text(sql);
        guard_.script = true;
        const int code = sqlite3_exec(db_, text.c_str(), nullptr, nullptr, &message);
        guard_.script = false;
        watch_.wait = nullptr;
        Status status;
        if (code != SQLITE_OK) {
            status = classify(code, message ? message : sqlite3_errstr(code), wait);
        }
        sqlite3_free(message);
        return status;
    }

    bool reset(const Wait& wait) override {
        if (open_statements_ != 0 || guard_.session_changed) return false;
        if (!sqlite3_get_autocommit(db_) && !run("ROLLBACK", wait).ok()) return false;
        if (guard_.read_only) {
            guard_.host = true;
            const bool restored = run("PRAGMA query_only=0", wait).ok();
            guard_.host = false;
            if (!restored) return false;
            guard_.read_only = false;
        }
        return sqlite3_get_autocommit(db_) != 0;
    }

    bool usable() const override { return true; }
    std::string_view provider() const override { return "sqlite"; }

    // One step, with the deadline in force. A plain VACUUM steps with its
    // internal attach allowed: the limit on attached databases is 1 and the
    // authorizer lets an attach of '' through, for this step only.
    int step(sqlite3_stmt* statement, const Wait& wait) {
        if (wait.expired() || wait.cancel_requested()) return SQLITE_INTERRUPT;
        watch_.wait = &wait;
        sqlite3_busy_timeout(db_, busy_milliseconds(wait));
        const bool vacuum = statement == plain_vacuum_;
        if (vacuum) {
            sqlite3_limit(db_, SQLITE_LIMIT_ATTACHED, 1);
            guard_.vacuuming = true;
        }
        const int code = sqlite3_step(statement);
        if (vacuum) {
            guard_.vacuuming = false;
            sqlite3_limit(db_, SQLITE_LIMIT_ATTACHED, 0);
        }
        watch_.wait = nullptr;
        return code;
    }

    // A statement about to be finalized is no longer the plain VACUUM.
    void forget(sqlite3_stmt* statement) {
        if (statement == plain_vacuum_) plain_vacuum_ = nullptr;
    }

    Status failure(int code, const Wait& wait) const { return classify(code, sqlite3_errmsg(db_), wait); }

    Status classify(int code, std::string message, const Wait& wait) const {
        const int primary = code & 0xff;
        switch (primary) {
        case SQLITE_CONSTRAINT:
            return Status::failure(host_error::constraint_violation, std::move(message));
        case SQLITE_INTERRUPT:
            return wait.interrupted();
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            if (code == SQLITE_BUSY_SNAPSHOT) return Status::failure(host_error::serialization, std::move(message));
            if (wait.expired()) return wait.interrupted();
            return Status::failure(host_error::busy, std::move(message));
        case SQLITE_TOOBIG:
            return Status::failure(host_error::too_large, std::move(message) + " (the pool's bound on one value is " +
                                                              std::to_string(max_value_bytes_) + " bytes)");
        case SQLITE_NOMEM:
            return Status::failure(host_error::too_large,
                                   "the statement needs more memory than SQLite may hold in this host (" +
                                       std::to_string(sqlite3_hard_heap_limit64(-1)) +
                                       " bytes for every pool together)");
        case SQLITE_ERROR:
        case SQLITE_MISMATCH:
        case SQLITE_RANGE:
        case SQLITE_MISUSE:
            return Status::failure(host_error::invalid_input, std::move(message));
        case SQLITE_AUTH:
            if (!guard_.refusal.empty()) return Status::failure(host_error::unsupported, guard_.refusal);
            return Status::failure(host_error::permission_denied, std::move(message));
        case SQLITE_READONLY:
        case SQLITE_PERM:
            return Status::failure(host_error::permission_denied, std::move(message));
        case SQLITE_CANTOPEN:
            return Status::failure(host_error::not_found, std::move(message));
        default:
            return Status::failure(host_error::other, std::move(message));
        }
    }

    // Refuses what reaches other files and marks session state from now on,
    // and bounds one value and one statement's text to `max_value_bytes`.
    // Called after the pool's own setup pragmas, which are not session state.
    Status guard(std::size_t max_value_bytes) {
        int value = 0;
        max_value_bytes_ = max_value_bytes;
        const auto bound = static_cast<int>(std::min<std::size_t>(max_value_bytes, max_max_value_bytes));
        sqlite3_limit(db_, SQLITE_LIMIT_LENGTH, bound);
        sqlite3_limit(db_, SQLITE_LIMIT_SQL_LENGTH, bound);
        if (sqlite3_limit(db_, SQLITE_LIMIT_LENGTH, -1) != bound || sqlite3_limit(db_, SQLITE_LIMIT_SQL_LENGTH, -1) != bound) {
            return Status::failure(host_error::other, "cannot bound the connection's values");
        }
        sqlite3_limit(db_, SQLITE_LIMIT_ATTACHED, 0);
        if (sqlite3_db_config(db_, SQLITE_DBCONFIG_DEFENSIVE, 1, &value) != SQLITE_OK || value != 1 ||
            sqlite3_db_config(db_, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &value) != SQLITE_OK || value != 0 ||
            sqlite3_db_config(db_, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, &value) != SQLITE_OK || value != 0 ||
            sqlite3_set_authorizer(db_, authorize, &guard_) != SQLITE_OK) {
            return Status::failure(host_error::other, "cannot restrict the connection");
        }
        return Status::success();
    }

    void statement_opened() { ++open_statements_; }
    void statement_closed() { --open_statements_; }

private:
    Status run(const char* sql, const Wait& wait) {
        sqlite3_stmt* statement = nullptr;
        int code = sqlite3_prepare_v2(db_, sql, -1, &statement, nullptr);
        if (code != SQLITE_OK) return failure(code, wait);
        code = step(statement, wait);
        Status status;
        if (code != SQLITE_DONE && code != SQLITE_ROW) status = failure(code, wait);
        sqlite3_finalize(statement);
        return status;
    }

    Status prepare(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait,
                   sqlite3_stmt*& statement) {
        if (wait.expired() || wait.cancel_requested()) return wait.interrupted();
        const char* tail = nullptr;
        guard_.refusal.clear();
        int code = sqlite3_prepare_v3(db_, sql.data(), static_cast<int>(sql.size()), 0, &statement, &tail);
        if (code != SQLITE_OK) return failure(code, wait);
        if (!statement) return Status::failure(host_error::invalid_input, "the SQL text holds no statement");
        // Only white space and comments may follow the one statement.
        const std::string_view rest(tail, static_cast<std::size_t>(sql.data() + sql.size() - tail));
        if (!rest.empty()) {
            sqlite3_stmt* next = nullptr;
            const std::string remaining(rest);
            const int more = sqlite3_prepare_v2(db_, remaining.c_str(), -1, &next, nullptr);
            const bool another = more != SQLITE_OK || next != nullptr;
            sqlite3_finalize(next);
            if (another) {
                sqlite3_finalize(statement);
                statement = nullptr;
                return Status::failure(host_error::invalid_input, "one statement per call; a migration may hold several");
            }
        }
        if (auto status = bind(statement, parameters); !status.ok()) {
            sqlite3_finalize(statement);
            statement = nullptr;
            return status;
        }
        plain_vacuum_ = plain_vacuum(statement) ? statement : nullptr;
        return Status::success();
    }

    // Binds $1 .. $n by name. Any other placeholder form, a number above n,
    // or a parameter the statement does not use is InvalidInput.
    Status bind(sqlite3_stmt* statement, const std::vector<Value>& parameters) {
        const int count = sqlite3_bind_parameter_count(statement);
        std::vector<bool> used(parameters.size(), false);
        for (int index = 1; index <= count; ++index) {
            const char* raw = sqlite3_bind_parameter_name(statement, index);
            const std::string_view name = raw ? raw : "?";
            std::size_t number = 0;
            bool valid = name.size() >= 2 && name[0] == '$' && name[1] != '0' && name.size() <= 7;
            for (std::size_t i = 1; valid && i < name.size(); ++i) {
                if (name[i] < '0' || name[i] > '9') valid = false;
                else number = number * 10 + static_cast<std::size_t>(name[i] - '0');
            }
            if (!valid) {
                return Status::failure(host_error::invalid_input,
                                       "placeholder " + std::string(name) + ": write $1, $2, ... for parameters");
            }
            if (number > parameters.size()) {
                return Status::failure(host_error::invalid_input,
                                       "placeholder $" + std::to_string(number) + " has no parameter; " +
                                           std::to_string(parameters.size()) + " given");
            }
            used[number - 1] = true;
            const auto& value = parameters[number - 1];
            int code = SQLITE_OK;
            switch (value.kind) {
            case nvm::sql_kind::null:
                code = sqlite3_bind_null(statement, index);
                break;
            case nvm::sql_kind::boolean:
            case nvm::sql_kind::integer:
                code = sqlite3_bind_int64(statement, index, value.integer);
                break;
            case nvm::sql_kind::real:
                code = sqlite3_bind_double(statement, index, value.real);
                break;
            case nvm::sql_kind::text:
                code = sqlite3_bind_text64(statement, index, value.bytes.data(), value.bytes.size(), SQLITE_TRANSIENT,
                                           SQLITE_UTF8);
                break;
            case nvm::sql_kind::bytes:
                code = sqlite3_bind_blob64(statement, index, value.bytes.data(), value.bytes.size(), SQLITE_TRANSIENT);
                break;
            default:
                code = SQLITE_MISMATCH;
                break;
            }
            if (code != SQLITE_OK) return classify(code, sqlite3_errstr(code), Wait{});
        }
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (!used[i]) {
                return Status::failure(host_error::invalid_input,
                                       "parameter $" + std::to_string(i + 1) + " is not used by the statement");
            }
        }
        return Status::success();
    }

    sqlite3* db_;
    Watch watch_;
    int open_statements_ = 0;
    std::size_t max_value_bytes_ = default_max_value_bytes;
    Guard guard_;
    // The statement, if any, that is a plain VACUUM (see step).
    sqlite3_stmt* plain_vacuum_ = nullptr;
};

SqliteCursor::~SqliteCursor() {
    connection_.forget(statement_);
    sqlite3_finalize(statement_);
    if (started_) connection_.statement_closed();
}

Status SqliteCursor::fetch(std::size_t max, std::size_t budget, const Wait& wait, std::vector<Value>& values,
                           bool& more) {
    if (!started_) {
        started_ = true;
        connection_.statement_opened();
    }
    const auto columns = static_cast<int>(columns_.size());
    std::size_t rows = 0;
    std::size_t bytes = 0;
    // The statement runs even when no row is wanted.
    while (!done_ && (rows < max || !pending_)) {
        if (!pending_) {
            const int code = connection_.step(statement_, wait);
            if (code == SQLITE_DONE) {
                done_ = true;
                break;
            }
            if (code != SQLITE_ROW) {
                done_ = true;
                return connection_.failure(code, wait);
            }
            pending_ = true;
        }
        if (rows == max) break;
        std::size_t size = 0;
        for (int i = 0; i < columns; ++i) {
            // Only text and blobs have a payload; asking an INTEGER or REAL
            // column for its bytes would convert it to text.
            const int type = sqlite3_column_type(statement_, i);
            size += type == SQLITE_TEXT || type == SQLITE_BLOB
                        ? channel_bytes(nvm::sql_kind::bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement_, i)))
                        : channel_bytes(nvm::sql_kind::integer, 0);
        }
        if (rows > 0 && bytes + size > budget) break;
        if (size > budget) {
            // One row larger than a page: refused before it is copied, and
            // skipped, so a cursor goes on with the next row.
            pending_ = false;
            return Status::failure(host_error::too_large, "one row holds more than " + std::to_string(budget) +
                                                              " bytes, more than the channel carries; a cursor skips the row");
        }
        bytes += size;
        for (int i = 0; i < columns; ++i) {
            Value value;
            switch (sqlite3_column_type(statement_, i)) {
            case SQLITE_INTEGER:
                value.kind = nvm::sql_kind::integer;
                value.integer = sqlite3_column_int64(statement_, i);
                break;
            case SQLITE_FLOAT:
                value.kind = nvm::sql_kind::real;
                value.real = sqlite3_column_double(statement_, i);
                break;
            case SQLITE_TEXT: {
                const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement_, i));
                value.bytes.assign(text ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(statement_, i)));
                // Text that is not UTF-8 cannot be a Neura string.
                value.kind = nvr::valid_utf8(value.bytes) ? nvm::sql_kind::text : nvm::sql_kind::bytes;
                break;
            }
            case SQLITE_BLOB: {
                const auto* blob = static_cast<const char*>(sqlite3_column_blob(statement_, i));
                value.kind = nvm::sql_kind::bytes;
                if (blob) value.bytes.assign(blob, static_cast<std::size_t>(sqlite3_column_bytes(statement_, i)));
                break;
            }
            default:
                break;
            }
            values.push_back(std::move(value));
        }
        pending_ = false;
        ++rows;
    }
    more = pending_;
    return Status::success();
}

// sqlite:<path>; sqlite::memory: is one private in-memory database, so its
// pool has one connection.
std::string sqlite_path(const PoolConfig& config) { return config.url.substr(7); }

} // namespace

// SQLite's memory in this host is bounded as a whole (set_memory_bytes):
// SQLite counts its allocations only with its memory statistics on, which
// the build leaves off by default, so they are turned on before SQLite is
// first used. The bound is process-wide, the only form SQLite has: a
// statement that would pass it fails with TooLarge, and while one holds much
// of it, others may fail the same way. The soft limit makes the page caches
// give memory back before the hard one is reached.
// SQLite may already have been started without its statistics, in which
// case the limit would have no effect: then no pool opens.
bool bound_sqlite_memory() {
    static bool bounded = false;
    static std::once_flag once;
    std::call_once(once, [] {
        (void)sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1);
        if (sqlite3_initialize() != SQLITE_OK) return;
        void* probe = sqlite3_malloc(64);
        bounded = probe && sqlite3_memory_used() > 0;
        sqlite3_free(probe);
        sqlite3_hard_heap_limit64(static_cast<sqlite3_int64>(default_memory_bytes));
        sqlite3_soft_heap_limit64(static_cast<sqlite3_int64>(default_memory_bytes / 2));
    });
    return bounded;
}

void set_memory_bytes(std::uint64_t bytes) {
    if (!bound_sqlite_memory()) throw std::runtime_error("SQLite's memory cannot be bounded in this process");
    const auto limit = static_cast<sqlite3_int64>(std::clamp(bytes, min_memory_bytes, max_memory_bytes));
    // The soft limit first, so it never stands above the hard one, which
    // would leave it without effect.
    if (limit < sqlite3_hard_heap_limit64(-1)) {
        sqlite3_soft_heap_limit64(limit / 2);
        sqlite3_hard_heap_limit64(limit);
    } else {
        sqlite3_hard_heap_limit64(limit);
        sqlite3_soft_heap_limit64(limit / 2);
    }
}

Status open_sqlite(const PoolConfig& config, const Wait& wait, std::unique_ptr<Connection>& connection) {
    if (!bound_sqlite_memory()) {
        return Status::failure(host_error::other, "pool " + config.name + ": SQLite's memory cannot be bounded");
    }
    const auto path = sqlite_path(config);
    sqlite3* db = nullptr;
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_EXRESCODE;
    const int code = sqlite3_open_v2(path.c_str(), &db, flags, nullptr);
    if (code != SQLITE_OK) {
        std::string message = db ? sqlite3_errmsg(db) : sqlite3_errstr(code);
        sqlite3_close_v2(db);
        return Status::failure(host_error::connection_refused, "cannot open " + path + ": " + message);
    }
    sqlite3_extended_result_codes(db, 1);
    auto opened = std::make_unique<SqliteConnection>(db, path == ":memory:");
    const char* setup = path == ":memory:" ? "PRAGMA foreign_keys = ON;"
                                           : "PRAGMA journal_mode = WAL; PRAGMA foreign_keys = ON;";
    if (auto status = opened->execute_script(setup, wait); !status.ok()) {
        status.detail = "cannot set up " + path + ": " + status.detail;
        status.code = host_error::connection_refused;
        return status;
    }
    if (auto status = opened->guard(config.max_value_bytes); !status.ok()) {
        status.code = host_error::connection_refused;
        return status;
    }
    connection = std::move(opened);
    return Status::success();
}

} // namespace neura::sql
