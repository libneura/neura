// Tier 3 beside a task scheduler (docs/runtime/NVM.md, "Tier 3 with tasks"):
// tests/backend/tier/native-tasks.nra and the other task programs of that
// directory with every program native from its first checkpoint, as machine
// code and on the IR interpreter, against tier 0. A run must agree in its
// result or trap with its text, steps, peak heap cells, peak tasks, output,
// requests and every scheduler event with its tick, under many quanta, at
// every step limit, every heap limit and every frame limit; under heap limits
// also in the collections, the live cells and the ticks at the end.
// The `tier3_tasks` suite (backend-tier3-tasks-1 and backend-tier3-tasks-2).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "nvm/compile_observer.hpp"
#include "nvm/driver.hpp"
#include "nvm/fleet.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_passes.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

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

nvm::TierOptions native_options(Tier3 mode, std::uint32_t after = 1) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = mode;
    options.native_after = after;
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
                        const Adjust& adjust, std::uint64_t* collections = nullptr,
                        std::uint64_t* small_children = nullptr, std::uint64_t* searches = nullptr,
                        std::uint64_t* ticks = nullptr) {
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
    if (collections) *collections = execution.collections();
    if (small_children) *small_children = execution.small_children();
    if (searches) *searches = execution.task_record_searches();
    if (ticks) *ticks = execution.tick();
    return "collections " + std::to_string(execution.collections()) + " live " +
           std::to_string(execution.live_heap_cells()) + " peak " + std::to_string(execution.peak_heap_cells()) +
           " next " + std::to_string(execution.next_collection()) + " tick " + std::to_string(execution.tick());
}

// One image with a cache for the machine code and one for the interpreter.
struct Subject {
    const nvr::Image& image;
    std::vector<std::string> arguments;
    std::string label;
    std::uint32_t native_after = 1;
    nvm::TierCache machine{image, native_options(Tier3::Native, native_after)};
    nvm::TierCache interpreter{image, native_options(Tier3::Interp, native_after)};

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
            check_equal(actual.captured.result.peak_queued_messages, expected.captured.result.peak_queued_messages,
                        name + ": peak queued messages");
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

// Whether a run has machine code that a dispatch leaves at a target left out.
bool leaves_native_code(nvm::TierCache& cache) {
    for (std::uint32_t function = 0; function < cache.image().functions.size(); ++function) {
        const auto resolved = cache.program(function, 0);
        const auto* code = resolved.region ? cache.native_code(*resolved.region, nvm::tier3::Variant::Tasks) : nullptr;
        if (code && !code->ir.dispatch_tables.empty() &&
            std::ranges::any_of(code->ir.states, [](const auto& state) { return state.outlined_target; })) return true;
    }
    return false;
}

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

// The recursive children outgrow the first few headers. Pad their entry
// frames so that the slot arenas grow first, or start out wider than the
// small stack. Keep the same observable work while forcing relocation.
NEURA_TEST(tier3_tasks, a_spawned_frame_survives_growth_of_each_part_of_its_stack) {
    const auto original = native_tasks(environment);
    const auto expected = run_tasks(original, nullptr, {"recursion"}, {}).captured;
    check(expected.result.completed && expected.result.status == 0, "recursive tasks completed");
    for (const unsigned width : {64U, 65U}) {
        auto image = original;
        for (const auto& function : image.functions) {
            for (const auto& block : function.blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::Spawn) continue;
                    auto& slots = image.functions.at(exit.target).frame_types;
                    if (!slots.empty() && slots.size() < width) slots.resize(width, slots.front());
                }
            }
        }
        const auto edited = nvr::load(nvr::encode(image));
        Subject subject{edited, {"recursion"}, "child with " + std::to_string(width) + " slots"};
        const auto whole = subject.compare("recursion", quantum_of(2)).captured;
        check(whole.result.completed && whole.result.status == 0, "wide tasks completed");
        check_equal(whole.output, expected.output, "values across child stack growth");
        check(whole.result.peak_heap_cells > expected.result.peak_heap_cells, "the larger frames count as live cells");
        subject.compare("bounded recursion", [](nvm::RunLimits& limits) { limits.max_frames = 4; });
    }
}

// A child that outgrew its small stack makes the next children of its entry
// function start with the ordinary one, and of no other function. After some
// of them one starts small again. Nothing else of the run depends on it.
NEURA_TEST(tier3_tasks, children_start_small_unless_one_of_their_entry_outgrew_its_stack) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-children.nra"});
    struct Case {
        const char* kind;
        std::uint64_t small;
    };
    // Of 64 deep children every sixteenth starts small. The changing ones are
    // deep up to the tenth: the first and, after fifteen more, all the rest.
    for (const auto& [kind, small] : {Case{"deep", 4}, {"shallow", 64}, {"both", 68}, {"changing", 49}}) {
        Subject subject{image, {kind}, std::string("children ") + kind};
        for (const std::uint64_t quantum : {7ULL, 1'024ULL}) {
            const auto name = "with quantum " + std::to_string(quantum);
            subject.compare(name, quantum_of(quantum));
            subject.compare_heap(name, quantum_of(quantum));
        }
        for (auto* cache : {static_cast<nvm::TierCache*>(nullptr), &subject.machine, &subject.interpreter}) {
            std::uint64_t started = 0;
            heap_ending(image, cache, {kind}, [](nvm::RunLimits&) {}, nullptr, &started);
            check_equal(started, small, std::string(kind) + (cache ? " in programs" : " in tier 0") + ": children that start small");
        }
    }
}

// The image tells when the calls below a task's entry need more than the small
// stack has. Such children all start with the ordinary one, in every run on a
// cache: a service has a run for each request, so none could learn it.
NEURA_TEST(tier3_tasks, children_whose_calls_need_more_than_the_small_stack_never_start_with_it) {
    const auto original = build_program({backend_dir(environment) / "tier3" / "deep-children.nra"});
    const auto calls = [&](std::uint32_t index) {
        std::set<std::uint32_t> targets;
        for (const auto& block : original.functions[index].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::Call) targets.insert(exit.target);
            }
        }
        return targets;
    };
    // The entries whose one call leads, one function after another, to the
    // recursion, with the slots of all the functions on the way.
    std::map<std::uint32_t, std::size_t> chains;
    for (const auto& function : original.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::Spawn) continue;
                auto at = exit.target;
                auto slots = original.functions[at].frame_types.size();
                auto next = calls(at);
                while (next.size() == 1 && !next.contains(at)) {
                    at = *next.begin();
                    slots += original.functions[at].frame_types.size();
                    next = calls(at);
                }
                if (next.contains(at)) chains[exit.target] = slots;
            }
        }
    }
    check(!chains.empty(), "a child's calls lead to a recursive function");
    // What just fits is left to what the run sees (the test above).
    for (const std::size_t chain : {64U, 65U}) {
        auto image = original;
        for (const auto& [entry, slots] : chains) {
            auto& own = image.functions[entry].frame_types;
            check(!own.empty() && slots < 64, "the functions are small as they are compiled");
            own.resize(own.size() + chain - slots, own.front());
            check(own.size() < 64, "the entry alone does not fill the small stack");
        }
        const auto edited = nvr::load(nvr::encode(image));
        Subject subject{edited, {"deep"}, "a chain of " + std::to_string(chain) + " slots"};
        subject.compare("with quantum 7", quantum_of(7));
        subject.compare_heap("with quantum 7", quantum_of(7));
        for (auto* cache : {&subject.machine, &subject.interpreter}) {
            for (const char* run : {"first", "second"}) {
                std::uint64_t started = 0;
                heap_ending(edited, cache, {"deep"}, [](nvm::RunLimits&) {}, nullptr, &started);
                check_equal(started, std::uint64_t{chain == 64 ? 4U : 0U},
                            std::to_string(chain) + " slots, " + run + " run: children that start small");
            }
        }
    }
}

// A child starts with the ordinary stack only if every way to its first wait,
// or to its end, needs it. Many children may wait, and each holds its stack
// while it does.
NEURA_TEST(tier3_tasks, children_start_small_if_one_way_to_a_wait_needs_no_more) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "waiting-children.nra"});
    const std::map<std::string, std::uint64_t> kinds{{"after", 8}, {"maybe", 8}, {"rare", 8},   {"leave", 8},
                                                     {"alone", 8}, {"one", 8},   {"inside", 0}, {"either", 0}};
    for (const auto& [kind, small] : kinds) {
        Subject subject{image, {kind}, "children that wait, " + kind};
        subject.compare("with quantum 7", quantum_of(7));
        subject.compare_heap("with quantum 7", quantum_of(7));
        for (auto* cache : {&subject.machine, &subject.interpreter}) {
            std::uint64_t started = 0;
            heap_ending(image, cache, {kind}, [](nvm::RunLimits&) {}, nullptr, &started);
            check_equal(started, small, kind + ": children that start small");
        }
    }
}

