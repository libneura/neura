#pragma once

#include "prepared_scoped_wire.hpp"
#include "server/http_writer_mailbox.hpp"
#include <atomic>
#include <mutex>
#include <poll.h>

namespace neura::testing {

// Parent of the authenticated private scoped fixture. The only transport
// resources here are the child channel, the mailbox notifier, fixed scope
// slots and one reserved control transaction. No HTTP writer enters it.
class PreparedScopedRelay {
public:
    using Clock = server::worker::Clock;
    using Control = scoped_wire::Control;

    PreparedScopedRelay(int fd, std::shared_ptr<server::HttpWriterMailbox> box,
                        server::worker::MuxClock::Anchors initial, std::uint64_t received)
        : stream_(fd, server::worker::PeerRole::Host, scoped_wire::limits, 1024, 19), box_(std::move(box)),
          wake_(box_->watch()), anchors_(initial), received_at_(received) {}

    class HardDrain final : public std::runtime_error {
    public:
        HardDrain() : std::runtime_error("scoped service hard drain deadline expired") {}
    };

    void begin_drain(Clock::time_point hard_deadline = Clock::time_point::max()) {
        const std::lock_guard lock(shutdown_);
        if (!drain_end_ || hard_deadline < *drain_end_) drain_end_ = hard_deadline;
        // Wake the relay as well as rejecting new/queued admission. Lock
        // order is always shutdown -> mailbox; writers never enter here.
        box_->begin_drain();
    }

    std::optional<Clock::time_point> drain_deadline() const {
        const std::lock_guard lock(shutdown_);
        return drain_end_;
    }

    // Test transport barrier: only withhold the end marker of an already
    // assigned, zero-byte HTTP request. This is never an App/provider
    // effect or a stop/resume signal against the confined process.
    void hold_fixture_body_end(bool hold) { hold_fixture_end_.store(hold); }

    void run(Clock::time_point end) {
        using namespace server::worker;
        while (Clock::now() < end) {
            check_cutoff(drain_deadline());
            box_->consume_wake();
            const auto read = stream_.read_once();
            if (read == MuxIo::Closed && transmit_closed_ && drain_acked && !physical()) return;
            if (bad(read)) throw std::runtime_error("scoped child closed before clean drain");
            if (auto key = stream_.received()) input(*key);

            bool progress = read == MuxIo::Progress || read == MuxIo::Retry;
            for (auto& slot : slots_) if (slot.route && slot.done && stream_.retire(*slot.route)) {
                {
                    // No response can be committed after an established
                    // hard drain cutoff, even when it was already staged.
                    const std::lock_guard lock(shutdown_);
                    check_cutoff(drain_end_);
                    if (!box_->complete(slot.owner, std::move(slot.reply)))
                        throw std::logic_error("physical scoped mailbox route reused before cleanup");
                }
                slot = AppSlot{.generation = slot.generation};
                ++retired;
                progress = true;
            }
            if (control_.route && control_.done && stream_.retire(*control_.route)) {
                complete_control();
                progress = true;
            }
            if (!control_.route && !drain_acked && !unsent()) {
                const std::lock_guard lock(shutdown_);
                check_cutoff(drain_end_);
                if (drain_end_) start_control(Control::Drain);
                else if (box_->has_queued() && needs_bank() && free_slot())
                    start_control(Control::Renew);
                else if (!stream_.writing() && !needs_bank())
                    attach();
            }
            progress |= output();
            const auto write = stream_.write_once();
            if (bad(write)) throw std::runtime_error("scoped child send failed");
            progress |= write == MuxIo::Progress || write == MuxIo::Retry;
            if (drain_acked && !physical() && !stream_.writing() && !transmit_closed_) {
                // Both directions have delivered their terminal stream
                // control. The child is allowed to exit only after we
                // retire any trailing advisory cancel and close our write
                // direction; otherwise that write could race its exit.
                if (::shutdown(stream_.descriptor(), SHUT_WR) != 0)
                    throw std::runtime_error("could not conclude scoped graceful close");
                transmit_closed_ = true;
                progress = true;
            }
            if (progress) continue;

            pollfd watch[2]{
                {stream_.descriptor(), static_cast<short>(POLLIN | (stream_.writing() ? POLLOUT : 0)), 0},
                {wake_.descriptor(), POLLIN, 0},
            };
            const auto now = Clock::now();
            const auto next = std::min({end, now + std::chrono::milliseconds(10),
                                       drain_deadline().value_or(Clock::time_point::max())});
            const auto timeout = std::max<std::int64_t>(0, std::chrono::ceil<std::chrono::milliseconds>(next - now).count());
            if (::poll(watch, 2, static_cast<int>(timeout)) < 0 && errno != EINTR)
                throw std::runtime_error("scoped relay poll failed");
        }
        check_cutoff(drain_deadline());
        throw std::runtime_error("bounded scoped supervisor watchdog expired");
    }

