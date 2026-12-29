// Tier 2 function programs (src/nvm/tier2.hpp, Region::program): a run
// whose functions run as programs, with calls and returns inside them, is
// observably the same as one at tier 0, wherever a limit is reached, a
// callee traps, a task parks, or the shadow oracle looks. Part of the
// `tier` suite (backend-tier).
#include "jit/tier3_native.hpp"
#include "graph_test_support.hpp"

#include "decompiler/assembly.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"

#include <algorithm>
#include <functional>
#include <set>

namespace neura::testing {
namespace {

using Perturb = nvm::TierShadowHooks::Perturb;

// Lifts every block, forms every program the first time a block runs.
nvm::TierOptions eager_programs() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    return options;
}

nvm::RunLimits limits_at(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.profile = true;
    // The programs here are small: their heap-limit sweeps and their
    // collection checks need collections within a few hundred cells.
    limits.soft_heap_window = 256;
    return limits;
}

bool programs_run() { return nvm::tier_ceiling() >= 2; }

void check_same(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
    for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i) {
        check_same_request(actual.requests[i], expected.requests[i], label);
    }
}

using Adjust = std::function<void(nvm::RunLimits&)>;

// Runs `image` at tier 0 and at tier 2 with `cache` under `adjust`.
void compare_with_tier_0(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
                         const std::vector<std::string>& arguments, const Adjust& adjust = {}) {
    auto reference_limits = limits_at(0);
    if (adjust) adjust(reference_limits);
    const auto reference = run_captured(image, reference_limits, std::nullopt, arguments);
    auto program_limits = limits_at(2, &cache);
    if (adjust) adjust(program_limits);
    check_same(run_captured(image, program_limits, std::nullopt, arguments), reference, label);
}

fs::path tier_program(const Environment& environment, const std::string& name) {
    return backend_dir(environment) / "tier" / (name + ".nra");
}

struct Hooks {
    nvm::TierShadowHooks hooks;
    std::vector<std::string> reports;
    std::vector<std::string> notices;

    Hooks() {
        hooks.report = [this](const std::string& text) { reports.push_back(text); };
        hooks.notice = [this](const std::string& text) { notices.push_back(text); };
    }
    Hooks(const Hooks&) = delete;
    Hooks& operator=(const Hooks&) = delete;
};

// A run under the shadow oracle (NEURA_TIER_CHECK=2) with programs: no
// difference, and the same run as without the oracle. Returns the oracle's
// sync points.
std::uint64_t check_clean(const nvr::Image& image, const std::string& label, const std::vector<std::string>& arguments,
                          const Adjust& adjust = {}) {
    nvm::TierCache plain_cache(image, eager_programs());
    auto plain_limits = limits_at(2, &plain_cache);
    if (adjust) adjust(plain_limits);
    const auto plain = run_captured(image, plain_limits, std::nullopt, arguments);
    nvm::TierCache cache(image, eager_programs());
    auto limits = limits_at(2, &cache);
    if (adjust) adjust(limits);
    Hooks hooks;
    limits.tier_shadow = &hooks.hooks;
    const auto checked = run_captured(image, limits, std::nullopt, arguments);
    check(hooks.reports.empty(), label + ": no difference" + (hooks.reports.empty() ? "" : ": " + hooks.reports[0]));
    check(hooks.notices.empty(), label + ": no notice");
    check_same(checked, plain, label + " with the oracle");
    if (programs_run()) check(hooks.hooks.syncs > 0, label + ": the oracle reached sync points");
    return hooks.hooks.syncs;
}

const std::vector<std::string> trap_kinds{"overflow", "index", "nil", "field"};

// The cases of tests/backend/tier/program-helpers.nra that allocate.
struct HelperCase {
    const char* kind;
    const char* size;
};
const std::vector<HelperCase> helper_cases{{"alloc", "6"}, {"text", "3"}, {"utf8", "4"}};

// An image whose function 1 builds text from the bytes {0xFF} (ConstructText
// of invalid UTF-8, which the reference traps on after the block's step) and
// whose entry function calls it.
nvr::Image invalid_text_image() {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    const auto one_exit = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto state_block = [&](nvr::StateOp operation, std::uint32_t resume, std::uint32_t result,
                                 std::vector<nvr::Value> arguments, std::uint32_t immediate) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.resume = resume;
        exit.result_slot = result;
        exit.arguments = std::move(arguments);
        exit.immediate = immediate;
        return one_exit(std::move(exit));
    };
    nvr::Image image;
    // 0 void, 1 int32, 2 text, 3 text[], 4 uint8, 5 List<uint8>
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}, {Kind::Unsigned, 8},
                   {Kind::List, 0, 4}};
    image.constants = {{1, {0, 0, 0, 0}}, {4, {0xFF}}};
    image.graphs = {nvr::Graph{}};

    nvr::Exit call;
    call.kind = nvr::ExitKind::Call;
    call.target = 1;
    call.resume = 1;
    nvr::Exit zero;
    zero.kind = nvr::ExitKind::Return;
    zero.arguments = {{ValueKind::Constant, 1, 0}};
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3};
    entry.blocks = {one_exit(call), one_exit(zero)};

    nvr::Function build;
    build.frame_types = {5, 2};
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    build.blocks = {
        state_block(nvr::StateOp::AllocateCollection, 1, 0, {{ValueKind::Constant, 4, 1}}, 5),
        state_block(nvr::StateOp::ConstructText, 2, 1, {{ValueKind::Slot, 5, 0}}, 2),
        one_exit(done),
    };
    image.functions = {std::move(entry), std::move(build)};
    return image;
}

// Programs formed while blocks that never ran are still stubs.
nvm::TierOptions stubbing_programs() {
    auto options = eager_programs();
    options.program_proofs = 0;
    return options;
}

// Compares `image` at tier 0 and in programs with `set` applied for every
// value from `first` to `last`.
void compare_sweep(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
                   const std::vector<std::string>& arguments,
                   const std::function<void(nvm::RunLimits&, std::uint64_t)>& set, std::uint64_t first,
                   std::uint64_t last) {
    for (std::uint64_t value = first; value <= last; ++value) {
        compare_with_tier_0(image, cache, label + " with limit " + std::to_string(value), arguments,
                            [&](nvm::RunLimits& limits) { set(limits, value); });
    }
}

} // namespace

NEURA_TEST(tier, a_program_entry_is_refused_for_a_slot_that_it_cannot_read) {
    nvm::tier2::Region program;
    program.program = true;
    program.parameter_count = 1;
    program.slot_widths = {64, 1, 8, 32, 8, 63};
    nvm::tier2::Region::Entry entry;
    entry.reads = {0, 1, 2, 3, 5}; // not slot 4
    const std::vector<std::uint64_t> fits{~std::uint64_t{0}, 1, 0xff, 0xffff'ffff, 0xff, (std::uint64_t{1} << 63) - 1};
    const std::vector<std::uint8_t> all(fits.size(), 1);
    const auto holds = [&](const std::vector<std::uint64_t>& slots, const std::vector<std::uint8_t>& initialized) {
        return nvm::tier2::entry_reads_hold(program, entry, slots.data(), initialized.data());
    };
    check(holds(fits, all), "the widest word of every slot fits");
    for (const auto slot : entry.reads) {
        auto unset = all;
        unset[slot] = 0;
        check(!holds(fits, unset), "slot " + std::to_string(slot) + " is read and not initialized");
        const auto width = program.slot_widths[slot];
        for (std::uint32_t bit = width; bit < 64; ++bit) {
            auto wide = fits;
            wide[slot] = std::uint64_t{1} << bit;
            check(!holds(wide, all), "slot " + std::to_string(slot) + " has bit " + std::to_string(bit) + " beyond its width");
        }
    }
    auto wide = fits;
    wide[4] = ~std::uint64_t{0};
    auto unset = all;
    unset[4] = 0;
    check(holds(wide, all) && holds(wide, unset), "a slot that the entry does not read may hold anything");
    // One that no run reads unset may be unset, whatever its word is, but
    // must fit its width where it is set.
    entry.unset = {4};
    check(holds(fits, all) && holds(fits, unset) && holds(wide, unset), "a slot that may be unset is not asked for");
    check(!holds(wide, all), "a slot that may be unset and is set has a bit beyond its width");
}

// The dispatcher makes that check: the entry at block 2 reads slot 2, which
// nothing has written.
NEURA_TEST(tier, a_program_is_not_entered_where_it_reads_an_unset_slot) {
    const auto image = nvr::load(nvr::encode(decompiler::assemble(R"(nvr 1.7 profile 1
entry 0

type 0 text
type 1 array 0
type 2 signed 32
type 3 unsigned 64
transferable-layouts [ ]

graph 0 inputs 0 outputs [ ]

function 0 parameters 1 result 2 frame [ 1 3 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit scheduler scope-enter target 0 arguments [ ] result 1 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit scheduler scope-cancel target 0 arguments [ slot:3:1 ] result - resume 2 assign [ ]
  block 2 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:2 ] assign [ ]
)")));
    // Tier 3 does not run in a profiled run.
    auto plain = limits_at(0);
    plain.profile = false;
    const auto expected = run_captured(image, plain);
    check(!expected.result.completed && expected.result.trap.kind == nvm::TrapKind::UninitializedSlot,
          "tier 0 traps at the unset slot: " + describe_trap(expected.result, image));
    if (!programs_run()) return;
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto& [mode, label] : {std::pair{Tier3::Off, std::string("program interpreter")},
                                      std::pair{Tier3::Interp, std::string("tier 3 interpreter")},
                                      std::pair{Tier3::Native, std::string("native code")}}) {
        auto options = eager_programs();
        options.tier3 = mode;
        options.native_after = 1;
        nvm::TierCache cache(image, options);
        for (int run = 0; run < 3; ++run) {
            auto limits = limits_at(2, &cache);
            limits.profile = false;
            const auto before = cache.statistics();
            check_same(run_captured(image, limits), expected, label);
            const auto after = cache.statistics();
            const auto refused = mode == Tier3::Off ? after.region_counts.refused - before.region_counts.refused
                                                    : after.native.refused - before.native.refused;
            if (run > 0) check_equal(refused, std::uint64_t{1}, label + ": the entry is refused");
        }
    }
}

// The arguments of a return are read before its assignments, which go to a
// frame that ends (docs/runtime/NVR.md). A program that leaves its return to
// the interpreter, as the last one of a task, has it taken again from the
// start of the block, which must find the slots as they were. The compiler
// gives no return an assignment.
NEURA_TEST(tier, a_return_that_assigns_the_slot_it_returns_gives_the_old_value) {
    const std::string head = R"(nvr 1.7 profile 1
entry 0

type 0 text
type 1 array 0
type 2 signed 32
type 3 unsigned 64
type 4 object 0
layout 0 parent - fields [ 2 ] interfaces [ ]
constant 0 type 2 bytes 07000000
constant 1 type 2 bytes 08000000
transferable-layouts [ 0 ]

graph 0 inputs 0 outputs [ ]
)";
    // Function 1 returns what function 2 gave it, 7 or an object whose field
    // is 7, and assigns 8 or an object whose field is 8 to that slot.
    const std::string number = R"(
function 1 parameters 1 result 2 frame [ 2 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit call target 2 arguments [ slot:2:0 ] result 1 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:1 ] assign [ 1 = constant:2:1 ]

function 2 parameters 1 result 2 frame [ 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:0 ] assign [ 0 = constant:2:1 ]
)";
    const std::string object = R"(
function 1 parameters 1 result 4 frame [ 2 4 4 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit call target 2 arguments [ constant:2:1 ] result 2 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit call target 2 arguments [ slot:2:0 ] result 1 resume 2 assign [ ]
  block 2 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:4:1 ] assign [ 1 = slot:4:2 ]

function 2 parameters 1 result 4 frame [ 2 4 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit state allocate-object immediate 0 arguments [ ] result 1 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit state write-field immediate 0 arguments [ slot:4:1 slot:2:0 ] result - resume 2 assign [ ]
  block 2 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:4:1 ] assign [ ]
)";
    const std::string calls_number = R"(
