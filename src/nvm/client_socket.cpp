#include "client_socket.hpp"
#include "platform/self.hpp"
#include "platform/socket.hpp"
#include "util/detached_thread.hpp"
#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace neura::nvm::provider::client_socket {
std::uint32_t error_code(int error) {
#ifdef _WIN32
    return host_error::from_wsa(error);
#else
    return host_error::from_errno(error);
#endif
}

namespace {
// Cancellations end a wait themselves. This is for a system on which a
// connection that is still being opened cannot be shut down.
constexpr int cancellation_interval = 50;
// The code of a socket call for an address family that this machine lacks.
#ifdef _WIN32
constexpr int family_unsupported = WSAEAFNOSUPPORT;
#else
constexpr int family_unsupported = EAFNOSUPPORT;
#endif
} // namespace

Cancellation::Cancellation() : owner_(platform::remembered_process_id()) {}

void Cancellation::request() {
    requested_.store(true);
    // A fork child has none of its parent's waits. It would end the parent's,
    // whose socket it shares, or find the mutex locked for good.
    if (owner_ != platform::remembered_process_id()) return;
    std::lock_guard lock(mutex_);
    if (wake_) wake_();
}

Cancellation::Wait::Wait(Cancellation* cancellation, std::function<void()> wake) : cancellation_(cancellation) {
    if (!cancellation_) return;
    std::lock_guard lock(cancellation_->mutex_);
    cancellation_->wake_ = std::move(wake);
}
Cancellation::Wait::~Wait() {
    if (!cancellation_) return;
    std::lock_guard lock(cancellation_->mutex_);
    cancellation_->wake_ = nullptr;
}

int wait(NativeSocket descriptor, short events, Clock::time_point deadline, std::uint32_t& error,
         Cancellation* cancellation) {
    int ready = 0;
    {
        // Only while this thread polls: at any other time it could take the
        // shut connection for the end of the peer's data.
        const Cancellation::Wait waiting(cancellation, [descriptor] { platform::shutdown_socket(descriptor); });
        while (ready <= 0) {
            if (cancellation && cancellation->requested()) break;
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
            if (left <= 0) {
                error = host_error::timed_out;
                return 0;
            }
            const auto timeout =
                cancellation ? std::min(timeout_milliseconds(left), cancellation_interval) : timeout_milliseconds(left);
            platform::PollItem item{descriptor, events, 0};
            ready = platform::poll({&item, 1}, timeout);
            if (ready < 0 && !platform::last_socket_error().interrupted()) {
                error = error_code(platform::last_socket_error().code);
                return -1;
            }
        }
    }
    if (cancellation && cancellation->requested()) {
        error = host_error::cancelled;
        return -1;
    }
    return ready;
}

namespace {
bool prepare_socket(NativeSocket descriptor) {
    if (!platform::set_no_inherit(descriptor) || !platform::set_nonblocking(descriptor)) return false;
#ifdef SO_NOSIGPIPE
    int one = 1;
    return ::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) == 0;
#else
    return true;
#endif
}

struct NumericAddress {
    addrinfo info{};
    sockaddr_storage storage{};
};

// An IPv6 zone: a decimal index, or on POSIX an interface name.
bool zone_index(const std::string& zone, std::uint32_t& index) {
    if (zone.empty()) return false;
    if (zone.find_first_not_of("0123456789") == std::string::npos) {
        if (zone.size() > 10) return false;
        const auto value = std::stoull(zone);
        if (value > 0xffffffffULL) return false;
        index = static_cast<std::uint32_t>(value);
        return true;
    }
#ifdef _WIN32
    return false;
#else
    index = ::if_nametoindex(zone.c_str());
    return index != 0;
#endif
}

