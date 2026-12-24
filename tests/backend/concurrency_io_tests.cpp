// Overlapping host requests and concurrent record and replay
// (docs/lang/Concurrency.md sections 10.4, 11, and 15). Every provider here
// is a fake the test controls: no real clock, socket, or file is used, so the
// order of completions, cancellations, and clock readings is exact. The last
// test is the exception: it drives the standard net providers over real
// loopback sockets.
//
// The scenarios are compiled from tests/backend/concurrency-io/scenarios.nra,
// which uses the library's own net bindings. The fakes serve them as follows:
// `neura.net.connect` (version 2, overlapping, cancellable) hands out socket
// number `port` and is ready at once; `neura.net.read` (version 2) of socket N
// is pending until N is released and then returns 10 * N bytes; closing socket
// N (`neura.net.close`, synchronous) releases it. Socket 0 is released from the
// start.

#include "fixtures.hpp"
#include "decompiler/assembly.hpp"
#include "jit/tier3_native.hpp"
#include "nvm/driver.hpp"
#include "nvm/providers.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/names.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>

#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

using nvm::HostCompletion;
using nvm::HostRequest;
using nvm::HostType;
using nvm::HostValue;
using nvm::PendingOperation;
using nvr::TypeKind;

namespace host_error = nvm::host_error;

HostValue scalar(std::uint64_t bits) { return HostValue{bits, {}, {}}; }
HostValue bytes_of(std::size_t count) { return HostValue{0, std::string(count, 'x'), {}}; }

template <class T>
std::string joined(const std::vector<T>& items) {
    std::string text;
    for (const auto& item : items) text += (text.empty() ? "" : ",") + std::to_string(item);
    return text;
}

HostType byte_list() { return HostType(TypeKind::List, std::vector<HostType>{HostType(TypeKind::Unsigned, 8)}); }

nvm::HostSignature make_signature(std::string name, std::uint32_t version, std::vector<HostType> parameters,
                             HostType success) {
    return {std::move(name), version, std::move(parameters), std::move(success), HostType(TypeKind::Unsigned, 32)};
}

// What the fake providers did, shared by all of them.
struct State {
    std::set<std::int64_t> released{0};
    // Reads that completed or were cancelled, by socket, in order.
    std::vector<std::int64_t> completed;
    std::vector<std::int64_t> cancelled;
    // Every socket the program closed, in order.
    std::vector<std::int64_t> closed;
    // How many times a pending read was asked to cancel.
    std::size_t cancel_attempts = 0;
    std::size_t connect_begins = 0;
    std::size_t read_begins = 0;
    std::size_t exit_begins = 0;
    bool reads_cancellable = true;
    // Background work shared by the fakes (HostService::background), or none.
    nvm::BackgroundWork* background = nullptr;
    // A started read that finishes later answers with a number where its
    // bytes belong (a provider answering in the wrong representation).
    bool reads_answer_a_number = false;
};

class FakeConnect final : public nvm::HostService {
public:
    explicit FakeConnect(State& state)
        : state_(state), signature_(make_signature("neura.net.connect", 2,
                                              {HostType(TypeKind::Text), HostType(TypeKind::Signed, 32),
                                               HostType(TypeKind::Signed, 64)},
                                              HostType(TypeKind::Signed, 64))) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest& request) override {
        // Port 13 refuses the connection.
        if (request.arguments.at(1).bits == 13) return HostCompletion::failed(scalar(host_error::connection_refused));
        return HostCompletion::ok(scalar(request.arguments.at(1).bits));
    }
    bool overlapping() const override { return true; }
    bool cancellable() const override { return true; }
    std::variant<HostCompletion, PendingOperation> begin(const HostRequest& request) override {
        ++state_.connect_begins;
        return invoke(request);
    }

private:
    State& state_;
    nvm::HostSignature signature_;
};

class FakeRead final : public nvm::HostService {
public:
    explicit FakeRead(State& state)
        : state_(state), signature_(make_signature("neura.net.read", 2,
                                              {HostType(TypeKind::Signed, 64), HostType(TypeKind::Signed, 32),
                                               HostType(TypeKind::Signed, 64)},
                                              byte_list())) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest& request) override {
        return HostCompletion::ok(bytes_of(static_cast<std::size_t>(request.arguments.at(0).bits) * 10));
    }
    bool overlapping() const override { return true; }
    bool cancellable() const override { return state_.reads_cancellable; }
    std::variant<HostCompletion, PendingOperation> begin(const HostRequest& request) override {
        ++state_.read_begins;
        const auto socket = static_cast<std::int64_t>(request.arguments.at(0).bits);
        if (state_.released.contains(socket)) {
            state_.completed.push_back(socket);
            return invoke(request);
        }
        PendingOperation operation;
        operation.attempt = [this, socket, request](bool cancelled) -> std::optional<HostCompletion> {
            if (state_.released.contains(socket)) {
                state_.completed.push_back(socket);
                if (state_.reads_answer_a_number) return HostCompletion::ok(scalar(5));
                return invoke(request);
            }
            if (cancelled) {
                ++state_.cancel_attempts;
                state_.cancelled.push_back(socket);
                return HostCompletion::failed(scalar(host_error::cancelled));
            }
            return std::nullopt;
        };
        return operation;
    }

private:
    State& state_;
    nvm::HostSignature signature_;
};

// Synchronous: closing a socket releases it.
class FakeClose final : public nvm::HostService {
public:
    explicit FakeClose(State& state)
        : state_(state), signature_(make_signature("neura.net.close", 1, {HostType(TypeKind::Signed, 64)},
                                              HostType(TypeKind::Void))) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::BackgroundWork* background() const override { return state_.background; }
    HostCompletion invoke(const HostRequest& request) override {
        const auto socket = static_cast<std::int64_t>(request.arguments.at(0).bits);
        state_.released.insert(socket);
        state_.closed.push_back(socket);
        // Socket 66 is released but reports that the connection was reset.
        if (socket == 66) return HostCompletion::failed(scalar(host_error::connection_reset));
        return HostCompletion::ok();
    }

private:
    State& state_;
    nvm::HostSignature signature_;
};

// The clock usually moves only when the driver would otherwise sleep. A
// busy task can instead see a fixed advance on each scheduler clock read.
class FakeClock final : public nvm::TaskClock {
public:
    std::int64_t now() override { return time += increment_ns; }
    void wait_until(std::int64_t deadline) override { time = std::max(time, deadline); }
    bool virtual_time() const override { return true; }
    std::int64_t time = 1'000'000;
    std::int64_t increment_ns = 0;
};

class FakeMonotonic final : public nvm::HostService {
public:
    explicit FakeMonotonic(FakeClock& clock)
        : clock_(clock), signature_(make_signature("neura.clock.monotonic", 1, {}, HostType(TypeKind::Signed, 64))) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest&) override {
        return HostCompletion::ok(scalar(static_cast<std::uint64_t>(clock_.time)));
    }

private:
    FakeClock& clock_;
    nvm::HostSignature signature_;
};

// neura.process.exit as an overlapping service: the exit takes effect when
// socket 99 is released.
class FakeExit final : public nvm::HostService {
public:
    explicit FakeExit(State& state)
        : state_(state), signature_(make_signature("neura.process.exit", 1, {HostType(TypeKind::Signed, 32)},
                                              HostType(TypeKind::Void))) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest& request) override {
        return HostCompletion::terminate(static_cast<std::int32_t>(request.arguments.at(0).bits));
    }
    bool overlapping() const override { return true; }
    std::variant<HostCompletion, PendingOperation> begin(const HostRequest& request) override {
        ++state_.exit_begins;
        PendingOperation operation;
        operation.attempt = [this, request](bool) -> std::optional<HostCompletion> {
            if (state_.released.contains(99)) return invoke(request);
            return std::nullopt;
        };
        return operation;
    }

private:
    State& state_;
    nvm::HostSignature signature_;
};

// Everything a scenario's providers need, bound to an image on demand.
struct World {
    State state;
    FakeClock clock;
    CapturingConsole console;
    FakeConnect connect{state};
    FakeRead read{state};
    FakeClose close{state};
    FakeMonotonic monotonic{clock};
    FakeExit exit{state};
    nvm::HostRegistry registry;

    World() {
        registry.add(console);
        registry.add(connect);
        registry.add(read);
        registry.add(close);
        registry.add(monotonic);
        registry.add(exit);
    }
    nvm::Bindings bind(const nvr::Image& image) { return nvm::bind(image, registry); }
};

const nvr::Image& scenarios(const Environment& environment) {
    static const nvr::Image image =
        build_program({environment.source_dir / "tests" / "backend" / "concurrency-io" / "scenarios.nra"});
    return image;
}

// Counts the scheduler's view of each overlapping request and completion.
struct Observer final : nvm::TaskObserver {
    void event(const nvm::TaskEvent& event) override {
        if (event.kind == nvm::TaskEvent::Kind::HostRequest) names[event.other] = event.detail;
        if (event.kind == nvm::TaskEvent::Kind::HostCompletion) {
            delivered.push_back(event.other);
            ++answers[event.other];
        }
        if (event.kind == nvm::TaskEvent::Kind::Cancel) ++scope_cancels;
    }
    // The service of each request, by sequence number (synchronous requests
    // included), the overlapping ones in the order they were answered, and how
    // many answers each got.
    std::map<std::uint64_t, std::string> names;
    std::vector<std::uint64_t> delivered;
    std::map<std::uint64_t, int> answers;
    // Scopes whose cancellation was requested (not requests sent to providers).
    int scope_cancels = 0;
};

struct Run {
    nvm::RunResult result;
    std::string output;
    std::vector<std::uint64_t> schedule;
};

Run run_scenario(World& world, const nvr::Image& image, const std::string& scenario, nvm::RunLimits limits = {},
                 Observer* observer = nullptr) {
    Run run;
    limits.schedule = &run.schedule;
    limits.observer = observer;
    const auto bindings = world.bind(image);
    run.result = nvm::run(image, bindings, std::vector<std::string>{scenario}, limits, &world.clock);
    run.output = world.console.output();
    return run;
}

// Every answer arrived exactly once.
void check_one_answer_each(const Observer& observer) {
    for (const auto& [sequence, count] : observer.answers) {
        check_equal(count, 1, "request " + std::to_string(sequence) + " was answered once");
    }
}

} // namespace

NEURA_TEST(concurrency, overlapping_completions_arrive_in_provider_order_while_other_tasks_run) {
    World world;
    Observer observer;
    const auto run = run_scenario(world, scenarios(environment), "order", {}, &observer);
    check(run.result.completed && run.result.status == 0, "the scenario completes");
    // Task 2 waits on socket 1 and task 3 on socket 2; the releaser frees 2
    // first. The completions come in the order the provider reported them,
    // and the releaser ran while both waited.
    check_equal(run.output, std::string("release 2\nwait 2 -> 20\nrelease 1\nwait 1 -> 10\n"), "output order");
    check_equal(joined(world.state.completed), std::string("2,1"), "reads finish in provider order");
    // The two reads were requested in the order socket 1, socket 2 and
    // delivered the other way round.
    std::vector<std::uint64_t> reads;
    for (const auto& [sequence, name] : observer.names) {
        if (name == "neura.net.read") reads.push_back(sequence);
    }
    check_equal(reads.size(), std::size_t{2}, "two reads");
    const auto position = [&](std::uint64_t sequence) {
        return std::find(observer.delivered.begin(), observer.delivered.end(), sequence) - observer.delivered.begin();
    };
    check(position(reads[1]) < position(reads[0]), "the later request is delivered first");
    check_one_answer_each(observer);
    // Every overlapping request was answered.
    for (const auto& [sequence, name] : observer.names) {
        if (name != "neura.console.write_line" && name != "neura.net.close") {
            check_equal(observer.answers.count(sequence), std::size_t{1},
                        "an answer for request " + std::to_string(sequence));
        }
    }
    check_equal(run.result.peak_pending_requests >= 2, true, "two requests were pending together");
}

NEURA_TEST(concurrency, a_busy_task_does_not_starve_a_ready_completion) {
    {
        World world;
        const auto run = run_scenario(world, scenarios(environment), "starve");
        check_equal(run.output, std::string("wait 0 -> 0\nbusy done 12497500\n"),
                    "a poll at each quantum delivers the completion while the busy task still runs");
    }
    {
        // With a quantum no loop reaches, the busy task never gives way: the
        // completion waits for the next scheduling decision, which is the end
        // of the loop. This is the contrast that shows the poll did the work.
        World world;
        nvm::RunLimits limits;
        limits.task_quantum = 1'000'000;
        const auto run = run_scenario(world, scenarios(environment), "starve", limits);
        check_equal(run.output, std::string("busy done 12497500\nwait 0 -> 0\n"), "no quantum, no poll");
    }
}

NEURA_TEST(concurrency, the_pending_request_limit_traps_before_the_request_reaches_the_provider) {
    World world;
    nvm::RunLimits limits;
    limits.max_pending_requests = 2;
    const auto run = run_scenario(world, scenarios(environment), "limit", limits);
    check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::RequestLimit, "the limit traps");
    check_equal(nvm::exit_status(run.result.trap), 137, "exit status");
    // Each task connects, which is answered at the next scheduling point,
    // and then reads. Tasks 1 and 2 are waiting on reads when task 3 asks for
    // its read, the third pending request, which is never begun.
    check_equal(world.state.connect_begins, std::size_t{3}, "all three connects were started");
    check_equal(world.state.read_begins, std::size_t{2}, "the third read never reached the provider");
    check(run.output.empty(), "nothing was printed before the trap");
    check_equal(run.result.peak_pending_requests, std::uint64_t{2}, "the peak stays at the limit");
}

NEURA_TEST(concurrency, cancellation_racing_completion_in_both_orders) {
    // The read finished before the cancel request was processed: the
    // operation reports success and its effect stays.
    {
        World world;
        Observer observer;
        const auto run = run_scenario(world, scenarios(environment), "completion-first", {}, &observer);
        check_equal(run.output, std::string("wait 7 -> 70\n"), "the completion wins");
        check_equal(joined(world.state.completed), std::string("7"), "the effect stays");
        check(world.state.cancelled.empty(), "the provider was not asked to cancel a finished read");
        check_equal(world.state.cancel_attempts, std::size_t{0}, "no cancelling attempt");
        check_equal(observer.scope_cancels, 1, "the scope was cancelled");
        check_one_answer_each(observer);
    }
    // The cancel request came first: error 15, and a later release changes
    // nothing.
    {
        World world;
        Observer observer;
        const auto run = run_scenario(world, scenarios(environment), "cancel-first", {}, &observer);
        check_equal(run.output, std::string("wait 7 failed: Cancelled: stream read failed (fake:7)\n"),
                    "the cancellation wins");
        check_equal(joined(world.state.cancelled), std::string("7"), "the provider cancelled the read");
        check(world.state.completed.empty(), "the late release completes nothing");
        check(world.state.released.contains(7), "the release happened after the cancellation");
        check_one_answer_each(observer);
    }
    // A service that cannot be cancelled is never asked to, and its request
    // runs to its own end.
    {
        World world;
        world.state.reads_cancellable = false;
        Observer observer;
        const auto run = run_scenario(world, scenarios(environment), "cancel-first", {}, &observer);
        check_equal(run.output, std::string("wait 7 -> 70\n"), "the request finishes");
        check_equal(world.state.cancel_attempts, std::size_t{0}, "never cancelled");
        check_equal(observer.scope_cancels, 1, "the scope was cancelled all the same");
        check_one_answer_each(observer);
    }
}

NEURA_TEST(concurrency, with_connection_reports_both_failures_and_closes_exactly_once) {
    World world;
    const auto run = run_scenario(world, scenarios(environment), "with-connection");
    check(run.result.completed && run.result.status == 0, "the scenario completes");
    check_equal(
        run.output,
        std::string("ok body, close fails: Err ConnectionReset: stream close failed (fake:66)\n"
                    "err body, close fails: Err close failed after the body failed: ConnectionReset: stream close "
                    "failed (fake:66): the body failed\n"
                    "ok body, close works: Ok 6\n"
                    "err body, close works: Err the body failed\n"
                    "open fails: Err ConnectionRefused: connect failed (fake:13)\n"),
        "a body Ok with a failed close returns the close error; a body Err with a failed close returns a "
        "Context whose cause is the body's error; an open error skips the body");
    // Each opened stream was closed once; the failed open closed nothing.
    check_equal(joined(world.state.closed), std::string("66,66,7,7"), "every opened stream is closed exactly once");
}

