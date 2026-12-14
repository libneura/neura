#pragma once

#include "server/scoped_app_registry.hpp"
#include "server/scoped_lookup_profile.hpp"
#include "server/scoped_lookup_wire.hpp"
#include "server/scoped_app_streams.hpp"

namespace neura::server {

// Isolated VM-side V4 candidate only. It may use the existing stream
// writer ownership without launching a worker, provider or listener.
class ScopedLookupVm {
public:
    using R = ScopedAppRegistry;
    using Op = ScopedLookupProfileV4::Operation;
    using Clock = R::Clock;
    struct Offer {
        R::Receipt receipt;
        std::uint64_t key;
        Clock::time_point deadline;
        bool operator==(const Offer&) const = default;
    };
    // Evidence of one canonical mint denial, not a delivered request
    // owner or a sampled credit estimate. The Receive remains parked.
    struct CapacityRefusal {
        R::Receipt attempted_receive;
        Clock::time_point original_deadline;
        bool operator==(const CapacityRefusal&) const = default;
    };
    enum class Return { Delivered, Retired, Stale };
    enum class Output { ReceiptOnly, ScopedWriter };

    explicit ScopedLookupVm(ScopedLookupProfileV4 profile, Output output = Output::ReceiptOnly)
        : ScopedLookupVm(std::move(profile),output,false) {}
private:
    ScopedLookupVm(ScopedLookupProfileV4 profile,Output output,bool enable_escrow)
        : profile_(std::move(profile)), output_(output),
          vm_(profile_.image(), std::span<const std::string>{}, limits(enable_escrow)),
          routes_(vm_, ScopedLookupProfileV4::lanes), streams_(routes_,nullptr) {}
public:
    ScopedLookupVm(const ScopedLookupVm&) = delete;
    ScopedLookupVm& operator=(const ScopedLookupVm&) = delete;

    std::optional<nvm::Event> advance() {
        routes_.require_owner();
        if (output_ == Output::ScopedWriter) streams_.service();
        else routes_.expire();
        current_ = vm_.advance_slice(64);
        if (current_ && is(*current_, Op::Receive)) {
            auto it = std::ranges::find_if(receives_, [](const auto& r) { return !r; });
            if (it == receives_.end()) throw std::logic_error("too many lookup VM receive events");
            *it = *current_;
        }
        return current_;
    }

    std::optional<R::Key> enqueue(std::string_view path, Clock::time_point due, std::string bytes) {
        routes_.require_owner();
        if (output_ != Output::ReceiptOnly) return {};
        return routes_.enqueue(path, due, std::move(bytes));
    }
    std::optional<ScopedAppStreams::Admission> enqueue_stream(std::string_view path,Clock::time_point due,std::string bytes) {
        routes_.require_owner();
        if (output_ != Output::ScopedWriter) return {};
        return streams_.enqueue(path,due,std::move(bytes));
    }
    // No externally supplied VM event or output operation may authorize an
    // effect. Only the saved, exact current V4 HostRequest selects this map.
    bool offer_stream() {
        routes_.require_owner();
        if (output_ != Output::ScopedWriter || !current_) return false;
        using Mapped = ScopedAppStreams::Operation;
        std::optional<Mapped> mapped;
        if (is(*current_,Op::Open)) mapped=Mapped::Open;
        if (is(*current_,Op::Chunk)) mapped=Mapped::Chunk;
        if (is(*current_,Op::Close)) mapped=Mapped::Close;
        if (!mapped) return false;
        const auto event = std::exchange(current_, {});
        return streams_.handle_mapped(*event,*mapped);
    }
    std::optional<ScopedStreamLease::Terminal> take_stream(R::Key key) {
        routes_.require_owner();
        if (output_ != Output::ScopedWriter || retains_call(key)) return {};
        return streams_.take(key);
    }
    bool assign_next() {
        routes_.require_owner();
        for (auto& saved : receives_) {
            if (!saved) continue;
            const auto receipt = routes_.assign(*saved);
            if (!receipt) continue;
            switch (routes_.settle_assignment(*receipt)) {
            case R::AssignResult::Delivered:
                assignments_.at(receipt->request.slot) = *receipt;
                saved.reset(); return true;
            case R::AssignResult::Capacity: {
                const auto* route=routes_.find(receipt->request);
                auto& refusal=capacity_refusals_.at(receipt->request.slot);
                const auto still=vm_.scoped_host_request_scope(receipt->owner.task,receipt->sequence);
                if (refusal || !route || route->stop!=R::Result::AdmissionCapacity ||
                    route->owner || route->pending || still!=receipt->owner.scope)
                    throw std::logic_error("V4 capacity refusal lost its canonical unfulfilled Receive");
                refusal=CapacityRefusal{*receipt,route->deadline};
                return false;
            }
            case R::AssignResult::Invalid: throw std::logic_error("invalid lookup VM assignment");
            }
        }
        return false;
    }
    std::optional<R::Receipt> last_assignment(R::Key key) {
        routes_.require_owner();
        if (key.slot >= assignments_.size()) return {};
        const auto& receipt = assignments_[key.slot];
        if (!receipt || receipt->request != key || routes_.delivered_owner(key) != receipt->owner) return {};
        return receipt;
    }
    bool permit() {
        routes_.require_owner();
        if (!current_ || !is(*current_, Op::Permit) || current_->request.arguments.size() != 1) return false;
        const auto receipt = routes_.permit(*current_, current_->request.arguments[0].bits);
        current_.reset();
        return receipt && routes_.settle(*receipt);
    }