// The record of the current task is kept from one use to the next. Here tasks
// end, some without leaving a record, while others start or go on: the kept
// one is never that of the task before. Several workers give the same answer.
NEURA_TEST(tier3_tasks, the_kept_record_is_the_current_tasks_while_others_end_and_start) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "passing-tasks.nra"});
    Subject subject{image, {}, "passing tasks"};
    std::string output;
    for (const std::uint64_t quantum : {1ULL, 2ULL, 7ULL, 1'024ULL}) {
        const auto name = "with quantum " + std::to_string(quantum);
        const auto whole = subject.compare(name, quantum_of(quantum)).captured;
        check(whole.result.completed && whole.result.status == 0, name + ": the tasks complete");
        check(output.empty() || whole.output == output, name + ": the answer does not depend on the order");
        output = whole.output;
        subject.compare_heap(name, quantum_of(quantum));
        // One search for each turn at most. Every operation of a task, and
        // every way into native code, uses the record.
        for (auto* cache : {static_cast<nvm::TierCache*>(nullptr), &subject.machine, &subject.interpreter}) {
            std::uint64_t searches = 0, ticks = 0;
            heap_ending(image, cache, {}, quantum_of(quantum), nullptr, nullptr, &searches, &ticks);
            check(searches != 0 && searches <= ticks + 1,
                  name + (cache ? " in programs: " : " in tier 0: ") + std::to_string(searches) + " searches in " +
                      std::to_string(ticks) + " turns");
        }
    }
    // A task that is alone and leaves everything to native code: each way into
    // it takes the record, and one search serves them all.
    const auto tasks = native_tasks(environment);
    Subject alone{tasks, {"alone"}, "a task alone"};
    for (auto* cache : {&alone.machine, &alone.interpreter}) {
        std::uint64_t searches = 0;
        heap_ending(tasks, cache, {"alone"}, [](nvm::RunLimits&) {}, nullptr, nullptr, &searches);
        const auto entered = cache->statistics().native.entered;
        check(entered > 1, "a task alone goes into native programs: " + std::to_string(entered));
        check_equal(searches, std::uint64_t{1}, "searches for a task that is alone");
    }
    for (const std::uint32_t workers : {1U, 2U, 4U}) {
        for (int round = 0; round < 10; ++round) {
            const auto parallel = run_tasks(image, &subject.machine, {}, [&](nvm::RunLimits& limits) {
                limits.observer = nullptr;
                limits.scheduler_mode = nvm::SchedulerMode::Parallel;
                limits.parallel_config.workers = workers;
            });
            check(parallel.captured.result.completed, "the tasks complete with " + std::to_string(workers) + " workers");
            check_equal(parallel.captured.output, output, "the answer with " + std::to_string(workers) + " workers");
        }
    }
}

// The loader accepts a Take with any destination type. A receipt is typed
// dynamically, including in the inlined body of a channel operation.
NEURA_TEST(tier3_tasks, a_task_cannot_take_an_integer_as_a_boolean) {
    auto image = native_tasks(environment);
    std::uint32_t boolean = nvr::absent;
    for (std::uint32_t i = 0; i < image.types.size(); ++i) {
        if (image.types[i].kind == nvr::TypeKind::Bool) boolean = i;
    }
    check(boolean != nvr::absent, "the program has a boolean type");
    bool changed = false;
    for (auto& function : image.functions) {
        for (std::uint32_t at = 0; at < function.blocks.size(); ++at) {
            for (auto& exit : function.blocks[at].exits) {
                if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::Take) continue;
                const auto slot = exit.result_slot, type = function.frame_types.at(slot);
                if (image.types[type].kind != nvr::TypeKind::Signed) continue;
                exit.result_slot = static_cast<std::uint32_t>(function.frame_types.size());
                function.frame_types.push_back(boolean);
                // The code after the take reads the slot it wrote before. The
                // way to the take sets it, or no native program enters here.
                std::uint32_t constant = nvr::absent;
                for (std::uint32_t i = 0; i < image.constants.size(); ++i) {
                    if (image.constants[i].type == type) constant = i;
                }
                check(constant != nvr::absent, "the program has an integer constant");
                bool set = false;
                for (auto& block : function.blocks) {
                    for (auto& before : block.exits) {
                        if (before.kind != nvr::ExitKind::Continue || before.resume != at) continue;
                        before.assignments.push_back({slot, {nvr::ValueKind::Constant, type, constant}});
                        set = true;
                    }
                }
                changed |= set;
            }
        }
    }
    check(changed, "the channel has an integer receipt");
    const auto edited = nvr::load(nvr::encode(image));
    Subject subject{edited, {"channels"}, "a mistyped receipt"};
    for (const auto quantum : {1ULL, 7ULL, 1'024ULL, 1'024ULL, 1'024ULL}) {
        const auto run = subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
        const auto reason = describe_trap(run.captured.result, edited);
        check(reason.find("no received value of the slot's type to take") != std::string::npos,
              "the receipt type is checked: " + reason);
    }
}

// Even with the right type and the last value still in the task record,
// a second Take must trap until the task receives another value.
NEURA_TEST(tier3_tasks, a_scalar_receipt_can_be_taken_only_once) {
    auto image = native_tasks(environment);
    bool changed = false;
    for (auto& function : image.functions) {
        const auto count = function.blocks.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto& block = function.blocks[i];
            if (block.exits.size() != 1) continue;
            const auto& exit = block.exits.front();
            if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::Take ||
                image.types[function.frame_types.at(exit.result_slot)].kind != nvr::TypeKind::Signed) continue;
            auto again = block;
            function.blocks[i].exits.front().resume = static_cast<std::uint32_t>(function.blocks.size());
            function.blocks.push_back(std::move(again));
            changed = true;
        }
    }
    check(changed, "the channel has an integer receipt");
    const auto edited = nvr::load(nvr::encode(image));
    Subject subject{edited, {"buffered"}, "taking a receipt twice"};
    for (const auto quantum : {1ULL, 7ULL, 1'024ULL}) {
        const auto run = subject.compare("with quantum " + std::to_string(quantum), [quantum](nvm::RunLimits& limits) {
            limits.observer = nullptr;
            limits.task_quantum = quantum;
        });
        const auto reason = describe_trap(run.captured.result, edited);
        check(reason.find("no received value of the slot's type to take") != std::string::npos,
              "only the first Take succeeds: " + reason);
    }
}

NEURA_TEST(tier3_tasks, a_closed_channel_and_a_guard_keep_their_values_across_collections) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "message-roots.nra"});
    Subject subject{image, {}, "messages and guarded data"};
    const auto limited = [](nvm::RunLimits& limits) {
        limits.max_heap_cells = 2'048;
        limits.observer = nullptr;
    };
    const auto run = subject.compare("collecting discarded channels", limited).captured.result;
    check(run.completed && run.status == 0 && run.peak_heap_cells <= 2'048,
          "the live guard and messages survive while the discarded channels are reclaimed");
    std::uint64_t collections = 0;
    heap_ending(image, &subject.machine, {}, limited, &collections);
    check(collections > 1, "the fixture collects repeatedly with the messages buffered");
}

// Marking asks a word of the scheduler before its tables, so every collector
// must find the buffered messages and the guarded value through it, also where
// a helper marks beside the program.
NEURA_TEST(tier3_tasks, every_collector_keeps_the_values_that_only_a_channel_or_a_guard_owns) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "message-roots.nra"});
    for (const auto mode : {nvm::GCMode::Serial, nvm::GCMode::Concurrent, nvm::GCMode::Auto}) {
        const auto name = "collector " + std::to_string(static_cast<int>(mode));
        // The small window starts collections early; the limit forces them.
        for (const std::uint64_t cells : {2'048ULL, 65'536ULL}) {
            for (const unsigned tier : {0U, 2U}) {
                nvm::TierCache cache(image, native_options(Tier3::Native));
                const auto adjust = [&](nvm::RunLimits& limits) {
                    limits.gc = mode;
                    limits.soft_heap_window = 256;
                    limits.max_heap_cells = cells;
                };
                const auto label = name + " tier " + std::to_string(tier) + " with " + std::to_string(cells) + " cells";
                const auto run = run_tasks(image, tier ? &cache : nullptr, {}, adjust).captured.result;
                check(run.completed && run.status == 0, label + ": the messages and the guarded value survive");
                std::uint64_t collections = 0;
                heap_ending(image, tier ? &cache : nullptr, {}, adjust, &collections);
                check(collections > 1, label + ": the heap is collected while they are owned");
            }
        }
    }
}