NEURA_TEST(concurrency, an_overlapping_completion_can_end_the_process) {
    World world;
    const auto run = run_scenario(world, scenarios(environment), "exit");
    check(run.result.completed && run.result.status == 7, "the exit status of the delivered completion");
    check_equal(run.output, std::string("finisher runs\n"), "nothing runs after the exit is delivered");
    check_equal(world.state.exit_begins, std::size_t{1}, "the exit was started once");
}

NEURA_TEST(concurrency, a_run_waiting_on_a_request_is_not_a_deadlock) {
    const auto& image = scenarios(environment);
    World world;
    const auto bindings = world.bind(image);
    const auto modes = nvm::host_modes_for(image, bindings);
    nvm::RunLimits limits;
    limits.host_modes = &modes;
    nvm::Execution execution(image, std::vector<std::string>{"pending"}, limits);
    // Drive by hand: answer everything except the overlapping requests.
    std::vector<std::uint64_t> pending;
    int waits = 0;
    for (;;) {
        const auto event = execution.advance();
        if (event.kind == nvm::Event::Kind::HostRequest) {
            if (event.overlapping) {
                pending.push_back(event.request.sequence);
            } else {
                execution.complete(bindings.services.at(event.request.import)->invoke(event.request));
            }
            continue;
        }
        if (event.kind == nvm::Event::Kind::Waiting) {
            ++waits;
            check(!event.timer, "no timer is armed");
            check(!pending.empty(), "the run waits because a request is pending");
            // The first request is the connect, the second the read.
            const auto sequence = pending.front();
            pending.erase(pending.begin());
            execution.deliver(sequence, waits == 1 ? HostCompletion::ok(scalar(5)) : HostCompletion::ok(bytes_of(50)));
            continue;
        }
        check(event.kind == nvm::Event::Kind::Completed, "the run completes, it does not deadlock");
        break;
    }
    check_equal(waits, 2, "the run waited once for each of the two requests");
    check_equal(world.console.output(), std::string("got 50\n"), "the value arrived through the channel");

    // With nothing pending, the same kind of wait is a deadlock.
    World stuck;
    const auto run = run_scenario(stuck, image, "deadlock");
    check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::Deadlock, "a real deadlock is reported");
    check_equal(nvm::exit_status(run.result.trap), 134, "deadlock exit status");
    check(run.output.empty(), "nothing ran");
}


// The recorded scenario, its trace, and what a replay of it must reproduce.
struct Recorded {
    nvm::Trace trace;
    std::string text;
    std::string output;
    std::vector<std::uint64_t> schedule;
};

Recorded record_image(const nvr::Image& image, std::span<const std::string> arguments, nvm::RunLimits limits,
                      std::int64_t clock_increment = 0) {
    World world;
    world.clock.increment_ns = clock_increment;
    Recorded recorded;
    limits.schedule = &recorded.schedule;
    const auto bindings = world.bind(image);
    recorded.trace = nvm::record(image, bindings, arguments, limits, &world.clock);
    recorded.text = nvm::write_trace(recorded.trace);
    recorded.output = world.console.output();
    return recorded;
}

Recorded record_scenario(const Environment& environment, const std::string& scenario, nvm::RunLimits limits = {}) {
    return record_image(scenarios(environment), std::vector<std::string>{scenario}, limits);
}

NEURA_TEST(concurrency, execution_tiers_match_schedule_vectors_and_deterministic_io_traces) {
    const auto busy = build_program({environment.source_dir / "tests" / "concurrency" / "busy-deadline.nra"});
    const auto compare = [&](const std::string& fixture, const nvr::Image& image, std::span<const std::string> arguments,
                             std::int64_t clock_increment, std::string_view expected_output) {
        for (const auto quantum : {1, 2, 3, 7, 64, 1024}) {
            nvm::RunLimits limits;
            limits.tier = 0;
            limits.task_quantum = quantum;
            limits.max_steps = 2'000'000;
            const auto expected = record_image(image, arguments, limits, clock_increment);
            const auto label = fixture + ", quantum " + std::to_string(quantum);
            check(expected.trace.outcome.completed && expected.trace.outcome.status == 0, label + ": completes");
            check(expected.output.find(expected_output) != std::string::npos,
                  label + ": missing '" + std::string(expected_output) + "' in output:\n" + expected.output);
            check(std::ranges::count(expected.schedule, std::uint64_t{1}) > 1, label + ": task 1 ran several turns");
            check(expected.text.find("\nclock ") != std::string::npos, label + ": a deadline expired");

            limits.tier = 2;
            for (const auto mode : {nvm::TierOptions::Tier3::Off, nvm::TierOptions::Tier3::Interp,
                                    nvm::TierOptions::Tier3::Native}) {
                nvm::TierOptions options;
                options.tier3 = mode;
                options.hint_after = options.search_after = options.region_after = options.native_after = 1;
                options.programs = mode == nvm::TierOptions::Tier3::Off ? nvm::TierOptions::Programs::Off
                                                                      : nvm::TierOptions::Programs::On;
                nvm::TierCache cache(image, options);
                limits.tier_cache = &cache;
                const auto actual = record_image(image, arguments, limits, clock_increment);
                const auto case_label = label + ", tier 3 mode " + std::to_string(static_cast<int>(mode));
                check(actual.schedule == expected.schedule, case_label + ": scheduling decisions differ");
                check_equal(actual.text, expected.text, case_label + ": the trace bytes");
                check_equal(actual.output, expected.output, case_label + ": output");
                check_equal(actual.trace.steps, expected.trace.steps, case_label + ": steps");
                check_equal(actual.trace.peak_heap_cells, expected.trace.peak_heap_cells, case_label + ": peak heap");
            }
        }
    };
    compare("overlapping I/O", scenarios(environment), std::vector<std::string>{"mixed"}, 0,
            "wait 99 failed: Cancelled");
    compare("busy deadline", busy, {}, 250'000, "busy task stopped: true\n");
}

// What a replay of `trace` makes of the scenario: with no service bound.
struct Replayed {
    nvm::Replay replay;
    std::string output;
    std::vector<std::uint64_t> schedule;
};

Replayed replay_scenario(const Environment& environment, const nvm::Trace& trace, const std::string& scenario,
                         nvm::RunLimits limits = {}) {
    Replayed replayed;
    limits.schedule = &replayed.schedule;
    nvm::StringSink output;
    nvm::StringSink error;
    replayed.replay = nvm::replay(scenarios(environment), trace, std::vector<std::string>{scenario}, limits,
                                  [&](const nvm::TraceEntry& entry) {
                                      nvm::replay_console_output(entry.import, entry.version, entry.arguments,
                                                                 entry.completion, output, error);
                                  });
    replayed.output = output.contents();
    return replayed;
}

NEURA_TEST(concurrency, a_concurrent_run_replays_without_services_and_reproduces_the_run) {
    const auto recorded = record_scenario(environment, "mixed");
    check(recorded.text.starts_with("neura-trace 3\nsettings quantum 1024 max-tasks 65536 "
                                    "max-queued-messages 1048576 max-pending-requests 4096\n"),
          "the header and settings");
    check(recorded.text.find("\nrequest neura.net.connect 2 [\"fake\", 99, 0] task 3 tick 3 cancellable\nok 99\n") !=
              std::string::npos,
          "requests name their task, tick, and mode");
    check(recorded.text.find("\nrequest neura.net.close 1 [2] task 4 tick 8\nok 0\n") != std::string::npos,
          "synchronous requests name their task and tick, and no mode");
    check(recorded.text.find("\nclock 14 51000000\ndeliver 14 8 cancelled\noutcome completed 0\n") !=
              std::string::npos,
          "the deadline's clock reading, the cancelled delivery it caused, and the outcome");
    check(recorded.output.find("wait 99 failed: Cancelled") != std::string::npos, "the deadline cancelled the read");

    // The text form reads back to the same trace, with the same bytes.
    const auto parsed = nvm::read_trace(recorded.text);
    check_equal(nvm::write_trace(parsed), recorded.text, "the same bytes again");
    check(parsed.entries == recorded.trace.entries && parsed.events == recorded.trace.events &&
              parsed.settings == recorded.trace.settings,
          "the entries, events, and settings survive the round trip");

    // Replay: no registry, no capability, no service.
    const auto replayed = replay_scenario(environment, parsed, "mixed");
    check(replayed.replay.matches, "the replay matches: " + replayed.replay.difference);
    check_equal(replayed.output, recorded.output, "the replay prints what the recorded run printed");
    check(replayed.schedule == recorded.schedule, "the replay makes every scheduling decision again");
    check_equal(nvm::write_trace(replayed.replay.trace), recorded.text, "re-recording the replay gives the same trace");
    check_equal(replayed.replay.trace.steps, recorded.trace.steps, "the same steps");
    check_equal(replayed.replay.trace.outcome == recorded.trace.outcome, true, "the same outcome");

    // The quantum in the trace overrides the caller's: a replay asked for a
    // different quantum still reproduces the run.
    for (const std::uint64_t quantum : {1ULL, 3ULL, 1000000ULL}) {
        nvm::RunLimits limits;
        limits.task_quantum = quantum;
        limits.max_tasks = 2;
        limits.max_pending_requests = 1;
        const auto again = replay_scenario(environment, parsed, "mixed", limits);
        check(again.replay.matches, "a replay under quantum " + std::to_string(quantum) + ": " +
                                        again.replay.difference);
        check(again.schedule == recorded.schedule, "the schedule under quantum " + std::to_string(quantum));
        check_equal(again.output, recorded.output, "the output under quantum " + std::to_string(quantum));
    }

    // Recording under another quantum changes the schedule and the trace, and
    // each trace replays to its own run.
    nvm::RunLimits other;
    other.task_quantum = 2;
    const auto second = record_scenario(environment, "mixed", other);
    check(second.text.find("settings quantum 2 ") != std::string::npos, "the quantum is in the header");
    const auto second_replay = replay_scenario(environment, second.trace, "mixed");
    check(second_replay.replay.matches && second_replay.schedule == second.schedule, "the second trace replays");
}

NEURA_TEST(concurrency, a_perturbed_trace_reports_the_first_difference) {
    const auto recorded = record_scenario(environment, "mixed");
    const auto diverges = [&](const std::function<void(nvm::Trace&)>& change, std::string_view expected,
                              std::string_view what) {
        auto trace = nvm::read_trace(recorded.text);
        change(trace);
        const auto replayed = replay_scenario(environment, trace, "mixed");
        check(!replayed.replay.matches, std::string(what) + " must not replay");
        check(replayed.replay.difference.find(expected) != std::string::npos,
              std::string(what) + ": the difference '" + replayed.replay.difference + "' should mention '" +
                  std::string(expected) + "'");
    };
    using Kind = nvm::TraceEvent::Kind;
    const auto events_of = [](nvm::Trace& trace, Kind kind) {
        std::vector<nvm::TraceEvent*> found;
        for (auto& event : trace.events) {
            if (event.kind == kind) found.push_back(&event);
        }
        return found;
    };

    // The delivery that wakes the root's reader, which the run waits for.
    diverges([&](nvm::Trace& trace) { ++events_of(trace, Kind::Delivery)[7]->tick; },
             "the run waits at tick 12 but the trace records no delivery or clock reading at that tick",
             "a delivery one tick late");
    diverges([&](nvm::Trace& trace) { --events_of(trace, Kind::Delivery)[5]->tick; },
             "the delivery of request 10 recorded at tick 7 was never reached: the run is at tick 8",
             "a delivery one tick early");
    diverges([&](nvm::Trace& trace) { ++events_of(trace, Kind::Delivery)[5]->tick; },
             "request 11 (neura.console.write_line version 1) differs in argument 0",
             "a delivery that wakes a task one decision late");
    diverges(
        [&](nvm::Trace& trace) {
            // Two deliveries at the same scheduling point, in the other order.
            auto deliveries = events_of(trace, Kind::Delivery);
            for (std::size_t i = 0; i + 1 < deliveries.size(); ++i) {
                if (deliveries[i]->tick == deliveries[i + 1]->tick) {
                    std::swap(deliveries[i]->request, deliveries[i + 1]->request);
                    return;
                }
            }
            fail("the scenario has no two deliveries at one tick");
        },
        "request 11 (neura.console.write_line) was issued at tick 9 where the trace recorded tick 10",
        "swapped deliveries");
    diverges(
        [&](nvm::Trace& trace) {
            // Without the clock reading and the delivery it caused, the run
            // waits at a tick where the trace records nothing.
            trace.events.pop_back();
            trace.events.pop_back();
        },
        "the run waits at tick 14 but the trace records no delivery or clock reading", "a missing clock reading");
    diverges([&](nvm::Trace& trace) { events_of(trace, Kind::Clock).front()->tick = 15; },
             "the run waits at tick 14 but the trace records no delivery or clock reading at that tick",
             "a clock reading at a later tick");
    diverges([&](nvm::Trace& trace) { events_of(trace, Kind::Clock).front()->now = 5; },
             "expires no timer or deadline", "a clock reading before the deadline");
    diverges([&](nvm::Trace& trace) { trace.events.erase(trace.events.end() - 2); },
             "was cancelled in the trace before its delivery", "a deadline reading removed");
    diverges([&](nvm::Trace& trace) { events_of(trace, Kind::Delivery).back()->cancelled = false; },
             "cancelled by the run before its delivery at tick 14, which the trace did not record",
             "a cancel that was not recorded");
    diverges([&](nvm::Trace& trace) { events_of(trace, Kind::Delivery).front()->cancelled = true; },
             "cancelled in the trace before its delivery", "a cancel that is missing");
    diverges([&](nvm::Trace& trace) { trace.entries[7].completion.value.bytes.resize(5); },
             "differs in argument 0: the run passed \"first 5\" where the trace recorded \"first 20\"",
             "a changed completion value");
    diverges([&](nvm::Trace& trace) { trace.entries[1].arguments[1].bits = 3; },
             "request 1 (neura.net.connect version 2) differs in argument 1: the run passed 1 where the trace "
             "recorded 3",
             "a changed request argument");
    diverges([&](nvm::Trace& trace) { trace.entries[5].task = 3; },
             "request 5 (neura.net.connect) was issued by task 4 where the trace recorded task 3",
             "a request from another task");
    diverges([&](nvm::Trace& trace) { trace.outcome.status = 5; },
             "the run ended with completion with status 0 instead of completion with status 5",
             "a different outcome");
    diverges([&](nvm::Trace& trace) { trace.entries.pop_back(); }, "beyond the recorded trace",
             "a missing request");
    diverges([&](nvm::Trace& trace) { trace.events.insert(trace.events.begin() + 1, trace.events.front()); },
             "names a request that is not pending", "a delivery of a request twice");
}

// A started request answered at a deliver event uses its type's
// representation too (machine.cpp, host_to_value). Live, a read that the
// provider finishes later with a number where its bytes belong ends the run
// with the invalid completion trap at that delivery; replayed, the same edit
// of a recorded delivered read ends the replay with that trap. At every tier.
NEURA_TEST(concurrency, a_delivered_answer_must_use_its_types_representation) {
    const auto& image = scenarios(environment);
    const std::string detail = "host completion for List<uint8> holds a number";
    const std::vector<std::string> arguments{"mixed"};
    at_every_tier(image, {}, [&](const nvm::RunLimits& limits, const std::string& tier) {
        World world;
        world.state.reads_answer_a_number = true;
        const auto live = nvm::record(image, world.bind(image), arguments, limits, &world.clock);
        check(!live.outcome.completed && live.outcome.trap == nvm::TrapKind::InvalidCompletion &&
                  live.trap.detail.starts_with(detail + " (task ") && nvm::exit_status(live.trap) == 132,
              tier + ": a delivered read holding a number ends the run, got '" + live.trap.detail + "'");
        check(!world.state.completed.empty(), tier + ": the read finished after it started");

        const auto recorded = record_image(image, arguments, limits);
        check(recorded.trace.outcome.completed && recorded.trace.outcome.status == 0, tier + ": the honest run completes");
        auto edited = nvm::read_trace(recorded.text);
        bool changed = false;
        for (const auto& event : edited.events) {
            if (event.kind != nvm::TraceEvent::Kind::Delivery || event.cancelled) continue;
            auto& entry = edited.entries.at(event.request);
            if (entry.import != "neura.net.read" || !entry.completion.success) continue;
            entry.completion.value = scalar(5);
            changed = true;
            break;
        }
        check(changed, tier + ": the trace has a delivered read");
        const auto replayed = replay_scenario(environment, edited, "mixed", limits);
        const auto& difference = replayed.replay.difference;
        check(difference.starts_with("the run ended with ill-typed host completion: " + detail + " (task ") &&
                  difference.ends_with(" instead of completion with status 0"),
              tier + ": the replay of a delivered read holding a number: " + difference);
    });
}

NEURA_TEST(concurrency, a_task_image_with_one_task_records_and_replays) {
    const auto recorded = record_scenario(environment, "single");
    check_equal(recorded.output, std::string("single 0 -> 0\nsingle task done\n"), "the run");
    check(recorded.text.starts_with("neura-trace 3\n"), "an image with tasks writes version 3 even for one task");
    check(recorded.text.find("request neura.net.connect 2 [\"fake\", 0, 0] task 0 tick 0 cancellable\n") !=
              std::string::npos,
          "the one task issued the requests");
    for (const auto& entry : recorded.trace.entries) check_equal(entry.task, std::uint64_t{0}, "only task 0 exists");
    const auto replayed = replay_scenario(environment, nvm::read_trace(recorded.text), "single");
    check(replayed.replay.matches, "the replay matches: " + replayed.replay.difference);
    check_equal(replayed.output, recorded.output, "the replay's output");
    check_equal(nvm::write_trace(replayed.replay.trace), recorded.text, "re-recording gives the same bytes");
}

NEURA_TEST(concurrency, the_concurrent_trace_format_rejects_what_it_cannot_replay) {
    const auto rejects = [](std::string_view text, std::size_t line, std::string_view message) {
        try {
            nvm::read_trace(text);
        } catch (const nvm::TraceFormatError& error) {
            check_equal(error.line, line, "error line for " + std::string(message));
            check(std::string(error.what()).find(message) != std::string::npos,
                  "message '" + std::string(error.what()) + "' mentions '" + std::string(message) + "'");
            return;
        }
        fail("accepted malformed trace: " + std::string(text));
    };
    const std::string head = "neura-trace 3\nsettings quantum 1 max-tasks 2 max-queued-messages 3 max-pending-requests 4\n";
    rejects("neura-trace 3\noutcome completed 0\n", 2, "expected the 'settings' line");
    rejects("neura-trace 3\n", 1, "missing the 'settings' line");
    rejects(head + "request a.b 1 []\nok 0\noutcome completed 0\n", 3, "expected 'task'");
    rejects(head + "request a.b 1 [] task 0 tick 0 maybe\n", 3, "expected 'overlapping', 'cancellable'");
    rejects(head + "request a.b 1 [] task 0 tick 0\nok 0\ndeliver 1 0\noutcome completed 0\n", 5, "did not overlap");
    rejects(head + "request a.b 1 [] task 0 tick 0 overlapping\nok 0\ndeliver 1 1\n", 5, "but the trace has 1 requests");
    rejects(head + "request a.b 1 [] task 0 tick 0 overlapping\ndeliver 1 0\n", 4, "inside a request");
    rejects(head + "request a.b 1 [] task 0 tick 0 overlapping\nok 0\ndeliver 1 0 sideways\n", 5, "expected 'cancelled'");
    rejects(head + "request a.b 1 [] task 0 tick 0 overlapping\nok 0\nclock 1 soon\n", 5, "expected an int64 reading");
    rejects(head + "request a.b 1 [] task 0 tick 0 overlapping\nok 0\nclock 1 5\nrequest a.b 1 [] task 0 tick 0\n", 6,
            "after a delivery or clock reading");
    // A serial request cannot be abandoned: it always completes.
    rejects(head + "request a.b 1 [] task 0 tick 0\nabandoned\n", 4, "expected 'callback', 'ok', 'error', or 'exit'");

    // An abandoned request, a negative clock reading, and every deadlock kind
    // survive the round trip.
    const auto text = head + "request a.b 1 [7] task 2 tick 5 cancellable\nabandoned\nclock 3 -5\noutcome trap deadlock 0 \"\"\n";
    const auto trace = nvm::read_trace(text);
    check(trace.entries.at(0).abandoned && trace.entries.at(0).mode == 2 && trace.entries.at(0).task == 2,
          "the abandoned request");
    check(trace.events.at(0).kind == nvm::TraceEvent::Kind::Clock && trace.events.at(0).now == -5, "the clock reading");
    check(trace.outcome.trap == nvm::TrapKind::Deadlock, "a deadlock is its own outcome");
    check_equal(nvm::write_trace(trace), text, "the same bytes");
    for (const auto kind : {nvm::TrapKind::TaskLimit, nvm::TrapKind::InvalidTaskOperation, nvm::TrapKind::MessageLimit,
                            nvm::TrapKind::RequestLimit}) {
        check(nvm::trace_trap_kind_name(kind) != "unknown", "every trap kind of a task image has a name");
    }
}

NEURA_TEST(concurrency, a_process_exit_delivered_by_an_overlapping_completion_replays) {
    const auto recorded = record_scenario(environment, "exit");
    check(recorded.trace.outcome.completed && recorded.trace.outcome.status == 7, "the recorded exit status");
    check(recorded.text.find("request neura.process.exit 1 [7] task 1 tick 1 overlapping\nexit 7\n") !=
              std::string::npos,
          "the exit is an overlapping request with a terminal completion: " + recorded.text);
    check(recorded.text.ends_with("outcome completed 7\n"), "the outcome");
    const auto replayed = replay_scenario(environment, nvm::read_trace(recorded.text), "exit");
    check(replayed.replay.matches, "the exit replays: " + replayed.replay.difference);
    check_equal(replayed.output, std::string("finisher runs\n"), "the output");
    check_equal(replayed.replay.trace.outcome.status, 7, "the replayed status");
}

NEURA_TEST(concurrency, a_deadlock_and_a_pending_request_limit_trap_replay_as_outcomes) {
    {
        const auto recorded = record_scenario(environment, "deadlock");
        check(recorded.text.find("outcome trap deadlock 0 \"\"\n") != std::string::npos,
              "the deadlock is its own outcome: " + recorded.text);
        const auto replayed = replay_scenario(environment, nvm::read_trace(recorded.text), "deadlock");
        check(replayed.replay.matches, "the deadlock replays: " + replayed.replay.difference);
        check(replayed.replay.trace.trap.kind == nvm::TrapKind::Deadlock, "the replay deadlocks too");
    }
    {
        nvm::RunLimits limits;
        limits.max_pending_requests = 2;
        const auto recorded = record_scenario(environment, "limit", limits);
        check(recorded.text.find("settings quantum 1024 max-tasks 65536 max-queued-messages 1048576 "
                                 "max-pending-requests 2\n") != std::string::npos,
              "the limit is in the header");
        check(recorded.text.find("outcome trap request-limit 0 \"\"\n") != std::string::npos, "the limit trap");
        // The limit comes from the trace, not from the replay's command line.
        const auto replayed = replay_scenario(environment, nvm::read_trace(recorded.text), "limit");
        check(replayed.replay.matches, "the limit trap replays: " + replayed.replay.difference);
    }
}


namespace {

// What the process holds open: handles on Windows, descriptors elsewhere.
std::size_t open_handles() {
#ifdef _WIN32
    DWORD count = 0;
    ::GetProcessHandleCount(::GetCurrentProcess(), &count);
    return count;
#else
    std::error_code error;
    std::size_t count = 0;
    for (std::filesystem::directory_iterator entry("/dev/fd", error), end; !error && entry != end;
         entry.increment(error)) {
        ++count;
    }
    return count;
#endif
}

// The standard services with the net group and one queue of overlapping
// requests, as a live run has.
struct Loopback {
    static nvm::Capabilities net_group() {
        nvm::Capabilities capabilities;
        capabilities.net = true;
        return capabilities;
    }
    static HostValue text(std::string value) { return HostValue{0, std::move(value), {}}; }
    static HostValue number(std::int64_t value) { return scalar(static_cast<std::uint64_t>(value)); }

    nvm::StringSink output;
    nvm::StringSink error;
    nvm::StringSource input{""};
    nvm::StandardServices services{output, error, input, net_group()};
    nvm::HostRegistry registry;
    nvm::SteadyTaskClock clock;
    nvm::PendingRequests pending{clock};
    std::uint64_t next_sequence = 0;
    std::map<std::uint64_t, HostCompletion> answers;

    explicit Loopback(nvm::Capabilities capabilities = net_group())
        : services{output, error, input, std::move(capabilities)} {
        services.register_all(registry);
    }

    HostCompletion call(std::string_view name, std::vector<HostValue> arguments) {
        auto* service = registry.find(name, 1);
        check(service != nullptr, "the service " + std::string(name));
        return service->invoke(HostRequest{0, 0, std::move(arguments)});
    }

    // Starts the cancellable form (version 2, or a later version) of an
    // overlapping service and returns the request's sequence number.
    std::uint64_t begin(std::string_view name, std::vector<HostValue> arguments, std::uint32_t version = 2) {
        auto* service = registry.find(name, version);
        check(service != nullptr && service->overlapping() && service->cancellable(),
              "the cancellable form of " + std::string(name));
        const auto sequence = next_sequence++;
        HostRequest request{sequence, 0, std::move(arguments)};
        request.now = clock.now();
        pending.add(sequence, service->begin(request), true);
        return sequence;
    }

    void take(std::vector<nvm::PendingRequests::Done> done) {
        for (auto& answer : done) answers.emplace(answer.sequence, std::move(answer.completion));
    }

    // Waits, for at most 30 seconds, until each request has its answer.
    void wait_for(const std::vector<std::uint64_t>& sequences) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        const auto answered = [&] {
            return std::all_of(sequences.begin(), sequences.end(),
                               [&](std::uint64_t sequence) { return answers.contains(sequence); });
        };
        take(pending.poll());
        while (!answered()) {
            check(std::chrono::steady_clock::now() < give_up, "the loopback requests finish");
            take(pending.wait(clock.now() + 100'000'000));
        }
    }

    const HostValue& value_of(std::uint64_t sequence) const {
        const auto& answer = answers.at(sequence);
        check(answer.success, "request " + std::to_string(sequence) + " succeeds, not with error " +
                                  std::to_string(answer.value.bits));
        return answer.value;
    }

    std::uint64_t error_of(std::uint64_t sequence) const {
        const auto& answer = answers.at(sequence);
        check(!answer.success, "request " + std::to_string(sequence) + " fails");
        return answer.value.bits;
    }
};

} // namespace

