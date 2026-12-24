// The PostgreSQL provider: libpq 18.7 in non-blocking mode, against servers
// 16, 17 and 18. Statements are sent with PQsendQueryParams and read in
// single-row mode, so a cursor holds one row at a time; the provider polls
// the connection's socket until the statement's deadline and then cancels
// it with a bounded PQcancelPoll loop. A read of a read-only lease travels with its
// transaction in one pipeline segment. Built only with
// NEURA_ENABLE_POSTGRES; without it every PostgreSQL pool is refused with
// Unsupported.

#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "sql/sql_providers.hpp"

#ifdef NEURA_SQL_POSTGRES
#include "platform/blocking_hook.hpp"
#include "platform/socket.hpp"
#include "sql/lexical.hpp"
#include <libpq-fe.h>
#endif

#include <cstdlib>
#include <string>
#include <vector>
#if defined(NEURA_SQL_POSTGRES) && !defined(_WIN32)
extern char** environ;
#endif

#include <array>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <charconv>
#include <cmath>
#include <cstring>
#include <map>
#include <memory_resource>
#include <utility>
#ifdef __APPLE__
#include <locale>
#include <sstream>
#endif

namespace neura::sql {

namespace host_error = nvm::host_error;

Status classify_postgres_error(const PostgresError& error) {
    const auto& state = error.state;
    const auto& message = error.message;
    if (state.starts_with("23")) {
        return Status::failure(host_error::constraint_violation, error.constraint.empty() ? message : error.constraint);
    }
    if (state == "40001" || state == "40P01") return Status::failure(host_error::serialization, message);
    if (state == "57014") return Status::failure(host_error::cancelled, message);
    if (state == "25P02") {
        return Status::failure(host_error::invalid_input, "a statement of the transaction failed; roll it back");
    }
    if (state == "08P01") return Status::failure(host_error::invalid_input, message);
    if (state.starts_with("08") || state == "57P01" || state == "57P02" || state == "57P03") {
        return Status::failure(host_error::connection_reset, message);
    }
    if (state.starts_with("53")) return Status::failure(host_error::busy, message);
    if (state.starts_with("28") || state == "42501") return Status::failure(host_error::permission_denied, message);
    if (state.starts_with("22")) {
        // A data exception's message quotes the value that failed, such as
        // `invalid input syntax for type uuid: "..."`: the detail is the
        // SQLSTATE and a fixed text, with the column when the server names
        // one, and never the value (docs/runtime/Sql.md, "Errors").
        std::string detail = "invalid data value";
        if (!error.column.empty()) detail += " for column " + error.column;
        return Status::failure(host_error::invalid_input, detail + " (SQLSTATE " + state + ")");
    }
    if (state.starts_with("42") || state.starts_with("0A") || state.starts_with("2")) {
        return Status::failure(host_error::invalid_input, message);
    }
    return Status::failure(host_error::other, message);
}

#ifndef NEURA_SQL_POSTGRES

#ifdef _WIN32
constexpr auto postgres_unavailable = "this build has no PostgreSQL adapter (a Windows limit of 0.3.1)";
#endif

bool postgres_available() { return false; }

void forget_postgres_environment() {}

Status check_postgres_url(const PoolConfig& config) {
    if (config.url.starts_with("postgresql://") || config.url.starts_with("postgres://") ||
        config.url.find('=') != std::string::npos) {
#ifdef _WIN32
        return Status::failure(host_error::unsupported, postgres_unavailable);
#else
        return Status::failure(host_error::unsupported,
                               "this build has no PostgreSQL provider; configure it with -DNEURA_ENABLE_POSTGRES=ON");
#endif
    }
    return Status::failure(host_error::invalid_input, "the url is sqlite:<path> or a postgresql:// URI");
}

Status open_postgres(const PoolConfig&, const Wait&, std::unique_ptr<Connecting>&, std::unique_ptr<Connection>&) {
#ifdef _WIN32
    return Status::failure(host_error::unsupported, postgres_unavailable);
#else
    return Status::failure(host_error::unsupported, "this build has no PostgreSQL provider");
#endif
}

#else

bool postgres_available() { return true; }

// Connection parameters come from the pool's URL only. libpq fills every
// parameter the URL leaves out from a PG* environment variable (PGHOST,
// PGHOSTADDR, PGPORT, PGSERVICE, PGSSLMODE, PGSSLROOTCERT, PGSSLCERT,
// PGSSLKEY, PGPASSFILE, PGOPTIONS, ...), reads PGREQUIRESSL, finds service
// files through PGSERVICEFILE and PGSYSCONFDIR, and sends PGDATESTYLE, PGTZ
// and PGGEQO to the server at startup. The provider removes the variables
// instead of passing each parameter explicitly, because libpq takes an empty
// value as "not given" and falls back to the environment: a parameter
// without a compiled default (hostaddr, service, passfile, sslcert, sslkey,
// sslrootcert, options, ...) cannot be held unset by an explicit value.
// Every variable whose name starts with PG is removed, so one that a later
// libpq reads is covered as well. The engine does this when it is built,
// which neura run, neura test and the server host do before the program
// runs and before they start threads that serve it, since changing the
// environment while another thread reads it is a data race. A
// password_env setting is read before that. The program's env service, and
// any process the host starts afterwards, no longer see those variables.
// libpq still reads the files it finds through the home directory
// (~/.pgpass, ~/.postgresql/, ~/.pg_service.conf) unless the URL names
// others: they are the host user's own configuration, not the environment.
// open_postgres refuses to connect if one has come back.
void forget_postgres_environment() {
    std::vector<std::string> names;
#ifdef _WIN32
    char** entries = _environ;
#else
    char** entries = environ;
#endif
    for (char** entry = entries; entry && *entry; ++entry) {
        const std::string_view text(*entry);
        if (!text.starts_with("PG")) continue;
        names.emplace_back(text.substr(0, text.find('=')));
    }
    for (const auto& name : names) {
#ifdef _WIN32
        _putenv_s(name.c_str(), "");
#else
        unsetenv(name.c_str());
#endif
    }
}


namespace {

// The extended protocol accepts only one statement. Leave transaction
// control and utility commands to the host; PostgreSQL, not this first-word
// check, enforces read-only access inside a query (including WITH bodies).
bool read_query(std::string_view sql) {
    while (!sql.empty()) {
        const auto start = sql.find_first_not_of(" \t\r\n\f\v");
        if (start == sql.npos) return false;
        sql.remove_prefix(start);
        if (!sql.starts_with("--") && !sql.starts_with("/*")) break;
        const auto end = lexical::skip_quoted(sql, 0, true);
        if (end == sql.npos) return false;
        sql.remove_prefix(end);
    }
    std::size_t n = 0;
    while (n < sql.size() && (lexical::identifier_char(sql[n]) || sql[n] == '$')) ++n;
    if (n > 6) return false;
    std::string word(sql.substr(0, n));
    for (auto& c : word) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return word == "select" || word == "with" || word == "values" || word == "table" || word == "show";
}

// A simple-query script can contain several statements. Checking the
// transaction status after the last one is too late: a COMMIT halfway
// through would leave permanent changes even when a later statement fails.
Status check_script(std::string_view script, bool backslash_strings) {
    bool first = true;
    bool prepare = false;
    bool begin = false;
    unsigned atomic = 0;
    for (std::size_t i = 0; i < script.size();) {
        const auto tail = script.substr(i);
        const auto next = lexical::skip_quoted(script, i, true, backslash_strings);
        if (next == std::string_view::npos)
            return Status::failure(host_error::invalid_input, "unterminated SQL quote or comment in migration");
        if (next != i) {
            i = next;
            if (tail.starts_with("/*") || tail.starts_with("--")) continue;
        } else if (std::string_view(" \t\r\n\f\v").find(script[i]) != std::string_view::npos) {
            ++i;
            continue;
        } else if (lexical::identifier_start(script[i])) {
            const auto start = i++;
            while (i < script.size() && (lexical::identifier_char(script[i]) || script[i] == '$')) ++i;
            std::string word(script.substr(start, i - start));
            for (auto& c : word) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            // SQL-language routines can have a BEGIN ATOMIC ... END
            // body whose inner statements also end in semicolons.
            if (begin && word == "atomic") ++atomic;
            if (first && atomic && word == "end") --atomic;
            else if ((first && (word == "commit" || word == "end" || word == "begin" ||
                                word == "abort" || word == "rollback" || word == "start")) ||
                     (prepare && word == "transaction"))
                return Status::failure(host_error::invalid_input, "a migration cannot control its own transaction");
            begin = word == "begin";
            prepare = first && word == "prepare";
            first = false;
            continue;
        } else ++i;
        first = tail.front() == ';';
        prepare = begin = false;
    }
    return Status::success();
}

// A loopback address or a Unix socket directory. An empty entry is not:
// libpq fills it from PGHOST or a service file, which may name any host.
bool loopback(std::string_view host) {
    return host == "localhost" || host == "127.0.0.1" || host == "::1" || host.starts_with('/');
}

struct ParsedOptions {
    std::map<std::string, std::string, std::less<>> values;
};

Status parse_url(const std::string& url, ParsedOptions& parsed) {
    char* error = nullptr;
    PQconninfoOption* options = PQconninfoParse(url.c_str(), &error);
    if (!options) {
        std::string message = error ? error : "cannot parse the connection string";
        PQfreemem(error);
        while (!message.empty() && (message.back() == '\n' || message.back() == ' ')) message.pop_back();
        return Status::failure(host_error::invalid_input, message);
    }
    for (auto* option = options; option->keyword; ++option) {
        if (option->val) parsed.values[option->keyword] = option->val;
    }
    PQconninfoFree(options);
    return Status::success();
}

// Whether the URL itself names only loopback hosts: a host or hostaddr list
// whose every entry is a loopback address or a socket directory. A URL that
// names none is not, since the environment or a service file then decides.
bool all_loopback(const ParsedOptions& parsed) {
    bool named = false;
    for (const auto* key : {"host", "hostaddr"}) {
        const auto found = parsed.values.find(key);
        if (found == parsed.values.end()) continue;
        named = true;
        std::string_view rest = found->second;
        while (true) {
            const auto comma = rest.find(',');
            if (!loopback(rest.substr(0, comma))) return false;
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return named;
}

// Waits for the connection's socket: 1 ready, 0 when the wait ended, -1 on
// an error. Waits in slices so that a cancel request is seen; without a
// thread where the request's event loop can wait for it.
int wait_socket(int descriptor, short events, const Wait& wait) {
    // PQsocket exposes an int, with -1 for no socket. On Windows this is the
    // same conversion to SOCKET that libpq's own FD_SET uses in PQsocketPoll.
    const auto socket = static_cast<platform::native_socket>(descriptor);
    if (socket == platform::invalid_socket) return -1;
    platform::PollItem entry{socket, events, 0};
    for (;;) {
        if (wait.cancel_requested()) return 0;
        const int left = milliseconds_left(wait);
        if (left == 0) return 0;
#ifdef __linux__
        const auto waited = platform::wait_descriptor(
            descriptor, events, Clock::now() + std::chrono::milliseconds(std::min(left, 50)));
        if (waited == platform::Waited::Ready) return 1;
        if (waited == platform::Waited::TimedOut) continue;
#endif
        platform::before_blocking();
        const int ready = platform::poll(std::span(&entry, 1), std::min(left, 50));
        if (ready > 0) return (entry.revents & platform::poll_invalid) ? -1 : 1;
        if (ready < 0 && !platform::last_socket_error().interrupted()) return -1;
    }
}

int wait_socket(PGconn* connection, short events, const Wait& wait) {
    return wait_socket(PQsocket(connection), events, wait);
}

// The time a cancel request has in all: to connect, to be sent, and for the
// server to close its connection, which says that it was received. It starts
// when the statement's own time has ended and holds up the request's answer,
// the pool's place and the host's shutdown, so it is short; a server in reach
// needs milliseconds. libpq's own limit, connect_timeout, applies to its
// blocking calls only.
constexpr auto cancel_limit = std::chrono::seconds(1);

// Experiment (PreparedMode): whether a statement may stay prepared when its
// lease ends. 0: no; 1: yes, it returns no rows; 2: yes, it returns rows;
// 3: yes, a setting of its transaction only. Only a text without string
// literals, quoted names, comments and calls qualifies. What a view, trigger,
// policy or operator behind it does is not visible here.
int kept_kind(std::string_view sql) {
    if (sql == "SET TRANSACTION ISOLATION LEVEL READ COMMITTED" || sql == "SET LOCAL synchronous_commit = on") return 3;
    if (sql.size() > 4096) return 0;
    std::vector<std::string> words;
    for (std::size_t i = 0; i < sql.size();) {
        const char c = sql[i];
        const auto ident = [](char x) { return (x >= 'a' && x <= 'z') || (x >= 'A' && x <= 'Z') || (x >= '0' && x <= '9') || x == '_'; };
        if (static_cast<unsigned char>(c) >= 128 || c == '\'' || c == '"' || c == ';' || c == '\\') return 0;
        if ((c == '-' && sql.substr(i, 2) == "--") || (c == '/' && sql.substr(i, 2) == "/*")) return 0;
        if (c == '$' && !(i + 1 < sql.size() && sql[i + 1] >= '0' && sql[i + 1] <= '9')) return 0;
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') { ++i; continue; }
        if (ident(c)) {
            std::string w;
            for (; i < sql.size() && ident(sql[i]); ++i) w += static_cast<char>(sql[i] >= 'A' && sql[i] <= 'Z' ? sql[i] + 32 : sql[i]);
            words.push_back(w);
        } else { words.emplace_back(1, c); ++i; }
    }
    if (words.empty()) return 0;
    const auto& first = words[0];
    if (first != "select" && first != "insert" && first != "update" && first != "delete") return 0;
    static const std::set<std::string, std::less<>> calls{"values", "in", "and", "or", "not", "where", "on", "select", "from", "exists", "by", "limit",
        "offset", "having", "set", "as", "using", "any", "all", "count", "sum", "min", "max", "coalesce", "returning", "when", "then", "else", "over"};
    bool returning = false;
    for (std::size_t i = 0; i < words.size(); ++i) {
        returning |= words[i] == "returning";
        if (words[i].starts_with("pg_") || words[i] == "null" || words[i] == "operator" || words[i] == "information_schema") return 0;
        if (words[i] != "(" || i == 0) continue;
        const auto& before = words[i - 1];
        const char c = before.back();
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') || calls.contains(before)) continue;
        // The column list of INSERT INTO [schema.]table (
        if (first == "insert" && ((i == 3 && words[1] == "into") || (i == 5 && words[1] == "into" && words[3] == "."))) continue;
        return 0; // A function, perhaps the program's own.
    }
    return first == "select" || returning ? 2 : 1;
}

std::string trimmed(const char* text) {
    std::string message = text ? text : "";
    while (!message.empty() && (message.back() == '\n' || message.back() == ' ')) message.pop_back();
    return message;
}

// The type names of the column types that do not convert, for the
// Unsupported detail.
std::string type_name(Oid type) {
    switch (type) {
    case 18: return "char";
    case 19: return "name";
    case 26: return "oid";
    case 114: return "json";
    case 142: return "xml";
    case 650: return "cidr";
    case 790: return "money";
    case 869: return "inet";
    case 1082: return "date";
    case 1083: return "time";
    case 1114: return "timestamp";
    case 1186: return "interval";
    case 1266: return "timetz";
    case 1560: return "bit";
    case 1562: return "varbit";
    case 3802: return "jsonb";
    default: return "type oid " + std::to_string(type);
    }
}

bool supported(Oid type) {
    switch (type) {
    case 16:   // bool
    case 17:   // bytea
    case 20:   // int8
    case 21:   // int2
    case 23:   // int4
    case 25:   // text
    case 700:  // float4
    case 701:  // float8
    case 1042: // bpchar
    case 1043: // varchar
    case 1184: // timestamptz, as text
    case 1700: // numeric, as text
    case 2950: // uuid, as text
        return true;
    default:
        return false;
    }
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// One field of a text-format row.
bool convert(Oid type, const char* text, int length, Value& value) {
    const std::string_view field(text, static_cast<std::size_t>(length));
    switch (type) {
    case 16:
        value.kind = nvm::sql_kind::boolean;
        value.integer = field == "t" ? 1 : 0;
        return field == "t" || field == "f";
    case 20:
    case 21:
    case 23: {
        value.kind = nvm::sql_kind::integer;
        const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), value.integer);
        return error == std::errc{} && end == field.data() + field.size();
    }
    case 700:
    case 701: {
        value.kind = nvm::sql_kind::real;
        if (field == "NaN") value.real = std::nan("");
        else if (field == "Infinity") value.real = HUGE_VAL;
        else if (field == "-Infinity") value.real = -HUGE_VAL;
        else {
#ifdef __APPLE__
            // Xcode 16's libc++ has no floating-point from_chars; the C
            // locale's stream conversion reads PostgreSQL's float8 text
            // (correctly rounded, through strtod) and must use every byte.
            std::istringstream stream{std::string(field)};
            stream.imbue(std::locale::classic());
            stream >> value.real;
            if (stream.fail() || stream.peek() != std::char_traits<char>::eof()) return false;
#else
            const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), value.real);
            if (error != std::errc{} || end != field.data() + field.size()) return false;
#endif
        }
        return true;
    }
    case 17: {
        value.kind = nvm::sql_kind::bytes;
        if (!field.starts_with("\\x") || field.size() % 2 != 0) return false;
        value.bytes.reserve((field.size() - 2) / 2);
        for (std::size_t i = 2; i < field.size(); i += 2) {
            const int high = hex_digit(field[i]);
            const int low = hex_digit(field[i + 1]);
            if (high < 0 || low < 0) return false;
            value.bytes.push_back(static_cast<char>(high * 16 + low));
        }
        return true;
    }
    default:
        value.kind = nvr::valid_utf8(field) ? nvm::sql_kind::text : nvm::sql_kind::bytes;
        value.bytes.assign(field);
        return true;
    }
}

class PostgresConnection;

class PostgresCursor final : public Cursor {
public:
    PostgresCursor(PostgresConnection& connection, PGresult* first, std::vector<std::string> columns,
                   std::vector<Oid> types)
        : connection_(connection), pending_(first), columns_(std::move(columns)), types_(std::move(types)),
          done_(first == nullptr) {}
    ~PostgresCursor() override;

