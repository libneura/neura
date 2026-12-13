#include "server/prepared_stream_worker.hpp"
#include "server/scoped_app_profile.hpp"
#include "server/prepared_stream_supervisor.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <future>
#include <iostream>
#include <sys/wait.h>

namespace {
using namespace neura;
using namespace neura::server;
using namespace neura::server::detail::outbound;
namespace tcp = neura::testing::http_writer_fixture;

void check(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}

using Result = PreparedStreamResult;
struct Gate {
    std::promise<void> prefix;
    std::atomic<bool> reached{false}, release{false};
};

// Test responder wrapper, not a production writer dependency. Keep the
// real TCP prefix visible while this owner's write credit is still held.
class HeldWriter final : public http::ResponseWriter {
public:
    HeldWriter(http::ResponseWriter& writer, Gate* gate, Clock::time_point until, const std::function<bool()>& disconnected)
        : writer_(writer), gate_(gate), until_(until), disconnected_(disconnected) {}

    http::StreamStatus start(int status, const std::vector<http::Header>& fields,
                             std::optional<std::uint64_t> size) override { return writer_.start(status, fields, size); }
    http::StreamStatus write(std::string_view bytes) override {
        const auto written = writer_.write(bytes);
        if (written != http::StreamStatus::Ready || !gate_ || gate_->reached.exchange(true)) return written;
        gate_->prefix.set_value();
        while (!gate_->release.load() && !disconnected_() && Clock::now() < until_) std::this_thread::sleep_for(1ms);
        return disconnected_() ? http::StreamStatus::Failed : written;
    }
    http::StreamStatus finish() override { return writer_.finish(); }
    bool started() const override { return writer_.started(); }
    void on_cancel(std::function<void()> callback) override { writer_.on_cancel(std::move(callback)); }

private:
    http::ResponseWriter& writer_;
    Gate* gate_;
    Clock::time_point until_;
    const std::function<bool()>& disconnected_;
};

// Separate legacy fixture endpoint permits an intentional incorrect
// credit answer. The concrete reviewed parent uses Wire directly.
class DiagnosticWire final : public Wire {
public:
    using Wire::Wire;
    bool send(FrameKind kind, std::vector<std::uint8_t> data, Clock::time_point until,
              std::optional<MuxDeadline> grant = {}) {
        if (kind == FrameKind::Return) {
            auto receipt = PreparedStreamCredit::decode(data, 0);
            check(receipt.has_value(), "expected structurally typed writer acknowledgement");
            ++receipt->vm_sequence;
            data = PreparedStreamCredit::encode(*receipt, 0);
        }
        return Wire::send(kind, std::move(data), until, grant);
    }
};

struct Request {
    Request(const PreparedStreamImage& approved, std::string_view target, Gate* gate = nullptr,
            const PreparedMuxImage* negative = nullptr)
        : client(open(approved, target, gate, negative)) {}

