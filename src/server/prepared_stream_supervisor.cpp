#include "server/prepared_stream_supervisor.hpp"

#ifdef __linux__

#include "server/prepared_stream_transport.hpp"

namespace neura::server {
using namespace std::chrono_literals;

struct PreparedStreamSupervisor::State {
    State(worker::PreparedMuxProcess launched, Clock::time_point startup_deadline, Clock::time_point end)
        : process(std::move(launched)), anchors(process.receive_anchors(startup_deadline)),
          wire(process.release_socket(), worker::PeerRole::Host), deadline(end) {}

    worker::PreparedMuxProcess process;
    const worker::MuxClock::Anchors anchors;
    detail::outbound::Wire wire;
    const Clock::time_point deadline;
    std::atomic<bool> claimed{false}, reaped{false};
};

PreparedStreamImage PreparedStreamImage::pin(const std::filesystem::path& path, const worker::ImageDigest& digest) {
    return PreparedStreamImage(worker::PreparedMuxImage::pin(path, digest));
}

std::unique_ptr<PreparedStreamSupervisor> PreparedStreamSupervisor::prepare(const PreparedStreamImage& image,
                                                                             Clock::time_point wire_deadline) {
    const auto now = Clock::now();
    if (wire_deadline <= now + http::host_deadline_margin || wire_deadline > now + 4s)
        throw std::invalid_argument("unsupported prepared stream request deadline");
    const auto deadline = wire_deadline - http::host_deadline_margin;
    const auto startup = std::min(deadline, now + 2s);
    return std::unique_ptr<PreparedStreamSupervisor>(new PreparedStreamSupervisor(
        worker::PreparedMuxProcess::start_reviewed_stream(image.image_, startup), startup, deadline));
}

PreparedStreamSupervisor::PreparedStreamSupervisor(worker::PreparedMuxProcess process,
                                                   Clock::time_point startup_deadline, Clock::time_point deadline)
    : state_(std::make_unique<State>(std::move(process), startup_deadline, deadline)) {}

PreparedStreamSupervisor::~PreparedStreamSupervisor() = default;

PreparedStreamResult PreparedStreamSupervisor::serve_loopback(
        const http::RequestHead& head, http::ResponseWriter& writer, std::string_view peer,
        const std::function<bool()>& disconnected) {
    if (peer != "127.0.0.1") throw std::invalid_argument("prepared stream requires an IPv4 loopback peer");
    if (state_->claimed.exchange(true)) throw std::logic_error("prepared stream already has a responder owner");
    struct Reap {
        State& state;
        ~Reap() {
            state.process.terminate();
            state.reaped.store(true);
        }
    } reap{*state_};
    if (Clock::now() >= state_->deadline) {
        if (writer.start(504, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
        return PreparedStreamResult::Rejected;
    }
    return detail::outbound::pump(state_->process, state_->wire, state_->anchors, head, writer, state_->deadline, disconnected);
}

bool PreparedStreamSupervisor::reaped() const noexcept { return state_->reaped.load(); }

} // namespace neura::server
#endif // __linux__