    const std::vector<std::string>& columns() const override { return columns_; }
    Status fetch(std::size_t max, std::size_t budget, const Wait& wait, std::vector<Value>& values,
                 bool& more) override;

private:
    PostgresConnection& connection_;
    PGresult* pending_; // A row result not yet returned, or the end.
    std::vector<std::string> columns_;
    std::vector<Oid> types_;
    bool done_ = false;
};

class PostgresConnection final : public Connection {
public:
    PostgresConnection(PGconn* connection, std::size_t max_value_bytes, PreparedMode prepared)
        : connection_(connection), max_value_bytes_(max_value_bytes),
          prepared_(prepared == PreparedMode::SafeChecked      ? PreparedMode::Safe
                    : prepared == PreparedMode::GuardedChecked ? PreparedMode::Guarded
                                                               : prepared),
          checked_(prepared == PreparedMode::SafeChecked || prepared == PreparedMode::GuardedChecked) {}
    ~PostgresConnection() override { PQfinish(connection_); }

    Status execute(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait,
                   std::int64_t& affected) override {
        // Row by row even here: the rows of a query are dropped as they
        // come instead of being held whole by libpq.
        if (auto status = send(sql, parameters, wait, true); !status.ok()) return status;
        Status status;
        affected = 0;
        while (PGresult* result = next(wait, status)) {
            if (status.ok() && PQresultStatus(result) == PGRES_SINGLE_TUPLE) {
                if (auto refused = refuse_row(result); !refused.ok()) {
                    PQclear(result);
                    return refused;
                }
            }
            if (status.ok()) {
                status = check(result, wait);
                // INSERT, UPDATE, DELETE and MERGE count their rows, with or
                // without RETURNING; a query affects none, as on SQLite.
                const std::string_view tag = PQcmdStatus(result);
                const char* count = PQcmdTuples(result);
                if (status.ok() && count && *count && !tag.starts_with("SELECT")) {
                    affected = std::strtoll(count, nullptr, 10);
                }
            }
            PQclear(result);
        }
        finish_read(wait);
        return status;
    }

