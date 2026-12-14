#include "server/prepared_credited_ingress.hpp"

#ifdef __linux__
#include "nvm/reactor_wakeup.hpp"
#include "server/bodyless_app_exchange.hpp"
#include "server/bounded_ingress_wire.hpp"
#include "server/worker_mux_socket.hpp"

#include <poll.h>
#include <thread>

namespace neura::server {
namespace {
using namespace worker;
using namespace std::chrono_literals;
namespace credit_wire = worker::bounded_ingress;
constexpr MuxLimits wire_limits{3, 2048, 6144, 8, 24, 2, 1024};
constexpr std::size_t owner_slots=ColdPrivateApp::requests, response_limit=ColdPrivateApp::http_response_buffer;
constexpr auto cleanup_grace = 250ms;
static_assert(BodylessAppExchange::max_bounded_ingress == credit_wire::body_limit &&
              ColdPrivateApp::body_bytes==credit_wire::body_limit);

bool closed(MuxIo status) {
    return status == MuxIo::Closed || status == MuxIo::Error || status == MuxIo::Protocol;
}

bool bounded_head(const http::RequestHead& head, std::string_view peer) {
    // Assign's fixed records, five length prefixes and header count.
    constexpr std::size_t assign_overhead = 24 + 5 * 4 + 4;
    auto left = std::size_t{1024} - mux_prefix - frame_header_bytes - assign_overhead;
    const auto charge = [&left](std::size_t bytes) {
        if (bytes > left) return false;
        left -= bytes;
        return true;
    };
    if (!charge(head.target.size()) || !charge(head.target.size()) || !charge(head.method.size()) ||
        !charge(peer.size()) || !charge(4)) return false; // request id, peer and http
    for (const auto& h : head.headers)
        if (!charge(8) || !charge(h.name.size()) || !charge(h.value.size())) return false;
    return true;
}

void write_owned(http::ResponseWriter& writer, const http::BufferedResponse& reply) {
    if (writer.start(reply.status, reply.headers, reply.body.size()) != http::StreamStatus::Ready) return;
    if (!reply.body.empty() && writer.write(reply.body) != http::StreamStatus::Ready) return;
    (void)writer.finish();
}
} // namespace

struct PreparedCreditedIngress::State {
    struct Job {
        Job(nvm::ServerRequest request, std::size_t bytes, Clock::time_point due)
            : input(std::move(request)), expected(bytes), deadline(due), publisher(notice.subscribe().value()) {}
        nvm::ServerRequest input;
        const std::size_t expected;
        const Clock::time_point deadline;
        nvm::ReactorWakeup notice{1};
        const nvm::ReactorWakeup::Publisher publisher;
        std::optional<std::size_t> available{};
        std::optional<http::BufferedResponse> reply{};
        std::vector<std::uint8_t> chunk{};
        bool reading = false, input_done = false, attached = true, canceled = false, done = false;
        bool valid_response = false;
    };

    struct Lane {
        std::shared_ptr<Job> job{};
        std::optional<MuxKey> route{};
        std::optional<credit_wire::Credit> credit{};
        std::optional<http::BufferedResponse> reply{};
        std::optional<MuxDeadline> grant{};
        std::uint64_t generation = 0, sequence = 0;
        std::uint32_t last_call = 0;
        std::size_t offset = 0;
        std::optional<Clock::time_point> cleanup{};
        bool cancel_sent = false, return_sent = false, end_sent = false, end_received = false, done = false;
    };

    State(PreparedMuxProcess process, Clock::time_point start, Clock::time_point ready_by)
        : process_(std::move(process)), child_(process_.pid()), tokens_(process_.receive_anchors(ready_by)),
          clock_received_(MuxClock::now().value()), renew_by_(start + ColdPrivateApp::normal_lifetime),
          wire_(process_.release_socket(), PeerRole::Host, wire_limits, 1024, 111),
          wake_(signal_.subscribe().value()) {
        reactor_ = std::jthread([this] { run(); });
    }

    ~State() {
        drain(Clock::now());
        if (reactor_.joinable()) reactor_.join();
    }

    void drain(Clock::time_point cutoff) {
        const std::lock_guard lock(mutex_);
        if (!cutoff_ || cutoff < *cutoff_) cutoff_ = cutoff;
        (void)wake_.notify();
    }

    Stop join() {
        {
            const std::lock_guard lock(mutex_);
            if (!cutoff_ && stopped_ == Stop::Running && Clock::now() < renew_by_)
                throw std::logic_error("start credited ingress drain before joining");
        }
        if (reactor_.joinable()) reactor_.join();
        return stopped_;
    }

