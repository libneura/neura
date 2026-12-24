#include "server/request_worker.hpp"

#include "jit/jit.hpp"
#include "nvm/app_services.hpp"
#include "nvm/credential_headers.hpp"
#include "nvm/tier1.hpp"
#include "nvr/format.hpp"
#include "runner/runner.hpp"
#include "server/json_line.hpp"
#include "server/sql_channel.hpp"
#include "server/worker_calls.hpp"
#include "server/worker_messages.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <iostream>
#include <span>
#include <stdexcept>
#include <thread>
#include "platform/environment.hpp"
#include "platform/self.hpp"
#ifdef _WIN32
#include "platform/text.hpp"
#include "platform/windows.hpp"
#else
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace neura::server {
namespace {

using worker::Channel;
using worker::Clock;
using worker::FrameKind;

// The worker's side of its one request. The request body arrives as
// BodyChunk frames while the image runs: reads wait for the next chunk, and
// chunks that arrive while the worker waits for a Return, or while a send
// waits for the host, are queued.
class ChannelExchange final : public nvm::ServerExchange {
public:
    ChannelExchange(Channel& channel, const nvm::ServerRequest& request, Clock::time_point deadline)
        : channel_(channel), request_(request), deadline_(deadline) {
        // A client's Neura-Sensitive header suppresses trace recording
        // (runner.cpp) but never switches the log off: client input must
        // not be able to blank the request's log records. The credentials
        // are collected at the first log record (credentials()).
    }

    std::optional<nvm::ServerRequest> next() override { return request_; }

    std::uint32_t read_body(std::size_t max, std::string& out) override {
        while (pending_.size() == offset_ && !body_ended_) {
            if (!take_frame()) break;
        }
        if (pending_.size() == offset_ && body_broken_) return failure();
        const auto count = std::min(max, pending_.size() - offset_);
        out = pending_.substr(offset_, count);
        offset_ += count;
        if (offset_ == pending_.size()) {
            pending_.clear();
            offset_ = 0;
        }
        return 0;
    }

    std::uint32_t respond(std::uint32_t status, const nvm::HeaderPairs& headers, std::string_view body,
                          bool complete) override {
        worker::ResponseHead response{status, headers, complete ? static_cast<std::int64_t>(body.size()) : -1};
        const auto head = worker::encode_head(response);
        if (complete && body.size() <= worker::max_body_chunk_bytes) {
            const std::span<const std::uint8_t> body_bytes(
                reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
            ended_ = true;
            return channel_.send_complete_response(head, body_bytes, deadline_) == Channel::Status::Ok ? 0 : failure();
        }
        if (channel_.send(FrameKind::Head, head, deadline_) != Channel::Status::Ok) return failure();
        if (const auto code = write_body(body); code != 0) return code;
        return complete ? close_body() : 0;
    }

    std::uint32_t write_body(std::string_view bytes) override {
        while (!bytes.empty()) {
            const auto size = std::min(bytes.size(), worker::max_body_chunk_bytes);
            const std::span chunk(reinterpret_cast<const std::uint8_t*>(bytes.data()), size);
            if (channel_.send(FrameKind::BodyChunk, chunk, deadline_) != Channel::Status::Ok) return failure();
            bytes.remove_prefix(size);
        }
        return 0;
    }

    std::uint32_t close_body() override {
        ended_ = true;
        if (channel_.send(FrameKind::BodyEnd, {}, deadline_) != Channel::Status::Ok ||
            channel_.send(FrameKind::Done, {}, deadline_) != Channel::Status::Ok) {
            return failure();
        }
        return 0;
    }

    // A configuration lookup (worker_calls.hpp). Return body after the
    // identifier and error code: uint8 found, text value.
    std::optional<std::string> config(std::string_view key) override {
        const auto in = call(worker::config_call_operation, worker::config_call_arguments(key));
        if (!in || in->size() < 5) return std::nullopt;
        const auto size = get(*in, 1);
        if (in->size() != 5 + std::size_t{size} || (*in)[0] == 0) return std::nullopt;
        return std::string(reinterpret_cast<const char*>(in->data()) + 5, size);
    }

    std::uint32_t session(nvm::SessionOperation op, std::string_view policy, std::string_view identity,
                          std::string& principal) override {
        if (op != nvm::SessionOperation::Validate) sensitive_ = true;
        std::vector<std::uint8_t> arguments;
        put(arguments, static_cast<std::uint32_t>(op));
        put(arguments, static_cast<std::uint32_t>(policy.size()));
        arguments.insert(arguments.end(), policy.begin(), policy.end());
        arguments.insert(arguments.end(), identity.begin(), identity.end());
        std::uint32_t code = 0;
        const auto in = call(worker::session_call_operation, arguments, &code);
        if (!in) return code != 0 ? code : failure();
        principal.assign(in->begin(), in->end());
        return 0;
    }

    // An application metric (worker_calls.hpp).
    std::uint32_t metric(std::string_view name, std::uint32_t kind, std::int64_t value) override {
        std::uint32_t code = 0;
        const auto in = call(worker::metric_call_operation, worker::metric_call_arguments(kind, value, name), &code);
        if (!in) return code != 0 ? code : failure();
        return 0;
    }

    void log(std::uint32_t level, std::string_view message, const nvm::HeaderPairs& fields) override {
        // A login, renewal or logout the application itself started can
        // log what its verifier was given: keep none of that record.
        if (sensitive_) {
            std::cerr << json_log_line(level, request_.request_id, "[redacted]", {}) << std::flush;
            return;
        }
        // A handler can copy a credential of the request into a message or
        // a field. Replace only that value; keep the rest of the record.
        // Each text is first cut to the record limit, which json_log_line
        // enforces anyway, so the search is over bounded text; a credential
        // the cut ends in the middle of is replaced too. Once the fields
        // pass the limit, json_log_line keeps only the message.
        const auto& credentials = this->credentials();
        const auto redact = [&](std::string_view text) {
            const bool cut = text.size() > max_log_record_bytes;
            if (cut) {
                text = text.substr(0, max_log_record_bytes);
                while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xc0) == 0x80) text.remove_suffix(1);
                if (!text.empty() && static_cast<unsigned char>(text.back()) >= 0xc0) text.remove_suffix(1);
            }
            return credentials.redact(text, cut);
        };
        nvm::HeaderPairs kept;
        kept.reserve(std::min<std::size_t>(fields.size(), 64));
        std::size_t total = 0;
        for (const auto& [name, value] : fields) {
            if (total > max_log_record_bytes) {
                kept.emplace_back("truncated", "true");
                break;
            }
            kept.emplace_back(redact(name), redact(value));
            total += kept.back().first.size() + kept.back().second.size();
        }
        std::cerr << json_log_line(level, request_.request_id, redact(message), kept) << std::flush;
    }

    // An SQL call (operation 2): the Return body after its identifier and
    // transport error, or nothing with the code to report.
    std::optional<std::vector<std::uint8_t>> sql_call(const std::vector<std::uint8_t>& arguments,
                                                      std::uint32_t& code) {
        auto answer = call(worker::sql_call_operation, arguments, &code);
        if (!answer && code == 0) code = failure();
        return answer;
    }

    // Sends an SQL call whose answer the caller knows; its Return is read
    // when it comes, by whichever wait is next, at the latest by drain().
    // False when nothing was sent: after the end of the response the host
    // answers no calls, and the caller has to find that out.
    bool post_sql_call(const std::vector<std::uint8_t>& arguments) {
        if (ended_ || channel_.status() != Channel::Status::Ok) return false;
        const auto id = ++calls_;
        if (!send_call(id, worker::sql_call_operation, arguments)) return false;
        posted_.push_back(id);
        return true;
    }

    // Reads and discards what is left of the request body, so the host is
    // never blocked sending it to a worker that has finished, and the
    // Returns still owed, which the host could not send to one that is gone.
    void drain() {
        while ((!body_ended_ || (!posted_.empty() && !body_broken_)) && take_frame()) {
            pending_.clear();
            offset_ = 0;
        }
    }

private:
    static void put(std::vector<std::uint8_t>& out, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
    static std::uint32_t get(const std::vector<std::uint8_t>& in, std::size_t at) {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(in[at + i]) << (8 * i);
        return value;
    }

    bool send_call(std::uint32_t id, std::uint32_t operation, const std::vector<std::uint8_t>& arguments) {
        std::vector<std::uint8_t> body;
        body.reserve(8 + arguments.size());
        put(body, id);
        put(body, operation);
        body.insert(body.end(), arguments.begin(), arguments.end());
        return channel_.send(FrameKind::Call, body, deadline_) == Channel::Status::Ok;
    }

    // Whether the frame is the Return of a posted call, which is then settled.
    // The host answers in order, so it is the oldest one's.
    bool settles_posted(const worker::Frame& frame) {
        if (posted_.empty() || frame.kind != FrameKind::Return || frame.body.size() < 8 ||
            get(frame.body, 0) != posted_.front()) {
            return false;
        }
        posted_.erase(posted_.begin());
        return true;
    }

    // Sends a Call and waits for its Return; the result is the Return body
    // after its identifier and error code, or nothing (with the code, when
    // the host answered one).
    std::optional<std::vector<std::uint8_t>> call(std::uint32_t operation, const std::vector<std::uint8_t>& arguments,
                                                  std::uint32_t* error = nullptr) {
        const auto id = ++calls_;
        if (!send_call(id, operation, arguments)) return std::nullopt;
        for (;;) {
            auto frame = channel_.receive(deadline_);
            if (!frame) return std::nullopt;
            if (frame->kind == FrameKind::Cancel || settles_posted(*frame)) continue;
            if (frame->kind == FrameKind::BodyChunk || frame->kind == FrameKind::BodyEnd) {
                queue(*frame);
                continue;
            }
            if (frame->kind != FrameKind::Return) return std::nullopt;
            const auto& in = frame->body;
            if (in.size() < 8 || get(in, 0) != id) return std::nullopt;
            if (const auto code = get(in, 4); code != 0) {
                if (error) *error = code;
                return std::nullopt;
            }
            return std::vector<std::uint8_t>(in.begin() + 8, in.end());
        }
    }

    // Receives the next request frame into the queue; false at the end of
    // the channel or on a frame out of place.
    bool take_frame() {
        auto frame = channel_.receive(deadline_);
        if (frame && settles_posted(*frame)) return true;
        if (!frame || (frame->kind != FrameKind::Cancel && frame->kind != FrameKind::BodyChunk &&
                       frame->kind != FrameKind::BodyEnd)) {
            body_ended_ = true;
            body_broken_ = true;
            return false;
        }
        if (frame->kind == FrameKind::Cancel) return true;
        queue(*frame);
        return true;
    }

    void queue(const worker::Frame& frame) {
        if (frame.kind == FrameKind::BodyEnd) {
            body_ended_ = true;
            return;
        }
        pending_.append(frame.body.begin(), frame.body.end());
    }

    // The request's credentials (credential_headers.hpp), with the cookie
    // names the deployment lists in log.credential_cookies, which the host
    // checked at startup.
    const nvm::CredentialHeaders& credentials() {
        if (!credentials_) {
            std::vector<std::string> listed;
            if (const auto setting = config("log.credential_cookies"))
                listed = nvm::CredentialHeaders::cookie_names(*setting).value_or(std::vector<std::string>{});
            credentials_.emplace(std::move(listed));
            credentials_->collect_request(request_.headers);
        }
        return *credentials_;
    }

    std::uint32_t failure() const {
        switch (channel_.status()) {
        case Channel::Status::TimedOut: return nvm::host_error::timed_out;
        case Channel::Status::Closed: return nvm::host_error::unexpected_end;
        default: return nvm::host_error::connection_reset;
        }
    }

    Channel& channel_;
    const nvm::ServerRequest& request_;
    std::string pending_;
    std::size_t offset_ = 0;
    bool body_ended_ = false;
    bool body_broken_ = false;
    bool sensitive_ = false;
    std::optional<nvm::CredentialHeaders> credentials_;
    Clock::time_point deadline_;
    std::uint32_t calls_ = 0;
    std::vector<std::uint32_t> posted_; // Calls whose Return nothing waits for.
    bool ended_ = false;                // The response has been sent to its end.
};

// The host's deadline, a Unix time, as a point on the steady clock.
Clock::time_point local_deadline(std::int64_t unix_nanos) {
    const auto now_unix = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto left = std::max<std::int64_t>(0, unix_nanos - now_unix);
    return Clock::now() + std::chrono::nanoseconds(left);
}

// Bytes written to the channel's socket past its frame checks, for the
// hostile worker hooks below.
void write_raw(Channel& channel, std::string_view data) {
    while (!data.empty()) {
#ifdef _WIN32
        const int sent = ::send(channel.descriptor(), data.data(), static_cast<int>(data.size()), 0);
#else
#ifdef MSG_NOSIGNAL
        const auto sent = ::send(channel.descriptor(), data.data(), data.size(), MSG_NOSIGNAL);
#else
        const auto sent = ::send(channel.descriptor(), data.data(), data.size(), 0);
#endif
#endif
        if (sent <= 0) return;
        data.remove_prefix(static_cast<std::size_t>(sent));
    }
}

// One frame from a worker: its header (worker_wire.hpp) and its body,
// without the channel's checks of the order of frames.
std::string raw_frame(FrameKind kind, std::string_view body) {
    const auto header = worker::encode_header(worker::Direction::WorkerToHost, {kind, body.size()});
    std::string out(header.bytes.begin(), header.bytes.end());
    out += body;
    return out;
}

// The test hook NEURA_SERVER_TEST_HOSTILE_WORKER=1 (server_host_test.py's
// hostile worker): for a request to /hostile?<mode>, the worker runs no
// program and answers with frames that break the protocol in one way, as a
// worker taken over by a runtime bug could. The host must answer 500 or 504,
// or close the connection, and keep serving. Mode two-responses sends a
// whole response and then another, past the channel's own check that
// refuses a second Head: the second must reach no client.
bool hostile_worker(Channel& channel, const nvm::ServerRequest& request, Clock::time_point deadline) {
    const auto hook = platform::get_env("NEURA_SERVER_TEST_HOSTILE_WORKER");
    if (hook != "1" || !request.target.starts_with("/hostile?")) return false;
    const auto mode = std::string_view(request.target).substr(9);
    for (;;) {
        const auto frame = channel.receive(deadline);
        if (!frame) return true;
        if (frame->kind == FrameKind::BodyEnd) break;
    }
    const auto head = [](std::int64_t length, nvm::HeaderPairs headers = {}) {
        worker::ResponseHead value;
        value.status = 200;
        value.body_length = length;
        value.headers = std::move(headers);
        return worker::encode_head(value);
    };
    const auto bytes = [](std::string_view text) {
        return std::vector<std::uint8_t>(text.begin(), text.end());
    };
    const auto send = [&](FrameKind kind, const std::vector<std::uint8_t>& body) {
        (void)channel.send(kind, body, deadline);
    };
    const auto raw = [&](std::string_view data) { write_raw(channel, data); };
    if (mode == "oversize") {
        raw(std::string("\x7f\xff\xff\xff\x03", 5)); // A BodyChunk frame of 2 GiB, then nothing.
    } else if (mode == "bad-length") {
        raw(std::string("\x00\x00\x00\x00\x08", 5)); // A length that does not cover the kind.
    } else if (mode == "unknown-kind") {
        raw(std::string("\x00\x00\x00\x01\x7e", 5));
    } else if (mode == "wrong-direction") {
        send(FrameKind::Assign, bytes("x"));
    } else if (mode == "head-garbage") {
        send(FrameKind::Head, bytes("\x01\x02\x03"));
    } else if (mode == "two-heads") {
        send(FrameKind::Head, head(2));
        send(FrameKind::Head, head(2));
    } else if (mode == "chunk-first") {
        send(FrameKind::BodyChunk, bytes("HTTP/1.1 200 OK\r\n\r\n"));
        send(FrameKind::Done, {});
    } else if (mode == "done-first") {
        send(FrameKind::Done, {});
    } else if (mode == "over-length") {
        send(FrameKind::Head, head(2));
        send(FrameKind::BodyChunk, bytes("okHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"));
        send(FrameKind::Done, {});
    } else if (mode == "short") {
        send(FrameKind::Head, head(10));
        send(FrameKind::BodyChunk, bytes("abc"));
        send(FrameKind::Done, {});
    } else if (mode == "split-header") {
        send(FrameKind::Head, head(0, {{"X-A", "a\r\nSet-Cookie: s=1"}}));
        send(FrameKind::Done, {});
    } else if (mode == "framing-header") {
        send(FrameKind::Head, head(2, {{"Content-Length", "100"}, {"Transfer-Encoding", "chunked"}}));
        send(FrameKind::BodyChunk, bytes("ok"));
        send(FrameKind::Done, {});
    } else if (mode == "two-responses") {
        for (const std::string_view text : {"first", "second"}) {
            const auto encoded = head(static_cast<std::int64_t>(text.size()));
            raw(raw_frame(FrameKind::Head, std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size())) +
                raw_frame(FrameKind::BodyChunk, text) + raw_frame(FrameKind::BodyEnd, {}) +
                raw_frame(FrameKind::Done, {}));
        }
    } else if (mode == "die") {
        send(FrameKind::Head, head(100));
        send(FrameKind::BodyChunk, bytes("partial"));
    } else if (mode == "silent") {
        std::this_thread::sleep_until(deadline + std::chrono::seconds(5));
    } else if (mode == "calls") {
        // Configuration lookups without end.
        for (int i = 0; i < 100000 && Clock::now() < deadline; ++i) {
            std::vector<std::uint8_t> call{1, 0, 0, 0, 1, 'k'};
            send(FrameKind::Call, call);
            if (!channel.receive(deadline)) break;
        }
    }
    return true;
}

} // namespace

