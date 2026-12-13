#include "server/prepared_scoped_stream.hpp"

#ifdef __linux__
#include "server/bodyless_app_exchange.hpp"
#include "server/scoped_streaming_app.hpp"
#include "server/scoped_stream_wire.hpp"
#include "nvm/reactor_wakeup.hpp"

#include <poll.h>
#include <sys/random.h>

namespace neura::server {
namespace {
using namespace worker;
using namespace std::chrono_literals;
namespace transport = scoped_stream_wire;
using Lease = ScopedStreamLease;
using Control = transport::Control;

class ScopedStreamWorker final : public PreparedScopedFixture {
    struct Write {
        Lease::Offer offer;
        transport::Message message;
        bool data_sent = false, called = false;
    };
    struct Slot {
        std::optional<MuxKey> route{};
        std::optional<ScopedStreamingAppV2::Admission> admitted{};
        std::optional<Write> write{};
        std::string target{};
        Clock::time_point deadline{};
        std::uint64_t sequence = 0;
        std::uint32_t call = 0;
        std::uint32_t reject = 503;
        bool body_received = false, cancelled = false, headed = false, ended = false;
        bool resolved = false, done = false;
    };

    struct ControlSlot {
        Slot transport{};
        Control operation = Control::Drain;
        Clock::time_point lease_until{};
        std::uint64_t credit = 0;
        std::optional<nvm::Execution::ScopedAppCredit> grant{};
        bool sent_payload = false;
    };

public:
    ScopedStreamWorker(int descriptor, std::shared_ptr<const nvr::Image> image, std::size_t count, bool leased = false)
        : stream_(descriptor, PeerRole::Worker, transport::limits, 1024, 113),
          leased_(leased), app_(std::move(image), leased) {
        if (count != MuxClock::anchor_count) throw std::invalid_argument("invalid scoped stream anchor capacity");
    }

    int wake_descriptor() const override { return wake_.watch().descriptor(); }
    void check_ready(Clock::time_point until) override {
        while (!app_.ready() && !app_.failed() && Clock::now() < until) app_.step();
        if (!app_.ready()) throw std::runtime_error("scoped stream did not verify both private task lanes");
    }

