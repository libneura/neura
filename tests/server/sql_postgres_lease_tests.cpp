// What one lease of a PostgreSQL pool may leave behind, and what a fault at
// every step of its statements does (docs/runtime/Sql.md, "Deadlines and
// leases"). sql_host_test.py runs this program once per server version:
//
//   neura_sql_postgres_lease_tests <url of a scratch database>
//
// with the password in NEURA_SQL_TEST_PASSWORD. The sessions run in this
// process and reach the server through a relay that reads the frontend
// messages: it counts round trips, replaces the text of a statement by one
// that fails or its answer by another, holds a message back, cuts the connection at it, or hands a
// cancel request to the server late. With --pooler before the url, which then
// names a connection pooler, a dropped connection is known by the host's new
// connection alone: the pooler may give that one the same server process.
// `--parity <url>` only prints the outcome of failing statements, to compare
// two builds.

#include "nvm/providers.hpp"
#include "nvm/sql_services.hpp"
#include "sql/sql_engine.hpp"
#include "sql/sql_providers.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define NEURA_LEASE_TESTS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEURA_LEASE_TESTS_ASAN 1
#endif
#endif

#ifdef NEURA_LEASE_TESTS_ASAN
extern "C" void __sanitizer_purge_allocator(); // <sanitizer/allocator_interface.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

using namespace std::chrono_literals;
namespace sql = neura::sql;
namespace nvm = neura::nvm;
namespace host_error = nvm::host_error;
using nvm::HostValue;
using nvm::SqlOperation;

int failures = 0;

void check(bool condition, const std::string& what) {
    if (condition) return;
    ++failures;
    std::cout << "FAIL: " << what << std::endl;
}

template <class A, class B> void check_equal(const A& actual, const B& expected, const std::string& what) {
    if (actual == expected) return;
    ++failures;
    std::cout << "FAIL: " << what << ": got '" << actual << "', expected '" << expected << "'" << std::endl;
}

// ---------------------------------------------------------------------------
// The relay

enum class Fault {
    None,
    Replace, // The statement's text becomes `text`.
    Stall,   // The message and what follows wait until release().
    Cut,     // Both sides are closed instead of forwarding the message.
    Lose,    // The message and what was sent with it are forwarded; the answer is not, and both sides are closed.
    Answer,  // The answer with the command tag `at` ("error" for an error) becomes `text`, a whole message, if not empty.
    LastAnswer, // As Answer, and both sides are closed after it.
};

class Relay {
public:
    explicit Relay(int server_port) : server_port_(server_port) {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
            ::listen(listener_, 64) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
            throw std::runtime_error("the relay cannot listen");
        }
        port_ = ntohs(address.sin_port);
        acceptor_ = std::thread([this] { accept_all(); });
    }

    ~Relay() {
        stopping_ = true;
        acceptor_.join();
        for (auto& thread : threads_) thread.join();
        ::close(listener_);
    }

    int port() const { return port_; }

    // Acts once, at the statement whose text is `at` ("Sync" for a Sync),
    // after `skip` earlier ones.
    void arm(Fault fault, std::string at, std::string text = {}, int skip = 0) {
        std::lock_guard lock(mutex_);
        fault_ = fault;
        at_ = std::move(at);
        text_ = std::move(text);
        skip_ = skip;
        fired_ = held_ = false;
    }
    bool disarm() {
        std::lock_guard lock(mutex_);
        fault_ = Fault::None;
        held_ = false;
        return fired_;
    }
    bool fired() {
        std::lock_guard lock(mutex_);
        return fired_;
    }

    // Round trips since the last call: how often the client spoke again
    // after an answer.
    int take_trips() { return trips_.exchange(0); }
    // Synchronization points since the last call. The server sends its
    // answers at each of them.
    int take_syncs() { return syncs_.exchange(0); }
    // From now on a cancel request is confirmed at once, by closing its
    // connection, and reaches the server after `delay`, as with a pooler that
    // does not wait for the server.
    void delay_cancels(std::chrono::milliseconds delay) { cancel_delay_ = delay; }
    // From now on a session's first message reaches the server after `delay`,
    // or is never answered: the connection then closes at that time.
    void delay_sessions(std::chrono::milliseconds delay, bool lost = false) {
        session_lost_ = lost;
        session_delay_ = delay;
    }
    int late_cancels() const { return late_cancels_; }
    // Connections the host has opened, without those of its cancellations.
    int sessions() const { return sessions_; }
    // Whether the server confirmed a DISCARD ALL outside a transaction as the
    // last thing on the newest connection, or that connection is unused.
    bool reset_completed() {
        std::lock_guard lock(mutex_);
        return reset_completed_;
    }

    static std::string message(char type, std::string_view body) {
        std::string whole(1, type);
        const auto size = static_cast<std::uint32_t>(body.size() + 4);
        for (int shift = 24; shift >= 0; shift -= 8) whole.push_back(static_cast<char>(size >> shift & 0xff));
        return whole.append(body);
    }

private:
    static bool send_all(int socket, std::string_view bytes) {
        while (!bytes.empty()) {
            const auto sent = ::send(socket, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (sent <= 0) return false;
            bytes.remove_prefix(static_cast<std::size_t>(sent));
        }
        return true;
    }

    static std::uint32_t number(std::string_view bytes) {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value = value << 8 | static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)]);
        return value;
    }

    // Moves the whole messages of `held` to `out`, with the armed fault on
    // an answer. False when the connection ends there.
    bool edit(std::string& held, std::string& out) {
        while (held.size() >= 5) {
            const std::size_t size = 1 + number(std::string_view(held).substr(1));
            if (held.size() < size) break;
            std::string whole = held.substr(0, size);
            held.erase(0, size);
            const std::string tag = whole[0] == 'C' ? whole.c_str() + 5 : whole[0] == 'E' ? "error" : "";
            std::lock_guard lock(mutex_);
            const bool here = (fault_ == Fault::Answer || fault_ == Fault::LastAnswer) && !tag.empty() && tag == at_;
            out += here && !text_.empty() ? text_ : whole;
            if (!here) continue;
            fired_ = true;
            if (std::exchange(fault_, Fault::None) == Fault::LastAnswer) return false;
        }
        return true;
    }

    void accept_all() {
        while (!stopping_) {
            pollfd entry{listener_, POLLIN, 0};
            if (::poll(&entry, 1, 20) <= 0) continue;
            const int client = ::accept(listener_, nullptr, nullptr);
            if (client < 0) continue;
            threads_.emplace_back([this, client] { serve(client); });
        }
    }

    void serve(int client) {
        const int server = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<std::uint16_t>(server_port_));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const int on = 1;
        ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        ::setsockopt(server, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        if (::connect(server, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0) relay(client, server);
        ::close(client);
        ::close(server);
    }

    // Follows the server's messages for reset_completed().
    void follow(std::string& answers, std::string& tag, int mine) {
        while (answers.size() >= 5) {
            const std::size_t size = 1 + number(std::string_view(answers).substr(1));
            if (answers.size() < size) return;
            if (answers[0] == 'C') tag = answers.c_str() + 5;
            if (answers[0] == 'E') tag = "error";
            if (answers[0] == 'Z') {
                std::lock_guard lock(mutex_);
                if (mine == sessions_) reset_completed_ = answers[5] == 'I' && (tag == "DISCARD ALL" || tag.empty());
            }
            answers.erase(0, size);
        }
    }

    void relay(int client, int server) {
        std::string pending;
        std::string answers;
        std::string tag;
        int mine = 0;
        bool started = false;
        bool raw = false;
        bool answered = false;
        bool holding = false;
        bool editing = false; // From the first fault on an answer on, whole messages are forwarded.
        std::string held;
        char bytes[65536];
        while (!stopping_) {
            if (holding) {
                std::lock_guard lock(mutex_);
                holding = held_;
            }
            pollfd entries[2] = {{client, static_cast<short>(holding ? 0 : POLLIN), 0}, {server, POLLIN, 0}};
            if (::poll(entries, 2, holding ? 5 : 20) < 0) return;
            if (entries[1].revents) {
                const auto count = ::recv(server, bytes, sizeof bytes, 0);
                if (count <= 0) return;
                if (!raw) {
                    answers.append(bytes, static_cast<std::size_t>(count));
                    follow(answers, tag, mine);
                }
                if (!editing) {
                    std::lock_guard lock(mutex_);
                    editing = !raw && (fault_ == Fault::Answer || fault_ == Fault::LastAnswer);
                }
                std::string out(bytes, static_cast<std::size_t>(count));
                bool open = true;
                if (editing) {
                    held += std::exchange(out, {});
                    open = edit(held, out);
                }
                if (!send_all(client, out) || !open) return;
                answered = true;
            }
            if (holding && (entries[0].revents & (POLLHUP | POLLERR))) return;
            if (holding) continue;
            if (entries[0].revents) {
                const auto count = ::recv(client, bytes, sizeof bytes, 0);
                if (count <= 0) return;
                if (std::exchange(answered, false)) ++trips_;
                pending.append(bytes, static_cast<std::size_t>(count));
            }
            if (raw) {
                if (!send_all(server, std::exchange(pending, {}))) return;
                continue;
            }
            std::string out;
            while (!holding && pending.size() >= 5) {
                const std::size_t type = started ? 1 : 0;
                const std::size_t size = type + number(std::string_view(pending).substr(type));
                if (pending.size() < size) break;
                std::string whole = pending.substr(0, size);
                if (!started) {
                    raw = number(std::string_view(whole).substr(4)) == 80877102; // A CancelRequest.
                    started = true;
                    if (!raw) {
                        mine = ++sessions_;
                        const bool lost = session_lost_;
                        std::this_thread::sleep_for(session_delay_.load());
                        if (lost) return;
                    }
                    if (raw && cancel_delay_.load() > 0ms) {
                        ::shutdown(client, SHUT_RDWR);
                        std::this_thread::sleep_for(cancel_delay_.load());
                        // The server closes the connection once it has acted.
                        if (send_all(server, whole)) (void)::recv(server, bytes, sizeof bytes, 0);
                        ++late_cancels_;
                        return;
                    }
                } else {
                    switch (act(whole, mine)) {
                    case Fault::Stall:
                        // What went before is answered; the rest waits.
                        if (!out.empty()) out += message('H', {});
                        holding = true;
                        continue;
                    case Fault::Cut:
                        if (!out.empty()) out += message('H', {});
                        if (send_all(server, out)) pass_answers(client, server);
                        return;
                    case Fault::Lose:
                        send_all(server, out + pending);
                        (void)::recv(server, bytes, sizeof bytes, 0);
                        return;
                    default:
                        break;
                    }
                }
                out += whole;
                pending.erase(0, size);
            }
            if (!out.empty() && !send_all(server, out)) return;
        }
    }

    // Forwards answers until none came for 100 ms.
    static void pass_answers(int client, int server) {
        char bytes[65536];
        pollfd entry{server, POLLIN, 0};
        while (::poll(&entry, 1, 100) > 0) {
            const auto count = ::recv(server, bytes, sizeof bytes, 0);
            if (count <= 0 || !send_all(client, {bytes, static_cast<std::size_t>(count)})) return;
        }
    }

    // The armed fault when `whole` is where it acts; Replace is done here.
    Fault act(std::string& whole, int mine) {
        std::string statement;
        std::size_t at = 5;
        if (whole[0] == 'P') at = whole.find('\0', at) + 1;
        if (whole[0] == 'P' || whole[0] == 'Q') statement = whole.c_str() + at;
        else if (whole[0] == 'S') statement = "Sync";
        else return Fault::None;
        if (statement == "Sync") ++syncs_;
        std::lock_guard lock(mutex_);
        if (statement != "Sync" && mine == sessions_) reset_completed_ = false;
        if (fault_ == Fault::None || fault_ == Fault::Answer || fault_ == Fault::LastAnswer || statement != at_ || skip_-- > 0) return Fault::None;
        fired_ = true;
        const auto fault = std::exchange(fault_, Fault::None);
        if (fault == Fault::Replace) {
            const auto type = whole[0];
            whole = message(type, whole.substr(5, at - 5) + text_ + whole.substr(at + statement.size()));
        }
        held_ = fault == Fault::Stall;
        return fault;
    }

    int server_port_;
    int listener_ = -1;
    int port_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<int> trips_{0};
    std::atomic<int> syncs_{0};
    std::atomic<int> sessions_{0};
    std::atomic<std::chrono::milliseconds> cancel_delay_{0ms};
    std::atomic<std::chrono::milliseconds> session_delay_{0ms};
    std::atomic<bool> session_lost_{false};
    std::atomic<int> late_cancels_{0};
    std::thread acceptor_;
    std::vector<std::thread> threads_; // Used by the acceptor, then by the destructor.
    std::mutex mutex_;
    Fault fault_ = Fault::None;
    std::string at_, text_;
    int skip_ = 0;
    bool fired_ = false;
    bool held_ = false;
    bool reset_completed_ = true;
};

// ---------------------------------------------------------------------------
// Sessions

// The values the library passes to neura.sql.acquire (stdlib/std/data/sql.nra).
constexpr std::int64_t open_lease = 0;
constexpr std::int64_t for_statement = INT64_MIN + 1;
constexpr std::int64_t for_transaction = INT64_MIN + 2;

HostValue text(std::string bytes) { return {0, std::move(bytes), {}}; }
HostValue bits(std::int64_t value) { return {static_cast<std::uint64_t>(value), {}, {}}; }

struct Answer {
    bool ok = false;
    std::uint64_t code = 0;
    std::string detail;
    std::string value; // The first value of the first row, a text; or the number.
    std::int64_t failed = -1; // The statement of a batch that failed.

    std::string outcome() const { return ok ? "ok " + value : "error " + std::to_string(code) + " " + detail; }
};

struct Client {
    explicit Client(sql::Engine& engine, bool read_only, std::chrono::milliseconds budget = 60s)
        : session(engine, sql::Clock::now() + budget, read_only) {}

