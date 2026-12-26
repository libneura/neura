// Tier 3 beside a task scheduler (docs/runtime/NVM.md, "Tier 3 with tasks"):
// tests/backend/tier/native-tasks.nra and the other task programs of that
// directory with every program native from its first checkpoint, as machine
// code and on the IR interpreter, against tier 0. A run must agree in its
// result or trap with its text, steps, peak heap cells, peak tasks, output,
// requests and every scheduler event with its tick (each also without an
// observer, where native code makes some scheduler operations itself), under
// many quanta, at
// every step limit, every heap limit and every frame limit; under heap limits
// also in the collections, the live cells and the ticks at the end.
// The `tier3_tasks` suite (backend-tier3-tasks).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "nvm/fleet.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_passes.hpp"

#include <atomic>
#include <chrono>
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
                  const Adjust& adjust, bool observed = true) {
    TaskRun run;
    Events events;
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    limits.observer = observed ? &events : nullptr;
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
        // Without an observer native code makes the scheduler operations of
        // tier2::scheduler_step itself; with one it leaves them to tier 1.
        for (const bool observed : {true, false}) for (auto* cache : {&machine, &interpreter}) {
            const auto name = label + ' ' + what + (cache == &machine ? ", machine code" : ", IR interpreter") +
                              (observed ? "" : ", unobserved");
            const auto actual = run_tasks(image, cache, arguments, adjust, observed);
            check_same_run(actual.captured.result, expected.captured.result, name);
            check_equal(describe_trap(actual.captured.result, image), want, name + ": the ending");
            check_equal(actual.captured.result.peak_heap_cells, expected.captured.result.peak_heap_cells, name + ": peak cells");
            check_equal(actual.captured.result.peak_tasks, expected.captured.result.peak_tasks, name + ": peak tasks");
            check_equal(actual.captured.output, expected.captured.output, name + ": output");
            if (observed) check_equal(actual.events, expected.events, name + ": scheduler events");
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
    std::uint64_t continued = 0;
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
            continued += subject.machine.statistics().native.continued;
        }
    }
    // A return into a caller without an activation goes on in the caller's
    // machine code, as it does in a run without tasks (tier3_go_on).
    if (nvm::tier_ceiling() >= 2 && jit::native::supported()) {
        check(continued > 0, "activations go on after a return without the dispatcher");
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

// tier3_native_tests.cpp, an_entry_loads_every_slot_before_another_value_is_
// spilled_there, for a run with tasks, which no check of the finished code sees.
NEURA_TEST(tier3_tasks, an_entry_of_a_task_run_loads_every_slot_before_a_spill_there) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "entry-homes-tasks.nra"});
    for (const auto& arguments :
         std::vector<std::vector<std::string>>{{"20000", "7"}, {"4000", "65537"}, {"60", "5000"}, {"3", "7"}}) {
        for (const auto after : {1U, 2U, 7U, 1'000U}) {
            auto options = native_options(Tier3::Native);
            options.native_after = after;
            nvm::TierCache cache(image, options);
            const auto expected = run_tasks(image, nullptr, arguments, {});
            const auto actual = run_tasks(image, &cache, arguments, {});
            const auto name = "entry-homes-tasks " + arguments[0] + ' ' + arguments[1] + " after " + std::to_string(after);
            check_equal(actual.captured.output, expected.captured.output, name + ": output");
            check_same_run(actual.captured.result, expected.captured.result, name);
        }
    }
}

// tier3_inline_tests.cpp, the_leaf_path_of_a_branching_recursion_runs_in_its_
// caller, for tasks: the cells of the frame the path does not push are counted.
NEURA_TEST(tier3_tasks, the_leaf_path_of_a_branching_recursion_runs_in_a_task) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "leaf-path-tasks.nra"});
    for (const auto tier3 : {Tier3::Native, Tier3::Interp}) {
        for (const auto after : {1U, 12U, 40U}) {
            auto options = native_options(tier3);
            options.native_after = after;
            nvm::TierCache cache(image, options);
            for (const auto& arguments : std::vector<std::vector<std::string>>{{"3", "0"}, {"8", "0"}, {"8", "0"}, {"6", "1"}}) {
                const auto expected = run_tasks(image, nullptr, arguments, {});
                const auto actual = run_tasks(image, &cache, arguments, {});
                const auto name = "leaf-path-tasks " + arguments[0] + ' ' + arguments[1] + " after " + std::to_string(after) +
                                  (tier3 == Tier3::Native ? ", machine code" : ", IR interpreter");
                check_equal(actual.captured.output, expected.captured.output, name + ": output");
                check_same_run(actual.captured.result, expected.captured.result, name);
            }
            const auto statistics = cache.statistics();
            for (const auto& [reason, count] : statistics.native_rejections) {
                check(false, "a native program was refused " + std::to_string(count) + " times: " + reason);
            }
        }
    }
}

