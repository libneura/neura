#pragma once

#ifdef __linux__

#include "nvm/reactor_wakeup.hpp"
#include "nvm/resource_budget.hpp"
#include "server/bodyless_app_exchange.hpp"
#include "server/http_connection.hpp"
#include "server/prepared_app_counters.hpp"

#include <condition_variable>

namespace neura::server {
namespace worker { class PreparedMuxSupervisor; }

// Responder-to-reactor handoff. It owns no connection, writer, socket or
// callback into HTTP. Only the connection responder consumes a Delivery;
// only one reactor takes assignments and acknowledges physical retirement.
class HttpWriterMailbox {
public:
    using Clock = http::ConnectionClock;
    struct Key {
        std::uint32_t slot;
        std::uint64_t generation;
        bool operator==(const Key&) const = default;
    };
    enum class Result { Response, Timeout, Disconnected, Unavailable, WorkerFailed };
    struct Delivery {
        Result result;
        http::BufferedResponse response{};
    };
    struct Assignment {
        Key key;
        nvm::ServerRequest request;
        Clock::time_point deadline;
    };
    struct Admission {
        std::optional<Key> key;
        Result refusal = Result::Unavailable;
    };

    HttpWriterMailbox(std::uint32_t slots, std::size_t request_bytes, std::size_t response_bytes,
                      nvm::ResourceBudget budget, bool observe = false)
        : slots_(slots), request_bytes_(request_bytes), response_bytes_(response_bytes), budget_(std::move(budget)),
          observe_(observe), counters_{.enabled = observe},
          wake_(1), pulse_(wake_.subscribe().value()) {
        if (!slots || !request_bytes || !response_bytes || request_bytes > SIZE_MAX - response_bytes)
            throw std::invalid_argument("invalid HTTP mailbox limits");
    }

    nvm::ReactorWakeup::Watch watch() const { return wake_.watch(); }
    void consume_wake() {
        std::array<nvm::ReactorWakeup::Key, 1> events;
        (void)wake_.drain(events);
    }