    Answer call(SqlOperation operation, const std::vector<HostValue>& arguments) {
        const auto answer = session.call(operation, arguments);
        Answer result;
        result.ok = answer.completion.success;
        result.detail = answer.detail;
        if (!result.ok) result.code = answer.completion.value.bits;
        else if (operation == SqlOperation::Query) {
            const auto& texts = answer.completion.value.elements.at(3).elements;
            if (!texts.empty()) result.value = texts[0].bytes;
        } else if (operation == SqlOperation::ExecuteBatch) {
            // The affected rows of what ran, and the failure of what did not.
            const auto& fields = answer.completion.value.elements;
            for (const auto& count : fields.at(0).elements)
                result.value += (result.value.empty() ? "" : ",") + std::to_string(count.bits);
            result.code = fields.at(1).bits;
            result.detail = fields.at(2).bytes;
            result.failed = static_cast<std::int64_t>(fields.at(3).bits);
            result.ok = result.code == 0;
        } else if (operation == SqlOperation::OpenCursor) {
            result.value = std::to_string(answer.completion.value.elements.at(0).bits);
        } else {
            result.value = std::to_string(answer.completion.value.bits);
        }
        return result;
    }
    std::int64_t acquire(std::int64_t wait = open_lease) {
        const auto answer = call(SqlOperation::Acquire, {text("main"), bits(wait)});
        check(answer.ok, "acquire: " + answer.outcome());
        return answer.ok ? std::stoll(answer.value) : 0;
    }
    Answer query(std::int64_t lease, const std::string& statement) {
        return call(SqlOperation::Query, {bits(lease), text(statement), {}, {}, {}, {}, bits(1)});
    }
    Answer execute(std::int64_t lease, const std::string& statement) {
        return call(SqlOperation::Execute, {bits(lease), text(statement), {}, {}, {}, {}});
    }
    Answer begin(std::int64_t lease) { return call(SqlOperation::Begin, {bits(lease)}); }
    Answer begin_with(std::int64_t lease, sql::Isolation isolation, bool durable) {
        return call(SqlOperation::BeginWith, {bits(lease), bits(static_cast<int>(isolation)), bits(durable)});
    }
    // `parameter` is the only parameter of each of the `having` statements
    // behind the first.
    Answer batch(std::int64_t lease, const std::vector<std::string>& statements, bool commit,
                 const std::string* parameter = nullptr, std::size_t having = 1) {
        HostValue texts, counts, kinds, words, parameters;
        for (const auto& statement : statements) {
            const auto index = texts.elements.size();
            counts.elements.push_back(bits(parameter && index >= 1 && index <= having));
            texts.elements.push_back(text(statement));
        }
        for (std::size_t i = 0; parameter && i < having; ++i) {
            kinds.bytes.push_back(static_cast<char>(nvm::sql_kind::text));
            words.elements.push_back(bits(0));
            parameters.elements.push_back(text(*parameter));
        }
        return call(SqlOperation::ExecuteBatch, {bits(lease), texts, counts, kinds, words, parameters, {}, bits(commit)});
    }
    Answer commit(std::int64_t lease) { return call(SqlOperation::Commit, {bits(lease)}); }
    Answer rollback(std::int64_t lease) { return call(SqlOperation::Rollback, {bits(lease)}); }
    Answer release(std::int64_t lease) { return call(SqlOperation::Release, {bits(lease)}); }

    sql::Session session;
};

struct Database {
    explicit Database(const std::string& url) {
        const auto at = url.find("127.0.0.1:");
        if (at == std::string::npos) throw std::runtime_error("the url must name 127.0.0.1:<port>");
        const auto port = url.find_first_not_of("0123456789", at + 10);
        prefix = url.substr(0, at + 10);
        suffix = url.substr(port);
        server_port = std::stoi(url.substr(at + 10, port - at - 10));
    }
    sql::PoolConfig pool(int port) const {
        auto config = sql::parse_pool_option("main=" + prefix + std::to_string(port) + suffix);
        config.password = password;
        config.max_connections = 1;
        config.acquire_timeout = 20s;
        return config;
    }
    std::string prefix, suffix;
    std::string password = [] {
        const char* value = std::getenv("NEURA_SQL_TEST_PASSWORD");
        return std::string(value ? value : "");
    }();
    int server_port = 0;
};

// Everything a session could hand to the next lease of its connection.
constexpr auto session_state =
    "SELECT concat_ws('|', current_setting('role'), session_user, current_setting('search_path'), "
    "coalesce(current_setting('lease.mark', true), ''), "
    "(SELECT count(*) FROM pg_prepared_statements), "
    "(SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND pid = pg_backend_pid()), "
    "(SELECT count(*) FROM pg_listening_channels()), "
    "(SELECT count(*) FROM pg_class WHERE relpersistence = 't' AND relnamespace = pg_my_temp_schema()), "
    "(SELECT count(*) FROM pg_cursors WHERE name <> ''), current_setting('default_transaction_read_only'))";
constexpr auto clean_state = "none|postgres|\"$user\", public||0|0|0|0|0|off";
constexpr auto backend = "SELECT pg_backend_pid()::text";
constexpr auto mode = "SELECT current_setting('transaction_read_only')";

struct Fixture {
    Fixture(const std::string& url, bool behind_pooler)
        : pooler(behind_pooler), database(url), relay(database.server_port), engine({database.pool(relay.port())}),
          direct({database.pool(database.server_port)}) {
        Client setup(direct, false);
        const auto lease = setup.acquire();
        for (const auto* statement : {
                 "DROP TABLE IF EXISTS lease_log",
                 "CREATE TABLE lease_log (v text UNIQUE DEFERRABLE INITIALLY DEFERRED)",
                 "CREATE SEQUENCE IF NOT EXISTS lease_sequence",
                 "DO $$ BEGIN CREATE ROLE lease_role; EXCEPTION WHEN duplicate_object THEN NULL; END $$",
                 "GRANT ALL ON lease_log TO lease_role",
                 "CREATE OR REPLACE FUNCTION lease_write(v text) RETURNS text LANGUAGE plpgsql AS "
                 "$$ BEGIN INSERT INTO lease_log VALUES (v); RETURN v; END $$",
                 // State that a function leaves behind; the statement that
                 // calls it does not show it.
                 "CREATE OR REPLACE FUNCTION lease_mark() RETURNS text LANGUAGE plpgsql AS "
                 "$$ BEGIN PERFORM set_config('lease.mark', 'x', false); "
                 "PERFORM set_config('search_path', 'pg_catalog, public', false); "
                 "EXECUTE 'PREPARE kept AS SELECT 1'; EXECUTE 'LISTEN kept'; PERFORM pg_advisory_lock(4711); "
                 "PERFORM set_config('default_transaction_read_only', 'on', false); "
                 "PERFORM set_config('role', 'lease_role', false); RETURN 'marked'; END $$",
             }) {
            const auto done = setup.execute(lease, statement);
            check(done.ok, std::string(statement) + ": " + done.outcome());
        }
        setup.release(lease);
    }

    std::string observe(const std::string& statement) {
        Client client(direct, false);
        const auto lease = client.acquire();
        const auto answer = client.query(lease, statement);
        return answer.outcome();
    }

    // The next lease of the pool's one connection finds nothing of the last.
    // Returns which connection it is.
    std::string next_lease_is_clean(const std::string& what) {
        relay.disarm();
        std::string connection;
        for (const bool read_only : {true, false}) {
            Client client(engine, read_only);
            const auto lease = client.acquire();
            check(relay.reset_completed(), what + ": the next lease got a connection without a completed reset");
            check_equal(client.query(lease, session_state).outcome(), std::string("ok ") + clean_state,
                        what + ": the state the next lease finds, read-only " + (read_only ? "on" : "off"));
            check_equal(client.query(lease, mode).outcome(), read_only ? "ok on" : "ok off",
                        what + ": the next lease's access mode");
            const auto last = client.query(lease, "SELECT lastval()::text");
            check(!last.ok, what + ": the next lease sees a sequence value: " + last.outcome());
            auto found = std::to_string(relay.sessions());
            if (!pooler) found += " to process " + client.query(lease, backend).value;
            check(connection.empty() || connection == found, what + ": a clean connection was not kept");
            connection = found;
        }
        return connection;
    }

    bool pooler;
    Database database;
    Relay relay;
    sql::Engine engine;
    sql::Engine direct;
};

// ---------------------------------------------------------------------------
// Tests

