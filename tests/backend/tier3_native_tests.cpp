// Tier 3 machine code (src/jit/tier3_native.hpp, NEURA_TIER3=native): every
// program of tests/backend/tier run with native programs as machine code
// from their first checkpoint, with --profile, compared with tier 0 at every
// step limit from 1 to the run's steps (a deoptimization at every
// checkpoint), every frame limit up to the run's depth + 2, and every heap
// limit from the first allocation to the peak + 2 (helpers trap in place);
// a float program refused in a rounding mode other than the default; a
// hoisted guard that fails at an entry in the middle of a loop; and the
// statistics line of native programs. Part of the `tier3` suite
// (backend-tier3).
#include "graph_test_support.hpp"

#include "decompiler/assembly.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/tier3_native.hpp"
#include "nvm/compile_observer.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_frame_liveness.hpp"
#include "nvr/names.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <thread>

#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;

// Lifts every block, forms every program at the first arrival, and turns
// every program native at its first checkpoint, with machine code.
nvm::TierOptions machine_options() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    options.native_after = 1;
    return options;
}

nvm::RunLimits limits_at(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.profile = true;
    return limits;
}

bool machine_code_runs() { return nvm::tier_ceiling() >= 2 && jit::native::supported(); }

// Whether a serial run without --profile keeps sparse frames here
// (State::allow_sparse_frames).
bool sparse_frames_run() {
    bool full = t3::verify_enabled();
#ifdef NEURA_TEST_FRAME_HOOKS
    full = full && std::getenv("NEURA_TIER3_TEST_SPARSE_FRAMES") == nullptr;
    full = full || std::getenv("NEURA_TIER3_TEST_FULL_FRAMES") != nullptr;
#endif
    return !full && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled();
}

void check_same(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
    for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i) {
        check_same_request(actual.requests[i], expected.requests[i], label);
    }
}

using Adjust = std::function<void(nvm::RunLimits&)>;

Captured run_at(const nvr::Image& image, std::uint8_t tier, nvm::TierCache* cache,
                const std::vector<std::string>& arguments, const Adjust& adjust) {
    auto limits = limits_at(tier, cache);
    if (adjust) adjust(limits);
    return run_captured(image, limits, std::nullopt, arguments);
}

void compare(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
             const std::vector<std::string>& arguments, const Adjust& adjust = {}) {
    check_same(run_at(image, 2, &cache, arguments, adjust), run_at(image, 0, nullptr, arguments, adjust), label);
}

// The smallest frame limit at which tier 0 runs as without one.
std::uint32_t depth_of(const nvr::Image& image, const std::vector<std::string>& arguments) {
    const auto whole = run_at(image, 0, nullptr, arguments, {}).result;
    for (std::uint32_t frames = 1; frames < 4096; ++frames) {
        const auto limited =
            run_at(image, 0, nullptr, arguments, [&](nvm::RunLimits& limits) { limits.max_frames = frames; }).result;
        if (limited.trap.kind != nvm::TrapKind::FrameLimit && limited.steps == whole.steps) return frames;
    }
    return 4096;
}

// The limits a sweep from `first` to `last` tries: every value, except in
// a range longer than `every`, where it tries every value of the first
// `every` and of the last `every / 4`, and one in 17 between them (a run of
// tests/backend/tier/regions.nra has 9088 steps, and every step at tier 0
// as well would take minutes).
std::vector<std::uint64_t> limits_from(std::uint64_t first, std::uint64_t last, std::uint64_t every) {
    std::vector<std::uint64_t> values;
    for (auto value = first; value <= last; ++value) {
        const auto offset = value - first;
        if (last - first <= every || offset < every || last - value < every / 4 || offset % 17 == 0) {
            values.push_back(value);
        }
    }
    return values;
}

// The full run, then step, frame and heap limits, all with one cache.
void sweep(const nvr::Image& image, const std::string& label, const std::vector<std::string>& arguments,
           bool tasks = false) {
    nvm::TierCache cache(image, machine_options());
    compare(image, cache, label, arguments);
    const auto whole = run_at(image, 0, nullptr, arguments, {}).result;
    for (const auto steps : limits_from(1, whole.steps + 1, 3000)) {
        compare(image, cache, label + " with " + std::to_string(steps) + " steps", arguments,
                [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    const auto depth = depth_of(image, arguments);
    for (std::uint32_t frames = 1; frames <= depth + 2; ++frames) {
        compare(image, cache, label + " with " + std::to_string(frames) + " frames", arguments,
                [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
    // From the cells the image needs before its first step.
    const auto loaded =
        run_at(image, 0, nullptr, arguments, [](nvm::RunLimits& limits) { limits.max_steps = 1; }).result.peak_heap_cells;
    for (const auto cells : limits_from(loaded > 2 ? loaded - 2 : 1, whole.peak_heap_cells + 2, 400)) {
        compare(image, cache, label + " with " + std::to_string(cells) + " heap cells", arguments,
                [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    if (!machine_code_runs() || tasks) return;
    const auto statistics = cache.statistics();
    check_equal(statistics.native_mode, std::string("native"), label + ": native programs ran as machine code");
    check(statistics.native_programs > 0 && statistics.native_bytes > 0, label + ": programs have machine code");
    check(statistics.native.entered > 0 && statistics.native.steps > 0, label + ": steps ran in machine code");
}

fs::path tier_program(const Environment& environment, const std::string& name) {
    return backend_dir(environment) / "tier" / (name + ".nra");
}

// Whether each block of the caller of `numbers` that follows a call of it has
// code of its own, once main is compiled and none of its loops has run.
std::vector<bool> specialized_after_calls(const nvr::Image& image, nvm::TierCache& cache, std::size_t& operations) {
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image names its functions");
    const auto named = std::ranges::find_if(names->functions, [](const auto& name) { return name.ends_with("numbers"); });
    check(named != names->functions.end(), "a function numbers");
    const auto numbers = static_cast<std::uint32_t>(named - names->functions.begin());
    const auto resumes_after_numbers = [&](const nvr::Block& block, std::uint32_t resume) {
        return std::ranges::any_of(block.exits, [&](const auto& exit) {
            return exit.kind == nvr::ExitKind::Call && exit.target == numbers && (resume == nvr::absent || exit.resume == resume);
        });
    };
    std::uint32_t caller = 0;
    while (std::ranges::none_of(image.functions.at(caller).blocks,
                                [&](const auto& block) { return resumes_after_numbers(block, nvr::absent); })) ++caller;
    // Main is compiled before a callee has run, so it inlines none.
    const auto* region = cache.program(caller, std::uint64_t{1} << 40).region;
    check(region != nullptr, "main has a program");
    const auto* code = cache.compile_native(*region, t3::Variant::SparseFrames);
    check(code && code->ir.max_inline_depth == 0, "main inlines no call");
    std::vector<bool> specialized;
    for (std::uint32_t e = 1; e < region->entries.size(); ++e) {
        const auto& entry = region->entries[e];
        const bool after_numbers = std::ranges::any_of(
            image.functions[caller].blocks, [&](const auto& block) { return resumes_after_numbers(block, entry.block); });
        if (!after_numbers) continue;
        t3::EntryWork work;
        const auto selected = code->entry(image, e, work);
        check(!entry.loop_header && selected.address != nullptr, "the block after a call has code");
        specialized.push_back(selected.osr);
    }
    operations = code->ir.insts.size();
    return specialized;
}

} // namespace

NEURA_TEST(tier3, machine_code_of_calls_and_traps_matches_tier_0_under_every_limit) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    for (const auto& arguments : std::vector<std::vector<std::string>>{
             {"calls", "2"}, {"overflow", "3"}, {"index", "3"}, {"nil", "3"}, {"field", "3"}}) {
        sweep(image, "program-calls " + arguments[0], arguments);
    }
}

NEURA_TEST(tier3, machine_code_of_helpers_matches_tier_0_under_every_limit) {
    const auto image = build_program({tier_program(environment, "program-helpers")});
    for (const auto& arguments : std::vector<std::vector<std::string>>{
             {"alloc", "5"}, {"kernel", "3"}, {"text", "3"}, {"utf8", "3"}, {"free", "3"}, {"remove", "3"},
             {"stub", "30"}}) {
        sweep(image, "program-helpers " + arguments[0], arguments);
    }
}

NEURA_TEST(tier3, machine_code_of_region_programs_matches_tier_0_under_every_limit) {
    sweep(build_program({tier_program(environment, "regions")}), "regions", {});
    sweep(build_program({tier_program(environment, "region-gc")}), "region-gc", {});
    const auto counters = build_program({tier_program(environment, "region-counters")});
    sweep(counters, "region-counters to the top", {"3", "1"});
    sweep(counters, "region-counters below the top", {"0", "0"});
    const auto guards = build_program({tier_program(environment, "region-guards")});
    for (int mode = 0; mode <= 8; ++mode) {
        sweep(guards, "region-guards " + std::to_string(mode), {std::to_string(mode), "2"});
    }
}

NEURA_TEST(tier3, task_programs_under_a_profile_stay_off_machine_code_and_match_tier_0) {
    // The runs of this file take a profile, under which a run with a
    // scheduler stays on the program interpreter (tier3_task_tests.cpp has
    // those that do not).
    for (const auto* name : {"program-tasks", "program-task-alloc"}) {
        const auto image = build_program({tier_program(environment, name)});
        nvm::TierCache cache(image, machine_options());
        for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 4ULL}) {
            compare(image, cache, std::string(name) + " with quantum " + std::to_string(quantum), {},
                    [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
        }
        check_equal(cache.statistics().native.entered, std::uint64_t{0}, std::string(name) + ": no machine code ran");
    }
}

NEURA_TEST(tier3, a_float_program_is_refused_in_a_rounding_mode_other_than_the_default) {
    const auto image = build_program({tier_program(environment, "regions")});
    // The default mode: the float loop's program gets machine code, which
    // runs.
    nvm::TierCache cache(image, machine_options());
    compare(image, cache, "regions in the default rounding mode", {});
    const auto before = cache.statistics();
    if (machine_code_runs()) {
        check(before.native.entered > 0 && before.native.refused == 0,
              "the default rounding mode enters machine code and refuses nothing");
    }
    // Rounding upward, with the same machine code: every entry of a
    // program that computes floats is refused, and the run is tier 0's in
    // the same mode.
    const auto saved = std::fegetround();
    std::fesetround(FE_UPWARD);
    Captured native;
    Captured reference;
    try {
        native = run_at(image, 2, &cache, {}, {});
        reference = run_at(image, 0, nullptr, {}, {});
    } catch (...) {
        std::fesetround(saved);
        throw;
    }
    std::fesetround(saved);
    check_same(native, reference, "regions rounding upward");
    if (machine_code_runs()) {
        const auto statistics = cache.statistics();
        check(statistics.native.refused > before.native.refused,
              "machine code that computes floats is refused when rounding upward");
    }
}

NEURA_TEST(tier3, a_count_kept_on_one_path_of_a_loop_matches_tier_0) {
    // The count's phis at the loop heads are no constants, though each
    // joins a constant with a phi that is not one: machine code must keep
    // every increment.
    const auto image = build_program({backend_dir(environment) / "tier3" / "counts.nra"});
    for (const int size : {1, 2, 3, 5, 9}) {
        nvm::TierCache cache(image, machine_options());
        compare(image, cache, "counts " + std::to_string(size), {std::to_string(size)});
        if (machine_code_runs()) check(cache.statistics().native.steps > 0, "the loops ran as machine code");
    }
    sweep(image, "counts", {"4"});
}

NEURA_TEST(tier3, machine_code_of_programs_whose_paths_decide_later_branches_matches_tier_0) {
    // Joined ranges and split tests in machine code: a branch on flags and
    // the blocks of a split test, with every value and at the step limits.
    const auto image = build_program({backend_dir(environment) / "tier3" / "branch-threading.nra"});
    for (const auto* mode : {"both", "either", "order", "digits", "ends", "ranges", "range-steps", "fail"}) {
        nvm::TierCache cache(image, machine_options());
        compare(image, cache, std::string("branch-threading ") + mode, {mode, "9"});
        if (machine_code_runs()) check(cache.statistics().native.steps > 0, std::string(mode) + " ran as machine code");
        if (std::string_view(mode) != "ranges") sweep(image, std::string("branch-threading ") + mode, {mode, "9"});
    }
}

NEURA_TEST(tier3, an_entry_loads_every_slot_before_another_value_is_spilled_there) {
    // Two variables change places after the loop. The unit that enters at
    // the loop head loads both from the frame, under register pressure.
    const auto image = build_program({backend_dir(environment) / "tier3" / "entry-homes.nra"});
    for (const auto& arguments :
         std::vector<std::vector<std::string>>{{"60", "0"}, {"60", "5000"}, {"3", "7"}, {"1", "9"}}) {
        for (const auto after : {1U, 2U, 7U}) {
            auto options = machine_options();
            options.native_after = after;
            nvm::TierCache cache(image, options);
            compare(image, cache, "entry-homes " + arguments[0] + " " + arguments[1] + " after " + std::to_string(after),
                    arguments);
            if (after == 1 && machine_code_runs()) check(cache.statistics().native.steps > 0, "machine code ran");
        }
    }
    sweep(image, "entry-homes", {"4", "7"});
}

NEURA_TEST(tier3, a_loop_head_entry_gets_machine_code_when_the_interpreter_hands_the_loop_over) {
    // The loop runs 4000 iterations; its program becomes native after 1000
    // checkpoint arrivals, at the loop head, whose code (a unit of its own,
    // src/jit/tier3_lower.hpp) is made when the run first enters there.
    const auto image = build_program({backend_dir(environment) / "tier3" / "shapes.nra"});
    auto options = machine_options();
    options.native_after = 1000;
    nvm::TierCache cache(image, options);
    compare(image, cache, "a loop handed to machine code in its middle", {"sum", "4000"});
    if (!machine_code_runs()) return;
    const auto statistics = cache.statistics();
    for (const auto& [reason, count] : statistics.native_rejections) {
        check(reason.rfind("an entry", 0) != 0, "every entry got its code: " + reason);
    }
    check(statistics.native.entered > 0 && statistics.native.steps > 8000, "machine code ran most of the loop");
    if (nvm::tier_eager()) return;
    check(statistics.region_counts.program_steps > statistics.native.steps,
          "the program interpreter ran the first iterations");
}

// Machine code of counted loops that run their turns against a bound in
// place of their head's Budget (tier3_chunk.cpp): `<` and `<=`, a loop left
// in its middle, loops of a few turns, counters of 8 and 64 bits. At every
// step limit the run is tier 0's: the trap is at the same block with the
// same steps, so no turn ran past the room its bound was computed from.
// Without --profile the programs inline their calls, and the loop after the
// trim has the kernel's steps in its bound.
NEURA_TEST(tier3, machine_code_of_counted_loops_with_a_bound_matches_tier_0_at_every_step_limit) {
    if (!nvm::tier3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-bounds.nra"});
    for (const bool profile : {true, false}) {
        for (const auto after : {1U, 7U}) {
            for (const auto* size : {"40", "3", "300"}) {
                auto options = machine_options();
                options.native_after = after;
                options.loop_bounds = true;
                nvm::TierCache cache(image, options);
                const std::vector<std::string> arguments{size};
                const auto label = std::string("bounds, size ") + size + " after " + std::to_string(after) +
                                   (profile ? " with --profile" : "");
                const Adjust whole = [&](nvm::RunLimits& limits) { limits.profile = profile; };
                compare(image, cache, label, arguments, whole);
                if (after == 1 && nvm::tier3_after() == 0 && !nvm::tier_eager()) {
                    check(cache.statistics().native_loop_bounds >= 5, label + ": the loops got bounds");
                }
                const auto steps = run_at(image, 0, nullptr, arguments, whole).result.steps;
                for (const auto limit : limits_from(1, steps + 1, 2000)) {
                    compare(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                            [&](nvm::RunLimits& limits) {
                                limits.profile = profile;
                                limits.max_steps = limit;
                            });
                }
            }
        }
    }
}

// tests/backend/tier3/passes.nra's `window` loop gets a guard in its
// preheader (the variable starts at 0 or more) that covers its index check.
// Handed to machine code at its seventh checkpoint arrival, in its middle
// with the variable still negative, the guard fails and the code
// deoptimizes at the loop head; tier 1 runs on, and the run is tier 0's, at
// every step limit. With a start of 0 the guard holds and machine code runs
// the loop; without the passes there is no guard; and a start below the
// table fails the guard before the index trap.
NEURA_TEST(tier3, machine_code_of_a_loop_entered_in_its_middle_deoptimizes_exactly_where_a_hoisted_guard_fails) {
    if (nvm::tier_eager() || !nvm::tier3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "passes.nra"});
    const auto options = [](std::uint32_t after, bool passes) {
        auto options = machine_options();
        options.native_after = after;
        options.native_passes = passes;
        return options;
    };
    const std::vector<std::string> failing_arguments{"window", "300", "-90"};
    nvm::TierCache failing(image, options(7, true));
    compare(image, failing, "a guard that fails at an entry in the middle", failing_arguments);
    const auto steps = run_at(image, 0, nullptr, failing_arguments, {}).result.steps;
    // A cache of its own for each limit, so that each run enters the loop
    // in its middle.
    for (const auto limit : limits_from(1, steps + 1, 600)) {
        nvm::TierCache fresh(image, options(7, true));
        compare(image, fresh, "the failing guard with " + std::to_string(limit) + " steps", failing_arguments,
                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
    nvm::TierCache passing(image, options(7, true));
    compare(image, passing, "a guard that holds", {"window", "300", "0"});
    nvm::TierCache off(image, options(7, false));
    compare(image, off, "without the passes", failing_arguments);
    nvm::TierCache traps(image, options(1, true));
    compare(image, traps, "a negative index", {"window", "300", "-101"});
    if (!machine_code_runs()) return;
    const auto& failed = failing.statistics();
    check_equal(failed.native_mode, std::string("native"), "the loop ran as machine code");
    check(failed.native.entered > 0 && failed.native.guards > 0, "machine code ran the guard and it failed");
    check(failed.region_counts.program_steps > 0, "the program interpreter ran the iterations before the entry");
    check_equal(passing.statistics().native.guards, std::uint64_t{0}, "no guard failed");
    check(passing.statistics().native.steps > 0, "machine code ran the loop");
    check_equal(off.statistics().native.guards, std::uint64_t{0}, "no guards without the passes");
    check(off.statistics().native.steps > 0, "machine code ran the loop without the passes");
    // NEURA_TIER3_AFTER makes the program native only after that trap.
    if (nvm::tier3_after() == 0) check(traps.statistics().native.guards > 0, "the guard failed before the trap");
}

// A loop's sums and products rest on values it does not change: guards in its
// preheader say that those are small, and the overflow checks go. Each run has
// the result, the trap and the steps of tier 0, whether the guards hold, fail
// (and the loop gets its checks back), or a check trapped after all.
NEURA_TEST(tier3, guards_of_a_loops_inputs_stand_for_the_overflow_checks_of_its_sums_and_products) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "value-ranges.nra"});
    enum class Guards { Hold, Fail, None };
    struct Case {
        const char* mode;
        std::int64_t row, from, size;
        int rounds;
        Guards guards;
        bool completes;
        const char* function;
    };
    for (const auto& c : {
             Case{"triangle", 5, 0, 200, 30, Guards::Hold, true, "triangle"},
             // The largest value the guards for products let through, and the next.
             Case{"triangle", 16383, 16300, 16383, 30, Guards::Hold, true, "triangle"},
             Case{"triangle", 16384, 16300, 16383, 30, Guards::Fail, true, "triangle"},
             Case{"triangle", 16383, 16300, 16384, 30, Guards::Fail, true, "triangle"},
             Case{"triangle", 16383, -3, 90, 30, Guards::Fail, true, "triangle"},
             Case{"triangle", -5, 0, 90, 30, Guards::Fail, true, "triangle"},
             Case{"triangle", 46000, 0, 900, 30, Guards::Fail, false, "triangle"},
             Case{"triangle", 2147483000, 0, 900, 30, Guards::Fail, false, "triangle"},
             Case{"wide", 5, 0, 200, 30, Guards::Hold, true, "triangle_wide"},
             Case{"wide", 16000, 16000, 16200, 30, Guards::Hold, true, "triangle_wide"},
             Case{"wide", 20000, 20000, 20200, 30, Guards::Fail, true, "triangle_wide"},
             Case{"wide", 30000, 20000, 20200, 30, Guards::Fail, false, "triangle_wide"},
             Case{"sums", 1000000, 0, 200, 30, Guards::Hold, true, "sums"},
             Case{"sums", 1073741000, 0, 900, 30, Guards::Fail, false, "sums"},
             Case{"even", 5, 0, 200, 30, Guards::None, true, "even"},
             Case{"kept", 5, 0, 200, 30, Guards::None, true, "kept"},
             Case{"loaded", 5, 0, 200, 30, Guards::None, true, "loaded"},
             Case{"arms", 0, 0, 200, 30, Guards::Hold, true, "arms"},
             Case{"arms", 0, 16300, 16383, 30, Guards::Hold, true, "arms"},
             Case{"arms", 0, 16300, 16385, 30, Guards::Fail, true, "arms"},
             Case{"arms", 0, -4, 90, 30, Guards::Fail, true, "arms"},
             Case{"arms", 0, 46000, 46900, 30, Guards::Fail, false, "arms"},
             Case{"arms-end", 0, 0, 200, 30, Guards::Hold, true, "arms_end"},
             Case{"arms-end", 0, 0, 16383, 30, Guards::Hold, true, "arms_end"},
             Case{"arms-end", 0, 0, 16385, 30, Guards::Fail, true, "arms_end"},
             Case{"arms-end", 0, 0, 47000, 30, Guards::Fail, false, "arms_end"},
             Case{"arms-constant", 0, 4, 200, 30, Guards::Hold, true, "arms_constant"},
             Case{"arms-constant", 0, -4, 200, 30, Guards::Fail, true, "arms_constant"},
         }) {
        const std::vector<std::string> arguments{c.mode, std::to_string(c.row), std::to_string(c.from), std::to_string(c.size),
                                                 std::to_string(c.rounds)};
        const auto label = std::string(c.mode) + " " + arguments[1] + " " + arguments[2] + " " + arguments[3];
        const auto unprofiled = [](nvm::RunLimits& limits) { limits.profile = false; };
        // The long part: once for both runs of machine code.
        const auto expected = run_at(image, 0, nullptr, arguments, unprofiled);
        check_equal(expected.result.completed, c.completes, label + ": whether the run ends");
        for (const bool inlining : {false, true}) {
            auto options = machine_options();
            options.native_inlining = inlining;
            nvm::TierCache cache(image, options);
            check_same(run_at(image, 2, &cache, arguments, unprofiled), expected, label);
            if (!machine_code_runs() || !t3::passes_enabled()) continue;
            const auto stats = cache.statistics();
            check(stats.native.steps > 0, label + ": machine code ran");
            if (c.guards != Guards::Fail) {
                check_equal(stats.native.guards, std::uint64_t{0}, label + ": no guard failed");
                if (inlining) continue;
                const auto names = nvr::decode_names(image);
                check(names.has_value(), "the image names its functions");
                if (!names) continue;
                const auto named = std::ranges::find_if(names->functions, [&](const auto& name) {
                    return name.ends_with(std::string(".") + c.function);
                });
                check(named != names->functions.end(), label + ": the image has the function");
                if (named == names->functions.end()) continue;
                const auto program =
                    cache.program(static_cast<std::uint32_t>(named - names->functions.begin()), std::uint64_t{1} << 40);
                bool guarded = false;
                bool compiled = false;
                for (const auto variant : {t3::Variant::SparseFrames, t3::Variant::Standard}) {
                    const auto* code = program.region ? cache.native_code(*program.region, variant) : nullptr;
                    if (code == nullptr) continue;
                    compiled = true;
                    const auto* start = start_graph(image, code);
                    guarded = guarded || code->ir.pass_counts.contains("guard.value_range") ||
                              (start && start->ir.pass_counts.contains("guard.value_range"));
                }
                check(compiled, label + ": the loop's function has machine code");
                check_equal(guarded, c.guards == Guards::Hold, label + ": whether the loop has guards for its inputs");
                continue;
            }
            check(stats.native.guards > 0, label + ": a guard failed");
            if (!c.completes || inlining) continue;
            check(stats.native.loop_preflight_backoffs > 0, label + ": the loop got its checks back");
            // One failure, and the code after it has none of these guards.
            check_equal(stats.native.guards, stats.native.loop_preflight_backoffs, label + ": guards that failed");
        }
    }
}

// A loop that starts below 0 would fail the guard that says it does not, at
// each call.
NEURA_TEST(tier3, a_loop_known_to_start_below_zero_has_no_guard_of_its_start) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    struct Case {
        const char* mode;
        const char* from;
        std::uint64_t guards;
    };
    for (const auto& c : {Case{"known", "0", 0}, Case{"given", "0", 0}}) {
        const std::vector<std::string> arguments{c.mode, c.from};
        const auto label = std::string(c.mode) + " " + c.from;
        const auto expected = run_at(image, 0, nullptr, arguments, serial);
        check(expected.result.completed, label + ": the run ends");
        auto options = machine_options();
        options.native_inlining = false;
        nvm::TierCache cache(image, options);
        check_same(run_at(image, 2, &cache, arguments, serial), expected, label);
        if (!machine_code_runs() || !t3::passes_enabled()) continue;
        const auto stats = cache.statistics();
        check(stats.native.steps > 0, label + ": machine code ran");
        check_equal(stats.native.guards, c.guards, label + ": guards that failed");
    }
}

// Runs that share a cache share the program a loop gets after its preflights
// failed: no run builds it again. A run whose preflights hold keeps them.
NEURA_TEST(tier3, runs_on_one_cache_share_the_program_without_a_failed_preflight) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "value-ranges.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const std::vector<std::string> holding{"arms", "0", "0", "200", "30"};
    const std::vector<std::string> failing{"arms", "0", "-4", "90", "30"};
    const auto held = run_at(image, 0, nullptr, holding, serial);
    const auto failed = run_at(image, 0, nullptr, failing, serial);
    check(held.result.completed && failed.result.completed, "both runs end");
    for (const unsigned threads : {1U, 4U}) {
        auto options = machine_options();
        options.native_inlining = false;
        nvm::TierCache cache(image, options);
        const auto round = [&] {
            for (const bool holds : {false, true, false}) {
                std::vector<Captured> seen(threads);
                std::vector<std::thread> runs;
                for (auto& one : seen) {
                    runs.emplace_back([&] { one = run_at(image, 2, &cache, holds ? holding : failing, serial); });
                }
                for (auto& run : runs) run.join();
                for (const auto& one : seen) check_same(one, holds ? held : failed, holds ? "preflights that hold" : "preflights that fail");
            }
        };
        for (int i = 0; i < 8; ++i) round();
        const auto settled = cache.statistics();
        if (!machine_code_runs() || !t3::passes_enabled()) continue;
        check(settled.native.loop_preflight_backoffs > 0, "a loop got its checks back");
        for (int i = 0; i < 12; ++i) round();
        const auto stats = cache.statistics();
        check(stats.native.loop_preflight_backoffs > settled.native.loop_preflight_backoffs, "in later runs, too");
        check_equal(stats.native_programs, settled.native_programs, "no later run builds a program");
        const auto guards = stats.native.guards;
        check_same(run_at(image, 2, &cache, holding, serial), held, "preflights that hold, last");
        check_equal(cache.statistics().native.guards, guards, "and no guard fails where they do");
    }
}

// Where the start is an argument, a guard of it can fail. A run's third
// failure is its last one, and the runs after it start with the checked code,
// which is made once. Now and then a run starts with the guard again.
NEURA_TEST(tier3, a_guard_of_a_loops_start_stops_after_three_failures_and_builds_once) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const std::vector<std::string> below{"given", "-4"};
    const std::vector<std::string> zero{"given", "0"};
    const auto from_below = run_at(image, 0, nullptr, below, serial);
    const auto from_zero = run_at(image, 0, nullptr, zero, serial);
    check(from_below.result.completed && from_zero.result.completed, "both runs end");
    auto options = machine_options();
    options.native_inlining = false;
    struct Builds final : nvm::CompileObserver {
        std::uint64_t checked = 0;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            checked += event.kind == "backoff_rebuild";
        }
    } builds;
    nvm::TierCache cache(image, options);
    cache.observe_compilation(&builds);
    std::uint64_t guards = 0;
    for (std::uint64_t i = 0; i < 100; ++i) {
        // Run 32 starts with the guard again, and it fails. So does run 64,
        // where it holds: run 65 starts with it, too. Then 97 and 98 likewise.
        const bool holds = i % 3 == 1;
        const bool fails = i == 0 || i == 32 || i == 65 || i == 98;
        check_same(run_at(image, 2, &cache, holds ? zero : below, serial), holds ? from_zero : from_below, holds ? "from 0" : "from below 0");
        if (!machine_code_runs() || !t3::passes_enabled()) continue;
        const auto stats = cache.statistics();
        check_equal(stats.native.guards - guards, fails ? std::uint64_t{3} : std::uint64_t{0},
                    "guards that failed in run " + std::to_string(i));
        guards = stats.native.guards;
        check_equal(builds.checked, std::uint64_t{1}, "one build with the checks serves every run");
    }
    // A worker of a server gets a cache with the proofs of another one alone.
    nvm::TierCache fresh(cache, options);
    check_same(run_at(image, 2, &fresh, below, serial), from_below, "from below 0 on a fresh cache");
    if (machine_code_runs() && t3::passes_enabled()) {
        check_equal(fresh.statistics().native.guards, std::uint64_t{3}, "a fresh cache knows of no failure");
    }
}

// One function with more failing loops than builds: the last build leaves out
// the preflights of every loop, and no guard fails after it.
NEURA_TEST(tier3, a_function_with_many_failing_loops_is_built_a_bounded_number_of_times) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-many-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    auto options = machine_options();
    options.native_inlining = false;
    const auto after = [&](const std::string& loops) {
        nvm::TierCache cache(image, options);
        const std::vector<std::string> arguments{loops, "-4"};
        const auto expected = run_at(image, 0, nullptr, arguments, serial);
        check(expected.result.completed, "the run ends");
        check_same(run_at(image, 2, &cache, arguments, serial), expected, loops + " loops");
        return cache.statistics();
    };
    const auto fifteen = after("15");
    const auto eighteen = after("18");
    const auto twenty = after("20");
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    check_equal(fifteen.native.guards, std::uint64_t{45}, "three failures for each loop below the limit");
    check_equal(eighteen.native.guards, std::uint64_t{51}, "none for the loops after the last build");
    check_equal(twenty.native.guards, eighteen.native.guards, "however many there are");
    check_equal(twenty.native_programs, eighteen.native_programs, "and no build for them");
}

NEURA_TEST(tier3, the_affine_heap_guard_runs_at_the_int16_limit_and_replays_width_and_length_failures) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "affine-heap-bounds.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto overflow = run_at(image, 0, nullptr, {"wide"}, serial);
    check(!overflow.result.completed && overflow.result.trap.kind == nvm::TrapKind::Program &&
              overflow.result.trap.reason == 1, "side 182 traps in the original checked arithmetic");
    const auto grid = overflow.result.trap.function;
    auto options = machine_options();
    // Keep grid as a separate native callee. Its loop-resume program cannot
    // form an affine guard because it does not know the loop's initial state.
    options.native_inlining = false;
    for (const std::string mode : {"ok", "wide", "short"}) {
        nvm::TierCache cache(image, options);
        const auto expected = run_at(image, 0, nullptr, {mode}, serial);
        const auto actual = run_at(image, 2, &cache, {mode}, serial);
        check_same(actual, expected, "affine heap guard " + mode);
        if (mode == "ok") {
            check(actual.result.completed && actual.output == "355897\n", "side 181 fits int16 and the list");
        } else if (mode == "short") {
            check(!actual.result.completed && actual.result.trap.kind == nvm::TrapKind::IndexOutOfBounds,
                  "side 181 with a one-element-short list traps at the original access");
        }
        if (!machine_code_runs() || !t3::passes_enabled()) continue;

        const auto resolved = cache.program(grid, std::uint64_t{1} << 40);
        check(resolved.region != nullptr, "grid has a Tier 2 program");
        if (!resolved.region) continue;
        auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        if (!code) code = cache.native_code(*resolved.region, t3::Variant::Standard);
        check(code && code->function_entry && code->function_entry->ir.pass_counts.contains("guard.heap_affine") &&
                  !code->generic(image).ir.pass_counts.contains("guard.heap_affine"), "grid guards only at its direct entry");
        if (!code || !code->function_entry) continue;
        const auto& states = code->function_entry->ir.states;
        const auto header = std::ranges::find_if(states, [](const auto& state) { return state.loop_preflight; });
        check(header != states.end(), "the affine guard names a loop-header recovery state");
        if (header == states.end()) continue;

        const auto stats = cache.statistics();
        // Grid is the only callee the driver calls in its 100-iteration loop.
        check(stats.native.cell_entries + stats.native.native_calls >= 90,
              "the driver repeatedly enters native callees directly");
        check_equal(stats.native.guards, mode == "ok" ? std::uint64_t{0} : std::uint64_t{1},
                    "affine guard failures for " + mode);
        if (mode != "ok") {
            check(stats.native_deopts.contains({grid, header->block}) && header->block != actual.result.trap.block,
                  "native code fails at the preheader and replays the original trap inside grid");
        }
    }
}

