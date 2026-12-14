#include "server/private_sqlite_lookup.hpp"
#include "util/sha256.hpp"

#include <sqlite3.h>

#include <atomic>
#include <iostream>
#include <memory>

namespace neura::server::private_lookup {
namespace {
using namespace std::chrono_literals;
std::atomic<bool> read_done, release;

void require(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}
template<class Condition> bool await(Condition predicate) {
    const auto until = Owner::Clock::now() + 2s;
    for (;;) {
        if (predicate()) return true;
        if (Owner::Clock::now() >= until) return false;
        std::this_thread::sleep_for(1ms);
    }
}
struct Release {
    ~Release() { release = true; }
};

std::string catalog(const char* schema) {
    sqlite3* db = nullptr;
    const int opened = sqlite3_open(":memory:", &db);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> held(db, sqlite3_close);
    require(opened == SQLITE_OK && sqlite3_exec(db, schema, nullptr, nullptr, nullptr) == SQLITE_OK,
            "SQLite fixture create failed");
    sqlite3_int64 size = 0;
    std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(db, "main", &size, 0), sqlite3_free);
    require(bytes && size > 0 && size <= static_cast<sqlite3_int64>(catalog_limit), "bad SQLite fixture image");
    return {reinterpret_cast<const char*>(bytes.get()), static_cast<std::size_t>(size)};
}
}

class OwnerProbe {
public:
    static Owner staged(const std::string& bytes) { return {1, bytes, util::sha256_hex(bytes), held_read}; }
private:
    static nvm::HostCompletion held_read(nvm::HostValue value) {
        auto answer = read_catalog(std::move(value)); // Real SQLite completes before late publishing.
        read_done = true;
        if (!await([] { return release.load(); })) throw std::runtime_error("fixture hold timed out");
        return answer;
    }
};

void verify() {
    const auto bytes = catalog("CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER NOT NULL);"
                               "INSERT INTO catalog VALUES(7,-42)");
    const auto pin = util::sha256_hex(bytes);
    bool refused = false;
    try { Owner other(1, bytes, std::string(64, '0')); }
    catch (const std::invalid_argument&) { refused = true; }
    require(refused, "wrong immutable catalog pin was accepted");

    using Clock = Owner::Clock;
    Owner live(1, bytes, pin);
    const Route first{1, 1, 10, 20, 0, 0};
    auto verify_result = [&](Route id, unsigned key, bool success, std::uint64_t bits) {
        require(live.submit(id, key, Clock::now() + 1s) == Admission::Accepted, "lookup refused");
        std::optional<nvm::HostCompletion> got;
        require(await([&] { return (got = live.take(id)).has_value(); }), "lookup never resolved");
        require(got->success == success && got->value.bits == bits && !live.take(id), "incorrect/duplicate result");
    };
    verify_result(first, 7, true, static_cast<std::uint64_t>(-42));
    verify_result({1, 2, 10, 20, 1, 0}, 8, false, static_cast<std::uint64_t>(Miss::NotFound));
    require(live.submit(first, 7, Clock::now() + 1s) == Admission::Invalid, "retired generation recycled");
    require(live.submit({2, 90, 10, 20, 0, 0}, 7, Clock::now() + 1s) == Admission::Invalid, "wrong process admitted");
    require(live.submit({1, 3, 10, 20, 0, 0}, 7, Clock::now()) == Admission::Expired, "past deadline admitted");
    live.close();
    require(live.submit({1, 4, 10, 20, 0, 0}, 7, Clock::now() + 1s) == Admission::Closed, "closed owner admitted");

    for (const bool expire : {false, true}) {
        read_done = release = false;
        auto held = OwnerProbe::staged(bytes);
        Release unwind;
        const auto deadline = Clock::now() + (expire ? 350ms : 1600ms);
        require(held.submit(first, 7, deadline) == Admission::Accepted && await([] { return read_done.load(); }),
                "did not reach actual SQLite post-read barrier");
        require(!held.cancel({1, 1, 10, 21, 0, 0}) && !held.take({1, 1, 10, 20, 1, 0}),
                "wrong scope or sequence used current ownership");
        if (expire) std::this_thread::sleep_until(deadline);
        else require(held.cancel(first), "exact cancellation refused");
        require(!held.take(first) && held.occupied(), "logical retirement repaid physical debt");
        const Route peer{1, 1, 11, 22, 0, 1};
        require(held.submit(peer, 7, Clock::now() + 1s) == Admission::Busy, "late job lent provider capacity");
        release = true;
        require(await([&] { return !held.occupied(); }) && !held.take(first), "old ticket not retired");
        require(held.submit(peer, 7, Clock::now() + 1s) == Admission::Invalid, "refused incarnation reused");
        const Route next{1, 2, 11, 22, 0, 1};
        require(held.submit(next, 7, Clock::now() + 1s) == Admission::Accepted, "new owner could not recover capacity");
        std::optional<nvm::HostCompletion> got;
        require(await([&] { return (got = held.take(next)).has_value(); }) &&
                got->success && got->value.bits == static_cast<std::uint64_t>(-42) && !held.occupied(),
                "replacement received no fresh authoritative value");
    }
    std::cout << "private pinned SQLite lookup: exact scalar/miss, cancelled and expired physical debt, fresh successor\n";
}
} // namespace neura::server::private_lookup

int main() {
    try {
        neura::server::private_lookup::verify();
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