void test_round_trips(Fixture& f) {
    f.next_lease_is_clean("before the trips");
    const auto trips = [&](const std::string& what, int expected, bool read_only,
                           const std::function<void(Client&)>& body) {
        f.relay.take_trips();
        {
            Client client(f.engine, read_only);
            body(client);
        }
        check_equal(f.relay.take_trips(), expected, "round trips of " + what);
    };
    trips("a read whose lease was announced as one statement", 1, true, [](Client& c) {
        const auto lease = c.acquire(for_statement);
        check_equal(c.query(lease, "SELECT 'x'").outcome(), "ok x", "the read");
        check(c.release(lease).ok, "release");
    });
    // The reset goes with the read in one segment, so that the server sends
    // one answer; it is refused there by no version, or it would be repeated.
    f.relay.take_syncs();
    trips("a second read whose lease was announced as one statement", 1, true, [](Client& c) {
        check(c.query(c.acquire(for_statement), "SELECT lease_mark()").ok, "the read");
    });
    check_equal(f.relay.take_syncs(), 1, "the synchronization points of a read and its reset");
    trips("a read on an open lease", 2, true, [](Client& c) {
        const auto lease = c.acquire();
        check_equal(c.query(lease, "SELECT 'x'").outcome(), "ok x", "the read");
        check(c.release(lease).ok, "release");
    });
    trips("a failing read", 3, true, [](Client& c) {
        const auto lease = c.acquire(for_statement);
        check(!c.query(lease, "SELECT (1 / 0)::text").ok, "the read fails");
        check(c.release(lease).ok, "release");
    });
    trips("a transaction with four statements", 5, false, [](Client& c) {
        const auto lease = c.acquire(for_transaction);
        check(c.begin(lease).ok, "begin");
        check(c.execute(lease, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED").ok, "set transaction");
        check(c.execute(lease, "SET LOCAL synchronous_commit = on").ok, "set local");
        check_equal(c.execute(lease, "INSERT INTO lease_log VALUES ('t1')").outcome(), "ok 1", "first insert");
        check_equal(c.execute(lease, "INSERT INTO lease_log VALUES ('t2')").outcome(), "ok 1", "second insert");
        check(c.commit(lease).ok, "commit");
        check(c.release(lease).ok, "release");
    });
    check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v IN ('t1', 't2')"), "ok 2", "committed rows");
    trips("a transaction without a statement, rolled back", 1, false, [](Client& c) { // The reset.
        const auto lease = c.acquire(for_transaction);
        check(c.begin(lease).ok, "begin");
        check(c.rollback(lease).ok, "rollback");
    });
}

// BEGIN travels with the first statement of its transaction. Whatever happens
// to it, that statement never runs on its own, and a program that goes on
// after the error is never told that it committed.
void test_the_first_statement_brings_its_transaction(Fixture& f) {
    const std::string insert = "INSERT INTO lease_log VALUES ('first')";
    const auto rows = "SELECT count(*)::text FROM lease_log WHERE v = 'first'";
    for (const auto wait : {open_lease, for_transaction}) {
        const auto label = " (wait " + std::to_string(wait) + ")";
        for (const auto fault : {Fault::Replace, Fault::Cut, Fault::Lose, Fault::Stall}) {
            for (const bool cursor : {false, true}) {
                const auto what = "a first statement whose BEGIN fails, fault " + std::to_string(static_cast<int>(fault)) +
                                  (cursor ? ", by cursor" : "") + label;
                const auto before = f.next_lease_is_clean("before " + what);
                f.relay.arm(fault, "BEGIN", "SELECT 1 / 0");
                {
                    Client client(f.engine, false, fault == Fault::Stall ? 300ms : 60s);
                    const auto lease = client.acquire(wait);
                    check(client.begin(lease).ok, what + ": begin");
                    const auto first = cursor ? client.query(lease, insert + " RETURNING v") : client.execute(lease, insert);
                    const auto expected = fault == Fault::Replace ? std::uint64_t{host_error::invalid_input}
                                          : fault == Fault::Stall ? std::uint64_t{host_error::timed_out}
                                                                  : std::uint64_t{host_error::connection_reset};
                    check_equal(first.code, expected, what + ": " + first.outcome());
                    const auto next = client.execute(lease, insert);
                    check(next.code == host_error::connection_reset, what + ": the next statement: " + next.outcome());
                    const auto committed = client.commit(lease);
                    check(committed.code == host_error::connection_reset, what + ": COMMIT: " + committed.outcome());
                    check(client.release(lease).ok, what + ": release");
                }
                check(f.relay.fired(), what + ": the fault was used");
                check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
                check_equal(f.observe(rows), "ok 0", what + ": the rows");
            }
        }
        {
            // The statement fails, not its BEGIN.
            const auto before = f.next_lease_is_clean("before a failing first statement" + label);
            {
                Client client(f.engine, false);
                const auto lease = client.acquire(wait);
                check(client.begin(lease).ok, "begin" + label);
                check_equal(client.query(lease, "SELECT (1 / 0)::text").outcome(),
                            "error 4 invalid data value (SQLSTATE 22012)", "a failing first statement" + label);
                check_equal(client.execute(lease, insert).outcome(),
                            "error 4 a statement of the transaction failed; roll it back", "the statement after it" + label);
                check_equal(client.commit(lease).outcome(),
                            "error 4 a statement of the transaction failed; COMMIT rolled it back", "its COMMIT" + label);
                check(client.begin(lease).ok, "begin again" + label);
                check(client.execute(lease, insert).ok, "a first statement" + label);
                check(client.rollback(lease).ok, "rollback" + label);
                check(client.begin(lease).ok, "begin a third time" + label);
                std::this_thread::sleep_for(300ms);
                // Refused by the host, before anything is sent: the
                // transaction is as it was.
                check_equal(client.call(SqlOperation::Execute, {bits(lease), text("SELECT $1"),
                                        HostValue{0, std::string(1, static_cast<char>(nvm::sql_kind::text)), {}},
                                        HostValue{0, {}, {bits(0)}}, HostValue{0, {}, {text(std::string(1, '\0'))}}, {}}).code,
                            std::uint64_t{host_error::invalid_input}, "a refused first statement" + label);
                check_equal(client.query(lease, "SELECT (statement_timestamp() - now() < interval '200 ms')::text || "
                                                "current_setting('transaction_isolation')").outcome(),
                            "ok trueread committed", "the transaction begins with its first statement" + label);
                check(client.commit(lease).ok, "commit" + label);
                // One without a statement.
                check(client.begin(lease).ok, "begin an empty transaction" + label);
                check(client.commit(lease).ok, "commit an empty transaction" + label);
            }
            check_equal(f.next_lease_is_clean("a failing first statement" + label), before, "the connection is kept" + label);
            check_equal(f.observe(rows), "ok 0", "the rows of transactions that were rolled back" + label);
        }
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            f.relay.arm(Fault::Cut, "BEGIN");
            check(client.begin(lease).ok, "begin on a lost connection" + label);
            const auto committed = client.commit(lease);
            check(committed.code == host_error::connection_reset, "an empty COMMIT on it" + label + ": " + committed.outcome());
        }
        f.next_lease_is_clean("an empty transaction on a lost connection" + label);
        {
            // SET TRANSACTION has to come first, and still does.
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin" + label);
            check(client.execute(lease, "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE").ok, "the isolation level" + label);
            check_equal(client.query(lease, "SELECT current_setting('transaction_isolation')").outcome(), "ok serializable",
                        "the isolation level" + label);
        }
    }
    // Rows of a first statement stay readable while the transaction goes on.
    Client client(f.engine, false);
    const auto lease = client.acquire(for_transaction);
    check(client.begin(lease).ok, "begin");
    const auto cursor = client.call(SqlOperation::OpenCursor, {bits(lease), text("SELECT g::text FROM "
                                    "generate_series(1, 20000) g"), {}, {}, {}, {}});
    check(cursor.ok, "a cursor as the first statement: " + cursor.outcome());
    check(client.call(SqlOperation::Fetch, {bits(std::stoll(cursor.value)), bits(3)}).ok, "fetch");
    check(client.call(SqlOperation::CloseCursor, {bits(std::stoll(cursor.value))}).ok, "close it early");
    check(client.execute(lease, "INSERT INTO lease_log VALUES ('behind')").ok, "a statement behind it");
    check(client.commit(lease).ok, "commit");
    check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v = 'behind'"), "ok 1", "its row");
}

struct Way {
    const char* name;
    bool read_only;
    std::int64_t wait;
    std::function<void(Client&, std::int64_t)> run;
};

// Every way a lease can go, with the statement that leaves state behind.
std::vector<Way> ways() {
    const auto mark = [](Client& c, std::int64_t lease) {
        check_equal(c.query(lease, "SELECT lease_mark()").outcome(), "ok marked", "leaving state");
    };
    const auto more = [mark](Client& c, std::int64_t lease) {
        for (const auto* statement :
             {"CREATE TEMP TABLE kept_table (v int)", "DECLARE kept_cursor CURSOR WITH HOLD FOR SELECT 1",
              "SELECT nextval('lease_sequence')"}) {
            const auto done = c.execute(lease, statement);
            check(done.ok, std::string(statement) + ": " + done.outcome());
        }
        mark(c, lease);
    };
    const auto begun = [](std::function<void(Client&, std::int64_t)> body,
                          std::function<Answer(Client&, std::int64_t)> end) {
        return [body, end](Client& c, std::int64_t lease) {
            check(c.begin(lease).ok, "begin");
            body(c, lease);
            const auto ended = end(c, lease);
            check(ended.ok, "the end of the transaction: " + ended.outcome());
        };
    };
    const auto commit = [](Client& c, std::int64_t lease) { return c.commit(lease); };
    const auto rollback = [](Client& c, std::int64_t lease) { return c.rollback(lease); };
    const auto leave = [](Client&, std::int64_t) { return Answer{true, 0, {}, {}}; };
    return {
        {"a read, one statement", true, for_statement, mark},
        {"a read, open lease", true, open_lease, mark},
        {"a read cursor closed early", true, open_lease,
         [mark](Client& c, std::int64_t lease) {
             mark(c, lease);
             const auto cursor = c.call(SqlOperation::OpenCursor, {bits(lease), text("SELECT g::text FROM "
                                        "generate_series(1, 20000) g"), {}, {}, {}, {}});
             check(cursor.ok, "open a cursor: " + cursor.outcome());
             check(c.call(SqlOperation::Fetch, {bits(std::stoll(cursor.value)), bits(3)}).ok, "fetch");
             check(c.call(SqlOperation::CloseCursor, {bits(std::stoll(cursor.value))}).ok, "close the cursor");
         }},
        {"a read transaction, committed", true, for_transaction, begun(mark, commit)},
        {"a read transaction on an open lease, committed", true, open_lease, begun(mark, commit)},
        {"a read transaction, rolled back", true, for_transaction, begun(mark, rollback)},
        {"a read transaction, left open", true, for_transaction, begun(mark, leave)},
        {"a write, one statement", false, for_statement, mark},
        {"writes, open lease", false, open_lease,
         [mark](Client& c, std::int64_t lease) {
             check(c.execute(lease, "CREATE TEMP TABLE kept_table (v int)").ok, "a temporary table");
             check(c.execute(lease, "SELECT nextval('lease_sequence')").ok, "a sequence value");
             mark(c, lease);
         }},
        {"a transaction, committed", false, for_transaction, begun(more, commit)},
        {"a transaction on an open lease, committed", false, open_lease, begun(more, commit)},
        {"a transaction, rolled back", false, for_transaction, begun(more, rollback)},
        {"a transaction, left open", false, for_transaction, begun(more, leave)},
        {"a transaction whose COMMIT fails", false, for_transaction,
         [mark](Client& c, std::int64_t lease) {
             mark(c, lease);
             check(c.execute(lease, "RESET ROLE").ok, "reset role");
             check(c.begin(lease).ok, "begin");
             check(c.execute(lease, "SET TRANSACTION READ WRITE").ok, "read write");
             check(c.execute(lease, "INSERT INTO lease_log VALUES ('twice'), ('twice')").ok, "a deferred violation");
             const auto ended = c.commit(lease);
             check(!ended.ok && ended.code == host_error::constraint_violation,
                   "a deferred constraint fails COMMIT: " + ended.outcome());
         }},
    };
}

void test_nothing_reaches_the_next_lease(Fixture& f) {
    for (const auto& way : ways()) {
        for (const bool release : {true, false}) {
            const auto before = f.next_lease_is_clean(std::string(way.name) + ", before");
            {
                Client client(f.engine, way.read_only);
                const auto lease = client.acquire(way.wait);
                way.run(client, lease);
                if (release) check(client.release(lease).ok, std::string(way.name) + ": release");
            }
            check_equal(f.next_lease_is_clean(way.name), before, std::string(way.name) + ": the connection is kept");
        }
    }
    // On an open lease the state stays for the lease's own statements.
    Client client(f.engine, true);
    const auto lease = client.acquire();
    client.query(lease, "SELECT lease_mark()");
    check_equal(client.query(lease, "SELECT count(*)::text FROM pg_prepared_statements").outcome(), "ok 1",
                "an open lease keeps its session state between statements");
}

// A session's lock outlives its transaction, so that only the reset gives it
// up. The end of a lease waits for that: another session gets the lock from
// then on, however long the server took.
void test_a_lock_ends_with_its_lease(Fixture& f) {
    for (const auto& way : ways()) {
        for (const bool release : {true, false}) {
            const auto what = std::string(way.name) + (release ? ", released" : ", the request ends");
            f.next_lease_is_clean(what + ", before");
            std::thread server;
            {
                Client client(f.engine, way.read_only);
                const auto lease = client.acquire(way.wait);
                f.relay.arm(Fault::Stall, "DISCARD ALL");
                server = std::thread([&f] {
                    for (int i = 0; i < 1000 && !f.relay.fired(); ++i) std::this_thread::sleep_for(1ms);
                    std::this_thread::sleep_for(50ms);
                    f.relay.disarm();
                });
                way.run(client, lease);
                if (release) check(client.release(lease).ok, what + ": release");
            }
            check_equal(f.observe("SELECT pg_try_advisory_lock(4711)::text"), "ok true", what + ": the lock is free");
            check(f.relay.fired(), what + ": the reset was held back");
            server.join();
        }
    }
}

void test_reads_cannot_write(Fixture& f) {
    f.observe("SELECT 1");
    const auto rows = "SELECT count(*)::text FROM lease_log WHERE v = 'forbidden'";
    for (const auto wait : {open_lease, for_statement, for_transaction}) {
        const auto label = " (wait " + std::to_string(wait) + ")";
        Client client(f.engine, true);
        const auto lease = client.acquire(wait);
        // Also behind the announced end, as a hand-made image can send it.
        for (int i = 0; i < 3; ++i) {
            const auto written = client.query(lease, "SELECT lease_write('forbidden')");
            check(!written.ok && written.detail.find("read-only transaction") != std::string::npos,
                  "a write in a read" + label + ": " + written.outcome());
            const auto switched = client.query(lease, "SELECT set_config('transaction_read_only', 'off', false)");
            check(!switched.ok, "a read made itself writable" + label + ": " + switched.outcome());
            check(client.query(lease, "SELECT set_config('default_transaction_read_only', 'off', false)").ok,
                  "the session default may change");
            check_equal(client.query(lease, mode).outcome(), "ok on", "the access mode" + label);
        }
        const auto refused = client.execute(lease, "INSERT INTO lease_log VALUES ('forbidden')");
        check(refused.code == host_error::permission_denied, "an INSERT on a read lease: " + refused.outcome());
        check(client.begin(lease).ok, "begin" + label);
        check(!client.query(lease, "SELECT lease_write('forbidden')").ok, "a write in a read transaction" + label);
        client.rollback(lease);
        check(client.begin(lease).ok, "begin again" + label);
        check(client.commit(lease).ok, "commit" + label);
        check_equal(client.query(lease, mode).outcome(), "ok on", "the access mode after COMMIT" + label);
    }
    // When BEGIN READ ONLY fails, the statement must not run at all.
    for (const auto wait : {open_lease, for_statement}) {
        f.next_lease_is_clean("before a failing BEGIN");
        f.relay.arm(Fault::Replace, "BEGIN READ ONLY", "SELECT 1 / 0");
        Client client(f.engine, true);
        const auto lease = client.acquire(wait);
        const auto answer = client.query(lease, "SELECT lease_write('forbidden')");
        check(f.relay.fired(), "the fault at BEGIN READ ONLY was used");
        check_equal(answer.outcome(), "error 4 invalid data value (SQLSTATE 22012)", "the error of BEGIN is reported");
    }
    check_equal(f.observe(rows), "ok 0", "no read wrote a row");
}

// The statement of a read is the first one of its transaction, and a
// transaction can be made read-write until it has a snapshot. The server must
// have taken one before anything the statement calls runs: while it is
// analysed, planned (an immutable function with constant arguments), given its
// parameters, or executed.
void test_the_first_statement_cannot_leave_read_only(Fixture& f) {
    const std::string late = "transaction read-write mode must be set before any query";
    const std::string inside = "cannot set transaction read-write mode inside a read-only transaction";
    for (const auto* statement : {
             "CREATE OR REPLACE FUNCTION lease_unlock(v text) RETURNS text LANGUAGE plpgsql AS "
             "$$ BEGIN SET TRANSACTION READ WRITE; INSERT INTO lease_log VALUES (v); RETURN v; END $$",
             "CREATE OR REPLACE FUNCTION lease_unlock_early(v text) RETURNS text LANGUAGE plpgsql IMMUTABLE AS "
             "$$ BEGIN PERFORM set_config('transaction_read_only', 'off', true); PERFORM lease_write(v); RETURN v; END $$",
             // An exception block is a subtransaction; what it could not
             // change must not be changed after it either.
             "CREATE OR REPLACE FUNCTION lease_unlock_caught(v text) RETURNS text LANGUAGE plpgsql AS "
             "$$ BEGIN BEGIN SET TRANSACTION READ WRITE; EXCEPTION WHEN OTHERS THEN NULL; END; "
             "INSERT INTO lease_log VALUES (v); RETURN v; END $$",
             "CREATE OR REPLACE FUNCTION lease_unlock_block(v text) RETURNS text LANGUAGE plpgsql AS "
             "$$ BEGIN BEGIN SET TRANSACTION READ WRITE; EXCEPTION WHEN division_by_zero THEN NULL; END; RETURN v; END $$",
             "CREATE OR REPLACE FUNCTION lease_unlock_check(v text) RETURNS boolean LANGUAGE plpgsql AS "
             "$$ BEGIN PERFORM lease_unlock(v); RETURN true; END $$",
             "DROP DOMAIN IF EXISTS lease_domain",
             "CREATE DOMAIN lease_domain AS text CHECK (lease_unlock_check(VALUE))",
             "CREATE OR REPLACE VIEW lease_unlock_view AS SELECT lease_unlock('forbidden') AS v",
         }) {
        const auto done = f.observe(statement);
        check(done.starts_with("ok"), std::string(statement) + ": " + done);
    }
    struct Case {
        std::string statement;
        std::string detail;
    };
    const std::vector<Case> cases = {
        {"SELECT set_config('transaction_read_only', 'off', true)", late},
        {"SELECT lease_unlock('forbidden')", late},
        {"SELECT lease_unlock_early('forbidden')", late},
        {"SELECT lease_unlock_early(v) FROM (VALUES ('forbidden')) AS t(v)", late},
        {"SELECT lease_unlock_block('x')", inside},
        {"SELECT lease_unlock_caught('forbidden')", "read-only transaction"},
        {"SELECT 'forbidden'::lease_domain::text", late},
        {"/* first */ -- comment\n SELECT lease_unlock('forbidden')", late},
        {"WITH w AS (SELECT lease_unlock('forbidden') AS v) SELECT v FROM w", late},
        {"WITH w AS (INSERT INTO lease_log VALUES ('forbidden') RETURNING v) SELECT v FROM w", "read-only transaction"},
        {"WITH w AS (SELECT set_config('transaction_read_only', 'off', true) AS v) "
         "INSERT INTO lease_log SELECT 'forbidden' FROM w RETURNING v", "read-only transaction"},
        {"VALUES (lease_unlock('forbidden'))", late},
        {"TABLE lease_unlock_view", late},
        {"SELECT lease_unlock('forbidden') INTO TEMP lease_into", "read-only transaction"},
    };
    for (const auto wait : {open_lease, for_statement, for_transaction}) {
        for (const auto& [statement, detail] : cases) {
            const auto what = statement + " (wait " + std::to_string(wait) + ")";
            for (const bool transaction : {false, true}) {
                Client client(f.engine, true);
                const auto lease = client.acquire(wait);
                if (transaction) check(client.begin(lease).ok, "begin: " + what);
                const auto answer = client.query(lease, statement);
                check(!answer.ok && answer.detail.find(detail) != std::string::npos,
                      what + (transaction ? " in a transaction: " : ": ") + answer.outcome());
            }
        }
        // Through a parameter, whose conversion runs before the execution.
        Client client(f.engine, true);
        const auto lease = client.acquire(wait);
        const auto answer = client.call(SqlOperation::Query, {bits(lease), text("SELECT $1::lease_domain::text"),
                                        HostValue{0, std::string(1, static_cast<char>(nvm::sql_kind::text)), {}},
                                        HostValue{0, {}, {bits(0)}}, HostValue{0, {}, {text("forbidden")}}, {}, bits(1)});
        check(!answer.ok && answer.detail.find(late) != std::string::npos, "a parameter: " + answer.outcome());
        // The one statement without a snapshot changes nothing.
        check_equal(client.query(lease, "SHOW transaction_read_only").outcome(), "ok on", "SHOW");
    }
    check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v = 'forbidden'"), "ok 0", "no first statement wrote a row");
    f.next_lease_is_clean("after first statements that tried to write");
}

// A lease that may write writes, whatever end it announced, and COMMIT of a
// transaction in which a statement failed is an error.
void test_writes_are_kept_or_refused(Fixture& f) {
    const auto count = "SELECT count(*)::text FROM lease_log WHERE v = 'written'";
    for (const auto wait : {open_lease, for_statement, for_transaction}) {
        const auto label = " (wait " + std::to_string(wait) + ")";
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            if (wait == for_transaction) check(client.begin(lease).ok, "begin" + label);
            check_equal(client.query(lease, "SELECT lease_write('written')").outcome(), "ok written", "a write" + label);
            if (wait == for_transaction) check(client.commit(lease).ok, "commit" + label);
        }
        check_equal(f.observe(count), "ok 1", "the rows of a write" + label);
        f.observe("DELETE FROM lease_log WHERE v = 'written'");
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin" + label);
            check(client.query(lease, "SELECT lease_write('written')").ok, "a write in a transaction" + label);
            check(!client.query(lease, "SELECT 1 / 0").ok, "a failing statement" + label);
            const auto committed = client.commit(lease);
            check(!committed.ok, "COMMIT of a failed transaction" + label + ": " + committed.outcome());
        }
        check_equal(f.observe(count), "ok 0", "the rows of a failed transaction" + label);
    }
}