NEURA_TEST(tier3_tasks, scalar_channels_survive_table_growth_and_observe_closure_and_collection) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "scalar-channels.nra"});
    Subject subject{image, {}, "repeated sends and receives while the channel table changes"};
    const auto limited = [](nvm::RunLimits& limits) {
        limits.max_heap_cells = 2'048;
        limits.observer = nullptr;
    };
    const auto run = subject.compare("discarding closed channels", limited).captured.result;
    check(run.completed && run.status == 0 && run.peak_queued_messages == 2,
          "each channel fills, closes and drains in order");
    subject.compare_heap("discarding closed channels", limited);
    std::uint64_t collections = 0;
    heap_ending(image, &subject.machine, {}, limited, &collections);
    check(collections > 1, "the discarded channels are collected during the exchanges");
}

// The scheduler's record of a channel goes with an object that the program
// frees. The next operation there has to trap as the first one after opening
// would, even when the task made the last send or receive on that channel.
NEURA_TEST(tier3_tasks, a_freed_channel_refuses_the_operation_that_used_it_last) {
    for (const auto operation : {nvr::SchedulerOp::ChannelSend, nvr::SchedulerOp::ChannelReceive}) {
        auto image = native_tasks(environment);
        bool changed = false;
        for (auto& function : image.functions) {
            const auto count = function.blocks.size();
            for (std::size_t i = 0; i < count; ++i) {
                if (function.blocks[i].exits.size() != 1) continue;
                const auto exit = function.blocks[i].exits.front();
                if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != operation) continue;
                // The operation, the release of its channel, and the operation again.
                auto again = function.blocks[i];
                auto release = again;
                release.exits.front() = {};
                release.exits.front().kind = nvr::ExitKind::State;
                release.exits.front().operation = nvr::StateOp::FreeObject;
                release.exits.front().arguments = {exit.arguments.front()};
                function.blocks[i].exits.front().resume = static_cast<std::uint32_t>(function.blocks.size());
                release.exits.front().resume = static_cast<std::uint32_t>(function.blocks.size() + 1);
                function.blocks.push_back(std::move(release));
                function.blocks.push_back(std::move(again));
                changed = true;
            }
        }
        check(changed, "the program has the operation");
        const auto edited = nvr::load(nvr::encode(image));
        Subject subject{edited, {"buffered"}, "an operation on a freed channel"};
        for (const auto quantum : {1ULL, 7ULL, 1'024ULL}) {
            const auto run = subject.compare("with quantum " + std::to_string(quantum), [quantum](nvm::RunLimits& limits) {
                limits.observer = nullptr;
                limits.task_quantum = quantum;
            });
            const auto reason = describe_trap(run.captured.result, edited);
            check(reason.find("the object is not an open channel") != std::string::npos, "the freed channel is refused: " + reason);
        }
    }
}