    Snapshot snapshot() {
        const std::lock_guard lock(mutex_);
        return {static_cast<std::size_t>(std::ranges::count_if(lanes_, [](const Lane& l) { return bool(l.job); })),
                accepted_, retired_, lost_, canceled_, sent_chunks_, max_chunk_,
                static_cast<std::size_t>(std::ranges::count_if(lanes_, [](const Lane& l) { return l.job && l.job->reading; })),
                stopped_ == Stop::Running ? child_ : -1};
    }

    Result serve(nvm::ServerRequest input, std::size_t length, http::RequestBody& body, http::ResponseWriter& writer,
                 Clock::time_point deadline, const std::function<bool()>& disconnected) {
        if (disconnected && disconnected()) return Result::Disconnected;
        auto job = admit(std::move(input), length, deadline);
        if (!job) {
            if (!disconnected || !disconnected()) write_owned(writer, {Clock::now() >= deadline ? 504 : 503, {}, {}});
            return Clock::now() >= deadline ? Result::Timeout : Result::Unavailable;
        }
        struct Leave {
            State& state;
            Job& job;
            http::RequestBody& body;
            http::ResponseWriter& writer;
            ~Leave() {
                body.wake_on(http::no_wake);
                writer.on_cancel({});
                const std::lock_guard lock(state.mutex_);
                job.attached = false;
                if (!job.done) state.cancel(job);
                (void)state.wake_.notify();
            }
        } leave{*this, *job, body, writer};
        body.wake_on(job->notice.watch().descriptor());
        writer.on_cancel([this, job] {
            const std::lock_guard lock(mutex_);
            cancel(*job);
        });
        std::string_view borrowed; // owned by the HTTP parser until its next read
        std::size_t consumed = 0;
        for (;;) {
            if (disconnected && disconnected()) return Result::Disconnected;
            std::optional<std::size_t> grant;
            std::optional<http::BufferedResponse> reply;
            int status = 0;
            bool valid_response = false;
            {
                const std::lock_guard lock(mutex_);
                if (Clock::now() >= deadline) { cancel(*job); status = 504; }
                else if (job->done) { reply = std::move(job->reply); valid_response = job->valid_response; }
                else if (job->canceled) return Result::Disconnected;
                else if (!job->reading && job->available) {
                    grant = std::exchange(job->available, {});
                    job->reading = true;
                }
            }
            if (status) {
                write_owned(writer, {status, {}, {}});
                return Result::Timeout;
            }
            if (reply) {
                write_owned(writer, *reply);
                return valid_response ? Result::Complete : Result::Unavailable;
            }
            if (!grant) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            while (borrowed.empty()) {
                const auto piece = body.read();
                if (piece.status == http::RequestBody::Status::Woken) {
                    std::array<nvm::ReactorWakeup::Key, 1> events;
                    (void)job->notice.drain(events);
                    const std::lock_guard lock(mutex_);
                    if (job->done || job->canceled || Clock::now() >= deadline) break;
                    continue;
                }
                if (piece.status != http::RequestBody::Status::Data || piece.data.empty() ||
                    piece.data.size() > length - consumed) {
                    const bool timed = piece.status == http::RequestBody::Status::TimedOut;
                    const auto status_code = piece.status == http::RequestBody::Status::Rejected ? piece.status_code :
                                             piece.status == http::RequestBody::Status::Stalled ? 408 : timed ? 504 : 400;
                    if (piece.status == http::RequestBody::Status::Failed) return Result::Disconnected;
                    if (!disconnected || !disconnected()) write_owned(writer, {status_code, {}, {}});
                    return timed ? Result::Timeout : Result::Unavailable;
                }
                borrowed = piece.data;
            }
            if (borrowed.empty()) continue;
            const auto count = std::min(*grant, borrowed.size());
            std::vector<std::uint8_t> chunk(borrowed.begin(), borrowed.begin() + count);
            borrowed.remove_prefix(count);
            consumed += count;
            const bool last = consumed == length;
            if (last) {
                bool completed = false;
                // The HTTP parser, not the stage counter, supplies clean EOF.
                for (;;) {
                    const auto piece = body.read();
                    if (piece.status == http::RequestBody::Status::End) { completed = true; break; }
                    if (piece.status != http::RequestBody::Status::Woken) return Result::Disconnected;
                    std::array<nvm::ReactorWakeup::Key, 1> events;
                    (void)job->notice.drain(events);
                    const std::lock_guard lock(mutex_);
                    if (job->done || job->canceled || Clock::now() >= deadline) break;
                }
                if (!completed) continue;
            }
            {
                const std::lock_guard lock(mutex_);
                if (job->canceled || job->done || Clock::now() >= deadline) continue;
                if (!job->reading || !job->chunk.empty()) throw std::logic_error("duplicate HTTP owner chunk");
                job->chunk = std::move(chunk);
                job->input_done = last;
                (void)wake_.notify();
            }
        }
    }

private:
    std::shared_ptr<Job> admit(nvm::ServerRequest input, std::size_t size, Clock::time_point deadline) {
        const std::lock_guard lock(mutex_);
        const auto now = Clock::now();
        if (cutoff_ || stopped_ != Stop::Running || now >= deadline || now >= renew_by_ || accepted_ == tokens_.size())
            return {};
        const auto mono = MuxClock::now();
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
        if (!mono || *mono < clock_received_ || remaining <= 0 ||
            static_cast<std::uint64_t>(remaining) > INT64_MAX - *mono) return {};
        const auto bound = *mono + static_cast<std::uint64_t>(remaining) - clock_received_;
        if (!bound || bound > MuxClock::maximum_nanos) return {};
        for (auto& lane : lanes_) if (!lane.job && lane.generation != UINT64_MAX) {
            auto job = std::make_shared<Job>(std::move(input), size, deadline);
            lane.grant = MuxDeadline{bound, MuxDeadline::anchor_device, tokens_[accepted_++]};
            lane.job = job;
            (void)wake_.notify();
            return job;
        }
        return {};
    }

