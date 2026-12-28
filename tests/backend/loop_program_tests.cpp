// The loop programs of the parallel scheduler (docs/runtime/NVM.md, "Parallel
// execution"): tests/backend/tier/parallel-loops.nra with a program for every
// loop at its first turn, against tier 0 of the reference scheduler and
// against the parallel scheduler block by block. A run must agree in its
// result or trap with its text and place, its steps and its output, at every
// step limit, and a trace recorded with either must hold the same events and
// replay with the other. The `loop_programs` suite (backend-loop-programs).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "nvm/driver.hpp"
#include "nvm/loop_program.hpp"
#include "nvm/parallel_trace_v5.hpp"
#include "nvm/tier1.hpp"

#include <algorithm>
#include <set>

namespace neura::testing {
namespace {

// Every region and loop program at its first chance.
nvm::TierOptions loop_options() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    options.native_after = 1;
    options.loop_program_after = 1;
    options.record_statistics = true;
    return options;
}

nvr::Image loops_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier" / "parallel-loops.nra"});
}

struct Setup {
    std::uint64_t workers = 0;  // 0: the reference scheduler
    std::uint64_t quantum = 1024;
    std::uint64_t max_steps = 50'000'000;
    nvm::ParallelTraceRecorder* recorder = nullptr;
    nvm::ParallelTraceReplayer* replayer = nullptr;
};

Captured run_loops(const nvr::Image& image, nvm::TierCache* cache, const std::vector<std::string>& arguments,
                   const Setup& setup) {
    nvm::RunLimits limits;
    limits.max_steps = setup.max_steps;
    limits.task_quantum = setup.quantum;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    if (setup.workers) {
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = setup.workers;
    }
    limits.parallel_trace_recorder = setup.recorder;
    limits.parallel_trace_replayer = setup.replayer;
    return run_captured(image, limits, std::nullopt, arguments);
}

// Whether this build and machine make loop programs at all.
bool have_programs() { return jit::native::supported() && nvm::tier_ceiling() >= 2; }

// The kind and place of the ending, the output and the steps.
void check_same_end(const Captured& actual, const Captured& expected, const std::string& label, bool steps = true,
                    bool replayed = false) {
    check_equal(actual.result.completed, expected.result.completed, label + ": completed");
    check(actual.result.trap.kind == expected.result.trap.kind, label + ": trap kind");
    check_equal(actual.result.trap.reason, expected.result.trap.reason, label + ": trap reason");
    check_equal(actual.result.trap.function, expected.result.trap.function, label + ": trap function");
    check_equal(actual.result.trap.block, expected.result.trap.block, label + ": trap block");
    check(actual.result.trap.callers == expected.result.trap.callers, label + ": trap callers");
    // A replay makes no host request.
    if (!replayed) check_equal(actual.output, expected.output, label + ": output");
    if (steps) check_equal(actual.result.steps, expected.result.steps, label + ": steps");
}

// And the status and the whole text of a trap, which differ between the two
// schedulers.
void check_same_text(const nvr::Image& image, const Captured& actual, const Captured& expected, const std::string& label) {
    check_equal(describe_trap(actual.result, image), describe_trap(expected.result, image), label + ": the ending");
    check_equal(actual.result.status, expected.result.status, label + ": status");
}

nvm::ParallelTraceManifest manifest_of(const nvr::Image& image, const std::vector<std::string>& arguments,
                                       const Setup& setup) {
    nvm::ParallelTraceManifest manifest;
    manifest.image_digest = nvm::compute_image_digest(image);
    manifest.worker_count = static_cast<std::uint32_t>(setup.workers);
    manifest.max_tasks = nvm::RunLimits{}.max_tasks;
    manifest.max_steps = setup.max_steps;
    manifest.max_heap_cells = nvm::RunLimits{}.max_heap_cells;
    manifest.arguments = arguments;
    return manifest;
}

// The modes of one task, which end the same way under any schedule.
const char* const alone[] = {"values",   "widths", "nested", "floats", "infinity", "canonical", "payload", "signaling",
                             "negative", "dirty",  "single", "divide", "overflow", "range",  "calls",     "fields"};
// The modes of several tasks whose totals no schedule changes.
const char* const together[] = {"four", "heap", "channel"};

} // namespace