    // libpq receives a whole row before returning it, and keeps an input
    // buffer as large as the largest message it received until the
    // connection closes. A row larger than the pool's bound on one value is
    // TooLarge, and the connection is not used again, so the pool closes it
    // and the memory is given back.
    Status refuse_row(PGresult* row) {
        std::size_t size = 0;
        for (int i = 0; i < PQnfields(row); ++i) size += static_cast<std::size_t>(PQgetlength(row, 0, i));
        if (size <= max_value_bytes_) return Status::success();
        broken_ = true;
        return Status::failure(host_error::too_large, "a row holds more than the pool's bound on one value, " +
                                                          std::to_string(max_value_bytes_) +
                                                          " bytes; the connection is closed to give back its memory");
    }

    Status open(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait,
                std::unique_ptr<Cursor>& cursor) override {
        if (auto status = send(sql, parameters, wait, true); !status.ok()) return status;
        Status status;
        PGresult* first = next(wait, status);
        if (!first) return status.ok() ? Status::failure(host_error::other, "no result") : status;
        status = check(first, wait);
        if (!status.ok() && guarded() && used_kept_ && read_only_ && !explicit_read_) {
            // Nothing of the statement has run: its table changed, or the
            // program removed it. It goes again as its text.
            const char* state = PQresultErrorField(first, PG_DIAG_SQLSTATE);
            if (state && (std::string_view(state) == "0A000" || std::string_view(state) == "26000")) {
                PQclear(first);
                drain(wait);
                unclean();
                texts_.clear();
                return open(sql, parameters, wait, cursor);
            }
        }
        const auto kind = PQresultStatus(first);
        if (status.ok() && kind != PGRES_SINGLE_TUPLE && kind != PGRES_TUPLES_OK) {
            // A statement without rows: an empty cursor.
            PQclear(first);
            drain(wait);
            first = nullptr;
            cursor = std::make_unique<PostgresCursor>(*this, nullptr, std::vector<std::string>{}, std::vector<Oid>{});
            return Status::success();
        }
        std::vector<std::string> columns;
        std::vector<Oid> types;
        if (status.ok()) {
            const int count = PQnfields(first);
            columns.reserve(static_cast<std::size_t>(count));
            types.reserve(static_cast<std::size_t>(count));
            for (int i = 0; i < count; ++i) {
                columns.emplace_back(PQfname(first, i));
                types.push_back(PQftype(first, i));
                if (!supported(types.back())) {
                    status = Status::failure(host_error::unsupported,
                                             "column " + columns.back() + " has type " + type_name(types.back()));
                    break;
                }
            }
        }
        if (!status.ok()) {
            PQclear(first);
            drain(wait);
            return status;
        }
        if (kind == PGRES_TUPLES_OK) {
            // No row at all: the end is already here.
            PQclear(first);
            drain(wait);
            first = nullptr;
        }
        cursor = std::make_unique<PostgresCursor>(*this, first, std::move(columns), std::move(types));
        cursor_opened();
        return Status::success();
    }