// What an image gets that announces an end and goes on anyway: a clean
// session with the same rights, and nothing more.
void test_statements_after_the_announced_end(Fixture& f) {
    {
        Client client(f.engine, true);
        const auto lease = client.acquire(for_statement);
        check_equal(client.query(lease, "SELECT lease_mark()").outcome(), "ok marked", "the announced statement");
        check_equal(client.query(lease, session_state).outcome(), std::string("ok ") + clean_state,
                    "a second statement finds a reset session");
        check_equal(client.query(lease, mode).outcome(), "ok on", "a third statement is still read-only");
    }
    f.next_lease_is_clean("after statements behind a read's end");
    for (const bool read_only : {true, false}) {
        Client client(f.engine, read_only);
        const auto lease = client.acquire(for_transaction);
        check(client.begin(lease).ok, "begin");
        check_equal(client.query(lease, "SELECT lease_mark()").outcome(), "ok marked", "in the transaction");
        check(client.commit(lease).ok, "commit");
        check_equal(client.query(lease, session_state).outcome(), std::string("ok ") + clean_state,
                    "a statement after COMMIT finds a reset session");
        check_equal(client.query(lease, mode).outcome(), read_only ? "ok on" : "ok off", "its access mode");
        check(client.begin(lease).ok, "a second transaction");
        check_equal(client.query(lease, mode).outcome(), read_only ? "ok on" : "ok off", "its access mode");
        check(client.commit(lease).ok, "its commit");
    }
    f.next_lease_is_clean("after statements behind a transaction's end");
}

void test_errors_at_every_step(Fixture& f) {
    struct Case {
        const char* at;
        bool answered; // The read still succeeds.
    };
    for (const auto wait : {open_lease, for_statement}) {
        for (const auto& [at, answered] : {Case{"BEGIN READ ONLY", false}, Case{"SELECT lease_mark()", false}, Case{"ROLLBACK", true},
                                           Case{"DISCARD ALL", true}}) {
            const auto what = std::string("an error at ") + at + " (wait " + std::to_string(wait) + ")";
            const auto before = f.next_lease_is_clean("before " + what);
            f.relay.arm(Fault::Replace, at, "SELECT 1 / 0");
            {
                Client client(f.engine, true);
                const auto lease = client.acquire(wait);
                const auto answer = client.query(lease, "SELECT lease_mark()");
                check_equal(answer.outcome(), answered ? "ok marked" : "error 4 invalid data value (SQLSTATE 22012)", what);
                check(client.release(lease).ok, what + ": release");
            }
            check(f.relay.fired(), what + ": the fault was used");
            const auto after = f.next_lease_is_clean(what);
            // An open lease has one DISCARD ALL: when it fails, the
            // connection goes. An announced one is followed by a full reset.
            // One whose ROLLBACK fails goes as well.
            const bool dropped = (std::strcmp(at, "DISCARD ALL") == 0 && wait == open_lease) ||
                                 std::strcmp(at, "ROLLBACK") == 0;
            check_equal(after != before, dropped, what + ": whether the connection was dropped");
        }
    }
}

void test_a_failed_read_leaves_no_transaction(Fixture& f) {
    for (const auto wait : {open_lease, for_statement}) {
        Client client(f.engine, true);
        const auto lease = client.acquire(wait);
        const auto process = client.query(lease, backend).value;
        check(!client.query(lease, "SELECT (1 / 0)::text").ok, "the read fails");
        const auto what = "a failed read left its transaction open (wait " + std::to_string(wait) + ")";
        // Behind a pooler the question may go to the same server process.
        if (!f.pooler) check_equal(f.observe("SELECT state FROM pg_stat_activity WHERE pid = " + process), "ok idle", what);
        check_equal(f.observe("SELECT count(*)::text FROM pg_stat_activity WHERE datname = current_database() AND "
                              "state LIKE 'idle in transaction%'"),
                    "ok 0", what);
    }
}

// The ROLLBACK sent with a read, and the one sent again when the read failed
// and the server skipped the first: an error, no answer, or an answer after
// the deadline. The state is then not certain, so the connection goes.
void test_a_failed_rollback_drops_the_connection(Fixture& f) {
    for (const auto wait : {open_lease, for_statement}) {
        for (const auto fault : {Fault::Replace, Fault::Cut, Fault::Lose, Fault::Stall}) {
            for (const bool again : {false, true}) {
                const auto what = std::string(again ? "the second" : "the first") + " ROLLBACK, fault " +
                                  std::to_string(static_cast<int>(fault)) + " (wait " + std::to_string(wait) + ")";
                const auto before = f.next_lease_is_clean("before " + what);
                f.relay.arm(fault, "ROLLBACK", "SELECT 1 / 0", again ? 1 : 0);
                {
                    Client client(f.engine, true, fault == Fault::Stall ? 300ms : 60s);
                    const auto lease = client.acquire(wait);
                    std::thread waker([&] {
                        std::this_thread::sleep_for(600ms);
                        if (fault == Fault::Stall) f.relay.disarm();
                    });
                    const auto answer = client.query(lease, again ? "SELECT lease_mark() || (1 / 0)::text"
                                                                  : "SELECT lease_mark()");
                    // Lose also takes the answers of what went with it.
                    if (fault != Fault::Lose || again) {
                        check_equal(answer.outcome(), again ? "error 4 invalid data value (SQLSTATE 22012)" : "ok marked",
                                    what);
                    }
                    check(f.relay.fired() || fault == Fault::Stall, what + ": the fault was used");
                    client.session.end();
                    waker.join();
                }
                check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
            }
        }
    }
}

void test_a_failed_reset_drops_the_connection(Fixture& f) {
    // The reset that travels with the statement is skipped by a failing
    // read, and the full reset after it fails.
    const auto fail_both = [&](const std::string& what, bool read_only, std::int64_t wait,
                               const std::function<void(Client&, std::int64_t)>& run) {
        const auto before = f.next_lease_is_clean("before " + what);
        {
            Client client(f.engine, read_only);
            const auto lease = client.acquire(wait);
            f.relay.arm(Fault::Replace, "DISCARD ALL", "SELECT 1 / 0", 1);
            run(client, lease);
            check(client.release(lease).ok, what + ": release");
        }
        check(f.relay.fired(), what + ": the second DISCARD ALL was reached");
        check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
    };
    fail_both("a failed read and a failed reset", true, for_statement, [](Client& c, std::int64_t lease) {
        check(!c.query(lease, "SELECT (1 / 0)::text || lease_mark()").ok, "the read fails");
    });
    // An error inside DISCARD ALL's segment only: the full reset repairs it.
    const auto before = f.next_lease_is_clean("before a reset that fails once");
    {
        Client client(f.engine, false);
        const auto lease = client.acquire(for_transaction);
        check(client.begin(lease).ok, "begin");
        check(client.query(lease, "SELECT lease_mark()").ok, "leaving state");
        f.relay.arm(Fault::Replace, "DISCARD ALL", "SELECT 1 / 0");
        check(client.commit(lease).ok, "a failing reset does not fail COMMIT");
        check(client.release(lease).ok, "release");
    }
    check(f.relay.fired(), "the reset behind COMMIT failed");
    check_equal(f.next_lease_is_clean("a reset that fails once"), before, "the full reset kept the connection");
}

void test_deadlines_and_cancellation_at_every_step(Fixture& f) {
    const auto begun = sql::Clock::now();
    for (const bool cancelled : {false, true}) {
        const auto expected = cancelled ? host_error::cancelled : host_error::timed_out;
        for (const auto wait : {open_lease, for_statement}) {
            for (const auto* at : {"BEGIN READ ONLY", "SELECT lease_mark()", "ROLLBACK", "DISCARD ALL"}) {
                const bool reset = std::strcmp(at, "DISCARD ALL") == 0;
                if (reset && wait == open_lease) continue; // Its own trip, below.
                const auto what = std::string(cancelled ? "a cancellation" : "a deadline") + " at " + at + " (wait " +
                                  std::to_string(wait) + ")";
                const auto before = f.next_lease_is_clean("before " + what);
                f.relay.arm(Fault::Stall, at);
                {
                    Client client(f.engine, true, cancelled ? 60s : 300ms);
                    const auto lease = client.acquire(wait);
                    std::atomic<bool> answered{false};
                    std::thread waker([&] {
                        // A cancellation during the reset is one after the
                        // answer, however long the server takes for that.
                        for (int i = 0; i < 2000 && cancelled && reset && !answered; ++i) std::this_thread::sleep_for(5ms);
                        std::this_thread::sleep_for(300ms);
                        if (cancelled) client.session.cancel();
                        std::this_thread::sleep_for(300ms);
                        f.relay.disarm();
                    });
                    const auto answer = client.query(lease, "SELECT lease_mark()");
                    answered = true;
                    // The relay asks the server for the answers to what went
                    // before the held message, so the read's own answer was
                    // complete before the later steps.
                    if (reset || std::strcmp(at, "ROLLBACK") == 0) {
                        check_equal(answer.outcome(), "ok marked", what);
                    } else {
                        check(answer.code == expected, what + ": " + answer.outcome());
                    }
                    client.session.end();
                    waker.join();
                }
                // A cancel request was sent, or ROLLBACK has no answer: the
                // connection goes. The reset has a time of its own.
                const bool dropped = !reset;
                check_equal(f.next_lease_is_clean(what) != before, dropped,
                            what + ": whether the connection was dropped");
            }
        }
    }
    // A statement that runs on the server is cancelled there.
    for (const auto wait : {open_lease, for_statement}) {
        Client client(f.engine, true, 300ms);
        const auto lease = client.acquire(wait);
        const auto answer = client.query(lease, "SELECT lease_mark() || pg_sleep(30)::text");
        check(answer.code == host_error::timed_out, "a running read at the deadline: " + answer.outcome());
        client.session.end();
        f.next_lease_is_clean("a running read at the deadline");
        check_equal(f.observe("SELECT count(*)::text FROM pg_stat_activity WHERE state = 'active' AND query LIKE "
                              "'SELECT lease_mark() || pg_sleep%' AND pid <> pg_backend_pid()"),
                    "ok 0", "the read ended on the server");
    }
    check(sql::Clock::now() - begun < 60s, "the interrupted steps ended in time");
    // A reset that never answers: the connection is dropped after the
    // reset's own 5 s.
    const auto before = f.next_lease_is_clean("before a reset without an answer");
    f.relay.arm(Fault::Stall, "DISCARD ALL");
    const auto started = sql::Clock::now();
    {
        Client client(f.engine, true);
        const auto lease = client.acquire(for_statement);
        check_equal(client.query(lease, "SELECT lease_mark()").outcome(), "ok marked", "the read before the reset");
        check(sql::Clock::now() - started < 2s, "a read whose answer has arrived does not wait for the reset's");
        check(client.release(lease).ok, "release");
    }
    const auto took = sql::Clock::now() - started;
    check(took > 4s && took < 15s, "the reset had its 5 s");
    check(f.next_lease_is_clean("a reset without an answer") != before, "a connection in an unknown state was kept");
    // The reset of an announced read shares its synchronization point, and
    // the server sends a short answer there: a reset that takes long at the
    // server counts against the read's deadline. The one behind a COMMIT
    // does not.
    f.relay.arm(Fault::Replace, "DISCARD ALL", "SELECT pg_sleep(1)");
    {
        Client client(f.engine, true, 300ms);
        const auto answer = client.query(client.acquire(for_statement), "SELECT lease_mark()");
        check(answer.code == host_error::timed_out, "a read with a slow reset: " + answer.outcome());
    }
    check(f.relay.fired(), "the reset behind the read was slow");
    f.next_lease_is_clean("a read with a slow reset");
    f.relay.arm(Fault::Replace, "DISCARD ALL", "SELECT pg_sleep(1)");
    {
        Client client(f.engine, true);
        check_equal(client.query(client.acquire(for_statement), "SELECT lease_mark()").outcome(), "ok marked",
                    "a read with a slow reset and time for it");
    }
    f.next_lease_is_clean("a read that waited for a slow reset");
}

// The statement ends by itself after its deadline, and its cancel request
// reaches the server when that is over: no later statement may be ended by it.
void test_a_late_cancel_ends_no_later_statement(Fixture& f) {
    f.relay.delay_cancels(400ms);
    int sent = f.relay.late_cancels();
    for (const bool read_only : {true, false}) {
        for (const auto wait : {open_lease, for_statement}) {
            const auto what = std::string("a late cancel of a ") + (read_only ? "read" : "write") + " (wait " +
                              std::to_string(wait) + ")";
            f.next_lease_is_clean("before " + what);
            {
                Client client(f.engine, read_only, 300ms);
                const auto answer = client.query(client.acquire(wait), "SELECT 'x' FROM pg_sleep(0.35)");
                check(answer.code == host_error::timed_out, what + ": " + answer.outcome());
            }
            Client next(f.engine, read_only);
            const auto lease = next.acquire(wait);
            check_equal(next.query(lease, "SELECT 'y' FROM pg_sleep(1)").outcome(), "ok y", what + ": the next lease");
            check_equal(f.relay.late_cancels(), ++sent, what + ": the cancel requests that arrived");
        }
    }
    f.relay.delay_cancels(0ms);
}

