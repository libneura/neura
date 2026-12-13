#pragma once

// Dedicated test executable only: authenticated prepared bootstrap, then
// one long-lived verified App heap under the unchanged kernel allowlist.
#include "server/bodyless_app_exchange.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/scoped_app_registry.hpp"
#include "prepared_scoped_wire.hpp"
#include "prepared_scoped_permits.hpp"

#include <poll.h>
#include <sys/random.h>

namespace neura::testing {
namespace w = neura::server::worker;
using namespace std::chrono_literals;
using server::ScopedAppRegistry;

class PreparedScopedWorker final : public w::PreparedScopedFixture {
    using Receipt = ScopedAppRegistry::Receipt;
    using Clock = w::Clock;
    static constexpr unsigned lanes = 2;
    using Control = scoped_wire::Control;

    class Signature final : public nvm::HostService {
    public:
        explicit Signature(nvm::HostSignature s) : signature_(std::move(s)) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest&) override { throw std::logic_error("scoped event adapter invoked directly"); }
    private:
        nvm::HostSignature signature_;
    };

    struct Slot {
        std::optional<w::MuxKey> route{};
        std::optional<ScopedAppRegistry::Key> request{};
        Clock::time_point deadline{};
        std::string target{};
        std::uint64_t sequence = 0;
        unsigned phase = 0;
        bool incoming_done = false, cancel = false;
        std::optional<ScopedAppRegistry::Reply> reply{};
        std::optional<Receipt> held_permit{};
    };

public:
    PreparedScopedWorker(int fd, std::shared_ptr<const nvr::Image> program, std::size_t limit)
        : stream_(fd, w::PeerRole::Worker, scoped_wire::limits, 1024, 256),
          image_(std::move(program)), modes_(image_ ? image_->imports.size() : 0, 2),
          vm_(check_image(image_), std::span<const std::string>{}, limits()), scopes_(vm_, scoped_wire::app_slots), permits_(scopes_) {
        if (limit != w::MuxClock::anchor_count) throw std::invalid_argument("scoped fixture needs the bounded rolling bank size");
        const nvm::HostType u64{nvr::TypeKind::Unsigned, 64}, u32{nvr::TypeKind::Unsigned, 32}, text{nvr::TypeKind::Text};
        Signature receive({"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {u64, text}}, u32});
        Signature permit({"neura.service.scoped.permit", 1, {u64}, {}, u32});
        Signature respond({"neura.service.scoped.respond", 1, {u64, u32, text}, {}, u32});
        nvm::HostRegistry registry;
        registry.add(receive);
        registry.add(permit);
        registry.add(respond);
        for (const auto* service : nvm::bind(*image_, registry).services) {
            if (service == &receive) kinds_.push_back(Receipt::Kind::Assign);
            else if (service == &permit) kinds_.push_back(Receipt::Kind::Permit);
            else if (service == &respond) kinds_.push_back(Receipt::Kind::Respond);
            else throw std::logic_error("unsupported scoped provider");
        }
        if (kinds_.size() != 3 || !std::ranges::all_of(std::array{Receipt::Kind::Assign, Receipt::Kind::Permit, Receipt::Kind::Respond},
                [&](auto kind) { return std::ranges::count(kinds_, kind) == 1; }))
            throw std::invalid_argument("scoped profile needs the exact three typed imports");
        waiting_.reserve(lanes);
    }

    int wake_descriptor() const override { return permits_.descriptor(); }

    void check_ready(Clock::time_point end) override {
        while (Clock::now() < end && waiting_.size() < lanes) {
            if (auto event = vm_.advance_slice(64)) {
                if (event->kind == nvm::Event::Kind::Poll) continue;
                if (event->kind != nvm::Event::Kind::HostRequest || which(*event) != Receipt::Kind::Assign)
                    throw std::runtime_error("guest failed closed before both scoped lanes were ready");
                host(*event);
            }
        }
        if (waiting_.size() != lanes) throw std::runtime_error("scoped guest startup was not ready within its bound");
    }

    bool run(Clock::time_point end) override {
        activate_fresh_bank();
        send_initial_bank(end);
        while (Clock::now() < end) {
            bool progress = false;
            scopes_.expire();
            if (!eof_) {
                const auto result = stream_.read_once();
                if (result == w::MuxIo::Closed) {
                    if (physical() || control_.slot.route) return false; // Unacknowledged outcomes are discarded.
                    eof_ = true;
                } else if (result == w::MuxIo::Protocol || result == w::MuxIo::Error) return false;
                if (const auto key = stream_.received()) {
                    auto packet = stream_.pop(*key);
                    if (!packet || !input(*key, std::move(*packet), stream_.received_deadline())) return false;
                }
                progress = result == w::MuxIo::Progress || result == w::MuxIo::Retry;
            }
            // Control and original VM deadlines win before queued provider
            // readiness is allowed to reach the owner's commit edge.
            permits_.service();

            for (auto& slot : slots_) {
                if (slot.request) {
                    if (auto out = scopes_.take(*slot.request)) {
                        slot.request.reset();
                        if (out->response) slot.reply = std::move(out->response);
                        else slot.reply = ScopedAppRegistry::Reply{
                            out->result == ScopedAppRegistry::Result::Timeout ? 504u
                            : out->result == ScopedAppRegistry::Result::Cancelled ? 503u : 502u, {}};
                        progress = true;
                    }
                }
            }

            // Fixture witness can progress only while a different actual
            // request scope is still parked at its typed permit. The parent
            // uses this as a barrier before injecting a fatal guest fault.
            const bool have_holder = std::ranges::any_of(slots_, [&](const auto& slot) {
                return slot.target == "/?hold-worker" && slot.held_permit &&
                       vm_.scoped_host_request_scope(slot.held_permit->owner.task, slot.held_permit->sequence)
                           == slot.held_permit->owner.scope;
            });
            if (have_holder) for (auto& slot : slots_) {
                if (slot.target == "/?observe-held" && slot.held_permit && scopes_.settle(*slot.held_permit)) {
                    slot.held_permit.reset();
                    progress = true;
                }
            }

            const bool draining = (eof_ || draining_) && !physical() && !control_.slot.route;
            if (draining) permits_.drain();
            for (auto it = waiting_.begin(); it != waiting_.end();) {
                if (auto receipt = scopes_.assign(*it)) {
                    if (!scopes_.settle(*receipt)) scopes_.expire();
                    it = waiting_.erase(it);
                    progress = true;
                } else if (draining) {
                    vm_.deliver(it->request.sequence, cancelled());
                    it = waiting_.erase(it);
                    progress = true;
                } else ++it;
            }

            if (app_finished_) {
                if (eof_) return true;
            } else if (auto event = vm_.advance_slice(64)) {
                switch (event->kind) {
                case nvm::Event::Kind::Completed:
                    if (!draining || event->status) return false;
                    app_finished_ = true;
                    if (eof_) return true;
                    // The guest is done, but a trailing advisory Cancel
                    // may still be in the parent's outbound buffer. Wait
                    // for its explicit EOF after it retires every frame.
                    progress = true;
                    break;
                case nvm::Event::Kind::Trapped:
                    return false;
                case nvm::Event::Kind::HostRequest:
                    host(*event);
                    progress = true;
                    break;
                case nvm::Event::Kind::Cancel:
                    if (!permits_.cancellation_event(*event)) return false;
                    progress = true;
                    break;
                case nvm::Event::Kind::Poll:
                    progress = true;
                    if (event->timer) return false;
                    break;
                case nvm::Event::Kind::Waiting:
                    if (event->timer) return false;
                    break;
                }
            } else progress = true; // The guest used a bounded turn.

            if (!eof_) {
                progress |= output();
                const auto result = stream_.write_once();
                if (result == w::MuxIo::Protocol || result == w::MuxIo::Error || result == w::MuxIo::Closed) return false;
                progress |= result == w::MuxIo::Progress || result == w::MuxIo::Retry;
                for (auto& slot : slots_) if (retire(slot)) progress = true;
                if (retire(control_.slot)) {
                    control_.operation.reset();
                    progress = true;
                }
            }
            if (progress) continue;
            if (eof_) return false;
            // Admission deadlines still progress when the socket is idle.
            pollfd poll{stream_.descriptor(), static_cast<short>(POLLIN | (stream_.writing() ? POLLOUT : 0)), 0};
            if (::poll(&poll, 1, 10) < 0 && errno != EINTR) return false;
        }
        return false;
    }

private:
    static const nvr::Image& check_image(const std::shared_ptr<const nvr::Image>& image) {
        if (!image || !image->transferable_layouts || image->native_library || !image->callbacks.empty())
            throw std::invalid_argument("scoped prepared fixture requires a task image without native bindings");
        using Op = nvr::SchedulerOp;
        for (const auto& function : image->functions) for (const auto& block : function.blocks)
            for (const auto& exit : block.exits) if (exit.kind == nvr::ExitKind::Scheduler &&
                (nvr::is_request_operation(exit.scheduler) || exit.scheduler == Op::TimerOpen ||
                 exit.scheduler == Op::TimerWait || exit.scheduler == Op::ScopeSetDeadline || exit.scheduler == Op::Select ||
                 exit.scheduler == Op::ParallelStart || exit.scheduler == Op::ParallelFinish))
                throw std::invalid_argument("scoped prepared fixture does not support started I/O, timers or nested parallelism");
        return *image;
    }

    nvm::RunLimits limits() const {
        nvm::RunLimits l;
        l.tier = 0;
        l.jit = jit::Mode::Off;
        l.tier_check_off = "isolated scoped App fixture";
        l.host_scope_tracking = true;
        l.host_modes = &modes_;
        l.max_steps = 2'000'000;
        l.max_frames = 256;
        l.max_heap_cells = 65'536;
        l.max_tasks = 8;
        l.max_pending_requests = lanes;
        l.max_queued_messages = 16;
        return l;
    }

    void activate_fresh_bank() {
        const auto sample = w::MuxClock::now();
        if (!sample) throw std::runtime_error("scoped fixture needs a monotonic clock");
        if (!next_token_) {
            // One per-incarnation random seed is enough for this authenticated
            // channel. A checked monotonically increasing range cannot repeat
            // a token at a rolling-bank boundary.
            if (::getrandom(&next_token_, sizeof(next_token_), GRND_NONBLOCK) != sizeof(next_token_))
                throw std::runtime_error("scoped fixture could not obtain deadline tokens");
            next_token_ = (next_token_ & 0x00ff'ffff'ffff'ffffULL) + 1;
        }
        if (next_token_ > UINT64_MAX - tokens_.size())
            throw std::overflow_error("scoped grant identities exhausted");
        for (auto& token : tokens_) token = next_token_++;
        anchor_ = *sample;
    }

    void send_initial_bank(Clock::time_point hard) {
        const auto bytes = w::MuxClock::encode_anchor(tokens_);
        std::size_t sent = 0;
        const auto end = std::min(hard, Clock::now() + 500ms);
        while (sent < bytes.size() && Clock::now() < end) {
            const auto count = ::send(stream_.descriptor(), bytes.data() + sent, bytes.size() - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count > 0) sent += static_cast<std::size_t>(count);
            else if (count < 0 && errno == EINTR) continue;
            else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd fd{stream_.descriptor(), POLLOUT, 0};
                if (::poll(&fd, 1, 10) < 0 && errno != EINTR) break;
            } else break;
        }
        if (sent != bytes.size()) throw std::runtime_error("scoped fixture could not publish its deadline bank");
    }

    bool input(w::MuxKey key, w::Frame packet, std::optional<w::MuxDeadline> grant) {
        if (key.slot == scoped_wire::control_slot) return input_control(key, packet, grant);
        auto& slot = slots_.at(key.slot);
        if (packet.kind == w::FrameKind::Assign) {
            if (slot.route || !grant || draining_ || control_.slot.route) return false;
            auto request = w::decode_assign(packet.body);
            const auto clock_before = Clock::now();
            const auto observed = w::MuxClock::now();
            auto due = observed ? w::MuxClock::anchored_due(anchor_, *observed, tokens_, *grant) : std::nullopt;
            if (!due || !request || !server::BodylessAppExchange::supported(*request, true)) return false;
            const auto remaining = *due > *observed ? *due - *observed : 0;
            if (remaining > 5'000'000'000) return false;
            slot.route = key;
            slot.deadline = clock_before + std::chrono::nanoseconds(remaining);
            slot.target = std::move(request->target);
            return true;
        }
        if (slot.route != key) return false;
        if (packet.kind == w::FrameKind::Cancel) {
            slot.cancel = true;
            if (slot.request) permits_.cancel(*slot.request);
            return true;
        }
        if (packet.kind != w::FrameKind::BodyEnd || slot.incoming_done) return false;
        slot.incoming_done = true;
        const auto now = Clock::now();
        if (now >= slot.deadline) slot.reply = ScopedAppRegistry::Reply{504, {}};
        else if (slot.cancel) slot.reply = ScopedAppRegistry::Reply{503, {}};
        else {
            slot.request = scopes_.enqueue(slot.target, slot.deadline);
            if (!slot.request) slot.reply = ScopedAppRegistry::Reply{503, {}};
        }
        return true;
    }

    bool input_control(w::MuxKey key, const w::Frame& packet, std::optional<w::MuxDeadline> grant) {
        auto& slot = control_.slot;
        if (packet.kind == w::FrameKind::Assign) {
            if (slot.route || draining_) return false;
            auto operation = scoped_wire::decode(packet, grant);
            if (!operation) return false;
            slot.route = key;
            control_.operation = operation;
            if (*operation == Control::Drain) draining_ = true;
            return true;
        }
        if (packet.kind != w::FrameKind::BodyEnd || slot.route != key || slot.incoming_done || !control_.operation)
            return false;
        slot.incoming_done = true;
        if (*control_.operation == Control::Drain) {
            slot.reply = ScopedAppRegistry::Reply{204, {}};
        } else {
            // FIFO on the authenticated stream: every old-bank Assign is
            // already parsed. Existing scopes retain their admitted deadlines.
            activate_fresh_bank();
            const auto body = w::MuxClock::encode_anchor(tokens_);
            slot.reply = ScopedAppRegistry::Reply{200, std::string(body.begin(), body.end())};
        }
        return true;
    }

    Receipt::Kind which(const nvm::Event& event) const {
        if (event.request.import >= kinds_.size() || !vm_.scoped_host_request_scope(event.task, event.request.sequence))
            throw std::runtime_error("scoped worker refused host event without exact live authority");
        return kinds_[event.request.import];
    }

    static nvm::HostCompletion cancelled() { return nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}); }

    void host(const nvm::Event& event) {
        const auto& args = event.request.arguments;
        switch (which(event)) {
        case Receipt::Kind::Assign: {
            const auto scope = vm_.scoped_host_request_scope(event.task, event.request.sequence);
            if (waiting_.size() >= lanes || std::ranges::any_of(waiting_, [&](const auto& other) {
                    return vm_.scoped_host_request_scope(other.task, other.request.sequence) == scope;
                })) throw std::runtime_error("scoped worker exceeded distinct ready lane capacity");
            waiting_.push_back(event);
            return;
        }
        case Receipt::Kind::Permit: {
            if (args.size() != 1) throw std::runtime_error("invalid scoped permit ABI");
            auto receipt = scopes_.permit(event, args[0].bits);
            if (!receipt) vm_.deliver(event.request.sequence, cancelled());
            else {
                const auto slot = std::ranges::find_if(slots_, [&](const auto& slot) { return slot.request == receipt->request; });
                if (slot == slots_.end()) throw std::logic_error("scoped permit lost its NWM2 route");
                if (PreparedScopedPermits::handles(slot->target)) {
                    permits_.permit(*receipt, slot->target);
                } else if (slot->target == "/?hold-worker" || slot->target == "/?observe-held") slot->held_permit = *receipt;
                else if (!scopes_.settle(*receipt)) scopes_.expire();
            }
            return;
        }
        case Receipt::Kind::Respond: {
            if (args.size() != 3 || args[1].bits > UINT32_MAX) throw std::runtime_error("invalid scoped reply ABI");
            auto receipt = scopes_.respond(event, args[0].bits, static_cast<std::uint32_t>(args[1].bits), args[2].bytes);
            if (!receipt) vm_.deliver(event.request.sequence, cancelled());
            else if (!scopes_.settle(*receipt)) scopes_.expire();
            return;
        }
        }
    }

    bool physical() const {
        return std::ranges::any_of(slots_, [](const auto& slot) { return slot.route.has_value(); });
    }

    bool retire(Slot& slot) {
        if (!slot.route || slot.phase != 4 || !stream_.retire(*slot.route)) return false;
        slot = Slot{};
        return true;
    }

    bool write_slot(Slot& slot, bool control) {
        if (!slot.route || !slot.incoming_done || !slot.reply || slot.phase == 4) return false;
        w::FrameKind kind;
        std::vector<std::uint8_t> body;
        auto next = slot.phase + 1;
        switch (slot.phase) {
        case 0: {
            nvm::HeaderPairs headers;
            if (!control) headers.emplace_back("Content-Type", "text/plain; charset=utf-8");
            kind = w::FrameKind::Head;
            body = w::encode_head({slot.reply->status, std::move(headers),
                                   static_cast<std::int64_t>(slot.reply->body.size())});
            if (slot.reply->body.empty()) next = 2;
            break;
        }
        case 1:
            kind = w::FrameKind::BodyChunk;
            body.assign(slot.reply->body.begin(), slot.reply->body.end());
            break;
        case 2: kind = w::FrameKind::BodyEnd; break;
        case 3: kind = w::FrameKind::Done; break;
        default: throw std::logic_error("invalid scoped worker send phase");
        }
        const auto result = stream_.queue({*slot.route, w::Direction::WorkerToHost, slot.sequence, kind, body});
        if (result == w::MuxResult::Backpressure) return false;
        if (result != w::MuxResult::Accepted) throw std::runtime_error("scoped response failed NWM2 validation");
        ++slot.sequence;
        slot.phase = next;
        return true;
    }

    bool output() {
        if (stream_.writing()) return false;
        // Control responses are at most four bounded frames, so prompt
        // renewal does not make existing App outcomes wait indefinitely.
        if (write_slot(control_.slot, true)) return true;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto index = (output_cursor_ + i) % slots_.size();
            if (write_slot(slots_[index], false)) {
                output_cursor_ = (index + 1) % slots_.size();
                return true;
            }
        }
        return false;
    }

    w::WorkerMuxSocket stream_;
    const std::shared_ptr<const nvr::Image> image_;
    const std::vector<std::uint8_t> modes_;
    nvm::Execution vm_;
    ScopedAppRegistry scopes_;
    PreparedScopedPermits permits_;
    std::vector<Receipt::Kind> kinds_;
    std::vector<nvm::Event> waiting_;
    std::array<Slot, scoped_wire::app_slots> slots_{};
    struct {
        Slot slot{};
        std::optional<Control> operation{};
    } control_;
    w::MuxClock::Anchors tokens_{};
    std::uint64_t anchor_ = 0, next_token_ = 0;
    std::size_t output_cursor_ = 0;
    bool eof_ = false, draining_ = false, app_finished_ = false;
};
} // namespace neura::testing
