#include "nvm/stepped_host_reactor.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace neura::nvm;
using Reactor = SteppedHostReactor;
using Publish = ReactorWakeup::Publish;
using neura::nvr::Image;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Descriptor {
    explicit Descriptor(int fd) : fd(fd) { check(fd >= 0, "descriptor unavailable"); }
    ~Descriptor() { ::close(fd); }
    Descriptor(const Descriptor&) = delete;
    int fd;
};

struct Connection {
    static Connection local() {
        Descriptor server(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        auto len = static_cast<socklen_t>(sizeof address);
        check(::bind(server.fd, reinterpret_cast<sockaddr*>(&address), len) == 0 &&
              ::getsockname(server.fd, reinterpret_cast<sockaddr*>(&address), &len) == 0 &&
              ::listen(server.fd, 1) == 0, "localhost listener failed");
        auto peer = std::make_shared<Descriptor>(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        check(::connect(peer->fd, reinterpret_cast<sockaddr*>(&address), len) == 0, "localhost connect failed");
        return {std::make_shared<Descriptor>(::accept4(server.fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK)),
                std::move(peer)};
    }
    std::shared_ptr<Descriptor> socket, peer;
};

HostCompletion success(std::uint64_t bits) { return HostCompletion::ok(HostValue{bits, {}}); }
HostCompletion fail(std::uint32_t code) { return HostCompletion::failed(HostValue{code, {}}); }

std::vector<std::uint8_t> modes(const Image& image) {
    // The fixture's only active import is neura.net.connect (version 2).
    std::vector<std::uint8_t> modes;
    for (const auto& import : image.imports)
        modes.push_back(import.name == "neura.net.connect" && import.interface_version == 2 ? 2 : 0);
    return modes;
}

struct Run {
    Run(Reactor& reactor, const Image& image, std::string milliseconds)
        : scope(reactor.open_scope()), host_modes(modes(image)), arguments{std::move(milliseconds)},
          exec(image, arguments, limits(host_modes)), reactor(reactor), image(image) {}
    static RunLimits limits(const std::vector<std::uint8_t>& host_modes) {
        RunLimits limits;
        limits.host_modes = &host_modes;
        return limits;
    }

    std::shared_ptr<Reactor::Scope> scope;
    std::vector<std::uint8_t> host_modes;
    std::array<std::string, 1> arguments;
    Execution exec;
    Reactor& reactor;
    const Image& image;
    std::array<std::uint64_t, 4> sequence{}, generation{};
    std::array<std::optional<Connection>, 4> tcp;
    std::optional<Reactor::Wake> wake;
    std::vector<std::uint64_t> delivered;
    unsigned attempts = 0;

    void step_until_wait(std::optional<std::int64_t> deadline) {
        for (unsigned i = 0; i < 100; ++i) {
            auto event = exec.advance();
            if (event.kind == Event::Kind::Waiting) {
                check(generation[1] && generation[2] && generation[3] && event.timer, "fixture waiting too early");
                reactor.set_scheduler_timer(*scope, event.deadline);
                return;
            }
            if (event.kind == Event::Kind::Poll) continue;
            if (event.kind == Event::Kind::HostRequest && !event.overlapping &&
                image.imports.at(event.request.import).name == "neura.clock.monotonic") {
                exec.complete(success(static_cast<std::uint64_t>(scope->now())));
                continue;
            }
            check(event.kind == Event::Kind::HostRequest && event.overlapping && event.request.arguments.size() == 3,
                  "unexpected fixture event before parking");
            const auto logical = event.request.arguments[1].bits;
            check(logical > 0 && logical < sequence.size() && !generation[logical], "duplicate fixture request");
            sequence[logical] = event.request.sequence;
            PendingOperation op;
            if (logical == 2) {
                op.wait_source = ExternalWait{std::make_shared<ExternalSignal>()};
                op.attempt = [&](bool cancelled) -> std::optional<HostCompletion> {
                    check(!cancelled, "fixture cancelled a ready external completion");
                    ++attempts;
                    return success(2);
                };
            } else {
                tcp[logical] = Connection::local();
                auto owned = tcp[logical]->socket;
                op.wait_source = PosixWait{{owned->fd, PosixWait::Events::Read}, {}, owned};
                op.attempt = [owned, this, logical](bool cancelled) -> std::optional<HostCompletion> {
                    if (cancelled) return fail(host_error::cancelled);
                    ++attempts;
                    char byte;
                    const auto got = ::recv(owned->fd, &byte, 1, 0);
                    if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return std::nullopt;
                    check(got == 1 && byte == 'r', "wrong localhost payload");
                    return success(logical);
                };
                if (logical == 3 && deadline) {
                    op.deadline = *deadline;
                    op.expire_without_attempt = true;
                    op.expire = [] { return fail(host_error::timed_out); };
                }
            }
            scope->pending().add(event.request.sequence, std::move(op), true);
            auto registered = reactor.attach(*scope, event.request.sequence);
            check(registered.has_value(), "failed to register fixture watch");
            generation[logical] = registered->generation;
            if (logical == 2) {
                wake = std::move(registered->wake);
                check(wake.has_value(), "external watch missing");
            }
        }
        throw std::runtime_error("fixture did not park");
    }

    void apply(Reactor::Answer& answer) {
        check(answer.scope == scope->id(), "wrong run received completion");
        delivered.push_back(answer.done.sequence);
        exec.deliver(answer.done.sequence, answer.done.completion);
    }

    void process_cancel_event() {
        for (unsigned i = 0; i < 100; ++i) {
            auto event = exec.advance();
            if (event.kind == Event::Kind::Poll) continue;
            check(event.kind == Event::Kind::Cancel && event.sequence == sequence[3],
                  "scope timer did not cancel its remaining host request");
            reactor.cancel(generation[3]);
            return;
        }
        throw std::runtime_error("cancellation event never arrived");
    }

    void complete() {
        for (unsigned i = 0; i < 100; ++i) {
            auto event = exec.advance();
            if (event.kind == Event::Kind::Poll) continue;
            check(event.kind == Event::Kind::Completed && event.status == 0 && scope->pending().empty(),
                  "compiled fixture did not complete");
            return;
        }
        throw std::runtime_error("fixture never finished");
    }
};

void compiled_instances(const Image& image) {
    Reactor reactor(16);
    Run first(reactor, image, "5000"), second(reactor, image, "150");
    // Try simultaneous readiness in the fixture; the remaining operation
    // has ample time to wait while both scopes reach the scheduling point.
    const auto deadline = first.scope->now() + 500'000'000;
    first.step_until_wait(deadline);
    second.step_until_wait(std::nullopt);
    check(first.sequence == second.sequence && first.sequence[1] < first.sequence[2], "fixture sequence assignment");
    std::jthread producer([&] {
        static_cast<void>(second.wake->notify());
        static_cast<void>(first.wake->notify());
    });
    producer.join();
    for (auto* run : {&second, &first})
        check(::write(run->tcp[1]->peer->fd, "r", 1) == 1, "failed to send localhost data");
    auto turn = reactor.poll_turn();
    check(turn.answers.size() == 4 && turn.reattach.empty(), "missing or extra mixed readiness");
    for (std::size_t i = 0; i < turn.answers.size(); ++i) {
        auto& run = i < 2 ? first : second;
        auto& answer = turn.answers[i];
        check(answer.done.sequence == run.sequence[1 + i % 2] && answer.done.completion.success &&
              answer.done.completion.value.bits == 1 + i % 2, "reference request sequence order changed");
        run.apply(answer);
    }
    check(first.attempts == 2 && second.attempts == 2, "unrelated idle wait was attempted");
    auto timer = reactor.poll_turn(1000);
    check(timer.answers.empty() && timer.scheduler_timers == std::vector<std::uint64_t>{second.scope->id()},
          "scheduler timer woke wrong execution");
    check(second.exec.advance_clock(timer.now) == 1, "real executor did not expire its scope timer");
    second.process_cancel_event();
    auto cancelled = reactor.poll_turn();
    check(cancelled.answers.size() == 1 && cancelled.answers[0].done.cancelled &&
          cancelled.answers[0].done.completion.value.bits == host_error::cancelled,
          "cancelled host request did not wake prompt completion");
    second.apply(cancelled.answers[0]);

    auto expired = reactor.poll_turn(1000);
    check(expired.answers.size() == 1 && expired.now >= deadline && expired.answers[0].done.completion.value.bits ==
          host_error::timed_out && first.attempts == 2, "native deadline failed");
    first.apply(expired.answers[0]);
    first.complete();
    second.complete();
    reactor.close_scope(*first.scope);
    reactor.close_scope(*second.scope);
    check(second.wake->notify() == Publish::Retired && reactor.poll_turn().answers.empty(),
          "late completed producer woke a retired scope");
}

void fd_reuse_and_reject() {
    Reactor reactor(2);
    auto run = reactor.open_scope();
    auto original = Connection::local();
    auto op = [&](const std::shared_ptr<Descriptor>& owned, bool retain) {
        PendingOperation wait;
        PosixWait source{{owned->fd, PosixWait::Events::Read}};
        if (retain) source.descriptor_lease = owned;
        wait.wait_source = source;
        wait.attempt = [owned](bool cancelled) {
            if (cancelled) return fail(host_error::cancelled);
            char byte;
            check(::recv(owned->fd, &byte, 1, 0) == 1 && byte == 'x', "stale readiness reached reused descriptor");
            return success(1);
        };
        return wait;
    };
    run->pending().add(1, op(original.socket, false), true);
    check(!reactor.attach(*run, 1), "unleased descriptor enrolled");
    run->pending().cancel(1);
    static_cast<void>(run->pending().poll());
    run->pending().add(1, op(original.socket, true), true);
    const auto owners = original.socket.use_count();
    check(run->pending().poll().empty() && original.socket.use_count() == owners,
          "pre-attach check acquired a second persistent descriptor owner");
    const auto previous = reactor.attach(*run, 1);
    check(previous.has_value(), "leased descriptor refused");
    check(::write(original.peer->fd, "x", 1) == 1, "set old readiness");
    auto replacement = Connection::local();
    const auto old_fd = original.socket->fd;
    // Retire with unread native data, close the scope, and reuse the public
    // descriptor number while the old file still has a second owner.
    const Descriptor alias(::dup(old_fd));
    reactor.close_scope(*run);
    original.socket.reset();
    run.reset();
    check(::dup2(replacement.socket->fd, old_fd) == old_fd, "explicit descriptor reuse failed");
    auto reused = std::make_shared<Descriptor>(old_fd);
    auto next = reactor.open_scope();
    next->pending().add(1, op(reused, true), true);
    const auto registered = reactor.attach(*next, 1);
    check(registered && registered->generation != previous->generation && reactor.poll_turn().answers.empty(),
          "old native event delivered after descriptor reuse");
    check(::write(replacement.peer->fd, "x", 1) == 1 && reactor.poll_turn().answers.size() == 1,
          "replacement native descriptor did not wake");
}
} // namespace

int main(int argc, const char** argv) {
    try {
        check(argc == 2, "pass compiled stepped-host.nvr");
        std::ifstream file(argv[1], std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        compiled_instances(neura::nvr::load(bytes));
        fd_reuse_and_reject();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
