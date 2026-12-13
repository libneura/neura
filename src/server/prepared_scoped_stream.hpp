#pragma once

#ifdef __linux__
#include "nvm/machine.hpp"
#include "server/http_connection.hpp"
#include "server/prepared_mux_worker.hpp"

#include <array>

namespace neura::server {

class PreparedScopedStreamImage {
public:
    static PreparedScopedStreamImage pin(const std::filesystem::path&, const worker::ImageDigest&);
    PreparedScopedStreamImage(PreparedScopedStreamImage&&) noexcept = default;

private:
    friend class PreparedScopedStreamSupervisor;
    explicit PreparedScopedStreamImage(worker::PreparedMuxImage image) : image_(std::move(image)) {}
    worker::PreparedMuxImage image_;
};

// Bounded, private two-lane reviewed stream-v2 process. Deadline grants
// renew without extending any admitted request or resetting the VM's
// lifetime limits. No automatic process restart, installed route, or retry.
// The caller keeps this instance alive through every HTTP responder and join.
class PreparedScopedStreamSupervisor {
public:
    using Clock = worker::Clock;
    enum class Phase { Ready, Draining, Graceful, Forced, Lost };
    enum class Result { Complete, Truncated, Unavailable };

    static std::unique_ptr<PreparedScopedStreamSupervisor> prepare(const PreparedScopedStreamImage&);
    // Separately authenticated relative-clock role. Startup includes the
    // initial bounded handshake; only an explicit owner renews it.
    static std::unique_ptr<PreparedScopedStreamSupervisor> prepare_leased(const PreparedScopedStreamImage&);
    static std::unique_ptr<PreparedScopedStreamSupervisor> prepare_duplex(const PreparedScopedStreamImage&);
    bool renew_lifecycle(Clock::time_point until);
    // Replaces only the bounded scoped execution sub-ceiling. This cannot
    // charge an idle token into an active HTTP request or reset lifetime usage.
    std::optional<nvm::Execution::ScopedAppCredit> grant_execution_credit(std::uint64_t steps);
    ~PreparedScopedStreamSupervisor();
    PreparedScopedStreamSupervisor(const PreparedScopedStreamSupervisor&) = delete;
    PreparedScopedStreamSupervisor& operator=(const PreparedScopedStreamSupervisor&) = delete;

    // Only on the corresponding HTTP/1 writer owner. The embedding owns
    // actual peer, Host, parser limits and plain loopback listener policy.
    Result serve_loopback(const http::RequestHead&, http::ResponseWriter&, std::string_view peer,
                          Clock::time_point deadline, const std::function<bool()>& disconnected = {});
    // Private V3 staged known-length input plus existing scoped output.
    // The actual HTTP/1 connection owner supplies a wakeable body source.
    Result serve_duplex_loopback(const http::RequestHead&, http::RequestBody&, http::ResponseWriter&,
                                 std::string_view peer, Clock::time_point deadline,
                                 const std::function<bool()>& disconnected = {});
    struct DuplexSnapshot {
        struct Route {
            enum class Phase { Free, Queued, Staging, AwaitingVm, Delivered, Retired };
            std::uint64_t generation = 0; // numeric process-local route, not HTTP identity
            Phase phase = Phase::Free;
            std::size_t staged_bytes = 0;
            bool writer = false;
        };
        std::size_t owned, uploading, unconfirmed, confirmed_active, writers;
        std::size_t confirmed_total, retired_before_vm, lost, staged_bytes, staged_input_peak, chunk_peak;
        std::array<Route, 2> routes{};
    };
    DuplexSnapshot duplex_snapshot() const;
    void begin_drain(Clock::time_point);
    Phase phase() const;
    std::size_t retained_requests() const;
    Phase join();
    pid_t process_identity() const noexcept; // diagnostics, not a signaling handle

private:
    PreparedScopedStreamSupervisor(worker::PreparedMuxProcess, Clock::time_point started, Clock::time_point ready_by,
                                   bool leased, bool duplex = false);
    struct State;
    std::unique_ptr<State> state_;
};

int run_prepared_scoped_stream_child(int argc, char** argv);

} // namespace neura::server
#endif
