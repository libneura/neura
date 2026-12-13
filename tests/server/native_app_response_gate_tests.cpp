#include "server/native_app_response_fixture.hpp"
#include "nvr/format.hpp"

#include <chrono>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <thread>

namespace {
using namespace neura;
using namespace neura::server;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Outcome {
    bool retired = false;
    bool cancelled = false;
    std::optional<nvm::Event> terminal;
    std::shared_ptr<BodylessAppExchange> app;
    std::shared_ptr<NativeAppResponseGate::Owner> native_owner;
};

using Dispatch = RequestExecution::Dispatch;

std::shared_ptr<Dispatch> dispatcher(std::size_t capacity) {
    nvm::ResourceAmounts budget{};
    budget[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = capacity;
    return std::make_shared<Dispatch>(capacity, nvm::ResourceBudget(budget));
}

Dispatch::Id admit(const std::shared_ptr<Dispatch>& owner, const std::shared_ptr<const nvr::Image>& image,
                   const std::shared_ptr<NativeAppResponseGate>& gate, Outcome& outcome, std::string query) {
    nvm::ServerRequest request{};
    request.method = "GET";
    request.scheme = "http";
    request.target = "/?" + std::move(query);
    outcome.app = std::make_shared<BodylessAppExchange>(std::move(request), 1024, 512, false);
    outcome.native_owner = gate->owner();
    auto services = NativeAppResponseGate::providers(*image, outcome.app, gate, outcome.native_owner);
    auto execution = std::make_unique<RequestExecution>(image, std::span<const std::string>{}, std::move(services),
        RequestExecution::Limits{128, 200'000, 65'536},
        [&](std::optional<nvm::Event> terminal) {
            outcome.retired = true;
            outcome.cancelled = !terminal;
            outcome.terminal = std::move(terminal);
        });
    auto id = owner->admit(execution);
    check(static_cast<bool>(id), "fixture admission failed");
    return id;
}

void run_ready(const std::shared_ptr<Dispatch>& owner) {
    unsigned turns = 0;
    while (owner->run_one([&](RequestExecution& execution, auto ticket, bool cancelled) {
        return execution.step(ticket, cancelled, owner);
    })) check(++turns < 2000, "asynchronous App never parked or exited");
}

bool native_ready(const NativeAppResponseGate& gate, int timeout) {
    pollfd fd{gate.descriptor(), POLLIN, 0};
    const int status = ::poll(&fd, 1, timeout);
    check(status >= 0 && !(fd.revents & (POLLERR | POLLNVAL | POLLHUP)), "invalid native poll result");
    return (fd.revents & POLLIN) != 0;
}

void response(Outcome& outcome, const std::string& expected) {
    if (!outcome.retired || outcome.cancelled || !outcome.terminal ||
        outcome.terminal->kind != nvm::Event::Kind::Completed || outcome.terminal->status != 0) {
        std::string detail = "App did not exit normally for " + expected +
            " (retired=" + std::to_string(outcome.retired) + ", cancelled=" + std::to_string(outcome.cancelled);
        if (outcome.terminal) {
            const auto& event = *outcome.terminal;
            detail += ", kind=" + std::to_string(static_cast<unsigned>(event.kind)) +
                ", status=" + std::to_string(event.status);
            if (event.kind == nvm::Event::Kind::Trapped)
                detail += ", trap=" + std::string(nvm::describe(event.trap.kind)) + ": " + event.trap.detail;
        }
        throw std::runtime_error(detail + ")");
    }
    const auto response = outcome.app->take_response();
    check(response && response->status == 200 && response->body == expected, "wrong App response owner or body");
}

void verify_decoder() {
    using Gate = NativeAppResponseGate;
    const Gate::Frame value{0x0123456789abcdefULL, 0xfedcba9876543210ULL};
    auto data = Gate::encode(value);
    check(Gate::decode(data) == value, "native gate frame did not round trip");
    check(!Gate::decode(std::span(data).first(data.size() - 1)), "truncated frame decoded");
    data[3] = '0';
    check(!Gate::decode(data) && !Gate::decode(Gate::encode({0, value.sequence})), "invalid frame treated as live");
}

void cannot_admit_network_import(const std::shared_ptr<const nvr::Image>& image) {
    auto invalid = *image;
    check(!invalid.imports.empty(), "fixture App imports missing");
    auto import = invalid.imports.front();
    import.name = "neura.net.connect";
    import.interface_version = 2;
    invalid.imports.push_back(std::move(import));
    auto gate = std::make_shared<NativeAppResponseGate>(1);
    nvm::ServerRequest request{};
    request.method = "GET";
    request.scheme = "http";
    request.target = "/";
    auto app = std::make_shared<BodylessAppExchange>(std::move(request), 1024, 512, false);
    try {
        (void)NativeAppResponseGate::providers(invalid, app, gate, gate->owner());
        throw std::runtime_error("native fixture admitted an unsupported network import");
    } catch (const nvm::BindError&) {}
    const auto fd = gate->descriptor();
    const int flags = ::fcntl(fd, F_GETFD), mode = ::fcntl(fd, F_GETFL);
    check(flags >= 0 && mode >= 0 && (flags & FD_CLOEXEC) && (mode & O_NONBLOCK),
          "native provider socket may block or leak into exec");
    gate.reset();
    check(::fcntl(fd, F_GETFD) < 0 && errno == EBADF, "closed fixture retained private fd");
}

enum class InitialPublication { Concurrent, Alpha, Beta };

void independent_app_requests(const std::shared_ptr<const nvr::Image>& image, InitialPublication before) {
    auto owner = dispatcher(3);
    auto gate = std::make_shared<NativeAppResponseGate>(2);
    Outcome first, second, refused;
    if (before == InitialPublication::Beta) {
        static_cast<void>(admit(owner, image, gate, second, "beta"));
        run_ready(owner);
        check(!second.retired && gate->outstanding() == 1, "beta failed to publish before alpha");
        static_cast<void>(admit(owner, image, gate, first, "alpha"));
    } else {
        static_cast<void>(admit(owner, image, gate, first, "alpha"));
        if (before == InitialPublication::Alpha) {
            run_ready(owner);
            check(!first.retired && gate->outstanding() == 1, "alpha failed to publish before beta");
        }
        static_cast<void>(admit(owner, image, gate, second, "beta"));
    }
    run_ready(owner);
    static_cast<void>(admit(owner, image, gate, refused, "no-capacity"));
    run_ready(owner);
    check(gate->outstanding() == 2 && owner->active() == 2 && refused.retired && !refused.app->take_response(),
          "native gate capacity was not enforced at asynchronous admission");
    check(!first.retired && !second.retired && !first.app->take_response() && !second.app->take_response(),
          "application response published before native readiness");
    check(native_ready(*gate, 100), "local provider socket was not readable");
    const auto first_batch = gate->pump(1);
    check(first_batch.ready == 1 && first_batch.stale == 0 && native_ready(*gate, 0), "bounded batch lost readiness");
    // Pump does not invoke the original host provider or commit the reply.
    check(!first.app->take_response() && !second.app->take_response(), "native IO owner called App itself");
    run_ready(owner);
    // Request admission order is not the order in which independently
    // stepped Apps reach respond(). A query-specific branch or a different
    // amount of work can swap their publication order. One native packet
    // must settle exactly its own execution and never wake the other.
    check(first.retired != second.retired, "one native packet must finish exactly one App");
    check((before != InitialPublication::Alpha || first.retired) &&
          (before != InitialPublication::Beta || second.retired), "known first publication reached the wrong execution");
    auto& finished = first.retired ? first : second;
    auto& pending = first.retired ? second : first;
    const auto finished_body = first.retired ? "/alpha" : "/beta";
    const auto pending_body = first.retired ? "/beta" : "/alpha";
    response(finished, finished_body);
    check(!pending.app->take_response(), "native hint published to the other App with the same sequence");
    const auto second_batch = gate->pump(1);
    check(second_batch.ready == 1 && second_batch.stale == 0, "second native packet was lost");
    run_ready(owner);
    response(pending, pending_body);
    check(!finished.app->take_response(), "finished App published twice");
    check(!native_ready(*gate, 0) && gate->outstanding() == 0 && owner->active() == 0, "native resources retained");
}

void cancelled_signal_cannot_resume_replacement(const std::shared_ptr<const nvr::Image>& image, bool latched) {
    auto owner = dispatcher(1);
    auto gate = std::make_shared<NativeAppResponseGate>(1);
    Outcome stale, fresh;
    auto id = admit(owner, image, gate, stale, "expired");
    run_ready(owner);
    check(gate->outstanding() == 1 && owner->active() == 1 && native_ready(*gate, 100),
          "request didn't park on its native gate");
    // Our isolated owner clock supplies the deadline. The gate itself is
    // not allowed to add a virtual timer to RequestExecution.
    if (latched) check(gate->pump(1).ready == 1, "could not latch readiness before expiry");
    const auto due = Clock::now() + 1ms;
    std::this_thread::sleep_until(due);
    gate->revoke(*stale.native_owner);
    check(Clock::now() >= due && owner->cancel(id), "could not cancel timed out App");
    run_ready(owner);
    check(stale.retired && stale.cancelled && !stale.app->take_response() && gate->outstanding() == 0,
          "expired request committed response or retained native slot");
    static_cast<void>(admit(owner, image, gate, fresh, "fresh"));
    run_ready(owner);
    if (!latched) {
        check(gate->pump(1).stale == 1 && !fresh.retired && !fresh.app->take_response(), "late native frame resumed reused slot");
        run_ready(owner);
        check(!fresh.retired && owner->active() == 1, "stale notification reached fresh dispatcher turn");
    }
    check(gate->pump(1).ready == 1, "new generation not routed");
    run_ready(owner);
    response(fresh, "/fresh");
    check(gate->outstanding() == 0 && owner->active() == 0, "native cleanup did not converge");
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "pass compiled mux-bodyless-app.nvr");
        // Prepare immutable bytes in a single-threaded fixture parent. The
        // test-only child launches no listener, uses no inherited provider
        // descriptor, and opens its local AF_UNIX readiness pair after fork.
        std::ifstream file(argv[1], std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();
        check(!bytes.empty(), "prepared App bytes missing");
        const auto pid = ::fork();
        check(pid >= 0, "test worker fork failed");
        if (pid == 0) {
            try {
                check(::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0, "fixture no_new_privs failed");
                verify_decoder();
                auto image = std::make_shared<const nvr::Image>(nvr::load(bytes));
                cannot_admit_network_import(image);
                independent_app_requests(image, InitialPublication::Concurrent);
                independent_app_requests(image, InitialPublication::Alpha);
                independent_app_requests(image, InitialPublication::Beta);
                cancelled_signal_cannot_resume_replacement(image, false);
                cancelled_signal_cannot_resume_replacement(image, true);
                ::_exit(0);
            } catch (const std::exception& error) {
                std::cerr << error.what() << '\n';
                ::_exit(1);
            }
        }
        int status = 0;
        const auto deadline = Clock::now() + 5s;
        for (;;) {
            const auto child = ::waitpid(pid, &status, WNOHANG);
            if (child == pid) break;
            if (child < 0 && errno == EINTR) continue;
            check(child >= 0, "wait for native gate child failed");
            if (Clock::now() >= deadline) {
                (void)::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                throw std::runtime_error("native App gate child timed out");
            }
            std::this_thread::sleep_for(1ms);
        }
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "native App gate child failed");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
