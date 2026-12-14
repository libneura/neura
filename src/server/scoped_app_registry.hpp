#pragma once

#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace neura::server {

// Private in-memory reference-profile registry for a single long-lived VM.
// It owns bounded request and reply bytes, not sockets, guest pointers, or
// external side effects. One driver thread calls it between VM steps.
class ScopedAppRegistry {
public:
    using Clock = std::chrono::steady_clock;
    // The optional non-owning clock is only for an isolated synthetic
    // driver. Live readiness/physical providers must use the default.
    // The driver owns the context and supplies monotonic readings.
    struct SyntheticClock {
        Clock::time_point (*read)(const void*) noexcept;
        const void* context;
    };
    struct Key {
        std::uint64_t domain, generation;
        std::uint32_t slot;
        bool operator==(const Key&) const = default;
    };
    struct Origin {
        std::uint64_t task, scope;
        bool operator==(const Origin&) const = default;
    };
    // Opaque to the App. Delivery validates all identity components, not
    // just the execution-local host sequence or the guest's request token.
    struct Receipt {
        Key request;
        Origin owner;
        std::uint64_t sequence;
        enum class Kind { Assign, Permit, Respond, Lookup } kind;
        bool operator==(const Receipt&) const = default;
    };
    struct Reply {
        std::uint32_t status;
        std::string body;
    };
    enum class Result { Response, Cancelled, Timeout, Unanswered, Fault, BudgetExhausted, AdmissionCapacity };
    enum class AssignResult { Delivered, Capacity, Invalid };
    struct Outcome {
        Result result;
        std::optional<Reply> response{};
    };

    explicit ScopedAppRegistry(nvm::Execution& vm, std::uint32_t capacity)
        : ScopedAppRegistry(vm, capacity, {nullptr, nullptr}) {}

    ScopedAppRegistry(nvm::Execution& vm, std::uint32_t capacity, SyntheticClock clock)
        : vm_(vm), domain_(next_domain()), slots_(checked_capacity(capacity)), clock_(clock) {
        if (!clock.read && clock.context) throw std::invalid_argument("invalid synthetic App clock");
        if (clock.read && vm.scoped_app_soft_budget_enabled())
            throw std::invalid_argument("scoped App budget checkpoints cannot use a synthetic/replay clock");
    }

    ScopedAppRegistry(const ScopedAppRegistry&) = delete;
    ScopedAppRegistry& operator=(const ScopedAppRegistry&) = delete;

    bool quiescent() const {
        require_owner();
        return !draining_ && std::ranges::all_of(slots_, [](const Slot& slot) {
            return slot.state == State::Free && !slot.owner && !slot.pending && !slot.reply;
        });
    }

    static constexpr std::size_t max_body = 256;
    std::optional<Key> enqueue(std::string_view target, Clock::time_point deadline,
                               std::optional<std::string> body = {}) {
        require_owner();
        const auto now = sample_now();
        if ((body && (!uses_live_clock() || body->empty() || body->size() > max_body)) ||
            draining_ || vm_.scoped_host_run_failed() || deadline <= now || deadline - now > std::chrono::seconds(5) || target.empty() ||
            target.size() > max_target || target.front() != '/' || !std::ranges::all_of(target, [](unsigned char c) {
                return c >= 0x21 && c <= 0x7e && c != '#';
            })) return {};
        for (std::uint32_t index = 0; index < slots_.size(); ++index) {
            auto& slot = slots_[index];
            if (slot.state != State::Free || slot.generation == UINT64_MAX) continue;
            const auto order = next_order();
            slot.target = target;
            slot.body = std::move(body);
            ++slot.generation;
            slot.state = State::Queued;
            slot.order = order;
            slot.deadline = deadline;
            return Key{domain_, slot.generation, index};
        }
        return {};
    }

    std::optional<Origin> delivered_owner(Key request) const {
        require_owner();
        const auto* slot = find(request);
        if (!slot || slot->state == State::Queued || slot->state == State::Assigned) return {};
        return slot->owner;
    }

