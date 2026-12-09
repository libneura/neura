// A bounded mutation fuzzer for the host's side of the calls a request
// worker makes (src/server/worker_calls.cpp and src/server/sql_host.cpp): a
// configuration lookup, an application metric and every SQL operation. The
// worker is the less trusted side of its channel, so each Call body it can
// send is decoded and answered here exactly as the host does: the same
// dispatch (is_sql_call, SqlHost::answer on a real session of an SQLite pool
// when the build has SQL, worker::answer_call otherwise).
//
// Seeds are recorded call sequences built with the worker's own encoders
// (config_call_arguments, metric_call_arguments, encode_sql_call): a pool
// lookup, a connection, a table, a transaction, inserts and queries with
// every value kind, a cursor read in pages, configuration keys including the
// host's "sql." keys, counters and gauges. Each input is a sequence with one
// to four mutations: a call's bytes mutated (bit flips, byte edits, inserted,
// erased and duplicated ranges, a length or count overwritten by a boundary
// value, truncation, a splice from another call), or calls duplicated,
// dropped, swapped or taken from another sequence.
//
// A call must be answered: an error is a correct answer. Findings are a
// crash, an access out of bounds (in a sanitized build), an answer the
// worker could not decode or that would not fit in a channel frame, an
// answer to another call identifier, a lookup of a key the host keeps (one
// that starts with "sql."), a metric table above its bound or a counter
// below zero, a sequence that runs past its session deadline by more than
// the slack below (a hang), and more than the allocation bound below live at
// once in one sequence (an unbounded allocation).
//
// Usage: neura_worker_call_fuzz run [--seed N] [--iterations N] [--first N] [--large-values]
// Every input is a pure function of the seed and its iteration number, so
// `--seed S --first I --iterations 1` repeats iteration I of a run. On a
// failure the program prints the seed, the iteration and the calls in hex,
// and exits with status 1 (2 on a usage error).

#include "server/sql_channel.hpp"
#include "server/sql_host.hpp"
#include "server/worker_calls.hpp"
#include "server/worker_wire.hpp"

#ifdef NEURA_HAS_SQL
#include "sql/sql_engine.hpp"
#include <sqlite3.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Allocation accounting: every operator new records its size in front of the
// block, so the bytes live at once are known.

namespace {

std::atomic<std::size_t> live_bytes{0};
std::atomic<std::size_t> peak_bytes{0};
constexpr std::size_t header_bytes = alignof(std::max_align_t) > 16 ? alignof(std::max_align_t) : 16;

void* allocate(std::size_t size) noexcept {
    auto* block = static_cast<unsigned char*>(std::malloc(size + header_bytes));
    if (!block) return nullptr;
    *reinterpret_cast<std::size_t*>(block) = size;
    const auto now = live_bytes.fetch_add(size) + size;
    auto peak = peak_bytes.load();
    while (now > peak && !peak_bytes.compare_exchange_weak(peak, now)) {}
    return block + header_bytes;
}

// The block came from std::malloc in allocate(); GCC, seeing it reach
// operator delete, would take it for a block of the default operator new.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void release(void* pointer) noexcept {
    if (!pointer) return;
    auto* block = static_cast<unsigned char*>(pointer) - header_bytes;
    live_bytes.fetch_sub(*reinterpret_cast<std::size_t*>(block));
    std::free(block);
}

} // namespace