function 0 parameters 1 result 2 frame [ 1 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit call target 1 arguments [ constant:2:0 ] result 1 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:1 ] assign [ 1 = constant:2:1 ]
)";
    const std::string calls_object = R"(
function 0 parameters 1 result 2 frame [ 1 4 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit call target 1 arguments [ constant:2:0 ] result 1 resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit state read-field immediate 0 arguments [ slot:4:1 ] result 2 resume 2 assign [ ]
  block 2 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:2 ] assign [ 2 = constant:2:1 ]
)";
    const auto spawns = [](const std::string& type, const std::string& rest) {
        return "\nfunction 0 parameters 1 result 2 frame [ 1 3 " + type + R"( 2 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit scheduler scope-enter target 0 arguments [ ] result - resume 1 assign [ ]
  block 1 graph 0 selector 0 inputs [ ]
    exit scheduler spawn target 1 arguments [ constant:2:0 ] result 1 resume 2 assign [ ]
  block 2 graph 0 selector 0 inputs [ ]
    exit scheduler join target 0 arguments [ slot:3:1 ] result 2 resume 3 assign [ ]
  block 3 graph 0 selector 0 inputs [ ]
    exit scheduler scope-exit target 0 arguments [ ] result - resume 4 assign [ ]
  block 4 graph 0 selector 0 inputs [ ]
)" + rest;
    };
    const auto spawns_number = spawns("2", "    exit return arguments [ slot:2:2 ] assign [ ]\n");
    const auto spawns_object = spawns("4", R"(    exit state read-field immediate 0 arguments [ slot:4:2 ] result 3 resume 5 assign [ ]
  block 5 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:2:3 ] assign [ ]
)");
    const std::pair<std::string, std::string> programs[] = {
        {"a call that returns a number", head + calls_number + number},
        {"a call that returns an object", head + calls_object + object},
        {"a task that returns a number", head + spawns_number + number},
        {"a task that returns an object", head + spawns_object + object},
    };
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto& [name, text] : programs) {
        const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
        // Tier 3 does not run in a profiled run.
        auto plain = limits_at(0);
        plain.profile = false;
        const auto expected = run_captured(image, plain);
        check(expected.result.completed && expected.result.status == 7,
              name + " at tier 0: " + describe_trap(expected.result, image));
        for (const auto& [mode, label] : {std::pair{Tier3::Off, std::string("program interpreter")},
                                          std::pair{Tier3::Interp, std::string("tier 3 interpreter")},
                                          std::pair{Tier3::Native, std::string("native code")}}) {
            auto options = eager_programs();
            options.tier3 = mode;
            options.native_after = 1;
            nvm::TierCache cache(image, options);
            for (int run = 0; run < 4; ++run) {
                auto limits = limits_at(2, &cache);
                limits.profile = false;
                check_same(run_captured(image, limits), expected, name + ", " + label + ", run " + std::to_string(run));
            }
            if (!programs_run()) continue;
            const auto statistics = cache.statistics();
            const bool native = mode == Tier3::Interp || (mode == Tier3::Native && jit::native::supported());
            check((native ? statistics.native.steps : statistics.region_counts.program_steps) > 0,
                  name + ", " + label + ": blocks ran in programs");
        }
    }
}

NEURA_TEST(tier, function_programs_have_their_entries_and_early_reads) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    nvm::TierCache cache(image, eager_programs());
    run_captured(image, limits_at(2, &cache), std::nullopt, {"calls", "3"});
    if (!programs_run()) return;
    const auto statistics = cache.statistics();
    check(statistics.programs > 0, "functions got programs");
    check(statistics.region_counts.calls > 0 && statistics.region_counts.returns > 0,
          "calls and returns ran inside programs");
    std::size_t formed = 0;
    std::size_t later_reads = 0;
    std::size_t dispatches = 0;
    std::size_t narrow_reads = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto formation = nvm::tier2::form_program(image, function, [&](std::uint32_t block) {
            nvm::tier2::BlockForm form;
            const auto& decoded = image.functions[function].blocks[block];
            const auto& graph = image.graphs[decoded.graph];
            if (graph.nodes.empty()) {
                if (!graph.outputs.empty()) form.kind = nvm::tier2::BlockForm::Kind::Wired;
                else if (decoded.exits.size() == 1) form.kind = nvm::tier2::BlockForm::Kind::Empty;
                return form;
            }
            const auto settled = cache.lookup(function, block);
            if (!settled.settled) form.pending = true;
            else if (settled.block) {
                form.kind = nvm::tier2::BlockForm::Kind::Lifted;
                form.lifted = settled.block;
            }
            return form;
        }, false);
        if (!formation.region) continue;
        const auto& program = *formation.region;
        ++formed;
        check(program.program && !program.entries.empty() && program.entries.front().block == 0,
              "a program's first entry is the function's entry");
        check(std::is_sorted(program.entries.begin(), program.entries.end(),
                             [](const auto& a, const auto& b) { return a.block < b.block; }),
              "entries ascend by block");
        // At the function's entry only parameters are initialized: an
        // early read there of any other slot could never be entered.
        for (const auto slot : program.entries.front().reads) {
            check(slot < program.parameter_count, "entry 0 reads only parameters");
        }
        for (std::size_t e = 1; e < program.entries.size(); ++e) {
            for (const auto slot : program.entries[e].reads) later_reads += slot >= program.parameter_count;
        }
        for (const auto& op : program.code) {
            dispatches += op.code == nvm::tier2::Code::Dispatch;
            if (op.code == nvm::tier2::Code::Call) {
                check(program.entry_at(program.exits[op.index]->resume) != nullptr, "a call's resume is an entry");
            }
        }
        check_equal(program.block_labels.size(), image.functions[function].blocks.size(), "every block has a label");
        // The dispatcher entry checks each slot the entry reads against its
        // width: the lanes of the slot's type, at most 64.
        const auto& frame_types = image.functions[function].frame_types;
        check_equal(program.slot_widths.size(), frame_types.size(), "every frame slot has a width");
        for (std::size_t slot = 0; slot < frame_types.size(); ++slot) {
            check_equal(std::uint32_t{program.slot_widths[slot]},
                        std::min<std::uint32_t>(nvr::lane_count(image.types[frame_types[slot]]), 64),
                        "a slot's width is the lanes of its type");
        }
        for (const auto& entry : program.entries) {
            for (const auto slot : entry.reads) narrow_reads += program.slot_widths.at(slot) < 64;
        }
    }
    check(formed > 3, "the program's functions formed programs");
    check(narrow_reads > 0, "some entry reads a slot narrower than 64 lanes");
    check(later_reads > 0, "a loop head or a resume reads a local its entry 0 does not");
    // Interface calls and the closure call go through dispatch blocks, which
    // programs run as Dispatch ops.
    check(dispatches >= 2, "dispatch blocks are Dispatch ops in programs");
}