    tcp::Fd open(const PreparedStreamImage& approved, std::string_view target, Gate* gate, const PreparedMuxImage* negative) {
        sockaddr_in at{};
        const auto listener = tcp::listen(at);
        return tcp::connect_using(at, listener.value, target, [this, &approved, gate, negative](
                    const auto& head, auto& owner, auto deadline, const std::function<bool()>& disconnected) {
            try {
                HeldWriter writer(owner, gate, deadline - http::host_deadline_margin, disconnected);
                if (negative) {
                    auto child = PreparedMuxProcess::start_outbound_stream_fixture(*negative, Clock::now() + 2s);
                    const auto pid = child.pid();
                    const auto anchors = child.receive_anchors(Clock::now() + 1s);
                    DiagnosticWire wire(child.release_socket(), PeerRole::Host);
                    result = pump(child, wire, anchors, head, writer, deadline - http::host_deadline_margin, disconnected);
                    child.terminate();
                    siginfo_t status{};
                    check(::waitid(P_PID, static_cast<id_t>(pid), &status, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
                          "diagnostic fixture did not reap its exact producer");
                } else {
                    auto supervisor = PreparedStreamSupervisor::prepare(approved, deadline);
                    result = supervisor->serve_loopback(head, writer, "127.0.0.1", disconnected);
                    check(supervisor->reaped(), "concrete stream exposed an outcome before reaping its producer");
                    bool replay_refused = false;
                    try { (void)supervisor->serve_loopback(head, writer, "127.0.0.1", disconnected); }
                    catch (const std::logic_error&) { replay_refused = true; }
                    check(replay_refused, "concrete stream re-used a retired producer");
                }
            } catch (...) { failure = std::current_exception(); }
        }, responder, 3s);
    }

    void join() {
        if (client.value >= 0) platform::close_socket(client.take());
        for (auto& thread : responder) if (thread.joinable()) thread.join();
        if (failure) std::rethrow_exception(failure);
    }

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

void proof(const PreparedStreamImage& image, const PreparedMuxImage& negative) {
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
        Request truncated(image, path, nullptr, path == std::string_view("/?bad-ack") ? &negative : nullptr);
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

ImageDigest digest(const char* image) {
    std::ifstream file(image, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
    util::Sha256 sha;
    sha.update(bytes);
    return sha.finish();
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command) {
            const auto role = std::string_view(argv[5]);
            const auto fixture = [](int fd, std::shared_ptr<const nvr::Image> image,
                                    std::size_t limit) -> std::unique_ptr<PreparedScopedFixture> {
                return std::make_unique<Child>(fd, std::move(image), limit);
            };
            const auto refuses = [](auto&& call) {
                try { call(); } catch (const std::invalid_argument&) { return true; }
                return false;
            };
            check(refuses([&] { (void)run_prepared_mux_worker(argc, argv); }),
                  "installed bodyless worker accepted reviewed stream arguments");
            check(refuses([&] { (void)run_prepared_reviewed_scoped_app(argc, argv,
                [](int, ScopedAppProfileV1, std::size_t) -> std::unique_ptr<PreparedScopedFixture> { return nullptr; }); }),
                  "existing reviewed buffered role accepted outbound stream arguments");
            if (role == PreparedMuxProcess::reviewed_stream_role) {
                check(refuses([&] { (void)run_prepared_outbound_stream_fixture(argc, argv, fixture); }),
                      "old stream fixture role accepted reviewed stream arguments");
                return run_prepared_stream_supervisor_child(argc, argv);
            }
            check(role == PreparedMuxProcess::outbound_stream_fixture_role &&
                  refuses([&] { (void)run_prepared_stream_supervisor_child(argc, argv); }),
                  "reviewed stream child accepted fixture-only role");
            return run_prepared_outbound_stream_fixture(argc, argv, fixture);
        }
        check(argc == 3, "expected compiled SDK stream and forbidden-provider fixtures");
        if (!PreparedMuxProcess::spawn_supported()) return 77;
        auto refused = false;
        try { (void)PreparedStreamSupervisor::prepare(PreparedStreamImage::pin(argv[2], digest(argv[2])), Clock::now() + 2s); }
        catch (const std::runtime_error& failure) {
            refused = contains(failure.what(), "authenticate");
        }
        check(refused, "outbound stream activated an App with a forbidden stock service");
        const auto approval = digest(argv[1]);
        auto wrong_pin = approval;
        wrong_pin.front() ^= 1;
        bool mismatched_refused = false;
        try { (void)PreparedStreamImage::pin(argv[1], wrong_pin); }
        catch (const std::invalid_argument&) { mismatched_refused = true; }
        check(mismatched_refused, "reviewed stream accepted a mismatched pin");
        const auto pinned = PreparedStreamImage::pin(argv[1], approval);
        bool unbounded_refused = false;
        try { (void)PreparedStreamSupervisor::prepare(pinned, Clock::time_point::max()); }
        catch (const std::invalid_argument&) { unbounded_refused = true; }
        check(unbounded_refused, "reviewed stream accepted an unbounded request");
        proof(pinned, PreparedMuxImage::pin(argv[1], approval));
        std::cout << "authenticated bounded outbound streaming passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