    Status begin(const Wait& wait) override {
        if (!settle(wait)) return lost("the connection was lost");
        if (!read_only_) {
            // It goes out with the transaction's first statement (send), in
            // one trip: a connection that has been lost shows there.
            begin_pending_ = PQtransactionStatus(connection_) == PQTRANS_IDLE;
            return begin_pending_ ? Status::success() : command("BEGIN", wait);
        }
        auto status = begin_read(wait);
        explicit_read_ = status.ok();
        return status;
    }

    Status set_read_only(const Wait&) override {
        if (PQtransactionStatus(connection_) != PQTRANS_IDLE)
            return Status::failure(host_error::invalid_input, "a read lease needs an idle connection");
        read_only_ = true;
        return Status::success();
    }

    void set_use(LeaseUse use) override { use_ = use; }

    Status commit(const Wait& wait) override {
        if (auto status = begin_now(wait); !status.ok()) return status;
        if (!settle(wait)) return lost("the connection was lost");
        explicit_read_ = false;
        const bool failed = PQtransactionStatus(connection_) == PQTRANS_INERROR;
        if (!(use_ == LeaseUse::Transaction ? send_commit_and_reset() : send_simple("COMMIT"))) return lost_commit();
        Status status;
        std::string tag;
        bool answered = false;
        while (PGresult* result = next(wait, status)) {
            answered = true;
            if (status.ok()) {
                status = check(result, wait);
                tag = PQcmdStatus(result);
            }
            PQclear(result);
        }
        if (!answered || PQstatus(connection_) != CONNECTION_OK) return lost_commit();
        if (status.code == host_error::connection_reset) return lost_commit();
        if (status.code == host_error::timed_out || status.code == host_error::cancelled) {
            // The answer did not arrive in time: the outcome is unknown.
            broken_ = true;
            return Status::failure(host_error::outcome_unknown, "COMMIT did not complete before the deadline");
        }
        if (status.ok() && (failed || tag == "ROLLBACK")) {
            return Status::failure(host_error::invalid_input,
                                   "a statement of the transaction failed; COMMIT rolled it back");
        }
        return status;
    }

    Status rollback(const Wait& wait) override {
        if (!settle(wait)) return lost("the connection was lost");
        explicit_read_ = begin_pending_ = false;
        if (PQtransactionStatus(connection_) == PQTRANS_IDLE) return Status::success();
        return command("ROLLBACK", wait);
    }

    Status execute_script(std::string_view sql, const Wait& wait) override {
        if (read_only_) return Status::failure(host_error::permission_denied, "read leases cannot run migrations");
        if (!settle(wait)) return lost("the connection was lost");
        const auto* strings = PQparameterStatus(connection_, "standard_conforming_strings");
        if (auto status = check_script(sql, strings && std::strcmp(strings, "off") == 0); !status.ok())
            return status;
        if (auto status = begin_now(wait); !status.ok()) return status;
        unclean();
        qualified_ = false;
        if (!send_simple(std::string(sql))) return lost("cannot send the script");
        Status status;
        while (PGresult* result = next(wait, status)) {
            if (status.ok()) status = check(result, wait);
            PQclear(result);
        }
        return status;
    }

    bool reset(const Wait& wait) override {
        if (open_cursor_ || broken_ || PQstatus(connection_) != CONNECTION_OK || !settle(wait)) return false;
        // A DISCARD ALL that went out with the lease's last statement counts
        // only when the server confirmed it and nothing was sent since.
        if (!discarded_ || PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            if (PQtransactionStatus(connection_) != PQTRANS_IDLE && !command("ROLLBACK", wait).ok()) return false;
            if (guarded() && clean_ && fixed_ready_ && PQtransactionStatus(connection_) == PQTRANS_IDLE) {
                if (PQenterPipelineMode(connection_) != 1 || !queue("DISCARD ALL") || !queue_sync() || !flush(wait) ||
                    !settle(wait))
                    return false;
            }
            if (!discarded_ && (prepared_ != PreparedMode::Unreset || !fixed_ready_)) {
                if (!command("DISCARD ALL", wait).ok()) return false;
                parts_ = false;
            }
        }
        if (prepared_ != PreparedMode::Off) {
            if (prepared_ == PreparedMode::Unreset) {
                if (!fixed_ready_ && !prepare_all(wait)) return false;
            } else if (!parts_) {
                forget_prepared();
                if (qualified_ && !texts_.empty() && !prepare_all(wait)) return false;
            }
            clean_ = fixed_ready_;
            qualified_ = true;
            parts_ = false;
        }
        read_only_ = explicit_read_ = discarded_ = begin_pending_ = false;
        use_ = LeaseUse::Open;
        return PQtransactionStatus(connection_) == PQTRANS_IDLE;
    }

    bool usable() const override { return !broken_ && PQstatus(connection_) == CONNECTION_OK; }
    std::string_view provider() const override { return "postgresql"; }

    // The next result of the statement, or null at its end. Waits for the
    // socket until the deadline; then cancels the statement, gives the
    // connection up and reports TimedOut or Cancelled.
    PGresult* next(const Wait& wait, Status& status) {
        for (;;) {
            if (!PQisBusy(connection_)) {
                PGresult* result = PQgetResult(connection_);
                if (starts_copy(result)) {
                    const auto refused = refuse_copy(result);
                    if (status.ok()) status = refused;
                    return nullptr;
                }
                if (!result && PQstatus(connection_) != CONNECTION_OK) {
                    broken_ = true;
                    if (status.ok()) status = lost("the connection was lost").status;
                }
                return result;
            }
            const int ready = wait_socket(connection_, platform::poll_in, wait);
            if (ready < 0) {
                broken_ = true;
                if (status.ok()) status = lost("the connection was lost").status;
                return nullptr;
            }
            if (ready == 0) {
                if (status.ok()) status = wait.interrupted();
                cancel();
                return nullptr;
            }
            if (!PQconsumeInput(connection_)) {
                broken_ = true;
                if (status.ok()) status = lost("the connection was lost").status;
                return nullptr;
            }
        }
    }

    // Reads and discards the rest of the current statement.
    void drain(const Wait& wait) {
        Wait limit = wait;
        limit.deadline = std::min(wait.deadline, Clock::now() + std::chrono::seconds(30));
        Status ignored;
        while (PGresult* result = next(limit, ignored)) PQclear(result);
        if (!ignored.ok() && ignored.code != host_error::connection_reset) {
            // The statement could not be read to its end; the connection's
            // state is unknown.
            broken_ = true;
        }
        finish_read(limit);
    }

    Status check(PGresult* result, const Wait& wait) const {
        switch (PQresultStatus(result)) {
        case PGRES_COMMAND_OK:
        case PGRES_TUPLES_OK:
        case PGRES_SINGLE_TUPLE:
        case PGRES_TUPLES_CHUNK:
        case PGRES_EMPTY_QUERY:
            return Status::success();
        default:
            break;
        }
        const auto field = [result](int code) -> const char* { return PQresultErrorField(result, code); };
        PostgresError error;
        error.state = field(PG_DIAG_SQLSTATE) ? field(PG_DIAG_SQLSTATE) : "";
        error.message = trimmed(field(PG_DIAG_MESSAGE_PRIMARY) ? field(PG_DIAG_MESSAGE_PRIMARY)
                                                               : PQresultErrorMessage(result));
        error.constraint = field(PG_DIAG_CONSTRAINT_NAME) ? field(PG_DIAG_CONSTRAINT_NAME) : "";
        error.column = field(PG_DIAG_COLUMN_NAME) ? field(PG_DIAG_COLUMN_NAME) : "";
        if (error.state == "57014") return wait.interrupted();
        return classify_postgres_error(error);
    }