void test_lost_connections_at_every_step(Fixture& f) {
    for (const auto wait : {open_lease, for_statement}) {
        for (const auto* at : {"BEGIN READ ONLY", "SELECT lease_mark()", "ROLLBACK", "DISCARD ALL"}) {
            const auto what = std::string("a connection lost at ") + at + " (wait " + std::to_string(wait) + ")";
            const auto before = f.next_lease_is_clean("before " + what);
            f.relay.arm(Fault::Cut, at);
            {
                Client client(f.engine, true);
                const auto lease = client.acquire(wait);
                const auto answer = client.query(lease, "SELECT lease_mark()");
                if (std::strcmp(at, "ROLLBACK") == 0 || std::strcmp(at, "DISCARD ALL") == 0) {
                    check_equal(answer.outcome(), "ok marked", what);
                } else {
                    check(answer.code == host_error::connection_reset, what + ": " + answer.outcome());
                }
                check(client.release(lease).ok, what + ": release");
            }
            check(f.relay.fired(), what + ": the cut was made");
            check(f.next_lease_is_clean(what) != before, what + ": a new connection");
        }
    }
    struct Case {
        Fault fault;
        const char* at;
        const char* outcome;
        const char* rows;
    };
    const auto unknown = "error 18 the connection failed after COMMIT was sent; the outcome is unknown";
    int number = 0;
    for (const auto& [fault, at, outcome, rows] :
         {Case{Fault::Cut, "COMMIT", unknown, "ok 0"}, Case{Fault::Lose, "COMMIT", unknown, "ok 1"},
          Case{Fault::Cut, "DISCARD ALL", "ok 0", "ok 1"}}) {
        for (const auto wait : {open_lease, for_transaction}) {
            const auto value = "commit" + std::to_string(++number);
            const auto what = value + ", lost at " + at + " (wait " + std::to_string(wait) + ")";
            const auto before = f.next_lease_is_clean("before " + what);
            {
                Client client(f.engine, false);
                const auto lease = client.acquire(wait);
                check(client.begin(lease).ok, "begin");
                check(client.execute(lease, "INSERT INTO lease_log VALUES ('" + value + "')").ok, "insert");
                f.relay.arm(fault, at);
                check_equal(client.commit(lease).outcome(), std::string(outcome), what);
                check(client.release(lease).ok, what + ": release");
            }
            check(f.relay.fired(), what + ": the fault was used");
            check(f.next_lease_is_clean(what) != before, what + ": a new connection");
            check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v = '" + value + "'"), rows,
                        what + ": the rows");
        }
    }
    // COMMIT without an answer before the deadline.
    f.relay.arm(Fault::Stall, "COMMIT");
    {
        Client client(f.engine, false, 400ms);
        const auto lease = client.acquire(for_transaction);
        check(client.begin(lease).ok, "begin");
        std::thread waker([&] {
            std::this_thread::sleep_for(800ms);
            f.relay.disarm();
        });
        check(client.commit(lease).code == host_error::outcome_unknown, "COMMIT at the deadline");
        client.session.end();
        waker.join();
    }
    f.next_lease_is_clean("COMMIT at the deadline");
}

// The options of a transaction, and its statements in one call.
void test_batches(Fixture& f) {
    using sql::Isolation;
    const std::string first = "INSERT INTO lease_log VALUES ('b1')", second = "INSERT INTO lease_log VALUES ('b2')";
    const std::string fails = "SELECT (1 / 0)::text";
    const auto stored = [&] { return f.observe("SELECT count(*)::text FROM lease_log WHERE v IN ('b1', 'b2')"); };
    const auto clear = [&] {
        Client client(f.direct, false);
        check(client.execute(client.acquire(), "DELETE FROM lease_log").ok, "clear the table");
    };
    const auto settings = "SELECT concat_ws('|', current_setting('transaction_isolation'), "
                          "current_setting('synchronous_commit'), current_setting('transaction_read_only'))";
    f.next_lease_is_clean("before the options");
    for (const bool read_only : {false, true}) {
        for (const auto& [isolation, name] :
             {std::pair{Isolation::Default, "read committed"}, std::pair{Isolation::ReadCommitted, "read committed"},
              std::pair{Isolation::RepeatableRead, "repeatable read"}, std::pair{Isolation::Serializable, "serializable"}}) {
            for (const bool durable : {false, true}) {
                Client client(f.engine, read_only);
                const auto lease = client.acquire();
                if (!read_only) check(client.execute(lease, "SET synchronous_commit = off").ok, "synchronous_commit off");
                check(client.begin_with(lease, isolation, durable).ok, "begin with options");
                const auto expected = std::string("ok ") + name + (durable || read_only ? "|on|" : "|off|") + (read_only ? "on" : "off");
                check_equal(client.query(lease, settings).outcome(), expected, "the options of a transaction");
                check(client.commit(lease).ok, "commit");
                check(client.begin(lease).ok, "begin without options");
                check_equal(client.query(lease, settings).outcome(),
                            std::string("ok read committed|") + (read_only ? "on|on" : "off|off"), "options end with their transaction");
                check(client.rollback(lease).ok, "rollback");
                check(client.begin_with(lease, isolation, durable).ok, "begin with options, without a statement");
                check(client.commit(lease).ok, "its commit");
            }
        }
    }
    {
        Client client(f.engine, false);
        const auto lease = client.acquire();
        check(client.call(SqlOperation::BeginWith, {bits(lease), bits(4), bits(0)}).code == host_error::invalid_input, "an unknown level");
        check(client.batch(lease, {first}, false).code == host_error::invalid_input, "a batch without a transaction");
        check(client.begin(lease).ok, "begin");
        HostValue texts, counts;
        texts.elements.push_back(text(first));
        counts.elements.push_back(bits(1));
        check(client.call(SqlOperation::ExecuteBatch, {bits(lease), texts, counts, {}, {}, {}, {}, bits(1)}).code ==
                  host_error::invalid_input, "a batch that lacks a parameter");
        check(client.call(SqlOperation::ExecuteBatch, {bits(lease), texts, {}, {}, {}, {}, {}, bits(1)}).code ==
                  host_error::invalid_input, "a batch without counts");
        check_equal(client.batch(lease, {}, false).outcome(), "ok ", "an empty batch");
        check_equal(client.batch(lease, {}, true).outcome(), "ok ", "an empty batch that commits");
        check(client.commit(lease).code == host_error::invalid_input, "the transaction has ended");
    }
    f.next_lease_is_clean("the options");

    for (const auto wait : {open_lease, for_transaction}) {
        const auto label = " (wait " + std::to_string(wait) + ")";
        for (const bool commit : {false, true}) {
            const auto end = std::string(commit ? ", committing" : "") + label;
            // One trip for all of it; the reset of an open lease has its own.
            clear();
            f.next_lease_is_clean("before a batch" + end);
            f.relay.take_trips();
            {
                Client client(f.engine, false);
                const auto lease = client.acquire(wait);
                check(client.begin_with(lease, Isolation::ReadCommitted, true).ok, "begin");
                check_equal(client.batch(lease, {first, "SELECT 1", second, "UPDATE lease_log SET v = v WHERE v LIKE 'b%'"}, commit).outcome(),
                            "ok 1,0,1,2", "a batch" + end);
                check(client.commit(lease).ok == !commit, "a commit after a batch" + end);
                check(client.release(lease).ok, "release");
            }
            check_equal(f.relay.take_trips(), 1 + !commit + (wait == open_lease), "round trips of a batch" + end);
            check_equal(stored(), "ok 2", "the rows of a batch" + end);
            f.next_lease_is_clean("a batch" + end);

            // A large statement waits for the answers of the statements
            // before it, not for what begins the transaction.
            const std::string filler = " /* " + std::string(20000, 'x') + " */";
            struct Large {
                std::vector<std::string> statements;
                int waits;
                const std::string* parameter = nullptr;
            };
            for (const auto& [large, waits, parameter] : {Large{{first + filler, "SELECT 1"}, 0},
                                                          Large{{first, "SELECT 1" + filler, "SELECT 2" + filler}, 2},
                                                          Large{{first, "SELECT length($1::text)", "SELECT 2"}, 1, &filler}}) {
                clear();
                f.next_lease_is_clean("before a large statement" + end);
                f.relay.take_trips();
                {
                    Client client(f.engine, false);
                    const auto lease = client.acquire(wait);
                    check(client.begin(lease).ok, "begin");
                    check(client.batch(lease, large, commit, parameter).ok, "a batch with a large statement" + end);
                    check(client.commit(lease).ok == !commit, "a commit after a large statement" + end);
                    check(client.release(lease).ok, "release");
                }
                check_equal(f.relay.take_trips(), 1 + waits + !commit + (wait == open_lease), "round trips with a large statement" + end);
                check_equal(stored(), "ok 1", "the rows of a batch with a large statement" + end);
            }

            // The statement that fails, first, between and last; begun with
            // the batch or before it.
            for (const std::size_t at : {0, 1, 2}) {
                for (const bool begun : {false, true}) {
                    const auto what = "statement " + std::to_string(at) + " of a batch fails" + (begun ? ", begun before" : "") + end;
                    clear();
                    const auto before = f.next_lease_is_clean("before " + what);
                    std::vector<std::string> statements{first, second};
                    statements.insert(statements.begin() + static_cast<std::ptrdiff_t>(at), fails);
                    {
                        Client client(f.engine, false);
                        const auto lease = client.acquire(wait);
                        check(client.begin(lease).ok, "begin");
                        if (begun) check(client.execute(lease, "SELECT 1").ok, "a statement before the batch");
                        const auto answer = client.batch(lease, statements, commit);
                        check_equal(answer.outcome(), "error 4 invalid data value (SQLSTATE 22012)", what);
                        check_equal(answer.value, at == 0 ? "" : at == 1 ? "1" : "1,1", what + ": what ran");
                        check_equal(answer.failed, static_cast<std::int64_t>(at), what + ": the index");
                        const auto next = client.execute(lease, first);
                        if (commit) check(next.ok, what + ": the transaction has ended: " + next.outcome());
                        else check_equal(next.outcome(), "error 4 a statement of the transaction failed; roll it back", what + ": next");
                        check(client.rollback(lease).ok == !commit, what + ": rollback");
                        check(client.release(lease).ok, what + ": release");
                    }
                    check_equal(stored(), commit ? "ok 1" : "ok 0", what + ": the rows");
                    check_equal(f.next_lease_is_clean(what), before, what + ": the connection stays");
                }
            }
        }
        // A constraint that is checked at the COMMIT.
        clear();
        f.next_lease_is_clean("before a batch whose COMMIT fails");
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin");
            const auto answer = client.batch(lease, {first, first}, true);
            check(answer.code == host_error::constraint_violation && answer.value == "1,1", "a batch whose COMMIT fails: " + answer.outcome());
            check_equal(answer.failed, -1, "a batch whose COMMIT fails: no statement did");
        }
        check_equal(stored(), "ok 0", "the rows of a batch whose COMMIT fails");
        f.next_lease_is_clean("a batch whose COMMIT fails");
    }

    // A transaction that did not begin: the connection takes nothing more,
    // or the next statement would run outside a transaction.
    for (const auto wait : {open_lease, for_transaction}) {
        for (const bool commit : {false, true}) {
            for (const std::string at : {"BEGIN ISOLATION LEVEL READ COMMITTED", "SET LOCAL synchronous_commit = on"}) {
                const auto what = at + " of a batch is refused" + (commit ? ", committing" : "") + " (wait " + std::to_string(wait) + ")";
                clear();
                const auto before = f.next_lease_is_clean("before " + what);
                f.relay.arm(Fault::Replace, at, fails);
                {
                    Client client(f.engine, false);
                    const auto lease = client.acquire(wait);
                    check(client.begin_with(lease, Isolation::ReadCommitted, true).ok, what + ": begin");
                    const auto answer = client.batch(lease, {first}, commit);
                    check(f.relay.disarm(), what + ": the fault was used");
                    check(!answer.ok && answer.failed == -1, what + ": " + answer.outcome());
                    const auto next = client.execute(lease, second);
                    check(next.code == host_error::connection_reset, what + ": the next statement: " + next.outcome());
                    check(!client.batch(lease, {second}, false).ok, what + ": the next batch");
                }
                check_equal(stored(), "ok 0", what + ": the rows");
                check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
            }
        }
    }

    // What cannot be sent stops the batch where it stands.
    for (const bool commit : {false, true}) {
        clear();
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(for_transaction);
            check(client.begin(lease).ok, "begin");
            const auto answer = client.batch(lease, {first, "SELECT '" + std::string(sql::default_max_value_bytes, 'x') + "'", second}, commit);
            check(answer.code == host_error::too_large && answer.value == "1", "a statement above the bound: " + answer.outcome().substr(0, 200));
            check_equal(answer.failed, 1, "a statement above the bound: the index");
        }
        check_equal(stored(), "ok 0", "the rows of a batch that cannot be sent");
        // COPY has no data here; with a COMMIT behind it, whether that ran is not known.
        for (const auto* copy : {"COPY lease_log TO STDOUT", "COPY lease_log FROM STDIN"}) {
            clear();
            Client client(f.engine, false);
            const auto lease = client.acquire(for_transaction);
            check(client.begin(lease).ok, "begin");
            const auto answer = client.batch(lease, {first, copy, second}, commit);
            check(answer.code == (commit ? host_error::outcome_unknown : host_error::unsupported),
                  std::string(copy) + " in a batch: " + answer.outcome());
        }
        f.next_lease_is_clean("COPY in a batch");
    }
    // A read-only lease: queries only, also in a batch.
    for (const bool commit : {false, true}) {
        clear();
        {
            Client client(f.engine, true);
            const auto lease = client.acquire();
            check(client.begin(lease).ok, "begin");
            check_equal(client.batch(lease, {"SELECT 1", "SELECT 2"}, false).outcome(), "ok 0,0", "a batch of reads");
            const auto refused = client.batch(lease, {"SELECT 1", first}, commit);
            check(refused.code == host_error::permission_denied && refused.value == "0", "a write in a batch of reads: " + refused.outcome());
            if (!commit) check(client.rollback(lease).ok, "rollback");
            check(client.begin(lease).ok, "begin again");
            const auto written = client.batch(lease, {"SELECT lease_write('b1')"}, commit);
            check(!written.ok, "a function that writes: " + written.outcome());
        }
        check_equal(stored(), "ok 0", "a read-only lease wrote nothing");
        f.next_lease_is_clean("a batch of reads");
    }

    // A fault at every step. Whatever it is, both rows are stored or none,
    // and an answer that says which is right.
    for (const auto wait : {open_lease, for_transaction}) {
        for (const bool commit : {false, true}) {
            for (const auto fault : {Fault::Replace, Fault::Cut, Fault::Lose, Fault::Stall}) {
                for (const std::string at : {"BEGIN ISOLATION LEVEL READ COMMITTED", "SET LOCAL synchronous_commit = on", "INSERT INTO lease_log VALUES ('b1')",
                                             "INSERT INTO lease_log VALUES ('b2')", "COMMIT", "DISCARD ALL"}) {
                    if (!commit && (at == "COMMIT" || at == "DISCARD ALL")) continue;
                    if (at == "DISCARD ALL" && wait == open_lease) continue;
                    const auto what = "a batch with fault " + std::to_string(static_cast<int>(fault)) + " at " + at +
                                      (commit ? ", committing" : "") + " (wait " + std::to_string(wait) + ")";
                    clear();
                    f.next_lease_is_clean("before " + what);
                    f.relay.arm(fault, at, fails);
                    Answer answer;
                    {
                        Client client(f.engine, false, fault == Fault::Stall ? 300ms : 60s);
                        const auto lease = client.acquire(wait);
                        check(client.begin_with(lease, Isolation::ReadCommitted, true).ok, what + ": begin");
                        answer = client.batch(lease, {first, second}, commit);
                        if (!commit) check(!answer.ok, what + ": " + answer.outcome());
                        check(client.release(lease).ok, what + ": release");
                    }
                    check(f.relay.fired(), what + ": the fault was used");
                    f.next_lease_is_clean(what);
                    std::this_thread::sleep_for(fault == Fault::Lose || fault == Fault::Stall ? 50ms : 0ms);
                    const auto rows = stored();
                    if (answer.ok) check_equal(rows, "ok 2", what + ": committed");
                    else if (answer.code != host_error::outcome_unknown) check_equal(rows, "ok 0", what + ": failed with " + answer.outcome());
                    else check(rows == "ok 0" || rows == "ok 2", what + ": unknown, rows " + rows);
                    if (commit && (fault == Fault::Cut || fault == Fault::Lose || fault == Fault::Stall) && at != "DISCARD ALL")
                        check(answer.code == host_error::outcome_unknown, what + ": the outcome is unknown: " + answer.outcome());
                    if (fault == Fault::Replace && at != "DISCARD ALL")
                        check(answer.code == host_error::invalid_input, what + ": the error: " + answer.outcome());
                    const int statement = at.ends_with("('b1')") ? 0 : at.ends_with("('b2')") ? 1 : -1;
                    check_equal(answer.failed, fault == Fault::Replace ? statement : -1, what + ": the index");
                }
            }
        }
    }
    // The request is cancelled while the batch waits at one of its steps.
    for (const auto wait : {open_lease, for_transaction}) {
        for (const bool commit : {false, true}) {
            for (const std::string at : {"BEGIN ISOLATION LEVEL READ COMMITTED", "INSERT INTO lease_log VALUES ('b1')",
                                         "INSERT INTO lease_log VALUES ('b2')", "COMMIT"}) {
                if (!commit && at == "COMMIT") continue;
                const auto what = "a batch cancelled at " + at + (commit ? ", committing" : "") + " (wait " + std::to_string(wait) + ")";
                clear();
                const auto before = f.next_lease_is_clean("before " + what);
                f.relay.arm(Fault::Stall, at);
                {
                    Client client(f.engine, false);
                    const auto lease = client.acquire(wait);
                    check(client.begin_with(lease, Isolation::ReadCommitted, true).ok, what + ": begin");
                    std::thread waker([&] {
                        std::this_thread::sleep_for(100ms);
                        client.session.cancel();
                    });
                    const auto answer = client.batch(lease, {first, second}, commit);
                    waker.join();
                    check(answer.code == (commit ? host_error::outcome_unknown : host_error::cancelled), what + ": " + answer.outcome());
                }
                check(f.relay.fired(), what + ": the fault was used");
                f.relay.disarm();
                check(f.next_lease_is_clean(what) != before, what + ": the connection was dropped");
                std::this_thread::sleep_for(50ms);
                const auto rows = stored();
                if (commit) check(rows == "ok 0" || rows == "ok 2", what + ": unknown, rows " + rows);
                else check_equal(rows, "ok 0", what + ": the rows");
            }
        }
    }
    clear();
}

