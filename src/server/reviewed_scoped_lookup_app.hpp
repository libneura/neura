#pragma once

#include "server/scoped_lookup_child_bridge.hpp"

namespace neura::server {

// Private integration seam for one exact reviewed V4 image, one Tier-0
// Execution, and its scoped writer path. The embedding still owns image
// pinning, process/role authentication, NWM2 retirement and provider debt.
// No listener, route wire profile, OS process launch or provider lives here.
class ReviewedScopedLookupApp final {
public:
    using VM = ScopedLookupVm;
    using Clock = VM::Clock;
    using R = VM::R;
    using Op = VM::Op;
    enum class Drain { Completed, Busy, Expired, Invalid, Failed };
    enum class PermitMode { Immediate, Controlled };
    struct InitialEscrow { std::uint64_t credit,service_reserve; };
    struct ParkedPermit {
        R::Receipt receive;
        R::Receipt permit;
        Clock::time_point deadline;
        bool operator==(const ParkedPermit&) const = default;
    };

    explicit ReviewedScopedLookupApp(std::shared_ptr<const nvr::Image> image,
                                     PermitMode permit_mode=PermitMode::Immediate,
                                     std::optional<InitialEscrow> escrow={})
        : vm_(ScopedLookupProfileV4::verify(std::move(image)),VM::Output::ScopedWriter,escrow.has_value()), bridge_(vm_),
          permit_mode_(permit_mode), initial_escrow_(escrow) {}
    ReviewedScopedLookupApp(const ReviewedScopedLookupApp&)=delete;
    ReviewedScopedLookupApp& operator=(const ReviewedScopedLookupApp&)=delete;

    bool prepare_until(Clock::time_point cutoff) {
        vm_.require_owner();
        if (phase_!=Phase::Starting) return false;
        phase_=Phase::Failed; // An incomplete or invalid startup is never reusable.
        for (unsigned turn=0;turn<slice_limit && Clock::now()<cutoff;++turn) {
            const auto event=vm_.advance();
            if (!idle_event(event)) return false;
            const auto parked=receives();
            if (!parked) return false;
            if (std::ranges::all_of(*parked,[](const auto& one){ return one.has_value(); })) {
                if (!quiescent() || Clock::now()>=cutoff) return false;
                if (initial_escrow_) {
                    // A HostRequest yield alone is not the canonical idle
                    // decision. Advance until both saved Receives are parked
                    // and the VM reports Waiting, before any owner is exposed.
                    if (!event || event->kind!=nvm::Event::Kind::Waiting) continue;
                    std::array<nvm::Execution::ScopedAppReceive,ScopedLookupProfileV4::lanes> pending{};
                    std::ranges::transform(*parked,pending.begin(),[](const auto& r) {
                        return nvm::Execution::ScopedAppReceive{r->task,r->sequence};
                    });
                    if (!vm_.vm_.enable_scoped_app_escrow(1,initial_escrow_->credit,initial_escrow_->service_reserve,pending) ||
                        Clock::now()>=cutoff) return false;
                }
                phase_=Phase::Ready;
                return true;
            }
        }
        return false;
    }

    std::optional<ScopedAppStreams::Admission> enqueue_stream(std::string_view target,Clock::time_point deadline,
                                                              std::string staged_body) {
        vm_.require_owner();
        if (phase_!=Phase::Ready) return {};
        // Only the embedding can authorize the peer/route and anchored
        // deadline. Registry enforces the bounded complete staged body.
        return vm_.enqueue_stream(target,deadline,std::move(staged_body));
    }

    bool assign_next() { require_ready(); return vm_.assign_next(); }
    std::optional<nvm::Execution::ScopedAppEscrowCut> escrow_cut() const {
        require_ready();
        return vm_.vm_.scoped_app_escrow_cut();
    }

    bool idle_escrow_boundary() {
        require_ready();
        if (!initial_escrow_ || !vm_.current_ || vm_.current_->kind!=nvm::Event::Kind::Waiting || !quiescent())
            return false;
        const auto idle=receives();
        return idle && std::ranges::all_of(*idle,[](const auto& r){return r.has_value();});
    }