    // This consumes the authoritative VM event saved by advance(), not a
    // caller-manufactured event carrying selected operation arguments.
    std::optional<Offer> stage_lookup() {
        routes_.require_owner();
        if (!current_ || !is(*current_, Op::Lookup)) return {};
        auto e = std::exchange(current_, {});
        const auto& args = e->request.arguments;
        auto* slot = args.size() == 2 ? routes_.owned(*e, args[0].bits, R::State::Permitted) : nullptr;
        if (!slot) {
            if (routes_.live_origin(*e))
                vm_.deliver(e->request.sequence, nvm::HostCompletion::failed({nvm::host_error::permission_denied, {}, {}}));
            return {};
        }
        const auto index = static_cast<std::size_t>(slot - routes_.slots_.data());
        if (calls_[index]) throw std::logic_error("aged lookup Call was not retired");
        const auto receipt = routes_.issue(*e, *slot, R::Receipt::Kind::Lookup);
        if (checkpoint(receipt, *slot)) return {};
        if (!scoped_lookup_wire::shaped_key(args[1].bits) || consumed_[index] == receipt.request.generation) {
            slot->pending.reset();
            vm_.deliver(receipt.sequence, nvm::HostCompletion::failed({nvm::host_error::invalid_input, {}, {}}));
            return {};
        }
        consumed_[index] = receipt.request.generation;
        calls_[index] = Offer{receipt, args[1].bits, slot->deadline};
        return calls_[index];
    }

    // The future transport must first verify its authenticated outer call
    // and inner receipt. This tombstone retires once even when VM cancel
    // already consumed the logical wait. An unexpected Return changes nothing.
    Return complete(const Offer& offer, scoped_lookup_wire::Result result) {
        routes_.require_owner();
        const auto index = offer.receipt.request.slot;
        if (index >= calls_.size() || calls_[index] != offer) return Return::Stale;
        if (const auto* error = std::get_if<scoped_lookup_wire::Error>(&result);
            error && !scoped_lookup_wire::shaped(*error)) return Return::Stale;
        routes_.expire();
        auto* slot = routes_.find(offer.receipt.request);
        calls_[index].reset();
        if (!slot || !routes_.can_settle(offer.receipt, *slot, routes_.sample_now()) ||
            checkpoint(offer.receipt, *slot))
            return Return::Retired;
        slot->pending.reset();
        if (const auto* value = std::get_if<std::int64_t>(&result)) {
            vm_.deliver(offer.receipt.sequence, nvm::HostCompletion::ok({std::bit_cast<std::uint64_t>(*value), {}, {}}));
        } else {
            using E = scoped_lookup_wire::Error;
            using namespace nvm::host_error;
            const auto code = std::get<E>(result);
            vm_.deliver(offer.receipt.sequence, nvm::HostCompletion::failed({
                code == E::NotFound ? not_found : code == E::Busy ? busy :
                code == E::Cancelled ? cancelled : other, {}, {}}));
        }
        return Return::Delivered;
    }