    void cursor_opened() { open_cursor_ = true; }
    void cursor_closed() { open_cursor_ = false; }

private:
    struct Lost {
        Status status;
        operator Status() const { return status; }
    };

    Lost lost(std::string detail) {
        broken_ = true;
        return {Status::failure(host_error::connection_reset, std::move(detail))};
    }

    Status lost_commit() {
        broken_ = true;
        return Status::failure(host_error::outcome_unknown,
                               "the connection failed after COMMIT was sent; the outcome is unknown");
    }

    // COPY from or to the client. libpq answers PQgetResult with this same
    // result until the data has been transferred, so no loop over results
    // may see it.
    static bool starts_copy(const PGresult* result) {
        const auto kind = PQresultStatus(result);
        return kind == PGRES_COPY_OUT || kind == PGRES_COPY_IN || kind == PGRES_COPY_BOTH;
    }

    // Ends a COPY that has begun; the library has no way to carry its data.
    // The connection is not used again. What COPY TO STDOUT still sends has
    // no bound, so the server is asked to stop. Ending COPY FROM STDIN with
    // PQputCopyEnd would send a second Sync: the server swallows the first
    // during the COPY, but answers both when it has failed the COPY by
    // itself, and the answer too many would end a later statement early.
    // Closing the connection ends it, and commits nothing.
    Status refuse_copy(PGresult* result) {
        if (PQresultStatus(result) != PGRES_COPY_IN) cancel();
        PQclear(result);
        broken_ = true;
        return Status::failure(host_error::unsupported,
                               "COPY ... FROM STDIN and COPY ... TO STDOUT are not supported: "
                               "a statement carries no COPY data");
    }

    PGresult* next_until(const Wait& wait) {
        Status ignored;
        for (;;) {
            if (!PQisBusy(connection_)) {
                PGresult* result = PQgetResult(connection_);
                if (!starts_copy(result)) return result;
                PQclear(result);
                broken_ = true;
                return nullptr;
            }
            if (wait_socket(connection_, platform::poll_in, wait) <= 0 || !PQconsumeInput(connection_)) {
                broken_ = true;
                return nullptr;
            }
        }
    }

    // Pipelines. A segment is what the server answers up to a Sync: after an
    // error it skips the rest of the segment, and goes on after the Sync.
    // segments_ counts the Syncs whose answer has not been read; while it is
    // not zero, libpq is in pipeline mode and accepts no simple query.
    bool queue(const char* sql) {
        const std::string_view text = sql;
        if (clean_ && fixed_ready_) {
            if (text == "DISCARD ALL" && guarded()) {
                // The parts of DISCARD ALL without DEALLOCATE ALL and, unless
                // the mode keeps them, plans.
                parts_ = true;
                if (checked_ && !queue_fixed(std::size(fixed_texts))) return false;
                for (std::size_t i = first_part; i < std::size(fixed_texts); ++i) {
                    if (prepared_ == PreparedMode::Guarded && std::string_view(fixed_texts[i]) == "DISCARD PLANS") continue;
                    if (!queue_fixed(i)) return false;
                }
                return true;
            }
            for (std::size_t i = 0; i < first_part; ++i) if (text == fixed_texts[i]) return queue_fixed(i);
        }
        return PQsendQueryParams(connection_, sql, 0, nullptr, nullptr, nullptr, nullptr, 0) == 1;
    }

    // Experiment (PreparedMode). Statements this connection has prepared for
    // its later leases, under names no program can guess.
    static constexpr const char* fixed_texts[] = {
        "BEGIN", "BEGIN READ ONLY", "ROLLBACK", "CLOSE ALL", "SET SESSION AUTHORIZATION DEFAULT", "RESET ALL",
        "UNLISTEN *", "SELECT pg_advisory_unlock_all()", "DISCARD PLANS", "DISCARD TEMP", "DISCARD SEQUENCES"};
    static constexpr std::size_t first_part = 3;
    struct Text {
        std::string sql;
        std::vector<Oid> types;
        int kind = 0;
        int uses = 0;
        std::string name; // Empty while it is not prepared.
    };

    bool guarded() const { return prepared_ == PreparedMode::Safe || prepared_ == PreparedMode::Guarded; }
    void unclean() {
        if (guarded()) clean_ = false;
    }
    std::string fixed_name(std::size_t i) const { return prefix_ + "f" + std::to_string(i); }
    bool queue_fixed(std::size_t i) {
        return PQsendQueryPrepared(connection_, fixed_name(i).c_str(), 0, nullptr, nullptr, nullptr, 0) == 1;
    }
    void forget_prepared() {
        fixed_ready_ = clean_ = false;
        for (auto& [key, text] : texts_) text.name.clear();
    }
    // On a connection in its initial state: nothing of a program ran since.
    bool prepare_all(const Wait& wait) {
        if (prefix_.empty()) {
            std::random_device device;
            prefix_ = "neura_";
            for (int i = 0; i < 4; ++i) prefix_ += std::to_string(device()) + "_";
        }
        bool queued = PQenterPipelineMode(connection_) == 1;
        for (std::size_t i = 0; queued && i < std::size(fixed_texts); ++i)
            queued = PQsendPrepare(connection_, fixed_name(i).c_str(), fixed_texts[i], 0, nullptr) == 1;
        if (guarded()) {
            for (auto& [key, text] : texts_) {
                text.name = prefix_ + "s" + std::to_string(made_++);
                queued = queued && PQsendPrepare(connection_, text.name.c_str(), text.sql.c_str(),
                                                 static_cast<int>(text.types.size()), text.types.data()) == 1;
            }
        }
        if (guarded() && checked_) {
            // Fails, and with it the reset in parts, when the session's
            // prepared statements are not the host's own: a trigger or
            // function can prepare or remove some unseen.
            const auto check = "SELECT 1 / (count(*) = " + std::to_string(std::size(fixed_texts) + 1 + texts_.size()) +
                               " AND NOT bool_or(from_sql))::int FROM pg_catalog.pg_prepared_statements";
            queued = queued && PQsendPrepare(connection_, fixed_name(std::size(fixed_texts)).c_str(), check.c_str(), 0,
                                             nullptr) == 1;
        }
        segment_failed_ = false;
        if (!queued || !queue_sync() || !flush(wait) || !settle(wait)) {
            broken_ = true;
            return false;
        }
        if (segment_failed_) {
            // One of the texts cannot be prepared any more. This connection
            // goes on without.
            prepared_ = PreparedMode::Off;
            forget_prepared();
            texts_.clear();
            return command("DISCARD ALL", wait).ok();
        }
        fixed_ready_ = true;
        return true;
    }
    // The prepared form of a program's statement, or null: send its text.
    const Text* prepared_form(std::string_view sql, const std::pmr::vector<Oid>& types, bool own_transaction,
                              const Wait& wait, Status& status) {
        if (prepared_ == PreparedMode::Off) return nullptr;
        std::array<std::byte, 1024> room;
        std::pmr::monotonic_buffer_resource memory(room.data(), room.size());
        std::pmr::string key(&memory);
        key.reserve(sql.size() + types.size() * sizeof(Oid));
        key.append(sql);
        for (const auto type : types) key.append(reinterpret_cast<const char*>(&type), sizeof type);
        auto found = texts_.find(std::string_view(key));
        if (found == texts_.end()) {
            const int kind = guarded() ? kept_kind(sql) : 2;
            if (kind == 0) {
                qualified_ = false;
                unclean();
                return nullptr;
            }
            if (texts_.size() >= (guarded() ? 32 : 256)) {
                unclean();
                return nullptr;
            }
            found = texts_.emplace(std::string(key), Text{std::string(sql), {types.begin(), types.end()}, kind, 0, {}}).first;
        }
        auto& text = found->second;
        if (guarded()) {
            // One that returns rows fails once its table has changed, so it
            // is used only where it can be sent again.
            if (clean_ && !text.name.empty() && (text.kind != 2 || own_transaction)) return &text;
            unclean();
            return nullptr;
        }
        if (++text.uses >= 5 && text.name.empty() && fixed_ready_) {
            const auto name = prefix_ + "s" + std::to_string(made_++);
            if (!PQsendPrepare(connection_, name.c_str(), text.sql.c_str(), static_cast<int>(text.types.size()),
                               text.types.data()) || !flush(wait)) {
                status = lost("cannot send the statement");
                return nullptr;
            }
            while (PGresult* result = next(wait, status)) {
                if (status.ok()) status = check(result, wait);
                PQclear(result);
            }
            if (!status.ok()) return nullptr;
            text.name = name;
        }
        return text.name.empty() ? nullptr : &text;
    }

