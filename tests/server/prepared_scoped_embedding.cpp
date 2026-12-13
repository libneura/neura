// Standalone private embedding proof. No diagnostic child, relay or App
// provider implementations are linked from test headers or other tests.
#include "server/prepared_scoped_supervisor.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <iostream>
#include <thread>

namespace {
using namespace neura;
using namespace server;
using namespace std::chrono_literals;
using Process = worker::PreparedMuxProcess;
using Supervisor = PreparedScopedSupervisor;
using Clock = Supervisor::Clock;

void check(bool ok, const char* problem) {
    if (!ok) throw std::runtime_error(problem);
}

class OwnerWriter final : public http::ResponseWriter {
public:
    http::StreamStatus start(int status, const std::vector<http::Header>&,
                             std::optional<std::uint64_t> length) override {
        check_owner();
        check(!code && length && *length <= 512, "invalid or duplicate embedded response start");
        code = status;
        remaining = *length;
        return http::StreamStatus::Ready;
    }

    http::StreamStatus write(std::string_view bytes) override {
        check_owner();
        check(code && !finished && bytes.size() <= remaining, "embedded response exceeded its frame");
        body.append(bytes);
        remaining -= bytes.size();
        return http::StreamStatus::Ready;
    }

    http::StreamStatus finish() override {
        check_owner();
        check(code && !finished && !remaining, "embedded response did not finish exactly once");
        finished = true;
        return http::StreamStatus::Ready;
    }

    bool started() const override { return code != 0; }
    void on_cancel(std::function<void()> handler) override {
        check_owner();
        cancel = std::move(handler);
    }

    int code = 0;
    std::string body;
    std::function<void()> cancel;
    bool finished = false;

private:
    void check_owner() const {
        check(std::this_thread::get_id() == owner_, "worker reactor entered caller's HTTP writer");
    }

    const std::thread::id owner_ = std::this_thread::get_id();
    std::uint64_t remaining = 0;
};

std::pair<int, std::string> serve(const Supervisor& worker, std::string path) {
    OwnerWriter writer;
    http::RequestHead head;
    head.method = "GET";
    head.target = std::move(path);
    head.headers.push_back({"host", "localhost"});
    worker.serve_loopback(head, writer, "127.0.0.1", Clock::now() + 2s);
    check(writer.finished && !writer.cancel, "embedding leaked its responder callback or failed to finish");
    return {writer.code, std::move(writer.body)};
}

worker::ImageDigest digest(const char* image) {
    std::ifstream source(image, std::ios::binary);
    check(static_cast<bool>(source), "missing embedded SDK App");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(source), {}};
    check(!bytes.empty() && bytes.size() <= 1u << 20, "invalid embedded test image size");
    util::Sha256 sha;
    sha.update(bytes);
    return sha.finish();
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == Process::command &&
            std::string_view(argv[5]) == Process::reviewed_scoped_role) {
            bool serial_refused = false;
            try { (void)worker::run_prepared_mux_worker(argc, argv); }
            catch (const std::invalid_argument&) { serial_refused = true; }
            check(serial_refused, "installed serial entry accepted actual authenticated reviewed child arguments");
            return run_prepared_scoped_supervisor_child(argc, argv);
        }
        check(argc == 2 && argv[1][0] != '-', "expected an approved reviewed SDK App image");
        if (!Process::spawn_supported()) return 77;
        const auto pin = digest(argv[1]);
        auto wrong = pin;
        wrong.front() ^= 1;
        bool refused = false;
        try { (void)worker::PreparedMuxImage::pin(argv[1], wrong); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused, "embedding accepted a mismatched App image pin");

        const auto app = worker::PreparedMuxImage::pin(argv[1], pin);
        auto supervisor = Supervisor::prepare(app, {.ingress_slots = 2});
        check(supervisor->ready(), "paired parent/child embedding did not authenticate and preflight");
        check(serve(*supervisor, "/?external-hold") == std::pair<int, std::string>{200, "reviewed:88:/?external-hold"} &&
              serve(*supervisor, "/?external-witness") == std::pair<int, std::string>{200, "reviewed:86:/?external-witness"},
              "closed reviewed child exposed a diagnostic provider or failed to persist its App heap");
        supervisor->begin_drain(Clock::now() + 1s);
        check(!supervisor->ready() && serve(*supervisor, "/?after-drain") == std::pair<int, std::string>{503, ""} &&
              supervisor->join() == Supervisor::Phase::Graceful,
              "paired embedding did not refuse new admission and reap its App cleanly");
        const auto final = supervisor->telemetry();
        check(final.accepted == 2 && final.released == 2 && !final.active && !final.awaiting_writer,
              "paired embedding leaked physical admission credits");
        std::cout << "standalone reviewed parent/child App embedding passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