    bool cancel(R::Key key) {
        return output_ == Output::ScopedWriter ? streams_.cancel(key) : routes_.cancel(key);
    }
    std::optional<R::Outcome> take(R::Key key) {
        routes_.require_owner();
        if (output_ != Output::ReceiptOnly || retains_call(key))
            return {}; // Retain the VM registry slot while the old wire receipt exists.
        return routes_.take(key);
    }
    bool consume_cancel() {
        routes_.require_owner();
        if (!current_ || current_->kind != nvm::Event::Kind::Cancel) return false;
        const auto event = std::exchange(current_, {});
        return output_ == Output::ScopedWriter ? streams_.cancellation_event(*event) : routes_.cancellation_event(*event);
    }

private:
    friend class ScopedLookupChildBridge;
    friend class ReviewedScopedLookupApp;

    bool retains_call(R::Key key) const {
        return key.slot < calls_.size() && calls_[key.slot] && calls_[key.slot]->receipt.request == key;
    }
    void require_owner() const { routes_.require_owner(); }

    bool valid_offer(const Offer& offer) {
        routes_.require_owner();
        routes_.expire();
        const auto i = offer.receipt.request.slot;
        const auto* route = routes_.find(offer.receipt.request);
        return i < calls_.size() && calls_[i] == offer && route &&
            routes_.can_settle(offer.receipt, *route, routes_.sample_now());
    }
    void abandon_offer(const Offer& offer) {
        routes_.require_owner();
        const auto i = offer.receipt.request.slot;
        if (i >= calls_.size() || calls_[i] != offer)
            throw std::logic_error("abandoned lookup was not owned");
        (void)cancel(offer.receipt.request);
        calls_[i].reset();
    }
    friend class ScopedLookupVmProbe; // Diagnostic output consumer, never installed.
    bool is(const nvm::Event& e, Op op) const {
        return e.kind == nvm::Event::Kind::HostRequest && e.overlapping && !e.started &&
            e.request.import < modes_.size() && profile_.operation(e.request.import) == op;
    }
    bool checkpoint(const R::Receipt& r, R::Slot& slot) {
        if (!vm_.cancel_scoped_app_at_budget_checkpoint(r.owner.task, r.owner.scope, r.sequence)) return false;
        slot.stop = R::Result::BudgetExhausted;
        return true;
    }
    nvm::RunLimits limits(bool enable_escrow) const {
        nvm::RunLimits out;
        out.jit = jit::Mode::Off;
        out.tier = 0;
        out.tier_check_off = "internal lookup v4 receipt fixture";
        out.host_scope_tracking = true;
        out.host_modes = &modes_;
        out.max_steps = ScopedStreamProfileV2::lifetime_steps;
        out.max_heap_cells = 65'536;
        out.max_tasks = 8;
        out.max_pending_requests = ScopedLookupProfileV4::lanes;
        out.scoped_app_request_steps = ScopedStreamProfileV2::request_steps;
        out.scoped_app_cleanup_steps = 512;
        out.scoped_app_checkpoint_margin = 2'816;
        if (enable_escrow) out.scoped_app_credit_lanes=ScopedLookupProfileV4::lanes;
        for (std::size_t i = 0; i < modes_.size(); ++i)
            if (profile_.operation(i) == Op::Receive) out.scoped_app_receive_import = i;
        return out;
    }
    const ScopedLookupProfileV4 profile_;
    const Output output_;
    const std::vector<std::uint8_t> modes_ = std::vector<std::uint8_t>(6, 2);
    nvm::Execution vm_;
    R routes_;
    ScopedAppStreams streams_;
    std::optional<nvm::Event> current_;
    std::array<std::optional<nvm::Event>, ScopedLookupProfileV4::lanes> receives_{};
    std::array<std::optional<Offer>, ScopedLookupProfileV4::lanes> calls_{};
    std::array<std::optional<R::Receipt>, ScopedLookupProfileV4::lanes> assignments_{};
    std::array<std::optional<CapacityRefusal>, ScopedLookupProfileV4::lanes> capacity_refusals_{};
    std::array<std::uint64_t, ScopedLookupProfileV4::lanes> consumed_{};
};

} // namespace neura::server