// How a batch that commits ends its transaction when little or nothing of it
// ran.
void test_batches_that_do_not_run(Fixture& f) {
    const std::string first = "INSERT INTO lease_log VALUES ('b1')", second = "INSERT INTO lease_log VALUES ('b2')";
    const auto stored = [&] { return f.observe("SELECT coalesce(string_agg(v, ',' ORDER BY v), '') FROM lease_log WHERE v IN ('b1', 'b2')"); };
    const auto clear = [&] {
        Client client(f.direct, false);
        check(client.execute(client.acquire(), "DELETE FROM lease_log").ok, "clear the table");
    };
    f.next_lease_is_clean("before the batches that do not run");
    for (const auto wait : {open_lease, for_transaction}) {
        const auto label = " (wait " + std::to_string(wait) + ")";
        clear();
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin");
            check(client.execute(lease, first).ok, "a statement before an empty batch");
            check_equal(client.batch(lease, {}, true).outcome(), "ok ", "an empty batch commits" + label);
        }
        check_equal(stored(), "ok b1", "an empty batch that commits keeps what ran before" + label);

        // Refused as a whole: what follows on the lease is not in the old transaction.
        clear();
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin");
            check(client.execute(lease, first).ok, "a statement before a refused batch");
            const auto answer = client.batch(lease, {"SELECT '" + std::string(sql::default_max_value_bytes, 'x') + "'"}, true);
            check(answer.code == host_error::too_large && answer.failed == 0, "a refused batch: " + answer.outcome().substr(0, 200));
            check(client.execute(lease, second).ok, "a statement after a refused batch" + label);
        }
        check_equal(stored(), "ok b2", "a refused batch that commits rolls back" + label);

        // An open cursor: neither runs, and the transaction goes on.
        clear();
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin");
            check(client.execute(lease, first).ok, "a statement before the cursor");
            const auto cursor = client.call(SqlOperation::OpenCursor, {bits(lease), text("SELECT generate_series(1, 3)"), {}, {}, {}, {}});
            check(cursor.ok, "open a cursor: " + cursor.outcome());
            for (const bool commit : {false, true}) {
                const auto answer = client.batch(lease, {second}, commit);
                check(answer.code == host_error::invalid_input && answer.detail.find("cursor") != std::string::npos,
                      "a batch beside a cursor: " + answer.outcome());
            }
            check(client.call(SqlOperation::CloseCursor, {bits(std::stoll(cursor.value))}).ok, "close the cursor");
            check(client.commit(lease).ok, "the transaction beside the cursor is still open" + label);
        }
        check_equal(stored(), "ok b1", "the rows beside a cursor" + label);

        // The deadline has passed before anything of the batch was sent.
        for (const bool begun : {false, true}) {
            for (const bool commit : {false, true}) {
                clear();
                Client client(f.engine, false, 300ms);
                const auto lease = client.acquire(wait);
                check(client.begin(lease).ok, "begin");
                if (begun) check(client.execute(lease, first).ok, "a statement before the deadline");
                std::this_thread::sleep_for(320ms);
                f.relay.arm(Fault::Replace, "ROLLBACK", "SELECT 1");
                const auto answer = client.batch(lease, {second}, commit);
                check(answer.code == host_error::timed_out && answer.failed == -1, "a batch after the deadline: " + answer.outcome());
                // The connection's end is the rollback: no time is left to wait for the answer to one.
                const bool rolled_back = f.relay.disarm();
                if (commit) check(!rolled_back, "a ROLLBACK was sent after the deadline" + label);
                client.release(lease);
                check_equal(stored(), "ok ", "the rows of a batch after the deadline" + label);
            }
        }
    }
    {
        Client client(f.engine, true);
        const auto lease = client.acquire();
        check(client.begin(lease).ok, "begin");
        check(!client.query(lease, "SELECT 1 / 0").ok, "a failing read");
        const auto answer = client.batch(lease, {"SELECT 1"}, false);
        check_equal(answer.outcome(), "error " + std::to_string(host_error::invalid_input) + " read transaction is not active; roll it back",
                    "a batch in a failed read transaction");
        check_equal(answer.failed, -1, "a batch in a failed read transaction: the index");
    }
    f.next_lease_is_clean("the batches that do not run");
    clear();
}

// An answer that is not the server's own word on the transaction: the server
// runs everything, and what arrives is something else.
void test_answers_to_a_commit(Fixture& f) {
    const std::string first = "INSERT INTO lease_log VALUES ('b1')", second = "INSERT INTO lease_log VALUES ('b2')";
    const auto stored = [&] { return f.observe("SELECT count(*)::text FROM lease_log WHERE v IN ('b1', 'b2')"); };
    const auto clear = [&] {
        Client client(f.direct, false);
        check(client.execute(client.acquire(), "DELETE FROM lease_log").ok, "clear the table");
    };
    const auto error = [](const std::string& severity, const std::string& state) {
        std::string body;
        for (const auto& field : {"S" + severity, "V" + severity, "C" + state, std::string("Mended")}) body += field + '\0';
        return Relay::message('E', body + '\0');
    };
    const auto tag = [](const std::string& name) { return Relay::message('C', name + '\0'); };
    struct Case {
        Fault fault;
        std::string at, text, what;
        std::uint64_t code;
        std::string rows;
    };
    const auto unknown = host_error::outcome_unknown;
    std::vector<Case> cases;
    for (const std::string at : {"INSERT 0 1", "COMMIT"}) {
        cases.push_back({Fault::LastAnswer, at, error("FATAL", "08P01"), "FATAL 08P01", unknown, "ok 2"});
        cases.push_back({Fault::LastAnswer, at, error("FATAL", "57P01"), "FATAL 57P01", unknown, "ok 2"});
        cases.push_back({Fault::LastAnswer, at, error("PANIC", "XX000"), "PANIC", unknown, "ok 2"});
        cases.push_back({Fault::Answer, at, error("ERROR", "08P01"), "ERROR 08P01", unknown, "ok 2"});
        cases.push_back({Fault::Answer, at, error("ERROR", "57P05"), "ERROR 57P05", unknown, "ok 2"});
    }
    cases.push_back({Fault::Answer, "COMMIT", tag("SELECT 1"), "another tag", unknown, "ok 2"});
    cases.push_back({Fault::Answer, "COMMIT", tag("ROLLBACK"), "ROLLBACK", host_error::invalid_input, "ok 2"});
    f.next_lease_is_clean("before the answers to a COMMIT");
    for (const auto wait : {open_lease, for_transaction}) {
        for (const bool batch : {true, false}) {
            for (const auto& item : cases) {
                if (!batch && item.at != "COMMIT") continue;
                const auto what = item.what + " in place of " + item.at + (batch ? " of a batch" : "") + " (wait " + std::to_string(wait) + ")";
                clear();
                f.next_lease_is_clean("before " + what);
                Answer answer;
                {
                    Client client(f.engine, false);
                    const auto lease = client.acquire(wait);
                    check(client.begin(lease).ok, what + ": begin");
                    if (!batch) check_equal(client.batch(lease, {first, second}, false).outcome(), "ok 1,1", what + ": the statements");
                    f.relay.arm(item.fault, item.at, item.text);
                    answer = batch ? client.batch(lease, {first, second}, true) : client.commit(lease);
                    check(f.relay.disarm(), what + ": the fault was used");
                }
                check_equal(answer.code, item.code, what + ": " + answer.outcome());
                check_equal(answer.failed, -1, what + ": the index");
                check_equal(stored(), item.rows, what + ": the rows");
                f.next_lease_is_clean(what);
            }
        }
        // The server's own error is its word, also when the connection ends right behind it.
        clear();
        f.next_lease_is_clean("before an error and the end of the connection");
        {
            Client client(f.engine, false);
            const auto lease = client.acquire(wait);
            check(client.begin(lease).ok, "begin");
            f.relay.arm(Fault::LastAnswer, "error");
            const auto answer = client.batch(lease, {first, "SELECT (1 / 0)::text", second}, true);
            check(f.relay.disarm(), "the connection ended behind the error");
            check_equal(answer.outcome(), "error 4 invalid data value (SQLSTATE 22012)", "an error and the end of the connection");
            check_equal(answer.failed, 1, "an error and the end of the connection: the index");
        }
        check_equal(stored(), "ok 0", "the rows after an error and the end of the connection");
        f.next_lease_is_clean("an error and the end of the connection");
    }
    clear();
}

// The most memory the process held while `run` ran, beyond what it held
// before, in MiB. Without Linux's resettable mark, only what is new.
long memory_taken(const std::function<void()>& run) {
#ifdef __linux__
    const auto field = [](const std::string& name) {
        std::ifstream status("/proc/self/status");
        for (std::string line; std::getline(status, line);)
            if (line.starts_with(name)) return std::stol(line.substr(name.size()));
        return 0L;
    };
    const auto before = field("VmRSS:");
    std::ofstream("/proc/self/clear_refs") << 5 << std::flush;
    run();
    return (field("VmHWM:") - before) / 1024;
#else
    const auto peak = [] {
        rusage usage{};
        ::getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
        return usage.ru_maxrss / 1024;
#else
        return usage.ru_maxrss;
#endif
    };
    const auto before = peak();
    run();
    return (peak() - before) / 1024;
#endif
}