    // Call only after the exact owned child has exited and been reaped.
    void fail_physical() {
        // Close ingress before returning physical credits, including when
        // called by an embedding owner that owns its own reap barrier.
        box_->begin_drain();
        for (const auto& slot : slots_) if (slot.route) box_->complete(slot.owner, std::nullopt);
    }

    std::atomic<unsigned> assigned{0}, retired{0}, renewed{0};
    std::atomic<bool> drain_acked{false};

private:
    static void check_cutoff(std::optional<Clock::time_point> cutoff) {
        if (cutoff && Clock::now() >= *cutoff) throw HardDrain();
    }

    struct AppSlot {
        std::optional<server::worker::MuxKey> route{};
        server::HttpWriterMailbox::Key owner{};
        std::optional<server::worker::MuxDeadline> grant{};
        std::vector<std::uint8_t> assignment{};
        std::optional<server::http::BufferedResponse> reply{};
        std::uint64_t generation = 0, sequence = 0;
        bool cancel = false, cancel_sent = false, body_end = false, done = false;
    };
    struct ControlSlot {
        std::optional<server::worker::MuxKey> route{};
        Control operation = Control::Renew;
        std::uint64_t generation = 0, sequence = 0;
        std::vector<std::uint8_t> bank{};
        std::uint64_t received = 0;
        bool headed = false, done = false;
    };

    static bool bad(server::worker::MuxIo event) {
        using enum server::worker::MuxIo;
        return event == Closed || event == Protocol || event == Error;
    }

    bool free_slot() const { return std::ranges::any_of(slots_, [](const auto& slot) { return !slot.route; }); }
    bool physical() const { return std::ranges::any_of(slots_, [](const auto& slot) { return slot.route.has_value(); }); }
    bool unsent() const { return std::ranges::any_of(slots_, [](const auto& slot) { return slot.route && !slot.sequence; }); }

    bool needs_bank() const {
        const auto now = server::worker::MuxClock::now();
        constexpr auto refresh_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(scoped_wire::bank_refresh).count();
        return !now || *now < received_at_ || *now - received_at_ >= refresh_ns || next_anchor_ == anchors_.size();
    }

    void start_control(Control operation) {
        if (control_.generation == UINT64_MAX) throw std::overflow_error("scoped control generation exhausted");
        control_.route = server::worker::MuxKey{scoped_wire::control_slot, ++control_.generation};
        control_.operation = operation;
    }

