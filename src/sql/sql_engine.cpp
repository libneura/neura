#include "sql/sql_engine.hpp"

#include "nvm/providers.hpp"
#include "platform/text.hpp"
#include "sql/sql_providers.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <stdexcept>

namespace neura::sql {

namespace host_error = nvm::host_error;
using nvm::HostCompletion;
using nvm::HostValue;
using nvm::SqlAnswer;
using nvm::SqlOperation;

Status Wait::interrupted() const {
    if (cancel_requested()) return Status::failure(host_error::cancelled, "the statement was cancelled");
    return Status::failure(host_error::timed_out, "the statement passed the request's deadline");
}

int milliseconds_left(const Wait& wait) {
    if (wait.deadline == Clock::time_point::max()) return INT_MAX;
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(wait.deadline - Clock::now()).count();
    if (left <= 0) return 0;
    return left > INT_MAX ? INT_MAX : static_cast<int>(left);
}

std::string PoolConfig::redacted_url() const {
    // postgresql://user:secret@host/db -> postgresql://user:***@host/db
    auto text = url;
    const auto scheme = text.find("://");
    if (scheme != std::string::npos) {
        const auto at = text.find('@', scheme + 3);
        const auto colon = text.find(':', scheme + 3);
        if (at != std::string::npos && colon != std::string::npos && colon < at) {
            text.replace(colon + 1, at - colon - 1, "***");
        }
    }
    // key=value strings: password=... -> password=***
    for (std::size_t at = text.find("password="); at != std::string::npos; at = text.find("password=", at + 1)) {
        const auto start = at + 9;
        auto end = text.find(' ', start);
        if (end == std::string::npos) end = text.size();
        text.replace(start, end - start, "***");
    }
    return text;
}

// ---------------------------------------------------------------------------
// Pools

Pool::Pool(PoolConfig config) : config_(std::move(config)) {
    if (config_.url == "sqlite::memory:") config_.max_connections = 1;
}

Pool::~Pool() = default;

std::size_t Pool::open_count() const {
    std::lock_guard lock(mutex_);
    return open_;
}

// The time a new connection has in all, over the requests that wait for it.
constexpr auto connect_limit = std::chrono::seconds(10);

Status Pool::connect(const Wait& wait, Unfinished& unfinished, std::unique_ptr<Connection>& connection) {
    for (;;) {
        // A connection that an earlier request began can have been lost or
        // have stood still since: its failure says nothing about a new one.
        const bool resumed = unfinished.connecting != nullptr;
        if (!resumed) unfinished.started = Clock::now();
        Wait limited = wait;
        limited.deadline = std::min(wait.deadline, unfinished.started + connect_limit);
        const auto status = is_sqlite_url(config_.url)
                                ? open_sqlite(config_, limited, connection)
                                : open_postgres(config_, limited, unfinished.connecting, connection);
        if (status.ok()) return status;
        connection.reset();
        if (Clock::now() >= unfinished.started + connect_limit) unfinished.connecting.reset();
        if (!resumed || unfinished.connecting || wait.cancel_requested() || wait.expired()) return status;
    }
}

// The time a reset has in all, and how long the acquire that finishes one
// looks at nothing else: a server confirms it within a fraction of that.
constexpr auto reset_limit = std::chrono::seconds(5);
constexpr auto reset_usual = std::chrono::milliseconds(50);
// How often it looks at a slow one while it waits for another connection.
constexpr auto reset_interval = std::chrono::milliseconds(10);

Status Pool::acquire(const Wait& wait, std::chrono::nanoseconds limit, std::unique_ptr<Connection>& connection) {
    auto deadline = Clock::now() + std::min<std::chrono::nanoseconds>(limit, config_.acquire_timeout);
    deadline = std::min(deadline, wait.deadline);
    const auto timed_out = [&] {
        return Status::failure(host_error::timed_out,
                               "no connection of pool " + config_.name + " became free in time (S-10)");
    };
    std::unique_lock lock(mutex_);
    Returned mine;     // In reset, and this acquire's to finish.
    bool slow = false; // That reset has not come within the usual time.
    const auto pass_on = [&] { // To the others, by an acquire that needs it no longer.
        if (mine.connection) hand_on(std::move(mine));
        mine = {};
    };
    for (;;) {
        while (!idle_.empty()) {
            auto candidate = std::move(idle_.back());
            idle_.pop_back();
            if (candidate->usable()) {
                pass_on();
                connection = std::move(candidate);
                return Status::success();
            }
            --open_;
        }
        if (!mine.connection && !resetting_.empty()) {
            mine = take_resetting();
            slow = false;
        }
        if (mine.connection) {
            Wait limited = wait;
            limited.deadline = std::min(deadline, mine.until);
            limited.deadline = std::min(limited.deadline, slow ? Clock::now() : Clock::now() + reset_usual);
            lock.unlock();
            auto reset = mine.connection->finish_reset(limited);
            if (reset == Reset::Done && !mine.connection->usable()) reset = Reset::Failed;
            if (reset == Reset::Pending && Clock::now() >= mine.until) reset = Reset::Failed;
            if (reset == Reset::Failed) mine.connection.reset();
            lock.lock();
            if (reset == Reset::Failed) {
                --open_;
                offer_place();
                continue;
            }
            if (reset == Reset::Done) mine.in_reset = false;
            if (wait.cancel_requested()) {
                pass_on();
                return wait.interrupted();
            }
            if (reset == Reset::Done) {
                connection = std::move(mine.connection);
                return Status::success();
            }
            slow = true;
            if (Clock::now() >= deadline) {
                pass_on();
                return timed_out();
            }
            if (!has_place() && !resetting_.empty()) {
                auto other = take_resetting();
                pass_on();
                mine = std::move(other);
                slow = false;
                continue;
            }
        }
        if (has_place()) {
            pass_on();
            Unfinished unfinished;
            if (unfinished_.empty()) {
                ++open_;
            } else {
                unfinished = std::move(unfinished_.front());
                unfinished_.erase(unfinished_.begin());
            }
            offer_place(); // Of several, each acquire that takes one offers the next.
            lock.unlock();
            auto status = connect(wait, unfinished, connection);
            if (!status.ok()) {
                lock.lock();
                // Kept, so that requests whose time is shorter than the
                // server needs to accept a connection get one in the end.
                if (unfinished.connecting) unfinished_.push_back(std::move(unfinished));
                else --open_;
                offer_place();
            }
            return status;
        }
        if (!mine.connection && waiting_.size() >= config_.max_waiting) {
            return Status::failure(host_error::pool_exhausted,
                                   "pool " + config_.name + " has " + std::to_string(waiting_.size()) +
                                       " acquires waiting (S-10)");
        }
        // One with a slow reset has had its turn: it is the first to get
        // another connection.
        const auto until = mine.connection ? std::min(deadline, Clock::now() + reset_interval) : deadline;
        Waiter self;
        const auto place = waiting_.insert(mine.connection ? waiting_.begin() : waiting_.end(), &self);
        while (!self.returned.connection && !has_place() && !wait.cancel_requested() && Clock::now() < until) {
            self.wake.wait_until(lock, until);
        }
        if (!self.returned.connection) waiting_.erase(place); // hand_on() has done so otherwise.
        if (wait.cancel_requested()) {
            if (self.returned.connection) hand_on(std::move(self.returned));
            else offer_place();
            pass_on();
            return wait.interrupted();
        }
        if (self.returned.connection) {
            pass_on();
            if (!self.returned.in_reset) {
                connection = std::move(self.returned.connection);
                return Status::success();
            }
            mine = std::move(self.returned);
            slow = false;
            continue;
        }
        if (!mine.connection && !has_place()) return timed_out();
    }
}

void Pool::hand_on(Returned returned) {
    if (waiting_.empty()) {
        if (returned.in_reset) resetting_.push_back(std::move(returned));
        else idle_.push_back(std::move(returned.connection));
        return;
    }
    auto& next = *waiting_.front();
    waiting_.pop_front();
    next.returned = std::move(returned);
    next.wake.notify();
}

Pool::Returned Pool::take_resetting() {
    // The latest, as from the idle ones, unless its reset can still be on its
    // way: then the oldest.
    const bool latest = resetting_.back().until - reset_limit + std::chrono::milliseconds(1) <= Clock::now();
    const auto taken = latest ? std::prev(resetting_.end()) : resetting_.begin();
    auto returned = std::move(*taken);
    resetting_.erase(taken);
    return returned;
}

void Pool::offer_place() {
    if (has_place() && !waiting_.empty()) waiting_.front()->wake.notify();
}

void Pool::give_back(std::unique_ptr<Connection> connection, bool discard) {
    if (!connection) return;
    Wait wait;
    wait.deadline = Clock::now() + reset_limit;
    auto reset = Reset::Failed;
    if (!discard && connection->usable()) reset = connection->begin_reset(wait);
    if (reset == Reset::Done && !connection->usable()) reset = Reset::Failed;
    std::lock_guard lock(mutex_);
    if (reset != Reset::Failed) {
        hand_on({std::move(connection), reset == Reset::Pending, wait.deadline});
    } else {
        connection.reset();
        --open_;
        offer_place();
    }
}

Status Pool::check() {
    Wait wait;
    wait.deadline = Clock::now() + std::chrono::seconds(10);
    std::unique_ptr<Connection> connection;
    auto status = acquire(wait, std::chrono::seconds(10), connection);
    if (!status.ok()) return status;
    give_back(std::move(connection), false);
    return Status::success();
}

// ---------------------------------------------------------------------------
// Configuration

namespace {

bool valid_pool_name(std::string_view name) {
    if (name.empty() || name.size() > 64) return false;
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::uint64_t parse_number(std::string_view key, std::string_view text, std::uint64_t low, std::uint64_t high) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < low || value > high) {
        throw std::runtime_error(std::string(key) + " expects a number from " + std::to_string(low) + " to " +
                                 std::to_string(high));
    }
    return value;
}

} // namespace

