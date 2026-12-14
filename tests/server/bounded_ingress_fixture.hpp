// Included by worker_mux_loop_tests.cpp inside its private fixture namespace.
// This is intentionally not an installed request/body multiplexer.
namespace ingress_fixture {
namespace http = server::http;

// Connection owner parses actual HTTP bytes and writes the returned response.
// Only copies of validated metadata and at most 256 input bytes enter the
// parent relay; no writer, client descriptor or callback is transferred.
class Connection {
public:
    Connection(const sockaddr_in& address, int listener, std::string target, std::size_t length)
        : client_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(::connect(client_.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
              "failed to connect real bounded-upload client");
        HttpFixture::Fd accepted(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
        owner_ = std::jthread([this, socket = std::move(accepted)]() mutable {
            http::ConnectionLimits limits;
            limits.request_timeout = 3500ms;
            (void)http::serve_tcp_connection(socket.take(), [&](const http::RequestHead& head, http::RequestBody& body,
                  http::ResponseWriter& writer, Clock::time_point deadline) {
                nvm::ServerRequest request;
                request.method = head.method;
                request.scheme = "http";
                request.peer = "127.0.0.1";
                request.target = head.target;
                request.request_id = head.target;
                request.body_length = -1;
                for (const auto& h : head.headers) request.headers.emplace_back(h.name, h.value);
                const auto bound = BodylessAppExchange::bounded_ingress_size(request);
                if (!bound || head.expect_continue || head.framing != http::BodyFraming::ContentLength ||
                    head.content_length != *bound) {
                    if (writer.start(413, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                    return; // never submit unsupported framing to a VM
                }
                {
                    const std::lock_guard lock(mutex_);
                    head_ = std::move(request);
                }
                for (;;) {
                    const auto piece = body.read();
                    const std::lock_guard lock(mutex_);
                    if (piece.status == http::RequestBody::Status::Data) {
                        if (piece.data.size() > *bound - received_) { dropped_ = true; break; }
                        received_ += piece.data.size();
                        bytes_.append(piece.data);
                        continue;
                    }
                    eof_ = piece.status == http::RequestBody::Status::End && received_ == *bound;
                    dropped_ = !eof_;
                    break;
                }
                if (dropped_) return;
                std::unique_lock lock(mutex_);
                const bool finished = changed_.wait_until(lock, deadline, [&] { return reply_.has_value(); });
                if (!finished) return;
                const auto result = std::move(*reply_);
                lock.unlock();
                if (writer.start(result.status, result.headers, result.body.size()) != http::StreamStatus::Ready) return;
                if (!result.body.empty() && writer.write(result.body) != http::StreamStatus::Ready) return;
                (void)writer.finish();
            }, limits);
        });
        send("POST " + target + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
             std::to_string(length) + "\r\n\r\n");
    }

    void send(std::string_view bytes) {
        check(!bytes.empty() && ::send(client_.value, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
              static_cast<ssize_t>(bytes.size()), "bounded-upload socket write failed");
    }

    nvm::ServerRequest take_head() {
        wait_ready([&] { const std::lock_guard lock(mutex_); return head_.has_value(); }, "real HTTP head was not observed");
        const std::lock_guard lock(mutex_);
        return std::move(*head_);
    }

    std::vector<std::uint8_t> take_bytes(std::size_t size, bool end = false) {
        wait_ready([&] {
            const std::lock_guard lock(mutex_);
            return dropped_ || (bytes_.size() >= size && (!end || eof_));
        }, "real decoded HTTP body did not reach its assigned route");
        const std::lock_guard lock(mutex_);
        check(!dropped_ && bytes_.size() == size && (!end || eof_), "wrong decoded bytes or early EOF");
        std::vector<std::uint8_t> data(bytes_.begin(), bytes_.end());
        bytes_.clear();
        return data;
    }

    void reset() {
        const linger rst{1, 0};
        check(::setsockopt(client_.value, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst)) == 0, "could not reset upload");
        platform::close_socket(client_.take());
        owner_.join();
        check(dropped_ && !eof_, "client reset appeared as successful request EOF");
    }

    void publish(http::BufferedResponse reply) {
        const std::lock_guard lock(mutex_);
        check(!reply_ && !dropped_ && eof_, "relay supplied duplicate or cancelled responder output");
        reply_ = std::move(reply);
        changed_.notify_one();
    }

    void expect(int status, std::string_view body = {}) {
        const auto out = HttpFixture::reply(client_.value);
        check(out.first == status && out.second == body, "wrong real HTTP body or status reached upload client");
        platform::close_socket(client_.take());
        owner_.join();
    }

private:
    HttpFixture::Fd client_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<nvm::ServerRequest> head_;
    std::optional<http::BufferedResponse> reply_;
    std::string bytes_;
    std::size_t received_ = 0;
    bool dropped_ = false, eof_ = false;
    std::jthread owner_;
};
} // namespace ingress_fixture

// Observe the actual worker's rejection before reaping it through its
// normal owner. A signal death, timeout, or already-lost PID is not proof
// that the worker refused the malformed request.
void expect_ingress_refusal(PreparedMuxProcess& child, Host& endpoint, MuxKey key, const char* message) {
    const auto deadline = Clock::now() + 2s;
    const auto pid = child.pid();
    siginfo_t status{};
    check(pid > 0, "negative ingress case lost its worker owner");
    while (!status.si_pid && Clock::now() < deadline) {
        const auto observed = ::waitid(P_PID, static_cast<id_t>(pid), &status, WEXITED | WNOHANG | WNOWAIT);
        check(observed == 0 || errno == EINTR, "could not observe bounded ingress rejection");
        if (!status.si_pid) std::this_thread::sleep_for(1ms);
    }
    // The prepared worker uses exit 70 for a broken runtime loop.
    check(status.si_pid == pid && status.si_code == CLD_EXITED && status.si_status == 70, message);
    check(!child.reap_until(deadline) && child.pid() < 0 &&
          ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD &&
          !endpoint.buffered(key) && endpoint.socket.read_once() == MuxIo::Closed,
          message);
}

void bounded_app_ingress(const char* image, const char* forbidden) {
    if (!PreparedMuxProcess::spawn_supported()) return;
    // Demonstrate refusal with a genuine SDK image using a provider that
    // ordinary v1 can bind. Hash approval alone is not provider authority.
    bool refused = false;
    try {
        auto old = PreparedMuxImage::pin(forbidden, image_pin(forbidden));
        (void)PreparedMuxProcess::start_bounded_ingress_fixture(old, 1, Clock::now() + 2s);
    } catch (const std::runtime_error& e) { refused = std::string_view(e.what()).find("authenticate") != std::string_view::npos; }
    check(refused, "unapproved SDK provider reached private ingress readiness");

    const auto pin = PreparedMuxImage::pin(image, image_pin(image));
    auto child = PreparedMuxProcess::start_bounded_ingress_fixture(pin, 6, Clock::now() + 2s);
    const auto pid = child.pid();
    const auto bank = child.receive_anchors(Clock::now() + 2s);
    {
        std::ifstream status("/proc/" + std::to_string(pid) + "/status");
        std::string line;
        unsigned long threads = 0, seccomp = 0, protected_process = 0;
        while (std::getline(status, line)) {
            if (line.starts_with("Threads:")) threads = std::stoul(line.substr(8));
            if (line.starts_with("Seccomp:")) seccomp = std::stoul(line.substr(8));
            if (line.starts_with("NoNewPrivs:")) protected_process = std::stoul(line.substr(11));
        }
        check(threads == 1 && seccomp == 2 && protected_process == 1,
              "real BodyReader fixture did not retain the exact confined process policy");
    }
    Host endpoint(child.release_socket(), app_limits);
    sockaddr_in listening{};
    auto listener = HttpFixture::listen(listening);

    using ingress_fixture::Connection;
    Connection oversize(listening, listener.value, "/?oversize", BodylessAppExchange::max_bounded_ingress + 1);
    oversize.expect(413);
    std::size_t next_anchor = 0;
    auto assign = [&](MuxKey key, Connection& conn) {
        endpoint.send(key, 0, K::Assign, encode_assign(conn.take_head()),
                      expiry(bank.at(next_anchor++), stamp() + 4'000'000'000));
    };
    auto parked = [&](MuxKey key) {
        const auto packet = endpoint.take(key, K::Call).body;
        check(packet.size() == 16 && mux::read_le(std::span(packet).first(4)) == 1 &&
              mux::read_le(std::span(packet).subspan(4, 4)) == WorkerMuxLoop::fixture_body_wait_operation,
              "actual BodyReader did not park on an exact request receipt");
        return mux::read_le(std::span(packet).subspan(8, 8));
    };
    auto ack = [&](MuxKey key, std::uint64_t sequence) {
        std::vector<std::uint8_t> permission;
        mux::append_le(permission, 1, 4);
        mux::append_le(permission, 0, 4);
        mux::append_le(permission, 1, 4);
        mux::append_le(permission, sequence, 8);
        endpoint.send(key, 1, K::Return, permission);
    };
    auto bytes = [&](MuxKey key, std::uint64_t sequence, Connection& conn, std::size_t length, bool last) {
        endpoint.send(key, sequence, K::BodyChunk, conn.take_bytes(length, last));
        if (last) endpoint.send(key, sequence + 1, K::BodyEnd);
    };
    auto result = [&](MuxKey key, unsigned status, Connection* conn = nullptr) {
        auto head = decode_head(endpoint.take(key, K::Head).body);
        check(head && head->status == status && head->body_length >= 0, "wrong confined input completion");
        server::http::BufferedResponse response;
        response.status = static_cast<int>(head->status);
        for (auto& [name, value] : head->headers) response.headers.push_back({std::move(name), std::move(value)});
        if (head->body_length) {
            const auto piece = endpoint.take(key, K::BodyChunk).body;
            response.body.assign(piece.begin(), piece.end());
        }
        endpoint.take(key, K::BodyEnd);
        endpoint.take(key, K::Done);
        check(endpoint.socket.retire(key), "body read route did not retire its exact physical generation");
        if (conn) conn->publish(std::move(response));
    };

    constexpr MuxKey a{0, 1}, b{1, 1}, c{0, 2}, d{1, 2}, e{0, 3}, f{1, 3};
    using namespace std::string_view_literals;
    Connection slow(listening, listener.value, "/?slow", 6), peer(listening, listener.value, "/?peer", 6);
    assign(a, slow);
    assign(b, peer);
    const auto first = parked(a), second = parked(b);
    check(first == second, "two App isolates did not reuse the same image-local body-read sequence");
    ack(a, first);
    ack(b, second);
    slow.send("ab");
    bytes(a, 2, slow, 2, false);
    peer.send("p\0eer!"sv);
    bytes(b, 2, peer, 6, true);
    result(b, 200, &peer);
    peer.expect(200, "p\0eer!"sv);
    check(!endpoint.buffered(a) && ::kill(pid, 0) == 0, "complete peer supplied bytes or EOF to partial request");
    slow.send("cdef");
    bytes(a, 3, slow, 4, true);
    result(a, 200, &slow);
    slow.expect(200, "abcdef");

    Connection revoked(listening, listener.value, "/?reset", 7), healthy(listening, listener.value, "/?healthy", 5);
    assign(c, revoked);
    assign(d, healthy);
    const auto old_read = parked(c), independent = parked(d);
    ack(c, old_read);
    ack(d, independent);
    revoked.send("bad");
    bytes(c, 2, revoked, 3, false);
    revoked.reset();
    endpoint.send(c, 3, K::Cancel);
    endpoint.send(c, 4, K::BodyEnd); // transport retirement only, not a valid App EOF
    result(c, 499);
    Connection fresh(listening, listener.value, "/?fresh", 3);
    assign(e, fresh);
    const auto new_read = parked(e);
    check(new_read == old_read, "reused slot did not exercise its overlapping provider identity");
    ack(e, new_read);
    endpoint.send_retired(c, 5, K::BodyChunk, std::array<std::uint8_t, 1>{'x'});
    healthy.send("alive");
    bytes(d, 2, healthy, 5, true);
    result(d, 200, &healthy);
    healthy.expect(200, "alive");
    check(!endpoint.buffered(e), "late old-generation body data woke a new isolate");
    fresh.send("new");
    bytes(e, 2, fresh, 3, true);
    result(e, 200, &fresh);
    fresh.expect(200, "new");
    const std::string edge(BodylessAppExchange::max_bounded_ingress, 'w');
    Connection at_cap(listening, listener.value, "/?exact-cap", edge.size());
    assign(f, at_cap);
    ack(f, parked(f));
    at_cap.send(edge);
    bytes(f, 2, at_cap, edge.size(), true);
    result(f, 200, &at_cap);
    at_cap.expect(200, edge);
    check(child.reap_until(Clock::now() + 2s) && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "bounded async App ingress left an execution, transport route or child process");

    // An unrevoked partial transport EOF is a protocol error, never a
    // successful empty read or partially committed HTTP response.
    auto invalid = PreparedMuxProcess::start_bounded_ingress_fixture(pin, 1, Clock::now() + 2s);
    const auto invalid_bank = invalid.receive_anchors(Clock::now() + 2s);
    Host bad(invalid.release_socket(), app_limits);
    auto request = get("incomplete", "/?incomplete");
    request.method = "POST";
    request.body_length = -1;
    request.headers.emplace_back("Content-Length", "2");
    bad.send(a, 0, K::Assign, encode_assign(request), expiry(invalid_bank[0], stamp() + 4'000'000'000));
    (void)bad.take(a, K::Call);
    bad.send_expected_rejection(a, 1, K::BodyEnd);
    expect_ingress_refusal(invalid, bad, a, "short unrevoked body did not cause exact worker refusal without output");

    auto unbounded = PreparedMuxProcess::start_bounded_ingress_fixture(pin, 1, Clock::now() + 2s);
    const auto excessive_bank = unbounded.receive_anchors(Clock::now() + 2s);
    Host too_large(unbounded.release_socket(), app_limits);
    request.headers.back().second = std::to_string(BodylessAppExchange::max_bounded_ingress + 1);
    too_large.send_expected_rejection(a, 0, K::Assign, encode_assign(request),
                                       expiry(excessive_bank[0], stamp() + 4'000'000'000));
    expect_ingress_refusal(unbounded, too_large, a, "oversized body did not cause exact worker refusal without output");
    std::cout << "confined SDK body: 256 accepted, 257 refused; reset and stale input isolated; exact reap\n";
}