NEURA_TEST(tier3, natural_checks_recover_sparse_frames_at_the_original_loop_traps) {
    std::ifstream fixture(backend_dir(environment) / "tier3" / "sparse-guard-recovery.nvra");
    const std::string source((std::istreambuf_iterator<char>(fixture)), std::istreambuf_iterator<char>());
    const auto prototype = decompiler::assemble(source);
    constexpr std::uint32_t loop_function = 1;
    constexpr std::uint32_t previous_index_slot = 8;
    struct Case {
        const char* label;
        nvr::Value final_object;
        std::uint32_t trap_block;
        nvm::TrapKind trap;
        t3::Op check_op;
        std::uint64_t nvm::NativeCounts::*deopt_count;
    };
    const Case cases[] = {
        {"reference type", {nvr::ValueKind::Slot, 4, 1}, 2, nvm::TrapKind::ReferenceType,
         t3::Op::CheckKind, &nvm::NativeCounts::references},
        {"class kind", {nvr::ValueKind::Slot, 5, 2}, 3, nvm::TrapKind::InvalidCast,
         t3::Op::CheckKind, &nvm::NativeCounts::state_traps},
        {"switch selector", {nvr::ValueKind::Slot, 6, 3}, 5, nvm::TrapKind::InvalidSelector,
         t3::Op::SwitchCheck, &nvm::NativeCounts::selectors},
    };
    auto options = machine_options();
    options.native_inlining = false;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const bool sparse = machine_code_runs() && t3::passes_enabled() && sparse_frames_run();

    for (const auto& scenario : cases) {
        auto model = prototype;
        model.functions[0].blocks[7].exits[0].arguments.back() = scenario.final_object;
        const auto image = nvr::load(nvr::encode(model));
        const auto expected = run_at(image, 0, nullptr, {}, serial);
        const auto label = std::string(scenario.label);
        check(!expected.result.completed && expected.result.trap.kind == scenario.trap &&
                  expected.result.trap.function == loop_function && expected.result.trap.block == scenario.trap_block,
              label + ": the reference faults at the requested check");

        nvm::TierCache cache(image, options);
        nvm::TierTimes timeline(nvm::TierTimes::Clock::now());
        const auto actual = run_at(image, 2, &cache, {}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.tier_times = &timeline;
        });
        check_same(actual, expected, label + " with tier statistics");
        if (sparse) {
            const auto stats = cache.statistics();
            check(stats.native_mode == "native" && stats.native.steps != 0, label + ": machine code ran");
            check_equal(stats.native.*scenario.deopt_count, std::uint64_t{1}, label + ": natural deoptimization");
            check(stats.native_deopts.contains({loop_function, scenario.trap_block}), label + ": original recovery block");

            const auto resolved = cache.program(loop_function, std::uint64_t{1} << 40);
            check(resolved.region != nullptr, label + ": the loop has a function program");
            const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
            check(code && code->function_entry && code->function_entry->machine, label + ": tier statistics used sparse entry code");
            const auto& ir = code->function_entry->ir;
            const bool reference = scenario.trap == nvm::TrapKind::ReferenceType;
            const auto checked_sparse_state = [&](const t3::Inst& in) {
                return in.op == scenario.check_op && in.state != t3::none &&
                       ((in.flags & t3::ReferenceCheck) != 0) == reference &&
                       ir.states[in.state].block == scenario.trap_block &&
                       ir.states[in.state].slots[previous_index_slot].kind == t3::StateSlot::Kind::Dead;
            };
            check(std::ranges::any_of(ir.insts, checked_sparse_state), label + ": the failed check omitted the dead scalar");
            check(std::ranges::none_of(ir.states, [](const auto& state) {
                for (std::size_t slot = 0; slot < state.slots.size(); ++slot) {
                    if (state.slots[slot].kind == t3::StateSlot::Kind::Dead &&
                        state.flags[slot].kind != t3::StateFlag::Kind::Unchanged) return true;
                }
                return false;
            }), label + ": no state keeps the flag of an omitted scalar");
        }
        // A concurrent execution reusing the same TierCache must enter its
        // own write-tracked program and preserve the original deopt trap.
        const auto tracked = run_at(image, 2, &cache, {}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.gc = nvm::GCMode::Concurrent;
        });
        check_same(tracked, expected, label + " after switching to concurrent collection");
        if (sparse) {
            const auto resolved = cache.program(loop_function, std::uint64_t{1} << 40);
            const auto* code = cache.native_code(*resolved.region, t3::Variant::ConcurrentSparse);
            check(code && code->function_entry && code->function_entry->machine &&
                  code->function_entry->ir.variant == t3::Variant::ConcurrentSparse,
                  label + ": concurrent entry preserves the tracked sparse variant");
            const auto& ir = code->function_entry->ir;
            check(std::ranges::any_of(ir.insts, [&](const t3::Inst& in) {
                return in.op == scenario.check_op && in.state != t3::none &&
                       ir.states[in.state].block == scenario.trap_block &&
                       ir.states[in.state].slots[previous_index_slot].kind == t3::StateSlot::Kind::Dead;
            }), label + ": concurrent recovery omitted the dead scalar");
        }
        const auto steps = expected.result.steps;
        for (const auto limit : {std::uint64_t{1}, steps / 2, steps - 2, steps - 1, steps, steps + 1}) {
            compare(image, cache, label + " with " + std::to_string(limit) + " steps", {},
                    [&](nvm::RunLimits& limits) { serial(limits); limits.max_steps = limit; });
        }
    }
}

// The Python driver checks the replacement IDs from NEURA_TIER_DUMP.
NEURA_TEST(tier3_backoff, recursive_backoff_reuses_refreshed_programs) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "preheader-recursive-backoff.nra"});
    auto options = machine_options();
    options.native_after = 4;
    options.program_proofs = 0;
    options.native_inlining = false;
    nvm::TierCache cache(image, options);
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, {}, serial);
    check(reference.result.completed && !reference.output.empty(), "the recursive reference execution finishes");
    check_same(run_at(image, 2, &cache, {}, serial), reference, "recursive back-off and refresh");
    const auto stats = cache.statistics();
    check_equal(stats.native.loop_preflight_backoffs, std::uint64_t{1}, "the loop backs off once");
    check(stats.refreshed > 0 && stats.native.steps > 0, "a program refreshes and machine code runs");
}

// A state that does not need a slot's value says the slot is dead, so a value
// carried through a loop may be named by no state there. It shares the frame
// slot of the values it is joined with, and no edge copies it from memory to
// memory.
NEURA_TEST(tier3, joined_values_that_no_state_names_share_a_frame_slot) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    for (const char* name : {"field-layout-hoist.nra", "slices.nra"}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / name});
        auto options = machine_options();
        options.native_after = 20;
        nvm::TierCache cache(image, options);
        compare(image, cache, name, {"4", "7"});
        std::size_t phis = 0, apart = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code) continue;
                const auto& ir = code->generic(image).ir;
                for (std::uint32_t e = 0; e < ir.entries.size(); ++e) {
                    const auto lowered = jit::native::lower(ir, {e});
                    const auto& homes = lowered.function.spill_home;
                    for (const auto& block : lowered.function.blocks) {
                        for (const auto& phi : block.phis) {
                            ++phis;
                            apart += homes.at(phi.def.id) < 0 && std::ranges::any_of(phi.inputs, [&](const auto& input) {
                                return homes.at(input.id) >= 0;
                            });
                        }
                    }
                }
            }
        }
        check(phis > 0, std::string(name) + ": native code with joined values");
        check_equal(apart, std::size_t{0}, std::string(name) + ": phis apart from the frame slot of an input");
    }
}

NEURA_TEST(tier3, an_entry_after_a_call_gets_the_code_of_the_loops_ahead_of_it) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto path = backend_dir(environment) / "tier3" / "loops-after-calls.nra";
    const auto image = build_program({path});
    nvm::TierCache cache(image, machine_options());
    std::size_t operations = 0;
    const auto own = specialized_after_calls(image, cache, operations);
    // Under the shadow oracle not every entry has code made on demand.
    const bool on_demand = !nvm::tier_check_enabled();
    check(!on_demand || own == std::vector<bool>(2, true), "both entries have code of their own");
    check(operations < 4096, "main is small");
    const auto same = [&](const std::vector<std::string>& arguments, std::uint64_t steps) {
        const auto adjust = [&](nvm::RunLimits& limits) {
            limits.profile = false;
            if (steps != 0) limits.max_steps = steps;
        };
        const auto reference = run_at(image, 0, nullptr, arguments, adjust);
        check_same(run_at(image, 2, &cache, arguments, adjust), reference,
                   std::to_string(arguments.size()) + " arguments, " + std::to_string(steps) + " steps");
        return reference.result;
    };
    const auto whole = same({"a"}, 0);
    check(whole.completed, "a run completes");
    for (std::uint64_t limit = 1; limit <= whole.steps + 1; limit += 1 + limit / 64) same({"a"}, limit);
    check(!same({"a", "b"}, 0).completed, "an index outside after the loops traps");

    // The same loops in a main with a long end.
    std::ifstream input(path);
    std::string source(std::istreambuf_iterator<char>(input), {});
    const std::string_view before = "        // The last index lies outside";
    const auto at = source.find(before);
    check(at != std::string::npos, "the place for the end");
    std::string end;
    for (int i = 0; i < 600; ++i) {
        end += "        total = (total ^ left[" + std::to_string(i % 24) + "]) + right[" + std::to_string(i * 7 % 24) + "];\n";
    }
    source.insert(at, end);
    const auto large_path = std::filesystem::temp_directory_path() /
                            ("neura-loops-after-calls-" +
                             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".nra");
    std::ofstream(large_path) << source;
    const auto large = build_program({large_path});
    std::filesystem::remove(large_path);
    nvm::TierCache large_cache(large, machine_options());
    const auto shared = specialized_after_calls(large, large_cache, operations);
    check(operations > 4096, "main is large: " + std::to_string(operations));
    check(!on_demand || shared == std::vector<bool>(2, false), "both entries have the code of every entry");
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    check_same(run_at(large, 2, &large_cache, {"a"}, serial), run_at(large, 0, nullptr, {"a"}, serial), "the large main");
}

// The code of a loop entry is made once enough arrivals pay for it. Until then
// the program interpreter runs the loop, also when the program has native code.
NEURA_TEST(tier3, a_loop_entry_gets_code_once_its_arrivals_pay_for_it) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-deferred.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, {"4"}, serial);
    check(reference.result.completed, "tier 0 completes");
    auto options = machine_options();
    options.native_after = 200;
    nvm::TierCache cache(image, options);
    std::size_t counted = 0;
    std::size_t made = 0;
    std::map<std::pair<const t3::Program*, std::size_t>, std::uint64_t> before;
    for (int run = 0; run < 24; ++run) {
        const auto label = "run " + std::to_string(run);
        check_same(run_at(image, 2, &cache, {"4"}, serial), reference, label);
        made = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code || !code->lazy_entries) continue;
                check_equal(code->entry_arrivals, std::uint64_t{199} * code->ir.insts.size() / 1024,
                            label + ": the arrivals grow with the graph");
                for (std::size_t e = 0; e < code->entry_code.size(); ++e) {
                    if (code->entry_code[e] != jit::native::lazy) continue;
                    const auto& slot = code->lazy_entries[e];
                    const auto arrivals = slot.arrivals.load();
                    auto& last = before[{code, e}];
                    if (slot.address.load()) {
                        ++made;
                        check(arrivals > code->entry_arrivals, label + ": code only after the arrivals that pay for it");
                    } else {
                        check(arrivals <= code->entry_arrivals, label + ": code once the arrivals pay for it");
                        if (arrivals > last) ++counted;
                    }
                    last = arrivals;
                }
            }
        }
    }
    check(counted > 0, "an entry was reached before its code was made");
    check(made > 0, "an entry got its code");

    // What an arrival pays, asked of the entries themselves: 1, and a quarter
    // of the price for the first arrival of each run after the first, so that
    // an entry every run of a shared cache reaches once gets its code too.
    options.native_after = 20000;
    nvm::TierCache shared(image, options);
    check_same(run_at(image, 2, &shared, {"4"}, serial), reference, "a run that makes no native code");
    const t3::Program* code = nullptr;
    for (std::uint32_t f = 0; f < image.functions.size() && !code; ++f) {
        const auto* region = shared.program(f, std::uint64_t{1} << 40).region;
        if (region && region->entries.size() > 2) code = shared.compile_native(*region, t3::Variant::SparseFrames);
    }
    check(code && code->entry_code.size() > 2 && code->entry_arrivals > 1000, "a program whose loop entries have a price");
    std::uint64_t arrivals = 1;
    while (!code->wants_entry(1, 1)) ++arrivals;
    check_equal(arrivals, code->entry_arrivals + 1, "every arrival of one run pays 1");
    std::uint64_t run = 1;
    while (!code->wants_entry(2, run)) ++run;
    check(run >= 5 && run <= 7, "one arrival in each of six runs pays: " + std::to_string(run));
    check(code->wants_entry(0, 1), "the function's entry has its code");
}

// When a loop entry gets its code depends on what the runs did and never on the
// clock: caches given the same runs count the same arrivals and make the same
// entries after each of them, a cache whose runs are far apart included.
NEURA_TEST(tier3, the_same_runs_make_the_same_loop_entries) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-deferred.nra"});
    auto options = machine_options();
    options.native_after = 200;
    const auto history = [&](std::chrono::milliseconds apart) {
        nvm::TierCache cache(image, options);
        std::vector<std::string> states;
        for (int run = 0; run < 12; ++run) {
            const auto result = run_at(image, 2, &cache, {"4"}, [](nvm::RunLimits& limits) { limits.profile = false; });
            check(result.result.completed, "run " + std::to_string(run) + " completes");
            std::string state;
            for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                if (!region) continue;
                for (unsigned v = 0; v < t3::variant_count; ++v) {
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    if (!code || !code->lazy_entries) continue;
                    for (std::size_t e = 0; e < code->entry_code.size(); ++e) {
                        const auto& slot = code->lazy_entries[e];
                        state += std::to_string(f) + "." + std::to_string(v) + "." + std::to_string(e) + ": " +
                                 std::to_string(slot.arrivals.load()) + (slot.address.load() ? " made" : "") +
                                 (slot.waiting.load() ? " waits" : "") + (slot.replacement.load() ? " replaced" : "") + "; ";
                    }
                }
            }
            states.push_back(std::move(state));
            std::this_thread::sleep_for(apart);
        }
        return states;
    };
    const auto first = history(std::chrono::milliseconds(0));
    check(first.front().find(" made") == std::string::npos && first.back().find(" made") != std::string::npos,
          "entries get their code between the first run and the last: " + first.back());
    check(history(std::chrono::milliseconds(0)) == first, "the same entries again");
    check(history(std::chrono::milliseconds(30)) == first, "the same entries with time between the runs");
}

