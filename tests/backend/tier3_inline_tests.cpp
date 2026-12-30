// Tier 3 inlining (src/nvm/tier3_inline.cpp): calls, dispatch sites and
// closure calls inlined into native programs keep every observable of tier 0:
// traps inside inlined callees with their callers, every step and frame
// limit, function steps under --profile (whose variant inlines nothing), and
// a dispatch whose receivers change after compilation, whose class tests
// miss into the generic dispatch without a deoptimization. Materializing
// inlined frames builds the frames push_frame builds. The `tier3` suite
// (backend-tier3).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "lift/hints.hpp"
#include "nvm/compile_observer.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/tier3.hpp"
#include "nvr/names.hpp"
#include "util/stack_bounds.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <thread>

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;

// Lifts every block and forms every program at the first arrival; a function
// program becomes a native program at its
// `native_after`th checkpoint arrival, after its callees have programs and
// its dispatch sites have recorded tags.
nvm::TierOptions inline_options(std::uint32_t native_after = 3) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    // NEURA_TIER3 picks the back end (native: machine code); with it off, or
    // unset where there is no machine code (the default is then no tier 3),
    // the IR interpreter.
    const bool interpreted = nvm::tier3_environment() == nvm::TierOptions::Tier3::Off ||
                             (nvm::tier3_environment_implicit() && !jit::native::supported());
    options.tier3 = interpreted ? nvm::TierOptions::Tier3::Interp : nvm::TierOptions::Tier3::Environment;
    options.native_after = native_after;
    return options;
}

nvm::RunLimits limits_at(std::uint8_t tier, nvm::TierCache* cache = nullptr, bool profile = false) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.profile = profile;
    return limits;
}

bool programs_run() { return nvm::tier_ceiling() >= 2; }

// Whether the caches keep the thresholds the tests give: NEURA_TIER_EAGER=1
// and NEURA_TIER3_AFTER make every program native at its first checkpoints,
// before its callees have programs or its dispatch sites records, and the
// runs are then compared with tier 0 without inlining to look for.
bool thresholds_kept() { return !nvm::tier_eager() && nvm::tier3_after() == 0; }

void check_same(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
}

using Adjust = std::function<void(nvm::RunLimits&)>;

void compare_with_tier_0(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
                         const std::vector<std::string>& arguments, const Adjust& adjust = {}) {
    auto reference_limits = limits_at(0);
    if (adjust) adjust(reference_limits);
    const auto reference = run_captured(image, reference_limits, std::nullopt, arguments);
    auto native_limits = limits_at(2, &cache);
    if (adjust) adjust(native_limits);
    check_same(run_captured(image, native_limits, std::nullopt, arguments), reference, label);
}

nvr::Image inline_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "inline.nra"});
}

// The function of the image whose source name ends in `.name` (or is it).
std::uint32_t function_named(const nvr::Image& image, const std::string& name) {
    const auto names = nvr::decode_names(image);
    if (names) {
        for (std::uint32_t f = 0; f < names->functions.size(); ++f) {
            const auto& full = names->functions[f];
            if (full == name || (full.size() > name.size() && full.ends_with("." + name))) return f;
        }
    }
    check(false, "the image names a function " + name);
    return 0;
}

// The standard native program of `function` in `cache`, sparse or full.
const t3::Function* native_ir(nvm::TierCache& cache, std::uint32_t function) {
    const auto resolved = cache.program(function, std::uint64_t{1} << 40);
    if (resolved.region == nullptr) return nullptr;
    if (const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames)) {
        return &code->generic(cache.image()).ir;
    }
    const auto* code = cache.native_code(*resolved.region, t3::Variant::Standard);
    return code == nullptr ? nullptr : &code->generic(cache.image()).ir;
}

// What the runs of `function` use, with the machine code of its own.
const t3::Program* published(nvm::TierCache& cache, std::uint32_t function) {
    const auto& region = *cache.program(function, std::uint64_t{1} << 40).region;
    const auto* code = cache.native_code(region, t3::Variant::SparseFrames);
    return code ? code : cache.native_code(region, t3::Variant::Standard);
}

// Whether some frame state of `ir` is an inlined frame of `function`.
// A frame state of an inlined frame names the callee, as does every
// instruction its body left. A callee none of whose checks remain, such as
// one whose module constants folded and whose arithmetic was proved in
// range, has no state of its own but still has code. The function's own
// code says nothing about inlining it into itself.
bool inlines(const t3::Function& ir, std::uint32_t function) {
    return std::any_of(ir.states.begin(), ir.states.end(),
                       [&](const t3::FrameState& state) { return state.caller != t3::none && state.function == function; }) ||
           (function != ir.function &&
            std::any_of(ir.insts.begin(), ir.insts.end(),
                        [&](const t3::Inst& in) { return in.origin_function == function; }));
}

std::uint64_t deoptimizations(const nvm::NativeCounts& n) {
    return n.budget + n.checks + n.guards + n.selectors + n.references + n.state_traps + n.exits;
}

} // namespace

// --- Against tier 0 ----------------------------------------------------------------

NEURA_TEST(tier3, shared_caller_inlines_a_late_callee_with_a_cold_sibling) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "warming-calls.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    const auto step = function_named(image, "step");
    const auto negative = function_named(image, "negative");
    nvm::TierCache cache(image, inline_options(1));
    compare_with_tier_0(image, cache, "first run", {});
    const auto* first = native_ir(cache, caller);
    check(first && !inlines(*first, step), "the first build precedes the late call");
    // Such a build waits until it is small against the steps already taken,
    // here until the next run but one has ended. The published code's graph
    // counts: native_ir() is the one with every entry.
    const auto& region = *cache.program(caller, std::uint64_t{1} << 40).region;
    const auto* published = cache.native_code(region, t3::Variant::SparseFrames);
    if (!published) published = cache.native_code(region, t3::Variant::Standard);
    const auto operations = published->ir.insts.size();
    const auto steps = run_captured(image, limits_at(0), std::nullopt, {}).result.steps;
    const auto needed = operations * nvm::TierCache::steps_per_rebuilt_operation;
    check(needed > 3 * steps, "the runs are short");
    cache.note_run_steps(needed - 1 - 2 * steps);
    compare_with_tier_0(image, cache, "shared run", {});
    check(native_ir(cache, caller) == first && !cache.pays_for_early_rebuild(operations), "one step is missing");
    compare_with_tier_0(image, cache, "shared run whose steps are enough", {});
    check(native_ir(cache, caller) == first && cache.pays_for_early_rebuild(operations), "the run itself keeps the code it has");
    compare_with_tier_0(image, cache, "run after them", {});
    const auto* next = native_ir(cache, caller);
    check(next && next != first && inlines(*next, step), "a shared caller picked up the late callee");
    check(!cache.pays_for_early_rebuild(1), "the next such build waits for further steps");
    check(!inlines(*next, negative), "the cold sibling stayed a call");
    compare_with_tier_0(image, cache, "overflow in the inlined callee", {"overflow"});
    compare_with_tier_0(image, cache, "first use of the cold sibling", {"negative"});
    check(native_ir(cache, caller) == next, "settling the cold sibling did not trigger a second rebuild");
    check(!inlines(*first, step), "the original code remains valid");
}

NEURA_TEST(tier3, an_early_second_build_waits_only_for_callees_that_are_nearly_warm) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "slow-callee.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    const auto step = function_named(image, "step");
    const auto slow = function_named(image, "settle");
    const auto start = function_named(image, "start");
    // Each run calls the slow callee six times. After one run it is far from
    // the 64 calls, and would take many more; after six it is over half way.
    // After 17 it is warm, and the callee that a run calls twice is over half
    // way: that one is never worth a build, nor the wait for it.
    for (const int runs : {1, 6, 17}) {
        const auto label = std::to_string(runs) + " runs before the steps are enough: ";
        auto options = inline_options(64);
        options.region_after = 64;
        nvm::TierCache cache(image, options);
        for (int run = 0; run < runs; ++run) compare_with_tier_0(image, cache, label + "a run", {});
        const auto* first = native_ir(cache, caller);
        check(first && !inlines(*first, step) && !inlines(*first, slow), label + "both callees came too late");
        cache.note_run_steps(std::uint64_t{1} << 32);
        compare_with_tier_0(image, cache, label + "the next run", {});
        const auto* next = native_ir(cache, caller);
        if (runs == 1) {
            check(next && next != first && inlines(*next, step) && !inlines(*next, slow), label + "it is not waited for");
            continue;
        }
        if (runs == 17) {
            check(next && next != first && inlines(*next, step) && inlines(*next, slow) && !inlines(*next, start),
                  label + "the callee outside loops is not waited for");
            continue;
        }
        check(next == first, label + "it is waited for");
        for (int run = 0; run < 12; ++run) compare_with_tier_0(image, cache, label + "a later run", {});
        next = native_ir(cache, caller);
        check(next && next != first && inlines(*next, step) && inlines(*next, slow), label + "one build takes both");
    }
}

namespace {
// A function `name` with `branches` branches that no argument here takes, and
// then `rest`.
std::string branching(const std::string& name, int branches, const std::string& rest) {
    std::string text = ".NoInline\nconst " + name + " = func(value: int) -> int {\n    let sum = value + 2;\n";
    for (int i = 1; i <= branches; ++i) {
        const auto n = std::to_string(i);
        text += "    if (sum == -" + n + ") {\n        sum += " + n + ";\n    }\n";
    }
    return text + rest + "    return sum;\n};\n\n";
}

nvr::Image build_text(const std::string& name, const std::string& functions, const std::string& body) {
    const auto path = std::filesystem::temp_directory_path() /
                      (name + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".nra");
    std::ofstream(path) << "import Std.Io.Console as console;\nimport Std.Program as program;\n\n" << functions
                        << "let Entry = module:program.Entry (\n    export let main = func(args: string[]) -> program.ExitCode {\n"
                        << body << "        return program.ExitCode.Ok;\n    };\n);\n";
    auto image = build_program({path}, {}, false);
    std::filesystem::remove(path);
    return image;
}
} // namespace

// A callee too large to inline settles like any other, and an early second
// build for it gains nothing. The one for all callees must still come when
// the program turns to another callee.
NEURA_TEST(tier3, an_early_second_build_without_gain_leaves_the_one_for_all_callees) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled()) return;
    const auto image = build_text("neura-early-gain",
                                  branching("big", 150, "") + branching("step", 14, "") +
                                      ".NoInline\nconst accumulate = func(count: int, kind: int) -> int {\n"
                                      "    let total = 0;\n    for (let index = 0; index < count; index += 1) {\n"
                                      "        if (kind == 1) {\n            total = big(total);\n        } else if (kind == 2) {\n"
                                      "            total = step(total);\n        } else {\n            total += 1;\n        }\n    }\n    return total;\n};\n\n",
                                  "        console.print_line(accumulate(300, 0).to_string());\n"
                                  "        console.print_line(accumulate(300, if (args.length == 0) 1 else 2).to_string());\n");
    const auto caller = function_named(image, "accumulate");
    const auto big = function_named(image, "big"), step = function_named(image, "step");
    struct Builds final : nvm::CompileObserver {
        std::uint32_t function = 0;
        std::map<std::string, int> ends;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function) ++ends[std::string(event.kind) + " " + std::string(event.outcome)];
        }
    } builds;
    builds.function = caller;
    auto options = inline_options(64);
    options.region_after = 64;
    nvm::TierCache cache(image, options);
    cache.observe_compilation(&builds);
    const auto run = [&](const std::string& label, int times, const std::vector<std::string>& arguments) {
        for (int i = 0; i < times; ++i) compare_with_tier_0(image, cache, label, arguments);
    };
    run("the large callee", 3, {});
    const auto* first = native_ir(cache, caller);
    check(first && !inlines(*first, big) && !inlines(*first, step), "neither callee is inlined at first");
    cache.note_run_steps(std::uint64_t{1} << 32);
    run("the large callee again", 5, {});
    check(native_ir(cache, caller) == first, "the code stays");
    check_equal(builds.ends["settlement_rebuild unchanged"], 1, "one early build without gain");
    run("the other callee", 5, {"step"});
    const auto* last = native_ir(cache, caller);
    check(last && last != first && inlines(*last, step) && !inlines(*last, big), "the build for all callees inlines the other");
    run("both", 3, {});
    check_equal(builds.ends["settlement_rebuild unchanged"], 1, "no further build without gain");
    check_equal(builds.ends["settlement_rebuild published"], 1, "one build for all callees");
}

// A call on a path that never ran, two callees down, is opened where it is.
// The callee above it stays inlinable up to a size of its own.
NEURA_TEST(tier3, a_call_that_never_ran_deep_in_a_callee_does_not_keep_it_out) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    for (const auto& [branches, inlined] : {std::pair{24, true}, std::pair{50, false}}) {
        const auto label = std::to_string(branches) + " branches: ";
        const auto image = build_text(
            "neura-deep-open",
            ".NoInline\nconst rare = func(value: int) -> int {\n    return value + 3;\n};\n\n"
            ".NoInline\nconst middle = func(value: int) -> int {\n    if (value == -1000) {\n        return rare(value);\n    }\n"
            "    return value + 1;\n};\n\n" +
                branching("large", branches, "    sum = middle(sum);\n") +
                ".NoInline\nconst accumulate = func(count: int, start: int, use_large: bool) -> int {\n    let total = start;\n"
                "    for (let index = 0; index < count; index += 1) {\n        if (use_large) {\n            total = large(total);\n"
                "        } else {\n            total = middle(total);\n        }\n    }\n    return total;\n};\n\n",
            "        console.print_line(accumulate(300, 0, false).to_string());\n"
            "        console.print_line(accumulate(300, 0, true).to_string());\n"
            "        if (args.length != 0) {\n            console.print_line(accumulate(300, -1002, true).to_string());\n        }\n");
        const auto caller = function_named(image, "accumulate");
        const auto large = function_named(image, "large"), middle = function_named(image, "middle"), rare = function_named(image, "rare");
        auto options = inline_options(64);
        options.region_after = 64;
        nvm::TierCache cache(image, options);
        for (int i = 0; i < 6; ++i) compare_with_tier_0(image, cache, "the path never runs", {});
        const auto* code = native_ir(cache, caller);
        check(code != nullptr, label + "the caller is compiled");
        check_equal(inlines(*code, large), inlined, label + "whether the large callee is inlined");
        check(inlines(*code, middle) && inlines(*code, rare), label + "the small ones are");
        const auto refusals = cache.statistics().native_inline_refusals;
        check_equal(refusals.contains("open callees make the callee large"), !inlined, label + "why it is not");
        compare_with_tier_0(image, cache, "the path runs", {"rare"});
        const auto steps = run_captured(image, limits_at(0), std::nullopt, {"rare"}).result.steps;
        for (std::uint64_t limit = 1; limit <= steps + 1; limit += 97) {
            compare_with_tier_0(image, cache, "the path with " + std::to_string(limit) + " steps", {"rare"},
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
    }
}

NEURA_TEST(tier3, traps_inside_inlined_callees_match_tier_0_at_every_step_limit) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    for (const auto* kind : {"overflow", "index", "nil"}) {
        const std::vector<std::string> arguments{kind, "4"};
        nvm::TierCache cache(image, inline_options());
        compare_with_tier_0(image, cache, kind, arguments);
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments).result;
        check(!reference.completed && !reference.trap.callers.empty(), std::string(kind) + ": the reference traps below main");
        for (std::uint64_t limit = 1; limit <= reference.steps + 1; ++limit) {
            compare_with_tier_0(image, cache, std::string(kind) + " with " + std::to_string(limit) + " steps", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        const auto statistics = cache.statistics();
        check(!thresholds_kept() || statistics.native_inlined > 0, std::string(kind) + ": calls were inlined");
        check(statistics.native.steps > 0, std::string(kind) + ": steps ran in native programs");
    }
}

NEURA_TEST(tier3, inlined_calls_match_tier_0_at_every_frame_and_step_limit) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    for (const auto& arguments : std::vector<std::vector<std::string>>{
             {"calls", "12"}, {"spins", "6"}, {"overflow", "3"}, {"descend", "6"}, {"dispatch", "6"}, {"single", "8"},
             {"closure", "8"}}) {
        nvm::TierCache cache(image, inline_options());
        const auto label = arguments[0];
        compare_with_tier_0(image, cache, label, arguments);
        // Deep enough for every frame of the run, and two more.
        for (std::uint32_t frames = 1; frames <= 14; ++frames) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(frames) + " frames", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
        const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
        for (std::uint64_t limit = 1; limit <= steps + 1; ++limit) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        check(!thresholds_kept() || cache.statistics().native_inlined > 0, label + ": calls were inlined");
    }
}

// Inlined code tests an entry's kind and type with the type test of the
// caller, or of an earlier callee, that is the same: value numbering then
// knows a check that was made before for the same one.
NEURA_TEST(tier3, inlined_callees_share_the_equal_type_tests) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = inline_image(environment);
    std::size_t sharing = 0;
    for (const auto* mode : {"single", "dispatch", "closure"}) {
        nvm::TierCache cache(image, inline_options());
        compare_with_tier_0(image, cache, mode, {mode, "40"});
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* ir = native_ir(cache, function);
            if (ir == nullptr) continue;
            for (auto test = ir->type_tests.begin(); test != ir->type_tests.end(); ++test) {
                check(std::find(ir->type_tests.begin(), test, *test) == test,
                      std::string(mode) + ": the type tests of function " + std::to_string(function) + " differ");
            }
            // The functions whose code uses each test.
            std::map<std::uint64_t, std::set<std::uint32_t>> users;
            for (const auto& block : ir->blocks) {
                for (const auto id : block.insts) {
                    const auto& in = ir->insts[id];
                    if (in.op == t3::Op::CheckKind || in.op == t3::Op::TestKind) users[in.imm].insert(in.origin_function);
                }
            }
            for (const auto& [test, functions] : users) {
                check(test < ir->type_tests.size(), std::string(mode) + ": a check names a type test");
                if (functions.size() > 1) ++sharing;
            }
        }
    }
    check(sharing > 0, "some type test is used by the code of two functions");
}

// A question (`x is Class`) of an inlined callee names its type test by the
// callee's numbers, which are not the caller's.
NEURA_TEST(tier3, questions_of_inlined_callees_keep_their_classes) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "class-questions.nra"});
    nvm::TierCache cache(image, inline_options());
    for (const auto* size : {"60", "61", "62", "65"}) compare_with_tier_0(image, cache, size, {size});
    if (!thresholds_kept()) return;
    const auto* ir = native_ir(cache, function_named(image, "ask"));
    check(ir != nullptr, "ask has a native program");
    if (ir == nullptr) return;
    for (const auto* callee : {"is_red", "is_blue", "is_green"}) {
        const auto function = function_named(image, callee);
        check(std::ranges::any_of(ir->insts, [&](const t3::Inst& in) {
                  return in.op == t3::Op::TestKind && in.origin_function == function;
              }) || inlines(*ir, function), std::string(callee) + " is inlined into ask");
    }
}

NEURA_TEST(tier3, a_native_activation_is_entered_with_exactly_room_for_its_inlined_frames) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    const std::vector<std::string> arguments{"calls", "40"};
    // The fewest frames the reference completes with: main, calls, mix,
    // twist and add.
    std::uint32_t deepest = 1;
    while (!run_captured(image, [&] {
                auto limits = limits_at(0);
                limits.max_frames = deepest;
                return limits;
            }(), std::nullopt, arguments)
                .result.completed) {
        ++deepest;
    }
    nvm::TierCache cache(image, inline_options());
    compare_with_tier_0(image, cache, "calls", arguments);
    if (!thresholds_kept()) return;
    const auto before = cache.statistics();
    check(before.native_inlined > 0, "calls were inlined");
    compare_with_tier_0(image, cache, "calls at the deepest frame limit", arguments,
                        [&](nvm::RunLimits& limits) { limits.max_frames = deepest; });
    const auto at_limit = cache.statistics();
    check_equal(at_limit.native.refused, before.native.refused, "no entry was refused with room for every inlined frame");
    check(at_limit.native.entered > before.native.entered, "native code ran at the deepest frame limit");
    compare_with_tier_0(image, cache, "calls one frame short", arguments,
                        [&](nvm::RunLimits& limits) { limits.max_frames = deepest - 1; });
    check(cache.statistics().native.refused > at_limit.native.refused,
          "an entry without room for its inlined frames was refused");
}