    // Prepare a generation before installing the writer cancellation
    // callback. An already-reset HTTP/2 stream can cancel synchronously
    // during installation, in which case publication cannot start work.
    [[nodiscard]] Admission prepare(nvm::ServerRequest request, Clock::time_point deadline) {
        if (Clock::now() >= deadline) return refuse(PreparedAppCounters::Refusal::Expired, Result::Timeout);
        if (!fits(request, request_bytes_)) return refuse(PreparedAppCounters::Refusal::RequestSize);
        nvm::ResourceAmounts charge{};
        charge[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 1;
        charge[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = request_bytes_ + response_bytes_;
        auto credit = budget_.try_reserve(charge);
        if (!credit) return refuse(PreparedAppCounters::Refusal::Budget);
        const std::lock_guard lock(mutex_);
        const auto now = Clock::now();
        if (now >= deadline) return refuse_locked(PreparedAppCounters::Refusal::Expired, Result::Timeout);
        if (draining_) return refuse_locked(PreparedAppCounters::Refusal::Draining);
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (slot.state != State::Free || slot.generation == UINT64_MAX) continue;
            (void)credit->commit();
            ++slot.generation;
            slot.state = State::Prepared;
            slot.request = std::move(request);
            slot.deadline = deadline;
            slot.attached = true;
            slot.credit = std::move(credit);
            if (observe_) {
                slot.admitted = now;
                counters_.increase(counters_.accepted);
            }
            return {Key{i, slot.generation}};
        }
        return refuse_locked(PreparedAppCounters::Refusal::NoSlot);
    }

    bool publish(Key key) {
        {
            const std::lock_guard lock(mutex_);
            auto* slot = find(key);
            if (!slot || slot->state != State::Prepared) return false;
            if (draining_ || Clock::now() >= slot->deadline) {
                stop(*slot, draining_ ? Result::Unavailable : Result::Timeout);
                return false;
            }
            slot->state = State::Queued;
            // Publish (not prepare or slot allocation) linearizes order.
            // Fixed intrusive slots let cancel/timeout remove an arbitrary
            // published generation without retaining a tombstone.
            slot->before = tail_;
            if (tail_ != none) slots_[tail_].after = key.slot;
            else front_ = key.slot;
            tail_ = key.slot;
        }
        signal_reactor();
        return true;
    }

    // A cancellation callback may run with the HTTP/2 connection mutex
    // held. This takes only the bounded mailbox lock. No mailbox path
    // calls that connection (or any user's callback) under the lock.
    bool cancel(Key key, Result cause = Result::Disconnected) {
        if (cause != Result::Disconnected && cause != Result::Timeout) return false;
        {
            const std::lock_guard lock(mutex_);
            auto* slot = find(key);
            if (!slot || !slot->attached || slot->writer_committed || slot->revoked == cause ||
                (cause == Result::Timeout && Clock::now() < slot->deadline)) return false;
            if (slot->revoked == Result::Disconnected) return false;
            slot->revoked = cause;
            stop(*slot, cause);
        }
        signal_reactor();
        return true;
    }

    // Optional definitive disconnect query runs only on the responder
    // thread and with the mailbox unlocked. Polling it adds no reactor
    // callback, and HTTP/2 can use cancellation notification alone.
    [[nodiscard]] std::optional<Delivery> wait(
            Key key, const std::function<bool()>& disconnected = {}) {
        using namespace std::chrono_literals;
        for (;;) {
            if (disconnected && disconnected()) cancel(key);
            bool signal = false;
            std::optional<Delivery> ready;
            {
                std::unique_lock lock(mutex_);
                auto* slot = find(key);
                if (!slot || !slot->attached || slot->delivered) return std::nullopt;
                if (Clock::now() >= slot->deadline && !slot->terminal) {
                    stop(*slot, Result::Timeout);
                    signal = true;
                }
                if (slot->terminal) {
                    if (slot->terminal->result == Result::Response && Clock::now() >= slot->deadline) {
                        slot->terminal = Delivery{Result::Timeout};
                    }
                    ready = std::move(slot->terminal);
                    slot->terminal.reset();
                    slot->delivered = true;
                } else {
                    const auto until = disconnected ? std::min(slot->deadline, Clock::now() + 2ms) : slot->deadline;
                    changed_.wait_until(lock, until);
                }
            }
            if (signal) signal_reactor();
            if (ready) return ready;
        }
    }

    // Linearize the decision to use the writer on its owner thread. A
    // disconnect between taking the payload and this commit revokes it.
    // No mailbox lock crosses into a writer call.
    std::optional<Result> commit_writer(Key key, Result selected) {
        const std::lock_guard lock(mutex_);
        auto* slot = find(key);
        if (!slot || !slot->attached || !slot->delivered || slot->writer_committed) return std::nullopt;
        slot->writer_committed = true;
        if (observe_ || (!slot->revoked && selected == Result::Response)) {
            const auto now = Clock::now();
            if (observe_) counters_.latency(counters_.writer_decision_us, now - slot->admitted);
            if (!slot->revoked && selected == Result::Response && now >= slot->deadline) return Result::Timeout;
        }
        if (slot->revoked) return slot->revoked;
        return selected;
    }

    // Once the responder has finished writing (or gives up), detach it.
    // Prepared/queued records can end immediately; physical records keep
    // their slot and credits until worker cleanup or process failure.
    bool detach(Key key) {
        {
            const std::lock_guard lock(mutex_);
            auto* slot = find(key);
            if (!slot || !slot->attached) return false;
            if (!slot->terminal && !slot->delivered) stop(*slot, Result::Disconnected);
            slot->attached = false;
            slot->terminal.reset();
            retire_if_ready(*slot);
            changed_.notify_all();
        }
        signal_reactor();
        return true;
    }

    [[nodiscard]] std::optional<Assignment> take() {
        const std::lock_guard lock(mutex_);
        while (front_ != none) {
            const auto index = front_;
            auto& slot = slots_[index];
            if (Clock::now() >= slot.deadline) {
                stop(slot, Result::Timeout);
                continue;
            }
            unlink_published(slot);
            slot.state = State::Physical;
            return Assignment{{index, slot.generation}, std::move(slot.request), slot.deadline};
        }
        return std::nullopt;
    }

    // An already authenticated owner schedules the next queued timeout,
    // even when all worker lanes are parked and a responder isn't
    // currently polling. This never releases a still-attached writer.
    std::optional<Clock::time_point> refresh_queued_deadlines() {
        const std::lock_guard lock(mutex_);
        std::optional<Clock::time_point> next;
        const auto now = Clock::now();
        for (auto index = front_; index != none;) {
            auto& slot = slots_[index];
            index = slot.after;
            if (now >= slot.deadline) stop(slot, Result::Timeout);
            else if (!next || slot.deadline < *next) next = slot.deadline;
        }
        return next;
    }

    // The reactor consumes this edge once and owns retrying the corresponding
    // network control frame if the worker socket is backpressured.
    bool take_cancellation(Key key) {
        const std::lock_guard lock(mutex_);
        auto* slot = find(key);
        if (!slot || slot->state != State::Physical || slot->cancel_taken) return false;
        if (!slot->cancel_requested && Clock::now() >= slot->deadline) stop(*slot, Result::Timeout);
        if (!slot->cancel_requested) return false;
        slot->cancel_taken = true;
        return true;
    }

    // Only after the worker's terminal acknowledgement (or confirmed
    // process loss). No "retry another worker" transition exists here.
    bool complete(Key key, std::optional<http::BufferedResponse> reply) {
        const std::lock_guard lock(mutex_);
        auto* slot = find(key);
        if (!slot || slot->state != State::Physical) return false;
        slot->state = State::Clean;
        if (!slot->delivered && !slot->terminal && slot->attached) {
            if (Clock::now() >= slot->deadline) slot->terminal = Delivery{Result::Timeout};
            else if (reply && fits(*reply, response_bytes_)) slot->terminal = Delivery{Result::Response, std::move(*reply)};
            else slot->terminal = Delivery{Result::WorkerFailed};
        }
        retire_if_ready(*slot);
        changed_.notify_all();
        return true;
    }

    void begin_drain() {
        {
            const std::lock_guard lock(mutex_);
            draining_ = true;
            for (auto& slot : slots_) {
                if (slot.state == State::Prepared || slot.state == State::Queued) stop(slot, Result::Unavailable);
            }
        }
        signal_reactor();
    }

    bool has_queued() const {
        const std::lock_guard lock(mutex_);
        return front_ != none;
    }

    PreparedAppCounters telemetry() const {
        const std::lock_guard lock(mutex_);
        auto snapshot = counters_;
        if (!observe_) return snapshot;
        snapshot.draining = draining_;
        for (const auto& slot : slots_) {
            switch (slot.state) {
            case State::Free: break;
            case State::Prepared: ++snapshot.prepared; break;
            case State::Queued: ++snapshot.queued; break;
            case State::Physical: ++snapshot.active; break;
            case State::Clean: ++snapshot.awaiting_writer; break;
            }
        }
        return snapshot;
    }

    std::size_t active() const {
        const std::lock_guard lock(mutex_);
        return std::ranges::count_if(slots_, [](const Slot& slot) { return slot.state != State::Free; });
    }

private:
    friend class worker::PreparedMuxSupervisor;
    enum class State { Free, Prepared, Queued, Physical, Clean };
    static constexpr std::uint32_t none = UINT32_MAX;
    struct Slot {
        std::uint64_t generation = 0;
        State state = State::Free;
        std::uint32_t before = none, after = none;
        nvm::ServerRequest request;
        Clock::time_point deadline{}, admitted{};
        std::optional<nvm::ResourceBudget::Lease> credit;
        std::optional<Delivery> terminal;
        std::optional<Result> revoked;
        bool attached = false, delivered = false, writer_committed = false, cancel_requested = false, cancel_taken = false;
    };

    static bool charge(std::size_t& left, std::string_view text) {
        constexpr auto overhead = sizeof(std::string);
        if (left < overhead || text.size() > left - overhead) return false;
        left -= overhead + text.size();
        return true;
    }

    static bool fits(const nvm::ServerRequest& request, std::size_t left) {
        if (!charge(left, request.method) || !charge(left, request.target) || !charge(left, request.peer) ||
            !charge(left, request.scheme) || !charge(left, request.request_id)) return false;
        for (const auto& [name, value] : request.headers)
            if (!charge(left, name) || !charge(left, value)) return false;
        return true;
    }

    static bool fits(const http::BufferedResponse& reply, std::size_t left) {
        if (!charge(left, reply.body)) return false;
        for (const auto& [name, value] : reply.headers)
            if (!charge(left, name) || !charge(left, value)) return false;
        return true;
    }

    Slot* find(Key key) {
        if (key.slot >= slots_.size()) return nullptr;
        auto& slot = slots_[key.slot];
        return slot.state != State::Free && slot.generation == key.generation ? &slot : nullptr;
    }

    void unlink_published(Slot& slot) {
        if (slot.before != none) slots_[slot.before].after = slot.after;
        else front_ = slot.after;
        if (slot.after != none) slots_[slot.after].before = slot.before;
        else tail_ = slot.before;
        slot.before = slot.after = none;
    }

    void stop(Slot& slot, Result cause) {
        if (slot.state == State::Queued) unlink_published(slot);
        if (slot.state == State::Physical) slot.cancel_requested = true;
        else slot.state = State::Clean;
        if (slot.attached && !slot.delivered) slot.terminal = Delivery{cause};
        changed_.notify_all();
    }

    void retire_if_ready(Slot& slot) {
        if (slot.state != State::Clean || slot.attached) return;
        if (observe_) {
            counters_.increase(counters_.released);
            counters_.latency(counters_.credit_lifetime_us, Clock::now() - slot.admitted);
        }
        Slot empty;
        empty.generation = slot.generation;
        slot = std::move(empty);
    }

    Admission refuse_locked(PreparedAppCounters::Refusal reason, Result result = Result::Unavailable) {
        if (observe_) counters_.increase(counters_.refused[static_cast<std::size_t>(reason)]);
        return {std::nullopt, result};
    }

    Admission refuse(PreparedAppCounters::Refusal reason, Result result = Result::Unavailable) {
        if (!observe_) return {std::nullopt, result};
        const std::lock_guard lock(mutex_);
        return refuse_locked(reason, result);
    }

    void signal_reactor() { (void)pulse_.notify(); }

    std::vector<Slot> slots_;
    const std::size_t request_bytes_, response_bytes_;
    nvm::ResourceBudget budget_;
    const bool observe_;
    PreparedAppCounters counters_;
    nvm::ReactorWakeup wake_;
    const nvm::ReactorWakeup::Publisher pulse_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool draining_ = false;
    std::uint32_t front_ = none, tail_ = none;
};

} // namespace neura::server

#endif // __linux__