    void cancel(Job& job) {
        if (job.done || job.canceled) return;
        job.canceled = true;
        job.available.reset();
        job.chunk.clear();
        ++canceled_;
        (void)job.publisher.notify();
        (void)wake_.notify();
    }

    bool send(Lane& lane, FrameKind kind, std::vector<std::uint8_t> bytes = {}, std::optional<MuxDeadline> due = {}) {
        const auto status = wire_.queue({*lane.route, Direction::HostToWorker, lane.sequence, kind, std::move(bytes), due});
        if (status == MuxResult::Backpressure) return false;
        if (status != MuxResult::Accepted) throw std::runtime_error("unowned bounded ingress wire output");
        ++lane.sequence;
        return true;
    }

    bool step_lane(std::uint32_t index, Lane& lane) {
        if (!lane.job || lane.done || lane.job->done) return false;
        auto& job = *lane.job;
        if (!lane.route) {
            if (job.canceled || cutoff_) {
                job.reply = http::BufferedResponse{503, {}, {}};
                job.done = true;
                ++retired_;
                (void)job.publisher.notify();
                return true;
            }
            lane.route = MuxKey{index, lane.generation + 1};
            if (!send(lane, FrameKind::Assign, encode_assign(job.input), lane.grant)) { lane.route.reset(); return false; }
            ++lane.generation;
            return true;
        }
        if (job.canceled && !lane.cancel_sent) return lane.cancel_sent = send(lane, FrameKind::Cancel);
        if (job.canceled && lane.return_sent) {
            // The Return already owns its wire position; do not return a
            // second credit when cancellation drops the staged piece.
            lane.credit.reset();
            lane.return_sent = false;
        }
        if (lane.credit && (job.canceled || !job.chunk.empty()) && !lane.return_sent) {
            if (!send(lane, FrameKind::Return, credit_wire::encode_credit(*lane.credit))) return false;
            lane.return_sent = true;
            if (job.canceled) { lane.credit.reset(); lane.return_sent = false; }
            return true;
        }
        if (!job.canceled && lane.credit && lane.return_sent && !job.chunk.empty()) {
            if (job.chunk.size() > lane.credit->maximum) throw std::logic_error("unbounded owned credit");
            if (!send(lane, FrameKind::BodyChunk, job.chunk)) return false;
            lane.offset += job.chunk.size();
            ++sent_chunks_;
            max_chunk_ = std::max(max_chunk_, job.chunk.size());
            job.chunk.clear();
            job.reading = false;
            lane.credit.reset();
            lane.return_sent = false;
            return true;
        }
        if (!lane.end_sent && (job.canceled || (job.input_done && lane.offset == job.expected && !lane.credit)))
            return lane.end_sent = send(lane, FrameKind::BodyEnd);
        return false;
    }