NEURA_TEST(tier3_tasks, buffered_channel_operations_charge_each_message_before_committing) {
    const auto image = native_tasks(environment);
    Subject buffered{image, {"buffered"}, "a task filling and draining its own channel"};
    Subject shared{image, {"channels"}, "a channel with blocked readers or writers"};
    // Observers need an event for each operation and use the reference path.
    // Drop the observer here so native code can commit the uncontended cases.
    for (const auto quantum : {1ULL, 7ULL, 1'024ULL}) {
        const auto name = "with quantum " + std::to_string(quantum);
        const auto unobserved = [quantum](nvm::RunLimits& limits) {
            limits.observer = nullptr;
            limits.task_quantum = quantum;
        };
        shared.compare(name, unobserved);
        const auto whole = buffered.compare(name, unobserved).captured.result;
        check(whole.completed && whole.peak_queued_messages == 2, "the channel fills before either receive");
        for (const auto count : {0U, 1U, 2U}) {
            const auto run = buffered.compare(name + " and " + std::to_string(count) + " messages", [&](auto& limits) {
                unobserved(limits);
                limits.max_queued_messages = count;
            }).captured.result;
            check(run.peak_queued_messages == count && (count == 2 ? run.completed :
                  !run.completed && run.trap.kind == nvm::TrapKind::MessageLimit), "check before buffering a message");
        }
        if (quantum != 1'024) continue;
        for (const auto steps : sample(1, whole.steps + 1, 200)) {
            buffered.compare(std::to_string(steps) + " steps", [&](auto& limits) {
                unobserved(limits);
                limits.max_steps = steps;
            });
        }
        for (const auto cells : sample(1, whole.peak_heap_cells + 1, 100)) {
            const auto limited = [&](nvm::RunLimits& limits) {
                unobserved(limits);
                limits.max_heap_cells = cells;
            };
            buffered.compare(std::to_string(cells) + " heap cells", limited);
            buffered.compare_heap(std::to_string(cells) + " heap cells", limited);
        }
    }
}

// A buffered message is a heap cell, and the send that would pass the limit
// is the trap. One task fills a large channel, so that for many limits the
// cells run out between two sends.
NEURA_TEST(tier3_tasks, a_buffered_send_stops_at_the_heap_limit_of_tier_0) {
    const auto image = native_tasks(environment);
    Subject subject{image, {"filled"}, "a task filling a large channel"};
    const auto unobserved = [](nvm::RunLimits& limits) {
        limits.observer = nullptr;
        limits.gc = nvm::GCMode::Serial;
    };
    const auto whole = subject.compare("whole", unobserved).captured.result;
    check(whole.completed && whole.peak_queued_messages == 200, "one task fills the channel");
    std::set<std::uint64_t> stopped;
    for (std::uint64_t cells = whole.peak_heap_cells > 230 ? whole.peak_heap_cells - 230 : 1; cells <= whole.peak_heap_cells;
         ++cells) {
        const auto limited = [&](nvm::RunLimits& limits) {
            unobserved(limits);
            limits.max_heap_cells = cells;
        };
        const auto name = std::to_string(cells) + " heap cells";
        const auto run = subject.compare(name, limited).captured.result;
        subject.compare_heap(name, limited);
        if (!run.completed && run.trap.kind == nvm::TrapKind::HeapLimit) stopped.insert(run.peak_queued_messages);
    }
    check(stopped.size() > 150, "the limits stop the task at many places between its sends");
    if (nvm::tier_ceiling() < 2) return;
    check(subject.interpreter.statistics().native.steps > 0, "the sends run in native programs");
    if (jit::native::supported()) check(subject.machine.statistics().native.steps > 0, "the sends run in machine code");
}

// A receive of a scalar is tried in place and deoptimizes when it cannot be
// done there. For a channel of references, and where no channel has a buffer,
// that would be nearly every time, so the operation runs as a helper.
NEURA_TEST(tier3_tasks, a_channel_that_refuses_each_time_is_not_tried_in_place) {
    if (nvm::tier_ceiling() < 2) return;
    const auto image = native_tasks(environment);
    for (const std::string mode : {"tickets", "unbuffered", "buffered"}) {
        Subject subject{image, {mode}, mode};
        const auto unobserved = [](nvm::RunLimits& limits) { limits.observer = nullptr; };
        for (int run = 0; run < 3; ++run) subject.compare("run " + std::to_string(run), unobserved);
        subject.compare_heap("whole", unobserved);
        const auto interpreted = subject.interpreter.statistics().native;
        check(interpreted.steps > 0 && interpreted.state_traps == 0, mode + ": no operation is refused on the IR interpreter");
        if (!jit::native::supported()) continue;
        const auto compiled = subject.machine.statistics().native;
        check(compiled.steps > 0 && compiled.state_traps == 0, mode + ": no operation is refused in machine code");
    }
}

// The program interpreter does the same operations itself in a run without
// tier 3.
NEURA_TEST(tier3_tasks, the_program_interpreter_runs_plain_task_operations) {
    const auto image = native_tasks(environment);
    for (const std::string mode : {"buffered", "tickets", "filled", "unbuffered", "channels", "rendezvous", "refill", "cancel",
                                   "cancel-send", "cancel-receive", "close-send", "close-receive"}) {
        nvm::TierCache cache{image, native_options(Tier3::Off)};
        for (const auto quantum : {1ULL, 2ULL, 3ULL, 7ULL, 32ULL, 1'024ULL}) {
            const auto run = [&](nvm::TierCache* tiers, std::uint64_t steps) {
                return run_tasks(image, tiers, {mode}, [&](nvm::RunLimits& limits) {
                    limits.observer = nullptr;
                    limits.task_quantum = quantum;
                    limits.max_steps = steps;
                }).captured;
            };
            const auto whole = run(nullptr, 20'000'000).result.steps;
            for (const auto steps : sample(1, whole + 1, 60)) {
                const auto name = mode + " with quantum " + std::to_string(quantum) + " and " + std::to_string(steps) + " steps";
                const auto expected = run(nullptr, steps), actual = run(&cache, steps);
                check_same_run(actual.result, expected.result, name);
                check_equal(describe_trap(actual.result, image), describe_trap(expected.result, image), name + ": the ending");
                check_equal(actual.result.peak_heap_cells, expected.result.peak_heap_cells, name + ": peak cells");
                check_equal(actual.result.peak_queued_messages, expected.result.peak_queued_messages, name + ": peak messages");
                check_equal(actual.output, expected.output, name + ": output");
            }
        }
        if (nvm::tier_ceiling() < 2) continue;
        const auto statistics = cache.statistics();
        check(statistics.region_counts.program_steps > 0, mode + ": blocks ran in function programs");
        check(statistics.native.steps == 0, mode + ": no block ran in tier 3");
        if (mode == "buffered") check(statistics.region_counts.state_traps == 0, "no operation is refused");
    }
}

// A run that records the commits of its channels gets each of them, whichever
// tier makes the operation. Such a run ends with an exception where it cannot
// record an operation, a close among them: at the same commit in every tier.
NEURA_TEST(tier3_tasks, recorded_channel_commits_are_those_of_tier_0) {
    using Kind = nvm::ChannelCommit::Kind;
    struct Commits final : nvm::ChannelCommitObserver {
        std::string text;
        std::set<Kind> kinds;
        void committed(const nvm::ChannelCommit& e) override {
            kinds.insert(e.kind);
            text += std::to_string(static_cast<int>(e.kind)) + " tick " + std::to_string(e.tick) + " task " +
                    std::to_string(e.task) + " channel " + std::to_string(e.channel) + " peer " +
                    std::to_string(e.peer) + " value " + std::to_string(e.value) + '\n';
        }
    };
    struct Setting {
        std::string name;
        nvm::TierOptions options;
    };
    std::vector<Setting> settings{{"programs off", native_options(Tier3::Off)},
                                  {"tier 3 off", native_options(Tier3::Off)},
                                  {"tier 3 interpreted", native_options(Tier3::Interp)},
                                  {"tier 3 native", native_options(Tier3::Native)}};
    settings[0].options.programs = nvm::TierOptions::Programs::Off;
    std::set<Kind> kinds;
    const auto image = native_tasks(environment);
    for (const std::string mode : {"buffered", "filled", "tickets", "unbuffered", "channels", "rendezvous", "refill",
                                   "cancel-send", "cancel-receive", "close-send", "close-receive"}) {
        for (const auto& setting : settings) {
            const bool programs = setting.options.programs == nvm::TierOptions::Programs::On;
            nvm::TierCache cache{image, setting.options};
            for (const auto quantum : {7ULL, 1'024ULL, 7ULL, 1'024ULL}) {
                const auto run = [&](nvm::TierCache* tiers) {
                    Commits commits;
                    std::string ending;
                    try {
                        const auto captured = run_tasks(image, tiers, {mode}, [&](nvm::RunLimits& limits) {
                            limits.observer = nullptr;
                            limits.channel_commit_observer = &commits;
                            limits.task_quantum = quantum;
                        }).captured;
                        ending = captured.output + describe_trap(captured.result, image) + " steps " +
                                 std::to_string(captured.result.steps);
                    } catch (const std::invalid_argument& refused) {
                        ending = refused.what();
                    }
                    if (!tiers) kinds.insert(commits.kinds.begin(), commits.kinds.end());
                    return commits.text + ending;
                };
                const auto name = mode + " with quantum " + std::to_string(quantum) + " and " + setting.name;
                const auto expected = run(nullptr);
                check(expected.find(" channel ") != std::string::npos, name + ": the run commits messages");
                check_equal(run(&cache), expected, name);
            }
            if (nvm::tier_ceiling() < 2) continue;
            check((cache.statistics().region_counts.program_steps > 0) == programs,
                  mode + " with " + setting.name + ": where the blocks ran");
        }
    }
    for (const auto kind : {Kind::BufferedSend, Kind::BufferedReceive, Kind::HandOffSend, Kind::HandOffReceive,
                            Kind::CancelledSend, Kind::CancelledReceive}) {
        check(kinds.contains(kind), "a mode makes commits of kind " + std::to_string(static_cast<int>(kind)));
    }
}

NEURA_TEST(tier3_tasks, buffered_transfers_in_nested_calls_preserve_frames_and_limits) {
    const auto image = native_tasks(environment);
    Subject nested{image, {"nested-transfer"}, "channel operations at different call depths"};
    for (const auto quantum : {7ULL, 1'024ULL}) {
        const auto name = "with quantum " + std::to_string(quantum);
        const auto unobserved = [quantum](nvm::RunLimits& limits) {
            limits.observer = nullptr;
            limits.task_quantum = quantum;
        };
        const auto whole = nested.compare(name, unobserved).captured.result;
        check(whole.completed && whole.peak_queued_messages == 12, "the innermost call sees a full channel");
        nested.compare_heap(name, unobserved);
        for (const auto frames : {4U, 8U, 12U, 16U, 20U, 32U}) {
            nested.compare(name + " and " + std::to_string(frames) + " frames", [&](auto& limits) {
                unobserved(limits);
                limits.max_frames = frames;
            });
        }
        for (const auto steps : sample(1, whole.steps + 1, 32)) {
            nested.compare(name + " and " + std::to_string(steps) + " steps", [&](auto& limits) {
                unobserved(limits);
                limits.max_steps = steps;
            });
        }
    }
}

NEURA_TEST(tier3_tasks, waking_a_channel_peer_keeps_fifo_order_and_the_remaining_quantum) {
    const auto image = native_tasks(environment);
    for (const std::string mode : {"rendezvous", "refill", "cancel-send",
                                   "cancel-receive", "close-send", "close-receive"}) {
        Subject subject{image, {mode}, mode};
        for (const auto quantum : {1ULL, 2ULL, 3ULL, 5ULL, 13ULL, 32ULL, 1'024ULL}) {
            const auto name = "with quantum " + std::to_string(quantum);
            const auto unobserved = [&](nvm::RunLimits& limits) {
                limits.observer = nullptr;
                limits.task_quantum = quantum;
            };
            const auto whole = subject.compare(name, unobserved).captured.result;
            check(whole.completed, mode + " " + name + " completes: " + describe_trap(whole, image));
            subject.compare_heap(name, unobserved);
            for (const auto steps : sample(1, whole.steps + 1, 48)) {
                subject.compare(name + " and " + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) {
                    unobserved(limits);
                    limits.max_steps = steps;
                });
            }
        }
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

// tier3_inline_tests.cpp, a_class_new_to_compiled_code_is_called_as_at_tier_0_at_
// every_step_limit, for tasks: code that they share leaves at a new class in one
// of them, or in both, wherever their turns end.
NEURA_TEST(tier3_tasks, a_class_new_to_compiled_code_is_called_as_at_tier_0_in_a_task) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes-tasks.nra"});
    for (const std::string kind : {"second", "failing", "building"}) {
        for (const std::string other_turn : {"12", "7"}) {
            // Built after the dispatch has seen its first class.
            Subject subject{image, {kind, "12", "12", "12"}, "late-classes-tasks " + kind + ' ' + other_turn, 16};
            for (int run = 0; run < 3; ++run) subject.compare("before");
            const bool compiled = nvm::tier_ceiling() >= 2 && jit::native::supported() && !nvm::tier_check_enabled();
            if (compiled) check(leaves_native_code(subject.machine), kind + ": its code leaves at a class it has not seen");
            const auto before = subject.machine.statistics().native.exits;
            subject.arguments = {kind, "12", "5", other_turn};
            const auto whole = subject.compare("whole").captured.result;
            check_equal(whole.completed, kind != "failing", kind + ": how the run ends");
            if (compiled) {
                check(subject.machine.statistics().native.exits > before, kind + ": the new class leaves native code");
            }
            for (std::uint64_t quantum = 1; quantum <= 40; ++quantum) {
                subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
            }
            for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
                for (const auto steps : sample(1, whole.steps + 1, 1'500)) {
                    subject.compare("with quantum " + std::to_string(quantum) + " and " + std::to_string(steps) + " steps",
                                    [&](nvm::RunLimits& limits) {
                                        limits.task_quantum = quantum;
                                        limits.max_steps = steps;
                                    });
                }
                for (const auto cells : sample(1, whole.peak_heap_cells + 2, 300)) {
                    const auto limited = [&](nvm::RunLimits& limits) {
                        limits.task_quantum = quantum;
                        limits.max_heap_cells = cells;
                    };
                    const auto name = "with quantum " + std::to_string(quantum) + " and " + std::to_string(cells) + " heap cells";
                    subject.compare(name, limited);
                    subject.compare_heap(name, limited);
                }
            }
        }
    }
}

// Code left often at a new class is built again once, while the other task is
// inside the old code, or another thread runs it.
NEURA_TEST(tier3_tasks, tasks_and_threads_go_on_when_code_left_at_a_new_class_is_replaced) {
    if (nvm::tier_ceiling() < 2 || !jit::native::supported() || nvm::tier_check_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes-tasks.nra"});
    struct Builds final : nvm::CompileObserver {
        std::atomic<int> replaced = 0;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.kind == std::string_view{"call_exit_rebuild"}) ++replaced;
        }
    };
    const std::vector<std::string> one_class{"second", "300", "300", "300"};
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 5ULL, 7ULL, 16ULL, 61ULL, 1'024ULL, ~0ULL}) {
        for (const std::string other_turn : {"100", "101", "140"}) {
            Builds builds;
            Subject subject{image, one_class, "late-classes-tasks " + other_turn, 16};
            subject.compare("before", quantum_of(quantum));
            subject.machine.observe_compilation(&builds);
            subject.arguments = {"building", "300", "100", other_turn};
            for (int run = 0; run < 3; ++run) subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
            // Shorter turns end before they come to the call.
            if (quantum < 5) continue;
            check_equal(builds.replaced.load(), 1, "the code is replaced once with quantum " + std::to_string(quantum));
        }
    }
    for (int round = 0; round < 20; ++round) {
        Builds builds;
        nvm::TierCache cache(image, native_options(Tier3::Native, 16));
        for (int run = 0; run < 2; ++run) run_tasks(image, &cache, one_class, {});
        cache.observe_compilation(&builds);
        const std::vector<std::string> late{"second", "300", "100", "101"};
        const auto expected = run_tasks(image, nullptr, late, quantum_of(7));
        std::vector<TaskRun> runs(4);
        {
            std::vector<std::jthread> threads;
            for (auto& run : runs) {
                threads.emplace_back([&] {
                    for (int i = 0; i < 3; ++i) run = run_tasks(image, &cache, late, quantum_of(7));
                });
            }
        }
        for (const auto& run : runs) {
            check_same_run(run.captured.result, expected.captured.result, "a run in a thread");
            check_equal(run.captured.output, expected.captured.output, "output of a run in a thread");
            check_equal(run.events, expected.events, "scheduler events of a run in a thread");
        }
        check_equal(builds.replaced.load(), 1, "the code is replaced once for all threads");
    }
}

// tests/backend/tier3/region-tasks.nra: tasks that wait on a channel, or stop at a poll, with
// storage regions open. Each task's regions are its own when it goes on.
NEURA_TEST(tier3_tasks, tasks_keep_their_storage_regions_while_they_wait) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "region-tasks.nra"});
    Subject subject{image, {"60"}, "region-tasks"};
    check(subject.compare("as it is").captured.result.completed, "the tasks run");
    for (const std::uint64_t quantum : {1ULL, 7ULL, 1'024ULL, ~0ULL}) {
        subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
    }
    for (std::uint64_t cells = 1; cells <= 33; ++cells) {
        subject.compare("with " + std::to_string(cells) + " stack cells",
                        [&](nvm::RunLimits& limits) { limits.max_stack_cells = cells; });
    }
    for (std::uint64_t steps = 4'000; steps < 4'120; ++steps) {
        subject.compare("with " + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    const auto statistics = subject.machine.statistics();
    if (nvm::tier_ceiling() < 2 || !jit::native::supported() || !nvm::Heap::native_allocation()) return;
    check(statistics.native.fast_regions > 1000, "the region operations stay in native code");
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

// So do the turns over a text constant, whose charge is in the code.
NEURA_TEST(tier3_tasks, text_constants_of_tasks_match_tier_0_under_every_quantum_and_limit) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"});
    Subject subject{image, {"shared", "8"}, "text constants"};
    for (std::uint64_t quantum = 1; quantum <= 24; ++quantum) {
        subject.compare("with quantum " + std::to_string(quantum), quantum_of(quantum));
    }
    for (const std::uint64_t quantum : {5ULL, 100ULL, 1'024ULL, ~0ULL}) {
        const auto whole = subject.compare("whole", quantum_of(quantum)).captured.result;
        const auto name = "with quantum " + std::to_string(quantum) + " and ";
        for (const auto steps : sample(1, whole.steps + 1, 300)) {
            subject.compare(name + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) {
                limits.task_quantum = quantum;
                limits.max_steps = steps;
            });
        }
        for (const auto cells : sample(1, whole.peak_heap_cells + 2, 150)) {
            subject.compare_heap(name + std::to_string(cells) + " heap cells", [&](nvm::RunLimits& limits) {
                limits.task_quantum = quantum;
                limits.max_heap_cells = cells;
            });
        }
    }
    if (nvm::tier_ceiling() < 2) return;
    check(subject.interpreter.statistics().native.steps > 0, "text constants: blocks ran in native programs");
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

namespace {

// The monotonic clock of a run that shows its steps, so a deadline passes at
// the same step in every tier. When every task is parked it goes to the
// deadline, as virtual time does.
struct StepClock final : nvm::TaskClock {
    const nvm::Execution* running = nullptr;
    std::int64_t ahead = 0;
    std::int64_t now() override { return (running ? static_cast<std::int64_t>(running->steps()) : 0) + ahead; }
    void wait_until(std::int64_t deadline) override { ahead += std::max<std::int64_t>(0, deadline - now()); }
    bool virtual_time() const override { return true; }
};

struct StepClockService final : nvm::HostService {
    explicit StepClockService(StepClock& clock) : clock_(clock) {
        signature_.name = "neura.clock.monotonic";
        signature_.version = 1;
        signature_.success = nvm::HostType(nvr::TypeKind::Signed, 64);
        signature_.error = nvm::HostType(nvr::TypeKind::Unsigned, 32);
    }
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        nvm::HostValue now;
        now.bits = static_cast<std::uint64_t>(clock_.now());
        return nvm::HostCompletion::ok(now);
    }

private:
    StepClock& clock_;
    nvm::HostSignature signature_;
};

// A run of tier/task-polls.nra: everything of it that must be tier 0's.
struct PollRun {
    std::string text;
    std::string output;
    std::string events;
    std::uint64_t steps = 0;
    std::uint64_t peak_cells = 0;
    bool completed = false;
};

PollRun run_polls(const nvr::Image& image, nvm::TierCache* cache, const std::string& mode, std::size_t after, const Adjust& adjust) {
    StepClock clock;
    CapturingConsole console;
    StepClockService monotonic(clock);
    nvm::HostRegistry registry;
    registry.add(console);
    registry.add(monotonic);
    const auto bindings = nvm::bind(image, registry);
    Events events;
    nvm::RunLimits limits;
    limits.max_steps = 1'000'000;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    limits.observer = &events;
    if (adjust) adjust(limits);
    std::vector<std::string> arguments{mode};
    arguments.resize(after + 1, "x");
    nvm::Execution execution(image, arguments, limits);
    clock.running = &execution;
    nvm::DriveHooks hooks;
    hooks.serve = [&](const nvm::Event& event) { return bindings.services.at(event.request.import)->invoke(event.request); };
    const auto last = nvm::drive(execution, bindings, clock, hooks);
    PollRun run;
    run.completed = last.kind == nvm::Event::Kind::Completed;
    run.steps = execution.steps();
    run.peak_cells = execution.peak_heap_cells();
    run.output = console.output();
    run.events = std::move(events.text);
    run.text = run.completed ? "completed" : std::string(nvm::describe(last.trap.kind)) + ": " + last.trap.detail +
                                                 " in function " + std::to_string(last.trap.function) + " block " +
                                                 std::to_string(last.trap.block);
    return run;
}

struct PollSubject {
    const nvr::Image& image;
    std::string mode;
    nvm::TierCache machine{image, native_options(Tier3::Native)};
    nvm::TierCache interpreter{image, native_options(Tier3::Interp)};
    nvm::TierCache programs{image, native_options(Tier3::Off)};

    PollRun compare(std::size_t after, const std::string& what, const Adjust& adjust) {
        const auto expected = run_polls(image, nullptr, mode, after, adjust);
        for (auto* cache : {&machine, &interpreter, &programs}) {
            const auto name = mode + " after " + std::to_string(after) + ' ' + what +
                              (cache == &machine ? ", machine code" : cache == &interpreter ? ", IR interpreter" : ", program interpreter");
            const auto actual = run_polls(image, cache, mode, after, adjust);
            check_equal(actual.text, expected.text, name + ": the ending");
            check_equal(actual.output, expected.output, name + ": output");
            check_equal(actual.steps, expected.steps, name + ": steps");
            check_equal(actual.peak_cells, expected.peak_cells, name + ": peak cells");
            check_equal(actual.events, expected.events, name + ": scheduler events");
        }
        return expected;
    }
};

const char* const poll_modes[] = {"parent", "sibling", "nested", "inherited", "scope", "deadline"};

nvr::Image task_polls(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier" / "task-polls.nra"});
}

bool asks(const nvr::Exit& exit, nvr::SchedulerOp operation = nvr::SchedulerOp::TaskCancelled) {
    return exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == operation;
}

template <typename Accepts>
bool has_exit(const nvr::Function& function, const Accepts& accepts) {
    return std::ranges::any_of(function.blocks, [&](const nvr::Block& block) { return std::ranges::any_of(block.exits, accepts); });
}

// The function `polls` of the program, and `settles`, which never asks.
std::pair<std::uint32_t, std::uint32_t> polls_and_settles(const nvr::Image& image) {
    std::uint32_t requested = nvr::absent, polls = nvr::absent, settles = nvr::absent;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        if (has_exit(image.functions[f], [](const nvr::Exit& exit) { return asks(exit); })) requested = f;
    }
    check(requested != nvr::absent, "the program asks for its cancellation");
    const auto asks_in = [&](const nvr::Function& function) {
        return has_exit(function, [&](const nvr::Exit& exit) {
            return asks(exit) || (exit.kind == nvr::ExitKind::Call && exit.target == requested);
        });
    };
    const auto is_bool = [&](const nvr::Function& function) {
        return function.parameter_count == 1 && image.types.at(function.result_type).kind == nvr::TypeKind::Bool;
    };
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        if (is_bool(image.functions[f]) && asks_in(image.functions[f])) {
            check(polls == nvr::absent, "one function polls");
            polls = f;
        }
    }
    check(polls != nvr::absent, "the function that polls");
    // The one the item calls, which stands before it.
    for (const auto& function : image.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Call || exit.target == polls || !is_bool(image.functions[exit.target])) continue;
                const auto& called = image.functions[exit.target];
                const auto loops = has_exit(called, [](const nvr::Exit& e) { return e.poll; });
                if (loops && called.frame_types.at(0) == image.functions[polls].frame_types.at(0)) settles = exit.target;
            }
        }
    }
    check(settles != nvr::absent, "the function that only computes");
    return {polls, settles};
}

} // namespace

