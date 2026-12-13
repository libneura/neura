#pragma once

#ifdef __linux__

#include "server/worker_messages.hpp"

#include <filesystem>
#include <sys/types.h>

namespace neura::server::worker {

// A directly spawned experimental App worker. It owns reaping and does
// not register in any global child reaper. This is not a production
// serve option, and same-user process separation is not a sandbox.
class PreparedMuxProcess {
public:
    static constexpr int socket_fd = 3, image_fd = 4;
    static constexpr auto command = "--nwm2-prepared-worker";

    static bool spawn_supported() noexcept;
    static PreparedMuxProcess start(const std::filesystem::path& host_executable, const std::filesystem::path& image,
                                    const ImageDigest& approved, std::size_t requests, Clock::time_point deadline);

    ~PreparedMuxProcess();
    PreparedMuxProcess(PreparedMuxProcess&& other) noexcept;
    PreparedMuxProcess& operator=(PreparedMuxProcess&&) = delete;
    PreparedMuxProcess(const PreparedMuxProcess&) = delete;
    PreparedMuxProcess& operator=(const PreparedMuxProcess&) = delete;

    int release_socket() noexcept;
    pid_t pid() const noexcept { return pid_; }
    bool reap_until(Clock::time_point deadline);
    void terminate() noexcept;

private:
    PreparedMuxProcess(int channel, pid_t pid) : channel_(channel), pid_(pid) {}
    int channel_;
    pid_t pid_;
};

int run_prepared_mux_worker(int argc, char** argv);

} // namespace neura::server::worker

#endif // __linux__