// A class that a dispatch has not seen leaves native code before its block, and
// the call runs outside with all it writes, returns and fails at.
NEURA_TEST(tier3, a_class_new_to_compiled_code_is_called_as_at_tier_0_at_every_step_limit) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    for (const std::string kind : {"second", "failing", "building"}) {
        const std::vector<std::string> only_first{kind, "40", "40"}, late{kind, "14", "5"};
        const auto reference = run_captured(image, limits_at(0), std::nullopt, late).result;
        check_equal(reference.completed, kind != "failing", kind + ": how the run ends");
        nvm::TierCache cache(image, inline_options(4));
        compare_with_tier_0(image, cache, kind + " before", only_first);
        const auto* code = native_ir(cache, work);
        if (thresholds_kept() && !nvm::tier_check_enabled()) {
            check(code != nullptr && std::ranges::any_of(code->states, [](const auto& state) { return state.outlined_target; }),
                  kind + ": work leaves at a class it has not seen");
            check_equal(code->class_tested_dispatches, std::uint64_t{1}, kind + ": its dispatch has class tests");
        }
        const auto before = cache.statistics().native.exits;
        compare_with_tier_0(image, cache, kind, late);
        if (thresholds_kept() && !nvm::tier_check_enabled()) {
            check(cache.statistics().native.exits > before, kind + ": the new class leaves native code");
        }
        for (std::uint64_t limit = 1; limit <= reference.steps + 1; ++limit) {
            compare_with_tier_0(image, cache, kind + " with " + std::to_string(limit) + " steps", late,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        for (std::uint64_t cells = 1; cells <= 60; ++cells) {
            compare_with_tier_0(image, cache, kind + " with " + std::to_string(cells) + " cells", late,
                                [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
    }
}

// A dispatch that has seen three classes keeps its way to all others: a further
// one is likely there. With one or two it leaves native code instead.
NEURA_TEST(tier3, a_dispatch_that_has_seen_three_classes_does_not_leave_at_a_new_one) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    const std::vector<std::string> kinds{"failing", "second", "building"};
    for (std::size_t seen = 1; seen <= 3; ++seen) {
        const auto label = std::to_string(seen) + " classes: ";
        // The interpreter sees the classes in runs too short to compile work.
        nvm::TierCache cache(image, inline_options(200));
        for (std::size_t i = 1; i < seen; ++i) compare_with_tier_0(image, cache, label + kinds[i], {kinds[i], "10", "0"});
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label + "the first class", {"second", "300", "300"});
        const auto* code = native_ir(cache, work);
        check(code != nullptr, label + "work is compiled");
        const bool leaves = std::ranges::any_of(code->states, [](const auto& state) { return state.outlined_target; });
        check_equal(leaves, seen <= 2, label + "whether work leaves at a new one");
        compare_with_tier_0(image, cache, label + "a new class", {"failing", "300", "290"});
    }
}

// With two classes kept, each is called with its own method, and a third leaves.
// A base's method accepts the classes derived from it as well, so there nothing
// after the dispatch would notice a wrong one.
NEURA_TEST(tier3, a_dispatch_that_keeps_two_classes_calls_the_method_of_each) {
    if (!programs_run()) return;
    const bool counts = thresholds_kept() && !nvm::tier_check_enabled();
    const auto check_kept = [&](const nvr::Image& image, const std::string& label, const std::vector<std::string>& both,
                                const std::vector<std::string>& third) {
        nvm::TierCache cache(image, inline_options(40));
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label + ", two classes", both);
        const auto* code = native_ir(cache, function_named(image, "work"));
        if (counts) {
            check(code && std::ranges::any_of(code->states, [](const auto& state) { return state.outlined_target; }),
                  label + ": work leaves at a third class");
        }
        const auto before = deoptimizations(cache.statistics().native);
        compare_with_tier_0(image, cache, label + ", two classes in native code", both);
        if (counts) check_equal(deoptimizations(cache.statistics().native), before, label + ": neither of the two leaves");
        compare_with_tier_0(image, cache, label + ", a third", third);
        if (counts) check(deoptimizations(cache.statistics().native) > before, label + ": the third leaves");
        compare_with_tier_0(image, cache, label + ", the two again", both);
    };
    const auto unrelated = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    check_kept(unrelated, "second, then building", {"second", "300", "0"}, {"building", "300", "280"});
    check_kept(unrelated, "second, then failing", {"second", "300", "0"}, {"failing", "300", "280"});
    const auto derived = build_program({backend_dir(environment) / "tier3" / "late-overrides.nra"}, {}, false);
    for (const auto& [first, second, third] :
         {std::array<std::string, 3>{"base", "second", "third"}, {"second", "base", "third"}, {"base", "third", "second"},
          {"second", "third", "base"}}) {
        check_kept(derived, first + " and " + second, {"300", "300", first, second, third}, {"300", "280", first, second, third});
    }
}

// Code that leaves targets out is replaced also where other code has used up
// the room for native code meanwhile. Where nothing can be set aside for that,
// every target stays in the code.
NEURA_TEST(tier3, code_that_leaves_targets_out_is_replaced_without_room_for_other_code) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto leaves = [&](nvm::TierCache& cache, const std::string& function) {
        const auto* code = native_ir(cache, function_named(image, function));
        check(code != nullptr, function + " is compiled");
        return code && std::ranges::any_of(code->states, [](const auto& state) { return state.outlined_target; });
    };
    for (const std::string kind : {"second", "nested"}) {
        const std::string function = kind == "nested" ? "nested" : "work";
        nvm::TierCache cache(image, inline_options(4));
        if (!cache.machine_code()) return;
        compare_with_tier_0(image, cache, function + ", one class", {kind, "400", "400"});
        check(leaves(cache, function), function + " leaves at a class it has not seen");
        cache.close_code_room_for_testing();
        check(cache.code_room().closed(), "no other code is made");
        compare_with_tier_0(image, cache, function + ", many exits", {kind, "4000", "40"});
        check(!leaves(cache, function), function + " is replaced by code with every target");
        const auto before = cache.statistics().native.exits;
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, function + " afterwards", {kind, "4000", "40"});
        const auto left = cache.statistics().native.exits - before;
        check(left <= 3 * 4, function + " no longer leaves at the class: " + std::to_string(left));
    }
    for (const auto limit : {std::uint64_t{4} << 20, std::uint64_t{7} << 20}) {
        auto options = inline_options(4);
        options.native_code_bytes = limit;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, "a small room, one class", {"second", "400", "400"});
        check(!leaves(cache, "work"), "every target stays with a limit of " + std::to_string(limit));
        check(cache.code_room().held() < limit / 8, "and nothing is set aside");
    }
}

// Room is set aside only where half of the room stays free for other code, and
// a refusal closes nothing. Without that room, code keeps every target.
NEURA_TEST(tier3, room_for_replacements_leaves_half_of_the_room_to_other_code) {
    static_cast<void>(environment);
    jit::CodeRoom room(1'000);
    check(!room.set_aside(501), "more than half is refused");
    check(room.take(200), "other code takes room after that");
    check(!room.set_aside(301), "what other code holds counts");
    check_equal(room.held(), std::uint64_t{200}, "a refusal takes nothing");
    check(!room.closed(), "and closes nothing");
    check(room.set_aside(300), "half stays free");
    check_equal(room.held(), std::uint64_t{500}, "the share is taken");
    check(room.take(500), "the other half is there for other code");
    check(!room.take(1) && !room.set_aside(0), "a full room gives nothing");
}

NEURA_TEST(tier3, code_keeps_every_target_where_other_code_holds_the_room) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    for (const bool filled : {false, true}) {
        nvm::TierCache cache(image, inline_options(4));
        if (!cache.machine_code()) return;
        const auto limit = inline_options(4).native_code_bytes;
        if (filled) check(cache.take_code_room_for_testing(limit / 2), "other code holds half of the room");
        compare_with_tier_0(image, cache, "one class", {"second", "400", "400"});
        const auto* code = native_ir(cache, function_named(image, "work"));
        check(code != nullptr, "the function is compiled");
        const bool leaves = code && std::ranges::any_of(code->states, [](const auto& state) { return state.outlined_target; });
        check(leaves != filled, filled ? "every target stays" : "a class not seen is left out");
        check(!cache.code_room().closed(), "other code still gets room");
        compare_with_tier_0(image, cache, "the other function", {"nested", "400", "400"});
        check(native_ir(cache, function_named(image, "nested")) != nullptr, "and is compiled");
    }
}

// A large function takes long to build again, so its code keeps every target,
// and a class that comes late does not have it built a second time.
NEURA_TEST(tier3, a_large_function_keeps_every_target_and_is_not_built_again_for_a_late_class) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "wide-classes.nra"}, {}, false);
    for (const std::string function : {"below", "above"}) {
        const bool large = function == "above";
        // So much room that the bound on all such code does not decide.
        auto options = inline_options(4);
        options.native_code_bytes = std::uint64_t{1} << 30;
        nvm::TierCache cache(image, options);
        if (!cache.machine_code()) return;
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, function + ", one class", {function, "400", "no"});
        const auto id = function_named(image, function);
        const auto operations = cache.program(id, std::uint64_t{1} << 40).region->code.size();
        check(large ? operations > 512 && operations < 768 : operations > 384 && operations <= 512,
              function + " is just " + (large ? "above" : "below") + " the bound: " + std::to_string(operations));
        const auto* first = published(cache, id);
        check(first != nullptr, function + " is compiled");
        if (!first) return;
        const bool leaves = std::ranges::any_of(first->ir.states, [](const auto& state) { return state.outlined_target; });
        check(leaves != large, function + (large ? " keeps every target" : " leaves targets out"));
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, function + ", other classes", {function, "400", "late"});
        check((published(cache, id) == first) == large, function + (large ? " is not built again" : " is built again"));
    }
}

// The code that leaves targets out is bounded, each entry counted: past the
// bound code keeps every target, so that the room set aside replaces it all.
NEURA_TEST(tier3, only_so_much_code_leaves_targets_out) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "wide-classes.nra"}, {}, false);
    auto options = inline_options(4);
    options.native_code_bytes = std::uint64_t{128} << 20;
    nvm::TierCache cache(image, options);
    if (!cache.machine_code()) return;
    const auto bound = options.native_code_bytes / 32;
    std::size_t narrowed = 0;
    std::size_t whole = 0;
    for (const std::string function : {"one", "two", "three", "four", "five", "six"}) {
        const auto before = cache.replaceable_bytes_for_testing();
        compare_with_tier_0(image, cache, function + ", one class", {function, "400", "no"});
        const auto* native = published(cache, function_named(image, function));
        check(native != nullptr, function + " is compiled");
        if (!native) return;
        const bool leaves = std::ranges::any_of(native->ir.states, [](const auto& state) { return state.outlined_target; });
        check_equal(leaves, before <= bound, function + " leaves targets out where such code is within the bound: " +
                                                 std::to_string(before) + " of " + std::to_string(bound));
        const auto after = cache.replaceable_bytes_for_testing();
        check_equal(after > before, leaves, function + " counts where it leaves targets out");
        ++(leaves ? narrowed : whole);
        compare_with_tier_0(image, cache, function + ", other classes", {function, "400", "late"});
    }
    check(narrowed > 1 && whole > 0, "some code leaves targets out and some does not: " + std::to_string(narrowed) +
                                         " and " + std::to_string(whole));
}

// The start of a program may get its code after the program is built. Such code
// counts too: the functions here all come in the first run of the cache, in
// which no start is made with its program.
NEURA_TEST(tier3, code_whose_start_is_made_later_counts_where_it_leaves_targets_out) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "wide-classes.nra"}, {}, false);
    auto options = inline_options(4);
    options.native_code_bytes = std::uint64_t{8} << 20;
    nvm::TierCache cache(image, options);
    if (!cache.machine_code()) return;
    compare_with_tier_0(image, cache, "all in one run", {"all", "4000", "no"});
    std::string which;
    for (const std::string function : {"one", "two", "three", "four", "five", "six"}) {
        const auto* native = published(cache, function_named(image, function));
        check(native != nullptr, function + " is compiled");
        if (!native) return;
        const bool leaves = std::ranges::any_of(native->ir.states, [](const auto& state) { return state.outlined_target; });
        which += leaves ? 'l' : 'k';
    }
    check(which.front() == 'l', "the first leaves targets out: " + which);
    check(which.back() == 'k', "the last keeps every target: " + which);
}

// Where the start is served by the graph with every entry, its code comes with
// the program, and counts there.
NEURA_TEST(tier3, code_made_with_its_program_counts_where_it_leaves_targets_out) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    struct Refusal {
        Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::Size); }
        ~Refusal() { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
    } refusal;
    nvm::TierCache cache(image, inline_options(4));
    if (!cache.machine_code()) return;
    compare_with_tier_0(image, cache, "one class", {"second", "400", "400"});
    std::uint64_t expected = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* region = cache.program(f, 0).region;
        if (!region) continue;
        for (unsigned v = 0; v < t3::variant_count; ++v) {
            const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
            if (!code || !code->replacement_room) continue;
            check(!code->starts_apart(), "the start has no graph of its own");
            expected += code->machine->size() * code->ir.entries.size();
        }
    }
    check(expected > 0, "some code leaves targets out");
    check_equal(cache.replaceable_bytes_for_testing(), expected, "what counts is the code made with the programs");
}

// Code that replaces one with targets left out in the first run of a cache has
// its start made when a run enters it there. That code comes from the room set
// aside too, also where the stub that enters native code is missing and there is
// no other room. Where the start is refused the code before comes back, once.
NEURA_TEST(tier3, code_that_replaces_one_with_targets_left_out_has_its_start_made_at_the_first_entry) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    enum class Case : std::uint8_t { Plain, NoRoom, NoStub, Refused };
    // Changes the conditions of the run once the first code is published.
    struct Builds final : nvm::CompileObserver {
        Builds(std::uint32_t function, Case kind) : function(function), kind(kind) {
            // Every program built before then shares its start with its loops.
            if (kind == Case::NoStub) t3::set_function_entry_failure_for_testing(t3::EntryFailure::Size);
        }
        ~Builds() override { t3::set_function_entry_failure_for_testing(t3::EntryFailure::None); }
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function != function) return;
            if (event.outcome != "published") {
                return;
            }
            // Once the loop has the code that this run needs.
            if (event.kind == "lazy_entry" && !changed) {
                changed = true;
                if (kind == Case::NoRoom || kind == Case::NoStub) cache->close_code_room_for_testing();
                t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
            }
            if (event.kind == "call_exit_rebuild") ++replaced;
        }
        const std::uint32_t function;
        const Case kind;
        nvm::TierCache* cache = nullptr;
        bool changed = false;
        std::atomic<int> replaced = 0;
    };
    for (const auto& [kind, name] : {std::pair{Case::Plain, "plain"}, std::pair{Case::NoRoom, "no other room"},
                                     std::pair{Case::NoStub, "no stub"}, std::pair{Case::Refused, "refused"}}) {
        const std::string label = name;
        Builds builds(work, kind);
        nvm::TierCache cache(image, inline_options(4));
        if (!cache.machine_code()) return;
        builds.cache = &cache;
        cache.observe_compilation(&builds);
        compare_with_tier_0(image, cache, label + ", the first run", {"second", "8000", "4000"});
        const auto* code = published(cache, work);
        check(code != nullptr, label + ": the function has code");
        if (!code) return;
        check(builds.changed, label + ": the conditions changed during the run");
        const bool refused = kind == Case::Refused;
        const auto leaves = [](const t3::Program& program) {
            return std::ranges::any_of(program.ir.states, [](const auto& state) { return state.outlined_target; });
        };
        check(!leaves(*code), label + ": the code is replaced");
        check(code->start.load() == t3::Program::Start::Waits, label + ": its start waits for a run that enters there");
        const auto* before = code->replaces;
        check(before && leaves(*before), label + ": the code before left targets out");
        if (refused) t3::set_function_entry_failure_for_testing(t3::EntryFailure::Every);
        compare_with_tier_0(image, cache, label + ", the first entry", {"second", "4000", "40"});
        t3::set_function_entry_failure_for_testing(t3::EntryFailure::None);
        check(code->start.load() == (refused ? t3::Program::Start::Failed : t3::Program::Start::Made),
              label + ": then it is asked for");
        const auto* stays = refused ? before : code;
        check(published(cache, work) == stays, label + (refused ? ": the code before comes back" : ": the code stays"));
        const auto exits = cache.statistics().native.exits;
        for (int run = 0; run < 4; ++run) compare_with_tier_0(image, cache, label + ", later", {"second", "4000", "40"});
        check(published(cache, work) == stays, label + ": and stays from then on");
        check_equal(builds.replaced.load(), 1, label + ": it is built again once");
        const auto left = cache.statistics().native.exits - exits;
        if (refused) check(left > 64, label + ": it goes on leaving at the class: " + std::to_string(left));
        else check(left <= 4 * 4, label + ": it no longer leaves at the class: " + std::to_string(left));
    }
}

// The exit that has the code built again records the class, so that the new code
// inlines its method, and the few before it do not: where
// the dispatch is in the function itself, and in one that was inlined there. That
// one is called afterwards, as it keeps calls of classes that never came.
NEURA_TEST(tier3, code_built_again_inlines_the_method_of_a_late_class) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto first = function_named(image, "First.add"), second = function_named(image, "Second.add");
    struct Case {
        std::string kind, caller, dispatches;
    };
    for (const auto& [kind, caller, dispatches] : {Case{"second", "work", "work"}, Case{"nested", "nested", "through"}}) {
        nvm::TierCache cache(image, inline_options(40));
        if (!cache.machine_code()) return;
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, caller + ", one class", {kind, "400", "400"});
        const auto* before = native_ir(cache, function_named(image, caller));
        check(before && inlines(*before, first), caller + " inlines the class it has seen");
        check(before && !inlines(*before, second), caller + " does not know the other");
        // A few exits, too few to replace the code.
        compare_with_tier_0(image, cache, caller + ", a first late call", {kind, "400", "390"});
        const auto* seen = cache.dispatch_record(*cache.program(function_named(image, dispatches), std::uint64_t{1} << 40).region, 0);
        std::vector<std::uint64_t> tags;
        check(seen && seen->read(tags) && tags.size() == 1, dispatches + " has no class in its record that came a few times");
        // The interpreter records what it dispatches on.
        nvm::TierCache interpreted(image, inline_options(1'000'000));
        compare_with_tier_0(image, interpreted, caller + ", interpreted", {kind, "400", "200"});
        const auto* meant = interpreted.dispatch_record(
            *interpreted.program(function_named(image, dispatches), std::uint64_t{1} << 40).region, 0);
        std::vector<std::uint64_t> right;
        check(meant && meant->read(right) && right.size() == 2, dispatches + " sees both classes interpreted");
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, caller + ", a late class", {kind, "4000", "40"});
        check(seen->read(tags), dispatches + " has a record");
        std::ranges::sort(tags);
        std::ranges::sort(right);
        check(tags == right, dispatches + " has recorded the class that left it often");
        const auto* after = native_ir(cache, function_named(image, dispatches));
        check(after && inlines(*after, first), dispatches + " inlines the first class");
        check(after && inlines(*after, second), dispatches + " inlines the late class");
    }
}

// Code that is left at a late class is built again when the method of that
// class has a program, not before: its calls would stay calls in a loop that
// goes on in the new code. A class that hardly ever comes is not recorded, and
// the method of the usual one stays inlined.
NEURA_TEST(tier3, code_is_built_again_for_a_late_class_when_its_method_can_be_inlined) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    const auto first = function_named(image, "First.add"), second = function_named(image, "Second.add");
    struct Builds final : nvm::CompileObserver {
        std::uint32_t function = 0;
        std::atomic<int> replaced = 0;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function && event.kind == "call_exit_rebuild") ++replaced;
        }
    };
    auto options = inline_options(512);
    options.region_after = 256;
    {
        Builds builds;
        builds.function = work;
        nvm::TierCache cache(image, options);
        if (!cache.machine_code()) return;
        cache.observe_compilation(&builds);
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, "one class", {"second", "4000", "4000"});
        const auto* ir = native_ir(cache, work);
        check(ir && inlines(*ir, first) && !inlines(*ir, second), "the first code knows one class");
        // Fifty exits, more than would do for a method with a program.
        const auto before = cache.statistics().native.exits;
        compare_with_tier_0(image, cache, "a class whose method is new", {"second", "4000", "3900"});
        check(cache.statistics().native.exits - before >= 50, "its calls leave the code");
        check_equal(builds.replaced.load(), 0, "the code stays until it has");
        const auto* record = cache.dispatch_record(*cache.program(work, 0).region, 0);
        std::vector<std::uint64_t> tags;
        check(record && record->read(tags) && tags.size() == 1, "the class is not recorded");
        compare_with_tier_0(image, cache, "the class comes often", {"second", "4000", "1000"});
        check_equal(builds.replaced.load(), 1, "then the code is replaced, once");
        ir = native_ir(cache, work);
        check(ir && inlines(*ir, first) && inlines(*ir, second), "and inlines both methods");
        compare_with_tier_0(image, cache, "both classes", {"second", "4000", "40"});
        check_equal(builds.replaced.load(), 1, "it stays");
    }
    {
        // Other code has called the method before.
        Builds builds;
        builds.function = work;
        nvm::TierCache cache(image, options);
        cache.observe_compilation(&builds);
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, "one class here", {"second", "4000", "4000"});
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, "both elsewhere", {"nested", "4000", "0"});
        const auto* region = cache.program(second, 0).region;
        check(region != nullptr, "the method has a program");
        compare_with_tier_0(image, cache, "a class whose method is known", {"second", "4000", "3900"});
        check_equal(builds.replaced.load(), 1, "a few exits are enough");
        const auto* ir = native_ir(cache, work);
        check(ir && inlines(*ir, first) && inlines(*ir, second), "both methods are inlined");
    }
}