// Asking whether the task is cancelled, or when its deadline is, stays in
// native code (tier2::scheduler_read) and sees what tier 0 sees: the parent,
// a sibling's report, an outer scope or a deadline cancels at every step of
// the asking tasks, or a task asks a scope of its own, under quanta that end their turns everywhere around it.
NEURA_TEST(tier3_tasks, a_cancellation_is_seen_in_native_code_where_tier_0_sees_it) {
    const auto image = task_polls(environment);
    for (const std::string mode : poll_modes) {
        PollSubject subject{image, mode};
        std::set<std::string> answers;
        const std::size_t step = mode == "deadline" ? 7 : 1;
        for (std::size_t after = 0; after <= 48 * step; after += step) {
            for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 5ULL, 7ULL, 16ULL, 61ULL, 1'024ULL, ~0ULL}) {
                const auto run = subject.compare(after, "with quantum " + std::to_string(quantum), quantum_of(quantum));
                check(run.completed, mode + ": the run completes: " + run.text);
                answers.insert(run.output);
            }
        }
        check(answers.size() > 20, mode + ": the cancellation comes at different turns: " + std::to_string(answers.size()));
        if (nvm::tier_ceiling() < 2) continue;
        check(subject.interpreter.statistics().native.steps > 0, mode + ": blocks ran in native programs");
        if (jit::native::supported()) check(subject.machine.statistics().native.steps > 0, mode + ": blocks ran in machine code");
        for (const auto* cache : {&subject.machine, &subject.interpreter}) {
            const auto statistics = cache->statistics();
            check(!statistics.native_inline_refusals.contains("verification"), mode + ": the inlined programs are well formed");
            for (const auto& [reason, count] : statistics.native_rejections) {
                check(false, mode + ": a native program was refused " + std::to_string(count) + " times: " + reason);
            }
        }
    }
}

