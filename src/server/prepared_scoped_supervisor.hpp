#pragma once

#ifdef __linux__

#include "server/http_writer_mailbox.hpp"
#include "server/prepared_mux_worker.hpp"

namespace neura::server {

enum class ScopedServicePhase { Ready, Draining, Reaping, Graceful, Forced, Lost };

// Internal single-incarnation lifecycle, not an installed service route.
// A dedicated embedding must recognize the reviewed self-exec child entry
// and supply an explicitly approved sealed image. No arbitrary provider,
// process path, relay hook or raw physical mailbox access is accepted.
class PreparedScopedSupervisor {
public:
    using Clock = worker::Clock;
    using Phase = ScopedServicePhase;
    struct Options {
        std::uint32_t ingress_slots = 3;
        std::chrono::milliseconds startup_timeout{2000};
    };

    static std::unique_ptr<PreparedScopedSupervisor> prepare(const worker::PreparedMuxImage&, Options);
    ~PreparedScopedSupervisor();
    PreparedScopedSupervisor(const PreparedScopedSupervisor&) = delete;
    PreparedScopedSupervisor& operator=(const PreparedScopedSupervisor&) = delete;

    // The embedder owns the HTTP/1 cleartext loopback transport policy,
    // including verified numeric peer, Host validation, header limits and deadlines. Call
    // only from this writer's owner; retain the supervisor until responders
    // return. The reactor never receives a writer or disconnect callback.
    void serve_loopback(const http::RequestHead&, http::ResponseWriter&, std::string_view peer,
                        Clock::time_point deadline, const std::function<bool()>& disconnected = {}) const;

    Phase phase() const;
    bool ready() const;
    PreparedAppCounters telemetry() const;
    void begin_drain(Clock::time_point hard_deadline);

    // One supervising caller joins after drain (or after observed loss).
    Phase join();

private:
    PreparedScopedSupervisor(worker::PreparedMuxProcess, Options, Clock::time_point);
    struct State;
    std::unique_ptr<State> state_;
};

// Dedicated opt-in self-exec dispatch only. The existing prepared-worker
// bootstrap validates the reviewed selector, parent credentials, pinned
// sealed image, exact profile, and confinement before announcing Ready.
int run_prepared_scoped_supervisor_child(int argc, char** argv);

} // namespace neura::server
#endif // __linux__