NEURA_TEST(tier, calls_and_returns_in_programs_match_tier_0_at_every_step_and_frame_limit) {
    // A loop of calls, a console write in a callee, a recursive function, a
    // mutually recursive pair, and interface calls in a loop.
    const auto image = build_program({tier_program(environment, "program-calls")});
    nvm::TierCache cache(image, eager_programs());
    const std::vector<std::string> arguments{"calls", "2"};
    compare_with_tier_0(image, cache, "calls", arguments);
    const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
    for (std::uint64_t limit = 1; limit <= steps + 1; ++limit) {
        compare_with_tier_0(image, cache, "calls with " + std::to_string(limit) + " steps", arguments,
                            [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
    }
    for (std::uint32_t frames = 1; frames <= 16; ++frames) {
        compare_with_tier_0(image, cache, "calls with " + std::to_string(frames) + " frames", arguments,
                            [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
    if (programs_run()) {
        const auto statistics = cache.statistics();
        check(statistics.region_counts.calls > 0 && statistics.region_counts.returns > 0,
              "calls and returns ran inside programs");
        check(statistics.region_counts.budget > 0, "step limits inside programs went to tier 1");
        check(statistics.region_counts.traps > 0, "a frame limit trapped in place at a call in a program");
    }
}

NEURA_TEST(tier, traps_inside_callees_two_and_three_frames_deep_match_tier_0) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    for (const auto& kind : trap_kinds) {
        nvm::TierCache cache(image, eager_programs());
        const std::vector<std::string> arguments{kind, "4"};
        compare_with_tier_0(image, cache, kind, arguments);
        const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
        for (std::uint64_t limit = steps > 40 ? steps - 40 : 1; limit <= steps + 1; ++limit) {
            compare_with_tier_0(image, cache, kind + " with " + std::to_string(limit) + " steps", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
        for (std::uint32_t frames = 1; frames <= 6; ++frames) {
            compare_with_tier_0(image, cache, kind + " with " + std::to_string(frames) + " frames", arguments,
                                [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
        const auto trapped = run_captured(image, limits_at(0), std::nullopt, arguments).result;
        check(!trapped.completed && trapped.trap.callers.size() >= 3, kind + " traps three frames deep");
    }
}

NEURA_TEST(tier, tasks_calling_functions_keep_their_schedules_under_quanta) {
    const auto image = build_program({tier_program(environment, "program-tasks")});
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 4ULL}) {
        nvm::TierCache cache(image, eager_programs());
        std::vector<std::uint64_t> reference_schedule;
        std::vector<std::uint64_t> program_schedule;
        const auto label = "tasks with quantum " + std::to_string(quantum);
        compare_with_tier_0(image, cache, label, {}, [&](nvm::RunLimits& limits) {
            limits.task_quantum = quantum;
            limits.schedule = limits.tier == 0 ? &reference_schedule : &program_schedule;
        });
        check(reference_schedule == program_schedule, label + ": the same schedule");
        if (programs_run()) {
            const auto counts = cache.statistics().region_counts;
            // A task parks inside `deliver` (its send) and its return later
            // goes on in `produce`'s program: the frame kept the program
            // it was called from while it waited on the task's stack.
            check(counts.returns > counts.leaves / 4, label + ": returns went on inside programs");
        }
    }
}

NEURA_TEST(tier, the_shadow_oracle_checks_programs_and_reports_a_difference_three_calls_deep) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    std::uint64_t syncs = check_clean(image, "calls", {"calls", "4"});
    for (const auto& kind : trap_kinds) syncs += check_clean(image, kind, {kind, "4"});
    const auto tasks = build_program({tier_program(environment, "program-tasks")});
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 4ULL}) {
        syncs += check_clean(tasks, "tasks with quantum " + std::to_string(quantum), {},
                             [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
    }
    check(syncs > 0, "sync points");
    if (!programs_run()) return;
    // The console write in `report`, called from `loop` called from main, is
    // a sync point with three frames: a slot flipped there is reported.
    nvm::TierCache cache(image, eager_programs());
    auto limits = limits_at(2, &cache);
    Hooks hooks;
    hooks.hooks.perturb = Perturb::SlotValue;
    hooks.hooks.at_step = run_captured(image, limits_at(0), std::nullopt, {"calls", "4"}).result.steps / 3;
    limits.tier_shadow = &hooks.hooks;
    run_captured(image, limits, std::nullopt, {"calls", "4"});
    check(hooks.hooks.perturbed, "the run was perturbed");
    check_equal(hooks.reports.size(), std::size_t{1}, "one report");
    if (!hooks.reports.empty()) {
        // "...: frame N slot S: ..." with N, counted from the outermost
        // frame, at least 2: three calls deep or more.
        const auto& report = hooks.reports.front();
        const auto at = report.find("): frame ");
        check(at != std::string::npos && report.find(" slot ", at) != std::string::npos &&
                  std::stoul(report.substr(at + 9)) >= 2,
              "the report names a slot of a frame three calls deep: " + report);
    }
}

NEURA_TEST(tier, request_interrupts_keep_programs_and_do_not_leak_between_runs) {
    const auto image = build_program({tier_program(environment, "program-calls")});
    nvm::TierCache cache(image, eager_programs());
    const std::vector<std::string> args{"calls", "20"};
    const auto reference = run_captured(image, limits_at(0), std::nullopt, args);
    std::atomic<bool> stop{false};
    auto limits = limits_at(2, &cache);
    limits.request_cancelled = &stop;
    check_same(run_captured(image, limits, std::nullopt, args), reference, "interruptible execution");
    if (programs_run()) check(cache.statistics().steps.region > 0, "interruptible runs enter regions");
    for (const auto tier : {0, 1, 2}) {
        limits.tier = static_cast<std::uint8_t>(tier);
        for (const bool cancel : {true, false}) {
            stop = cancel;
            limits.request_deadline = cancel ? nvm::PendingOperation::no_deadline : 0;
            bool stopped = false;
            try {
                run_captured(image, limits, std::nullopt, args);
            } catch (const std::runtime_error& error) {
                stopped = std::string_view(error.what()) == (cancel ? "request cancelled" : "request deadline passed");
            }
            check(stopped, "an interrupted request cannot execute its first block");
        }
    }
    limits.request_deadline = nvm::PendingOperation::no_deadline;
    check_same(run_captured(image, limits, std::nullopt, args), reference, "fresh request, shared cache");
}

NEURA_TEST(tier, a_block_observer_runs_below_tier_2) {
    // Regions and programs do not call the observer for their blocks.
    const auto image = build_program({tier_program(environment, "program-calls")});
    std::vector<std::pair<std::uint32_t, std::uint32_t>> reference;
    auto reference_limits = limits_at(0);
    reference_limits.block_observer = [&](std::uint32_t f, std::uint32_t b) { reference.emplace_back(f, b); };
    run_captured(image, reference_limits, std::nullopt, {"calls", "3"});
    nvm::TierCache cache(image, eager_programs());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> observed;
    auto limits = limits_at(2, &cache);
    limits.block_observer = [&](std::uint32_t f, std::uint32_t b) { observed.emplace_back(f, b); };
    run_captured(image, limits, std::nullopt, {"calls", "3"});
    check(!reference.empty() && observed == reference, "the observer sees every block, in order, at tier 2 too");
    check_equal(cache.statistics().steps.region, std::uint64_t{0}, "no block ran in a region or program");
}

NEURA_TEST(tier, helpers_for_allocation_growth_and_text_match_tier_0_under_every_heap_limit) {
    // Objects, arrays, lists (append and repeat) and text in a loop and in a
    // recursive function; text slices, concatenation, class text and hashes;
    // bytes turned into text, valid and invalid. Each heap limit from 1 cell
    // to the run's peak + 2 traps in place at a different allocation, with
    // a collection at the allocations before it.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    for (const auto& [kind, size] : helper_cases) {
        nvm::TierCache cache(image, eager_programs());
        const std::vector<std::string> arguments{kind, size};
        compare_with_tier_0(image, cache, kind, arguments);
        const auto peak = run_captured(image, limits_at(0), std::nullopt, arguments).result.peak_heap_cells;
        check(peak > 20, std::string(kind) + " allocates");
        compare_sweep(image, cache, kind, arguments,
                      [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_heap_cells = value; }, 1, peak + 2);
        if (!programs_run()) continue;
        const auto counts = cache.statistics().region_counts;
        check(counts.helpers > 0, std::string(kind) + ": helpers ran inside programs");
        check(counts.traps > 0, std::string(kind) + ": a heap limit trapped in place at a helper");
    }
}

NEURA_TEST(tier, every_state_operation_a_region_does_not_run_is_a_helper_in_a_program) {
    // After runs that lifted the blocks: the programs of the helpers image
    // contain a Helper for each operation that allocates, grows, shrinks,
    // frees, builds text, or calls a kernel, and none under the region check
    // (NEURA_TIER_CHECK=1), which compiles them as deoptimizations. A
    // kernel's resume block is an entry that begins with a budget check.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    nvm::TierCache cache(image, eager_programs());
    for (const auto& [kind, size] : std::vector<HelperCase>{{"alloc", "6"}, {"kernel", "3"}, {"text", "3"},
                                                           {"utf8", "4"}, {"remove", "5"}, {"free", "5"}}) {
        run_captured(image, limits_at(2, &cache), std::nullopt, {kind, size});
    }
    if (!programs_run()) return;
    std::set<nvr::StateOp> helpers;
    std::size_t kernel_resumes = 0;
    for (const bool checkable : {false, true}) {
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto formation = nvm::tier2::form_program(image, function, [&](std::uint32_t block) {
                nvm::tier2::BlockForm form;
                const auto& decoded = image.functions[function].blocks[block];
                const auto& graph = image.graphs[decoded.graph];
                if (graph.nodes.empty()) {
                    if (!graph.outputs.empty()) form.kind = nvm::tier2::BlockForm::Kind::Wired;
                    else if (decoded.exits.size() == 1) form.kind = nvm::tier2::BlockForm::Kind::Empty;
                    return form;
                }
                const auto settled = cache.lookup(function, block);
                if (!settled.settled) form.pending = true;
                else if (settled.block) {
                    form.kind = nvm::tier2::BlockForm::Kind::Lifted;
                    form.lifted = settled.block;
                }
                return form;
            }, checkable);
            if (!formation.region) continue;
            const auto& program = *formation.region;
            for (const auto& op : program.code) {
                if (op.code != nvm::tier2::Code::Helper) continue;
                check(!checkable, "no Helper under the region check");
                const auto& exit = *program.exits[op.index];
                helpers.insert(exit.operation);
                check(!nvm::tier2::inline_state_operation(exit), "a helper is a state operation a region does not run");
                if (exit.operation != nvr::StateOp::Kernel) continue;
                ++kernel_resumes;
                const auto* entry = program.entry_at(exit.resume);
                check(entry != nullptr, "a kernel's resume block is an entry");
                if (entry) {
                    check(program.code[entry->label].code == nvm::tier2::Code::Budget,
                          "a kernel's resume block begins with a budget check");
                }
            }
        }
    }
    for (const auto operation :
         {nvr::StateOp::AllocateObject, nvr::StateOp::AllocateCollection, nvr::StateOp::RepeatCollection,
          nvr::StateOp::AppendElement, nvr::StateOp::RemoveElement, nvr::StateOp::FreeObject,
          nvr::StateOp::ClassHash, nvr::StateOp::ClassText, nvr::StateOp::ConstructText, nvr::StateOp::TextSlice,
          nvr::StateOp::TextFromUtf8, nvr::StateOp::ScalarText, nvr::StateOp::Kernel}) {
        check(helpers.contains(operation),
              "state operation " + std::to_string(static_cast<int>(operation)) + " is a Helper in some program");
    }
    check(kernel_resumes > 0, "a kernel call was found");
}

NEURA_TEST(tier, helpers_match_tier_0_under_every_handle_limit) {
    const auto image = build_program({tier_program(environment, "program-helpers")});
    nvm::TierCache cache(image, eager_programs());
    const std::vector<std::string> arguments{"alloc", "4"};
    // Every handle limit up to the first at which the run completes, and a
    // few above it.
    std::uint64_t handles = 1;
    for (; handles < 400; ++handles) {
        auto limits = limits_at(0);
        limits.max_handles = handles;
        if (run_captured(image, limits, std::nullopt, arguments).result.completed) break;
    }
    check(handles < 400, "the run completes under some handle limit");
    compare_sweep(image, cache, "alloc", arguments,
                  [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_handles = value; }, 1, handles + 3);
    if (programs_run()) check(cache.statistics().region_counts.traps > 0, "a handle limit trapped in place");
}

NEURA_TEST(tier, kernel_calls_in_programs_match_tier_0_at_every_step_limit) {
    // The kernel charges its steps after the block's own: a step limit lands
    // before, inside and after the charge, and the blocks after a kernel run
    // only under a Budget that sees the charge. Function steps (--profile)
    // include the kernel's.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    nvm::TierCache cache(image, eager_programs());
    const std::vector<std::string> arguments{"kernel", "4"};
    compare_with_tier_0(image, cache, "kernel", arguments);
    const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments).result;
    check(reference.steps > 100, "kernels charge steps");
    compare_sweep(image, cache, "kernel", arguments,
                  [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_steps = value; }, 1,
                  reference.steps + 1);
    if (programs_run()) {
        const auto counts = cache.statistics().region_counts;
        check(counts.helpers > 0, "kernels ran as helpers inside programs");
        check(counts.traps > 0, "a step limit inside a kernel's charge trapped in place");
    }
}

NEURA_TEST(tier, helper_traps_match_tier_0_after_the_blocks_step) {
    // A freed object read again, and a list element removed out of bounds,
    // in a loop: the trap is the reference's, with the callers of tier 0, at
    // every step limit and every frame limit.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    for (const auto* kind : {"free", "remove"}) {
        nvm::TierCache cache(image, eager_programs());
        const std::vector<std::string> arguments{kind, "5"};
        compare_with_tier_0(image, cache, kind, arguments);
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments).result;
        check(!reference.completed && reference.trap.callers.size() >= 2, std::string(kind) + " traps in a callee");
        compare_sweep(image, cache, std::string(kind) + " steps", arguments,
                      [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_steps = value; }, 1,
                      reference.steps + 1);
        compare_sweep(image, cache, std::string(kind) + " frames", arguments,
                      [](nvm::RunLimits& limits, std::uint64_t value) {
                          limits.max_frames = static_cast<std::uint32_t>(value);
                      },
                      1, 4);
        if (programs_run()) {
            const auto counts = cache.statistics().region_counts;
            check(counts.helpers > 0, std::string(kind) + ": helpers ran inside programs");
            // The removal's out-of-bounds index traps in the helper; the
            // freed object's next read traps in an inline read, which
            // deoptimizes.
            if (std::string(kind) == "remove") check(counts.traps > 0, "the removal trapped in place");
        }
    }
}

NEURA_TEST(tier, invalid_utf8_in_text_construction_traps_like_tier_0) {
    // ConstructText of the bytes {0xFF}: an invalid-text trap in the helper,
    // the block's step already charged, with its caller listed; the same
    // image under every step limit and small heap limits. Bytes through
    // string.from_utf8 (TextFromUtf8), valid and invalid, run in the utf8
    // case of program-helpers.
    const auto image = nvr::load(nvr::encode(invalid_text_image()));
    nvm::TierCache cache(image, eager_programs());
    compare_with_tier_0(image, cache, "invalid text", {});
    const auto reference = run_captured(image, limits_at(0), std::nullopt, {}).result;
    check(!reference.completed && reference.trap.kind == nvm::TrapKind::InvalidText, "the text is invalid");
    compare_sweep(image, cache, "invalid text steps", {},
                  [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_steps = value; }, 1,
                  reference.steps + 1);
    compare_sweep(image, cache, "invalid text cells", {},
                  [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_heap_cells = value; }, 1, 8);
    if (programs_run()) {
        const auto counts = cache.statistics().region_counts;
        check(counts.helpers > 0 && counts.traps > 0, "the allocation ran as a helper and the text trapped in place");
    }
    const auto helpers = build_program({tier_program(environment, "program-helpers")});
    nvm::TierCache utf8_cache(helpers, eager_programs());
    compare_with_tier_0(helpers, utf8_cache, "utf8", {"utf8", "9"});
}

NEURA_TEST(tier, a_function_with_an_unlifted_block_is_a_program_with_a_stub) {
    // The branch taken from the fifth iteration on has not run when the
    // program forms, so its block is a stub: a deoptimization the program
    // counts, which tier 1 then runs. Once it has, the program is formed
    // again with that block compiled.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    nvm::TierCache cache(image, stubbing_programs());
    const std::vector<std::string> arguments{"stub", "40"};
    compare_with_tier_0(image, cache, "stub", arguments);
    const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments).result;
    compare_sweep(image, cache, "stub steps", arguments,
                  [](nvm::RunLimits& limits, std::uint64_t value) { limits.max_steps = value; }, 1,
                  reference.steps + 1);
    if (!programs_run()) return;
    const auto statistics = cache.statistics();
    check(statistics.programs > 0 && statistics.program_stubs > 0, "a program was formed with a stub");
    check(statistics.region_counts.exits > 0, "the stub's deoptimizations are counted");
    check(statistics.refreshed > 0, "a program formed with pending blocks is formed again");
}