// The graph with every entry is optimized when an entry needs its code, once:
// a program whose loops all run in specialized code does without it.
NEURA_TEST(tier3, the_graph_with_every_entry_is_made_when_an_entry_needs_it) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    std::size_t without = 0;
    std::size_t with = 0;
    std::size_t specialized = 0;
    std::size_t general = 0;
    std::size_t of_own = 0;
    std::uint64_t of_generic = 0;
    std::uint64_t of_starts = 0;
    std::size_t shared = 0;
    std::size_t reused = 0;
    struct Case {
        const char* file;
        const char* argument;
        t3::EntryFailure failure = t3::EntryFailure::None;
    };
    // The last two: the graph with every entry serves starts too, made for
    // them or for a loop before them.
    for (const auto& c : {Case{"osr-preheader.nra", "late"}, Case{"osr-deferred.nra", "50"}, Case{"generic-loops.nra", "2000"},
                          Case{"function-starts.nra", "3000"}, Case{"generic-loops.nra", "2000", t3::EntryFailure::Code},
                          Case{"function-starts.nra", "3000", t3::EntryFailure::Code}}) {
        struct Refusal {
            explicit Refusal(t3::EntryFailure failure) { t3::set_function_entry_failure_for_testing(failure); }
            ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
        } refusal(c.failure);
        const std::string name = c.file;
        const std::vector<std::string> arguments{c.argument};
        const auto image = build_program({backend_dir(environment) / "tier3" / name});
        const auto reference = run_at(image, 0, nullptr, arguments, serial);
        auto own = nvr::absent;
        if (name == "generic-loops.nra") {
            const auto names = nvr::decode_names(image);
            check(names.has_value(), "the image has names");
            for (std::uint32_t f = 0; f < names->functions.size(); ++f) {
                if (names->functions[f].ends_with(".mix")) own = f;
            }
            check(own != nvr::absent, "the fixture's function");
        }
        auto options = machine_options();
        options.native_after = 7;
        nvm::TierCache cache(image, options);
        check_same(run_at(image, 2, &cache, arguments, serial), reference, name);
        // The checks the passes removed, in the statistics and in the graphs.
        const auto removed = [](const t3::Program& program) {
            std::uint64_t count = 0;
            for (const char* pass : {"gvn.", "elim."}) {
                for (const char* kind : {"nil", "lookup", "kind", "init", "bounds", "global"}) {
                    const auto found = program.ir.pass_counts.find(std::string(pass) + kind);
                    if (found != program.ir.pass_counts.end()) count += found->second;
                }
            }
            return count;
        };
        std::uint64_t reported = 0;
        for (const auto& [kind, count] : cache.statistics().native_heap_checks) reported += count;
        std::uint64_t in_graphs = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code) continue;
                in_graphs += removed(*code);
                // A start without a loop runs in the graph with every entry.
                const bool alone = code->function_entry && code->function_entry->ir.entries.size() == 1;
                if (alone) {
                    in_graphs += removed(*code->function_entry);
                    of_starts += removed(*code->function_entry);
                } else if (code->function_entry && removed(*code->function_entry) > 0) {
                    ++shared;
                }
                if (code->generic_program) {
                    in_graphs += removed(*code->generic_program);
                    of_generic += removed(*code->generic_program);
                }
                if (!code->starts_apart()) continue;
                bool needed = code->function_entry && !alone;
                for (std::size_t e = 0; e < code->entry_code.size(); ++e) {
                    const auto& slot = code->lazy_entries[e];
                    const auto* made = slot.address.load();
                    needed = needed || (made && slot.program == code->generic_program.get());
                    // What later arrivals find: a specialization has the one entry.
                    if (!made || slot.waiting.load() || slot.replacement.load()) continue;
                    t3::EntryWork work;
                    const auto found = code->entry(image, static_cast<std::uint32_t>(e), work);
                    const bool osr = slot.program->ir.entries.size() == 1;
                    check(found.program == slot.program && found.address == made && work.bytes == 0, name + ": the code made before");
                    check(found.osr == osr && found.index == (osr ? 0 : e), name + ": at its index");
                    ++(osr ? specialized : general);
                    if (!osr && f == own) ++of_own;
                }
                check_equal(code->generic_program != nullptr, needed, name + ": made for the entries that run in it");
                ++(needed ? with : without);
                const auto& generic = code->generic(image);
                check(&generic == &code->generic(image) && &generic == code->generic_program.get(), name + ": made once");
                check(&generic != code && generic.generic_of == code && generic.machine == code->machine,
                      name + ": it enters code as its program does");
                check(t3::verify(image, generic.ir).empty(), name + ": the graph verifies");
                check_equal(generic.ir.entries.size(), code->ir.entries.size(), name + ": it has every entry");
                for (std::size_t e = 0; e < generic.ir.entries.size(); ++e) {
                    check_equal(generic.ir.entries[e].block, code->ir.entries[e].block, name + ": index for index");
                }
                // The passes of a graph made for a loop are counted. A start
                // that it serves too does not report them again.
                if (c.failure == t3::EntryFailure::Code && code->start.load() == t3::Program::Start::Waits) {
                    t3::EntryWork work;
                    check(code->entry(image, 0, work).address != nullptr, name + ": the start has code");
                    check(work.bytes != 0 && work.pass_counts == nullptr, name + ": and no passes of its own");
                    ++reused;
                }
            }
        }
        check_equal(reported, in_graphs, name + ": the statistics count the passes of every graph once");
    }
    check(without > 0, "a program did without the graph");
    check(with > 0, "a program made the graph");
    check(of_generic > 0, "passes changed that graph");
    check(of_starts > 0, "passes changed the graph of a start");
    check(shared > 0, "the graph with every entry serves a start");
    check(reused > 0, "one made for a loop serves a start");
    check(specialized > 0 && general > 0, "entries of both kinds were found again");
    check(of_own > 0, "one of them in the fixture whose loops read no list, whatever the library's do");
}

// An OSR graph without a heap preflight is compiled only once the generic code
// of its entry has run for long, and serves the entry only when it costs less.
NEURA_TEST(tier3, a_loop_without_a_preflight_is_replaced_once_its_code_has_run_for_long) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-deferred.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, {"2000"}, serial);
    check(reference.result.completed, "tier 0 completes");
    std::size_t refused = 0;
    for (const bool soon : {false, true}) {
        const std::string label = soon ? "soon" : "late";
        // The wait before a replacement grows with native_after. Both are
        // over the turns of the first loop, so that a run enters the others.
        auto options = machine_options();
        options.native_after = soon ? 100 : 5000;
        nvm::TierCache cache(image, options);
        const auto visit = [&](auto&& each) {
            for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                if (!region) continue;
                for (unsigned v = 0; v < t3::variant_count; ++v) {
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    if (code && code->lazy_entries) each(*code);
                }
            }
        };
        for (int run = 0; run < 3; ++run) {
            check_same(run_at(image, 2, &cache, {"2000"}, serial), reference, label + ": run " + std::to_string(run));
        }
        std::size_t replaced = 0;
        std::size_t waiting = 0;
        std::vector<const t3::Program*> seen;
        visit([&](const t3::Program& code) {
            seen.push_back(&code);
            for (std::size_t e = 0; e < code.entry_code.size(); ++e) {
                const auto& slot = code.lazy_entries[e];
                const auto* better = slot.replacement.load();
                if (slot.waiting) ++waiting;
                if (!better) continue;
                ++replaced;
                check(!slot.waiting && !slot.candidate && slot.program == &code.generic(image), label + ": the replacement is final");
                check(std::ranges::none_of(better->ir.states, &t3::FrameState::loop_preflight),
                      label + ": a loop with a preflight does not wait");
                const auto generated = jit::native::generate(better->ir, false);
                check(generated.failure.empty() && generated.code.cost < slot.generic_cost,
                      label + ": the replacement is estimated to cost less");
            }
        });
        check(soon ? replaced > 0 : replaced == 0, label + ": replaced only after a long run");
        check(soon || waiting > 0, label + ": an entry waits in its generic code");
        if (soon) continue;
        // A replacement that is estimated to cost as much as the generic code
        // is dropped. Asking the cache for its programs again could form them
        // again, without the entries.
        for (const auto* code : seen) {
            for (std::uint32_t e = 0; e < code->entry_code.size(); ++e) {
                auto& slot = code->lazy_entries[e];
                if (!slot.waiting || !slot.candidate) continue;
                slot.generic_cost = jit::native::generate(slot.candidate->ir, false).code.cost;
                std::uint64_t bytes = 0;
                check(code->replace_entry(e, bytes) == nullptr && slot.replacement == nullptr && bytes == 0,
                      "a replacement that costs the same is not taken");
                ++refused;
            }
        }
    }
    check(refused > 0, "a replacement was refused for its cost");
}

// Where the function entry gets no code, the graph with every entry is
// optimized in place. A specialization still starts from the graph before the
// passes: it is the one made beside a function entry. A second round of the
// passes would drop a canon that a deferred NaN needs, which the verifier
// sees: CTest entry backend-tier3-refused-entry runs this with it.
NEURA_TEST(tier3, a_refused_function_entry_leaves_the_specializations_as_they_are) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    std::size_t compared = 0;
    std::size_t floats = 0;
    for (const std::string name : {"osr-floats", "osr-deferred"}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / (name + ".nra")});
        const auto reference = run_at(image, 0, nullptr, {"40"}, serial);
        check(reference.result.completed, name + ": tier 0 completes");
        auto options = machine_options();
        options.native_after = 30;
        const auto specialized = [&](t3::EntryFailure failure) {
            const bool refuse = failure != t3::EntryFailure::None;
            struct Refusal {
                explicit Refusal(t3::EntryFailure failure) { t3::set_function_entry_failure_for_testing(failure); }
                ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
            } refusal(failure);
            nvm::TierCache cache(image, options);
            const std::string label = name + (refuse ? ": refused" : ": beside the function entry");
            check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label);
            std::map<std::array<std::uint32_t, 3>, std::string> graphs;
            for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                if (!region) continue;
                for (unsigned v = 0; v < t3::variant_count; ++v) {
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    if (!code || !code->lazy_entries) continue;
                    if (failure == t3::EntryFailure::Size) {
                        check(!code->starts_apart() && !code->generic_program, label + ": one graph serves every entry");
                    } else if (refuse && code->function_entry) {
                        check_equal(t3::describe(code->function_entry->ir), t3::describe(code->generic(image).ir),
                                    label + ": the graph with every entry serves the start");
                    }
                    for (std::uint32_t e = 0; e < code->entry_code.size(); ++e) {
                        const auto& slot = code->lazy_entries[e];
                        const auto* better = slot.replacement.load();
                        const auto* graph = better ? better : slot.candidate.get();
                        if (!graph && slot.address.load() && slot.program && slot.program->ir.entries.size() == 1) graph = slot.program;
                        if (graph) graphs[{f, v, e}] = t3::describe(graph->ir);
                    }
                }
            }
            return graphs;
        };
        const auto expected = specialized(t3::EntryFailure::None);
        for (const auto failure : {t3::EntryFailure::Size, t3::EntryFailure::Code}) {
            const auto before = compared;
            for (const auto& [at, graph] : specialized(failure)) {
                const auto found = expected.find(at);
                if (found == expected.end()) continue;
                check_equal(graph, found->second, name + ": the specialization of entry " + std::to_string(at[2]));
                ++compared;
                if (name == "osr-floats") ++floats;
            }
            check(compared > before, name + ": a loop was specialized after either refusal");
        }
    }
    check(floats > 0, "a loop over floats was specialized after its function entry was refused");
    check(compared > floats, "and one over integers");
}

// An entry whose code cannot be made stays with the program interpreter, and
// says so once. It changes no graph: the entries made after it have the code
// they would have had, and the runs their results.
NEURA_TEST(tier3, a_refused_entry_leaves_the_other_entries_their_code) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-floats.nra"});
    const auto reference = run_at(image, 0, nullptr, {"40"}, serial);
    auto options = machine_options();
    // Programs without the code of their loop entries.
    options.native_after = 20000;
    std::size_t refused = 0;
    std::size_t made = 0;
    const auto programs = [&](nvm::TierCache& cache) {
        std::vector<const t3::Program*> all;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, std::uint64_t{1} << 40).region;
            if (!region || region->entries.size() < 3) continue;
            const auto* code = cache.compile_native(*region, t3::Variant::SparseFrames);
            if (code && code->lazy_entries) all.push_back(code);
        }
        return all;
    };
    nvm::TierCache cache(image, options);
    nvm::TierCache other(image, options);
    check_same(run_at(image, 2, &cache, {"40"}, serial), reference, "before any entry is refused");
    check_same(run_at(image, 2, &other, {"40"}, serial), reference, "the other cache");
    const auto here = programs(cache);
    const auto there = programs(other);
    check(!here.empty() && here.size() == there.size(), "programs with several entries");
    for (std::size_t p = 0; p < here.size(); ++p) {
        const auto& code = *here[p];
        const auto before = t3::describe(code.ir);
        for (std::uint32_t e = 1; e < code.entry_code.size(); ++e) {
            if (code.entry_code[e] != jit::native::lazy || code.lazy_entries[e].address.load()) continue;
            t3::EntryWork work;
            if (e % 2 == 1) {
                jit::set_load_failure_for_testing(true);
                const auto found = code.entry(image, e, work);
                jit::set_load_failure_for_testing(false);
                check(!found.address && !work.failure.empty() && work.bytes == 0, "the entry has no code, and the reason is given");
                check(!code.lazy_entries[e].candidate && !code.lazy_entries[e].waiting, "and no specialization waits for it");
                t3::EntryWork again;
                check(!code.entry(image, e, again).address && again.failure.empty(), "it is not tried again");
                check(code.wants_entry(e, 1), "nor counted");
                ++refused;
            } else {
                const auto found = code.entry(image, e, work);
                t3::EntryWork same;
                const auto expected = there[p]->entry(image, e, same);
                check((found.address != nullptr) == (expected.address != nullptr) && work.bytes == same.bytes &&
                          found.index == expected.index && found.osr == expected.osr,
                      "an entry made after a refused one is the one made without it");
                check_equal(t3::describe(found.program->ir), t3::describe(expected.program->ir), "with the same graph");
                if (found.address) ++made;
            }
        }
        check_equal(t3::describe(code.ir), before, "the graph before the passes is as it was");
    }
    check(refused > 0 && made > 0, "entries of both kinds");
    check_same(run_at(image, 2, &cache, {"40"}, serial), reference, "with refused entries");
}

// A build for a loop entry that ends in an exception is refused: the run goes
// on in the code that the entry has without it, or in the interpreter, and the
// build is not tried again.
NEURA_TEST(tier3, a_run_goes_on_where_a_build_for_a_loop_entry_throws) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    using Build = t3::EntryBuild;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    struct Case {
        const char* label;
        const char* fixture;
        std::vector<std::string> arguments;
        Build build;
        std::uint64_t native_after;
        bool inlining = true;
    };
    for (const auto& c : {Case{"with a preflight", "osr-preheader.nra", {"pass"}, Build::Own, 7, false},
                          Case{"without one", "osr-deferred.nra", {"2000"}, Build::Own, 100},
                          Case{"generic", "osr-deferred.nra", {"2000"}, Build::Generic, 100},
                          Case{"later", "osr-deferred.nra", {"2000"}, Build::Later, 100},
                          Case{"nest", "osr-nest.nra", {"nest", "60"}, Build::Nest, 1000}}) {
        const std::string label = c.label;
        const auto image = build_program({backend_dir(environment) / "tier3" / c.fixture});
        const auto reference = run_at(image, 0, nullptr, c.arguments, serial);
        check(reference.result.completed, label + ": tier 0 completes");
        struct Throwing {
            explicit Throwing(Build build) { t3::throw_in_entry_builds_for_testing(build); }
            ~Throwing() { t3::throw_in_entry_builds_for_testing(Build::None); }
        } throwing(c.build);
        auto options = machine_options();
        options.native_after = c.native_after;
        options.native_inlining = c.inlining;
        if (c.build == Build::Nest) options.region_after = c.native_after;
        nvm::TierCache cache(image, options);
        std::uint64_t thrown = 0;
        std::uint64_t last = 0;
        for (int run = 0; run < 16; ++run) {
            check_same(run_at(image, 2, &cache, c.arguments, serial), reference, label + ": run " + std::to_string(run));
            last = t3::throw_in_entry_builds_for_testing(c.build);
            thrown += last;
            // As if the nests had run for long.
            for (std::uint32_t f = 0; c.build == Build::Nest && run == 0 && f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                for (unsigned v = 0; region && v < t3::variant_count; ++v) {
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    if (!code || !code->lazy_entries) continue;
                    for (const auto outermost : code->nest_of) {
                        if (outermost != t3::Program::index_none) code->lazy_entries[outermost].nest_ran.store(code->nest_steps);
                    }
                }
            }
        }
        // A program made at once is entered at its start, not in its loop.
        if (!nvm::tier_eager()) check(thrown > 0, label + ": a build throws");
        check_equal(last, std::uint64_t{0}, label + ": and is not tried in every run");
        check(cache.statistics().native.entered > 0, label + ": native code runs");
    }
}

// A run enters a nest at its inner loop, in code whose outer loop has no place
// in front of the inner one. Once the nest has run for long, the next entry
// gets the outermost loop its own graph, and the inner loop one that ends at
// that loop's head. A run that enters the nest once compiles nothing for it.
NEURA_TEST(tier3_osr, a_nest_entered_at_its_inner_loop_moves_out_to_the_outermost_one) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-nest.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    // The native programs of main with their nests. Only main is asked for:
    // to settle a function it calls would form main's native program again.
    const auto main = run_at(image, 0, nullptr, {"leaves", "20"}, serial).result.trap.function;
    const auto nests = [&](nvm::TierCache& cache) {
        std::vector<const t3::Program*> found;
        const auto* region = cache.program(main, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto variant = static_cast<t3::Variant>(v);
            const auto* code = cache.native_code(*region, variant);
            if (code && code->lazy_entries && !code->nest_of.empty()) found.push_back(code);
            // The code that runs start with after a loop's preflights failed.
            if (!code || !cache.starts_checked(main)) continue;
            code = cache.checked_native(*region, variant, {}).code;
            if (code && code->lazy_entries && !code->nest_of.empty()) found.push_back(code);
        }
        return found;
    };
    const auto moved = [&](nvm::TierCache& cache) {
        std::size_t inner = 0;
        std::ptrdiff_t deepest = 0;
        for (const auto* code : nests(cache)) {
            for (std::uint32_t e = 0; e < code->nest_of.size(); ++e) {
                const auto outermost = code->nest_of[e];
                if (outermost == t3::Program::index_none) continue;
                deepest = std::max(deepest, std::ranges::count(code->nest_of, outermost));
                const auto* outward = code->lazy_entries[e].outward.load();
                if (!outward) continue;
                const auto block = code->ir.region->entries[outermost].block;
                const auto ends = std::ranges::any_of(outward->ir.blocks, [&](const auto& b) {
                    return !b.insts.empty() && outward->ir.insts[b.insts.back()].op == t3::Op::Leave &&
                           outward->ir.insts[b.insts.back()].imm == block;
                });
                check_equal(ends, e != outermost, "only the graph of an inner entry ends at the outermost head");
                check(code->lazy_entries[outermost].outward.load() != nullptr, "the outermost loop has its code first");
                check(!code->nest_due(e), "an entry moves once");
                if (e != outermost) ++inner;
            }
        }
        check_equal(deepest, std::ptrdiff_t{3}, "the three loops of a nest have one outermost entry");
        return inner;
    };
    // The steps counted for the nests: of runs that left them, or of one
    // that a budget stopped inside.
    const auto counted = [&](nvm::TierCache& cache, bool held) {
        std::uint64_t steps = 0;
        for (const auto* code : nests(cache)) {
            for (std::size_t e = 0; e < code->nest_of.size(); ++e) {
                const auto& entry = code->lazy_entries[e];
                steps += held ? entry.nest_held.load() : entry.nest_ran.load();
            }
        }
        return steps;
    };
    // Main has machine code only for the entries that run often, as in a warm
    // process: with machine_options its second run enters at its first block.
    const auto usual_options = [] {
        auto options = machine_options();
        options.region_after = options.native_after = 1000;
        return options;
    };
    // As if the nests had run for long.
    const auto make_due = [&](nvm::TierCache& cache) {
        for (const auto* code : nests(cache)) {
            for (const auto outermost : code->nest_of) {
                if (outermost != t3::Program::index_none) code->lazy_entries[outermost].nest_ran.store(code->nest_steps);
            }
        }
    };
    for (const auto& [mode, size] : {std::pair{"few", "60000"}, {"nest", "60"}, {"once", "20000"}, {"leaves", "120"}}) {
        const std::string label = mode;
        const auto reference = run_at(image, 0, nullptr, {mode, size}, serial);
        check(reference.result.completed == (label != "leaves"), label + ": tier 0 completes, or traps in the last turn");
        for (const std::uint32_t after : {1U, 20U, 1000U}) {
            const auto what = label + " after " + std::to_string(after);
            auto options = after == 1000 ? usual_options() : machine_options();
            options.native_after = after;
            nvm::TierCache cache(image, options);
            const auto run = [&](const std::string& name) {
                check_same(run_at(image, 2, &cache, {mode, size}, serial), reference, what + ": " + name);
            };
            run("first run");
            const auto first = cache.statistics().native;
            // The middle loop of `nest` turns 3,600 times: few turns change code.
            check(first.entered + first.continued < 400, what + ": the run does not go back and forth");
            if (after != 1) check_equal(moved(cache), std::size_t{0}, what + ": the first run keeps its code");
            if (after == 1000 && label == "few") {
                check(counted(cache, false) > 2'500'000, what + ": the steps of the nest are counted");
            }
            run("second run");
            if (after == 1000) check_equal(moved(cache), std::size_t{0}, what + ": short runs keep their code");
            make_due(cache);
            run("a run into a nest that is due");
            if (after == 1000 && label != "nest") check(moved(cache) > 0, what + ": the inner entry moved out");
            run("a run in the nest's other code");
        }
        // The hand-over at any step limit, and a trap by it.
        const auto options = usual_options();
        const auto steps = reference.result.steps;
        for (std::uint64_t limit = steps / 2; limit < steps / 2 + 12; ++limit) {
            nvm::TierCache limited(image, options);
            check_same(run_at(image, 2, &limited, {mode, size}, serial), reference, label + ": before the limited run");
            make_due(limited);
            compare(image, limited, label + " at step limit " + std::to_string(limit), {mode, size},
                    [limit, &serial](nvm::RunLimits& limits) { serial(limits); limits.max_steps = limit; });
        }
    }
    const auto reference = run_at(image, 0, nullptr, {"few", "60000"}, serial);
    // Shortly before its step limit a run leaves the machine code for the
    // interpreter and comes back, still in the nest.
    {
        nvm::TierCache cache(image, usual_options());
        compare(image, cache, "a run stopped in the nest", {"few", "60000"}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.max_steps = reference.result.steps - reference.result.steps / 8;
        });
        check_equal(counted(cache, false), std::uint64_t{0}, "a run stopped in the nest has not left it");
        check(counted(cache, true) > 2'000'000, "the steps of the stopped run are held");
        check_same(run_at(image, 2, &cache, {"few", "60000"}, serial), reference, "after the stopped run");
        check(counted(cache, false) > 4'500'000 && counted(cache, true) == 0, "the held steps count with the next run's");
    }
    // Another run has asked for the outermost loop's code and not made it yet:
    // the run at the inner loop makes both.
    {
        nvm::TierCache cache(image, usual_options());
        check_same(run_at(image, 2, &cache, {"few", "60000"}, serial), reference, "before");
        make_due(cache);
        for (const auto* code : nests(cache)) {
            for (const auto outermost : code->nest_of) {
                if (outermost != t3::Program::index_none) code->lazy_entries[outermost].outward_tried.store(true);
            }
        }
        check_same(run_at(image, 2, &cache, {"few", "60000"}, serial), reference, "beside a run that asked first");
        check(moved(cache) > 0, "the inner entry moved out");
    }
    // An outermost loop that can have no code of its own: the inner entries
    // keep theirs, and no graph ends there.
    {
        nvm::TierCache cache(image, usual_options());
        check_same(run_at(image, 2, &cache, {"few", "60000"}, serial), reference, "before");
        make_due(cache);
        const auto codes = nests(cache);
        check(!codes.empty(), "a native program with a nest");
        for (const auto* code : codes) {
            for (const auto outermost : code->nest_of) {
                if (outermost != t3::Program::index_none) {
                    code->lazy_entries[outermost].outward_tried.store(true);
                    code->lazy_entries[outermost].outward_made = true;
                }
            }
        }
        check_same(run_at(image, 2, &cache, {"few", "60000"}, serial), reference, "without the outermost loop's code");
        check_equal(moved(cache), std::size_t{0}, "no inner entry moved");
    }
}

// What the other code of a nest knows, it has from the graph and not from the
// run that had it made: later runs bring other limits, starts, lengths, lists
// and values, and slots that the inner loop does not read hold what the
// interpreter left there. The code is made for each run in turn and then
// entered by all the others.
NEURA_TEST(tier3_osr, the_code_of_a_nest_runs_with_other_values_than_the_first) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-nest-values.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const std::vector<std::vector<std::string>> runs{
        {"one", "600", "600", "0", "3"},                  // one list, read and written
        {"one", "600", "600", "1", "3"},                  // two lists
        {"one", "500", "700", "0", "-9007199254740993"},  // a longer list, elements below 0
        {"one", "600", "599", "0", "3"},                  // reads past the list
        {"one", "600", "600", "-1", "3"},                 // begins before the list
        {"one", "600", "600", "600", "3"},                // no turn of the inner loop
        {"one", "40", "40", "38", "7"},                   // few turns
    };
    std::vector<Captured> references;
    for (const auto& arguments : runs) references.push_back(run_at(image, 0, nullptr, arguments, serial));
    const auto main = references[3].result.trap.function;
    check(!references[3].result.completed && !references[4].result.completed, "two runs leave their list");
    const auto nests = [&](nvm::TierCache& cache, auto&& visit) {
        const auto* region = cache.program(main, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
            if (code && code->lazy_entries && !code->nest_of.empty()) visit(*code);
        }
    };
    const auto make_due = [&](nvm::TierCache& cache) {
        nests(cache, [](const t3::Program& code) {
            for (const auto outermost : code.nest_of) {
                if (outermost != t3::Program::index_none) code.lazy_entries[outermost].nest_ran.store(code.nest_steps);
            }
        });
    };
    // An entry with its other code needs no better one, and holds none.
    const auto moved = [&](nvm::TierCache& cache) {
        std::size_t made = 0;
        nests(cache, [&](const t3::Program& code) {
            std::uint64_t held = 0;
            for (std::size_t e = 0; e < code.entry_code.size(); ++e) {
                const auto& slot = code.lazy_entries[e];
                if (slot.candidate) held += slot.candidate->ir.insts.size();
                if (!slot.outward.load()) continue;
                ++made;
                check(!slot.waiting.load() && !slot.candidate, "an entry with its other code waits for none");
            }
            check_equal(code.waiting_graphs->held.load(), held, "what the waiting graphs hold");
        });
        return made;
    };
    auto options = machine_options();
    options.region_after = options.native_after = 1000;
    for (const std::size_t first : {0U, 2U, 3U, 4U}) {
        const auto label = "made for run " + std::to_string(first) + ", entered by run ";
        nvm::TierCache cache(image, options);
        // Until the inner loop has code, and the nest is known.
        for (int i = 0; i < 3; ++i) check_same(run_at(image, 2, &cache, runs[0], serial), references[0], "before");
        make_due(cache);
        for (int i = 0; i < 2; ++i) check_same(run_at(image, 2, &cache, runs[first], serial), references[first], label + "itself");
        if (first != 4) check(moved(cache) >= 2, label + "itself: both loops have their code");
        const auto programs = moved(cache);
        for (int round = 0; round < 2; ++round) {
            for (std::size_t k = 0; k < runs.size(); ++k) {
                check_same(run_at(image, 2, &cache, runs[k], serial), references[k], label + std::to_string(k));
            }
        }
        if (first != 4) check_equal(moved(cache), programs, label + "the others: no further code");
    }
}

