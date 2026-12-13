#pragma once

#ifdef __linux__

#include "server/http_writer_mailbox.hpp"
#include "server/prepared_mux_worker.hpp"

namespace neura::server::worker {

// Internal host-owned lifecycle for a single trusted-pinned App process.
// No client descriptors, responder callbacks, credentials or worker v1
// state enter it. The caller owns the HTTP policy and responder threads.
class PreparedMuxSupervisor {
public:
    struct Options {
        std::uint32_t mailbox_slots = 3;
        std::size_t requests_per_process = MuxClock::anchor_count;
        std::chrono::milliseconds startup_timeout{2000};
    };
    struct Status {
        std::uint64_t generations, reaped, assigned, retired, lost;
        bool accepting;
        pid_t process; // diagnostic only; not a stable signaling handle
    };

    // The mailbox fields share one coherent lock snapshot. Process
    // counters are separately sampled reactor events; compare conservation
    // between the two only after join/no further mutation.
    enum class ProcessPhase { Starting, Ready, Reaping, NoProcess, Draining, Stopped };
    struct Telemetry {
        PreparedAppCounters requests;
        std::uint64_t generations, reaped;
        bool accepting;
        ProcessPhase phase;
        std::uint64_t unexpected_exits, restarted, startup_failures, lost_assignments;
        std::uint32_t pending_fixture_permits; // zero in the installed profile
    };

    PreparedMuxSupervisor(std::filesystem::path executable, const std::filesystem::path& image,
                          const ImageDigest& digest, Options options);
    // No installed entry or option calls this. Holds only the private
    // typed fixture permit, never guest input, HTTP data, or a descriptor.
    static std::unique_ptr<PreparedMuxSupervisor> isolated_dispatch_fixture(
        const std::filesystem::path&, const ImageDigest&, Options);
    void release_fixture_permits();
    ~PreparedMuxSupervisor();
    PreparedMuxSupervisor(const PreparedMuxSupervisor&) = delete;
    PreparedMuxSupervisor& operator=(const PreparedMuxSupervisor&) = delete;

    const std::shared_ptr<HttpWriterMailbox>& mailbox() const;
    Status status() const noexcept;
    Telemetry telemetry() const;
    void begin_drain(Clock::time_point deadline);
    void join();

private:
    PreparedMuxSupervisor(std::filesystem::path, const std::filesystem::path&, const ImageDigest&, Options, bool);
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace neura::server::worker

#endif
