#pragma once

#include "server/scoped_app_streams.hpp"

namespace neura::server {

// A single owned reference VM for the exact verified streaming App image.
// This is an internal embedding seam, not a listener, authenticated worker
// role, replay capability, or proof of general multicore support.
class ScopedStreamingAppV2 {
public:
    using Clock = ScopedAppStreams::Clock;
    using Admission = ScopedAppStreams::Admission;
    using Key = ScopedAppRegistry::Key;

    explicit ScopedStreamingAppV2(std::shared_ptr<const nvr::Image> image, bool supervised_credits = false, bool duplex = false)
        : profile_(duplex ? ScopedStreamProfileV2::verify_duplex(std::move(image)) : ScopedStreamProfileV2::verify(std::move(image))),
          modes_(profile_.imports(), 2),
          vm_(profile_.image(), std::span<const std::string>{}, limits(supervised_credits)),
          routes_(vm_, ScopedStreamProfileV2::lanes), streams_(routes_, profile_) {
        receiving_.reserve(ScopedStreamProfileV2::lanes);
    }

    ScopedStreamingAppV2(const ScopedStreamingAppV2&) = delete;
    ScopedStreamingAppV2& operator=(const ScopedStreamingAppV2&) = delete;

    bool ready() const { return ready_ && !draining_ && !failed_ && !completed_; }
    bool completed() const { return completed_; }
    bool failed() const { return failed_; }
    // The single worker owner samples this only between VM slices.
    std::uint64_t charged_steps() const { return vm_.steps(); }
    std::optional<nvm::Execution::ScopedAppEscrowCut> escrow_cut() const { return vm_.scoped_app_escrow_cut(); }
    std::uint64_t escrow_refusals() const { return escrow_refusals_; }

    std::optional<Admission> enqueue(std::string_view target, Clock::time_point deadline, std::optional<std::string> body = {}) {
        if (!ready()) return {};
        return streams_.enqueue(target, deadline, std::move(body));
    }

    std::optional<ScopedStreamLease::Terminal> take(Key key) { return streams_.take(key); }
    bool cancel(Key key) { return streams_.cancel(key); }
    std::optional<ScopedAppRegistry::Origin> delivered_owner(Key key) const { return routes_.delivered_owner(key); }

    std::optional<nvm::Execution::ScopedAppCredit> grant_execution_credit(std::uint64_t generation, std::uint64_t credit,
                                                                         std::uint64_t service_reserve = 0) {
        if (generation <= credit_generation_ || !credit || credit > nvm::Execution::max_scoped_app_credit) return {};
        credit_generation_ = generation;
        if (!ready() || !streams_.quiescent() || receiving_.size() != ScopedStreamProfileV2::lanes) return {};
        std::array<nvm::Execution::ScopedAppReceive, ScopedStreamProfileV2::lanes> pending;
        std::ranges::transform(receiving_, pending.begin(), [](const auto& event) {
            return nvm::Execution::ScopedAppReceive{event.task, event.request.sequence};
        });
        if (service_reserve) {
            if (!profile_.duplex()) return {};
            return vm_.enable_scoped_app_escrow(generation, credit, service_reserve, pending);
        }
        return vm_.renew_scoped_app_credit(generation, credit, pending);
    }

    void begin_drain(Clock::time_point cutoff) {
        draining_ = true;
        streams_.begin_drain(cutoff);
    }

    void step() {
        streams_.service();
        if (failed_ || completed_) return;
        for (auto it = receiving_.begin(); it != receiving_.end();) {
            if (auto assignment = routes_.assign(*it)) {
                switch (routes_.settle_assignment(*assignment)) {
                case ScopedAppRegistry::AssignResult::Delivered: it = receiving_.erase(it); break;
                case ScopedAppRegistry::AssignResult::Capacity:
                    if (escrow_refusals_ == UINT64_MAX) { fail(); return; }
                    ++escrow_refusals_;
                    ++it; // Preserve the exact guest Receive.
                    break;
                case ScopedAppRegistry::AssignResult::Invalid: fail(); return;
                }
            } else if (draining_) {
                vm_.deliver(it->request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
                it = receiving_.erase(it);
            } else ++it;
        }
        const auto event = vm_.advance_slice(64);
        if (!event) return;
        switch (event->kind) {
        case nvm::Event::Kind::HostRequest: {
            using Op = ScopedStreamProfileV2::Operation;
            const auto scope = vm_.scoped_host_request_scope(event->task, event->request.sequence);
            if (!scope) { fail(); return; }
            switch (profile_.operation(event->request.import)) {
            case Op::Receive:
                if (receiving_.size() >= ScopedStreamProfileV2::lanes ||
                    std::ranges::any_of(receiving_, [&](const nvm::Event& other) {
                        return vm_.scoped_host_request_scope(other.task, other.request.sequence) == scope;
                    })) { fail(); return; }
                receiving_.push_back(*event);
                if (receiving_.size() == ScopedStreamProfileV2::lanes) ready_ = true;
                break;
            case Op::Permit: {
                auto permit = routes_.permit(*event, event->request.arguments.at(0).bits);
                if (!permit) {
                    vm_.deliver(event->request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
                } else if (!routes_.settle(*permit)) routes_.expire();
                break;
            }
            default:
                if (!streams_.handle(*event)) fail();
                break;
            }
            break;
        }
        case nvm::Event::Kind::Cancel:
            if (!streams_.cancellation_event(*event)) fail();
            break;
        case nvm::Event::Kind::Completed:
            if (!draining_ || event->status) fail();
            else completed_ = true;
            break;
        case nvm::Event::Kind::Waiting: case nvm::Event::Kind::Poll:
            if (event->timer) fail();
            break;
        case nvm::Event::Kind::Trapped:
            fail();
            break;
        }
    }

private:
    nvm::RunLimits limits(bool supervised_credits) const {
        nvm::RunLimits limits;
        limits.jit = jit::Mode::Off;
        limits.tier = 0;
        limits.tier_check_off = profile_.duplex() ? "internal private scoped duplex v3" : "internal private scoped stream v2";
        limits.host_scope_tracking = true;
        limits.host_modes = &modes_;
        limits.max_steps = ScopedStreamProfileV2::lifetime_steps;
        limits.max_heap_cells = 65'536;
        limits.max_tasks = 8;
        limits.max_pending_requests = ScopedStreamProfileV2::lanes;
        if (supervised_credits) limits.scoped_app_credit_lanes = ScopedStreamProfileV2::lanes;
        limits.scoped_app_request_steps = ScopedStreamProfileV2::request_steps;
        limits.scoped_app_cleanup_steps = 512;
        limits.scoped_app_checkpoint_margin = 2'816;
        for (std::size_t i = 0; i < profile_.imports(); ++i)
            if (profile_.operation(i) == ScopedStreamProfileV2::Operation::Receive) limits.scoped_app_receive_import = i;
        return limits;
    }

    void fail() {
        failed_ = true;
        begin_drain(Clock::now());
        streams_.service();
    }

    const ScopedStreamProfileV2 profile_;
    const std::vector<std::uint8_t> modes_;
    nvm::Execution vm_;
    ScopedAppRegistry routes_;
    ScopedAppStreams streams_;
    std::vector<nvm::Event> receiving_;
    std::uint64_t credit_generation_ = 0, escrow_refusals_ = 0;
    bool ready_ = false, draining_ = false, completed_ = false, failed_ = false;
};

} // namespace neura::server