    bool run(Clock::time_point watchdog) override {
        expires_ = Clock::now() + (leased_ ? transport::lease_startup : 10s);
        if (!anchors(std::min(expires_, watchdog))) return false;
        while (Clock::now() < std::min(expires_, watchdog)) {
            bool progress = false;
            if (!eof_) {
                const auto io = stream_.read_once();
                if (io == MuxIo::Closed) {
                    if (!draining_ || control_.transport.route || physical()) return false;
                    eof_ = true;
                } else if (transport::bad(io)) return false;
                if (const auto key = stream_.received()) {
                    auto received = stream_.pop(*key);
                    if (!received || !input(*key, std::move(*received), stream_.received_deadline())) return false;
                }
                progress = io == MuxIo::Progress || io == MuxIo::Retry;
            }

            if (draining_ && !physical() && !control_.transport.route && !app_draining_) {
                app_.begin_drain(Clock::now());
                app_draining_ = true;
            }
            app_.step();
            if (app_.failed()) return false;
            if (app_.completed() && eof_) return true;
            for (auto& slot : slots_) {
                if (slot.admitted && !slot.write && !slot.resolved) {
                    if (auto offer = slot.admitted->writer->take()) {
                        if (!slot.admitted->writer->authorize(offer->receipt)) continue;
                        const transport::Message message{++slot.call, offer->receipt, true};
                        slot.write.emplace(Write{std::move(*offer), message});
                        progress = true;
                    } else if (const auto terminated = app_.take(slot.admitted->key)) {
                        slot.reject = Clock::now() >= slot.deadline ? 504 : 503;
                        slot.resolved = true;
                        progress = true;
                    }
                }
            }

            if (!eof_) {
                if (!stream_.writing()) progress |= output();
                const auto io = stream_.write_once();
                if (transport::bad(io)) return false;
                progress |= io == MuxIo::Progress || io == MuxIo::Retry;
                for (auto& slot : slots_) if (retire(slot)) progress = true;
                if (retire(control_.transport)) { control_ = {}; progress = true; }
            }
            if (progress) continue;
            // A parked wire receipt is not a parked OS worker. This single
            // owner still advances the other actual App scope between polls.
            pollfd ready{stream_.descriptor(), static_cast<short>(POLLIN | (stream_.writing() ? POLLOUT : 0)), 0};
            if (::poll(&ready, 1, 1) < 0 && errno != EINTR) return false;
        }
        return false;
    }

private:
    bool mint_lease_challenge() {
        if (challenge_) return false;
        if (!next_challenge_) {
            if (::getrandom(&next_challenge_, sizeof(next_challenge_), GRND_NONBLOCK) != sizeof(next_challenge_))
                return false;
            next_challenge_ = (next_challenge_ & 0x00ff'ffff'ffff'ffffULL) + 1;
        }
        if (next_challenge_ == UINT64_MAX) return false;
        challenge_ = next_challenge_++;
        challenge_at_ = Clock::now();
        return true;
    }

    bool commit_lease() {
        const auto now = Clock::now();
        if (now >= expires_ || control_.lease_until <= expires_) return false;
        expires_ = control_.lease_until;
        authorized_ = true;
        return true;
    }

    bool activate_fresh_bank() {
        const auto instant = MuxClock::now();
        if (!instant) return false;
        if (!next_token_) {
            if (::getrandom(&next_token_, sizeof(next_token_), GRND_NONBLOCK) != sizeof(next_token_)) return false;
            next_token_ = (next_token_ & 0x00ff'ffff'ffff'ffffULL) + 1;
        }
        if (next_token_ > UINT64_MAX - tokens_.size()) return false;
        for (auto& token : tokens_) token = next_token_++;
        anchor_ = *instant;
        return true;
    }

    bool anchors(Clock::time_point end) {
        if (!activate_fresh_bank()) return false;
        const auto data = MuxClock::encode_anchor(tokens_);
        std::size_t sent = 0;
        while (sent < data.size() && Clock::now() < end) {
            const auto n = ::send(stream_.descriptor(), data.data() + sent, data.size() - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) sent += static_cast<std::size_t>(n);
            else if (n < 0 && errno == EINTR) continue;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd ready{stream_.descriptor(), POLLOUT, 0};
                if (::poll(&ready, 1, 2) < 0 && errno != EINTR) return false;
            } else return false;
        }
        return sent == data.size();
    }

    bool input(MuxKey key, Frame frame, std::optional<MuxDeadline> grant) {
        if (key.slot == transport::control_slot) {
            auto& slot = control_.transport;
            if (frame.kind == FrameKind::Assign) {
                if (slot.route || draining_) return false;
                const auto op = transport::decode_control(frame, grant, leased_);
                if (!op) return false;
                control_.operation = *op;
                if (*op == Control::CommitLease) {
                    if (!challenge_ || grant->time_inode != challenge_) return false;
                    control_.lease_until = challenge_at_ + std::chrono::nanoseconds(grant->bound_ns);
                    challenge_ = 0; // never restore a consumed grant on error
                    if (control_.lease_until <= expires_) return false;
                } else if (*op == Control::GrantCredit) {
                    if (!authorized_ || grant->time_inode != key.generation) return false;
                    control_.credit = grant->bound_ns;
                } else if (*op == Control::Drain) draining_ = true;
                slot.route = key;
                return true;
            }
            if (slot.route != key || slot.body_received || frame.kind != FrameKind::BodyEnd) return false;
            slot.body_received = true;
            // FIFO on the authenticated connection: control commands may
            // replace authority only for future requests, not change an
            // existing scope's original deadline or physical writer credit.
            switch (control_.operation) {
            case Control::CommitLease: return commit_lease();
            case Control::ProbeLease: return mint_lease_challenge();
            case Control::RenewBank: return activate_fresh_bank();
            case Control::GrantCredit:
                if (!physical() && Clock::now() < expires_)
                    control_.grant = app_.grant_execution_credit(key.generation, control_.credit);
                return true;
            case Control::Drain: return true;
            }
            return false;
        }
        if (key.slot >= slots_.size()) return false;
        auto& slot = slots_[key.slot];
        switch (frame.kind) {
        case FrameKind::Assign: {
            if (draining_ || control_.transport.route || slot.route || !grant || (leased_ && !authorized_))
                return false;
            const auto request = decode_assign(frame.body);
            const auto before = Clock::now();
            const auto at = MuxClock::now();
            const auto due = at ? MuxClock::anchored_due(anchor_, *at, tokens_, *grant) : std::nullopt;
            if (!request || !BodylessAppExchange::supported(*request, true) || !due ||
                (*due > *at && *due - *at > 5'000'000'000ULL)) return false;
            slot.route = key;
            slot.target = request->target;
            slot.deadline = *due > *at ? before + std::chrono::nanoseconds(*due - *at) : before;
            return true;
        }
        case FrameKind::BodyEnd:
            if (slot.route != key || slot.body_received) return false;
            slot.body_received = true;
            if (!slot.cancelled) slot.admitted = app_.enqueue(slot.target, slot.deadline);
            if (slot.admitted && !slot.admitted->writer->claim_writer()) return false;
            if (!slot.admitted) {
                slot.resolved = true;
                slot.reject = Clock::now() >= slot.deadline ? 504 : 503;
            }
            return true;
        case FrameKind::Cancel:
            if (slot.route != key || slot.cancelled) return false;
            slot.cancelled = true;
            if (slot.admitted && !slot.resolved) (void)app_.cancel(slot.admitted->key);
            return true;
        case FrameKind::Return: {
            if (slot.route != key || !slot.admitted || !slot.write || !slot.write->called) return false;
            const auto ack = transport::decode(frame.body);
            if (!ack || ack->call != slot.write->message.call || ack->receipt != slot.write->message.receipt ||
                !slot.admitted->writer->complete(ack->receipt, ack->success))
                return false;
            slot.write.reset();
            return true;
        }
        default: return false;
        }
    }

    bool deliver(Slot& slot, FrameKind kind, std::vector<std::uint8_t> payload = {}) {
        const auto result = stream_.queue({*slot.route, Direction::WorkerToHost, slot.sequence, kind, std::move(payload)});
        if (result == MuxResult::Backpressure) return false;
        if (result != MuxResult::Accepted) throw std::runtime_error("invalid confined scoped stream output");
        ++slot.sequence;
        return true;
    }

    bool next(Slot& slot) {
        if (!slot.route || !slot.body_received || slot.done) return false;
        if (slot.write && !slot.write->called) {
            auto& w = *slot.write;
            if (!w.data_sent) {
                switch (w.offer.receipt.kind) {
                case Lease::Kind::Open:
                    w.data_sent = deliver(slot, FrameKind::Head,
                        encode_head({200, {{"Content-Type", std::string(transport::media)}}, -1}));
                    if (w.data_sent) slot.headed = true;
                    break;
                case Lease::Kind::Chunk:
                    w.data_sent = deliver(slot, FrameKind::BodyChunk, {w.offer.bytes.begin(), w.offer.bytes.end()});
                    break;
                case Lease::Kind::Finish:
                    w.data_sent = deliver(slot, FrameKind::BodyEnd);
                    if (w.data_sent) slot.ended = true;
                    break;
                }
                return w.data_sent;
            }
            w.called = deliver(slot, FrameKind::Call, transport::encode(w.message));
            return w.called;
        }
        if (!slot.resolved || slot.write) return false;
        if (!slot.headed) return slot.headed = deliver(slot, FrameKind::Head, encode_head({slot.reject, {}, 0}));
        // BodyEnd without a typed Finish is only transport cleanup. Parent
        // never uses it as authorization for a successful HTTP terminator.
        if (!slot.ended) return slot.ended = deliver(slot, FrameKind::BodyEnd);
        return slot.done = deliver(slot, FrameKind::Done);
    }

    bool next_control() {
        auto& slot = control_.transport;
        if (!slot.route || !slot.body_received || slot.done) return false;
        const auto denied = control_.operation == Control::GrantCredit && !control_.grant;
        const auto bytes = denied ? 0 : transport::control_bytes(control_.operation);
        if (!slot.headed) return slot.headed = deliver(slot, FrameKind::Head,
            encode_head({denied ? 409u : bytes ? 200u : 204u, {}, static_cast<std::int64_t>(bytes)}));
        if (bytes && !control_.sent_payload) {
            std::vector<std::uint8_t> payload;
            if (control_.operation == Control::RenewBank) payload = MuxClock::encode_anchor(tokens_);
            else if (control_.operation == Control::GrantCredit) {
                const auto grant = *control_.grant;
                mux::append_le(payload, grant.generation, 8);
                mux::append_le(payload, grant.charged, 8);
                mux::append_le(payload, grant.ceiling, 8);
            } else mux::append_le(payload, challenge_, transport::lease_probe_size);
            return control_.sent_payload = deliver(slot, FrameKind::BodyChunk, std::move(payload));
        }
        if (!slot.ended) return slot.ended = deliver(slot, FrameKind::BodyEnd);
        return slot.done = deliver(slot, FrameKind::Done);
    }

    bool output() {
        if (next_control()) return true;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto slot = (cursor_ + i) % slots_.size();
            if (next(slots_[slot])) { cursor_ = (slot + 1) % slots_.size(); return true; }
        }
        return false;
    }

    bool retire(Slot& slot) {
        if (!slot.route || !slot.done || !stream_.retire(*slot.route)) return false;
        slot = {};
        return true;
    }
    bool physical() const {
        return std::ranges::any_of(slots_, [](const auto& slot) { return slot.route.has_value(); });
    }

    WorkerMuxSocket stream_;
    const bool leased_;
    ScopedStreamingAppV2 app_;
    nvm::ReactorWakeup wake_{1};
    std::array<Slot, transport::lanes> slots_{};
    ControlSlot control_;
    MuxClock::Anchors tokens_{};
    Clock::time_point expires_{}, challenge_at_{};
    std::uint64_t anchor_ = 0, next_token_ = 0, next_challenge_ = 0, challenge_ = 0;
    std::size_t cursor_ = 0;
    bool draining_ = false, app_draining_ = false, eof_ = false, authorized_ = false;
};
} // namespace

int run_prepared_scoped_stream_child(int argc, char** argv) {
    if (argc == 6 && std::string_view(argv[5]) == PreparedMuxProcess::leased_scoped_stream_role) {
        return worker::run_prepared_leased_scoped_stream(argc, argv, [](
                   int channel, std::shared_ptr<const nvr::Image> image,
                   std::size_t count) -> std::unique_ptr<PreparedScopedFixture> {
            return std::make_unique<ScopedStreamWorker>(channel, std::move(image), count, true);
        });
    }
    return worker::run_prepared_reviewed_scoped_stream(argc, argv, [](
               int channel, std::shared_ptr<const nvr::Image> image,
               std::size_t count) -> std::unique_ptr<PreparedScopedFixture> {
        return std::make_unique<ScopedStreamWorker>(channel, std::move(image), count);
    });
}
} // namespace neura::server
#endif