NEURA_TEST(tier, allocation_in_programs_of_a_task_image_charges_frame_cells) {
    // A task image: frame cells are charged to the heap by every push, so a
    // heap limit lands inside a call as well as inside an allocation, and
    // quanta end turns inside programs.
    const auto image = build_program({tier_program(environment, "program-task-alloc")});
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 4ULL}) {
        nvm::TierCache cache(image, eager_programs());
        const auto label = "task allocation with quantum " + std::to_string(quantum);
        const auto adjust_quantum = [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; };
        compare_with_tier_0(image, cache, label, {}, adjust_quantum);
        auto reference_limits = limits_at(0);
        adjust_quantum(reference_limits);
        const auto peak = run_captured(image, reference_limits).result.peak_heap_cells;
        for (std::uint64_t cells = std::max<std::uint64_t>(1, peak / 3); cells <= peak + 2; ++cells) {
            compare_with_tier_0(image, cache, label + " with " + std::to_string(cells) + " cells", {},
                                [&](nvm::RunLimits& limits) {
                                    adjust_quantum(limits);
                                    limits.max_heap_cells = cells;
                                });
        }
        if (programs_run()) {
            const auto counts = cache.statistics().region_counts;
            check(counts.helpers > 0, label + ": allocations ran as helpers");
            check(counts.traps > 0, label + ": a heap limit trapped in place");
        }
    }
}

NEURA_TEST(tier, operand_counts_above_255_run_on_the_interpreter_like_tier_0) {
    // A list literal, an array literal, a text list and a call take 300
    // operands, more than Op::width counts: formation declines those exits
    // (a deoptimization, counted as an exit), so the interpreter runs the
    // blocks, in programs and in programs run by the tier 3 IR interpreter.
    const auto image = build_program({tier_program(environment, "wide-operands")});
    const auto reference = run_captured(image, limits_at(0), std::nullopt, {"all"});
    check(reference.result.completed, "the wide operands run at tier 0");
    check_equal(reference.output, std::string{"list 135150\narray 135150\ntext 2300\ncall 943\n"},
                "tier 0 output");
    for (const bool interpreted : {false, true}) {
        for (const char* kind : {"all", "list", "array", "text", "call"}) {
            auto options = eager_programs();
            if (interpreted) {
                options.tier3 = nvm::TierOptions::Tier3::Interp;
                options.native_after = 1;
            }
            nvm::TierCache cache(image, options);
            const std::string label = std::string(kind) + (interpreted ? " on the tier 3 interpreter" : " in programs");
            compare_with_tier_0(image, cache, label, {kind});
            if (programs_run()) {
                check(cache.statistics().region_counts.exits > 0, label + ": the wide exits were declined");
            }
        }
    }
}