    std::optional<nvm::Execution::ScopedAppCredit> renew_idle_escrow(std::uint64_t generation,std::uint64_t credit) {
        require_ready();
        if (!initial_escrow_ || !quiescent()) return {};
        const auto idle=receives();
        if (!idle || std::ranges::any_of(*idle,[](const auto& r){return !r;})) return {};
        std::array<nvm::Execution::ScopedAppReceive,ScopedLookupProfileV4::lanes> pending{};
        std::ranges::transform(*idle,pending.begin(),[](const auto& r) {
            return nvm::Execution::ScopedAppReceive{r->task,r->sequence};
        });
        // Canonical Machine checks the quiescent scheduler, monotone
        // control generation, escrow, exact receivers and hard ceiling.
        return vm_.vm_.renew_scoped_app_credit(generation,credit,pending);
    }

    // VM-local durable witness for this admitted input, independent of
    // sibling credit changes after the mint decision. This is neither
    // an actual App owner nor a transport/HTTP terminal. The transport
    // must separately bind the original outer key and deadline.
    std::optional<VM::CapacityRefusal> admission_refusal(R::Key key) const {
        require_ready();
        if (!initial_escrow_ || key.slot>=vm_.capacity_refusals_.size()) return {};
        const auto& retained=vm_.capacity_refusals_[key.slot];
        return retained && retained->attempted_receive.request==key ? retained : std::nullopt;
    }

    // Transfer retirement only for the exact original witness. This
    // may be called during cleanup after expiry but grants no response
    // authority. A future wire owner can retain the witness until Ack.
    bool settle_admission_refusal(const VM::CapacityRefusal& refusal) {
        const auto key=refusal.attempted_receive.request;
        if (admission_refusal(key)!=refusal) return false;
        const auto* slot=vm_.routes_.find(key);
        if (!slot || slot->stop!=R::Result::AdmissionCapacity || slot->owner || slot->pending ||
            vm_.last_assignment(key)) return false;
        const auto terminal=vm_.take_stream(key);
        if (!terminal) return false;
        if (*terminal!=ScopedStreamLease::Terminal::AbortedBeforePublication)
            throw std::logic_error("refused V4 escrow unexpectedly authorized a writer");
        vm_.capacity_refusals_[key.slot].reset();
        return true;
    }

    bool take_admission_refusal(R::Key key) {
        const auto refusal=admission_refusal(key);
        return refusal && settle_admission_refusal(*refusal);
    }
    std::optional<nvm::Event> advance() {
        require_ready();
        const auto event=vm_.advance();
        if (event && (event->timer || event->kind==nvm::Event::Kind::Completed ||
                      event->kind==nvm::Event::Kind::Trapped)) phase_=Phase::Failed;
        return event;
    }
    bool is(const nvm::Event& event,Op operation) const {
        vm_.require_owner();
        return vm_.is(event,operation);
    }
    bool permit() { require_ready(); return permit_mode_==PermitMode::Immediate && vm_.permit(); }

    // Private VM-only phase seam. A transport still has to authenticate and
    // order its own one-shot decision; these values do not grant that authority.
    // Register from the current canonical HostRequest before advancing another
    // slice. Until disposition, neither Lookup nor a writer can use this route.
    std::optional<ParkedPermit> park_current_permit(R::Key key) {
        require_ready();
        if (permit_mode_!=PermitMode::Controlled || key.slot>=permits_.size() ||
            permits_[key.slot] || !vm_.current_) return {};
        const auto receive=vm_.last_assignment(key);
        const auto& event=*vm_.current_;
        if (!receive || !vm_.is(event,Op::Permit) || event.request.arguments.size()!=1 ||
            receive->owner!=vm_.routes_.live_origin(event) || receive->sequence==event.request.sequence) return {};
        // The Registry matches the guest token, canonical scope and original
        // deadline before issuing the Permit. Check the token's actual origin
        // against the route selected by the embedding before changing state.
        const auto token=event.request.arguments.front().bits;
        const auto* route=vm_.routes_.find(key);
        if (!route || route->order!=token) return {};
        const auto receipt=vm_.routes_.permit(event,token);
        if (!receipt || receipt->request!=key || receipt->owner!=receive->owner)
            throw std::logic_error("controlled Permit did not park its canonical route");
        const auto deadline=route->deadline;
        vm_.current_.reset();
        const ParkedPermit parked{*receive,*receipt,deadline};
        permits_[key.slot]=PendingPermit{parked};
        return parked;
    }

