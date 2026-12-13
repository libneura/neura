#include "server/prepared_scoped_stream.hpp"

#ifdef __linux__
#include "server/bodyless_app_exchange.hpp"
#include "server/scoped_stream_wire.hpp"
#include "server/scoped_stream_profile.hpp"
#include "nvm/reactor_wakeup.hpp"

#include <condition_variable>
#include <poll.h>
#include <thread>

namespace neura::server {
using namespace worker;
using namespace std::chrono_literals;
namespace transport = scoped_stream_wire;

// The sole wire/controller owner. A connection writer may retain only a
// copied offer and its local projection, never a descriptor or guest slot.
class PreparedScopedStreamRelay {
    PreparedMuxProcess process_;

public:
    using Phase = PreparedScopedStreamSupervisor::Phase;
    using Result = PreparedScopedStreamSupervisor::Result;
    using Lease = ScopedStreamLease;
    using Control = transport::Control;

    PreparedScopedStreamRelay(PreparedMuxProcess launched, Clock::time_point started, Clock::time_point ready_by,
                              bool leased)
        : process_(std::move(launched)), pid(process_.pid()), tokens_(process_.receive_anchors(ready_by)),
          received_(MuxClock::now().value()), admit_until_(started + 4s),
          leased_(leased), lease_until_(ready_by),
          wire_(process_.release_socket(), PeerRole::Host, transport::limits, 1024, 57),
          signal_(wake_.subscribe().value()), watch_(wake_.watch()) {
        if (!transport::consecutive(tokens_)) throw std::runtime_error("invalid initial scoped stream clock bank");
        reactor_ = std::jthread([this] { run(); });
    }

    ~PreparedScopedStreamRelay() {
        drain(Clock::now());
        (void)join();
    }

    void drain(Clock::time_point cutoff) {
        const std::lock_guard lock(owner_);
        if (terminal()) return;
        if (!cutoff_ || cutoff < *cutoff_) cutoff_ = cutoff;
        phase_ = Phase::Draining;
        lifecycle_updated_.notify_all();
        for (auto& s : slots_) if (s.job && s.job->writer) s.job->writer->tighten(*cutoff_);
        wake();
    }

    Phase phase() {
        const std::lock_guard lock(owner_);
        return phase_ == Phase::Ready && Clock::now() >= active_cutoff() ? Phase::Draining : phase_;
    }

    bool renew_lifecycle(Clock::time_point until) {
        std::unique_lock lock(owner_);
        if (!leased_ || phase_ != Phase::Ready || lease_request_ || credit_request_) return false;
        const auto now = Clock::now();
        if (now >= lease_until_ || until <= lease_until_ + transport::lease_supervisor_margin ||
            until > now + transport::lease_window || next_lease_ == UINT64_MAX)
            return false;
        const auto previous_cutoff = lease_until_;
        const auto stamp = ++next_lease_;
        lease_request_ = LeaseRequest{until, stamp};
        wake();
        // Only a complete authenticated control ACK can extend an
        // existing window; a queued extension cannot resurrect it.
        (void)lifecycle_updated_.wait_until(lock, previous_cutoff, [&] {
            return phase_ != Phase::Ready || committed_lease_ == stamp;
        });
        return phase_ == Phase::Ready && committed_lease_ == stamp;
    }

    std::optional<nvm::Execution::ScopedAppCredit> grant_execution_credit(std::uint64_t steps) {
        std::unique_lock lock(owner_);
        if (!leased_ || !committed_lease_ || phase_ != Phase::Ready || Clock::now() >= lease_until_ || lease_request_ ||
            credit_caller_ || credit_request_ || next_credit_ == UINT64_MAX || !steps ||
            steps > nvm::Execution::max_scoped_app_credit ||
            std::ranges::any_of(slots_, [](const Lane& lane) { return lane.job || lane.key; })) return {};
        const auto stamp = ++next_credit_;
        credit_request_ = CreditRequest{stamp, steps};
        credit_caller_ = true;
        wake();
        (void)lifecycle_updated_.wait_until(lock, lease_until_, [&] {
            return phase_ != Phase::Ready || completed_credit_ == stamp;
        });
        credit_caller_ = false;
        return phase_ == Phase::Ready && completed_credit_ == stamp ? latest_credit_ : std::nullopt;
    }