    bool queue_sync() {
        if (PQsendPipelineSync(connection_) != 1) return false;
        ++segments_;
        return true;
    }

    // Reads and discards the answers up to the next Sync, or only up to that
    // of a ROLLBACK that succeeded; notes whether one of them is an error
    // (statements skipped after one are not), and which of the host's own
    // ROLLBACK and DISCARD ALL succeeded. False when they could not be read
    // that far; the connection is then broken.
    bool read_segment(const Wait& wait, bool to_rollback = false) {
        for (bool ended = false;;) {
            PGresult* result = next_until(wait);
            if (!result) {
                // One null ends a statement; a second one in a row means
                // that nothing follows, although a Sync was sent.
                if (ended || broken_ || PQstatus(connection_) != CONNECTION_OK) {
                    broken_ = true;
                    return false;
                }
                ended = true;
                continue;
            }
            ended = false;
            const auto kind = PQresultStatus(result);
            if (kind == PGRES_COMMAND_OK) {
                const std::string_view tag = PQcmdStatus(result);
                if (tag == "ROLLBACK") rolled_back_ = true;
                if (tag == (parts_ ? "DISCARD SEQUENCES" : "DISCARD ALL")) discarded_ = true;
            }
            if (kind == PGRES_FATAL_ERROR) segment_failed_ = true;
            PQclear(result);
            if (to_rollback && rolled_back_) return true;
            if (kind == PGRES_PIPELINE_SYNC) break;
        }
        if (--segments_ == 0 && PQexitPipelineMode(connection_) != 1) broken_ = true;
        return !broken_;
    }

    // Reads every segment that is still owed, so that the connection takes
    // the next command.
    bool settle(const Wait& wait) {
        while (segments_ > 0) {
            if (!read_segment(wait)) return false;
        }
        return true;
    }

    // COMMIT, and in a segment of its own the reset of the lease that ends
    // with it. The server answers COMMIT before it starts on DISCARD ALL.
    bool send_commit_and_reset() {
        discarded_ = false;
        if (prepared_ == PreparedMode::Unreset && fixed_ready_) return send_simple("COMMIT");
        return PQenterPipelineMode(connection_) == 1 && queue("COMMIT") && queue_sync() && queue("DISCARD ALL") &&
               queue_sync() && flush(Wait{Clock::now() + std::chrono::seconds(30), nullptr});
    }

    // A BEGIN that no statement has taken along, before what needs the
    // transaction without being one.
    Status begin_now(const Wait& wait) {
        return std::exchange(begin_pending_, false) ? command("BEGIN", wait) : Status::success();
    }

    // The answer to the BEGIN that precedes a statement in its segment. When
    // it failed, the server skipped the statement.
    Status read_begun(const Wait& wait) {
        Status status;
        while (PGresult* result = next(wait, status)) {
            if (status.ok()) status = check(result, wait);
            if (status.ok() && std::string_view(PQcmdStatus(result)) != "BEGIN") {
                status = lost(read_only_ ? "could not start a read-only transaction" : "could not start a transaction");
            }
            PQclear(result);
        }
        if (!status.ok() && !broken_) (void)settle(wait);
        return status;
    }

    // Asks the server to end the running statement, and gives the connection
    // up. A cancel request names the server process, not the statement, and
    // the server closes the request's connection whether or not it ended
    // anything. A pooler or proxy may close it before the server has the
    // request at all; it would then end a later statement of this
    // connection, perhaps another request's. So no statement follows, and
    // nothing more is read. (Closing the connection does not wait: libpq's
    // Terminate message is sent only as far as the socket takes it.)
    void cancel() {
        broken_ = true;
        platform::before_blocking(); // PQcancelStart may look up the server's name.
        PGcancelConn* request = PQcancelCreate(connection_);
        if (request && PQcancelStart(request)) {
            const Wait limit{Clock::now() + cancel_limit, nullptr};
            for (PostgresPollingStatusType polling = PGRES_POLLING_WRITING;
                 polling == PGRES_POLLING_WRITING || polling == PGRES_POLLING_READING; polling = PQcancelPoll(request)) {
                const short events = polling == PGRES_POLLING_WRITING ? platform::poll_out : platform::poll_in;
                if (wait_socket(PQcancelSocket(request), events, limit) <= 0) break;
            }
        }
        PQcancelFinish(request);
    }

    bool send_simple(const std::string& sql) {
        discarded_ = false;
        if (!PQsendQuery(connection_, sql.c_str())) return false;
        return flush(Wait{Clock::now() + std::chrono::seconds(30), nullptr});
    }

    bool flush(const Wait& wait) {
        for (;;) {
            const int pending = PQflush(connection_);
            if (pending == 0) return true;
            if (pending < 0) return false;
            if (wait_socket(connection_, platform::poll_in | platform::poll_out, wait) <= 0) return false;
            if (!PQconsumeInput(connection_)) return false;
        }
    }

    Status command(const char* sql, const Wait& wait) {
        if (!send_simple(sql)) return lost("cannot send " + std::string(sql));
        Status status;
        while (PGresult* result = next(wait, status)) {
            if (status.ok()) status = check(result, wait);
            PQclear(result);
        }
        return status;
    }

    // PostgreSQL disallows switching a read-only transaction to read-write
    // after its first snapshot. Take that snapshot with host text, before
    // handing the connection to application SQL, regardless of role defaults.
    // A read outside an explicit transaction needs no statement for that
    // (send).
    Status begin_read(const Wait& wait) {
        if (PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            if (auto status = rollback(wait); !status.ok()) return status;
        }
        auto status = command("BEGIN READ ONLY; SELECT 1", wait);
        if (status.ok() && PQtransactionStatus(connection_) != PQTRANS_INTRANS)
            return lost("could not start a read-only transaction");
        return status;
    }

    // Ends the transaction of a read outside an explicit one: its ROLLBACK
    // was sent with it, and is sent again when the read failed, since the
    // server then skipped it. A connection whose ROLLBACK itself fails, or
    // is not answered in time, is not used again. The answer to a reset sent
    // along is left to reset(). The server sends short answers only at the
    // Sync behind that reset, though, so a reset that takes long there
    // counts against the time of the read.
    void finish_read(const Wait& wait) {
        if (!read_only_ || explicit_read_ || broken_ || rolled_back_) return;
        segment_failed_ = false;
        if (segments_ > 0 && !read_segment(wait, true)) return;
        if (segment_failed_) broken_ = true;
        else if (!rolled_back_ && !rollback(wait).ok()) broken_ = true;
    }