// Every operation outside this list is refused. The list is written out again
// here on purpose: a new entry needs a reason in both places.
NEURA_TEST(loop_programs, only_operations_on_values_are_admitted) {
    using nvm::tier3::Op;
    const std::set<Op> admitted = {
        Op::Const,  Op::RunConst,   Op::EntryLoad, Op::EntryFlag,   Op::EntryCounter, Op::Phi,    Op::Lift,      Op::Mask,
        Op::Gather, Op::CounterAdd, Op::Budget,    Op::SwitchCheck, Op::Guard,        Op::Jump,   Op::Branch,    Op::Switch,
        Op::Leave,  Op::Deopt,      Op::WriteBack, Op::Select,      Op::Canon,        Op::LoopBound, Op::BudgetHeld};
    for (unsigned value = 0; value < 256; ++value) {
        const auto op = static_cast<Op>(value);
        check_equal(nvm::tier3::value_only(op), admitted.contains(op), "operation " + std::to_string(value));
    }
}

NEURA_TEST(loop_programs, runs_match_tier_0_under_every_worker_count_and_quantum) {
    const auto image = loops_image(environment);
    const auto compare = [&](const char* mode, bool several) {
        const std::vector<std::string> arguments{mode, "9000"};
        const auto expected = run_loops(image, nullptr, arguments, {});
        const auto plain = run_loops(image, nullptr, arguments, {1});
        nvm::TierCache cache(image, loop_options());
        for (const std::uint64_t workers : {1, 2, 4}) {
            for (const std::uint64_t quantum : {1, 3, 7, 100, 1'000, 1'024, 1'025, 4'096, 100'000}) {
                if (several && quantum < 100) continue;
                const auto label = std::string(mode) + " on " + std::to_string(workers) + " workers with quantum " +
                                   std::to_string(quantum);
                const auto actual = run_loops(image, &cache, arguments, {workers, quantum});
                check_same_end(actual, expected, label);
                check_same_text(image, actual, plain, label);
            }
        }
        if (!have_programs()) return;
        const auto statistics = cache.statistics();
        check(statistics.loop_programs > 0, std::string(mode) + ": a loop has a program");
        check(statistics.loop_program_blocks > 9'000, std::string(mode) + ": its blocks ran in the program");
    };
    for (const auto* mode : alone) compare(mode, false);
    for (const auto* mode : together) compare(mode, true);
}

// What a program takes for granted on entry is checked on every entry: its
// reads are initialized, and a float it takes as canonical is so.
NEURA_TEST(loop_programs, a_loop_is_entered_only_with_the_frame_its_program_expects) {
    if (!have_programs()) return;
    const auto image = loops_image(environment);
    nvm::TierCache cache(image, loop_options());
    for (const char* mode : {"values", "floats", "canonical", "calls", "fields", "nested"}) {
        (void)run_loops(image, &cache, {mode, "30000"}, {2, 100});
    }
    std::size_t programs = 0;
    std::size_t inner = 0;
    std::size_t unset = 0;
    std::size_t uncanonical = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        for (std::uint32_t block = 0; block < image.functions[function].blocks.size(); ++block) {
            const auto found = cache.region(function, block, 1);
            if (!found.region) continue;
            auto& record = cache.loop_record(*found.region);
            cache.build_loop_program(*found.region, record);
            const auto* loop = record.program.load();
            check(record.settled.load(), "a loop is settled once");
            if (!loop) continue;
            ++programs;
            check(loop->at(block) == loop->programs.front().get(), "the loop's own entry comes first");
            if (loop->programs.size() > 1) ++inner;
            for (const auto& part : loop->programs) {
                const auto& ir = part->ir;
                for (const auto& b : ir.blocks) {
                    for (const auto id : b.insts) check(nvm::tier3::value_only(ir.insts[id].op), "an admitted operation");
                }
                const auto count = image.functions[function].frame_types.size();
                nvm::tier3::LoopRunner runner;
                runner.size(count);
                std::fill_n(runner.slots(), count, 0);
                std::fill_n(runner.flags(), count, std::uint8_t{1});
                check(runner.admits(*loop, *part), "a frame of zeros is admitted");
                const auto* entry = loop->region->entry_at(ir.entries.front().block);
                check(entry != nullptr, "the program's region has its entry");
                for (std::uint32_t slot = 0; slot < count; ++slot) {
                    const bool checked = std::ranges::find(entry->reads, slot) != entry->reads.end();
                    check_equal(entry->flags[slot] == nvm::tier2::Region::flag_unknown, !checked,
                                "the program knows the flags the entry check finds, and no others");
                }
                for (const auto slot : entry->reads) {
                    runner.flags()[slot] = 0;
                    check(!runner.admits(*loop, *part), "a read of a slot nobody wrote is refused");
                    runner.flags()[slot] = 1;
                    ++unset;
                }
                if (ir.clean_slots.empty()) continue;
                for (const auto slot : ir.clean_slots.front()) {
                    const auto width = ir.slot_types[slot].width;
                    const std::uint64_t nan = width == 64 ? 0x7FF8000000000011ULL : width == 32 ? 0x7FC00011ULL : 0x7E11ULL;
                    runner.slots()[slot] = nan;
                    check(!runner.admits(*loop, *part), "a NaN with a payload is refused");
                    runner.slots()[slot] = nvm::tier3::canonical_nan(nan, width);
                    check(runner.admits(*loop, *part), "the canonical NaN is admitted");
                    ++uncanonical;
                }
            }
        }
    }
    check(programs >= 6, "the fixture's loops have programs");
    check(inner > 0, "a loop with a loop inside it has an entry for each");
    check(unset > 0 && uncanonical > 0, "both checks had something to refuse");
}

// A program that runs often and briefly gets its loops' code too: the blocks
// count over the runs of one cache.
NEURA_TEST(loop_programs, the_blocks_before_a_program_count_over_runs) {
    if (!have_programs()) return;
    const auto image = loops_image(environment);
    auto options = loop_options();
    options.loop_program_after = 10'000;  // for each of the loop's six blocks
    nvm::TierCache cache(image, options);
    const std::vector<std::string> arguments{"values", "9000"};
    (void)run_loops(image, &cache, arguments, {2, 1'024});
    check_equal(cache.statistics().loop_programs, std::uint64_t{0}, "one run is too short");
    (void)run_loops(image, &cache, arguments, {2, 1'024});
    check_equal(cache.statistics().loop_programs, std::uint64_t{1}, "two runs are enough");
}

NEURA_TEST(loop_programs, every_step_limit_ends_the_run_as_tier_0_does) {
    const auto image = loops_image(environment);
    for (const auto* mode : {"values", "nested", "floats", "divide", "calls", "fields"}) {
        const std::vector<std::string> arguments{mode, std::string_view(mode) == "nested" ? "9" : "60"};
        nvm::TierCache cache(image, loop_options());
        const auto whole = run_loops(image, nullptr, arguments, {}).result.steps;
        for (std::uint64_t limit = 1; limit <= whole + 2; ++limit) {
            const auto expected = run_loops(image, nullptr, arguments, {0, 1024, limit});
            const auto plain = run_loops(image, nullptr, arguments, {1, 1024, limit});
            for (const auto& [workers, quantum] : {std::pair<std::uint64_t, std::uint64_t>{1, 100}, {2, 100}, {2, 7}}) {
                const auto label = std::string(mode) + " at limit " + std::to_string(limit) + " on " +
                                   std::to_string(workers) + " workers with quantum " + std::to_string(quantum);
                const auto actual = run_loops(image, &cache, arguments, {workers, quantum, limit});
                check_same_end(actual, expected, label);
                check_same_text(image, actual, plain, label);
            }
        }
        if (have_programs()) check(cache.statistics().loop_program_blocks > 0, std::string(mode) + ": programs ran");
    }
    // Around the ends of sections, turns and batches of a long loop.
    const std::vector<std::string> arguments{"values", "30000"};
    nvm::TierCache cache(image, loop_options());
    for (const std::uint64_t quantum : {1'000, 1'024, 5'000}) {
        for (const std::uint64_t turns : {1, 31, 32, 33}) {
            for (const std::uint64_t base : {quantum * turns, turns * 1'024, quantum * turns + 90}) {
                if (base > 140'000) continue;
                for (std::uint64_t limit = base - 3; limit <= base + 3; ++limit) {
                    const auto expected = run_loops(image, nullptr, arguments, {0, 1024, limit});
                    for (const std::uint64_t workers : {1, 2, 4}) {
                        check_same_end(run_loops(image, &cache, arguments, {workers, quantum, limit}), expected,
                                       "a long loop at limit " + std::to_string(limit) + " on " + std::to_string(workers) +
                                           " workers with quantum " + std::to_string(quantum));
                    }
                }
            }
        }
    }
}

// One worker's schedule is determined, so the trace of a run with programs
// holds the very events of a run block by block. Several workers' traces
// differ from run to run: each must replay with the other kind of execution.
NEURA_TEST(loop_programs, traces_hold_the_same_events_and_replay_either_way) {
    const auto image = loops_image(environment);
    for (const auto* mode : {"values", "floats", "divide", "calls", "fields", "four", "heap", "channel"}) {
        const std::vector<std::string> arguments{mode, "4000"};
        nvm::TierCache cache(image, loop_options());
        const auto record = [&](nvm::TierCache* tier, const Setup& base, Captured& ending) {
            nvm::ParallelTraceRecorder recorder(manifest_of(image, arguments, base));
            auto setup = base;
            setup.recorder = &recorder;
            ending = run_loops(image, tier, arguments, setup);
            const auto decoded = nvm::ParallelTraceRecorder::decode(recorder.encode());
            check(decoded.ok && decoded.trace.manifest.complete, std::string(mode) + ": the trace is whole");
            return decoded.trace;
        };
        for (const std::uint64_t quantum : {100, 3'000}) {
            const auto label = std::string(mode) + " with quantum " + std::to_string(quantum);
            const Setup one{1, quantum};
            Captured plain;
            Captured fast;
            const auto expected = record(nullptr, one, plain);
            const auto actual = record(&cache, one, fast);
            check_same_end(fast, plain, label);
            check_same_text(image, fast, plain, label);
            check_equal(actual.events.size(), expected.events.size(), label + ": events");
            check(nvm::ParallelTraceRecorder::encode_file(actual) == nvm::ParallelTraceRecorder::encode_file(expected),
                  label + ": every event is the same");
            for (const std::uint64_t workers : {2, 4}) {
                for (const bool programs : {true, false}) {
                    Captured first;
                    const auto trace = record(programs ? &cache : nullptr, {workers, quantum}, first);
                    for (const std::uint64_t replay_workers : {std::uint64_t{1}, workers}) {
                        nvm::ParallelTraceReplayer replayer(trace, image, arguments);
                        check(replayer.valid(), label + ": the trace is admitted");
                        Setup again{replay_workers, quantum};
                        again.replayer = &replayer;
                        const auto second = run_loops(image, programs ? nullptr : &cache, arguments, again);
                        const auto name = label + " recorded on " + std::to_string(workers) + " workers " +
                                          (programs ? "with programs" : "block by block") + ", replayed on " +
                                          std::to_string(replay_workers);
                        check_same_end(second, first, name, true, true);
                        check_same_text(image, second, first, name);
                    }
                }
            }
        }
        if (have_programs()) check(cache.statistics().loop_program_blocks > 0, std::string(mode) + ": programs ran");
    }
}

// The trap of one task ends a run whose other tasks are inside their loops,
// and cancellation reaches a task between two of them. How far the others
// came is the schedule's to say; the trap and the answers are not.
NEURA_TEST(loop_programs, a_trap_and_a_cancellation_beside_running_loops) {
    const auto image = loops_image(environment);
    for (const auto* mode : {"beside", "cancel"}) {
        const std::vector<std::string> arguments{mode, "20000"};
        const auto expected = run_loops(image, nullptr, arguments, {});
        nvm::TierCache cache(image, loop_options());
        for (unsigned round = 0; round < 40; ++round) {
            for (const std::uint64_t workers : {1, 2, 4}) {
                check_same_end(run_loops(image, &cache, arguments, {workers, round % 2 ? 1'024U : 5'000U}), expected,
                               std::string(mode) + " on " + std::to_string(workers) + " workers", false);
            }
        }
        if (have_programs()) check(cache.statistics().loop_program_blocks > 0, std::string(mode) + ": programs ran");
    }
}

// Tasks that allocate collect while others stay in their loops: the loops
// answer a request within a section, and what they computed stays.
NEURA_TEST(loop_programs, collections_run_beside_loops) {
    const auto image = loops_image(environment);
    const std::vector<std::string> arguments{"heap", "60000"};
    const auto expected = run_loops(image, nullptr, arguments, {});
    nvm::TierCache cache(image, loop_options());
    for (unsigned round = 0; round < 10; ++round) {
        for (const std::uint64_t workers : {2, 4}) {
            check_same_end(run_loops(image, &cache, arguments, {workers, 1'024}), expected,
                           "heap on " + std::to_string(workers) + " workers");
        }
    }
    if (have_programs()) check(cache.statistics().loop_program_blocks > 0, "programs ran beside collections");
}

} // namespace neura::testing
