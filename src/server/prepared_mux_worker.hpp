#pragma once

#ifdef __linux__

#include "server/worker_mux_clock.hpp"

#include <filesystem>
#include <stop_token>
#include <sys/types.h>

namespace neura::server::worker {

// A reviewed image frozen once in a sealed descriptor. An authenticated
// replacement never reopens the approval pathname.
class PreparedMuxImage {
public:
    static PreparedMuxImage pin(const std::filesystem::path&, const ImageDigest&);
    ~PreparedMuxImage();
    PreparedMuxImage(PreparedMuxImage&& old) noexcept;
    PreparedMuxImage(const PreparedMuxImage&) = delete;
    PreparedMuxImage& operator=(const PreparedMuxImage&) = delete;
private:
    friend class PreparedMuxProcess;
    PreparedMuxImage(int fd, ImageDigest digest) : fd_(fd), digest_(digest) {}
    int fd_;
    ImageDigest digest_;
};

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

    static PreparedMuxProcess start(const std::filesystem::path& host_executable, const PreparedMuxImage&,
                                    std::size_t requests, Clock::time_point deadline, std::stop_token cancel = {});

    ~PreparedMuxProcess();
    PreparedMuxProcess(PreparedMuxProcess&& other) noexcept;
    PreparedMuxProcess& operator=(PreparedMuxProcess&&) = delete;
    PreparedMuxProcess(const PreparedMuxProcess&) = delete;
    PreparedMuxProcess& operator=(const PreparedMuxProcess&) = delete;

    int release_socket() noexcept;
    MuxClock::Anchors receive_anchors(Clock::time_point deadline, std::stop_token cancel = {});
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
