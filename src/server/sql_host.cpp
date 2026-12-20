#include "server/sql_host.hpp"

#include "nvm/providers.hpp"
#include "server/sql_channel.hpp"

#ifdef NEURA_HAS_SQL
#include "sql/sql_engine.hpp"
#include "sql/sql_providers.hpp"
#endif

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace neura::server {

bool is_sql_call(std::span<const std::uint8_t> body) {
    return body.size() >= 8 && body[4] == worker::sql_call_operation && body[5] == 0 && body[6] == 0 && body[7] == 0;
}

#ifdef NEURA_HAS_SQL

namespace {

// The bound on one value of a server pool: what one page of rows may hold
// (page_bytes) and what one frame of the worker channel carries after its
// header (worker_wire.hpp), whichever is less: 1,000,000 bytes with the
// defaults. A longer value could never reach the worker, so it is not built.
std::size_t server_value_bytes(const sql::PoolConfig& pool) {
    return std::min({pool.page_bytes, worker::default_frame_bytes - worker::frame_header_bytes,
                     sql::max_max_value_bytes});
}

nvm::SqlAnswer no_pools() {
    return {nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::capability_denied, {}, {}}),
            "the host has no SQL pools"};
}

nvm::SqlAnswer answer_too_large() {
    return {nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::too_large, {}, {}}),
            "the answer exceeds the channel's 1 MiB frame; read fewer rows at a time"};
}

} // namespace

SqlHost::SqlHost(const std::vector<std::string>& pool_options, std::map<std::string, std::string, std::less<>>& config,
                 const std::filesystem::path& base) {
    std::map<std::string, sql::PoolConfig, std::less<>> pools;
    std::string problems;
    for (const auto& option : pool_options) {
        try {
            auto pool = sql::parse_pool_option(option);
            auto& entry = pools[pool.name];
            entry.name = pool.name;
            entry.url = pool.url;
        } catch (const std::exception& error) {
            problems += std::string("\n  ") + error.what();
        }
    }
    std::optional<std::uint64_t> memory_bytes;
    for (auto it = config.begin(); it != config.end();) {
        if (!it->first.starts_with("sql.")) {
            ++it;
            continue;
        }
        try {
            // The one setting of the process rather than of a pool.
            if (it->first == "sql.memory_bytes") memory_bytes = sql::parse_memory_bytes(it->first, it->second);
            else sql::apply_pool_setting(pools, std::string_view(it->first).substr(4), it->second, base);
        } catch (const std::exception& error) {
            problems += std::string("\n  ") + error.what();
        }
        it = config.erase(it);
    }
    std::vector<sql::PoolConfig> list;
    for (auto& [name, pool] : pools) {
        if (pool.url.empty()) {
            problems += "\n  pool " + name + " has settings but no url (sql." + name + ".url or --sql-pool)";
            continue;
        }
        // A value the worker cannot be sent is not built: one string or
        // blob, and one statement's text, is bounded by what one page and
        // one frame of the worker channel carry.
        pool.max_value_bytes = server_value_bytes(pool);
        list.push_back(std::move(pool));
    }
    if (problems.empty()) {
        try {
            if (memory_bytes) sql::set_memory_bytes(*memory_bytes);
            engine_ = std::make_unique<sql::Engine>(std::move(list));
        } catch (const std::exception& error) {
            problems += std::string("\n  ") + error.what();
        }
    }
    if (!problems.empty()) throw std::runtime_error("invalid SQL configuration:" + problems);
}

SqlHost::~SqlHost() = default;

bool SqlHost::enabled() const { return engine_ && !engine_->empty(); }

