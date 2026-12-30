#include "server/sessions.hpp"

#include "nvm/providers.hpp"
#include "platform/file.hpp"
#include "platform/text.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <mutex>
#include <stdexcept>

#ifdef NEURA_HAS_SQL
#include "sql/sql_providers.hpp"
#include <sqlite3.h>
#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <arpa/inet.h>
#endif
#endif

namespace neura::server {
namespace {

using Operation = nvm::SessionOperation;
namespace error = nvm::host_error;

constexpr std::string_view secure_cookie = "__Host-neura_session";
constexpr std::string_view local_cookie = "neura_session_dev";
constexpr std::size_t min_static_token_bytes = 16;

std::string_view trim(std::string_view s) {
    while (s.starts_with(' ') || s.starts_with('\t')) s.remove_prefix(1);
    while (s.ends_with(' ') || s.ends_with('\t')) s.remove_suffix(1);
    return s;
}

// HTTP/2 can split a cookie field across several header pairs. Count all
// occurrences, including empty ones, so an ambiguous token fails closed.
struct Field {
    std::string_view value;
    std::size_t count = 0;
    void add(std::string_view text) {
        value = text;
        ++count;
    }
};

Field header(const nvm::ServerRequestView& request, std::string_view name) {
    Field found;
    for (const auto& [key, value] : request.headers)
        if (key == name) found.add(value);
    return found;
}

template<class Visit>
void cookies(std::string_view text, Visit visit) {
    while (!text.empty()) {
        const auto end = text.find(';');
        const auto part = trim(text.substr(0, end));
        const auto split = part.find('=');
        visit(trim(part.substr(0, split)), split == part.npos ? std::string_view{} : part.substr(split + 1), part);
        if (end == text.npos) break;
        text.remove_prefix(end + 1);
    }
}

Field cookie(const nvm::ServerRequestView& request, std::string_view name) {
    Field found;
    for (const auto& [key, value] : request.headers) {
        if (key != "cookie") continue;
        cookies(value, [&](auto field, auto token, auto) {
            if (field == name) found.add(token);
        });
    }
    return found;
}

bool valid_identity(std::string_view value) {
    return !value.empty() && value.size() <= nvm::max_session_text && platform::is_valid_utf8(value) &&
           std::ranges::none_of(value, [](unsigned char c) { return c < 32 || c == 127; });
}

bool matches(std::string_view given, std::string_view expected) {
    if (given.empty() || expected.empty()) return false;
    // Compare fixed-size digests of both sides, whatever their lengths, so
    // neither the configured credential's length nor any prefix of it
    // influences the number of bytes examined.
    const auto a = util::sha256_hex(given);
    const auto b = util::sha256_hex(expected);
    unsigned difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) difference |= static_cast<unsigned>(a[i] ^ b[i]);
    return difference == 0;
}

#ifdef NEURA_HAS_SQL
bool same_origin(const nvm::ServerRequestView& request, std::string_view origin, bool secure, bool action) {
    const auto host = header(request, "host");
    const auto source = header(request, "origin");
    const auto site = header(request, "sec-fetch-site");
    const auto version = header(request, "neura-version");
    if (origin.empty() || host.count != 1 ||
        origin != std::string(request.scheme) + "://" + std::string(host.value)) return false;
    if (!secure && request.peer != "127.0.0.1" && request.peer != "::1") return false;
    if (site.count && (site.count != 1 || site.value != "same-origin")) return false;
    if (source.count && (source.count != 1 || source.value != origin)) return false;
    return !action || (source.count == 1 && version.count == 1 && !version.value.empty());
}
#endif

// The origin proof of a state-changing request that an ambient credential
// (the legacy neura_session cookie) authorizes: a browser sends that cookie
// on cross-site requests too. The same proof as the managed cookie's action
// path: one Origin among the expected ones, a same-origin Sec-Fetch-Site when
// present, and a Neura-Version header, which a cross-site form cannot set.
bool ambient_origin(const nvm::ServerRequestView& request, const std::vector<std::string>& expected) {
    const auto source = header(request, "origin");
    const auto site = header(request, "sec-fetch-site");
    const auto version = header(request, "neura-version");
    if (site.count && (site.count != 1 || site.value != "same-origin")) return false;
    if (source.count != 1 || version.count != 1 || version.value.empty()) return false;
    if (!expected.empty()) return std::ranges::find(expected, source.value) != expected.end();
    const auto host = header(request, "host");
    return host.count == 1 && source.value == std::string(request.scheme) + "://" + std::string(host.value);
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::uint32_t read32(std::span<const std::uint8_t> data) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(data[i]) << (8 * i);
    return value;
}

bool valid_origin(std::string_view origin, bool secure) {
    const std::string_view scheme = secure ? "https://" : "http://";
    if (!origin.starts_with(scheme)) return false;
    auto host = origin.substr(scheme.size());
    const auto colon = host.rfind(':');
    if (colon != host.npos && !host.ends_with(']')) {
        auto port = host.substr(colon + 1);
        int number = 0;
        const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), number);
        if (ec != std::errc{} || end != port.data() + port.size() || number < 1 || number > 65535) return false;
        host = host.substr(0, colon);
    }
    if (!secure) return host == "127.0.0.1" || host == "[::1]" || host == "localhost";
    if (host.starts_with('[') && host.ends_with(']'))
        return host.size() > 2 && host.substr(1, host.size() - 2).find_first_not_of("0123456789abcdef:") == host.npos;
    return !host.empty() && host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == host.npos;
}