std::uint64_t parse_memory_bytes(std::string_view key, std::string_view text) {
    return parse_number(key, text, min_memory_bytes, max_memory_bytes);
}

namespace {

void check_url(const PoolConfig& config) {
    if (is_sqlite_url(config.url)) {
        if (config.url.size() == 7) throw std::runtime_error("pool " + config.name + ": sqlite: needs a path");
        if (config.password) throw std::runtime_error("pool " + config.name + ": an SQLite pool takes no password");
        return;
    }
    const auto status = check_postgres_url(config);
    if (!status.ok()) throw std::runtime_error("pool " + config.name + ": " + status.detail);
}

} // namespace

PoolConfig parse_pool_option(std::string_view text) {
    const auto equals = text.find('=');
    if (equals == std::string_view::npos) throw std::runtime_error("--sql-pool expects <name>=<url>");
    PoolConfig config;
    config.name = std::string(text.substr(0, equals));
    config.url = std::string(text.substr(equals + 1));
    if (!valid_pool_name(config.name)) {
        throw std::runtime_error("--sql-pool: a pool name is 1 to 64 letters, digits, '_' or '-'");
    }
    check_url(config);
    return config;
}

void apply_pool_setting(std::map<std::string, PoolConfig, std::less<>>& pools, std::string_view key,
                        std::string_view value, const std::filesystem::path& base) {
    // key is <pool>.<setting>
    const auto dot = key.find('.');
    if (dot == std::string_view::npos) throw std::runtime_error("sql." + std::string(key) + ": expected sql.<pool>.<setting>");
    const auto name = key.substr(0, dot);
    const auto setting = key.substr(dot + 1);
    if (!valid_pool_name(name)) throw std::runtime_error("sql." + std::string(key) + ": invalid pool name");
    auto& config = pools[std::string(name)];
    config.name = std::string(name);
    const auto full = "sql." + std::string(key);
    if (setting == "url") {
        config.url = std::string(value);
    } else if (setting == "password") {
        config.password = std::string(value);
    } else if (setting == "password_env") {
        const char* secret = std::getenv(std::string(value).c_str());
        if (!secret) throw std::runtime_error(full + ": the environment variable " + std::string(value) + " is not set");
        config.password = secret;
    } else if (setting == "max_connections") {
        config.max_connections = parse_number(full, value, 1, 1024);
    } else if (setting == "max_waiting") {
        config.max_waiting = parse_number(full, value, 0, 65536);
    } else if (setting == "acquire_timeout") {
        config.acquire_timeout = std::chrono::seconds(parse_number(full, value, 1, 600));
    } else if (setting == "page_rows") {
        config.page_rows = parse_number(full, value, 1, 1'000'000);
    } else if (setting == "migrations") {
        const auto path = platform::path_from_utf8(value);
        config.migrations = path.is_absolute() ? path : base / path;
    } else if (setting == "migrations_sha256") {
        if (value.size() != 64 || value.find_first_not_of("0123456789abcdef") != std::string_view::npos)
            throw std::runtime_error(full + " must be a lowercase SHA-256 digest");
        config.migrations_sha256 = std::string(value);
    } else if (setting == "migrate") {
        if (value == "manual") config.migrate = MigrateMode::Manual;
        else if (value == "on_start") config.migrate = MigrateMode::OnStart;
        else throw std::runtime_error(full + " is manual or on_start");
    } else {
        throw std::runtime_error("unknown SQL setting " + full);
    }
}