std::optional<std::string> SqlHost::prepare(bool apply_all, std::vector<std::string>& messages) {
    if (!engine_) return std::nullopt;
    // Check every pool before opening any of them. A digest mismatch on
    // one pool must not apply on-start migrations to a different pool.
    const auto pools = engine_->pools();
    std::vector<std::vector<sql::Migration>> snapshots(pools.size());
    for (std::size_t i = 0; i < pools.size(); ++i) {
        const auto& config = pools[i]->config();
        auto& migrations = snapshots[i];
        if (config.migrations) {
            if (const auto problem = sql::read_migrations(*config.migrations, migrations))
                return "error[E1044]: " + *problem;
        }
        if (config.migrations_sha256 &&
            *config.migrations_sha256 != sql::migration_digest(migrations, sql::is_sqlite_url(config.url)))
            return "pool " + config.name + ": provider or migrations differ from the schema checked at build time";
    }
    for (std::size_t i = 0; i < pools.size(); ++i) {
        auto* pool = pools[i];
        const auto& config = pool->config();
        const auto& migrations = snapshots[i];
        if (const auto status = pool->check(); !status.ok()) {
            return "pool " + config.name + " (" + config.redacted_url() + "): " + status.detail;
        }
        if (!config.migrations) continue;
        const bool apply = apply_all || config.migrate == sql::MigrateMode::OnStart;
        sql::MigrationReport report;
        if (const auto status = sql::migrate(*pool, migrations, apply, report); !status.ok()) {
            return "pool " + config.name + ": " + status.detail;
        }
        for (const auto& file : report.applied) messages.push_back("pool " + config.name + ": applied " + file);
        if (!report.pending.empty()) {
            std::string list;
            for (const auto& file : report.pending) list += (list.empty() ? "" : ", ") + file;
            return "pool " + config.name + " has pending migrations (" + list +
                   "); apply them with `neura-server-host migrate` or set sql." + config.name + ".migrate=on_start";
        }
    }
    return std::nullopt;
}

std::shared_ptr<sql::Session> SqlHost::session(std::chrono::steady_clock::time_point deadline, bool read_only) {
    if (!enabled()) return nullptr;
    return std::make_shared<sql::Session>(*engine_, deadline, read_only);
}

nvm::SqlAnswer SqlHost::call(sql::Session* session, nvm::SqlOperation operation,
                             const std::vector<nvm::HostValue>& arguments) {
    if (!session) return no_pools();
    auto answer = session->call(operation, arguments);
    if (!worker::sql_return_fits(answer)) return answer_too_large();
    return answer;
}

std::vector<std::uint8_t> SqlHost::answer(sql::Session* session, std::span<const std::uint8_t> body) {
    const auto call = worker::decode_sql_call(body);
    std::uint32_t number = 0;
    if (body.size() >= 4) number = body[0] | (body[1] << 8) | (body[2] << 16) | (static_cast<std::uint32_t>(body[3]) << 24);
    nvm::SqlAnswer answer;
    if (!call) {
        answer = {nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::invalid_input, {}, {}}),
                  "malformed SQL call"};
    } else if (!session) {
        answer = no_pools();
    } else {
        answer = session->call(call->operation, call->arguments);
    }
    auto encoded = worker::encode_sql_return(number, answer);
    if (encoded.size() + worker::frame_header_bytes > worker::default_frame_bytes) {
        encoded = worker::encode_sql_return(number, answer_too_large());
    }
    return encoded;
}

#else

} // namespace neura::server

namespace neura::sql {
class Engine {};
class Session {};
} // namespace neura::sql

namespace neura::server {

SqlHost::SqlHost(const std::vector<std::string>& pool_options, std::map<std::string, std::string, std::less<>>& config,
                 const std::filesystem::path&) {
    bool any = !pool_options.empty();
    for (auto it = config.begin(); it != config.end();) {
        if (it->first.starts_with("sql.")) {
            any = true;
            it = config.erase(it);
        } else {
            ++it;
        }
    }
    if (any) throw std::runtime_error("this build has no SQL providers (NEURA_ENABLE_SQL is off)");
}

SqlHost::~SqlHost() = default;
bool SqlHost::enabled() const { return false; }
std::optional<std::string> SqlHost::prepare(bool, std::vector<std::string>&) { return std::nullopt; }
std::shared_ptr<sql::Session> SqlHost::session(std::chrono::steady_clock::time_point, bool) { return nullptr; }

nvm::SqlAnswer SqlHost::call(sql::Session*, nvm::SqlOperation, const std::vector<nvm::HostValue>&) {
    return {nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::capability_denied, {}, {}}),
            "the host has no SQL pools"};
}

std::vector<std::uint8_t> SqlHost::answer(sql::Session*, std::span<const std::uint8_t> body) {
    std::uint32_t number = 0;
    if (body.size() >= 4) number = body[0] | (body[1] << 8) | (body[2] << 16) | (static_cast<std::uint32_t>(body[3]) << 24);
    return worker::encode_sql_return(
        number, {nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::capability_denied, {}, {}}),
                 "the host has no SQL pools"});
}

#endif

} // namespace neura::server