// An entry of the `origin` setting: an HTTPS origin, or an HTTP one with any
// host name (a deployment behind a TLS proxy, or on a private network).
bool valid_site_origin(std::string_view origin) {
    if (origin.starts_with("https://")) return valid_origin(origin, true);
    return origin.starts_with("http://") && valid_origin("https://" + std::string(origin.substr(7)), true);
}

#ifdef NEURA_HAS_SQL

std::int64_t seconds_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// The listener supplies a numeric socket peer, never a forwarding header.
// Count mapped IPv4 as IPv4; rotating interface identifiers share one /64.
std::string peer_bucket(const std::string& origin, const std::string& peer) {
    unsigned char address[16]{};
    const auto* start = address;
    std::size_t size = 4;
    if (::inet_pton(AF_INET, peer.c_str(), address) != 1) {
        if (::inet_pton(AF_INET6, peer.substr(0, peer.find('%')).c_str(), address) != 1)
            throw std::runtime_error("invalid session peer");
        if (std::all_of(address, address + 10, [](auto b) { return b == 0; }) &&
            address[10] == 255 && address[11] == 255)
            start += 12;
        else
            size = 8;
    }
    return util::sha256_hex(origin + "\npeer\n" + std::string(reinterpret_cast<const char*>(start), size));
}

