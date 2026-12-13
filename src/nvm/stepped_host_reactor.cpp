#include "stepped_host_reactor.hpp"

#ifdef __linux__
#include <algorithm>
#include <cerrno>
#include <climits>
#include <limits>
#include <system_error>
#include <fcntl.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace neura::nvm {
namespace {

using Id = std::uint64_t;
constexpr auto never = PendingOperation::no_deadline;
auto io_failure(const char* action) { return std::system_error(errno, std::generic_category(), action); }

struct NativeWatch {
    int descriptor = -1;
    PosixWait::Events events = PosixWait::Events::Read;
    std::shared_ptr<const void> lease;
};

std::optional<NativeWatch> native_watch(const WaitSource& source) {
    const auto* posix = std::get_if<PosixWait>(&source);
    if (!posix || posix->current_interest || posix->interest.descriptor < 0 ||
        posix->interest.descriptor > INT_MAX) return {};
    auto lease = posix->descriptor_lease.lock();
    if (!lease) return {};
    return NativeWatch{static_cast<int>(posix->interest.descriptor), posix->interest.events, std::move(lease)};
}

std::uint32_t epoll_mask(PosixWait::Events events) {
    switch (events) {
    case PosixWait::Events::Read: return EPOLLIN;
    case PosixWait::Events::Write: return EPOLLOUT;
    case PosixWait::Events::ReadWrite: return EPOLLIN | EPOLLOUT;
    }
    throw std::invalid_argument("invalid stepped readiness interest");
}

} // namespace

struct SteppedHostReactor::State {
    struct Registration {
        std::shared_ptr<Scope> scope;
        Id sequence;
        std::optional<NativeWatch> native;
        std::shared_ptr<ExternalSignal> external;
        std::optional<ReactorWakeup::Key> key;
        std::int64_t deadline = never;
        int kernel_fd = -1;
    };

    explicit State(std::uint32_t capacity)
        : capacity(capacity), mailbox(capacity), mailbox_watch(mailbox.watch()),
          events(static_cast<std::size_t>(capacity) + 1), keys(capacity) {
        fd = ::epoll_create1(EPOLL_CLOEXEC);
        if (fd < 0) throw io_failure("create stepped epoll");
        epoll_event signal{};
        signal.events = EPOLLIN;
        signal.data.u64 = 0;
        if (::epoll_ctl(fd, EPOLL_CTL_ADD, mailbox_watch.descriptor(), &signal) < 0) {
            const auto error = io_failure("register stepped wake mailbox");
            ::close(fd);
            throw error;
        }
    }
    ~State() {
        ::close(fd);
        mailbox.close();
        for (const auto& [id, watch] : watches) if (watch.kernel_fd >= 0) ::close(watch.kernel_fd);
    }
    int fd = -1;
    const std::uint32_t capacity;
    ReactorWakeup mailbox;
    ReactorWakeup::Watch mailbox_watch;
    SteadyTaskClock clock;
    std::vector<epoll_event> events;
    std::vector<ReactorWakeup::Key> keys;
    std::map<Id, std::shared_ptr<Scope>> scopes;
    std::map<Id, Registration> watches;
    std::map<ReactorWakeup::Key, Id> externals;
    std::set<std::pair<std::int64_t, Id>> deadlines, run_deadlines;
    std::set<Id> immediate;
    std::set<int> native_descriptors;
    Id next_scope = 0;
    Id next_registration = 0;
};

SteppedHostReactor::SteppedHostReactor(std::uint32_t capacity) : state_(std::make_unique<State>(capacity)) {}
SteppedHostReactor::~SteppedHostReactor() = default;

ReactorWakeup::Publish SteppedHostReactor::Wake::notify() const {
    signal_->signal();
    return publisher_.notify();
}

std::shared_ptr<SteppedHostReactor::Scope> SteppedHostReactor::open_scope() {
    auto& s = *state_;
    if (s.scopes.size() >= s.capacity || s.next_scope == std::numeric_limits<Id>::max()) return {};
    auto scope = std::shared_ptr<Scope>(new Scope(++s.next_scope));
    s.scopes.emplace(scope->id_, scope);
    return scope;
}

void SteppedHostReactor::set_scheduler_timer(const Scope& scope, std::optional<std::int64_t> deadline) {
    auto& s = *state_;
    const auto at = s.scopes.find(scope.id_);
    if (at == s.scopes.end() || at->second.get() != &scope) throw std::invalid_argument("foreign stepped scope");
    auto& active = *at->second;
    if (active.scheduler_timer_ == deadline) return;
    if (deadline) s.run_deadlines.emplace(*deadline, scope.id_);
    if (active.scheduler_timer_) s.run_deadlines.erase({*active.scheduler_timer_, scope.id_});
    active.scheduler_timer_ = deadline;
}

void SteppedHostReactor::close_scope(const Scope& scope) {
    auto& s = *state_;
    const auto at = s.scopes.find(scope.id_);
    if (at == s.scopes.end() || at->second.get() != &scope) return;
    auto owner = at->second;
    set_scheduler_timer(scope, {});
    while (!owner->registrations_.empty()) retire_active(*owner->registrations_.begin());
    s.scopes.erase(at);
}

