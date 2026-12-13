#include "server/prepared_mux_supervisor.hpp"

#ifdef __linux__

#include "server/worker_mux_loop.hpp"

#include <atomic>
#include <poll.h>
#include <thread>

namespace neura::server::worker {
namespace {
using namespace std::chrono_literals;
constexpr MuxLimits wire_limits{3, 2048, 6144, 8, 24, 2, 1024};
constexpr std::size_t request_credit = 1024, response_credit = 1024, response_body_bound = 512;
constexpr auto cleanup_grace = 250ms;
constexpr auto max_anchor_use = 4s; // 5s child allowance, minus transport/scheduling margin.

nvm::ResourceBudget credits(std::uint32_t slots) {
    nvm::ResourceAmounts hard{};
    hard[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = slots;
    hard[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = slots * (request_credit + response_credit);
    return nvm::ResourceBudget(hard);
}

bool failed(MuxIo result) {
    return result == MuxIo::Closed || result == MuxIo::Protocol || result == MuxIo::Error;
}

struct Assignment {
    std::optional<MuxKey> route{};
    std::optional<HttpWriterMailbox::Key> owner{};
    Clock::time_point deadline{}, cleanup_at{};
    std::optional<MuxDeadline> grant{};
    std::vector<std::uint8_t> encoded{};
    std::optional<http::BufferedResponse> reply{};
    std::uint64_t generation = 0, sequence = 0;
    std::optional<std::uint64_t> fixture_next{};
    bool fixture_return_sent = false;
    bool cancel = false, cancel_sent = false, body_end = false, done = false;
};

struct Generation {
    PreparedMuxProcess process;
    MuxClock::Anchors anchors;
    WorkerMuxSocket wire;
    const Clock::time_point rotate_at;
    std::array<Assignment, wire_limits.slots> slots{};
    std::size_t anchor = 0, output_cursor = 0;

    Generation(PreparedMuxProcess child, Clock::time_point started, Clock::time_point deadline,
               std::stop_token cancel)
        : process(std::move(child)), anchors(process.receive_anchors(deadline, cancel)),
          wire(process.release_socket(), PeerRole::Host, wire_limits, 1024, 256),
          rotate_at(started + max_anchor_use) {
        if (Clock::now() >= rotate_at) throw std::runtime_error("prepared worker anchor bank is stale at readiness");
    }

    bool physical() const {
        return std::ranges::any_of(slots, [](const auto& assignment) { return assignment.owner.has_value(); });
    }
};
} // namespace

struct PreparedMuxSupervisor::State {
    const std::filesystem::path executable;
    const Options options;
    const bool fixture;
    const PreparedMuxImage image;
    const std::shared_ptr<HttpWriterMailbox> box;
    const nvm::ReactorWakeup::Watch wake;
    std::optional<Generation> generation;
    std::stop_source cancel_startup;
    std::mutex control;
    std::optional<Clock::time_point> stop;
    std::atomic<std::uint64_t> generations{}, reaped{}, assigned{}, retired{}, lost{};
    std::atomic<bool> accepting{false};
    std::atomic<ProcessPhase> phase{ProcessPhase::Starting};
    std::atomic<std::uint64_t> unexpected_exits{}, restarted{}, startup_failures{};
    std::atomic<std::uint32_t> pending_fixture_permits{};
    std::atomic<bool> release_fixture{false};
    bool restarting = false; // Reactor-owned after initial construction.
    std::atomic<pid_t> pid{-1};
    std::jthread reactor;

    static Options checked(Options o) {
        if (!PreparedMuxProcess::spawn_supported() || o.mailbox_slots == 0 || o.mailbox_slots > 64 ||
            o.requests_per_process == 0 || o.requests_per_process > MuxClock::anchor_count ||
            o.startup_timeout <= 0ms || o.startup_timeout > 2s)
            throw std::invalid_argument("unsupported prepared App supervisor limits");
        return o;
    }

    State(std::filesystem::path program, const std::filesystem::path& source, const ImageDigest& pin,
          Options conf, bool isolated_fixture)
        : executable(std::move(program)), options(checked(conf)), fixture(isolated_fixture),
          image(PreparedMuxImage::pin(source, pin)),
          box(std::make_shared<HttpWriterMailbox>(options.mailbox_slots, request_credit, response_credit,
                                                  credits(options.mailbox_slots), true)), wake(box->watch()) {
        launch(); // Synchronous authentication; no exposed mailbox yet.
        accepting.store(true, std::memory_order_release);
        reactor = std::jthread([this] { run(); });
    }

    ~State() {
        drain(Clock::now());
        if (reactor.joinable()) reactor.join();
    }

    void launch() {
        const auto started = Clock::now();
        const auto deadline = started + options.startup_timeout;
        const auto cancel = cancel_startup.get_token();
        phase.store(ProcessPhase::Starting);
        try {
            auto child = fixture
                ? PreparedMuxProcess::start_isolated_dispatch_fixture(image, options.requests_per_process, deadline, cancel)
                : PreparedMuxProcess::start(executable, image, options.requests_per_process, deadline, cancel);
            generation.emplace(std::move(child), started, deadline, cancel);
        } catch (...) {
            if (!cancel.stop_requested()) ++startup_failures;
            throw;
        }
        pid.store(generation->process.pid());
        ++generations;
        if (restarting) { ++restarted; restarting = false; }
        phase.store(ProcessPhase::Ready);
    }

    void drain(Clock::time_point deadline) {
        const std::lock_guard lock(control);
        if (!stop || deadline < *stop) stop = deadline;
        cancel_startup.request_stop();
        accepting.store(false, std::memory_order_release);
        box->begin_drain();
    }

    std::optional<Clock::time_point> drain_at() {
        const std::lock_guard lock(control);
        return stop;
    }

    void retire_generation(bool worker_exited, bool unexpected = false) {
        if (!generation) return;
        auto& child = *generation;
        phase.store(ProcessPhase::Reaping);
        // Observe/ensure exit of only this owned PID before releasing any
        // physical mailbox generation. Never retry a prior assignment.
        if (worker_exited) (void)child.process.reap_until(Clock::now() + 10ms);
        child.process.terminate();
        pid.store(-1);
        ++reaped;
        if (unexpected) { ++unexpected_exits; restarting = true; }
        pending_fixture_permits.store(0);
        for (auto& slot : child.slots) if (slot.owner) {
            ++lost;
            box->complete(*slot.owner, std::nullopt);
        }
        generation.reset();
        phase.store(ProcessPhase::NoProcess);
    }

    bool attach(Generation& child) {
        bool progress = false;
        for (std::uint32_t i = 0; i < child.slots.size(); ++i) {
            if (child.anchor >= options.requests_per_process || Clock::now() >= child.rotate_at) return progress;
            auto& slot = child.slots[i];
            if (slot.owner) continue;
            const auto work = box->take();
            if (!work) break;
            progress = true;
            // Keep ownership immediately, even if encoding throws. It is
            // accounted until confirmed exit on fatal reactor failure.
            slot.owner = work->key;
            slot.deadline = work->deadline;
            const auto sampled = MuxClock::now();
            const auto remainder = std::chrono::duration_cast<std::chrono::nanoseconds>(
                work->deadline - Clock::now()).count();
            auto grant = sampled && remainder > 0 && static_cast<std::uint64_t>(remainder) <= INT64_MAX - *sampled
                       ? MuxClock::remaining(child.anchors[child.anchor], *sampled + static_cast<std::uint64_t>(remainder))
                       : std::nullopt;
            if (!grant) {
                box->complete(work->key, std::nullopt); // No Assign committed.
                slot.owner.reset();
                continue;
            }
            ++child.anchor;
            slot.route = MuxKey{i, ++slot.generation};
            slot.grant = grant;
            slot.encoded = encode_assign(work->request);
        }
        return progress;
    }

    bool output(Generation& child) {
        bool progress = false;
        const auto first = child.output_cursor;
        for (std::size_t i = 0; i < child.slots.size(); ++i) {
            const auto index = (first + i) % child.slots.size();
            auto& slot = child.slots[index];
            if (!slot.owner) continue;
            if (box->take_cancellation(*slot.owner)) {
                slot.cancel = true;
                slot.cleanup_at = Clock::now() + cleanup_grace;
            }
            if (slot.cancel && !slot.sequence) {
                box->complete(*slot.owner, std::nullopt); // Never visible to worker.
                slot = Assignment{.generation = slot.generation - 1};
                progress = true;
                continue;
            }
            if (child.wire.writing() || slot.done) continue;
            MuxResult queued = MuxResult::Backpressure;
            if (!slot.sequence) {
                queued = child.wire.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::Assign,
                                           slot.encoded, slot.grant});
                if (queued == MuxResult::Accepted) ++assigned;
            } else if (slot.cancel && !slot.cancel_sent) {
                queued = child.wire.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::Cancel, {}});
                if (queued == MuxResult::Accepted) slot.cancel_sent = true;
            } else if (!slot.body_end) {
                queued = child.wire.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::BodyEnd, {}});
                if (queued == MuxResult::Accepted) slot.body_end = true;
            } else if (slot.fixture_next && !slot.fixture_return_sent &&
                       (slot.cancel_sent || release_fixture.load())) {
                // Complete a logically revoked route physically as well.
                // The worker discards its cancelled output and retires it.
                std::vector<std::uint8_t> payload;
                mux::append_le(payload, 1, 4);
                mux::append_le(payload, 0, 4);
                mux::append_le(payload, 1, 4);
                mux::append_le(payload, *slot.fixture_next, 8);
                queued = child.wire.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::Return,
                                           std::move(payload)});
                if (queued == MuxResult::Accepted) {
                    slot.fixture_return_sent = true;
                    --pending_fixture_permits;
                }
            }
            if (queued == MuxResult::Accepted) {
                ++slot.sequence;
                child.output_cursor = (index + 1) % child.slots.size();
                return true;
            }
            if (queued != MuxResult::Backpressure && queued != MuxResult::Stale)
                throw std::runtime_error("invalid prepared App worker output state");
        }
        return progress;
    }

    void input(Generation& child, MuxKey key) {
        auto& slot = child.slots.at(key.slot);
        auto frame = child.wire.pop(key);
        if (!frame || slot.route != key) throw std::runtime_error("invalid prepared App worker route");
        switch (frame->kind) {
        case FrameKind::Call: {
            const std::span<const std::uint8_t> payload(frame->body);
            if (!fixture || slot.fixture_next || payload.size() != 16 || mux::read_le(payload.first(4)) != 1 ||
                mux::read_le(payload.subspan(4, 4)) != WorkerMuxLoop::fixture_next_operation)
                throw std::runtime_error("unexpected prepared App provider operation");
            slot.fixture_next = mux::read_le(payload.subspan(8, 8));
            ++pending_fixture_permits;
            break;
        }
        case FrameKind::Head: {
            auto head = decode_head(frame->body);
            if (!head || head->body_length < 0 || static_cast<std::uint64_t>(head->body_length) > response_body_bound)
                throw std::runtime_error("prepared App worker response exceeds supported profile");
            slot.reply.emplace();
            slot.reply->status = static_cast<int>(head->status);
            for (auto& [name, value] : head->headers)
                slot.reply->headers.push_back({std::move(name), std::move(value)});
            break;
        }
        case FrameKind::BodyChunk:
            if (!slot.reply || frame->body.size() > response_body_bound - slot.reply->body.size())
                throw std::runtime_error("prepared App worker body exceeds supported profile");
            slot.reply->body.append(frame->body.begin(), frame->body.end());
            break;
        case FrameKind::BodyEnd: break; // Codec verified order and bytes.
        case FrameKind::Done: slot.done = true; break;
        default: throw std::runtime_error("unexpected prepared App provider or streaming request");
        }
    }

    // Unexpected failure is isolated to the owned process. The supervisor
    // does not retry affected requests. A fresh authenticated generation
    // can accept queued/new requests; failed startup drains fail-closed.
    void run() noexcept {
        try {
            for (;;) {
                box->consume_wake();
                const auto next_queued_deadline = box->refresh_queued_deadlines();
                const auto stopping = drain_at();
                if (stopping && (!generation || !generation->physical() || Clock::now() >= *stopping)) break;
                if (!generation) {
                    if (box->has_queued()) launch();
                    else {
                        pollfd pending{wake.descriptor(), POLLIN, 0};
                        if (::poll(&pending, 1, -1) < 0 && errno != EINTR)
                            throw std::system_error(errno, std::generic_category(), "prepared App idle supervisor");
                    }
                    continue;
                }
                auto& child = *generation;
                if (!child.physical() && (child.anchor >= options.requests_per_process || Clock::now() >= child.rotate_at)) {
                    retire_generation(child.anchor >= options.requests_per_process);
                    continue;
                }
                auto read = child.wire.read_once();
                if (failed(read)) { retire_generation(read == MuxIo::Closed, true); continue; }
                if (auto key = child.wire.received()) input(child, *key);
                bool progress = !stopping && attach(child);
                progress |= output(child);
                auto write = child.wire.write_once();
                if (failed(write)) { retire_generation(false, true); continue; }
                for (auto& slot : child.slots) if (slot.route && slot.done && child.wire.retire(*slot.route)) {
                    if (!box->complete(*slot.owner, std::move(slot.reply)))
                        throw std::logic_error("prepared App mailbox released a physical assignment prematurely");
                    slot = Assignment{.generation = slot.generation};
                    ++retired;
                    progress = true;
                }
                if (std::ranges::any_of(child.slots, [](const auto& slot) {
                    return slot.owner && slot.cancel && Clock::now() >= slot.cleanup_at;
                })) {
                    retire_generation(false, true);
                    continue;
                }
                if (progress || read == MuxIo::Progress || read == MuxIo::Retry ||
                    write == MuxIo::Progress || write == MuxIo::Retry) continue;
                auto until = stopping.value_or(Clock::time_point::max());
                if (next_queued_deadline) until = std::min(until, *next_queued_deadline);
                if (Clock::now() < child.rotate_at) until = std::min(until, child.rotate_at);
                for (const auto& slot : child.slots)
                    if (slot.owner) until = std::min(until, slot.cancel ? slot.cleanup_at : slot.deadline);
                const auto timeout = until == Clock::time_point::max() ? -1 :
                    static_cast<int>(std::clamp<std::int64_t>(std::chrono::ceil<std::chrono::milliseconds>(
                        until - Clock::now()).count(), 0, INT32_MAX));
                pollfd watch[2]{{child.wire.descriptor(), static_cast<short>(POLLIN | (child.wire.writing() ? POLLOUT : 0)), 0},
                                {wake.descriptor(), POLLIN, 0}};
                if (::poll(watch, 2, timeout) < 0 && errno != EINTR)
                    throw std::system_error(errno, std::generic_category(), "prepared App host reactor");
            }
        } catch (...) {
            // No writer calls and no v1 fallback from this thread.
            const auto unexpected = accepting.load() && generation.has_value();
            drain(Clock::now());
            retire_generation(false, unexpected);
        }
        retire_generation(false);
        phase.store(ProcessPhase::Stopped);
    }
};