// Numeric hosts are parsed here, never by getaddrinfo, so that no part of a
// caller's deadline is spent in the system resolver on them.
bool numeric_address(NumericAddress& address, const char* host, std::int32_t port) {
    auto* v4 = reinterpret_cast<sockaddr_in*>(&address.storage);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&address.storage);
    const std::string text(host);
    if (padded_ipv4(text)) return false;
    const auto percent = text.find('%');
    if (percent != std::string::npos) {
        std::uint32_t scope = 0;
        if (strict_inet_pton(AF_INET6, text.substr(0, percent).c_str(), &v6->sin6_addr) != 1 ||
            !zone_index(text.substr(percent + 1), scope))
            return false;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(static_cast<std::uint16_t>(port));
        v6->sin6_scope_id = scope;
        address.info.ai_family = AF_INET6;
        address.info.ai_addrlen = sizeof(sockaddr_in6);
    } else if (strict_inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(static_cast<std::uint16_t>(port));
        address.info.ai_family = AF_INET;
        address.info.ai_addrlen = sizeof(sockaddr_in);
    } else if (strict_inet_pton(AF_INET6, host, &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(static_cast<std::uint16_t>(port));
        address.info.ai_family = AF_INET6;
        address.info.ai_addrlen = sizeof(sockaddr_in6);
    } else {
        return false;
    }
    address.info.ai_socktype = SOCK_STREAM;
    address.info.ai_addr = reinterpret_cast<sockaddr*>(&address.storage);
    return true;
}

#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
struct Resolution {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    int error = 0;
    addrinfo* addresses = nullptr;
    ~Resolution() {
        if (addresses) ::freeaddrinfo(addresses);
    }
};

struct ResolverPool {
    std::mutex mutex;
    std::condition_variable available;
    unsigned active = 0;

    void release() {
        {
            std::lock_guard lock(mutex);
            --active;
        }
        available.notify_one();
    }
};

constinit std::atomic<ResolverPool*> current_pool{nullptr};
#ifndef _WIN32
static_assert(decltype(current_pool)::is_always_lock_free);
void reset_resolver_in_child() {
    // Parent-owned synchronization state belongs to vanished threads.
    // A child allocates a fresh pool on its first named lookup.
    current_pool.store(nullptr, std::memory_order_relaxed);
}
const int resolver_atfork_status = ::pthread_atfork(nullptr, nullptr, reset_resolver_in_child);
#endif

ResolverPool* resolver_pool() {
#ifndef _WIN32
    if (resolver_atfork_status != 0) return nullptr;
#endif
    auto* pool = current_pool.load();
    if (pool) return pool;
    auto replacement = std::make_unique<ResolverPool>();
    if (current_pool.compare_exchange_strong(pool, replacement.get())) return replacement.release();
    return pool;
}