std::optional<SteppedHostReactor::Attached> SteppedHostReactor::attach(const Scope& scope, Id sequence) {
    auto& s = *state_;
    const auto run = s.scopes.find(scope.id_);
    if (run == s.scopes.end() || run->second.get() != &scope || s.watches.size() >= s.capacity ||
        s.next_registration == std::numeric_limits<Id>::max()) return {};
    auto& pending = run->second->pending_;
    const auto entry = pending.entries_.find(sequence);
    if (entry == pending.entries_.end() || entry->second.reactor_generation || entry->second.answer ||
        entry->second.operation.wake_at || !pending.background_.empty()) return {};
    const auto& op = entry->second.operation;
    State::Registration registration{run->second, sequence, native_watch(op.wait_source), {}, {}, op.deadline};
    if (const auto* external = std::get_if<ExternalWait>(&op.wait_source)) registration.external = external->signal;
    if (!registration.native && !registration.external &&
        !(std::holds_alternative<std::monostate>(op.wait_source) && op.expire_without_attempt && op.deadline != never))
        return {};
    const auto id = ++s.next_registration;
    const auto inserted = s.watches.emplace(id, std::move(registration)).first;
    auto& watch = inserted->second;
    auto output = Attached{id, {}};
    try {
        run->second->registrations_.insert(id);
        if (op.deadline != never) s.deadlines.emplace(op.deadline, id);
        if (watch.native) {
            epoll_event event{};
            event.events = epoll_mask(watch.native->events);
            event.data.u64 = id;
            const int descriptor = watch.native->descriptor;
            const int flags = ::fcntl(descriptor, F_GETFL);
            if (flags < 0 || !(flags & O_NONBLOCK) || s.native_descriptors.contains(descriptor)) {
                retire_active(id);
                return {};
            }
            const int fd = ::fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
            if (fd < 0) { retire_active(id); return {}; }
            if (::epoll_ctl(s.fd, EPOLL_CTL_ADD, fd, &event) < 0) {
                ::close(fd);
                retire_active(id);
                return {};
            }
            watch.kernel_fd = fd;
            s.native_descriptors.insert(descriptor);
        } else if (watch.external) {
            auto publisher = s.mailbox.subscribe();
            if (!publisher) { retire_active(id); return {}; }
            watch.key = publisher->key();
            s.externals.emplace(*watch.key, id);
            output.wake = Wake(std::move(*publisher), watch.external);
        }
    } catch (...) {
        retire_active(id);
        throw;
    }
    entry->second.reactor_generation = id;
    return output;
}

void SteppedHostReactor::retire(Id generation) { retire_active(generation); }

void SteppedHostReactor::cancel(Id generation) {
    auto& s = *state_;
    const auto found = s.watches.find(generation);
    if (found == s.watches.end()) return;
    auto& watch = found->second;
    auto& pending = watch.scope->pending_;
    const auto entry = pending.entries_.find(watch.sequence);
    if (entry == pending.entries_.end() || entry->second.reactor_generation != generation) {
        retire_active(generation);
        return;
    }
    // Reserve the immediate notification before making cancellation visible.
    s.immediate.insert(generation);
    pending.cancel(watch.sequence);
    if (!entry->second.answer) s.immediate.erase(generation);
}

void SteppedHostReactor::retire_active(Id generation) {
    auto& s = *state_;
    const auto at = s.watches.find(generation);
    if (at == s.watches.end()) return;
    auto& watch = at->second;
    if (watch.kernel_fd >= 0) {
        int removed;
        do { removed = ::epoll_ctl(s.fd, EPOLL_CTL_DEL, watch.kernel_fd, nullptr); }
        while (removed < 0 && errno == EINTR);
        // Closing a duplicate can leave the watch alive through another
        // fd of the same file description. Never silently discard a failed
        // removal or the kernel may report its stale token indefinitely.
        if (removed < 0 && errno != ENOENT) throw io_failure("retire stepped native watch");
        ::close(watch.kernel_fd);
        s.native_descriptors.erase(watch.native->descriptor);
    }
    if (watch.key) {
        s.externals.erase(*watch.key);
        s.mailbox.retire(*watch.key);
    }
    if (watch.deadline != never) s.deadlines.erase({watch.deadline, generation});
    s.immediate.erase(generation);
    watch.scope->registrations_.erase(generation);
    auto& entries = watch.scope->pending_.entries_;
    const auto entry = entries.find(watch.sequence);
    if (entry != entries.end() && entry->second.reactor_generation == generation)
        entry->second.reactor_generation = 0;
    s.watches.erase(at);
}

