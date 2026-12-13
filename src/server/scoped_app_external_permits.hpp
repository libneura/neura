#pragma once

#ifdef __linux__

#include "server/scoped_app_external.hpp"
#include "server/scoped_app_registry.hpp"

#include <array>
#include <span>
#include <thread>

namespace neura::server {

// Explicit reference-only composition for the scoped service's exact typed
// permit(binding v1). The embedding driver validates import signatures and
// owns VM stepping. The producer sees neither registry receipts nor VM state.
// This is local readiness supervision, not an external effect runtime.
class ScopedAppExternalPermits {
public:
    using Registry = ScopedAppRegistry;
    using Clock = Registry::Clock;
    using Receipt = Registry::Receipt;

    class Completion {
    public:
        ScopedAppExternal::Publish ready() const { return producer_.complete(0); }
    private:
        friend class ScopedAppExternalPermits;
        explicit Completion(ScopedAppExternal::Producer producer) : producer_(std::move(producer)) {}
        ScopedAppExternal::Producer producer_;
    };

    enum class Admission { Staged, Stale, Busy, Draining };

    ScopedAppExternalPermits(Registry& registry, std::uint32_t capacity)
        : registry_(registry), physical_(validate(registry, capacity)) {}
    ScopedAppExternalPermits(const ScopedAppExternalPermits&) = delete;
    ScopedAppExternalPermits& operator=(const ScopedAppExternalPermits&) = delete;

    // receipt must be from registry.permit() for the bound permit import.
    Admission begin(const Receipt& receipt) {
        require_owner();
        auto deadline = registry_.permit_deadline(receipt);
        if (!deadline || find(receipt)) return Admission::Stale;
        if (drain_) {
            return registry_.reject_permit(receipt, nvm::host_error::cancelled) ? Admission::Draining : Admission::Stale;
        }
        auto owner = physical_.open(*deadline);
        auto staged = physical_.stage_detached(*owner);
        if (const auto* failure = std::get_if<nvm::HostCompletion>(&staged)) {
            if (failure->value.bits == nvm::host_error::busy)
                return registry_.reject_permit(receipt, nvm::host_error::busy) ? Admission::Busy : Admission::Stale;
            if (failure->value.bits == nvm::host_error::timed_out) {
                registry_.expire();
                return Admission::Stale;
            }
            throw std::logic_error("unexpected scoped permit admission result");
        }
        for (auto& slot : logical_) {
            if (slot) continue;
            slot.emplace(Lease{receipt, std::move(owner), std::move(std::get<nvm::PendingOperation>(staged))});
            return Admission::Staged;
        }
        throw std::logic_error("scoped permit lacked a logical lease");
    }

    std::optional<Completion> take_completion(const Receipt& receipt) const {
        require_owner();
        if (!registry_.permit_deadline(receipt)) return {};
        if (const auto* lease = find(receipt)) {
            if (auto producer = physical_.take_producer(*lease->owner)) return Completion(std::move(*producer));
        }
        return {};
    }

    bool cancel(Registry::Key request) {
        require_owner();
        // All registry and mailbox commitment is on this thread. A producer
        // racing this call can only publish a physical receipt; it cannot
        // commit before registry acceptance or after the owner is revoked.
        if (!registry_.cancel(request)) return false;
        retire_if([&](const Receipt& receipt) { return receipt.request == request; });
        return true;
    }

    bool cancellation_event(const nvm::Event& event) {
        require_owner();
        if (event.kind != nvm::Event::Kind::Cancel) return false;
        // Cancel events name an execution-local sequence. This object serves
        // exactly one registry/Execution; never route by sequence across VMs.
        retire_if([&](const Receipt& receipt) { return receipt.sequence == event.sequence; });
        return registry_.cancellation_event(event);
    }

    void begin_drain(Clock::time_point cutoff) {
        require_owner();
        cutoff = std::min(cutoff, Clock::now() + ScopedAppExternal::maximum_drain);
        if (!drain_ || cutoff < *drain_) drain_ = cutoff;
        registry_.begin_drain(*drain_);
        physical_.begin_drain(*drain_);
        service();
    }

    void service() {
        require_owner();
        registry_.expire();
        retire_stale();
        physical_.service(Clock::now());
        // The registry remains authoritative even after readiness was
        // latched. Revalidate before deliver, with no physical fallback.
        struct Ready { std::size_t index; bool success; };
        std::array<Ready, maximum_leases> ready{};
        std::size_t count = 0;
        for (std::size_t index = 0; index < logical_.size(); ++index) {
            if (const auto& slot = logical_[index])
                if (const auto result = slot->operation.attempt(false)) ready[count++] = {index, result->success};
        }
        // As in the reference pending map, give one readiness snapshot
        // execution-local host sequence order, not producer or slot order.
        std::ranges::sort(std::span(ready).first(count), {}, [&](const Ready& r) {
            return logical_[r.index]->receipt.sequence;
        });
        for (const auto transition : std::span(ready).first(count)) {
            auto& slot = logical_[transition.index];
            if (!transition.success || !registry_.settle(slot->receipt)) (void)physical_.revoke(*slot->owner);
            slot.reset();
        }
        registry_.expire();
        retire_stale();
    }

    ScopedAppExternal::Stats physical_stats() const { require_owner(); return physical_.stats(); }
    int descriptor() const { require_owner(); return physical_.descriptor(); }

private:
    static constexpr std::size_t maximum_leases = 16;
    struct Lease {
        Receipt receipt;
        std::shared_ptr<ScopedAppExternal::Owner> owner;
        nvm::PendingOperation operation;
    };

    static std::uint32_t validate(const Registry& registry, std::uint32_t capacity) {
        if (!registry.uses_live_clock()) throw std::invalid_argument("detached permit requires a live clock");
        return capacity;
    }
    const Lease* find(const Receipt& receipt) const {
        for (const auto& slot : logical_)
            if (slot && slot->receipt == receipt) return &*slot;
        return nullptr;
    }
    void require_owner() const {
        if (owner_ != std::this_thread::get_id()) throw std::logic_error("scoped permit adapter outside its owner");
    }
    template <class Predicate>
    void retire_if(Predicate should_retire) {
        for (auto& slot : logical_) {
            if (!slot || !should_retire(slot->receipt)) continue;
            (void)physical_.revoke(*slot->owner);
            slot.reset();
        }
    }
    void retire_stale() {
        retire_if([&](const Receipt& receipt) { return !registry_.permit_deadline(receipt); });
    }

    const std::thread::id owner_ = std::this_thread::get_id();
    Registry& registry_;
    ScopedAppExternal physical_;
    // Match the bounded registry domain. Logical requests can retire while
    // the existing detached gate continues accounting for physical debt.
    std::array<std::optional<Lease>, maximum_leases> logical_{};
    std::optional<Clock::time_point> drain_{};
};

} // namespace neura::server
#endif // __linux__
