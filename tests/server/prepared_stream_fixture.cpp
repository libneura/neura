#include "prepared_outbound_stream.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <future>
#include <iostream>
#include <sys/wait.h>

namespace {
using namespace neura;
using namespace neura::server;
using namespace neura::testing::outbound;
namespace tcp = neura::testing::http_writer_fixture;

void check(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}

enum class Result { Completed, Closed, Rejected, Cancelled };
struct Gate {
    std::promise<void> prefix;
    std::atomic<bool> reached{false}, release{false};
};

Result stream(PreparedMuxProcess& process, Wire& wire, MuxClock::Anchors anchors, const http::RequestHead& head,
              http::ResponseWriter& writer, Clock::time_point deadline, const std::function<bool()>& disconnected,
              Gate* gate = nullptr, bool wrong_ack = false) {
    const auto same_time = MuxClock::now();
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (!same_time || left <= 0 || static_cast<std::uint64_t>(left) > INT64_MAX - *same_time) return Result::Rejected;
    const auto grant = MuxClock::remaining(anchors.front(), *same_time + static_cast<std::uint64_t>(left));
    nvm::ServerRequest request;
    request.method = head.method;
    request.target = head.target;
    request.scheme = "http";
    request.peer = "127.0.0.1";
    for (const auto& field : head.headers) request.headers.emplace_back(field.name, field.value);
    if (!grant || head.framing != http::BodyFraming::None || head.expect_continue ||
        !BodylessAppExchange::supported(request, /*timed=*/true)) {
        if (writer.start(501, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
        return Result::Rejected;
    }
    if (!wire.send(FrameKind::Assign, encode_assign(request), deadline, grant) ||
        !wire.send(FrameKind::BodyEnd, {}, deadline)) return Result::Closed;

    PreparedStreamCredit credit;
    std::optional<std::vector<std::uint8_t>> chunk;
    bool opened = false, ended = false;
    const auto cancel = [&] {
        credit.cancel();
        (void)wire.send(FrameKind::Cancel, {}, deadline);
        return Result::Cancelled;
    };
    while (auto packet = wire.read(deadline, disconnected)) {
        if (disconnected()) return cancel();
        switch (packet->frame.kind) {
        case FrameKind::Head: {
            const auto decoded = decode_head(packet->frame.body);
            if (opened || !decoded || decoded->status != 200 || decoded->body_length != -1 ||
                decoded->headers != nvm::HeaderPairs{{"Content-Type", std::string(media)}})
                return Result::Rejected;
            if (writer.start(200, {{"Content-Type", std::string(media)}}, {}) != http::StreamStatus::Ready)
                return cancel();
            opened = true;
            break;
        }
        case FrameKind::BodyChunk:
            if (!opened || ended || chunk || !credit.can_offer(packet->frame.body.size())) return Result::Rejected;
            chunk = std::move(packet->frame.body);
            break;
        case FrameKind::Call: {
            const auto receipt = PreparedStreamCredit::decode(packet->frame.body);
            if (!chunk || !receipt || credit.offer(chunk->size(), receipt->vm_sequence) != receipt)
                return Result::Rejected;
            const std::string_view bytes(reinterpret_cast<const char*>(chunk->data()), chunk->size());
            if (writer.write(bytes) != http::StreamStatus::Ready) return cancel();
            if (gate && !gate->reached.exchange(true)) {
                gate->prefix.set_value();
                while (!gate->release.load() && !disconnected() && Clock::now() < deadline)
                    std::this_thread::sleep_for(1ms);
            }
            if (disconnected() || Clock::now() >= deadline) return cancel();
            auto acknowledge = *receipt;
            if (wrong_ack) ++acknowledge.vm_sequence;
            if (!wire.send(FrameKind::Return, PreparedStreamCredit::encode(acknowledge, 0), deadline) ||
                !credit.acknowledge(*receipt)) return Result::Closed;
            chunk.reset();
            break;
        }
        case FrameKind::BodyEnd:
            if (!opened || chunk || !credit.finish()) return Result::Rejected;
            ended = true;
            break;
        case FrameKind::Done:
            if (!ended || !process.reap_until(deadline)) return Result::Closed;
            return writer.finish() == http::StreamStatus::Ready ? Result::Completed : Result::Cancelled;
        default: return Result::Rejected;
        }
    }
    if (disconnected()) return cancel();
    return Result::Closed; // Do not publish a final HTTP chunk for a failed App.
}

struct Request {
    explicit Request(const PreparedMuxImage& image, std::string_view target, Gate* gate = nullptr, bool wrong = false)
        : child(PreparedMuxProcess::start_outbound_stream_fixture(image, Clock::now() + 2s)),
          pid(child.pid()), anchors(child.receive_anchors(Clock::now() + 1s)),
          wire(child.release_socket(), PeerRole::Host), client(open(target, gate, wrong)) {}

    tcp::Fd open(std::string_view target, Gate* gate, bool wrong) {
        sockaddr_in at{};
        const auto listener = tcp::listen(at);
        return tcp::connect_using(at, listener.value, target, [&, gate, wrong](const auto& head, auto& writer, auto deadline,
                                                      const std::function<bool()>& disconnected) {
            try {
                result = stream(child, wire, anchors, head, writer, deadline - http::host_deadline_margin, disconnected, gate, wrong);
            } catch (...) { failure = std::current_exception(); }
            child.terminate(); // Own exact reaping even on client or protocol failure.
        }, responder, 3s);
    }

    void join() {
        if (client.value >= 0) platform::close_socket(client.take());
        for (auto& thread : responder) if (thread.joinable()) thread.join();
        if (failure) std::rethrow_exception(failure);
        siginfo_t status{};
        check(::waitid(P_PID, static_cast<id_t>(pid), &status, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
              "outbound fixture failed to reap its exact producer");
    }

    PreparedMuxProcess child;
    const pid_t pid;
    const MuxClock::Anchors anchors;
    Wire wire;
    Result result = Result::Rejected;
    std::exception_ptr failure;
    std::vector<std::jthread> responder;
    tcp::Fd client;
};

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

std::string read_to(int fd, std::string marker, bool allow_eof = false) {
    std::string output;
    const auto end = Clock::now() + 3s;
    while (Clock::now() < end && output.size() < 2048) {
        char chunk[512];
        const auto bytes = ::recv(fd, chunk, sizeof(chunk), MSG_DONTWAIT);
        if (bytes > 0) {
            output.append(chunk, bytes);
            if (!marker.empty() && contains(output, marker)) return output;
        } else if (!bytes && allow_eof) return output;
        else if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) std::this_thread::sleep_for(1ms);
        else break;
    }
    throw std::runtime_error("HTTP outbound fixture did not produce the expected live boundary: " + output);
}

void proof(const PreparedMuxImage& image) {
    Gate gate;
    auto became_visible = gate.prefix.get_future();
    Request held(image, "/?normal", &gate);
    const auto prefix = read_to(held.client.value, "5\r\nalpha\r\n");
    check(contains(prefix, "Transfer-Encoding: chunked") && !contains(prefix, "beta") &&
          became_visible.wait_for(100ms) == std::future_status::ready,
          "stream did not expose its first live chunk before releasing credit");
    pollfd blocked{held.client.value, POLLIN, 0};
    check(::poll(&blocked, 1, 40) == 0, "worker produced ahead of its writer's held ACK");
    {
        Request peer(image, "/?normal");
        check(contains(read_to(peer.client.value, "0\r\n\r\n"), "4\r\nbeta\r\n"),
              "a separate confined streaming process stalled behind a held writer");
        peer.join();
        check(peer.result == Result::Completed, "healthy streamed peer did not complete");
    }
    gate.release.store(true);
    check(contains(read_to(held.client.value, "0\r\n\r\n"), "4\r\nbeta\r\n5\r\ngamma\r\n"),
          "released streaming credit did not resume exact App chunks");
    held.join();
    check(held.result == Result::Completed, "resumed stream did not acknowledge its final App close");

    Gate reset;
    Request disconnected(image, "/?normal", &reset);
    (void)read_to(disconnected.client.value, "5\r\nalpha\r\n");
    const linger now{1, 0};
    check(::setsockopt(disconnected.client.value, SOL_SOCKET, SO_LINGER, &now, sizeof(now)) == 0,
          "could not reset the owned HTTP stream");
    platform::close_socket(disconnected.client.take());
    reset.release.store(true);
    disconnected.join();
    check(disconnected.result == Result::Cancelled, "reset did not revoke the physical producer");

    for (const auto path : {"/?oversize", "/?too-many", "/?aggregate", "/?bad-ack"}) {
        Request truncated(image, path, nullptr, path == std::string_view("/?bad-ack"));
        const auto visible = read_to(truncated.client.value, "", true);
        truncated.join();
        const auto split = visible.find("\r\n\r\n");
        std::string exact = "5\r\nalpha\r\n";
        if (path == std::string_view("/?aggregate")) exact += "80\r\n" + std::string(128, 'x') + "\r\n";
        if (path == std::string_view("/?too-many")) for (int i = 0; i < 3; ++i) exact += "1\r\nx\r\n";
        check(contains(visible, "HTTP/1.1 200") && split != std::string::npos && visible.substr(split + 4) == exact &&
              truncated.result == Result::Closed,
              "failed stream sent excess data, a terminator, or discarded its committed prefix");
    }
    Request buffered(image, "/?buffered");
    const auto refused = read_to(buffered.client.value, "", true);
    buffered.join();
    check(!contains(refused, "HTTP/1.1 200") && buffered.result == Result::Closed,
          "a buffered App response impersonated live streaming");
}

PreparedMuxImage pin(const char* image) {
    std::ifstream file(image, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
    util::Sha256 sha;
    sha.update(bytes);
    return PreparedMuxImage::pin(image, sha.finish());
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            std::string_view(argv[5]) == PreparedMuxProcess::outbound_stream_fixture_role) {
            bool refused = false;
            try { (void)run_prepared_mux_worker(argc, argv); }
            catch (const std::invalid_argument&) { refused = true; }
            check(refused, "installed bodyless worker accepted outbound fixture arguments");
            return run_prepared_outbound_stream_fixture(argc, argv, [](int fd, std::shared_ptr<const nvr::Image> image,
                       std::size_t limit) -> std::unique_ptr<PreparedScopedFixture> {
                return std::make_unique<Child>(fd, std::move(image), limit);
            });
        }
        check(argc == 3, "expected compiled SDK stream and forbidden-provider fixtures");
        if (!PreparedMuxProcess::spawn_supported()) return 77;
        auto refused = false;
        try { (void)PreparedMuxProcess::start_outbound_stream_fixture(pin(argv[2]), Clock::now() + 2s); }
        catch (const std::runtime_error& failure) {
            refused = contains(failure.what(), "authenticate");
        }
        check(refused, "outbound stream activated an App with a forbidden stock service");
        proof(pin(argv[1]));
        std::cout << "authenticated bounded outbound streaming passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