PreparedMuxSupervisor::PreparedMuxSupervisor(std::filesystem::path executable, const std::filesystem::path& image,
                                             const ImageDigest& digest, Options options)
    : PreparedMuxSupervisor(std::move(executable), image, digest, options, false) {}

PreparedMuxSupervisor::PreparedMuxSupervisor(std::filesystem::path executable, const std::filesystem::path& image,
                                             const ImageDigest& digest, Options options, bool fixture)
    : state_(std::make_unique<State>(std::move(executable), image, digest, options, fixture)) {}

std::unique_ptr<PreparedMuxSupervisor> PreparedMuxSupervisor::isolated_dispatch_fixture(
        const std::filesystem::path& image, const ImageDigest& digest, Options options) {
    return std::unique_ptr<PreparedMuxSupervisor>(new PreparedMuxSupervisor({}, image, digest, options, true));
}

void PreparedMuxSupervisor::release_fixture_permits() {
    if (!state_->fixture) throw std::logic_error("not a prepared App fixture");
    state_->release_fixture.store(true);
    state_->box->signal_reactor();
}

PreparedMuxSupervisor::~PreparedMuxSupervisor() = default;

const std::shared_ptr<HttpWriterMailbox>& PreparedMuxSupervisor::mailbox() const { return state_->box; }

PreparedMuxSupervisor::Status PreparedMuxSupervisor::status() const noexcept {
    return {state_->generations.load(), state_->reaped.load(), state_->assigned.load(),
            state_->retired.load(), state_->lost.load(), state_->accepting.load(), state_->pid.load()};
}

PreparedMuxSupervisor::Telemetry PreparedMuxSupervisor::telemetry() const {
    const auto requests = state_->box->telemetry();
    const auto accepting = state_->accepting.load(std::memory_order_acquire);
    auto phase = state_->phase.load();
    if ((!accepting || requests.draining) && phase != ProcessPhase::Stopped) phase = ProcessPhase::Draining;
    return {requests, state_->generations.load(), state_->reaped.load(), accepting, phase,
            state_->unexpected_exits.load(), state_->restarted.load(), state_->startup_failures.load(),
            state_->lost.load(), state_->pending_fixture_permits.load()};
}

void PreparedMuxSupervisor::begin_drain(Clock::time_point deadline) { state_->drain(deadline); }
void PreparedMuxSupervisor::join() { if (state_->reactor.joinable()) state_->reactor.join(); }

} // namespace neura::server::worker
#endif
