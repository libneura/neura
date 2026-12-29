ImageDigest digest(const char* file);

// Compiled into prepared_scoped_stream.cpp, separate V3 SDK qualification.
class DuplexClient {
public:
    template <class Service>
    DuplexClient(Service& service, const sockaddr_in& location, int listener, std::string target,
                 std::size_t length, Gate* gate = nullptr, std::chrono::milliseconds timeout = 3500ms,
                 bool bind_generation = false)
        : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(::connect(socket_.value, reinterpret_cast<const sockaddr*>(&location), sizeof(location)) == 0,
              "scoped duplex HTTP connect failed");
        tcp::Fd accepted(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
        std::optional<std::uint64_t> accepted_generation;
        if constexpr (requires { service.snapshot().generation; }) {
            if (bind_generation) accepted_generation=service.snapshot().generation;
        }
        check(!bind_generation || accepted_generation.has_value(),"owner has no generation to bind");
        owner_ = std::jthread([this, &service, gate, timeout, accepted_generation, socket = std::move(accepted)]() mutable {
            (void)accepted_generation;  // read only where a service has generations
            const auto fd = socket.take();
            http::ConnectionLimits limits;
            limits.request_timeout = timeout;
            (void)http::serve_tcp_connection(fd, [&](const http::RequestHead& head, http::RequestBody& body,
                                                  http::ResponseWriter& writer, Clock::time_point deadline) {
                const std::function<bool()> disconnected = [fd] {
                    pollfd events{fd, 0, 0};
                    return ::poll(&events, 1, 0) > 0 && (events.revents & (POLLHUP | POLLERR | POLLNVAL));
                };
                try {
                    Writer owned(writer, gate, deadline, disconnected);
                    const auto respond = [&] {
                        if constexpr (requires { service.snapshot().generation; }) {
                            if (accepted_generation)
                                return service.serve_bound_duplex_loopback(*accepted_generation,
                                    head,body,owned,"127.0.0.1",deadline,disconnected);
                        }
                        return service.serve_duplex_loopback(head,body,owned,"127.0.0.1",deadline,disconnected);
                    };
                    result_=respond();
                } catch (...) { fault_ = std::current_exception(); }
                ++completed_;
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
    std::size_t completed_responses() const { return completed_.load(); }
    Supervisor::Result last_result() const { return result_.load(); }
    Supervisor::Result join() {
        close();
        owner_.join();
        if (fault_) std::rethrow_exception(fault_);
        return result_;
    }

private:
    tcp::Fd socket_;
    std::atomic<Supervisor::Result> result_{Supervisor::Result::Unavailable};
    std::atomic_size_t completed_{0};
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

void duplex_worker_recovery(const char* image, const char* denied) {
    using Recovery = RecoverableScopedDuplex;
    auto service = Recovery(PreparedScopedStreamImage::pin(image, digest(image)));
    const auto original = service.snapshot();
    check(original.generation == 1 && original.phase == Recovery::Phase::Ready &&
          !service.replace_lost(original.generation), "a healthy staged worker was replaced");
    confinement(original.pid);
    const auto credit = [&](std::uint64_t generation) {
        std::optional<nvm::Execution::ScopedAppCredit> result;
        await_duplex([&] {
            result = service.grant_execution_credit(generation, 16'384);
            return result.has_value();
        }, "quiescent recovery generation did not have its own VM step budget");
        return *result;
    };
    const auto fresh_old = credit(original.generation);
    sockaddr_in address{};
    const auto listener = tcp::listen(address);
    const auto complete = [&](std::string target, std::string_view bytes, unsigned counter, unsigned checksum) {
        DuplexClient request(service, address, listener.value, target, bytes.size(),nullptr,3500ms,true);
        request.send(bytes);
        const auto response = request.read_to("0\r\n\r\n");
        check(contains(response, target + ':' + std::to_string(counter) + ':' + std::to_string(bytes.size()) +
                                 ':' + std::to_string(checksum)) &&
              contains(response, "|done") && request.join() == Supervisor::Result::Complete,
              "scoped worker did not complete exact generation-local HTTP work");
    };
    DuplexClient bound_idle(service,address,listener.value,"/?old-finished",1,nullptr,3500ms,true);
    bound_idle.send("a");
    const auto old_success=bound_idle.read_to("0\r\n\r\n");
    check(contains(old_success,"/?old-finished:11:1:97") && contains(old_success,"|done"),
          "old exact-generation transport did not serve the original App");
    await_duplex([&]{return bound_idle.completed_responses()==1 && !service.snapshot().connection_owners;},
                 "old bound transport did not become idle before loss");
    check(bound_idle.last_result()==Supervisor::Result::Complete,"old exact writer did not finish");
    const auto charged_old = credit(original.generation);
    check(charged_old.charged > fresh_old.charged && charged_old.generation > fresh_old.generation,
          "previous generation had no charged work/control history to discard");

    Gate output;
    DuplexClient published(service, address, listener.value, "/?old-fault", 1, &output);
    published.send("b");
    check(contains(published.read_to("/?old-fault:12:1:98"), "200 OK"), "old generation had no real HTTP prefix");
    await_duplex([&] { return output.owned.load(); }, "old response writer was not held after publication");
    DuplexClient uploading(service, address, listener.value, "/?old-upload", 6);
    uploading.send("old");
    await_duplex([&] {
        const auto state = service.snapshot();
        return state.connection_owners == 2 && state.worker.uploading == 1 &&
               state.worker.confirmed_active == 1 && state.worker.staged_bytes == 3;
    }, "old child fault did not own both HTTP routes");
    check(::kill(original.pid, SIGKILL) == 0, "could not fault owned recoverable staged child");
    await_duplex([&] { return service.snapshot().phase == Recovery::Phase::Lost; },
                 "recoverable staged worker loss was not observed");
    reaped(original.pid);
    check(contains(uploading.read_to("\r\n\r\n"), "502 Bad Gateway"),
          "old staged upload did not fail after exact reap");
    await_duplex([&] { return uploading.completed_responses() == 1; },
                 "old staged upload retained a VM ticket after its HTTP error");
    check(uploading.last_result() == Supervisor::Result::Unavailable, "old staged upload completed in the VM");
    const auto lost = service.snapshot();
    check(lost.generation == original.generation && lost.connection_owners == 1 && !lost.worker.owned &&
          lost.worker.lost == 2 && lost.worker.confirmed_total == 2 && lost.worker.retired_before_vm == 1 &&
          !service.replace_lost(original.generation),
          "old physical writer did not bar replacement after the child was reaped");
    DuplexClient unavailable(service, address, listener.value, "/?before-explicit-replacement", 1);
    check(contains(unavailable.read_to("503 Service Unavailable"), "503 Service Unavailable") &&
          unavailable.join() == Supervisor::Result::Unavailable, "lost worker retried work or accepted new input");

    output.release = true;
    const auto remainder = published.read_to("", true);
    check(!contains(remainder, "|done") && !contains(remainder, "0\r\n\r\n") &&
          published.join() == Supervisor::Result::Truncated, "faulted writer reported a successful terminal response");
    check(service.replace_lost(original.generation), "explicit exact-generation recovery failed");
    const auto replacement = service.snapshot();
    check(replacement.generation == original.generation + 1 && replacement.phase == Recovery::Phase::Ready &&
          replacement.pid > 0 && replacement.pid != original.pid && !replacement.connection_owners &&
          !replacement.worker.owned && !replacement.worker.lost && !replacement.worker.confirmed_total &&
          !replacement.worker.retired_before_vm && !replacement.worker.staged_input_peak && !replacement.worker.chunk_peak,
          "replacement carried old physical/application accounting or was not authenticated and ready");
    confinement(replacement.pid);
    check(!service.replace_lost(original.generation) &&
          !service.renew_lifecycle(original.generation, Clock::now() + 2s) &&
          !service.grant_execution_credit(original.generation, 16'384) &&
          !service.observe_execution_headroom(original.generation, Clock::now() + 100ms),
          "a delayed generation-specific control retained replacement authority");
    const auto fresh_new = credit(replacement.generation);
    check(fresh_new.generation == fresh_old.generation && fresh_new.charged == fresh_old.charged &&
          fresh_new.ceiling == fresh_old.ceiling && fresh_new.charged < charged_old.charged,
          "fresh VM reused an earlier worker's charged steps or control receipt");
    bound_idle.send("POST /?stale HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\nq");
    const auto rejected=bound_idle.read_to("\r\n\r\n");
    check(contains(rejected,"503 Service Unavailable") && contains(rejected,"Content-Length: 0") &&
          !contains(rejected,"|done") && bound_idle.join()==Supervisor::Result::Unavailable &&
          bound_idle.completed_responses()==2,
          "old generation-bound keep-alive selected the replacement App");
    const auto still_fresh=service.snapshot();
    check(still_fresh.generation==replacement.generation && still_fresh.pid==replacement.pid &&
          !still_fresh.connection_owners && !still_fresh.worker.staged_input_peak &&
          !still_fresh.worker.confirmed_total && !still_fresh.worker.owned,
          "stale origin consumed replacement body, request or canonical scope accounting");

    // Historical embedding: send the delayed suffix on the original TCP connection *after*
    // replacement. HTTP must discard it as the old body, then dispatch a
    // genuinely new request. None of the old transport data reaches V3.
    auto wire = std::string("xyzPOST /?new-first HTTP/1.1\r\nHost: localhost\r\n"
                            "Content-Length: 3\r\n\r\n");
    const char bytes[] = {'d', 0, 'e'};
    wire.append(bytes, sizeof(bytes));
    uploading.send(wire);
    check(contains(uploading.read_to("0\r\n\r\n"), "/?new-first:11:3:201") &&
          uploading.join() == Supervisor::Result::Complete && uploading.completed_responses() == 2,
          "old input reached the replacement instead of being discarded at the HTTP boundary");
    complete("/?new-second", "f", 12, 102);

    service.begin_drain(Clock::now() + 1s);
    await_duplex([&] { return service.snapshot().phase == Recovery::Phase::Graceful; },
                 "replacement did not drain after independent new work");
    reaped(replacement.pid);
    check(!service.replace_lost(replacement.generation) &&
          !service.renew_lifecycle(replacement.generation, Clock::now() + 2s),
          "owner termination admitted a replacement or new lease");

    bool refused = false;
    try { (void)Recovery(PreparedScopedStreamImage::pin(denied, digest(denied))); }
    catch (const std::runtime_error& e) { refused = contains(e.what(), "authenticate"); }
    check(refused, "replacement-capable owner admitted a non-V3 image");
}

void duplex_replacement_refused(const char* image) {
    using Recovery = RecoverableScopedDuplex;
    auto service = Recovery(PreparedScopedStreamImage::pin(image, digest(image)));
    const auto initial = service.snapshot();
    check(::kill(initial.pid, SIGKILL) == 0, "could not fault idle staged worker");
    await_duplex([&] { return service.snapshot().phase == Recovery::Phase::Lost; }, "idle worker did not report loss");
    reaped(initial.pid);

    // This isolated test process has no other live child. Exercise the real
    // launcher refusing an external child reaper without perturbing its reap.
    struct sigaction owner{}, before{};
    owner.sa_handler = +[](int) {};
    check(::sigemptyset(&owner.sa_mask) == 0 && ::sigaction(SIGCHLD, &owner, &before) == 0,
          "cannot arrange a controlled incompatible spawn owner");
    bool refused = false;
    try { (void)service.replace_lost(initial.generation); }
    catch (const std::invalid_argument& err) { refused = contains(err.what(), "child-reaping"); }
    catch (...) {
        (void)::sigaction(SIGCHLD, &before, nullptr);
        throw;
    }
    check(::sigaction(SIGCHLD, &before, nullptr) == 0, "cannot restore the controlled spawn owner");
    const auto closed = service.snapshot();
    check(refused && closed.pid == -1 && closed.generation == initial.generation &&
          closed.phase == Recovery::Phase::Lost && !service.replace_lost(initial.generation),
          "a refused startup retained old authority or activated an unverified fallback");

    sockaddr_in address{};
    const auto listener = tcp::listen(address);
    DuplexClient denied(service, address, listener.value, "/?spawn-refused", 1);
    check(contains(denied.read_to("503 Service Unavailable"), "503 Service Unavailable") &&
          denied.join() == Supervisor::Result::Unavailable, "refused replacement accepted an HTTP request");
}

void duplex_lifecycle_smoke(const char* image) {
    using Recovery = RecoverableScopedDuplex;
    using Route = Supervisor::DuplexSnapshot::Route;
    const auto fds = [] {
        return std::ranges::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                                     std::filesystem::directory_iterator{});
    };
    const auto before = fds();
    {
        auto service = Recovery(PreparedScopedStreamImage::pin(image, digest(image)));
        const auto initial = service.snapshot();
        sockaddr_in address{};
        const auto listener = tcp::listen(address);
        const auto record = [&](std::string_view checkpoint) {
            const auto snapshot = service.snapshot();
            const auto& s = snapshot.worker;
            std::cout << "staged-lifecycle checkpoint=" << checkpoint << " generation=" << snapshot.generation
                      << " pid=" << snapshot.pid << " owners=" << snapshot.connection_owners
                      << " confirmed=" << s.confirmed_total << " pre_vm_retired=" << s.retired_before_vm
                      << " lost=" << s.lost << " staged_current=" << s.staged_bytes
                      << " staged_peak=" << s.staged_input_peak << " chunk_peak=" << s.chunk_peak
                      << " writers=" << s.writers << " fds=" << fds();
            for (const auto& route : s.routes)
                std::cout << " lane=" << route.generation << ':' << static_cast<unsigned>(route.phase)
                          << ':' << route.staged_bytes << ':' << route.writer;
            std::cout << '\n';
        };
        const auto idle = [&](std::size_t confirmed, std::size_t expired) {
            await_duplex([&] {
                const auto view = service.snapshot();
                const auto& s = view.worker;
                return !view.connection_owners && !s.owned && !s.uploading && !s.unconfirmed &&
                       !s.confirmed_active && !s.writers && !s.staged_bytes &&
                       s.confirmed_total == confirmed && s.retired_before_vm == expired &&
                       std::ranges::all_of(s.routes, [](const auto& route) {
                           return !route.generation && route.phase == Route::Phase::Free &&
                                  !route.staged_bytes && !route.writer;
                       });
            }, "staged smoke did not converge physical/VM/HTTP ownership to zero");
        };
        const auto stable_fds = fds();
        const auto launched = Clock::now();
        DuplexClient expires(service, address, listener.value, "/?smoke-expiry", 16, nullptr, 650ms);
        expires.send("z");
        await_duplex([&] {
            const auto snapshot = service.snapshot();
            return snapshot.worker.uploading == 1 && snapshot.worker.staged_bytes == 1;
        }, "deadline smoke had no incomplete live request");
        DuplexClient witness(service, address, listener.value, "/?smoke-witness", 1);
        witness.send("w");
        check(contains(witness.read_to("0\r\n\r\n"), "/?smoke-witness:11:1:119") &&
              witness.join() == Supervisor::Result::Complete,
              "deadline smoke failed its independent healthy peer");
        check(!expires.completed_responses() && service.snapshot().worker.uploading == 1,
              "independent peer did not finish while the doomed upload was still live");
        record("live-expiry-with-peer-completed");
        check(contains(expires.read_to("\r\n\r\n"), "504 Gateway Timeout") &&
              expires.join() == Supervisor::Result::Unavailable, "incomplete live upload did not expire");
        idle(/*confirmed=*/1, /*expired=*/1);
        record("expired-with-live-peer");

        const auto pair = [&](unsigned first, const std::string& label, bool drain) {
            const auto a_target = "/?smoke-a-" + label, b_target = "/?smoke-b-" + label;
            DuplexClient first_client(service, address, listener.value, a_target, 2);
            DuplexClient second_client(service, address, listener.value, b_target, 2);
            first_client.send("a");
            second_client.send("b");
            await_duplex([&] {
                const auto s = service.snapshot();
                return s.connection_owners == 2 && s.worker.uploading == 2 && s.worker.staged_bytes == 2 &&
                       !s.worker.unconfirmed && !s.worker.writers;
            }, "sustained staged smoke did not concurrently own two transport lanes");
            if (label == "0" || drain) record(drain ? "replacement-two-live-lanes" : "two-live-lanes");
            if (drain) {
                service.begin_drain(Clock::now() + 1s);
                DuplexClient denied(service, address, listener.value, "/?smoke-drain-refusal", 1);
                check(contains(denied.read_to("\r\n\r\n"), "503 Service Unavailable") &&
                      denied.join() == Supervisor::Result::Unavailable, "drain accepted a third route");
            }
            second_client.send("d");
            first_client.send("c");
            const auto second = second_client.read_to("0\r\n\r\n");
            const auto earlier = first_client.read_to("0\r\n\r\n");
            const auto matches = [](std::string_view received, const std::string& path, unsigned counter, int sum) {
                return contains(received, path + ':' + std::to_string(counter) + ":2:" + std::to_string(sum)) &&
                       contains(received, "|done");
            };
            check(((matches(earlier, a_target, first, 196) && matches(second, b_target, first + 1, 198)) ||
                   (matches(earlier, a_target, first + 1, 196) && matches(second, b_target, first, 198))) &&
                  first_client.join() == Supervisor::Result::Complete &&
                  second_client.join() == Supervisor::Result::Complete,
                  "two-lane staged smoke lost correctness or carried stale input between scopes");
        };

        constexpr unsigned rounds = 13;
        for (unsigned index = 0; index < rounds; ++index) {
            if (index % 4 == 0)
                check(service.renew_lifecycle(initial.generation, Clock::now() + scoped_stream_wire::lease_window),
                      "live staged smoke could not renew its initial generation");
            pair(12 + 2 * index, std::to_string(index), false);
            idle(3 + 2 * index, 1);
            check(service.snapshot().pid == initial.pid && fds() == stable_fds,
                  "successful sustained requests restarted the App or leaked transport resources");
            if (index % 4 == 0 || index + 1 == rounds) record("two-lane-idle");
            // Deliberately outlast the initial process lease, not a rate test.
            std::this_thread::sleep_for(180ms);
        }
        check(Clock::now() - launched > scoped_stream_wire::lease_window &&
              service.snapshot().worker.confirmed_total == 1 + 2 * rounds && !service.snapshot().worker.lost,
              "sustained smoke did not survive the original lease with its same initialized App");

        check(::kill(initial.pid, SIGKILL) == 0, "could not fault the exact idle staged service child");
        await_duplex([&] { return service.snapshot().phase == Recovery::Phase::Lost; },
                     "smoke child loss did not settle");
        reaped(initial.pid);
        idle(1 + 2 * rounds, 1);
        record("lost-exactly-reaped");
        DuplexClient denied(service, address, listener.value, "/?smoke-no-implicit-retry", 1);
        check(contains(denied.read_to("\r\n\r\n"), "503 Service Unavailable") &&
              denied.join() == Supervisor::Result::Unavailable && service.snapshot().generation == initial.generation,
              "idle crash admitted fallback traffic or silently restarted");
        check(service.replace_lost(initial.generation), "owner could not explicitly replace a quiescent lost child");
        const auto fresh = service.snapshot();
        check(fresh.pid != initial.pid && fresh.generation == initial.generation + 1 &&
              fresh.phase == Recovery::Phase::Ready && !fresh.worker.lost && fds() == stable_fds,
              "replacement was not isolated, ready, and resource-equivalent");
        idle(0, 0);
        record("replacement-ready");
        pair(11, "replacement-drain", true);
        idle(2, 0);
        await_duplex([&] { return service.snapshot().phase == Recovery::Phase::Graceful; },
                     "two owned staged requests did not drain cleanly");
        reaped(fresh.pid);
        record("graceful-exactly-reaped");
        check(!service.replace_lost(fresh.generation), "owner drain left automatic restart authority");
    }
    const auto after = fds();
    check(after == before, "private staged controller leaked descriptors after exact child and owner retirement");
    std::cout << "staged-lifecycle final_fds_before=" << before << " final_fds_after=" << after << '\n';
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

void duplex_request_escrow(const char* image) {
    using Service = RecoverableScopedDuplex;
    namespace wire = scoped_stream_wire;
    constexpr std::uint64_t quota = 4'096;
    constexpr auto tight = quota + wire::escrow_service_reserve, generous = tight + 512;
    Service service(PreparedScopedStreamImage::pin(image, digest(image)));
    const auto initial = service.snapshot();
    confinement(initial.pid);
    sockaddr_in address{};
    const auto listener = tcp::listen(address);
    check(!service.enable_request_escrow(initial.generation + 1, generous), "stale process enabled escrow");
    check(!service.enable_request_escrow(initial.generation, tight - 1), "too-small global window enabled escrow");
    const auto activated = service.enable_request_escrow(initial.generation, generous);
    check(activated && activated->ceiling == activated->charged + generous,
          "same quiescent V3 App did not enable escrow");
    std::uint64_t escrow_refusals = 0;
    const auto cut = [&] {
        const auto observed = service.observe_execution_headroom(initial.generation, Clock::now() + 100ms);
        check(observed && observed->escrow.has_value(), "missing exact authenticated escrow cut");
        const auto& account = *observed->escrow;
        check(account.charged <= account.window && account.window <= account.hard && account.hard == 2'000'000 &&
              account.service <= account.window - account.charged &&
              account.reserved <= account.window - account.charged - account.service &&
              service.snapshot().pid == initial.pid, "request escrow violated the independent global limits");
        escrow_refusals = observed->escrow_refusals;
        return account;
    };
    const auto idle = [&] {
        await_duplex([&] { return !service.snapshot().worker.owned; }, "prior physical escrow route was not retired");
        auto latest = cut();
        await_duplex([&] {
            latest = cut();
            return !latest.reserved && !latest.active;
        }, "finished scope did not return the remaining reservation");
        return latest;
    };
    const auto complete = [&](std::string path, int counter) {
        DuplexClient client(service, address, listener.value, path, 1);
        client.send("a");
        check(contains(client.read_to("0\r\n\r\n"), path + ':' + std::to_string(counter) + ":1:97") &&
              client.join() == Supervisor::Result::Complete, "unchanged App lost same-heap state under escrow");
    };
    const auto deny = [&] {
        const auto confirmed = service.snapshot().worker.confirmed_total;
        DuplexClient rejected(service, address, listener.value, "/?capacity-before-guest", 1);
        rejected.send("z");
        check(contains(rejected.read_to("\r\n\r\n"), "503 Service Unavailable") &&
              rejected.join() == Supervisor::Result::Unavailable &&
              service.snapshot().worker.confirmed_total == confirmed,
              "global escrow rejection woke or committed a guest request");
    };
    const auto renew = [&](std::uint64_t credit) {
        std::optional<nvm::Execution::ScopedAppCredit> receipt;
        await_duplex([&] {
            receipt = service.grant_execution_credit(initial.generation, credit);
            return receipt.has_value();
        }, "idle V3 escrow did not renew a finite operational window");
        check(receipt->ceiling == receipt->charged + credit && !cut().active,
              "quiescent renewal altered cumulative charge or created a request escrow");
        return *receipt;
    };

    const auto empty = cut();
    check(!empty.active && !empty.reserved && empty.service == wire::escrow_service_reserve &&
          empty.charged == activated->charged, "activation changed charge or forgot to hold service reserve");
    {
        DuplexClient partial(service, address, listener.value, "/?unassigned-no-escrow", 2);
        partial.send("a");
        await_duplex([&] { return service.snapshot().worker.uploading == 1; }, "partial body did not hold ingress");
        check(!cut().reserved, "incomplete transport body reserved VM steps");
        partial.reset();
        (void)partial.join();
        check(!idle().active, "pre-Receive reset leaked escrow");
    }

    Gate gate;
    DuplexClient held(service, address, listener.value, "/?escrow-held", 1, &gate);
    held.send("a");
    (void)held.read_to("/?escrow-held:11:1:97");
    await_duplex([&] { return gate.owned.load(); }, "no physically held streaming request");
    const auto live = cut();
    check(live.active == 1 && live.reserved > 0 && live.reserved < quota && live.charged > empty.charged &&
          live.service <= empty.service && !service.grant_execution_credit(initial.generation, generous),
          "live scope or service steps were not charged to their own escrow");
    deny();
    const auto denied = cut();
    check(denied.window == live.window && denied.active == 1 && denied.reserved == live.reserved &&
          denied.charged == live.charged && denied.service == live.service && escrow_refusals == 1,
          "capacity refusal disturbed the held owner's exact allowance");
    gate.release = true;
    check(contains(held.read_to("0\r\n\r\n"), "|done") && held.join() == Supervisor::Result::Complete,
          "capacity refusal affected an existing physical writer");
    const auto returned = idle();
    check(returned.charged > live.charged && returned.service < empty.service && returned.window == empty.window,
          "scope close did not meter service work separately or refunded spent");
    complete("/?escrow-refund", 12); // Reuse released budget without a renewal.
    const auto before_tight = idle();

    const auto narrow = renew(tight);
    check(narrow.generation > activated->generation && narrow.charged >= before_tight.charged,
          "first renewal reset charge/generation");
    complete("/?escrow-exact-window", 13);
    const auto tight_spent = idle();
    check(tight_spent.charged > narrow.charged && tight_spent.window == narrow.ceiling, "window did not charge actual work");
    deny(); // Leftover credit cannot pay a second full request in this window.
    const auto shortfall = idle();
    check(shortfall.charged == tight_spent.charged && escrow_refusals == 2,
          "renewal lost exact capacity refusal history or a denied request advanced the App");

    const auto reopened = renew(generous);
    check(reopened.generation > narrow.generation && reopened.charged == shortfall.charged,
          "second renewal did not retain lifetime accounting");
    complete("/?escrow-reopened", 14);
    const auto after_renewal = idle();
    check(after_renewal.charged > reopened.charged && after_renewal.hard == empty.hard &&
          service.snapshot().worker.confirmed_total == 4, "fresh renewal duplicated, lost or replayed an App request");

    Gate cancellation_gate;
    DuplexClient cancelled(service, address, listener.value, "/?escrow-cancel", 1, &cancellation_gate);
    cancelled.send("a");
    (void)cancelled.read_to("/?escrow-cancel:15:1:97");
    await_duplex([&] { return cancellation_gate.owned.load(); }, "no physically held cancel response");
    const auto before_cancel = cut();
    check(before_cancel.active == 1 && before_cancel.reserved, "cancelled owner lacked live escrow");
    cancelled.reset();
    await_duplex([&] { return cancellation_gate.reset.load(); }, "actual TCP reset did not revoke the writer");
    auto cleanup = before_cancel;
    await_duplex([&] {
        cleanup = cut();
        return !cleanup.active;
    }, "cancelled VM scope did not close with the physical writer still held");
    const auto physical = service.snapshot();
    check(!cleanup.reserved && cleanup.service <= before_cancel.service && cleanup.charged > before_cancel.charged &&
          cleanup.charged - before_cancel.charged > before_cancel.service - cleanup.service &&
          physical.worker.owned == 1 && physical.worker.writers == 1 && physical.connection_owners == 1 &&
          !cancellation_gate.release.load(),
          "cleanup did not debit the cancelled scope independently of physical output debt");
    cancellation_gate.release = true;
    check(cancelled.join() == Supervisor::Result::Truncated, "cancelled writer was marked successful");
    (void)idle();
    complete("/?escrow-after-cancel", 16); // Cancellation is not guest-state rollback.
    const auto final = idle();
    check(final.charged > cleanup.charged && final.hard == empty.hard && escrow_refusals == 2 &&
          service.snapshot().worker.confirmed_total == 6, "cleanup refund was lost or reused the cancelled request");
    service.begin_drain(Clock::now() + 1s);
    check(service.join_drained() == Service::Phase::Graceful, "escrow owner did not gracefully drain");
    reaped(initial.pid);
    std::cout << "exact scoped escrow ready=" << empty.charged << " held=" << live.charged << "/" << live.reserved
              << " refunded=" << returned.charged << " tight=" << tight_spent.charged
              << " reopened=" << after_renewal.charged << " cleanup=" << cleanup.charged - before_cancel.charged
              << " final=" << final.charged << " hard=" << final.hard << '\n';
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
        const auto bytes = wire::control_bytes(op);
        check(head && head->status == (bytes ? 200u : 204u) && head->body_length == static_cast<std::int64_t>(bytes),
              "scoped duplex lease control was not authenticated");
        std::vector<std::uint8_t> answer;
        if (bytes) answer = take(key, FrameKind::BodyChunk);
        (void)take(key, FrameKind::BodyEnd);
        (void)take(key, FrameKind::Done);
        check(socket.retire(key), "could not retire exact scoped duplex lifecycle control");
        return answer;
    };
    const auto nonce = control(1, wire::Control::ProbeLease);
    check(nonce.size() == wire::lease_probe_size, "missing scoped duplex probe");
    const auto active_lease = mux::read_le(nonce);
    (void)control(2, wire::Control::CommitLease, MuxDeadline{2'350'000'000, wire::lease_device, active_lease});
    const auto sample = control(3, wire::Control::ObserveHeadroom);
    const auto initial_headroom = wire::validate_headroom(sample, 3, active_lease, 0);
    const Frame command{FrameKind::Assign, wire::encode_control(wire::Control::ObserveHeadroom)};
    check(initial_headroom && initial_headroom->charged &&
          wire::decode_control(command, {}, true, true) == wire::Control::ObserveHeadroom &&
          !wire::decode_control(command, {}, true, false) && !wire::decode_control(command, {}, false, true) &&
          !wire::decode_control(command, MuxDeadline{1, wire::credit_device, 3}, true, true),
          "read-only headroom accepted another role or a resource grant");
    auto malformed = *initial_headroom;
    ++malformed.limit;
    check(!wire::validate_headroom(sample, 4, active_lease, 0) &&
          !wire::validate_headroom(sample, 3, active_lease + 1, 0) &&
          !wire::validate_headroom(sample, 3, active_lease, initial_headroom->charged + 1) &&
          !wire::validate_headroom(wire::encode_headroom(malformed), 3, active_lease, 0) &&
          !wire::validate_headroom(std::span(sample).first(sample.size() - 1), 3, active_lease, 0),
          "headroom accepted stale control/lease, rollback, invalid limits or truncated bytes");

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
    const auto later = wire::validate_headroom(control(4, wire::Control::ObserveHeadroom), 4, active_lease,
                                               initial_headroom->charged + 1);
    check(later && later->limit == initial_headroom->limit, "live charge observation did not grow without minting credit");
    (void)control(5, wire::Control::Drain);
    check(::shutdown(socket.descriptor(), SHUT_WR) == 0 && owned.reap_until(Clock::now() + 1s),
          "scope retirement did not permit clean authenticated process exit");
    reaped(child);
}