// Runs that fail in a nest after its other code is in use: in the inner loop of
// a late turn, or at a step limit or a heap limit anywhere. Once as runs go,
// through the outermost loop's graph, and once with that one hidden, so that
// each turn runs in the inner loop's graph and is handed over at its end.
NEURA_TEST(tier3_osr, runs_fail_in_the_code_of_a_nest_as_at_tier_0) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-nest-fails.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto arguments = [](const char* mode) { return std::vector<std::string>{mode, "60", "60", "0", "3"}; };
    const auto clean = run_at(image, 0, nullptr, arguments("clean"), serial);
    check(clean.result.completed, "tier 0 completes");
    const auto main = run_at(image, 0, nullptr, arguments("divide"), serial).result.trap.function;
    auto options = machine_options();
    options.region_after = options.native_after = 1000;
    nvm::TierCache cache(image, options);
    for (int i = 0; i < 4; ++i) check_same(run_at(image, 2, &cache, arguments("clean"), serial), clean, "warming up");
    // Every nest gets both kinds of code, and keeps it whatever runs next.
    struct Nest {
        const t3::Program* code;
        std::uint32_t outermost;
        const t3::Program* outward;
    };
    std::vector<Nest> nests;
    std::size_t inner = 0;
    const auto* region = cache.program(main, 0).region;
    for (unsigned v = 0; region && v < t3::variant_count; ++v) {
        const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
        if (!code || !code->lazy_entries) continue;
        for (std::uint32_t e = 0; e < code->nest_of.size(); ++e) {
            const auto outermost = code->nest_of[e];
            if (outermost == t3::Program::index_none || outermost == e) continue;
            std::uint64_t bytes = 0;
            code->lazy_entries[e].outward_tried.store(true);
            check(code->leave_nest(image, e, bytes) != nullptr && bytes != 0, "the inner loop has a graph that ends outside");
            nests.push_back({code, outermost, code->lazy_entries[outermost].outward.load()});
            check(nests.back().outward != nullptr, "and the outermost loop its own");
            ++inner;
        }
    }
    check(inner > 0, "main has a nest");
    const auto peak = clean.result.peak_heap_cells;
    const auto steps = clean.result.steps;
    for (const bool hidden : {false, true}) {
        const std::string label = hidden ? "each turn handed over: " : "outermost loop's code: ";
        const auto compare_next = [&](const std::string& what, const char* mode, const Adjust& adjust) {
            for (const auto& nest : nests) {
                auto& outer = nest.code->lazy_entries[nest.outermost];
                outer.outward.store(hidden ? nullptr : nest.outward);
                // So that it does not get the code of any other entry either.
                outer.arrivals.store(0);
            }
            compare(image, cache, label + what, arguments(mode), adjust);
        };
        for (const char* mode : {"divide", "overflow", "index", "clean", "overflow", "divide", "index"}) {
            compare_next(mode, mode, serial);
        }
        for (std::uint64_t k = 0; k < 20; ++k) {
            const auto limit = steps * (k + 2) / 23 + k % 7;
            compare_next("step limit " + std::to_string(limit), "clean",
                         [&](nvm::RunLimits& limits) { serial(limits); limits.max_steps = limit; });
        }
        for (std::uint64_t under = 0; under < 24; under += 2) {
            compare_next("heap limit " + std::to_string(peak - under), "clean",
                         [&](nvm::RunLimits& limits) { serial(limits); limits.max_heap_cells = peak - under; });
        }
        if (!hidden) continue;
        for (const auto& nest : nests) {
            check(nest.code->lazy_entries[nest.outermost].address.load() == nullptr, "the outermost loop had no other code");
        }
    }
}

// Eighteen nests in one function each ask for a graph. Those that come after
// the limit keep the code they have.
NEURA_TEST(tier3_osr, a_function_with_many_nests_gets_code_for_some_of_them) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-nest-values.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto main = run_at(image, 0, nullptr, {"one", "20", "19", "0", "3"}, serial).result.trap.function;
    auto options = machine_options();
    options.region_after = options.native_after = 1000;
    nvm::TierCache cache(image, options);
    const auto codes = [&] {
        std::vector<const t3::Program*> found;
        const auto* region = cache.program(main, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
            if (code && code->lazy_entries && !code->nest_of.empty()) found.push_back(code);
        }
        return found;
    };
    // A graph entered at one nest has all that follow it, so each run has only
    // one of them.
    std::vector<std::vector<std::string>> runs;
    std::vector<Captured> references;
    for (int nest = 0; nest < 18; ++nest) {
        runs.push_back({std::to_string(nest), "600", "600", "0", "3"});
        references.push_back(run_at(image, 0, nullptr, runs.back(), serial));
        check(references.back().result.completed, "tier 0 completes");
    }
    for (int round = 0; round < 8; ++round) {
        // The first rounds give every nest its code, the later ones ask for the other.
        if (round >= 5) {
            for (const auto* code : codes()) {
                for (const auto outermost : code->nest_of) {
                    if (outermost != t3::Program::index_none) code->lazy_entries[outermost].nest_ran.store(code->nest_steps);
                }
            }
        }
        for (std::size_t k = 0; k < runs.size(); ++k) {
            check_same(run_at(image, 2, &cache, runs[k], serial), references[k],
                       "nest " + std::to_string(k) + ", round " + std::to_string(round));
        }
    }
    std::size_t most = 0, asked = 0;
    for (const auto* code : codes()) {
        std::size_t made = 0, tried = 0;
        for (std::size_t e = 0; e < code->nest_of.size(); ++e) {
            made += code->lazy_entries[e].outward.load() != nullptr;
            tried += code->lazy_entries[e].outward_tried.load();
        }
        check(made <= t3::Program::max_nest_attempts, "no more graphs than the limit");
        most = std::max(most, made);
        asked = std::max(asked, tried);
    }
    check_equal(most, std::size_t{t3::Program::max_nest_attempts}, "the nests before the limit have their code");
    check(asked > most, "nests behind the limit asked too");
}

// Counts how often the code of the starts was tried beyond once for each
// native program built: a function whose callees have settled, or whose code
// left a call out, gets another program, with a start of its own.
struct StartsMade final : nvm::CompileObserver {
    void compilation(const nvm::CompileEvent& event) noexcept override {
        const bool start = event.kind == "function_entry";
        const bool program = event.kind == "initial" || event.kind.ends_with("_rebuild");
        if (!start && !program) return;
        const std::lock_guard lock(mutex);
        auto& [tries, builds] = programs[{event.program, event.variant}];
        if (start) ++tries, ++tried;
        if (start && event.outcome == "rejected") ++refused;
        if (program) ++builds;
    }
    std::size_t again() {
        const std::lock_guard lock(mutex);
        std::size_t extra = 0;
        for (const auto& [program, counts] : programs) {
            const auto& [tries, builds] = counts;
            if (tries > builds) extra += tries - builds;
        }
        return extra;
    }
    std::mutex mutex;
    std::size_t tried = 0;
    std::size_t refused = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::size_t, std::size_t>> programs;
};

// The code of a function's start is made when a run first enters there, and at
// once: a function that is called has it with that call, and one that a run
// enters only in its loop does without. Where the graph of its own is refused,
// the graph with every entry serves the start, and where that is refused too,
// the program is, and the function runs on without native code. The calls come
// from native code, which must never enter a start without code.
NEURA_TEST(tier3, the_code_of_a_start_is_made_when_a_run_first_enters_there) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "function-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, {"3000"}, serial);
    check(reference.result.completed, "tier 0 completes");
    using Start = t3::Program::Start;
    struct Case {
        const char* label;
        t3::EntryFailure failure;
    };
    for (const auto& c : {Case{"made", t3::EntryFailure::None}, Case{"no code", t3::EntryFailure::Code},
                          Case{"refused", t3::EntryFailure::Every}, Case{"thrown", t3::EntryFailure::Throws},
                          Case{"thrown later", t3::EntryFailure::EveryThrows}}) {
        const std::string label = c.label;
        struct Refusal {
            explicit Refusal(t3::EntryFailure failure) { t3::set_function_entry_failure_for_testing(failure); }
            ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
        } refusal(c.failure);
        auto options = machine_options();
        options.native_after = 50;
        StartsMade starts;
        nvm::TierCache cache(image, options);
        cache.observe_compilation(&starts);
        check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": first run");
        std::size_t waits = 0;
        std::size_t made = 0;
        std::size_t loops = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code || !code->starts_apart()) continue;
                const auto state = code->start.load();
                check((code->function_entry != nullptr) == (state == Start::Made), label + ": the code of a start that was entered");
                check_equal(code->entry_code.front(), jit::native::lazy, label + ": none is made with the program");
                if (state == Start::Waits) {
                    ++waits;
                    check(code->wants_entry(0, 1), label + ": the first arrival is enough");
                } else if (state == Start::Made) {
                    ++made;
                    check(code->function_entry->machine && &code->for_entry(0) == code->function_entry.get(),
                          label + ": it serves the start");
                    check_equal(code->function_entry->verify, t3::verify_enabled(), label + ": and is verified as its program is");
                    if (c.failure != t3::EntryFailure::None) {
                        check_equal(code->function_entry->ir.entries.size(), code->ir.entries.size(),
                                    label + ": the graph with every entry");
                    }
                } else {
                    check(false, label + ": a refused program is not published");
                }
                for (std::size_t e = 1; e < code->entry_code.size(); ++e) {
                    if (code->lazy_entries[e].address.load() && code->lazy_entries[e].program) ++loops;
                }
            }
        }
        const bool every = c.failure != t3::EntryFailure::None && c.failure != t3::EntryFailure::Code;
        if (!nvm::tier_eager() && nvm::tier3_after() == 0) check(waits > 0, label + ": a function entered in its loop alone");
        const auto failed = starts.refused;
        check(every ? made == 0 && failed > 0 : made > 0 && failed == 0, label + ": the starts of the functions that are called");
        check(loops > 0, label + ": the loops of the others have their code");
        const auto counts = cache.statistics().native;
        check(every ? counts.helper_entries + counts.cell_entries + counts.native_calls == 0
                    : counts.cell_entries + counts.native_calls > 0,
              label + ": native calls enter a start that has code");
        // Programs made at once are built again when their callees settle, each
        // with a start of its own: again() counts those.
        if (!nvm::tier_eager()) check_equal(starts.tried, made + failed, label + ": each start is tried once");
        check_equal(starts.again(), std::size_t{0}, label + ": and once for each build");
        check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": second run");
        check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": third run");
        check_equal(starts.again(), std::size_t{0}, label + ": and never again, also where it was refused");
        // With every start made: a native call enters one only where the
        // frames of what is inlined there fit as well.
        const auto depth = depth_of(image, {"40"});
        for (std::uint32_t frames = 1; frames <= depth + 2; ++frames) {
            compare(image, cache, label + " with " + std::to_string(frames) + " frames", {"40"}, [&](nvm::RunLimits& limits) {
                serial(limits);
                limits.max_frames = frames;
            });
        }
        // Runs on several threads reach the starts together: one makes each.
        for (int round = 0; round < 8; ++round) {
            StartsMade together;
            nvm::TierCache shared(image, options);
            shared.observe_compilation(&together);
            std::vector<Captured> results(4);
            {
                std::vector<std::jthread> threads;
                for (auto& result : results) {
                    threads.emplace_back([&] { result = run_at(image, 2, &shared, {"3000"}, serial); });
                }
            }
            for (const auto& result : results) check_same(result, reference, label + ": a thread's run");
            check(together.tried > 0, label + ": starts are reached");
            check_equal(together.again(), std::size_t{0}, label + ": one thread tries a start");
        }
        for (const std::uint64_t steps : {1U, 500U, 5000U, 20000U, 50000U, 90000U}) {
            nvm::TierCache other(image, options);
            compare(image, other, label + ", " + std::to_string(steps) + " steps", {"3000"}, [&](nvm::RunLimits& limits) {
                serial(limits);
                limits.max_steps = steps;
            });
        }
    }
}

// What the builds of a cache came to, by program and variant: the builds of the
// program, and the tries for an entry in the graph with every entry that failed.
struct EntriesRefused final : nvm::CompileObserver {
    void compilation(const nvm::CompileEvent& event) noexcept override {
        const std::lock_guard lock(mutex);
        auto& [builds, refusals] = programs[{event.program, event.variant}];
        if (event.kind == "initial" || event.kind.ends_with("_rebuild")) ++builds;
        if ((event.kind == "lazy_entry" || event.kind == "osr_fallback") && event.outcome == "rejected") ++refusals;
    }
    std::mutex mutex;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::size_t, std::size_t>> programs;
};

// Whether a program can have code at all, its start says. Where that is refused
// the program is, and none of its other entries is tried after the one that
// asked: each would cost a build of much the same blocks. An entry that is
// refused beside a start with code costs its own code alone.
NEURA_TEST(tier3, a_refused_start_refuses_the_other_entries_of_its_program) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "many-entries.nra"});
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {"40"}, serial);
    check(reference.result.completed, "tier 0 completes");
    for (const auto& [starts, kind] : {std::pair{false, t3::EntryBuild::Refused}, std::pair{true, t3::EntryBuild::Refused},
                                       std::pair{false, t3::EntryBuild::Generic}, std::pair{true, t3::EntryBuild::Generic}}) {
        const std::string label = std::string(starts ? "starts have code" : "starts are refused") +
                                  (kind == t3::EntryBuild::Refused ? ", entries are refused" : ", builds of entries throw");
        struct Refusal {
            Refusal(t3::EntryFailure failure, t3::EntryBuild kind) {
                t3::set_function_entry_failure_for_testing(failure);
                t3::throw_in_entry_builds_for_testing(kind);
            }
            ~Refusal() {
                t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
                t3::throw_in_entry_builds_for_testing(t3::EntryBuild::None);
            }
        } refusal(starts ? t3::EntryFailure::None : t3::EntryFailure::Every, kind);
        auto options = machine_options();
        options.native_after = 1;
        EntriesRefused refused;
        nvm::TierCache cache(image, options);
        cache.observe_compilation(&refused);
        check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label + ": first run");
        std::size_t most = 0;
        for (const auto& [program, counts] : refused.programs) {
            const auto& [builds, refusals] = counts;
            if (!starts) check(refusals <= builds, label + ": one entry asks for each build, not " + std::to_string(refusals));
            most = std::max(most, refusals);
        }
        check(starts ? most > 1 : most == 1, label + ": entries tried: " + std::to_string(most));
        std::size_t published = 0;
        std::uint64_t bytes = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            for (unsigned v = 0; region && v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code || !code->starts_apart()) continue;
                ++published;
                if (code->function_entry) bytes += code->function_entry->machine->size();
                check(code->start.load() != t3::Program::Start::Failed, label + ": a refused program is not published");
            }
        }
        check(!starts || published > 0, label + ": the program stays");
        check(cache.statistics().native_bytes >= bytes, label + ": the starts that entries asked for are counted");
        const auto tried = refused.programs;
        check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label + ": second run");
        if (!starts) check(refused.programs == tried, label + ": and nothing is tried again");
    }
}

// A program that is built again replaces its code at once, and its start is
// made later. If that is refused, the code before it serves again, for every
// run of the cache.
NEURA_TEST(tier3, code_whose_start_is_refused_gives_way_to_the_code_it_replaced) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "rebuilt-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {"3000"}, serial);
    // From the first program that is built again on, no start is made.
    struct Rebuilds final : nvm::CompileObserver {
        Rebuilds(t3::EntryFailure failure, bool mapping) : failure(failure), mapping(mapping) {}
        ~Rebuilds() override {
            t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
            jit::set_load_failure_for_testing(false);
        }
        void compilation(const nvm::CompileEvent& event) noexcept override {
            const std::lock_guard lock(mutex);
            const std::pair program{event.program, event.variant};
            if (event.kind == "settlement_rebuild" && event.outcome == "published") {
                rebuilt.insert(program);
                t3::set_function_entry_failure_for_testing(failure);
                jit::set_load_failure_for_testing(mapping);
            }
            if (event.kind == "function_entry" && event.outcome == "rejected" && rebuilt.contains(program)) refused.insert(program);
        }
        t3::EntryFailure failure;
        bool mapping;
        std::mutex mutex;
        std::set<std::pair<std::uint64_t, std::uint64_t>> rebuilt, refused;
    };
    struct End {
        const char* label;
        t3::EntryFailure failure = t3::EntryFailure::None;
        bool mapping = false;
    };
    for (const auto& end : {End{"refused", t3::EntryFailure::Every}, End{"thrown", t3::EntryFailure::Throws},
                            End{"no memory", t3::EntryFailure::None, true}}) {
        const std::string label = end.label;
        auto options = machine_options();
        options.native_after = 1;
        {
            Rebuilds rebuilds(end.failure, end.mapping);
            nvm::TierCache cache(image, options);
            cache.observe_compilation(&rebuilds);
            check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": the run that builds again");
            check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": the run that is refused");
            check(!rebuilds.refused.empty(), label + ": a rebuilt program's start");
            std::size_t kept = 0;
            for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                for (unsigned v = 0; region && v < t3::variant_count; ++v) {
                    if (!rebuilds.refused.contains({region->program_id, v})) continue;
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    check(code != nullptr, label + ": the function keeps native code");
                    check(code->replaces == nullptr && code->start.load() != t3::Program::Start::Failed, label + ": the code before the rebuild");
                    ++kept;
                }
            }
            check(kept > 0, label + ": a function whose code came back");
            check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": and the next run in it");
        }
        // Several runs hold the programs, are in their loops, build them again
        // and are refused at once. In every second round the programs are
        // built again before, so that all runs come upon the refused starts.
        for (int round = 0; round < 8; ++round) {
            Rebuilds rebuilds(end.failure, end.mapping);
            nvm::TierCache cache(image, options);
            cache.observe_compilation(&rebuilds);
            const bool built = round % 2 != 0;
            if (built) check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": the run before them");
            std::vector<Captured> results(4);
            {
                std::vector<std::jthread> threads;
                for (auto& result : results) {
                    threads.emplace_back([&] { result = run_at(image, 2, &cache, {"3000"}, serial); });
                }
            }
            for (const auto& result : results) check_same(result, reference, label + ": a thread's run");
            check(!built || !rebuilds.refused.empty(), label + ": a rebuilt program's start, on several threads");
            check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, label + ": the run after them");
            for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
                const auto* region = cache.program(f, 0).region;
                for (unsigned v = 0; region && v < t3::variant_count; ++v) {
                    const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                    check(!code || code->start.load() != t3::Program::Start::Failed, label + ": no refused program is published");
                }
            }
        }
    }
}

// A run may still hold a program that was built again since, and be refused
// its start: the newer code stays published. Where the newer code gives way
// later, that program is published once more, until a run asks it for code.
NEURA_TEST(tier3, a_refused_program_leaves_newer_code_published) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "rebuilt-starts.nra"});
    auto options = machine_options();
    options.native_after = 1;
    nvm::TierCache cache(image, options);
    run_at(image, 2, &cache, {"3000"}, [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    });
    const auto reference = run_at(image, 0, nullptr, {"3000"}, [](nvm::RunLimits& limits) { limits.profile = false; });
    std::size_t newer = 0, ended = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto variant = static_cast<t3::Variant>(v);
            const auto* code = cache.native_code(*region, variant);
            if (!code || !code->replaces) continue;
            const auto failed = cache.statistics().native_failed;
            cache.withdraw_native(*code->replaces);
            check(cache.native_code(*region, variant) == code, "the newer code stays");
            check_equal(cache.statistics().native_failed, failed, "and nothing is counted as failed");
            ++newer;
            const auto* before = code->replaces;
            if (before->replaces || !before->starts_apart()) continue;
            before->start.store(t3::Program::Start::Failed);
            cache.withdraw_native(*code);
            check(cache.native_code(*region, variant) == before, "the program before it is published again");
            for (std::uint32_t e = 1; e < before->entry_code.size(); ++e) {
                if (before->lazy_entries[e].address.load()) continue;
                t3::EntryWork work;
                check(!before->entry(image, e, work).address && work.refused, "a run that asks it for code is told");
                cache.withdraw_native(*before);
                check(cache.native_code(*region, variant) == nullptr, "and nothing is published after it");
                check_equal(cache.statistics().native_failed, failed + 2, "each counts once");
                check(cache.compile_native(*region, variant) == nullptr, "nor built again");
                ++ended;
                break;
            }
        }
    }
    check(newer > 0, "a program that was built again");
    check(ended > 0, "a program whose code before it was refused, too");
    check_same(run_at(image, 2, &cache, {"3000"}, [](nvm::RunLimits& limits) { limits.profile = false; }), reference, "the run after them");
}

// In a cache that serves its second run a program is built again with its
// start. If that is refused, the build ends as one whose program is refused.
NEURA_TEST(tier3, a_rebuild_whose_start_is_refused_leaves_the_code_before_it) {
    if (!machine_code_runs() || !t3::passes_enabled() || nvm::tier_eager() || nvm::tier3_after() != 0) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "cold-call.nra"}, {}, false);
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {}, serial);
    struct Reset {
        ~Reset() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
    } reset;
    auto options = machine_options();
    options.region_after = 512;
    options.native_after = 1024;
    nvm::TierCache cache(image, options);
    for (int run = 0; run < 2; ++run) check_same(run_at(image, 2, &cache, {}, serial), reference, "a run");
    const auto rebuilds = [&] {
        std::uint64_t count = 0;
        for (const auto& [reason, times] : cache.statistics().native_rejections) {
            if (reason.starts_with("rebuild: ")) count += times;
        }
        return count;
    };
    std::size_t kept = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto variant = static_cast<t3::Variant>(v);
            const auto* code = cache.native_code(*region, variant);
            if (!code || !code->starts_apart()) continue;
            const auto failed = cache.statistics().native_failed;
            const auto counted = rebuilds();
            t3::set_function_entry_failure_for_testing(t3::EntryFailure::Every);
            const auto* after = cache.retire_call_exits(*region, variant, t3::LeftOut::Call);
            t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
            if (cache.statistics().native_failed == failed) continue; // It leaves out no calls.
            check(after == code && cache.native_code(*region, variant) == code, "the code before the rebuild");
            check_equal(cache.statistics().native_failed, failed + 1, "one build failed");
            check_equal(rebuilds(), counted + 1, "as a rebuild");
            cache.retire_call_exits(*region, variant, t3::LeftOut::Call);
            check_equal(cache.statistics().native_failed, failed + 1, "nobody tries again");
            check(cache.native_code(*region, variant) == code, "and the code is still the one before");
            ++kept;
        }
    }
    check(kept > 0, "a program whose rebuild was refused");
    check_same(run_at(image, 2, &cache, {}, serial), reference, "the run after it");
}

// Code built again for the calls it leaves out has its start made when a run
// enters it there, as a first build has: many programs never do.
NEURA_TEST(tier3, a_rebuild_for_rare_calls_in_the_first_run_leaves_its_start_for_later) {
    if (!machine_code_runs() || !t3::passes_enabled() || nvm::tier_eager() || nvm::tier3_after() != 0) return;
    using Start = t3::Program::Start;
    const auto image = build_program({backend_dir(environment) / "tier3" / "cold-call.nra"}, {}, false);
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {}, serial);
    auto options = machine_options();
    options.region_after = 512;
    options.native_after = 1024;
    nvm::TierCache cache(image, options);
    check_same(run_at(image, 2, &cache, {}, serial), reference, "the first run");
    std::size_t rebuilt = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto variant = static_cast<t3::Variant>(v);
            const auto* code = cache.native_code(*region, variant);
            if (!code || !code->starts_apart()) continue;
            const auto* after = cache.retire_call_exits(*region, variant, t3::LeftOut::Call);
            if (after == code) continue; // It leaves out no calls.
            check(after->start.load() == Start::Waits, "the start of the new code is not made yet");
            ++rebuilt;
        }
    }
    check(rebuilt > 0, "a program was built again");
    check_same(run_at(image, 2, &cache, {}, serial), reference, "the run after it");
}

