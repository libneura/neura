#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <tuple>

namespace {
using namespace neura;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

using EventKey = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t,
                            std::uint64_t, std::string, std::string>;

struct Observer : nvm::TaskObserver {
    std::vector<EventKey> events;
    void event(const nvm::TaskEvent& event) override {
        events.emplace_back(event.kind, event.tick, event.task, event.other, event.detail, event.where);
    }
};

struct Alternate : nvm::ScheduleChooser {
    std::size_t choose(std::uint64_t tick, std::size_t count) override {
        return tick % 3 == 0 ? count - 1 : 0;
    }
};

struct Output {
    nvm::RunResult result;
    nvm::WorkerHeapReadEvidence evidence;
    std::vector<std::uint64_t> schedule;
    std::vector<EventKey> events;
    std::string text;
};

nvm::RunLimits settings(unsigned quantum, std::uint64_t cap) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = quantum;
    limits.max_steps = cap;
    limits.profile = true;
    return limits;
}

Output run(const nvr::Image& image, unsigned quantum, std::uint64_t cap,
           bool worker, unsigned scenario, bool alternate = false) {
    Output output;
    Observer observer;
    Alternate chooser;
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    auto limits = settings(quantum, cap);
    limits.observer = &observer;
    limits.schedule = &output.schedule;
    if (alternate) limits.chooser = &chooser;
    if (worker) limits.worker_heap_read_evidence = &output.evidence;
    const std::array<std::string, 2> args{"outside the array", "unsupported narrow element"};
    output.result = nvm::run(image, nvm::bind(image, providers), std::span(args).first(scenario), limits);
    output.events = std::move(observer.events);
    output.text = sink.contents();
    return output;
}

nvm::Trace record(const nvr::Image& image, nvm::RunLimits limits, std::span<const std::string> args) {
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    return nvm::record(image, nvm::bind(image, providers), args, limits);
}

void same(const Output& a, const Output& b) {
    const auto& x = a.result;
    const auto& y = b.result;
    check(x.completed == y.completed && x.status == y.status && x.steps == y.steps &&
          x.host_requests == y.host_requests && x.function_steps == y.function_steps &&
          x.peak_heap_cells == y.peak_heap_cells && x.peak_stack_cells == y.peak_stack_cells &&
          x.peak_tasks == y.peak_tasks && x.peak_queued_messages == y.peak_queued_messages,
          "live read changed reference step accounting");
    check(x.trap.kind == y.trap.kind && x.trap.reason == y.trap.reason &&
          x.trap.function == y.trap.function && x.trap.block == y.trap.block &&
          x.trap.detail == y.trap.detail && x.trap.callers == y.trap.callers,
          "live read changed reference trap");
    check(a.schedule == b.schedule && a.events == b.events && a.text == b.text,
          "live read changed task events, schedule or output");
    const auto& e = b.evidence;
    check(e.handoffs <= e.max_reads && e.handoffs == e.settled &&
          e.handoffs == e.reads + e.bounds && !e.refused,
          "worker read did not settle each strict borrow exactly once");
}

void verify(const nvr::Image& image) {
    unsigned reads = 0, bounds = 0, step_limit = 0;
    const std::array<std::string, 1> bad_index{"outside the array"};
    for (unsigned quantum : {1U, 2U, 7U, 1024U}) {
        for (unsigned scenario : {0U, 1U}) {
            for (auto alternate : {false, true}) {
                for (auto cap : {1U, 260U, 100'000U}) {
                    const auto reference = run(image, quantum, cap, false, scenario, alternate);
                    const auto live = run(image, quantum, cap, true, scenario, alternate);
                    same(reference, live);
                    reads += live.evidence.reads;
                    bounds += live.evidence.bounds;
                    if (cap == 1) check(!live.evidence.handoffs &&
                                      live.result.trap.kind == nvm::TrapKind::StepLimit,
                                      "worker executed beyond initial logical credit");
                    if (cap == 260 && live.result.trap.kind == nvm::TrapKind::StepLimit)
                        step_limit += live.evidence.reads;
                    if (cap == 100'000U) {
                        if (scenario == 0) check(live.result.completed && !live.evidence.bounds &&
                                            live.evidence.reads && live.text == "70368744180128 2720 2784\n",
                                            "fixture has no actual native W8 read or lost high bits");
                        else check(live.result.trap.kind == nvm::TrapKind::IndexOutOfBounds &&
                                   live.evidence.bounds == 1, "fixture has no native bounds receipt");
                    }
                }
            }
        }
        const auto narrow = run(image, quantum, 100'000, true, 2);
        same(run(image, quantum, 100'000, false, 2), narrow);
        check(narrow.result.completed && narrow.text == "70\n" && !narrow.evidence.handoffs,
              "a non-W8 array entered the worker borrow");
        auto serial = settings(quantum, 100'000);
        auto live = serial;
        nvm::WorkerHeapReadEvidence evidence;
        live.worker_heap_read_evidence = &evidence;
        for (auto args : {std::span<const std::string>{}, std::span<const std::string>{bad_index}}) {
            const auto original = record(image, serial, args);
            const auto future = record(image, live, args);
            const auto at_record = evidence.handoffs;
            check(nvm::write_trace(original) == nvm::write_trace(future) &&
                  nvm::replay(image, original, args, live).matches &&
                  nvm::replay(image, future, args, serial).matches && evidence.handoffs > at_record,
                  "actual native value/bounds changed recording bytes or cross replay");
        }
    }
    check(reads && bounds && step_limit, "missing actual native value, bounds or tight-credit case");
    std::cout << "actual_reads=" << reads << " native_bounds=" << bounds
              << " reads_before_step_limit=" << step_limit << '\n';
}

void reject_configuration(const nvr::Image& image) {
    nvm::WorkerHeapReadEvidence evidence;
    nvm::ScalarPairEvidence other;
    for (unsigned incompatible : {0U, 1U, 2U}) {
        auto limits = settings(1, 100'000);
        limits.worker_heap_read_evidence = &evidence;
        if (incompatible == 0) limits.tier = 1;
        else if (incompatible == 1) limits.scalar_pair_evidence = &other;
        else limits.background_heap_release = true;
        bool refused = false;
        try { static_cast<void>(record(image, limits, {})); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused && !evidence.handoffs, "unsupported proof combination did not fail closed");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled live read fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled live read fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        reject_configuration(image);
        verify(image);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