// The wait for the method has an end: as many exits as turn a program native
// have the code built again without it. The usual method stays inlined, also in
// code that is built after the interpreter has recorded the class.
NEURA_TEST(tier3, code_left_often_is_built_again_also_where_the_method_has_no_program) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work"), first = function_named(image, "First.add");
    auto options = inline_options(64);
    options.region_after = 2'000;
    nvm::TierCache cache(image, options);
    if (!cache.machine_code()) return;
    for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, "one class", {"second", "8000", "8000"});
    const auto leaves = [&] {
        const auto* ir = native_ir(cache, work);
        return ir && std::ranges::any_of(ir->states, [](const auto& state) { return state.outlined_target; });
    };
    check(leaves(), "the first code leaves targets out");
    compare_with_tier_0(image, cache, "fewer exits than that", {"second", "8000", "7920"});
    check(leaves(), "the code stays");
    compare_with_tier_0(image, cache, "more", {"second", "8000", "7800"});
    check(!leaves(), "the code is built again");
    const auto* ir = native_ir(cache, work);
    check(ir && inlines(*ir, first), "and has the usual method inlined");
    const auto* record = cache.dispatch_record(*cache.program(work, 0).region, 0);
    check(record && record->late.load(), "and the dispatch is marked: any code built later takes each class by itself");
}

// A late class whose method cannot be inlined does not keep the method of the
// usual one from being, whether it comes seldom or often: the new code tests
// for the usual class and calls the others.
NEURA_TEST(tier3, a_late_class_that_cannot_be_inlined_leaves_the_usual_one_inlined) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work"), first = function_named(image, "First.add");
    for (const auto& [kind, method] : {std::pair{"counting", "Counting.add"}, std::pair{"building", "Building.add"}}) {
        for (const char* turn : {"40", "3900"}) {
            const std::string label = std::string(kind) + (turn[0] == '4' ? ", often" : ", seldom");
            // The method has a program early, so few exits have the code built again.
            nvm::TierCache cache(image, inline_options(64));
            if (!cache.machine_code()) return;
            for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, label + ": one class", {kind, "4000", "4000"});
            const auto* before = native_ir(cache, work);
            check(before && inlines(*before, first), label + ": the usual method is inlined at first");
            for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label + ": late", {kind, "4000", turn});
            const auto* after = native_ir(cache, work);
            check(after && after != before, label + ": the code is built again");
            check(after && std::ranges::none_of(after->states, [](const auto& state) { return state.outlined_target; }),
                  label + ": it leaves no target out");
            check(after && inlines(*after, first), label + ": the usual method is still inlined");
            if (std::string_view(kind) == "counting") {
                check(after && !inlines(*after, function_named(image, method)), label + ": the late one is called");
            }
            const auto exits = cache.statistics().native.exits;
            for (int run = 0; run < 4; ++run) compare_with_tier_0(image, cache, label + ": again", {kind, "4000", turn});
            const auto left = cache.statistics().native.exits - exits;
            check(left <= 4 * 8, label + ": it is no longer left at the class: " + std::to_string(left));
        }
    }
}

// Runs that each leave the code a few times have it replaced when all of them
// do so often for their steps, and keep it when they seldom do.
NEURA_TEST(tier3, code_left_a_little_by_each_of_many_runs_is_replaced_when_that_is_often) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    struct Builds final : nvm::CompileObserver {
        std::uint32_t function = 0;
        int replaced = 0;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function && event.kind == std::string_view{"call_exit_rebuild"}) ++replaced;
        }
    };
    const auto runs = [&](const std::string& count, const std::string& turn, int most) {
        nvm::TierCache cache(image, inline_options(4));
        Builds builds;
        builds.function = work;
        cache.observe_compilation(&builds);
        if (!cache.machine_code()) return -1;
        compare_with_tier_0(image, cache, "one class", {"second", "40", "40"});
        int done = 0;
        while (done < most && builds.replaced == 0) {
            run_captured(image, limits_at(2, &cache), std::nullopt, {"second", count, turn});
            ++done;
        }
        compare_with_tier_0(image, cache, "afterwards", {"second", count, turn});
        return builds.replaced ? done : 0;
    };
    // 16 exits in 32 turns of the loop, and one in 4,000.
    const auto often = runs("40", "8", 400);
    if (often < 0) return;
    check(often >= 100 && often <= 128, "replaced after " + std::to_string(often) + " runs");
    check_equal(runs("4000", "3998", 2'200), 0, "one exit in each long run replaces nothing");
}

// The code that leaves is used for 32 exits of a run, and then replaced.
NEURA_TEST(tier3, code_that_leaves_at_a_new_class_is_replaced_after_a_bounded_number_of_exits) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-classes.nra"}, {}, false);
    const auto work = function_named(image, "work");
    struct Builds final : nvm::CompileObserver {
        std::uint32_t function = 0;
        std::map<std::string, int> kinds;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function) ++kinds[std::string(event.kind)];
        }
    } builds;
    builds.function = work;
    nvm::TierCache cache(image, inline_options(4));
    if (!cache.machine_code()) return;
    cache.observe_compilation(&builds);
    compare_with_tier_0(image, cache, "one class", {"second", "40", "40"});
    // Many runs with few exits each do not replace it.
    for (int run = 0; run < 12; ++run) compare_with_tier_0(image, cache, "a few exits", {"second", "50", "40"});
    check_equal(builds.kinds["call_exit_rebuild"], 0, "a few exits in each run replace nothing");
    const auto before = cache.statistics().native.exits;
    compare_with_tier_0(image, cache, "many exits", {"second", "4000", "40"});
    const auto left = cache.statistics().native.exits - before;
    check(left >= 32 && left <= 40, "the code is left a bounded number of times: " + std::to_string(left));
    check_equal(builds.kinds["call_exit_rebuild"], 1, "it is replaced once");
    const auto settled = builds.kinds;
    for (int run = 0; run < 6; ++run) {
        for (const auto* kind : {"second", "building", "failing"}) compare_with_tier_0(image, cache, "later runs", {kind, "400", "40"});
    }
    check(builds.kinds == settled, "later runs build nothing");
}

NEURA_TEST(tier3, a_dispatch_whose_receivers_change_after_compilation_leaves_native_code_until_it_is_built_again) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    const std::vector<std::string> arguments{"dispatch", "10"};
    // The loop of `weigh` becomes native after squares only were weighed.
    nvm::TierCache cache(image, inline_options(4));
    compare_with_tier_0(image, cache, "dispatch", arguments);
    if (thresholds_kept()) {
        const auto statistics = cache.statistics();
        check(statistics.native_class_tests > 0, "a dispatch site got class tests");
        check_equal(deoptimizations(statistics.native), std::uint64_t{10}, "each stick and ring leaves native code once");
        const auto weigh = function_named(image, "weigh");
        const auto* ir = native_ir(cache, weigh);
        check(ir != nullptr && ir->class_tested_dispatches == 1, "weigh's dispatch has class tests");
        check(ir != nullptr && inlines(*ir, function_named(image, "Square.weight")), "Square.weight is inlined into weigh");
        check(ir != nullptr && !inlines(*ir, function_named(image, "Stick.weight")) &&
                  !inlines(*ir, function_named(image, "Ring.weight")),
              "the receivers seen after compilation are not inlined");
        // The IR interpreter never has it replaced.
        if (cache.machine_code()) {
            // One run that leaves 32 times has the code replaced for all runs.
            const std::vector<std::string> more{"dispatch", "80"};
            for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, "dispatch of more", more);
            const auto* next = native_ir(cache, weigh);
            check(next != nullptr && next != ir, "weigh is built again");
            check(next != nullptr && std::ranges::none_of(next->states, [](const auto& state) { return state.outlined_target; }),
                  "and keeps every receiver in native code");
            check(next != nullptr && inlines(*next, function_named(image, "Square.weight")), "Square.weight is still inlined");
            const auto before = cache.statistics().native.exits;
            for (int run = 0; run < 4; ++run) compare_with_tier_0(image, cache, "dispatch after that", more);
            // The caller that has weigh inlined leaves at the first of them and
            // goes on in weigh's code; the heap can be full once.
            const auto left = cache.statistics().native.exits - before;
            check(left <= 4 * 2, "sticks and rings take the generic dispatch: " + std::to_string(left) + " exits");
        }
    }
    for (std::uint64_t limit = 1; limit <= 400; limit += 7) {
        compare_with_tier_0(image, cache, "dispatch with " + std::to_string(limit) + " steps", arguments,
                            [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
}

NEURA_TEST(tier3, a_second_dispatch_on_the_same_tag_keeps_the_checks_between_calls) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "repeated-dispatch.nra"});
    nvm::TierCache cache(image, inline_options(32));
    compare_with_tier_0(image, cache, "both methods on all three receivers", {"run"});
    if (thresholds_kept() && cache.machine_code() && t3::passes_enabled()) {
        const auto resolved = cache.program(function_named(image, "repeat"), std::uint64_t{1} << 40);
        check(resolved.region != nullptr, "repeat has a function program");
        auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        if (!code) code = cache.native_code(*resolved.region, t3::Variant::Standard);
        const auto* start = start_graph(image, code);
        check(start != nullptr, "repeat has a separate graph for the direct entry");
        const auto dispatches = [](const t3::Function& ir) {
            return std::count_if(ir.insts.begin(), ir.insts.end(),
                                 [](const t3::Inst& in) { return in.op == t3::Op::Dispatch; });
        };
        const auto& direct = start->ir;
        check(direct.pass_counts.contains("thread.dispatch"), "an earlier dispatch decided the next one");
        check_equal(dispatches(direct), std::ptrdiff_t{1}, "only one dispatch at the direct entry");
        check_equal(dispatches(code->ir), std::ptrdiff_t{2}, "a resume between the two calls needs both");
    }
    compare_with_tier_0(image, cache, "overflow between the two dispatches", {"overflow"});
    for (const auto limit : {120U, 159U, 400U, 719U, 1024U}) {
        compare_with_tier_0(image, cache, "dispatch under a step limit", {"run"},
                            [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
    for (unsigned frames = 1; frames <= 6; ++frames) {
        compare_with_tier_0(image, cache, "dispatch under a frame limit", {"run"},
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
}

NEURA_TEST(tier3, a_rare_inlined_call_resumes_before_the_call_and_backs_off_if_it_gets_hot) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "cold-call.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    const auto update = function_named(image, "update");
    const auto bonus = function_named(image, "bonus");
    auto options = inline_options(256);
    // Keep the hot run shorter than settlement. The back-off must help it
    // before a rebuild for the settled callee can.
    options.region_after = 128;
    nvm::TierCache cache(image, options);
    compare_with_tier_0(image, cache, "one early call and one late call", {});
    const auto* ir = native_ir(cache, caller);
    std::uint32_t off = nvr::absent;
    if (thresholds_kept() && cache.machine_code()) {
        check(ir && inlines(*ir, update), "the ordinary update is inline");
        if (!ir) return;
        for (const auto& in : ir->insts) {
            if (in.op != t3::Op::Deopt || in.state >= ir->states.size()) continue;
            const auto& state = ir->states[in.state];
            if (!state.outlined_call || state.function != update || state.caller >= ir->states.size() ||
                ir->states[state.caller].function != caller) continue;
            const auto& block = image.functions[update].blocks[state.block];
            if (block.exits.size() == 1 && block.exits[0].kind == nvr::ExitKind::Call &&
                block.exits[0].target == bonus) off = state.block;
        }
        check(off != nvr::absent, "the cold edge resumes at the bonus call");
    }
    const auto exits = [&] {
        const auto stats = cache.statistics();
        const auto found = stats.native_deopts.find({update, off});
        return found == stats.native_deopts.end() ? std::uint64_t{0} : found->second;
    };
    const auto before = exits();
    const auto* published = [&]() -> const t3::Program* {
        const auto resolved = cache.program(caller, std::uint64_t{1} << 40);
        if (!resolved.region) return nullptr;
        const auto* code = cache.native_code(*resolved.region, t3::Variant::SparseFrames);
        return code ? code : cache.native_code(*resolved.region, t3::Variant::Standard);
    }();
    check(!cache.pays_for_early_rebuild(1), "the runs so far pay for no early build");
    compare_with_tier_0(image, cache, "the rare call becomes hot", {"hot"});
    if (off != nvr::absent) {
        // The build that keeps the call was made all the same, and is paid
        // back before an early one.
        const auto operations = published->ir.insts.size();
        cache.note_run_steps(operations * nvm::TierCache::steps_per_rebuilt_operation);
        check(!cache.pays_for_early_rebuild(1), "the build that keeps the call counts");
        cache.note_run_steps(nvm::TierCache::steps_per_rebuilt_operation);
        check(cache.pays_for_early_rebuild(1), "with its own operations and no more");
        const auto hits = exits() - before;
        check(hits != 0 && hits < 64, "the run stopped repeatedly deoptimizing at the hot edge");
        const auto* kept = native_ir(cache, caller);
        check(kept && kept != ir && std::ranges::none_of(kept->states, [](const auto& state) { return state.outlined_call; }),
              "every run has code without that exit from now on");
        const auto after = exits();
        compare_with_tier_0(image, cache, "a later run", {"hot"});
        check_equal(exits(), after, "a later run does not stop at the edge again");
    }
    compare_with_tier_0(image, cache, "overflow in the resumed call", {"overflow"});
    compare_with_tier_0(image, cache, "settlement during a later run", {"hot"});
    if (off != nvr::absent) {
        const auto* next = native_ir(cache, caller);
        check(next && next != ir && inlines(*next, update), "the warm callee can use the shared rebuild");
        check(next && inlines(*next, bonus), "and is inlined itself, though its call was kept before");
        check(inlines(*ir, update), "the original code is still valid");
    }
    for (const unsigned limit : {4U, 8U, 16U, 24U, 32U, 64U, 144U, 1024U}) {
        compare_with_tier_0(image, cache, "step limit through the cold call", {"hot"},
                            [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
    for (unsigned frames = 1; frames <= 7; ++frames) {
        compare_with_tier_0(image, cache, "stack limit through the cold call", {"hot"},
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
}

// Code leaves out targets of a dispatch and rare calls. Where it is left at one
// kind often, the code that replaces it keeps that kind alone, also when other
// code has called the target of the rare call often meanwhile.
NEURA_TEST(tier3, code_left_at_a_late_class_goes_on_leaving_out_a_rare_call) {
    if (!programs_run() || !thresholds_kept() || nvm::tier_check_enabled() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-class-beside-call.nra"}, {}, false);
    const auto work = function_named(image, "work");
    struct Builds final : nvm::CompileObserver {
        explicit Builds(std::uint32_t function) : function(function) {}
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function && event.kind == "call_exit_rebuild") ++replaced;
        }
        const std::uint32_t function;
        std::atomic<int> replaced = 0;
    };
    const std::vector<std::string> usual{"3000", "3000", "3000", "0"};
    const std::vector<std::string> late{"3000", "2000", "3000", "0"};
    const std::vector<std::string> extras{"3000", "3000", "2000", "0"};
    for (const bool class_first : {true, false}) {
        const std::string label = class_first ? "the class first" : "the call first";
        auto options = inline_options(1024);
        options.region_after = 512;
        Builds builds(work);
        nvm::TierCache cache(image, options);
        if (!cache.machine_code()) return;
        cache.observe_compilation(&builds);
        const auto left_out = [&] {
            const auto* ir = native_ir(cache, work);
            std::string kinds;
            if (!ir) return std::string("no code");
            if (std::ranges::any_of(ir->states, [](const auto& state) { return state.outlined_target; })) kinds += "targets ";
            if (std::ranges::any_of(ir->states, [](const auto& state) { return state.outlined_call; })) kinds += "call";
            return kinds;
        };
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, label + ": as usual", usual);
        check_equal(left_out(), std::string("targets call"), label + ": what the first code leaves out");
        compare_with_tier_0(image, cache, label + ": other code calls its target more often than a rare one", {"0", "0", "0", "100"});
        compare_with_tier_0(image, cache, label + ": one becomes frequent", class_first ? late : extras);
        check_equal(left_out(), std::string(class_first ? "call" : "targets "), label + ": what the next code leaves out");
        check_equal(builds.replaced.load(), 1, label + ": built again once");
        const auto before = cache.statistics().native.exits;
        for (int run = 0; run < 4; ++run) compare_with_tier_0(image, cache, label + ": again", class_first ? late : extras);
        const auto exits = cache.statistics().native.exits - before;
        check(exits <= 4 * 4, label + ": it is no longer left often: " + std::to_string(exits));
        check_equal(builds.replaced.load(), 1, label + ": and stays");
        compare_with_tier_0(image, cache, label + ": then the other", class_first ? extras : late);
        check_equal(left_out(), std::string(), label + ": nothing is left out in the end");
        check_equal(builds.replaced.load(), 2, label + ": built again twice");
        for (int run = 0; run < 2; ++run) compare_with_tier_0(image, cache, label + ": both", {"3000", "1000", "1500", "0"});
        check_equal(builds.replaced.load(), 2, label + ": and not again");
    }
}

// The exits that retire a left-out call are fewer here than the runs that
// make its target count as warm: the new code still keeps the call.
NEURA_TEST(tier3, a_call_that_was_left_out_once_too_often_is_not_left_out_again) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "cold-call.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    auto options = inline_options(1024);
    options.region_after = 512;
    nvm::TierCache cache(image, options);
    const auto leaves_out = [&] {
        const auto* ir = native_ir(cache, caller);
        return ir && std::ranges::any_of(ir->states, [](const auto& state) { return state.outlined_call; });
    };
    for (int i = 0; i < 2; ++i) compare_with_tier_0(image, cache, "one early call and one late call", {});
    const bool compiled = thresholds_kept() && cache.machine_code();
    if (compiled) check(leaves_out(), "the call is left out at first");
    const auto exits = [&] {
        std::uint64_t all = 0;
        for (const auto& [at, count] : cache.statistics().native_deopts) {
            if (at.first == function_named(image, "update")) all += count;
        }
        return all;
    };
    const auto before = exits();
    compare_with_tier_0(image, cache, "the rare call becomes hot", {"hot"});
    if (!compiled) return;
    check(!leaves_out(), "the new code keeps the call");
    check(exits() - before >= 32 && exits() - before < 48, "one round of exits is enough: " + std::to_string(exits() - before));
}

// Threads whose runs share a cache meet the left-out call at the same time:
// one of them makes the new code, the others go on in the old code or in
// calls until it is there.
NEURA_TEST(tier3, runs_on_several_threads_share_the_code_that_keeps_a_rare_call) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "cold-call.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    const auto rare = run_captured(image, limits_at(0), std::nullopt, {});
    const auto hot = run_captured(image, limits_at(0), std::nullopt, {"hot"});
    for (int round = 0; round < 6; ++round) {
        auto options = inline_options(1024);
        options.region_after = 512;
        nvm::TierCache cache(image, options);
        for (int i = 0; i < 2; ++i) compare_with_tier_0(image, cache, "alone", {});
        std::vector<std::vector<Captured>> results(4);
        {
            std::vector<std::jthread> threads;
            for (auto& own : results) {
                threads.emplace_back([&] {
                    for (int i = 0; i < 4; ++i) {
                        own.push_back(run_captured(image, limits_at(2, &cache), std::nullopt, {"hot"}));
                        own.push_back(run_captured(image, limits_at(2, &cache), std::nullopt, {}));
                    }
                });
            }
        }
        for (const auto& own : results) {
            check_equal(own.size(), std::size_t{8}, "every run ended");
            for (std::size_t i = 0; i < own.size(); ++i) check_same(own[i], i % 2 == 0 ? hot : rare, "beside other threads");
        }
        if (!thresholds_kept() || !cache.machine_code()) continue;
        const auto* ir = native_ir(cache, caller);
        check(ir && std::ranges::none_of(ir->states, [](const auto& state) { return state.outlined_call; }),
              "the code of all runs keeps the call");
    }
}

NEURA_TEST(tier3, a_rare_call_of_a_small_function_is_inlined_rather_than_left_out) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "rare-call.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    const auto bonus = function_named(image, "bonus");
    auto options = inline_options(256);
    options.region_after = 128;
    nvm::TierCache cache(image, options);
    compare_with_tier_0(image, cache, "one early call and one late call", {});
    if (thresholds_kept() && cache.machine_code()) {
        const auto* ir = native_ir(cache, caller);
        check(ir && inlines(*ir, function_named(image, "update")), "the ordinary update is inline");
        check(ir && inlines(*ir, bonus), "and so is what it rarely calls");
        check(ir && std::ranges::none_of(ir->states, [](const auto& state) { return state.outlined_call; }),
              "no call is left out");
    }
    compare_with_tier_0(image, cache, "the rare call becomes hot", {"hot"});
}

NEURA_TEST(tier3, property_dispatch_through_adapters_accessors_and_overrides_is_inlined_like_a_method) {
    // docs/design/Records030.md, Lowering and artifacts: an interface property
    // read is a dispatch site of the hidden getter, a generated field adapter
    // reads one field, and a virtual accessor dispatches to its override, so
    // tier 3's guarded inlining applies under its existing limits. Every case
    // matches tier 0, natively and on the tier 3 interpreter, at every step
    // limit; a nil receiver traps where tier 0 traps.
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "properties.nra"});
    const auto reference = run_captured(image, limits_at(0), std::nullopt, {"all", "30"});
    check_equal(reference.output, std::string{"adapter 930\nmixed 495930\nvirtual 3870\n"}, "tier 0 output");
    for (const bool interpreted : {false, true}) {
        for (const char* kind : {"adapter", "mixed", "virtual", "nil", "all"}) {
            auto options = inline_options();
            if (interpreted) options.tier3 = nvm::TierOptions::Tier3::Interp;
            nvm::TierCache cache(image, options);
            const std::string label = std::string(kind) + (interpreted ? " on the interpreter" : "");
            compare_with_tier_0(image, cache, label, {kind, "40"});
            for (std::uint64_t limit = 1; limit <= 600; limit += 37) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", {kind, "40"},
                                    [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
        }
    }
    if (!thresholds_kept()) return;
    nvm::TierCache cache(image, inline_options());
    compare_with_tier_0(image, cache, "adapter", {"adapter", "40"});
    const auto* ir = native_ir(cache, function_named(image, "measure"));
    check(ir != nullptr, "measure is a native program");
    if (ir != nullptr) {
        check(inlines(*ir, function_named(image, "Box.$get_size")), "the generated getter adapter is inlined");
        check(inlines(*ir, function_named(image, "Box.$set_size")), "the generated setter adapter is inlined");
    }
}

NEURA_TEST(tier3, a_closure_call_and_a_single_implementation_are_inlined) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    for (const auto& [kind, caller] : std::vector<std::pair<std::string, std::string>>{{"closure", "apply"}, {"single", "single"}}) {
        nvm::TierCache cache(image, inline_options());
        compare_with_tier_0(image, cache, kind, {kind, "30"});
        if (!thresholds_kept()) continue;
        const auto* ir = native_ir(cache, function_named(image, caller));
        check(ir != nullptr, kind + ": " + caller + " is a native program");
        if (ir == nullptr) continue;
        // The callee of the dispatch's call exit is an inlined frame.
        const auto& program = *ir->programs.front();
        std::set<std::uint32_t> targets;
        for (const auto& op : program.code) {
            if (op.code != nvm::tier2::Code::Dispatch) continue;
            for (unsigned e = 0; e < op.width; ++e) {
                for (auto pc = program.operands[op.other + e]; pc < program.code.size(); ++pc) {
                    const auto& next = program.code[pc];
                    if (next.code == nvm::tier2::Code::Call) targets.insert(next.a);
                    if (next.code == nvm::tier2::Code::Call || next.code == nvm::tier2::Code::Deopt) break;
                }
            }
        }
        check(!targets.empty(), kind + ": " + caller + " has a dispatch");
        check(std::any_of(targets.begin(), targets.end(), [&](std::uint32_t f) { return inlines(*ir, f); }),
              kind + ": the dispatch's callee is inlined");
    }
}

NEURA_TEST(tier3, a_program_waits_for_callees_that_are_warming_up_and_not_for_callees_that_stopped_running) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = inline_image(environment);
    {
        // `twist` has no program of its own when `sparse` reaches its
        // threshold (its blocks arrive once per four iterations, and 40
        // times before a program forms), but it runs steadily: the build waits
        // for it and inlines it.
        auto options = inline_options(100);
        options.region_after = 40;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, "sparse calls", {"sparse", "3000"});
        const auto* ir = native_ir(cache, function_named(image, "sparse"));
        check(ir != nullptr, "sparse is a native program");
        check(ir != nullptr && inlines(*ir, function_named(image, "twist")), "twist, still warming up at the threshold, is inlined");
    }
    {
        // `twist` ran once and never again: `cold` waits two checks (an
        // eighth of the threshold each, 200 arrivals) for it, not the longest
        // wait (16 times the threshold, 12800 arrivals; the run makes 1200).
        auto options = inline_options(800);
        options.region_after = 40;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, "cold callee", {"cold", "1200"});
        check(native_ir(cache, function_named(image, "cold")) != nullptr,
              "a callee that stopped running delays the native program by two checks");
    }
    {
        // `twist` runs every fourth iteration and has no program of its own
        // for the whole run (its blocks reach the region threshold, 500, only
        // after 2000 iterations; `sparse`'s program forms after 500): each
        // check sees it running, and the build goes ahead at the longest wait
        // (16 times the threshold of 50, 800 arrivals), about iteration 1300.
        // The run makes 1700.
        auto options = inline_options(50);
        options.region_after = 500;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, "callee that is still warming up", {"sparse", "1700"});
        check(native_ir(cache, function_named(image, "sparse")) != nullptr,
              "the wait for a callee that keeps running but has no program is bounded");
    }
}