// Every way in which a start is asked for, with every way in which that ends:
// what is published then, how often it was tried and counted, and that nobody
// tries again.
NEURA_TEST(tier3, a_start_ends_in_one_way_however_it_is_asked_for) {
    if (!machine_code_runs() || !t3::passes_enabled() || nvm::tier_eager() || nvm::tier3_after() != 0) return;
    using Start = t3::Program::Start;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-floats.nra"});
    const auto reference = run_at(image, 0, nullptr, {"40"}, serial);
    struct Reset {
        ~Reset() {
            t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
            t3::throw_in_entry_builds_for_testing(t3::EntryBuild::None);
            jit::set_load_failure_for_testing(false);
        }
    } reset;
    struct End {
        const char* label;
        t3::EntryFailure failure = t3::EntryFailure::None;
        bool made = false, mapping = false, full = false;
    };
    // Entered: by a run. Asked: by another entry that the generator refused.
    // Later: in a cache that serves a second run. Version: in the code
    // without preflights.
    enum class How { Entered, Asked, Later, Version };
    constexpr auto variant = t3::Variant::SparseFrames;
    // A function that comes from its start into a loop, so that the start has
    // a graph of its own.
    auto function = nvr::absent;
    {
        auto options = machine_options();
        options.native_after = 20000;
        nvm::TierCache cache(image, options);
        run_at(image, 2, &cache, {"40"}, serial);
        for (std::uint32_t f = 0; f < image.functions.size() && function == nvr::absent; ++f) {
            const auto* found = cache.program(f, std::uint64_t{1} << 40).region;
            if (!found || found->entries.size() < 3 || cache.native_code(*found, variant)) continue;
            const auto* code = cache.compile_native(*found, variant);
            t3::EntryWork work;
            if (code && code->starts_apart() && code->entry(image, 0, work).address && code->function_entry->ir.entries.size() == 1) function = f;
        }
        check(function != nvr::absent, "a function with a loop");
    }
    std::size_t rows = 0;
    for (const auto& end : {End{"its own graph", t3::EntryFailure::None, true}, End{"the whole graph", t3::EntryFailure::Code, true},
                            End{"refused", t3::EntryFailure::Every}, End{"thrown", t3::EntryFailure::Throws},
                            End{"thrown later", t3::EntryFailure::EveryThrows},
                            End{"no memory", t3::EntryFailure::None, false, true},
                            End{"no room", t3::EntryFailure::None, false, false, true}}) {
        for (const auto how : {How::Entered, How::Asked, How::Later, How::Version}) {
            const auto label = std::string(end.label) + (how == How::Entered ? ", entered" : how == How::Asked ? ", asked"
                                                         : how == How::Later ? ", in a later run" : ", without preflights");
            auto options = machine_options();
            options.native_after = 20000;
            // The stub that enters code has one page, and nothing has more.
            if (end.full) options.native_code_bytes = 4096;
            StartsMade starts;
            nvm::TierCache cache(image, options);
            cache.observe_compilation(&starts);
            check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label + ": first run");
            if (how == How::Later) check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label + ": second run");
            const auto* region = cache.program(function, std::uint64_t{1} << 40).region;
            check(region != nullptr && !cache.native_code(*region, variant), label + ": a program without native code");
            const auto fail = [&](bool on) {
                t3::set_function_entry_failure_for_testing(on ? end.failure : t3::EntryFailure::None);
                jit::set_load_failure_for_testing(on && end.mapping);
            };
            const auto tried = [&] {
                const std::lock_guard lock(starts.mutex);
                return starts.tried;
            };
            const auto before = tried();
            bool checked = false;
            const auto failed = cache.statistics().native_failed;
            const t3::Program* code = nullptr;
            const t3::Program* now = nullptr;
            if (how == How::Later) {
                // With the stub there, it is the start that fails.
                if (end.mapping) cache.compile_native(*region, t3::Variant::Standard);
                const auto others = tried();
                const auto checks = jit::native::allocations_verified_for_testing();
                fail(true);
                code = now = cache.compile_native(*region, variant);
                checked = jit::native::allocations_verified_for_testing() != checks;
                fail(false);
                check(cache.native_code(*region, variant) == now, label + ": what is published");
                check_equal(tried() - others, std::size_t{1}, label + ": tries");
            } else {
                code = cache.compile_native(*region, variant);
                check(code && code->start.load() == Start::Waits, label + ": the start waits");
                const auto checks = jit::native::allocations_verified_for_testing();
                fail(true);
                if (how == How::Version) {
                    const auto version = cache.checked_native(*region, variant, {});
                    fail(false);
                    check(version.ready, label + ": built");
                    now = version.code;
                    check(cache.native_code(*region, variant) == code && code->start.load() == Start::Waits,
                          label + ": the program itself is as it was");
                    const auto again = cache.checked_native(*region, variant, {});
                    check(again.ready && again.code == now, label + ": the same is found again");
                } else {
                    t3::EntryWork work;
                    if (how == How::Asked) {
                        // No graph of the entry's own serves it before.
                        code->osr_attempts = t3::Program::max_osr_attempts;
                        t3::throw_in_entry_builds_for_testing(t3::EntryBuild::Refused);
                    }
                    const std::uint32_t entry = how == How::Asked ? 1 : 0;
                    const auto found = code->entry(image, entry, work);
                    // Without memory for the start's own graph there is none
                    // for the larger one, which is then not built.
                    if (how == How::Entered) {
                        check_equal(code->generic_program != nullptr, end.failure == t3::EntryFailure::Code || end.failure == t3::EntryFailure::Every,
                                    label + ": the graph with every entry");
                    }
                    if (how == How::Asked) check_equal(t3::throw_in_entry_builds_for_testing(t3::EntryBuild::None), 1U, label + ": refused");
                    fail(false);
                    const auto& start = how == How::Asked ? *work.start : work;
                    check_equal(found.address != nullptr, how == How::Entered && end.made, label + ": code to enter");
                    check_equal(start.refused, !end.made, label + ": the run is told");
                    check_equal(start.bytes != 0, end.made, label + ": the size of the code");
                    check_equal(start.failure.empty(), end.made, label + ": the reason");
                    if (start.refused) cache.withdraw_native(*code);
                    now = cache.native_code(*region, variant);
                    check(now == (end.made || end.full ? code : nullptr), label + ": what is published");
                }
                check_equal(tried() - before, std::size_t{1}, label + ": tries");
                checked = jit::native::allocations_verified_for_testing() != checks;
            }
            // A full store keeps a program whose loops may have code; a build
            // for it, whether the first or for a version, ends without one.
            const bool stays = end.made || (end.full && (how == How::Entered || how == How::Asked));
            check_equal(now != nullptr, stays, label + ": a program");
            check_equal(cache.statistics().native_failed - failed, std::uint64_t{stays ? 0U : 1U}, label + ": counted as failed");
            if (now) check(now->start.load() == (end.made ? Start::Made : Start::Failed), label + ": the start");
            if (now) check_equal(now->wants_entry(0, 1), end.made, label + ": whether a run enters there");
            if (end.made) {
                const auto& start = *now->function_entry;
                check_equal(start.ir.entries.size() == 1, end.failure == t3::EntryFailure::None, label + ": which graph");
                check_equal(start.machine->size(), jit::native::generate(start.ir, false).code.bytes.size(), label + ": the code");
                check_equal(checked, t3::verify_enabled(), label + ": its register allocation is checked");
            }
            const auto tries = tried();
            cache.compile_native(*region, variant);
            t3::EntryWork again;
            if (now) now->entry(image, 0, again);
            check(again.bytes == 0 && tried() == tries, label + ": nobody tries again");
            check_same(run_at(image, 2, &cache, {"40"}, serial), reference, label + ": the run after it");
            ++rows;
        }
    }
    check_equal(rows, std::size_t{28}, "rows");
}

// An entry that only lacked memory says nothing about the program: its start
// still waits, and has its code when a run enters there.
NEURA_TEST(tier3, a_start_is_made_after_an_entry_lacked_memory) {
    if (!machine_code_runs() || !t3::passes_enabled() || nvm::tier_eager() || nvm::tier3_after() != 0) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-floats.nra"});
    auto options = machine_options();
    options.native_after = 20000;
    nvm::TierCache cache(image, options);
    run_at(image, 2, &cache, {"40"}, [](nvm::RunLimits& limits) { limits.profile = false; });
    std::size_t made = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, std::uint64_t{1} << 40).region;
        if (!region || region->entries.size() < 3) continue;
        const auto* code = cache.compile_native(*region, t3::Variant::SparseFrames);
        if (!code || !code->starts_apart()) continue;
        struct NoMemory {
            NoMemory() { jit::set_load_failure_for_testing(true); }
            ~NoMemory() { jit::set_load_failure_for_testing(false); }
        };
        t3::EntryWork work;
        {
            const NoMemory none;
            check(!code->entry(image, 1, work).address && !work.failure.empty(), "the entry has no code");
        }
        check(!work.start && !work.refused && code->start.load() == t3::Program::Start::Waits, "and the start is not asked");
        t3::EntryWork start;
        check(code->entry(image, 0, start).address != nullptr && !start.refused, "a run enters there and has its code");
        check(cache.native_code(*region, t3::Variant::SparseFrames) == code, "in the program that is published");
        ++made;
    }
    check(made > 0, "a program");
    // Nor do the entries that find the store full ask it.
    options.native_code_bytes = 4096;
    nvm::TierCache full(image, options);
    run_at(image, 2, &full, {"40"}, [](nvm::RunLimits& limits) { limits.profile = false; });
    std::size_t refused = 0;
    for (std::uint32_t f = 0; f < image.functions.size() && refused == 0; ++f) {
        const auto* region = full.program(f, std::uint64_t{1} << 40).region;
        if (!region || region->entries.size() < 3) continue;
        const auto* code = full.compile_native(*region, t3::Variant::SparseFrames);
        if (!code || !code->starts_apart()) continue;
        for (const std::uint32_t entry : {1U, 2U}) {
            t3::EntryWork work;
            check(!code->entry(image, entry, work).address, "a full store: the entry has no code");
            check_equal(work.failure, std::string(jit::no_code_room), "a full store: the reason");
            check(!work.start && !work.refused && code->start.load() == t3::Program::Start::Waits, "a full store: the start is not asked");
            ++refused;
        }
    }
    check_equal(refused, std::size_t{2}, "entries of a program in a full store");
}

// Published again after its start was refused, as what a later program
// replaced, a program gives way as soon as a run asks it for another entry.
NEURA_TEST(tier3, a_program_whose_start_was_refused_is_not_used_again) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "many-entries.nra"});
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {"40"}, serial);
    auto options = machine_options();
    options.native_after = 1;
    nvm::TierCache cache(image, options);
    check_same(run_at(image, 2, &cache, {"40"}, serial), reference, "first run");
    std::size_t withdrawn = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, 0).region;
        for (unsigned v = 0; region && v < t3::variant_count; ++v) {
            const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
            if (!code || !code->starts_apart()) continue;
            for (std::uint32_t e = 1; e < code->entry_code.size(); ++e) {
                if (code->lazy_entries[e].address.load()) continue;
                code->start.store(t3::Program::Start::Failed);
                t3::EntryWork work;
                check(code->entry(image, e, work).address == nullptr, "no other entry of it gets code");
                check(work.refused && work.bytes == 0, "and the run is told");
                ++withdrawn;
                break;
            }
        }
    }
    check(withdrawn > 0, "a program with an entry that no run had asked for");
    check_same(run_at(image, 2, &cache, {"40"}, serial), reference, "second run");
}

// In a cache that serves its second run the start is made with the program: no
// run waits for it in the middle of its work.
NEURA_TEST(tier3, a_cache_with_more_than_one_run_makes_a_start_with_its_program) {
    if (!machine_code_runs() || !t3::passes_enabled() || nvm::tier_eager() || nvm::tier3_after() != 0) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "function-starts.nra"});
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const auto reference = run_at(image, 0, nullptr, {"3000"}, serial);
    const auto waiting = [&](bool second, bool refused = false) {
        struct Refusal {
            ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
        } refusal;
        auto options = machine_options();
        options.native_after = 50;
        nvm::TierCache cache(image, options);
        if (second) run_at(image, 2, &cache, {"0"}, serial);
        check_equal(cache.statistics().native_programs, std::uint64_t{0}, "nothing is native before");
        if (refused) t3::set_function_entry_failure_for_testing(t3::EntryFailure::Every);
        check_same(run_at(image, 2, &cache, {"3000"}, serial), reference, "the run that makes the programs");
        std::size_t waits = 0, made = 0;
        std::uint64_t bytes = 0;
        std::map<std::string, std::uint64_t> removed;
        const auto count = [&removed](const t3::Function& graph) {
            for (const char* pass : {"gvn.", "elim."}) {
                for (const char* kind : {"nil", "lookup", "kind", "init", "bounds", "global"}) {
                    const auto found = graph.pass_counts.find(std::string(pass) + kind);
                    if (found != graph.pass_counts.end() && found->second != 0) removed[kind] += found->second;
                }
            }
        };
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            for (unsigned v = 0; region && v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code) continue;
                count(code->ir);
                if (code->generic_program) count(code->generic_program->ir);
                if (!code->starts_apart()) {
                    bytes += code->machine->size();
                    continue;
                }
                check(code->start.load() != t3::Program::Start::Failed, "a refused start refuses the build");
                ++(code->start.load() == t3::Program::Start::Waits ? waits : made);
                if (!code->function_entry) continue;
                bytes += code->function_entry->machine->size();
                if (code->function_entry->ir.entries.size() == 1) count(code->function_entry->ir);
            }
        }
        check(refused ? made == 0 : made > 0, "starts are made");
        const auto statistics = cache.statistics();
        check(removed == statistics.native_heap_checks, "the statistics count the passes of the starts");
        check(statistics.native_bytes >= bytes, "and their code");
        check(!refused || statistics.native_failed > 0, "and the programs that were refused");
        return waits;
    };
    check(waiting(false) > 0, "in a first run a start waits for its call");
    check_equal(waiting(true), std::size_t{0}, "in a second run none does");
    waiting(true, true);
}

// All machine code of a cache maps no more than its limit. What has none runs
// in the tiers below with the same results, steps and traps, the statistics
// say why, and nothing is compiled any more once some code did not fit.
NEURA_TEST(tier3, the_machine_code_of_a_cache_stays_within_its_limit) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto serial = [](nvm::RunLimits& limits) {
        limits.profile = false;
        limits.jit = neura::jit::Mode::On;
    };
    const std::string reason(neura::jit::no_code_room);
    std::uint64_t rebuilds = 0, nests = 0;
    // The second one replaces the code of an entry by better code later on.
    // The fourth has the code of regions, and no native programs. The last one
    // is a nest of loops that gets code for its outermost loop.
    struct Sample {
        const char* file;
        std::vector<std::string> arguments;
        bool traps;
        std::uint32_t after;
        bool regions = false, nest = false;
    };
    for (const auto& sample : {Sample{"many-entries.nra", {"40"}, false, 1},
                               Sample{"osr-deferred.nra", {"2000"}, false, 100},
                               Sample{"osr-preheader.nra", {"late"}, true, 1},
                               Sample{"many-entries.nra", {"40"}, false, 1, true},
                               Sample{"osr-nest.nra", {"few", "60000"}, false, 1000, false, true}}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / sample.file});
        const auto reference = run_at(image, 0, nullptr, sample.arguments, serial);
        check_equal(reference.result.completed, !sample.traps, std::string(sample.file) + " ends as meant");
        const auto refused_entry = "an entry: " + reason;
        struct Held { std::uint64_t mapped, refused, entries, rebuilds; };
        const auto held = [&](std::uint64_t limit, bool replacements = true) {
            auto options = machine_options();
            if (!replacements) options.waiting_graph_instructions = 0;
            options.native_code_bytes = limit;
            options.native_after = sample.after;
            if (sample.nest) options.region_after = sample.after;
            if (sample.regions) {
                options.tier3 = nvm::TierOptions::Tier3::Off;
                options.programs = nvm::TierOptions::Programs::Off;
            }
            nvm::TierCache cache(image, options);
            // The runs are serial, so whatever ends once no more code may be
            // made began before, but for a compilation that should not be.
            struct Late final : nvm::CompileObserver {
                explicit Late(const nvm::TierCache& cache) : cache(cache) {}
                void compilation(const nvm::CompileEvent& event) noexcept override {
                    if (event.kind == "nest" && event.outcome == "published") ++nests;
                    if (event.kind == "initial" && event.outcome == "published") {
                        published.push_back(event);
                    }
                    if (event.kind == "lock_wait" || !cache.code_room().closed()) return;
                    if (closed && event.start > *closed) ++compilations;
                    if (!closed) closed = event.end;
                }
                const nvm::TierCache& cache;
                std::optional<std::chrono::steady_clock::time_point> closed;
                std::uint64_t compilations = 0, nests = 0;
                std::vector<nvm::CompileEvent> published;
            } late(cache);
            cache.observe_compilation(&late);
            const auto label = std::string(sample.file) + ", limit " + std::to_string(limit);
            for (int run = 0; run < 3; ++run) {
                check_same(run_at(image, 2, &cache, sample.arguments, serial), reference, label);
                if (!sample.nest) continue;
                // As if the nest had run for long.
                for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
                    const auto* program = cache.program(function, 0).region;
                    for (unsigned v = 0; program && v < t3::variant_count; ++v) {
                        const auto* code = cache.native_code(*program, static_cast<t3::Variant>(v));
                        if (!code || !code->lazy_entries) continue;
                        for (const auto outermost : code->nest_of) {
                            if (outermost != t3::Program::index_none) code->lazy_entries[outermost].nest_ran.store(code->nest_steps);
                        }
                        // A run that comes to one of its loops later asks too.
                        for (std::uint32_t e = 0; run == 2 && e < code->nest_of.size(); ++e) {
                            t3::EntryWork work;
                            if (code->in_nest(e)) code->entry(image, e, work);
                        }
                    }
                }
            }
            nests += late.nests;
            check_equal(late.compilations, std::uint64_t{0}, label + ": nothing is compiled once the limit is reached");
            const auto mapped = cache.code_room().held();
            check(mapped <= limit, label + ": within the limit");
            const auto statistics = cache.statistics();
            check(statistics.native_bytes + statistics.jit_bytes <= mapped, label + ": all the code is counted");
            std::uint64_t refused = 0;
            for (const auto& [why, count] : statistics.native_rejections) {
                if (why.ends_with(reason)) refused += count;
            }
            for (const auto& [why, count] : statistics.jit_failures) {
                if (why == reason) refused += count;
            }
            if (refused != 0) check(cache.code_room().closed(), label + ": only a closed cache refuses");
            if (refused != 0) check(nvm::describe(statistics).find(reason) != std::string::npos, label + ": in the statistics' text");
            // A program that waits for its callees is built again for them.
            // Where there is no room for that, it keeps the code it has.
            for (const auto& event : late.published) {
                const auto* program = cache.program(event.function, 0).region;
                if (!program || program->program_id != event.program) continue;
                check(cache.native_code(*program, static_cast<t3::Variant>(event.variant)) != nullptr,
                      label + ": published code stays published");
            }
            const auto count = [&](const std::string& why) {
                const auto found = statistics.native_rejections.find(why);
                return found == statistics.native_rejections.end() ? 0 : found->second;
            };
            return Held{mapped, refused, count(refused_entry), count("rebuild: " + reason)};
        };
        const auto whole = held(std::uint64_t{1} << 30);
        check(whole.mapped != 0 && whole.refused == 0, std::string(sample.file) + ": everything fits a large limit");
        if (sample.nest) {
            check(nests != 0, "a nest whose outermost loop has its code");
        } else if (sample.after != 1) {
            check(held(std::uint64_t{1} << 30, false).mapped < whole.mapped, "the better code of an entry counts too");
        }
        check_equal(held(whole.mapped).mapped, whole.mapped, std::string(sample.file) + ": and one of its size");
        check(held(whole.mapped - 1).mapped < whole.mapped, std::string(sample.file) + ": one byte less is too little");
        check(held(0).refused != 0, std::string(sample.file) + ": a refusal is reported");
        check_equal(held(0).mapped, std::uint64_t{0}, std::string(sample.file) + ": no room, no code");
        std::uint64_t entries = 0;
        const auto step = std::max<std::uint64_t>(whole.mapped / 16, 4096);
        for (auto limit = step; limit < whole.mapped; limit += step) {
            const auto some = held(limit);
            entries += some.entries;
            rebuilds += some.rebuilds;
        }
        check(sample.regions || sample.nest || entries != 0, std::string(sample.file) + ": a program whose later entries have no code");
    }
    check(rebuilds != 0, "a program that is not built again");
}

// Threads that take room at once never hold more than the limit, one that
// asks for too much takes nothing from another, and code gives back its
// share when it goes.
NEURA_TEST(tier3, threads_share_the_room_for_machine_code) {
    if (!machine_code_runs()) return;
    for (int round = 0; round < 20; ++round) {
        neura::jit::CodeRoom room(700'003);
        std::atomic<std::uint64_t> taken = 0;
        std::atomic<int> ready = 0;
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&] {
                // All start together: alone, one could take it all.
                ++ready;
                while (ready.load() != 4) std::this_thread::yield();
                std::uint64_t mine = 0;
                while (room.take(7)) mine += 7;
                taken += mine;
            });
        }
        for (auto& thread : threads) thread.join();
        check_equal(taken.load(), std::uint64_t{700'000}, "all that fits is taken, and no more");
        check_equal(room.held(), std::uint64_t{700'000}, "and counted");
        check(room.closed() && !room.take(1), "a refusal closes the room");
    }
    const auto room = std::make_shared<neura::jit::CodeRoom>(std::uint64_t{1} << 20);
    const std::vector<std::uint8_t> code(5000, 0xc3);
    std::string failure;
    {
        const auto one = neura::jit::Program::load(code, failure, room);
        check(one != nullptr, "the code is loaded: " + failure);
        check(room->held() >= code.size(), "whole pages are counted");
    }
    check_equal(room->held(), std::uint64_t{0}, "and given back");
    check(neura::jit::Program::load(std::vector<std::uint8_t>(std::size_t{2} << 20, 0xc3), failure, room) == nullptr,
          "code over the limit is refused");
    check_equal(failure, std::string(neura::jit::no_code_room), "for that reason");
    check_equal(room->held(), std::uint64_t{0}, "and holds nothing");
}

// The graphs that wait hold no more than the cache's limit, give back what
// they held when they go, and an entry whose graph does not fit runs its
// generic code.
NEURA_TEST(tier3, graphs_that_wait_for_their_code_stay_within_the_limit) {
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-deferred.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, {"2000"}, serial);
    // What waits after three runs, and what the cache says it holds.
    std::size_t replaced = 0, left = 0;
    const auto waiting = [&](std::uint64_t limit, std::uint32_t after) {
        auto options = machine_options();
        options.native_after = after;
        options.waiting_graph_instructions = limit;
        nvm::TierCache cache(image, options);
        const std::string label = "limit " + std::to_string(limit) + ", after " + std::to_string(after);
        for (int run = 0; run < 3; ++run) check_same(run_at(image, 2, &cache, {"2000"}, serial), reference, label);
        std::vector<std::uint64_t> graphs;
        std::shared_ptr<t3::WaitingGraphs> held;
        std::vector<std::pair<const t3::Program*, std::uint32_t>> in_nests;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code || !code->lazy_entries) continue;
                held = code->waiting_graphs;
                for (std::size_t e = 0; e < code->entry_code.size(); ++e) {
                    const auto& slot = code->lazy_entries[e];
                    check_equal(slot.waiting.load(), slot.candidate != nullptr, label + ": only an entry with a graph waits");
                    if (slot.candidate) graphs.push_back(slot.candidate->ir.insts.size());
                    if (slot.candidate && code->in_nest(static_cast<std::uint32_t>(e))) in_nests.emplace_back(code, e);
                    if (slot.replacement.load()) ++replaced;
                }
            }
        }
        const auto sum = std::accumulate(graphs.begin(), graphs.end(), std::uint64_t{0});
        check(held != nullptr, label + ": native code with lazy entries");
        check(sum <= limit, label + ": within the limit");
        check_equal(held->held.load(), sum, label + ": what the waiting graphs hold");
        // An entry of a nest that gets its other code needs no better one.
        auto rest = sum;
        for (const auto& [code, e] : in_nests) {
            const auto size = code->lazy_entries[e].candidate->ir.insts.size();
            std::uint64_t bytes = 0;
            if (!code->leave_nest(image, e, bytes)) continue;
            ++left;
            rest -= size;
            check(!code->lazy_entries[e].candidate && !code->lazy_entries[e].waiting.load(), label + ": waits no more");
            check_equal(held->held.load(), rest, label + ": its graph is given back");
        }
        return graphs;
    };
    const auto all = waiting(std::uint64_t{1} << 15, 5000);
    check(!all.empty(), "a graph waits");
    check(left > 0, "a graph waits at a nest");
    const auto sum = std::accumulate(all.begin(), all.end(), std::uint64_t{0});
    check(waiting(sum - 1, 5000).size() < all.size(), "a graph over the limit is dropped");
    check(waiting(0, 5000).empty(), "no graph waits without room");
    replaced = 0;
    waiting(std::uint64_t{1} << 15, 100);
    check(replaced > 0, "a graph that got its code waits no more");
}