// Machine code raises the live cells without their peak, and whatever lowers
// them takes the peak first (tier3::Context::peak_cells). In each of these
// programs the most cells are live at the return of the frame at the bottom,
// so a way out of a frame that takes no peak shows here.
NEURA_TEST(tier3_tasks, each_way_a_frame_returns_keeps_the_peak_of_live_cells) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "peak-tasks.nra"});
    for (const auto* const way : {"plain", "written", "chain", "inlined"}) {
        for (const auto* const size : {"1", "200"}) {
            Subject subject{image, {way, size, "12"}, std::string("peak-tasks ") + way + ' ' + size};
            for (const std::uint64_t quantum : {7ULL, 1'024ULL, ~0ULL}) {
                subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
            }
            const auto statistics = subject.machine.statistics();
            for (const auto& [reason, count] : statistics.native_rejections) {
                check(false, "a native program was refused " + std::to_string(count) + " times: " + reason);
            }
        }
    }
}

// A run reads its request's clock every 1024 steps, in native code too. The
// deadline passes at a scheduler event, so the next read stops the run: at the
// step where tier 0 reads it.
NEURA_TEST(tier3_tasks, tasks_in_native_code_read_the_request_clock_at_the_steps_of_tier_0) {
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    struct Late final : nvm::TaskObserver {
        std::function<void()> pass;
        std::uint64_t before = 0;
        bool passed = false;
        void event(const nvm::TaskEvent&) override {
            if (before == 0 && !passed) {
                passed = true;
                pass();
            }
            if (before > 0) --before;
        }
    };
    const auto image = native_tasks(environment);
    unsigned stopped = 0;
    std::uint64_t longest = 0;
    for (const auto* mode : {"long", "loops", "recursion", "heap"}) {
        const std::vector<std::string> arguments{mode};
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        for (const std::uint64_t quantum : {7ULL, 1'024ULL, ~0ULL}) {
            for (std::uint64_t events = 0; events < 6; ++events) {
                struct Ending {
                    std::string text;
                    std::uint64_t steps = 0;
                    std::uint64_t since = 0;  // the steps after the event
                };
                const auto ending = [&](nvm::TierCache* cache) {
                    // Again with more time if the deadline passed before the event.
                    for (std::int64_t time = 4'000'000;; time *= 2) {
                        const std::atomic<bool> cancelled{false};
                        Late observer;
                        observer.before = events;
                        nvm::RunLimits limits;
                        limits.tier = cache ? 2 : 0;
                        limits.tier_cache = cache;
                        limits.task_quantum = quantum;
                        limits.observer = &observer;
                        limits.request_cancelled = &cancelled;
                        const auto deadline = now() + time;
                        limits.request_deadline = deadline;
                        nvm::Execution execution(image, arguments, limits);
                        bool early = false;
                        std::uint64_t reached = 0;
                        observer.pass = [&] {
                            early = now() >= deadline;
                            reached = execution.steps();
                            while (now() < deadline) {}
                        };
                        Ending result;
                        try {
                            const auto event = execution.advance();
                            result.text = event.kind == nvm::Event::Kind::HostRequest ? "answered" : "ended";
                        } catch (const std::exception& error) {
                            result.text = error.what();
                            early = early || !observer.passed;
                        }
                        if (early) continue;
                        result.steps = execution.steps();
                        result.since = result.steps - reached;
                        return result;
                    }
                };
                const auto expected = ending(nullptr);
                if (expected.text == "request deadline passed") {
                    ++stopped;
                    longest = std::max(longest, expected.since);
                    check(expected.since <= 1'024, "tier 0 reads the clock within 1024 steps");
                }
                const auto name = std::string(mode) + " past its deadline at event " + std::to_string(events) +
                                  " with quantum " + std::to_string(quantum);
                for (auto* cache : {&machine, &interpreter}) {
                    const auto actual = ending(cache);
                    check_equal(actual.text, expected.text, name + ": the ending");
                    check_equal(actual.steps, expected.steps, name + ": the step");
                }
            }
        }
        if (jit::native::supported() && nvm::tier_ceiling() >= 2) {
            check(machine.statistics().native.steps > 0, std::string(mode) + ": blocks ran in machine code");
        }
    }
    check(stopped > 10 && longest > 256, "the clock stops runs in their middle: " + std::to_string(stopped) + " runs, " +
                                             std::to_string(longest) + " steps after the event");
}

// A run on a clock that shows its steps, or, with `event`, one that passes
// the deadline at that scheduler event.
struct WatchedRequest final : nvm::TaskObserver {
    const nvm::Execution* running = nullptr;
    std::optional<std::uint64_t> passes_at;
    std::uint64_t seen = 0;
    std::uint64_t cancels_after = 0;  // the reading, from 1, that a cancellation follows; 0: none
    std::uint64_t asks_after = 0;     // the same for a request for a dump of the tasks
    std::optional<std::uint64_t> dumped_at;
    std::vector<std::uint64_t> reads;
    std::uint64_t steps = 0;
    std::string text;
    void event(const nvm::TaskEvent&) override { ++seen; }
    void run(const nvr::Image& image, const std::vector<std::string>& arguments, nvm::TierCache* cache, std::uint64_t quantum,
             std::int64_t deadline) {
        std::atomic<bool> cancelled{false};
        nvm::TaskDumpRequest dump;
        dump.write = [&](const std::string&) { dumped_at = running->steps(); };
        const std::function<std::int64_t()> clock = [&] {
            const auto now = running ? running->steps() : 0;
            reads.push_back(now);
            if (reads.size() == asks_after) dump.requested.store(true);
            if (reads.size() == cancels_after) cancelled = true;
            if (passes_at) return seen > *passes_at ? deadline : std::int64_t{0};
            return static_cast<std::int64_t>(now);
        };
        nvm::RunLimits limits;
        limits.tier = cache ? 2 : 0;
        limits.tier_cache = cache;
        limits.task_quantum = quantum;
        limits.observer = this;
        limits.request_cancelled = &cancelled;
        limits.request_clock = &clock;
        limits.request_deadline = deadline;
        limits.task_dump = &dump;
        nvm::Execution execution(image, arguments, limits);
        running = &execution;
        try {
            const auto event = execution.advance();
            text = event.kind == nvm::Event::Kind::HostRequest ? "answered" : "ended";
        } catch (const std::exception& error) {
            text = error.what();
        }
        steps = execution.steps();
    }
};

// Native code of tasks reads a request's clock where it stands and goes on
// (State::tier3_read_ahead): it does not stop for it. Tier 0's readings stay at
// their steps, so a deadline that passes at any scheduler event stops the run
// where tier 0 stops, and no two readings are more than an interval apart.
NEURA_TEST(tier3_tasks, tasks_in_native_code_read_the_request_clock_without_leaving_it) {
    constexpr std::uint64_t interval = nvm::tier3::clock_interval;
    const auto image = native_tasks(environment);
    constexpr auto never = std::numeric_limits<std::int64_t>::max();
    unsigned stopped = 0;
    for (const std::string mode : {"long", "loops", "alone", "recursion", "heap", "channels", "guards"}) {
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        for (const std::uint64_t quantum : {7ULL, 100ULL, 1'024ULL, ~0ULL}) {
            const auto name = mode + " with quantum " + std::to_string(quantum);
            WatchedRequest reference;
            reference.run(image, {mode}, nullptr, quantum, never);
            for (auto* cache : {&machine, &interpreter}) {
                for (int warm = 0; warm < 3; ++warm) run_tasks(image, cache, {mode}, quantum_of(quantum));
                const auto start = cache->statistics().native;
                run_tasks(image, cache, {mode}, quantum_of(quantum));
                const auto plain = cache->statistics().native;
                WatchedRequest whole;
                whole.run(image, {mode}, cache, quantum, never);
                const auto timed = cache->statistics().native;
                check_equal(whole.text, reference.text, name + ": the ending");
                check_equal(whole.steps, reference.steps, name + ": steps");
                for (std::size_t i = 1; i < whole.reads.size(); ++i) {
                    check(whole.reads[i] <= whole.reads[i - 1] + interval, name + ": reading " + std::to_string(i) + " is late");
                }
                check(whole.steps <= whole.reads.back() + interval, name + ": the clock is read to the end");
                if (cache == &machine && mode == "long" && quantum == ~0ULL && jit::native::supported() &&
                    nvm::tier_ceiling() >= 2 && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled()) {
                    check(timed.clock_reads > plain.clock_reads, name + ": native code reads the clock");
                    const auto more = (timed.budget - plain.budget) - (plain.budget - start.budget);
                    check(more <= 2, name + ": native code does not stop for a clock reading: " + std::to_string(more) + " times");
                }
                // A deadline in the middle ends the run at the next reading.
                const auto middle = static_cast<std::int64_t>(reference.steps / 2);
                WatchedRequest late;
                late.run(image, {mode}, cache, quantum, middle);
                if (late.text == "request deadline passed") {
                    check(late.steps >= static_cast<std::uint64_t>(middle) && late.steps <= middle + interval, name + ": it ends at its deadline");
                } else {
                    check(reference.steps <= middle + interval, name + ": it passes its deadline");
                }
                // A deadline or a cancellation that comes right after a reading
                // waits longest. The next reading, or the end, is an interval
                // away at most.
                for (std::size_t i = 0; i < whole.reads.size(); i += 1 + whole.reads.size() / 12) {
                    const auto read = whole.reads[i];
                    const auto after = name + " after reading " + std::to_string(i);
                    WatchedRequest passed;
                    passed.run(image, {mode}, cache, quantum, static_cast<std::int64_t>(read) + 1);
                    check(passed.steps <= read + interval, after + ": it ends at its deadline");
                    check(passed.text == "request deadline passed" || reference.steps <= read + interval, after + ": it passes its deadline");
                    WatchedRequest stopped;
                    stopped.cancels_after = i + 1;
                    stopped.run(image, {mode}, cache, quantum, never);
                    check(stopped.steps <= read + interval, after + ": it ends at its cancellation");
                    check(stopped.text == "request cancelled" || reference.steps <= read + interval, after + ": it is cancelled");
                    check_equal(stopped.reads.size(), i + 1, after + ": no reading after the cancellation");
                    // A dump asked for then is made at the first poll after
                    // the next reading: every turn of these loops polls.
                    if ((mode != "long" && mode != "alone") || read + 2 * interval > reference.steps) continue;
                    WatchedRequest asked;
                    asked.asks_after = i + 1;
                    asked.run(image, {mode}, cache, quantum, never);
                    check(asked.dumped_at && *asked.dumped_at <= read + interval + 100, after + ": the dump is made");
                    check_equal(asked.steps, reference.steps, after + ": steps with a dump");
                }
            }
            for (std::uint64_t event = 0; event < reference.seen; event += 1 + reference.seen / 40) {
                WatchedRequest expected;
                expected.passes_at = event;
                expected.run(image, {mode}, nullptr, quantum, 1);
                stopped += expected.text == "request deadline passed";
                for (auto* cache : {&machine, &interpreter}) {
                    WatchedRequest actual;
                    actual.passes_at = event;
                    actual.run(image, {mode}, cache, quantum, 1);
                    const auto at = name + " past its deadline at event " + std::to_string(event);
                    check_equal(actual.text, expected.text, at + ": the ending");
                    check_equal(actual.steps, expected.steps, at + ": the step");
                }
            }
        }
    }
    check(stopped > 50, "deadlines stop runs: " + std::to_string(stopped));
}

// The same where a text operation charges many steps at once. A reading that
// native code makes long before tier 0's leaves alone what a block at tier 1
// charges past that step: tier 0's next reading counts from where it was made.
// (Under a longer quantum such an operation can lie in native code, which reads
// the clock at its next checkpoint.) A cancellation ends the run at the next
// reading.
NEURA_TEST(tier3_tasks, a_request_with_long_text_operations_stops_where_tier_0_does) {
    constexpr auto never = std::numeric_limits<std::int64_t>::max();
    {
        const auto image = build_program({backend_dir(environment) / "tier" / "text-tasks.nra"});
        const std::vector<std::string> arguments{"8", "40"};
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        WatchedRequest reference;
        reference.run(image, arguments, nullptr, 1, never);
        unsigned stopped = 0;
        for (auto* cache : {&machine, &interpreter}) {
            for (int warm = 0; warm < 4; ++warm) run_tasks(image, cache, arguments, quantum_of(1));
            for (std::uint64_t event = 0; event < reference.seen; ++event) {
                WatchedRequest expected;
                expected.passes_at = event;
                expected.run(image, arguments, nullptr, 1, 1);
                stopped += expected.text == "request deadline passed";
                WatchedRequest actual;
                actual.passes_at = event;
                actual.run(image, arguments, cache, 1, 1);
                const auto at = "past its deadline at event " + std::to_string(event);
                check_equal(actual.text, expected.text, at + ": the ending");
                check_equal(actual.steps, expected.steps, at + ": the step");
            }
        }
        check(stopped > 20, "deadlines stop runs: " + std::to_string(stopped));
    }
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"});
    const std::vector<std::string> arguments{"shared", "20"};
    nvm::TierCache machine(image, native_options(Tier3::Native));
    for (int warm = 0; warm < 4; ++warm) run_tasks(image, &machine, arguments, quantum_of(~0ULL));
    WatchedRequest whole;
    whole.run(image, arguments, &machine, ~0ULL, never);
    check(whole.reads.size() > 10, "the run reads the clock: " + std::to_string(whole.reads.size()));
    for (std::uint64_t reading = 1; reading <= 10; ++reading) {
        WatchedRequest cancelled;
        cancelled.cancels_after = reading;
        cancelled.run(image, arguments, &machine, ~0ULL, never);
        const auto at = "cancelled at reading " + std::to_string(reading);
        check_equal(cancelled.text, std::string("request cancelled"), at);
        check(cancelled.steps <= cancelled.reads.at(reading - 1) + nvm::tier3::clock_interval, at + ": it ends within an interval");
    }
}

// The steps of a text operation are added to a counter that holds the polls
// too. Those of one text of 32 MiB and more would reach the counter's guard
// bit and pass for room when little of the step limit is left: the run would
// go on past it. So the longest text has 589'824 steps, and limits lie
// closely after its first hash begins.
NEURA_TEST(tier3_tasks, a_step_limit_inside_a_long_text_operation_stops_tasks_where_tier_0_does) {
    const auto image = build_program({backend_dir(environment) / "tier" / "text-tasks.nra"});
    for (const auto* doublings : {"8", "15", "18", "20"}) {
        Subject subject{image, {doublings, "2"}, std::string("a text doubled ") + doublings + " times"};
        for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
            const auto whole = subject.compare("whole", quantum_of(quantum)).captured.result.steps;
            auto limits_to_try = sample(1, whole + 1, 6);
            for (const std::uint64_t steps : {400ULL, 5'000ULL, 30'000ULL, 60'000ULL}) limits_to_try.push_back(steps);
            for (const auto steps : limits_to_try) {
                subject.compare("with quantum " + std::to_string(quantum) + " and " + std::to_string(steps) + " steps",
                                [&](nvm::RunLimits& limits) {
                                    limits.task_quantum = quantum;
                                    limits.max_steps = steps;
                                });
            }
            if (std::string(doublings) == "20") check(whole > 5 * 589'824, "the longest text reaches the guard bit");
        }
    }
}

// The turns of a copy loop are charged to that counter at once, steps and
// polls together (docs/runtime/NVM.md, "Copy loops"): tasks still change at
// tier 0's ticks and stop at its steps and heap cells.
NEURA_TEST(tier3_tasks, copy_loops_of_tasks_match_tier_0_under_every_quantum_and_limit) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"});
    Subject subject{image, {"shared", "20"}, "copy loops"};
    for (std::uint64_t quantum = 1; quantum <= 24; ++quantum) {
        subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
    }
    for (const std::uint64_t quantum : {5ULL, 100ULL, 1'024ULL, ~0ULL}) {
        const auto whole = subject.compare("whole", quantum_of(quantum)).captured.result;
        const auto name = "with quantum " + std::to_string(quantum) + " and ";
        for (const auto steps : sample(1, whole.steps + 1, 400)) {
            subject.compare(name + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) {
                limits.task_quantum = quantum;
                limits.max_steps = steps;
            });
        }
        for (const auto cells : sample(1, whole.peak_heap_cells + 2, 200)) {
            subject.compare_heap(name + std::to_string(cells) + " heap cells", [&](nvm::RunLimits& limits) {
                limits.task_quantum = quantum;
                limits.max_heap_cells = cells;
            });
        }
    }
    if (nvm::tier_ceiling() < 2) return;
    check(subject.interpreter.statistics().native.steps > 0, "copy loops: blocks ran in native programs");
}

NEURA_TEST(tier3_tasks, a_run_of_blocks_past_the_counters_fields_gets_no_native_program) {
    namespace t3 = nvm::tier3;
    const auto fits = [](t3::Variant variant, std::uint64_t steps, std::uint64_t polls) {
        t3::Function f;
        f.variant = variant;
        t3::Inst budget;
        budget.op = t3::Op::Budget;
        budget.imm = steps + (polls << t3::packed::step_bits);
        f.insts.push_back(budget);
        f.blocks.emplace_back();
        f.blocks.back().insts.push_back(0);
        return t3::detail::budgets_fit(f);
    };
    using t3::packed::run_polls;
    using t3::packed::run_steps;
    check(fits(t3::Variant::Tasks, run_steps, run_polls), "the most steps and polls of a budget");
    check(!fits(t3::Variant::Tasks, run_steps + 1, 1), "one step more");
    check(!fits(t3::Variant::Tasks, 1, run_polls + 1), "one poll more");
    check(fits(t3::Variant::Standard, run_steps + 1, 0), "a run without tasks counts steps alone");
}

// Runs whose rules the Tasks variant does not keep use no native program:
// under --profile, whose step counts are each function's own; with the
// concurrent collector; and in a fleet, which counts its members' cells
// together.
NEURA_TEST(tier3_tasks, a_profile_and_the_concurrent_collector_keep_tasks_out_of_native_code) {
    const auto image = native_tasks(environment);
    for (const auto* mode : modes) {
        for (const bool profile : {true, false}) {
            Subject subject{image, {mode}, std::string(mode) + (profile ? " with a profile" : " beside the collector")};
            for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
                subject.compare("with quantum " + std::to_string(quantum), [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    if (profile) limits.profile = true;
                    else if (limits.tier != 0) limits.gc = nvm::GCMode::Concurrent;
                });
            }
            for (const auto* cache : {&subject.machine, &subject.interpreter}) {
                check_equal(cache->statistics().native.entered, std::uint64_t{0}, subject.label + ": native activations");
            }
        }
    }
}

// A decision that is due when a run is cancelled or its slice ends. Tier 0
// makes a decision with the step after it: a slice that ends before that step
// leaves it due, and a cancelled run makes it and stops at the step. So must a
// run that decides first to look for native code (select_for_native_code).
NEURA_TEST(tier3_tasks, tasks_in_native_code_decide_where_tier_0_does_when_cancelled_or_sliced) {
    struct Cancelling final : nvm::TaskObserver {
        Events events;
        std::atomic<bool> cancelled{false};
        std::uint64_t before = 0;
        void event(const nvm::TaskEvent& e) override {
            events.event(e);
            if (before > 0 && --before == 0) cancelled.store(true);
        }
    };
    const auto image = native_tasks(environment);
    std::uint64_t stopped = 0;
    // `cancel_at` counts scheduler events from 1; 0 never cancels. A slice of 0
    // is a run by advance().
    const auto turns = [&](nvm::TierCache* cache, const char* mode, std::uint64_t quantum, std::uint64_t cancel_at,
                           std::uint64_t slice) {
        Cancelling observer;
        observer.before = cancel_at;
        CapturingConsole console;
        nvm::RunLimits limits;
        limits.max_steps = 20'000'000;
        limits.tier = cache ? 2 : 0;
        limits.tier_cache = cache;
        limits.task_quantum = quantum;
        limits.observer = &observer;
        limits.request_cancelled = &observer.cancelled;
        limits.request_deadline = std::numeric_limits<std::int64_t>::max();
        const std::vector<std::string> arguments{mode};
        nvm::Execution execution(image, arguments, limits);
        std::string text;
        const auto at = [&] {
            return " at step " + std::to_string(execution.steps()) + " tick " + std::to_string(execution.tick()) + '\n';
        };
        try {
            for (;;) {
                const auto event = slice ? execution.advance_slice(slice) : execution.advance();
                if (!event) {
                    text += "slice" + at();
                    continue;
                }
                text += "event " + std::to_string(static_cast<int>(event->kind)) + at();
                if (event->kind != nvm::Event::Kind::HostRequest) break;
                execution.complete(console.invoke(event->request));
            }
        } catch (const std::exception& error) {
            text += error.what() + at();
            if (!cache) ++stopped;
        }
        return text + observer.events.text;
    };
    for (const auto* mode : modes) {
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        nvm::TierCache regions(image, native_options(Tier3::Off));
        const auto compare = [&](std::uint64_t quantum, std::uint64_t cancel_at, std::uint64_t slice) {
            const auto expected = turns(nullptr, mode, quantum, cancel_at, slice);
            const auto name = std::string(mode) + " with quantum " + std::to_string(quantum) + ", cancelled at event " +
                              std::to_string(cancel_at) + ", in slices of " + std::to_string(slice);
            check_equal(turns(&machine, mode, quantum, cancel_at, slice), expected, name + ", machine code");
            check_equal(turns(&interpreter, mode, quantum, cancel_at, slice), expected, name + ", IR interpreter");
            check_equal(turns(&regions, mode, quantum, cancel_at, slice), expected, name + ", regions");
        };
        for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
            for (std::uint64_t event = 1; event <= 24; ++event) {
                compare(quantum, event, 0);
                compare(quantum, event, 50);
            }
            for (const std::uint64_t slice : {1ULL, 2ULL, 3ULL, 7ULL, 64ULL}) compare(quantum, 0, slice);
        }
    }
    check(stopped > 200, "runs are cancelled in their middle: " + std::to_string(stopped));
}

// A task goes on in native code at the block where it is selected, when that
// block is an entry: of a run whose tasks change often, few steps are left to
// tier 1, by advance() and by advance_slice().
NEURA_TEST(tier3_tasks, a_selected_task_goes_on_in_native_code) {
    // Without native allocation (AddressSanitizer) each object ends a native
    // run, whatever the scheduler does.
    if (nvm::tier_ceiling() < 2 || !jit::native::supported() || !nvm::Heap::native_allocation()) return;
    if (nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
    const auto image = native_tasks(environment);
    for (const bool sliced : {false, true}) {
        for (const auto* mode : {"spawns", "channels", "guards"}) {
            nvm::TierCache cache(image, native_options(Tier3::Native));
            std::uint64_t steps = 0;
            const auto run = [&] {
                CapturingConsole console;
                nvm::RunLimits limits;
                limits.tier = 2;
                limits.tier_cache = &cache;
                const std::vector<std::string> arguments{mode};
                nvm::Execution execution(image, arguments, limits);
                for (;;) {
                    const auto event = sliced ? execution.advance_slice(1'000'000) : execution.advance();
                    if (!event) continue;
                    if (event->kind != nvm::Event::Kind::HostRequest) break;
                    execution.complete(console.invoke(event->request));
                }
                steps = execution.steps();
            };
            for (int warm = 0; warm < 5; ++warm) run();
            const auto before = cache.statistics().native.steps;
            run();
            const auto native = cache.statistics().native.steps - before;
            check(steps > native && (steps - native) * 7 < steps,
                  std::string(mode) + (sliced ? " in slices" : "") + ": " + std::to_string(steps - native) + " of " +
                      std::to_string(steps) + " steps outside native code");
        }
    }
}

NEURA_TEST(tier3_tasks, tasks_in_a_fleet_stay_out_of_native_code) {
    const auto image = native_tasks(environment);
    for (const std::uint64_t cells : {std::uint64_t{1'500}, std::uint64_t{1} << 26}) {
        const auto outcome = [&](nvm::TierCache* cache) {
            nvm::RunLimits limits;
            limits.tier = cache ? 2 : 0;
            limits.tier_cache = cache;
            limits.max_heap_cells = cells;
            nvm::Fleet fleet(image, {limits, nullptr, 3});
            for (const auto* mode : modes) fleet.add(image.entry, {mode});
            std::string text;
            CapturingConsole console;
            nvm::HostRegistry registry;
            registry.add(console);
            const auto bindings = nvm::bind(image, registry);
            nvm::run_fleet(fleet, bindings, [&](std::size_t member, const nvm::RunResult& result) {
                text += std::to_string(member) + ' ' + std::to_string(result.steps) + ' ' +
                        std::to_string(result.peak_heap_cells) + ' ' + describe_trap(result, image) + '\n';
            });
            return text + console.output();
        };
        nvm::TierCache cache(image, native_options(Tier3::Native));
        check_equal(outcome(&cache), outcome(nullptr), "a fleet of tasks with " + std::to_string(cells) + " cells");
        check_equal(cache.statistics().native.entered, std::uint64_t{0}, "native activations in a fleet");
    }
}

// The scheduler operations native code makes itself (tier2::scheduler_step),
// with children that carry objects, scopes left with children running and
// without, and deadlines, one of which ends its scope during the work. The
// clock goes on by the same time at each reading, so one reading more or less,
// which a wrong bound of the polls makes, shows in the output of `expired`.
// `budgets`: the scopes of the image have step budgets, which can end a run.
void compare_scheduler_operations(const nvr::Image& image, bool budgets) {
    struct ReadingClock final : nvm::TaskClock {
        std::int64_t time = 0;
        std::uint64_t readings = 0;
        std::int64_t now() override {
            ++readings;
            return time += 100;
        }
        void wait_until(std::int64_t deadline) override { time = std::max(time, deadline); }
        bool virtual_time() const override { return true; }
    };
    struct Monotonic final : nvm::HostService {
        nvm::TaskClock& clock;
        nvm::HostSignature name;
        explicit Monotonic(nvm::TaskClock& source) : clock(source) {
            name.name = "neura.clock.monotonic";
            name.version = 1;
            name.success = nvm::HostType(nvr::TypeKind::Signed, 64);
            name.error = nvm::HostType(nvr::TypeKind::Unsigned, 32);
        }
        const nvm::HostSignature& signature() const override { return name; }
        bool in_place() const override { return true; }
        nvm::HostCompletion invoke(const nvm::HostRequest&) override {
            nvm::HostValue now;
            now.bits = static_cast<std::uint64_t>(clock.now());
            return nvm::HostCompletion::ok(now);
        }
    };
    struct Ending {
        nvm::RunResult result;
        std::string output;
        std::uint64_t readings = 0;
    };
    const auto run = [&](nvm::TierCache* cache, const std::string& mode, const Adjust& adjust, nvm::TaskObserver* observer) {
        ReadingClock clock;
        CapturingConsole console;
        Monotonic monotonic(clock);
        nvm::HostRegistry registry;
        registry.add(console);
        registry.add(monotonic);
        nvm::RunLimits limits;
        limits.max_steps = 20'000'000;
        limits.tier = cache ? 2 : 0;
        limits.tier_cache = cache;
        limits.observer = observer;
        adjust(limits);
        Ending ending;
        ending.result = nvm::run(image, nvm::bind(image, registry), std::vector<std::string>{mode}, limits, &clock);
        ending.output = console.output();
        ending.readings = clock.readings;
        return ending;
    };
    for (const std::string mode : {"objects", "replaced", "unjoined", "rearmed", "cancelled", "expired"}) {
        nvm::TierCache machine(image, native_options(Tier3::Native));
        nvm::TierCache interpreter(image, native_options(Tier3::Interp));
        const auto compare = [&](const std::string& what, const Adjust& adjust) {
            const auto expected = run(nullptr, mode, adjust, nullptr);
            for (auto* cache : {&machine, &interpreter}) {
                const auto name = mode + ' ' + what + (cache == &machine ? ", machine code" : ", IR interpreter");
                const auto actual = run(cache, mode, adjust, nullptr);
                check_same_run(actual.result, expected.result, name);
                check_equal(describe_trap(actual.result, image), describe_trap(expected.result, image), name + ": the ending");
                check_equal(actual.result.peak_heap_cells, expected.result.peak_heap_cells, name + ": peak cells");
                check_equal(actual.result.peak_tasks, expected.result.peak_tasks, name + ": peak tasks");
                check_equal(actual.output, expected.output, name + ": output");
                check_equal(actual.readings, expected.readings, name + ": readings of the clock");
            }
            return expected;
        };
        for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 5ULL, 7ULL, 13ULL, 40ULL, 1'024ULL, ~0ULL}) {
            const auto name = "with quantum " + std::to_string(quantum);
            const auto whole = compare(name, quantum_of(quantum));
            check(budgets || whole.result.completed, mode + ' ' + name + " completes: " + describe_trap(whole.result, image));
            if (!budgets && mode == "expired" && quantum <= 13) {
                check(whole.output != "expired 606060\n", "the deadline of `expired` ends its scope " + name);
            }
            for (const auto steps : sample(1, whole.result.steps + 1, 150)) {
                compare(name + " and " + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_steps = steps;
                });
            }
            const auto peak = whole.result.peak_heap_cells;
            for (const auto cells : sample(peak > 300 ? peak - 300 : 1, peak + 2, 150)) {
                compare(name + " and " + std::to_string(cells) + " heap cells", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_heap_cells = cells;
                });
            }
            for (std::uint32_t tasks = 1; tasks <= 4; ++tasks) {
                compare(name + " and " + std::to_string(tasks) + " tasks", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_tasks = tasks;
                });
            }
        }
        // What the collections found, for the modes that ask for no clock:
        // every limit below the first collection of a run without one, since
        // a scope's one cell passes only the limit the run is at.
        if (!budgets && mode != "rearmed" && mode != "cancelled" && mode != "expired") {
            Subject subject{image, {mode}, mode};
            for (const std::uint64_t quantum : {1ULL, 1'024ULL}) {
                for (std::uint64_t cells = 200; cells <= 520; ++cells) {
                    subject.compare_heap("with quantum " + std::to_string(quantum) + " and " + std::to_string(cells) + " heap cells",
                                         [&](nvm::RunLimits& limits) {
                                             limits.task_quantum = quantum;
                                             limits.max_heap_cells = cells;
                                         });
                }
            }
        }
        if (nvm::tier_ceiling() < 2 || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) continue;
        for (auto* cache : {&machine, &interpreter}) {
            if (cache == &machine && !jit::native::supported()) continue;
            const auto made = cache->statistics().native.scheduler_steps;
            check(made > 0, mode + ": native code made scheduler operations");
            Events events;
            run(cache, mode, quantum_of(7), &events);
            check_equal(cache->statistics().native.scheduler_steps, made, mode + ": an observed run leaves them to tier 1");
        }
    }
}

NEURA_TEST(tier3_tasks, scheduler_operations_made_in_native_code_match_tier_0) {
    compare_scheduler_operations(build_program({backend_dir(environment) / "tier" / "native-scopes.nra"}), false);
}

// Only an endpoint's adapter compiles to a scope with a step budget, so the
// scopes of the program are given one here: native code leaves the entry to
// tier 1 and makes the other operations inside such a scope, whose limit is
// the run's step limit while it is open.
NEURA_TEST(tier3_tasks, scheduler_operations_in_a_scope_with_a_step_budget_match_tier_0) {
    auto image = build_program({backend_dir(environment) / "tier" / "native-scopes.nra"});
    const auto word = std::ranges::find_if(image.types, [](const nvr::Type& type) {
        return type.kind == nvr::TypeKind::Unsigned && type.width == 64;
    });
    check(word != image.types.end(), "the image has uint64");
    const auto type = static_cast<std::uint32_t>(word - image.types.begin());
    const auto constant = static_cast<std::uint32_t>(image.constants.size());
    image.constants.push_back({type, {}});
    std::size_t entered = 0;
    for (auto& function : image.functions) {
        for (auto& block : function.blocks) {
            for (auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::ScopeEnter) continue;
                exit.arguments = {{nvr::ValueKind::Constant, type, constant}};
                ++entered;
            }
        }
    }
    check(entered > 0, "the program enters scopes");
    image.minor_version = std::max(image.minor_version, nvr::scope_budget_minor_version);
    for (const std::uint64_t steps : {90ULL, 700ULL, 1'000'000ULL}) {
        auto& payload = image.constants[constant].payload;
        payload.assign(8, 0);
        for (std::size_t i = 0; i < 8; ++i) payload[i] = static_cast<std::uint8_t>(steps >> (8 * i));
        compare_scheduler_operations(nvr::load(nvr::encode(image)), true);
    }
}

} // namespace neura::testing
