ImageDigest digest(const char* file);

// Compiled into prepared_scoped_stream.cpp, separate V3 SDK qualification.
class DuplexClient {
public:
    DuplexClient(Supervisor& service, const sockaddr_in& location, int listener, std::string target,
                 std::size_t length, Gate* gate = nullptr)
        : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(::connect(socket_.value, reinterpret_cast<const sockaddr*>(&location), sizeof(location)) == 0,
              "scoped duplex HTTP connect failed");
        tcp::Fd accepted(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
        owner_ = std::jthread([this, &service, gate, socket = std::move(accepted)]() mutable {
            const auto fd = socket.take();
            http::ConnectionLimits limits;
            limits.request_timeout = 3500ms;
            (void)http::serve_tcp_connection(fd, [&](const http::RequestHead& head, http::RequestBody& body,
                                                  http::ResponseWriter& writer, Clock::time_point deadline) {
                const std::function<bool()> disconnected = [fd] {
                    pollfd events{fd, 0, 0};
                    return ::poll(&events, 1, 0) > 0 && (events.revents & (POLLHUP | POLLERR | POLLNVAL));
                };
                try {
                    Writer owned(writer, gate, deadline, disconnected);
                    result_ = service.serve_duplex_loopback(head, body, owned, "127.0.0.1", deadline, disconnected);
                } catch (...) { fault_ = std::current_exception(); }
            }, limits);
        });
        send("POST " + target + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(length) + "\r\n\r\n");
    }
    ~DuplexClient() { close(); }
    void close() {
        if (socket_.value >= 0) platform::close_socket(socket_.take());
    }
    void send(std::string_view text) {
        check(::send(socket_.value, text.data(), text.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(text.size()),
              "scoped duplex HTTP upload send failed");
    }
    void reset() {
        const linger reset_now{1, 0};
        check(::setsockopt(socket_.value, SOL_SOCKET, SO_LINGER, &reset_now, sizeof(reset_now)) == 0,
              "scoped duplex upload reset failed");
        close();
    }
    std::string read_to(std::string_view marker, bool eof = false) {
        const auto until = Clock::now() + 2600ms;
        std::string result;
        while (Clock::now() < until && result.size() < 2048) {
            char data[256];
            const auto amount = ::recv(socket_.value, data, sizeof(data), MSG_DONTWAIT);
            if (amount > 0) {
                result.append(data, static_cast<std::size_t>(amount));
                if (!marker.empty() && contains(result, marker)) return result;
            } else if (amount == 0 && eof) return result;
            else if (amount < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                std::this_thread::sleep_for(1ms);
            else break;
        }
        throw std::runtime_error("missing scoped duplex HTTP boundary " + std::string(marker) + ": " + result);
    }
    Supervisor::Result join() {
        close();
        owner_.join();
        if (fault_) std::rethrow_exception(fault_);
        return result_;
    }

private:
    tcp::Fd socket_;
    Supervisor::Result result_ = Supervisor::Result::Unavailable;
    std::exception_ptr fault_;
    std::jthread owner_;
};

template <class Predicate>
void await_duplex(Predicate ready, const char* detail) {
    const auto until = Clock::now() + 1s;
    while (!ready() && Clock::now() < until) std::this_thread::sleep_for(1ms);
    check(ready(), detail);
}

void duplex_end_to_end(const PreparedScopedStreamImage& approved) {
    auto service = Supervisor::prepare_duplex(approved);
    const auto pid = service->process_identity();
    confinement(pid);
    sockaddr_in address{};
    const auto listener = tcp::listen(address);
    const auto live_since = Clock::now();

    DuplexClient early(*service, address, listener.value, "/?incomplete", 128);
    early.send(std::string(64, 'q'));
    await_duplex([&] {
        const auto stats = service->duplex_snapshot();
        return stats.uploading == 1 && !stats.unconfirmed && !stats.confirmed_total && stats.staged_input_peak >= 64;
    }, "partial staged input reached the heap or lacked a transport acknowledgment");
    check(!service->grant_execution_credit(4096), "staged upload was excluded from quiescent budget authority");
    DuplexClient peer(*service, address, listener.value, "/?complete", 3);
    const char binary[] = {'a', 0, 'b'};
    peer.send(std::string_view(binary, sizeof(binary)));
    const auto response = peer.read_to("0\r\n\r\n");
    check(contains(response, "/?complete:11:3:195") && contains(response, "|done") &&
          peer.join() == Supervisor::Result::Complete && service->process_identity() == pid,
          "independent scoped peer did not run before the incomplete upload");
    auto stats = service->duplex_snapshot();
    check(stats.confirmed_total == 1 && stats.uploading == 1 && stats.chunk_peak == 64,
          "the authority check did not distinguish the staged versus actual VM request");
    early.reset();
    (void)early.join();
    await_duplex([&] {
        const auto current = service->duplex_snapshot();
        return current.retired_before_vm == 1 && current.owned == 0;
    }, "TCP reset retained a staged upload or incorrectly assigned its scope");

    // Demonstrate a genuine persistent root, not just two physical
    // streams finishing within the old 10-second diagnostic lifetime.
    while (Clock::now() - live_since < 10'300ms) {
        std::this_thread::sleep_for(1050ms);
        check(service->renew_lifecycle(Clock::now() + scoped_stream_wire::lease_window) &&
              service->process_identity() == pid && ::kill(pid, 0) == 0, "private scoped duplex lost its authorized root");
    }
    Gate output;
    DuplexClient late(*service, address, listener.value, "/?retained", 256, &output);
    late.send(std::string(256, 'x'));
    const auto prefix = late.read_to("/?retained:12:256:240");
    check(contains(prefix, "Transfer-Encoding: chunked"), "retained scoped App did not publish a real response");
    await_duplex([&] { return output.owned.load(); }, "no physical writer chunk before forced process loss");
    DuplexClient uploading(*service, address, listener.value, "/?other-physical", 10);
    uploading.send("part");
    await_duplex([&] {
        const auto current = service->duplex_snapshot();
        using Phase = Supervisor::DuplexSnapshot::Route::Phase;
        return current.confirmed_total == 2 && current.confirmed_active == 1 && current.uploading == 1 &&
               std::ranges::count_if(current.routes, [](const auto& route) {
                   return route.generation && route.phase == Phase::Delivered && route.writer;
               }) == 1 && std::ranges::count_if(current.routes, [](const auto& route) {
                   return route.generation && route.phase == Phase::Staging && !route.writer;
               }) == 1 && current.owned == 2 && current.writers == 1 && !current.unconfirmed && current.staged_input_peak <= 2 * ScopedAppRegistry::max_body &&
               current.chunk_peak == 64;
    }, "same heap lost exact ingress/VM/output budget accounting");
    check(::kill(pid, SIGKILL) == 0, "could not fault the owned duplex child");
    await_duplex([&] { return service->phase() != Supervisor::Phase::Ready; }, "duplex child loss was not observed");
    check(service->join() == Supervisor::Phase::Lost, "abrupt process loss yielded successful lifecycle");
    reaped(pid);
    output.release = true;
    const auto tail = late.read_to("", true);
    check(!contains(tail, "0\r\n\r\n") && late.join() == Supervisor::Result::Truncated,
          "worker loss emitted a fake successful response terminator");
    check(contains(uploading.read_to("502 Bad Gateway"), "502 Bad Gateway") &&
          uploading.join() == Supervisor::Result::Unavailable,
          "unadmitted input did not retire after exact shared-process reap");
    stats = service->duplex_snapshot();
    check(stats.confirmed_total == 2 && !stats.owned && stats.retired_before_vm == 2 && stats.lost == 2 &&
          !service->renew_lifecycle(Clock::now() + 2s), "reaped duplex authority was reused or retried");
    DuplexClient denied(*service, address, listener.value, "/?no-retry", 1);
    check(contains(denied.read_to("503 Service Unavailable"), "503 Service Unavailable"),
          "a lost scoped duplex child silently restarted");
    (void)denied.join();
}

void duplex_graceful(const PreparedScopedStreamImage& approved) {
    auto service = Supervisor::prepare_duplex(approved);
    sockaddr_in address{};
    const auto listener = tcp::listen(address);
    Gate output;
    DuplexClient admitted(*service, address, listener.value, "/?draining", 1, &output);
    admitted.send("a");
    (void)admitted.read_to("/?draining:11:1:97");
    await_duplex([&] { return output.owned.load(); }, "graceful proof had no already admitted writer");
    DuplexClient staged(*service, address, listener.value, "/?finish-upload-in-drain", 2);
    staged.send("b");
    await_duplex([&] {
        const auto snapshot = service->duplex_snapshot();
        return snapshot.uploading == 1 && snapshot.confirmed_active == 1 && snapshot.staged_bytes == 1;
    }, "drain did not own a distinct partially staged upload");
    service->begin_drain(Clock::now() + 1s);
    DuplexClient denied(*service, address, listener.value, "/?after-drain", 1);
    check(contains(denied.read_to("503 Service Unavailable"), "503 Service Unavailable"),
          "duplex drain reopened staged ingress");
    (void)denied.join();
    staged.send("c");
    check(contains(staged.read_to("0\r\n\r\n"), "/?finish-upload-in-drain:12:2:197") &&
          staged.join() == Supervisor::Result::Complete,
          "already owned staged upload did not become an independent scope while draining");
    output.release = true;
    check(contains(admitted.read_to("0\r\n\r\n"), "|done") &&
          admitted.join() == Supervisor::Result::Complete && service->join() == Supervisor::Phase::Graceful,
          "eligible existing duplex scope did not finish during graceful drain");
    reaped(service->process_identity());
}

void duplex_stale_frame(const char* image) {
    namespace wire = scoped_stream_wire;
    auto pin = PreparedMuxImage::pin(image, digest(image));
    auto owned = PreparedMuxProcess::start_leased_scoped_duplex(pin, Clock::now() + 2s);
    const auto child = owned.pid();
    const auto anchors = owned.receive_anchors(Clock::now() + 2s);
    WorkerMuxSocket socket(owned.release_socket(), PeerRole::Host, wire::limits, 1024, 67);
    const auto until = Clock::now() + 2s;
    const auto send = [&](MuxKey key, std::uint64_t seq, FrameKind kind, std::vector<std::uint8_t> data = {},
                          std::optional<MuxDeadline> grant = std::nullopt) {
        check(socket.queue({key, Direction::HostToWorker, seq, kind, std::move(data), grant}) == MuxResult::Accepted,
              "scoped duplex generation could not queue exact control/transport bytes");
        while (socket.writing() && Clock::now() < until) {
            check(!wire::bad(socket.write_once()), "scoped duplex rejected a current validated send");
        }
        check(!socket.writing(), "timed out committing scoped duplex wire");
    };
    const auto take = [&](MuxKey expected, FrameKind kind) {
        while (Clock::now() < until) {
            const auto status = socket.read_once();
            check(!wire::bad(status), "scoped duplex rejected a current validated route");
            if (const auto key = socket.received()) {
                auto frame = socket.pop(*key);
                check(*key == expected && frame && frame->kind == kind, "unexpected scoped duplex response ordering");
                return std::move(frame->body);
            }
            if (status == MuxIo::WouldBlock) std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("missing scoped duplex wire frame");
    };
    const auto control = [&](std::uint64_t generation, wire::Control op, std::optional<MuxDeadline> grant = std::nullopt) {
        const MuxKey key{wire::control_slot, generation};
        send(key, 0, FrameKind::Assign, wire::encode_control(op), grant);
        send(key, 1, FrameKind::BodyEnd);
        const auto head = decode_head(take(key, FrameKind::Head));
        check(head && head->status == (op == wire::Control::ProbeLease ? 200u : 204u),
              "scoped duplex lease control was not authenticated");
        std::vector<std::uint8_t> answer;
        if (op == wire::Control::ProbeLease) answer = take(key, FrameKind::BodyChunk);
        (void)take(key, FrameKind::BodyEnd);
        (void)take(key, FrameKind::Done);
        check(socket.retire(key), "could not retire exact scoped duplex lifecycle control");
        return answer;
    };
    const auto nonce = control(1, wire::Control::ProbeLease);
    check(nonce.size() == wire::lease_probe_size, "missing scoped duplex probe");
    (void)control(2, wire::Control::CommitLease, MuxDeadline{2'350'000'000, wire::lease_device, mux::read_le(nonce)});

    const auto assign = [&](MuxKey key, std::size_t length, std::uint64_t token) {
        nvm::ServerRequest request;
        request.method = "POST";
        request.target = "/?wire-fresh";
        request.scheme = "http";
        request.body_length = -1;
        request.headers.emplace_back("content-length", std::to_string(length));
        send(key, 0, FrameKind::Assign, encode_assign(request), MuxDeadline{1'900'000'000, MuxDeadline::anchor_device, token});
    };
    const auto input = [&](MuxKey key, std::uint32_t offset) {
        const auto answer = bounded_ingress::decode_credit(take(key, FrameKind::Call));
        check(answer && answer->offset == offset, "scoped duplex credit named the wrong input offset");
        return *answer;
    };
    constexpr MuxKey stale{0, 1}, current{0, 2};
    assign(stale, 6, anchors[0]);
    send(stale, 1, FrameKind::Return, bounded_ingress::encode_credit(input(stale, 0)));
    send(stale, 2, FrameKind::BodyChunk, {'a', 'b'});
    const auto obsolete = input(stale, 2);
    send(stale, 3, FrameKind::Cancel);
    send(stale, 4, FrameKind::Return, bounded_ingress::encode_credit(obsolete));
    send(stale, 5, FrameKind::BodyEnd);
    const auto dropped = decode_head(take(stale, FrameKind::Head));
    check(dropped && dropped->status == 503 && dropped->body_length == 0, "revoked upload became a VM scope");
    (void)take(stale, FrameKind::BodyEnd);
    (void)take(stale, FrameKind::Done);
    check(socket.retire(stale), "old staged body retained its exact physical lane");

    assign(current, 2, anchors[1]);
    const auto fresh = input(current, 0);
    const auto delayed = [&](std::uint64_t seq, FrameKind kind, std::vector<std::uint8_t> payload) {
        const MuxPacket data{stale, Direction::HostToWorker, seq, kind, payload};
        check(socket.queue(data) == MuxResult::Stale, "host accepted a stale scoped duplex frame");
        const auto encoded = encode_mux(data);
        check(!encoded.empty() && ::send(socket.descriptor(), encoded.data(), encoded.size(), MSG_NOSIGNAL) ==
              static_cast<ssize_t>(encoded.size()), "could not exercise actual delayed authenticated-channel frame");
    };
    delayed(6, FrameKind::BodyChunk, {'x'});
    delayed(7, FrameKind::Return, bounded_ingress::encode_credit(obsolete));
    send(current, 1, FrameKind::Return, bounded_ingress::encode_credit(fresh));
    send(current, 2, FrameKind::BodyChunk, {'c', 'd'});
    send(current, 3, FrameKind::BodyEnd);
    const auto admitted = wire::decode_admission(take(current, FrameKind::Call));
    check(admitted.has_value(), "fresh VM admission was not confirmed by its typed scope");
    send(current, 4, FrameKind::Return, wire::encode_admission(*admitted));
    const auto head = decode_head(take(current, FrameKind::Head));
    check(head && head->status == 200 && head->body_length == -1, "fresh scoped response did not open");
    const auto settle = [&](std::uint64_t seq, ScopedStreamLease::Kind expected) {
        const auto value = wire::decode(take(current, FrameKind::Call), /*duplex=*/true);
        check(value && value->receipt.request == admitted->request && value->receipt.scope == admitted->owner &&
              value->receipt.kind == expected, "fresh output was not bound to the confirmed VM admission");
        send(current, seq, FrameKind::Return, wire::encode(*value));
    };
    settle(5, ScopedStreamLease::Kind::Open);
    const auto chunk = take(current, FrameKind::BodyChunk);
    check(std::string(chunk.begin(), chunk.end()) == "/?wire-fresh:11:2:199",
          "old bytes affected new scoped request/body/state");
    settle(6, ScopedStreamLease::Kind::Chunk);
    (void)take(current, FrameKind::BodyChunk);
    settle(7, ScopedStreamLease::Kind::Chunk);
    (void)take(current, FrameKind::BodyEnd);
    settle(8, ScopedStreamLease::Kind::Finish);
    (void)take(current, FrameKind::Done);
    check(socket.retire(current), "fresh scoped duplex output retained route debt");
    (void)control(3, wire::Control::Drain);
    check(::shutdown(socket.descriptor(), SHUT_WR) == 0 && owned.reap_until(Clock::now() + 1s),
          "scope retirement did not permit clean authenticated process exit");
    reaped(child);
}