NEURA_TEST(tier, wide_named_calls_defaults_and_holes_run_like_tier_0) {
    // 300 named arguments, in parameter order and reversed through hidden
    // locals, 299 inserted defaults, and an interpolated string with 300
    // holes (docs/design/Calls030.md, Lowering and artifacts): exits with
    // more than 255 operands are declined by formation and run on the
    // interpreter, so every tier must print the tier 0 output.
    const auto image = build_program({tier_program(environment, "wide-calls")});
    const auto reference = run_captured(image, limits_at(0), std::nullopt, {"all"});
    check(reference.result.completed, "the wide calls run at tier 0");
    check_equal(reference.output, std::string{"order 180901\nreverse 180901\ndefaults 45850\nholes 599\n"},
                "tier 0 output");
    for (const bool interpreted : {false, true}) {
        for (const char* kind : {"all", "order", "reverse", "defaults", "holes"}) {
            auto options = eager_programs();
            if (interpreted) {
                options.tier3 = nvm::TierOptions::Tier3::Interp;
                options.native_after = 1;
            }
            nvm::TierCache cache(image, options);
            const std::string label = std::string(kind) + (interpreted ? " on the tier 3 interpreter" : " in programs");
            compare_with_tier_0(image, cache, label, {kind});
        }
    }
}

// What the function programs of `image` hold of the NVR 1.7 operations, formed
// from the blocks `cache` has lifted (run the image through the cache first).
struct ProgramOps {
    std::uint64_t programs = 0;
    // Returns of several words, and calls to functions that return them.
    std::uint64_t multi_returns = 0;
    std::uint64_t multi_calls = 0;
    // Component reads and writes run inside the program.
    std::uint64_t components = 0;
    // Allocate, repeat, append and remove on aggregate collections as helpers.
    std::uint64_t aggregate_helpers = 0;
    // The same kinds of exit in the image's functions that formed a program: a
    // program takes every one of them (none is a deoptimization).
    std::uint64_t image_multi_returns = 0;
    std::uint64_t image_multi_calls = 0;
    std::uint64_t image_components = 0;
    std::uint64_t image_aggregate_helpers = 0;
    // Storage region operations (NVR 1.7) run as helpers, those exits in the
    // image's functions that formed a program, and the Return ops of programs
    // of functions that enter a region (which release what the frame left open).
    std::uint64_t region_helpers = 0;
    std::uint64_t image_region_ops = 0;
    std::uint64_t region_returns = 0;
};

ProgramOps program_ops(const nvr::Image& image, nvm::TierCache& cache) {
    ProgramOps ops;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto formation = nvm::tier2::form_program(image, function, [&](std::uint32_t block) {
            nvm::tier2::BlockForm form;
            const auto& decoded = image.functions[function].blocks[block];
            const auto& graph = image.graphs[decoded.graph];
            if (graph.nodes.empty()) {
                if (!graph.outputs.empty()) form.kind = nvm::tier2::BlockForm::Kind::Wired;
                else if (decoded.exits.size() == 1) form.kind = nvm::tier2::BlockForm::Kind::Empty;
                return form;
            }
            const auto settled = cache.lookup(function, block);
            if (!settled.settled) form.pending = true;
            else if (settled.block) {
                form.kind = nvm::tier2::BlockForm::Kind::Lifted;
                form.lifted = settled.block;
            }
            return form;
        }, false);
        if (!formation.region) continue;
        ++ops.programs;
        const auto& program = *formation.region;
        for (const auto& block : image.functions[function].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::Return && exit.arguments.size() > 1) ++ops.image_multi_returns;
                if (exit.kind == nvr::ExitKind::Call && !image.functions[exit.target].more_results.empty()) {
                    ++ops.image_multi_calls;
                }
                if (exit.kind != nvr::ExitKind::State) continue;
                ops.image_region_ops += nvr::is_region_operation(exit.operation);
                if (exit.operation == nvr::StateOp::ReadComponent || exit.operation == nvr::StateOp::WriteComponent) {
                    ++ops.image_components;
                } else if (exit.operation == nvr::StateOp::AllocateCollection ||
                           exit.operation == nvr::StateOp::RepeatCollection) {
                    ops.image_aggregate_helpers += nvr::collection_components(image, exit.immediate) != nullptr;
                } else if (exit.operation == nvr::StateOp::AppendElement || exit.operation == nvr::StateOp::RemoveElement) {
                    ops.image_aggregate_helpers +=
                        !exit.arguments.empty() && nvr::collection_components(image, exit.arguments[0].type) != nullptr;
                }
            }
        }
        for (const auto& op : program.code) {
            using Code = nvm::tier2::Code;
            if (op.code == Code::Return && op.width > 1) ++ops.multi_returns;
            if (op.code == Code::Return && program.enters_region) ++ops.region_returns;
            if (op.code == Code::Helper && nvr::is_region_operation(program.exits[op.index]->operation)) {
                ++ops.region_helpers;
            }
            if (op.code == Code::Call && !image.functions[op.a].more_results.empty()) ++ops.multi_calls;
            if (op.code == Code::State || op.code == Code::Helper) {
                const auto operation = program.exits[op.index]->operation;
                if (operation == nvr::StateOp::ReadComponent || operation == nvr::StateOp::WriteComponent) {
                    ops.components += op.code == Code::State;
                } else if (op.code == Code::Helper &&
                           (operation == nvr::StateOp::AllocateCollection || operation == nvr::StateOp::RepeatCollection ||
                            operation == nvr::StateOp::AppendElement || operation == nvr::StateOp::RemoveElement)) {
                    const auto& arguments = program.exits[op.index]->arguments;
                    const auto type = operation == nvr::StateOp::AllocateCollection ||
                                              operation == nvr::StateOp::RepeatCollection
                                          ? program.exits[op.index]->immediate
                                          : (arguments.empty() ? 0 : arguments[0].type);
                    ops.aggregate_helpers += nvr::collection_components(image, type) != nullptr;
                }
            }
        }
    }
    return ops;
}

NEURA_TEST(tier, multi_word_results_run_in_every_tier) {
    // Functions that return two and three words (NVR 1.7, mixed int, float and
    // text), called in a loop, recursively, and with the words discarded. Tier
    // 2 and tier 3 run the returns and the calls themselves
    // (docs/design/Storage030.md, "Images and runtime"), so every mode must end
    // with the reference run's output, steps and peak heap.
    const auto image = multi_result_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    check_equal(reference.output, std::string{"2.5\nw\n44850\n1225\n50\n"}, "tier 0 output");
    check_same(run_captured(image, limits_at(0)), reference, "a second tier 0 run");
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        for (const bool programs : {false, true}) {
            auto options = eager_programs();
            options.tier3 = tier3;
            options.native_after = 1;
            if (!programs) options.programs = nvm::TierOptions::Programs::Off;
            const std::string label =
                std::string("tier3 ") + (tier3 == Tier3::Off ? "off" : tier3 == Tier3::Interp ? "interp" : "native") +
                (programs ? " with programs" : " with regions");
            nvm::TierCache cache(image, options);
            // Twice on one cache, so the second run starts with formed code.
            compare_with_tier_0(image, cache, label, {});
            compare_with_tier_0(image, cache, label + " again", {});
            if (programs && programs_run()) {
                const auto counts = cache.statistics();
                check(counts.lifted_by_hint > 0 && counts.programs > 0,
                      label + ": the hinted blocks were lifted into programs");
                // The multi-word returns and calls are ops of the programs, not
                // deoptimizations. Where tier 3 native code is unsupported
                // (AArch64, macOS), NEURA_JIT=on compiles tier 2 code instead,
                // and this fixture's calls are not counted in programs there;
                // the identical runs above are the evidence on those platforms.
                const auto ops = program_ops(image, cache);
                check(ops.image_multi_returns >= 3 && ops.image_multi_calls >= 3, label + ": the image has them");
                check_equal(ops.multi_returns, ops.image_multi_returns, label + ": every multi-word return is an op");
                check_equal(ops.multi_calls, ops.image_multi_calls, label + ": every multi-word call is an op");
                if (jit::native::supported()) {
                    check(counts.region_counts.calls > 0 && counts.region_counts.returns > 0,
                          label + ": calls and returns run in programs");
                    // Only the prints' host exits are left as deoptimizations.
                    check(counts.region_counts.exits <= counts.region_counts.calls,
                          label + ": no call or return deoptimized: " + std::to_string(counts.region_counts.exits));
                }
                if (tier3 != Tier3::Off && jit::native::supported()) {
                    check(counts.native_programs > 0 && counts.native.steps > 0,
                          label + ": tier 3 built and ran the programs");
                }
            }
        }
    }
    nvm::TierCache tier_one(image, eager_programs());
    check_same(run_captured(image, limits_at(1, &tier_one)), reference, "tier 1");
    // The default thresholds, and limits that land inside the multi-word calls
    // and returns.
    nvm::TierCache defaults(image, nvm::TierOptions{});
    check_same(run_captured(image, limits_at(2, &defaults)), reference, "default thresholds");
    for (const std::uint64_t steps : {1ULL, 7ULL, 40ULL, 333ULL, 1500ULL}) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "step limit " + std::to_string(steps), {},
                            [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 1; ++cells) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "heap limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    // The shadow oracle compares frames, including the words a multi-word
    // call wrote into consecutive slots.
    check_clean(image, "multi-word results", {});
}