void* operator new(std::size_t size) {
    if (void* pointer = allocate(size)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    if (void* pointer = allocate(size)) return pointer;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void operator delete(void* pointer) noexcept { release(pointer); }
void operator delete[](void* pointer) noexcept { release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { release(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { release(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept { release(pointer); }

namespace {

namespace worker = neura::server::worker;
namespace nvm = neura::nvm;
using Bytes = std::vector<std::uint8_t>;
using Sequence = std::vector<Bytes>;

// A sequence's session deadline, the slack past it that counts as a hang,
// and the most bytes live at once beyond what was live before it. A worker
// may make the host hold one answer of up to a frame (1 MiB) and the SQL
// values behind it, a few times over; 64 MiB is far above that and far
// below what an unbounded count or length asks for.
constexpr auto session_time = std::chrono::milliseconds(250);
constexpr auto hang_slack = std::chrono::seconds(5);
constexpr std::size_t allocation_bound = 64u << 20;

class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : next() % n; }
    bool chance(unsigned in) { return below(in) == 0; }

private:
    std::uint64_t state_;
};

struct Stats {
    std::uint64_t calls = 0, sql_calls = 0, sql_ok = 0, sql_failed = 0, config_found = 0, config_missing = 0,
                  metric_ok = 0, metric_refused = 0, malformed = 0;
    std::size_t peak = 0, sqlite_peak = 0; // the most held at once by one sequence
} stats;

struct Violation : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void check(bool condition, const std::string& message) {
    if (!condition) throw Violation(message);
}

std::string hex(const Bytes& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string text;
    for (const auto byte : bytes) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

std::uint32_t get32(const Bytes& bytes, std::size_t at) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(bytes[at + i]) << (8 * i);
    return value;
}

void put32(Bytes& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

// ---------------------------------------------------------------------------
// Recorded calls, built with the worker's encoders.

Bytes call_body(std::uint32_t id, std::uint32_t operation, const Bytes& arguments) {
    Bytes body;
    put32(body, id);
    put32(body, operation);
    body.insert(body.end(), arguments.begin(), arguments.end());
    return body;
}

Bytes config(std::uint32_t id, std::string_view key) {
    return call_body(id, worker::config_call_operation, worker::config_call_arguments(key));
}

Bytes metric(std::uint32_t id, std::uint32_t kind, std::int64_t value, std::string_view name) {
    return call_body(id, worker::metric_call_operation, worker::metric_call_arguments(kind, value, name));
}

nvm::HostValue text(std::string value) { return nvm::HostValue{0, std::move(value), {}}; }
nvm::HostValue word(std::uint64_t value) { return nvm::HostValue{value, {}, {}}; }

// The four parameter lists of a statement, as the library sends them and
// sql::encode_values writes them: the kinds (nvm::sql_kind) as the bytes
// of one value, a word per parameter (the bits, or the index of its text or
// blob), the texts and the blobs.
struct Parameter {
    std::uint8_t kind;
    std::uint64_t bits;
    std::string bytes;
};

std::vector<nvm::HostValue> parameters(const std::vector<Parameter>& values) {
    nvm::HostValue kinds, words, texts, blobs;
    for (const auto& value : values) {
        kinds.bytes.push_back(static_cast<char>(value.kind));
        std::uint64_t bits = value.bits;
        if (value.kind == nvm::sql_kind::text) {
            bits = texts.elements.size();
            texts.elements.push_back(text(value.bytes));
        } else if (value.kind == nvm::sql_kind::bytes) {
            bits = blobs.elements.size();
            blobs.elements.push_back(text(value.bytes));
        }
        words.elements.push_back(word(bits));
    }
    return {kinds, words, texts, blobs};
}

Bytes sql(std::uint32_t id, nvm::SqlOperation operation, std::vector<nvm::HostValue> arguments) {
    return worker::encode_sql_call(worker::SqlCall{id, operation, std::move(arguments)});
}

Bytes statement(std::uint32_t id, nvm::SqlOperation operation, std::uint64_t connection, std::string text_of,
                const std::vector<Parameter>& values, std::optional<std::uint32_t> limit = std::nullopt) {
    std::vector<nvm::HostValue> arguments{word(connection), text(std::move(text_of))};
    for (auto& list : parameters(values)) arguments.push_back(std::move(list));
    if (limit) arguments.push_back(word(*limit));
    return sql(id, operation, std::move(arguments));
}

std::vector<Sequence> recorded() {
    using Op = nvm::SqlOperation;
    namespace kind = nvm::sql_kind;
    double half = 1.5;
    std::uint64_t half_bits = 0;
    std::memcpy(&half_bits, &half, sizeof half);
    // A fresh session numbers its handles from 1: the first connection is 1,
    // the next handle (a cursor or a second connection) is 2.
    return {
        {sql(1, Op::Pool, {text("main")}), sql(2, Op::Acquire, {text("main"), word(0)}),
         statement(3, Op::Execute, 1, "CREATE TABLE IF NOT EXISTS t (a INTEGER, b TEXT, c BLOB, d REAL, e)", {}),
         sql(4, Op::Begin, {word(1)}),
         statement(5, Op::Execute, 1, "INSERT INTO t VALUES ($1, $2, $3, $4, $5)",
                   {{kind::integer, 7, {}}, {kind::text, 0, "seven"}, {kind::bytes, 0, std::string("\0\1\2", 3)}, {kind::real, half_bits, {}},
                    {kind::boolean, 1, {}}}),
         statement(6, Op::Query, 1, "SELECT a, b, c, d, e FROM t WHERE a = $1 OR b = $2",
                   {{kind::integer, 7, {}}, {kind::text, 0, "seven"}}, 10),
         sql(7, Op::Commit, {word(1)}), sql(8, Op::Release, {word(1)})},
        {sql(1, Op::Acquire, {text("main"), word(100'000'000)}),
         statement(2, Op::OpenCursor, 1, "SELECT a, b FROM t ORDER BY a LIMIT $1", {{kind::integer, 50, {}}}),
         sql(3, Op::Fetch, {word(2), word(2)}), sql(4, Op::Fetch, {word(2), word(2)}), sql(5, Op::CloseCursor, {word(2)}),
         sql(6, Op::Rollback, {word(1)}), sql(7, Op::Release, {word(1)})},
        {sql(1, Op::Acquire, {text("main"), word(0)}),
         statement(2, Op::Query, 1, "SELECT length(zeroblob($1)), length($2), $3, $4",
                   {{kind::integer, 16, {}}, {kind::text, 0, std::string(64, 'x')}, {kind::null, 0, {}}, {kind::real, half_bits, {}}}, 1),
         sql(3, Op::Begin, {word(1)}),
         statement(4, Op::Execute, 1, "DELETE FROM t WHERE a > $1", {{kind::integer, 1000, {}}}),
         sql(5, Op::Rollback, {word(1)}), sql(6, Op::Acquire, {text("main"), word(0)}), sql(7, Op::Release, {word(2)}),
         sql(8, Op::Release, {word(1)})},
        {config(1, "greeting"), config(2, "sql.main.url"), config(3, "missing"), config(4, ""),
         metric(5, 1, 3, "requests_total"), metric(6, 2, -4, "queue_depth"), metric(7, 1, 1, "requests_total"),
         metric(8, 2, 9, "requests_total")},
        {config(1, "greeting"), sql(2, Op::Pool, {text("other")}), metric(3, 1, 1, "app:hits"),
         sql(4, Op::Acquire, {text("main"), word(0)}),
         statement(5, Op::Query, 1, "SELECT count(*) FROM t", {}, 1), sql(6, Op::Release, {word(1)})},
    };
}

// Calls a hostile worker would choose, run with --large-values: values of
// 999,999,999 bytes built inside the host, and a sort of as many rows of
// 900,000 bytes. The server pool's bound on one value (1,000,000 bytes)
// refuses the first. The sort is held to the host's bound on SQLite's
// memory: near its soft limit SQLite writes sorted runs to temporary files,
// and the session's deadline ends the statement. The fuzz host sets that
// bound to 32 MiB (sql.memory_bytes), below the 64 MiB this fuzzer reports,
// so the two agree.
std::vector<Sequence> directed() {
    using Op = nvm::SqlOperation;
    namespace kind = nvm::sql_kind;
    std::vector<Sequence> out;
    for (const auto* text_of : {"SELECT randomblob($1)", "SELECT zeroblob($1)", "SELECT length(zeroblob($1))",
                                "SELECT length(randomblob($1))", "SELECT hex(zeroblob($1))",
                                "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < $1) "
                                "SELECT randomblob(900000) AS b FROM n ORDER BY b"}) {
        out.push_back({sql(1, Op::Acquire, {text("main"), word(0)}),
                       statement(2, Op::Query, 1, text_of, {{kind::integer, 999'999'999, {}}}, 1),
                       sql(3, Op::Release, {word(1)})});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Mutation.

std::uint64_t interesting(Random& random, std::size_t size) {
    const std::uint64_t values[] = {0, 1, 2, 3, 7, 8, 11, 12, 16, 17, 0x7F, 0x80, 0xFF, 0x100, 0xFFFF, 0x10000,
                                    0xFFFFF, 0x100000, 999'999'999, 1'000'000'000, 0x7FFFFFFF, 0x80000000,
                                    0xFFFFFFFE, 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFFULL, 0x8000000000000000ULL,
                                    0x7FFFFFFFFFFFFFFFULL, size, size + 1, size == 0 ? 0 : size - 1};
    return random.chance(8) ? random.next() : values[random.below(std::size(values))];
}

void mutate_call(Random& random, Bytes& bytes, const std::vector<Bytes>& pool) {
    const auto count = 1 + random.below(3);
    for (std::uint64_t round = 0; round < count; ++round) {
        const auto size = bytes.size();
        switch (random.below(9)) {
        case 0: // bit flip
            if (size) bytes[random.below(size)] ^= static_cast<std::uint8_t>(1u << random.below(8));
            break;
        case 1: // byte set
            if (size) bytes[random.below(size)] = static_cast<std::uint8_t>(random.next());
            break;
        case 2: { // insert
            const auto at = random.below(size + 1);
            const auto n = 1 + random.below(16);
            Bytes insert(n);
            for (auto& byte : insert) byte = static_cast<std::uint8_t>(random.next());
            bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(at), insert.begin(), insert.end());
            break;
        }
        case 3: { // erase
            if (!size) break;
            const auto at = random.below(size);
            const auto n = 1 + random.below(std::min<std::size_t>(size - at, 16));
            bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
            break;
        }
        case 4: { // duplicate a range
            if (!size) break;
            const auto at = random.below(size);
            const auto n = 1 + random.below(std::min<std::size_t>(size - at, 64));
            const Bytes range(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
            const auto to = random.below(size + 1);
            bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(to), range.begin(), range.end());
            break;
        }
        case 5:
        case 6: { // a length, count, handle or word overwritten by a boundary value
            const std::size_t widths[] = {4, 8, 4, 1};
            const auto width = widths[random.below(std::size(widths))];
            if (size < width) break;
            // Mostly at a four-byte boundary, where the encoding's integers sit.
            auto at = random.below(size - width + 1);
            if (!random.chance(4)) at &= ~std::uint64_t{3};
            const auto value = interesting(random, size);
            for (std::size_t i = 0; i < width; ++i) bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
            break;
        }
        case 7: // truncate
            if (size) bytes.resize(random.below(size));
            break;
        default: { // splice another call's tail
            const auto& other = pool[random.below(pool.size())];
            if (other.empty()) break;
            const auto keep = random.below(size + 1);
            const auto from = random.below(other.size());
            bytes.resize(keep);
            bytes.insert(bytes.end(), other.begin() + static_cast<std::ptrdiff_t>(from), other.end());
            break;
        }
        }
    }
}

Sequence mutate(Random& random, const std::vector<Sequence>& seeds, const std::vector<Bytes>& pool) {
    Sequence calls = seeds[random.below(seeds.size())];
    const auto count = 1 + random.below(4);
    for (std::uint64_t round = 0; round < count; ++round) {
        switch (random.below(6)) {
        case 0:
        case 1:
        case 2:
            if (!calls.empty()) mutate_call(random, calls[random.below(calls.size())], pool);
            break;
        case 3: // duplicate a call
            if (!calls.empty() && calls.size() < 24) {
                const auto at = random.below(calls.size());
                calls.insert(calls.begin() + static_cast<std::ptrdiff_t>(random.below(calls.size() + 1)), Bytes(calls[at]));
            }
            break;
        case 4: // drop or swap
            if (calls.size() > 1) {
                const auto a = random.below(calls.size()), b = random.below(calls.size());
                if (random.chance(2)) calls.erase(calls.begin() + static_cast<std::ptrdiff_t>(a));
                else std::swap(calls[a], calls[b]);
            }
            break;
        default: // a call from another sequence
            if (calls.size() < 24) {
                calls.insert(calls.begin() + static_cast<std::ptrdiff_t>(random.below(calls.size() + 1)),
                             pool[random.below(pool.size())]);
            }
            break;
        }
    }
    return calls;
}

// ---------------------------------------------------------------------------
// The host.

class Host {
public:
    explicit Host(const std::filesystem::path& directory) : directory_(directory) {
        std::vector<std::string> pools;
        std::map<std::string, std::string, std::less<>> settings;
#ifdef NEURA_HAS_SQL
        pools.push_back("main=sqlite:" + (directory / "fuzz.sqlite").string());
        settings["sql.main.max_connections"] = "32";
        settings["sql.memory_bytes"] = std::to_string(32u << 20);
#endif
        sql_ = std::make_unique<neura::server::SqlHost>(pools, settings, directory);
        std::vector<std::string> messages;
        if (const auto problem = sql_->prepare(false, messages)) throw std::runtime_error(*problem);
        config_ = {{"greeting", "hello"}, {"", "empty key"}, {"long", std::string(4096, 'v')}};
    }

    // Answers each call of a sequence on one session, as the host's exchange
    // does, and checks every answer.
    void run(const Sequence& calls) {
        const auto deadline = std::chrono::steady_clock::now() + session_time;
        auto session = sql_->session(deadline);
        for (const auto& body : calls) {
            ++stats.calls;
            const std::uint32_t id = body.size() >= 4 ? get32(body, 0) : 0;
            const bool sql_call = neura::server::is_sql_call(body);
            const auto answer = sql_call ? neura::server::SqlHost::answer(session.get(), body)
                                         : worker::answer_call(body, lookup(), metrics_, metrics_mutex_);
            check(answer.size() + worker::frame_header_bytes <= worker::default_frame_bytes,
                  "an answer exceeds the channel's frame: " + std::to_string(answer.size()) + " bytes");
            check(answer.size() >= 8 && get32(answer, 0) == id, "an answer does not carry its call's identifier");
            if (sql_call) {
                ++stats.sql_calls;
                const auto decoded = worker::decode_sql_return(id, answer);
                check(decoded.has_value(), "the worker cannot decode an SQL answer");
                ++(decoded->completion.success ? stats.sql_ok : stats.sql_failed);
            } else if (body.size() >= 8 && get32(body, 4) == worker::metric_call_operation) {
                check(answer.size() == 8, "a metric answer is not an identifier and a code");
                ++(get32(answer, 4) == 0 ? stats.metric_ok : stats.metric_refused);
            } else {
                check(answer.size() >= 13 && answer.size() == 13 + std::size_t{get32(answer, 9)},
                      "a configuration answer's length does not match its value");
                check(answer[8] <= 1 && (answer[8] == 1 || answer.size() == 13), "a configuration answer is not found or not");
                if (get32(answer, 4) != 0) ++stats.malformed;
                else ++(answer[8] ? stats.config_found : stats.config_missing);
            }
        }
        session.reset();
        check(metrics_.size() <= worker::max_application_metrics, "the metric table exceeds its bound");
        for (const auto& [name, entry] : metrics_) {
            check(entry.kind == 1 || entry.kind == 2, "a metric without a kind: " + name);
            check(entry.kind != 1 || entry.value >= 0, "a counter below zero: " + name);
        }
    }

private:
    worker::ConfigLookup lookup() {
        return [this](const std::string& key) -> std::optional<std::string> {
            check(!key.starts_with("sql."), "the host looked up a key it keeps: " + key);
            const auto found = config_.find(key);
            if (found == config_.end()) return std::nullopt;
            return found->second;
        };
    }

    std::filesystem::path directory_;
    std::unique_ptr<neura::server::SqlHost> sql_;
    std::map<std::string, std::string, std::less<>> config_;
    worker::MetricTable metrics_;
    std::mutex metrics_mutex_;
};

int run(std::uint64_t seed, std::uint64_t first, std::uint64_t iterations, bool large_values) {
    const auto directory = std::filesystem::temp_directory_path() /
                           ("neura-worker-call-fuzz-" + std::to_string(seed) + "-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
#ifdef NEURA_HAS_SQL
    // The project's SQLite is built with SQLITE_DEFAULT_MEMSTATUS=0; the
    // bound below needs its counts, so they are turned on before SQLite
    // starts.
    if (sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1) != SQLITE_OK) throw std::runtime_error("SQLite memory counts are off");
#endif
    int status = 0;
    {
        Host host(directory);
        const auto seeds = recorded();
        std::vector<Bytes> pool;
        for (const auto& sequence : seeds) pool.insert(pool.end(), sequence.begin(), sequence.end());
        // The recorded sequences run unmutated first, then the directed ones.
        auto chosen = seeds;
        if (large_values) {
            for (auto& sequence : directed()) chosen.push_back(std::move(sequence));
        }
        for (std::uint64_t i = first; i < first + iterations; ++i) {
            Random random(seed * 0x100000001B3ULL + i);
            // The first iterations of a run from 0 are those sequences.
            const auto calls = i < chosen.size() ? chosen[i] : mutate(random, seeds, pool);
            const auto before = live_bytes.load();
            peak_bytes.store(before);
#ifdef NEURA_HAS_SQL
            (void)sqlite3_memory_highwater(1);
            const auto sqlite_before = static_cast<std::size_t>(sqlite3_memory_used());
#endif
            const auto started = std::chrono::steady_clock::now();
            try {
                host.run(calls);
                check(std::chrono::steady_clock::now() - started <= session_time + hang_slack,
                      "a sequence ran past its session deadline");
                stats.peak = std::max(stats.peak, peak_bytes.load() - before);
                check(peak_bytes.load() - before <= allocation_bound,
                      "a sequence held " + std::to_string(peak_bytes.load() - before) + " bytes at once");
#ifdef NEURA_HAS_SQL
                const auto sqlite_peak = static_cast<std::size_t>(sqlite3_memory_highwater(0));
                stats.sqlite_peak = std::max(stats.sqlite_peak, sqlite_peak - std::min(sqlite_peak, sqlite_before));
                check(sqlite_peak <= sqlite_before + allocation_bound,
                      "SQLite held " + std::to_string(sqlite_peak - sqlite_before) + " bytes at once");
#endif
            } catch (const std::exception& error) {
                std::cerr << "FAIL worker-calls seed " << seed << " iteration " << i << ": " << error.what() << "\ncalls(hex):\n";
                for (const auto& call : calls) std::cerr << "  " << hex(call) << '\n';
                status = 1;
                break;
            }
        }
    }
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    return status;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string(argv[1]) != "run") {
        std::cerr << "usage: neura_worker_call_fuzz run [--seed N] [--iterations N] [--first N] [--large-values]\n";
        return 2;
    }
    std::uint64_t seed = 1;
    std::uint64_t iterations = 1000;
    std::uint64_t first = 0;
    bool large_values = false;
    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--large-values") {
            large_values = true;
            continue;
        }
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << option << '\n';
            return 2;
        }
        if (option == "--seed") seed = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--iterations") iterations = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--first") first = std::strtoull(argv[++i], nullptr, 10);
        else {
            std::cerr << "unknown option " << option << '\n';
            return 2;
        }
    }
    try {
        const int status = run(seed, first, iterations, large_values);
        if (status == 0) {
            std::cout << "worker-calls: " << iterations << " sequences from seed " << seed << " ok; " << stats.calls
                      << " calls: " << stats.sql_calls << " SQL (" << stats.sql_ok << " answered, " << stats.sql_failed
                      << " failed), " << stats.config_found << " configuration values, " << stats.config_missing
                      << " missing, " << stats.malformed << " malformed, " << stats.metric_ok << " metrics, "
                      << stats.metric_refused << " refused; at most " << stats.peak << " bytes held by C++ and "
                      << stats.sqlite_peak << " by SQLite in one sequence\n";
        }
        return status;
    } catch (const std::exception& error) {
        std::cerr << "FAIL worker-calls: " << error.what() << '\n';
        return 1;
    }
}