Engine::Engine(std::vector<PoolConfig> pools) {
    for (const auto& config : pools) {
        if (!is_sqlite_url(config.url)) {
            forget_postgres_environment();
            break;
        }
    }
    for (auto& config : pools) {
        if (config.url.empty()) throw std::runtime_error("pool " + config.name + " has no url");
        check_url(config);
        const auto name = config.name;
        if (!pools_.emplace(name, std::make_unique<Pool>(std::move(config))).second) {
            throw std::runtime_error("pool " + name + " is configured twice");
        }
    }
}

Pool* Engine::find(std::string_view name) {
    const auto found = pools_.find(name);
    return found == pools_.end() ? nullptr : found->second.get();
}

std::vector<Pool*> Engine::pools() {
    std::vector<Pool*> all;
    for (auto& [name, pool] : pools_) all.push_back(pool.get());
    return all;
}

// ---------------------------------------------------------------------------
// Value encoding

std::vector<HostValue> encode_values(std::vector<Value> values) {
    HostValue kinds, bits, texts, blobs;
    kinds.bytes.reserve(values.size());
    bits.elements.reserve(values.size());
    for (auto& value : values) {
        kinds.bytes.push_back(static_cast<char>(value.kind));
        HostValue word;
        switch (value.kind) {
        case nvm::sql_kind::boolean:
        case nvm::sql_kind::integer:
            word.bits = static_cast<std::uint64_t>(value.integer);
            break;
        case nvm::sql_kind::real:
            std::memcpy(&word.bits, &value.real, sizeof word.bits);
            break;
        case nvm::sql_kind::text:
            word.bits = texts.elements.size();
            texts.elements.push_back(HostValue{0, std::move(value.bytes), {}});
            break;
        case nvm::sql_kind::bytes:
            word.bits = blobs.elements.size();
            blobs.elements.push_back(HostValue{0, std::move(value.bytes), {}});
            break;
        default:
            break;
        }
        bits.elements.push_back(std::move(word));
    }
    // Not a braced list, which would copy the elements.
    std::vector<HostValue> lists;
    lists.reserve(4);
    lists.push_back(std::move(kinds));
    lists.push_back(std::move(bits));
    lists.push_back(std::move(texts));
    lists.push_back(std::move(blobs));
    return lists;
}