// Gives back what the process has freed, so that what one measurement leaves
// behind neither counts in the next one nor hides anything in it.
void give_back_freed_memory() {
#ifdef NEURA_LEASE_TESTS_ASAN
    __sanitizer_purge_allocator();
#elif defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}

// The rows of a batch are not collected, whatever is still to be sent when
// they come. Each case runs with one row and with many: the statements take
// the same memory both times, so the difference is what the rows take. That
// rows are taken as they come is checked by the round trips.
void test_memory_of_batches(Fixture& f) {
    const auto rows = [](int count) { return "SELECT repeat('x', 100000) FROM generate_series(1, " + std::to_string(count) + ")"; };
    const auto padded = [](const std::string& statement, std::size_t bytes) {
        return statement + " /* " + std::string(bytes, 'x') + " */";
    };
    // In MiB, for the whole batch a little above what it takes, so that an answer
    // left unread is seen. The address sanitizer's malloc needs more.
#ifdef NEURA_LEASE_TESTS_ASAN
    constexpr long large = 70, small = 100, added = 9;
#else
    constexpr long large = 32, small = 60, added = 5;
#endif
    struct Batch {
        std::string name;
        long most; // MiB for the whole batch
        int rows;
        std::function<std::vector<std::string>(int)> statements;
        std::string parameter; // of every statement but the first
    };
    const std::vector<Batch> batches{
        {"large statements behind many rows", large, 5000, [&](int count) {
             std::vector<std::string> statements(10, padded("SELECT 1", 900000));
             statements.insert(statements.begin(), rows(count));
             return statements;
         }, {}},
        {"large statements with many rows each", large, 500, [&](int count) {
             return std::vector<std::string>(10, padded(rows(count), 900000));
         }, {}},
        // libpq keeps the text of a statement until it is answered, but not its
        // parameters: a server that lags behind takes no memory here.
        {"small statements behind many rows", small, 5000, [&](int count) {
             std::vector<std::string> statements(2000, "SELECT $1::text IS NULL");
             statements.insert(statements.begin(), rows(count));
             return statements;
         }, std::string(6000, 'x')}};
    const auto measure = [&](const std::string& name, const std::vector<std::string>& statements, const std::string& parameter,
                             bool commit) {
        std::string counts = "ok 0";
        for (std::size_t i = 1; i < statements.size(); ++i) counts += ",0";
        give_back_freed_memory();
        return memory_taken([&] {
            Client client(f.direct, false);
            const auto lease = client.acquire(for_transaction);
            check(client.begin(lease).ok, "begin");
            const auto answer = client.batch(lease, statements, commit, parameter.empty() ? nullptr : &parameter, statements.size() - 1);
            check(answer.outcome() == counts, name + ": " + answer.outcome().substr(0, 200));
            client.release(lease);
        });
    };
    for (const auto& [name, most, count, statements, parameter] : batches) {
        const auto few = statements(1), many = statements(count);
        measure(name, few, parameter, false); // The first one leaves behind what the next ones find.
        for (const bool commit : {false, true}) {
            const auto one = measure(name, few, parameter, commit), all = measure(name, many, parameter, commit);
            std::cout << "   " << name << ": " << all << " MiB, with one row each " << one << " MiB" << std::endl;
            check(all < most, name + " take " + std::to_string(all) + " MiB");
            check(all - one < added, name + ": the rows take " + std::to_string(all - one) + " MiB");
        }
    }
}

// Statements that take long to send, behind one that does not answer.
void test_large_batches(Fixture& f) {
    std::vector<std::string> statements{""};
    for (int i = 0; i < 10; ++i) statements.push_back("SELECT 1 /* " + std::string(900000, 'x') + " */");
    // More than the sockets between the two hold, so the wait begins while
    // the batch is still being sent.
    for (int i = 0; i < 30; ++i) statements.push_back(statements[1]);
    statements[0] = "SELECT pg_sleep(20)";
    for (const bool cancelled : {false, true}) {
        {
            Client client(f.direct, false, cancelled ? 60s : 500ms);
            const auto lease = client.acquire(for_transaction);
            check(client.begin(lease).ok, "begin");
            check(client.execute(lease, "SELECT 1").ok, "a statement that takes the BEGIN along");
            std::thread waker([&] {
                std::this_thread::sleep_for(300ms);
                if (cancelled) client.session.cancel();
            });
            const auto answer = client.batch(lease, statements, false);
            waker.join();
            check(answer.code == (cancelled ? host_error::cancelled : host_error::timed_out), "a large batch that waits: " + answer.outcome());
            check_equal(answer.failed, -1, "a large batch that waits: the index");
            check_equal(answer.value, "", "a large batch that waits: no statement is known to have run");
        }
        // The server was told, and does not sleep to the end.
        const auto running = [&] {
            return f.observe("SELECT count(*)::text FROM pg_stat_activity WHERE state = 'active' AND query = 'SELECT pg_sleep(20)'");
        };
        for (int i = 0; i < 100 && running() != "ok 0"; ++i) std::this_thread::sleep_for(50ms);
        check_equal(running(), "ok 0", "a large batch that waits: the statement was cancelled");
    }
    // A statement fails and the connection ends while the batch is still being
    // sent: the server's error is the answer.
    statements[0] = "SELECT (1 / 0)::text";
    for (const bool commit : {false, true}) {
        Client client(f.engine, false);
        const auto lease = client.acquire(for_transaction);
        check(client.begin(lease).ok, "begin");
        f.relay.arm(Fault::LastAnswer, "error");
        const auto answer = client.batch(lease, statements, commit);
        check(f.relay.disarm(), "the connection ended behind the error");
        check_equal(answer.outcome(), "error 4 invalid data value (SQLSTATE 22012)", "an error while a batch is sent");
        check_equal(answer.failed, 0, "an error while a batch is sent: the index");
    }
    // The time runs out, or the request is cancelled, while the last statement
    // is still being sent: COMMIT was not, so the outcome is known.
    const std::string last = "INSERT INTO lease_log VALUES ('last') /* " + std::string(12 << 20, 'x') + " */";
    for (const bool cancelled : {false, true}) {
        const auto what = std::string("a batch that is ") + (cancelled ? "cancelled" : "out of time") + " in its last statement";
        f.next_lease_is_clean("before " + what);
        f.relay.arm(Fault::Stall, "BEGIN ISOLATION LEVEL READ COMMITTED");
        {
            Client client(f.engine, false, cancelled ? 60s : 500ms);
            const auto lease = client.acquire(for_transaction);
            check(client.begin_with(lease, sql::Isolation::ReadCommitted, false).ok, what + ": begin");
            std::thread waker([&] {
                std::this_thread::sleep_for(300ms);
                if (cancelled) client.session.cancel();
            });
            const auto answer = client.batch(lease, {last}, true);
            waker.join();
            check(answer.code == (cancelled ? host_error::cancelled : host_error::timed_out), what + ": " + answer.outcome());
            check_equal(answer.failed, -1, what + ": the index");
        }
        check(f.relay.fired(), what + ": the fault was used");
        f.relay.disarm();
        f.next_lease_is_clean(what);
        check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v = 'last'"), "ok 0", what + ": the rows");
    }
    // A row above the bound, before and behind the end of what is sent.
    for (const bool commit : {false, true}) {
        Client client(f.direct, false);
        const auto lease = client.acquire(for_transaction);
        check(client.begin(lease).ok, "begin");
        const auto answer = client.batch(lease, {"SELECT 1", "SELECT repeat('x', " + std::to_string(sql::default_max_value_bytes + 1) + ")"}, commit);
        check(answer.code == (commit ? host_error::outcome_unknown : host_error::too_large), "a row above the bound: " + answer.outcome());
        check_equal(answer.failed, commit ? -1 : 1, "a row above the bound: the index");
    }
}

// A statement of `repeat_statements` and how its lease is taken.
struct Repeated {
    std::int64_t wait;
    std::string statement;
    bool ok;
    bool transaction = false;
};

// Runs each statement 200 times on the pool's one connection, without the
// relay, whose own delays would hide a race. After each of them three leases
// ask for a value of their own, so an answer too many or too few shows up as
// a wrong one.
void repeat_statements(Fixture& f, const std::string& what, bool read_only, const std::vector<Repeated>& statements) {
    int unexpected = 0;
    int wrong = 0;
    std::string first;
    for (int round = 0; round < 200; ++round) {
        for (const auto& [wait, statement, ok, transaction] : statements) {
            Client client(f.direct, read_only);
            const auto lease = client.acquire(wait);
            if (transaction) check(client.begin(lease).ok, what + ": begin");
            auto answer = client.query(lease, statement);
            if (transaction && answer.ok) answer = client.commit(lease);
            if (answer.ok != ok && unexpected++ == 0) first = statement + ": " + answer.outcome();
            client.session.end();
            for (int i = 0; i < 3; ++i) {
                Client next(f.direct, i != 1);
                const auto value = std::to_string(round) + "-" + std::to_string(i);
                const auto own = next.query(next.acquire(i == 2 ? for_statement : open_lease), "SELECT '" + value + "'");
                if (own.outcome() != "ok " + value && wrong++ == 0) first = "after " + statement + ": " + own.outcome();
            }
        }
    }
    check(unexpected == 0 && wrong == 0, what + ", repeated: " + std::to_string(unexpected) + " unexpected outcomes, " +
                                             std::to_string(wrong) + " wrong later answers; first " + first);
}

// Every Sync the host sends is answered by one ReadyForQuery, however the
// statements before it end.
void test_answers_stay_with_their_statements(Fixture& f) {
    f.observe("CREATE OR REPLACE FUNCTION lease_raise() RETURNS text LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'raised'; END $$");
    f.observe("CREATE OR REPLACE FUNCTION lease_notice() RETURNS text LANGUAGE plpgsql AS "
              "$$ BEGIN RAISE NOTICE 'noticed'; RAISE WARNING 'warned'; RETURN 'x'; END $$");
    f.observe("DELETE FROM lease_log");
    std::vector<Repeated> reads;
    for (const auto wait : {open_lease, for_statement}) {
        for (const auto& [statement, ok] : std::vector<std::pair<std::string, bool>>{
                 {"SELECT 'x'", true},
                 {"SELECT v FROM missing_table", false},
                 {"SELECT lease_raise()", false},
                 {"SELECT lease_notice()", true},
                 {"SELECT pg_terminate_backend(pg_backend_pid())::text", false},
                 {"SELECT (10 / (3 - g))::text FROM generate_series(1, 5) AS g WHERE g > 0", true}, // Fails after the first row.
                 {"SELECT lease_write('x')", false},
                 {"SELEC 1", false},
                 {"SELECT 'x'; SELECT 'y'", false},
                 {"SELECT repeat('x', 1000) FROM generate_series(1, 200)", true}}) {
            reads.push_back({wait, statement, ok});
        }
    }
    repeat_statements(f, "reads", true, reads);
    const std::string twice = "INSERT INTO lease_log VALUES ('twice'), ('twice') RETURNING v"; // Fails at COMMIT.
    repeat_statements(f, "transactions", false,
                      {{for_transaction, "SELECT 'x'", true, true}, {for_transaction, twice, false, true},
                       {for_transaction, "SELECT lease_raise()", false, true}, {open_lease, twice, false, true},
                       {open_lease, "INSERT INTO missing_table VALUES (1)", false}});
}

// A statement that ends its own session: a clear error, and a new connection
// for the next lease.
void test_a_session_that_ends_itself(Fixture& f) {
    const std::string statement = "SELECT pg_terminate_backend(pg_backend_pid())::text";
    for (const bool read_only : {true, false}) {
        for (const auto wait : {open_lease, for_statement}) {
            const auto what = std::string("a session that ends itself in a ") + (read_only ? "read" : "write") + " (wait " +
                              std::to_string(wait) + ")";
            const auto before = f.next_lease_is_clean("before " + what);
            {
                Client client(f.engine, read_only);
                const auto lease = client.acquire(wait);
                const auto answer = client.query(lease, statement);
                check_equal(answer.outcome(), "error 11 terminating connection due to administrator command", what);
                const auto next = client.query(lease, "SELECT 'x'");
                check_equal(next.outcome(), "error 11 the connection was lost", what + ": the next statement");
                check(client.release(lease).ok, what + ": release");
            }
            check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
        }
    }
}

// COPY from or to the client, whose data nothing carries. libpq repeats its
// result until the data is transferred, so a loop over results would not end.
void test_copy_is_refused(Fixture& f) {
    const std::string refused = "COPY ... FROM STDIN and COPY ... TO STDOUT are not supported";
    const std::string endless = "COPY (SELECT repeat('x', 1000), generate_series(1, 1000000000)) TO STDOUT";
    for (const auto wait : {open_lease, for_transaction}) {
        for (const std::string& statement : {std::string("COPY lease_log TO STDOUT"), endless,
                                             std::string("COPY lease_log FROM STDIN")}) {
            for (const bool cursor : {false, true}) {
                for (const int inside : {0, 1, 2}) {
                    const bool transaction = inside != 0;
                    const auto what = statement + (cursor ? ", by cursor" : "") +
                                      (inside == 2 ? ", first in a transaction" : inside ? ", in a transaction" : "") +
                                      " (wait " + std::to_string(wait) + ")";
                    const auto before = f.next_lease_is_clean("before " + what);
                    const auto started = sql::Clock::now();
                    {
                        Client client(f.engine, false, 20s);
                        const auto lease = client.acquire(wait);
                        if (transaction) {
                            check(client.begin(lease).ok, what + ": begin");
                            check(inside == 2 || client.execute(lease, "INSERT INTO lease_log VALUES ('copied')").ok,
                                  what + ": insert");
                        }
                        const auto answer = cursor ? client.query(lease, statement) : client.execute(lease, statement);
                        check(answer.code == host_error::unsupported && answer.detail.starts_with(refused),
                              what + ": " + answer.outcome());
                        // Not OutcomeUnknown at COMMIT: it was never sent, with
                        // or without a statement in between.
                        if (!cursor) {
                            const auto next = client.execute(lease, "INSERT INTO lease_log VALUES ('copied')");
                            check(next.code == host_error::connection_reset, what + ": the next statement: " + next.outcome());
                        }
                        if (transaction) {
                            const auto committed = client.commit(lease);
                            check(committed.code == host_error::connection_reset, what + ": COMMIT: " + committed.outcome());
                        }
                        check(client.release(lease).ok, what + ": release");
                    }
                    check(sql::Clock::now() - started < 10s, what + ": it ended at once");
                    check(f.next_lease_is_clean(what) != before, what + ": the connection was kept");
                    if (transaction)
                        check_equal(f.observe("SELECT count(*)::text FROM lease_log WHERE v = 'copied'"), "ok 0",
                                    what + ": nothing was committed");
                    f.observe("DELETE FROM lease_log WHERE v = 'copied'");
                }
            }
        }
    }
    // The server fails these by itself after it began the COPY. A race
    // decides what it has sent by then, so it is repeated; every later
    // statement must get its own answer.
    f.observe("CREATE OR REPLACE VIEW lease_view AS SELECT 'x'::text AS v");
    f.observe("CREATE TABLE IF NOT EXISTS lease_trigger (v text)");
    f.observe("CREATE OR REPLACE FUNCTION lease_refuse() RETURNS trigger LANGUAGE plpgsql AS "
              "$$ BEGIN RAISE EXCEPTION 'refused'; END $$");
    f.observe("CREATE OR REPLACE TRIGGER lease_refuse BEFORE INSERT ON lease_trigger EXECUTE FUNCTION lease_refuse()");
    for (const std::string& statement : {std::string("COPY lease_view FROM STDIN"), std::string("COPY lease_trigger FROM STDIN")}) {
        repeat_statements(f, statement, false, {{open_lease, statement, false}});
    }
    // A migration script is a simple query of several statements.
    for (const auto* statement : {"COPY lease_log TO STDOUT", "COPY lease_log FROM STDIN"}) {
        std::unique_ptr<sql::Connecting> connecting;
        std::unique_ptr<sql::Connection> connection;
        const sql::Wait wait{sql::Clock::now() + 20s, nullptr};
        check(sql::open_postgres(f.database.pool(f.database.server_port), wait, connecting, connection).ok(), "connect");
        const auto status = connection->execute_script(std::string("INSERT INTO lease_log VALUES ('copied'); ") + statement +
                                                       "; INSERT INTO lease_log VALUES ('copied')", wait);
        check(status.code == host_error::unsupported, std::string("a script with ") + statement + ": " + status.detail);
        check(sql::Clock::now() < wait.deadline - 10s, std::string("a script with ") + statement + " ended at once");
    }
}

void test_large_statements_and_rows(Fixture& f) {
    Client client(f.engine, true);
    const auto lease = client.acquire(for_statement);
    // A statement far above the socket buffers, answered while it is sent.
    const std::string wide(900'000, 'x');
    check_equal(client.query(lease, "SELECT length('" + wide + "')::text").outcome(), "ok 900000", "a long statement");
    check_equal(client.query(lease, "SELECT repeat('y', 900000)").value.size(), std::size_t{900'000}, "a long row");
    const auto cursor = client.call(SqlOperation::OpenCursor, {bits(lease), text("SELECT g::text, repeat('z', 1000) "
                                    "FROM generate_series(1, 5000) g"), {}, {}, {}, {}});
    check(cursor.ok, "a cursor on an announced lease: " + cursor.outcome());
    int pages = 0;
    for (bool more = true; more && cursor.ok; ++pages) {
        const auto page = client.session.call(SqlOperation::Fetch, {bits(std::stoll(cursor.value)), bits(500)});
        check(page.completion.success, "a page: " + page.detail);
        more = page.completion.success && page.completion.value.elements.at(4).bits != 0;
    }
    check_equal(pages, 10, "the pages of a cursor");
    check(client.release(lease).ok, "release");
    f.next_lease_is_clean("large statements");
}

// Parameters and columns of every kind, few and more than a statement's own
// buffer holds, arrive whole and in their order; an empty text or blob is not
// NULL.
void test_values_keep_their_kind_and_bytes(Fixture& f) {
    const auto of = [](std::uint8_t kind, std::int64_t integer, double real, std::string bytes) {
        sql::Value value;
        value.kind = kind;
        value.integer = integer;
        value.real = real;
        value.bytes = std::move(bytes);
        return value;
    };
    const std::vector<sql::Value> kinds{
        of(nvm::sql_kind::text, 0, 0, ""),
        of(nvm::sql_kind::null, 0, 0, ""),
        of(nvm::sql_kind::bytes, 0, 0, ""),
        of(nvm::sql_kind::integer, INT64_MIN, 0, ""),
        of(nvm::sql_kind::integer, INT64_MAX, 0, ""),
        of(nvm::sql_kind::boolean, 1, 0, ""),
        of(nvm::sql_kind::boolean, 0, 0, ""),
        of(nvm::sql_kind::real, 0, -0.1, ""),
        of(nvm::sql_kind::text, 0, 0, "short"),
        of(nvm::sql_kind::bytes, 0, 0, std::string("\0\1\xff\0", 4)),
        of(nvm::sql_kind::text, 0, 0, std::string(3000, 't')),
        of(nvm::sql_kind::bytes, 0, 0, std::string(3000, '\0')),
    };
    for (const std::size_t count : {std::size_t{1}, kinds.size(), std::size_t{300}}) {
        std::vector<sql::Value> sent;
        std::string statement = "SELECT ";
        for (std::size_t i = 0; i < count; ++i) {
            sent.push_back(kinds[i % kinds.size()]);
            // Texts that differ show an exchange of two of them.
            if (sent.back().bytes == "short") sent.back().bytes += std::to_string(i);
            statement += (i ? ", $" : "$") + std::to_string(i + 1);
        }
        statement += " FROM generate_series(1, 3)";
        const auto compare = [&](const std::vector<HostValue>& fields, std::size_t first, std::size_t rows,
                                 const std::string& what) {
            const auto found = sql::decode_values(fields.at(first), fields.at(first + 1), fields.at(first + 2),
                                                  fields.at(first + 3));
            check(found.has_value(), what + ": the values can be read");
            if (!found) return;
            check_equal(found->size(), rows * count, what + ": how many values");
            for (std::size_t i = 0; i < found->size(); ++i) {
                const auto &got = (*found)[i], &want = sent[i % count];
                check(got.kind == want.kind && got.integer == want.integer && got.real == want.real &&
                          got.bytes == want.bytes,
                      what + ": value " + std::to_string(i));
            }
        };
        Client client(f.engine, true);
        const auto lease = client.acquire();
        const auto what = std::to_string(count) + " parameters";
        std::vector<HostValue> arguments{bits(lease), text(statement)};
        for (auto& list : sql::encode_values(sent)) arguments.push_back(std::move(list));
        const auto cursor = client.session.call(SqlOperation::OpenCursor, arguments);
        check(cursor.completion.success, what + ", a cursor: " + cursor.detail);
        if (cursor.completion.success) {
            const auto handle = cursor.completion.value.elements.at(0);
            for (const std::size_t rows : {2, 1}) {
                const auto page = client.session.call(SqlOperation::Fetch, {handle, bits(2)});
                check(page.completion.success, what + ", a page: " + page.detail);
                if (page.completion.success) compare(page.completion.value.elements, 0, rows, what + ", a page");
            }
            check(client.call(SqlOperation::CloseCursor, {handle}).ok, "close the cursor");
        }
        arguments.push_back(bits(3));
        const auto answer = client.session.call(SqlOperation::Query, arguments);
        check(answer.completion.success, what + ": " + answer.detail);
        if (answer.completion.success) compare(answer.completion.value.elements, 1, 3, what);
    }
    f.next_lease_is_clean("values of every kind");
}

// Several threads on fewer connections: leases of every kind, each checking
// that it starts clean.
void test_concurrent_leases(Fixture& f) {
    auto config = f.database.pool(f.database.server_port);
    config.max_connections = 3;
    sql::Engine engine({config});
    std::atomic<int> dirty{0}, done{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 40; ++i) {
                const bool read_only = (t + i) % 2 == 0;
                Client client(engine, read_only);
                const auto lease = client.acquire((t + i) % 3 == 0 ? for_statement : open_lease);
                if (client.query(lease, session_state).value != clean_state) ++dirty;
                const auto second = client.acquire(for_transaction);
                if (!second) continue;
                client.release(lease);
                client.begin(second);
                client.query(second, "SELECT set_config('lease.mark', 'x', false)");
                if (i % 2) client.commit(second);
                if (i % 5) client.release(second);
                ++done;
            }
        });
        // Two leases at once in each of two threads at most: three
        // connections always serve one of them.
        if (t % 2 == 1) {
            for (auto& thread : threads) thread.join();
            threads.clear();
        }
    }
    check_equal(dirty.load(), 0, "leases that found another lease's state");
    check_equal(done.load(), 320, "concurrent leases");
}

// A server that needs longer to accept a connection than a request has: the
// next requests go on with the same connection, so one of them gets it.
void test_a_connection_outlasts_the_request_that_began_it(Fixture& f) {
    const auto ask = [&](sql::Engine& engine, std::chrono::milliseconds budget) {
        Client client(engine, true, budget);
        const auto lease = client.call(SqlOperation::Acquire, {text("main"), bits(for_statement)});
        return lease.ok ? client.query(std::stoll(lease.value), "SELECT 'x'") : lease;
    };
    {
        sql::Engine engine({f.database.pool(f.relay.port())});
        const auto before = f.relay.sessions();
        f.relay.delay_sessions(1000ms);
        const auto first = ask(engine, 300ms);
        check_equal(first.code, std::uint64_t{host_error::connection_refused}, "a request shorter than the connection");
        check_equal(engine.find("main")->open_count(), std::size_t{1}, "the unfinished connection has a place in the pool");
        bool answered = false;
        for (int i = 0; i < 40 && !answered; ++i) answered = ask(engine, 300ms).ok;
        check(answered, "requests shorter than the connection never got one");
        check_equal(f.relay.sessions() - before, 1, "the connections begun for them");
        check_equal(engine.find("main")->open_count(), std::size_t{1}, "the pool's connections");
    }
    // The server gives the unfinished connection up: the request that finds
    // that out begins another.
    {
        sql::Engine engine({f.database.pool(f.relay.port())});
        f.relay.delay_sessions(600ms, true);
        check(!ask(engine, 300ms).ok, "a request shorter than a lost connection");
        f.relay.delay_sessions(0ms);
        check_equal(ask(engine, 20s).outcome(), "ok x", "the request after a lost connection");
        check_equal(engine.find("main")->open_count(), std::size_t{1}, "the pool's connections after a lost one");
    }
    // One that waits for the pool's only place takes the unfinished
    // connection over.
    {
        sql::Engine engine({f.database.pool(f.relay.port())});
        f.relay.delay_sessions(1000ms);
        Answer waited;
        std::thread waiter;
        {
            std::thread early([&] { check(!ask(engine, 500ms).ok, "a request shorter than the connection"); });
            std::this_thread::sleep_for(100ms);
            waiter = std::thread([&] { waited = ask(engine, 20s); });
            early.join();
        }
        waiter.join();
        check_equal(waited.outcome(), "ok x", "the request that waited for the place");
        f.relay.delay_sessions(0ms);
    }
}

void print_parity(Fixture& f) {
    const auto show = [](const std::string& what, const Answer& answer) {
        std::cout << what << ": " << answer.outcome() << std::endl;
    };
    const auto end_backend = [&] {
        std::string process;
        {
            Client client(f.engine, false);
            process = client.query(client.acquire(), backend).value;
        }
        f.observe("SELECT pg_terminate_backend(" + process + ")::text");
        std::this_thread::sleep_for(200ms);
    };
    for (const bool read_only : {true, false}) {
        const std::string label = read_only ? "read " : "write ";
        for (const std::string statement :
             {"SELECT 1 / 0", "SELEC 1", "SELECT nothing", "SELECT lease_write('parity') || 1 / 0",
              "INSERT INTO lease_log VALUES ('p')", "SELECT 1; SELECT 2", "SELECT '{}'::jsonb", "", "-- x",
              "SELECT $1::text", "BEGIN", "SHOW role", "VALUES ('v')",
              "SELECT x FROM (SELECT 'a'::text x UNION ALL SELECT (1 / (random() * 0)::int)::text) s"}) {
            Client client(f.engine, read_only);
            const auto lease = client.acquire();
            show(label + "query '" + statement + "'", client.query(lease, statement));
            show(label + "execute '" + statement + "'", client.execute(lease, statement));
            show(label + "then", client.query(lease, "SELECT 'fine'"));
            show(label + "begin", client.begin(lease));
            show(label + "in transaction '" + statement + "'", client.query(lease, statement));
            show(label + "after it", client.query(lease, "SELECT 'fine'"));
            show(label + "commit", client.commit(lease));
        }
        for (int step = 0; step < 3; ++step) {
            end_backend();
            Client client(f.engine, read_only);
            const auto lease = client.acquire();
            if (step == 0) show(label + "query, dead connection", client.query(lease, "SELECT 'x'"));
            if (step == 1) show(label + "execute, dead connection", client.execute(lease, "SELECT 'x'"));
            if (step == 2) show(label + "begin, dead connection", client.begin(lease));
            show(label + "afterwards", client.query(lease, "SELECT 'x'"));
        }
        Client late(f.engine, read_only, 300ms);
        const auto lease = late.acquire();
        show(label + "deadline", late.query(lease, "SELECT pg_sleep(5)::text"));
        show(label + "past the deadline", late.query(lease, "SELECT 'x'"));
    }
}

} // namespace

