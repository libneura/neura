#pragma once

#ifdef __linux__

#include "server/http_connection.hpp"
#include "server/prepared_mux_worker.hpp"

namespace neura::server {

enum class PreparedStreamResult { Completed, Closed, Rejected, Cancelled };

// Explicit, separate approval type for the reviewed outbound serial profile.
// Pinning does not verify guest provider imports; the authenticated worker
// verifies the exact serial App ABI before becoming Ready.
class PreparedStreamImage {
public:
    static PreparedStreamImage pin(const std::filesystem::path&, const worker::ImageDigest&);
    PreparedStreamImage(PreparedStreamImage&&) noexcept = default;

private:
    friend class PreparedStreamSupervisor;
    explicit PreparedStreamImage(worker::PreparedMuxImage pinned) : image_(std::move(pinned)) {}
    worker::PreparedMuxImage image_;
};

// One bodyless HTTP/1 assignment in one prepared process. No diagnostic
// transport hook, provider callback or writer is admitted to the worker.
// A dedicated application must dispatch the private child entry itself.
// An embedder may prepare multiple distinct instances, not share one
// process or reuse one approval type for the scoped buffered profile.
class PreparedStreamSupervisor {
public:
    using Clock = worker::Clock;
    static std::unique_ptr<PreparedStreamSupervisor> prepare(const PreparedStreamImage&, Clock::time_point wire_deadline);
    ~PreparedStreamSupervisor();
    PreparedStreamSupervisor(const PreparedStreamSupervisor&) = delete;
    PreparedStreamSupervisor& operator=(const PreparedStreamSupervisor&) = delete;

    // Call exactly once on the writer's owner. The embedder validates the
    // actual IPv4 loopback listener, Host, request headers and body framing.
    // The original wire deadline supplied to prepare covers startup, all
    // chunk ACKs, and the owned process reap. Failure truncates published
    // streams rather than promising rollback of an already visible prefix.
    PreparedStreamResult serve_loopback(const http::RequestHead&, http::ResponseWriter&, std::string_view peer,
                                        const std::function<bool()>& disconnected = {});
    bool reaped() const noexcept;

private:
    PreparedStreamSupervisor(worker::PreparedMuxProcess, Clock::time_point startup_deadline, Clock::time_point deadline);
    struct State;
    std::unique_ptr<State> state_;
};

// Dedicated reviewed outbound self-exec role only. Never called from the
// installed worker dispatch, or the existing reviewed buffered App role.
int run_prepared_stream_supervisor_child(int argc, char** argv);

} // namespace neura::server
#endif