    bool grant_parked_permit(const ParkedPermit& permit) {
        require_ready();
        auto* pending=find_permit(permit);
        if (!pending || pending->phase!=PermitPhase::Parked ||
            vm_.routes_.permit_deadline(permit.permit)!=permit.deadline ||
            !vm_.routes_.settle(permit.permit)) return false;
        permits_[permit.permit.request.slot].reset();
        return true;
    }

    bool abort_parked_permit(const ParkedPermit& permit) {
        require_ready();
        auto* pending=find_permit(permit);
        if (!pending || pending->phase!=PermitPhase::Parked ||
            vm_.routes_.permit_deadline(permit.permit)!=permit.deadline ||
            !vm_.cancel(permit.permit.request)) return false;
        pending->phase=PermitPhase::Aborting;
        return true;
    }

    bool consume_parked_permit_cancel(const ParkedPermit& permit) {
        require_ready();
        auto* pending=find_permit(permit);
        if (!pending || pending->phase!=PermitPhase::Aborting || !vm_.current_ ||
            vm_.current_->kind!=nvm::Event::Kind::Cancel || vm_.current_->sequence!=permit.permit.sequence ||
            !vm_.consume_cancel()) return false;
        pending->phase=PermitPhase::Cancelled;
        return true;
    }

    bool take_aborted_permit(const ParkedPermit& permit) {
        require_ready();
        const auto* pending=find_permit(permit);
        if (!pending || pending->phase!=PermitPhase::Cancelled) return false;
        const auto terminal=vm_.take_stream(permit.permit.request);
        if (!terminal) return false;
        if (*terminal!=ScopedStreamLease::Terminal::AbortedBeforePublication)
            throw std::logic_error("aborted Permit unexpectedly published a response");
        permits_[permit.permit.request.slot].reset();
        return true;
    }

    bool offer_stream() { require_ready(); return vm_.offer_stream(); }
    bool consume_cancel() {
        require_ready();
        if (vm_.current_ && std::ranges::any_of(permits_,[&](const auto& pending) {
            return pending && pending->identity.permit.sequence==vm_.current_->sequence;
        })) return false;
        return vm_.consume_cancel();
    }
    std::optional<R::Receipt> last_assignment(R::Key route) { require_ready(); return vm_.last_assignment(route); }
    std::optional<VM::Offer> stage_lookup() { require_ready(); return vm_.stage_lookup(); }
    std::optional<ScopedStreamLease::Terminal> take_stream(R::Key route) {
        require_ready();
        if (route.slot<permits_.size() && (permits_[route.slot] || vm_.capacity_refusals_[route.slot])) return {};
        return vm_.take_stream(route);
    }
    ScopedLookupChildBridge& bridge() { require_ready(); return bridge_; }