    void attach() {
        using namespace server::worker;
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (slot.route) continue;
            auto work = box_->take();
            if (!work) return;
            // Capacity and bank receipt precede the original host deadline.
            // Sample the monotonic clock before converting the remaining
            // steady-clock interval, so the result stays conservative.
            const auto now = MuxClock::now();
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                work->deadline - Clock::now()).count();
            if (!now || left <= 0 || *now < received_at_ ||
                static_cast<std::uint64_t>(left) > INT64_MAX - *now ||
                *now + static_cast<std::uint64_t>(left) - received_at_ > MuxClock::maximum_nanos ||
                slot.generation == UINT64_MAX) {
                box_->complete(work->key, std::nullopt);
                return;
            }
            // Record ownership before encoding (which can throw).
            slot.route = MuxKey{i, ++slot.generation};
            slot.owner = work->key;
            slot.grant = MuxDeadline{*now + static_cast<std::uint64_t>(left) - received_at_,
                                     MuxDeadline::anchor_device, anchors_[next_anchor_++]};
            slot.assignment = encode_assign(work->request);
            return;
        }
    }

    bool output() {
        using namespace server::worker;
        // Service cancellation even while the bank response is pending.
        for (auto& slot : slots_) if (slot.route) {
            if (box_->take_cancellation(slot.owner)) slot.cancel = true;
            if (slot.cancel && !slot.sequence) {
                box_->complete(slot.owner, std::nullopt);
                slot = AppSlot{.generation = slot.generation - 1}; // Assign never reached wire.
            }
        }
        if (stream_.writing()) return false;
        if (control_.route && control_.sequence < 2) {
            const auto assign = control_.sequence == 0;
            auto bytes = assign ? scoped_wire::encode(control_.operation) : std::vector<std::uint8_t>{};
            const auto result = stream_.queue({*control_.route, Direction::HostToWorker, control_.sequence,
                                               assign ? FrameKind::Assign : FrameKind::BodyEnd, bytes});
            if (result == MuxResult::Backpressure) return false;
            if (result != MuxResult::Accepted) throw std::runtime_error("invalid scoped control write");
            ++control_.sequence;
            return true;
        }
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto index = (output_cursor_ + i) % slots_.size();
            auto& slot = slots_[index];
            if (!slot.route || slot.done) continue;
            MuxResult result = MuxResult::Backpressure;
            if (!slot.sequence) {
                if (control_.route) throw std::logic_error("old-bank Assign crossed renewal");
                const std::lock_guard lock(shutdown_);
                check_cutoff(drain_end_);
                result = stream_.queue({*slot.route, Direction::HostToWorker, 0, FrameKind::Assign, slot.assignment, slot.grant});
                if (result == MuxResult::Accepted) ++assigned;
            } else if (slot.cancel && !slot.cancel_sent) {
                result = stream_.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::Cancel, {}});
                if (result == MuxResult::Accepted) slot.cancel_sent = true;
            } else if (!slot.body_end && !hold_fixture_end_.load()) {
                result = stream_.queue({*slot.route, Direction::HostToWorker, slot.sequence, FrameKind::BodyEnd, {}});
                if (result == MuxResult::Accepted) slot.body_end = true;
            }
            if (result == MuxResult::Accepted) {
                ++slot.sequence;
                output_cursor_ = (index + 1) % slots_.size();
                return true;
            }
            if (result != MuxResult::Backpressure && result != MuxResult::Stale)
                throw std::runtime_error("invalid scoped App write");
        }
        return false;
    }

    void input(server::worker::MuxKey key) {
        using namespace server::worker;
        const auto incoming = stream_.pop(key);
        if (!incoming) throw std::runtime_error("scoped relay missing validated packet");
        if (key.slot == scoped_wire::control_slot) {
            input_control(key, *incoming);
            return;
        }
        auto& slot = slots_.at(key.slot);
        if (slot.route != key) throw std::runtime_error("scoped relay received an unknown App generation");
        switch (incoming->kind) {
        case FrameKind::Head: {
            auto head = decode_head(incoming->body);
            if (!head || head->body_length < 0 || head->body_length > 512)
                throw std::runtime_error("scoped response outside buffered profile");
            slot.reply.emplace();
            slot.reply->status = static_cast<int>(head->status);
            for (auto& [name, value] : head->headers)
                slot.reply->headers.push_back({std::move(name), std::move(value)});
            break;
        }
        case FrameKind::BodyChunk:
            if (!slot.reply || incoming->body.size() > 512 - slot.reply->body.size())
                throw std::runtime_error("scoped response body exceeds profile");
            slot.reply->body.append(incoming->body.begin(), incoming->body.end());
            break;
        case FrameKind::BodyEnd: break;
        case FrameKind::Done: slot.done = true; break;
        default: throw std::runtime_error("unexpected provider frame in scoped child");
        }
    }

    void input_control(server::worker::MuxKey key, const server::worker::Frame& response) {
        using namespace server::worker;
        if (key != control_.route) throw std::runtime_error("scoped relay received an obsolete control generation");
        const auto renew = control_.operation == Control::Renew;
        switch (response.kind) {
        case FrameKind::Head: {
            auto head = decode_head(response.body);
            if (!head || !head->headers.empty() || head->status != (renew ? 200u : 204u) ||
                head->body_length != (renew ? static_cast<std::int64_t>(MuxClock::anchor_size) : 0))
                throw std::runtime_error("noncanonical scoped control response");
            control_.headed = true;
            break;
        }
        case FrameKind::BodyChunk:
            if (!renew || !control_.headed || response.body.size() > MuxClock::anchor_size - control_.bank.size())
                throw std::runtime_error("invalid delivery of rolling clock bank");
            control_.bank.insert(control_.bank.end(), response.body.begin(), response.body.end());
            break;
        case FrameKind::BodyEnd: break;
        case FrameKind::Done:
            control_.received = MuxClock::now().value();
            control_.done = true;
            break;
        default: throw std::runtime_error("unsupported scoped control operation response");
        }
    }

    void complete_control() {
        using namespace server::worker;
        if (control_.operation == Control::Renew) {
            const auto refreshed = MuxClock::decode_anchor(control_.bank);
            if (!refreshed || !std::ranges::is_sorted(*refreshed) || anchors_.back() == UINT64_MAX ||
                refreshed->front() != anchors_.back() + 1 || control_.received < received_at_)
                throw std::runtime_error("non-monotonic scoped clock bank");
            anchors_ = *refreshed;
            received_at_ = control_.received;
            next_anchor_ = 0;
            ++renewed;
        } else drain_acked.store(true);
        control_ = ControlSlot{.generation = control_.generation};
    }

    server::worker::WorkerMuxSocket stream_;
    std::shared_ptr<server::HttpWriterMailbox> box_;
    const nvm::ReactorWakeup::Watch wake_;
    server::worker::MuxClock::Anchors anchors_;
    std::uint64_t received_at_;
    std::array<AppSlot, scoped_wire::app_slots> slots_{};
    ControlSlot control_{};
    std::size_t next_anchor_ = 0, output_cursor_ = 0;
    mutable std::mutex shutdown_;
    std::optional<Clock::time_point> drain_end_;
    std::atomic<bool> hold_fixture_end_{false};
    bool transmit_closed_ = false;
};
} // namespace neura::testing