// Counts the second builds of each function, made once its callees settled.
struct SecondBuilds final : nvm::CompileObserver {
    std::map<std::uint32_t, int> first, second;
    void compilation(const nvm::CompileEvent& event) noexcept override {
        if (event.kind == "initial") ++first[event.function];
        if (event.kind == "settlement_rebuild") ++second[event.function];
    }
};

NEURA_TEST(tier3, a_caller_is_compiled_again_for_calls_in_loops_and_waits_for_the_others) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "second-builds.nra"}, {}, false);
    auto options = inline_options(100);
    options.region_after = 128;
    nvm::TierCache cache(image, options);
    SecondBuilds builds;
    cache.observe_compilation(&builds);
    compare_with_tier_0(image, cache, "second builds", {});
    if (!thresholds_kept() || !cache.machine_code()) return;
    const auto check_builds = [&](const char* name, int second, const char* what) {
        const auto function = function_named(image, name);
        check(builds.first[function] > 0, std::string(name) + " is compiled");
        check_equal(builds.second[function], second, what);
    };
    check_builds("steps_only", 1, "a call in a loop is a reason to compile the caller again");
    check_builds("with_finish", 0, "a call made once is no reason, though its callee has settled");
    check_builds("with_setup", 0, "a callee called once that has not settled is waited for");
}

// A call that two paths reach in an inlined caller has two block counts of
// that caller. Only the innermost frame's count is read, so the code needs no
// value that joins them. With one, the machine code was refused.
NEURA_TEST(tier3, a_call_that_two_threaded_paths_reach_keeps_its_machine_code) {
    if (!programs_run() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "two-counts.nra"}, {}, false);
    struct Refused final : nvm::CompileObserver {
        std::map<std::uint32_t, int> functions;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.outcome == "rejected" || event.kind == "entry_zero_fallback") ++functions[event.function];
        }
    };
    for (const auto* mode : {"near", "far"}) {
        nvm::TierCache cache(image, inline_options(20));
        Refused refused;
        cache.observe_compilation(&refused);
        compare_with_tier_0(image, cache, mode, {mode});
        const auto steps = run_captured(image, limits_at(0), std::nullopt, {mode}).result.steps;
        for (std::uint64_t limit = 1; limit <= steps + 1; limit += limit + 100 > steps ? 1 : 211) {
            compare_with_tier_0(image, cache, std::string(mode) + " with " + std::to_string(limit) + " steps", {mode},
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        if (!thresholds_kept() || !cache.machine_code()) continue;
        const auto caller = function_named(image, "called");
        check_equal(refused.functions[caller], 0, std::string(mode) + ": no code is refused");
        const auto* ir = native_ir(cache, caller);
        check(ir != nullptr && inlines(*ir, function_named(image, "place")) && inlines(*ir, function_named(image, "weight")),
              std::string(mode) + ": both callees are inlined");
        const auto region = cache.program(caller, std::uint64_t{1} << 40).region;
        bool threaded = false;
        for (unsigned v = 0; region != nullptr && v < t3::variant_count; ++v) {
            const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
            if (code == nullptr || !code->machine) continue;
            const auto& start = code->function_entry ? code->function_entry->ir : code->ir;
            threaded = threaded || start.pass_counts.contains("thread.branch");
        }
        check(threaded, std::string(mode) + ": a path is sent on");
    }
}

// The code without a loop's preflights belongs to a cache as well as the code
// that keeps a call once left out. A function that needs both gets the former
// again only after its own code was replaced, in whichever order they come.
NEURA_TEST(tier3, a_function_with_a_failed_preflight_and_a_hot_rare_call_is_built_a_bounded_number_of_times) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "two-replacements.nra"}, {}, false);
    const auto caller = function_named(image, "accumulate");
    struct Builds final : nvm::CompileObserver {
        std::uint32_t function = 0;
        std::map<std::string, int> kinds;
        void compilation(const nvm::CompileEvent& event) noexcept override {
            if (event.function == function) ++kinds[std::string(event.kind)];
        }
    };
    using Modes = std::vector<std::string>;
    for (const auto& modes : {Modes{"below"}, Modes{"below", "hot"}, Modes{"hot", "below"}, Modes{"both"}, Modes{"below", "hot", "both"}}) {
        std::string label;
        for (const auto& mode : modes) label += mode + " ";
        auto options = inline_options(1024);
        options.region_after = 512;
        nvm::TierCache cache(image, options);
        Builds builds;
        builds.function = caller;
        cache.observe_compilation(&builds);
        for (int i = 0; i < 2; ++i) compare_with_tier_0(image, cache, label + "warm", {});
        const auto all = [&](int rounds) {
            for (int round = 0; round < rounds; ++round) {
                for (const auto& mode : modes) compare_with_tier_0(image, cache, label + mode, {mode});
                compare_with_tier_0(image, cache, label + "neither", {});
            }
        };
        all(3);
        if (modes == Modes{"below"} && thresholds_kept() && !nvm::tier_check_enabled() && cache.machine_code() && t3::passes_enabled()) {
            // Only the loop's guards failed. The function's own code still
            // leaves the call out, the code without the guards never does.
            const auto kinds = builds.kinds;
            const auto* program = cache.program(caller, 0).region;
            check(program != nullptr, "the function has a program");
            const auto leaves_out = [](const t3::Program& code) {
                return std::ranges::any_of(code.ir.states, [](const auto& state) { return state.outlined_call; });
            };
            bool compared = false;
            for (unsigned i = 0; i < t3::variant_count; ++i) {
                const auto variant = static_cast<t3::Variant>(i);
                const auto* own = cache.native_code(*program, variant);
                if (own == nullptr || !leaves_out(*own)) continue;
                const auto known = cache.checked_native(*program, variant, {});
                check(known.ready && known.code != nullptr, "the code without the guards is made");
                check(!leaves_out(*known.code), "the code without the guards keeps the rare call");
                compared = true;
            }
            check(compared, "the function's own code leaves the rare call out");
            check(builds.kinds == kinds, "asking for the code builds nothing");
            continue;
        }
        // One run in 32 starts with the preflights again, and makes the loop
        // entries of the function's own code: one is before and one after this.
        all(15);
        const auto settled = builds.kinds;
        all(18);
        if (!thresholds_kept() || nvm::tier_check_enabled() || !cache.machine_code() || !t3::passes_enabled()) continue;
        auto& kinds = builds.kinds;
        check(kinds == settled, label + ": later runs build nothing");
        check_equal(kinds["initial"], 1, label + ": first builds");
        // After a failed preflight the next run starts in code that leaves no
        // call out. The function's own code is then replaced because the
        // callee has settled, not because a run left it at the call.
        const bool failed_first = modes.front() == "below";
        check_equal(kinds["call_exit_rebuild"], failed_first ? 0 : 1, label + ": builds that keep the call");
        check(!failed_first || kinds["settlement_rebuild"] == 1, label + ": one build for the settled callee");
        const auto* own_code = native_ir(cache, caller);
        check(own_code != nullptr && std::ranges::none_of(own_code->states, [](const t3::FrameState& state) {
                  return state.outlined_call;
              }), label + ": the function's own code leaves no call out");
        const int own = kinds["call_exit_rebuild"] + kinds["settlement_rebuild"];
        check(own <= 3, label + ": the function's own code is replaced three times at most");
        check(kinds["backoff_rebuild"] >= 1 && kinds["backoff_rebuild"] <= 1 + own,
              label + ": one build for the loop, and one more at most for each new code of the function: " +
                  std::to_string(kinds["backoff_rebuild"]));
    }
}

// Thresholds at which a callee that has not run, or ran a few times, is open
// when its caller is compiled.
nvm::TierOptions open_options() {
    auto options = inline_options(100);
    options.region_after = 40;
    return options;
}

nvr::Image open_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "open-callees.nra"});
}

std::uint64_t open_refusals(const nvm::TierCache& cache) {
    const auto refusals = cache.statistics().native_inline_refusals;
    const auto found = refusals.find("callee program not settled");
    return found == refusals.end() ? 0 : found->second;
}

NEURA_TEST(tier3, a_callee_with_a_loop_on_a_rare_branch_does_not_keep_its_caller_out_of_a_loop) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "rare-loop.nra"});
    const auto work = function_named(image, "work"), step = function_named(image, "step");
    // The branch is never taken, always was, or is only in later runs.
    using Arguments = std::vector<std::string>;
    for (const auto& runs : {std::vector<Arguments>{{"0", "60"}}, std::vector<Arguments>{{"60", "60"}},
                             std::vector<Arguments>{{"0", "60"}, {"60", "0"}, {"0", "60"}}}) {
        nvm::TierCache cache(image, open_options());
        std::string label;
        for (const auto& arguments : runs) {
            label += arguments[0] + "/" + arguments[1] + " ";
            compare_with_tier_0(image, cache, label, arguments);
        }
        if (!thresholds_kept() || nvm::tier_check_enabled()) continue;
        const auto* ir = native_ir(cache, work);
        check(ir != nullptr && inlines(*ir, step), label + ": the call in the loop is inlined");
    }
}

NEURA_TEST(tier3, callees_that_did_not_run_match_tier_0_whenever_they_begin_to) {
    if (!programs_run()) return;
    const auto image = open_image(environment);
    for (const auto& [kind, turns] : std::vector<std::pair<std::string, int>>{
             {"nested", 600}, {"direct", 600}, {"behind", 600}, {"circle", 600}, {"trap", 600}, {"beside", 600},
             {"crowd", 300}, {"costly", 300}, {"chase", 300}, {"pursue", 300}, {"split", 300},
             {"copies", 130}, {"bulky", 300}, {"touch", 300}, {"distant", 300},
             {"within", 900}, {"ahead", 300}, {"both", 600}}) {
        // Never, late, soon after the caller was compiled, and from the start.
        for (const auto& late : {std::string("5000"), std::to_string(turns - 10), std::to_string(turns / 2), std::string("0")}) {
            const std::vector<std::string> arguments{kind, std::to_string(turns), late};
            const auto label = kind + " from " + late;
            nvm::TierCache cache(image, open_options());
            for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label, arguments);
            const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
            const auto stride = std::max<std::uint64_t>(1, steps / 6) | 1;
            for (std::uint64_t limit = 1; limit <= steps + stride; limit += stride) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                                    [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
            // Every step at the end: of a trap, inside the callee.
            for (std::uint64_t limit = steps - std::min<std::uint64_t>(steps - 1, 6); limit <= steps + 1; ++limit) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                                    [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
            for (std::uint32_t frames = 1; frames <= 5; ++frames) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(frames) + " frames", arguments,
                                    [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
            }
        }
    }
}

NEURA_TEST(tier3, a_callee_that_did_not_run_is_inlined_where_its_call_is_in_the_way) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = open_image(environment);
    const auto rare = function_named(image, "rare");
    {
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "nested", {"nested", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "nested"));
        check(ir != nullptr && inlines(*ir, function_named(image, "pick")) && inlines(*ir, rare),
              "nested: the function is inlined with the callee that kept it out");
        check(ir != nullptr && ir->pass_counts.contains("inline.open"), "nested: the callee was open");
    }
    {
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "direct", {"direct", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "direct"));
        check(ir != nullptr && inlines(*ir, function_named(image, "slight")), "direct: the call in the loop is inlined");
    }
    {
        // Nothing is won: no program is formed for them.
        for (const auto& [kind, callee] : std::vector<std::pair<std::string, std::string>>{{"behind", "after"}, {"circle", "ping"}}) {
            auto options = open_options();
            nvm::TierCache cache(image, options);
            compare_with_tier_0(image, cache, kind, {kind, "2000", "5000"});
            options.native_inlining = false;
            nvm::TierCache plain(image, options);
            compare_with_tier_0(image, plain, kind, {kind, "2000", "5000"});
            const auto* ir = native_ir(cache, function_named(image, kind));
            check(ir != nullptr && !inlines(*ir, function_named(image, callee)), kind + ": the call stays");
            check(open_refusals(cache) > 0, kind + ": for its callee did not run");
            check_equal(cache.statistics().programs, plain.statistics().programs, kind + ": no program is formed for it");
        }
    }
}

NEURA_TEST(tier3, callees_that_did_not_run_leave_the_room_to_one_that_runs) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = open_image(environment);
    // The programs formed for `kind`, against a cache that inlines nothing.
    const auto formed = [&](const nvm::TierCache& cache, const std::string& kind) {
        auto options = open_options();
        options.native_inlining = false;
        nvm::TierCache plain(image, options);
        compare_with_tier_0(image, plain, kind + " without inlining", {kind, "2000", "5000"});
        return cache.statistics().programs - plain.statistics().programs;
    };
    {
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "crowd", {"crowd", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "crowd"));
        check(ir != nullptr && inlines(*ir, function_named(image, "wide7")), "crowd: the callee that runs is inlined");
        for (unsigned k = 0; k < 7 && ir != nullptr; ++k) {
            check(!inlines(*ir, function_named(image, "wide" + std::to_string(k))), "crowd: a large one that did not run is not");
        }
        // No proof is made for them either: that is what takes long.
        check_equal(formed(cache, "crowd"), std::uint64_t{0}, "crowd: no program is formed for them");
        auto options = open_options();
        options.native_inlining = false;
        nvm::TierCache plain(image, options);
        compare_with_tier_0(image, plain, "crowd without inlining", {"crowd", "2000", "5000"});
        check_equal(cache.statistics().attempted, plain.statistics().attempted, "crowd: and nothing is proved for them");
    }
    {
        // Three cheap ones are still more than is proved for one program.
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "costly", {"costly", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "costly"));
        unsigned inlined = 0;
        for (unsigned k = 0; k < 3 && ir != nullptr; ++k) {
            inlined += inlines(*ir, function_named(image, "costly" + std::to_string(k)));
        }
        check_equal(inlined, 2U, "costly: two of the callees that did not run are inlined");
        check_equal(formed(cache, "costly"), std::uint64_t{2}, "costly: and no program is formed for the third");
    }
    {
        // Functions of many blocks are not formed for the root to refuse.
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "chase", {"chase", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "chase"));
        check(ir != nullptr, "chase: it has native code");
        for (unsigned k = 0; k < 7 && ir != nullptr; ++k) {
            check(!inlines(*ir, function_named(image, "chase" + std::to_string(k))), "chase: a large one that did not run is not inlined");
        }
        check_equal(formed(cache, "chase"), std::uint64_t{0}, "chase: no program is formed for them");
    }
    {
        // Below a small function they are tried. Programs come out of 64
        // image blocks, also with nothing to prove.
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "pursue", {"pursue", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "pursue"));
        check(ir != nullptr, "pursue: it has native code");
        std::uint64_t blocks = 0, pairs = 0;
        for (unsigned k = 0; k < 7; ++k) {
            for (const auto name : {"follow", "chase"}) {
                blocks += image.functions[function_named(image, name + std::to_string(k))].blocks.size();
            }
            if (blocks <= 64) ++pairs;
        }
        check(pairs > 0 && pairs < 7, "pursue: the room is for some of them");
        check_equal(formed(cache, "pursue"), 2 * pairs, "pursue: the programs formed");
    }
    {
        // Every copy of `hold` brings the callee that did not run with it.
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "copies", {"copies", "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, "copies"));
        check(ir != nullptr && inlines(*ir, function_named(image, "broad")), "copies: the callee that did not run is inlined");
        check(ir != nullptr && inlines(*ir, function_named(image, "wide7")), "copies: and so is the one that runs after them");
        check(cache.statistics().native_inline_refusals.contains("caller growth limit"), "copies: not in every copy");
    }
    // A large function keeps its call, and a tall callee is not worth its
    // program, neither to a loop that calls it nor to a small function.
    for (const auto& [kind, callee] : std::vector<std::pair<std::string, std::string>>{
             {"bulky", "large"}, {"touch", "tall"}, {"distant", "reach"}}) {
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, kind, {kind, "2000", "5000"});
        const auto* ir = native_ir(cache, function_named(image, kind));
        check(ir != nullptr && !inlines(*ir, function_named(image, callee)), kind + ": " + callee + " keeps its call");
        check_equal(formed(cache, kind), std::uint64_t{0}, kind + ": no program is formed for it");
    }
}