#ifdef NEURA_TEST_FRAME_HOOKS
// A run that starts near the end of its heap's handle table gets a larger one
// at a collection and goes on in native code, alone or beside tasks. While a
// request deadline or a scope's is set it stays with the table it has.
// The run starts near the end, not at its first handle: a program that uses up
// all of them on its own takes too long here and is a check to make by hand.
NEURA_TEST(tier3_tasks, a_run_at_the_end_of_its_handle_table_extends_it_when_no_deadline_waits) {
    nvm::Heap heap;
    heap.prepare_native_handles();
    const auto end = heap.mapped_handles();
    // A check of the whole heap after every change would walk every handle up to
    // the table's end: NEURA_TIER3_VERIFY=code has the other checks.
    if (end == 0 || nvm::tier_ceiling() < 2 || nvm::tier_shadow_enabled() || nvm::tier3::verify_heap_enabled()) return;
    const auto alone = build_program({backend_dir(environment) / "tier" / "handle-table.nra"});
    const auto tasks = build_program({backend_dir(environment) / "tier" / "handle-table-tasks.nra"});
    const Adjust request = [](nvm::RunLimits& limits) {
        limits.request_deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      (std::chrono::steady_clock::now() + std::chrono::hours(1)).time_since_epoch()).count();
    };
    const struct {
        const nvr::Image& image;
        std::string mode;
        Adjust adjust;
        std::uint64_t extended;
        std::string label;
    } cases[] = {
        {alone, "", {}, 1, "alone"},
        {alone, "", request, 0, "a request deadline"},
        {tasks, "tasks", {}, 1, "tasks"},
        {tasks, "tasks", request, 0, "tasks and a request deadline"},
        {tasks, "deadline", {}, 0, "a scope deadline"},
        {tasks, "after", {}, 1, "after a scope deadline"},
    };
    struct Restore {
        ~Restore() { nvm::tier3::handles_from() = 0; }
    } restore;
    for (const auto& c : cases) {
        const Adjust adjust = [&c](nvm::RunLimits& limits) {
            limits.max_heap_cells = 8'000;  // several collections in a short run
            if (c.adjust) c.adjust(limits);
        };
        const auto expected = run_polls(c.image, nullptr, c.mode, 0, adjust);
        check(expected.completed, c.label + ": the run completes");
        for (const auto mode : {Tier3::Native, Tier3::Interp}) {
            if (mode == Tier3::Native && !jit::native::supported()) continue;
            const auto name = c.label + (mode == Tier3::Native ? ", machine code" : ", IR interpreter");
            nvm::TierCache far(c.image, native_options(mode));
            run_polls(c.image, &far, c.mode, 0, adjust);
            nvm::TierCache cache(c.image, native_options(mode));
            nvm::tier3::handles_from() = end - 500;
            nvm::tier3::extended_tables() = 0;
            const auto actual = run_polls(c.image, &cache, c.mode, 0, adjust);
            nvm::tier3::handles_from() = 0;
            check_equal(nvm::tier3::extended_tables().load(), c.extended, name + ": tables extended");
            check_equal(actual.text, expected.text, name + ": the ending");
            check_equal(actual.output, expected.output, name + ": output");
            check_equal(actual.steps, expected.steps, name + ": steps");
            check_equal(actual.peak_cells, expected.peak_cells, name + ": peak cells");
            check_equal(actual.events, expected.events, name + ": scheduler events");
            check(cache.statistics().native.steps > expected.steps / 2, name + ": blocks ran in native code");
            // Code that still used the old table's address would find no
            // entry there and deoptimize: the results would be the same.
            check(cache.statistics().native_deopts == far.statistics().native_deopts, name + ": native code leaves at the same blocks");
        }
    }
}
#endif

NEURA_TEST(tier3_tasks, asking_tasks_stop_where_tier_0_does_at_every_limit) {
    const auto image = task_polls(environment);
    for (const std::string mode : poll_modes) {
        PollSubject subject{image, mode};
        const std::size_t after = mode == "deadline" ? 60 : 9;
        for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
            const auto name = "with quantum " + std::to_string(quantum) + " and ";
            const auto whole = subject.compare(after, name + "no limit", quantum_of(quantum));
            for (const auto steps : sample(1, whole.steps + 1, 500)) {
                subject.compare(after, name + std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_steps = steps;
                });
            }
            for (const auto cells : sample(whole.peak_cells > 250 ? whole.peak_cells - 250 : 1, whole.peak_cells + 2, 260)) {
                subject.compare(after, name + std::to_string(cells) + " heap cells", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_heap_cells = cells;
                });
            }
            for (std::uint32_t frames = 1; frames <= 8; ++frames) {
                subject.compare(after, name + std::to_string(frames) + " frames", [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.max_frames = frames;
                });
            }
        }
    }
}