    // The embedding stops admission and retires live routes/wire receipts
    // before invoking this final VM drain. Busy/expired-before-entry has
    // no side effects. Once entered, only an actual Completed(0) is clean;
    // a deadline, bounded work exhaustion or any new non-Receive effect
    // makes this instance terminal and the caller must supervise teardown.
    Drain drain_idle_until(Clock::time_point cutoff) {
        vm_.require_owner();
        if (phase_!=Phase::Ready) return Drain::Invalid;
        if (Clock::now()>=cutoff) return Drain::Expired;
        if (!quiescent()) return Drain::Busy;
        if (!receives()) { phase_=Phase::Failed; return Drain::Failed; }

        phase_=Phase::Failed;
        vm_.streams_.begin_drain(cutoff);
        unsigned delivered=0;
        for (unsigned turn=0;turn<slice_limit && Clock::now()<cutoff;++turn) {
            const auto parked=receives();
            if (!parked) return Drain::Failed;
            for (std::size_t i=0;i<parked->size();++i) {
                if (!(*parked)[i]) continue;
                if (Clock::now()>=cutoff) return Drain::Expired;
                const auto& idle=*(*parked)[i];
                vm_.vm_.deliver(idle.sequence,nvm::HostCompletion::failed({nvm::host_error::cancelled,{},{}}));
                vm_.receives_[i].reset();
                ++delivered;
            }
            const auto event=vm_.advance();
            if (event && event->kind==nvm::Event::Kind::Completed) {
                if (Clock::now()>=cutoff) return Drain::Expired;
                if (!delivered || event->status!=0 || !bridge_.quiescent() || std::ranges::any_of(vm_.receives_,[](const auto& r){ return r.has_value(); }))
                    return Drain::Failed;
                phase_=Phase::Closed;
                return Drain::Completed;
            }
            if (!idle_event(event)) return Drain::Failed;
        }
        return Clock::now()>=cutoff ? Drain::Expired : Drain::Failed;
    }

private:
    friend class ScopedLookupVmProbe;
    enum class Phase { Starting, Ready, Failed, Closed };
    enum class PermitPhase { Parked, Aborting, Cancelled };
    struct PendingPermit {
        ParkedPermit identity;
        PermitPhase phase=PermitPhase::Parked;
    };
    PendingPermit* find_permit(const ParkedPermit& permit) {
        const auto slot=permit.permit.request.slot;
        if (slot>=permits_.size() || !permits_[slot] || permits_[slot]->identity!=permit) return nullptr;
        return &*permits_[slot];
    }
    static constexpr unsigned slice_limit = 2048;
    struct Parked { std::uint64_t task, scope, sequence; };
    using Receives = std::array<std::optional<Parked>,ScopedLookupProfileV4::lanes>;

    void require_ready() const {
        vm_.require_owner();
        if (phase_!=Phase::Ready) throw std::logic_error("reviewed lookup App is not ready");
    }

    bool quiescent() {
        return !vm_.vm_.scoped_host_run_failed() && bridge_.quiescent() && vm_.streams_.quiescent() &&
               std::ranges::none_of(vm_.calls_,[](const auto& c){ return c.has_value(); }) &&
               std::ranges::none_of(permits_,[](const auto& p){ return p.has_value(); }) &&
               std::ranges::none_of(vm_.capacity_refusals_,[](const auto& r){ return r.has_value(); });
    }

    bool idle_event(const std::optional<nvm::Event>& event) const {
        using Kind = nvm::Event::Kind;
        return !event || (!event->timer && (event->kind==Kind::Poll || event->kind==Kind::Waiting ||
            (vm_.is(*event,Op::Receive) && event->request.arguments.empty())));
    }

    // Validate all saved Receives before fulfilling any of them. These are
    // authoritative parked task/scope/sequence identities; a guessed request
    // token or a diagnostic task count is never enough to become Ready.
    std::optional<Receives> receives() const {
        Receives result{};
        for (std::size_t i=0;i<vm_.receives_.size();++i) {
            const auto& event=vm_.receives_[i];
            if (!event) continue;
            const auto scope=vm_.vm_.scoped_host_request_scope(event->task,event->request.sequence);
            if (!vm_.is(*event,Op::Receive) || !event->request.arguments.empty() || !event->task || !scope ||
                !vm_.vm_.scoped_host_task_live(event->task,scope)) return {};
            for (const auto& earlier:result)
                if (earlier && (earlier->task==event->task || earlier->scope==scope ||
                    earlier->sequence==event->request.sequence)) return {};
            result[i]=Parked{event->task,scope,event->request.sequence};
        }
        return result;
    }

    VM vm_;
    ScopedLookupChildBridge bridge_;
    const PermitMode permit_mode_;
    const std::optional<InitialEscrow> initial_escrow_;
    std::array<std::optional<PendingPermit>,ScopedLookupProfileV4::lanes> permits_{};
    Phase phase_=Phase::Starting;
};

} // namespace neura::server
