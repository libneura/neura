// Included once from the private Linux worker lifecycle test namespace.
namespace credited_fixture {
namespace http = server::http;
using Supervisor = server::PreparedCreditedIngress;

struct ReadWitness {
    std::atomic<std::uint32_t> entered{}, returned{}, woke{};
};
class ObservedBody final : public http::RequestBody {
public:
    ObservedBody(http::RequestBody& input, ReadWitness& witness) : input_(input), witness_(witness) {}
    Piece read() override {
        ++witness_.entered;
        const auto piece = input_.read();
        if (piece.status == Status::Woken) ++witness_.woke;
        ++witness_.returned;
        return piece;
    }
    void wake_on(http::WakeDescriptor descriptor) override { input_.wake_on(descriptor); }
private:
    http::RequestBody& input_;
    ReadWitness& witness_;
};

class Client {
public:
    Client(Supervisor& supervisor, const sockaddr_in& address, int listener, std::string_view name,
           std::size_t length, std::chrono::milliseconds app_limit = 3300ms, ReadWitness* witness = nullptr)
        : peer_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(::connect(peer_.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
              "credited HTTP client connect failed");
        HttpFixture::Fd accepted(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
        owner_ = std::jthread([socket = std::move(accepted), app_limit, witness, &supervisor]() mutable {
            http::ConnectionLimits limits;
            limits.request_timeout = 3500ms;
            const auto fd = socket.take();
            (void)http::serve_tcp_connection(fd, [&](const http::RequestHead& head, http::RequestBody& body,
                                                 http::ResponseWriter& writer, Clock::time_point transport_until) {
                const auto serve = [&](http::RequestBody& owned) {
                    (void)supervisor.serve_loopback(head, owned, writer, "127.0.0.1",
                        std::min(transport_until, Clock::now() + app_limit), [fd] {
                            pollfd entry{fd, 0, 0};
                            return ::poll(&entry, 1, 0) > 0 && (entry.revents & (POLLERR | POLLHUP | POLLNVAL));
                        });
                };
                if (witness) {
                    ObservedBody observer(body, *witness);
                    serve(observer);
                } else serve(body);
            }, limits);
        });
        send("POST " + std::string(name) + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
             std::to_string(length) + "\r\n\r\n");
    }

    void send(std::string_view data) {
        check(::send(peer_.value, data.data(), data.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(data.size()),
              "credited HTTP client send failed");
    }
    void expect(int status, std::string_view bytes = {}) {
        const auto outcome = HttpFixture::reply(peer_.value);
        check(outcome.first == status && outcome.second == bytes, "credited response did not belong to its connection");
        platform::close_socket(peer_.take());
        owner_.join();
    }
    void reset() {
        const linger rst{1, 0};
        check(::setsockopt(peer_.value, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst)) == 0,
              "credited HTTP TCP reset setup failed");
        platform::close_socket(peer_.take());
        owner_.join();
    }

private:
    HttpFixture::Fd peer_;
    std::jthread owner_;
};
} // namespace credited_fixture

void credited_ingress_supervisor(server::PreparedCreditedIngress::Approval approval) {
    using credited_fixture::Client;
    using Supervisor = server::PreparedCreditedIngress;
    auto parent = Supervisor::prepare(std::move(approval));
    const auto pid = parent->snapshot().child;
    sockaddr_in at{};
    auto listener = HttpFixture::listen(at);
    check(pid > 0, "credited supervisor did not authenticate a pinned confined process");
    constexpr std::size_t size = bounded_ingress::body_limit;
    const std::string full(size, 'p');

    Client oversized_head(*parent, at, listener.value, "/" + std::string(600, 'h'), 1);
    oversized_head.expect(431);
    check(!parent->snapshot().accepted && parent->snapshot().child == pid,
          "oversized HTTP head reached the worker or stopped a healthy process");

    Client stalled(*parent, at, listener.value, "/?stalled-body", size);
    wait_ready([&] { return parent->snapshot().waiting_owners == 1; },
               "HTTP owner never blocked on the one authorized physical credit");
    stalled.send("partial");
    wait_ready([&] { return parent->snapshot().sent_chunks == 1 && parent->snapshot().waiting_owners == 1; },
               "partial upload was not forwarded under a single actual receiver credit");
    Client peer(*parent, at, listener.value, "/?complete-peer", size);
    peer.send(full);
    peer.expect(200, full);
    wait_ready([&] { return parent->snapshot().occupied == 1; }, "completed peer did not release its own HTTP owner");
    const auto while_blocked = parent->snapshot();
    check(while_blocked.child == pid && while_blocked.occupied == 1 && while_blocked.waiting_owners == 1 &&
          while_blocked.sent_chunks >= 5 && while_blocked.max_chunk == bounded_ingress::chunk_limit,
          "peer could not finish under one-chunk credit while another socket remained blocked");
    std::string tail(size - 7, 'x');
    stalled.send(tail);
    stalled.expect(200, "partial" + tail);

    Client reset(*parent, at, listener.value, "/?reset-body", 200);
    reset.send("old");
    wait_ready([&] { return parent->snapshot().waiting_owners == 1; }, "reset owner lacked physical credit");
    reset.reset();
    wait_ready([&] { return parent->snapshot().retired == 3 && parent->snapshot().occupied == 0; },
               "reset retained a canceled body byte credit or execution");
    Client replacement(*parent, at, listener.value, "/?reused-body", 3);
    replacement.send("new");
    replacement.expect(200, "new");

    Client expires(*parent, at, listener.value, "/?app-deadline", 120, 550ms);
    expires.send("timed");
    wait_ready([&] { return parent->snapshot().waiting_owners == 1; },
               "deadline fixture never actually parked on client body input");
    Client again(*parent, at, listener.value, "/?live-after-deadline", 5);
    again.send("alive");
    again.expect(200, "alive");
    expires.expect(504);
    wait_ready([&] { return parent->snapshot().retired == 6 && parent->snapshot().occupied == 0; },
               "body deadline failed to release exact physical owner");
    const auto before_drain = parent->snapshot();
    check(before_drain.child == pid && before_drain.canceled == 2 && !before_drain.lost,
          "an owned body timeout or TCP reset failed an independent request");

    Client tail_writer(*parent, at, listener.value, "/?finish-in-drain", 4);
    wait_ready([&] { return parent->snapshot().waiting_owners == 1; }, "no in-flight owner to preserve in drain");
    parent->begin_drain(Clock::now() + 1s);
    Client denied(*parent, at, listener.value, "/?after-credit-drain", 2);
    denied.expect(503);
    tail_writer.send("tail");
    tail_writer.expect(200, "tail");
    siginfo_t info{};
    check(parent->join() == Supervisor::Stop::Drained && parent->snapshot().retired == 7 &&
          parent->snapshot().accepted == 7 && !parent->snapshot().lost &&
          ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
          "credited HTTP drain failed exact process or assignment retirement");
}

void credited_ingress_forced(server::PreparedCreditedIngress::Approval approval) {
    using credited_fixture::Client;
    using Supervisor = server::PreparedCreditedIngress;
    auto parent = Supervisor::prepare(std::move(approval));
    const auto pid = parent->snapshot().child;
    sockaddr_in at{};
    auto listener = HttpFixture::listen(at);
    credited_fixture::ReadWitness wait_a, wait_b;
    Client first(*parent, at, listener.value, "/?held-a", 80, 3s, &wait_a);
    Client second(*parent, at, listener.value, "/?held-b", 80, 3s, &wait_b);
    wait_ready([&] {
        return parent->snapshot().waiting_owners == 2 && wait_a.entered && wait_b.entered &&
               !wait_a.returned && !wait_b.returned;
    }, "hard drain did not observe two blocked connection-owner socket reads");
    const auto cutoff = Clock::now() + 120ms;
    parent->begin_drain(cutoff);
    parent->begin_drain(cutoff + 1s); // must not extend the first deadline
    first.expect(502); // body wake occurs only after physical reap
    siginfo_t info{};
    check(::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
          "failed ingress response escaped before its physical process was reaped");
    second.expect(502);
    check(parent->join() == Supervisor::Stop::Forced && parent->snapshot().lost == 2 &&
          parent->snapshot().retired == 0 && parent->snapshot().accepted == 2 && parent->snapshot().occupied == 0 &&
          !parent->snapshot().sent_chunks && wait_a.woke && wait_b.woke &&
          Clock::now() >= cutoff && Clock::now() - cutoff < 750ms,
          "hard drain retained owner or wire credits after cutoff");
}

void credited_wire_receipts(const PreparedMuxImage& pin) {
    auto child = PreparedMuxProcess::start_credited_ingress(pin, 2, Clock::now() + 2s);
    const auto bank = child.receive_anchors(Clock::now() + 2s);
    Host wire(child.release_socket(), app_limits);
    std::size_t next = 0;
    auto assign = [&](MuxKey key, std::size_t length) {
        auto request = get("credited protocol", "/?credited");
        request.method = "POST";
        request.body_length = -1;
        request.headers.emplace_back("content-length", std::to_string(length));
        wire.send(key, 0, K::Assign, encode_assign(request), expiry(bank.at(next++), stamp() + 4'000'000'000));
    };
    const auto credit = [](Host& endpoint, MuxKey key, std::uint32_t offset, std::uint32_t amount) {
        const auto grant = bounded_ingress::decode_credit(endpoint.take(key, K::Call).body);
        check(grant && grant->offset == offset && grant->maximum == amount, "physical chunk grant lacks exact range");
        return *grant;
    };
    constexpr MuxKey prior{0, 1}, fresh{0, 2};
    assign(prior, 100);
    const auto first = credit(wire, prior, 0, 64);
    wire.send(prior, 1, K::Return, bounded_ingress::encode_credit(first));
    wire.send(prior, 2, K::BodyChunk, std::array<std::uint8_t, 2>{'o', 'l'});
    const auto old = credit(wire, prior, 2, 64);
    wire.send(prior, 3, K::Cancel);
    wire.send(prior, 4, K::Return, bounded_ingress::encode_credit(old));
    wire.send(prior, 5, K::BodyEnd);
    verify_response(wire, prior, 499);
    assign(fresh, 3);
    const auto current = credit(wire, fresh, 0, 3);
    wire.send_retired(prior, 6, K::BodyChunk, std::array<std::uint8_t, 1>{'x'});
    wire.send_retired(prior, 7, K::Return, bounded_ingress::encode_credit(old));
    wire.send(fresh, 1, K::Return, bounded_ingress::encode_credit(current));
    wire.send(fresh, 2, K::BodyChunk, std::array<std::uint8_t, 3>{'n', 'e', 'w'});
    wire.send(fresh, 3, K::BodyEnd);
    const auto response = decode_head(wire.take(fresh, K::Head).body);
    const auto payload = wire.take(fresh, K::BodyChunk).body;
    wire.take(fresh, K::BodyEnd);
    wire.take(fresh, K::Done);
    check(response && response->status == 200 && std::string(payload.begin(), payload.end()) == "new" &&
          wire.socket.retire(fresh) && child.reap_until(Clock::now() + 2s),
          "stale chunk or acknowledgement reused replacement transport capacity");

    for (int mode : {0, 1, 2}) {
        auto invalid = PreparedMuxProcess::start_credited_ingress(pin, 1, Clock::now() + 2s);
        const auto bad_bank = invalid.receive_anchors(Clock::now() + 2s);
        Host bad(invalid.release_socket(), app_limits);
        auto request = get("credit overrun", "/?overshoot");
        request.method = "POST";
        request.body_length = -1;
        request.headers.emplace_back("content-length", "100");
        bad.send(prior, 0, K::Assign, encode_assign(request), expiry(bad_bank.front(), stamp() + 4'000'000'000));
        auto grant = credit(bad, prior, 0, 64);
        // The child exits on the last packet of each mode.
        if (mode == 2) {
            ++grant.offset;
            bad.send_expected_rejection(prior, 1, K::Return, bounded_ingress::encode_credit(grant));
        } else {
            bad.send(prior, 1, K::Return, bounded_ingress::encode_credit(grant));
        }
        if (mode == 0) bad.send_expected_rejection(prior, 2, K::BodyChunk, std::array<std::uint8_t, 65>{});
        if (mode == 1) {
            bad.send(prior, 2, K::BodyChunk, std::array<std::uint8_t, 4>{});
            (void)credit(bad, prior, 4, 64); // no return to authorize another chunk
            bad.send_expected_rejection(prior, 3, K::BodyChunk, std::array<std::uint8_t, 1>{});
        }
        check(!invalid.reap_until(Clock::now() + 2s) && invalid.pid() < 0 && bad.socket.read_once() == MuxIo::Closed,
              "child admitted a 65-byte fragment, a fragment without credit, or a mismatched offset");
    }
}

void credited_ingress(const char* image) {
    if (!PreparedMuxProcess::spawn_supported()) return;
    using Approval = server::PreparedCreditedIngress::Approval;
    const auto content = util::sha256_file(image);
    check(bool(content), "could not hash approved credited SDK test image");
    const auto manifest = std::string("v1/") + std::string(Approval::role) + "/" +
                          std::string(Approval::initialization) + "/" + content->hex;
    credited_ingress_supervisor(Approval::pin(image, manifest));
    credited_ingress_forced(Approval::pin(image, manifest));
    credited_wire_receipts(PreparedMuxImage::pin(image, image_pin(image)));
    std::cout << "credited SDK ingress: one <=64-byte grant, slow socket peer progress, stale credits isolated, exact reap\n";
}
