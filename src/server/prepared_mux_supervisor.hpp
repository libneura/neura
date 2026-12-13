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

    PreparedMuxSupervisor(std::filesystem::path executable, const std::filesystem::path& image,
                          const ImageDigest& digest, Options options);
    ~PreparedMuxSupervisor();
    PreparedMuxSupervisor(const PreparedMuxSupervisor&) = delete;
    PreparedMuxSupervisor& operator=(const PreparedMuxSupervisor&) = delete;

    const std::shared_ptr<HttpWriterMailbox>& mailbox() const;
    Status status() const noexcept;
    void begin_drain(Clock::time_point deadline);
    void join();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace neura::server::worker

#endif