// The overlapping net services of the standard providers over real loopback
// sockets, without an image: the connects, accepts, reads and writes of 50
// connections (100 sockets) are pending at once in one queue. Then every
// client waits to read: half of those reads are cancelled (15), and the
// program closes the sockets of the others while they wait, so their cancel
// finds the ID gone (4). A pending operation keeps its socket open until it
// ends (a duplicate descriptor on POSIX, a reference on Windows), so the
// server sees no end of the stream while that read waits, and reads it once
// the read is gone. When the run
// ends, every socket is closed, and the process holds no more handles or
// descriptors than before. A first round with one connection opens what the
// system keeps for later socket calls, such as Winsock's own handles.
NEURA_TEST(concurrency, overlapping_loopback_sockets_are_all_closed) {
    std::size_t before = 0;
    for (const std::size_t connections : {std::size_t{1}, std::size_t{50}}) {
        if (connections > 1) before = open_handles();
        Loopback host;
        const auto listener = host.call("neura.net.listen", {Loopback::text("127.0.0.1"), Loopback::number(0)});
        check(listener.success, "listen on the loopback interface (error " + std::to_string(listener.value.bits) + ")");
        const auto port = host.call("neura.net.local_port", {listener.value});
        check(port.success, "the listener's port");

        std::vector<std::uint64_t> connects;
        std::vector<std::uint64_t> accepts;
        for (std::size_t i = 0; i < connections; ++i) {
            connects.push_back(host.begin("neura.net.connect", {Loopback::text("127.0.0.1"), port.value,
                                                                Loopback::number(10'000'000'000)}));
            accepts.push_back(host.begin("neura.net.accept", {listener.value}));
        }
        host.wait_for(connects);
        host.wait_for(accepts);
        std::vector<HostValue> clients;
        std::vector<HostValue> servers;
        for (std::size_t i = 0; i < connections; ++i) {
            clients.push_back(host.value_of(connects[i]));
            servers.push_back(host.value_of(accepts[i]));
        }

        // Every server waits for a message before any client sends one.
        std::vector<std::uint64_t> reads;
        for (const auto& server : servers) {
            reads.push_back(host.begin("neura.net.read", {server, Loopback::number(64), Loopback::number(0)}));
        }
        host.take(host.pending.poll());
        for (const auto read : reads) check(!host.answers.contains(read), "a read waits for its message");
        std::vector<std::uint64_t> writes;
        std::multiset<std::string> sent;
        for (std::size_t i = 0; i < connections; ++i) {
            const auto message = "message " + std::to_string(i);
            writes.push_back(host.begin("neura.net.write", {clients[i], Loopback::text(message)}));
            sent.insert(message);
        }
        host.wait_for(writes);
        host.wait_for(reads);
        std::multiset<std::string> received;
        // Accepts may finish in any order, so servers[i] need not be the
        // peer of clients[i]: the message a server received names its peer.
        std::vector<std::size_t> peer(connections, connections);
        for (std::size_t i = 0; i < connections; ++i) {
            check_equal(host.value_of(writes[i]).bits, std::uint64_t{8 + std::to_string(i).size()}, "the count written");
            const auto& bytes = host.value_of(reads[i]).bytes;
            received.insert(bytes);
            for (std::size_t client = 0; client < connections; ++client) {
                if (bytes == "message " + std::to_string(client)) peer[client] = i;
            }
        }
        check(received == sent, "each message arrives once");

        std::vector<std::uint64_t> idle;
        for (const auto& client : clients) {
            idle.push_back(host.begin("neura.net.read", {client, Loopback::number(64), Loopback::number(0)}));
        }
        host.take(host.pending.poll());
        for (const auto read : idle) check(!host.answers.contains(read), "a read without data waits");
        const auto half = connections / 2;
        for (std::size_t i = 0; i < half; ++i) host.pending.cancel(idle[i]);
        for (std::size_t i = half; i < connections; ++i) {
            check(host.call("neura.net.close", {clients[i]}).success, "close a socket with a pending read");
#ifndef _WIN32
            // On POSIX hosts closing the ID releases the socket at once, the
            // pending read's descriptor included: its peer reads the end.
            // On Windows the socket goes when the pending read settles.
            const auto end =
                host.call("neura.net.read", {servers[peer[i]], Loopback::number(64), Loopback::number(5'000'000'000)});
            check(end.success && end.value.bytes.empty(), "the peer of a socket closed with a pending read sees its end");
#endif
            host.pending.cancel(idle[i]);
        }
        host.wait_for(idle);
        for (std::size_t i = 0; i < connections; ++i) {
            check_equal(host.error_of(idle[i]), std::uint64_t{i < half ? host_error::cancelled : host_error::not_found},
                        "a cancelled read, or one whose socket the program closed");
        }
        check(host.pending.empty(), "nothing is pending");
        // The pending reads are gone, and with them the last references to
        // the closed sockets: their peers read the end of the stream.
        for (std::size_t i = half; i < connections; ++i) {
            const auto end =
                host.call("neura.net.read", {servers[peer[i]], Loopback::number(64), Loopback::number(5'000'000'000)});
            check(end.success && end.value.bytes.empty(), "the peer of a closed socket reads the end of the stream");
        }

        check_equal(host.services.open_sockets(), 1 + connections + half, "the sockets the program has not closed");
        host.services.end_run();
        check_equal(host.services.open_sockets(), std::size_t{0}, "every socket is closed when the run ends");
    }
    const auto after = open_handles();
    check(after <= before, "the process holds no more handles or descriptors than before: " + std::to_string(after) +
                               " after, " + std::to_string(before) + " before");
}

// neura.net.accept version 3 overlaps and is cancellable like version 2, and
// answers [ID, address, port] with the peer's numeric address. A cancelled
// accept answers 15 and leaves the connection that comes next to the next
// accept.
NEURA_TEST(concurrency, accept_version_3_overlaps_and_reports_the_peer) {
    Loopback host;
    const auto listener = host.call("neura.net.listen", {Loopback::text("127.0.0.1"), Loopback::number(0)});
    check(listener.success, "listen on the loopback interface (error " + std::to_string(listener.value.bits) + ")");
    const auto port = host.call("neura.net.local_port", {listener.value});
    check(port.success, "the listener's port");

    const auto cancelled = host.begin("neura.net.accept", {listener.value}, 3);
    host.take(host.pending.poll());
    check(!host.answers.contains(cancelled), "an accept waits for a connection");
    host.pending.cancel(cancelled);
    host.wait_for({cancelled});
    check_equal(host.error_of(cancelled), std::uint64_t{host_error::cancelled}, "a cancelled accept");

    const auto accepting = host.begin("neura.net.accept", {listener.value}, 3);
    const auto client = host.call("neura.net.connect", {Loopback::text("127.0.0.1"), port.value,
                                                        Loopback::number(5'000'000'000)});
    check(client.success, "connect (error " + std::to_string(client.value.bits) + ")");
    host.wait_for({accepting});
    const auto& accepted = host.value_of(accepting);
    check_equal(accepted.elements.size(), std::size_t{3}, "[ID, address, port]");
    const auto local = host.call("neura.net.local_address", {client.value});
    check(local.success, "the client's local address");
    check_equal(accepted.elements.at(1).bytes, local.value.elements.at(0).bytes, "the peer address");
    check_equal(accepted.elements.at(2).bits, local.value.elements.at(1).bits, "the peer port");
    check(host.call("neura.net.write", {client.value, Loopback::text("v3")}).success, "write to the peer");
    const auto read = host.call("neura.net.read", {accepted.elements.at(0), Loopback::number(8),
                                                   Loopback::number(5'000'000'000)});
    check(read.success && read.value.bytes == "v3", "the accepted ID is the client's peer");
    check(host.pending.empty(), "nothing is pending");
}

#ifdef __linux__
// neura.net.unix.seqpacket.receive is overlapping and cancellable at
// version 1, the first version of a new service: a cancelled receive answers
// 15 and takes no record, which the next receive gets.
NEURA_TEST(concurrency, seqpacket_receive_overlaps_and_is_cancellable) {
    // A Unix socket path is a file name, so it needs the file grant as well.
    auto capabilities = Loopback::net_group();
    capabilities.fs = true;
    capabilities.fs_prefixes = {std::filesystem::temp_directory_path().string()};
    Loopback host(std::move(capabilities));
    const auto path = (std::filesystem::temp_directory_path() /
                       ("neura-seqpacket-" + std::to_string(::getpid()) + ".sock")).string();
    std::filesystem::remove(path);
    const auto listener = host.call("neura.net.unix.seqpacket.listen", {Loopback::text(path)});
    check(listener.success, "seqpacket listen (error " + std::to_string(listener.value.bits) + ")");
    const auto connecting = host.begin("neura.net.unix.seqpacket.connect", {Loopback::text(path)}, 1);
    const auto accepting = host.begin("neura.net.accept", {listener.value}, 3);
    host.wait_for({connecting, accepting});
    const auto client = host.value_of(connecting);
    const auto server = host.value_of(accepting).elements.at(0);

    const auto cancelled = host.begin("neura.net.unix.seqpacket.receive",
                                      {server, Loopback::number(64), Loopback::number(0)}, 1);
    host.take(host.pending.poll());
    check(!host.answers.contains(cancelled), "a receive waits for a record");
    host.pending.cancel(cancelled);
    host.wait_for({cancelled});
    check_equal(host.error_of(cancelled), std::uint64_t{host_error::cancelled}, "a cancelled receive");

    check(host.call("neura.net.write", {client, Loopback::text("record")}).success, "send a record");
    const auto receiving = host.begin("neura.net.unix.seqpacket.receive",
                                      {server, Loopback::number(64), Loopback::number(0)}, 1);
    host.wait_for({receiving});
    check_equal(host.value_of(receiving).elements.at(0).bytes, std::string("record"), "the record");
    check(host.pending.empty(), "nothing is pending");
    std::filesystem::remove(path);
}
#endif

#ifdef _WIN32
// IPv6 sockets are dual-stack on Windows, as Linux and macOS make them by
// default (IPV6_V6ONLY 0), although Windows itself defaults to IPv6 only: a
// listener and a UDP socket bound to "::" are reached over IPv4, and a
// connection or datagram to an IPv4-mapped address goes out. POSIX gets this
// from a system setting that a test cannot rely on, so it runs here only.
NEURA_TEST(concurrency, ipv6_wildcard_sockets_also_serve_ipv4) {
    Loopback host;
    const auto listener = host.call("neura.net.listen", {Loopback::text("::"), Loopback::number(0)});
    check(listener.success, "listen on :: (error " + std::to_string(listener.value.bits) + ")");
    const auto port = host.call("neura.net.local_port", {listener.value});
    check(port.success, "the listener's port");
    const auto client =
        host.call("neura.net.connect", {Loopback::text("127.0.0.1"), port.value, Loopback::number(5'000'000'000)});
    check(client.success, "an IPv4 connection to a listener on :: (error " + std::to_string(client.value.bits) + ")");
    const auto server = host.call("neura.net.accept", {listener.value});
    check(server.success, "accept the IPv4 connection");
    check(host.call("neura.net.write", {client.value, Loopback::text("ping")}).success, "write over IPv4");
    const auto ping = host.call("neura.net.read", {server.value, Loopback::number(64), Loopback::number(5'000'000'000)});
    check(ping.success && ping.value.bytes == "ping", "the listener on :: reads the IPv4 message");

    const auto v4_listener = host.call("neura.net.listen", {Loopback::text("127.0.0.1"), Loopback::number(0)});
    check(v4_listener.success, "listen on 127.0.0.1");
    const auto v4_port = host.call("neura.net.local_port", {v4_listener.value});
    const auto mapped = host.call("neura.net.connect", {Loopback::text("::ffff:127.0.0.1"), v4_port.value,
                                                        Loopback::number(5'000'000'000)});
    check(mapped.success, "a connection to an IPv4-mapped address (error " + std::to_string(mapped.value.bits) + ")");
    check(host.call("neura.net.accept", {v4_listener.value}).success, "accept the IPv4-mapped connection");

    const auto wildcard = host.call("neura.net.udp.bind", {Loopback::text("::"), Loopback::number(0)});
    check(wildcard.success, "bind a UDP socket to :: (error " + std::to_string(wildcard.value.bits) + ")");
    const auto wildcard_port = host.call("neura.net.local_port", {wildcard.value});
    check(wildcard_port.success, "the UDP socket's port");
    const auto sender = host.call("neura.net.udp.bind", {Loopback::text("127.0.0.1"), Loopback::number(0)});
    check(sender.success, "bind an IPv4 UDP socket");
    const auto sent = host.call("neura.net.udp.send_to", {sender.value, Loopback::text("127.0.0.1"),
                                                          wildcard_port.value, Loopback::text("query")});
    check(sent.success && sent.value.bits == 5, "send an IPv4 datagram to the socket on ::");
    const auto query =
        host.call("neura.net.udp.receive_from", {wildcard.value, Loopback::number(64), Loopback::number(5'000'000'000)});
    check(query.success && query.value.elements.size() == 3, "the socket on :: receives the IPv4 datagram");
    check(query.value.elements[0].bytes == "query", "the datagram's bytes");
    check_equal(query.value.elements[1].bytes, std::string("::ffff:127.0.0.1"), "the sender as an IPv4-mapped address");
    const auto reply = host.call("neura.net.udp.send_to", {wildcard.value, query.value.elements[1],
                                                           query.value.elements[2], Loopback::text("answer")});
    check(reply.success && reply.value.bits == 6, "answer to the IPv4-mapped sender");
    const auto answer =
        host.call("neura.net.udp.receive_from", {sender.value, Loopback::number(64), Loopback::number(5'000'000'000)});
    check(answer.success && answer.value.elements.size() == 3 && answer.value.elements[0].bytes == "answer",
          "the IPv4 socket receives the answer");

    host.services.end_run();
    check_equal(host.services.open_sockets(), std::size_t{0}, "every socket is closed when the run ends");
}
#endif


// Background work between slices of a run (docs/runtime/NVM.md, "Background
// work"). The fake work counts its runs and notes those that happen while
// the console holds exactly `watch`: at that point no driver check can run
// it, so such a run proves it was serviced while the program computed.
namespace {

struct Servicing final : nvm::BackgroundWork {
    explicit Servicing(const CapturingConsole& console) : console(console) {}
    bool live() const override {
        ++live_calls;
        return is_live;
    }
    std::vector<nvm::PosixWait::Interest> interests() override { return {}; }
    std::int64_t wake_at(std::int64_t now) override { return due ? now : PendingOperation::no_deadline; }
    void run() override {
        ++runs;
        if (!watch.empty() && console.output() == watch) ++watched;
    }

    const CapturingConsole& console;
    bool is_live = true;
    // Due on every call, so service() runs it after every slice.
    bool due = true;
    std::uint64_t runs = 0;
    std::uint64_t watched = 0;
    mutable std::uint64_t live_calls = 0;
    std::string watch;
};

// A registered service no test image imports, with background work.
class RegisteredOnly final : public nvm::HostService {
public:
    explicit RegisteredOnly(nvm::BackgroundWork* work)
        : work_(work), signature_(make_signature("test.registered_only", 1, {}, HostType(TypeKind::Void))) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest&) override { return HostCompletion::ok(); }
    nvm::BackgroundWork* background() const override { return work_; }

private:
    nvm::BackgroundWork* work_;
    nvm::HostSignature signature_;
};

// The console of a program without tasks, with the background work of its provider.
class BackgroundConsole final : public nvm::HostService {
public:
    BackgroundConsole(CapturingConsole& console, nvm::BackgroundWork* work) : console_(console), work_(work) {}
    const nvm::HostSignature& signature() const override { return console_.signature(); }
    HostCompletion invoke(const HostRequest& request) override { return console_.invoke(request); }
    nvm::BackgroundWork* background() const override { return work_; }

private:
    CapturingConsole& console_;
    nvm::BackgroundWork* work_;
};

const nvr::Image& compute_image(const Environment& environment) {
    static const nvr::Image image =
        build_program({environment.source_dir / "tests" / "backend" / "concurrency-io" / "compute.nra"});
    return image;
}

// What a driven run of a task image did that the trace and the program see:
// every request with its task and tick, every delivery and clock reading
// with its tick, the schedule, the output, the steps, and the outcome.
struct Driven {
    std::string log;
    std::string output;
    std::vector<std::uint64_t> schedule;
    std::uint64_t steps = 0;
    bool completed = false;
    std::uint64_t background_runs = 0;
    std::uint64_t watched = 0;
    nvm::TierStatistics statistics;
};

struct DriveSetting {
    std::uint8_t tier = 2;
    jit::Mode jit = jit::Mode::Off;
    // Zero: no live background work, so the driver calls advance() only.
    std::uint64_t slice = 0;
    // Regions only: no function programs and no tier 3, so a region of the
    // hot loop is tier 2 region code, which --jit=on compiles. By default a
    // platform with tier 3 machine code (Linux x86-64) forms function
    // programs, and a task image runs those on the program interpreter.
    bool regions_only = false;
};

std::optional<Driven> drive_scenario(const Environment& environment, const std::string& scenario,
                                     const DriveSetting& setting, const std::string& watch = {}) {
    const auto& image = scenarios(environment);
    World world;
    Servicing work(world.console);
    work.watch = watch;
    if (setting.slice != 0) world.state.background = &work;
    const auto bindings = world.bind(image);
    const auto modes = nvm::host_modes_for(image, bindings);
    nvm::TierOptions options;
    if (setting.regions_only) {
        options.programs = nvm::TierOptions::Programs::Off;
        options.tier3 = nvm::TierOptions::Tier3::Off;
    }
    nvm::TierCache cache(image, options);
    Driven driven;
    nvm::RunLimits limits;
    limits.host_modes = &modes;
    limits.schedule = &driven.schedule;
    limits.tier = setting.tier;
    limits.jit = setting.jit;
    limits.tier_cache = &cache;
    std::optional<nvm::Execution> execution;
    try {
        execution.emplace(image, std::vector<std::string>{scenario}, limits);
    } catch (const std::invalid_argument&) {
        return std::nullopt; // --jit=on where this platform has no code generator
    }
    nvm::DriveHooks hooks;
    hooks.serve = [&](const nvm::Event& event) {
        driven.log += "serve " + std::to_string(event.request.import) + " task " + std::to_string(event.task) +
                      " tick " + std::to_string(event.tick) + "\n";
        return bindings.services.at(event.request.import)->invoke(event.request);
    };
    hooks.issued = [&](const nvm::Event& event, bool cancellable) {
        driven.log += "issue " + std::to_string(event.request.sequence) + " task " + std::to_string(event.task) +
                      " tick " + std::to_string(event.tick) + (cancellable ? " cancellable" : "") + "\n";
    };
    hooks.delivered = [&](std::uint64_t tick, std::uint64_t sequence, bool cancelled, const HostCompletion&) {
        driven.log += "deliver " + std::to_string(sequence) + " tick " + std::to_string(tick) +
                      (cancelled ? " cancelled" : "") + "\n";
    };
    hooks.clock_read = [&](std::uint64_t tick, std::int64_t now) {
        driven.log += "clock " + std::to_string(now) + " tick " + std::to_string(tick) + "\n";
    };
    if (setting.slice != 0) hooks.slice_steps = setting.slice;
    const auto last = nvm::drive(*execution, bindings, world.clock, hooks);
    driven.completed = last.kind == nvm::Event::Kind::Completed;
    driven.steps = execution->steps();
    driven.output = world.console.output();
    driven.background_runs = work.runs;
    driven.watched = work.watched;
    // An execution hands its region counts to the cache when it ends.
    execution.reset();
    driven.statistics = cache.statistics();
    return driven;
}

// A program without tasks, advanced by hand in slices of `slice` steps
// (zero: advance() only), as the task-less run() and record() do.
struct Sliced {
    std::string output;
    std::uint64_t steps = 0;
    bool completed = false;
    std::uint64_t yields = 0;
    nvm::TierStatistics statistics;
};

std::optional<Sliced> slice_compute(const Environment& environment, std::uint8_t tier, jit::Mode mode,
                                    std::uint64_t slice) {
    const auto& image = compute_image(environment);
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    const auto bindings = nvm::bind(image, registry);
    nvm::TierCache cache(image);
    nvm::RunLimits limits;
    limits.tier = tier;
    limits.jit = mode;
    limits.tier_cache = &cache;
    std::optional<nvm::Execution> execution;
    try {
        execution.emplace(image, std::vector<std::string>{}, limits);
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
    Sliced sliced;
    for (;;) {
        auto next = slice == 0 ? std::optional(execution->advance()) : execution->advance_slice(slice);
        if (!next) {
            ++sliced.yields;
            continue;
        }
        if (next->kind == nvm::Event::Kind::HostRequest) {
            execution->complete(bindings.services.at(next->request.import)->invoke(next->request));
            continue;
        }
        sliced.completed = next->kind == nvm::Event::Kind::Completed;
        break;
    }
    sliced.output = console.output();
    sliced.steps = execution->steps();
    execution.reset();
    sliced.statistics = cache.statistics();
    return sliced;
}

// Whether a plain run makes Tier 3 machine code here, and whether such a run
// keeps sparse frames: the same conditions as tier3_native_tests.cpp and
// State::allow_sparse_frames, whose verify, region-check, shadow and
// frame-hook settings force full frames.
bool machine_code_runs() { return nvm::tier_ceiling() >= 2 && jit::native::supported(); }
bool sparse_frames_expected() {
    bool full_frames = false;
#ifdef NEURA_TEST_FRAME_HOOKS
    full_frames = std::getenv("NEURA_TIER3_TEST_FULL_FRAMES") != nullptr;
#endif
    return machine_code_runs() && nvm::tier3::passes_enabled() && !nvm::tier3::verify_enabled() &&
           !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled() && !full_frames;
}
// Whether the default thresholds apply, so a hot loop is turned native.
bool thresholds_kept() { return !nvm::tier_eager() && nvm::tier3_after() == 0; }

std::string setting_label(std::uint8_t tier, jit::Mode mode, std::uint64_t slice) {
    return "tier " + std::to_string(tier) + (mode == jit::Mode::On ? " jit on" : " jit off") + ", slice " +
           std::to_string(slice);
}

} // namespace

// The same program records the same ticks whether or not live background
// work is serviced, and the work runs while a task computes with nothing
// outstanding. Before the driver serviced background work between slices,
// nothing ran it there.
NEURA_TEST(concurrency, live_background_work_is_serviced_while_a_task_computes_without_changing_the_trace) {
    const auto& image = scenarios(environment);
    struct Serviced {
        Recorded recorded;
        std::uint64_t runs = 0;
        std::uint64_t watched = 0;
    };
    const auto record = [&](bool live) {
        World world;
        Servicing work(world.console);
        work.is_live = live;
        work.watch = "compute start\n";
        world.state.background = &work;
        Serviced serviced;
        nvm::RunLimits limits;
        limits.schedule = &serviced.recorded.schedule;
        const auto bindings = world.bind(image);
        serviced.recorded.trace =
            nvm::record(image, bindings, std::vector<std::string>{"compute"}, limits, &world.clock);
        serviced.recorded.text = nvm::write_trace(serviced.recorded.trace);
        serviced.recorded.output = world.console.output();
        serviced.runs = work.runs;
        serviced.watched = work.watched;
        return serviced;
    };
    const auto quiet_run = record(false);
    const auto live_run = record(true);
    const auto& quiet = quiet_run.recorded;
    const auto& live = live_run.recorded;
    check_equal(quiet.output, std::string("compute start\nbusy done 1799970000\nafter 0 -> 0\nidle 1\n"),
                "the scenario's output");
    check_equal(live.text, quiet.text, "live background work changes no byte of the trace");
    check(live.schedule == quiet.schedule, "the same scheduling decisions");
    check_equal(live.trace.steps, quiet.trace.steps, "the same steps");
    check_equal(live.output, quiet.output, "the same output");
    check_equal(quiet_run.runs, std::uint64_t{0}, "work that is not live never runs");
    check(live_run.watched > 0, "the live work ran while the root task computed with nothing outstanding");
    // The request after the computation is at the tick it has without any
    // background work: the busy task's quantum ends stayed no decisions.
    const auto request = quiet.text.find("\nrequest neura.net.connect 2 [\"fake\", 0, 0] task 0 tick ");
    check(request != std::string::npos, "the root's request after the computation is recorded");
    const auto replayed = replay_scenario(environment, live.trace, "compute");
    check(replayed.replay.matches, "the trace of the serviced run replays: " + replayed.replay.difference);
}

// A slice ends at a block boundary and changes nothing the run does, at
// every tier, with and without native code, in a task image and in an image
// without tasks. Tier 3 runs only in the image without tasks, and only where
// it is enabled (Linux x86-64); the driver keeps its frames full there.
NEURA_TEST(concurrency, slices_of_any_size_change_nothing_a_run_does) {
    struct Mode {
        std::uint8_t tier;
        jit::Mode jit;
        // Regions only (DriveSetting): the task-image region code --jit=on
        // compiles, on every platform.
        bool regions_only = false;
    };
    const std::vector<Mode> modes{{0, jit::Mode::Off},
                                  {1, jit::Mode::Off},
                                  {2, jit::Mode::Off},
                                  {2, jit::Mode::On},
                                  {2, jit::Mode::On, true}};
    for (const auto* scenario : {"compute", "mixed", "order"}) {
        const auto reference = drive_scenario(environment, scenario, {0, jit::Mode::Off, 0});
        check(reference.has_value() && reference->completed, std::string(scenario) + ": the reference completes");
        for (const auto& mode : modes) {
            // The budget exits of the same setting without slices.
            const auto unsliced = drive_scenario(environment, scenario, {mode.tier, mode.jit, 0, mode.regions_only});
            const std::uint64_t reference_budget = unsliced ? unsliced->statistics.region_counts.budget : 0;
            for (const std::uint64_t slice : {0ULL, 1ULL, 7ULL, 64ULL, 1'000ULL, 65'536ULL}) {
                const auto label = std::string(scenario) + ", " + setting_label(mode.tier, mode.jit, slice) +
                                   (mode.regions_only ? ", regions only" : "");
                const auto run = drive_scenario(environment, scenario, {mode.tier, mode.jit, slice, mode.regions_only});
                if (!run) {
                    std::cout << label << ": skipped, no code generator here\n";
                    continue;
                }
                check_equal(run->log, reference->log, label + ": requests, deliveries and clock readings");
                check(run->schedule == reference->schedule, label + ": the schedule");
                check_equal(run->output, reference->output, label + ": the output");
                check_equal(run->steps, reference->steps, label + ": the steps");
                check(run->completed, label + ": completes");
                if (slice != 0) check(run->background_runs > 0, label + ": the work ran between slices");
                // Region code in a task image stops at the slice's allowance:
                // at slices 1 and 7 the hot loop's region entries end in
                // budget exits far more often than without slices (on macOS
                // arm64, regions only: 176,991 and 25,401 native entries
                // against 174). With regions only the code is the tier 2
                // JIT's on every platform. In the default setting a platform
                // with tier 3 machine code forms function programs, which a
                // task image runs on the program interpreter, without native
                // code; there only the budget exits are required.
                if (std::string(scenario) == "compute" && mode.jit == jit::Mode::On && thresholds_kept()) {
                    const auto& counts = run->statistics.region_counts;
                    const auto counted = " (compiled " + std::to_string(run->statistics.jit_compiled) +
                                         ", native entries " + std::to_string(counts.native) + ", budget exits " +
                                         std::to_string(counts.budget) + ", unsliced budget exits " +
                                         std::to_string(reference_budget) + ")";
                    if (mode.regions_only) {
                        check(run->statistics.jit_compiled > 0,
                              label + ": regions were compiled to native code" + counted);
                        check(counts.native > 0, label + ": native region code was entered" + counted);
                    } else {
                        std::cout << label << ":" << counted << "\n";
                    }
                    check(counts.budget > 0, label + ": region code stopped at budgets" + counted);
                    if (slice == 1 || slice == 7) {
                        check(counts.budget > 10 * std::max<std::uint64_t>(reference_budget, 1),
                              label + ": region code stopped at the slice's allowance" + counted);
                    }
                }
            }
        }
    }
    const auto reference = slice_compute(environment, 0, jit::Mode::Off, 0);
    check(reference.has_value() && reference->completed, "compute: the reference completes");
    for (const auto& mode : modes) {
        // The image without tasks takes the platform's own tiers.
        if (mode.regions_only) continue;
        for (const std::uint64_t slice : {0ULL, 1ULL, 7ULL, 64ULL, 65'536ULL}) {
            const auto label = "compute without tasks, " + setting_label(mode.tier, mode.jit, slice);
            const auto run = slice_compute(environment, mode.tier, mode.jit, slice);
            if (!run) {
                std::cout << label << ": skipped, no code generator here\n";
                continue;
            }
            check_equal(run->output, reference->output, label + ": the output");
            check_equal(run->steps, reference->steps, label + ": the steps");
            check(run->completed, label + ": completes");
            if (slice != 0 && slice < reference->steps) check(run->yields > 0, label + ": the run yielded");
        }
    }
    // Tier 3 with full frames and a finite allowance, where it runs. A slice
    // shorter than a native program's checkpoint segment ends before the
    // program can run one (the Budget check compares the segment with the
    // room left), so at slices 1 and 7 machine code may be entered and leave
    // at once, or never be made; only the identity is required there. From
    // 1,000 steps on, the programs run as machine code and stop at the slice's
    // allowance. Every slice prints its counts, and the failures are reported
    // together.
    if (machine_code_runs()) {
        std::vector<std::string> failures;
        for (const std::uint64_t slice : {1ULL, 7ULL, 64ULL, 1'000ULL, 4'096ULL, 65'536ULL}) {
            const auto label = "tier 3 in slices of " + std::to_string(slice) + " steps";
            const auto run = slice_compute(environment, 2, jit::Mode::Auto, slice);
            if (!run) {
                failures.push_back(label + ": the run could not start");
                continue;
            }
            const auto& native = run->statistics.native;
            const auto counted = " (native programs " + std::to_string(run->statistics.native_programs) +
                                 ", entered " + std::to_string(native.entered) + ", refused " +
                                 std::to_string(native.refused) + ", native steps " + std::to_string(native.steps) +
                                 ", budget exits " + std::to_string(native.budget) + ", yields " +
                                 std::to_string(run->yields) + ")";
            std::cout << label << ":" << counted << "\n";
            if (run->output != reference->output || run->steps != reference->steps || !run->completed) {
                failures.push_back(label + ": the output or the steps differ from tier 0" + counted);
            }
            if (!thresholds_kept() || !nvm::tier3::passes_enabled() || slice < 1'000) continue;
            if (run->statistics.native_programs == 0) failures.push_back(label + ": no program was made native" + counted);
            if (native.steps == 0) failures.push_back(label + ": machine code ran no steps" + counted);
            if (slice < reference->steps && native.budget == 0) {
                failures.push_back(label + ": machine code never stopped at the slice's allowance" + counted);
            }
        }
        std::string report;
        for (const auto& failure : failures) report += "\n  " + failure;
        check(failures.empty(), "tier 3 slices:" + report);
    } else {
        std::cout << "tier 3 slices: skipped, no machine code for function programs here\n";
    }
}

// Only an image that imports a service whose
// provider has background work is sliced and keeps Tier 3's full frames.
// Every other image runs as before: advance() only, with sparse frames where
// Tier 3 makes them.
NEURA_TEST(concurrency, only_an_image_importing_background_work_is_sliced_or_kept_to_full_frames) {
    const auto& image = compute_image(environment);
    CapturingConsole plain_console;
    nvm::HostRegistry plain;
    plain.add(plain_console);
    check(!nvm::imports_background_work(nvm::bind(image, plain)), "a plain console has no background work");
    {
        World world;
        check(!nvm::imports_background_work(world.bind(scenarios(environment))),
              "the scenarios' fakes have no background work by default");
    }
    CapturingConsole console;
    Servicing work(console);
    work.watch = "round 0 ";
    BackgroundConsole with_work(console, &work);
    nvm::HostRegistry background;
    background.add(with_work);
    const auto bindings = nvm::bind(image, background);
    check(nvm::imports_background_work(bindings), "an imported service with background work is found");
    // bind() records the answer once; bindings made by hand have none
    // recorded, and their services are asked.
    check(bindings.background_work == true, "bind() records the background work it found");
    check(nvm::bind(image, plain).background_work == false, "bind() records that there is none");
    nvm::Bindings by_hand;
    by_hand.services = bindings.services;
    check(!by_hand.background_work && nvm::imports_background_work(by_hand),
          "bindings made by hand are asked each time");

    // The standard providers: a program that uses only the console imports
    // no QUIC service, whichever build this is.
    nvm::StringSink standard_output;
    nvm::StringSink standard_error;
    nvm::StringSource standard_input("");
    nvm::ConsoleWriteLine standard_console(standard_output);
    nvm::StandardServices standard(standard_output, standard_error, standard_input, {});
    nvm::HostRegistry standard_registry;
    standard_registry.add(standard_console);
    standard.register_all(standard_registry);
    check(!nvm::imports_background_work(nvm::bind(image, standard_registry)),
          "a console program bound to the standard providers imports no background work");
    // A program that links Std.Net (TcpStream) imports no QUIC service: an
    // image's imports are the host bindings it calls.
    const auto& net_image = scenarios(environment);
    for (const auto& import : net_image.imports) {
        check(!import.name.starts_with("neura.net.quic."), "the TCP scenarios import " + import.name);
    }
    check(!nvm::imports_background_work(nvm::bind(net_image, standard_registry)),
          "a TCP program bound to the standard providers imports no background work");
    {
        // Background work of a service that is registered but not imported
        // is never asked whether it is live, and never runs.
        World world;
        CapturingConsole unused_console;
        Servicing unused(unused_console);
        RegisteredOnly extra(&unused);
        world.registry.add(extra);
        const auto run = run_scenario(world, net_image, "compute");
        check(run.result.completed, "the compute scenario completes with an extra registered service");
        check_equal(unused.live_calls, std::uint64_t{0}, "work of a service that is not imported is never asked");
        check_equal(unused.runs, std::uint64_t{0}, "work of a service that is not imported never runs");
    }

    // run() of the same image: same output and steps, sliced only with work.
    nvm::TierCache plain_cache(image);
    nvm::RunLimits plain_limits;
    plain_limits.tier_cache = &plain_cache;
    const auto expected = nvm::run(image, nvm::bind(image, plain), {}, plain_limits);
    nvm::TierCache work_cache(image);
    nvm::RunLimits work_limits;
    work_limits.tier_cache = &work_cache;
    const auto sliced = nvm::run(image, bindings, {}, work_limits);
    check(expected.completed && sliced.completed, "both runs complete");
    check_equal(console.output(), plain_console.output(), "the same output");
    check_equal(sliced.steps, expected.steps, "the same steps");
    check(work.runs > 0, "the work ran between slices of a run without tasks");
    check(work.watched == 0, "nothing watched for this program");
    // Where Tier 3 makes machine code, the run without background work makes
    // the sparse variant of the hot function and the other only the full one.
    if (sparse_frames_expected() && thresholds_kept()) {
        const auto names = nvr::decode_names(image);
        std::optional<std::uint32_t> mix;
        for (std::uint32_t f = 0; names && f < names->functions.size(); ++f) {
            if (names->functions[f].ends_with("mix")) mix = f;
        }
        check(mix.has_value(), "the image names mix");
        if (mix) {
            const auto sparse = [&](nvm::TierCache& cache) {
                const auto resolved = cache.program(*mix, std::uint64_t{1} << 40);
                return resolved.region != nullptr &&
                       cache.native_code(*resolved.region, nvm::tier3::Variant::SparseFrames) != nullptr;
            };
            check(sparse(plain_cache), "a run without background work keeps sparse frames");
            check(!sparse(work_cache), "a run with background work makes no sparse-frame code");
        }
    } else {
        std::cout << "sparse frames: skipped, no sparse-frame machine code for function programs here\n";
    }
}

// Started host requests (NVR 1.14 request-start, request-wait, request-take,
// request-cancel and the request select arm; docs/runtime/NVR.md, "Started
// host requests", and docs/lang/Concurrency.md sections 10.3 and 10.4). These tests do not compile them from source, so the
// images are hand-built: tests/backend/concurrency-io/started/*.nvra. The
// fakes above serve them: a read of socket N is pending until N is released
// and answers 10 * N bytes, and a close releases it.
namespace {

const nvr::Image& started_image(const Environment& environment, const std::string& name) {
    static std::map<std::string, nvr::Image> images;
    if (const auto found = images.find(name); found != images.end()) return found->second;
    std::ifstream file(environment.source_dir / "tests" / "backend" / "concurrency-io" / "started" / (name + ".nvra"));
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return images.emplace(name, nvr::load(nvr::encode(decompiler::assemble(text)))).first->second;
}

struct StartedSetting {
    std::string label;
    std::uint8_t tier = 0;
    jit::Mode jit = jit::Mode::Off;
};

const std::vector<StartedSetting>& started_settings() {
    static const std::vector<StartedSetting> settings{
        {"tier 0", 0, jit::Mode::Off}, {"tier 1", 1, jit::Mode::Off}, {"tier 2", 2, jit::Mode::Off},
        {"tier 2 with the JIT", 2, jit::Mode::On}};
    return settings;
}

struct StartedRun {
    nvm::Trace trace;
    std::string text;
    std::string output;
    std::vector<std::uint64_t> schedule;
    State state;
    nvm::TierStatistics statistics;
};

// Answers a recorded trace's first request of `import` with `completion`
// instead, then replays the scenario: the replay must stop, the run trapping
// InvalidCompletion with `detail` in task 0 at `block` of function 0.
void diverges_with_answer(const nvr::Image& image, const std::string& text, const std::string& import,
                          const nvm::HostCompletion& completion, nvm::RunLimits limits, const std::string& detail,
                          std::uint32_t block, const std::string& label);

// One recorded run with the fakes, or nothing where this platform has no JIT.
// Tiers 1 and 2 lift, form regions and compile at the first arrival, so that
// whatever these short programs can run there does.
std::optional<StartedRun> record_started(const nvr::Image& image, nvm::RunLimits limits, const StartedSetting& setting,
                                         bool reads_cancellable) {
    World world;
    world.state.reads_cancellable = reads_cancellable;
    StartedRun run;
    nvm::TierOptions options;
    options.hint_after = options.search_after = options.region_after = options.native_after = 1;
    nvm::TierCache cache(image, options);
    limits.schedule = &run.schedule;
    limits.tier = setting.tier;
    limits.jit = setting.jit;
    limits.tier_cache = setting.tier == 0 ? nullptr : &cache;
    const auto bindings = world.bind(image);
    try {
        run.trace = nvm::record(image, bindings, std::vector<std::string>{}, limits, &world.clock);
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
    run.text = nvm::write_trace(run.trace);
    run.output = world.console.output();
    run.state = world.state;
    run.statistics = cache.statistics();
    return run;
}

void shadow_started(const nvr::Image& image, const std::string& name, nvm::RunLimits limits, bool reads_cancellable,
                    const std::string& output);

// Records scenario `name` in every tier. Each tier gives tier 0's trace bytes,
// output, steps, schedule, peak heap cells and trap, run after run, and the
// trace replays with no service bound to the same output, steps and bytes.
// Returns the tier-0 run.
StartedRun started_scenario(const Environment& environment, const std::string& name, nvm::RunLimits limits = {},
                            bool reads_cancellable = true) {
    const auto& image = started_image(environment, name);
    std::optional<StartedRun> reference;
    std::size_t settings = 0;
    for (const auto& setting : started_settings()) {
        for (int repeat = 0; repeat < 2; ++repeat) {
            auto run = record_started(image, limits, setting, reads_cancellable);
            if (!run) {
                check(setting.jit == jit::Mode::On, name + ", " + setting.label + ": runs");
                continue;
            }
            if (repeat == 0) {
                ++settings;
                const auto& statistics = run->statistics;
                std::cout << name << ", " << setting.label << ": steps " << run->trace.steps << ", lifted "
                          << statistics.steps.lifted << ", in regions " << statistics.steps.region << ", regions "
                          << statistics.regions << ", compiled " << statistics.jit_compiled << "\n";
            }
            if (!reference) {
                reference = std::move(run);
                continue;
            }
            const auto label = name + ", " + setting.label + (repeat == 0 ? "" : ", repeated");
            check_equal(run->text, reference->text, label + ": the trace bytes");
            check_equal(run->output, reference->output, label + ": the output");
            check_equal(run->trace.steps, reference->trace.steps, label + ": the steps");
            check(run->schedule == reference->schedule, label + ": the scheduling decisions");
            check_equal(run->trace.peak_heap_cells, reference->trace.peak_heap_cells, label + ": the peak heap cells");
            check(run->trace.trap.kind == reference->trace.trap.kind && run->trace.trap.detail == reference->trace.trap.detail &&
                      run->trace.trap.function == reference->trace.trap.function &&
                      run->trace.trap.block == reference->trace.trap.block,
                  label + ": the trap");
        }
    }
    check(settings >= 3, name + ": ran in at least tiers 0, 1 and 2");
    const auto parsed = nvm::read_trace(reference->text);
    check_equal(nvm::write_trace(parsed), reference->text, name + ": the trace reads back to the same bytes");
    nvm::StringSink output;
    nvm::StringSink error;
    // The heap and step limits are not in a trace's settings: the replay is given the run's.
    nvm::RunLimits replay_limits;
    replay_limits.max_heap_cells = limits.max_heap_cells;
    replay_limits.max_steps = limits.max_steps;
    const auto replayed = nvm::replay(image, parsed, std::vector<std::string>{}, replay_limits, [&](const nvm::TraceEntry& entry) {
        nvm::replay_console_output(entry.import, entry.version, entry.arguments, entry.completion, output, error);
    });
    check(replayed.matches, name + ": the trace replays: " + replayed.difference);
    check_equal(output.contents(), reference->output, name + ": the replay prints what the run printed");
    check_equal(nvm::write_trace(replayed.trace), reference->text, name + ": the replay records the same trace");
    check_equal(replayed.trace.steps, reference->trace.steps, name + ": the replay's steps");
    shadow_started(image, name, limits, reads_cancellable, reference->output);
    return std::move(*reference);
}

// The scenario at tier 2 under the shadow-run oracle (NEURA_TIER_CHECK=2):
// no difference and the output of the recorded run. The oracle compares the
// scheduler fields it knows; it does not yet compare the started records
// themselves.
void shadow_started(const nvr::Image& image, const std::string& name, nvm::RunLimits limits, bool reads_cancellable,
                    const std::string& output) {
    World world;
    world.state.reads_cancellable = reads_cancellable;
    std::vector<std::string> reports;
    std::vector<std::string> notices;
    nvm::TierShadowHooks hooks;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = [&](const std::string& text) { notices.push_back(text); };
    nvm::TierCache cache(image, {});
    limits.tier = 2;
    limits.tier_cache = &cache;
    limits.tier_shadow = &hooks;
    const auto bindings = world.bind(image);
    nvm::run(image, bindings, std::vector<std::string>{}, limits, &world.clock);
    check(reports.empty(), name + ", under the shadow oracle: no difference" + (reports.empty() ? "" : ": " + reports[0]));
    check(notices.empty(), name + ", under the shadow oracle: no notice" + (notices.empty() ? "" : ": " + notices[0]));
    check(hooks.syncs > 0, name + ", under the shadow oracle: it reached sync points");
    check_equal(world.console.output(), output, name + ", under the shadow oracle: the output");
}

std::size_t occurrences(const std::string& text, const std::string& part) {
    std::size_t count = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++count;
    return count;
}

void check_trap(const StartedRun& run, nvm::TrapKind kind, const std::string& detail, const std::string& label) {
    check(!run.trace.outcome.completed && run.trace.trap.kind == kind, label + ": traps with " +
                                                                           std::string(nvm::describe(kind)) + ", got " +
                                                                           run.text);
    check(run.trace.trap.detail.find(detail) != std::string::npos,
          label + ": the detail '" + run.trace.trap.detail + "' mentions '" + detail + "'");
}

} // namespace

// A state that a run with started requests left (ReusableRunner): the next run
// is the run on a new state, whatever the first one had taken, dropped,
// cancelled or left at its end.
NEURA_TEST(concurrency, a_run_after_one_with_started_requests_is_a_run_on_a_new_state) {
    std::vector<std::string> names;
    for (const auto& file : std::filesystem::directory_iterator(environment.source_dir / "tests" / "backend" /
                                                                "concurrency-io" / "started")) {
        names.push_back(file.path().stem().string());
    }
    std::sort(names.begin(), names.end());
    std::size_t kept = 0;
    for (const auto& name : names) {
        const auto& image = started_image(environment, name);
        for (const auto& setting : started_settings()) {
            nvm::TierOptions options;
            options.hint_after = options.search_after = options.region_after = options.native_after = 1;
            nvm::TierCache cache(image, options);
            const auto run = [&](nvm::ReusableRunner* runner, bool reads_cancellable) {
                World world;
                world.state.reads_cancellable = reads_cancellable;
                nvm::RunLimits limits;
                limits.max_steps = 20'000; // Some of the programs loop without end.
                if (runner) {
                    limits.tier = setting.tier;
                    limits.jit = setting.jit;
                    limits.tier_cache = setting.tier == 0 ? nullptr : &cache;
                } else {
                    limits.tier = 0;
                }
                const auto bindings = world.bind(image);
                Run done;
                done.result = runner ? runner->run(image, bindings, limits, &world.clock)
                                     : nvm::run(image, bindings, {}, limits, &world.clock);
                done.output = world.console.output() + "\ncompleted " + joined(world.state.completed) + "\ncancelled " +
                              joined(world.state.cancelled) + "\nclosed " + joined(world.state.closed);
                return done;
            };
            try {
                nvm::ReusableRunner runner;
                // The other programs would wait for a read that nothing ends.
                const bool either = name == "orphan" || name == "loop-drop";
                for (const bool reads_cancellable : {true, !either, true}) {
                    const auto expected = run(nullptr, reads_cancellable);
                    const auto actual = run(&runner, reads_cancellable);
                    const auto label = name + ", " + setting.label;
                    check_equal(actual.output, expected.output, label + ": the output");
                    check_equal(actual.result.completed, expected.result.completed, label + ": the outcome");
                    check_equal(actual.result.status, expected.result.status, label + ": the status");
                    check(actual.result.trap.kind == expected.result.trap.kind &&
                              actual.result.trap.detail == expected.result.trap.detail &&
                              actual.result.trap.function == expected.result.trap.function &&
                              actual.result.trap.block == expected.result.trap.block,
                          label + ": the trap");
                    check_equal(actual.result.steps, expected.result.steps, label + ": the steps");
                    check_equal(actual.result.host_requests, expected.result.host_requests, label + ": the requests");
                    check_equal(actual.result.peak_heap_cells, expected.result.peak_heap_cells, label + ": the peak heap cells");
                    check_equal(actual.result.peak_pending_requests, expected.result.peak_pending_requests,
                                label + ": the peak pending requests");
                    kept += runner.held().handles != 0;
                }
            } catch (const std::invalid_argument&) {
                check(setting.jit == jit::Mode::On, name + ", " + setting.label + ": runs");
            }
        }
    }
    check(kept > names.size(), "states kept of runs with started requests: " + std::to_string(kept));
}

NEURA_TEST(concurrency, a_started_request_keeps_its_answer_until_its_task_takes_it) {
    {
        const auto run = started_scenario(environment, "wait-take");
        check_equal(run.output, std::string("0\n50\n"), "wait-take: the outcome and the length taken");
        check(run.text.starts_with("neura-trace 4\n"), "a run that starts a request writes trace version 4");
        check(run.text.find("\nrequest neura.net.read 2 [5, 1000, 0] task 0 tick 0 cancellable started\n") !=
                  std::string::npos,
              "the started request's line: " + run.text);
        check(run.text.find("\nrequest neura.net.close 1 [5] task 0 tick 0\nok 0\n") != std::string::npos,
              "a request that was not started has no flag");
        check_equal(occurrences(run.text, " started\n"), std::size_t{1}, "one started request");
    }
    {
        // A service that does not overlap answers at once; the answer is kept.
        const auto run = started_scenario(environment, "request-operations");
        check_equal(run.output, std::string("x\n"), "request-operations: the start wrote x");
        check(run.trace.outcome.completed && run.trace.outcome.status == 0, "request-operations completes");
        check(run.text.find("\nrequest neura.console.write_line 1 [\"x\"] task 0 tick 0 started\nok 0\n") !=
                  std::string::npos,
              "a started request without a mode: " + run.text);
    }
    {
        const auto run = started_scenario(environment, "take-early");
        check_trap(run, nvm::TrapKind::InvalidTaskOperation, "started host request taken before it completed",
                   "take-early");
        check(run.trace.trap.function == 0 && run.trace.trap.block == 1, "the trap names the take's block");
        check_equal(nvm::exit_status(run.trace.trap), 132, "take-early: the status of an invalid task operation");
    }
    {
        const auto run = started_scenario(environment, "cancel");
        check_equal(run.output, std::to_string(1 | (std::uint64_t{15} << 32)) + "\n",
                    "cancel: the wait reports error 15 (Cancelled)");
        check_equal(occurrences(run.text, " cancelled\n"), std::size_t{1}, "cancel: one cancelled delivery");
        check_equal(run.state.cancel_attempts, std::size_t{1}, "cancel: a second cancel sends nothing");
    }
    {
        const auto run = started_scenario(environment, "cancel-after");
        check_equal(run.output, std::string("0\n"), "cancel-after: the answer of socket 0 is empty");
        check_equal(occurrences(run.text, " cancelled\n"), std::size_t{0}, "cancel-after: nothing is cancelled");
        check_equal(run.state.cancel_attempts, std::size_t{0}, "cancel-after: no cancel reaches the provider");
    }
    {
        const auto run = started_scenario(environment, "failed-take");
        // The wait that reported the error released the record.
        check_trap(run, nvm::TrapKind::InvalidTaskOperation, "not a started host request", "failed-take");
    }
}

NEURA_TEST(concurrency, a_started_request_ends_with_the_task_that_started_it) {
    {
        const auto run = started_scenario(environment, "orphan");
        check_equal(run.output, std::string("x\n"), "orphan: the run completes");
        check(run.state.cancelled == std::vector<std::int64_t>{5}, "orphan: the read was cancelled");
    }
    {
        // Not cancellable: the request stays in flight, unanswered, and the
        // run ends without it.
        const auto run = started_scenario(environment, "orphan", {}, false);
        check_equal(run.output, std::string("x\n"), "orphan, not cancellable: the run completes");
        check(run.state.cancelled.empty(), "orphan, not cancellable: nothing was cancelled");
        check(run.text.find(" overlapping started\nabandoned\n") != std::string::npos,
              "orphan, not cancellable: the request is abandoned: " + run.text);
    }
    {
        const auto run = started_scenario(environment, "orphan-delivered");
        check_equal(run.output, std::string("x\n"), "orphan-delivered: the run completes");
    }
    {
        const auto run = started_scenario(environment, "untaken-deadlock");
        check_trap(run, nvm::TrapKind::Deadlock, "all tasks are parked", "untaken-deadlock");
        check(run.text.find("\ndeliver ") != std::string::npos, "untaken-deadlock: the answer was delivered first");
    }
}

NEURA_TEST(concurrency, a_started_request_counts_toward_the_pending_request_limit_until_it_is_taken) {
    nvm::RunLimits two;
    two.max_pending_requests = 2;
    nvm::RunLimits three;
    three.max_pending_requests = 3;
    check_trap(started_scenario(environment, "limit", two), nvm::TrapKind::RequestLimit,
               "starting another host request", "limit at 2");
    check_equal(started_scenario(environment, "limit", three).output, std::string("x\n"), "limit at 3");
    check_equal(started_scenario(environment, "limit-taken", two).output, std::string("x\n"), "limit-taken at 2");
    check_trap(started_scenario(environment, "limit-plain", two), nvm::TrapKind::RequestLimit,
               "issuing another overlapping host request", "limit-plain at 2");
    check_equal(started_scenario(environment, "limit-plain", three).output, std::string("x\n"), "limit-plain at 3");
}

NEURA_TEST(concurrency, a_started_request_costs_8_cells_and_its_answer_is_charged_when_taken) {
    const auto peak = [&](const std::string& name, nvm::RunLimits limits = {}) {
        return started_scenario(environment, name, limits);
    };
    const auto none = peak("cells-none");
    const auto held = peak("cells-held");
    check_equal(held.trace.peak_heap_cells - none.trace.peak_heap_cells, std::uint64_t{8},
                "a delivered, untaken request costs 8 cells");
    // Concurrency.md section 10.3: a 65,540-byte answer delivered and
    // never taken is host data, not heap cells; taken, it is. The reported
    // peak is the larger of the heap's and the held answers' (a run needs a
    // limit that holds both, since --max-held-answer-cells defaults to the
    // heap limit), so the untaken answer shows as its own 65,541 cells, which
    // are the held mark and not a heap cell: the limits below show it.
    const auto baseline = peak("answer-none");
    const auto untaken = peak("answer-untaken");
    const auto taken = peak("answer-taken");
    std::cout << "peak heap cells: answer-none " << baseline.trace.peak_heap_cells << ", answer-untaken "
              << untaken.trace.peak_heap_cells << ", answer-taken " << taken.trace.peak_heap_cells << "\n";
    check_equal(untaken.trace.peak_heap_cells, std::uint64_t{65'541}, "the untaken answer is reported as its held cells");
    check(taken.trace.peak_heap_cells >= baseline.trace.peak_heap_cells + 65'540,
          "the taken answer is in the peak heap cells");
    // A heap limit that the untaken answer's record fits under, with the
    // held-answer limit raised above the answer (by default it is the heap
    // limit): the answer costs no heap cells, and the take converts it and
    // traps, as a fault of the taking task at the take.
    nvm::RunLimits small;
    small.max_heap_cells = baseline.trace.peak_heap_cells + 8 + 1'000;
    small.max_held_answer_cells = 100'000;
    check(peak("answer-untaken", small).trace.outcome.completed, "the untaken answer fits under the limit");
    const auto converted = peak("answer-taken", small);
    check_trap(converted, nvm::TrapKind::HeapLimit, "(task 0", "answer-taken under the limit");
    check(converted.trace.trap.function == 0 && converted.trace.trap.block == 3, "the trap names the take's block");
    // Two such answers delivered before either is taken, then taken one after
    // the other with the first dropped before the second take. The heap never
    // holds both (a limit under the held cells completes when the held limit
    // is raised), yet --max-held-answer-cells defaults to the heap limit, so
    // the run needs a limit over both answers: the reported peak is the held
    // cells (65,541 + 65,551), and it is a limit the run completes in, while one
    // cell less traps at the second take on the held answers. Each call runs
    // tiers 0, 1, 2 and 2 with the JIT, and the shadow oracle.
    const auto both = peak("answers-held");
    check(both.trace.outcome.completed, "answers-held completes");
    check_equal(both.trace.peak_heap_cells, std::uint64_t{65'541 + 65'551}, "the reported peak holds both held answers");
    nvm::RunLimits heap_only;
    heap_only.max_heap_cells = 100'000;
    heap_only.max_held_answer_cells = 200'000;
    check(peak("answers-held", heap_only).trace.outcome.completed, "the heap alone needs under 100,000 cells");
    nvm::RunLimits at_peak;
    at_peak.max_heap_cells = both.trace.peak_heap_cells;
    const auto completed = peak("answers-held", at_peak);
    check(completed.trace.outcome.completed, "answers-held completes with the reported peak as its heap limit");
    check_equal(completed.output, both.output, "the same output at the reported peak");
    at_peak.max_heap_cells = both.trace.peak_heap_cells - 1;
    check_trap(peak("answers-held", at_peak), nvm::TrapKind::HeapLimit, "held host answers exceed",
               "answers-held one cell under the reported peak");
    // The record's 8 cells are checked at the start, before anything changes.
    nvm::RunLimits tight;
    tight.max_heap_cells = none.trace.peak_heap_cells + 7;
    const auto refused = peak("cells-held", tight);
    check_trap(refused, nvm::TrapKind::HeapLimit, "(task 0", "cells-held 7 cells above cells-none");
    check(refused.trace.trap.function == 0 && refused.trace.trap.block == 0, "the trap names the start's block");
    check(refused.text.find("\nrequest ") == std::string::npos, "the refused start issued no request");
    tight.max_heap_cells = none.trace.peak_heap_cells + 8;
    check(peak("cells-held", tight).trace.outcome.completed, "cells-held 8 cells above cells-none completes");
}

NEURA_TEST(concurrency, a_select_waits_for_a_started_request_beside_a_channel) {
    check_equal(started_scenario(environment, "select-parked").output, std::string("0\n0\n50\n"),
                "select-parked: the delivery commits the request arm, then the wait and the take");
    check_equal(started_scenario(environment, "select-rotation").output, std::string("0\n1\n7\n0\n0\n0\n"),
                "select-rotation: ready arms rotate, and handle 0 is always ready");
    const auto cancelled = std::to_string(1 | (std::uint64_t{2} << 32));
    const auto error = std::to_string(1 | (std::uint64_t{15} << 32));
    check_equal(started_scenario(environment, "select-cancelled").output,
                cancelled + "\n0\n" + error + "\nx\n",
                "select-cancelled: Cancelled on the channel arm, the request arm by its answer");
    for (const std::uint64_t quantum : {1ULL, 1024ULL}) {
        nvm::RunLimits limits;
        limits.task_quantum = quantum;
        check_equal(started_scenario(environment, "scope-cancel", limits).output, error + "\nx\n",
                    "scope-cancel at quantum " + std::to_string(quantum));
    }
}

NEURA_TEST(concurrency, the_trace_of_a_started_request_is_version_4_and_its_replay_checks_the_flag) {
    const auto run = started_scenario(environment, "wait-take");
    const auto diverges = [&](const std::function<void(nvm::Trace&)>& change, const std::string& expected) {
        auto trace = nvm::read_trace(run.text);
        change(trace);
        const auto replayed =
            nvm::replay(started_image(environment, "wait-take"), trace, std::vector<std::string>{}, {});
        check(!replayed.matches, expected + ": must not replay");
        check(replayed.difference.find(expected) != std::string::npos,
              "the difference '" + replayed.difference + "' mentions '" + expected + "'");
    };
    diverges([](nvm::Trace& trace) { trace.entries.at(0).started = false; },
             "request 0 (neura.net.read) was started where the trace recorded a request that was not");
    diverges([](nvm::Trace& trace) { trace.entries.at(1).started = true; },
             "request 1 (neura.net.close) was not started where the trace recorded a started request");

    const auto rejects = [](const std::string& text, std::size_t line, const std::string& message) {
        try {
            nvm::read_trace(text);
        } catch (const nvm::TraceFormatError& failure) {
            check_equal(failure.line, line, "the line of '" + message + "'");
            check(std::string(failure.what()).find(message) != std::string::npos,
                  "'" + std::string(failure.what()) + "' mentions '" + message + "'");
            return;
        }
        fail("accepted: " + text);
    };
    const std::string settings = "settings quantum 1 max-tasks 2 max-queued-messages 3 max-pending-requests 4\n";
    rejects("neura-trace 3\n" + settings + "request a.b 1 [] task 0 tick 0 started\nok 0\noutcome completed 0\n", 3,
            "'started' requires trace version 4");
    rejects("neura-trace 3\n" + settings + "request a.b 1 [] task 0 tick 0 cancellable started\nok 0\n", 3,
            "'started' requires trace version 4");
    rejects("neura-trace 4\n" + settings + "request a.b 1 [] task 0 tick 0 started cancellable\nok 0\n", 3,
            "unexpected text 'cancellable'");
    rejects("neura-trace 4\n" + settings + "request a.b 1 [] task 0 tick 0 sideways\nok 0\n", 3,
            "expected 'overlapping', 'cancellable', 'started', or the end of the line");
    // The next version after the newest this reader accepts.
    rejects("neura-trace " + std::to_string(nvm::trace_file_version + 1) + "\n", 1,
            "unsupported trace version " + std::to_string(nvm::trace_file_version + 1) + "; expected 1 through " +
                std::to_string(nvm::trace_file_version));
    // Version 4 reads back. A trace with no started request is written as
    // version 3, the lowest that holds it.
    const auto text = "neura-trace 4\n" + settings +
                      "request a.b 1 [] task 0 tick 0 cancellable started\nok 0\nrequest c.d 1 [] task 0 tick 0 started\n"
                      "error 7\ndeliver 0 0 cancelled\noutcome completed 0\n";
    const auto trace = nvm::read_trace(text);
    check(trace.entries.at(0).started && trace.entries.at(0).mode == 2 && trace.entries.at(1).started &&
              trace.entries.at(1).mode == 0,
          "both started requests");
    check_equal(nvm::write_trace(trace), text, "version 4 survives the round trip");
    auto plain = trace;
    for (auto& entry : plain.entries) entry.started = false;
    check(nvm::write_trace(plain).starts_with("neura-trace 3\n"), "without a started request, version 3");
}

NEURA_TEST(concurrency, request_operations_assemble_losslessly_and_need_nvr_1_14) {
    std::ifstream file(environment.source_dir / "tests" / "backend" / "concurrency-io" / "started" /
                       "request-operations.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    check_equal(image.minor_version, nvr::first_post_030_minor,
                "an image with request operations, which need 1.14, is written as 1.18");
    check(decompiler::assemble(decompiler::disassemble(image)) == image, "assembly round-trips the operations");
    const auto disassembly = decompiler::disassemble(image);
    for (const auto* name : {"request-start target 0", "request-wait", "request-take target 4", "request-cancel"}) {
        check(disassembly.find(name) != std::string::npos, std::string("the disassembly names ") + name);
    }
    // The assembler refuses the operations under an older header.
    auto older = text;
    older.replace(older.find("nvr 1.14"), 8, "nvr 1.13");
    try {
        decompiler::assemble(older);
        fail("the assembler accepted request operations in an NVR 1.13 image");
    } catch (const std::exception& error) {
        check(std::string(error.what()).find("started host request operations require NVR 1.14") != std::string::npos,
              std::string("the assembler's reason: ") + error.what());
    }
    // The loader refuses an image that declares the last released minor,
    // 1.9, and uses them. The copy is the image as a 1.9 writer would lay it
    // out: the minor version is the u16 at byte 6 of the 24-byte header, and
    // the TRNS section ends without the retained Cell layout count that 1.11
    // added (here 0), so the sections after it move 4 bytes back.
    const auto refuses_as_released = [](std::vector<std::uint8_t> bytes, const std::string& what) {
        const auto u32_at = [&](std::size_t at) {
            return static_cast<std::uint32_t>(bytes.at(at)) | static_cast<std::uint32_t>(bytes.at(at + 1)) << 8 |
                   static_cast<std::uint32_t>(bytes.at(at + 2)) << 16 | static_cast<std::uint32_t>(bytes.at(at + 3)) << 24;
        };
        const auto add_u64_at = [&](std::size_t at, std::int64_t delta) {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < 8; ++i) value |= static_cast<std::uint64_t>(bytes.at(at + i)) << (8 * i);
            value = static_cast<std::uint64_t>(static_cast<std::int64_t>(value) + delta);
            for (std::size_t i = 0; i < 8; ++i) bytes.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
        };
        bytes.at(6) = static_cast<std::uint8_t>(nvr::released_minor_version);
        bytes.at(7) = 0;
        const auto count = u32_at(12);
        std::size_t trns_end = 0;
        for (std::uint32_t record = 0; record < count; ++record) {
            const auto at = 24 + std::size_t{record} * 24;
            if (std::string(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                            bytes.begin() + static_cast<std::ptrdiff_t>(at + 4)) == "TRNS") {
                std::uint64_t offset = 0, size = 0;
                for (std::size_t i = 0; i < 8; ++i) offset |= static_cast<std::uint64_t>(bytes.at(at + 8 + i)) << (8 * i);
                for (std::size_t i = 0; i < 8; ++i) size |= static_cast<std::uint64_t>(bytes.at(at + 16 + i)) << (8 * i);
                trns_end = static_cast<std::size_t>(offset + size);
                check_equal(u32_at(trns_end - 4), std::uint32_t{0}, what + ": no retained Cell layout");
                add_u64_at(at + 16, -4);
            } else if (trns_end != 0) {
                add_u64_at(at + 8, -4);
            }
        }
        check(trns_end != 0, what + ": the image has a TRNS section");
        bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(trns_end - 4),
                    bytes.begin() + static_cast<std::ptrdiff_t>(trns_end));
        add_u64_at(16, -4);
        try {
            nvr::load(bytes);
            fail(what + ": loaded as NVR 1.9");
        } catch (const nvr::LoadError& error) {
            check(error.kind == nvr::LoadError::Kind::Malformed &&
                      std::string(error.what()).find("uses NVR 1.14 features but declares 1.9") != std::string::npos,
                  what + ": " + error.what());
        }
    };
    refuses_as_released(nvr::encode(image), "request operations");
    // A request select arm alone needs 1.14 too.
    auto arm_only = image;
    auto& exits = arm_only.functions.at(0).blocks;
    for (std::size_t block = 0; block < exits.size(); ++block) {
        auto& exit = exits[block].exits.at(0);
        if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler != nvr::SchedulerOp::Select) {
            exit = nvr::Exit{};
            exit.kind = nvr::ExitKind::Continue;
            exit.resume = static_cast<std::uint32_t>(block + 1);
        }
    }
    arm_only.minor_version = 5;
    const auto arm_bytes = nvr::encode(arm_only);
    check_equal(nvr::load(arm_bytes).minor_version, nvr::first_post_030_minor,
                "a request arm, which needs 1.14, is written as 1.18");
    refuses_as_released(arm_bytes, "a request select arm");
    // An image without them keeps its version.
    auto without = arm_only;
    without.functions.at(0).blocks.at(2).exits.at(0) = without.functions.at(0).blocks.at(1).exits.at(0);
    without.functions.at(0).blocks.at(2).exits.at(0).resume = 3;
    check_equal(nvr::load(nvr::encode(without)).minor_version, std::uint16_t{5},
                "without request operations or arms the version stays");
}

// What releases a started record, the answers that cannot
// be observed, duplicate request arms, collection while a task is parked on
// a request, and a cancel that meets an answer not yet delivered.
namespace {

void diverges_with_answer(const nvr::Image& image, const std::string& text, const std::string& import,
                          const nvm::HostCompletion& completion, nvm::RunLimits limits, const std::string& detail,
                          std::uint32_t block, const std::string& label) {
    auto trace = nvm::read_trace(text);
    const auto entry = std::ranges::find_if(trace.entries, [&](const nvm::TraceEntry& item) { return item.import == import; });
    if (entry == trace.entries.end()) {
        fail(label + ": no " + import + " request in the trace");
        return;
    }
    entry->completion = completion;
    nvm::RunLimits replay_limits;
    replay_limits.max_heap_cells = limits.max_heap_cells;
    const auto replayed = nvm::replay(image, trace, std::vector<std::string>{}, replay_limits);
    check(!replayed.matches, label + ": the edited trace does not replay");
    std::cout << label << ": " << replayed.difference << "\n";
    const auto& trap = replayed.trace.trap;
    check(trap.kind == nvm::TrapKind::InvalidCompletion && trap.detail.find(detail) != std::string::npos,
          label + ": the trap '" + trap.detail + "' mentions '" + detail + "'");
    check(trap.detail.find("(task 0") != std::string::npos, label + ": the trap is task 0's");
    check(trap.function == 0 && trap.block == block,
          label + ": the trap names block " + std::to_string(block) + ", got " + std::to_string(trap.block));
}

} // namespace

NEURA_TEST(concurrency, a_failed_wait_or_a_drop_releases_a_started_request_and_kills_its_handle) {
    const auto error = [](std::uint64_t code) { return std::to_string(1 | (code << 32)) + "\n"; };
    {
        const auto run = started_scenario(environment, "release-failed-wait");
        check_equal(run.output, error(nvm::host_error::cancelled), "release-failed-wait: the error is reported once");
        check_trap(run, nvm::TrapKind::InvalidTaskOperation, "not a started host request", "release-failed-wait");
        check(run.trace.trap.block == 5, "release-failed-wait: the second wait traps");
    }
    {
        nvm::RunLimits limits;
        limits.task_quantum = 1;
        const auto run = started_scenario(environment, "release-delivered-error", limits);
        check_equal(run.output, error(nvm::host_error::connection_refused),
                    "release-delivered-error: the delivered error is reported");
        check_trap(run, nvm::TrapKind::InvalidTaskOperation, "not a started host request", "release-delivered-error");
        check(run.trace.trap.block == 5, "release-delivered-error: the take after the wait traps");
    }
    {
        nvm::RunLimits limits;
        limits.task_quantum = 1;
        const auto run = started_scenario(environment, "drop-pending", limits);
        check_trap(run, nvm::TrapKind::InvalidTaskOperation, "not a started host request", "drop-pending");
        check(run.state.cancelled == std::vector<std::int64_t>{5}, "drop-pending: the dropped read was cancelled");
        check_equal(occurrences(run.text, " cancelled\n"), std::size_t{1},
                    "drop-pending: its cancelled answer was delivered (and dropped): " + run.text);
    }
    check_trap(started_scenario(environment, "drop-delivered"), nvm::TrapKind::InvalidTaskOperation,
               "not a started host request", "drop-delivered");
    // A drop of handle 0 does nothing (the twin's last operation).
    check_equal(started_scenario(environment, "request-operations").output, std::string("x\n"), "request-operations");
}

NEURA_TEST(concurrency, loops_of_released_started_requests_run_in_bounded_heap_and_pending_requests) {
    struct Loop {
        std::string name;
        std::uint64_t quantum;
        bool cancellable;
    };
    for (const auto& loop : {Loop{"loop-cancel", 1024, true}, Loop{"loop-fail", 1024, true},
                             Loop{"loop-drop", 1, true}, Loop{"loop-drop", 1, false}}) {
        const auto label = loop.name + (loop.cancellable ? "" : ", not cancellable") + ", quantum " +
                           std::to_string(loop.quantum);
        std::uint64_t peak = 0;
        for (const std::uint64_t steps : {45'000ULL, 90'000ULL}) {
            nvm::RunLimits limits;
            limits.task_quantum = loop.quantum;
            limits.max_pending_requests = 2;
            limits.max_steps = steps;
            const auto run = started_scenario(environment, loop.name, limits, loop.cancellable);
            check_trap(run, nvm::TrapKind::StepLimit, "", label + ", " + std::to_string(steps) + " steps");
            const auto starts = std::ranges::count_if(run.trace.entries,
                                                      [](const nvm::TraceEntry& entry) { return entry.started; });
            std::cout << label << ", " << steps << " steps: " << starts << " started requests, peak heap cells "
                      << run.trace.peak_heap_cells << "\n";
            check(starts >= 10'000, label + ": at least 10,000 iterations ran");
            if (peak == 0) peak = run.trace.peak_heap_cells;
            check_equal(run.trace.peak_heap_cells, peak, label + ": the peak heap cells stay flat");
        }
    }
    // Without a scheduling point at every iteration, dropped requests that
    // are still in flight count, and the limit is reached.
    nvm::RunLimits limits;
    limits.max_pending_requests = 2;
    limits.max_steps = 45'000;
    check_trap(started_scenario(environment, "loop-drop", limits, false), nvm::TrapKind::RequestLimit,
               "starting another host request", "loop-drop, not cancellable, quantum 1024");
}

NEURA_TEST(concurrency, an_answer_a_started_request_cannot_take_traps_where_it_is_observed) {
    // An exit where neura.process.exit answers ends the run as the plain path does.
    const auto exit = started_scenario(environment, "exit-started");
    check(exit.trace.outcome.completed && exit.trace.outcome.status == 3, "exit-started: the run ends with status 3");
    check(exit.output.empty() && exit.text.find("\nexit 3\n") != std::string::npos, "exit-started: " + exit.text);
    // An exit or a too-wide error answering a read is not valid: the edited
    // trace stops where the run observes it, in the owning task.
    struct Case {
        std::string name;
        std::uint64_t quantum;
        std::uint32_t block;
    };
    for (const auto& item : {Case{"cancel", 1024, 3}, Case{"select-parked", 1024, 4}, Case{"delivered-first", 1, 2},
                             Case{"take-delivered", 1, 2}}) {
        nvm::RunLimits limits;
        limits.task_quantum = item.quantum;
        const auto run = started_scenario(environment, item.name, limits);
        const auto& image = started_image(environment, item.name);
        diverges_with_answer(image, run.text, "neura.net.read", nvm::HostCompletion::terminate(3), limits,
                             "invalid process exit completion", item.block, item.name + " answered by an exit");
        if (item.name != "take-delivered") {
            diverges_with_answer(image, run.text, "neura.net.read",
                                 nvm::HostCompletion::failed(HostValue{99'999'999'999ULL, {}, {}}), limits,
                                 "numeric completion exceeds its width", item.block,
                                 item.name + " answered by a wide error");
        }
    }
}

NEURA_TEST(concurrency, the_first_of_several_request_arms_on_one_request_commits) {
    for (const std::uint64_t quantum : {1ULL, 1024ULL}) {
        nvm::RunLimits limits;
        limits.task_quantum = quantum;
        check_equal(started_scenario(environment, "dup-arms", limits).output, std::string("0\n"),
                    "dup-arms at quantum " + std::to_string(quantum));
    }
}

NEURA_TEST(concurrency, collection_spares_a_task_parked_on_a_started_request) {
    // A heap-limit sweep while task 0 is parked on a request arm, or in
    // request-wait, and task 1 makes 1,604 cells of garbage: at each limit
    // every tier ends the same way, and limits below the garbage complete,
    // so collections ran during the park.
    for (const std::string name : {"gc-parked-arm", "gc-parked-wait"}) {
        const auto& image = started_image(environment, name);
        const auto free_run = started_scenario(environment, name);
        check_equal(free_run.output, std::string("50\nx\n"), name + ": the unconstrained run");
        std::uint64_t smallest = 0;
        for (std::uint64_t limit = 100; limit <= free_run.trace.peak_heap_cells + 50; limit += 13) {
            nvm::RunLimits limits;
            limits.max_heap_cells = limit;
            std::optional<StartedRun> first;
            for (const auto& setting : started_settings()) {
                auto run = record_started(image, limits, setting, true);
                if (!run) continue;
                if (!first) {
                    first = std::move(run);
                    continue;
                }
                const auto label = name + " at " + std::to_string(limit) + " cells, " + setting.label;
                check_equal(run->text, first->text, label + ": the trace");
                check_equal(run->output, first->output, label + ": the output");
                check(run->trace.trap.kind == first->trace.trap.kind && run->trace.trap.block == first->trace.trap.block,
                      label + ": the outcome");
            }
            if (first->trace.outcome.completed && smallest == 0) smallest = limit;
            if (first->trace.outcome.completed) {
                check_equal(first->output, free_run.output, name + " at " + std::to_string(limit) + ": the output");
            }
        }
        std::cout << name << ": peak heap cells " << free_run.trace.peak_heap_cells
                  << ", smallest limit in the sweep that completes " << smallest << "\n";
        check(smallest != 0 && smallest < 1'604, name + ": completes under a limit below the garbage made");
    }
}

NEURA_TEST(concurrency, a_cancel_that_meets_an_undelivered_answer_gets_the_answer) {
    const auto run = started_scenario(environment, "cancel-completed");
    check_equal(run.output, std::string("0\n0\n"), "cancel-completed: the wait reports success and the take is empty");
    check_equal(occurrences(run.text, " cancelled\n"), std::size_t{1}, "cancel-completed: the delivery is marked");
    check_equal(run.state.cancel_attempts, std::size_t{0}, "cancel-completed: the provider had nothing to cancel");
}

NEURA_TEST(concurrency, the_shadow_oracle_reports_a_difference_in_a_started_request) {
    // A named string: GCC 14 warns (-Wdangling-reference) about a temporary
    // argument, though the image lives in started_image's table.
    const std::string name = "wait-take";
    const auto& image = started_image(environment, name);
    World world;
    std::vector<std::string> reports;
    nvm::TierShadowHooks hooks;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.perturb = nvm::TierShadowHooks::Perturb::StartedRequest;
    hooks.at_step = 0;
    nvm::TierOptions options;
    options.hint_after = options.search_after = options.region_after = options.native_after = 1;
    nvm::TierCache cache(image, options);
    nvm::RunLimits limits;
    limits.tier = 2;
    limits.tier_cache = &cache;
    limits.tier_shadow = &hooks;
    nvm::run(image, world.bind(image), std::vector<std::string>{}, limits, &world.clock);
    check(hooks.perturbed, "the run's started request was perturbed");
    check_equal(reports.size(), std::size_t{1}, "one report");
    if (!reports.empty()) {
        std::cout << reports.front();
        check(reports.front().find("started host request 0 cancel sent") != std::string::npos,
              "the report names the started request: " + reports.front());
    }
}

NEURA_TEST(concurrency, the_assembler_refuses_a_request_arm_under_nvr_1_13) {
    std::ifstream file(environment.source_dir / "tests" / "backend" / "concurrency-io" / "started" /
                       "request-operations.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    auto image = decompiler::assemble(text);
    for (auto& block : image.functions.at(0).blocks) {
        auto& exit = block.exits.at(0);
        if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler != nvr::SchedulerOp::Select) {
            const auto resume = exit.resume;
            exit = nvr::Exit{};
            exit.kind = nvr::ExitKind::Continue;
            exit.resume = resume;
        }
    }
    auto older = decompiler::disassemble(image);
    older.replace(older.find("nvr 1.18"), 8, "nvr 1.13");
    try {
        decompiler::assemble(older);
        fail("the assembler accepted a request select arm under NVR 1.13");
    } catch (const std::exception& error) {
        check(std::string(error.what()).find("a request select arm requires NVR 1.14") != std::string::npos,
              std::string("the assembler's reason: ") + error.what());
    }
}

// --max-held-answer-cells: the cells of untaken
// answers are bounded, an answer that would pass the bound is not held (its
// host data goes at delivery), and the owner traps HeapLimit where it looks.
NEURA_TEST(concurrency, the_held_answer_limit_drops_an_answer_that_would_pass_it) {
    {
        // The default is the heap limit: a 65,540-byte answer under 2,000 cells.
        nvm::RunLimits limits;
        limits.max_heap_cells = 2'000;
        const auto run = started_scenario(environment, "hold-big", limits);
        check_trap(run, nvm::TrapKind::HeapLimit, "held host answers exceed 2000 cells", "hold-big");
        check(run.trace.trap.function == 0 && run.trace.trap.block == 2, "hold-big: the parked wait traps at its block");
        check(run.output.empty(), "hold-big: nothing printed");
        // The same run under the default heap limit takes nothing and completes.
        check_equal(started_scenario(environment, "hold-big").output, std::string("0\n"), "hold-big unconstrained");
    }
    {
        // Ten 1-cell answers fit under 10; the eleventh does not.
        nvm::RunLimits limits;
        limits.max_held_answer_cells = 10;
        const auto run = started_scenario(environment, "hold-loop", limits);
        check_trap(run, nvm::TrapKind::HeapLimit, "held host answers exceed 10 cells", "hold-loop");
        check_equal(std::ranges::count_if(run.trace.entries, [](const nvm::TraceEntry& entry) { return entry.started; }),
                    std::ptrdiff_t{11}, "hold-loop: eleven starts, the last one's answer over the limit");
        check(run.text.find(" max-held-answer-cells 10\n") != std::string::npos,
              "hold-loop: the limit is in the settings: " + run.text.substr(0, 160));
        // A replay with another limit diverges: the trace's setting governs.
        auto trace = nvm::read_trace(run.text);
        trace.settings->max_held_answer_cells = 12;
        const auto replayed = nvm::replay(started_image(environment, "hold-loop"), trace, std::vector<std::string>{}, {});
        check(!replayed.matches, "hold-loop: a trace edited to limit 12 does not replay: " + replayed.difference);
        // A stricter edited limit ends the replay early, and the message names
        // the limit the replay ran under.
        trace.settings->max_held_answer_cells = 5;
        const auto stricter = nvm::replay(started_image(environment, "hold-loop"), trace, std::vector<std::string>{}, {});
        check(!stricter.matches && stricter.difference.find("under the trace's max-held-answer-cells 5") !=
                                       std::string::npos &&
                  stricter.difference.find("; the run ended with ") != std::string::npos,
              "hold-loop: a trace edited to limit 5 names it and how the run ended: " + stricter.difference);
        // An answer edited to error 15 (Cancelled) for a request the run never
        // cancelled: a divergence, since error 15 means a cancel reached it.
        auto uncancelled = nvm::read_trace(run.text);
        uncancelled.entries.front().completion = HostCompletion::failed(nvm::HostValue{15, {}, {}});
        const auto refused = nvm::replay(started_image(environment, "hold-loop"), uncancelled,
                                         std::vector<std::string>{}, {});
        check(!refused.matches && refused.difference.find("is answered with error 15 (Cancelled)") != std::string::npos &&
                  refused.difference.find("but the run never cancelled it") != std::string::npos,
              "hold-loop: error 15 without a cancel diverges: " + refused.difference);
    }
    {
        nvm::RunLimits limits;
        limits.max_heap_cells = 2'000;
        limits.task_quantum = 1;
        const auto run = started_scenario(environment, "hold-start", limits);
        check_trap(run, nvm::TrapKind::HeapLimit, "starting a host request: held host answers exceed 2000 cells",
                   "hold-start");
        check(run.trace.trap.block == 3, "hold-start: the second start traps");
        // A drop releases a marked record without a trap: only a task that looks traps.
        check_equal(started_scenario(environment, "hold-drop", limits).output, std::string("x\n"), "hold-drop");
    }
    // The setting belongs to version 4 only.
    try {
        nvm::read_trace("neura-trace 3\nsettings quantum 1 max-tasks 2 max-queued-messages 3 max-pending-requests 4 "
                        "max-held-answer-cells 5\noutcome completed 0\n");
        fail("a version 3 trace accepted max-held-answer-cells");
    } catch (const nvm::TraceFormatError& error) {
        check(std::string(error.what()).find("'max-held-answer-cells' requires trace version 4") != std::string::npos,
              error.what());
    }
}

NEURA_TEST(concurrency, a_collection_under_heap_pressure_leaves_pending_requests_and_their_tasks_intact) {
    // Gap 18 of docs/design/MemorySafety031.md. A pending host request keeps only a slot and a
    // block number (section 2.5), so a collection while one is pending must change nothing a
    // task sees. The collector runs when the live cells reach the limit, so each limit from 1
    // up to the unconstrained run's peak makes it run at other allocations of a run whose tasks
    // wait on overlapping requests. Every limit must either end exactly as the unconstrained run
    // did (output, status, steps, scheduling decisions) or trap on the heap limit, never
    // anything else. A run that completes under a limit below the peak did so only because a
    // collection reclaimed what the unconstrained run held: that is the evidence that the
    // collector ran in it (RunResult has no collection count). Under ASan, which the sanitizer
    // shards use, an entry the collector freed and a pending request or a parked task still
    // used would also be reported.
    for (const std::string scenario : {"order", "mixed", "starve"}) {
        World base_world;
        const auto base = run_scenario(base_world, scenarios(environment), scenario);
        const auto peak = base.result.peak_heap_cells;
        check(base.result.completed, scenario + ": the unconstrained run completes");
        check(peak > 1, scenario + ": the run allocates");
        check(base.result.peak_pending_requests >= 1, scenario + ": a request is pending at some point");
        std::size_t collected = 0;
        for (std::uint64_t limit = 1; limit <= peak; ++limit) {
            World world;
            nvm::RunLimits limits;
            limits.max_heap_cells = limit;
            const auto run = run_scenario(world, scenarios(environment), scenario, limits);
            const auto label = scenario + " at " + std::to_string(limit) + " heap cells";
            World concurrent_world;
            limits.gc = nvm::GCMode::Concurrent;
            const auto tracked = run_scenario(concurrent_world, scenarios(environment), scenario, limits);
            check(tracked.result.completed == run.result.completed && tracked.result.status == run.result.status &&
                  tracked.result.trap.kind == run.result.trap.kind && tracked.result.trap.block == run.result.trap.block &&
                  tracked.result.trap.function == run.result.trap.function && tracked.result.trap.detail == run.result.trap.detail &&
                  tracked.result.host_requests == run.result.host_requests && tracked.result.steps == run.result.steps &&
                  tracked.result.peak_heap_cells == run.result.peak_heap_cells && tracked.output == run.output &&
                  tracked.schedule == run.schedule, label + ": concurrent host and scheduler parity");
            if (run.result.completed) {
                if (limit < peak) ++collected;
                check_equal(run.output, base.output, label + ": output");
                check_equal(run.result.status, base.result.status, label + ": status");
                check_equal(run.result.steps, base.result.steps, label + ": steps");
                check(run.schedule == base.schedule, label + ": scheduling decisions");
            } else {
                check(run.result.trap.kind == nvm::TrapKind::HeapLimit,
                      label + ": ended on the heap limit, not " + run.result.trap.detail);
            }
        }
        check(collected > 0, scenario + ": some limit below the peak completed, so the collector ran");
    }
}

} // namespace neura::testing