std::shared_ptr<Resolution> resolve(const std::string& host, std::int32_t port, Clock::time_point deadline,
                                    std::uint32_t& error, Cancellation* cancellation) {
    constexpr unsigned max_jobs = 4;
    auto* pool = resolver_pool();
    if (!pool) {
        error = host_error::other;
        return {};
    }
    // Allocate before claiming a slot, and keep the result alive independently
    // from the caller when the platform resolver cannot be interrupted.
    auto resolution = std::make_shared<Resolution>();
    const auto dns_deadline = std::min(deadline, Clock::now() + std::chrono::seconds(30));
    // A saturated pool queues callers under their own deadline. Numeric
    // addresses and localhost bypass the pool entirely.
    std::optional<Cancellation::Wait> waiting;
    waiting.emplace(cancellation, [pool] {
        { std::lock_guard lock(pool->mutex); }
        pool->available.notify_all();
    });
    std::unique_lock slot_lock(pool->mutex);
    for (;;) {
        if (cancellation && cancellation->requested()) {
            error = host_error::cancelled;
            return {};
        }
        if (Clock::now() >= dns_deadline) {
            error = host_error::timed_out;
            return {};
        }
        if (pool->active < max_jobs) {
            ++pool->active;
            break;
        }
        pool->available.wait_until(slot_lock, std::min(dns_deadline, Clock::now() + std::chrono::milliseconds(cancellation_interval)));
    }
    slot_lock.unlock();
    waiting.reset();
    try {
        util::start_detached([resolution, pool, host, service = std::to_string(port)] {
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* found = nullptr;
            const auto result = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &found);
            // Before the answer, so that whoever has it finds the slot free.
            pool->release();
            {
                std::lock_guard lock(resolution->mutex);
                resolution->addresses = found;
                resolution->error = result;
                resolution->done = true;
            }
            resolution->ready.notify_one();
        });
    } catch (...) {
        pool->release();
        error = host_error::other;
        return {};
    }
    waiting.emplace(cancellation, [found = resolution.get()] {
        { std::lock_guard lock(found->mutex); }
        found->ready.notify_all();
    });
    std::unique_lock lock(resolution->mutex);
    while (!resolution->done) {
        if (cancellation && cancellation->requested()) {
            error = host_error::cancelled;
            return {};
        }
        if (Clock::now() >= dns_deadline) {
            error = host_error::timed_out;
            return {};
        }
        resolution->ready.wait_until(lock, std::min(dns_deadline, Clock::now() + std::chrono::milliseconds(cancellation_interval)));
    }
    if (cancellation && cancellation->requested()) {
        error = host_error::cancelled;
        return {};
    }
    if (Clock::now() >= dns_deadline) {
        error = host_error::timed_out;
        return {};
    }
    if (resolution->error != 0) {
        error = host_error::not_found;
        return {};
    }
    return resolution;
}
#endif
}

struct NumericHost::Addresses {
    Addresses(const std::string& of_host, std::int32_t of_port) : host(of_host), port(of_port) {}
    const std::string host;
    const std::int32_t port;
    NumericAddress address, local_v6;
};

NumericHost::NumericHost() noexcept = default;
NumericHost::NumericHost(NumericHost&&) noexcept = default;
NumericHost& NumericHost::operator=(NumericHost&&) noexcept = default;
NumericHost::~NumericHost() = default;

NumericHost::NumericHost(const std::string& host, std::int32_t port) {
    auto found = std::make_unique<Addresses>(host, port);
    if (host == "localhost") {
        numeric_address(found->address, "127.0.0.1", port);
        numeric_address(found->local_v6, "::1", port);
        found->address.info.ai_next = &found->local_v6.info;
    } else if (!numeric_address(found->address, host.c_str(), port)) {
        return;
    }
    addresses_ = std::move(found);
}

bool NumericHost::is_of(const std::string& host, std::int32_t port) const {
    return addresses_ && addresses_->host == host && addresses_->port == port;
}

Candidates::Candidates(AddressFilter allowed_address, NumericHost numeric)
    : allowed_address_(std::move(allowed_address)), numeric_(std::move(numeric)),
      next_(numeric_ ? &numeric_.addresses_->address.info : nullptr) {}
Candidates::~Candidates() { close(); }

void Candidates::resolved(const addrinfo* addresses) { next_ = addresses; }

Candidates::Step Candidates::attempt() {
    const auto* entry = std::exchange(next_, next_->ai_next);
    if (allowed_address_) {
        const void* address = nullptr;
        if (entry->ai_family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in)) {
            address = &reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr;
        } else if (entry->ai_family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6)) {
            address = &reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr;
        }
        if (!address || !allowed_address_(entry->ai_family, static_cast<const unsigned char*>(address))) {
            rejected_address_ = true;
            return Step::Failed;
        }
        allowed_candidate_ = true;
    }
#ifdef __linux__
    constexpr int kind = SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC; // All that prepare_socket() would set.
#else
    constexpr int kind = SOCK_STREAM;