    bool accept(MuxKey key, Frame frame) {
        if (key.slot >= lanes_.size()) return false;
        auto& lane = lanes_[key.slot];
        if (lane.route != key || !lane.job) return false;
        auto& job = *lane.job;
        switch (frame.kind) {
        case FrameKind::Call: {
            const auto grant = credit_wire::decode_credit(frame.body);
            if (!grant || lane.credit || lane.reply || lane.return_sent || grant->call != lane.last_call + 1 ||
                lane.offset >= job.expected || grant->offset != lane.offset || grant->maximum != std::min(credit_wire::chunk_limit, job.expected - lane.offset))
                return false;
            lane.credit = grant;
            lane.last_call = grant->call;
            if (!job.canceled) job.available = grant->maximum;
            return true;
        }
        case FrameKind::Head: {
            auto head = decode_head(frame.body);
            if (!head || !lane.end_sent || lane.credit || lane.reply || head->body_length < 0 ||
                static_cast<std::uint64_t>(head->body_length) > response_limit) return false;
            lane.reply.emplace();
            lane.reply->status = static_cast<int>(head->status);
            for (auto& [name, value] : head->headers) lane.reply->headers.push_back({std::move(name), std::move(value)});
            return true;
        }
        case FrameKind::BodyChunk:
            if (!lane.reply || lane.end_received || frame.body.size() > response_limit - lane.reply->body.size()) return false;
            lane.reply->body.append(frame.body.begin(), frame.body.end());
            return true;
        case FrameKind::BodyEnd:
            if (!lane.reply || lane.end_received) return false;
            lane.end_received = true;
            return true;
        case FrameKind::Done:
            if (!lane.end_received || lane.credit || lane.done) return false;
            lane.done = true;
            return true;
        default: return false;
        }
    }

    bool physical() const {
        return std::ranges::any_of(lanes_, [](const Lane& lane) {
            return lane.route || (lane.job && !lane.job->done);
        });
    }

    Stop loop() {
        for (;;) {
            bool progress = false;
            {
                const std::lock_guard lock(mutex_);
                std::array<nvm::ReactorWakeup::Key, 1> events;
                (void)signal_.drain(events);
                const auto now = Clock::now();
                if (cutoff_ && now >= *cutoff_) return physical() ? Stop::Forced : Stop::Drained;
                if ((cutoff_ || now >= renew_by_ || accepted_ == tokens_.size()) && !physical()) return Stop::Drained;
                for (auto& lane : lanes_) if (lane.job && !lane.job->done) {
                    if (now >= lane.job->deadline) cancel(*lane.job);
                    if (lane.job->canceled && lane.route && !lane.cleanup) lane.cleanup = now + cleanup_grace;
                    if (lane.cleanup && now >= *lane.cleanup) return Stop::Forced;
                }
                const auto read = wire_.read_once();
                if (closed(read)) return !physical() && read == MuxIo::Closed ? Stop::Drained : Stop::Lost;
                if (const auto key = wire_.received()) {
                    auto frame = wire_.pop(*key);
                    if (!frame || !accept(*key, std::move(*frame))) return Stop::Lost;
                }
                for (auto& lane : lanes_) {
                    if (lane.done && lane.route && wire_.retire(*lane.route)) {
                        lane.route.reset();
                        lane.job->reply = std::move(lane.reply);
                        lane.job->valid_response = !lane.job->canceled;
                        lane.job->done = true;
                        (void)lane.job->publisher.notify();
                        ++retired_;
                        progress = true;
                    }
                    if (lane.job && lane.job->done && !lane.job->attached && !lane.route) {
                        lane = Lane{.generation = lane.generation};
                        progress = true;
                    }
                }
                if (!wire_.writing()) {
                    for (std::size_t turn = 0; turn < lanes_.size(); ++turn) {
                        const auto index = (cursor_ + turn) % lanes_.size();
                        if (!step_lane(static_cast<std::uint32_t>(index), lanes_[index])) continue;
                        cursor_ = (index + 1) % lanes_.size();
                        progress = true;
                        break;
                    }
                }
                const auto write = wire_.write_once();
                if (closed(write)) return Stop::Lost;
                progress |= read == MuxIo::Progress || read == MuxIo::Retry || write == MuxIo::Progress || write == MuxIo::Retry;
            }
            if (progress) continue;
            pollfd fds[2]{{wire_.descriptor(), static_cast<short>(POLLIN | (wire_.writing() ? POLLOUT : 0)), 0},
                          {signal_.watch().descriptor(), POLLIN, 0}};
            if (::poll(fds, 2, 2) < 0 && errno != EINTR) return Stop::Lost;
        }
    }