const char* const aggregate_output =
    "3\n2\n3.5\n9.25\n4\n5\n8\n4\n7\n2\n2\n42\n40\n780\n70\n37\n0.25\n300\n6\n105\n12066\n2\n1.5\n";

NEURA_TEST(tier, aggregate_collections_run_in_every_tier) {
    // Arrays and lists of two- and three-component elements (NVR 1.7, mixing int,
    // float, text, object and array components): allocate, repeat, append,
    // remove, read and write a component, length, version, and loops. The texts,
    // objects and arrays are kept alive only by components, under many
    // collections. Tier 2 and tier 3 decline every operation on such a
    // collection themselves (docs/design/Storage030.md, "Images and runtime"):
    // component reads and writes inside the program, the allocations, appends
    // and removals as helpers. Every mode must end with the reference run's
    // output, steps and peak heap.
    const auto image = aggregate_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    check_equal(reference.output, std::string{aggregate_output}, "tier 0 output");
    // Garbage alone is over 4000 cells, so the peak shows that collections ran,
    // and the output that they kept every component's referent.
    check(reference.result.peak_heap_cells < 1500, "collections ran: peak " +
                                                       std::to_string(reference.result.peak_heap_cells));
    check_same(run_captured(image, limits_at(0)), reference, "a second tier 0 run");
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        for (const bool programs : {false, true}) {
            auto options = eager_programs();
            options.tier3 = tier3;
            options.native_after = 1;
            if (!programs) options.programs = nvm::TierOptions::Programs::Off;
            const std::string label =
                std::string("tier3 ") + (tier3 == Tier3::Off ? "off" : tier3 == Tier3::Interp ? "interp" : "native") +
                (programs ? " with programs" : " with regions");
            nvm::TierCache cache(image, options);
            compare_with_tier_0(image, cache, label, {});
            compare_with_tier_0(image, cache, label + " again", {});
            if (programs && programs_run()) {
                const auto counts = cache.statistics();
                check(counts.lifted_by_hint > 0 && counts.programs > 0,
                      label + ": the hinted blocks were lifted into programs");
                // As in the multi-word test: program counts are kept where tier
                // 3 native code is supported; elsewhere NEURA_JIT=on compiles
                // tier 2 code and the identical runs above are the evidence.
                const auto ops = program_ops(image, cache);
                check(ops.image_components >= 4 && ops.image_aggregate_helpers >= 4, label + ": the image has them");
                check_equal(ops.components, ops.image_components, label + ": every component access is an op");
                check_equal(ops.aggregate_helpers, ops.image_aggregate_helpers,
                            label + ": every aggregate allocation, append and removal is a helper");
                if (jit::native::supported()) {
                    check(counts.region_counts.calls > 0 && counts.region_counts.returns > 0,
                          label + ": calls and returns run in programs");
                    check(counts.region_counts.helpers > 0, label + ": the aggregate allocations ran as helpers");
                }
                if (tier3 != Tier3::Off && jit::native::supported()) {
                    check(counts.native_programs > 0 && counts.native.steps > 0,
                          label + ": tier 3 built and ran the programs");
                }
            }
        }
    }
    nvm::TierCache tier_one(image, eager_programs());
    check_same(run_captured(image, limits_at(1, &tier_one)), reference, "tier 1");
    nvm::TierCache defaults(image, nvm::TierOptions{});
    check_same(run_captured(image, limits_at(2, &defaults)), reference, "default thresholds");
    // Limits that land inside the aggregate operations and between collections.
    for (const std::uint64_t steps : {1ULL, 7ULL, 40ULL, 333ULL, 1500ULL, 4000ULL}) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "step limit " + std::to_string(steps), {},
                            [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 1; cells += cells < 64 ? 1 : 7) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "heap limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    // The run that fits in exactly the peak completes: nothing live was freed
    // and nothing dead was counted.
    {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "the peak as the limit", {},
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = reference.result.peak_heap_cells; });
        auto limits = limits_at(0);
        limits.max_heap_cells = reference.result.peak_heap_cells;
        const auto exact = run_captured(image, limits);
        check(exact.result.completed && exact.output == aggregate_output, "the run fits its own peak");
    }
    // The shadow oracle compares the heap, whose collections of aggregates it
    // reads word by word.
    check_clean(image, "aggregate collections", {});
}

NEURA_TEST(tier, aggregate_traps_are_the_same_in_every_tier) {
    const auto image = aggregate_image(environment);
    // 1: index 1 of a one-element array, 2: an array slot never assigned, 3: a
    // write to index 5, 4: removal of index 3 from a one-element list.
    const std::vector<std::pair<std::size_t, std::string>> cases{
        {1, "index 1 for length 1"}, {2, "slot 4"}, {3, "index 5 for length 1"}, {4, "index 3 for length 1"}};
    for (const auto& [count, detail] : cases) {
        const std::vector<std::string> arguments(count, "x");
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        check(!reference.result.completed, "case " + std::to_string(count) + " traps");
        check_equal(reference.output, std::string{aggregate_output}, "case " + std::to_string(count) + " output");
        check(reference.result.trap.detail.find(detail) != std::string::npos,
              "case " + std::to_string(count) + " detail: " + reference.result.trap.detail);
        check(reference.result.trap.kind == (count == 2 ? nvm::TrapKind::UninitializedSlot
                                                         : nvm::TrapKind::IndexOutOfBounds),
              "case " + std::to_string(count) + " kind");
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "case " + std::to_string(count), arguments);
        compare_with_tier_0(image, cache, "case " + std::to_string(count) + " again", arguments);
        check_clean(image, "case " + std::to_string(count), arguments);
    }
    // A fifth argument selects no case.
    const auto none = run_captured(image, limits_at(0), std::nullopt, std::vector<std::string>(5, "x"));
    check(none.result.completed && none.result.status == 0, "five arguments run to the end");
}

NEURA_TEST(tier, aggregate_collections_cost_one_cell_per_word_in_every_tier) {
    // tests/backend/tier/aggregate-cells.nvra: 1 (arguments) + 7 (three two-word
    // elements) + 10 (two three-word elements, then one more) = 18 cells at the
    // peak, and 15 after the removal.
    const auto image = aggregate_cells_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs");
    check_equal(reference.result.peak_heap_cells, std::uint64_t{18}, "peak cells");
    for (const std::uint64_t cells : {17ULL, 16ULL, 15ULL, 7ULL}) {
        auto limits = limits_at(0);
        limits.max_heap_cells = cells;
        const auto run = run_captured(image, limits);
        check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::HeapLimit,
              "a limit of " + std::to_string(cells) + " cells is exceeded");
    }
    auto limits = limits_at(0);
    limits.max_heap_cells = 18;
    check(run_captured(image, limits).result.completed, "a limit of 18 cells holds");
    for (const bool programs : {false, true}) {
        auto options = eager_programs();
        options.native_after = 1;
        if (!programs) options.programs = nvm::TierOptions::Programs::Off;
        nvm::TierCache cache(image, options);
        compare_with_tier_0(image, cache, programs ? "programs" : "regions", {});
        compare_with_tier_0(image, cache, programs ? "programs again" : "regions again", {});
        if (programs && programs_run()) {
            const auto counts = cache.statistics();
            const auto ops = program_ops(image, cache);
            check(ops.image_aggregate_helpers >= 4, "the image has aggregate operations");
            check_equal(ops.aggregate_helpers, ops.image_aggregate_helpers, "the programs hold every one of them");
            // Every state operation of this image is on an aggregate collection
            // and the program forms with all of them (nothing is declined);
            // the entry function runs once, so the run itself stays at tier 0.
            check_equal(counts.program_stubs, std::uint64_t{0}, "no block of the program is a stub");
        }
    }
    check_clean(image, "aggregate cells", {});
}

const char* const region_output = "2\n1\n300\n5\n77\n18\n150\n42\n43\n44\n100\n99\n8\n";

// The options of one mode of the tier suite.
nvm::TierOptions region_mode(nvm::TierOptions::Tier3 tier3, bool programs) {
    auto options = eager_programs();
    options.tier3 = tier3;
    options.native_after = 1;
    if (!programs) options.programs = nvm::TierOptions::Programs::Off;
    return options;
}

std::string region_mode_label(nvm::TierOptions::Tier3 tier3, bool programs) {
    using Tier3 = nvm::TierOptions::Tier3;
    return std::string("tier3 ") + (tier3 == Tier3::Off ? "off" : tier3 == Tier3::Interp ? "interp" : "native") +
           (programs ? " with programs" : " with regions");
}