    Status send(std::string_view sql, const std::vector<Value>& parameters, const Wait& wait, bool rows) {
        if (wait.expired() || wait.cancel_requested()) return wait.interrupted();
        if (parameters.size() > 65535) return Status::failure(host_error::invalid_input, "more than 65,535 parameters");
        if (sql.size() > max_value_bytes_) {
            return Status::failure(host_error::too_large, "the statement is longer than the pool's bound of " +
                                                              std::to_string(max_value_bytes_) + " bytes");
        }
        for (const auto& value : parameters) {
            if (value.bytes.size() > max_value_bytes_) {
                return Status::failure(host_error::too_large, "a parameter is longer than the pool's bound on one value, " +
                                                                  std::to_string(max_value_bytes_) + " bytes");
            }
        }
        // libpq copies all of it into its own buffer before the call ends;
        // a statement with a few parameters needs no memory of the heap.
        std::array<std::byte, 1024> room;
        std::pmr::monotonic_buffer_resource memory(room.data(), room.size());
        std::pmr::vector<Oid> types(parameters.size(), 0, &memory);
        std::pmr::vector<std::pmr::string> texts(parameters.size(), &memory);
        std::pmr::vector<const char*> values(parameters.size(), nullptr, &memory);
        std::pmr::vector<int> lengths(parameters.size(), 0, &memory);
        std::pmr::vector<int> formats(parameters.size(), 0, &memory);
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            const auto& value = parameters[i];
            switch (value.kind) {
            case nvm::sql_kind::null:
                continue;
            case nvm::sql_kind::boolean:
                types[i] = 16;
                texts[i] = value.integer ? "t" : "f";
                break;
            case nvm::sql_kind::integer: {
                types[i] = 20;
                char buffer[24];
                const auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, value.integer);
                texts[i].assign(buffer, end);
                break;
            }
            case nvm::sql_kind::real: {
                types[i] = 701;
                if (std::isnan(value.real)) texts[i] = "NaN";
                else if (std::isinf(value.real)) texts[i] = value.real > 0 ? "Infinity" : "-Infinity";
                else {
                    char buffer[64];
                    const auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, value.real);
                    texts[i].assign(buffer, end);
                }
                break;
            }
            case nvm::sql_kind::text:
                if (value.bytes.find('\0') != std::string::npos) {
                    return Status::failure(host_error::invalid_input, "PostgreSQL text cannot hold a NUL character");
                }
                values[i] = value.bytes.c_str();
                lengths[i] = static_cast<int>(value.bytes.size());
                continue;
            case nvm::sql_kind::bytes:
                types[i] = 17;
                formats[i] = 1;
                values[i] = value.bytes.data();
                lengths[i] = static_cast<int>(value.bytes.size());
                continue;
            default:
                return Status::failure(host_error::invalid_input, "an unknown value kind");
            }
            values[i] = texts[i].c_str();
            lengths[i] = static_cast<int>(texts[i].size());
        }
        if (read_only_ && !read_query(sql))
            return Status::failure(host_error::permission_denied, "a read lease accepts only queries");
        if (!settle(wait)) return lost("the connection was lost");
        const bool own_transaction = read_only_ && !explicit_read_;
        if (read_only_ && explicit_read_ && PQtransactionStatus(connection_) != PQTRANS_INTRANS)
            return Status::failure(host_error::invalid_input, "read transaction is not active; roll it back");
        if (own_transaction && PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            if (auto status = rollback(wait); !status.ok()) return status;
        }
        const bool begins = begin_pending_;
        discarded_ = rolled_back_ = false;
        const std::pmr::string text(sql, &memory);
        Status prepared;
        const Text* kept = prepared_form(sql, types, own_transaction, wait, prepared);
        if (!prepared.ok()) return prepared;
        used_kept_ = kept != nullptr;
        const auto post = [&] {
            if (kept) {
                return PQsendQueryPrepared(connection_, kept->name.c_str(), static_cast<int>(parameters.size()),
                                           values.data(), lengths.data(), formats.data(), 0) == 1;
            }
            return PQsendQueryParams(connection_, text.c_str(), static_cast<int>(parameters.size()), types.data(),
                                     values.data(), lengths.data(), formats.data(), 0) == 1;
        };
        if (own_transaction) {
            // One trip for the whole read. No Sync stands between BEGIN READ
            // ONLY and the application's statement: when BEGIN fails, the
            // server skips the statement, so it never runs outside the
            // read-only transaction. The statement cannot make the
            // transaction read-write either, although it is the first one:
            // the server refuses that once the transaction has a snapshot,
            // and it takes one before it analyses a statement that can call
            // anything (exec_parse_message, analyze_requires_snapshot and
            // check_transaction_read_only, the same in PostgreSQL 16 to 18).
            // SHOW, the one statement read_query admits that takes none,
            // calls nothing. ROLLBACK ends the transaction before anything
            // else is sent.
            // A lease that ends with this statement sends its reset along,
            // in the same segment: the server then sends all answers at
            // once, and each side wakes up once. DISCARD ALL refuses to run
            // behind other statements of an implicit transaction, but
            // ROLLBACK has just ended the transaction, and reset() repeats a
            // DISCARD ALL that was refused, or skipped because the statement
            // failed.
            bool queued = PQenterPipelineMode(connection_) == 1 && queue("BEGIN READ ONLY") && post() && queue("ROLLBACK");
            if (queued && use_ == LeaseUse::Statement && !(prepared_ == PreparedMode::Unreset && fixed_ready_))
                queued = queue("DISCARD ALL");
            queued = queued && queue_sync();
            if (!queued) return lost(trimmed(PQerrorMessage(connection_)));
            if (!flush(wait)) return lost("cannot send the statement");
            if (auto status = read_begun(wait); !status.ok()) return status;
        } else if (begins) {
            // Neither does a Sync stand between BEGIN and the first statement
            // of a transaction that may write: without the transaction, the
            // server skips the statement. The program holds a transaction
            // that then never began, so nothing may follow on the connection.
            begin_pending_ = false;
            if (PQenterPipelineMode(connection_) != 1 || !queue("BEGIN") || !post() || !queue_sync())
                return lost(trimmed(PQerrorMessage(connection_)));
            if (!flush(wait)) return lost("cannot send the statement");
            if (auto status = read_begun(wait); !status.ok()) {
                broken_ = true;
                return status;
            }
        } else if (!post()) {
            return lost(trimmed(PQerrorMessage(connection_)));
        }
        if (rows && !PQsetSingleRowMode(connection_)) {
            drain(wait);
            return Status::failure(host_error::other, "cannot read the statement row by row");
        }
        if (!own_transaction && !begins && !flush(wait)) return lost("cannot send the statement");
        return Status::success();
    }

    PGconn* connection_;
    std::size_t max_value_bytes_;
    bool broken_ = false;
    bool open_cursor_ = false;
    bool read_only_ = false;
    bool explicit_read_ = false;
    bool begin_pending_ = false; // A transaction whose BEGIN has not been sent.
    LeaseUse use_ = LeaseUse::Open;
    int segments_ = 0;          // Pipeline segments whose answers are still to be read.
    bool rolled_back_ = false;  // The ROLLBACK sent with the last read succeeded.
    bool segment_failed_ = false;
    bool discarded_ = false;    // DISCARD ALL succeeded, and nothing was sent since.
    // Experiment (PreparedMode).
    PreparedMode prepared_;
    bool checked_; // The reset verifies the session's list of prepared statements.
    std::map<std::string, Text, std::less<>> texts_; // Seen and qualified.
    std::string prefix_;
    std::size_t made_ = 0;
    bool fixed_ready_ = false; // fixed_texts are prepared.
    bool clean_ = false;       // Since the reset only BEGIN and prepared statements ran.
    bool qualified_ = true;    // Every text of the lease could have been prepared.
    bool parts_ = false;       // The reset under way is the one in parts.
    bool used_kept_ = false;   // The last statement went in its prepared form.
};

PostgresCursor::~PostgresCursor() {
    const bool rest = !done_;
    if (pending_) PQclear(pending_);
    // Rows remain: read them to the end of the statement.
    if (rest) connection_.drain(Wait{Clock::now() + std::chrono::seconds(30), nullptr});
    connection_.cursor_closed();
}