NEURA_TEST(tier3_osr, specialised_heap_preheaders_replay_and_back_off) {
    check(machine_code_runs() && t3::passes_enabled(), "this test requires the native Tier 3 passes");
    const auto image = build_program({backend_dir(environment) / "tier3" / "osr-preheader.nra"});
    auto options = machine_options();
    options.native_after = 7;
    options.native_inlining = false;
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const bool sparse = sparse_frames_run();
    const auto late = run_at(image, 0, nullptr, {"late"}, serial);
    const auto& trap = late.result.trap;
    check(!late.result.completed && trap.kind == nvm::TrapKind::IndexOutOfBounds, "tier 0 reaches the late read");
    check_equal(trap.detail, std::string("index 32 for length 32"), "the list fails after 32 valid reads");
    const auto& faulting = image.functions.at(trap.function).blocks.at(trap.block);
    check(std::ranges::any_of(faulting.exits, [](const auto& exit) {
        return exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::ReadElement;
    }), "the original trap site reads the list");

    struct Case {
        const char* mode;
        const char* output;
    };
    for (const auto& scenario : {Case{"pass", "32\n"}, {"late", nullptr}, {"backoff", "186\n"},
                                  {"recursive", "96\n"}, {"recursive-late", nullptr}}) {
        const std::string mode = scenario.mode;
        const auto expected = mode == "late" ? late : run_at(image, 0, nullptr, {mode}, serial);
        if (scenario.output) {
            check(expected.result.completed, mode + ": tier 0 completes");
            check_equal(expected.output, std::string(scenario.output), mode + ": checksum");
        } else {
            check(!expected.result.completed && expected.result.trap.kind == trap.kind &&
                  expected.result.trap.detail == trap.detail && expected.result.trap.function == trap.function &&
                  expected.result.trap.block == trap.block, mode + ": tier 0 traps at the original read");
        }

        nvm::TierCache cache(image, options);
        check_same(run_at(image, 2, &cache, {mode}, serial), expected, mode);
        const auto stats = cache.statistics();
        check(stats.native.osr_entries > 0 && stats.native.steps > 0 && stats.region_counts.program_steps > 0,
              mode + ": the Tier 2 interpreter handed the loop to specialised machine code");
        const auto* program = cache.program(trap.function, 0).region;
        check(program && program->entries.size() > 1 && program->entries.front().block == 0,
              mode + ": scan has both a function and a loop entry");
        const auto header = program->entries[1].block;
        check(header != 0 && header != trap.block, mode + ": the preflight has a separate loop header");
        if (!scenario.output || mode == "backoff") {
            check(stats.native.guards > 0 && stats.native_deopts.contains({trap.function, header}),
                  mode + ": a guard deoptimises at the original loop header");
        } else {
            check_equal(stats.native.guards, std::uint64_t{0}, mode + ": valid preflights hold");
        }
        if (mode == "late" && sparse) {
            const auto* code = cache.native_code(*program, t3::Variant::SparseFrames);
            check(code && !code->osr_programs.empty(), "the scan made a sparse OSR program");
            const auto has_sparse_preflight = [header](const auto& osr) {
                if (osr->ir.entries.front().block != header) return false;
                return std::ranges::any_of(osr->ir.states, [header](const auto& state) {
                    return state.block == header && state.loop_preflight &&
                           std::ranges::any_of(state.slots, [](const auto& slot) {
                               return slot.kind == t3::StateSlot::Kind::Dead;
                           });
                });
            };
            check(std::ranges::any_of(code->osr_programs, has_sparse_preflight),
                  "the failed OSR preflight omits a dead scalar at the original header");
        }
        if (mode == "backoff") {
            check_equal(stats.native.guards, std::uint64_t{3}, "three failed guards before replacement");
            check_equal(stats.native.loop_preflight_backoffs, std::uint64_t{1}, "the scan backs off once in the run");
        }
        if (mode.starts_with("recursive")) {
            // The first call goes through the dispatcher, which makes the
            // code of the start.
            const auto* code = cache.native_code(*program, sparse ? t3::Variant::SparseFrames : t3::Variant::Standard);
            check(code && code->start.load() == t3::Program::Start::Made && stats.native.entered > stats.native.osr_entries,
                  mode + ": the specialised caller reaches another native activation");
            if (mode == "recursive") {
                check(stats.native.helper_entries + stats.native.cell_entries > 0, mode + ": and that one the next directly");
            }
        }
        if (mode == "recursive-late") {
            const auto& callers = expected.result.trap.callers;
            check(!callers.empty() && callers.front().first == trap.function,
                  mode + ": the faulting scan has a caller in the same function");
        }
    }

    // The code of a loop calls a function whose start has code. Its own
    // function is never entered at the start, so the call is the loop's.
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    const auto named = std::ranges::find_if(names->functions, [](const auto& name) { return name.ends_with("scan_then_call"); });
    check(named != names->functions.end(), "one of them is the caller");
    const auto caller = static_cast<std::uint32_t>(named - names->functions.begin());
    for (const std::string mode : {"caller", "caller-late"}) {
        const auto expected = run_at(image, 0, nullptr, {mode}, serial);
        check_equal(expected.result.completed, mode == "caller", mode + ": tier 0 completes, or traps in the last call");
        nvm::TierCache cache(image, options);
        check_same(run_at(image, 2, &cache, {mode}, serial), expected, mode);
        const auto* program = cache.program(caller, 0).region;
        check(program != nullptr, mode + ": the caller has a program");
        const auto* code = cache.native_code(*program, sparse ? t3::Variant::SparseFrames : t3::Variant::Standard);
        check(code && code->start.load() == t3::Program::Start::Waits && !code->osr_programs.empty(),
              mode + ": it was entered in its loop, in specialised code, and not at its start");
        const auto counts = cache.statistics().native;
        check_equal(counts.helper_entries + counts.cell_entries, std::uint64_t{1}, mode + ": and that code calls the other directly");
        if (mode == "caller-late") {
            const auto& callers = expected.result.trap.callers;
            check(!callers.empty() && callers.front().first == caller, mode + ": the faulting scan has that caller");
        }
    }

    // A check after the loop is reachable from its OSR entry but cannot
    // produce a preflight there. The generic entry replays the original trap.
    const auto after_loop = run_at(image, 0, nullptr, {"after-loop"}, serial);
    check(!after_loop.result.completed && after_loop.result.trap.kind == nvm::TrapKind::IndexOutOfBounds,
          "the reference faults on the read after the loop");
    nvm::TierCache fallback_cache(image, options);
    check_same(run_at(image, 2, &fallback_cache, {"after-loop"}, serial), after_loop, "generic OSR fallback");
    const auto* region = fallback_cache.program(after_loop.result.trap.function, 0).region;
    check(region != nullptr, "the looping function has a Tier 2 program");
    const auto header = std::ranges::find_if(region->entries, &nvm::tier2::Region::Entry::loop_header);
    check(header != region->entries.end() && header != region->entries.begin(), "the loop has a nonzero OSR entry");
    const auto index = static_cast<std::uint32_t>(header - region->entries.begin());
    const auto* parent = fallback_cache.native_code(*region, sparse ? t3::Variant::SparseFrames : t3::Variant::Standard);
    check(parent && parent->osr_attempts == 1 && parent->osr_programs.empty(), "the child was tried and refused");
    check(parent->generic_program != nullptr, "the entry made the graph with every entry");
    t3::EntryWork work;
    const auto fallback = parent->entry(image, index, work);
    check(fallback.program == &parent->generic(image) && fallback.address && fallback.index == index && !fallback.osr &&
              work.bytes == 0 && work.failure.empty(),
          "the loop used its cached generic entry");
    check_equal(fallback_cache.statistics().native_osr_programs, std::uint64_t{0}, "the refusal published no OSR code");

    // The induction index is in range. A second load takes its index from
    // the first load and faults only on the final iteration.
    const auto indirect = run_at(image, 0, nullptr, {"indirect"}, serial);
    const auto& body_trap = indirect.result.trap;
    check(!indirect.result.completed && body_trap.kind == nvm::TrapKind::IndexOutOfBounds &&
              body_trap.detail == trap.detail && body_trap.function != trap.function,
          "tier 0 reaches the out-of-bounds indirect read");
    nvm::TierCache indirect_cache(image, options);
    check_same(run_at(image, 2, &indirect_cache, {"indirect"}, serial), indirect, "OSR body fault");
    const auto indirect_stats = indirect_cache.statistics();
    check(indirect_stats.native.osr_entries > 0 && indirect_stats.native.guards == 0,
          "the indirect loop entered specialised code and passed its preflight");
    check_equal(indirect_stats.native.state_traps, std::uint64_t{1}, "the indirect heap check deoptimises once");
    check(indirect_stats.native_deopts.contains({body_trap.function, body_trap.block}),
          "the specialised body deoptimises at the indirect read");

    // An externally advanced execution exposes its full frames at the trap.
    const auto fault_frames = [&](std::uint8_t tier, nvm::TierCache* cache) {
        auto limits = limits_at(tier, cache);
        serial(limits);
        nvm::Execution execution(image, std::vector<std::string>{"indirect"}, limits);
        const auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::Trapped, "the indirect read faults before printing");
        check_same_trap(event.trap, body_trap, "inspectable OSR body fault");
        check_equal(execution.steps(), indirect.result.steps, "inspectable OSR body fault steps");
        return execution.tier3_frames();
    };
    nvm::TierCache inspected_cache(image, options);
    const auto reference_frames = fault_frames(0, nullptr);
    check(!reference_frames.empty() && reference_frames.back().function == body_trap.function,
          "the faulting activation remains inspectable");
    check_same_frames(fault_frames(2, &inspected_cache), reference_frames, "OSR body fault");
    const auto inspected = inspected_cache.statistics();
    check(inspected.native.osr_entries > 0 && inspected.native.guards == 0 &&
              inspected.native_deopts.contains({body_trap.function, body_trap.block}),
          "the inspected frames came from the specialised body fault");

    for (const auto& [mode, steps] : {std::pair{"late", late.result.steps},
                                     std::pair{"indirect", indirect.result.steps}}) {
        for (const auto limit : {steps - 1, steps, steps + 1}) {
            nvm::TierCache cache(image, options);
            compare(image, cache, std::string(mode) + " OSR fault at step limit " + std::to_string(limit), {mode},
                    [limit, &serial](nvm::RunLimits& limits) { serial(limits); limits.max_steps = limit; });
        }
    }
}

NEURA_TEST(tier3, the_statistics_line_reports_machine_code_entries_and_bytes) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    nvm::TierCache cache(image, machine_options());
    run_at(image, 2, &cache, {"calls", "4"}, {});
    const auto statistics = cache.statistics();
    const auto text = nvm::describe(statistics);
    const auto line_start = text.find("tier: native programs ");
    check(nvm::tier_ceiling() < 2 || line_start != std::string::npos, "the statistics have the native line");
    if (!machine_code_runs()) return;
    const auto line = text.substr(line_start, text.find('\n', line_start) - line_start);
    const auto bytes = "(" + std::to_string(statistics.native_bytes) + " bytes of code";
    check(statistics.native_bytes > 0 && line.find(bytes) != std::string::npos, "the line counts bytes: " + line);
    const auto entered = "entered " + std::to_string(statistics.native.entered) + ",";
    check(statistics.native.entered > 0 && line.find(entered) != std::string::npos, "the line counts entries: " + line);
    check(text.find("on the IR interpreter") == std::string::npos, "nothing ran on the IR interpreter");
    // With native code off, the IR interpreter runs the programs and the
    // statistics say why.
    nvm::TierCache off(image, machine_options());
    const auto plain = run_at(image, 0, nullptr, {"calls", "4"}, {});
    const auto interpreted =
        run_at(image, 2, &off, {"calls", "4"}, [](nvm::RunLimits& limits) { limits.jit = jit::Mode::Off; });
    check_same(interpreted, plain, "calls with --jit=off");
    const auto off_text = nvm::describe(off.statistics());
    check(off_text.find("tier: native programs on the IR interpreter: native code is off") != std::string::npos,
          "the statistics say why the IR interpreter ran");
    check(off.statistics().native.entered > 0, "the IR interpreter ran the native programs");
}

// The machine code of a function program's entry 0 takes the initialized
// flag of every slot but a parameter as 0, as a call leaves the callee's
// frame; run_native_program refuses entry 0 in a frame where one is set. The
// back edge of a loop is turned into an edge to block 0 (the compiler's
// block 0 is an empty block that no edge reaches), so the dispatcher arrives
// at block 0 with the loop's temporaries initialized.
NEURA_TEST(tier3, entry_zero_is_refused_where_a_slot_but_a_parameter_is_initialized) {
    if (!machine_code_runs()) return;
    const auto built = build_program({tier_program(environment, "entry-flags")});
    auto text = decompiler::disassemble(built);
    // The function with four int slots and two parameters: spin. Its loop
    // body ends in the block that assigns every slot and continues to the
    // loop head, block 1.
    const std::string header = " parameters 2 result 2 frame [ 2 2 2 2 ]";
    const auto function = text.find(header);
    check(function != std::string::npos, "the function spin is in the image");
    const std::string back_edge = "exit continue resume 1 assign [ 0 =";
    const auto edge = text.find(back_edge, function);
    check(edge != std::string::npos, "its loop body has the back edge");
    text.replace(edge, back_edge.size(), "exit continue resume 0 assign [ 0 =");
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    // The default thresholds: spin's program forms while a call of it runs in
    // the interpreter, which then arrives at block 0 again.
    nvm::TierOptions options;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    options.native_after = 1;
    const std::vector<std::string> arguments{"300"};
    nvm::TierCache cache(image, options);
    compare(image, cache, "entry 0 in a frame with initialized temporaries", arguments);
    const auto statistics = cache.statistics();
    check(statistics.native.entered > 0, "native programs were entered");
    // NEURA_TIER_EAGER=1 forms the programs at the first arrival, so that
    // every call of spin enters entry 0 in a fresh frame and the loop runs
    // in machine code: no run arrives at block 0 with initialized slots.
    if (std::getenv("NEURA_TIER_EAGER") == nullptr) {
        check(statistics.native.refused > 0, "entry 0 was refused in a frame with an initialized temporary");
    }
}

// The initialized flags that can reach each block of a function, one set of
// written slots for each way they differ, by the plainest iteration: every
// set goes through every exit again until nothing new arrives. None when more
// than the compiler's bound (Builder::analyse_flags) reach one block.
static std::optional<std::vector<std::set<std::set<std::uint32_t>>>> reaching_flags(const nvr::Image& image,
                                                                                     const nvr::Function& function) {
    using Kind = nvr::ExitKind;
    std::vector<std::set<std::set<std::uint32_t>>> reaching(function.blocks.size());
    std::set<std::uint32_t> parameters;
    for (std::uint32_t slot = 0; slot < function.parameter_count; ++slot) parameters.insert(slot);
    reaching.at(0).insert(parameters);
    for (bool more = true; more;) {
        more = false;
        for (std::size_t b = 0; b < function.blocks.size(); ++b) {
            const auto arrived = reaching[b];
            for (const auto& exit : function.blocks[b].exits) {
                if (exit.kind == Kind::Return || exit.kind == Kind::Trap || exit.kind == Kind::MessageTrap) continue;
                for (auto flags : arrived) {
                    for (const auto& assignment : exit.assignments) flags.insert(assignment.slot);
                    if ((exit.kind == Kind::Call || exit.kind == Kind::State) && exit.result_slot != nvr::absent) {
                        const auto more_results = exit.kind == Kind::Call ? image.functions[exit.target].more_results.size() : 0;
                        for (std::uint32_t word = 0; word <= more_results; ++word) flags.insert(exit.result_slot + word);
                    }
                    more |= reaching.at(exit.resume).insert(flags).second;
                    if (exit.kind == Kind::Host) more |= reaching.at(exit.error_resume).insert(flags).second;
                }
            }
            if (std::ranges::any_of(reaching, [](const auto& sets) { return sets.size() > 256; })) return std::nullopt;
        }
    }
    return reaching;
}

// The entry flags of function programs are what reaches the entry: no fact is
// claimed that a path breaks, and no flag that is one value on every path is
// left unknown, behind the failure exit of a host call too.
NEURA_TEST(tier3, entry_flags_are_those_that_reach_the_entry) {
    std::size_t known = 0;
    std::size_t shared = 0;
    std::size_t behind_failures = 0;
    for (const auto* name : {"program-calls", "program-helpers", "dead-flags", "entry-flags"}) {
        const auto image = build_program({tier_program(environment, name)});
        nvm::TierCache cache(image, machine_options());
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto& function = image.functions[f];
            const auto resolved = cache.program(f, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            const auto reaching = reaching_flags(image, function);
            if (!reaching) continue;
            // Slots a host or scheduler exit writes: its result, its error
            // and its assignments depend on how it ends.
            std::set<std::uint32_t> odd;
            std::set<std::uint32_t> failures;
            std::set<std::uint32_t> successes;
            for (const auto& block : function.blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind == nvr::ExitKind::Host) failures.insert(exit.error_resume);
                    successes.insert(exit.resume);
                    if (exit.kind != nvr::ExitKind::Host && exit.kind != nvr::ExitKind::Scheduler) continue;
                    odd.insert({exit.result_slot, exit.error_slot});
                    for (const auto& assignment : exit.assignments) odd.insert(assignment.slot);
                }
            }
            for (const auto& entry : resolved.region->entries) {
                const auto& sets = reaching->at(entry.block);
                if (sets.empty()) continue;
                const auto where = std::string(name) + ": function " + std::to_string(f) + " block " +
                                   std::to_string(entry.block) + " slot ";
                behind_failures += failures.contains(entry.block) && !successes.contains(entry.block) ? 1 : 0;
                std::map<std::uint32_t, std::uint32_t> first;
                for (std::uint32_t slot = 0; slot < entry.flags.size(); ++slot) {
                    const auto fact = entry.flags[slot];
                    const auto set = std::ranges::count_if(sets, [&](const auto& flags) { return flags.contains(slot); });
                    const bool constant = set == 0 || static_cast<std::size_t>(set) == sets.size();
                    if (odd.contains(slot)) {
                        check(fact == nvm::tier2::Region::flag_unknown, where + std::to_string(slot) + ": no fact");
                    } else if (constant) {
                        check_equal(fact, set == 0 ? 0U : 1U, where + std::to_string(slot));
                        ++known;
                    } else {
                        check(fact > 1 && fact != nvm::tier2::Region::flag_unknown, where + std::to_string(slot) + ": varies");
                        const auto [with, added] = first.try_emplace(fact, slot);
                        shared += added ? 0 : 1;
                        check(std::ranges::all_of(sets, [&](const auto& flags) {
                            return flags.contains(slot) == flags.contains(with->second);
                        }), where + std::to_string(slot) + " has the flag of slot " + std::to_string(with->second));
                    }
                }
            }
        }
    }
    check(known > 100 && shared > 0 && behind_failures > 0,
          "known " + std::to_string(known) + ", shared " + std::to_string(shared) + ", behind failures " +
              std::to_string(behind_failures));
}

// Two temporaries of a loop have equal flags at its head on every path. One
// is dead there, and a compact deoptimization can leave its flag clear after
// the loop wrote it; the other is visible to the host call before its next
// write. Their entry flags must not be one value.
NEURA_TEST(tier3, dead_and_live_slots_share_no_entry_flag) {
    const auto image = build_program({tier_program(environment, "dead-flags")});
    const std::vector<std::string> arguments{"60"};
    nvm::TierCache cache(image, machine_options());
    compare(image, cache, "a dead and a visible temporary", arguments);
    std::size_t separated = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        const t3::detail::FrameLiveness liveness(image, function);
        for (const auto& entry : resolved.region->entries) {
            bool dead_class = false;
            bool live_class = false;
            std::map<std::uint32_t, bool> classes;
            for (std::uint32_t slot = 0; slot < entry.flags.size(); ++slot) {
                const auto fact = entry.flags[slot];
                if (fact <= 1 || fact == nvm::tier2::Region::flag_unknown) continue;
                const bool dead = liveness.dead_scalar(entry.block, slot);
                (dead ? dead_class : live_class) = true;
                check_equal(classes.try_emplace(fact, dead).first->second, dead,
                            "slots that share a flag at function " + std::to_string(function) + " block " +
                                std::to_string(entry.block) + " are all dead or all live");
            }
            if (!dead_class || !live_class) continue;
            ++separated;
            // The verifier takes the facts as they are, and refuses one class.
            const auto built = t3::build(image, *resolved.region, true);
            check(built.program != nullptr, "the program builds and verifies: " + built.reason);
            auto merged = *resolved.region;
            for (auto& flag : merged.entries.at(static_cast<std::size_t>(&entry - resolved.region->entries.data())).flags) {
                if (flag > 1 && flag != nvm::tier2::Region::flag_unknown) flag = 2;
            }
            auto broken = built.program->ir;
            broken.region = &merged;
            const auto violations = t3::verify(image, broken);
            check(std::ranges::any_of(violations, [](const auto& text) {
                return text.starts_with("V3") && text.find("one initialized flag") != std::string::npos;
            }), "V3 refuses a flag that a dead and a live slot share");
        }
    }
    check(separated != 0, "the loop has a dead and a live class of flags at one entry");
}

NEURA_TEST(tier3, remainders_by_1_and_shifts_by_the_width_match_tier_0_with_an_operand_an_inlined_call_makes_constant) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "constant-operands.nra"});
    for (const auto* operation : {"remainder", "left", "right", "wide-left", "wide-right"}) {
        const std::vector<std::string> arguments{operation, "40"};
        const bool traps = std::string_view(operation) != "remainder";
        for (const bool profile : {true, false}) {
            nvm::TierCache cache(image, machine_options());
            const auto adjust = [&](nvm::RunLimits& limits) { limits.profile = profile; };
            const auto reference = run_at(image, 0, nullptr, arguments, adjust);
            check_equal(reference.result.completed, !traps, std::string(operation) + " at tier 0");
            for (int i = 0; i < 3; ++i) {
                check_same(run_at(image, 2, &cache, arguments, adjust), reference,
                           std::string(operation) + (profile ? " with" : " without") + " a profile, run " + std::to_string(i));
            }
            if (machine_code_runs()) check(cache.statistics().native.steps > 0, std::string(operation) + ": steps ran in machine code");
        }
    }
}

// Branches on some bits of a value, which one instruction tests.
NEURA_TEST(tier3, branches_on_bits_match_tier_0) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "bit-tests.nra"});
    const std::vector<std::string> arguments{"200"};
    const auto adjust = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto reference = run_at(image, 0, nullptr, arguments, adjust);
    nvm::TierCache cache(image, machine_options());
    for (int i = 0; i < 4; ++i) check_same(run_at(image, 2, &cache, arguments, adjust), reference, "run " + std::to_string(i));
    if (machine_code_runs()) {
        check(cache.statistics().native.steps > 0, "steps ran in machine code");
        check_equal(cache.statistics().native_failed, std::uint64_t{0}, "every program got its machine code");
    }
}

// One division for a quotient and a remainder: every order, sign and width,
// with a divisor of 0 and an overflow in the last round.
NEURA_TEST(tier3, a_quotient_and_a_remainder_from_one_division_match_tier_0) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "shared-divisions.nra"});
    constexpr const char* least = "-9223372036854775808";
    struct Case {
        const char* kind;
        std::vector<std::array<const char*, 2>> last;
    };
    for (const auto& c : {
             Case{"signed", {{"7", "100"}, {"-7", least}, {"0", "5"}, {"-1", least}, {"-1", "5"}}},
             Case{"signed-rest", {{"7", "100"}, {"-7", least}, {"0", "5"}, {"-1", least}, {"-1", "5"}}},
             Case{"narrow", {{"7", "100"}, {"0", "5"}, {"-1", "-2147483648"}, {"-1", "5"}}},
             Case{"narrow-rest", {{"7", "100"}, {"0", "5"}, {"-1", "-2147483648"}, {"-1", "5"}}},
             Case{"unsigned", {{"7", "-1"}, {"-1", "-2"}, {"0", "5"}}},
             Case{"unsigned-rest", {{"7", "-1"}, {"-1", "-2"}, {"0", "5"}}},
             Case{"digits", {{"0", least}, {"0", "1234567890123"}}},
         }) {
        for (const auto& [by, of] : c.last) {
            const std::vector<std::string> arguments{c.kind, "60", by, of};
            const auto label = std::string(c.kind) + " " + of + " by " + by;
            const auto adjust = [](nvm::RunLimits& limits) { limits.profile = false; };
            const auto reference = run_at(image, 0, nullptr, arguments, adjust);
            nvm::TierCache cache(image, machine_options());
            for (int i = 0; i < 4; ++i) {
                check_same(run_at(image, 2, &cache, arguments, adjust), reference, label + ", run " + std::to_string(i));
            }
            if (machine_code_runs()) check(cache.statistics().native.steps > 0, label + ": steps ran in machine code");
        }
    }
}