std::optional<std::vector<Value>> decode_values(const HostValue& kinds, const HostValue& bits, const HostValue& texts,
                                                const HostValue& blobs) {
    if (kinds.bytes.size() != bits.elements.size()) return std::nullopt;
    std::vector<Value> values(kinds.bytes.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        auto& value = values[i];
        value.kind = static_cast<std::uint8_t>(kinds.bytes[i]);
        const auto word = bits.elements[i].bits;
        switch (value.kind) {
        case nvm::sql_kind::null:
            break;
        case nvm::sql_kind::boolean:
            if (word > 1) return std::nullopt;
            value.integer = static_cast<std::int64_t>(word);
            break;
        case nvm::sql_kind::integer:
            value.integer = static_cast<std::int64_t>(word);
            break;
        case nvm::sql_kind::real:
            std::memcpy(&value.real, &word, sizeof word);
            break;
        case nvm::sql_kind::text:
            if (word >= texts.elements.size()) return std::nullopt;
            value.bytes = texts.elements[word].bytes;
            break;
        case nvm::sql_kind::bytes:
            if (word >= blobs.elements.size()) return std::nullopt;
            value.bytes = blobs.elements[word].bytes;
            break;
        default:
            return std::nullopt;
        }
    }
    return values;
}

// ---------------------------------------------------------------------------
// Sessions