// A block of a callee that did not run has a hint that is wrong: the program
// formed early would not be whole. It is not kept, and the callee gets its
// program by running, as without that attempt.
NEURA_TEST(tier3, a_callee_that_did_not_run_and_has_a_wrong_hint_gets_its_program_by_running) {
    if (!programs_run() || !thresholds_kept()) return;
    auto image = open_image(environment);
    const auto forked = function_named(image, "forked");
    const auto other = function_named(image, "forked_too");
    const auto forms = lift::decode_hints(image);
    std::vector<lift::BlockHint> hints;
    unsigned wrong = 0;
    for (const auto& [key, form] : forms) {
        auto used = form;
        if (key.first == forked) {
            const auto found = forms.find({other, key.second});
            check(found != forms.end(), "both functions have a hint for the block");
            if (found == forms.end()) return;
            used = found->second;
            wrong += lift::encode_hints({{0, 0, *used}}).data != lift::encode_hints({{0, 0, *form}}).data;
        }
        hints.push_back({key.first, key.second, *used});
    }
    check_equal(wrong, 1U, "one hint is wrong");
    lift::strip_hints(image);
    image.other_sections.push_back(lift::encode_hints(std::move(hints)));
    std::ranges::sort(image.other_sections, {}, &nvr::RawSection::tag);
    image = nvr::load(nvr::encode(image));
    for (const std::string late : {"5000", "1000"}) {
        nvm::TierCache cache(image, open_options());
        compare_with_tier_0(image, cache, "split from " + late, {"split", "2000", late});
        auto options = open_options();
        options.native_inlining = false;
        nvm::TierCache plain(image, options);
        compare_with_tier_0(image, plain, "split without inlining from " + late, {"split", "2000", late});
        check_equal(cache.statistics().hints_rejected, std::uint64_t{1}, "from " + late + ": the wrong hint is rejected");
        check_equal(cache.statistics().programs, plain.statistics().programs,
                    "from " + late + ": the programs are those formed by running");
        const auto* ir = native_ir(cache, function_named(image, "split"));
        check(ir != nullptr && !ir->pass_counts.contains("inline.open"), "from " + late + ": the callee is not inlined early");
    }
}

NEURA_TEST(tier3, a_caller_that_kept_its_call_is_compiled_again_once_the_callee_runs) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = open_image(environment);
    const auto after = function_named(image, "after");
    const auto behind = function_named(image, "behind");
    nvm::TierCache cache(image, open_options());
    compare_with_tier_0(image, cache, "behind", {"behind", "2000", "5000"});
    const auto* first = native_ir(cache, behind);
    check(first != nullptr && !inlines(*first, after), "the call behind the loop stays");
    // Another caller has its program formed. It has still not run.
    compare_with_tier_0(image, cache, "another", {"another", "2000", "5000"});
    const auto* another = native_ir(cache, function_named(image, "another"));
    check(another != nullptr && inlines(*another, after), "the call in the loop is inlined");
    check(native_ir(cache, behind) == first, "a program formed for one caller compiles no other again");
    compare_with_tier_0(image, cache, "twice", {"twice", "2000", "0"});
    const auto* second = native_ir(cache, behind);
    check(second != nullptr && second != first && inlines(*second, after), "the caller is compiled again once the callee runs");
}

// Inlined where it is called, a callee may never run by itself: nothing that
// inlines the function with the call waits for it then.
NEURA_TEST(tier3, a_callee_inlined_in_a_function_is_settled_for_the_functions_that_inline_that) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = open_image(environment);
    const auto after = function_named(image, "after");
    const auto holder = function_named(image, "holder");
    const auto within = function_named(image, "within");
    for (const std::string kind : {"within", "ahead"}) {
        nvm::TierCache cache(image, open_options());
        const auto native = [&](std::uint32_t function) { return native_ir(cache, function); };
        if (kind == "within") {
            compare_with_tier_0(image, cache, "within, the caller first", {kind, "190", "5000"});
            check(native(holder) == nullptr, "within: the function with the call has no code yet");
            check(native(within) != nullptr && !inlines(*native(within), holder), "within: it is not inlined yet");
        }
        compare_with_tier_0(image, cache, kind, {kind, "3000", "5000"});
        check(native(holder) != nullptr && inlines(*native(holder), after), kind + ": the callee is inlined where it is called");
        check(native(within) != nullptr && inlines(*native(within), holder) && inlines(*native(within), after),
              kind + ": and with that function in its caller");
    }
    // A call the function itself keeps runs the callee: it is waited for.
    nvm::TierCache cache(image, open_options());
    const auto both = function_named(image, "both");
    compare_with_tier_0(image, cache, "both", {"both", "2000", "5000"});
    const auto* first = native_ir(cache, both);
    check(first != nullptr && inlines(*first, after), "both: the call in the loop is inlined");
    compare_with_tier_0(image, cache, "both, twice", {"twice", "2000", "0"});
    check(native_ir(cache, both) != first, "both: compiled again once the callee runs, for the call behind the loop");
}

NEURA_TEST(tier3, native_calls_enter_their_callee_from_its_cell_and_a_program_formed_again_clears_the_cell) {
    if (!programs_run() || !thresholds_kept()) return;
    const auto image = inline_image(environment);
    {
        // `descend` calls itself: a call that is no inlined. Machine code
        // enters the callee from its cell, as deep as its stack allows, and past
        // it and at every frame limit through the helper.
        auto options = inline_options();
        options.tier3 = nvm::TierOptions::Tier3::Native;
        nvm::TierCache cache(image, options);
        const util::stack_bounds::Narrow narrow(std::uintptr_t{8} << 10);
        compare_with_tier_0(image, cache, "descend", {"descend", "2000"});
        for (const std::uint32_t frames : {200U, 255U, 256U, 257U, 258U, 300U, 1000U}) {
            compare_with_tier_0(image, cache, "descend with " + std::to_string(frames) + " frames", {"descend", "2000"},
                                [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
        const auto counts = cache.statistics().native;
        if (cache.machine_code()) {
            check(counts.cell_entries > 0, "descend: native calls entered from the callee's cell");
            check(counts.helper_entries > 0, "descend: the helper entered the callee at first and where the stack was spent");
        } else {
            check_equal(counts.cell_entries, std::uint64_t{0}, "no cell entries on the IR interpreter");
        }
    }
    {
        // `fall` recurses, and its program is formed again once the branch
        // its first program stubs has run: the cell of the first program is
        // cleared, and the helper enters the new program's native code.
        auto options = inline_options(4);
        options.program_proofs = 0;
        options.tier3 = nvm::TierOptions::Tier3::Native;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, "refresh", {"refresh", "3000"});
        const auto statistics = cache.statistics();
        check(statistics.refreshed > 0, "refresh: a program was formed again");
        if (cache.machine_code()) {
            // A call with a native frame enters from the cell too.
            check(statistics.native.cell_entries + statistics.native.native_calls > 0,
                  "refresh: native calls entered from cells");
            check(statistics.native.helper_entries >= 2, "refresh: the helper entered the callee again after its program changed");
        }
    }
}

NEURA_TEST(tier3, profile_runs_use_a_variant_that_inlines_nothing_and_keep_function_steps) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    for (const auto* kind : {"calls", "closure", "dispatch"}) {
        const std::vector<std::string> arguments{kind, "12"};
        nvm::TierCache profiled(image, inline_options());
        const auto reference = run_captured(image, limits_at(0, nullptr, true), std::nullopt, arguments);
        check(!reference.result.function_steps.empty(), std::string(kind) + ": the reference has function steps");
        check_same(run_captured(image, limits_at(2, &profiled, true), std::nullopt, arguments), reference,
                   std::string(kind) + " with --profile");
        const auto with_profile = profiled.statistics();
        check(with_profile.native_programs > 0 && with_profile.native.steps > 0,
              std::string(kind) + ": native programs ran under --profile");
        check_equal(with_profile.native_inlined, std::uint64_t{0}, std::string(kind) + ": the profile variant inlines nothing");
        // The same cache, without --profile: the standard variant inlines.
        run_captured(image, limits_at(2, &profiled), std::nullopt, arguments);
        check(!thresholds_kept() || profiled.statistics().native_inlined > 0,
              std::string(kind) + ": the standard variant inlines");
        // And --profile again uses its own variant.
        check_same(run_captured(image, limits_at(2, &profiled, true), std::nullopt, arguments), reference,
                   std::string(kind) + " with --profile after the standard variant");
    }
}

NEURA_TEST(tier3, the_statistics_line_counts_inlined_calls_and_dispatch_sites_with_class_tests) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    nvm::TierCache cache(image, inline_options(4));
    run_captured(image, limits_at(2, &cache), std::nullopt, {"dispatch", "10"});
    const auto statistics = cache.statistics();
    check(!thresholds_kept() || (statistics.native_inlined > 0 && statistics.native_class_tests > 0),
          "calls and a dispatch site were inlined");
    const auto text = nvm::describe(statistics);
    check(text.find(std::to_string(statistics.native_inlined) + " calls inlined, " +
                    std::to_string(statistics.native_class_tests) + " dispatch sites with class tests, ") !=
              std::string::npos,
          "the native line counts them: " + text);
    // Without inlining, both are zero.
    auto options = inline_options(4);
    options.native_inlining = false;
    nvm::TierCache plain(image, options);
    run_captured(image, limits_at(2, &plain), std::nullopt, {"dispatch", "10"});
    const auto none = nvm::describe(plain.statistics());
    check(none.find(" bytes of code, 0 calls inlined, 0 dispatch sites with class tests, ") != std::string::npos,
          "the native line counts nothing without inlining: " + none);
}

// A user method with many blocks, called through a dispatch that has one target. A dispatch with several targets
// inlines callees of at most eight blocks (max_dispatch_blocks in src/nvm/tier3_inline.cpp); one target allows a
// larger callee. The block count is read from the standalone native program, so a change to the fixture that
// shrinks the method fails the premise here instead of passing without testing the allowance.
NEURA_TEST(tier3, a_monomorphic_dispatch_callee_above_the_dispatch_block_limit_is_inlined) {
    if (!programs_run()) return;
    constexpr std::size_t dispatch_block_limit = 8;
    const auto image = build_program({backend_dir(environment) / "tier" / "large-dispatch-callee.nra"});
    const auto score = function_named(image, "Banded.score");
    const auto caller = function_named(image, "total");
    const std::vector<std::string> args{"300"};
    const auto reference = run_captured(image, limits_at(0), std::nullopt, args);
    check(reference.result.completed, "the program completes at tier 0");

    auto options = inline_options();
    nvm::TierCache cache(image, options);
    options.native_inlining = false;
    nvm::TierCache plain(image, options);
    for (auto* current : {&cache, &plain}) {
        const auto mode = std::string(current == &cache ? "with" : "without") + " inlining";
        for (int run = 0; run < 3; ++run) {
            const auto outcome = run_captured(image, limits_at(2, current), std::nullopt, args);
            check_same(outcome, reference, mode);
        }
    }
    if (!thresholds_kept() || !cache.machine_code()) return;

    const auto* standalone = native_ir(plain, score);
    check(standalone != nullptr, "the large method has a native program");
    if (standalone != nullptr) {
        check(standalone->region->blocks.size() > dispatch_block_limit + 12,
              "the method is far above the dispatch block limit: " +
                  std::to_string(standalone->region->blocks.size()) + " blocks");
    }
    check(cache.statistics().native_inlined > 0, "calls were inlined");
    check_equal(plain.statistics().native_inlined, std::uint64_t{0}, "nothing is inlined with inlining off");
    const auto* ir = native_ir(cache, caller);
    check(ir != nullptr, "the caller has a native program");
    if (ir != nullptr) {
        check(inlines(*ir, score), "Banded.score is inlined into its monomorphic caller");
        const bool keeps_dispatch = std::any_of(ir->insts.begin(), ir->insts.end(), [&](const t3::Inst& inst) {
            return inst.op == t3::Op::Dispatch && inst.origin_function == caller &&
                   inst.imm < ir->dispatch_tables.size() && ir->dispatch_tables[inst.imm].exits.size() == 1;
        });
        check(keeps_dispatch, "the inlined callee stays behind a monomorphic dispatch");
    }
}

NEURA_TEST(tier3, a_guarded_append_run_inlines_its_short_arm_and_replays_its_long_arm) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier" / "guarded-string-append.nra"});
    const auto append = function_named(image, "StringBuilder.append");
    const auto caller = function_named(image, "append_many");
    const auto& blocks = image.functions[append].blocks;
    const auto guarded = std::find_if(blocks.begin(), blocks.end(), [](const nvr::Block& block) {
        return block.exits.size() == 2 &&
               std::any_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& exit) {
                   return exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::AppendRun;
               }) &&
               std::any_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& exit) {
                   return exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::AppendElement;
               });
    });
    check(guarded != blocks.end(), "the exported image has a guarded AppendRun and AppendElement");
    if (guarded == blocks.end()) return;
    const auto append_block = static_cast<std::uint32_t>(guarded - blocks.begin());

    auto options = inline_options();
    nvm::TierCache cache(image, options);
    options.native_inlining = false;
    nvm::TierCache plain(image, options);
    const auto compare = [&](const std::vector<std::string>& args, const Captured& expected,
                             const std::string& label, const Adjust& adjust = {}) {
        for (auto* current : {&cache, &plain}) {
            auto limits = limits_at(2, current);
            if (adjust) adjust(limits);
            const auto outcome = run_captured(image, limits, std::nullopt, args);
            const auto mode = label + (current == &cache ? " with inlining" : " without inlining");
            check_same(outcome, expected, mode);
            check_equal(outcome.requests.size(), expected.requests.size(), mode + " captured requests");
            for (std::size_t i = 0; i < std::min(outcome.requests.size(), expected.requests.size()); ++i) {
                check_same_request(outcome.requests[i], expected.requests[i], mode);
            }
        }
    };
    const auto append_deopts = [&] {
        const auto stats = cache.statistics();
        const auto count = stats.native_deopts.find({append, append_block});
        return count == stats.native_deopts.end() ? std::uint64_t{0} : count->second;
    };

    const std::vector<std::string> short_args{"direct", std::string(15, 's')};
    const std::vector<std::string> long_args{"direct", std::string(16, 'l')};
    const auto short_reference = run_captured(image, limits_at(0), std::nullopt, short_args);
    // Make the caller and callee hot before distinguishing their two arms.
    for (int run = 0; run < 3; ++run) compare(short_args, short_reference, "warm append sites");
    const auto before = append_deopts();
    compare(short_args, short_reference, "15 bytes");
    const auto after_short = append_deopts();
    const auto long_reference = run_captured(image, limits_at(0), std::nullopt, long_args);
    compare(long_args, long_reference, "16 bytes");

    if (thresholds_kept() && cache.machine_code()) {
        const auto* ir = native_ir(cache, caller);
        check(ir != nullptr, "the dispatch caller has a native program");
        if (ir != nullptr) {
            // Only the StringBuilder layout passes the receiver check in
            // this image. That check also guards the inlined clone.
            const auto layout = image.types[image.functions[caller].frame_types.front()].reference;
            const auto guards_layout = [&](const t3::Inst& inst) {
                if (inst.op != t3::Op::CheckKind || inst.origin_function != caller) return false;
                const auto& test = ir->type_tests.at(inst.imm);
                return !test.any_type && test.types.size() == 1 && test.types.front() == layout;
            };
            check(std::any_of(ir->insts.begin(), ir->insts.end(), guards_layout), "the caller guards the builder layout");
            const auto& tables = ir->programs.front()->dispatch_tables;
            check(std::any_of(tables.begin(), tables.end(), [&](const auto& table) {
                return table.exits.size() == 1 && table.exits.front().first == layout;
            }), "the original program dispatches on the builder layout");
            check(std::none_of(ir->insts.begin(), ir->insts.end(), [&](const t3::Inst& inst) {
                return inst.origin_function == caller && (inst.op == t3::Op::LoadTag || inst.op == t3::Op::Dispatch);
            }), "the caller does not reload and dispatch on the same tag");
            check(ir->outlined_helper_exits > 0, "the caller contains an outlined helper");
            const auto has_arm = [&](t3::Op op, bool resumes_in_append) {
                return std::any_of(ir->insts.begin(), ir->insts.end(), [&](const t3::Inst& inst) {
                    if (inst.op != op || inst.origin_function != append || inst.origin_block != append_block ||
                        inst.state >= ir->states.size()) return false;
                    const auto& state = ir->states[inst.state];
                    return state.function == append && state.caller < ir->states.size() &&
                           ir->states[state.caller].function == caller &&
                           (!resumes_in_append || state.block == append_block);
                });
            };
            check(has_arm(t3::Op::Append, false), "the inlined short arm appends in native code");
            check(has_arm(t3::Op::Deopt, true), "the inlined long arm deoptimizes to the original selector");
        }
        const auto* standalone = native_ir(plain, append);
        // The allowance for a monomorphic dispatch callee above the eight-block limit is covered by
        // a_monomorphic_dispatch_callee_above_the_dispatch_block_limit_is_inlined, which does not depend on the
        // size of the library's append.
        check(standalone != nullptr, "the standalone callee has a native program");
        if (standalone != nullptr) {
            const bool kept_helper = std::any_of(standalone->insts.begin(), standalone->insts.end(), [&](const t3::Inst& inst) {
                return inst.op == t3::Op::Helper && inst.aux < standalone->exits.size() &&
                       standalone->exits[inst.aux]->operation == nvr::StateOp::AppendRun;
            });
            check(kept_helper, "native code for the standalone callee keeps the helper");
        }
        check_equal(after_short, before, "15-byte appends do not take the outlined arm");
        // The loop's turns are made at its head (Op::TextRun), so neither arm
        // runs; a limit inside them, below, takes the outlined arm.
        // Without the size-class pool (AddressSanitizer builds) no append is
        // made in machine code, and the outlined arm takes them.
        if (nvm::Heap::native_allocation()) {
            check_equal(append_deopts(), after_short, "16-byte appends that fit every limit stay in machine code");
        } else {
            check(append_deopts() > after_short, "16-byte appends take the outlined arm");
        }
    }

    const std::string utf8 = "A\xc3\xa9\xf0\x9f\x99\x82"
                             "abcdefghijklmno";
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"direct", ""}, {"direct", "x"}, {"direct", std::string(17, 'x')}, {"nested", utf8}}) {
        const auto label = args[0] + " " + std::to_string(args[1].size()) + " bytes";
        const auto reference = run_captured(image, limits_at(0), std::nullopt, args);
        std::string output = "before\n";
        for (int i = 0; i < 12; ++i) output += args[1];
        output += '\n';
        check(reference.result.completed, label + " completes");
        check_equal(reference.output, output, label + " output at tier 0");
        compare(args, reference, label);
    }
    const std::vector<std::string> nil_args{"nil", long_args[1]};
    const auto nil = run_captured(image, limits_at(0), std::nullopt, nil_args);
    check(nil.result.trap.kind == nvm::TrapKind::NilReference, "a nil receiver traps before append");
    check_equal(nil.output, std::string{"before\n"}, "the preceding host write is visible on the nil trap");
    compare(nil_args, nil, "nil receiver");

    // The block observer runs only at tier 0 here. It visits the first
    // scalar append before the helper can charge any additional steps.
    auto observed = limits_at(0);
    std::uint64_t steps = 0;
    std::uint64_t first_append = 0;
    std::uint64_t last_append = 0;
    observed.block_observer = [&](std::uint32_t function, std::uint32_t block) {
        ++steps;
        if (function != append || block != append_block) return;
        if (first_append == 0) first_append = steps;
        last_append = steps;
    };
    run_captured(image, observed, std::nullopt, long_args);
    check(first_append > 1, "tier 0 reaches the guarded append block");
    if (first_append <= 1) return;
    for (const auto budget : {first_append - 1, first_append, first_append + 1, long_reference.result.steps - 1}) {
        const auto adjust = [&](nvm::RunLimits& limits) { limits.max_steps = budget; };
        auto limited = limits_at(0);
        adjust(limited);
        const auto expected = run_captured(image, limited, std::nullopt, long_args);
        check(expected.result.trap.kind == nvm::TrapKind::StepLimit, "append reaches its step limit");
        compare(long_args, expected, "step limit " + std::to_string(budget), adjust);
    }
    {
        // The limit is in the turns of the last append: its loop makes them,
        // and its first one takes the outlined arm.
        const auto adjust = [&](nvm::RunLimits& limits) { limits.max_steps = last_append - 1; };
        auto limited = limits_at(0);
        adjust(limited);
        const auto expected = run_captured(image, limited, std::nullopt, long_args);
        const auto deopts = append_deopts();
        compare(long_args, expected, "a step limit in the last append", adjust);
        if (thresholds_kept() && cache.machine_code()) {
            check(append_deopts() > deopts, "16-byte appends past a limit reach the outlined arm from machine code");
        }
    }

    bool first_failure = false;
    bool later_failure = false;
    for (std::uint64_t cells = 1; cells < long_reference.result.peak_heap_cells && !later_failure; ++cells) {
        auto limited = limits_at(0);
        limited.max_heap_cells = cells;
        const auto expected = run_captured(image, limited, std::nullopt, long_args);
        const auto& trap = expected.result.trap;
        if (trap.kind != nvm::TrapKind::HeapLimit || trap.function != append || trap.block != append_block) continue;
        const bool first = expected.result.steps == first_append;
        if (first && first_failure) continue;
        compare(long_args, expected, "heap limit " + std::to_string(cells),
                [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        first_failure |= first;
        later_failure |= !first;
    }
    check(first_failure && later_failure, "heap pressure traps on the first append and after a successful append");

    nvm::TierShadowHooks hooks;
    std::vector<std::string> reports;
    hooks.report = [&](const std::string& report) { reports.push_back(report); };
    hooks.notice = hooks.report;
    hooks.every_heap = true;
    auto checked = limits_at(2, &cache);
    checked.tier_shadow = &hooks;
    check_same(run_captured(image, checked, std::nullopt, long_args), long_reference, "outlined append under the oracle");
    check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports.front()));
}

