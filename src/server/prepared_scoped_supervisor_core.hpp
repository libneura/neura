#pragma once

#ifdef __linux__

#include "server/prepared_scoped_supervisor.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/prepared_scoped_relay.hpp"

#include <algorithm>
#include <exception>
#include <thread>

namespace neura::server {

namespace detail {
using namespace std::chrono_literals;

struct NoScopedReapHook {
    void operator()() const noexcept {}
};

// Shared ownership and reactor implementation; configurable policies are
// only needed by diagnostic instantiations. The concrete App supervisor
// below has neither a runtime provider hook nor a transport/fault hook.
template<class BodyEnd = ScopedBodyEndReady, class BeforeReap = NoScopedReapHook>
class ScopedSupervisorCore {
public:
    using Phase = ScopedServicePhase;
    using Clock = worker::Clock;
    using MuxClock = worker::MuxClock;
    using PreparedMuxProcess = worker::PreparedMuxProcess;

    ScopedSupervisorCore(PreparedMuxProcess launched, std::uint32_t ingress_slots, Clock::time_point ready_by,
                         Clock::time_point watchdog = Clock::time_point::max(), BeforeReap before_reap = {})
        : process(std::move(launched)), original_pid(process.pid()),
          mailbox(std::make_shared<HttpWriterMailbox>(ingress_slots, 1024, 1024, credits(ingress_slots), true)),
          anchors(process.receive_anchors(ready_by)), anchor_received(MuxClock::now().value()),
          relay(process.release_socket(), mailbox, anchors, anchor_received),
          reactor([this, watchdog, before_reap = std::move(before_reap)] { supervise(watchdog, before_reap); }) {}

    ~ScopedSupervisorCore() {
        if (!reactor.joinable()) return;
        begin_drain(Clock::now());
        reactor.join();
    }

    void begin_drain(Clock::time_point hard_deadline) { relay.begin_drain(hard_deadline); }

    Phase state() const {
        const auto phase = phase_.load();
        return phase == Phase::Ready && relay.drain_deadline() ? Phase::Draining : phase;
    }

    Phase join() {
        if (reactor.joinable()) reactor.join();
        return state();
    }

    PreparedMuxProcess process;
    const pid_t original_pid;
    std::shared_ptr<HttpWriterMailbox> mailbox;
    MuxClock::Anchors anchors;
    const std::uint64_t anchor_received;
    PreparedScopedRelay<BodyEnd> relay;
    std::exception_ptr failure{};

private:
    void supervise(Clock::time_point watchdog, const BeforeReap& before_reap) {
        using HardDrain = typename PreparedScopedRelay<BodyEnd>::HardDrain;
        Phase outcome = Phase::Lost;
        try {
            relay.run(watchdog);
            phase_.store(Phase::Reaping);
            // Control ACK and EOF are necessary, not equivalent to a
            // clean process exit. The same hard deadline covers reaping
            // and can still be shortened after the socket handshake.
            const auto reap_watchdog = Clock::now() + 2s;
            while (process.pid() > 0) {
                const auto now = Clock::now();
                const auto cutoff = relay.drain_deadline().value_or(Clock::time_point::max());
                if (now >= cutoff) throw HardDrain();
                if (now >= reap_watchdog) throw std::runtime_error("scoped worker did not exit after drain");
                if (process.reap_until(std::min({cutoff, reap_watchdog, now + 1ms}))) {
                    phase_.store(Phase::Graceful);
                    return;
                }
            }
            throw std::runtime_error("scoped worker exited with an abnormal status after drain");
        } catch (const HardDrain&) {
            failure = std::current_exception();
            outcome = Phase::Forced;
        } catch (...) {
            failure = std::current_exception();
        }

        mailbox->begin_drain();
        phase_.store(Phase::Reaping);
        if (outcome == Phase::Lost) {
            try {
                before_reap();
                const auto default_reap = Clock::now() + 100ms;
                (void)process.reap_until(std::min(default_reap, relay.drain_deadline().value_or(default_reap)));
            } catch (...) {}
        }
        process.terminate(); // Reap is the physical credit release barrier.
        relay.fail_physical();
        phase_.store(outcome);
    }

    static nvm::ResourceBudget credits(std::uint32_t slots) {
        if (!slots || slots > scoped_wire::app_slots + 1)
            throw std::invalid_argument("invalid owned scoped relay capacity");
        nvm::ResourceAmounts cap{};
        cap[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = slots;
        cap[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = slots * 2048;
        return nvm::ResourceBudget(cap);
    }

    std::atomic<Phase> phase_{Phase::Ready};
    std::jthread reactor;
};

} // namespace detail

} // namespace neura::server
#endif // __linux__