// The same in every width, with a store and a check between the two: the last
// round overflows, divides by 0, or does neither, and runs stop at steps all
// over the program, where the store has been made and the second operation has
// not.
NEURA_TEST(tier3, one_division_for_two_operations_keeps_what_lies_between_them_in_every_width) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "division-widths.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    std::uint64_t offset = 0;
    struct Case {
        const char* type;
        const char* least;
        bool is_signed;
    };
    for (const auto& c : {Case{"int8", "-128", true}, Case{"int16", "-32768", true}, Case{"int32", "-2147483648", true},
                          Case{"int64", "-9223372036854775808", true}, Case{"uint8", "255", false}, Case{"uint16", "65535", false},
                          Case{"uint32", "4294967295", false}, Case{"uint64", "9223372036854775807", false}}) {
        nvm::TierCache cache(image, machine_options());
        for (const auto& [of, by] : std::vector<std::pair<std::string, std::string>>{
                 {c.least, c.is_signed ? "-3" : "3"}, {c.least, c.is_signed ? "-1" : "1"}, {"5", "0"}}) {
            const std::vector<std::string> arguments{c.type, "60", of, by};
            const auto label = std::string(c.type) + " " + of + " by " + by;
            const auto reference = run_at(image, 0, nullptr, arguments, serial);
            const bool fails = by == "0" || (c.is_signed && by == "-1");
            check_equal(reference.result.completed, !fails, label + ": whether the last round fails");
            for (int i = 0; i < 2; ++i) check_same(run_at(image, 2, &cache, arguments, serial), reference, label);
            const auto last = reference.result.steps;
            // Two rounds are about 35 steps; each case starts at a step of its own.
            for (auto steps = last - 35 + offset++ % 7; steps <= last; steps += 7) {
                compare(image, cache, label + " with " + std::to_string(steps) + " steps", arguments,
                        [&](nvm::RunLimits& limits) {
                            serial(limits);
                            limits.max_steps = steps;
                        });
            }
        }
        if (machine_code_runs()) check(cache.statistics().native.steps > 0, std::string(c.type) + ": steps ran in machine code");
    }
}

// A slot can be dead at a call's block and live after the call: the call's
// own step writes it. The frame of a caller goes on after the call, so a
// deoptimization in the inlined callee may not omit it (the children of a
// state in prune_dead_frame_slots). A step limit deoptimizes at each
// checkpoint, and most of these runs return to the caller afterwards.
NEURA_TEST(tier3, a_slot_the_step_of_an_inlined_call_writes_is_kept_for_the_caller) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "call-assignments.nra"});
    const std::vector<std::string> arguments{"12"};
    for (const auto gc : {nvm::GCMode::Serial, nvm::GCMode::Concurrent}) {
        const auto label = std::string(gc == nvm::GCMode::Concurrent ? "concurrent" : "serial");
        const auto adjust = [&](nvm::RunLimits& limits) {
            limits.profile = false;
            limits.gc = gc;
        };
        nvm::TierCache cache(image, machine_options());
        for (int i = 0; i < 3; ++i) compare(image, cache, label, arguments, adjust);
        const auto whole = run_at(image, 0, nullptr, arguments, adjust).result;
        check(whole.completed, label + ": the program completes");
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; ++steps) {
            compare(image, cache, label + " with " + std::to_string(steps) + " steps", arguments,
                    [&](nvm::RunLimits& limits) {
                        adjust(limits);
                        limits.max_steps = steps;
                    });
        }
    }

    // The states themselves: some caller has such a slot, and each one names it.
    // Runs under the verifier keep full frames (Execution::allow_sparse_frames),
    // so the verifier sees states without the dead slots only here. It rejects
    // a state that omits such a slot.
    std::size_t written = 0;
    std::size_t rejected = 0;
    nvm::TierCache cache(image, machine_options());
    compare(image, cache, "formed", arguments, [](nvm::RunLimits& limits) { limits.profile = false; });
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        for (const auto variant : {t3::Variant::SparseFrames, t3::Variant::ConcurrentSparse}) {
            const auto* code = cache.native_code(*resolved.region, variant);
            const auto* start = start_graph(image, code);
            if (!start) continue;
            const auto& ir = start->ir;
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), "function " + std::to_string(function) + ": " + (violations.empty() ? "" : violations.front()));
            for (const auto& child : ir.states) {
                if (child.caller == t3::none) continue;
                const auto& caller = ir.states[child.caller];
                const t3::detail::FrameLiveness liveness(image, caller.function);
                const auto width = 1 + image.functions[child.function].more_results.size();
                for (std::uint32_t slot = 0; slot < caller.slots.size(); ++slot) {
                    const bool result = child.return_slot != nvr::absent && slot >= child.return_slot &&
                                        slot - child.return_slot < width;
                    if (result || !liveness.dead_scalar(caller.block, slot) || liveness.dead_scalar(child.return_block, slot)) {
                        continue;
                    }
                    ++written;
                    check(caller.slots[slot].kind != t3::StateSlot::Kind::Dead,
                          "function " + std::to_string(caller.function) + " keeps slot " + std::to_string(slot) +
                              " over the call in block " + std::to_string(caller.block));
                    if (rejected != 0) continue;
                    auto broken = ir;
                    broken.states[child.caller].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                    broken.states[child.caller].flags[slot] = {};
                    for (const auto& violation : t3::verify(image, broken)) {
                        if (violation.ends_with("omits a caller's scalar that is needed where its callee returns")) ++rejected;
                    }
                }
            }
        }
    }
    check(written != 0, "a caller has a slot that is dead at the call and live after it");
    check(rejected != 0, "the verifier rejects a state without such a slot");
}

// The verifier's rule for a slot that a caller omits, at every caller of every
// chain of states: with three frames each caller is asked about its own
// callee, every word of a callee's result counts as written by the return,
// and the slot after the last word does not.
NEURA_TEST(tier3, a_caller_in_a_chain_omits_only_what_its_own_callees_return_leaves_dead) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "call-chains.nra"});
    const std::vector<std::string> arguments{"12"};
    nvm::TierCache cache(image, machine_options());
    const auto adjust = [](nvm::RunLimits& limits) { limits.profile = false; };
    for (int i = 0; i < 3; ++i) compare(image, cache, "call-chains", arguments, adjust);
    const auto whole = run_at(image, 0, nullptr, arguments, adjust).result;
    check(whole.completed, "the program completes");
    for (std::uint64_t steps = 1; steps <= whole.steps + 1; ++steps) {
        compare(image, cache, "call-chains with " + std::to_string(steps) + " steps", arguments, [&](nvm::RunLimits& limits) {
            adjust(limits);
            limits.max_steps = steps;
        });
    }
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    const auto refuses = [&](const t3::Function& ir) {
        return std::ranges::any_of(t3::verify(image, ir), [](const std::string& violation) {
            return violation.ends_with("omits a caller's scalar that is needed where its callee returns");
        });
    };
    std::size_t outer = 0;  // slots needed in a caller whose callee has an inlined callee itself
    std::size_t later = 0;  // omitted slots of a result's second and later words
    std::size_t past = 0;   // needed slots right after a result
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        const auto* start = start_graph(image, code);
        if (!start) continue;
        const auto& ir = start->ir;
        const auto violations = t3::verify(image, ir);
        check(violations.empty(), "function " + std::to_string(function) + ": " + (violations.empty() ? "" : violations.front()));
        std::vector<bool> seen(ir.states.size());
        for (const auto& block : ir.blocks) {
            for (const auto id : block.insts) {
                bool innermost = true;
                for (auto s = ir.insts[id].state; s != t3::none && ir.states[s].caller != t3::none; s = ir.states[s].caller) {
                    const auto& child = ir.states[s];
                    const bool nested = !innermost;
                    innermost = false;
                    const auto width = static_cast<std::uint32_t>(1 + image.functions[child.function].more_results.size());
                    if (seen[s] || width == 1) continue;
                    seen[s] = true;
                    const auto& caller = ir.states[child.caller];
                    const t3::detail::FrameLiveness liveness(image, caller.function);
                    for (std::uint32_t slot = 0; slot < caller.slots.size(); ++slot) {
                        if (!liveness.dead_scalar(caller.block, slot)) continue;
                        const bool live = !liveness.dead_scalar(child.return_block, slot);
                        const bool result = slot >= child.return_slot && slot - child.return_slot < width;
                        const auto label = "state " + std::to_string(child.caller) + " of function " +
                                           std::to_string(function) + " without slot " + std::to_string(slot);
                        auto without = ir;
                        without.states[child.caller].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                        without.states[child.caller].flags[slot] = {};
                        check_equal(refuses(without), live && !result, label);
                        if (live && result && slot != child.return_slot) ++later;
                        if (!live || result) continue;
                        if (nested) ++outer;
                        if (slot < width) continue;
                        // The result moved to end right before the slot, in
                        // every state called from this one. The state no
                        // longer omits the words it had there, so that only
                        // the slot can be refused.
                        for (auto& state : without.states) {
                            if (state.caller == child.caller) state.return_slot = slot - width;
                        }
                        auto& words = without.states[child.caller].slots;
                        std::fill_n(words.begin() + child.return_slot, width, t3::StateSlot{});
                        check(refuses(without), label + ", which follows the result");
                        words[slot] = {};
                        check(!refuses(without), label + ", named after the result");
                        ++past;
                    }
                }
            }
        }
    }
    check(outer != 0, "a caller two calls out has a slot that only its own callee's return needs");
    check(later != 0, "a caller has a live second word of a result");
    check(past != 0, "a caller has a needed slot after a result");
}

// `image` with a poll at every host request: there something reads the frames.
nvr::Image with_polls(nvr::Image image) {
    for (auto& function : image.functions) {
        for (auto& block : function.blocks) {
            for (auto& exit : block.exits) exit.poll = exit.poll || exit.kind == nvr::ExitKind::Host;
        }
    }
    return image;
}

// The sparse code of a program that has run (resumed-slots.nra): a step that
// goes on after its exit omits a slot only where it is dead, and the verifier
// refuses the code when any other slot is left out.
void check_omitted_slots(const nvr::Image& image, nvm::TierCache& cache) {
    const auto refused = [&](const t3::Function& ir, std::string_view reason) {
        return std::ranges::any_of(t3::verify(image, ir),
                                   [&](const std::string& violation) { return violation.ends_with(reason); });
    };
    const auto scalar = [&](std::uint32_t function, std::uint32_t slot) {
        const auto kind = image.types[image.functions[function].frame_types[slot]].kind;
        return kind == nvr::TypeKind::Bool || kind == nvr::TypeKind::Unsigned || kind == nvr::TypeKind::Signed;
    };
    std::map<t3::Op, std::size_t> omitted;
    const auto polled = with_polls(image);
    std::size_t observed = 0;  // slots a call omits that a poll in its callee would show
    std::size_t live = 0;      // slots an unobserved step names that the run still reads
    std::size_t written_back = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        for (const auto variant : {t3::Variant::SparseFrames, t3::Variant::ConcurrentSparse}) {
            const auto* code = cache.native_code(*resolved.region, variant);
            const auto* start = start_graph(image, code);
            if (!start) continue;
            const auto& ir = start->ir;
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), "function " + std::to_string(function) + ": " + (violations.empty() ? "" : violations.front()));
            for (const auto& block : ir.blocks) {
                auto last = t3::none;
                for (const auto id : block.insts) {
                    const auto& in = ir.insts[id];
                    const auto before = last != t3::none && ir.insts[last].op == t3::Op::WriteBack ? last : t3::none;
                    last = id;
                    if (!t3::detail::resumes_after_exit(in)) continue;
                    const auto& exit = *ir.exits[in.aux];
                    const auto& state = ir.states[in.state];
                    const t3::detail::FrameLiveness liveness(image, state.function);
                    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot) {
                        const auto label = "slot " + std::to_string(slot) + " of function " + std::to_string(state.function) +
                                           " at block " + std::to_string(state.block);
                        if (state.slots[slot].kind == t3::StateSlot::Kind::Dead) {
                            check(!liveness.observed(exit) && liveness.dead_after(exit, slot), label + " is not needed");
                            ++omitted[in.op];
                            if (in.op == t3::Op::Call && t3::detail::FrameLiveness(polled, state.function).observed(exit)) {
                                ++observed;
                                check(std::ranges::any_of(t3::verify(polled, ir), [](const std::string& violation) {
                                          return violation.ends_with("omits a scalar needed at its frame continuation");
                                      }), label + " can be observed at a poll");
                            }
                            continue;
                        }
                        if (!scalar(state.function, slot)) continue;
                        const bool needed = !liveness.dead_after(exit, slot);
                        if (!liveness.observed(exit) && !needed) continue;
                        auto without = ir;
                        without.states[in.state].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                        without.states[in.state].flags[slot] = {};
                        if (liveness.observed(exit)) {
                            check(refused(without, "omits a scalar needed at its frame continuation"), label + " can be observed");
                        } else {
                            ++live;
                            check(refused(without, "omits a scalar needed after its exit"), label + " is live after the exit");
                        }
                        // The write-back before the step, with a state of its own.
                        if (before == t3::none || !liveness.dead_scalar(state.block, slot)) continue;
                        ++written_back;
                        auto apart = ir;
                        apart.states.push_back(without.states[in.state]);
                        apart.insts[before].state = static_cast<std::uint32_t>(apart.states.size() - 1);
                        check(refused(apart, "omits a scalar needed at its frame continuation"),
                              label + " is in the write-back's own state");
                        // The pruner keeps it there too, also when a deoptimization shares the state.
                        apart.states.back() = state;
                        t3::Inst leave;
                        leave.op = t3::Op::Deopt;
                        leave.state = apart.insts[before].state;
                        apart.blocks[&block - ir.blocks.data()].insts.push_back(static_cast<std::uint32_t>(apart.insts.size()));
                        apart.insts.push_back(leave);
                        t3::detail::prune_dead_frame_slots(image, apart);
                        check(apart.states.back().slots[slot].kind != t3::StateSlot::Kind::Dead,
                              label + " stays in the write-back's own state");
                    }
                }
            }
        }
    }
    for (const auto op : {t3::Op::Append, t3::Op::AllocObject, t3::Op::Call}) {
        check(omitted[op] != 0, "an op " + std::to_string(static_cast<int>(op)) + " omits a slot");
    }
    check(observed != 0, "a call omits a slot that only a poll in its callee would show");
    check(live != 0, "a step names a slot that only its continuation needs");
    check(written_back != 0, "a step has a write-back before it");
}

// An append, an allocation, a helper and a call write the frame from their
// state and go on after their exit. Such a state omits a scalar that is dead
// there too, unless something can read the frame before (its own host
// request, or a poll in a callee). The limits stop the runs behind those steps, where tier 1 reads
// the frame.
NEURA_TEST(tier3, steps_that_resume_after_their_exit_omit_only_what_is_dead_there) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "resumed-slots.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    nvm::TierCache cache(image, machine_options());
    for (int i = 0; i < 3; ++i) compare(image, cache, "resumed", {}, serial);
    const auto whole = run_at(image, 0, nullptr, {}, serial).result;
    check(whole.completed, "the program completes");
    for (const auto steps : limits_from(1, whole.steps + 1, 800)) {
        compare(image, cache, "resumed with " + std::to_string(steps) + " steps", {}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.max_steps = steps;
        });
    }
    for (const auto cells : limits_from(1, whole.peak_heap_cells + 2, 400)) {
        compare(image, cache, "resumed with " + std::to_string(cells) + " heap cells", {}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.max_heap_cells = cells;
        });
    }
    compare(image, cache, "resumed, concurrent", {}, [&](nvm::RunLimits& limits) {
        serial(limits);
        limits.gc = nvm::GCMode::Concurrent;
    });
    // At a host request a slot is dead when neither way on reads it: each
    // block but the one its own word goes to. The slot after a result can be
    // needed at the resume block.
    std::size_t kept = 0;
    std::size_t left_out = 0;
    std::size_t beside = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const t3::detail::FrameLiveness liveness(image, function);
        const auto& blocks = image.functions[function].blocks;
        for (std::uint32_t block = 0; block < blocks.size(); ++block) {
            for (const auto& exit : blocks[block].exits) {
                auto polled = exit;
                polled.poll = true;
                check(liveness.observed(polled), "a poll shows the frame");
                const auto next = exit.result_slot + 1;
                if (exit.result_slot != nvr::absent && exit.kind != nvr::ExitKind::Host &&
                    next < image.functions[function].frame_types.size() && !liveness.dead_scalar(exit.resume, next)) {
                    ++beside;
                    check(!liveness.dead_after(exit, next), "slot " + std::to_string(next) + " of function " +
                                                                std::to_string(function) + " is needed after the exit");
                }
                if (exit.kind != nvr::ExitKind::Host) continue;
                check(liveness.observed(exit), "a request's own state stays complete");
                for (std::uint32_t slot = 0; slot < image.functions[function].frame_types.size(); ++slot) {
                    if (std::ranges::any_of(exit.assignments, [&](const auto& a) { return a.slot == slot; })) continue;
                    const bool needed = (slot != exit.result_slot && !liveness.dead_scalar(exit.resume, slot)) ||
                                        (slot != exit.error_slot && !liveness.dead_scalar(exit.error_resume, slot));
                    const bool dead = liveness.dead_scalar(block, slot);
                    kept += needed ? 1 : 0;
                    left_out += dead ? 1 : 0;
                    check(!needed || !dead, "slot " + std::to_string(slot) + " of function " + std::to_string(function) +
                                                " is needed after the request");
                }
            }
        }
    }
    check(kept != 0 && left_out != 0, "a request needs some slots and not others");
    check(beside != 0, "the slot after a result is needed at a resume block");
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    check_omitted_slots(image, cache);
}

// Where neither way of a loop's last test is the next block, the way back into
// the loop is the conditional jump, for integer and float tests, also where a
// NaN decides, and the runs are the reference's.
NEURA_TEST(tier3, the_way_back_into_a_loop_is_the_conditional_jump) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "back-jumps.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    nvm::TierCache cache(image, machine_options());
    for (int i = 0; i < 3; ++i) compare(image, cache, "back jumps", {}, serial);
    const auto whole = run_at(image, 0, nullptr, {}, serial).result;
    check(whole.completed, "the program completes");
    for (std::uint64_t steps = 1; steps <= whole.steps + 1; steps += 97) {
        compare(image, cache, "back jumps with " + std::to_string(steps) + " steps", {}, [&](nvm::RunLimits& limits) {
            serial(limits);
            limits.max_steps = steps;
        });
    }
    if (!machine_code_runs() || !t3::passes_enabled()) return;
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    std::map<std::string, std::uint32_t> back;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        const auto* code = cache.native_code(*resolved.region, sparse_frames_run() ? t3::Variant::SparseFrames : t3::Variant::Standard);
        if (!code) continue;
        const auto* start = start_graph(image, code);
        const auto& ir = start ? start->ir : code->ir;
        const auto& name = names->functions[function];
        back[name.substr(name.rfind('.') + 1)] += jit::native::generate(ir, true).code.back_branches;
    }
    check(back["shrink"] != 0, "an integer test");
    check(back["halve"] != 0, "a float test");
}

// A loop up to a limit whose square does not fit, with a checked product that
// no turn computes there: the guard on the limit fails once for each loop and
// is left out, the guards on the length stay, and a product that does not fit
// fails where it did.
NEURA_TEST(tier3, a_limit_too_large_for_a_product_costs_a_loop_only_that_guard) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "product-limits.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    for (const std::vector<std::string>& arguments : std::vector<std::vector<std::string>>{
             {"30000", "100", "20"}, {"20000", "20000", "1"}, {"40000", "40000", "2"}, {"200", "200", "20"}}) {
        const auto what = "limit " + arguments[0] + ", product below " + arguments[1];
        const auto reference = run_at(image, 0, nullptr, arguments, serial);
        nvm::TierCache cache(image, machine_options());
        check_same(run_at(image, 2, &cache, arguments, serial), reference, what);
        const auto first = cache.statistics().native;
        if (machine_code_runs()) check(first.steps > 0, what + ": steps ran in machine code");
        check(first.guards <= 2, what + ": one failed guard for each loop, not " + std::to_string(first.guards));
        if (arguments[0] == "30000" && machine_code_runs() && t3::passes_enabled()) {
            check_equal(first.guards, std::uint64_t{2}, what + ": the guards on the limit failed");
        }
    }
}

// A graph that the interpreter enters at any of its loops omits dead slots as
// one with a single entry does: no loop carries a word that is written before
// it is read, whichever entry the run came in by. A slot that some way on
// reads stays in the state, and the verifier refuses the graph without it.
NEURA_TEST(tier3, a_graph_with_every_entry_omits_dead_slots) {
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    std::size_t omitted = 0;
    std::size_t needed = 0;
    for (const auto& [name, arguments] : std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"many-entries", {}}, {"osr-deferred", {"300"}}, {"generic-loops", {"300"}}, {"resumed-slots", {}}}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / (name + ".nra")});
        auto options = machine_options();
        // Entries run in this graph before one gets a graph of its own.
        options.native_after = 7;
        nvm::TierCache cache(image, options);
        for (int i = 0; i < 2; ++i) compare(image, cache, name, arguments, serial);
        const auto whole = run_at(image, 0, nullptr, arguments, serial).result;
        check(whole.completed, name + " completes");
        // Each limit ends a run at another place, from where tier 1 goes on
        // with the frame that native code left.
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; steps += whole.steps / 150 + 1) {
            nvm::TierCache fresh(image, options);
            compare(image, fresh, name + " with " + std::to_string(steps) + " steps", arguments, [&](nvm::RunLimits& limits) {
                serial(limits);
                limits.max_steps = steps;
            });
        }
        if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) continue;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto resolved = cache.program(function, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
            if (!code) continue;
            const auto& ir = code->generic(image).ir;
            if (ir.entries.size() < 2) continue;
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), name + ": " + (violations.empty() ? "" : violations.front()));
            std::size_t tried = 0;
            for (const auto& block : ir.blocks) {
                for (const auto id : block.insts) {
                    const auto& in = ir.insts[id];
                    if (in.state == t3::none || !t3::detail::precommit_deopt(in)) continue;
                    const auto& state = ir.states[in.state];
                    const t3::detail::FrameLiveness liveness(image, state.function);
                    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot) {
                        const bool dead = liveness.dead_scalar(state.block, slot);
                        if (state.slots[slot].kind == t3::StateSlot::Kind::Dead) {
                            ++omitted;
                            check(dead, name + ": slot " + std::to_string(slot) + " is not needed");
                            continue;
                        }
                        if (dead || state.slots[slot].kind != t3::StateSlot::Kind::Value || tried == 8) continue;
                        ++tried;
                        ++needed;
                        auto without = ir;
                        without.states[in.state].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                        without.states[in.state].flags[slot] = {};
                        check(!t3::verify(image, without).empty(), name + ": slot " + std::to_string(slot) + " is needed");
                    }
                }
            }
        }
    }
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    check(omitted != 0, "a graph with several entries omits a slot");
    check(needed != 0, "a graph with several entries names a slot that is read");
}

