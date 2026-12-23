// Tier 3 beside a task scheduler (docs/runtime/NVM.md, "Tier 3 with tasks"):
// tests/backend/tier/native-tasks.nra and the other task programs of that
// directory with every program native from its first checkpoint, as machine
// code and on the IR interpreter, against tier 0. A run must agree in its
// result or trap with its text, steps, peak heap cells, peak tasks, output,
// requests and every scheduler event with its tick, under many quanta, at
// every step limit, every heap limit and every frame limit; under heap limits
// also in the collections, the live cells and the ticks at the end.
// The `tier3_tasks` suite (backend-tier3-tasks).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"

#include <functional>

namespace neura::testing {
namespace {

using Tier3 = nvm::TierOptions::Tier3;
using Adjust = std::function<void(nvm::RunLimits&)>;

struct Events final : nvm::TaskObserver {
    std::string text;
    void event(const nvm::TaskEvent& e) override {
        text += std::to_string(static_cast<int>(e.kind)) + " tick " + std::to_string(e.tick) + " task " +
                std::to_string(e.task) + " other " + std::to_string(e.other) + ' ' + e.detail + ' ' + e.where + '\n';
    }
};

nvm::TierOptions native_options(Tier3 mode) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = mode;
    options.native_after = 1;
    options.record_statistics = true;
    return options;
}

struct TaskRun {
    Captured captured;
    std::string events;
};

TaskRun run_tasks(const nvr::Image& image, nvm::TierCache* cache, const std::vector<std::string>& arguments,
                  const Adjust& adjust) {
    TaskRun run;
    Events events;
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    limits.observer = &events;
    if (adjust) adjust(limits);
    run.captured = run_captured(image, limits, std::nullopt, arguments);
    run.events = std::move(events.text);
    return run;
}

// What the heap and the scheduler came to at the end of a run.
std::string heap_ending(const nvr::Image& image, nvm::TierCache* cache, const std::vector<std::string>& arguments,
                        const Adjust& adjust) {
    CapturingConsole console;
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    adjust(limits);
    nvm::Execution execution(image, arguments, limits);
    for (;;) {
        const auto event = execution.advance();
        if (event.kind == nvm::Event::Kind::HostRequest) {
            execution.complete(console.invoke(event.request));
        } else if (event.kind == nvm::Event::Kind::Completed || event.kind == nvm::Event::Kind::Trapped) {
            break;
        }
    }
    return "collections " + std::to_string(execution.collections()) + " live " +
           std::to_string(execution.live_heap_cells()) + " peak " + std::to_string(execution.peak_heap_cells()) +
           " next " + std::to_string(execution.next_collection()) + " tick " + std::to_string(execution.tick());
}

// One image with a cache for the machine code and one for the interpreter.
struct Subject {
    const nvr::Image& image;
    std::vector<std::string> arguments;
    std::string label;
    nvm::TierCache machine{image, native_options(Tier3::Native)};
    nvm::TierCache interpreter{image, native_options(Tier3::Interp)};

    TaskRun compare(const std::string& what, const Adjust& adjust = {}) {
        const auto expected = run_tasks(image, nullptr, arguments, adjust);
        const auto want = describe_trap(expected.captured.result, image);
        for (auto* cache : {&machine, &interpreter}) {
            const auto name = label + ' ' + what + (cache == &machine ? ", machine code" : ", IR interpreter");
            const auto actual = run_tasks(image, cache, arguments, adjust);
            check_same_run(actual.captured.result, expected.captured.result, name);
            check_equal(describe_trap(actual.captured.result, image), want, name + ": the ending");
            check_equal(actual.captured.result.peak_heap_cells, expected.captured.result.peak_heap_cells, name + ": peak cells");
            check_equal(actual.captured.result.peak_tasks, expected.captured.result.peak_tasks, name + ": peak tasks");
            check_equal(actual.captured.output, expected.captured.output, name + ": output");
            check_equal(actual.events, expected.events, name + ": scheduler events");
        }
        return expected;
    }

    void compare_heap(const std::string& what, const Adjust& adjust) {
        const auto expected = heap_ending(image, nullptr, arguments, adjust);
        check_equal(heap_ending(image, &machine, arguments, adjust), expected, label + ' ' + what + ", machine code");
        check_equal(heap_ending(image, &interpreter, arguments, adjust), expected, label + ' ' + what + ", IR interpreter");
    }
};

const char* const modes[] = {"loops", "alone", "recursion", "heap", "spawns", "scopes", "guards", "channels", "cancel", "trap"};

nvr::Image native_tasks(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier" / "native-tasks.nra"});
}

Adjust quantum_of(std::uint64_t quantum) {
    return [quantum](nvm::RunLimits& limits) { limits.task_quantum = quantum; };
}

// About `count` values of [first, last], with both ends: every one when the
// range has no more, else at a step that shares no factor with the small
// quanta.
std::vector<std::uint64_t> sample(std::uint64_t first, std::uint64_t last, std::uint64_t count) {
    std::uint64_t step = 1;
    if (last - first > count) {
        step = (last - first) / count + 1;
        while (step % 2 == 0 || step % 3 == 0 || step % 5 == 0 || step % 7 == 0) ++step;
    }
    std::vector<std::uint64_t> values;
    for (auto value = first; value < last; value += step) values.push_back(value);
    values.push_back(last);
    return values;
}

} // namespace

