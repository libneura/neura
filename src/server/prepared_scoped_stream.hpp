#pragma once

#ifdef __linux__
#include "nvm/machine.hpp"
#include "server/http_connection.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/private_app_lifecycle.hpp"

#include <array>
#include <mutex>
#include <string_view>
#include <utility>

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
    std::optional<nvm::Execution::ScopedAppCredit> enable_request_escrow(std::uint64_t credit);
    struct ExecutionHeadroom {
        std::uint64_t charged, limit;
        std::optional<nvm::Execution::ScopedAppEscrowCut> escrow{};
        std::uint64_t escrow_refusals = 0;
    };
    // Read-only observation; requires current authenticated leased V3 child.
    std::optional<ExecutionHeadroom> observe_execution_headroom(Clock::time_point deadline);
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

// One private staged V3 slot, bound to one immutable approved image.
// An embedding supplies the HTTP owner and recovery policy. This type never
// retries requests, carries state across a crash, or starts an unapproved role.
// The embedding must join its connection owners before destroying this object.
class RecoverableScopedDuplex {
public:
    using Worker = PreparedScopedStreamSupervisor;
    using Lifecycle = RetainedPrivateApp;
    using Clock = Worker::Clock;
    using Result = Worker::Result;
    enum class Phase { Ready, Draining, Graceful, Forced, Lost, Replacing };
    struct Snapshot {
        std::uint64_t generation; // Controller-local; not a PID/wire/request ID.
        Phase phase;
        pid_t pid; // Diagnostic only.
        std::size_t connection_owners;
        Worker::DuplexSnapshot worker{};
    };

    // An operator pins bytes for this one no-external-provider retained
    // root role. No cold-request/snapshot/lookup profile can use this
    // approval, and a digest is neither a signature nor OS confinement.
    class RetainedApproval {
    public:
        static constexpr auto role=Lifecycle::role;
        static constexpr auto initialization=Lifecycle::initialization;
        static RetainedApproval pin(const std::filesystem::path&,std::string_view manifest);
        bool binds_transport_generation() const { return exact_generation_; }
    private:
        friend class RecoverableScopedDuplex;
        RetainedApproval(PreparedScopedStreamImage image,bool exact_generation)
            : image_(std::move(image)),exact_generation_(exact_generation) {}
        PreparedScopedStreamImage image_;
        const bool exact_generation_;
    };

    explicit RecoverableScopedDuplex(RetainedApproval);
    // Historical low-level embedding, not an operator manifest entry.
    explicit RecoverableScopedDuplex(PreparedScopedStreamImage);
    RecoverableScopedDuplex(const RecoverableScopedDuplex&) = delete;
    RecoverableScopedDuplex& operator=(const RecoverableScopedDuplex&) = delete;

    Result serve_duplex_loopback(const http::RequestHead&, http::RequestBody&, http::ResponseWriter&,
                                 std::string_view peer, Clock::time_point deadline,
                                 const std::function<bool()>& disconnected = {});
    // A trusted host freezes the current generation when it accepts the
    // transport. A request from that exact TCP owner may not silently pick
    // up authority from an explicitly replaced App.
    Result serve_bound_duplex_loopback(std::uint64_t accepted_generation,const http::RequestHead&,
                                      http::RequestBody&,http::ResponseWriter&,std::string_view peer,
                                      Clock::time_point deadline,const std::function<bool()>& disconnected = {});
    Snapshot snapshot() const;
    bool renew_lifecycle(std::uint64_t generation, Clock::time_point deadline);
    std::optional<nvm::Execution::ScopedAppCredit> grant_execution_credit(std::uint64_t generation, std::uint64_t steps);
    std::optional<nvm::Execution::ScopedAppCredit> enable_request_escrow(std::uint64_t generation, std::uint64_t credit);
    std::optional<Worker::ExecutionHeadroom> observe_execution_headroom(std::uint64_t generation, Clock::time_point deadline);
    // Terminal owner stop is distinct from a worker loss. It cannot be reversed.
    void begin_drain(Clock::time_point cutoff);
    // Requires owner stop; joins the exact child before returning its
    // terminal phase. HTTP owner threads remain the embedding's responsibility.
    Phase join_drained();
    // One explicit replacement attempt. An authenticated startup exception
    // is propagated with the controller left closed, never falling back.
    bool replace_lost(std::uint64_t generation);

private:
    struct ConnectionOwner {
        RecoverableScopedDuplex& controller;
        ~ConnectionOwner();
    };
    Result serve_generation(std::optional<std::uint64_t>,const http::RequestHead&,http::RequestBody&,
                            http::ResponseWriter&,std::string_view,Clock::time_point,const std::function<bool()>&);
    static Phase status(Worker::Phase);
    Worker* ready(std::uint64_t generation) const;

    const PreparedScopedStreamImage image_;
    // Control serializes generation-specific management and replacement only;
    // connection owners and diagnostics take only the short state lock.
    std::mutex control_;
    mutable std::mutex state_lock_;
    std::unique_ptr<Worker> worker_;
    std::uint64_t generation_ = 1;
    std::size_t connection_owners_ = 0;
    bool replacing_ = false, stopping_ = false;
};

int run_prepared_scoped_stream_child(int argc, char** argv);

} // namespace neura::server
#endif