NEURA_TEST(tier3, a_deep_recursion_through_inlined_calls_matches_tier_0) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    nvm::TierCache cache(image, inline_options());
    compare_with_tier_0(image, cache, "descend 2000", {"descend", "2000"});
    for (const std::uint32_t frames : {1000U, 1500U, 2001U, 2002U, 2003U, 2004U}) {
        compare_with_tier_0(image, cache, "descend 2000 with " + std::to_string(frames) + " frames", {"descend", "2000"},
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
    check(!thresholds_kept() || cache.statistics().native_inlined > 0, "calls were inlined");
}

NEURA_TEST(tier3, runs_resume_in_materialized_inlined_frames_and_go_on_under_the_shadow_oracle) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    // Long runs: the oracle syncs every 65536 blocks, so native code
    // deoptimizes at that allowance wherever it is, mostly inside inlined
    // code, and tier 1 goes on in the frames it materialized, returns from
    // them, and runs to the end.
    for (const auto& arguments : std::vector<std::vector<std::string>>{
             {"calls", "30000"}, {"spins", "8000"}, {"closure", "40000"}, {"single", "40000"}, {"dispatch", "15000"}}) {
        const auto label = arguments[0];
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        nvm::TierCache cache(image, inline_options());
        nvm::TierShadowHooks hooks;
        std::vector<std::string> reports;
        hooks.report = [&](const std::string& text) { reports.push_back(text); };
        hooks.notice = [&](const std::string& text) { reports.push_back(text); };
        auto limits = limits_at(2, &cache);
        limits.tier_shadow = &hooks;
        check_same(run_captured(image, limits, std::nullopt, arguments), reference, label + " under the oracle");
        check(reports.empty(), label + ": the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
        // And without it, with the same native programs.
        compare_with_tier_0(image, cache, label, arguments);
        if (!thresholds_kept()) continue;
        const auto statistics = cache.statistics();
        check(statistics.native_inlined > 0, label + ": calls were inlined");
        check(statistics.native.budget > 0, label + ": native code deoptimized at the oracle's allowance");
        if (label == "spins") {
            check(std::any_of(statistics.native_deopts.begin(), statistics.native_deopts.end(),
                              [&](const auto& entry) { return entry.first.first == function_named(image, "spin"); }),
                  "spins: native code deoptimized inside the inlined spin");
        }
    }
}

NEURA_TEST(tier3, machine_code_pushes_and_pops_frames_in_place_at_the_frame_limit_and_as_the_stack_grows) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    auto options = inline_options();
    options.tier3 = nvm::TierOptions::Tier3::Native;
    // A recursion deep enough to grow the frame arrays several times (from
    // 16 headers and 256 slots), then calls that reuse the popped frames'
    // storage, under every frame limit around the depth.
    for (const auto& arguments : std::vector<std::vector<std::string>>{{"descend", "1500"}, {"calls", "40"}}) {
        const auto label = arguments[0];
        nvm::TierCache cache(image, options);
        if (!cache.machine_code()) return;
        compare_with_tier_0(image, cache, label, arguments);
        const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
        std::vector<std::uint32_t> frames{1, 2, 3, 4, 5, 6, 7, 8};
        if (label == "descend") frames = {1, 2, 17, 255, 256, 257, 1500, 1501, 1502, 1503, 1504};
        for (const auto limit : frames) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " frames", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_frames = limit; });
        }
        for (std::uint64_t limit = 1; limit <= steps + 1; limit += label == "descend" ? 97 : 1) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        // The shadow oracle compares every frame, flags included, with
        // tier 1's at its sync points.
        nvm::TierShadowHooks hooks;
        std::vector<std::string> reports;
        hooks.report = [&](const std::string& text) { reports.push_back(text); };
        hooks.notice = [&](const std::string& text) { reports.push_back(text); };
        nvm::TierCache checked(image, options);
        auto limits = limits_at(2, &checked);
        limits.tier_shadow = &hooks;
        check_same(run_captured(image, limits, std::nullopt, arguments),
                   run_captured(image, limits_at(0), std::nullopt, arguments), label + " under the oracle");
        check(reports.empty(), label + ": the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
        const auto statistics = cache.statistics();
        check_equal(statistics.native_mode, std::string("native"), label + ": machine code ran");
        check(statistics.region_counts.calls > 0 && statistics.region_counts.returns > 0,
              label + ": calls and returns ran in machine code");
    }
}

// --- The IR -----------------------------------------------------------------------

NEURA_TEST(tier3, a_recursive_function_is_not_inlined_into_itself) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    // Native after the recursion has reached its bottom and called the
    // other functions.
    nvm::TierCache cache(image, inline_options(40));
    run_captured(image, limits_at(2, &cache), std::nullopt, {"descend", "30"});
    const auto descend = function_named(image, "descend");
    const auto* ir = native_ir(cache, descend);
    check(ir != nullptr, "descend is a native program");
    if (ir == nullptr) return;
    check(!thresholds_kept() || ir->inlined_calls > 0, "descend's other callees are inlined");
    check(!inlines(*ir, descend), "descend is not inlined into itself");
    check(std::any_of(ir->insts.begin(), ir->insts.end(),
                      [&](const t3::Inst& in) { return in.op == t3::Op::Call && in.imm == descend; }),
          "descend calls itself");
}

// A function that calls itself from two places, but returns without a call for
// the arguments that pass one test: it tests them before each call, runs that
// path in place and makes the call for all others. A function with one such
// call, and a caller that is another function, do not.
NEURA_TEST(tier3, the_leaf_path_of_a_branching_recursion_runs_in_its_caller) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "leaf-path.nra"});
    struct Case {
        std::vector<std::string> arguments;
        const char* function;
        const char* callee;
        std::size_t sites;
        bool traps;
    };
    for (const auto& c : std::vector<Case>{{{"grow", "4"}, "grow_tree", "grow_tree", 2, false},
                                           {{"staggered", "8"}, "staggered", "staggered", 2, false},
                                           {{"variable", "5"}, "variable_step", "variable_step", 2, false},
                                           {{"visit", "5"}, "visit_levels", "visit_levels", 2, false},
                                           {{"climb", "5"}, "climb_down", "climb_down", 2, true},
                                           {{"roots", "4"}, "roots", "roots", 2, false},
                                           {{"share", "6"}, "share_return", "share_return", 2, false},
                                           {{"parity", "9"}, "is_even", "is_odd", 0, false},
                                           {{"between", "5"}, "sum_between", "sum_between", 2, false}}) {
        const auto& label = c.arguments[0];
        // Native once the recursion has reached its bottom.
        nvm::TierCache cache(image, inline_options(12));
        const auto reference = run_captured(image, limits_at(0), std::nullopt, c.arguments);
        check_equal(reference.result.completed, !c.traps, label + ": how the reference ends");
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label, c.arguments);
        if (thresholds_kept()) {
            const auto callee = function_named(image, c.callee);
            const auto* ir = native_ir(cache, function_named(image, c.function));
            check(ir != nullptr, label + ": a native program");
            if (ir == nullptr) continue;
            const auto found = ir->pass_counts.find("inline.leaf_path");
            check_equal(found == ir->pass_counts.end() ? 0 : static_cast<std::size_t>(found->second), c.sites,
                        label + ": calls with the leaf path in place");
            check_equal(static_cast<std::size_t>(std::ranges::count_if(ir->insts, [&](const t3::Inst& in) {
                            return in.op == t3::Op::Call && in.imm == callee;
                        })), std::max<std::size_t>(c.sites, 1), label + ": each call remains for the other arguments");
            const bool parent = label == "grow" || label == "staggered";
            check_equal(ir->pass_counts.contains("inline.leaf_parent"), parent, label + ": a proven parent of leaves");
            const auto depth = parent ? 3U : label == "share" || label == "variable" ? 2U : c.sites != 0 ? 1U : 0U;
            check_equal(ir->max_inline_depth, depth, label + ": depth of the inlined leaf path");
            check_equal(ir->class_tested_dispatches > 0, label == "share", label + ": a method behind a class test");
            check(t3::verify(image, *ir).empty(), label + ": the IR verifies");
        }
        if (label == "grow" || label == "staggered") {
            for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 1; cells += 3) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(cells) + " cells", c.arguments,
                                    [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
            }
            for (std::uint64_t handles = 1; handles <= 160; handles += 3) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(handles) + " handles", c.arguments,
                                    [&](nvm::RunLimits& limits) { limits.max_handles = handles; });
            }
        }
        for (std::uint32_t frames = 1; frames <= 14; ++frames) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(frames) + " frames", c.arguments,
                                [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
        for (std::uint64_t limit = 1; limit <= reference.result.steps + 1; ++limit) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", c.arguments,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
    }
}

NEURA_TEST(tier3, inlined_code_keeps_only_the_checkpoints_of_entries_and_loops) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    nvm::TierCache cache(image, inline_options());
    run_captured(image, limits_at(2, &cache), std::nullopt, {"calls", "20"});
    if (!thresholds_kept()) return;
    const auto* ir = native_ir(cache, function_named(image, "calls"));
    check(ir != nullptr && ir->inlined_calls >= 3 && ir->max_inline_depth >= 3, "calls inlines three levels");
    if (ir == nullptr) return;
    // Every Budget is where an entry goes in, or on a cycle.
    for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
        const auto& block = ir->blocks[b];
        if (block.entry != t3::none) continue;
        if (std::any_of(block.preds.begin(), block.preds.end(),
                        [&](std::uint32_t p) { return ir->blocks[p].entry != t3::none; })) {
            continue;
        }
        const bool has_budget = std::any_of(block.insts.begin(), block.insts.end(),
                                            [&](std::uint32_t id) { return ir->insts[id].op == t3::Op::Budget; });
        if (!has_budget) continue;
        std::vector<std::uint8_t> seen(ir->blocks.size(), 0);
        std::vector<std::uint32_t> work(block.succs.begin(), block.succs.end());
        bool cycle = false;
        while (!work.empty() && !cycle) {
            const auto next = work.back();
            work.pop_back();
            cycle = next == b;
            if (seen[next]) continue;
            seen[next] = 1;
            for (const auto s : ir->blocks[next].succs) work.push_back(s);
        }
        check(cycle, "the Budget of block " + std::to_string(b) + " is on a loop");
    }
    // No inlined frame's state is at its function's entry block outside a loop.
    check(std::none_of(ir->insts.begin(), ir->insts.end(),
                       [&](const t3::Inst& in) {
                           return in.op == t3::Op::Budget && ir->states[in.state].caller != t3::none &&
                                  ir->states[in.state].block == 0;
                       }),
          "no inlined callee keeps its entry checkpoint");
    check(t3::verify(image, *ir).empty(), "the IR verifies");
}

// The block that a kernel's call and an inlined call both go on at keeps its
// checkpoint: the kernel's steps are charged by the helper. A run ends at the
// step and the place of tier 0 under every limit, and the verifier wants a
// checkpoint after each operation with steps of its own.
NEURA_TEST(tier3, a_resume_block_shared_with_a_kernel_keeps_its_checkpoint) {
    auto model = build_program({backend_dir(environment) / "tier3" / "shared-resume.nra"});
    const auto step = function_named(model, "step");
    const auto small = function_named(model, "small");
    nvr::Exit kernel;
    for (const auto& function : model.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::Kernel) kernel = exit;
            }
        }
    }
    check(kernel.operation == nvr::StateOp::Kernel && kernel.arguments.size() == 1, "the program calls a kernel of one text");
    // Each arm calls and then assigns the result to the text both arms make:
    // the call gives that text itself, and the kernel stands for its wrapper.
    auto& blocks = model.functions[step].blocks;
    std::uint32_t arms = 0;
    std::set<std::uint32_t> resumes;
    for (auto& block : blocks) {
        auto& call = block.exits.front();
        if (block.exits.size() != 1 || call.kind != nvr::ExitKind::Call) continue;
        const auto after = blocks[call.resume].exits;
        if (after.size() != 1 || after[0].kind != nvr::ExitKind::Continue || after[0].assignments.size() != 1) continue;
        if (call.target != small) {
            kernel.arguments[0] = call.arguments[0];
            call = kernel;
        }
        call.result_slot = after[0].assignments[0].slot;
        call.resume = after[0].resume;
        resumes.insert(call.resume);
        ++arms;
    }
    check(arms == 2 && resumes.size() == 1, "a kernel and a call go on at one block");
    const auto image = nvr::load(nvr::encode(model));

    nvm::TierCache cache(image, inline_options());
    const auto ended = [&](nvm::TierCache* tiers, std::uint64_t limit) {
        auto limits = limits_at(tiers ? 2 : 0, tiers);
        limits.max_steps = limit;
        const auto run = run_captured(image, limits, std::nullopt, {}).result;
        return "steps " + std::to_string(run.steps) + ", " + describe_trap(run, image);
    };
    const auto whole = run_captured(image, limits_at(0), std::nullopt, {}).result.steps;
    for (int warm = 0; warm < 3; ++warm) ended(&cache, whole);
    for (std::uint64_t limit = whole - 120; limit <= whole + 1; ++limit) {
        check_equal(ended(&cache, limit), ended(nullptr, limit), "with " + std::to_string(limit) + " steps");
    }
    if (!programs_run() || !thresholds_kept()) return;
    // The inliner verifies what it makes, and falls back when that fails.
    for (const auto& [reason, count] : cache.statistics().native_rejections) {
        check(reason.find("V8") == std::string::npos, "no program was refused: " + reason);
    }
    bool found = false;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto* ir = native_ir(cache, f);
        if (ir == nullptr || ir->inlined_calls == 0) continue;
        const auto charges = [&](std::uint32_t id) { return t3::charges_own_steps(*ir, ir->insts[id]); };
        check(t3::verify(image, *ir).empty(), "F" + std::to_string(f) + " passes the verifier");
        for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
            if (std::ranges::none_of(ir->blocks[b].insts, charges)) continue;
            auto unchecked = *ir;
            for (const auto next : ir->blocks[b].succs) {
                std::erase_if(unchecked.blocks[next].insts,
                              [&](std::uint32_t id) { return ir->insts[id].op == t3::Op::Budget; });
            }
            const auto violations = t3::verify(image, unchecked);
            check(std::ranges::any_of(violations, [](const std::string& v) { return v.rfind("V8:", 0) == 0 && v.find("charges steps") != std::string::npos; }),
                  "V8 rejects the kernel without the checkpoint after it");
            found = true;
        }
    }
    check(found, "a call was inlined beside a kernel");
}

NEURA_TEST(tier3, dispatch_records_keep_the_first_eight_distinct_tags_then_turn_megamorphic) {
    t3::DispatchRecord record;
    std::vector<std::uint64_t> tags;
    check(record.read(tags) && tags.empty(), "a new record is empty");
    for (const std::uint64_t tag : {5U, 0U, 5U, 9U, 0U}) record.record(tag);
    check(record.read(tags), "not megamorphic");
    check(tags == std::vector<std::uint64_t>{5, 0, 9}, "distinct tags in recording order, tag 0 included");
    for (std::uint64_t tag = 100; tag < 105; ++tag) record.record(tag);
    check(record.read(tags) && tags.size() == 8, "eight tags");
    record.record(9);
    check(record.read(tags), "a tag seen before changes nothing");
    record.record(200);
    check(!record.read(tags), "a ninth distinct tag makes the record megamorphic");
}

NEURA_TEST(tier3, programs_have_dispatch_records_only_while_tier_3_is_on) {
    if (!programs_run()) return;
    const auto image = inline_image(environment);
    for (const auto mode : {nvm::TierOptions::Tier3::Off, nvm::TierOptions::Tier3::Interp}) {
        auto options = inline_options();
        options.tier3 = mode;
        nvm::TierCache cache(image, options);
        run_captured(image, limits_at(2, &cache), std::nullopt, {"dispatch", "6"});
        const auto resolved = cache.program(function_named(image, "weigh"), std::uint64_t{1} << 40);
        check(resolved.region != nullptr && !resolved.region->dispatch_tables.empty(), "weigh has a program with a dispatch");
        if (resolved.region == nullptr || resolved.region->dispatch_tables.empty()) continue;
        const auto* record = cache.dispatch_record(*resolved.region, 0);
        if (mode == nvm::TierOptions::Tier3::Off) {
            check(record == nullptr, "no record with tier 3 off");
        } else {
            std::vector<std::uint64_t> tags;
            check(record != nullptr && record->read(tags) && !tags.empty(), "the program interpreter recorded tags");
        }
    }
}

// --- Materialization of inlined frames ----------------------------------------------

namespace {

// Function 0 calls 1, which calls 2, which calls 3; stopped by a step limit
// after 4 steps, the frames are
//   0: block 0 (the call block), slots {args, 7, uninitialized}
//   1: block 0, return slot 2 block 1, slots {7, 9, uninitialized}
//   2: block 0, return slot 2 block 1, slots {7, 13, uninitialized}
//   3: block 1, return slot 2 block 1, slots {7, 11}.
nvr::Image four_frames_image() {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    nvr::Image image;
    // 0 void, 1 int32, 2 text, 3 text[]
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}};
    const auto number = [](std::uint8_t value) { return nvr::Constant{1, {value, 0, 0, 0}}; };
    image.constants = {number(7), number(9), number(11), number(0), number(13)};
    image.graphs = {nvr::Graph{}};
    const auto one_exit = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto call = [&](std::uint32_t target, nvr::Value argument, std::uint32_t assigned_constant) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = target;
        exit.arguments = {argument};
        exit.assignments = {{1, {ValueKind::Constant, 1, assigned_constant}}};
        exit.result_slot = 2;
        exit.resume = 1;
        return one_exit(std::move(exit));
    };
    const auto leave = [&](nvr::Value value) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {value};
        return one_exit(std::move(exit));
    };
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 1, 1};
    entry.blocks = {call(1, {ValueKind::Constant, 1, 0}, 0), leave({ValueKind::Constant, 1, 3})};
    nvr::Function first;
    first.parameter_count = 1;
    first.result_type = 1;
    first.frame_types = {1, 1, 1};
    first.blocks = {call(2, {ValueKind::Slot, 1, 0}, 1), leave({ValueKind::Constant, 1, 3})};
    nvr::Function second;
    second.parameter_count = 1;
    second.result_type = 1;
    second.frame_types = {1, 1, 1};
    second.blocks = {call(3, {ValueKind::Slot, 1, 0}, 4), leave({ValueKind::Constant, 1, 3})};
    nvr::Function inner;
    inner.parameter_count = 1;
    inner.result_type = 1;
    inner.frame_types = {1, 1};
    nvr::Exit next;
    next.kind = nvr::ExitKind::Continue;
    next.assignments = {{1, {ValueKind::Constant, 1, 2}}};
    next.resume = 1;
    inner.blocks = {one_exit(std::move(next)), leave({ValueKind::Slot, 1, 1})};
    image.functions = {std::move(entry), std::move(first), std::move(second), std::move(inner)};
    return image;
}