NEURA_TEST(tier3_tasks, tasks_in_native_code_match_tier_0_under_every_quantum) {
    const auto image = native_tasks(environment);
    for (const auto* mode : modes) {
        Subject subject{image, {mode}, mode};
        for (std::uint64_t quantum = 1; quantum <= 40; ++quantum) {
            subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
        }
        for (const std::uint64_t quantum : {61ULL, 100ULL, 255ULL, 1'024ULL, ~0ULL}) {
            subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
        }
        if (nvm::tier_ceiling() < 2) continue;
        check(subject.interpreter.statistics().native.steps > 0, std::string(mode) + ": blocks ran in native programs");
        // The verifier's word on an inlined program (rule V14 among others)
        // costs only the inlining, which no comparison shows.
        for (const auto* cache : {&subject.machine, &subject.interpreter}) {
            const auto refusals = cache->statistics().native_inline_refusals;
            check(!refusals.contains("verification"), std::string(mode) + ": the inlined programs are well formed");
        }
        if (jit::native::supported()) {
            check(subject.machine.statistics().native.steps > 0, std::string(mode) + ": blocks ran in machine code");
        }
    }
}

NEURA_TEST(tier3_tasks, tasks_in_native_code_stop_where_tier_0_does_at_every_step_limit) {
    const auto image = native_tasks(environment);
    for (const auto* mode : modes) {
        Subject subject{image, {mode}, mode};
        for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
            const auto whole = subject.compare("whole", quantum_of(quantum)).captured.result.steps;
            for (const auto steps : sample(1, whole + 1, 1'500)) {
                subject.compare("with quantum " + std::to_string(quantum) + " and " + std::to_string(steps) + " steps",
                                [&](nvm::RunLimits& limits) {
                                    limits.task_quantum = quantum;
                                    limits.max_steps = steps;
                                });
            }
        }
    }
}

NEURA_TEST(tier3_tasks, tasks_in_native_code_charge_every_frame_at_every_heap_and_frame_limit) {
    const auto image = native_tasks(environment);
    for (const auto* mode : modes) {
        Subject subject{image, {mode}, mode};
        for (const std::uint64_t quantum : {2ULL, 7ULL, 1'024ULL}) {
            const auto peak = subject.compare("whole", quantum_of(quantum)).captured.result.peak_heap_cells;
            const auto name = " with quantum " + std::to_string(quantum) + " and ";
            for (const auto cells : sample(peak > 600 ? peak - 600 : 1, peak + 2, 700)) {
                const auto limited = [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_heap_cells = cells;
                };
                subject.compare(name + std::to_string(cells) + " heap cells", limited);
                subject.compare_heap(name + std::to_string(cells) + " heap cells", limited);
            }
            for (std::uint32_t frames = 1; frames <= 14; ++frames) {
                subject.compare(name + std::to_string(frames) + " frames", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_frames = frames;
                });
            }
        }
    }
}

// No compiled program returns with a scope open, so the exits of `early`'s
// scopes become plain jumps: the return is a trap, in native code too.
NEURA_TEST(tier3_tasks, a_return_with_a_scope_open_traps_in_native_code) {
    auto image = native_tasks(environment);
    std::size_t opened = 0;
    for (auto& function : image.functions) {
        // `early` is the one with a scope that takes and gives one int.
        if (function.parameter_count != 1 || function.frame_types.at(0) != function.result_type) continue;
        for (auto& block : function.blocks) {
            for (auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::ScopeExit) continue;
                exit.kind = nvr::ExitKind::Continue;
                exit.scheduler = nvr::SchedulerOp::ScopeEnter;
                ++opened;
            }
        }
    }
    check(opened > 0, "a scope is left open");
    const auto edited = nvr::load(nvr::encode(image));
    Subject subject{edited, {"scopes"}, "an open scope"};
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 7ULL, 1'024ULL}) {
        const auto ended = subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
        check(describe_trap(ended.captured.result, edited).find("return leaves an open scope") != std::string::npos,
              "the return traps: " + describe_trap(ended.captured.result, edited));
    }
}

// Every scheduler event asks for a task dump, which the next poll writes: the
// polls, the frames and the blocks of each dump are tier 0's.
NEURA_TEST(tier3_tasks, dumps_of_tasks_in_native_code_are_made_at_the_polls_of_tier_0) {
    struct Asking final : nvm::TaskObserver {
        nvm::TaskDumpRequest* request = nullptr;
        void event(const nvm::TaskEvent&) override { request->requested.store(true); }
    };
    const auto image = native_tasks(environment);
    for (const auto* mode : modes) {
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        for (const std::uint64_t quantum : {1ULL, 2ULL, 5ULL, 1'024ULL}) {
            const auto dumps = [&](nvm::TierCache* cache) {
                std::string text;
                nvm::TaskDumpRequest request;
                request.write = [&text](const std::string& dump) { text += dump + "--\n"; };
                Asking observer;
                observer.request = &request;
                nvm::RunLimits limits;
                limits.tier = cache ? 2 : 0;
                limits.tier_cache = cache;
                limits.task_quantum = quantum;
                limits.task_dump = &request;
                limits.observer = &observer;
                run_captured(image, limits, std::nullopt, {mode});
                return text;
            };
            const auto expected = dumps(nullptr);
            const auto name = std::string(mode) + " with quantum " + std::to_string(quantum);
            check(expected.find("task") != std::string::npos, name + ": a dump was written");
            check_equal(dumps(&machine), expected, name + ", machine code");
            check_equal(dumps(&interpreter), expected, name + ", IR interpreter");
        }
    }
}

} // namespace neura::testing