PreparedImage prepare_image(const WorkerOptions& options) {
    // Load and verify before greeting: a ready worker has a bound image.
    auto bytes = runner::read_file(options.image);
    util::Sha256 digest;
    digest.update(std::span<const std::uint8_t>(bytes));
    const auto image_digest = digest.finish();
    auto image = nvr::load(bytes);
    return PreparedImage{bytes.size(), image_digest, std::move(image)};
}

int serve_assignment(const WorkerOptions& options, const PreparedImage& prepared,
                     nvm::TierCache* initial_tiers) {
    const auto& image_digest = prepared.digest;
    const auto& image = prepared.image;

    auto capabilities = options.capabilities;
    capabilities.http_server = true;
    capabilities.app = true;
    capabilities.clock = true;
    capabilities.entropy = true;
    capabilities.native = false;

#ifdef _WIN32
    if (options.channel == platform::invalid_socket) {
        std::cerr << "neura-server-host: a worker needs --channel=<socket>, which the host gives it\n";
        return 70;
    }
#endif
    Channel channel(options.channel, worker::PeerRole::Worker, worker::server_identity(image_digest),
                    options.channel_nonblocking);
    worker::Hello hello;
    hello.role = worker::PeerRole::Worker;
    hello.identity = worker::server_identity(image_digest);
    // A ready worker waits as long as the host keeps it.
    const auto forever = Clock::time_point::max();
    if (options.refuse_assign) {
        // The host's Hello comes first; the channel stops reading before
        // this worker's Hello, so the host's Assign is refused for certain.
        const auto host_hello = channel.receive(forever);
        if (!host_hello || host_hello->kind != FrameKind::Hello) return 70;
#ifdef _WIN32
        // Whether the host's send then fails depends on the system, as on
        // macOS; server_host_test.py runs this hook on Linux only.
        ::shutdown(options.channel, SD_RECEIVE);
        const auto encoded = worker::encode_hello(hello);
        if (channel.send(FrameKind::Hello, encoded.bytes, forever) != Channel::Status::Ok) return 70;
        for (;;) ::Sleep(INFINITE);
#else
        ::shutdown(options.channel, SHUT_RD);
        const auto encoded = worker::encode_hello(hello);
        if (channel.send(FrameKind::Hello, encoded.bytes, forever) != Channel::Status::Ok) return 70;
        for (;;) ::pause();
#endif
    }
    if (channel.greet(hello, forever) != Channel::Status::Ok) return 70;
    // The test hook NEURA_SERVER_TEST_HOSTILE_WORKER=idle: a whole response,
    // naming this process, sent before any Assign (past the channel's own
    // check, which refuses it). It may answer only the request this worker
    // is then given, never another.
    if (platform::get_env("NEURA_SERVER_TEST_HOSTILE_WORKER") == "idle") {
        const auto text = "idle " + std::to_string(platform::current_process_id());
        worker::ResponseHead head;
        head.status = 200;
        head.body_length = static_cast<std::int64_t>(text.size());
        const auto encoded = worker::encode_head(head);
        write_raw(channel, raw_frame(FrameKind::Head, std::string_view(reinterpret_cast<const char*>(encoded.data()),
                                                                       encoded.size())) +
                               raw_frame(FrameKind::BodyChunk, text) + raw_frame(FrameKind::BodyEnd, {}) +
                               raw_frame(FrameKind::Done, {}));
        // It stays until the host closes the channel: leaving after the
        // Assign frame alone would break the host's next send on some runs.
        while (channel.receive(forever)) {}
        return 0;
    }

    // A one-shot worker owns the forked cache. A reusable worker keeps
    // that cache pristine and seeds a new cache per assignment with the
    // image's proofs. Neither speculation nor counters cross a renewal.
    std::unique_ptr<runner::Host> cached_host;
    std::optional<nvm::Bindings> cached_bindings;
    if (!options.record_directory) {
        cached_host = std::make_unique<runner::Host>(capabilities, nullptr, options.response_bytes, nullptr, &image);
        cached_bindings = nvm::bind(image, cached_host->registry);
    }
    const auto execute = [&](const nvm::ServerRequest& request, Clock::time_point deadline) -> int {
        // The image runs at once; the request body follows as it reads it.
        channel.read_while_sending(true);
        ChannelExchange exchange(channel, request, deadline);
        // SQL calls go to the host's pools (granted with --allow-sql), through
        // the exchange, which keeps the request body frames that arrive meanwhile.
        worker::ChannelSql sql([&exchange](const std::vector<std::uint8_t>& arguments, std::uint32_t& code) {
            return exchange.sql_call(arguments, code);
        }, [&exchange](const std::vector<std::uint8_t>& arguments) { return exchange.post_sql_call(arguments); });
        std::optional<nvm::TierCache> tiers;
        if (initial_tiers && options.reuse) {
            nvm::TierOptions tier_opts;
            tier_opts.record_statistics = false;
            tiers.emplace(*initial_tiers, tier_opts);
        }
        if (cached_host && cached_bindings) {
            nvm::RunLimits limits;
            limits.tier_cache = tiers ? &*tiers : initial_tiers;
            limits.scheduler_mode = options.scheduler_mode;
            limits.parallel_config.workers = options.scheduler_workers;
            if (options.max_steps) limits.max_steps = *options.max_steps;
            if (options.tier) limits.tier = *options.tier;
            if (options.jit && !jit::parse_mode(*options.jit, limits.jit)) return 70;
            cached_host->application.reset(&exchange, capabilities.http_server, capabilities.app, options.response_bytes);
            cached_host->sql.reset(&sql, capabilities.sql);
            struct Cleanup {
                runner::Host& host;
                ~Cleanup() {
                    runner::end_run(host);
                    host.application.reset(nullptr, false, false);
                    host.sql.reset(nullptr, false);
                }
            } cleanup{*cached_host};
            const std::vector<std::string> arguments;
            const auto result = runner::run_bound(image, *cached_host, *cached_bindings, arguments, limits, false);
            exchange.drain();
            const bool last = !options.reuse || request.kind == nvm::ServerRequest::startup_check ||
                              !result.completed || result.status != 0;
            if (options.leaves_at_once && last) cached_host->services.leave_exchanges();
            if (!result.completed) {
#ifdef _WIN32
                const auto name = platform::utf8_path(options.image);
#else
                const auto name = options.image.string();
#endif
                std::cerr << name << ": trap: " << nvm::describe(result.trap, image) << '\n';
                return nvm::exit_status(result.trap);
            }
            return result.status;
        }
        runner::Host host(capabilities, &exchange, options.response_bytes, &sql, &image);
        runner::RunOptions run_options;
        run_options.limits.tier_cache = tiers ? &*tiers : initial_tiers;
        run_options.limits.scheduler_mode = options.scheduler_mode;
        run_options.limits.parallel_config.workers = options.scheduler_workers;
        if (options.max_steps) run_options.limits.max_steps = *options.max_steps;
        if (options.tier) run_options.limits.tier = *options.tier;
        if (options.jit && !jit::parse_mode(*options.jit, run_options.limits.jit)) return 70;
        run_options.leaves_at_once = options.leaves_at_once && !options.reuse;
        if (options.record_directory) {
            run_options.record = *options.record_directory / (request.request_id + ".trace");
            const auto id = request.request_id;
            run_options.record_refused = [id](const std::string& reason) {
                std::cerr << json_log_line(2, id, "no trace recorded", {{"reason", reason}}) << std::flush;
            };
        }
        const std::vector<std::string> arguments;
#ifdef _WIN32
        const auto name = platform::utf8_path(options.image);
#else
        const auto name = options.image.string();
#endif
        const int status = runner::run(image, host, arguments, run_options, name, prepared.size);
        exchange.drain();
        return status;
    };
    for (;;) {
        {
            auto assign = channel.receive(forever);
            if (!assign) return channel.status() == Channel::Status::Closed ? 0 : 70;
            auto request = worker::decode_assign(assign->body);
            if (!request) return 70;
            const auto deadline = local_deadline(request->deadline);
            if (hostile_worker(channel, *request, deadline)) return 0;
            const bool reuse = options.reuse && request->kind != nvm::ServerRequest::startup_check;
            const int status = execute(*request, deadline);
            if (!reuse || status != 0) return status;
        }
        if (channel.renew(hello, forever) != Channel::Status::Ok)
            return channel.status() == Channel::Status::Closed ? 0 : 70;
    }
}

int run_request_worker(const WorkerOptions& options) {
    const auto prepared = prepare_image(options);
    return serve_assignment(options, prepared);
}

} // namespace neura::server