// The graph that serves the later entries of a program omits dead scalars as
// the code of its first entry does: no check names one, so an entry loads only
// slots that a way on from it reads, not the whole frame.
NEURA_TEST(tier3, the_graph_of_every_entry_loads_no_slot_that_nothing_reads) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "spent-slots.nra"});
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    const auto main = std::ranges::find(names->functions, "SpentSlots.main");
    check(main != names->functions.end(), "one of them is main");
    const auto own = static_cast<std::uint32_t>(main - names->functions.begin());
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    const auto whole = run_at(image, 0, nullptr, {"40"}, serial).result;
    const t3::detail::FrameLiveness liveness(image, own);

    // Beside the code of the first entry, and in the place of that code when it is refused.
    for (const auto failure : {t3::EntryFailure::None, t3::EntryFailure::Code}) {
        const bool alone = failure != t3::EntryFailure::None;
        const std::string label = alone ? "one graph: " : "beside the first entry: ";
        struct Refusal {
            explicit Refusal(t3::EntryFailure failure) { t3::set_function_entry_failure_for_testing(failure); }
            ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
        } refusal(failure);
        nvm::TierCache cache(image, machine_options());
        for (const auto* rounds : {"0", "1", "40", "300"}) {
            for (int i = 0; i < 3; ++i) compare(image, cache, label + rounds, {rounds}, serial);
        }
        for (const auto steps : limits_from(1, whole.steps + 1, 400)) {
            compare(image, cache, label + std::to_string(steps) + " steps", {"40"}, [&](nvm::RunLimits& limits) {
                serial(limits);
                limits.max_steps = steps;
            });
        }
        if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) continue;
        const auto resolved = cache.program(own, std::uint64_t{1} << 40);
        check(resolved.region != nullptr, label + "main has a program");
        const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        check(code != nullptr && code->starts_apart(), label + "main has code for its start");
        check_equal(start_graph(image, code) == nullptr, alone, label + "the graph main has");
        const auto& ir = code->generic(image).ir;
        check(ir.entries.size() > 6, label + "it serves the loops");
        const auto violations = t3::verify(image, ir);
        check(violations.empty(), label + (violations.empty() ? "" : violations.front()));

        // Only the states of checks: those of steps that go on after their
        // exit can need a slot that is dead at their block.
        std::set<std::uint32_t> other;
        std::set<std::uint32_t> checks;
        for (const auto& block : ir.blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir.insts[id];
                if (in.state != t3::none) (t3::detail::precommit_deopt(in) ? checks : other).insert(in.state);
            }
        }
        for (const auto& state : ir.states) other.insert(state.caller);
        std::size_t omitted = 0;
        std::size_t needed = 0;
        for (const auto s : checks) {
            const auto& state = ir.states[s];
            if (other.contains(s) || state.function != own) continue;
            for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot) {
                const auto kind = state.slots[slot].kind;
                omitted += kind == t3::StateSlot::Kind::Dead ? 1 : 0;
                if (kind != t3::StateSlot::Kind::Value) continue;
                ++needed;
                check(!liveness.dead_scalar(state.block, slot), label + "the state at block " + std::to_string(state.block) +
                                                                    " names slot " + std::to_string(slot) + " for nothing");
            }
        }
        check(omitted > 0 && needed > 0, label + "checks omit some slots and name others");

        std::size_t spent = 0;
        for (const auto& entry : ir.entries) {
            for (const auto id : ir.blocks[entry.ir_block].insts) {
                const auto& in = ir.insts[id];
                if (in.op != t3::Op::EntryLoad) continue;
                check(!liveness.dead_scalar(entry.block, static_cast<std::uint32_t>(in.imm)),
                      label + "the entry at block " + std::to_string(entry.block) + " loads slot " + std::to_string(in.imm) +
                          " for nothing");
            }
            for (std::uint32_t slot = 0; slot < image.functions[own].frame_types.size(); ++slot) {
                spent += liveness.dead_scalar(entry.block, slot) ? 1 : 0;
            }
        }
        check(spent > ir.entries.size(), label + "the entries have slots that nothing reads");
    }
}

// A caller suspended at an inlined call omits what neither the call's block
// nor the block its callee returns to reads, also when the callee goes on to
// a host request, which reads no frame. A poll in the callee reads them all:
// the liveness and the verifier both say so of the same image with one.
NEURA_TEST(tier3, a_caller_omits_dead_slots_unless_its_inlined_callee_can_show_them) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "shown-caller.nra"});
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    nvm::TierCache cache(image, machine_options());
    for (int i = 0; i < 3; ++i) compare(image, cache, "shown caller", {}, serial);
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    const auto polled = with_polls(image);
    std::size_t omitted = 0;
    std::size_t needed = 0;  // slots read after a callee that can make a request
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        for (const auto variant : {t3::Variant::SparseFrames, t3::Variant::ConcurrentSparse}) {
            const auto* code = cache.native_code(*resolved.region, variant);
            const auto* start = start_graph(image, code);
            if (!start) continue;
            const auto& ir = start->ir;
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), "function " + std::to_string(function) + ": " + (violations.empty() ? "" : violations.front()));
            bool here = false;
            for (const auto& state : ir.states) {
                if (state.caller == t3::none) continue;
                const auto& caller = ir.states[state.caller];
                const t3::detail::FrameLiveness liveness(image, caller.function);
                const t3::detail::FrameLiveness shown(polled, caller.function);
                check(!liveness.observed_in(state.function), "a request shows no frame");
                if (!shown.observed_in(state.function)) continue;
                for (std::uint32_t slot = 0; slot < caller.slots.size(); ++slot) {
                    if (caller.slots[slot].kind == t3::StateSlot::Kind::Dead) {
                        here = true;
                        ++omitted;
                        continue;
                    }
                    const auto kind = image.types[image.functions[caller.function].frame_types[slot]].kind;
                    if ((kind != nvr::TypeKind::Unsigned && kind != nvr::TypeKind::Signed) || slot == state.return_slot ||
                        liveness.dead_scalar(state.return_block, slot)) {
                        continue;
                    }
                    ++needed;
                    auto without = ir;
                    without.states[state.caller].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                    without.states[state.caller].flags[slot] = {};
                    check(std::ranges::any_of(t3::verify(image, without), [](const std::string& violation) {
                              return violation.ends_with("omits a caller's scalar that is needed where its callee returns");
                          }), "slot " + std::to_string(slot) + " of function " + std::to_string(caller.function) + " is needed after the call");
                }
            }
            if (!here) continue;
            check(std::ranges::any_of(t3::verify(polled, ir), [](const std::string& violation) {
                      return violation.ends_with("omits a caller's scalar that its callee can show");
                  }), "function " + std::to_string(function) + ": a poll in the callee shows the caller");
        }
    }
    check(omitted != 0, "the caller of a callee that makes a request omits a slot");
    check(needed != 0, "such a caller names a slot that is read after the call");
}

// A value may be spilled into its own frame slot while a later instruction
// shows the frame. A state that omits the slot says nothing of the value there,
// so the slot is no home for a value that is live at that instruction. No run's
// output depends on it, so the lowered code is asked.
NEURA_TEST(tier3, an_omitted_slot_is_no_home_of_a_live_value) {
    using LowerKind = jit::native::Kind;
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    std::size_t omitted = 0;
    for (const std::string file : {"append-runs.nra", "call-assignments.nra", "carried.nra", "resumed-slots.nra", "slices.nra"}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / file});
        auto options = machine_options();
        options.native_after = 20;
        nvm::TierCache cache(image, options);
        const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
        for (int i = 0; i < 2; ++i) run_at(image, 2, &cache, {"30", "7"}, serial);
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto resolved = cache.program(function, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
            if (!code) continue;
            const auto* start = start_graph(image, code);
            const auto& ir = start ? start->ir : code->ir;
            for (const auto& unit : jit::native::entry_units(ir)) {
                auto lowered = jit::native::lower(ir, unit);
                jit::native::undo_on_overflow(ir, lowered);
                const auto& fn = lowered.function;
                using Live = std::set<std::uint32_t>;
                std::vector<Live> live_in(fn.blocks.size());
                const auto walk = [&](std::uint32_t b, const auto& at) {
                    const auto& block = fn.blocks[b];
                    Live live;
                    for (const auto s : block.succs) {
                        live.insert(live_in[s].begin(), live_in[s].end());
                        const auto& preds = fn.blocks[s].preds;
                        const auto k = static_cast<std::size_t>(std::ranges::find(preds, b) - preds.begin());
                        for (const auto& phi : fn.blocks[s].phis) live.insert(phi.inputs.at(k).id);
                    }
                    for (auto i = block.insts.size(); i > 0; --i) {
                        const auto& inst = block.insts[i - 1];
                        const auto after = live;
                        for (const auto& def : inst.defs) live.erase(def.vreg.id);
                        for (const auto& use : inst.uses) live.insert(use.vreg.id);
                        for (const auto& use : inst.state_uses) live.insert(use.vreg.id);
                        at(inst, live);
                        at(inst, after);
                    }
                    for (const auto& phi : block.phis) live.erase(phi.def.id);
                    return live;
                };
                for (bool changed = true; changed;) {
                    changed = false;
                    for (auto b = static_cast<std::uint32_t>(fn.blocks.size()); b > 0; --b) {
                        auto live = walk(b - 1, [](const auto&, const Live&) {});
                        if (live == live_in[b - 1]) continue;
                        live_in[b - 1] = std::move(live);
                        changed = true;
                    }
                }
                for (std::uint32_t b = 0; b < fn.blocks.size(); ++b) {
                    walk(b, [&](const auto& inst, const Live& live) {
                        const auto& step = lowered.steps[inst.opcode];
                        const bool runs_reference = step.kind == LowerKind::Helper || step.kind == LowerKind::Call;
                        if (!runs_reference && step.kind != LowerKind::WriteBack && step.kind != LowerKind::AllocObject &&
                            step.kind != LowerKind::Append && step.kind != LowerKind::FastOp) {
                            return;
                        }
                        auto s = runs_reference ? ir.insts[step.inst].state : step.state;
                        if (s == t3::none) return;
                        while (ir.states[s].caller != t3::none) s = ir.states[s].caller;
                        const auto& slots = ir.states[s].slots;
                        omitted += std::ranges::count_if(slots, [](const auto& slot) { return slot.kind == t3::StateSlot::Kind::Dead; }) != 0;
                        for (const auto v : live) {
                            const auto home = fn.spill_home[v];
                            if (home < 0) continue;
                            check(slots.at(static_cast<std::size_t>(home)).kind != t3::StateSlot::Kind::Dead,
                                  file + ": slot " + std::to_string(home) + " is omitted and the home of a live value");
                        }
                    });
                }
            }
        }
    }
    check(omitted != 0, "an instruction that shows the frame omits a slot");
}

// A checked sum in a loop is made in place: its state no longer names the old
// sum, which the stub of the overflow computes from the wrapped one. The runs
// overflow by one, where the interpreter traps again only with the exact old
// sum. One of the sums is read again after the addition. A sum added to itself
// has nothing to undo it with and stays in its state.
NEURA_TEST(tier3, an_overflow_computes_the_sum_it_overwrote) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "overflow-undo.nra"});
    nvm::TierCache cache(image, machine_options());
    const std::vector<std::string> cases{"up32", "up64", "down32", "down64", "unsigned32", "crowded", "kept", "doubled"};
    for (const bool profile : {false, true}) {
        const auto adjust = [&](nvm::RunLimits& limits) { limits.profile = profile; };
        for (int i = 0; i < 3; ++i) compare(image, cache, "no overflow", {}, adjust);
        for (const auto& name : cases) {
            compare(image, cache, name, {name}, adjust);
            const auto ended = run_at(image, 2, &cache, {name}, adjust).result;
            check(!ended.completed, name + " overflows");
        }
    }
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    if (!machine_code_runs() || !t3::passes_enabled() || !sparse_frames_run()) return;
    std::map<std::string, std::size_t> undone;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto resolved = cache.program(function, std::uint64_t{1} << 40);
        if (!resolved.region) continue;
        const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        const auto* start = start_graph(image, code);
        if (!start) continue;
        const auto& ir = start->ir;
        for (const auto& unit : jit::native::entry_units(ir)) {
            auto lowered = jit::native::lower(ir, unit);
            jit::native::undo_on_overflow(ir, lowered);
            for (const auto& block : lowered.function.blocks) {
                for (const auto& inst : block.insts) {
                    const auto& step = lowered.steps[inst.opcode];
                    if (step.undone.empty()) continue;
                    const auto old = inst.uses.at(0).vreg.id;
                    check(std::ranges::none_of(inst.state_uses, [&](const auto& use) { return use.vreg.id == old; }),
                          "the state does not hold the old sum");
                    check(inst.uses.size() == 1 ? step.undo_with == t3::none
                                                : inst.uses[1].vreg.id != old &&
                                                      inst.state_uses.at(step.undo_with).vreg.id == inst.uses[1].vreg.id,
                          "the stub has the second operand");
                    const auto& name = names->functions[function];
                    ++undone[name.substr(name.rfind('.') + 1)];
                }
            }
        }
    }
    for (const auto* name : {"up32", "up64", "down32", "down64", "unsigned32", "crowded", "kept"}) {
        check(undone[name] != 0, std::string(name) + " adds in place");
    }
}

// A frame that native code pushed has old words in the slots it never wrote. A
// write-back that omits a dead slot leaves such a word there, and an entry that
// takes the slot as initialized keeps it. The frame must still enter native
// code: the results alone would not show that it runs outside.
NEURA_TEST(tier3, an_old_word_in_an_omitted_slot_does_not_keep_a_frame_out_of_native_code) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "stale-words.nra"});
    nvm::TierCache cache(image, machine_options());
    for (int i = 0; i < 2; ++i) {
        compare(image, cache, "old words", {}, [](nvm::RunLimits& limits) { limits.profile = false; });
    }
    if (!machine_code_runs()) return;
    const auto statistics = cache.statistics();
    check(statistics.native.entered > 0, "the program runs in machine code");
    check_equal(statistics.native.refused, std::uint64_t{0}, "refused entries");
}

// An entry checks the words of the slots it reads and no other. That is enough
// in a sparse frame, where a dead slot can hold a word too wide for it: no entry
// reads a slot that a write-back may omit at its block.
NEURA_TEST(tier3, no_program_entry_reads_a_slot_that_a_sparse_frame_may_omit) {
    std::size_t reads = 0, narrow = 0;
    for (const auto* name : {"call-chains", "copy-loops", "shown-caller", "stale-words", "nan-slots", "resumed-slots"}) {
        auto image = build_program({backend_dir(environment) / "tier3" / (std::string(name) + ".nra")});
        if (image.transferable_layouts) image = without_tasks(std::move(image));
        nvm::TierCache cache(image, machine_options());
        compare(image, cache, name, {}, [](nvm::RunLimits& limits) { limits.profile = false; });
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto resolved = cache.program(function, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            const auto& program = *resolved.region;
            const t3::detail::FrameLiveness liveness(image, function);
            for (const auto& entry : program.entries) {
                for (const auto slot : entry.reads) {
                    check(!liveness.dead_scalar(entry.block, slot),
                          std::string(name) + ": function " + std::to_string(function) + " reads the dead slot " +
                              std::to_string(slot) + " at block " + std::to_string(entry.block));
                    ++reads;
                }
                for (std::uint32_t slot = 0; slot < program.slot_widths.size(); ++slot) {
                    narrow += program.slot_widths[slot] < 64 && liveness.dead_scalar(entry.block, slot);
                }
            }
        }
    }
    if (!machine_code_runs()) return;
    check(reads > 0 && narrow > 0, "entries read slots, and others there are dead and narrow");
}

// A slot that holds a NaN of another form at an entry keeps it where frames are
// not sparse, also when it is dead there: the tier checks compare it at the
// division that ends the run. A slot that is read behind the entry keeps it in
// every run.
void check_nan_slots(const std::filesystem::path& source, nvm::TierShadowHooks* hooks) {
    const auto image = build_program({source});
    nvm::TierCache cache(image, machine_options());
    for (const auto* mode : {"read", "divide"}) {
        const auto expected = run_at(image, 0, nullptr, {mode}, {});
        check_equal(expected.result.completed, std::string_view(mode) == "read", std::string(mode) + " completes");
        const auto adjust = [&](nvm::RunLimits& limits) {
            limits.profile = false;
            limits.tier_shadow = hooks;
        };
        const auto reference = run_at(image, 0, nullptr, {mode}, [](nvm::RunLimits& limits) { limits.profile = false; });
        for (int i = 0; i < 2; ++i) check_same(run_at(image, 2, &cache, {mode}, adjust), reference, mode);
    }
    if (machine_code_runs()) check(cache.statistics().native.entered > 0, "the program runs in machine code");
}

NEURA_TEST(tier3, a_nan_in_a_dead_slot_is_kept_where_frames_are_not_sparse) {
    const auto source = backend_dir(environment) / "tier3" / "nan-slots.nra";
    check_nan_slots(source, nullptr);
    std::vector<std::string> reports;
    nvm::TierShadowHooks hooks;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = hooks.report;
    check_nan_slots(source, &hooks);
    check(reports.empty(), "the shadow saw no difference" + (reports.empty() ? "" : ": " + reports.front()));
}

NEURA_TEST(tier3_check, a_nan_in_a_dead_slot_is_kept_under_the_region_check) {
    check(nvm::tier_check_enabled(), "the suite runs with NEURA_TIER_CHECK=1");
    check_nan_slots(backend_dir(environment) / "tier3" / "nan-slots.nra", nullptr);
}

// The verifier over the sparse code a release build runs, which it otherwise
// never sees: with NEURA_TIER3_VERIFY=1 alone a run has full frames. A
// violation aborts the process. CTest entry backend-tier3-sparse-verify.
NEURA_TEST(tier3_sparse, the_verifier_accepts_sparse_code_and_refuses_an_omitted_slot) {
    check(t3::verify_enabled() && sparse_frames_run(),
          "NEURA_TIER3_VERIFY and NEURA_TIER3_TEST_SPARSE_FRAMES are set in a build with frame test hooks");
    const auto serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    for (const auto* name : {"call-chains", "copy-loops", "shown-caller", "stale-words", "resumed-slots"}) {
        auto image = build_program({backend_dir(environment) / "tier3" / (std::string(name) + ".nra")});
        if (image.transferable_layouts) image = without_tasks(std::move(image));
        nvm::TierCache cache(image, machine_options());
        for (int i = 0; i < 2; ++i) compare(image, cache, name, {}, serial);
        if (std::string_view(name) == "resumed-slots") check_omitted_slots(image, cache);
    }
}

// A fast operation's helper keeps no vector register, and both runs of this
// overwrite them all after it: NEURA_TIER3_VERIFY=1 and, in plain code, where
// more values stay in registers, NEURA_TIER3_TEST_WAITING. When the helper
// refuses, since a collection is due, the slow path reads the arguments again.
// (With sparse frames it also writes the frame's floats, which nothing reads
// before a later exit writes its own, so no result shows those.) CTest entries
// backend-tier3-sparse-verify and backend-tier3-waiting-registers.
void check_refused_operations(const Environment& environment) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "float-text.nra"});
    for (const auto* mode : {"joined", "crowded", "paths"}) {
        nvm::TierCache cache(image, machine_options());
        for (const std::uint64_t window : {0ULL, 1ULL, 7ULL, 40ULL, 300ULL}) {
            const auto label = std::string(mode) + " with a window of " + std::to_string(window);
            for (int i = 0; i < 2; ++i) {
                compare(image, cache, label, {mode}, [&](nvm::RunLimits& limits) {
                    limits.profile = false;
                    if (window != 0) limits.soft_heap_window = window;
                });
            }
        }
        if (machine_code_runs()) check(cache.statistics().native.steps > 0, std::string(mode) + " ran native code");
    }
}

NEURA_TEST(tier3_sparse, a_refused_fast_operation_keeps_its_float_arguments) {
    check(t3::verify_enabled() && sparse_frames_run(),
          "NEURA_TIER3_VERIFY and NEURA_TIER3_TEST_SPARSE_FRAMES are set in a build with frame test hooks");
    check_refused_operations(environment);
}

NEURA_TEST(tier3_waiting, a_refused_fast_operation_keeps_its_float_arguments) {
    check(std::getenv("NEURA_TIER3_TEST_WAITING") != nullptr && !t3::verify_enabled(),
          "NEURA_TIER3_TEST_WAITING is set, in a build with frame test hooks, and NEURA_TIER3_VERIFY is not");
    check_refused_operations(environment);
}

#if defined(__linux__)
// Runs `body` in a child process: its wait status, and what it wrote to
// standard error.
std::pair<int, std::string> run_in_child(const std::function<int()>& body) {
    std::array<int, 2> ends{};
    check(::pipe(ends.data()) == 0, "pipe");
    const auto pid = ::fork();
    if (pid == 0) {
        ::dup2(ends[1], STDERR_FILENO);
        ::close(ends[0]);
        ::close(ends[1]);
        int status = 1;
        try {
            status = body();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
        }
        ::_exit(status);
    }
    ::close(ends[1]);
    check(pid > 0, "fork");
    std::string output;
    std::array<char, 4096> buffer{};
    for (ssize_t count; (count = ::read(ends[0], buffer.data(), buffer.size())) > 0;) {
        output.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(ends[0]);
    int status = 0;
    check(::waitpid(pid, &status, 0) == pid, "the child ended");
    return {status, output};
}

// NEURA_TIER3_VERIFY aborts the process when a frame the dispatcher enters
// native code with has other initialized flags than the image analysis proved
// (tier3_check_flag_facts). Nothing else notices when that check is gone, so
// each child here runs a program with its facts as they are, falsifies some of
// them, and runs it again. CTest entry backend-tier3-flag-facts.
NEURA_TEST(tier3_flag_facts, a_frame_whose_flags_differ_from_the_proven_ones_aborts_the_run) {
    // In sparse frames the check passes over dead slots, and a slot whose flag
    // is known to be 0 is dead.
    check(t3::verify_enabled() && !sparse_frames_run(), "the suite runs with NEURA_TIER3_VERIFY=1 and full frames");
    if (!machine_code_runs()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "nan-slots.nra"});
    enum class Falsify : std::uint8_t { Nothing, Known, Equal };
    const auto run = [&](Falsify kind) {
        nvm::TierCache cache(image, machine_options());
        const auto once = [&] {
            const auto result = run_at(image, 2, &cache, {"read"}, [](nvm::RunLimits& limits) { limits.profile = false; });
            return result.result.completed;
        };
        if (!once() || !once() || cache.statistics().native.entered == 0) return 2;
        std::size_t falsified = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = cache.final_program(function);
            if (program == nullptr) continue;
            for (const auto& entry : program->entries) {
                const auto unset = std::ranges::find(entry.flags, 0U);
                const auto set = std::ranges::find(entry.flags, 1U);
                // Entry 0 has a check of its own (tier3_any_initialized).
                if (entry.block == 0 || unset == entry.flags.end() || set == entry.flags.end()) continue;
                // One slot said to be set that is not, or two slots said to
                // be equal that are not.
                const auto say = [](const std::uint32_t& fact, std::uint32_t value) {
                    const_cast<std::uint32_t&>(fact) = value;
                };
                if (kind == Falsify::Known) say(*unset, 1);
                if (kind == Falsify::Equal) {
                    say(*unset, nvm::tier2::Region::flag_unknown - 1);
                    say(*set, nvm::tier2::Region::flag_unknown - 1);
                }
                ++falsified;
            }
        }
        if (falsified == 0) return 3;
        std::fputs("falsified\n", stderr);
        return once() ? 0 : 4;
    };
    for (const auto kind : {Falsify::Nothing, Falsify::Known, Falsify::Equal}) {
        const auto label = "case " + std::to_string(static_cast<int>(kind));
        const auto [status, output] = run_in_child([&] { return run(kind); });
        check(output.starts_with("falsified\n"), label + ": the run with the proven facts completes: " + output);
        if (kind == Falsify::Nothing) {
            check(WIFEXITED(status) && WEXITSTATUS(status) == 0, label + ": the proven facts hold: " + output);
            continue;
        }
        check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, label + ": the run aborts: " + output);
        check(output.find("NEURA_TIER3_VERIFY: the frame at function") != std::string::npos &&
                  output.find("against the fact") != std::string::npos,
              label + ": the abort names the flag: " + output);
    }
}

// The same setting aborts the process when a frame is none of the
// combinations the analysis of unset reads found to arrive at the entry
// (tier3_check_arrivals). Each child runs a program with matches as they are,
// takes something from what the analysis found, and runs it again.
NEURA_TEST(tier3_flag_facts, a_frame_the_analysis_of_unset_reads_did_not_find_aborts_the_run) {
    check(t3::verify_enabled() && !sparse_frames_run(), "the suite runs with NEURA_TIER3_VERIFY=1 and full frames");
    if (!machine_code_runs()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "match-bindings.nra"});
    enum class Falsify : std::uint8_t { Nothing, Flag, Value, Arrival };
    const auto run = [&](Falsify kind) {
        nvm::TierCache cache(image, machine_options());
        const auto once = [&] {
            return run_at(image, 2, &cache, {}, [](nvm::RunLimits& limits) { limits.profile = false; }).result.completed;
        };
        if (!once() || !once() || cache.statistics().native.entered == 0) return 2;
        std::size_t falsified = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = cache.final_program(function);
            if (program == nullptr || program->tracked.empty()) continue;
            for (const auto& entry : program->entries) {
                auto& arrivals = const_cast<std::vector<std::vector<std::uint64_t>>&>(entry.arrivals);
                if (kind == Falsify::Arrival) arrivals.clear();
                for (auto& arrival : arrivals) {
                    for (std::size_t i = 0; i < program->tracked.size(); ++i) {
                        const bool flag = program->tracked[i].flag;
                        if (kind == Falsify::Flag && flag) arrival[i] ^= 1U;
                        // The value of an arm is a small number: 77 is none.
                        if (kind == Falsify::Value && !flag && arrival[i] != nvm::tier2::Region::no_value) arrival[i] = 77;
                    }
                }
                ++falsified;
            }
        }
        if (falsified == 0) return 3;
        std::fputs("falsified\n", stderr);
        return once() ? 0 : 4;
    };
    for (const auto kind : {Falsify::Nothing, Falsify::Flag, Falsify::Value, Falsify::Arrival}) {
        const auto label = "case " + std::to_string(static_cast<int>(kind));
        const auto [status, output] = run_in_child([&] { return run(kind); });
        check(output.starts_with("falsified\n"), label + ": the run with what the analysis found completes: " + output);
        if (kind == Falsify::Nothing) {
            check(WIFEXITED(status) && WEXITSTATUS(status) == 0, label + ": the frames are those it found: " + output);
            continue;
        }
        check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, label + ": the run aborts: " + output);
        check(output.find("NEURA_TIER3_VERIFY: the frame at function") != std::string::npos &&
                  output.find("the entry analysis found") != std::string::npos,
              label + ": the abort names the entry: " + output);
    }
}
#endif

} // namespace neura::testing