namespace {

SqlAnswer answer(const Status& status) {
    if (status.ok()) return {HostCompletion::ok(), {}};
    return {HostCompletion::failed(HostValue{status.code, {}, {}}), status.detail};
}

SqlAnswer answer_value(HostValue value) { return {HostCompletion::ok(std::move(value)), {}}; }

SqlAnswer invalid(std::string detail) {
    return answer(Status::failure(host_error::invalid_input, std::move(detail)));
}

HostValue tuple_of(std::vector<HostValue> elements) { return HostValue{0, {}, std::move(elements)}; }

HostValue text_list(const std::vector<std::string>& texts) {
    HostValue list;
    list.elements.reserve(texts.size());
    for (const auto& text : texts) list.elements.push_back(HostValue{0, text, {}});
    return list;
}

constexpr std::size_t argument_counts[] = {0, 1, 2, 1, 1, 1, 1, 6, 7, 6, 2, 1};

} // namespace

Session::Session(Engine& engine, Clock::time_point deadline, bool read_only)
    : engine_(engine), deadline_(deadline), read_only_(read_only) {}

Session::~Session() { end(); }

void Session::end() {
    cursors_.clear();
    for (auto& [handle, lease] : leases_) {
        if (!lease.connection) continue;
        if (lease.transaction && lease.connection->usable()) {
            Wait wait;
            wait.deadline = Clock::now() + std::chrono::seconds(5);
            if (!lease.connection->rollback(wait).ok()) {
                lease.pool->give_back(std::move(lease.connection), true);
                continue;
            }
        }
        lease.pool->give_back(std::move(lease.connection), false);
    }
    leases_.clear();
}

Session::Lease* Session::lease(const HostValue& handle) {
    const auto found = leases_.find(static_cast<std::int64_t>(handle.bits));
    return found == leases_.end() ? nullptr : &found->second;
}

Status Session::statement_arguments(const std::vector<HostValue>& arguments, std::size_t first,
                                    std::vector<Value>& values) const {
    auto decoded = decode_values(arguments[first], arguments[first + 1], arguments[first + 2], arguments[first + 3]);
    if (!decoded) return Status::failure(host_error::invalid_input, "the parameter lists do not agree");
    values = std::move(*decoded);
    return Status::success();
}

void Session::close_cursor_of(Lease& lease) {
    if (lease.cursor != 0) {
        cursors_.erase(lease.cursor);
        lease.cursor = 0;
    }
}

namespace {

std::size_t encoded_bytes(const std::vector<Value>& values) {
    std::size_t total = 0;
    for (const auto& value : values) total += channel_bytes(value.kind, value.bytes.size());
    return total;
}

} // namespace