// The question does not end native code: a task that only asks and computes
// leaves it as seldom as one that only computes.
NEURA_TEST(tier3_tasks, a_task_that_asks_stays_in_native_code) {
    if (nvm::tier_ceiling() < 2 || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
    const auto image = task_polls(environment);
    for (const auto tier3 : {Tier3::Native, Tier3::Interp}) {
        if (tier3 == Tier3::Native && !jit::native::supported()) continue;
        nvm::TierCache cache(image, native_options(tier3));
        const auto quantum = quantum_of(1'024);
        for (int warm = 0; warm < 4; ++warm) run_polls(image, &cache, "root", 0, quantum);
        std::vector<std::uint64_t> slow;
        for (const std::size_t more : {0U, 100U}) {
            const auto before = cache.statistics().native;
            const auto run = run_polls(image, &cache, "root", more, quantum);
            const auto after = cache.statistics().native;
            // 200 + 40 + 20 questions, 20 of the deadline, and `more`.
            check(after.exits - before.exits <= 4, "exits from native code: " + std::to_string(after.exits - before.exits));
            check((run.steps - (after.steps - before.steps)) * 10 < run.steps,
                  std::to_string(after.steps - before.steps) + " of " + std::to_string(run.steps) + " steps in native code");
            // Nor does it count as the state operation its exit does not have.
            // A heap that native code cannot allocate from (AddressSanitizer's)
            // makes the program's own allocations through the helper.
            slow.push_back(after.slow_allocations - before.slow_allocations);
            if (after.fast_allocations != before.fast_allocations) {
                check_equal(slow.back(), std::uint64_t{0}, "allocations through the helper");
            }
        }
        check_equal(slow[1], slow[0], "allocations through the helper with more questions");
    }
}

// The oracle runs beside the native code and compares frames and tasks.
NEURA_TEST(tier3_tasks, the_shadow_finds_no_difference_in_asking_tasks) {
    const auto image = task_polls(environment);
    for (const std::string mode : poll_modes) {
        nvm::TierCache cache(image, native_options(Tier3::Native));
        for (const std::size_t after : {0U, 5U, 11U, 90U}) {
            for (const std::uint64_t quantum : {1ULL, 7ULL, 1'024ULL}) {
                nvm::TierShadowHooks hooks;
                std::vector<std::string> reports;
                hooks.every_heap = true;
                hooks.report = [&](const std::string& text) { reports.push_back(text); };
                hooks.notice = [&](const std::string& text) { reports.push_back(text); };
                const auto run = run_polls(image, &cache, mode, after, [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.tier_shadow = &hooks;
                });
                check(run.completed, mode + ": the run completes: " + run.text);
                check(reports.empty(), mode + ": the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
                if (nvm::tier_ceiling() >= 2) check(hooks.syncs > 0, mode + ": the oracle reached sync points");
            }
        }
    }
}

// Where tier 0 refuses the question, native code does, with the same trap: in
// an item of a parallel map and with a class hook event open. The compiler
// makes neither, so the image is edited.
NEURA_TEST(tier3_tasks, a_question_that_tier_0_refuses_traps_in_native_code) {
    const auto program = task_polls(environment);
    const auto [polls, settles] = polls_and_settles(program);
    {
        auto image = program;
        std::size_t turned = 0;
        for (auto& function : image.functions) {
            for (auto& block : function.blocks) {
                for (auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::Call || exit.target != settles) continue;
                    exit.target = polls;
                    ++turned;
                }
            }
        }
        check_equal(turned, std::size_t{1}, "the item asks");
        const auto edited = nvr::load(nvr::encode(image));
        PollSubject subject{edited, "items"};
        for (int run = 0; run < 4; ++run) {
            const auto ended = subject.compare(0, "run " + std::to_string(run), quantum_of(1'024));
            check(ended.text.find("a parallel item cannot use tasks") != std::string::npos, "the item traps: " + ended.text);
        }
    }
    {
        auto image = program;
        // `watched` writes a field and then calls `polls`.
        const auto word = std::ranges::find_if(image.types, [](const nvr::Type& type) {
            return type.kind == nvr::TypeKind::Unsigned && type.width == 32;
        });
        check(word != image.types.end(), "the type of a policy word");
        const auto policy = static_cast<std::uint32_t>(image.constants.size());
        std::size_t opened = 0;
        for (auto& function : image.functions) {
            if (!has_exit(function, [&](const nvr::Exit& exit) { return exit.kind == nvr::ExitKind::Call && exit.target == polls; })) continue;
            for (auto& block : function.blocks) {
                for (auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::WriteField) continue;
                    const auto layout = image.types.at(exit.arguments.at(0).type).reference;
                    std::vector<std::uint8_t> bytes;
                    for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<std::uint8_t>((layout + 1) >> shift));
                    image.constants.push_back({static_cast<std::uint32_t>(word - image.types.begin()), std::move(bytes)});
                    nvr::Value constant;
                    constant.kind = nvr::ValueKind::Constant;
                    constant.type = static_cast<std::uint32_t>(word - image.types.begin());
                    constant.index = policy;
                    exit.operation = nvr::StateOp::HookEnter;
                    exit.immediate = 0;
                    exit.arguments = {constant, exit.arguments.at(0)};
                    ++opened;
                }
            }
        }
        check_equal(opened, std::size_t{1}, "an event is open where the task asks");
        const auto edited = nvr::load(nvr::encode(image));
        PollSubject subject{edited, "watched"};
        for (int run = 0; run < 4; ++run) {
            const auto ended = subject.compare(0, "run " + std::to_string(run), quantum_of(1'024));
            check(ended.text.find("a scheduler operation with a class hook event open") != std::string::npos,
                  "the question traps: " + ended.text);
        }
    }
}

// A task that waits for a child holds the locks of both for a moment, in a join
// and in a select. The answer is that of the reference scheduler: also where a
// select waited for the child before, and where the child ends just when its
// parent starts to wait.
NEURA_TEST(tier3_tasks, a_parent_of_the_parallel_engine_waits_for_a_child_that_may_end_at_once) {
    for (const std::string name : {"join-after-select", "join-at-the-end"}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / (name + ".nra")});
        nvm::TierCache cache(image, native_options(Tier3::Native));
        const auto expected = run_tasks(image, &cache, {}, [](nvm::RunLimits&) {});
        check(expected.captured.result.completed, name + " completes");
        for (const std::uint32_t workers : {1U, 2U, 4U}) {
            for (int round = 0; round < 5; ++round) {
                const auto parallel = run_tasks(image, &cache, {}, [&](nvm::RunLimits& limits) {
                    limits.observer = nullptr;
                    limits.scheduler_mode = nvm::SchedulerMode::Parallel;
                    limits.parallel_config.workers = workers;
                });
                const auto label = name + " with " + std::to_string(workers) + " workers";
                check(parallel.captured.result.completed, label + " completes: " + parallel.captured.result.trap.detail);
                check_equal(parallel.captured.output, expected.captured.output, label);
            }
        }
    }
}

// The parallel engine runs no native program, so no native code asks beside
// another thread that cancels. Its tasks still see the cancellation.
NEURA_TEST(tier3_tasks, asking_tasks_of_the_parallel_engine_stay_out_of_native_code) {
    const auto image = task_polls(environment);
    for (const std::string mode : {"parent", "sibling", "nested", "inherited"}) {
        nvm::TierCache cache(image, native_options(Tier3::Native));
        for (int round = 0; round < 30; ++round) {
            for (const std::uint32_t workers : {1U, 2U, 4U}) {
                nvm::RunLimits limits;
                limits.tier = 2;
                limits.tier_cache = &cache;
                limits.scheduler_mode = nvm::SchedulerMode::Parallel;
                limits.parallel_config.workers = workers;
                limits.max_steps = 1'000'000;
                std::vector<std::string> arguments{mode};
                arguments.resize(static_cast<std::size_t>(round) + 1, "x");
                StepClock clock;
                CapturingConsole console;
                StepClockService monotonic(clock);
                nvm::HostRegistry registry;
                registry.add(console);
                registry.add(monotonic);
                const auto result = nvm::run(image, nvm::bind(image, registry), arguments, limits);
                const auto name = mode + " round " + std::to_string(round) + " with " + std::to_string(workers) + " workers";
                check(result.completed, name + ": the run completes: " + describe_trap(result, image));
                check(console.output().find("here true") == std::string::npos, name + ": the outer scope is not cancelled");
            }
        }
        check_equal(cache.statistics().native.entered, std::uint64_t{0}, mode + ": native activations beside threads");
        check_equal(cache.statistics().native.steps, std::uint64_t{0}, mode + ": native steps beside threads");
    }
}

const char* const channel_modes[] = {"buffered", "meeting", "tries", "parcels", "closed", "cancelled", "crowd", "deadline", "wakes", "selects"};

nvr::Image task_channels(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier" / "task-channels.nra"});
}

// A value goes through a channel in native code (tier2::channel_transfer) as
// it does at tier 0: with room and without, to a task that waits and to one
// that does not, before and after the channel closes or the tasks are
// cancelled. A task it wakes gets its turn when tier 0 gives it.
NEURA_TEST(tier3_tasks, channels_in_native_code_match_tier_0_at_every_position) {
    const auto image = task_channels(environment);
    for (const std::string mode : channel_modes) {
        PollSubject subject{image, mode};
        std::set<std::string> schedules;
        for (std::size_t after = 0; after <= 32; ++after) {
            for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 5ULL, 7ULL, 16ULL, 61ULL, 1'024ULL}) {
                const auto run = subject.compare(after, "with quantum " + std::to_string(quantum), quantum_of(quantum));
                check(run.completed, mode + ": the run completes: " + run.text);
                schedules.insert(run.events);
            }
        }
        check(schedules.size() > (mode == "wakes" ? 5U : 50U), mode + ": the tasks meet in different orders: " + std::to_string(schedules.size()));
        if (nvm::tier_ceiling() < 2) continue;
        for (const auto* cache : {&subject.machine, &subject.interpreter}) {
            const auto statistics = cache->statistics();
            if (cache == &subject.interpreter || jit::native::supported()) {
                check(statistics.native.steps > 0, mode + ": blocks ran in native programs");
            }
            check(!statistics.native_inline_refusals.contains("verification"), mode + ": the inlined programs are well formed");
            for (const auto& [reason, count] : statistics.native_rejections) {
                check(false, mode + ": a native program was refused " + std::to_string(count) + " times: " + reason);
            }
        }
    }
}

NEURA_TEST(tier3_tasks, channels_in_native_code_stop_where_tier_0_does_at_every_limit) {
    const auto image = task_channels(environment);
    std::set<std::string> endings;
    for (const std::string mode : channel_modes) {
        PollSubject subject{image, mode};
        const std::size_t after = 9;
        for (const std::uint64_t quantum : {3ULL, 1'024ULL}) {
            const auto name = "with quantum " + std::to_string(quantum) + " and ";
            const auto whole = subject.compare(after, name + "no limit", quantum_of(quantum));
            const auto limited = [&](const std::string& what, const Adjust& limit) {
                const auto run = subject.compare(after, name + what, [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limit(limits);
                });
                endings.insert(run.text.substr(0, run.text.find(" in function")));
            };
            for (const auto steps : sample(1, whole.steps + 1, 300)) {
                limited(std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
            }
            for (const auto cells : sample(whole.peak_cells > 250 ? whole.peak_cells - 250 : 1, whole.peak_cells + 2, 200)) {
                limited(std::to_string(cells) + " heap cells", [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
            }
            for (std::uint32_t frames = 1; frames <= 8; ++frames) {
                limited(std::to_string(frames) + " frames", [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
            }
            for (std::uint32_t queued = 0; queued <= 9; ++queued) {
                limited(std::to_string(queued) + " queued messages",
                        [&](nvm::RunLimits& limits) { limits.max_queued_messages = queued; });
            }
        }
    }
    check(std::ranges::any_of(endings, [](const std::string& text) { return text.find("buffering another message") != std::string::npos; }),
          "a send met the limit of queued messages");
    check(std::ranges::any_of(endings, [](const std::string& text) { return text.find("channel message") != std::string::npos; }),
          "a send met the limit of heap cells");
}

// A channel operation that need not wait does not end native code.
NEURA_TEST(tier3_tasks, a_task_that_uses_a_channel_stays_in_native_code) {
    if (nvm::tier_ceiling() < 2 || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
    const auto image = task_channels(environment);
    for (const auto tier3 : {Tier3::Native, Tier3::Interp}) {
        if (tier3 == Tier3::Native && !jit::native::supported()) continue;
        nvm::TierCache cache(image, native_options(tier3));
        const auto quantum = quantum_of(1'024);
        for (int warm = 0; warm < 4; ++warm) run_polls(image, &cache, "root", 0, quantum);
        std::vector<std::uint64_t> slow;
        for (const std::size_t more : {0U, 100U}) {
            const auto before = cache.statistics().native;
            const auto run = run_polls(image, &cache, "root", more, quantum);
            const auto after = cache.statistics().native;
            // 600 sends, 300 receives, 300 tries, what they received, and a
            // third of that again with `more`.
            check(after.exits - before.exits <= 6, "exits from native code: " + std::to_string(after.exits - before.exits));
            check((run.steps - (after.steps - before.steps)) * 10 < run.steps,
                  std::to_string(after.steps - before.steps) + " of " + std::to_string(run.steps) + " steps in native code");
            // As in a_task_that_asks_stays_in_native_code.
            slow.push_back(after.slow_allocations - before.slow_allocations);
            if (after.fast_allocations != before.fast_allocations) {
                check_equal(slow.back(), std::uint64_t{0}, "allocations through the helper");
            }
        }
        check_equal(slow[1], slow[0], "allocations through the helper with more transfers");
    }
}

NEURA_TEST(tier3_tasks, the_shadow_finds_no_difference_in_channels) {
    const auto image = task_channels(environment);
    for (const std::string mode : channel_modes) {
        nvm::TierCache cache(image, native_options(Tier3::Native));
        for (const std::size_t after : {0U, 5U, 11U, 40U}) {
            for (const std::uint64_t quantum : {1ULL, 7ULL, 1'024ULL}) {
                nvm::TierShadowHooks hooks;
                std::vector<std::string> reports;
                hooks.every_heap = true;
                hooks.report = [&](const std::string& text) { reports.push_back(text); };
                hooks.notice = [&](const std::string& text) { reports.push_back(text); };
                const auto run = run_polls(image, &cache, mode, after, [&](nvm::RunLimits& limits) {
                    limits.task_quantum = quantum;
                    limits.tier_shadow = &hooks;
                });
                check(run.completed, mode + ": the run completes: " + run.text);
                check(reports.empty(), mode + ": the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
                if (nvm::tier_ceiling() >= 2) check(hooks.syncs > 0, mode + ": the oracle reached sync points");
            }
        }
    }
}

// What the compiler never makes, tier 0 refuses, and so does native code: a
// value that is not of the channel's type, and taking one that never came.
NEURA_TEST(tier3_tasks, a_transfer_that_tier_0_refuses_traps_in_native_code) {
    const auto program = task_channels(environment);
    const auto edit = [&](nvr::SchedulerOp operation, const std::function<void(nvr::Image&, nvr::Exit&)>& change) {
        auto image = program;
        std::size_t changed = 0;
        for (auto& function : image.functions) {
            for (auto& block : function.blocks) {
                for (auto& exit : block.exits) {
                    if (!asks(exit, operation)) continue;
                    change(image, exit);
                    ++changed;
                }
            }
        }
        check(changed > 0, "the program has the operation");
        return nvr::load(nvr::encode(image));
    };
    const auto traps = [&](const nvr::Image& image, const std::string& text) {
        PollSubject subject{image, "root"};
        for (int run = 0; run < 4; ++run) {
            const auto ended = subject.compare(0, "run " + std::to_string(run), quantum_of(1'024));
            check(ended.text.find(text) != std::string::npos, "the operation traps: " + ended.text);
        }
    };
    traps(edit(nvr::SchedulerOp::ChannelOpen, [](nvr::Image& image, nvr::Exit& exit) {
              for (std::uint32_t t = 0; t < image.types.size(); ++t) {
                  if (image.types[t].kind == nvr::TypeKind::Bool) exit.target = t;
              }
          }), "the value does not have the channel's element type");
    traps(edit(nvr::SchedulerOp::ChannelReceive, [](nvr::Image& image, nvr::Exit& exit) {
              // The receive says that a value came, and receives none.
              std::uint32_t word = 0;
              while (image.types.at(word).kind != nvr::TypeKind::Unsigned || image.types.at(word).width != 32) ++word;
              image.constants.push_back({word, {0, 0, 0, 0}});
              nvr::Value zero;
              zero.kind = nvr::ValueKind::Constant;
              zero.type = word;
              zero.index = static_cast<std::uint32_t>(image.constants.size() - 1);
              const auto slot = exit.result_slot;
              const auto resume = exit.resume;
              exit = nvr::Exit{};
              exit.kind = nvr::ExitKind::Continue;
              exit.resume = resume;
              exit.assignments.push_back({slot, zero});
          }), "no received value of the slot's type to take");
}

} // namespace neura::testing