    // Only trusted driver code chooses which exact import calls assign,
    // permit or respond, after full binding/signature validation.
    std::optional<Receipt> assign(const nvm::Event& event) {
        require_owner();
        const auto origin = live_origin(event);
        if (!origin) return {};
        Slot* oldest = nullptr;
        const auto now = sample_now();
        for (auto& slot : slots_) {
            if (slot.owner && (slot.owner->task == origin->task || slot.owner->scope == origin->scope)) return {};
            if (slot.state == State::Queued && !slot.stop && now < slot.deadline &&
                (!oldest || slot.order < oldest->order)) oldest = &slot;
        }
        if (!oldest) return {};
        oldest->state = State::Assigned;
        oldest->owner = origin;
        return issue(event, *oldest, Receipt::Kind::Assign);
    }

    std::optional<Receipt> permit(const nvm::Event& event, std::uint64_t token) {
        require_owner();
        auto* slot = owned(event, token, State::Delivered);
        if (!slot) return {};
        slot->state = State::Waiting;
        return issue(event, *slot, Receipt::Kind::Permit);
    }

    std::optional<Receipt> respond(const nvm::Event& event, std::uint64_t token, std::uint32_t status, std::string_view body) {
        require_owner();
        auto* slot = owned(event, token, State::Permitted);
        if (!slot || status < 200 || status > 599 || body.size() > max_reply || !nvr::valid_utf8(body)) return {};
        slot->reply = Reply{status, std::string(body)};
        slot->state = State::Responded;
        return issue(event, *slot, Receipt::Kind::Respond);
    }

    // A live embedding may stage detached readiness but must not proxy
    // a synthetic/replay clock into a physical worker.
    bool uses_live_clock() const { return !clock_.read; }

    std::optional<Clock::time_point> permit_deadline(const Receipt& receipt) const {
        require_owner();
        const auto* slot = find(receipt.request);
        if (receipt.kind != Receipt::Kind::Permit || !slot || slot->state != State::Waiting ||
            !can_settle(receipt, *slot, sample_now())) return {};
        return slot->deadline;
    }

    bool reject_permit(const Receipt& receipt, std::uint32_t error) {
        require_owner();
        if ((error != nvm::host_error::busy && error != nvm::host_error::cancelled) ||
            !permit_deadline(receipt)) return false;
        auto& slot = *find(receipt.request);
        slot.pending.reset();
        slot.state = State::Delivered;
        vm_.deliver(receipt.sequence, nvm::HostCompletion::failed({error, {}, {}}));
        return true;
    }

    // Capacity denial retires only this host route. In particular, no
    // failed value or cancel is delivered to the still-parked SDK Receive.
    AssignResult settle_assignment(const Receipt& receipt) {
        require_owner();
        auto* slot = find(receipt.request);
        if (receipt.kind != Receipt::Kind::Assign || !slot || !can_settle(receipt, *slot, sample_now()))
            return AssignResult::Invalid;
        // Prepare any host vector allocation before minting. Move body bytes
        // into the successful completion only after accounting linearizes.
        nvm::HostValue payload{0, {}, {{slot->order, {}, {}}, {0, slot->target, {}}}};
        if (slot->body) payload.elements.emplace_back();
        using Budget = nvm::Execution::ScopedAppRequestBudget;
        const auto budget = vm_.reserve_scoped_app_request(receipt.owner.task, receipt.sequence);
        if (budget == Budget::Capacity) {
            slot->stop = Result::AdmissionCapacity;
            slot->pending.reset();
            slot->owner.reset();
            slot->body.reset();
            return AssignResult::Capacity;
        }
        if (budget != Budget::Granted) return AssignResult::Invalid;
        if (slot->body) payload.elements.back().bytes = std::move(*slot->body);
        slot->body.reset();
        slot->state = State::Delivered;
        slot->target.clear();
        slot->pending.reset();
        vm_.deliver(receipt.sequence, nvm::HostCompletion::ok(std::move(payload)));
        return AssignResult::Delivered;
    }

