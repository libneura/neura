#include "server/private_sqlite_lookup.hpp"
#include "util/sha256.hpp"

#include <sqlite3.h>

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
void Owner::retire() {
    if (!job_) return;
    if (!job_->revoked && Clock::now() >= job_->deadline) {
        job_->revoked = true;
        job_->ticket.cancel();
    }
    if (job_->revoked && job_->ticket.physically_finished()) job_.reset();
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
    auto result = pool_.submit(work_, {key, bytes_, {}}, deadline);
    if (!result.ticket) return result.status == Pool::Admission::Expired ? Admission::Expired : Admission::Closed;
    job_.emplace(Owned{route, deadline, std::move(*result.ticket)});
    return Admission::Accepted;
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
    job_.reset();
    if (!timely || !result || result->outcome == Pool::Outcome::Expired) return {};
    return result->outcome == Pool::Outcome::Completed && result->answer
        ? std::move(result->answer) : std::optional{miss(Miss::Rejected)};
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