SqlAnswer Session::call(SqlOperation operation, const std::vector<HostValue>& arguments) {
    const auto number = static_cast<std::uint32_t>(operation);
    if (number < 1 || number > nvm::sql_operation_count || arguments.size() != argument_counts[number]) {
        return invalid("malformed SQL call");
    }
    Wait wait;
    wait.deadline = deadline_;
    wait.cancelled = &cancelled_;
    if (cancelled_.load()) return answer(wait.interrupted());

    switch (operation) {
    case SqlOperation::Pool:
        if (!engine_.find(arguments[0].bytes)) {
            return answer(Status::failure(host_error::not_found, "no SQL pool named " + arguments[0].bytes));
        }
        return answer(Status::success());

    case SqlOperation::Acquire: {
        auto* pool = engine_.find(arguments[0].bytes);
        if (!pool) return answer(Status::failure(host_error::not_found, "no SQL pool named " + arguments[0].bytes));
        const auto requested = static_cast<std::int64_t>(arguments[1].bits);
        const auto limit = requested > 0 ? std::chrono::nanoseconds(requested)
                                         : std::chrono::nanoseconds(std::chrono::hours(1));
        std::unique_ptr<Connection> connection;
        const auto status = pool->acquire(wait, limit, connection);
        if (!status.ok()) return answer(status);
        if (read_only_) {
            // A connection that cannot be made read-only is not lent.
            if (const auto made = connection->set_read_only(wait); !made.ok()) {
                pool->give_back(std::move(connection), true);
                return answer(made);
            }
        }
        if (requested == nvm::sql_acquire_for_statement) connection->set_use(LeaseUse::Statement);
        if (requested == nvm::sql_acquire_for_transaction) connection->set_use(LeaseUse::Transaction);
        const auto handle = next_handle_++;
        leases_[handle] = Lease{pool, std::move(connection), false, 0};
        return answer_value(HostValue{static_cast<std::uint64_t>(handle), {}, {}});
    }

    case SqlOperation::Release: {
        auto* held = lease(arguments[0]);
        if (!held) return invalid("unknown connection handle");
        close_cursor_of(*held);
        Status status;
        bool discard = false;
        if (held->transaction && held->connection->usable()) {
            // The rollback has a few seconds of its own, as when the session
            // ends: a request past its deadline would otherwise fail it and
            // close the connection, and with it a sqlite::memory: database.
            Wait cleanup;
            cleanup.deadline = Clock::now() + std::chrono::seconds(5);
            status = held->connection->rollback(cleanup);
            discard = !status.ok();
        }
        held->pool->give_back(std::move(held->connection), discard);
        leases_.erase(static_cast<std::int64_t>(arguments[0].bits));
        return answer(Status::success());
    }

    case SqlOperation::Begin:
    case SqlOperation::Commit:
    case SqlOperation::Rollback: {
        auto* held = lease(arguments[0]);
        if (!held) return invalid("unknown connection handle");
        if (!held->connection->usable()) {
            return answer(Status::failure(host_error::connection_reset, "the connection was lost"));
        }
        if (held->cursor != 0) return invalid(std::string(one_cursor_detail));
        if (operation == SqlOperation::Begin) {
            if (held->transaction) return invalid("a transaction is already open on this connection");
            const auto status = held->connection->begin(wait);
            if (status.ok()) held->transaction = true;
            return answer(status);
        }
        if (!held->transaction) return invalid("no transaction is open on this connection");
        held->transaction = false;
        if (operation == SqlOperation::Commit) return answer(held->connection->commit(wait));
        return answer(held->connection->rollback(wait));
    }

    case SqlOperation::Execute: {
        auto* held = lease(arguments[0]);
        if (!held) return invalid("unknown connection handle");
        if (!held->connection->usable()) {
            return answer(Status::failure(host_error::connection_reset, "the connection was lost"));
        }
        if (held->cursor != 0) return invalid(std::string(one_cursor_detail));
        std::vector<Value> parameters;
        if (const auto status = statement_arguments(arguments, 2, parameters); !status.ok()) return answer(status);
        std::int64_t affected = 0;
        const auto status = held->connection->execute(arguments[1].bytes, parameters, wait, affected);
        if (!status.ok()) return answer(status);
        return answer_value(HostValue{static_cast<std::uint64_t>(affected), {}, {}});
    }

    case SqlOperation::Query:
    case SqlOperation::OpenCursor: {
        auto* held = lease(arguments[0]);
        if (!held) return invalid("unknown connection handle");
        if (!held->connection->usable()) {
            return answer(Status::failure(host_error::connection_reset, "the connection was lost"));
        }
        if (held->cursor != 0) return invalid(std::string(one_cursor_detail));
        const auto& config = held->pool->config();
        std::int32_t limit = 0;
        if (operation == SqlOperation::Query) {
            limit = static_cast<std::int32_t>(static_cast<std::uint32_t>(arguments[6].bits));
            if (limit < 0) return invalid("a negative row limit");
            if (static_cast<std::size_t>(limit) > config.page_rows) {
                return answer(Status::failure(host_error::too_large,
                                              "a page of " + std::to_string(limit) + " rows exceeds the pool's " +
                                                  std::to_string(config.page_rows) + " (S-11)"));
            }
        }
        std::vector<Value> parameters;
        if (const auto status = statement_arguments(arguments, 2, parameters); !status.ok()) return answer(status);
        std::unique_ptr<Cursor> cursor;
        auto status = held->connection->open(arguments[1].bytes, parameters, wait, cursor);
        if (!status.ok()) return answer(status);
        if (operation == SqlOperation::OpenCursor) {
            const auto handle = next_handle_++;
            const auto columns = text_list(cursor->columns());
            held->cursor = handle;
            cursors_[handle] = OpenCursor{static_cast<std::int64_t>(arguments[0].bits), std::move(cursor)};
            return answer_value(tuple_of({HostValue{static_cast<std::uint64_t>(handle), {}, {}}, columns}));
        }
        std::vector<Value> values;
        bool more = false;
        // A limit of zero runs the statement and reads no row.
        status = cursor->fetch(static_cast<std::size_t>(limit), config.page_bytes, wait, values, more);
        if (!status.ok()) return answer(status);
        auto columns = text_list(cursor->columns());
        cursor.reset();
        const auto rows = columns.elements.empty() ? 0 : values.size() / columns.elements.size();
        // A page is whole: the byte budget stopping it early is TooLarge.
        if (encoded_bytes(values) > config.page_bytes || (more && rows < static_cast<std::size_t>(limit))) {
            return answer(Status::failure(host_error::too_large,
                                          "the page holds more than " + std::to_string(config.page_bytes) +
                                              " bytes; read it with a cursor in smaller pages"));
        }
        auto encoded = encode_values(std::move(values));
        std::vector<HostValue> fields;
        fields.reserve(encoded.size() + 2);
        fields.push_back(std::move(columns));
        for (auto& list : encoded) fields.push_back(std::move(list));
        fields.push_back(HostValue{more ? 1u : 0u, {}, {}});
        return answer_value(tuple_of(std::move(fields)));
    }

    case SqlOperation::Fetch: {
        const auto found = cursors_.find(static_cast<std::int64_t>(arguments[0].bits));
        if (found == cursors_.end()) return invalid("unknown cursor handle");
        const auto max = static_cast<std::int32_t>(static_cast<std::uint32_t>(arguments[1].bits));
        auto& held = leases_.at(found->second.connection);
        if (max < 1) return invalid("a fetch of fewer than one row");
        if (static_cast<std::size_t>(max) > held.pool->config().page_rows) {
            return answer(Status::failure(host_error::too_large,
                                          "a page of " + std::to_string(max) + " rows exceeds the pool's " +
                                              std::to_string(held.pool->config().page_rows) + " (S-11)"));
        }
        std::vector<Value> values;
        bool more = false;
        // The cursor stops before the page would exceed the channel's
        // frame, so later rows stay for the next fetch.
        const auto status = found->second.cursor->fetch(static_cast<std::size_t>(max), held.pool->config().page_bytes,
                                                        wait, values, more);
        if (!status.ok()) return answer(status);
        if (encoded_bytes(values) > held.pool->config().page_bytes) {
            return answer(Status::failure(host_error::too_large,
                                          "one row holds more than " + std::to_string(held.pool->config().page_bytes) +
                                              " bytes, more than the channel carries; the row is skipped"));
        }
        auto encoded = encode_values(std::move(values));
        std::vector<HostValue> fields;
        fields.reserve(encoded.size() + 1);
        for (auto& list : encoded) fields.push_back(std::move(list));
        fields.push_back(HostValue{more ? 1u : 0u, {}, {}});
        return answer_value(tuple_of(std::move(fields)));
    }

    case SqlOperation::CloseCursor: {
        const auto found = cursors_.find(static_cast<std::int64_t>(arguments[0].bits));
        if (found == cursors_.end()) return invalid("unknown cursor handle");
        leases_.at(found->second.connection).cursor = 0;
        cursors_.erase(found);
        return answer(Status::success());
    }
    }
    return invalid("malformed SQL call");
}

} // namespace neura::sql