// IR that deoptimizes at once with a chain of four frame states: the
// physical frame of function 0 and three inlined frames.
struct Hand {
    t3::Program program;
    nvm::tier2::Region programs[4];
};

std::unique_ptr<Hand> four_level_deopt() {
    auto hand = std::make_unique<Hand>();
    auto& ir = hand->program.ir;
    ir.function = 0;
    ir.slot_count = 3;
    ir.max_inline_depth = 3;
    for (std::uint32_t f = 0; f < 4; ++f) {
        hand->programs[f].function = f;
        ir.programs.push_back(&hand->programs[f]);
    }
    ir.blocks.emplace_back();
    ir.blocks.front().entry = 0;
    ir.entries.push_back({0, 0});
    const auto add = [&](t3::Inst in) {
        ir.insts.push_back(std::move(in));
        ir.blocks.front().insts.push_back(static_cast<std::uint32_t>(ir.insts.size() - 1));
        return static_cast<std::uint32_t>(ir.insts.size() - 1);
    };
    const auto constant = [&](std::uint64_t bits, std::uint8_t width) {
        t3::Inst in;
        in.op = t3::Op::Const;
        in.type = {t3::Type::Int, width};
        in.imm = bits;
        return add(std::move(in));
    };
    const auto seven = constant(7, 32);
    const auto thirteen = constant(13, 32);
    const auto one = constant(1, 1);
    const auto count = constant(4, 64);
    using Slot = t3::StateSlot;
    using Flag = t3::StateFlag;
    t3::FrameState physical;
    physical.function = 0;
    physical.block = 0;
    physical.program = 0;
    physical.slots = {{}, {Slot::Kind::Value, seven}, {}};
    physical.flags = {{}, {Flag::Kind::One, 0}, {}};
    ir.states.push_back(physical);
    const auto level = [&](std::uint32_t function, std::uint32_t block, std::vector<t3::StateSlot> slots,
                           std::vector<t3::StateFlag> flags) {
        t3::FrameState state;
        state.function = function;
        state.block = block;
        state.program = function;
        state.return_slot = 2;
        state.return_block = 1;
        state.slots = std::move(slots);
        state.flags = std::move(flags);
        state.caller = static_cast<std::uint32_t>(ir.states.size() - 1);
        ir.states.push_back(std::move(state));
    };
    level(1, 0, {{Slot::Kind::Value, seven}, {Slot::Kind::Const, 9}, {}}, {{Flag::Kind::Value, one}, {Flag::Kind::One, 0}, {}});
    level(2, 0, {{Slot::Kind::Const, 7}, {Slot::Kind::Value, thirteen}, {}}, {{Flag::Kind::One, 0}, {Flag::Kind::Value, one}, {}});
    level(3, 1, {{Slot::Kind::Value, seven}, {Slot::Kind::Const, 11}}, {{Flag::Kind::One, 0}, {Flag::Kind::One, 0}});
    ir.states.back().blocks = count;
    t3::Inst deopt;
    deopt.op = t3::Op::Deopt;
    deopt.operands[0] = count;
    deopt.state = static_cast<std::uint32_t>(ir.states.size() - 1);
    add(std::move(deopt));
    return hand;
}

struct Stopped {
    std::unique_ptr<nvm::Execution> execution;
    nvm::Event event;
};

Stopped stop_after(const nvr::Image& image, std::uint64_t steps) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.max_steps = steps;
    Stopped stopped;
    stopped.execution = std::make_unique<nvm::Execution>(image, std::vector<std::string>{}, limits);
    stopped.event = stopped.execution->advance();
    return stopped;
}

} // namespace

NEURA_TEST(tier3, materializing_three_inlined_levels_builds_the_frames_push_frame_builds) {
    const auto image = four_frames_image();
    auto reference = stop_after(image, 4);
    check(reference.event.kind == nvm::Event::Kind::Trapped, "the reference run stopped at its step limit");
    const auto expected = reference.execution->tier3_frames();
    check_equal(expected.size(), std::size_t{4}, "four frames at the reference point");
    const auto hand = four_level_deopt();
    check(t3::verify(image, hand->program.ir).empty(), "the hand-built chain verifies");
    auto actual = stop_after(image, 0);
    check_equal(actual.execution->tier3_frames().size(), std::size_t{1}, "one physical frame");
    const auto ending = actual.execution->tier3_run(hand->program, 0);
    check_equal(ending.outcome, static_cast<unsigned>(t3::Outcome::Deopt), "the activation deoptimized");
    check_equal(ending.next_block, 1U, "tier 1 continues at the innermost frame's block");
    check_equal(ending.blocks, std::uint64_t{4}, "the blocks the state counts");
    const auto frames = actual.execution->tier3_frames();
    check_equal(frames.size(), expected.size(), "frame count");
    for (std::size_t i = 0; i < std::min(frames.size(), expected.size()); ++i) {
        const auto where = "frame " + std::to_string(i);
        check_equal(frames[i].function, expected[i].function, where + " function");
        check_equal(frames[i].block, expected[i].block, where + " block");
        check_equal(frames[i].return_slot, expected[i].return_slot, where + " return slot");
        check_equal(frames[i].return_block, expected[i].return_block, where + " return block");
        check_equal(frames[i].boundary, expected[i].boundary, where + " boundary");
        check(frames[i].slots == expected[i].slots, where + " slots");
        check(frames[i].initialized == expected[i].initialized, where + " initialized flags");
    }
    check_equal(actual.execution->steps(), reference.execution->steps(), "the steps flushed at the ending");
    // Each inlined frame returns into the program of the frame below it.
    check(frames[0].called_from == nullptr, "the physical frame keeps its called_from");
    for (std::size_t i = 1; i < frames.size(); ++i) {
        check(frames[i].called_from == &hand->programs[i - 1],
              "inlined frame " + std::to_string(i) + " was called from the program of the frame below it");
    }
}

namespace {

// Function 0 calls 1, which calls itself without end; stopped by a step
// limit after `steps` steps, there are steps + 1 frames: function 0 at
// block 0 with slots {args, 7, uninitialized}, function 1 at block 0 with
// return slot 2 block 1 and slots {7, 9, uninitialized}, and innermost the
// frame just entered, with slots {7, uninitialized, uninitialized}.
nvr::Image recursive_frames_image() {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    nvr::Image image;
    // 0 void, 1 int32, 2 text, 3 text[]
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}};
    const auto number = [](std::uint8_t value) { return nvr::Constant{1, {value, 0, 0, 0}}; };
    image.constants = {number(7), number(9), number(0)};
    image.graphs = {nvr::Graph{}};
    const auto one_exit = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto call = [&](nvr::Value argument, std::uint32_t assigned_constant) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = 1;
        exit.arguments = {argument};
        exit.assignments = {{1, {ValueKind::Constant, 1, assigned_constant}}};
        exit.result_slot = 2;
        exit.resume = 1;
        return one_exit(std::move(exit));
    };
    const auto leave = [&](nvr::Value value) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {value};
        return one_exit(std::move(exit));
    };
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 1, 1};
    entry.blocks = {call({ValueKind::Constant, 1, 0}, 0), leave({ValueKind::Constant, 1, 2})};
    nvr::Function deeper;
    deeper.parameter_count = 1;
    deeper.result_type = 1;
    deeper.frame_types = {1, 1, 1};
    deeper.blocks = {call({ValueKind::Slot, 1, 0}, 1), leave({ValueKind::Slot, 1, 2})};
    image.functions = {std::move(entry), std::move(deeper)};
    return image;
}

struct DeepHand {
    t3::Program program;
    nvm::tier2::Region programs[2];
};

// IR that deoptimizes at once into `inlined` frames of function 1 above the
// physical frame of function 0, as recursive_frames_image has them after
// `inlined` steps.
std::unique_ptr<DeepHand> deep_deopt(std::uint32_t inlined) {
    auto hand = std::make_unique<DeepHand>();
    auto& ir = hand->program.ir;
    ir.function = 0;
    ir.slot_count = 3;
    ir.max_inline_depth = inlined;
    for (std::uint32_t f = 0; f < 2; ++f) {
        hand->programs[f].function = f;
        ir.programs.push_back(&hand->programs[f]);
    }
    ir.blocks.emplace_back();
    ir.blocks.front().entry = 0;
    ir.entries.push_back({0, 0});
    const auto add = [&](t3::Inst in) {
        ir.insts.push_back(std::move(in));
        ir.blocks.front().insts.push_back(static_cast<std::uint32_t>(ir.insts.size() - 1));
        return static_cast<std::uint32_t>(ir.insts.size() - 1);
    };
    const auto constant = [&](std::uint64_t bits, std::uint8_t width) {
        t3::Inst in;
        in.op = t3::Op::Const;
        in.type = {t3::Type::Int, width};
        in.imm = bits;
        return add(std::move(in));
    };
    const auto seven = constant(7, 32);
    const auto one = constant(1, 1);
    const auto count = constant(inlined, 64);
    using Slot = t3::StateSlot;
    using Flag = t3::StateFlag;
    t3::FrameState physical;
    physical.function = 0;
    physical.block = 0;
    physical.program = 0;
    physical.slots = {{}, {Slot::Kind::Value, seven}, {}};
    physical.flags = {{}, {Flag::Kind::One, 0}, {}};
    ir.states.push_back(physical);
    for (std::uint32_t level = 1; level <= inlined; ++level) {
        t3::FrameState state;
        state.function = 1;
        state.block = 0;
        state.program = 1;
        state.return_slot = 2;
        state.return_block = 1;
        state.flags = {{Flag::Kind::Value, one}, {}, {}};
        // Every frame but the innermost has made its call, setting slot 1.
        state.slots = {{Slot::Kind::Value, seven}, {}, {}};
        if (level != inlined) {
            state.slots[1] = {Slot::Kind::Const, 9};
            state.flags[1] = {Flag::Kind::One, 0};
        }
        state.caller = static_cast<std::uint32_t>(ir.states.size() - 1);
        ir.states.push_back(std::move(state));
    }
    ir.states.back().blocks = count;
    t3::Inst deopt;
    deopt.op = t3::Op::Deopt;
    deopt.operands[0] = count;
    deopt.state = static_cast<std::uint32_t>(ir.states.size() - 1);
    add(std::move(deopt));
    return hand;
}

} // namespace

NEURA_TEST(tier3, materializing_inlined_levels_beyond_the_stack_chain_builds_the_frames_push_frame_builds) {
    // tier3_materialize keeps a chain of up to 16 states on the stack and
    // spills a deeper one to the heap. The inliner stops at a depth of 4, so
    // only hand-built IR reaches the spill: check both sides of the limit.
    const auto image = recursive_frames_image();
    for (const std::uint32_t inlined : {3U, 15U, 16U, 24U}) {
        const auto label = std::to_string(inlined) + " inlined levels: ";
        auto reference = stop_after(image, inlined);
        check(reference.event.kind == nvm::Event::Kind::Trapped, label + "the reference run stopped at its step limit");
        const auto expected = reference.execution->tier3_frames();
        check_equal(expected.size(), std::size_t{inlined} + 1, label + "frames at the reference point");
        const auto hand = deep_deopt(inlined);
        check(t3::verify(image, hand->program.ir).empty(), label + "the hand-built chain verifies");
        auto actual = stop_after(image, 0);
        const auto ending = actual.execution->tier3_run(hand->program, 0);
        check_equal(ending.outcome, static_cast<unsigned>(t3::Outcome::Deopt), label + "the activation deoptimized");
        check_equal(ending.next_block, 0U, label + "tier 1 continues at the innermost frame's block");
        check_equal(ending.blocks, std::uint64_t{inlined}, label + "the blocks the state counts");
        const auto frames = actual.execution->tier3_frames();
        check_equal(frames.size(), expected.size(), label + "frame count");
        for (std::size_t i = 0; i < std::min(frames.size(), expected.size()); ++i) {
            const auto where = label + "frame " + std::to_string(i);
            check_equal(frames[i].function, expected[i].function, where + " function");
            check_equal(frames[i].block, expected[i].block, where + " block");
            check_equal(frames[i].return_slot, expected[i].return_slot, where + " return slot");
            check_equal(frames[i].return_block, expected[i].return_block, where + " return block");
            check_equal(frames[i].boundary, expected[i].boundary, where + " boundary");
            check(frames[i].slots == expected[i].slots, where + " slots");
            check(frames[i].initialized == expected[i].initialized, where + " initialized flags");
        }
        check_equal(actual.execution->steps(), reference.execution->steps(), label + "the steps flushed at the ending");
        check(frames.empty() || frames[0].called_from == nullptr, label + "the physical frame keeps its called_from");
        for (std::size_t i = 1; i < frames.size(); ++i) {
            check(frames[i].called_from == &hand->programs[i == 1 ? 0 : 1],
                  label + "inlined frame " + std::to_string(i) + " was called from the program of the frame below it");
        }
    }
}

NEURA_TEST(tier3, listed_state_writes_materialize_the_frames_every_slot_builds_and_the_verifier_checks_them) {
    // Recovery visits only the slots a final state lists (FrameState::writes,
    // list_state_writes): the frames are the ones visiting every slot builds.
    const auto image = recursive_frames_image();
    auto reference = stop_after(image, 3);
    const auto expected = reference.execution->tier3_frames();
    check_equal(expected.size(), std::size_t{4}, "frames at the reference point");
    const auto hand = deep_deopt(3);
    auto& ir = hand->program.ir;
    check(!ir.states.front().writes_listed, "hand-built states start unlisted");
    t3::list_state_writes(ir);
    check(t3::verify(image, ir).empty(), "the listed chain verifies");
    check(ir.states[0].writes == std::vector<std::uint32_t>{1}, "the physical frame writes slot 1 alone");
    check(ir.states[1].writes == (std::vector<std::uint32_t>{0, 1}), "an outer inlined frame writes slots 0 and 1");
    check(ir.states[3].writes == std::vector<std::uint32_t>{0}, "the innermost frame writes slot 0 alone");
    auto actual = stop_after(image, 0);
    const auto ending = actual.execution->tier3_run(hand->program, 0);
    check_equal(ending.outcome, static_cast<unsigned>(t3::Outcome::Deopt), "the activation deoptimized");
    const auto frames = actual.execution->tier3_frames();
    check_equal(frames.size(), expected.size(), "frame count");
    for (std::size_t i = 0; i < std::min(frames.size(), expected.size()); ++i) {
        const auto where = "frame " + std::to_string(i);
        check_equal(frames[i].function, expected[i].function, where + " function");
        check_equal(frames[i].block, expected[i].block, where + " block");
        check(frames[i].slots == expected[i].slots, where + " slots");
        check(frames[i].initialized == expected[i].initialized, where + " initialized flags");
    }
    check_equal(actual.execution->steps(), reference.execution->steps(), "the steps flushed at the ending");

    // A list that misses a write, or names a slot that writes nothing, is a
    // V3 violation.
    for (const auto& wrong : {std::vector<std::uint32_t>{}, std::vector<std::uint32_t>{1, 2}}) {
        auto changed = ir;
        changed.states[0].writes = wrong;
        const auto violations = t3::verify(image, changed);
        check(std::any_of(violations.begin(), violations.end(),
                          [](const std::string& violation) { return violation.starts_with("V3") &&
                                                                    violation.find("lists other writes") != std::string::npos; }),
              "the verifier rejects a list of " + std::to_string(wrong.size()) + " writes");
    }

    // Every state of a cache's native program is listed.
    if (!programs_run()) return;
    const auto inlined = inline_image(environment);
    nvm::TierCache cache(inlined, inline_options());
    compare_with_tier_0(inlined, cache, "calls", {"calls", "3000"});
    if (!thresholds_kept()) return;
    const auto* calls = native_ir(cache, function_named(inlined, "calls"));
    check(calls != nullptr && !calls->states.empty(), "calls has a native program with frame states");
    if (calls == nullptr) return;
    check(std::all_of(calls->states.begin(), calls->states.end(), [](const t3::FrameState& state) {
              return state.writes_listed;
          }),
          "every state of a native program lists its writes");
    check(t3::verify(inlined, *calls).empty(), "the native program verifies with its lists");
}

NEURA_TEST(tier3, the_verifier_rejects_an_inlined_frame_not_called_at_its_callers_block) {
    const auto image = four_frames_image();
    const auto reports = [&](const t3::Function& ir) {
        const auto violations = t3::verify(image, ir);
        return std::any_of(violations.begin(), violations.end(),
                           [](const std::string& v) { return v.starts_with("V3") && v.find("inlined frame") != std::string::npos; });
    };
    {
        auto hand = four_level_deopt();
        hand->program.ir.states[1].block = 1;
        check(reports(hand->program.ir), "a caller level at a block that does not call");
    }
    {
        auto hand = four_level_deopt();
        hand->program.ir.states[2].return_slot = 1;
        check(reports(hand->program.ir), "an inlined frame with another return slot");
    }
    {
        auto hand = four_level_deopt();
        hand->program.ir.states[3].return_block = 0;
        check(reports(hand->program.ir), "an inlined frame with another return block");
    }
    {
        auto hand = four_level_deopt();
        hand->program.ir.states[3].function = 2;
        hand->program.ir.states[3].slots.push_back({});
        hand->program.ir.states[3].flags.push_back({});
        check(reports(hand->program.ir), "an inlined frame of a function its caller does not call there");
    }
}

// --- Multi-word results and aggregate components (NVR 1.7) ------------------------

namespace {

std::uint64_t count_ops(const t3::Function& ir, t3::Op op) {
    std::uint64_t count = 0;
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) count += ir.insts[id].op == op;
    }
    return count;
}

// The result words read of calls. The answer and the error of a host request
// are result words of its Helper (Op::HostReady), and are not counted.
std::size_t call_words(const t3::Function& ir) {
    std::size_t count = 0;
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) {
            const auto& in = ir.insts[id];
            count += in.op == t3::Op::ResultWord && ir.insts[in.operands[0]].op == t3::Op::Call;
        }
    }
    return count;
}