    std::size_t retained_requests() {
        const std::lock_guard lock(owner_);
        return std::ranges::count_if(slots_, [](const Lane& lane) { return bool(lane.job); });
    }

    Phase join() {
        if (reactor_.joinable()) reactor_.join();
        return phase();
    }

    Result serve(nvm::ServerRequest request, http::ResponseWriter& writer, Clock::time_point deadline,
                 const std::function<bool()>& disconnected) {
        auto job = admit(std::move(request), deadline);
        if (!job) {
            if (writer.start(503, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
            return Result::Unavailable;
        }
        struct Leave {
            PreparedScopedStreamRelay& relay;
            std::shared_ptr<Job> job;
            http::ResponseWriter& writer;
            ~Leave() { writer.on_cancel({}); relay.cancel(job, /*detach=*/true); }
        } leave{*this, job, writer};
        writer.on_cancel([this, job] { cancel(job, false); });
        bool claimed = false, started = false;
        while (Clock::now() < deadline) {
            if (disconnected && disconnected()) { cancel(job, false); return Result::Truncated; }
            std::shared_ptr<Lease> stream;
            unsigned status{};
            bool done = false;
            {
                const std::lock_guard lock(owner_);
                stream = job->writer;
                status = job->status;
                done = job->done;
            }
            if (done) {
                if (started) return stream && stream->terminal() == Lease::Terminal::Complete ? Result::Complete : Result::Truncated;
                if (writer.start(static_cast<int>(status), {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                return Result::Unavailable;
            }
            if (stream) {
                if (!claimed) {
                    claimed = stream->claim_writer();
                    if (!claimed) return Result::Truncated;
                }
                if (auto offer = stream->take(); offer && stream->authorize(offer->receipt)) {
                    auto rc = http::StreamStatus::Failed;
                    try {
                        switch (offer->receipt.kind) {
                        case Lease::Kind::Open:
                            rc = writer.start(200, {{"Content-Type", std::string(transport::media)}}, {});
                            if (rc == http::StreamStatus::Ready) started = true;
                            break;
                        case Lease::Kind::Chunk: rc = writer.write(offer->bytes); break;
                        case Lease::Kind::Finish: rc = writer.finish(); break;
                        }
                    } catch (...) {
                        cancel(job, false);
                        (void)stream->complete(offer->receipt, false);
                        wake();
                        throw;
                    }
                    if (!stream->complete(offer->receipt, rc == http::StreamStatus::Ready))
                        throw std::logic_error("scoped stream writer lost its physical projection");
                    wake();
                    if (rc != http::StreamStatus::Ready) { cancel(job, false); return Result::Truncated; }
                    continue;
                }
            }
            std::this_thread::sleep_for(1ms);
        }
        cancel(job, false);
        if (!started && writer.start(504, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
        return started ? Result::Truncated : Result::Unavailable;
    }

    const pid_t pid;

private:
    struct Job {
        nvm::ServerRequest request;
        Clock::time_point deadline;
        std::shared_ptr<Lease> writer{};
        unsigned status = 502;
        bool attached = true, cancelled = false, done = false;
    };
    struct Lane {
        std::shared_ptr<Job> job{};
        std::optional<MuxKey> key{};
        std::optional<transport::Message> pending{};
        std::optional<Lease::Receipt> prior{};
        std::optional<std::string> chunk{};
        std::vector<std::uint8_t> request{};
        std::optional<MuxDeadline> grant{};
        std::uint64_t generation = 0, sequence = 0;
        std::uint32_t calls = 0;
        bool sent_end = false, sent_cancel = false, headed = false, streaming = false;
        bool ended = false, finish_seen = false, done = false, ack_ready = false;
        bool ack_success = false;
    };

    struct LeaseStamp {
        Clock::time_point until;
        MuxDeadline deadline;
    };
    struct LeaseRequest {
        Clock::time_point upper_bound;
        std::uint64_t stamp;
        std::optional<LeaseStamp> commit{};
    };
    struct CreditRequest { std::uint64_t stamp, steps; };
    struct ControlSlot {
        std::optional<MuxKey> key{};
        Control operation = Control::Drain;
        std::uint64_t generation = 0, sequence = 0;
        std::vector<std::uint8_t> payload{};
        Clock::time_point sent{};
        bool headed = false, ended = false, denied = false;
    };

    bool needs_bank() const {
        const auto now = MuxClock::now();
        constexpr auto refresh_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(scoped_wire::bank_refresh).count();
        return !now || *now < received_ || *now - received_ >= refresh_ns || token_ == tokens_.size();
    }

    void start_control(Control operation) {
        if (control_.generation == UINT64_MAX) throw std::overflow_error("scoped stream control generations exhausted");
        control_.key = MuxKey{transport::control_slot, ++control_.generation};
        control_.operation = operation;
        control_.sent = Clock::now();
    }

    Clock::time_point active_cutoff() const { return leased_ ? lease_until_ : admit_until_; }

    void wake() { (void)signal_.notify(); }

    std::shared_ptr<Job> admit(nvm::ServerRequest request, Clock::time_point deadline) {
        auto job = std::make_shared<Job>(Job{std::move(request), deadline});
        const std::lock_guard lock(owner_);
        const auto now = Clock::now();
        if (phase_ != Phase::Ready || deadline <= now || now >= active_cutoff() ||
            (leased_ && !committed_lease_) || credit_request_) return {};
        for (auto& lane : slots_) if (!lane.job) {
            lane.job = job;
            wake();
            return job;
        }
        return {};
    }

    void cancel(const std::shared_ptr<Job>& job, bool detach) {
        const std::lock_guard lock(owner_);
        if (detach) job->attached = false;
        if (!job->done) {
            job->cancelled = true;
            if (job->writer) job->writer->disconnect();
        }
        wake();
    }

    bool terminal() const { return phase_ == Phase::Graceful || phase_ == Phase::Forced || phase_ == Phase::Lost; }

    bool any_physical() const {
        return std::ranges::any_of(slots_, [](const Lane& lane) { return lane.key.has_value(); });
    }

    void retire(Lane& lane) {
        if (lane.key && lane.done && wire_.retire(*lane.key)) {
            lane.key.reset();
            lane.job->done = true;
            if (lane.job->writer && lane.job->writer->terminal() != Lease::Terminal::Complete) lane.job->writer->disconnect();
        }
        if (lane.job && lane.job->done && !lane.job->attached && !lane.key)
            lane = Lane{.generation = lane.generation};
    }

    bool accept_control(MuxKey key, Frame frame) {
        if (key != control_.key || drain_ack_) return false;
        const auto expected = control_.denied ? 0 : transport::control_bytes(control_.operation);
        switch (frame.kind) {
        case FrameKind::Head: {
            const auto head = decode_head(frame.body);
            if (!head || control_.headed || !head->headers.empty()) return false;
            if (control_.operation == Control::GrantCredit && head->status == 409 && head->body_length == 0)
                control_.denied = true;
            else if (head->status != (expected ? 200u : 204u) ||
                     head->body_length != static_cast<std::int64_t>(expected)) return false;
            control_.headed = true;
            return true;
        }
        case FrameKind::BodyChunk:
            if (!expected || !control_.headed || control_.ended || frame.body.empty() ||
                frame.body.size() > expected - control_.payload.size()) return false;
            control_.payload.insert(control_.payload.end(), frame.body.begin(), frame.body.end());
            return true;
        case FrameKind::BodyEnd:
            if (!control_.headed || control_.ended || control_.payload.size() != expected) return false;
            control_.ended = true;
            return true;
        case FrameKind::Done:
            if (!control_.ended || !wire_.retire(key) || !commit_control()) return false;
            control_ = ControlSlot{.generation = control_.generation};
            return true;
        default: return false;
        }
    }

    bool commit_control() {
        switch (control_.operation) {
        case Control::RenewBank: {
            const auto bank = MuxClock::decode_anchor(control_.payload);
            const auto stamp = MuxClock::now();
            if (!bank || !transport::next_bank(tokens_, *bank) || !stamp || *stamp < received_) return false;
            // Full receipt, not the child's earlier sample. Only impacts
            // future Assigns. Already issued request grants are immutable.
            tokens_ = *bank;
            received_ = *stamp;
            token_ = 0;
            return true;
        }
        case Control::Drain:
            drain_ack_ = true;
            return true;
        case Control::ProbeLease: {
            const auto challenge = mux::read_le(control_.payload);
            const auto received = Clock::now();
            if (!challenge || (last_challenge_ && (last_challenge_ == UINT64_MAX || challenge != last_challenge_ + 1)) ||
                !lease_request_ || lease_request_->commit || received >= lease_until_) return false;
            last_challenge_ = challenge;
            if (phase_ != Phase::Ready) { lease_request_.reset(); return true; }
            // Local elapsed clocks have the same kernel rate; offsets
            // need not match. The child's sample is physically between
            // our control send and full receive. Subtracting receipt
            // delay from the grant ensures it cannot exceed upper_bound.
            // Our own watchdog uses the earliest possible sample minus
            // a margin, so an ACK never implies life beyond child authority.
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(lease_request_->upper_bound - received);
            const auto cutoff = control_.sent + remaining - transport::lease_supervisor_margin;
            if (remaining.count() <= 0 || remaining.count() > transport::lease_window_ns || cutoff <= lease_until_)
                return false;
            lease_request_->commit = LeaseStamp{cutoff,
                MuxDeadline{static_cast<std::uint64_t>(remaining.count()), transport::lease_device, challenge}};
            return true;
        }
        case Control::GrantCredit: {
            if (!credit_request_ || !control_.key || Clock::now() >= lease_until_) return false;
            latest_credit_.reset();
            if (!control_.denied) {
                const auto data = std::span(control_.payload);
                const nvm::Execution::ScopedAppCredit credit{mux::read_le(data.first(8)),
                    mux::read_le(data.subspan(8, 8)), mux::read_le(data.subspan(16, 8))};
                if (credit.generation != control_.key->generation || credit.charged < last_credit_charge_ ||
                    credit.ceiling > ScopedStreamProfileV2::lifetime_steps || credit.charged >= credit.ceiling ||
                    credit.ceiling - credit.charged != credit_request_->steps)
                    return false;
                last_credit_charge_ = credit.charged;
                latest_credit_ = credit;
            }
            completed_credit_ = credit_request_->stamp;
            credit_request_.reset();
            lifecycle_updated_.notify_all();
            return true;
        }
        case Control::CommitLease:
            if (Clock::now() >= lease_until_ || !lease_request_ || !lease_request_->commit) return false;
            if (phase_ == Phase::Ready) {
                lease_until_ = lease_request_->commit->until;
                committed_lease_ = lease_request_->stamp;
            }
            lease_request_.reset();
            lifecycle_updated_.notify_all();
            return true;
        }
        return false;
    }

    bool accept(MuxKey key, Frame frame) {
        if (key.slot == transport::control_slot) return accept_control(key, std::move(frame));
        if (key.slot >= slots_.size()) return false;
        auto& lane = slots_[key.slot];
        if (lane.key != key || !lane.job) return false;
        auto& job = *lane.job;
        switch (frame.kind) {
        case FrameKind::Head: {
            const auto head = decode_head(frame.body);
            if (!head || lane.headed) return false;
            lane.headed = true;
            if (head->body_length == -1) {
                lane.streaming = head->status == 200 &&
                    head->headers == nvm::HeaderPairs{{"Content-Type", std::string(transport::media)}};
                return lane.streaming;
            }
            if (head->body_length != 0 || !head->headers.empty() || (head->status != 503 && head->status != 504)) return false;
            job.status = head->status;
            return true;
        }
        case FrameKind::BodyChunk:
            if (!lane.streaming || !lane.prior || lane.ended || lane.pending || lane.chunk ||
                frame.body.empty() || frame.body.size() > Lease::chunk_limit) return false;
            lane.chunk.emplace(frame.body.begin(), frame.body.end());
            return true;
        case FrameKind::Call: {
            const auto msg = transport::decode(frame.body);
            if (!msg || !msg->success || lane.pending || !lane.streaming || msg->call != lane.calls + 1) return false;
            const auto& identity = msg->receipt;
            const auto kind = identity.kind;
            if (!lane.prior) {
                if (kind != Lease::Kind::Open || lane.chunk || lane.ended) return false;
                job.writer = std::shared_ptr<Lease>(new Lease(identity.request, job.deadline));
            } else if (kind == Lease::Kind::Open || lane.finish_seen || identity.request != lane.prior->request ||
                       identity.scope != lane.prior->scope || identity.sequence <= lane.prior->sequence ||
                       (kind == Lease::Kind::Chunk ? !lane.chunk || lane.ended : lane.chunk.has_value() || !lane.ended))
                return false;
            lane.prior = identity;
            lane.pending = msg;
            lane.calls = msg->call;
            lane.finish_seen = kind == Lease::Kind::Finish;
            lane.ack_success = false;
            if (job.cancelled) job.writer->disconnect();
            if (!job.writer->publish({identity, lane.chunk.value_or("")})) {
                job.writer->disconnect();
                job.cancelled = true;
                lane.ack_ready = true;
            }
            lane.chunk.reset();
            return true;
        }
        case FrameKind::BodyEnd:
            if (!lane.headed || lane.pending || lane.chunk || lane.ended) return false;
            lane.ended = true;
            return true;
        case FrameKind::Done:
            if (!lane.ended || lane.pending || lane.chunk || lane.done) return false;
            lane.done = true;
            return true;
        default: return false;
        }
    }

    bool send(MuxKey key, std::uint64_t& seq, FrameKind kind, std::vector<std::uint8_t> payload = {},
              std::optional<MuxDeadline> grant = {}) {
        const auto queued = wire_.queue({key, Direction::HostToWorker, seq, kind, std::move(payload), grant});
        if (queued == MuxResult::Backpressure) return false;
        if (queued != MuxResult::Accepted) throw std::runtime_error("invalid scoped stream supervisor output");
        ++seq;
        return true;
    }

    bool next(std::uint32_t index, Lane& lane) {
        if (!lane.job || lane.job->done) return false;
        auto& job = *lane.job;
        if (Clock::now() >= job.deadline) {
            job.cancelled = true;
            if (job.writer) job.writer->disconnect();
        }
        if (!lane.key) {
            if (phase_ != Phase::Ready || job.cancelled || Clock::now() >= active_cutoff()) {
                job.status = Clock::now() >= job.deadline ? 504 : 503;
                job.done = true;
                return true;
            }
            if (control_.key || needs_bank()) return false;
            const auto now = MuxClock::now();
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(job.deadline - Clock::now()).count();
            if (!now || left <= 0 || *now < received_ || static_cast<std::uint64_t>(left) > INT64_MAX - *now ||
                *now + static_cast<std::uint64_t>(left) - received_ > MuxClock::maximum_nanos ||
                lane.generation == UINT64_MAX)
                return false;
            const auto grant = MuxDeadline{*now + static_cast<std::uint64_t>(left) - received_,
                                           MuxDeadline::anchor_device, tokens_[token_]};
            const auto key = MuxKey{index, lane.generation + 1};
            if (!send(key, lane.sequence, FrameKind::Assign, encode_assign(job.request), grant)) return false;
            lane.key = key;
            ++lane.generation;
            ++token_;
            return true;
        }
        if (lane.done) return false;
        if (job.cancelled && !lane.sent_cancel) return lane.sent_cancel = send(*lane.key, lane.sequence, FrameKind::Cancel);
        if (!lane.sent_end) return lane.sent_end = send(*lane.key, lane.sequence, FrameKind::BodyEnd);
        if (!lane.pending) return false;
        auto& writer = *job.writer;
        if (const auto ack = writer.collect()) {
            if (ack->receipt != lane.pending->receipt) throw std::runtime_error("wrong-scoped physical writer ACK");
            lane.ack_ready = true;
            lane.ack_success = ack->success && !job.cancelled;
        }
        if (writer.terminal() == Lease::Terminal::Truncated || writer.terminal() == Lease::Terminal::AbortedBeforePublication) {
            job.cancelled = true;
            if (!writer.owns_physical(lane.pending->receipt)) lane.ack_ready = true;
        }
        if (!lane.ack_ready) return false;
        lane.pending->success = lane.ack_success && !job.cancelled;
        if (!send(*lane.key, lane.sequence, FrameKind::Return, transport::encode(*lane.pending))) return false;
        lane.pending.reset();
        lane.ack_ready = false;
        return true;
    }

    bool output() {
        if (wire_.writing()) return false;
        if (!control_.key && !drain_ack_) {
            if (phase_ == Phase::Draining) start_control(Control::Drain);
            else if (lease_request_) {
                start_control(lease_request_->commit ? Control::CommitLease : Control::ProbeLease);
            } else if (credit_request_) start_control(Control::GrantCredit);
            else if (needs_bank() && std::ranges::any_of(slots_, [](const Lane& lane) {
                return lane.job && !lane.key && !lane.job->done && !lane.job->cancelled &&
                       Clock::now() < lane.job->deadline;
            })) start_control(Control::RenewBank);
        }
        if (control_.key) {
            if (!control_.sequence) {
                std::optional<MuxDeadline> grant;
                if (control_.operation == Control::CommitLease) grant = lease_request_->commit->deadline;
                if (control_.operation == Control::GrantCredit)
                    grant = MuxDeadline{credit_request_->steps, transport::credit_device, control_.key->generation};
                return send(*control_.key, control_.sequence, FrameKind::Assign, transport::encode_control(control_.operation), grant);
            }
            if (control_.sequence == 1) return send(*control_.key, control_.sequence, FrameKind::BodyEnd);
            // Published streams may still ACK/cancel during renewal; only
            // new Assigns wait. The socket preserves old Assign/control order.
        }
        for (std::size_t n = 0; n < slots_.size(); ++n) {
            const auto slot = (cursor_ + n) % slots_.size();
            if (next(static_cast<std::uint32_t>(slot), slots_[slot])) { cursor_ = (slot + 1) % slots_.size(); return true; }
        }
        return false;
    }

    Phase loop() {
        for (;;) {
            bool progress = false;
            {
                const std::lock_guard lock(owner_);
                std::array<nvm::ReactorWakeup::Key, 1> keys;
                (void)wake_.drain(keys);
                if ((cutoff_ && Clock::now() >= *cutoff_) ||
                    (leased_ && Clock::now() >= lease_until_)) return Phase::Forced;
                if (phase_ == Phase::Ready && !leased_ && Clock::now() >= admit_until_) {
                    phase_ = Phase::Draining;
                    cutoff_ = Clock::now() + 4s;
                }
                const auto read = wire_.read_once();
                if (read == MuxIo::Closed && drain_ack_ && transmit_closed_ && !any_physical()) break;
                if (transport::bad(read)) return Phase::Lost;
                if (const auto key = wire_.received()) {
                    auto frame = wire_.pop(*key);
                    if (!frame || !accept(*key, std::move(*frame))) return Phase::Lost;
                }
                for (auto& lane : slots_) retire(lane);
                progress |= output();
                const auto write = wire_.write_once();
                if (transport::bad(write)) return Phase::Lost;
                progress |= read == MuxIo::Progress || read == MuxIo::Retry || write == MuxIo::Progress || write == MuxIo::Retry;
                if (drain_ack_ && !any_physical() && !wire_.writing() && !transmit_closed_) {
                    if (::shutdown(wire_.descriptor(), SHUT_WR) != 0) return Phase::Lost;
                    transmit_closed_ = true;
                }
            }
            if (progress) continue;
            pollfd wait[2]{{wire_.descriptor(), POLLIN, 0}, {watch_.descriptor(), POLLIN, 0}};
            if (::poll(wait, 2, 2) < 0 && errno != EINTR) return Phase::Lost;
        }
        const auto watchdog = Clock::now() + 1s;
        while (process_.pid() > 0) {
            Clock::time_point until;
            {
                const std::lock_guard lock(owner_);
                until = cutoff_.value_or(watchdog);
                if (leased_) until = std::min(until, lease_until_);
            }
            const auto now = Clock::now();
            if (now >= until) return Phase::Forced;
            if (now >= watchdog) return Phase::Lost;
            if (process_.reap_until(std::min({watchdog, until, now + 1ms}))) return Phase::Graceful;
        }
        return Phase::Lost;
    }

    void run() noexcept {
        Phase outcome = Phase::Lost;
        try { outcome = loop(); } catch (...) {}
        {
            const std::lock_guard lock(owner_);
            phase_ = Phase::Draining; // No admission while confirming a lost worker's reap.
            lifecycle_updated_.notify_all();
        }
        process_.terminate(); // Fail physical assignments only after exact reap.
        const std::lock_guard lock(owner_);
        for (auto& lane : slots_) if (lane.job && !lane.job->done) {
            if (lane.job->writer) lane.job->writer->disconnect();
            lane.job->done = true;
        }
        phase_ = outcome;
    }

    MuxClock::Anchors tokens_;
    std::uint64_t received_;
    const Clock::time_point admit_until_;
    const bool leased_;
    Clock::time_point lease_until_;
    std::uint64_t committed_lease_ = 0, next_lease_ = 0, last_challenge_ = 0;
    std::optional<LeaseRequest> lease_request_{};
    std::optional<CreditRequest> credit_request_{};
    std::optional<nvm::Execution::ScopedAppCredit> latest_credit_{};
    std::uint64_t next_credit_ = 0, completed_credit_ = 0, last_credit_charge_ = 0;
    bool credit_caller_ = false;
    std::condition_variable lifecycle_updated_;
    WorkerMuxSocket wire_;
    nvm::ReactorWakeup wake_{1};
    const nvm::ReactorWakeup::Publisher signal_;
    const nvm::ReactorWakeup::Watch watch_;
    std::array<Lane, transport::lanes> slots_{};
    std::mutex owner_;
    Phase phase_ = Phase::Ready;
    std::optional<Clock::time_point> cutoff_{};
    ControlSlot control_{};
    std::size_t cursor_ = 0, token_ = 0;
    bool drain_ack_ = false, transmit_closed_ = false;
    std::jthread reactor_;
};

struct PreparedScopedStreamSupervisor::State final : PreparedScopedStreamRelay {
    using PreparedScopedStreamRelay::PreparedScopedStreamRelay;
};

PreparedScopedStreamImage PreparedScopedStreamImage::pin(const std::filesystem::path& path, const ImageDigest& digest) {
    return PreparedScopedStreamImage(PreparedMuxImage::pin(path, digest));
}

std::unique_ptr<PreparedScopedStreamSupervisor> PreparedScopedStreamSupervisor::prepare(const PreparedScopedStreamImage& image) {
    const auto started = Clock::now(), ready_by = started + 2s;
    return std::unique_ptr<PreparedScopedStreamSupervisor>(new PreparedScopedStreamSupervisor(
        PreparedMuxProcess::start_reviewed_scoped_stream(image.image_, ready_by), started, ready_by, false));
}

std::unique_ptr<PreparedScopedStreamSupervisor> PreparedScopedStreamSupervisor::prepare_leased(const PreparedScopedStreamImage& image) {
    const auto started = Clock::now(), ready_by = started + transport::lease_startup;
    auto service = std::unique_ptr<PreparedScopedStreamSupervisor>(new PreparedScopedStreamSupervisor(
        PreparedMuxProcess::start_leased_scoped_stream(image.image_, ready_by), started, ready_by, true));
    if (!service->renew_lifecycle(Clock::now() + transport::lease_window))
        throw std::runtime_error("leased scoped stream did not authenticate its initial bounded supervisor lease");
    return service;
}

bool PreparedScopedStreamSupervisor::renew_lifecycle(Clock::time_point until) { return state_->renew_lifecycle(until); }
std::optional<nvm::Execution::ScopedAppCredit> PreparedScopedStreamSupervisor::grant_execution_credit(std::uint64_t steps) {
    return state_->grant_execution_credit(steps);
}

PreparedScopedStreamSupervisor::PreparedScopedStreamSupervisor(PreparedMuxProcess process, Clock::time_point started,
                                                               Clock::time_point ready_by,
                                                               bool leased)
    : state_(std::make_unique<State>(std::move(process), started, ready_by, leased)) {}

PreparedScopedStreamSupervisor::~PreparedScopedStreamSupervisor() = default;

PreparedScopedStreamSupervisor::Result PreparedScopedStreamSupervisor::serve_loopback(
        const http::RequestHead& head, http::ResponseWriter& writer, std::string_view peer,
        Clock::time_point deadline, const std::function<bool()>& disconnected) {
    const auto now = Clock::now();
    if (peer != "127.0.0.1" || deadline > now + 4s)
        throw std::invalid_argument("compiled scoped stream requires a bounded IPv4 loopback request");
    nvm::ServerRequest request;
    request.method = head.method;
    request.target = head.target;
    request.scheme = "http";
    request.peer = peer;
    for (const auto& header : head.headers) request.headers.emplace_back(header.name, header.value);
    if (head.framing != http::BodyFraming::None || head.expect_continue ||
        !BodylessAppExchange::supported(request, true)) {
        if (writer.start(501, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
        return Result::Unavailable;
    }
    return state_->serve(std::move(request), writer, std::max(now, deadline) - http::host_deadline_margin, disconnected);
}

void PreparedScopedStreamSupervisor::begin_drain(Clock::time_point until) {
    if (until > Clock::now() + 5s) throw std::invalid_argument("compiled scoped stream needs a bounded hard drain");
    state_->drain(until);
}
PreparedScopedStreamSupervisor::Phase PreparedScopedStreamSupervisor::phase() const { return state_->phase(); }
std::size_t PreparedScopedStreamSupervisor::retained_requests() const { return state_->retained_requests(); }
PreparedScopedStreamSupervisor::Phase PreparedScopedStreamSupervisor::join() {
    if (phase() == Phase::Ready) throw std::logic_error("begin scoped stream drain before joining");
    return state_->join();
}
pid_t PreparedScopedStreamSupervisor::process_identity() const noexcept { return state_->pid; }

} // namespace neura::server
#endif // __linux__