Status PostgresCursor::fetch(std::size_t max, std::size_t budget, const Wait& wait, std::vector<Value>& values,
                             bool& more) {
    std::size_t rows = 0;
    std::size_t bytes = 0;
    while (pending_ && rows < max) {
        const int fields = PQnfields(pending_);
        std::size_t size = 0;
        // The text form's length bounds every converted payload.
        for (int i = 0; i < fields; ++i) {
            size += PQgetisnull(pending_, 0, i)
                        ? channel_bytes(nvm::sql_kind::null, 0)
                        : channel_bytes(nvm::sql_kind::bytes, static_cast<std::size_t>(PQgetlength(pending_, 0, i)));
        }
        if (rows > 0 && bytes + size > budget) break;
        if (size > budget) {
            // One row larger than a page: refused before it is converted,
            // and skipped, so a cursor goes on with the next row, unless it
            // is above the bound on one value.
            if (auto refused = connection_.refuse_row(pending_); !refused.ok()) {
                PQclear(pending_);
                pending_ = nullptr;
                done_ = true;
                return refused;
            }
            PQclear(pending_);
            pending_ = nullptr;
            Status status;
            PGresult* result = connection_.next(wait, status);
            if (!status.ok() || !result) {
                if (result) PQclear(result);
                done_ = true;
            } else if (PQresultStatus(result) == PGRES_SINGLE_TUPLE) {
                pending_ = result;
            } else {
                PQclear(result);
                connection_.drain(wait);
                done_ = true;
            }
            return Status::failure(host_error::too_large, "one row holds more than " + std::to_string(budget) +
                                                              " bytes, more than the channel carries; a cursor skips the row");
        }
        bytes += size;
        if (values.empty()) values.reserve(static_cast<std::size_t>(fields));
        for (int i = 0; i < fields; ++i) {
            Value value;
            if (!PQgetisnull(pending_, 0, i) &&
                !convert(types_[static_cast<std::size_t>(i)], PQgetvalue(pending_, 0, i), PQgetlength(pending_, 0, i),
                         value)) {
                return Status::failure(host_error::other, "column " + columns_[static_cast<std::size_t>(i)] +
                                                              " has a value that does not convert");
            }
            values.push_back(std::move(value));
        }
        PQclear(pending_);
        pending_ = nullptr;
        ++rows;
        // The next result: another row, or the end of the statement.
        Status status;
        PGresult* result = connection_.next(wait, status);
        if (!status.ok()) {
            if (result) PQclear(result);
            done_ = true;
            return status;
        }
        if (!result) {
            done_ = true;
            break;
        }
        if (PQresultStatus(result) == PGRES_SINGLE_TUPLE) {
            pending_ = result;
            continue;
        }
        status = connection_.check(result, wait);
        PQclear(result);
        connection_.drain(wait);
        done_ = true;
        if (!status.ok()) return status;
    }
    more = pending_ != nullptr;
    return Status::success();
}

} // namespace

Status check_postgres_url(const PoolConfig& config) {
    if (!config.url.starts_with("postgresql://") && !config.url.starts_with("postgres://") &&
        config.url.find('=') == std::string::npos) {
        return Status::failure(host_error::invalid_input, "the url is sqlite:<path> or a postgresql:// URI");
    }
    ParsedOptions parsed;
    if (auto status = parse_url(config.url, parsed); !status.ok()) return status;
    if (parsed.values.contains("password")) {
        return Status::failure(host_error::invalid_input,
                               "the url holds a password; give it as sql.<pool>.password or password_env in the "
                               "host's configuration");
    }
    const auto mode = parsed.values.find("sslmode");
    if (mode != parsed.values.end() && mode->second != "verify-full") {
        if (parsed.values.contains("service")) {
            return Status::failure(host_error::invalid_input,
                                   "sslmode=" + mode->second + " is not allowed with service=; use verify-full");
        }
        if (!all_loopback(parsed)) {
            return Status::failure(host_error::invalid_input,
                                   "sslmode=" + mode->second +
                                       " is allowed only when the url names only loopback hosts; use verify-full");
        }
    }
    return Status::success();
}

namespace {

struct PostgresConnecting final : Connecting {
    explicit PostgresConnecting(PGconn* connection) : raw(connection) {}
    ~PostgresConnecting() override { PQfinish(raw); }

    PGconn* raw;
    PostgresPollingStatusType polling = PGRES_POLLING_WRITING;
};

// Polls `current` until it is a connection, fails or `wait` ends.
Status finish_connecting(const PoolConfig& config, const Wait& wait, std::unique_ptr<PostgresConnecting> current,
                         std::unique_ptr<Connecting>& unfinished, std::unique_ptr<Connection>& connection) {
    PGconn* const raw = current->raw;
    const auto fail = [&](std::string detail) {
        return Status::failure(host_error::connection_refused, "cannot connect to " + config.redacted_url() + ": " + detail);
    };
    if (PQstatus(raw) == CONNECTION_BAD) return fail(trimmed(PQerrorMessage(raw)));
    while (current->polling != PGRES_POLLING_OK) {
        if (current->polling == PGRES_POLLING_FAILED) return fail(trimmed(PQerrorMessage(raw)));
        // PQconnectPoll can replace the socket when moving to another address.
        const short events = current->polling == PGRES_POLLING_WRITING ? platform::poll_out : platform::poll_in;
        const int ready = wait_socket(raw, events, wait);
        if (ready == 0) {
            // Before the server's host has answered, a new attempt is worth
            // more: this one asks again only at growing intervals.
            const auto state = PQstatus(raw);
            if (state != CONNECTION_STARTED && state != CONNECTION_NEEDED) unfinished = std::move(current);
            return fail("the connection did not complete in time");
        }
        if (ready < 0) return fail(trimmed(PQerrorMessage(raw)));
        current->polling = PQconnectPoll(raw);
    }
    if (PQsetnonblocking(raw, 1) != 0) return fail("cannot switch to non-blocking mode");
    // Server notices (such as "table does not exist, skipping") are not
    // errors; libpq would print them on standard error.
    PQsetNoticeProcessor(raw, [](void*, const char*) {}, nullptr);
    connection = std::make_unique<PostgresConnection>(raw, config.max_value_bytes, config.prepared);
    current->raw = nullptr;
    return Status::success();
}

} // namespace

Status open_postgres(const PoolConfig& config, const Wait& wait, std::unique_ptr<Connecting>& connecting,
                     std::unique_ptr<Connection>& connection) {
    platform::before_blocking(); // libpq looks up the server's name and derives the password's key.
    if (connecting) {
        std::unique_ptr<PostgresConnecting> current(static_cast<PostgresConnecting*>(connecting.release()));
        return finish_connecting(config, wait, std::move(current), connecting, connection);
    }
#ifdef _WIN32
    char** entries = _environ;
#else
    char** entries = environ;
#endif
    for (char** entry = entries; entry && *entry; ++entry) {
        if (std::string_view(*entry).starts_with("PG")) {
            return Status::failure(host_error::connection_refused,
                                   "cannot connect to " + config.redacted_url() +
                                       ": a PG* environment variable was set after the pools were configured; "
                                       "libpq would read it");
        }
    }
    ParsedOptions parsed;
    if (auto status = parse_url(config.url, parsed); !status.ok()) return status;
    std::vector<const char*> keywords{"dbname", "client_encoding", "application_name"};
    std::vector<const char*> values{config.url.c_str(), "UTF8", "neura"};
    if (!parsed.values.contains("sslmode")) {
        keywords.push_back("sslmode");
        values.push_back("verify-full");
    }
    if (config.password) {
        keywords.push_back("password");
        values.push_back(config.password->c_str());
    }
    keywords.push_back(nullptr);
    values.push_back(nullptr);
    auto started = std::make_unique<PostgresConnecting>(PQconnectStartParams(keywords.data(), values.data(), 1));
    if (!started->raw) return Status::failure(host_error::other, "out of memory");
    return finish_connecting(config, wait, std::move(started), connecting, connection);
}

#endif

} // namespace neura::sql