// Compares native runs of `image` with tier 0 under every step limit up to
// `steps` (in steps of `stride` after the first hundred), and frame limits.
void sweep_limits(const nvr::Image& image, nvm::TierCache& cache, const std::string& label, std::uint64_t steps,
                  std::uint64_t stride) {
    for (std::uint64_t limit = 1; limit <= steps + 1; limit += limit < 100 ? 1 : stride) {
        compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", {},
                            [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
    for (std::uint64_t frames = 1; frames <= 12; ++frames) {
        compare_with_tier_0(image, cache, label + " with " + std::to_string(frames) + " frames", {},
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
}

} // namespace

NEURA_TEST(tier3, multi_word_returns_run_through_inlined_and_native_calls_like_tier_0) {
    // tests/backend/tier/multi-result.nvra: F1 loops over add3 (F2), a leaf
    // that returns three words (int64, float64, text), which is inlined; F4
    // rec returns two words and calls itself, and F0 calls it and discards
    // another call's words.
    if (!programs_run()) return;
    const auto image = multi_result_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    nvm::TierCache cache(image, inline_options());
    for (int run = 0; run < 4; ++run) {
        check_same(run_captured(image, limits_at(2, &cache)), reference, "run " + std::to_string(run));
    }
    if (thresholds_kept()) {
        const auto* loop = native_ir(cache, 1);
        check(loop != nullptr, "the loop is a native program");
        if (loop != nullptr) {
            check(inlines(*loop, 2), "add3, which returns three words, is inlined into the loop");
            check(count_ops(*loop, t3::Op::Call) == 0 && call_words(*loop) == 0,
                  "an inlined call has phis for its words, not result words");
        }
        const auto* rec = native_ir(cache, 4);
        check(rec != nullptr, "the recursive function is a native program");
        if (rec != nullptr) {
            check(!inlines(*rec, 4), "rec is not inlined into itself");
            check(count_ops(*rec, t3::Op::Call) >= 1 && call_words(*rec) >= 1,
                  "rec calls itself and reads the second word of the result");
            const bool returns_two = std::any_of(rec->insts.begin(), rec->insts.end(), [](const t3::Inst& in) {
                return in.op == t3::Op::Return && in.count == 1;
            });
            check(returns_two, "rec returns a second word");
        }
        const auto* entry = native_ir(cache, 0);
        if (entry != nullptr) {
            // F0 discards the words of its second call: the Call has no result
            // words, and the first call's both words are read.
            check(call_words(*entry) <= 2, "an entry that reads two words");
        }
    }
    if (programs_run() && jit::native::supported() && thresholds_kept()) {
        const auto statistics = cache.statistics();
        check_equal(statistics.native_mode, std::string("native"), "machine code ran");
        check(statistics.region_counts.calls > 0 && statistics.region_counts.returns > 0,
              "calls and returns ran in machine code");
    }
    // Deoptimizations inside the callees that return several words, at every
    // step limit, and frame limits through the recursion.
    sweep_limits(image, cache, "multi-word", reference.result.steps, 41);
    // --profile inlines nothing and keeps every frame the reference's.
    nvm::TierCache profiled(image, inline_options());
    for (int run = 0; run < 3; ++run) {
        auto limits = limits_at(2, &profiled, true);
        auto expected = limits_at(0, nullptr, true);
        check_same(run_captured(image, limits), run_captured(image, expected), "profile run " + std::to_string(run));
    }
    nvm::TierShadowHooks hooks;
    std::vector<std::string> reports;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = [&](const std::string& text) { reports.push_back(text); };
    nvm::TierCache checked(image, inline_options());
    auto limits = limits_at(2, &checked);
    limits.tier_shadow = &hooks;
    check_same(run_captured(image, limits), reference, "under the oracle");
    check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
}

NEURA_TEST(tier3, aggregate_components_are_inline_heap_accesses_in_native_programs) {
    // tests/backend/tier/aggregates.nvra: component reads and writes, lengths
    // and versions of collections of aggregates run as heap accesses in the IR
    // (checked against the length in elements), the allocations, appends and
    // removals as helpers; traps are tier 0's.
    if (!programs_run()) return;
    const auto image = aggregate_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    nvm::TierCache cache(image, inline_options(1));
    // A program waits for its callees' programs (F7 has none) up to 16 arrivals.
    for (int run = 0; run < 80; ++run) {
        check_same(run_captured(image, limits_at(2, &cache)), reference, "run " + std::to_string(run));
    }
    if (thresholds_kept()) {
        std::uint64_t loads = 0;
        std::uint64_t stores = 0;
        std::uint64_t helpers = 0;
        std::uint64_t state_calls = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* ir = native_ir(cache, function);
            if (ir == nullptr) continue;
            for (const auto& in : ir->insts) {
                // A component access names its component in `aux`.
                loads += in.op == t3::Op::LoadElement && in.aux != t3::none;
                stores += in.op == t3::Op::StoreElement && in.aux != t3::none;
                helpers += in.op == t3::Op::Helper && in.aux < ir->exits.size() &&
                           (ir->exits[in.aux]->operation == nvr::StateOp::AppendElement ||
                            ir->exits[in.aux]->operation == nvr::StateOp::RemoveElement ||
                            ir->exits[in.aux]->operation == nvr::StateOp::AllocateCollection ||
                            ir->exits[in.aux]->operation == nvr::StateOp::RepeatCollection);
                state_calls += in.op == t3::Op::StateCall && (in.flags & t3::CheckReference) == 0 &&
                               (ir->exits[in.aux]->operation == nvr::StateOp::ReadComponent ||
                                ir->exits[in.aux]->operation == nvr::StateOp::WriteComponent);
            }
        }
        check(loads > 0 && stores > 0, "components are loaded and stored inline: " + std::to_string(loads) + " loads, " +
                                           std::to_string(stores) + " stores");
        check(helpers > 0, "collections of aggregates are built and changed by helpers");
        check_equal(state_calls, std::uint64_t{0}, "no component access is a reference state call");
    }
    {
        // The shadow oracle compares frames and the heap, which it reads word by
        // word for collections of aggregates, on the warmed cache.
        nvm::TierShadowHooks hooks;
        std::vector<std::string> reports;
        hooks.report = [&](const std::string& text) { reports.push_back(text); };
        hooks.notice = [&](const std::string& text) { reports.push_back(text); };
        auto limits = limits_at(2, &cache);
        limits.tier_shadow = &hooks;
        check_same(run_captured(image, limits), reference, "under the oracle");
        check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
    }
    sweep_limits(image, cache, "aggregates", reference.result.steps, 53);
    for (const auto count : {1, 2, 3, 4}) {
        const std::vector<std::string> arguments(count, "x");
        const auto expected = run_captured(image, limits_at(0), std::nullopt, arguments);
        check(!expected.result.completed, "case " + std::to_string(count) + " traps at tier 0");
        nvm::TierCache trapping(image, inline_options(1));
        for (int run = 0; run < 40; ++run) {
            check_same(run_captured(image, limits_at(2, &trapping), std::nullopt, arguments), expected,
                       "case " + std::to_string(count) + " run " + std::to_string(run));
        }
        // Case 1 reads and case 3 writes a component past the end: the
        // check is against the length in elements, so index 1 of one element
        // traps, as it does at tier 0, and it trapped in machine code (tier 3
        // counts the deoptimization of a failed check as a state trap, and
        // tier 1 then raises the trap).
        if (thresholds_kept() && jit::native::supported() && (count == 1 || count == 3)) {
            const auto counts = trapping.statistics();
            check(counts.native.state_traps >= 40,
                  "case " + std::to_string(count) + ": the bounds check failed in machine code");
        }
    }
    // Heap limits land inside the aggregate allocations and appends.
    for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 1; cells += cells < 40 ? 1 : 11) {
        compare_with_tier_0(image, cache, "heap limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
}

// --- Storage regions (NVR 1.7) ------------------------------------------------------

// tests/backend/tier3/region-paths.nra: regions in native frames that the frame stack does not hold
// yet, up to a depth where the operations need it, left by returns, breaks, failures and traps.
// Every limit ends the run where the reference ends it, at each step in the middle of the run:
// between entering a region, making its entries, releasing it and returning.
NEURA_TEST(tier3, storage_regions_in_native_frames_end_where_the_reference_ends_them) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "region-paths.nra"});
    const std::vector<std::string> arguments{"40", "30", "-1"};
    const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
    check(reference.result.completed && reference.result.live_stack_cells == 0, "the program runs at tier 0");
    nvm::TierCache cache(image, inline_options(1));
    for (int run = 0; run < 6; ++run) {
        check_same(run_captured(image, limits_at(2, &cache), std::nullopt, arguments), reference, "run " + std::to_string(run));
    }
    if (thresholds_kept() && jit::native::supported() && cache.statistics().native_mode == "native") {
        check((cache.statistics().native.fast_regions > 1000) == nvm::Heap::native_allocation(),
              "the region operations stay in native code");
    }
    const auto at = [&](const std::string& what, std::uint64_t value, auto nvm::RunLimits::* limit) {
        compare_with_tier_0(image, cache, what + " " + std::to_string(value), arguments, [&](nvm::RunLimits& limits) {
            limits.*limit = static_cast<std::remove_reference_t<decltype(limits.*limit)>>(value);
        });
    };
    const auto steps = reference.result.steps;
    for (const auto from : {steps / 3, steps / 2, steps - 150}) {
        for (std::uint64_t step = 0; step <= 150; ++step) at("steps", from + step, &nvm::RunLimits::max_steps);
    }
    for (std::uint64_t cells = 1; cells <= reference.result.peak_stack_cells + 1; ++cells) {
        at("stack cells", cells, &nvm::RunLimits::max_stack_cells);
    }
    for (std::uint64_t cells = 200; cells <= 420; cells += 1) at("heap cells", cells, &nvm::RunLimits::max_heap_cells);
    for (std::uint64_t handles = 150; handles <= 450; ++handles) at("handles", handles, &nvm::RunLimits::max_handles);
    for (std::uint64_t frames = 1; frames <= 34; ++frames) at("frames", frames, &nvm::RunLimits::max_frames);
    // Collections as often as the window allows, with regions open.
    for (const std::uint64_t window : {1, 8, 64}) at("window", window, &nvm::RunLimits::soft_heap_window);
    for (const auto* const end : {"0", "17", "39"}) {
        const std::vector<std::string> past{"40", "3", end};
        const auto expected = run_captured(image, limits_at(0), std::nullopt, past);
        check(!expected.result.completed && expected.result.live_stack_cells == 0, "a read past the end traps");
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, std::string("end ") + end, past);
    }
    nvm::TierShadowHooks hooks;
    std::vector<std::string> reports;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = [&](const std::string& text) { reports.push_back(text); };
    auto limits = limits_at(2, &cache);
    limits.tier_shadow = &hooks;
    check_same(run_captured(image, limits, std::nullopt, arguments), reference, "under the oracle");
    check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
}

// Which functions may return with a region of their frame open: those return through the helper.
NEURA_TEST(tier3, a_return_with_a_storage_region_open_is_known_from_the_blocks) {
    const auto images = {region_tiers_image(environment), region_image(environment)};
    std::vector<std::set<std::uint32_t>> open;
    for (const auto& image : images) {
        auto& functions = open.emplace_back();
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            if (nvm::tier2::returns_in_region(image, image.functions[f])) functions.insert(f);
        }
    }
    check(open[0] == std::set<std::uint32_t>{3, 7, 9}, "region-tiers: the functions that leave a region to their return");
    check(open[1] == std::set<std::uint32_t>{8, 9, 12, 21, 22, 23, 24, 25, 26, 27}, "region-storage: the same");

    // Blocks of single exits: E(slot, next), R(slot, next), C(next...), H(next, error, error slot).
    using Exits = std::vector<nvr::Exit>;
    const auto state = [](nvr::StateOp operation, std::uint32_t slot, std::uint32_t next) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        if (operation == nvr::StateOp::EnterRegion) exit.result_slot = slot;
        else exit.arguments = {{nvr::ValueKind::Slot, 0, slot}};
        exit.resume = next;
        return exit;
    };
    const auto enter = [&](std::uint32_t slot, std::uint32_t next) { return state(nvr::StateOp::EnterRegion, slot, next); };
    const auto release = [&](std::uint32_t slot, std::uint32_t next) {
        return state(nvr::StateOp::ReleaseRegion, slot, next);
    };
    const auto go = [](std::uint32_t next, std::vector<nvr::Assignment> assignments = {}) {
        nvr::Exit exit;
        exit.resume = next;
        exit.assignments = std::move(assignments);
        return exit;
    };
    const auto host = [](std::uint32_t next, std::uint32_t result, std::uint32_t failed, std::uint32_t error) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Host;
        exit.resume = next;
        exit.result_slot = result;
        exit.error_resume = failed;
        exit.error_slot = error;
        return exit;
    };
    const auto call = [](std::uint32_t next, std::uint32_t result) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.resume = next;
        exit.result_slot = result;
        return exit;
    };
    nvr::Exit back, trap;
    back.kind = nvr::ExitKind::Return;
    trap.kind = nvr::ExitKind::Trap;
    nvr::Image image;
    image.functions.resize(1);
    image.functions[0].more_results = {0, 0};  // The callee: three words.
    const auto may = [&](std::vector<Exits> blocks) {
        nvr::Function function;
        function.frame_types.resize(8);
        for (auto& exits : blocks) {
            nvr::Block block;
            block.exits = std::move(exits);
            function.blocks.push_back(std::move(block));
        }
        return nvm::tier2::returns_in_region(image, function);
    };
    const nvr::Value other{nvr::ValueKind::Slot, 0, 5};
    check(!may({{back}}), "no region");
    check(may({{enter(0, 1)}, {back}}), "never released");
    check(!may({{enter(0, 1)}, {release(0, 2)}, {back}}), "released");
    check(!may({{enter(0, 1)}, {release(0, 2), trap}, {back}}), "released, or a trap that ends the run");
    check(may({{enter(0, 1)}, {release(0, 2), back}, {back}}), "an early return");
    check(!may({{enter(0, 1)}, {enter(1, 2)}, {release(0, 3)}, {back}}), "the outer one ends the inner one");
    check(may({{enter(0, 1)}, {enter(1, 2)}, {release(1, 3)}, {back}}), "the outer one stays");
    check(!may({{enter(0, 1)}, {enter(1, 2)}, {release(1, 3)}, {release(0, 4)}, {back}}), "one after the other");
    check(!may({{enter(0, 1)}, {release(0, 2)}, {go(0), go(3)}, {back}}), "one for each turn of a loop");
    check(may({{enter(0, 1)}, {go(0), go(2)}, {release(0, 3)}, {back}}), "a turn that keeps the last one's");
    check(may({{enter(0, 1), go(2)}, {go(2)}, {go(3)}, {back}}), "open on one path of two");
    check(may({{enter(0, 1)}, {release(5, 2)}, {back}}), "a token from elsewhere");
    check(may({{enter(0, 1)}, {go(2, {{0, other}})}, {release(0, 3)}, {back}}), "the token's slot assigned");
    check(!may({{enter(0, 1)}, {go(2, {{1, other}})}, {release(0, 3)}, {back}}), "another slot assigned");
    check(may({{enter(2, 1)}, {call(2, 0)}, {release(2, 3)}, {back}}), "the token's slot under a third result word");
    check(!may({{enter(3, 1)}, {call(2, 0)}, {release(3, 3)}, {back}}), "a slot after the result words");
    check(!may({{enter(0, 1)}, {host(2, 1, 2, 2)}, {release(0, 3)}, {back}}), "a request that can fail");
    check(may({{enter(0, 1)}, {host(2, 1, 3, 2)}, {release(0, 3)}, {back}}), "whose failure returns");
    check(may({{enter(0, 1)}, {host(2, 1, 2, 0)}, {release(0, 3)}, {back}}), "whose error is written to the token's slot");
    check(may({{enter(0, 1)}, {host(2, 0, 2, 1)}, {release(0, 3)}, {back}}), "whose result is");
}

NEURA_TEST(tier3, storage_regions_run_as_helpers_and_their_callees_are_not_inlined) {
    // tests/backend/tier/region-tiers.nvra: region operations are helpers of the native programs,
    // which run them through the reference state; a callee that enters a region (F3, F7, F9) is
    // called, never inlined, though F3 is small enough, while F2 is inlined beside an open region;
    // and a program whose return may find a region open returns through the return helper, which
    // releases it, instead of popping its frame in place.
    if (!programs_run()) return;
    const auto image = region_tiers_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed && reference.result.peak_stack_cells == 303, "the image runs at tier 0");
    nvm::TierCache cache(image, inline_options());
    for (int run = 0; run < 4; ++run) {
        check_same(run_captured(image, limits_at(2, &cache)), reference, "run " + std::to_string(run));
    }
    if (thresholds_kept()) {
        const auto region_helpers = [&](const t3::Function& ir) {
            std::uint64_t count = 0;
            for (const auto& block : ir.blocks) {
                for (const auto id : block.insts) {
                    const auto& in = ir.insts[id];
                    count += in.op == t3::Op::Helper && in.aux < ir.exits.size() &&
                             nvr::is_region_operation(ir.exits[in.aux]->operation);
                }
            }
            return count;
        };
        for (const std::uint32_t function : {3U, 5U, 6U, 7U, 9U, 10U}) {
            const auto* ir = native_ir(cache, function);
            check(ir != nullptr, "F" + std::to_string(function) + " is a native program");
            if (ir == nullptr) continue;
            check(region_helpers(*ir) > 0, "F" + std::to_string(function) + " runs its region operations as helpers");
            check(ir->enters_region, "F" + std::to_string(function) + " is marked as entering a region");
            check(ir->returns_open == (function == 3 || function == 7 || function == 9),
                  "F" + std::to_string(function) + " is marked as returning with one open or not");
            check(t3::verify(image, *ir).empty(), "F" + std::to_string(function) + " passes the verifier");
        }
        const auto* loop = native_ir(cache, 4);
        check(loop != nullptr, "the loop over open(i) is a native program");
        if (loop != nullptr) {
            check(!loop->enters_region, "the loop enters no region itself");
            check(!inlines(*loop, 3), "open(i), which enters a region, is not inlined");
            check(std::any_of(loop->insts.begin(), loop->insts.end(),
                              [](const t3::Inst& in) { return in.op == t3::Op::Call && in.imm == 3; }),
                  "the loop calls open(i)");
            check(inlines(*loop, 2), "add, which has no region, is inlined");
        }
        const auto* moves = native_ir(cache, 10);
        check(moves != nullptr && !inlines(*moves, 9), "make, which enters a region, is not inlined");
        const auto* around = native_ir(cache, 6);
        check(around != nullptr && inlines(*around, 2), "add is inlined while the caller's region is open");
        if (jit::native::supported()) {
            const auto statistics = cache.statistics();
            check_equal(statistics.native_mode, std::string("native"), "machine code ran");
            check(statistics.region_counts.helpers > 0 && statistics.region_counts.returns > 0,
                  "helpers and returns ran in machine code");
            check((statistics.native.fast_regions > 0) == nvm::Heap::native_allocation(),
                  "region operations ran without the frames where the heap allows it");
        }
        // V11: a program that enters a region and is not marked, may return with one open and is
        // not marked so, or runs a region operation inside an inlined frame, is refused.
        for (const std::uint32_t function : {3U, 7U, 9U}) {
            const auto* ir = native_ir(cache, function);
            if (ir == nullptr) continue;
            auto unmarked = *ir;
            unmarked.returns_open = false;
            const auto violations = t3::verify(image, unmarked);
            check(std::any_of(violations.begin(), violations.end(),
                              [](const std::string& v) { return v.starts_with("V11") && v.find("with a region open") != std::string::npos; }),
                  "the verifier finds the region F" + std::to_string(function) + " leaves to its return");
        }
        if (const auto* ir = native_ir(cache, 3)) {
            auto unmarked = *ir;
            unmarked.enters_region = false;
            const auto violations = t3::verify(image, unmarked);
            check(std::any_of(violations.begin(), violations.end(),
                              [](const std::string& v) { return v.starts_with("V11") && v.find("not marked") != std::string::npos; }),
                  "the verifier refuses an unmarked program that enters a region");
        }
    }
    // Deoptimizations with regions open, inside inlined add and around the calls to open(i) and
    // make, at every step limit; frame limits through rec.
    sweep_limits(image, cache, "regions", reference.result.steps, 29);
    for (const std::uint32_t frames : {50U, 100U, 101U, 102U, 103U}) {
        compare_with_tier_0(image, cache, "regions with " + std::to_string(frames) + " frames", {},
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
    for (std::uint64_t cells = 1; cells <= 305; cells += cells < 16 ? 1 : 9) {
        compare_with_tier_0(image, cache, "regions with " + std::to_string(cells) + " stack cells", {},
                            [&](nvm::RunLimits& limits) { limits.max_stack_cells = cells; });
    }
    for (const auto count : {1, 2}) {
        const std::vector<std::string> arguments(count, "x");
        const auto expected = run_captured(image, limits_at(0), std::nullopt, arguments);
        check(!expected.result.completed && expected.result.live_stack_cells == 0,
              "case " + std::to_string(count) + " traps and releases every region");
        nvm::TierCache trapping(image, inline_options(1));
        for (int run = 0; run < 20; ++run) {
            check_same(run_captured(image, limits_at(2, &trapping), std::nullopt, arguments), expected,
                       "case " + std::to_string(count) + " run " + std::to_string(run));
        }
        if (count == 1 && thresholds_kept() && jit::native::supported()) {
            // The read after the release, in the program that released, failed in machine code.
            check(trapping.statistics().native.state_traps > 0, "case 1: the released read failed in machine code");
        }
        if (count == 2 && thresholds_kept()) {
            // The overflow is in add, inlined into the loop that holds the region.
            const auto* loop = native_ir(trapping, 12);
            check(loop != nullptr && inlines(*loop, 2), "case 2: add is inlined into the loop with the open region");
        }
    }
    // The trap cases of region-storage.nvra, by argument count, once their functions are native:
    // among them a read of an entry that outlived its region, a second release, an entry of a
    // region freed as an object, and a move to a region that does not enclose it. The kind, the
    // place and the text are the reference's.
    const auto storage = region_image(environment);
    for (std::size_t count = 0; count <= 9; ++count) {
        const std::vector<std::string> arguments(count, "x");
        const auto expected = run_captured(storage, limits_at(0), std::nullopt, arguments);
        check(expected.result.completed == (count == 0), "region-storage case " + std::to_string(count));
        nvm::TierCache trapping(storage, inline_options(1));
        for (int run = 0; run < 8; ++run) {
            const auto label = "region-storage case " + std::to_string(count) + " run " + std::to_string(run);
            const auto actual = run_captured(storage, limits_at(2, &trapping), std::nullopt, arguments);
            check_same(actual, expected, label);
            check_equal(describe_trap(actual.result, storage), describe_trap(expected.result, storage), label + ": the trap");
        }
        if (thresholds_kept() && jit::native::supported() && nvm::Heap::native_allocation()) {
            check(trapping.statistics().native.fast_regions > 0, "case " + std::to_string(count) + " ran in native code");
        }
    }
    nvm::TierShadowHooks hooks;
    std::vector<std::string> reports;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = [&](const std::string& text) { reports.push_back(text); };
    auto limits = limits_at(2, &cache);
    limits.tier_shadow = &hooks;
    check_same(run_captured(image, limits), reference, "under the oracle");
    check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports[0]));
}

} // namespace neura::testing