NEURA_TEST(tier, storage_regions_run_in_every_tier) {
    // tests/backend/tier/region-storage.nvra (NVR 1.7): nested regions per block and per loop
    // iteration, release on return and on break and continue paths, a fresh array and a holder
    // moved to the caller's region on return, region lists that grow in place (the hot loop
    // appends, which tier 3 inlines for a heap list), allocation through a token, and region
    // entries that hold the only references to heap objects across collections. Function
    // programs of tier 2 and tier 3 run every region operation as a helper through the reference
    // state, and the return of a function that enters a region releases what its frame left
    // open, so every mode must end with the reference run's output, steps, peak heap cells and
    // peak stack cells.
    const auto image = region_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    check_equal(reference.output, std::string{region_output}, "tier 0 output");
    // The region of the loop is one iteration's 51 cells and the array of F17 grows to 40 * 4.
    check_equal(reference.result.peak_stack_cells, std::uint64_t{160}, "peak stack cells");
    check_equal(reference.result.live_stack_cells, std::uint64_t{0}, "no region cell outlives the run");
    check(reference.result.peak_heap_cells < 400, "collections ran: peak " +
                                                      std::to_string(reference.result.peak_heap_cells));
    check_same(run_captured(image, limits_at(0)), reference, "a second tier 0 run");
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        for (const bool programs : {false, true}) {
            const auto label = region_mode_label(tier3, programs);
            nvm::TierCache cache(image, region_mode(tier3, programs));
            compare_with_tier_0(image, cache, label, {});
            compare_with_tier_0(image, cache, label + " again", {});
            if (programs && programs_run()) {
                const auto counts = cache.statistics();
                check(counts.lifted_by_hint > 0 && counts.programs > 0,
                      label + ": the hinted blocks were lifted into programs");
                const auto ops = program_ops(image, cache);
                check(ops.region_helpers > 0, label + ": region operations are helpers of the programs");
                check(ops.region_returns > 0, label + ": returns of functions that enter a region are program ops");
                // Where tier 3 native code is unsupported (AArch64, macOS), NEURA_JIT=on compiles
                // tier 2 code instead and these counters differ; the identical runs above are the
                // evidence there.
                if (jit::native::supported()) {
                    check(counts.region_counts.calls > 0 && counts.region_counts.returns > 0 &&
                              counts.region_counts.helpers > 0,
                          label + ": calls, returns and helpers ran in programs");
                    if (tier3 != Tier3::Off) {
                        check(counts.native_programs > 0 && counts.native.steps > 0,
                              label + ": tier 3 built and ran the programs");
                    }
                }
            }
        }
    }
    nvm::TierCache tier_one(image, eager_programs());
    check_same(run_captured(image, limits_at(1, &tier_one)), reference, "tier 1");
    nvm::TierCache defaults(image, nvm::TierOptions{});
    check_same(run_captured(image, limits_at(2, &defaults)), reference, "default thresholds");
    for (const std::uint64_t steps : {1ULL, 7ULL, 40ULL, 333ULL, 1500ULL, 4000ULL}) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "step limit " + std::to_string(steps), {},
                            [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 1; cells += cells < 32 ? 1 : 9) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "heap limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    // The stack limit: exactly the peak completes, one less traps where the peak is reached, and
    // region cells do not count against the heap limit.
    for (std::uint64_t cells = 1; cells <= 170; cells += cells < 20 ? 1 : 7) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "stack limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_stack_cells = cells; });
    }
    for (const std::uint64_t cells : {159ULL, 160ULL}) {
        auto limits = limits_at(0);
        limits.max_stack_cells = cells;
        const auto run = run_captured(image, limits);
        check_equal(run.result.completed, cells == 160, "a stack limit of " + std::to_string(cells));
        if (cells == 159) {
            check(run.result.trap.kind == nvm::TrapKind::StackLimit, "the trap is the stack limit");
            check(run.result.trap.detail.find("region allocation of 4 cells") != std::string::npos,
                  "the detail names the allocation: " + run.result.trap.detail);
            check_equal(run.result.live_stack_cells, std::uint64_t{0}, "a trap releases every region");
        }
    }
    {
        // A heap limit below the heap peak does not touch the regions' arrays.
        auto limits = limits_at(0);
        limits.max_heap_cells = reference.result.peak_heap_cells;
        const auto exact = run_captured(image, limits);
        check(exact.result.completed && exact.output == region_output, "the run fits its own heap peak");
    }
    check_clean(image, "storage regions", {});
}

NEURA_TEST(tier, storage_region_traps_are_the_same_in_every_tier) {
    const auto image = region_image(environment);
    struct Case {
        std::size_t arguments;
        nvm::TrapKind kind;
        std::string detail;
        std::string extra_output;
        std::string message;
    };
    using nvm::TrapKind;
    const std::vector<Case> cases{
        {1, TrapKind::ReleasedStorage, "handle ", "", "released storage accessed"},
        // The hot loop of case 2 sums 300 ones before the release.
        {2, TrapKind::ReleasedStorage, "handle ", "300\n", "released storage accessed"},
        {3, TrapKind::StackLimit, "region allocation of 2147483649 cells", "", "stack limit exceeded"},
        {4, TrapKind::InvalidRegion, "does not enclose", "", "invalid region operation"},
        {5, TrapKind::InvalidRegion, "is not a live region of this task", "", "invalid region operation"},
        {6, TrapKind::IndexOutOfBounds, "index 5 for length 2", "", "index out of bounds"},
        {7, TrapKind::InvalidRegion, "freed by its release", "", "invalid region operation"},
        {8, TrapKind::InvalidRegion, "token 999", "", "invalid region operation"},
        {9, TrapKind::InvalidRegion, "is not owned by a live region", "", "invalid region operation"},
    };
    for (const auto& item : cases) {
        const std::vector<std::string> arguments(item.arguments, "x");
        const auto name = "case " + std::to_string(item.arguments);
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        check(!reference.result.completed, name + " traps");
        check_equal(reference.output, std::string{region_output} + item.extra_output, name + " output");
        check(reference.result.trap.kind == item.kind, name + " kind");
        check(reference.result.trap.detail.find(item.detail) != std::string::npos,
              name + " detail: " + reference.result.trap.detail);
        check(nvm::describe(reference.result.trap, image).find(item.message) != std::string::npos,
              name + " message: " + nvm::describe(reference.result.trap, image));
        // Nothing a trap leaves open survives it.
        check_equal(reference.result.live_stack_cells, std::uint64_t{0}, name + " live stack cells");
        using Tier3 = nvm::TierOptions::Tier3;
        for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
            for (const bool programs : {false, true}) {
                nvm::TierCache cache(image, region_mode(tier3, programs));
                const auto label = name + " " + region_mode_label(tier3, programs);
                compare_with_tier_0(image, cache, label, arguments);
                compare_with_tier_0(image, cache, label + " again", arguments);
                if (item.arguments == 2 && programs && programs_run() && jit::native::supported()) {
                    // The loop of F18 ran as a program, and as native code in tier 3, before the
                    // second call found its array released.
                    const auto counts = cache.statistics();
                    check(counts.programs > 0, label + ": the hot loop was formed into a program");
                    if (tier3 == Tier3::Native) {
                        check(counts.native_programs > 0 && counts.native.steps > 0,
                              label + ": the hot loop ran as native code");
                    }
                }
            }
        }
        check_clean(image, name, arguments);
        // Recorded and replayed, the trap is the same: its kind is in the trace file, and a
        // replay reproduces it without the host.
        {
            CapturingConsole console;
            nvm::HostRegistry registry;
            registry.add(console);
            const auto bindings = nvm::bind(image, registry);
            const auto trace = nvm::record(image, bindings, arguments, limits_at(0));
            check(!trace.outcome.completed && trace.outcome.trap == item.kind, name + " is recorded as a trap");
            check_equal(trace.peak_stack_cells, reference.result.peak_stack_cells, name + " recorded peak stack cells");
            const auto text = nvm::write_trace(trace);
            const auto read = nvm::read_trace(text);
            check(read.outcome == trace.outcome, name + " the trace file keeps the trap");
            const auto replayed = nvm::replay(image, read, arguments, limits_at(0));
            check(replayed.matches, name + " replays: " + replayed.difference);
            check(replayed.trace.outcome.trap == item.kind, name + " the replay traps the same way");
            check_equal(replayed.trace.peak_stack_cells, reference.result.peak_stack_cells, name + " replayed peak stack cells");
        }
    }
    // A tenth argument selects no case.
    const auto none = run_captured(image, limits_at(0), std::nullopt, std::vector<std::string>(10, "x"));
    check(none.result.completed && none.result.status == 0 && none.output == region_output, "ten arguments run to the end");
    // Handles are never reused: a released region's entry stays released, and a handle
    // that was never assigned is still the invalid handle of 1.6.
    check(describe_trap(run_captured(image, limits_at(0), std::nullopt, {"x"}).result, image)
                  .find("invalid reference handle") == std::string::npos,
          "a released entry is not an invalid handle");
}

NEURA_TEST(tier, storage_regions_of_tasks_are_their_own) {
    // The root and two children each enter a region and park holding it; one child returns with
    // its region open. The token variant has the second child use the root's token, read from a
    // global: not one of its own regions, so it traps.
    const auto image = region_tasks_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the tasks run");
    check_equal(reference.output, std::string{"11\n22\n5\n"}, "output");
    check_equal(reference.result.peak_stack_cells, std::uint64_t{10}, "peak stack cells");
    check_equal(reference.result.live_stack_cells, std::uint64_t{0}, "no region cell outlives the run");
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        for (const bool programs : {false, true}) {
            nvm::TierCache cache(image, region_mode(tier3, programs));
            const auto label = region_mode_label(tier3, programs);
            compare_with_tier_0(image, cache, label, {});
            compare_with_tier_0(image, cache, label + " again", {});
        }
    }
    for (const std::uint64_t quantum : {1ULL, 2ULL, 5ULL}) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "quantum " + std::to_string(quantum), {},
                            [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
    }
    for (const std::uint64_t cells : {1ULL, 5ULL, 6ULL, 9ULL, 10ULL}) {
        nvm::TierCache cache(image, eager_programs());
        compare_with_tier_0(image, cache, "stack limit " + std::to_string(cells), {},
                            [&](nvm::RunLimits& limits) { limits.max_stack_cells = cells; });
    }
    check_clean(image, "storage regions of tasks", {});
    const auto stolen = region_tasks_image(environment, true);
    const auto trapped = run_captured(stolen, limits_at(0));
    check(!trapped.result.completed && trapped.result.trap.kind == nvm::TrapKind::InvalidRegion,
          "a token of another task is no region here: " + describe_trap(trapped.result, stolen));
    check_equal(trapped.result.live_stack_cells, std::uint64_t{0}, "the trap released every task's regions");
    nvm::TierCache cache(stolen, eager_programs());
    compare_with_tier_0(stolen, cache, "the token variant", {});
    check_clean(stolen, "the token variant", {});
}