SteppedHostReactor::Turn SteppedHostReactor::poll_turn(int timeout_ms) {
    auto& s = *state_;
    Turn output;
    const auto deadline = [&] {
        const auto first = [](const auto& timers) { return timers.empty() ? never : timers.begin()->first; };
        return std::min(first(s.deadlines), first(s.run_deadlines));
    }();
    if (deadline != never) {
        const auto now = s.clock.now();
        const auto ns = deadline <= now ? 0 : static_cast<std::uint64_t>(deadline) - static_cast<std::uint64_t>(now);
        const auto ms = std::min<std::uint64_t>(INT_MAX, ns / 1'000'000 + (ns % 1'000'000 != 0));
        if (timeout_ms < 0 || ms < static_cast<unsigned>(timeout_ms)) timeout_ms = static_cast<int>(ms);
    }
    if (!s.immediate.empty()) timeout_ms = 0;
    const int found = ::epoll_wait(s.fd, s.events.data(), static_cast<int>(s.events.size()), timeout_ms);
    if (found < 0 && errno != EINTR) throw io_failure("wait for stepped readiness");
    std::map<Id, bool> candidates;
    for (const auto id : s.immediate) candidates.emplace(id, false);
    for (int i = 0; i < found; ++i) {
        const auto id = s.events[i].data.u64;
        if (id != 0 && s.watches.contains(id)) candidates[id] = true;
    }
    const auto external = s.mailbox.drain(s.keys);
    for (std::size_t i = 0; i < external.count; ++i) {
        const auto at = s.externals.find(s.keys[i]);
        if (at != s.externals.end()) candidates.try_emplace(at->second, false);
    }
    output.now = s.clock.now();
    for (const auto& [due, id] : s.deadlines) {
        if (due > output.now) break;
        candidates.try_emplace(id, false);
    }

    while (!s.run_deadlines.empty() && s.run_deadlines.begin()->first <= output.now) {
        const auto id = s.run_deadlines.begin()->second;
        s.scopes.at(id)->scheduler_timer_.reset();
        s.run_deadlines.erase(s.run_deadlines.begin());
        output.scheduler_timers.push_back(id);
    }

    // Take all published readiness before doing any provider work. Sort only
    // the selected subset, never scan other scopes or their pending tables.
    struct Candidate { Id scope; Id sequence; Id generation; bool ready; };
    std::vector<Candidate> batch;
    batch.reserve(candidates.size());
    for (auto [id, ready] : candidates) {
        auto& watch = s.watches.at(id);
        const auto at = watch.scope->pending_.entries_.find(watch.sequence);
        if (at == watch.scope->pending_.entries_.end() || at->second.reactor_generation != id) {
            retire_active(id);
            continue;
        }
        if (at->second.answer) {
            batch.push_back({watch.scope->id_, watch.sequence, id, false});
            continue;
        }
        const auto& source = at->second.operation.wait_source;
        bool matches = false;
        if (watch.external) {
            const auto* ext = std::get_if<ExternalWait>(&source);
            matches = ext && ext->signal == watch.external;
            if (matches) ready = watch.scope->pending_.take_external(*watch.external);
        } else if (watch.native) {
            const auto native = native_watch(source);
            matches = native && native->descriptor == watch.native->descriptor && native->events == watch.native->events &&
                      !native->lease.owner_before(watch.native->lease) && !watch.native->lease.owner_before(native->lease);
        } else {
            matches = std::holds_alternative<std::monostate>(source);
        }
        if (!matches) {
            output.reattach.emplace_back(watch.scope->id_, watch.sequence);
            retire_active(id);
            continue;
        }
        batch.push_back({watch.scope->id_, watch.sequence, id, ready});
    }
    std::sort(batch.begin(), batch.end(), [](const Candidate& a, const Candidate& b) {
        return std::tie(a.scope, a.sequence) < std::tie(b.scope, b.sequence);
    });
    for (const auto& candidate : batch) {
        const auto id = candidate.generation;
        auto& watch = s.watches.at(id);
        auto& pending = watch.scope->pending_;
        const auto at = pending.entries_.find(watch.sequence);
        auto& entry = at->second;
        if (!entry.answer) {
            // An opt-in phased source must be checked for replacement after
            // this attempt; holding a source copy is confined to this seam.
            const auto old_native = watch.native;
            const auto old_external = watch.external;
            std::optional observed{output.now};
            pending.advance_ready(entry, candidate.ready, observed, false);
            if (!entry.answer && entry.operation.attempt_phase) {
                const auto& next = entry.operation.wait_source;
                const auto* ext = std::get_if<ExternalWait>(&next);
                const auto native = native_watch(next);
                const bool same = old_external ? ext && ext->signal == old_external :
                    old_native ? native && native->descriptor == old_native->descriptor &&
                    native->events == old_native->events && !native->lease.owner_before(old_native->lease) &&
                    !old_native->lease.owner_before(native->lease) : std::holds_alternative<std::monostate>(next);
                if (!same) {
                    output.reattach.emplace_back(candidate.scope, candidate.sequence);
                    retire_active(id);
                    continue;
                }
            }
        }
        if (entry.answer) {
            output.answers.push_back({candidate.scope, {candidate.sequence, std::move(*entry.answer), entry.cancelled}});
            retire_active(id);
            pending.entries_.erase(at);
        }
    }

    return output;
}

} // namespace neura::nvm
#endif
