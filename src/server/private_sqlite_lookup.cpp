#include "server/private_sqlite_lookup.hpp"
#include "util/sha256.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>

namespace neura::server::private_lookup {
namespace {
using namespace std::chrono_literals;
constexpr auto max_span = 2s;

std::string pinned(std::string bytes, std::string_view pin) {
    if (bytes.empty() || bytes.size() > catalog_limit || pin.size() != 64 || util::sha256_hex(bytes) != pin)
        throw std::invalid_argument("private catalog must match the approved bounded snapshot");
    return bytes;
}
nvm::HostCompletion miss(Miss why) {
    return nvm::HostCompletion::failed({static_cast<std::uint64_t>(why), {}, {}});
}
int bounded_progress(void* context) {
    return --*static_cast<unsigned*>(context) == 0; // at most 8192 VM operations, not a wall-time guarantee
}
int authorize(void*, int op, const char* table, const char* column, const char* db, const char* source) {
    if (source) return SQLITE_DENY; // No views/triggers.
    if (op == SQLITE_SELECT) return SQLITE_OK;
    return op == SQLITE_READ && table && column && db &&
        std::strcmp(db, "main") == 0 && std::strcmp(table, "catalog") == 0 &&
        (std::strcmp(column, "key") == 0 || std::strcmp(column, "value") == 0)
        ? SQLITE_OK : SQLITE_DENY;
}
}

nvm::HostCompletion read_catalog(nvm::HostValue input) {
    if (input.bytes.empty() || input.bytes.size() > catalog_limit || !input.elements.empty() ||
        input.bits > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
        return miss(Miss::Rejected);
    unsigned remaining = 128;
    sqlite3* handle = nullptr;
    const auto opened = sqlite3_open_v2(":memory:", &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(handle, sqlite3_close);
    if (opened != SQLITE_OK ||
        sqlite3_db_config(handle, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK ||
        sqlite3_db_config(handle, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK)
        return miss(Miss::Rejected);
    const auto size = static_cast<sqlite3_int64>(input.bytes.size());
    if (sqlite3_deserialize(handle, "main", reinterpret_cast<unsigned char*>(input.bytes.data()),
                            size, size, SQLITE_DESERIALIZE_READONLY) != SQLITE_OK ||
        sqlite3_set_authorizer(handle, authorize, nullptr) != SQLITE_OK)
        return miss(Miss::Rejected);
    sqlite3_limit(handle, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_limit(handle, SQLITE_LIMIT_WORKER_THREADS, 0);
    sqlite3_progress_handler(handle, 64, bounded_progress, &remaining);
    sqlite3_stmt* compiled = nullptr;
    const auto prepared = sqlite3_prepare_v3(handle, "SELECT value FROM main.catalog WHERE key=?1",
                                             -1, SQLITE_PREPARE_NO_VTAB, &compiled, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(compiled, sqlite3_finalize);
    if (prepared != SQLITE_OK || !sqlite3_stmt_readonly(compiled) ||
        sqlite3_bind_int64(compiled, 1, static_cast<sqlite3_int64>(input.bits)) != SQLITE_OK)
        return miss(Miss::Rejected);
    const int step = sqlite3_step(compiled);
    if (step == SQLITE_DONE) return miss(Miss::NotFound);
    if (step != SQLITE_ROW || sqlite3_column_type(compiled, 0) != SQLITE_INTEGER)
        return miss(Miss::Rejected);
    const auto bits = static_cast<std::uint64_t>(sqlite3_column_int64(compiled, 0));
    return sqlite3_step(compiled) == SQLITE_DONE ? nvm::HostCompletion::ok({bits, {}, {}}) : miss(Miss::Rejected);
}

Owner::Owner(std::uint64_t process, std::string bytes, std::string_view pin)
    : Owner(process, std::move(bytes), pin, read_catalog) {}

Owner::Owner(std::uint64_t process, std::string bytes, std::string_view pin, Pool::Work work)
    : process_(process), bytes_(pinned(std::move(bytes), pin)), work_(work) {
    if (!process || !work) throw std::invalid_argument("private lookup requires an exact process generation");
}
void Owner::require_owner() const {
    if (thread_ != std::this_thread::get_id() || !pool_.belongs_to_current_process())
        throw std::logic_error("private lookup used off owner");
}
void Owner::bind_physical_budget(PhysicalBudget budget) {
    require_owner();
    if (!budget || physical_budget_ || closed_ || job_ ||
        std::ranges::any_of(consumed_,[](auto generation){return generation!=0;}))
        throw std::logic_error("physical SQLite capacity must be bound before any admission");
    physical_budget_=std::move(budget);
}
void Owner::retire() {
    if (!job_) return;
    if (!job_->revoked && Clock::now() >= job_->deadline) {
        job_->revoked = true;
        job_->ticket.cancel();
    }
    if (job_->revoked && job_->ticket.physically_finished()) release_finished();
}
Admission Owner::submit(Route route, std::uint64_t key, Clock::time_point deadline) {
    require_owner();
    retire();
    const auto now = Clock::now();
    if (closed_) return Admission::Closed;
    if (route.process != process_ || !route.scope || !route.task || route.slot >= consumed_.size() ||
        route.generation <= consumed_[route.slot] || deadline > now + max_span ||
        key > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
        return Admission::Invalid;
    // Exactly one lookup attempt per host-assigned route incarnation. A
    // signature and a nonzero number are not proof the guest owns this route:
    // a future wire integration must authenticate upstream before this call.
    consumed_[route.slot] = route.generation;
    if (deadline <= now) return Admission::Expired;
    if (job_) return Admission::Busy;
    std::optional<nvm::ResourceBudget::Lease> capacity;
    if (physical_budget_) {
        nvm::ResourceAmounts charge{};
        charge[static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations)]=1;
        charge[static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles)]=1;
        capacity=physical_budget_->try_reserve(charge);
        if (!capacity) return Admission::Busy;
        if (!capacity->commit()) throw std::logic_error("physical SQLite lost its reserved slot");
    }
    auto publisher=physical_.subscribe();
    if (!publisher) throw std::logic_error("private lookup lost its sole physical notification slot");
    const auto physical_key=publisher->key();
    try {
        auto result=pool_.submit_with_physical_wake(work_,{key,bytes_,{}},deadline,std::move(*publisher));
        if (result.ticket) {
            job_.emplace(Owned{route,deadline,std::move(*result.ticket),physical_key,std::move(capacity)});
            return Admission::Accepted;
        }
        (void)physical_.retire(physical_key);
        return result.status==Pool::Admission::Expired ? Admission::Expired : Admission::Closed;
    } catch (...) {
        (void)physical_.retire(physical_key);
        throw;
    }
}
bool Owner::cancel(Route route) {
    require_owner();
    retire();
    if (!current(route)) return false;
    job_->revoked = true;
    job_->ticket.cancel();
    retire();
    return true;
}
std::optional<nvm::HostCompletion> Owner::take(Route route) {
    require_owner();
    retire();
    if (!current(route) || !job_->ticket.physically_finished()) return {};
    auto result = job_->ticket.take();
    const bool timely = Clock::now() < job_->deadline;
    release_finished();
    if (!timely || !result || result->outcome == Pool::Outcome::Expired) return {};
    return result->outcome == Pool::Outcome::Completed && result->answer
        ? std::move(result->answer) : std::optional{miss(Miss::Rejected)};
}
void Owner::release_finished() {
    if (!job_ || !job_->ticket.physically_finished() || !physical_.retire(job_->physical))
        throw std::logic_error("private lookup released nonterminal or stale physical debt");
    if (closed_ && job_->capacity) {
        if (closed_capacity_receipt_) throw std::logic_error("multiple retired jobs for a closed SQLite owner");
        closed_capacity_receipt_=job_->route;
    }
    job_.reset();
}
nvm::ReactorWakeup::Watch Owner::physical_watch() const {
    require_owner();
    return physical_.watch();
}
std::optional<Route> Owner::take_physical_ready() {
    require_owner();
    if (closed_capacity_receipt_) return std::exchange(closed_capacity_receipt_,{});
    std::array<nvm::ReactorWakeup::Key,1> events{};
    const auto batch=physical_.drain(events);
    if (!batch.count) return {};
    if (!job_ || job_->physical!=events[0] || !job_->ticket.physically_finished())
        throw std::logic_error("private lookup got an inexact physical terminal notification");
    const auto route=job_->route;
    // A revoked job repays only the physical slot here. A successful job
    // stays available for the canonical exact-route take(deadline) check.
    retire();
    if (closed_capacity_receipt_) return std::exchange(closed_capacity_receipt_,{});
    return route;
}
void Owner::close() {
    require_owner();
    closed_ = true;
    if (job_) (void)cancel(job_->route);
}
bool Owner::occupied() {
    require_owner();
    retire();
    return job_.has_value();
}
} // namespace neura::server::private_lookup