const char* const region_tiers_output = "19900\n6375\n1400\n5050\n4950\n";

NEURA_TEST(tier, storage_regions_are_released_on_every_exit_of_compiled_code) {
    // tests/backend/tier/region-tiers.nvra (NVR 1.7): region operations inside hot loops that
    // tiers 2 and 3 compile. A callee returns with its region open from a native caller (F3, F4),
    // continue and break paths each release (F5), a region stays open around an inlined call (F6),
    // each level of a recursion owns a region its return releases (F7), and a callee moves a
    // fresh array to its caller's region (F9, F10). Every mode ends with tier 0's output, steps,
    // peak heap cells and peak stack cells, with no region cell left, under every step, frame and
    // stack limit; and the shadow oracle, which compares every task's regions at each return of
    // compiled code, deoptimization included, finds no difference.
    const auto image = region_tiers_image(environment);
    const auto reference = run_captured(image, limits_at(0));
    check(reference.result.completed, "the image runs at tier 0");
    check_equal(reference.output, std::string{region_tiers_output}, "tier 0 output");
    // The recursion of F7: 101 levels of 1 + 2 cells.
    check_equal(reference.result.peak_stack_cells, std::uint64_t{303}, "peak stack cells");
    check_equal(reference.result.live_stack_cells, std::uint64_t{0}, "no region cell outlives the run");
    // Tier 3 pops a frame in place only without --profile, so both are compared.
    const Adjust no_profile = [](nvm::RunLimits& limits) { limits.profile = false; };
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        for (const bool programs : {false, true}) {
            const auto label = region_mode_label(tier3, programs);
            nvm::TierCache cache(image, region_mode(tier3, programs));
            compare_with_tier_0(image, cache, label, {});
            compare_with_tier_0(image, cache, label + " again", {});
            compare_with_tier_0(image, cache, label + " without profile", {}, no_profile);
            if (!programs || !programs_run()) continue;
            const auto ops = program_ops(image, cache);
            // Every block of the functions with regions ran, so their programs hold every one of
            // their region operations, each as a helper.
            check(ops.image_region_ops >= 20, label + ": the image has region operations");
            check_equal(ops.region_helpers, ops.image_region_ops, label + ": every region operation is a helper");
            check(ops.region_returns >= 4, label + ": the returns of functions that enter regions are program ops");
            if (jit::native::supported()) {
                const auto counts = cache.statistics();
                check(counts.region_counts.helpers > 0 && counts.region_counts.returns > 0,
                      label + ": helpers and returns ran in programs");
                if (tier3 != Tier3::Off) {
                    check(counts.native_programs > 0 && counts.native.steps > 0, label + ": tier 3 ran the programs");
                }
            }
        }
    }
    // Limits land inside compiled code with regions open: a step limit deoptimizes at every
    // point, a frame limit inside the recursion, and a stack limit at each region allocation.
    for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        const auto label = region_mode_label(tier3, true);
        nvm::TierCache cache(image, region_mode(tier3, true));
        for (std::uint64_t steps = 1; steps <= reference.result.steps + 1; steps += steps < 64 ? 3 : 61) {
            compare_with_tier_0(image, cache, label + " step limit " + std::to_string(steps), {},
                                [&](nvm::RunLimits& limits) {
                                    limits.max_steps = steps;
                                    limits.profile = false;
                                });
        }
        for (const std::uint32_t frames : {1U, 2U, 3U, 50U, 101U, 102U, 103U}) {
            compare_with_tier_0(image, cache, label + " frame limit " + std::to_string(frames), {},
                                [&](nvm::RunLimits& limits) {
                                    limits.max_frames = frames;
                                    limits.profile = false;
                                });
        }
        for (std::uint64_t cells = 1; cells <= 305; cells += cells < 12 ? 1 : 13) {
            compare_with_tier_0(image, cache, label + " stack limit " + std::to_string(cells), {},
                                [&](nvm::RunLimits& limits) {
                                    limits.max_stack_cells = cells;
                                    limits.profile = false;
                                });
        }
        for (const std::uint64_t cells : {302ULL, 303ULL}) {
            compare_with_tier_0(image, cache, label + " stack limit " + std::to_string(cells), {},
                                [&](nvm::RunLimits& limits) { limits.max_stack_cells = cells; });
        }
    }
    {
        auto limits = limits_at(0);
        limits.max_stack_cells = 302;
        const auto run = run_captured(image, limits);
        check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::StackLimit,
              "one cell below the recursion's peak traps");
        check_equal(run.result.live_stack_cells, std::uint64_t{0}, "the trap releases every level's region");
    }
    // Case 1 reads its array after releasing it, in the program that summed it; case 2 overflows
    // in F2, inlined into a loop, while the loop's region is open.
    const std::vector<nvm::TrapKind> cases{nvm::TrapKind::ReleasedStorage, nvm::TrapKind::Program};
    for (std::size_t c = 0; c < cases.size(); ++c) {
        const std::vector<std::string> arguments(c + 1, "x");
        const auto name = "case " + std::to_string(c + 1);
        const auto trapped = run_captured(image, limits_at(0), std::nullopt, arguments);
        check(!trapped.result.completed && trapped.result.trap.kind == cases[c],
              name + " traps: " + describe_trap(trapped.result, image));
        check_equal(trapped.result.live_stack_cells, std::uint64_t{0}, name + " releases every region");
        for (const auto tier3 : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
            nvm::TierCache cache(image, region_mode(tier3, true));
            const auto label = name + " " + region_mode_label(tier3, true);
            compare_with_tier_0(image, cache, label, arguments);
            compare_with_tier_0(image, cache, label + " again", arguments, no_profile);
            if (c == 0 && tier3 == Tier3::Native && programs_run() && jit::native::supported()) {
                // The read after the release found no entry in machine code.
                check(cache.statistics().native.state_traps > 0, label + ": the released read failed in machine code");
            }
        }
        check_clean(image, name, arguments);
    }
    check_clean(image, "region tiers", {});
    check_clean(image, "region tiers without profile", {}, no_profile);
    // Deoptimizations with regions open, inside inlined code too (the standard variant, without
    // --profile, inlines), are sync points: the oracle compares the region stacks there.
    for (std::uint64_t steps = 50; steps <= reference.result.steps; steps += 487) {
        check_clean(image, "region tiers with " + std::to_string(steps) + " steps", {},
                    [&](nvm::RunLimits& limits) {
                        limits.max_steps = steps;
                        limits.profile = false;
                    });
    }
}

NEURA_TEST(tier, the_shadow_oracle_syncs_inside_a_long_loop_of_a_program_and_finds_a_planted_difference) {
    // A loop of about half a million blocks that runs in one program: the
    // oracle looks every shadow_sync_blocks blocks, not once at the end.
    const auto image = build_program({tier_program(environment, "program-helpers")});
    const std::vector<std::string> arguments{"stub", "100000"};
    const auto syncs = check_clean(image, "a long loop", arguments);
    if (!programs_run()) return;
    check(syncs >= 6, "the oracle synced inside the loop: " + std::to_string(syncs));
    // A difference planted in the middle of the run is reported at a sync
    // point inside the loop, not at the end of the run.
    for (const auto perturb : {Perturb::SlotValue, Perturb::SlotInitialized, Perturb::LiveCells, Perturb::Steps}) {
        nvm::TierCache cache(image, eager_programs());
        auto limits = limits_at(2, &cache);
        Hooks hooks;
        hooks.hooks.perturb = perturb;
        hooks.hooks.at_step = 200'000;
        limits.tier_shadow = &hooks.hooks;
        run_captured(image, limits, std::nullopt, arguments);
        check(hooks.hooks.perturbed, "the run was perturbed");
        check_equal(hooks.reports.size(), std::size_t{1}, "one report");
        if (!hooks.reports.empty()) {
            check(hooks.reports.front().find("after compiled code returned") != std::string::npos,
                  "the difference is reported inside the loop: " + hooks.reports.front());
        }
    }
}

NEURA_TEST(tier, the_shadow_oracle_checks_helpers_and_finds_a_difference_planted_in_the_heap) {
    const auto image = build_program({tier_program(environment, "program-helpers")});
    for (const auto& [kind, size] : helper_cases) check_clean(image, kind, {kind, size});
    check_clean(image, "kernel", {"kernel", "3"});
    for (const auto* kind : {"free", "remove"}) check_clean(image, kind, {kind, "5"});
    // A trap in a helper ends the run there: the oracle compares it at the
    // trap event, which has no sync point of its own before it.
    check_clean(image, "alloc with a heap limit", {"alloc", "6"},
                [](nvm::RunLimits& limits) { limits.max_heap_cells = 40; });
    if (!programs_run()) return;
    for (const auto perturb : {Perturb::HeapField, Perturb::HeapInitialized, Perturb::ListVersion}) {
        nvm::TierCache cache(image, eager_programs());
        auto limits = limits_at(2, &cache);
        Hooks hooks;
        hooks.hooks.perturb = perturb;
        hooks.hooks.at_step = 100;
        hooks.hooks.every_heap = true;
        limits.tier_shadow = &hooks.hooks;
        run_captured(image, limits, std::nullopt, {"alloc", "12"});
        check(hooks.hooks.perturbed, "the run was perturbed");
        check_equal(hooks.reports.size(), std::size_t{1}, "one report");
        if (!hooks.reports.empty()) {
            check(hooks.reports.front().find("heap handle ") != std::string::npos,
                  "the report names a heap entry: " + hooks.reports.front());
        }
    }
}

} // namespace neura::testing