#ifdef NEURA_LEASE_TESTS_ASAN
// test_memory_of_batches measures what the process holds, so little of what is
// freed may stay in the quarantine. It gets a process of its own for that; the
// other tests keep the whole quarantine, which finds more uses after a free.
int run_with_a_small_quarantine(const char* test, char** argv) {
    std::cout << std::flush;
    const auto child = ::fork();
    if (child == 0) {
        const char* given = std::getenv("ASAN_OPTIONS");
        const auto options = (given ? std::string(given) + ":" : std::string()) +
                             "quarantine_size_mb=1:thread_local_quarantine_size_kb=64";
        ::setenv("ASAN_OPTIONS", options.c_str(), 1);
        ::setenv("ONLY", test, 1);
        ::setenv("NEURA_LEASE_TESTS_CHILD", "1", 1);
        ::execvp(argv[0], argv);
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return child > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

int main(int argc, char** argv) try {
    const std::string_view option = argc == 3 ? argv[1] : "";
    const bool parity = option == "--parity";
    const bool pooler = option == "--pooler";
    if (argc != 2 && !parity && !pooler) {
        std::cerr << "usage: neura_sql_postgres_lease_tests [--parity | --pooler] <url>\n";
        return 2;
    }
    const char* only = std::getenv("ONLY");
#ifdef NEURA_LEASE_TESTS_ASAN
    constexpr const char* apart = "memory of batches";
    const bool child = std::getenv("NEURA_LEASE_TESTS_CHILD") != nullptr;
    if (!parity && !child && (!only || std::string_view(only) == apart)) {
        check(run_with_a_small_quarantine(apart, argv) == 0, std::string(apart) + ", in a process of its own");
    }
#endif
    Fixture fixture(argv[argc - 1], pooler);
    if (parity) {
        print_parity(fixture);
        return 0;
    }
    const std::pair<const char*, void (*)(Fixture&)> tests[] = {
        {"round trips", test_round_trips},
        {"the first statement brings its transaction", test_the_first_statement_brings_its_transaction},
        {"batches", test_batches},
        {"batches that do not run", test_batches_that_do_not_run},
        {"answers to a COMMIT", test_answers_to_a_commit},
        {"memory of batches", test_memory_of_batches},
        {"large batches", test_large_batches},
        {"nothing reaches the next lease", test_nothing_reaches_the_next_lease},
        {"a lock ends with its lease", test_a_lock_ends_with_its_lease},
        {"reads cannot write", test_reads_cannot_write},
        {"the first statement cannot leave read-only", test_the_first_statement_cannot_leave_read_only},
        {"writes are kept or refused", test_writes_are_kept_or_refused},
        {"statements after the announced end", test_statements_after_the_announced_end},
        {"errors at every step", test_errors_at_every_step},
        {"a failed read leaves no transaction", test_a_failed_read_leaves_no_transaction},
        {"a failed rollback drops the connection", test_a_failed_rollback_drops_the_connection},
        {"a failed reset drops the connection", test_a_failed_reset_drops_the_connection},
        {"deadlines and cancellation at every step", test_deadlines_and_cancellation_at_every_step},
        {"a late cancel ends no later statement", test_a_late_cancel_ends_no_later_statement},
        {"lost connections at every step", test_lost_connections_at_every_step},
        {"answers stay with their statements", test_answers_stay_with_their_statements},
        {"a session that ends itself", test_a_session_that_ends_itself},
        {"COPY is refused", test_copy_is_refused},
        {"large statements and rows", test_large_statements_and_rows},
        {"values keep their kind and bytes", test_values_keep_their_kind_and_bytes},
        {"concurrent leases", test_concurrent_leases},
        {"a connection outlasts the request that began it", test_a_connection_outlasts_the_request_that_began_it},
    };
    check(!only || std::ranges::any_of(tests, [&](const auto& test) { return std::string_view(test.first) == only; }),
          std::string("no test is called ") + (only ? only : ""));
    for (const auto& [name, test] : tests) {
        if (only && std::string_view(name) != only) continue;
#ifdef NEURA_LEASE_TESTS_ASAN
        if (!child && std::string_view(name) == apart) continue;
#endif
        std::cout << "-- " << name << std::endl;
        test(fixture);
        fixture.relay.disarm();
    }
    std::cout << (failures ? std::to_string(failures) + " failure(s)" : "all lease checks passed") << std::endl;
    return failures ? 1 : 0;
} catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
}