    // Logical settlement occurs only on the VM owner with an exact
    // actionable receipt; physical readiness cannot deliver directly.
    bool settle(const Receipt& receipt) {
        if (receipt.kind == Receipt::Kind::Lookup) return false;
        if (receipt.kind == Receipt::Kind::Assign)
            return settle_assignment(receipt) == AssignResult::Delivered;
        require_owner();
        auto* slot = find(receipt.request);
        if (!slot || !can_settle(receipt, *slot, sample_now())) return false;
        if (vm_.cancel_scoped_app_at_budget_checkpoint(receipt.owner.task, receipt.owner.scope, receipt.sequence)) {
            // The VM cancellation event owns delivery on the parked receipt.
            slot->stop = Result::BudgetExhausted;
            slot->reply.reset();
            return false;
        }
        slot->state = receipt.kind == Receipt::Kind::Permit ? State::Permitted : State::Acked;
        slot->pending.reset();
        vm_.deliver(receipt.sequence, nvm::HostCompletion::ok());
        return true;
    }

    bool cancel(Key request, Result reason = Result::Cancelled) {
        require_owner();
        return cancel_at(request, reason, sample_now());
    }

private:
    bool cancel_at(Key request, Result reason, Clock::time_point now) {
        auto* slot = find(request);
        if (!slot || slot->stop || (reason != Result::Cancelled && reason != Result::Timeout) ||
            (reason == Result::Timeout && now < slot->deadline)) return false;
        if (slot->owner && vm_.scoped_host_task_live(slot->owner->task, slot->owner->scope)) {
            if (!vm_.cancel_scoped_host_task(slot->owner->task, slot->owner->scope)) return false;
        } else if (slot->pending) return false;
        slot->stop = reason;
        slot->reply.reset();
        slot->body.reset();
        return true;
    }

public:
    // The VM's own Cancel notification authorizes the cancelled completion.
    // No receipt can win its old route again after this transition.
    bool cancellation_event(const nvm::Event& event) {
        require_owner();
        if (event.kind != nvm::Event::Kind::Cancel) return false;
        for (auto& slot : slots_) {
            if (!slot.pending || slot.pending->sequence != event.sequence) continue;
            if (!slot.stop) slot.stop = Result::Cancelled;
            slot.reply.reset();
            slot.pending.reset();
            vm_.deliver(event.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
            return true;
        }
        return false;
    }

    void begin_drain(Clock::time_point cutoff) {
        require_owner();
        if (!draining_ || cutoff < *draining_) draining_ = cutoff;
        sweep();
    }

    void expire() {
        require_owner();
        sweep();
    }

    // A valid reply is gated by the end of this structured request task,
    // not just by the guest's respond call. Other scopes may remain live.
    std::optional<Outcome> take(Key request) {
        require_owner();
        auto* slot = find(request);
        const bool failed = vm_.scoped_host_run_failed();
        if (!slot || (!failed && (slot->pending || (!slot->owner && !slot->stop)))) return {};
        if (slot->owner && vm_.scoped_host_task_live(slot->owner->task, slot->owner->scope)) return {};
        const auto now = sample_now();
        Outcome result = failed ? Outcome{Result::Fault}
            : slot->stop ? Outcome{*slot->stop}
            : now >= slot->deadline ? Outcome{Result::Timeout}
            : draining_ && now >= *draining_ ? Outcome{Result::Cancelled}
            : slot->state == State::Acked && slot->reply ? Outcome{Result::Response, std::move(slot->reply)}
                                                        : Outcome{Result::Unanswered};
        slot->owner.reset();
        slot->pending.reset();
        slot->reply.reset();
        slot->stop.reset();
        std::string{}.swap(slot->target);
        slot->body.reset();
        slot->state = State::Free;
        return result;
    }

private:
    friend class ScopedAppStreams;
    friend class ScopedLookupVm;
    friend class ReviewedScopedLookupApp;
    enum class State { Free, Queued, Assigned, Delivered, Waiting, Permitted, Responded, Acked };
    struct Slot {
        std::uint64_t generation = 0, order = 0;
        State state = State::Free;
        std::optional<Origin> owner{};
        std::optional<Receipt> pending{};
        std::optional<Reply> reply{};
        std::optional<Result> stop{};
        Clock::time_point deadline{};
        std::string target{};
        std::optional<std::string> body{};
    };

    static constexpr std::size_t max_target = 256, max_reply = 512;
    static std::uint32_t checked_capacity(std::uint32_t capacity) {
        if (!capacity || capacity > 16) throw std::invalid_argument("unsupported scoped App capacity");
        return capacity;
    }
    static std::uint64_t next_domain() {
        static std::atomic<std::uint64_t> domain{1};
        auto next = domain.load(std::memory_order_relaxed);
        do {
            if (next == UINT64_MAX) throw std::overflow_error("scoped App domains exhausted");
        } while (!domain.compare_exchange_weak(next, next + 1, std::memory_order_relaxed));
        return next;
    }
    std::uint64_t next_order() {
        if (order_ == UINT64_MAX) throw std::overflow_error("scoped App request tokens exhausted");
        return ++order_;
    }
    void require_owner() const {
        if (owner_ != std::this_thread::get_id()) throw std::logic_error("scoped App registry outside its owner");
    }
    std::optional<Origin> live_origin(const nvm::Event& event) {
        if (event.kind != nvm::Event::Kind::HostRequest || !event.overlapping || event.started) return {};
        const auto scope = vm_.scoped_host_request_scope(event.task, event.request.sequence);
        if (!scope) return {};
        return Origin{event.task, scope};
    }
    Slot* owned(const nvm::Event& event, std::uint64_t token, State expected) {
        const auto origin = live_origin(event);
        if (!origin) return nullptr;
        for (auto& slot : slots_)
            if (slot.owner == origin && slot.order == token && slot.state == expected && !slot.pending &&
                !slot.stop && sample_now() < slot.deadline) return &slot;
        return nullptr;
    }
    Receipt issue(const nvm::Event& event, Slot& slot, Receipt::Kind kind) {
        const auto index = static_cast<std::uint32_t>(&slot - slots_.data());
        slot.pending = Receipt{{domain_, slot.generation, index}, *slot.owner, event.request.sequence, kind};
        return *slot.pending;
    }
    Slot* find(Key key) { return const_cast<Slot*>(std::as_const(*this).find(key)); }
    const Slot* find(Key key) const {
        if (key.domain != domain_ || key.slot >= slots_.size()) return nullptr;
        const auto& slot = slots_[key.slot];
        return slot.state != State::Free && slot.generation == key.generation ? &slot : nullptr;
    }
    bool can_settle(const Receipt& receipt, const Slot& slot, Clock::time_point now) const {
        return !slot.stop && now < slot.deadline && (!draining_ || now < *draining_) &&
               slot.pending == receipt && vm_.scoped_host_request_scope(receipt.owner.task, receipt.sequence) == receipt.owner.scope;
    }
    void sweep() {
        const auto now = sample_now();
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            const auto& s = slots_[i];
            if (s.state == State::Free || s.stop) continue;
            const Key key{domain_, s.generation, i};
            if (now >= s.deadline) cancel_at(key, Result::Timeout, now);
            else if (draining_ && now >= *draining_) cancel_at(key, Result::Cancelled, now);
        }
    }
    Clock::time_point sample_now() const {
        return clock_.read ? clock_.read(clock_.context) : Clock::now();
    }

    const std::thread::id owner_ = std::this_thread::get_id();
    nvm::Execution& vm_;
    const std::uint64_t domain_;
    std::vector<Slot> slots_;
    const SyntheticClock clock_;
    std::uint64_t order_ = 0;
    std::optional<Clock::time_point> draining_{};
};

} // namespace neura::server
