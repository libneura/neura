#include "server/prepared_scoped_supervisor_core.hpp"

#ifdef __linux__

#include "server/http_writer_bridge.hpp"

namespace neura::server {
using namespace std::chrono_literals;

struct PreparedScopedSupervisor::State final : detail::ScopedSupervisorCore<> {
    using ScopedSupervisorCore::ScopedSupervisorCore;
};

std::unique_ptr<PreparedScopedSupervisor> PreparedScopedSupervisor::prepare(
        const worker::PreparedMuxImage& image, Options options) {
    if (!options.ingress_slots || options.ingress_slots > scoped_wire::app_slots + 1 ||
        options.startup_timeout <= 0ms || options.startup_timeout > 3s)
        throw std::invalid_argument("unsupported prepared scoped supervisor limits");
    const auto ready_by = Clock::now() + options.startup_timeout;
    return std::unique_ptr<PreparedScopedSupervisor>(new PreparedScopedSupervisor(
        worker::PreparedMuxProcess::start_reviewed_scoped_app(image, ready_by), options, ready_by));
}

PreparedScopedSupervisor::PreparedScopedSupervisor(worker::PreparedMuxProcess process, Options options,
                                                   Clock::time_point ready_by)
    : state_(std::make_unique<State>(std::move(process), options.ingress_slots, ready_by)) {}

PreparedScopedSupervisor::~PreparedScopedSupervisor() = default;

void PreparedScopedSupervisor::serve_loopback(
        const http::RequestHead& head, http::ResponseWriter& writer, std::string_view peer,
        Clock::time_point deadline, const std::function<bool()>& disconnected) const {
    const auto now = Clock::now();
    if (peer != "127.0.0.1") throw std::invalid_argument("prepared scoped responder requires an IPv4 loopback peer");
    if (deadline > now + 4s) throw std::invalid_argument("unsupported prepared scoped request deadline");

    nvm::ServerRequest request;
    request.method = head.method;
    request.target = head.target;
    request.scheme = "http";
    request.peer = peer;
    for (const auto& header : head.headers) request.headers.emplace_back(header.name, header.value);
    // An already expired deadline stays expired after the existing host
    // margin. Clamping avoids underflow on a min-value sentinel.
    serve_bodyless_mailbox(state_->mailbox, std::move(request), head, writer, std::max(deadline, now), disconnected);
}

PreparedScopedSupervisor::Phase PreparedScopedSupervisor::phase() const { return state_->state(); }
bool PreparedScopedSupervisor::ready() const { return phase() == Phase::Ready; }
PreparedAppCounters PreparedScopedSupervisor::telemetry() const { return state_->mailbox->telemetry(); }

void PreparedScopedSupervisor::begin_drain(Clock::time_point hard_deadline) {
    if (hard_deadline > Clock::now() + 30s)
        throw std::invalid_argument("prepared scoped drain deadline must be finite and bounded");
    state_->begin_drain(hard_deadline);
}

PreparedScopedSupervisor::Phase PreparedScopedSupervisor::join() {
    if (ready()) throw std::logic_error("prepared scoped supervisor must drain before join");
    return state_->join();
}

} // namespace neura::server
#endif // __linux__