    void run() noexcept {
        Stop outcome = Stop::Lost;
        try { outcome = loop(); } catch (...) {}
        {
            const std::lock_guard lock(mutex_);
            if (!cutoff_) cutoff_ = Clock::now(); // close ingress before exact reap
        }
        process_.terminate();
        const std::lock_guard lock(mutex_);
        for (auto& lane : lanes_) {
            if (lane.job && !lane.job->done) {
                ++lost_;
                lane.job->reply = http::BufferedResponse{502, {}, {}};
                lane.job->done = true;
                (void)lane.job->publisher.notify();
            }
            // Reaping closed every physical route. A connection owner
            // keeps its own Job alive only until it returns; the stopped
            // supervisor must not retain that descriptor or body budget.
            lane = Lane{.generation = lane.generation};
        }
        stopped_ = outcome;
    }

    PreparedMuxProcess process_;
    const pid_t child_;
    const MuxClock::Anchors tokens_;
    const std::uint64_t clock_received_;
    const Clock::time_point renew_by_;
    WorkerMuxSocket wire_;
    nvm::ReactorWakeup signal_{1};
    const nvm::ReactorWakeup::Publisher wake_;
    std::mutex mutex_;
    std::array<Lane, owner_slots> lanes_{};
    std::optional<Clock::time_point> cutoff_;
    Stop stopped_ = Stop::Running;
    std::size_t accepted_ = 0, retired_ = 0, lost_ = 0, canceled_ = 0, sent_chunks_ = 0, max_chunk_ = 0, cursor_ = 0;
    std::jthread reactor_;
};

PreparedCreditedIngress::PreparedCreditedIngress(PreparedMuxProcess process, Clock::time_point start,
                                                  Clock::time_point ready_by)
    : state_(std::make_unique<State>(std::move(process), start, ready_by)) {}
PreparedCreditedIngress::~PreparedCreditedIngress() = default;

PreparedCreditedIngress::Approval PreparedCreditedIngress::Approval::pin(
        const std::filesystem::path& path,std::string_view manifest) {
    const auto pinned=Lifecycle::parse_pin(manifest);
    return Approval(worker::PreparedMuxImage::pin(path,pinned.digest));
}

std::unique_ptr<PreparedCreditedIngress> PreparedCreditedIngress::prepare(Approval approved) {
    const auto now = Clock::now(), ready_by = now + 2s;
    // Keep the same sealed bytes through the exact role's credentialed
    // Ready, typed provider binding, cold startup check and anchor bank.
    return std::unique_ptr<PreparedCreditedIngress>(new PreparedCreditedIngress(
        PreparedMuxProcess::start_credited_ingress(approved.image_, MuxClock::anchor_count, ready_by), now, ready_by));
}

PreparedCreditedIngress::Result PreparedCreditedIngress::serve_loopback(
        const http::RequestHead& head, http::RequestBody& body, http::ResponseWriter& writer,
        std::string_view peer, Clock::time_point deadline, const std::function<bool()>& disconnected) {
    if (peer != Lifecycle::loopback || deadline > Clock::now()+Lifecycle::normal_lifetime)
        throw std::invalid_argument("credited ingress requires a bounded IPv4 loopback request");
    if (!bounded_head(head, peer)) {
        write_owned(writer, {431, {}, {}});
        return Result::Unavailable;
    }
    nvm::ServerRequest input;
    input.method = head.method;
    input.target = head.target;
    input.request_id = head.target;
    input.scheme = "http";
    input.peer = peer;
    input.body_length = -1;
    for (const auto& header : head.headers) input.headers.emplace_back(header.name, header.value);
    const auto count = BodylessAppExchange::bounded_ingress_size(input);
    if (!count || head.framing != http::BodyFraming::ContentLength || head.content_length != *count || head.expect_continue) {
        write_owned(writer, {head.content_length > credit_wire::body_limit ? 413 : 501, {}, {}});
        return Result::Unavailable;
    }
    return state_->serve(std::move(input), *count, body, writer, deadline - http::host_deadline_margin, disconnected);
}

PreparedCreditedIngress::Snapshot PreparedCreditedIngress::snapshot() const { return state_->snapshot(); }
void PreparedCreditedIngress::begin_drain(Clock::time_point cutoff) {
    if (cutoff > Clock::now() + 5s) throw std::invalid_argument("credited ingress needs a bounded drain");
    state_->drain(cutoff);
}
PreparedCreditedIngress::Stop PreparedCreditedIngress::join() { return state_->join(); }
} // namespace neura::server
#endif