#endif
    descriptor_ = ::socket(entry->ai_family, kind, 0);
    if (descriptor_ == invalid_native_socket) {
        // A family that this machine lacks must not hide why another address failed.
        const auto code = platform::last_socket_error().code;
        if (!attempted_ || code != family_unsupported) error_ = error_code(code);
        return Step::Failed;
    }
    attempted_ = true;
    if (kind == SOCK_STREAM && !prepare_socket(descriptor_)) return failed(error_code(platform::last_socket_error().code));
    if (::connect(descriptor_, entry->ai_addr, static_cast<int>(entry->ai_addrlen)) == 0) return Step::Connected;
    const auto problem = platform::last_socket_error();
    if (problem.would_block()) return Step::Waiting;
    return failed(error_code(problem.code));
}

Candidates::Step Candidates::settle() {
    int pending_error = 0;
#ifdef _WIN32
    int length = sizeof pending_error;
    auto* result = reinterpret_cast<char*>(&pending_error);
#else
    socklen_t length = sizeof pending_error;
    auto* result = &pending_error;
#endif
    if (::getsockopt(descriptor_, SOL_SOCKET, SO_ERROR, result, &length) == 0 && pending_error == 0)
        return Step::Connected;
    return failed(error_code(pending_error ? pending_error : platform::last_socket_error().code));
}

Candidates::Step Candidates::failed(std::uint32_t error) {
    close();
    error_ = error;
    // The time is over for the other addresses too.
    if (error == host_error::timed_out || error == host_error::cancelled) next_ = nullptr;
    return Step::Failed;
}

std::uint32_t Candidates::error() const {
    if (rejected_address_ && !allowed_candidate_ && error_ == host_error::connection_refused)
        return host_error::permission_denied;
    return error_;
}

NativeSocket Candidates::release() { return std::exchange(descriptor_, invalid_native_socket); }

void Candidates::close() {
    if (descriptor_ != invalid_native_socket) platform::close_socket(release());
}

NativeSocket connect(const std::string& host, std::int32_t port, Clock::time_point deadline, std::uint32_t& error,
                     Cancellation* cancellation, const AddressFilter& allowed_address) {
    if (const auto start = platform::ensure_sockets()) {
        error = error_code(start.value());
        return invalid_native_socket;
    }
    if (cancellation && cancellation->requested()) {
        error = host_error::cancelled;
        return invalid_native_socket;
    }
    if (Clock::now() >= deadline) {
        error = host_error::timed_out;
        return invalid_native_socket;
    }
    // Darwin's inet_pton accepts padded octets as decimal. Reject them
    // before the numeric fast path can bypass the resolver's checks.
    if (padded_ipv4(host)) {
        error = host_error::not_found;
        return invalid_native_socket;
    }
    NumericHost numeric(host, port);
#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
    std::shared_ptr<Resolution> resolution;
#endif
    if (!numeric) {
#ifdef NEURA_NUMERIC_ADDRESSES_ONLY
        // The fully static launcher must avoid libc NSS dependencies.
        error = host_error::unsupported;
        return invalid_native_socket;
#else
        // Text the library does not parse as an address is a name, never
        // an inet_aton shorthand (numeric_shorthand).
        if (numeric_shorthand(host)) {
            error = host_error::not_found;
            return invalid_native_socket;
        }
        resolution = resolve(host, port, deadline, error, cancellation);
        if (!resolution) return invalid_native_socket;
#endif
    }
    Candidates candidates(allowed_address, std::move(numeric));
#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
    if (resolution) candidates.resolved(resolution->addresses);
#endif
    while (candidates.more()) {
        if (cancellation && cancellation->requested()) {
            error = host_error::cancelled;
            return invalid_native_socket;
        }
        if (Clock::now() >= deadline) {
            error = host_error::timed_out;
            return invalid_native_socket;
        }
        auto step = candidates.attempt();
        if (step == Candidates::Step::Waiting) {
            std::uint32_t failure = 0;
            const int ready = wait(candidates.descriptor(), platform::poll_out, deadline, failure, cancellation);
            step = ready > 0 ? candidates.settle() : candidates.failed(failure);
        }
        if (step == Candidates::Step::Connected) return candidates.release();
    }
    error = candidates.error();
    return invalid_native_socket;
}

} // namespace neura::nvm::provider::client_socket