// A fixed SQL vocabulary in a separate host-owned database. No SQL text,
// parameter value or database error detail crosses the worker channel.
class Statement {
public:
    Statement(sqlite3* db, const char* text) {
        if (sqlite3_prepare_v2(db, text, -1, &stmt_, nullptr) != SQLITE_OK) failed();
    }
    ~Statement() { sqlite3_finalize(stmt_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void bind(int index, const std::string& value) {
        if (sqlite3_bind_text(stmt_, index, value.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK) failed();
    }
    void bind(int index, std::int64_t value) {
        if (sqlite3_bind_int64(stmt_, index, value) != SQLITE_OK) failed();
    }
    bool row() {
        const auto code = sqlite3_step(stmt_);
        if (code != SQLITE_DONE && code != SQLITE_ROW) failed();
        return code == SQLITE_ROW;
    }
    void execute() { if (row()) failed(); }
    std::int64_t number(int index) { return sqlite3_column_int64(stmt_, index); }
    std::string text(int index) {
        const auto* bytes = sqlite3_column_text(stmt_, index);
        if (!bytes) failed();
        return {reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(sqlite3_column_bytes(stmt_, index))};
    }

private:
    [[noreturn]] static void failed() { throw std::runtime_error("session storage operation failed"); }
    sqlite3_stmt* stmt_ = nullptr;
};

#endif

} // namespace

#ifdef NEURA_HAS_SQL

class SessionHost::Store {
public:
    explicit Store(const std::string& path) {
        if (!sql::bound_sqlite_memory()) throw std::runtime_error("cannot bound session storage memory");
        sqlite3* db = nullptr;
        const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW;
        const auto result = sqlite3_open_v2(path.c_str(), &db, flags, nullptr);
        database_.reset(db);
        if (result != SQLITE_OK) throw std::runtime_error("cannot open the session database");
        sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
        sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
        Statement(db, "CREATE TABLE IF NOT EXISTS sessions (digest TEXT PRIMARY KEY, policy TEXT NOT NULL, "
                      "principal TEXT NOT NULL, expires INTEGER NOT NULL, deadline INTEGER NOT NULL, "
                      "peer TEXT NOT NULL DEFAULT '') STRICT").execute();
        // Existing sessions have no recorded peer. Keep them live and charge
        // them against global capacity until their absolute deadline.
        bool has_peer = false;
        {
            Statement columns(db, "PRAGMA table_info(sessions)");
            while (columns.row()) if (columns.text(1) == "peer") has_peer = true;
        }
        if (!has_peer) Statement(db, "ALTER TABLE sessions ADD COLUMN peer TEXT NOT NULL DEFAULT ''").execute();
        Statement(db, "CREATE INDEX IF NOT EXISTS by_peer ON sessions(peer)").execute();
        Statement(db, "CREATE INDEX IF NOT EXISTS by_account ON sessions(policy,principal,expires)").execute();
        Statement(db, "CREATE INDEX IF NOT EXISTS expiry ON sessions(expires)").execute();
    }

    std::string validate(const std::string& digest, const std::string& policy) {
        std::lock_guard lock(mutex_);
        Statement lookup(database_.get(),
                         "SELECT principal FROM sessions WHERE digest=? AND policy=? AND expires>?3 AND deadline>?3");
        lookup.bind(1, digest);
        lookup.bind(2, policy);
        lookup.bind(3, seconds_now());
        return lookup.row() ? lookup.text(0) : "";
    }

    // Retire the presented token and issue its replacement in one transaction.
    // Only the winner of two overlapping renewals can consume the old token.
    int change(const SessionHost& settings, Operation op, const std::string& old, const std::string& policy,
               const std::string& identity, const std::string& peer, std::string& cookie) {
        std::lock_guard lock(mutex_);
        auto* db = database_.get();
        Statement(db, "BEGIN IMMEDIATE").execute();
        struct Rollback {
            sqlite3* db;
            ~Rollback() { if (!sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
        } transaction{db};
        const auto now = seconds_now();
        auto deadline = now + settings.lifetime_;
        std::string bucket;
        if (op == Operation::Renew) {
            Statement previous(db, "SELECT deadline,peer FROM sessions WHERE digest=? AND expires>? AND policy=? AND principal=?");
            previous.bind(1, old);
            previous.bind(2, now);
            previous.bind(3, policy);
            previous.bind(4, identity);
            if (!previous.row()) return 401;
            bucket = previous.text(1);
            deadline = std::min(deadline, previous.number(0));
            if (deadline <= now) return 401;
        }
        bool replaced = false;
        if (!old.empty()) {
            Statement remove(db, "DELETE FROM sessions WHERE digest=?");
            remove.bind(1, old);
            remove.execute();
            replaced = sqlite3_changes(db) != 0;
        }
        const auto age = op == Operation::Logout ? 0 : std::min(settings.ttl_, deadline - now);
        std::string token;
        if (op != Operation::Logout) {
            Statement expire(db, "DELETE FROM sessions WHERE expires<=?");
            expire.bind(1, now);
            expire.execute();
            // One principal holds at most per_principal sessions: its oldest
            // (earliest expiry) make room, so an account that never sends its
            // cookie back cannot fill the table for everyone else.
            Statement held(db, "SELECT count(*) FROM sessions WHERE policy=? AND principal=?");
            held.bind(1, policy);
            held.bind(2, identity);
            if (!held.row()) return 503;
            auto excess = held.number(0) - static_cast<std::int64_t>(settings.per_principal_) + 1;
            Statement count(db, "SELECT count(*) FROM sessions");
            if (!count.row()) return 503;
            const auto capacity = static_cast<std::int64_t>(settings.capacity_);
            // Reserve the last tenth for principals without a session. A
            // repeat login under pressure replaces one of its own instead.
            if (!replaced && held.number(0) > 0 && count.number(0) >= capacity - capacity / 10 && excess < 1)
                excess = 1;
            if (excess > 0) {
                Statement evict(db, "DELETE FROM sessions WHERE digest IN (SELECT digest FROM sessions "
                                    "WHERE policy=? AND principal=? ORDER BY expires, rowid LIMIT ?)");
                evict.bind(1, policy);
                evict.bind(2, identity);
                evict.bind(3, excess);
                evict.execute();
            }
            if (count.number(0) - std::max<std::int64_t>(0, excess) >= capacity) return 503;
            if (op != Operation::Renew) {
                bucket = peer_bucket(settings.origin_, peer);
                Statement used(db, "SELECT count(*) FROM sessions WHERE peer=?");
                used.bind(1, bucket);
                if (!used.row() || used.number(0) >= static_cast<std::int64_t>(settings.per_peer_)) return 503;
            }
            token = platform::unique_name("") + platform::unique_name("");
            Statement insert(db, "INSERT INTO sessions(digest,policy,principal,expires,deadline,peer) VALUES(?,?,?,?,?,?)");
            insert.bind(1, util::sha256_hex(settings.origin_ + "\n" + token));
            insert.bind(2, policy);
            insert.bind(3, identity);
            insert.bind(4, now + age);
            insert.bind(5, deadline);
            insert.bind(6, bucket);
            insert.execute();
        }
        Statement(db, "COMMIT").execute();
        cookie = std::string(settings.secure_ ? secure_cookie : local_cookie) + "=" + token +
                 "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" + std::to_string(age);
        if (settings.secure_) cookie += "; Secure";
        return 0;
    }

private:
    std::mutex mutex_;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database_{nullptr, sqlite3_close};
};

#else

class SessionHost::Store {};

#endif

SessionHost::SessionHost(const Config& config, const std::filesystem::path& base, bool open_store) : config_(config) {
    // A static token is compared as presented, with no attempt limit: a
    // short one could be guessed (ServerHost.md, static credentials).
    for (const auto& [key, value] : config)
        if (key.starts_with("auth.") && key.ends_with(".token") && value.size() < min_static_token_bytes)
            throw std::runtime_error(key + " must be at least " + std::to_string(min_static_token_bytes) +
                                     " bytes long");
    // `origin`: the deployment's own origins, comma-separated. The host
    // answers only requests whose Host names one of them (ServerHost.md).
    if (const auto site = config.find("origin"); site != config.end()) {
        std::string_view rest = site->second;
        while (true) {
            const auto comma = rest.find(',');
            const auto entry = trim(rest.substr(0, comma));
            if (!valid_site_origin(entry))
                throw std::runtime_error("origin must list HTTP or HTTPS origins (scheme://host[:port]), "
                                         "separated by commas");
            origins_.emplace_back(entry);
            hosts_.push_back(lower(entry.substr(entry.find("://") + 3)));
            if (comma == rest.npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    const auto origin = config.find("sessions.origin");
    if (origin == config.end()) {
        for (const auto& [key, value] : config)
            if (key.starts_with("sessions.")) throw std::runtime_error("session settings require sessions.origin");
        return;
    }
#ifdef NEURA_HAS_SQL
    origin_ = origin->second;
    secure_ = origin_.starts_with("https://");
    if (!valid_origin(origin_, secure_))
        throw std::runtime_error("sessions.origin requires an HTTPS origin or a loopback HTTP origin");
    if (!origins_.empty() && std::ranges::find(origins_, origin_) == origins_.end())
        throw std::runtime_error("sessions.origin must be one of the origins in origin");
    std::string path = ":memory:";
    for (const auto& [key, value] : config) {
        if (!key.starts_with("sessions.") || key == "sessions.origin") continue;
        if (key == "sessions.directory") {
            auto directory = base / platform::path_from_utf8(value);
            while (directory.has_relative_path() && directory.filename().empty())
                directory = directory.parent_path();
            std::error_code error;
            if (value.empty() || value.find('\0') != value.npos ||
                (!platform::make_private_directory(directory, error) &&
                 !platform::is_private_directory(directory, error)))
                throw std::runtime_error("sessions.directory must be a private directory");
            // SQLite's NOFOLLOW checks every component. Resolve aliases in
            // the parent (for example /var on macOS), but keep the private
            // directory and the database file subject to that check.
            const auto parent = std::filesystem::canonical(directory.parent_path(), error);
            if (error) throw std::runtime_error("cannot resolve parent of sessions.directory");
            path = platform::native_utf8_path(parent / directory.filename() / "sessions.sqlite3");
            continue;
        }
        std::int64_t number = 0;
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number);
        if (ec != std::errc{} || end != value.data() + value.size() || number < 1 || number > 31536000)
            throw std::runtime_error("invalid numeric session setting " + key);
        if (key == "sessions.ttl") ttl_ = number;
        else if (key == "sessions.lifetime") lifetime_ = number;
        else if (key == "sessions.capacity" && number <= 1000000) capacity_ = static_cast<std::size_t>(number);
        else if (key == "sessions.per_principal" && number <= 1000000) per_principal_ = static_cast<std::size_t>(number);
        else if (key == "sessions.per_peer" && number <= 1000000) per_peer_ = static_cast<std::size_t>(number);
        else throw std::runtime_error("unknown or out-of-range session setting " + key);
    }
    if (!per_peer_) per_peer_ = std::min<std::size_t>(256, (capacity_ + 3) / 4);
    if (open_store) store_ = std::make_unique<Store>(path);
#else
    (void)base;
    (void)open_store;
    throw std::runtime_error("sessions.origin requires a build with SQLite");
#endif
}

SessionHost::~SessionHost() = default;

SessionHost::Request::Request(SessionHost& host, const nvm::ServerRequestView& request)
    : host_(host), request_(request) {}

bool SessionHost::allowed_host(std::string_view host) const {
    if (hosts_.empty()) return true;
    return std::ranges::find(hosts_, lower(host)) != hosts_.end();
}

bool SessionHost::static_token(std::string_view value) const {
    // Every configured token is compared, so the time taken does not tell
    // which one (if any) matched.
    bool found = false;
    for (const auto& [key, token] : config_)
        if (key.starts_with("auth.") && key.ends_with(".token") && matches(value, token)) found = true;
    return found;
}

nvm::ServerRequest SessionHost::assignment(const nvm::ServerRequestView& request) const {
    bool needs_filter = false;
    for (const auto& [name, value] : request.headers) {
        if (name == "cookie" || name == "authorization") {
            needs_filter = true;
            break;
        }
    }
    auto assigned = request.copy();
    if (!needs_filter) return assigned;
    for (auto& [name, value] : assigned.headers) {
        if (name != "cookie") continue;
        std::string kept;
        cookies(value, [&](auto key, auto token, auto part) {
            if (key == secure_cookie || key == local_cookie) return;
            // A legacy cookie that carries a configured static token.
            if (key == "neura_session" && static_token(token)) return;
            if (!kept.empty()) kept += "; ";
            kept += part;
        });
        value = std::move(kept);
    }
    // A Bearer credential that is a configured static token: the host has
    // what it needs to validate it; application code never sees it.
    std::erase_if(assigned.headers, [&](const auto& pair) {
        if (pair.first == "cookie") return pair.second.empty();
        return pair.first == "authorization" && pair.second.starts_with("Bearer ") &&
               static_token(std::string_view(pair.second).substr(7));
    });
    return assigned;
}

std::vector<std::uint8_t> SessionHost::Request::answer(std::span<const std::uint8_t> call) {
    std::vector<std::uint8_t> out(4);
    if (call.size() >= 4) std::copy_n(call.begin(), 4, out.begin());
    std::uint32_t code = error::invalid_input;
    std::string principal;
    if (call.size() >= 16) {
        const auto operation = static_cast<Operation>(read32(call.subspan(8)));
        const auto size = read32(call.subspan(12));
        call = call.subspan(16);
        if (size <= call.size()) {
            const std::string_view args(reinterpret_cast<const char*>(call.data()), call.size());
            code = answer(operation, args.substr(0, size), args.substr(size), principal);
        }
    }
    for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(code >> (8 * i)));
    if (code == 0) out.insert(out.end(), principal.begin(), principal.end());
    return out;
}

std::uint32_t SessionHost::Request::answer(Operation op, std::string_view policy, std::string_view identity,
                                           std::string& principal) {
    if (finished_ || request_.kind != nvm::ServerRequest::request || policy.size() > nvm::max_session_text ||
        identity.size() > nvm::max_session_text) return error::invalid_input;
    try {
        std::string result;
        const auto code = apply(op, policy, identity, result);
        if (code == 0) principal = std::move(result);
        return code;
    } catch (const std::runtime_error&) {
        return error::other;
    }
}

std::uint32_t SessionHost::Request::apply(Operation op, std::string_view policy, std::string_view identity,
                                          std::string& principal) {
    if (op != Operation::Validate) sensitive_ = true;
    const bool needs_policy = op == Operation::Login || op == Operation::Validate || op == Operation::BeginLogin;
    if (op < Operation::Validate || op > Operation::BeginLogin || pending_ ||
        needs_policy == policy.empty() || (op == Operation::Login) == identity.empty() ||
        policy.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != policy.npos ||
        (op == Operation::Login && !valid_identity(identity))) return error::invalid_input;

    const auto auth = header(request_, "authorization");
    const auto legacy = cookie(request_, "neura_session");
    const auto token = cookie(request_, host_.secure_ ? secure_cookie : local_cookie);
    if (token.count > 1 || auth.count > 1 || legacy.count > 1) return error::permission_denied;
    const bool action = request_.method != "GET" && request_.method != "HEAD";
    if (op == Operation::Validate) {
        checked_ = true;
        if (auth.count || legacy.count) {
            if (token.count || (auth.count && legacy.count)) return error::permission_denied;
            if (auth.count && !auth.value.starts_with("Bearer ")) return error::permission_denied;
            const auto prefix = "auth." + std::string(policy);
            const auto found = host_.config_.find(prefix + ".token");
            if (found == host_.config_.end() ||
                !matches(auth.count ? auth.value.substr(7) : legacy.value, found->second))
                return error::permission_denied;
            // The legacy cookie is an ambient credential: a state-changing
            // request it authorizes needs the managed cookie's origin proof.
            // A Bearer header is not ambient and needs none.
            if (legacy.count && action &&
                !ambient_origin(request_, !host_.origin_.empty() ? std::vector<std::string>{host_.origin_}
                                                                 : host_.origins_)) {
                forbidden_ = true;
                return error::permission_denied;
            }
            const auto user = host_.config_.find(prefix + ".principal");
            principal = user == host_.config_.end() ? std::string(policy) : user->second;
            return valid_identity(principal) ? 0 : error::permission_denied;
        }
    }
#ifdef NEURA_HAS_SQL
    if (!host_.store_) return error::permission_denied;
    if (!same_origin(request_, host_.origin_, host_.secure_, action)) {
        forbidden_ = true;
        return error::permission_denied;
    }
    if (token.count && token.value.size() == 64 && token.value.find_first_not_of("0123456789abcdef") == token.value.npos)
        digest_ = util::sha256_hex(host_.origin_ + "\n" + std::string(token.value));
    if (op == Operation::Validate) {
        if (digest_.empty()) return error::permission_denied;
        principal = host_.store_->validate(digest_, std::string(policy));
        if (!valid_identity(principal)) return error::permission_denied;
        policy_ = policy;
        identity_ = principal;
        return 0;
    }
    if (!action || (request_.method != "POST" && request_.method != "PUT" &&
                    request_.method != "PATCH" && request_.method != "DELETE")) {
        forbidden_ = true;
        return error::permission_denied;
    }
    if (op == Operation::BeginLogin) return 0;
    if (op == Operation::Login) {
        policy_ = policy;
        identity_ = identity;
    } else if (op == Operation::Renew && identity_.empty()) {
        return error::permission_denied;
    }
    pending_ = op;
    return 0;
#else
    return error::unsupported;
#endif
}

int SessionHost::Request::finish(std::uint32_t status, nvm::HeaderPairs& headers) {
    finished_ = true;
    if (forbidden_) return 403;
    if (!checked_ && !sensitive_) return 0;
    if (sensitive_) headers.emplace_back("Neura-Sensitive", "1");
    std::erase_if(headers, [](const auto& pair) {
        return std::ranges::equal(pair.first, std::string_view("cache-control"),
                                  [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; });
    });
    headers.emplace_back("Cache-Control", "private, no-store");
#ifdef NEURA_HAS_SQL
    if (pending_ && status >= 200 && status < 300) {
        std::string cookie;
        try {
            const auto code = host_.store_->change(host_, *pending_, digest_, policy_, identity_,
                                                   std::string(request_.peer), cookie);
            if (code) return code;
        } catch (const std::runtime_error&) {
            return 503;
        }
        headers.emplace_back("Set-Cookie", std::move(cookie));
        headers.emplace_back("Neura-Session", "changed");
    }
#else
    (void)status;
#endif
    return 0;
}

} // namespace neura::server
