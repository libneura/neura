// Tier 3's heap access (src/nvm/tier3.hpp, the heap operations; heap.hpp,
// "Published layout"): field, element, length, tag, version and global
// reads and writes inline, their checks as deoptimizations, a field offset
// that depends on the entry's own field count, narrow and widened element
// storage, and the passes over them. Every run is compared with tier 0,
// wherever a step, heap or handle limit lands. The `tier3` suite
// (backend-tier3); the `tier3_check` suite runs under NEURA_TIER_CHECK=1
// (backend-tier3-check).
#include "graph_test_support.hpp"

#include "jit/regalloc.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/tier3_native.hpp"
#include "nvm/fleet.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_passes.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/names.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <tuple>

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;

// Every block lifted and every program formed at its first arrival, run as
// tier 3 IR on the IR interpreter from its first checkpoint.
// The tier-3 mode the heap tests run in: each runs once on the IR
// interpreter and once as machine code (on the interpreter where tier 3 has
// no code generator).
nvm::TierOptions::Tier3 heap_mode = nvm::TierOptions::Tier3::Interp;

template <typename Body>
void in_each_mode(Body&& body) {
    for (const auto mode : {nvm::TierOptions::Tier3::Interp, nvm::TierOptions::Tier3::Native}) {
        heap_mode = mode;
        body();
    }
    heap_mode = nvm::TierOptions::Tier3::Interp;
}

nvm::TierOptions heap_options() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = heap_mode;
    options.native_after = 1;
    return options;
}

// Without --profile, so that the standard variant runs (the profile variant
// writes and allocates through the reference operations).
nvm::RunLimits heap_limits(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    // The programs here are small: their heap-limit sweeps and their
    // collection checks need collections within a few hundred cells.
    limits.soft_heap_window = 256;
    return limits;
}

using Adjust = std::function<void(nvm::RunLimits&)>;

void check_same_capture(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
}

// Runs `image` at tier 0 and through `cache` under `adjust`; the tier-0 run.
Captured same_as_tier_0(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
                        const std::vector<std::string>& arguments, const Adjust& adjust = {}) {
    auto reference_limits = heap_limits(0);
    if (adjust) adjust(reference_limits);
    auto reference = run_captured(image, reference_limits, std::nullopt, arguments);
    auto limits = heap_limits(2, &cache);
    if (adjust) adjust(limits);
    check_same_capture(run_captured(image, limits, std::nullopt, arguments), reference, label);
    return reference;
}

bool machine_code_runs() { return nvm::tier_ceiling() >= 2 && jit::native::supported(); }

nvr::Image heap_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "heap.nra"});
}

// The function program of `function` in `cache` (formed now if no run has).
const nvm::tier2::Region* function_program(nvm::TierCache& cache, std::uint32_t function) {
    return cache.program(function, 0).region;
}

// The native programs a cache made, of every variant, with their IR.
std::vector<const t3::Function*> native_functions(const nvr::Image& image, nvm::TierCache& cache) {
    std::vector<const t3::Function*> list;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto* program = function_program(cache, function);
        if (!program) continue;
        for (unsigned i = 0; i < t3::variant_count; ++i) {
            const auto variant = static_cast<t3::Variant>(i);
            if (const auto* code = cache.native_code(*program, variant)) list.push_back(&code->generic(image).ir);
        }
    }
    return list;
}

std::size_t count_ops(const t3::Function& ir, t3::Op op) {
    std::size_t n = 0;
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) n += ir.insts[id].op == op ? 1 : 0;
    }
    return n;
}

const std::vector<std::vector<std::string>> heap_cases{
    {"objects", "30"}, {"append", "40"},   {"wide", "30"},  {"destroyed", "9"}, {"globals", "20"},
    {"classes", "24"}, {"cast", "11"},     {"names", "12"}, {"overrun", "12"},     {"around", "20"},
};

// --- Every case, and the IR it ran -------------------------------------------------------

void heap_operations_run_inline_and_every_run_matches_tier_0(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : heap_cases) same_as_tier_0(image, cache, "case " + arguments[0], arguments);
    // With --profile: the profile variant, its function steps the reference's.
    for (const auto& arguments : heap_cases) {
        same_as_tier_0(image, cache, "case " + arguments[0] + " with --profile", arguments,
                       [](nvm::RunLimits& limits) { limits.profile = true; });
    }
    const auto stats = cache.statistics();
    check(stats.native.entered > 0, "native programs were entered");
    std::map<t3::Op, std::size_t> ops;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto op : {t3::Op::Lookup, t3::Op::CheckKind, t3::Op::CheckInit, t3::Op::LoadField, t3::Op::StoreField,
                              t3::Op::LoadLength, t3::Op::LoadElement, t3::Op::StoreElement, t3::Op::LoadGlobal,
                              t3::Op::StoreGlobal, t3::Op::CheckGlobalInit, t3::Op::TestKind, t3::Op::Select,
                              t3::Op::CheckIndex}) {
            ops[op] += count_ops(*ir, op);
        }
        // No inline state operation is left to state() but text equality
        // (the profile and checkable variants write through it).
        for (const auto& in : ir->insts) {
            if (!t3::standard_variant(ir->variant)) break;
            if (in.op != t3::Op::StateCall || in.aux == t3::none) continue;
            check(ir->exits[in.aux]->operation == nvr::StateOp::TextEqual, "only text equality stays a state call");
        }
    }
    for (const auto& [op, n] : ops) check(n > 0, "the native programs hold heap op " + std::to_string(static_cast<int>(op)));
    check(stats.native.state_traps > 0, "a heap check deoptimized (destroyed, cast, overrun)");
    if (heap_mode == nvm::TierOptions::Tier3::Native && machine_code_runs()) {
        check_equal(stats.native_mode, std::string("native"), "machine code ran the heap cases");
        check(stats.native_rejections.empty(), "every native program got machine code: " + nvm::describe(stats));
    }
}

NEURA_TEST(tier3, heap_operations_run_inline_and_every_run_matches_tier_0) {
    in_each_mode([&] { heap_operations_run_inline_and_every_run_matches_tier_0(environment); });
}

// The traps of the heap checks are tier 1's, at every step limit around them.
void heap_runs_match_tier_0_at_every_step_limit(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : std::vector<std::vector<std::string>>{
             {"objects", "4"}, {"append", "4"}, {"wide", "4"}, {"destroyed", "4"}, {"classes", "5"}, {"cast", "4"}}) {
        const auto reference = run_captured(image, heap_limits(0), std::nullopt, arguments);
        const auto steps = reference.result.steps;
        for (std::uint64_t limit = 1; limit <= steps + 1; ++limit) {
            same_as_tier_0(image, cache, arguments[0] + " at step limit " + std::to_string(limit), arguments,
                           [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
        }
    }
}

NEURA_TEST(tier3, heap_runs_match_tier_0_at_every_step_limit) {
    in_each_mode([&] { heap_runs_match_tier_0_at_every_step_limit(environment); });
}

// --- Limits of the heap -------------------------------------------------------------------

// Every heap-cell limit from the one the first allocation needs to the
// peak + 2: collections at every allocation, HeapLimit in place in the
// helpers, the program interpreter and native code taking turns.
void heap_runs_match_tier_0_at_every_heap_cell_limit(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : std::vector<std::vector<std::string>>{{"objects", "12"}, {"append", "16"}, {"wide", "6"}}) {
        const auto reference = run_captured(image, heap_limits(0), std::nullopt, arguments);
        const auto peak = reference.result.peak_heap_cells;
        check(peak > 0, arguments[0] + " allocates");
        for (std::uint64_t limit = 1; limit <= peak + 2; ++limit) {
            same_as_tier_0(image, cache, arguments[0] + " at heap-cell limit " + std::to_string(limit), arguments,
                           [&](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
        }
    }
}

NEURA_TEST(tier3, heap_runs_match_tier_0_at_every_heap_cell_limit) {
    in_each_mode([&] { heap_runs_match_tier_0_at_every_heap_cell_limit(environment); });
}

// Every handle limit up to two past the last handle a run assigns.
void heap_runs_match_tier_0_at_every_handle_limit(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : std::vector<std::vector<std::string>>{{"objects", "10"}, {"append", "10"}}) {
        std::uint64_t limit = 0;
        bool trapped = true;
        // Up from no handle at all until a run no longer hits the limit, and
        // two more.
        for (std::uint64_t past = 0; past < 3 && limit < 10'000; ++limit) {
            const auto reference = same_as_tier_0(image, cache, arguments[0] + " at handle limit " + std::to_string(limit),
                                                  arguments, [&](nvm::RunLimits& limits) { limits.max_handles = limit; });
            trapped = !reference.result.completed && reference.result.trap.kind == nvm::TrapKind::HandleLimit;
            if (!trapped) ++past;
        }
        check(!trapped && limit > 3, arguments[0] + " reached a handle limit it does not hit");
    }
}

NEURA_TEST(tier3, heap_runs_match_tier_0_at_every_handle_limit) {
    in_each_mode([&] { heap_runs_match_tier_0_at_every_handle_limit(environment); });
}

// --- Field offsets (an entry's field count decides them) --------------------------------

// A field read and written through a Base reference whose entries are a
// Base, a Small (both one initialized word) and a Wide (70 fields: two
// words): the offset comes from the entry's count, not a constant.
void a_base_field_through_a_reference_to_an_entry_of_more_than_64_fields_uses_its_count(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "wide", {"wide", "30"});
    std::size_t counted = 0;
    std::size_t constant = 0;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& block : ir->blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir->insts[id];
                if (in.op != t3::Op::LoadField && in.op != t3::Op::StoreField) continue;
                (in.aux == t3::none ? counted : constant) += 1;
            }
        }
        for (const auto& test : ir->type_tests) {
            if (test.kind != static_cast<std::uint8_t>(nvm::EntryKind::Object) || test.types.size() < 3) continue;
            check(test.words == t3::none, "a set of layouts with one and two initialized words has no common count");
        }
    }
    check(counted >= 3, "the reads and the write through Base take the offset from the count");
    check(constant > 0, "fields of a class without subclasses of another word count use a constant offset");
}

NEURA_TEST(tier3, a_base_field_through_a_reference_to_an_entry_of_more_than_64_fields_uses_its_count) {
    in_each_mode([&] { a_base_field_through_a_reference_to_an_entry_of_more_than_64_fields_uses_its_count(environment); });
}

// --- Widened storage ------------------------------------------------------------------------

// A hand-built image: function 1 makes a uint8 list (or array) of three
// elements, stores a uint16 value 300 at index 1 (wider than the declared
// width: the store widens the storage to eight bytes), reads elements 1 and
// 0 back inline from the widened storage, and returns element 1. Function 0
// calls it nine times (the later calls run its native program) and returns
// the last result.
nvr::Image widening_image(bool array, bool read_first = false) {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    nvr::Image image;
    // 0 void, 1 int32, 2 uint8, 3 List<uint8>, 4 uint16, 5 text, 6 text[], 7 uint8[], 8 uint32
    image.types = {{Kind::Void},        {Kind::Signed, 32}, {Kind::Unsigned, 8}, {Kind::List, 0, 2},
                   {Kind::Unsigned, 16}, {Kind::Text},       {Kind::Array, 0, 5}, {Kind::Array, 0, 2},
                   {Kind::Unsigned, 32}};
    image.constants = {nvr::Constant{2, {1}},          nvr::Constant{2, {2}},          nvr::Constant{2, {3}},
                       nvr::Constant{8, {1, 0, 0, 0}}, nvr::Constant{4, {0x2c, 0x01}}, nvr::Constant{8, {0, 0, 0, 0}}};
    image.graphs = {nvr::Graph{}};
    const std::uint32_t collection = array ? 7 : 3;
    const auto block_of = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto state = [](nvr::StateOp operation, std::vector<nvr::Value> arguments, std::uint32_t result,
                          std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.arguments = std::move(arguments);
        exit.result_slot = result;
        exit.resume = resume;
        return exit;
    };
    nvr::Function work;
    work.parameter_count = 0;
    work.result_type = 1;
    work.frame_types = {collection, 1, 1};
    auto allocate = state(nvr::StateOp::AllocateCollection,
                          {{ValueKind::Constant, 2, 0}, {ValueKind::Constant, 2, 1}, {ValueKind::Constant, 2, 2}}, 0, 1);
    allocate.immediate = collection;
    const nvr::Value list{ValueKind::Slot, collection, 0};
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    done.arguments = {{ValueKind::Slot, 1, 1}};
    work.blocks = {block_of(allocate),
                   block_of(state(nvr::StateOp::WriteElement, {list, {ValueKind::Constant, 8, 3}, {ValueKind::Constant, 4, 4}},
                                  nvr::absent, 2)),
                   block_of(state(nvr::StateOp::ReadElement, {list, {ValueKind::Constant, 8, 3}}, 1, 3)),
                   block_of(state(nvr::StateOp::ReadElement, {list, {ValueKind::Constant, 8, 5}}, 2, 4)), block_of(done)};
    if (read_first) {
        // One more read, of the storage before the store widens it.
        work.blocks.push_back(block_of(state(nvr::StateOp::ReadElement, {list, {ValueKind::Constant, 8, 5}}, 2, 1)));
        work.blocks[0].exits[0].resume = 5;
    }
    const auto call = [](std::uint32_t result, std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = 1;
        exit.result_slot = result;
        exit.resume = resume;
        return exit;
    };
    nvr::Function main;
    main.parameter_count = 1;
    main.result_type = 1;
    main.frame_types = {6, 1, 1};
    nvr::Exit leave;
    leave.kind = nvr::ExitKind::Return;
    leave.arguments = {{ValueKind::Slot, 1, 2}};
    // Nine calls: the last ones run function 1's native program whatever
    // checkpoint arrival makes it native (NEURA_TIER3_AFTER).
    for (std::uint32_t k = 0; k < 9; ++k) main.blocks.push_back(block_of(call(k == 8 ? 2 : 1, k + 1)));
    main.blocks.push_back(block_of(leave));
    image.functions = {std::move(main), std::move(work)};
    image.entry = 0;
    return image;
}

void a_value_wider_than_a_narrow_collection_widens_it_and_the_widened_storage_is_read_inline(const Environment&) {
    for (const bool array : {false, true}) {
        const auto image = widening_image(array);
        const auto label = std::string(array ? "array" : "list");
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, label, {});
        check_equal(reference.result.status, 300, label + ": the widened element reads back at tier 0");
        const auto functions = native_functions(image, cache);
        check(!functions.empty(), label + ": native programs were made");
        std::size_t examined = 0;
        for (const auto* ir : functions) {
            if (ir->function != 1) continue;
            ++examined;
            check(count_ops(*ir, t3::Op::Widen) == 1, label + ": the store of a wide value goes through the heap");
            check(count_ops(*ir, t3::Op::LoadElement) == 2, label + ": both reads are inline");
            // V10 (docs/design/MemorySafety031.md, gap 3): the widening store
            // names the bounds check of its own index, and is rejected
            // without it or with the check of another index.
            const auto widen = static_cast<std::uint32_t>(
                std::find_if(ir->insts.begin(), ir->insts.end(), [](const t3::Inst& in) { return in.op == t3::Op::Widen; }) -
                ir->insts.begin());
            const auto guard = ir->insts[widen].guard;
            check(guard != t3::none && ir->insts[guard].op == t3::Op::CheckIndex,
                  label + ": the widening store names its bounds check");
            const auto clean = t3::verify(image, *ir);
            check(clean.empty(), label + ": the IR verifies" + (clean.empty() ? "" : ": " + clean.front()));
            const auto v10 = [&](const t3::Function& broken) {
                const auto violations = t3::verify(image, broken);
                return std::any_of(violations.begin(), violations.end(), [](const std::string& v) { return v.rfind("V10:", 0) == 0; });
            };
            auto unchecked = *ir;
            unchecked.insts[widen].guard = t3::none;
            check(v10(unchecked), label + ": V10 rejects a widening store without its check");
            auto other = *ir;
            other.insts[widen].operands[1] = other.insts[widen].operands[2];
            check(v10(other), label + ": V10 rejects a widening store of another index than its check's");
            // V16 (gap 31): a read after the store that uses the storage
            // width from before it.
            auto stale = *ir;
            for (auto& block : stale.blocks) {
                const auto place = std::find(block.insts.begin(), block.insts.end(), widen);
                if (place == block.insts.end()) continue;
                const auto access = static_cast<std::uint32_t>(
                    std::find_if(stale.insts.begin(), stale.insts.end(), [](const t3::Inst& in) { return in.op == t3::Op::LoadElement; }) -
                    stale.insts.begin());
                auto width = stale.insts[stale.insts[access].operands[2]];
                check(width.op == t3::Op::LoadStorage, label + ": the read after the store reads the storage width");
                width.origin_block = block.origin_block;
                const auto old = static_cast<std::uint32_t>(stale.insts.size());
                stale.insts.push_back(width);
                stale.insts[access].operands[2] = old;
                block.insts.insert(place, old);
                break;
            }
            const auto violations = t3::verify(image, stale);
            check(std::any_of(violations.begin(), violations.end(), [](const std::string& v) { return v.rfind("V16:", 0) == 0; }),
                  label + ": V16 rejects a read with the storage width from before the widening store");
        }
        check_equal(examined, std::size_t{1}, label + ": function 1 has a native program");
        check(cache.statistics().native.entered > 0, label + ": native code ran");
    }
}

// The storage width read before the store is not the one after it (rule V16;
// docs/design/MemorySafety031.md, gap 31).
NEURA_TEST(tier3, a_read_before_a_widening_store_leaves_the_reads_after_it_their_own_storage_width) {
    in_each_mode([&] {
        for (const bool array : {false, true}) {
            const auto image = widening_image(array, true);
            const auto label = std::string(array ? "array" : "list") + ", read before the store";
            nvm::TierCache cache(image, heap_options());
            const auto reference = same_as_tier_0(image, cache, label, {});
            check_equal(reference.result.status, 300, label + ": the widened element reads back at tier 0");
            std::size_t widening = 0;
            for (const auto* ir : native_functions(image, cache)) {
                widening += count_ops(*ir, t3::Op::Widen);
                const auto violations = t3::verify(image, *ir);
                check(violations.empty(), label + ": the IR verifies" + (violations.empty() ? "" : ": " + violations.front()));
            }
            check(widening > 0, label + ": a native program has the widening store");
        }
    });
}

NEURA_TEST(tier3, a_value_wider_than_a_narrow_collection_widens_it_and_the_widened_storage_is_read_inline) {
    in_each_mode([&] { a_value_wider_than_a_narrow_collection_widens_it_and_the_widened_storage_is_read_inline(environment); });
}

bool uses_combined_load(const nvr::Image& image, nvm::TierCache& cache) {
    for (const auto* ir : native_functions(image, cache)) {
        if (ir->function != 1) continue;
        for (const auto& unit : jit::native::entry_units(*ir)) {
            const auto lowered = jit::native::lower(*ir, unit);
            for (const auto& step : lowered.steps) {
                if (step.kind == jit::native::Kind::LoadElement && step.from_entry) return true;
            }
        }
    }
    return false;
}

NEURA_TEST(tier3, a_single_element_load_can_read_its_storage_width_from_the_owner) {
    if (!jit::native::supported()) return;
    for (const bool array : {false, true}) {
        for (const bool widen : {false, true}) {
            auto image = widening_image(array);
            // A narrow store shares both reads with the subsequent load.
            // A widening store invalidates them, leaving the load as the
            // only user of the new data pointer and physical width.
            auto& work = image.functions[1];
            work.blocks.erase(work.blocks.begin() + 3);
            if (!widen) image.constants[4].payload = {44, 0};
            auto options = heap_options();
            options.tier3 = nvm::TierOptions::Tier3::Native;
            nvm::TierCache cache(image, options);
            const auto reference = same_as_tier_0(image, cache, "single element", {});
            check_equal(reference.result.status, widen ? 300 : 44, "stored word");
            check_equal(uses_combined_load(image, cache), widen, "only the unshared reads are combined with the load");
        }
    }
}

NEURA_TEST(tier3, one_native_load_reads_both_storage_widths_on_successive_calls) {
    if (!jit::native::supported()) return;
    for (const bool array : {false, true}) {
        for (const bool wide_last : {false, true}) {
            auto image = widening_image(array);
            // Take the stored word as a parameter. Alternate 300 and 44
            // in the caller so that a single read at index 1 takes both
            // width paths. Run with each path providing the final result.
            auto& work = image.functions[1];
            work.blocks.erase(work.blocks.begin() + 3);
            work.parameter_count = 1;
            work.frame_types = {4, 1, array ? 7U : 3U};
            work.blocks[0].exits[0].result_slot = 2;
            work.blocks[1].exits[0].arguments[0].index = 2;
            work.blocks[1].exits[0].arguments[2] = {nvr::ValueKind::Slot, 4, 0};
            work.blocks[2].exits[0].arguments[0].index = 2;
            image.constants.push_back({4, {44, 0}});
            bool wide = wide_last;
            for (auto& block : image.functions[0].blocks) {
                auto& exit = block.exits[0];
                if (exit.kind != nvr::ExitKind::Call) continue;
                exit.arguments.push_back({nvr::ValueKind::Constant, 4, wide ? 4U : 6U});
                wide = !wide;
            }
            auto options = heap_options();
            options.tier3 = nvm::TierOptions::Tier3::Native;
            nvm::TierCache cache(image, options);
            const auto reference = same_as_tier_0(image, cache, "alternating widths", {});
            check_equal(reference.result.status, wide_last ? 300 : 44, "last stored word");
            check(uses_combined_load(image, cache), "the same combined load can read either storage width");
        }
    }
}

// An object is fresh, and a store into it needs no write barrier, only until
// the next safepoint (tier3_passes.cpp, elide_fresh_ref_writes): there a
// collection can make it old. The compiler follows each new object with its
// constructor's call, whose return ends the block chain the pass follows, so
// this image is written by hand: an object, joins whose collections make the
// object old, a store of a young text, a new use of the slot that held the
// text, and joins whose minor collections must keep the text.
//
// The image shows nothing unless minor collections run, which depends on the
// collector's thresholds, and a run does not report them to a test. With
// NEURA_GC_VERIFY_MINOR=1 each run prints their number; check that it is not
// zero after a change of the thresholds.
nvr::Image old_object_image() {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    constexpr std::uint32_t joins = 12;
    nvr::Image image;
    // 0 void, 1 int32, 2 text, 3 text[], 4 the object
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}, {Kind::Object, 0, 0}};
    image.layouts = {nvr::Layout{nvr::absent, {2}}};
    image.constants = {nvr::Constant{2, std::vector<std::uint8_t>(64, 'a')}, nvr::Constant{2, std::vector<std::uint8_t>(64, 'b')}};
    image.graphs = {nvr::Graph{}};
    const auto add = [](nvr::Function& function, nvr::Exit exit) {
        nvr::Block block;
        exit.resume = exit.kind == nvr::ExitKind::Return ? exit.resume : static_cast<std::uint32_t>(function.blocks.size()) + 1;
        block.exits.push_back(std::move(exit));
        function.blocks.push_back(std::move(block));
    };
    const auto state = [](nvr::StateOp operation, std::vector<nvr::Value> arguments, std::uint32_t result) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.arguments = std::move(arguments);
        exit.result_slot = result;
        return exit;
    };
    const nvr::Value a{ValueKind::Constant, 2, 0}, b{ValueKind::Constant, 2, 1};
    const nvr::Value object{ValueKind::Slot, 4, 0}, text{ValueKind::Slot, 2, 1};
    nvr::Function work;
    work.parameter_count = 0;
    work.result_type = 1;
    work.frame_types = {4, 2, 1};
    work.frame_types.resize(3 + 2 * joins, 2);
    add(work, state(nvr::StateOp::AllocateObject, {}, 0));
    for (std::uint32_t k = 0; k < joins; ++k) add(work, state(nvr::StateOp::ConcatText, {a, b}, 3 + k));
    add(work, state(nvr::StateOp::ConcatText, {b, a}, 1));
    add(work, state(nvr::StateOp::WriteField, {object, text}, nvr::absent));
    add(work, state(nvr::StateOp::ConcatText, {a, b}, 1));
    for (std::uint32_t k = 0; k < joins; ++k) add(work, state(nvr::StateOp::ConcatText, {a, b}, 3 + joins + k));
    add(work, state(nvr::StateOp::ReadField, {object}, 1));
    add(work, state(nvr::StateOp::ReadLength, {text}, 2));
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    done.arguments = {{ValueKind::Slot, 1, 2}};
    add(work, done);
    nvr::Function main;
    main.parameter_count = 1;
    main.result_type = 1;
    main.frame_types = {3, 1};
    // Nine calls, as in widening_image.
    for (std::uint32_t k = 0; k < 9; ++k) {
        nvr::Exit call;
        call.kind = nvr::ExitKind::Call;
        call.target = 1;
        call.result_slot = 1;
        add(main, call);
    }
    nvr::Exit leave;
    leave.kind = nvr::ExitKind::Return;
    leave.arguments = {{ValueKind::Slot, 1, 1}};
    add(main, leave);
    image.functions = {std::move(main), std::move(work)};
    image.entry = 0;
    return image;
}

NEURA_TEST(tier3, a_text_stored_into_an_object_that_a_collection_made_old_survives_minor_collections) {
    in_each_mode([&] {
        const auto image = old_object_image();
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, "old object", {});
        check_equal(reference.result.status, 128, "the stored text reads back at tier 0");
        std::size_t stores = 0;
        for (const auto* ir : native_functions(image, cache)) {
            if (ir->function == 1) stores += count_ops(*ir, t3::Op::StoreField);
        }
        check_equal(stores, std::size_t{1}, "function 1 stores the text in its native program");
        check(cache.statistics().native.entered > 0, "native code ran");
    });
}

// A loop that removes from a list it indexes (docs/design/MemorySafety031.md,
// gap 31): every case matches tier 0 (the live-length sieve runs to the
// end, the stale-length cases trap at the same read or write), and where
// the index is compared with a length read before the removal, no element
// access is proved or guarded: each names its own bounds check.
void a_loop_that_removes_from_the_list_it_indexes_keeps_its_checks(const Environment& environment) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "remove-while-indexing.nra"});
    for (const std::string kind : {"sieve", "stale", "stale-call", "stale-write"}) {
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, kind, {kind, "40"});
        if (kind == "sieve") {
            check(reference.result.completed && reference.output == "sieve 202024\n", kind + ": runs to the end at tier 0");
        } else {
            check(!reference.result.completed && reference.result.trap.kind == nvm::TrapKind::IndexOutOfBounds,
                  kind + ": traps index out of bounds at tier 0");
        }
        same_as_tier_0(image, cache, kind + " again", {kind, "40"});
        std::size_t accesses = 0;
        std::size_t stale_accesses = 0;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& block : ir->blocks) {
                for (const auto id : block.insts) {
                    const auto& in = ir->insts[id];
                    if (in.op != t3::Op::LoadElement && in.op != t3::Op::StoreElement && in.op != t3::Op::Widen) continue;
                    ++accesses;
                    // The function whose read or write traps at tier 0: its loop's.
                    if (kind == "sieve" || ir->function != reference.result.trap.function) continue;
                    ++stale_accesses;
                    check(in.guard != t3::none && ir->insts[in.guard].op == t3::Op::CheckIndex && (in.flags & t3::BoundsProven) == 0,
                          kind + ": element access %" + std::to_string(id) + " of function " + std::to_string(ir->function) +
                              " names its own bounds check");
                }
            }
            const auto violations = t3::verify(image, *ir);
            check(violations.empty(), kind + ": the IR verifies" + (violations.empty() ? "" : ": " + violations.front()));
        }
        check(accesses > 0, kind + ": native programs index the list inline");
        if (kind != "sieve") check(stale_accesses > 0, kind + ": the loop that traps indexes the list inline");
        check(cache.statistics().native.entered > 0, kind + ": native code ran");
    }
}

NEURA_TEST(tier3, a_loop_that_removes_from_the_list_it_indexes_keeps_its_checks) {
    in_each_mode([&] { a_loop_that_removes_from_the_list_it_indexes_keeps_its_checks(environment); });
}

// A length read before an append is right as a value and as the index of the
// appended element, and wrong as the list's length (rule V16; gap 31): each
// case matches tier 0, with native programs that verify.
void a_list_read_before_and_after_a_change_matches_tier_0(const Environment& environment) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "list-state.nra"});
    for (const std::string kind : {"lengths", "appended", "removed", "head-reads", "bytes"}) {
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, kind, {kind, "3000"});
        if (kind == "removed") {
            check(!reference.result.completed && reference.result.trap.kind == nvm::TrapKind::IndexOutOfBounds,
                  kind + ": the last turn traps at tier 0");
        } else {
            check(reference.result.completed, kind + ": runs to the end at tier 0");
        }
        if (kind == "lengths") check_equal(reference.output, std::string("lengths 206873\n"), kind + ": the sum");
        same_as_tier_0(image, cache, kind + " again", {kind, "3000"});
        for (const auto* ir : native_functions(image, cache)) {
            const auto violations = t3::verify(image, *ir);
            check(violations.empty(), kind + ": the IR verifies" + (violations.empty() ? "" : ": " + violations.front()));
        }
        check(cache.statistics().native.entered > 0, kind + ": native code ran");
    }
}

NEURA_TEST(tier3, a_list_read_before_and_after_a_change_matches_tier_0) {
    in_each_mode([&] { a_list_read_before_and_after_a_change_matches_tier_0(environment); });
}

// --- Fast paths: the heap the reference leaves, word for word (A-3) -----------------------

// The heap a run of `image` leaves: Heap::snapshot (every handle, page, entry
// and its words, every free list and bump range, as places among the
// chunks) and the live and peak cells and the collection threshold; and how
// the run ended.
std::pair<std::vector<std::uint64_t>, nvm::Event::Kind> heap_after(const nvr::Image& image, nvm::RunLimits limits) {
    nvm::Execution execution(image, std::vector<std::string>{}, limits);
    const auto event = execution.advance();
    check(event.kind != nvm::Event::Kind::HostRequest, "the allocation run makes no host request");
    return {execution.heap_snapshot(), event.kind};
}

// tests/backend/tier3/alloc.nra allocates objects of three sizes and appends
// to lists of two widths in a loop, with collections and destroyed objects
// between, so the fast paths take blocks from free lists and from bump
// ranges and the slow paths collect, take new pages and chunks, and grow
// the lists. The heap each tier-3 mode leaves is the one tier 0 leaves.
NEURA_TEST(tier3, inline_allocations_and_appends_leave_the_heap_the_reference_leaves_word_for_word) {
    // held-entries.nra keeps entry pointers across the allocations and
    // appends (rule V6), whose slow paths collect while native code holds
    // them.
    // first-buffers.nra repeatedly takes the first block at every list
    // width, keeping some lists across collections.
    for (const std::string program : {"alloc.nra", "held-entries.nra", "append-elements.nra", "first-buffers.nra"}) {
    const auto image = build_program({backend_dir(environment) / "tier3" / program});
    for (const std::uint64_t cells : {std::uint64_t{1} << 26, std::uint64_t{700}, std::uint64_t{3000}}) {
        auto reference_limits = heap_limits(0);
        reference_limits.max_heap_cells = cells;
        const auto reference = heap_after(image, reference_limits);
        std::array<std::uint64_t, 4> interpreted{};
        in_each_mode([&] {
            const auto label = program + ": " +
                               std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter") +
                               " with " + std::to_string(cells) + " cells";
            nvm::TierCache cache(image, heap_options());
            auto limits = heap_limits(2, &cache);
            limits.max_heap_cells = cells;
            const auto actual = heap_after(image, limits);
            check(actual.second == reference.second, label + ": the run ends as tier 0's");
            check_equal(actual.first.size(), reference.first.size(), label + ": heap words");
            const auto differ = std::mismatch(actual.first.begin(), actual.first.end(), reference.first.begin(), reference.first.end());
            check(differ.first == actual.first.end(),
                  label + ": the heaps differ at word " + std::to_string(differ.first - actual.first.begin()));
            const auto stats = cache.statistics();
            // Without the size-class pool (AddressSanitizer builds) every
            // allocation and append is the helper's.
            if (nvm::Heap::native_allocation()) {
                check(stats.native.fast_allocations > 0 && stats.native.fast_appends > 0, label + ": the fast paths ran");
            } else {
                check(stats.native.fast_allocations == 0 && stats.native.fast_appends == 0, label + ": no fast path ran");
            }
            // Machine code takes the fast path exactly where the IR
            // interpreter does.
            const std::array counts{stats.native.fast_allocations, stats.native.fast_appends, stats.native.slow_allocations,
                                    stats.native.slow_appends};
            if (heap_mode == nvm::TierOptions::Tier3::Interp) interpreted = counts;
            else check(counts == interpreted, label + ": the fast and slow paths ran as often as on the IR interpreter");
            check(stats.native.slow_allocations > 0 && stats.native.slow_appends > 0, label + ": the slow paths ran");
            if (heap_mode == nvm::TierOptions::Tier3::Native && machine_code_runs()) {
                check_equal(stats.native_mode, std::string("native"), label + ": machine code ran");
            }
        });
    }
    }
}

// A loop with one append keeps a bound on the list's count, and four bytes of
// one word are stored at once. Neither may show when the list or the room for
// cells changes between two turns, or when a limit falls between two of the
// four appends (tests/backend/tier3/append-bounds.nra): the heap is tier 0's
// wherever the run ends.
NEURA_TEST(tier3, appends_in_a_loop_follow_every_other_change_of_their_list_and_its_room) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-bounds.nra"});
    const auto whole = run_captured(image, heap_limits(0), std::nullopt, {});
    check(whole.result.completed, "tier 0 completes");
    const auto steps = whole.result.steps;
    const auto peak = whole.result.peak_heap_cells;
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const auto same = [&](const std::string& label, const Adjust& adjust) {
            const auto run = [&](nvm::RunLimits limits) {
                adjust(limits);
                return heap_after(image, limits);
            };
            check(run(heap_limits(2, &cache)) == run(heap_limits(0)), mode + ", " + label + ": the heap is tier 0's");
        };
        for (int turn = 0; turn < 3; ++turn) same("no limit", [](nvm::RunLimits&) {});
        if (nvm::Heap::native_allocation() && nvm::tier_ceiling() >= 2) {
            check(cache.statistics().native.fast_appends > 100, mode + ": the appends took the fast path");
        }
        const auto at_steps = [&](std::uint64_t limit) {
            same(std::to_string(limit) + " steps", [limit](nvm::RunLimits& limits) { limits.max_steps = limit; });
        };
        const auto at_cells = [&](std::uint64_t limit) {
            same(std::to_string(limit) + " cells", [limit](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
        };
        // Through the whole run, and at every step and cell of a stretch of
        // the last round, which ends in the loops of `again`.
        for (std::uint64_t limit = 1; limit < steps; limit += steps / 23) at_steps(limit);
        for (std::uint64_t back = 5000; back < 5030; ++back) at_steps(steps - back);
        for (std::uint64_t limit = 60; limit < peak; limit += peak / 17) at_cells(limit);
        for (std::uint64_t less = 0; less < 16; ++less) at_cells(peak / 3 - less);
    });
}

// A recursion that builds its result privately publishes the handles, the
// pages' counts, the cells and the bump range of all its objects at once when
// it returns. The heap is then the one tier 0 leaves, with collections between
// such results and without.
NEURA_TEST(tier3, a_result_built_privately_leaves_the_heap_the_reference_leaves_word_for_word) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "build-privately.nra"});
    for (const std::uint64_t window : {std::uint64_t{1} << 20, std::uint64_t{256}}) {
        const auto label = "a window of " + std::to_string(window) + " cells";
        auto reference_limits = heap_limits(0);
        reference_limits.soft_heap_window = window;
        const auto reference = heap_after(image, reference_limits);
        in_each_mode([&] {
            nvm::TierCache cache(image, heap_options());
            auto limits = heap_limits(2, &cache);
            limits.soft_heap_window = window;
            const auto actual = heap_after(image, limits);
            check(actual.second == reference.second, label + ": the run ends as tier 0's");
            check(actual.first == reference.first, label + ": the heap is tier 0's");
            check(cache.statistics().native.entered > 0, label + ": native code ran");
        });
    }
}

// A program of tests/backend/tier3 whose arrays come from the heap: the
// compiler gives an array to a storage region, but an image may allocate one
// as it allocates a list.
nvr::Image with_heap_arrays(const Environment& environment, const std::string& program) {
    auto image = build_program({backend_dir(environment) / "tier3" / program});
    for (auto& function : image.functions) {
        for (auto& block : function.blocks) {
            for (auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::RegionCollection) continue;
                exit.operation = nvr::StateOp::AllocateCollection;
                exit.arguments.erase(exit.arguments.begin());
            }
        }
    }
    return image;
}

// An inline slice copies its bytes in words, halves or single bytes by its
// length: every short length, start and end leaves the heap tier 0 leaves,
// the bytes next to the slice included (tests/backend/tier3/slices.nra). A
// slice's block is always a fresh one, so source and target never overlap.
void small_texts_leave_the_heap_of_tier_0(const Environment& environment, const std::string& program, std::uint64_t few,
                                          std::uint64_t made) {
    const auto image = with_heap_arrays(environment, program);
    for (const std::uint64_t cells : {std::uint64_t{1} << 26, few}) {
        auto reference_limits = heap_limits(0);
        reference_limits.max_heap_cells = cells;
        const auto reference = heap_after(image, reference_limits);
        std::uint64_t interpreted = 0;
        in_each_mode([&] {
            const auto label = program + ": " + std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter") +
                               " with " + std::to_string(cells) + " cells";
            nvm::TierCache cache(image, heap_options());
            auto limits = heap_limits(2, &cache);
            limits.max_heap_cells = cells;
            const auto actual = heap_after(image, limits);
            check(actual.second == reference.second, label + ": the run ends as tier 0's");
            check_equal(actual.first.size(), reference.first.size(), label + ": heap words");
            const auto differ = std::mismatch(actual.first.begin(), actual.first.end(), reference.first.begin(), reference.first.end());
            check(differ.first == actual.first.end(),
                  label + ": the heaps differ at word " + std::to_string(differ.first - actual.first.begin()));
            const auto fast = cache.statistics().native.fast_allocations;
            if (nvm::Heap::native_allocation()) check(fast > made, label + ": most texts took the fast path");
            if (heap_mode == nvm::TierOptions::Tier3::Interp) interpreted = fast;
            else check_equal(fast, interpreted, label + ": the fast path ran as often as on the IR interpreter");
        });
    }
}

NEURA_TEST(tier3, inline_slices_leave_the_heap_the_reference_leaves_word_for_word) {
    small_texts_leave_the_heap_of_tier_0(environment, "slices.nra", 12000, 800);
}

// So does the text of every integer width and a join of a few short texts
// (tests/backend/tier3/small-texts.nra).
NEURA_TEST(tier3, inline_integer_texts_and_joins_leave_the_heap_the_reference_leaves_word_for_word) {
    small_texts_leave_the_heap_of_tier_0(environment, "small-texts.nra", 120000, 10000);
}

// So does a join of more texts, up to as many as a fast op takes, and of one
// more than that (tests/backend/tier3/many-joins.nra).
NEURA_TEST(tier3, inline_joins_of_many_texts_leave_the_heap_the_reference_leaves_word_for_word) {
    small_texts_leave_the_heap_of_tier_0(environment, "many-joins.nra", 300000, 1500);
}

// The joins of more than four texts are made in machine code, 256 texts of
// them in one function (very-many-joins.nra), and none in a function that they
// alone would take over the most code it may have (nearly-full-joins.nra):
// both keep native code. The programs are in tests/backend/tier3.
NEURA_TEST(tier3, long_joins_are_made_in_machine_code_up_to_a_bound) {
    const auto check_program = [&](const std::string& name, std::uint64_t joins, std::optional<std::uint32_t> inline_texts) {
        const auto image = build_program({backend_dir(environment) / "tier3" / (name + ".nra")});
        in_each_mode([&] {
            nvm::TierCache cache(image, heap_options());
            same_as_tier_0(image, cache, name, {});
            if (!inline_texts || heap_mode != nvm::TierOptions::Tier3::Native || !machine_code_runs() || nvm::tier_check_enabled() ||
                nvm::tier_shadow_enabled())
                return;
            std::uint64_t most = 0;
            std::uint32_t texts = 0;
            for (const auto* ir : native_functions(image, cache)) {
                most = std::max<std::uint64_t>(most, count_ops(*ir, t3::Op::FastOp));
                texts = std::max(texts, jit::native::generate(*ir, false).code.long_join_texts);
            }
            check(most >= joins, name + ": the function with the joins has native code");
            check_equal(texts, *inline_texts, name + ": the texts of the long joins of one function in machine code");
        });
    };
    // One join each of five to 16 texts, and one of 17 that is always a call.
    check_program("many-joins", 12, 126);
    check_program("very-many-joins", 140, 256);
    // Where another number of texts comes from a change of the code's size,
    // the number of joins of four in the program has to follow it. Code that
    // writes full frames for NEURA_TIER3_VERIFY is too long with calls too.
    check_program("nearly-full-joins", 156, t3::verify_enabled() ? std::nullopt : std::optional<std::uint32_t>(0));
}

// So does an empty list or array whose elements are aggregates
// (tests/backend/tier3/empty-aggregates.nra), also where collections free
// some and where the heap ends the run.
NEURA_TEST(tier3, inline_empty_collections_of_aggregates_leave_the_heap_the_reference_leaves_word_for_word) {
    // 4,000 cells: the run ends after collections. 2,000: it runs out.
    // The lists alone are fewer than 17,000: the arrays took the fast path.
    small_texts_leave_the_heap_of_tier_0(environment, "empty-aggregates.nra", 4000, 17000);
    small_texts_leave_the_heap_of_tier_0(environment, "empty-aggregates.nra", 2000, 1000);
}

// And a list or array made with elements (tests/backend/tier3/literals.nra).
NEURA_TEST(tier3, collections_made_with_elements_leave_the_heap_the_reference_leaves_word_for_word) {
    // 50,000 cells: the run ends after collections. 20,000: it runs out.
    small_texts_leave_the_heap_of_tier_0(environment, "literals.nra", 50000, 12000);
    small_texts_leave_the_heap_of_tier_0(environment, "literals.nra", 20000, 1000);
}

// So does one whose elements are references or tuples
// (tests/backend/tier3/literal-references.nra).
NEURA_TEST(tier3, collections_made_with_references_leave_the_heap_the_reference_leaves_word_for_word) {
    // 32,000 cells: the run ends after collections. 15,000: it runs out.
    small_texts_leave_the_heap_of_tier_0(environment, "literal-references.nra", 32000, 6000);
    small_texts_leave_the_heap_of_tier_0(environment, "literal-references.nra", 15000, 1000);
}

// An element wider than the declared width makes the whole collection's
// storage eight bytes wide: that one is the reference operation's.
NEURA_TEST(tier3, a_collection_made_with_an_element_wider_than_its_width_is_the_references) {
    for (const bool array : {false, true}) {
        auto image = widening_image(array);
        // The three uint8 elements are made twice, the second time with the
        // uint16 value 300 for the last, which the program does not store
        // to. The first time leaves free blocks of the narrow size.
        auto& blocks = image.functions[1].blocks;
        auto wide = blocks[0];
        wide.exits[0].arguments[2] = {nvr::ValueKind::Constant, 4, 4};
        blocks[0].exits[0].resume = static_cast<std::uint32_t>(blocks.size());
        blocks.push_back(std::move(wide));
        in_each_mode([&] {
            const auto label = std::string(array ? "array" : "list") + ", " +
                               (heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
            nvm::TierCache cache(image, heap_options());
            check_equal(same_as_tier_0(image, cache, label, {}).result.status, 300, label + ": the stored element reads back");
            check(heap_after(image, heap_limits(2, &cache)) == heap_after(image, heap_limits(0)), label + ": the heap is tier 0's");
            if (nvm::Heap::native_allocation() && nvm::tier_ceiling() >= 2) {
                check(cache.statistics().native.fast_allocations > 0, label + ": the narrow one took the fast path");
            }
        });
    }
}

// The handle an inline allocation takes is the last one the limit allows and
// no more: a run of `program` ends at every number of handles with tier 0's
// trap and heap.
void stops_at_every_limit_of_handles(const Environment& environment, const std::string& program) {
    const auto image = with_heap_arrays(environment, program);
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        // No collection frees a handle.
        const auto adjust = [](std::uint64_t handles) {
            return [handles](nvm::RunLimits& limits) {
                limits.max_handles = handles;
                limits.soft_heap_window = std::uint64_t{1} << 26;
            };
        };
        // The first run, which no limit stops, makes the native programs.
        same_as_tier_0(image, cache, mode + ": no limit", {}, adjust(std::uint64_t{1} << 20));
        if (nvm::Heap::native_allocation() && nvm::tier_ceiling() >= 2) {
            check(cache.statistics().native.fast_allocations > 100, mode + ": the allocations took the fast path");
        }
        bool completed = false;
        for (std::uint64_t handles = 1; !completed; ++handles) {
            const auto label = mode + ", " + std::to_string(handles) + " handles";
            completed = same_as_tier_0(image, cache, label, {}, adjust(handles)).result.completed;
            const auto after = [&](nvm::RunLimits limits) {
                adjust(handles)(limits);
                return heap_after(image, limits);
            };
            check(after(heap_limits(2, &cache)) == after(heap_limits(0)), label + ": the heap is tier 0's");
            check(handles < 1000, label + ": the program needs fewer handles");
        }
    });
}

NEURA_TEST(tier3, inline_texts_stop_at_every_limit_of_handles_where_the_reference_does) {
    stops_at_every_limit_of_handles(environment, "text-handles.nra");
}

NEURA_TEST(tier3, inline_joins_of_many_texts_stop_at_every_limit_of_handles_where_the_reference_does) {
    stops_at_every_limit_of_handles(environment, "join-limits.nra");
}

// The same for the limit of cells: with a few less than the program needs,
// a join in machine code neither takes a cell too many nor stops too soon.
NEURA_TEST(tier3, inline_joins_of_many_texts_stop_at_every_limit_of_cells_where_the_reference_does) {
    const auto image = with_heap_arrays(environment, "join-limits.nra");
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const auto peak = same_as_tier_0(image, cache, mode + ": no limit", {}).result.peak_heap_cells;
        bool completed = false;
        for (std::uint64_t cells = 1; !completed; ++cells) {
            const auto label = mode + ", " + std::to_string(cells) + " cells";
            const auto adjust = [cells](nvm::RunLimits& limits) { limits.max_heap_cells = cells; };
            completed = same_as_tier_0(image, cache, label, {}, adjust).result.completed;
            const auto after = [&](nvm::RunLimits limits) {
                adjust(limits);
                return heap_after(image, limits);
            };
            check(after(heap_limits(2, &cache)) == after(heap_limits(0)), label + ": the heap is tier 0's");
            check(cells <= peak, label + ": the program needs no more cells than its peak");
        }
    });
}

NEURA_TEST(tier3, inline_empty_collections_of_aggregates_stop_at_every_limit_of_handles_where_the_reference_does) {
    stops_at_every_limit_of_handles(environment, "empty-aggregate-handles.nra");
}

NEURA_TEST(tier3, collections_made_with_elements_stop_at_every_limit_of_handles_where_the_reference_does) {
    stops_at_every_limit_of_handles(environment, "literal-limits.nra");
}

// A limit of cells that falls inside a literal ends the run at the literal,
// with none of it in the heap: a run of tests/backend/tier3/literal-limits.nra
// ends at every number of cells with tier 0's trap and heap.
NEURA_TEST(tier3, collections_made_with_elements_stop_at_every_limit_of_cells_where_the_reference_does) {
    const auto image = with_heap_arrays(environment, "literal-limits.nra");
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const auto adjust = [](std::uint64_t cells) {
            return [cells](nvm::RunLimits& limits) { limits.max_heap_cells = cells; };
        };
        // The first run, which no limit stops, makes the native programs.
        same_as_tier_0(image, cache, mode + ": no limit", {}, adjust(std::uint64_t{1} << 26));
        bool completed = false;
        for (std::uint64_t cells = 1; !completed; ++cells) {
            const auto label = mode + ", " + std::to_string(cells) + " cells";
            completed = same_as_tier_0(image, cache, label, {}, adjust(cells)).result.completed;
            const auto after = [&](nvm::RunLimits limits) {
                adjust(cells)(limits);
                return heap_after(image, limits);
            };
            check(after(heap_limits(2, &cache)) == after(heap_limits(0)), label + ": the heap is tier 0's");
            check(cells < 2000, label + ": the program needs fewer cells");
        }
    });
}

// --- Copy loops ---------------------------------------------------------------------------

// The functions of `image` whose native programs hold a TextRun, by their
// source names.
std::set<std::string> copying_functions(const nvr::Image& image, nvm::TierCache& cache) {
    std::set<std::string> found;
    const auto names = nvr::decode_names(image);
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& block : ir->blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir->insts[id];
                if (in.op != t3::Op::TextRun || !names || in.origin_function >= names->functions.size()) continue;
                const auto& full = names->functions[in.origin_function];
                found.insert(full.substr(full.rfind('.') + 1));
            }
        }
    }
    return found;
}

NEURA_TEST(tier3, text_equality_compares_every_byte_including_partial_words) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "text-equality.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, "text equality", {}, [](nvm::RunLimits& limits) {
            limits.soft_heap_window = 16'384;
        });
        check(reference.result.completed, "all text comparisons agree with the expected result");
        if (!machine_code_runs() || heap_mode != nvm::TierOptions::Tier3::Native ||
            nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
        std::size_t comparisons = 0;
        for (const auto* ir : native_functions(image, cache)) comparisons += count_ops(*ir, t3::Op::TextEqual);
        check(comparisons && cache.statistics().native.entered, "text equality runs in native code");
    });
}

// tests/backend/tier3/copy-loops.nra: every length and start of a run, the
// builder's loops, the four-byte loop of a join, loops that trap in a turn,
// and loops that are no copy loops. The heaps are tier 0's word for word,
// under collections too, and exactly the loops that only copy have a TextRun.
static void check_copy_loops_leave_the_heap_the_reference_leaves_word_for_word(const nvr::Image& image) {
    const std::vector<std::vector<std::string>> cases{{"lengths", "40"}, {"builder", "60"}, {"joined", "60"}, {"others", "30"},
                                                      {"beyond", "0"},   {"beyond", "3"},   {"before", "2"},   {"groups", "40"}, {"constants", "40"},
                                                      {"grown", "60"},   {"grown", "100"},  {"grown", "200"}};
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : cases) {
            const auto reference = same_as_tier_0(image, cache, mode + ": " + arguments[0], arguments);
            for (const auto cells : {reference.result.peak_heap_cells, reference.result.peak_heap_cells * 3 / 4}) {
                const auto after = [&](nvm::RunLimits limits) {
                    limits.max_heap_cells = cells;
                    nvm::Execution execution(image, arguments, limits);
                    const auto event = execution.advance();
                    return std::pair{execution.heap_snapshot(), event.kind};
                };
                const auto label = mode + ": " + arguments[0] + " with " + std::to_string(cells) + " cells";
                const auto expected = after(heap_limits(0));
                const auto actual = after(heap_limits(2, &cache));
                check(actual.second == expected.second, label + ": the run stops as tier 0's");
                check(actual.first == expected.first, label + ": the heap is tier 0's");
            }
        }
        check_native_form(image, cache, mode);
        // What the builder accepts as a copy loop, the machine code takes.
        for (const auto& [reason, count] : cache.statistics().jit_failures) {
            check(false, mode + ": " + std::to_string(count) + " programs without machine code: " + reason);
        }
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& violation : t3::verify(image, *ir)) check(false, mode + ": " + violation);
        }
        const auto found = copying_functions(image, cache);
        for (const auto* name : {"copy", "copy_pairs", "copy_threes", "copy_fours", "copy_fives", "copy_sixes", "copy_sevens",
                                 "copy_eights", "append", "append_int", "append_bytes"}) {
            check(found.contains(name), mode + ": the loop of " + name + " is a copy loop");
        }
        for (const auto* name : {"copy_nines", "every_second", "swapped", "one_ahead", "counted", "to_two", "to_words", "from_list"}) {
            check(!found.contains(name), mode + ": the loop of " + name + " is no copy loop");
        }
    });
}

NEURA_TEST(tier3, copy_loops_leave_the_heap_the_reference_leaves_word_for_word) {
    check_copy_loops_leave_the_heap_the_reference_leaves_word_for_word(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"}));
}

NEURA_TEST(tier3, copy_loops_leave_the_heap_the_reference_leaves_word_for_word_without_tasks) {
    check_copy_loops_leave_the_heap_the_reference_leaves_word_for_word(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"})));
}

// tests/backend/tier3/append-runs.nra: how a list grows depends on whether
// the reference appends its bytes one at a time or by an append-run, and the
// heaps hold the capacities.
NEURA_TEST(tier3, copy_loops_grow_a_list_as_the_append_runs_of_the_reference_do) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-runs.nra"});
    std::set<std::uint32_t> kinds;
    for (const auto& function : image.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::AppendRun) kinds.insert(exit.immediate);
            }
        }
    }
    check(kinds.contains(static_cast<std::uint32_t>(nvr::AppendRunKind::TextFieldRange)), "the builder has an append-run");
    check(kinds.contains(static_cast<std::uint32_t>(nvr::AppendRunKind::TextQuadRange)), "the join has one of four bytes a turn");
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        for (const auto* length : {"0", "7", "15", "16", "17", "18", "19", "20", "60", "64", "65", "100", "200", "393"}) {
            // Without collections, and with the ones of a small heap.
            for (const std::uint64_t window : {256U, 1U << 20}) {
                const auto after = [&](nvm::RunLimits limits) {
                    limits.soft_heap_window = window;
                    const std::vector<std::string> arguments{length};
                    nvm::Execution execution(image, arguments, limits);
                    const auto event = execution.advance();
                    return std::pair{execution.heap_snapshot(), event.kind};
                };
                const auto label = mode + ", length " + length + ", window " + std::to_string(window);
                const auto expected = after(heap_limits(0));
                const auto actual = after(heap_limits(2, &cache));
                check(actual.second == expected.second, label + ": the run ends as tier 0's");
                check(actual.first == expected.first, label + ": the heap is tier 0's");
            }
        }
        for (const auto* length : {"19", "40"}) {
            const auto reference = run_captured(image, heap_limits(0), std::nullopt, {length});
            const auto step = std::max<std::uint64_t>(1, reference.result.steps / 1500);
            for (std::uint64_t limit = 1; limit <= reference.result.steps + step; limit += step) {
                same_as_tier_0(image, cache, mode + ", length " + length + ", step limit " + std::to_string(limit), {length},
                               [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
        }
        check(cache.statistics().jit_failures.empty(), mode + ": every program has machine code");
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        const auto found = copying_functions(image, cache);
        for (const auto* name : {"append", "append_bytes"}) check(found.contains(name), mode + ": the loop of " + name);
    });
}

// A request's clock read that falls into the turns of a copy loop is made
// there (State::tier3_native_renew_room): the loop does not leave native code
// for it, and the run is tier 0's, in its heap, at a step limit near a read,
// and in what it records.
NEURA_TEST(tier3, a_clock_read_in_the_turns_of_a_copy_loop_is_made_there) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-runs.nra"});
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const std::atomic<bool> cancelled{false};
    const Adjust request = [&](nvm::RunLimits& limits) {
        limits.request_cancelled = &cancelled;
        limits.request_deadline = now() + 600'000'000'000;
    };
    in_each_mode([&] {
        const bool native = heap_mode == nvm::TierOptions::Tier3::Native;
        const auto mode = std::string(native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        bool reads_natively = !native || !machine_code_runs() || nvm::tier_check_enabled() || nvm::tier_shadow_enabled();
        for (const auto* length : {"17", "64", "100", "150", "200"}) {
            const std::vector<std::string> arguments{length};
            const auto label = mode + ", length " + length;
            for (int i = 0; i < 3; ++i) same_as_tier_0(image, cache, label, arguments);
            const auto start = cache.statistics().native;
            same_as_tier_0(image, cache, label, arguments);
            const auto plain = cache.statistics().native;
            const auto whole = same_as_tier_0(image, cache, label + ", as a request", arguments, request).result;
            const auto timed = cache.statistics().native;
            if (native && machine_code_runs() && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled()) {
                // Without native allocation (AddressSanitizer) few of the steps
                // are native: a read falls into them at some lengths only.
                reads_natively |= timed.clock_reads > plain.clock_reads;
                if (nvm::Heap::native_allocation()) {
                    check(timed.clock_reads > plain.clock_reads, label + ": native code reads the clock");
                }
                check_equal(timed.exits - plain.exits, plain.exits - start.exits, label + ": no more exits as a request");
            }
            const auto after = [&](std::uint8_t tier) {
                auto limits = heap_limits(tier, tier == 0 ? nullptr : &cache);
                request(limits);
                nvm::Execution execution(image, arguments, limits);
                const auto event = execution.advance();
                return std::pair{execution.heap_snapshot(), event.kind};
            };
            check(after(2) == after(0), label + ", as a request: the heap is tier 0's");
            for (std::uint64_t read = t3::clock_interval; read < whole.steps; read += t3::clock_interval) {
                for (std::uint64_t limit = read - 40; limit < read + 40; limit += 7) {
                    same_as_tier_0(image, cache, label + ", as a request with " + std::to_string(limit) + " steps", arguments,
                                   [&](nvm::RunLimits& limits) {
                                       request(limits);
                                       limits.max_steps = limit;
                                   });
                }
            }
            nvm::StringSink output;
            nvm::ConsoleWriteLine console{output};
            nvm::HostRegistry registry;
            registry.add(console);
            const auto bindings = nvm::bind(image, registry);
            auto limits = heap_limits(2, &cache);
            request(limits);
            const auto recorded = nvm::record(image, bindings, arguments, limits);
            check(recorded.outcome.completed, label + ": the recorded run completes");
            check_equal(recorded.steps, whole.steps, label + ": recorded steps");
            const auto replayed = nvm::replay(image, nvm::read_trace(nvm::write_trace(recorded)), arguments, heap_limits(0));
            check(replayed.matches, label + ": tier 0 replays it: " + replayed.difference);
            check_equal(replayed.trace.steps, recorded.steps, label + ": replayed steps");
        }
        check(reads_natively, mode + ": native code reads the clock at some length");
    });
}

// Turns that cost more steps than a clock reading gives never fit: no reading
// is made for them, or the loop would make one at each of its turns.
NEURA_TEST(tier3, a_copy_loop_longer_than_a_clock_interval_does_not_read_the_clock_at_every_turn) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "long-copies.nra"});
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const std::atomic<bool> cancelled{false};
    heap_mode = nvm::TierOptions::Tier3::Native;
    for (const auto* length : {"240", "300", "1000", "5000"}) {
        nvm::TierCache cache(image, heap_options());
        const std::vector<std::string> arguments{length};
        const auto label = std::string("length ") + length;
        for (int i = 0; i < 3; ++i) same_as_tier_0(image, cache, label, arguments);
        const auto before = cache.statistics().native.clock_reads;
        const auto run = same_as_tier_0(image, cache, label + ", as a request", arguments, [&](nvm::RunLimits& limits) {
            limits.request_cancelled = &cancelled;
            limits.request_deadline = now() + 600'000'000'000;
        }).result;
        const auto reads = cache.statistics().native.clock_reads - before;
        // Two stretches with a reading before each do not fit one interval.
        const auto most = run.steps / (t3::clock_interval / 2) + 2;
        check(reads <= most, label + ": " + std::to_string(reads) + " clock reads in " + std::to_string(run.steps) + " steps");
        if (machine_code_runs() && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled()) {
            check(reads > 0, label + ": native code reads the clock");
        }
    }
    heap_mode = nvm::TierOptions::Tier3::Interp;
}

// Turns that cost more steps than a reading gives other code have room of their
// own: they stay in native code as they do without a request, and the run is
// tier 0's at every kind of limit.
NEURA_TEST(tier3, the_turns_of_a_long_copy_loop_have_room_of_their_own_in_a_request) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "long-copies.nra"});
    std::atomic<bool> calm{false};
    const std::function<std::int64_t()> still = [] { return std::int64_t{0}; };
    const auto request = [&](nvm::RunLimits& limits) {
        limits.request_cancelled = &calm;
        limits.request_deadline = std::numeric_limits<std::int64_t>::max();
        limits.request_clock = &still;
    };
    in_each_mode([&] {
        const bool native = heap_mode == nvm::TierOptions::Tier3::Native;
        const bool counts = native && machine_code_runs() && nvm::Heap::native_allocation() && !nvm::tier_check_enabled() &&
                            !nvm::tier_shadow_enabled();
        const auto mode = std::string(native ? "machine code" : "IR interpreter");
        for (const auto* length : {"300", "1000", "3000", "5000"}) {
            nvm::TierCache cache(image, heap_options());
            const std::vector<std::string> arguments{length};
            const auto label = mode + ", length " + length;
            for (int i = 0; i < 3; ++i) same_as_tier_0(image, cache, label, arguments);
            const auto start = cache.statistics().native;
            same_as_tier_0(image, cache, label, arguments);
            const auto plain = cache.statistics().native;
            const auto whole = same_as_tier_0(image, cache, label + ", as a request", arguments, request).result;
            const auto timed = cache.statistics().native;
            // The turns of the longest do not fit even that room.
            if (counts && std::string_view(length) != "5000") {
                check(timed.clock_reads > plain.clock_reads, label + ": native code reads the clock");
                check_equal(timed.exits - plain.exits, plain.exits - start.exits, label + ": no more exits as a request");
                check_equal(timed.budget - plain.budget, plain.budget - start.budget, label + ": no budget ends native code");
            }
            // Room that a copy leaves over is not other code's: that reads the
            // clock at every interval of its own.
            const auto reads_of = [&](const std::vector<std::string>& with) {
                std::uint64_t reads = 0;
                const std::function<std::int64_t()> clock = [&] { return ++reads, std::int64_t{0}; };
                auto limits = heap_limits(2, &cache);
                request(limits);
                limits.request_clock = &clock;
                nvm::Execution execution(image, with, limits);
                execution.advance();
                return std::pair{reads, execution.steps()};
            };
            const auto [few, short_steps] = reads_of(arguments);
            const auto [many, long_steps] = reads_of({length, "2000"});
            // Up to two readings of a round fall together with those of its copies.
            const auto shared = 2 * (20'000 / std::stoull(length) + 8);
            check(many - few + shared >= (long_steps - short_steps) / t3::clock_interval,
                  label + ": " + std::to_string(many - few) + " more clock reads for " + std::to_string(long_steps - short_steps) + " steps");
            const auto heap_of = [&](std::uint8_t tier, std::uint64_t steps, std::uint64_t cells) {
                auto limits = heap_limits(tier, tier == 0 ? nullptr : &cache);
                if (tier != 0) request(limits);
                limits.max_steps = std::min(limits.max_steps, steps);
                limits.max_heap_cells = std::min(limits.max_heap_cells, cells);
                nvm::Execution execution(image, arguments, limits);
                const auto event = execution.advance();
                return std::tuple{execution.heap_snapshot(), event.kind, execution.steps()};
            };
            const auto all = std::numeric_limits<std::uint64_t>::max();
            check(heap_of(2, all, all) == heap_of(0, all, all), label + ": the heap is tier 0's");
            for (std::uint64_t part = 1; part < 10; ++part) {
                const auto steps = whole.steps * part / 10, cells = whole.peak_heap_cells * part / 10;
                const auto before = cache.statistics().native.clock_reads;
                check(heap_of(2, steps, all) == heap_of(0, steps, all), label + ": stopped after " + std::to_string(steps) + " steps");
                // Turns that another limit stops cost no reading each.
                check(cache.statistics().native.clock_reads - before <= steps / (t3::clock_interval / 2) + 2,
                      label + ": few clock reads before step " + std::to_string(steps));
                check(heap_of(2, all, cells) == heap_of(0, all, cells), label + ": stopped at " + std::to_string(cells) + " cells");
                for (const bool cancel : {false, true}) {
                    std::vector<std::uint64_t> reads;
                    std::atomic<bool> cancelled{false};
                    const nvm::Execution* running = nullptr;
                    const std::function<std::int64_t()> clock = [&] {
                        reads.push_back(running ? running->steps() : 0);
                        if (cancel && reads.back() >= steps) cancelled = true;
                        return cancel ? std::int64_t{0} : static_cast<std::int64_t>(reads.back());
                    };
                    auto limits = heap_limits(2, &cache);
                    limits.request_cancelled = &cancelled;
                    limits.request_deadline = static_cast<std::int64_t>(steps);
                    limits.request_clock = &clock;
                    nvm::Execution execution(image, arguments, limits);
                    running = &execution;
                    std::string error;
                    try {
                        execution.advance();
                    } catch (const std::exception& thrown) {
                        error = thrown.what();
                    }
                    const auto with = label + ", time up from step " + std::to_string(steps);
                    // A cancellation is seen at the reading after the one that made it.
                    const auto latest = steps + (cancel ? 2 : 1) * t3::append_run_clock_interval;
                    check(error == (cancel ? "request cancelled" : "request deadline passed") || (error.empty() && latest > whole.steps),
                          with + ": ends with '" + error + "'");
                    check(execution.steps() <= latest, with + ": stops at " + std::to_string(execution.steps()));
                    for (std::size_t i = 1; i < reads.size(); ++i) {
                        check(reads[i] - reads[i - 1] <= t3::append_run_clock_interval, with + ": a reading in every interval");
                    }
                }
            }
        }
    });
}

static void check_copy_loops_stop_where_the_reference_does_at_every_limit(const nvr::Image& image) {
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"lengths", "6"}, {"builder", "16"}, {"joined", "16"}, {"beyond", "3"}, {"before", "2"}, {"groups", "9"}}) {
            const auto reference = run_captured(image, heap_limits(0), std::nullopt, arguments);
            for (std::uint64_t limit = 1; limit <= reference.result.steps + 1; ++limit) {
                same_as_tier_0(image, cache, arguments[0] + " at step limit " + std::to_string(limit), arguments,
                               [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
            for (std::uint64_t limit = 1; limit <= reference.result.peak_heap_cells + 2; ++limit) {
                same_as_tier_0(image, cache, arguments[0] + " at heap-cell limit " + std::to_string(limit), arguments,
                               [&](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
            }
        }
        check_native_form(image, cache, "copy loops at limits");
    });
}

NEURA_TEST(tier3, copy_loops_stop_where_the_reference_does_at_every_limit) {
    check_copy_loops_stop_where_the_reference_does_at_every_limit(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"}));
}

NEURA_TEST(tier3, copy_loops_stop_where_the_reference_does_at_every_limit_without_tasks) {
    check_copy_loops_stop_where_the_reference_does_at_every_limit(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"})));
}

// tests/backend/tier3/copy-to-end.nra: loops to the end of their text, from
// every start up to one past it, over the empty text and over a builder's own
// text, and loops that trap in a turn. The run is tier 0's and so is its heap,
// also where a limit or a cancelled request ends it in or right behind the
// turns. A plain run has sparse frames, an Execution that a test advances full
// ones, which hold the last byte of every loop.
NEURA_TEST(tier3, copy_loops_to_the_end_of_their_text_match_tier_0) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-to-end.nra"});
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const auto matches = [&](const std::string& label, const std::vector<std::string>& arguments, const Adjust& adjust) {
            const auto reference = same_as_tier_0(image, cache, label, arguments, adjust);
            const auto after = [&](std::uint8_t tier) {
                auto limits = heap_limits(tier, tier == 0 ? nullptr : &cache);
                if (adjust) adjust(limits);
                nvm::Execution execution(image, arguments, limits);
                const auto event = execution.advance();
                return std::pair{execution.heap_snapshot(), event.kind};
            };
            check(after(2) == after(0), label + ": the heap is tier 0's");
            return reference.result;
        };
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"ends", "40"}, {"own", "12"}, {"before", "3"}, {"before_unread", "3"}, {"beyond", "0"}, {"beyond", "3"}}) {
            for (int i = 0; i < 2; ++i) matches(mode + ": " + arguments[0] + " " + arguments[1], arguments, {});
        }
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"ends", "4"}, {"own", "2"}, {"before", "2"}, {"before_unread", "2"}, {"beyond", "2"}}) {
            const auto label = mode + ": " + arguments[0];
            const auto whole = matches(label, arguments, {});
            for (std::uint64_t limit = 1; limit <= whole.steps + 1; ++limit) {
                matches(label + " at step limit " + std::to_string(limit), arguments,
                        [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
            for (std::uint64_t limit = 1; limit <= whole.peak_heap_cells + 2; ++limit) {
                matches(label + " at heap-cell limit " + std::to_string(limit), arguments,
                        [&](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
            }
        }
        // A request cancelled after so many steps ends at the next reading
        // of the clock, in the loops or between them, with the heap that
        // tier 0 has after as many steps. (A run with a shadow does not stop
        // after a number of steps.)
        const std::vector<std::string> arguments{"ends", "20"};
        for (std::uint64_t budget = 200; budget <= 9000 && !nvm::tier_shadow_enabled(); budget += 97) {
            const auto label = mode + ", a request cancelled after " + std::to_string(budget) + " steps";
            std::atomic<bool> cancelled{false};
            auto limits = heap_limits(2, &cache);
            limits.request_cancelled = &cancelled;
            limits.request_deadline = std::numeric_limits<std::int64_t>::max();
            nvm::Execution execution(image, arguments, limits);
            check(!execution.advance_slice(budget), label + ": the run goes on until then");
            cancelled = true;
            std::string end = "none";
            try {
                execution.advance();
            } catch (const std::exception& error) {
                end = error.what();
            }
            check_equal(end, std::string("request cancelled"), label);
            auto reference_limits = heap_limits(0);
            reference_limits.max_steps = execution.steps();
            nvm::Execution reference(image, arguments, reference_limits);
            reference.advance();
            check(execution.heap_snapshot() == reference.heap_snapshot(), label + ": the heap is tier 0's");
        }
        if (!machine_code_runs() || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
        // A byte that nothing reads is not fetched again.
        const auto found = copying_functions(image, cache);
        for (const auto* name : {"read_after", "unread", "pairs", "to_other", "append"}) {
            check(found.contains(name), mode + ": the loop of " + name + " is a copy loop");
        }
        std::size_t examined = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = function_program(cache, function);
            const auto* code = program ? cache.native_code(*program, t3::Variant::SparseFrames) : nullptr;
            if (!code || code->for_entry(0).ir.entries.size() != 1) continue;
            const auto* ir = &code->for_entry(0).ir;
            examined += count_ops(*ir, t3::Op::TextRun);
            // A phi or a last byte counts as a reader only if something reads it.
            std::vector<std::uint8_t> used(ir->insts.size(), 0);
            const auto use = [&](std::uint32_t value) { used[value] = 1; };
            for (bool changed = true; changed;) {
                const auto before = used;
                for (const auto& block : ir->blocks) {
                    for (const auto id : block.insts) {
                        const auto& in = ir->insts[id];
                        if ((in.op == t3::Op::Phi || in.op == t3::Op::RunByte) && !used[id]) continue;
                        t3::detail::for_each_operand(*ir, in, use);
                        if (in.state != t3::none) t3::detail::for_each_state_value(*ir, in.state, use);
                    }
                }
                changed = used != before;
            }
            for (const auto& block : ir->blocks) {
                for (const auto id : block.insts) {
                    if (ir->insts[id].op == t3::Op::RunByte) check(used[id] != 0, mode + ": the last byte of a copy loop has a reader");
                }
            }
        }
        if (heap_mode == nvm::TierOptions::Tier3::Native && !t3::verify_enabled()) check(examined > 0, mode + ": copy loops with sparse frames were examined");
    });
}

// --- Copy loops over a text constant --------------------------------------------------------

// The text constants that the native programs of `image` append without
// reading their entries (t3::Function::literals).
std::set<std::string> literal_texts(const nvr::Image& image, nvm::TierCache& cache) {
    std::set<std::string> found;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& [constant, bytes] : ir->literals) found.insert(bytes);
    }
    return found;
}

// tests/backend/tier3/literal-runs.nra: constants of every length up to the
// longest whose bytes are in the code, with characters of two to four bytes
// across every word, into lists that grow at each of them. The heaps are
// tier 0's word for word, at every collection too.
static void check_text_constants_leave_the_heap_the_reference_leaves_word_for_word(const nvr::Image& image) {
    const std::vector<std::string> modes{"short", "long", "longest", "built", "parts"};
    std::uint64_t interpreted = 0;
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        for (std::size_t m = 0; m < modes.size(); ++m) {
            const auto& name = modes[m];
            const std::vector<std::string> arguments{name, "70"};
            const auto reference = same_as_tier_0(image, cache, mode + ": " + name, arguments);
            for (const std::uint64_t window : {256U, 1U << 20}) {
                for (const auto cells : {reference.result.peak_heap_cells, reference.result.peak_heap_cells * 3 / 4}) {
                    const auto after = [&](nvm::RunLimits limits) {
                        // The heap takes pages again that earlier runs left:
                        // another mode's bytes are in them, or a store that
                        // is missing would find its byte there already.
                        run_captured(image, heap_limits(0), std::nullopt, {modes[m == 0 ? 1 : 0], "70"});
                        limits.max_heap_cells = cells;
                        limits.soft_heap_window = window;
                        nvm::Execution execution(image, arguments, limits);
                        const auto event = execution.advance();
                        return std::tuple{execution.heap_snapshot(), event.kind, execution.peak_heap_cells()};
                    };
                    const auto label = mode + ": " + name + " with " + std::to_string(cells) + " cells, window " + std::to_string(window);
                    check(after(heap_limits(2, &cache)) == after(heap_limits(0)), label + ": the end, the peak and the heap are tier 0's");
                }
            }
        }
        check(cache.statistics().jit_failures.empty(), mode + ": every program has machine code");
        const auto fast = cache.statistics().native.fast_appends;
        if (heap_mode == nvm::TierOptions::Tier3::Interp) interpreted = fast;
        else check_equal(fast, interpreted, mode + ": as many bytes took the fast path as on the IR interpreter");
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& violation : t3::verify(image, *ir)) check(false, mode + ": " + violation);
        }
        const auto found = literal_texts(image, cache);
        std::set<std::size_t> lengths;
        for (const auto& text : found) lengths.insert(text.size());
        for (std::size_t length = 1; length <= 17; ++length) {
            check(lengths.contains(length), mode + ": a constant of " + std::to_string(length) + " bytes is in the code");
        }
        check(lengths.contains(t3::literal_bytes), mode + ": the longest is");
        check_equal(*lengths.rbegin(), std::size_t{t3::literal_bytes}, mode + ": a longer one is not");
        for (const auto* text : {"abcdefgh\u20ac", "ABCDEFGH\u20ac", "01234567\u20ac", "+-*/<>()\u20ac"}) {
            check(!found.contains(text), mode + ": a loop that does not append " + text + " whole reads its entry");
        }
        check_native_form(image, cache, mode);
    });
}

NEURA_TEST(tier3, text_constants_leave_the_heap_the_reference_leaves_word_for_word) {
    check_text_constants_leave_the_heap_the_reference_leaves_word_for_word(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"}));
}

NEURA_TEST(tier3, text_constants_leave_the_heap_the_reference_leaves_word_for_word_without_tasks) {
    check_text_constants_leave_the_heap_the_reference_leaves_word_for_word(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"})));
}

static void check_text_constants_stop_where_the_reference_does_at_every_limit(const nvr::Image& image) {
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (const auto* name : {"short", "long", "longest", "built"}) {
            for (int warm = 0; warm < 3; ++warm) same_as_tier_0(image, cache, name, {name, "20"});
            const std::vector<std::string> arguments{name, "1"};
            const auto reference = run_captured(image, heap_limits(0), std::nullopt, arguments);
            const auto stops = [&](std::uint64_t last, const char* what, std::uint64_t nvm::RunLimits::* limit) {
                for (std::uint64_t value = 1; value <= last; ++value) {
                    same_as_tier_0(image, cache, std::string(name) + " at " + what + " limit " + std::to_string(value), arguments,
                                   [&](nvm::RunLimits& limits) { limits.*limit = value; });
                }
            };
            stops(reference.result.steps + 1, "step", &nvm::RunLimits::max_steps);
            stops(reference.result.peak_heap_cells + 2, "heap-cell", &nvm::RunLimits::max_heap_cells);
        }
        check_native_form(image, cache, "text constants at limits");
    });
}

NEURA_TEST(tier3, text_constants_stop_where_the_reference_does_at_every_limit) {
    check_text_constants_stop_where_the_reference_does_at_every_limit(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"}));
}

NEURA_TEST(tier3, text_constants_stop_where_the_reference_does_at_every_limit_without_tasks) {
    check_text_constants_stop_where_the_reference_does_at_every_limit(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"})));
}

// A text that does not fit before the next collection is built outside the
// heap, above the largest size class in the block of its entry; one that fits
// is copied from the list. With a small soft window every text here takes the
// first way and with a large one the second, and the two agree on the output,
// the steps and the trap, for texts on both sides of the largest class, valid
// or not, whether the list is garbage at the collection or not, also where the
// heap limit lets no text in, or only after a collection. The peak depends on
// when the heap was collected; each way has that of tier 0.
NEURA_TEST(tier3, large_texts_built_outside_the_heap_are_those_copied_into_it) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "large-texts.nra"});
    const auto window = [](std::uint64_t cells, std::uint64_t limit) {
        return [=](nvm::RunLimits& limits) {
            limits.soft_heap_window = cells;
            limits.max_heap_cells = limit;
        };
    };
    for (const std::string mode : {"valid", "invalid", "kept"}) {
        for (const std::uint64_t n : {2, 2023, 2024, 2025, 5000}) {
            nvm::TierCache cache(image, heap_options());
            const std::vector<std::string> arguments{mode, std::to_string(n)};
            const auto label = mode + " " + std::to_string(n);
            const auto copied = same_as_tier_0(image, cache, label + ", copied", arguments, window(1U << 20, 1U << 20));
            const auto built = same_as_tier_0(image, cache, label + ", built", arguments, window(1024, 1U << 20));
            check(copied.result.completed, label + ": " + describe_trap(copied.result, image));
            const auto same = [&](const Captured& a, const Captured& b, const std::string& at) {
                check_equal(a.output, b.output, at + ": output");
                check_equal(a.result.steps, b.result.steps, at + ": steps");
                check_equal(a.result.completed, b.result.completed, at + ": completed");
                check_equal(describe_trap(a.result, image), describe_trap(b.result, image), at + ": trap");
            };
            same(built, copied, label);
            const auto peak = built.result.peak_heap_cells;
            std::vector<std::uint64_t> limits{n, n + 2, 2 * n, 2 * n + 1, 3 * n - 1};
            for (std::uint64_t cells = 0; cells < 6; ++cells) limits.push_back(2 * n + 32 * cells);
            for (std::uint64_t less = 0; less < 3 && less < peak; ++less) limits.push_back(peak - less);
            for (const auto limit : limits) {
                const auto at = label + " with " + std::to_string(limit) + " cells";
                const auto wide = same_as_tier_0(image, cache, at + ", copied", arguments, window(1U << 20, limit));
                same(same_as_tier_0(image, cache, at + ", built", arguments, window(1024, limit)), wide, at);
            }
        }
    }
}

// A request's clock read that falls into the turns over a constant is made
// there, as in any copy loop, and the recorded run is one tier 0 replays.
static void check_a_clock_read_in_the_turns_over_a_text_constant_is_made_there(const nvr::Image& image) {
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const std::atomic<bool> cancelled{false};
    const Adjust request = [&](nvm::RunLimits& limits) {
        limits.request_cancelled = &cancelled;
        limits.request_deadline = now() + 600'000'000'000;
    };
    in_each_mode([&] {
        const bool native = heap_mode == nvm::TierOptions::Tier3::Native;
        const auto mode = std::string(native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const std::vector<std::string> arguments{"built", "60"};
        for (int i = 0; i < 3; ++i) same_as_tier_0(image, cache, mode, arguments);
        const auto start = cache.statistics().native;
        same_as_tier_0(image, cache, mode, arguments);
        const auto plain = cache.statistics().native;
        const auto whole = same_as_tier_0(image, cache, mode + ", as a request", arguments, request).result;
        const auto timed = cache.statistics().native;
        if (native && machine_code_runs() && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled() &&
            nvm::Heap::native_allocation()) {
            check(timed.clock_reads > plain.clock_reads, mode + ": native code reads the clock");
            check_equal(timed.exits - plain.exits, plain.exits - start.exits, mode + ": no more exits as a request");
        }
        for (std::uint64_t read = t3::clock_interval; read < whole.steps; read += t3::clock_interval) {
            for (std::uint64_t limit = read - 40; limit < read + 40; limit += 7) {
                same_as_tier_0(image, cache, mode + ", as a request with " + std::to_string(limit) + " steps", arguments,
                               [&](nvm::RunLimits& limits) {
                                   request(limits);
                                   limits.max_steps = limit;
                               });
            }
        }
        nvm::StringSink output;
        nvm::ConsoleWriteLine console{output};
        nvm::HostRegistry registry;
        registry.add(console);
        const auto bindings = nvm::bind(image, registry);
        auto limits = heap_limits(2, &cache);
        request(limits);
        const auto recorded = nvm::record(image, bindings, arguments, limits);
        check(recorded.outcome.completed, mode + ": the recorded run completes");
        const auto replayed = nvm::replay(image, nvm::read_trace(nvm::write_trace(recorded)), arguments, heap_limits(0));
        check(replayed.matches, mode + ": tier 0 replays it: " + replayed.difference);
        check_equal(replayed.trace.steps, recorded.steps, mode + ": replayed steps");
        check_native_form(image, cache, mode);
    });
}

NEURA_TEST(tier3, a_clock_read_in_the_turns_over_a_text_constant_is_made_there) {
    check_a_clock_read_in_the_turns_over_a_text_constant_is_made_there(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"}));
}

NEURA_TEST(tier3, a_clock_read_in_the_turns_over_a_text_constant_is_made_there_without_tasks) {
    check_a_clock_read_in_the_turns_over_a_text_constant_is_made_there(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"})));
}

// The turns over a constant go into the list of a storage region one at a
// time, which counts its stack cells. The compiler emits no such lists yet,
// so the test gives the list of `owned` a region.
NEURA_TEST(tier3, text_constants_in_a_regions_list_count_stack_cells) {
    auto image = build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"});
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    std::uint32_t changed = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        auto& function = image.functions[f];
        if (!names->functions[f].ends_with(".owned")) continue;
        std::uint32_t token_type = 0;
        while (token_type < image.types.size() &&
               (image.types[token_type].kind != nvr::TypeKind::Unsigned || image.types[token_type].width != 64)) {
            ++token_type;
        }
        if (token_type == image.types.size()) image.types.push_back({nvr::TypeKind::Unsigned, 64});
        const auto token = static_cast<std::uint32_t>(function.frame_types.size());
        function.frame_types.push_back(token_type);
        for (std::size_t b = 0; b < function.blocks.size(); ++b) {
            if (function.blocks[b].exits.size() != 1) continue;
            auto& exit = function.blocks[b].exits[0];
            if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::AllocateCollection) continue;
            nvr::Block made;
            made.exits.push_back(exit);
            made.exits[0].operation = nvr::StateOp::RegionCollection;
            made.exits[0].arguments.insert(made.exits[0].arguments.begin(), nvr::Value{nvr::ValueKind::Slot, token_type, token});
            exit.operation = nvr::StateOp::EnterRegion;
            exit.arguments.clear();
            exit.immediate = 0;
            exit.result_slot = token;
            exit.resume = static_cast<std::uint32_t>(function.blocks.size());
            function.blocks.push_back(std::move(made));
            ++changed;
            break;
        }
    }
    check_equal(changed, 1U, "the function with the region");
    image = nvr::load(nvr::encode(image));
    const std::vector<std::string> arguments{"owners", "60"};
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto run = [&](nvm::RunLimits limits) {
            nvm::Execution execution(image, arguments, limits);
            const auto event = execution.advance();
            check(event.kind != nvm::Event::Kind::Trapped, "the region's run completes");
            return std::tuple{execution.peak_heap_cells(), execution.peak_stack_cells(), execution.heap_snapshot()};
        };
        const auto reference = run(heap_limits(0));
        for (int k = 0; k < 4; ++k) check(run(heap_limits(2, &cache)) == reference, "run " + std::to_string(k) + " is tier 0's");
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        check(literal_texts(image, cache).contains("abcdefghijk"), "the native code has the constant");
    });
}

static void check_the_verifier_rejects_a_run_that_is_not_of_its_text_constant(const nvr::Image& image) {
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "built", {"built", "60"});
    if (nvm::tier_ceiling() < 2) return;
    bool tested = false;
    for (const auto* ir : native_functions(image, cache)) {
        std::uint32_t run = t3::none, block = t3::none;
        for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
            for (const auto id : ir->blocks[b].insts) {
                const auto& in = ir->insts[id];
                if (in.op == t3::Op::TextRun && ir->insts[ir->extras[in.extra + 1]].op == t3::Op::RunConst) run = id, block = b;
            }
        }
        if (run == t3::none) continue;
        check(t3::verify(image, *ir).empty(), "the program as it was made is well formed");
        const auto constant = static_cast<std::uint32_t>(ir->insts[ir->extras[ir->insts[run].extra + 1]].imm);
        const auto rejects = [&](const std::string& what, const std::string& message, const std::function<void(t3::Function&)>& edit) {
            auto broken = *ir;
            edit(broken);
            const auto violations = t3::verify(image, broken);
            check(std::ranges::any_of(violations, [&](const auto& v) { return v.starts_with("V2") && v.find(message) != std::string::npos; }),
                  "V2 rejects " + what);
        };
        const auto text = [&](t3::Function& f) -> std::string& { return f.literals.at(constant); };
        const std::string other = "does not append the image's constant", part = "does not append a short constant whole";
        rejects("another byte", other, [&](t3::Function& f) { text(f).back() ^= 1; });
        rejects("a byte less", other, [&](t3::Function& f) { text(f).pop_back(); });
        rejects("a byte more", other, [&](t3::Function& f) { text(f).push_back('x'); });
        rejects("bytes it does not have", other, [&](t3::Function& f) { f.literals.clear(); });
        rejects("a constant past the image's", "the image does not have", [&](t3::Function& f) {
            f.insts[f.extras[f.insts[run].extra + 1]].imm = image.constants.size();
        });
        rejects("an end inside the constant", part, [&](t3::Function& f) { --f.insts[f.insts[run].operands[3]].imm; });
        rejects("an end that is no constant", part, [&](t3::Function& f) { f.insts[run].operands[3] = f.insts[run].operands[2]; });
        rejects("two bytes a turn", part, [&](t3::Function& f) {
            f.insts[run].imm = t3::run_spec(static_cast<std::uint32_t>(t3::run_charge(f.insts[run].imm)), 2, 0);
        });
        rejects("a read of the byte from an entry that is none", "does not read its run's text", [&](t3::Function& f) {
            t3::Inst byte = f.insts[run];
            byte.op = t3::Op::RunByte;
            byte.type = {t3::Type::Int, 8};
            byte.operands[0] = run;
            byte.operands[1] = f.insts[run].operands[2];
            byte.operands[2] = f.extras[f.insts[run].extra + 1];
            byte.operands[3] = f.insts[run].operands[2];
            byte.count = 0;
            byte.imm = t3::byte_spec(0, 1, static_cast<std::uint32_t>(t3::run_batch(f.insts[run].imm)));
            const auto id = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(byte);
            auto& insts = f.blocks[block].insts;
            insts.insert(std::find(insts.begin(), insts.end(), run) + 2, id);
        });
        tested = true;
        break;
    }
    check(tested, "an IR with a run over a constant was examined");
    check_native_form(image, cache, "text constant");
}

NEURA_TEST(tier3, the_verifier_rejects_a_run_that_is_not_of_its_text_constant) {
    check_the_verifier_rejects_a_run_that_is_not_of_its_text_constant(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"}));
}

NEURA_TEST(tier3, the_verifier_rejects_a_run_that_is_not_of_its_text_constant_without_tasks) {
    check_the_verifier_rejects_a_run_that_is_not_of_its_text_constant(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "literal-runs.nra"})));
}

// --- Runs of appends ----------------------------------------------------------------------

// The functions of `image` whose machine code makes the checks of several
// appends once, by their source names, with the number of such runs.
struct AppendCounts {
    std::uint32_t runs = 0;
    std::uint32_t packed = 0;
};

std::map<std::string, AppendCounts> append_runs(const nvr::Image& image, nvm::TierCache& cache) {
    std::map<std::string, AppendCounts> found;
    const auto names = nvr::decode_names(image);
    for (const auto* ir : native_functions(image, cache)) {
        auto made = jit::native::generate(*ir, true);
        check(made.failure.empty(), "the machine code is made: " + made.failure);
        if (!names || ir->function >= names->functions.size()) continue;
        const auto& full = names->functions[ir->function];
        auto& counts = found[full.substr(full.rfind('.') + 1)];
        const auto add = [&](const jit::native::Code& code) {
            counts.runs += code.append_runs;
            counts.packed += code.packed_append_runs;
        };
        add(made.code);
        for (std::uint32_t entry = 1; entry < ir->entries.size(); ++entry) {
            add(jit::native::generate_entry(*ir, entry, true).code);
        }
    }
    return found;
}

// tests/backend/tier3/append-groups.nra: lists of every width and every
// length at the start, so that each append of a run is the one that has to
// grow the list, collect or fail. The heaps are tier 0's word for word.
NEURA_TEST(tier3, runs_of_appends_leave_the_heap_the_reference_leaves_word_for_word) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-groups.nra"});
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"widths", "12"}, {"widths", "40"}, {"byte-orders", "9"}, {"long", "9"}, {"lists", "20"}, {"objects", "15"},
                 {"trapping", "9"}, {"pressed", "12"}, {"checked", "12"}, {"joined", "14"}}) {
            const auto label = mode + ": " + arguments[0] + " " + arguments[1];
            const auto reference = same_as_tier_0(image, cache, label, arguments);
            const auto peak = reference.result.peak_heap_cells;
            for (const auto cells : {peak, peak - 1, peak * 3 / 4, peak / 2}) {
                for (const std::uint64_t window : {40U, 128U, 256U, 512U, 1U << 20}) {
                    const auto after = [&](nvm::RunLimits limits) {
                        limits.max_heap_cells = cells;
                        limits.soft_heap_window = window;
                        nvm::Execution execution(image, arguments, limits);
                        const auto event = execution.advance();
                        return std::pair{execution.heap_snapshot(), event.kind};
                    };
                    const auto expected = after(heap_limits(0));
                    const auto actual = after(heap_limits(2, &cache));
                    const auto with = label + ", " + std::to_string(cells) + " cells, window " + std::to_string(window);
                    check(actual.second == expected.second, with + ": the run stops as tier 0's");
                    check(actual.first == expected.first, with + ": the heap is tier 0's");
                }
            }
        }
        check(cache.statistics().jit_failures.empty(), mode + ": every program has machine code");
        if (!machine_code_runs() || heap_mode != nvm::TierOptions::Tier3::Native) return;
        auto runs = append_runs(image, cache);
        // By themselves: with inlining they may have code only in their callers.
        auto options = heap_options();
        options.native_inlining = false;
        nvm::TierCache apart(image, options);
        for (const auto* kind : {"widths", "byte-orders", "lists"}) {
            same_as_tier_0(image, apart, mode + ", not inlined: " + kind, {kind, "12"});
        }
        auto runs_apart = append_runs(image, apart);
        for (const auto* name : {"two", "pair16", "pair32", "pair64", "turns", "scrambled", "two_words", "two_words_le",
                                 "shared_byte"}) {
            check(runs_apart[name].runs > 0, std::string(name) + " appends in a run");
            check(runs_apart[name].packed == 0, std::string(name) + " keeps separate stores");
        }
        for (const auto* name : {"four", "four_le", "eight", "eight_le"}) {
            check(runs_apart[name].packed > 0, std::string(name) + " stores a whole word");
        }
        check(runs["byte_orders"].packed > 0, "a caller stores whole words of what it inlines");
        for (const auto* name : {"widths", "lists"}) {
            check(runs[name].runs > runs_apart[name].runs, std::string(name) + " has the runs of what it inlines");
        }
        // Small runs have it only as code of its caller.
        // Not where a test keeps the checks that the range analysis removes:
        // there the copies of the conversions' checks stand between these
        // appends, and an instruction with a state of its own ends a run.
        const auto* kept = std::getenv("NEURA_TIER3_TEST_KEEP_CHECKS");
        if (kept == nullptr || std::string_view(kept) == "0") {
            check(runs["many"].runs + runs["long"].runs >= 2, "nineteen appends are two runs");
        }
        check(runs_apart.contains("names"), "names has code of its own");
        check(runs_apart["names"].runs == 0, "references are appended one by one");
    });
}

NEURA_TEST(tier3, runs_of_appends_stop_where_the_reference_does_at_every_limit) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-groups.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"widths", "2"}, {"byte-orders", "2"}, {"long", "2"}, {"lists", "3"}, {"objects", "2"}, {"trapping", "7"},
                 {"pressed", "2"}, {"checked", "3"}, {"joined", "5"}}) {
            const auto reference = run_captured(image, heap_limits(0), std::nullopt, arguments);
            const auto stride = [](std::uint64_t whole) { return std::max<std::uint64_t>(1, whole / 150); };
            for (std::uint64_t limit = 1; limit <= reference.result.steps + 1; limit += stride(reference.result.steps)) {
                same_as_tier_0(image, cache, arguments[0] + " at step limit " + std::to_string(limit), arguments,
                               [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
            for (std::uint64_t limit = 1; limit <= reference.result.peak_heap_cells + 2;
                 limit += stride(reference.result.peak_heap_cells)) {
                same_as_tier_0(image, cache, arguments[0] + " at heap-cell limit " + std::to_string(limit), arguments,
                               [&](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
            }
        }
    });
}

// Two images made by hand: a List<uint8> that a write of 300 has widened to
// words of eight bytes before the run, and a run in which one of the values is
// a uint16. The first run of appends grows the list, the second finds room.
namespace {

nvr::Image run_of_appends_image(bool widened, bool wide) {
    using Kind = nvr::TypeKind;
    using nvr::ValueKind;
    nvr::Image image;
    image.types = {{Kind::Void},        {Kind::Signed, 32}, {Kind::Unsigned, 8}, {Kind::List, 0, 2},
                   {Kind::Unsigned, 16}, {Kind::Text},       {Kind::Array, 0, 5}, {Kind::Array, 0, 2},
                   {Kind::Unsigned, 32}};
    image.constants = {nvr::Constant{2, {1}},          nvr::Constant{2, {2}},          nvr::Constant{2, {3}},
                       nvr::Constant{8, {1, 0, 0, 0}}, nvr::Constant{4, {0x2c, 0x01}}, nvr::Constant{8, {0, 0, 0, 0}},
                       nvr::Constant{8, {10, 0, 0, 0}}};
    image.graphs = {nvr::Graph{}};
    const std::uint32_t collection = 3;
    const auto block_of = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto state = [](nvr::StateOp operation, std::vector<nvr::Value> arguments, std::uint32_t result, std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.arguments = std::move(arguments);
        exit.result_slot = result;
        exit.resume = resume;
        return exit;
    };
    nvr::Function work;
    work.parameter_count = 0;
    work.result_type = 1;
    work.frame_types = {collection, 1, 1};
    auto allocate = state(nvr::StateOp::AllocateCollection,
                          {{ValueKind::Constant, 2, 0}, {ValueKind::Constant, 2, 1}, {ValueKind::Constant, 2, 2}}, 0, 1);
    allocate.immediate = collection;
    const nvr::Value list{ValueKind::Slot, collection, 0};
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    done.arguments = {{ValueKind::Slot, 1, 1}};
    work.blocks = {block_of(allocate),
                   block_of(state(nvr::StateOp::WriteElement, {list, {ValueKind::Constant, 8, 3}, widened ? nvr::Value{ValueKind::Constant, 4, 4} : nvr::Value{ValueKind::Constant, 2, 0}}, nvr::absent, 2))};
    // Four appends grow the list, a read ends the run, four more find room. `wide`: one of each four is a uint16.
    const auto value = [&](std::uint32_t k) {
        return wide && k % 4 == 2 ? nvr::Value{ValueKind::Constant, 4, 4} : nvr::Value{ValueKind::Constant, 2, k % 3};
    };
    for (std::uint32_t k = 0; k < 4; ++k)
        work.blocks.push_back(block_of(state(nvr::StateOp::AppendElement, {list, value(k)}, nvr::absent, k + 3)));
    work.blocks.push_back(block_of(state(nvr::StateOp::ReadElement, {list, {ValueKind::Constant, 8, 5}}, 2, 7)));
    for (std::uint32_t k = 4; k < 8; ++k)
        work.blocks.push_back(block_of(state(nvr::StateOp::AppendElement, {list, value(k)}, nvr::absent, k + 4)));
    work.blocks.push_back(block_of(state(nvr::StateOp::ReadElement, {list, {ValueKind::Constant, 8, 3}}, 1, 12)));
    work.blocks.push_back(block_of(done));
    const auto call = [](std::uint32_t result, std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = 1;
        exit.result_slot = result;
        exit.resume = resume;
        return exit;
    };
    nvr::Function main;
    main.parameter_count = 1;
    main.result_type = 1;
    main.frame_types = {6, 1, 1};
    nvr::Exit leave;
    leave.kind = nvr::ExitKind::Return;
    leave.arguments = {{ValueKind::Slot, 1, 2}};
    for (std::uint32_t k = 0; k < 9; ++k) main.blocks.push_back(block_of(call(k == 8 ? 2 : 1, k + 1)));
    main.blocks.push_back(block_of(leave));
    image.functions = {std::move(main), std::move(work)};
    image.entry = 0;
    return image;
}
void expect_wide_words_kept(bool widened, bool wide) {
    const auto image = run_of_appends_image(widened, wide);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "run", {});
    const auto after = [&](nvm::RunLimits limits) {
        const std::vector<std::string> none_given;
        nvm::Execution execution(image, none_given, limits);
        const auto event = execution.advance();
        return std::pair{execution.heap_snapshot(), event.kind};
    };
    const auto expected = after(heap_limits(0));
    for (int k = 0; k < 4; ++k) {
        same_as_tier_0(image, cache, "run again", {});
        check(after(heap_limits(2, &cache)) == expected, "the heap is tier 0's");
    }
    if (!machine_code_runs() || heap_mode != nvm::TierOptions::Tier3::Native) return;
    std::uint32_t runs = 0;
    for (const auto* ir : native_functions(image, cache))
        if (ir->function == 1) runs += jit::native::generate(*ir, true).code.append_runs;
    check(runs > 0, "appends are a run in machine code");
}

} // namespace

NEURA_TEST(tier3, runs_of_appends_to_a_widened_list_store_whole_words) {
    in_each_mode([&] { expect_wide_words_kept(true, false); });
}

NEURA_TEST(tier3, runs_of_appends_with_a_value_wider_than_the_list_widen_it) {
    in_each_mode([&] { expect_wide_words_kept(false, true); });
    in_each_mode([&] { expect_wide_words_kept(true, true); });
}

// The same in a loop that keeps a bound on the list's count, where the first
// turn looks at the width for all of them.
NEURA_TEST(tier3, a_loop_of_appends_to_a_widened_list_stores_whole_words) {
    auto image = build_program({backend_dir(environment) / "tier3" / "append-widened.nra"});
    const auto type = [&](nvr::TypeKind kind, std::uint32_t bits) {
        for (std::uint32_t k = 0; k < image.types.size(); ++k)
            if (image.types[k].kind == kind && image.types[k].width == bits) return k;
        throw std::runtime_error("the image has the type");
    };
    const auto byte = type(nvr::TypeKind::Unsigned, 8);
    const auto wide = type(nvr::TypeKind::Unsigned, 16);
    std::size_t replaced = 0;
    for (auto& constant : image.constants) {
        if (constant.type != byte || constant.payload != std::vector<std::uint8_t>{201}) continue;
        constant = nvr::Constant{wide, {0x2c, 0x01}};
        ++replaced;
    }
    check_equal(replaced, std::size_t{1}, "the constant that widens the list");
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto expected = heap_after(image, heap_limits(0));
        for (int turn = 0; turn < 4; ++turn) {
            same_as_tier_0(image, cache, "turn", {});
            check(heap_after(image, heap_limits(2, &cache)) == expected, "the heap is tier 0's");
        }
    });
}

// A list of a storage region (NVR 1.7) counts stack cells, not heap cells:
// its appends are the reference's, also where several follow each other. The
// compiler emits no such lists yet, so the image is made here.
NEURA_TEST(tier3, appends_to_a_regions_list_count_stack_cells) {
    using Kind = nvr::TypeKind;
    using ValueKind = nvr::ValueKind;
    // types: 0 void, 1 uint8, 2 List<uint8>, 3 uint64, 4 string, 5 string[], 6 int32
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Unsigned, 8}, {Kind::List, 0, 1}, {Kind::Unsigned, 64},
                   {Kind::Text}, {Kind::Array, 0, 4}, {Kind::Signed, 32}};
    image.graphs = {nvr::Graph{}};
    image.constants = {{1, {7}}, {1, {200}}, {1, {31}}, {6, {0, 0, 0, 0}}};
    const auto constant = [](std::uint32_t k) { return nvr::Value{ValueKind::Constant, 1, k}; };
    const auto block = [](nvr::Exit exit) {
        nvr::Block made;
        made.exits.push_back(std::move(exit));
        return made;
    };
    const auto state = [&](nvr::StateOp operation, std::uint32_t resume, std::uint32_t result, std::vector<nvr::Value> arguments,
                           std::uint32_t immediate = 0) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.resume = resume;
        exit.result_slot = result;
        exit.arguments = std::move(arguments);
        exit.immediate = immediate;
        return block(std::move(exit));
    };
    const auto give = [&](std::vector<nvr::Value> values) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = std::move(values);
        return block(std::move(exit));
    };
    const nvr::Value token{ValueKind::Slot, 3, 0};
    const nvr::Value list{ValueKind::Slot, 2, 1};
    nvr::Function owner;
    owner.result_type = 0;
    owner.frame_types = {3, 2};
    owner.blocks.push_back(state(nvr::StateOp::EnterRegion, 1, 0, {}));
    owner.blocks.push_back(state(nvr::StateOp::RegionCollection, 2, 1, {token, constant(0)}, 2));
    // The first run has to grow the list; the second finds room in it.
    for (std::uint32_t k = 0; k < 24; ++k) {
        owner.blocks.push_back(state(nvr::StateOp::AppendElement, k + 3, nvr::absent, {list, constant(k % 3)}));
    }
    owner.blocks.push_back(state(nvr::StateOp::ReleaseRegion, 27, nvr::absent, {token}));
    owner.blocks.push_back(give({}));
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 6;
    entry.frame_types = {5};
    entry.blocks = {give({{ValueKind::Constant, 6, 3}})};
    // Forty calls, so that the owner's code is made and entered.
    nvr::Function driver;
    driver.result_type = 0;
    for (std::uint32_t k = 0; k < 40; ++k) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = 0;
        exit.resume = k + 1;
        driver.blocks.push_back(block(std::move(exit)));
    }
    driver.blocks.push_back(give({}));
    image.functions = {std::move(owner), std::move(entry), std::move(driver)};
    image.entry = 1;
    image = nvr::load(nvr::encode(image));
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto run = [&](nvm::RunLimits limits) {
            nvm::Execution execution(image, std::uint32_t{2}, std::span<const std::uint64_t>{}, limits);
            const auto event = execution.advance();
            check(event.kind == nvm::Event::Kind::Completed, "the region's run completes");
            return std::tuple{execution.peak_heap_cells(), execution.peak_stack_cells(), execution.heap_snapshot()};
        };
        const auto reference = run(heap_limits(0));
        check(std::get<1>(reference) >= 25, "the list is counted in stack cells");
        for (int k = 0; k < 4; ++k) check(run(heap_limits(2, &cache)) == reference, "run " + std::to_string(k) + " is tier 0's");
        if (!machine_code_runs() || heap_mode != nvm::TierOptions::Tier3::Native) return;
        check(cache.statistics().native.entered > 0, "machine code ran");
        std::uint32_t runs = 0;
        for (const auto* ir : native_functions(image, cache)) runs += jit::native::generate(*ir, true).code.append_runs;
        check(runs > 0, "with the appends in a run");
    });
}

// An array made in the outer of two open regions by its token stays when the inner one is released,
// and releasing the outer one ends an inner one that is still open. The compiler makes neither; an
// image may.
NEURA_TEST(tier3, native_region_operations_find_the_region_of_their_token) {
    using Kind = nvr::TypeKind;
    using nvr::StateOp;
    using nvr::ValueKind;
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Unsigned, 64}, {Kind::Array, 0, 1}, {Kind::Text}, {Kind::Array, 0, 3}, {Kind::Signed, 32}};
    image.graphs = {nvr::Graph{}};
    image.constants = {{1, {0, 0, 0, 0, 0, 0, 0, 0}}, {1, {7, 0, 0, 0, 0, 0, 0, 0}}, {5, {0, 0, 0, 0}}};
    const auto block = [](nvr::Exit exit) {
        nvr::Block made;
        made.exits.push_back(std::move(exit));
        return made;
    };
    const auto give = [&](std::vector<nvr::Value> values) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = std::move(values);
        return block(std::move(exit));
    };
    const nvr::Value outer{ValueKind::Slot, 1, 0}, inner{ValueKind::Slot, 1, 1}, kept{ValueKind::Slot, 2, 2};
    const nvr::Value first{ValueKind::Constant, 1, 0}, seven{ValueKind::Constant, 1, 1};
    nvr::Function owner;
    owner.result_type = 1;
    owner.frame_types = {1, 1, 2, 2, 1};
    const auto then = [&](StateOp operation, std::uint32_t result, std::vector<nvr::Value> arguments, std::uint32_t immediate) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::State;
        exit.operation = operation;
        exit.resume = static_cast<std::uint32_t>(owner.blocks.size()) + 1;
        exit.result_slot = result;
        exit.arguments = std::move(arguments);
        exit.immediate = immediate;
        owner.blocks.push_back(block(std::move(exit)));
    };
    then(StateOp::EnterRegion, 0, {}, 0);
    then(StateOp::EnterRegion, 1, {}, 0);
    then(StateOp::RegionCollection, 2, {outer, seven, first}, 2);
    then(StateOp::RegionCollection, 3, {inner, first}, 2);
    then(StateOp::ReleaseRegion, nvr::absent, {inner}, 0);
    then(StateOp::ReadElement, 4, {kept, first}, 0);
    then(StateOp::EnterRegion, 1, {}, 0);
    then(StateOp::RegionCollection, 3, {inner, seven}, 2);
    then(StateOp::ReleaseRegion, nvr::absent, {outer}, 0);
    owner.blocks.push_back(give({{ValueKind::Slot, 1, 4}}));
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 5;
    entry.frame_types = {4};
    entry.blocks = {give({{ValueKind::Constant, 5, 2}})};
    nvr::Function driver;
    driver.result_type = 0;
    driver.frame_types = {1};
    for (std::uint32_t k = 0; k < 40; ++k) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = 0;
        exit.result_slot = 0;
        exit.resume = k + 1;
        driver.blocks.push_back(block(std::move(exit)));
    }
    driver.blocks.push_back(give({}));
    image.functions = {std::move(owner), std::move(entry), std::move(driver)};
    image.entry = 1;
    image = nvr::load(nvr::encode(image));
    check(!nvm::tier2::returns_in_region(image, image.functions[0]), "the outer region's release ends both");
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto run = [&](nvm::RunLimits limits) {
            nvm::Execution execution(image, std::uint32_t{2}, std::span<const std::uint64_t>{}, limits);
            const auto event = execution.advance();
            check(event.kind == nvm::Event::Kind::Completed, "the run completes");
            return std::tuple{execution.peak_heap_cells(), execution.peak_stack_cells(), execution.heap_snapshot()};
        };
        const auto reference = run(heap_limits(0));
        check_equal(std::get<1>(reference), std::uint64_t{5}, "the peak has an array in each region");
        for (int k = 0; k < 4; ++k) check(run(heap_limits(2, &cache)) == reference, "run " + std::to_string(k) + " is tier 0's");
        if (!machine_code_runs() || heap_mode != nvm::TierOptions::Tier3::Native || !nvm::Heap::native_allocation()) return;
        check(cache.statistics().native.fast_regions > 40, "region operations ran in machine code");
    });
}

// tests/backend/tier3/copy-in-task.nra: a task that no poll stops has
// room for more turns than the step field of its counter holds. A copy of
// that many must not carry into the polls.
NEURA_TEST(tier3, a_copy_longer_than_the_step_field_of_a_task_keeps_every_step) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-in-task.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        same_as_tier_0(image, cache, "300000 bytes", {"300000"}, [](nvm::RunLimits& limits) {
            limits.max_heap_cells = std::uint64_t{1} << 26;
            limits.soft_heap_window = std::uint64_t{1} << 26;
            limits.task_quantum = std::numeric_limits<std::uint64_t>::max();
        });
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        check(copying_functions(image, cache).contains("copy"), "the loop of copy is a copy loop");
    });
}

// tests/backend/tier3/copy-between-objects.nra: small objects share an allowance of cells below the collection
// threshold, checked once. The bytes of a copy take from the same cells, so
// the objects after it need a new one: the collections, and with them the
// peak and the heap, are tier 0's.
NEURA_TEST(tier3, small_objects_after_a_copy_collect_where_the_reference_does) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-between-objects.nra"});
    in_each_mode([&] {
        const auto mode = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : std::vector<std::vector<std::string>>{{"15"}, {"40", "constants"}}) {
            for (const std::uint64_t window : {128U, 512U}) {
                const auto label = mode + ", " + arguments.back() + ", window " + std::to_string(window);
                same_as_tier_0(image, cache, label, arguments, [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
                const auto after = [&](nvm::RunLimits limits) {
                    limits.soft_heap_window = window;
                    nvm::Execution execution(image, arguments, limits);
                    execution.advance();
                    return execution.heap_snapshot();
                };
                check(after(heap_limits(2, &cache)) == after(heap_limits(0)), label + ": the heap is tier 0's");
            }
        }
        if (nvm::tier_ceiling() < 2 || !cache.statistics().native.entered) return;
        check(copying_functions(image, cache).contains("copy"), mode + ": the loop of copy is a copy loop");
        check(literal_texts(image, cache).size() == 1, mode + ": the constant is in the code");
    });
}

// An append of an element of several words is one operation of native code up
// to max_append_words, and the runtime's past it.
NEURA_TEST(tier3, the_verifier_rejects_an_append_that_is_not_its_exits) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-elements.nra"});
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "elements", {"print"});
    if (nvm::tier_ceiling() < 2) return;
    std::set<std::uint32_t> made;
    for (const auto* ir : native_functions(image, cache)) {
        for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
            for (const auto id : ir->blocks[b].insts) {
                const auto& in = ir->insts[id];
                if (in.op != t3::Op::Append || in.operands[2] != t3::none) continue;
                const auto words = in.count - 1;
                if (!made.insert(words).second) continue;
                check(t3::verify(image, *ir).empty(), "the program as it was made is well formed");
                const auto rejects = [&](const std::string& what, const std::string& why,
                                         const std::function<void(t3::Inst&)>& edit) {
                    auto broken = *ir;
                    edit(broken.insts[id]);
                    const auto violations = t3::verify(image, broken);
                    check(std::any_of(violations.begin(), violations.end(),
                                      [&](const std::string& v) { return v.starts_with("V2") && v.find(why) != std::string::npos; }),
                          "V2 rejects " + what + " of " + std::to_string(words) + " words");
                };
                rejects("an append that leaves out a word", "every word", [](t3::Inst& i) { --i.count; });
                rejects("an append at four bytes", "another width", [](t3::Inst& i) { i.imm = 4; });
                rejects("an append of one word", "one word to a list of aggregates",
                        [&](t3::Inst& i) { i.operands[2] = ir->extras[i.extra + 1]; });
                if ((in.flags & t3::RefWrite) != 0) {
                    rejects("an append without a barrier", "without a barrier",
                            [](t3::Inst& i) { i.flags &= static_cast<std::uint16_t>(~t3::RefWrite); });
                }
            }
        }
    }
    check(made == std::set<std::uint32_t>{2, 3, 5, 8}, "appends of 2, 3, 5 and 8 words are native code's, one of 9 is not");
}

// The removal of a list's last element is native code's own, whatever the
// element's words; every other removal, and one that has to be recorded, is the
// runtime's (tests/backend/tier3/remove-elements.nra).
void a_removal_matches_tier_0(const Environment& environment) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "remove-elements.nra"});
    struct Case {
        std::vector<std::string> arguments;
        std::optional<nvm::TrapKind> trap;
    };
    const std::vector<Case> cases{
        {{"stacks", "1000"}, {}},
        {{"places", "1000"}, {}},
        {{"bits", "1000"}, {}},
        {{"moved", "9000"}, {}},
        {{"peak", "1000"}, {}},
        {{"modified", "400"}, nvm::TrapKind::Program},
        {{"empty", "400"}, nvm::TrapKind::Program},
        {{"length", "3"}, nvm::TrapKind::IndexOutOfBounds},
        {{"empty-pairs", "400"}, nvm::TrapKind::Program},
        {{"length-pairs", "3"}, nvm::TrapKind::IndexOutOfBounds},
    };
    for (const auto& [arguments, trap] : cases) {
        const auto& kind = arguments.front();
        nvm::TierCache cache(image, heap_options());
        const auto reference = same_as_tier_0(image, cache, kind, arguments);
        if (trap) {
            check(!reference.result.completed && reference.result.trap.kind == *trap, kind + ": traps at tier 0");
        } else {
            check(reference.result.completed, kind + ": runs to the end at tier 0");
        }
        same_as_tier_0(image, cache, kind + " again", arguments);
        const auto stats = cache.statistics();
        if (nvm::tier_ceiling() >= 2) check(stats.native.entered > 0, kind + ": native code ran");
        for (const auto* ir : native_functions(image, cache)) {
            const auto violations = t3::verify(image, *ir);
            check(violations.empty(), kind + ": the IR verifies" + (violations.empty() ? "" : ": " + violations.front()));
        }
    }
}

NEURA_TEST(tier3_removals, a_removal_matches_tier_0) {
    in_each_mode([&] { a_removal_matches_tier_0(environment); });
}

NEURA_TEST(tier3_removals, a_removal_leaves_the_heap_the_reference_leaves_word_for_word) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "remove-elements.nra"});
    for (const std::uint64_t cells : {std::uint64_t{1} << 26, std::uint64_t{1400}}) {
        auto reference_limits = heap_limits(0);
        reference_limits.max_heap_cells = cells;
        const auto reference = heap_after(image, reference_limits);
        check(reference.second == nvm::Event::Kind::Completed, "the reference runs to the end");
        in_each_mode([&] {
            nvm::TierCache cache(image, heap_options());
            auto limits = heap_limits(2, &cache);
            limits.max_heap_cells = cells;
            check(heap_after(image, limits) == reference, std::to_string(cells) + " cells: the heap is tier 0's");
        });
    }
}

NEURA_TEST(tier3_removals, the_verifier_rejects_a_removal_that_is_not_its_exits) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "remove-elements.nra"});
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "stacks", {"stacks", "1000"});
    if (nvm::tier_ceiling() < 2) return;
    std::set<std::uint64_t> made;
    std::size_t references = 0;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& block : ir->blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir->insts[id];
                if (in.op != t3::Op::FastOp || !t3::removes_last(in.imm)) continue;
                const auto words = t3::removed_words(in.imm);
                const bool reference = (in.flags & t3::RefWrite) != 0;
                if (!made.insert(words).second && (!reference || references != 0)) continue;
                check(t3::verify(image, *ir).empty(), "the program as it was made is well formed");
                const auto rejects = [&](const std::string& what, const std::string& why,
                                         const std::function<void(t3::Function&, t3::Inst&)>& edit) {
                    auto broken = *ir;
                    edit(broken, broken.insts[id]);
                    const auto violations = t3::verify(image, broken);
                    check(std::any_of(violations.begin(), violations.end(),
                                      [&](const std::string& v) { return v.starts_with("V2") && v.find(why) != std::string::npos; }),
                          "V2 rejects " + what + " of " + std::to_string(words) + " words");
                };
                rejects("a removal of one word more", "another number of words",
                        [](t3::Function&, t3::Inst& i) { i.imm += std::uint64_t{1} << 40; });
                rejects("a removal without its index", "a list and an index", [](t3::Function&, t3::Inst& i) { --i.count; });
                if (reference) {
                    ++references;
                    rejects("a removal without a barrier", "without a barrier",
                            [](t3::Function&, t3::Inst& i) { i.flags &= static_cast<std::uint16_t>(~t3::RefWrite); });
                    rejects("a removal the journal does not see", "has to record",
                            [](t3::Function& f, t3::Inst&) { f.variant = t3::Variant::Journal; });
                }
            }
        }
    }
    check(made == std::set<std::uint64_t>{1, 2, 3}, "removals of 1, 2 and 3 words are native code's");
    check(references > 0, "so are removals of references");
}

static void check_the_verifier_rejects_a_copy_loop_that_is_not_one(const nvr::Image& image) {
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "lengths", {"lengths", "9"});
    if (nvm::tier_ceiling() < 2) return;
    bool tested = false;
    for (const auto* ir : native_functions(image, cache)) {
        std::uint32_t run = t3::none, block = t3::none;
        for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
            for (const auto id : ir->blocks[b].insts) {
                if (ir->insts[id].op == t3::Op::TextRun) run = id, block = b;
            }
        }
        if (run == t3::none) continue;
        check(t3::verify(image, *ir).empty(), "the program as it was made is well formed");
        const auto rejects = [&](const std::string& rule, const std::string& what, const std::function<void(t3::Function&)>& edit) {
            auto broken = *ir;
            edit(broken);
            const auto violations = t3::verify(image, broken);
            check(std::any_of(violations.begin(), violations.end(), [&](const std::string& v) { return v.starts_with(rule); }),
                  rule + " rejects " + what);
        };
        rejects("V2", "a turn without steps", [&](t3::Function& f) { f.insts[run].imm = t3::run_spec(0, 1, 0); });
        {
            auto broken = *ir;
            broken.insts[run].imm = t3::run_spec(static_cast<std::uint32_t>(t3::run_charge(ir->insts[run].imm)), 2, 17);
            const auto violations = t3::verify(image, broken);
            check(std::ranges::any_of(violations, [](const auto& v) { return v.find("append-run") != std::string::npos; }),
                  "V2 rejects an append-run that ends inside a turn");
        }
        rejects("V2", "a 64-bit end", [&](t3::Function& f) { f.insts[run].operands[3] = f.insts[run].operands[0]; });
        rejects("V8", "a run that keeps no room for the checks after it", [&](t3::Function& f) { f.insts[run].aux = 0; });
        rejects("V12", "a text in the list's place",
                [&](t3::Function& f) { std::swap(f.extras[f.insts[run].extra], f.extras[f.insts[run].extra + 1]); });
        rejects("V15", "a check after the run that resumes before its turns", [&](t3::Function& f) {
            const auto& insts = f.blocks[block].insts;
            const auto count = *(std::find(insts.begin(), insts.end(), run) + 1);
            for (auto& state : f.states) {
                if (state.blocks == count) state.blocks = f.insts[run].operands[0];
            }
        });
        tested = true;
        break;
    }
    check(tested, "an IR with a copy loop was examined");
    check_native_form(image, cache, "copy loop");
}

NEURA_TEST(tier3, the_verifier_rejects_a_copy_loop_that_is_not_one) {
    check_the_verifier_rejects_a_copy_loop_that_is_not_one(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"}));
}

NEURA_TEST(tier3, the_verifier_rejects_a_copy_loop_that_is_not_one_without_tasks) {
    check_the_verifier_rejects_a_copy_loop_that_is_not_one(
        without_tasks(build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"})));
}

// tests/backend/tier3/copy-calls.nra: the loop of one inlined call leads
// straight to a check of the next call of the same function, whose frame state
// is right though it does not hold the run's count.
NEURA_TEST(tier3, the_verifier_accepts_two_calls_of_a_copy_loop_in_a_row) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-calls.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (const auto* length : {"90", "90", "0", "1", "186"}) same_as_tier_0(image, cache, "two calls", {length});
        const auto whole = run_captured(image, heap_limits(0), std::nullopt, {"9"}).result;
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; steps += 7) {
            same_as_tier_0(image, cache, "two calls at step limit " + std::to_string(steps), {"9"},
                           [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        if (heap_mode != nvm::TierOptions::Tier3::Native || !machine_code_runs()) return;
        std::size_t next_calls = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = function_program(cache, function);
            const auto* code = program ? cache.native_code(*program, t3::Variant::SparseFrames) : nullptr;
            if (!code) code = program ? cache.native_code(*program, t3::Variant::Standard) : nullptr;
            if (!code) continue;
            const auto& ir = code->for_entry(0).ir;
            for (const auto& violation : t3::verify(image, ir)) check(false, "the function's entry: " + violation);
            for (const auto& block : ir.blocks) {
                const auto run = std::ranges::find_if(block.insts, [&](auto id) { return ir.insts[id].op == t3::Op::TextRun; });
                if (run == block.insts.end()) continue;
                // The blocks behind it in which no image block starts.
                std::vector<std::uint32_t> work(block.succs.begin(), block.succs.end());
                std::set<std::uint32_t> seen(work.begin(), work.end());
                while (!work.empty()) {
                    const auto& behind = ir.blocks[work.back()];
                    work.pop_back();
                    if (behind.image_start) continue;
                    for (const auto next : behind.succs) {
                        if (seen.insert(next).second) work.push_back(next);
                    }
                    for (const auto id : behind.insts) {
                        const auto& in = ir.insts[id];
                        if (in.state == t3::none || (in.flags & t3::Checked) == 0) continue;
                        const auto& state = ir.states[in.state];
                        next_calls += state.function == block.origin_function && state.block == block.origin_block &&
                                      state.blocks != *(run + 1);
                    }
                }
            }
        }
        // Without the passes no call's loop leads straight to the next call.
        if (!nvm::tier_check_enabled() && !nvm::tier_shadow_enabled() && t3::passes_enabled()) check(next_calls > 0, "a check of the next call stands behind a loop");
    });
}

// Between two passes, the loop of an inlined call may lead straight to a check
// of the next call of the same function. That check's frame state is of the next
// call: it has another caller, and its count is made from the one after the
// turns. The test puts such a check behind a loop; only V15 is looked at.
NEURA_TEST(tier3, the_verifier_tells_the_calls_beside_a_copy_loop_apart) {
    if (nvm::tier_ceiling() < 2) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "copy-loops.nra"});
    nvm::TierCache cache(image, heap_options());
    for (int again = 0; again < 2; ++again) same_as_tier_0(image, cache, "grown", {"grown", "90"});
    std::size_t examined = 0;
    for (const auto* ir : native_functions(image, cache)) {
        const auto look = std::ranges::find_if(ir->insts, [](const auto& in) {
            return in.op == t3::Op::Lookup && (in.flags & t3::Checked) != 0;
        });
        if (look == ir->insts.end()) continue;
        for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
            const auto& insts = ir->blocks[b].insts;
            const auto run = std::ranges::find_if(insts, [&](auto id) { return ir->insts[id].op == t3::Op::TextRun; });
            if (run == insts.end()) continue;
            const auto count = *(run + 1);
            const auto at_head = std::ranges::find_if(insts, [&](auto id) { return ir->insts[id].state != t3::none; });
            if (at_head == insts.end()) continue;
            const auto head = ir->insts[*at_head].state;
            const auto behind = std::ranges::find_if(ir->blocks[b].succs, [&](auto next) { return !ir->blocks[next].image_start; });
            if (ir->states[head].caller == t3::none || behind == ir->blocks[b].succs.end()) continue;
            // A check in `behind` whose state is the head's but for its count
            // and, for the next call, its caller's block.
            const auto stale = [&](bool next_call, const std::function<std::uint32_t(t3::Function&)>& counted) {
                auto f = *ir;
                auto state = f.states[head];
                if (next_call) {
                    auto caller = f.states[state.caller];
                    caller.block += 1;
                    state.caller = static_cast<std::uint32_t>(f.states.size());
                    f.states.push_back(caller);
                }
                state.blocks = counted(f);
                auto check_next = *look;
                check_next.state = static_cast<std::uint32_t>(f.states.size());
                f.states.push_back(state);
                f.blocks[*behind].insts.insert(f.blocks[*behind].insts.begin(), static_cast<std::uint32_t>(f.insts.size()));
                f.insts.push_back(check_next);
                return std::ranges::any_of(t3::verify(image, f), [](const auto& v) {
                    return v.starts_with("V15") && v.find("from before the turns") != std::string::npos;
                });
            };
            const auto before = [&](t3::Function& f) { return f.insts[count].operands[0]; };
            const auto after = [&](t3::Function&) { return count; };
            const auto added_to = [](std::uint32_t value) {
                return [value](t3::Function& f) {
                    auto add = f.insts[value];
                    add.op = t3::Op::CounterAdd;
                    std::ranges::fill(add.operands, t3::none);
                    add.operands[0] = value;
                    add.imm = 3;
                    f.insts.push_back(add);
                    return static_cast<std::uint32_t>(f.insts.size() - 1);
                };
            };
            check(!stale(false, after), "a check of the same arrival after the turns is accepted");
            check(!stale(true, after), "a check of the next call with the count after the turns is accepted");
            check(!stale(true, added_to(count)), "a check of the next call with more steps is accepted");
            check(stale(false, before), "V15 rejects a check of the arrival before the turns");
            check(stale(false, added_to(count)), "V15 rejects another count for the call of the loop");
            check(stale(true, before), "V15 rejects a check of the next call with the count from before the turns");
            check(stale(true, added_to(ir->insts[count].operands[0])), "V15 rejects a check of the next call that leaves the turns out");
            // Two ways behind the run, one of them with the old count.
            check(stale(true, [&](t3::Function& f) {
                      auto join = f.insts[count];
                      join.op = t3::Op::Phi;
                      std::ranges::fill(join.operands, t3::none);
                      join.extra = static_cast<std::uint32_t>(f.extras.size());
                      join.count = 2;
                      f.extras.insert(f.extras.end(), {count, f.insts[count].operands[0]});
                      f.insts.push_back(join);
                      return static_cast<std::uint32_t>(f.insts.size() - 1);
                  }),
                  "V15 rejects a count joined with the one from before the turns");
            ++examined;
        }
    }
    check(examined > 0, "a copy loop of an inlined call was examined");
}

// Two heaps, one allocated by the heap's own operations and the executor's
// count (what state() does), the other by the fast paths on its published
// records, the same sequence each: the same words after every step, and at
// the collection threshold the fast path is taken exactly while the cells
// fit (live + cells <= next) and changes nothing when they do not.
struct Published {
    nvm::Heap heap;
    std::uint64_t live = 0, next = 0, peak = 0;
    t3::Context context;
    explicit Published(std::uint64_t threshold) : next(threshold) {
        context.handle_table = heap.handle_table();
        context.allocator = heap.native_allocator();
        context.live_cells = &live;
        context.next_collection = &next;
        context.peak_cells = &peak;
        context.max_handles = std::uint64_t{1} << 32;
        context.fast_allocation = nvm::Heap::native_allocation() ? 1 : 0;
    }
    std::vector<std::uint64_t> words() const {
        auto all = heap.snapshot();
        all.insert(all.end(), {live, next, peak});
        return all;
    }
    // The reference: create_object and the executor's count.
    std::uint64_t reference_object(std::uint32_t layout, std::uint64_t fields) {
        const auto h = heap.create_object(layout, static_cast<std::size_t>(fields));
        live += 1 + fields;
        peak = std::max(peak, live);
        return h;
    }
    void reference_append(std::uint64_t handle, std::uint64_t bits) {
        heap.append(heap.find(handle), bits);
        live += 1;
        peak = std::max(peak, live);
    }
    std::uint64_t entry(std::uint64_t handle) const {
        const auto* table = static_cast<const nvm::Heap::HandleTable*>(context.handle_table);
        const auto page = reinterpret_cast<std::uintptr_t>(table->pages[handle >> nvm::Heap::handle_page_bits()]);
        std::uint64_t address = 0;
        std::memcpy(&address, reinterpret_cast<const void*>(page + nvm::Heap::page_entries_offset()), 8);
        std::memcpy(&address, reinterpret_cast<const void*>(address + 8 * (handle & nvm::Heap::handle_page_mask())), 8);
        return address;
    }
};

NEURA_TEST(tier3, the_fast_paths_change_a_heap_word_for_word_as_its_own_operations_do) {
    if (!nvm::Heap::native_allocation()) return;
    Published reference(1'000'000), fast(1'000'000);
    // The first object of each heap through the reference: its page and
    // chunk exist after it.
    reference.reference_object(0, 3);
    fast.reference_object(0, 3);
    const auto list = [](Published& p) {
        return p.heap.create(nvm::Heap::Builder::collection(nvm::EntryKind::List, 7, nvm::ElementWidth::W1));
    };
    const auto ref_list = list(reference);
    const auto fast_list = list(fast);
    check_equal(ref_list, fast_list, "the lists have one handle");
    std::uint64_t made = 0;
    for (std::uint64_t i = 0; i < 700; ++i) {
        const std::uint64_t fields = i % 5 == 0 ? 70 : i % 3;
        const auto layout = static_cast<std::uint32_t>(i % 4);
        std::uint64_t h = 0;
        if (t3::allocate_inline(fast.context, layout, fields, h)) {
            ++made;
        } else {
            h = fast.reference_object(layout, fields);
        }
        check_equal(reference.reference_object(layout, fields), h, "allocation " + std::to_string(i) + " gets the same handle");
        if (i % 9 == 4) {
            // Destroyed: its block goes on the free list the next one takes.
            reference.live -= reference.heap.cells(reference.heap.find(h));
            reference.heap.free(h);
            fast.live -= fast.heap.cells(fast.heap.find(h));
            fast.heap.free(h);
        }
        const auto bits = (i * 37) % 251;
        if (!t3::append_inline(fast.context, fast.entry(fast_list), bits)) fast.reference_append(fast_list, bits);
        reference.reference_append(ref_list, bits);
        check(fast.words() == reference.words(), "the heaps are the same after step " + std::to_string(i));
        check(fast.heap.check().empty(), "the fast heap is consistent after step " + std::to_string(i) + ": " + fast.heap.check());
    }
    check(made > 500, "most allocations took the fast path");
    // The words of an aggregate element, of every count and at every distance
    // from a full list: the reference grows it between the words.
    static nvm::Heap* growing = nullptr;
    growing = &fast.heap;
    fast.context.heap_functions.grow_list = [](t3::Context*, void* entry) -> std::uint64_t {
        growing->grow_list_entry(entry);
        return 0;
    };
    const auto wide_list = [](Published& p) {
        return p.heap.create(nvm::Heap::Builder::collection(nvm::EntryKind::List, 8, nvm::ElementWidth::W8));
    };
    for (std::size_t count = 1; count <= t3::max_append_words; ++count) {
        const auto ref_wide = wide_list(reference);
        const auto fast_wide = wide_list(fast);
        for (std::uint64_t i = 0; i < 60; ++i) {
            std::vector<std::uint64_t> words;
            for (std::size_t k = 0; k < count; ++k) words.push_back(i * 100 + k);
            const auto label = std::to_string(count) + " words, element " + std::to_string(i);
            check(t3::append_words_inline(fast.context, fast.entry(fast_wide), words), label + ": the fast path");
            reference.heap.append_words(reference.heap.find(ref_wide), words);
            reference.live += count;
            reference.peak = std::max(reference.peak, reference.live);
            check(fast.words() == reference.words(), label + ": the heaps are the same");
            check(fast.heap.check().empty(), label + ": " + fast.heap.check());
        }
        // They fit exactly when live + count == next.
        const std::vector<std::uint64_t> words(count, 5);
        const auto next = fast.next;
        const auto before = fast.words();
        fast.next = fast.live + count - 1;
        check(!t3::append_words_inline(fast.context, fast.entry(fast_wide), words), "one cell too few");
        fast.next = next;
        check(fast.words() == before, "a fast path not taken changes nothing");
        fast.next = fast.live + count;
        check(t3::append_words_inline(fast.context, fast.entry(fast_wide), words), "as many cells as words");
        fast.next = next;
        reference.heap.append_words(reference.heap.find(ref_wide), words);
        reference.live += count;
        reference.peak = std::max(reference.peak, reference.live);
        check(fast.words() == reference.words(), "the heaps are the same after an append that just fits");
    }
    fast.context.heap_functions.grow_list = nullptr;
    // At the threshold: 4 cells fit exactly when live + 4 == next.
    fast.next = fast.live + 4;
    reference.next = fast.next;
    std::uint64_t h = 0;
    check(t3::allocate_inline(fast.context, 1, 3, h), "the cells fit when live + cells == next");
    reference.reference_object(1, 3);
    check(fast.words() == reference.words(), "the heaps are the same after the allocation at the threshold");
    const auto before = fast.words();
    check(!t3::allocate_inline(fast.context, 1, 3, h), "they do not one cell past it");
    check(!t3::append_inline(fast.context, fast.entry(fast_list), 1), "nor does an append at the threshold");
    check(fast.words() == before, "a fast path not taken changes nothing");
    fast.next = fast.live + 1;
    reference.next = fast.next;
    if (!t3::append_inline(fast.context, fast.entry(fast_list), 9)) {
        // The list was full: it grows in the reference.
        fast.reference_append(fast_list, 9);
    }
    reference.reference_append(ref_list, 9);
    check(fast.words() == reference.words(), "the heaps are the same after an append at the threshold");
    // A value wider than the storage is the reference's: it widens.
    check(!t3::append_inline(fast.context, fast.entry(fast_list), 300), "a wide value takes the slow path");
}

NEURA_TEST(tier3, utf8_result_preserves_allocation_order_and_leaves_no_changes_on_a_miss) {
    using H = nvm::Heap;
    if (!H::native_allocation()) return;
    H fast, reference;
    const auto same = [&] {
        check(fast.snapshot() == reference.snapshot(), "UTF-8 handles, block positions, free lists and bump ranges");
        check_equal(fast.text_counters().allocations, reference.text_counters().allocations, "text allocations");
        check_equal(fast.text_counters().bytes_copied, reference.text_counters().bytes_copied, "bytes copied");
    };
    const auto miss = [&](std::string_view bytes) {
        check(!fast.try_fast_utf8_result(1, 2, bytes, true), "UTF-8 pair needs the ordinary path");
        same();
    };
    const auto hit = [&](std::string_view bytes, bool valid) {
        const auto text = reference.create_text(nvm::EntryKind::Text, 2, bytes);
        const auto result = reference.create_object(1, 2);
        reference.set_field(reference.find(result), 0, valid);
        reference.set_field(reference.find(result), 1, text);
        check_equal(fast.try_fast_utf8_result(1, 2, bytes, valid), result, "UTF-8 result handle");
        same();
    };
    const auto object = [&] {
        check_equal(fast.create_object(1, 2), reference.create_object(1, 2), "two-field object handle");
    };
    const auto release = [&](std::uint64_t handle) {
        fast.free(handle);
        reference.free(handle);
    };

    object();
    miss("x"); // The text class is empty. Do not consume a result block.
    // A text of 17 to 24 bytes shares the 48-byte result class.
    constexpr std::string_view shared = "abcdefghijklmnopqrst";
    hit(shared, true);
    const auto c = H::allocator_class_of(H::object_block_bytes(2));
    const auto size = H::allocator_class_size(c);
    const auto* pool = fast.native_allocator();
    while (static_cast<std::size_t>(pool->end[c] - pool->next[c]) >= 2 * size) object();
    const auto last = fast.last_handle();
    miss(shared); // Only one full block remains in the bump range.
    release(last);
    hit(shared, true); // One free block and the last bump block.
    release(last - 1);
    miss(shared); // Only one free block.
    release(last - 2);
    hit(shared, true); // Two free blocks.

    for (auto* heap : {&fast, &reference}) heap->create_text(nvm::EntryKind::Text, 2, {});
    miss(""); // The text fits but the result does not.
    release(last - 3);
    hit("", false);
}

// A byte list, alone and as the value of an outcome, is made with the blocks
// and handles that the reference makes it with, or not at all: over every
// state that lists of all short lengths and frees between them leave.
NEURA_TEST(tier3, byte_lists_and_their_outcomes_leave_the_heap_the_reference_leaves_or_leave_it_alone) {
    using H = nvm::Heap;
    if (!H::native_allocation()) return;
    for (const bool outcome : {false, true}) {
        H fast, reference;
        std::string bytes;
        std::uint64_t random = 1;
        std::size_t hits = 0;
        std::size_t misses = 0;
        for (std::uint64_t round = 0; round < 3'000; ++round) {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            bytes.assign(random % 97, static_cast<char>(round));
            const auto status = round % 3;
            const auto make = [&](H& heap) {
                const auto list = heap.create_byte_collection(nvm::EntryKind::List, 2, bytes);
                if (!outcome) return list;
                const auto result = heap.create_object(1, 3);
                heap.set_field(heap.find(result), 0, status);
                heap.set_field(heap.find(result), 1, round);
                heap.set_field(heap.find(result), 2, list);
                return result;
            };
            const auto label = std::string(outcome ? "outcome " : "list ") + std::to_string(round) + " of " + std::to_string(bytes.size()) + " bytes";
            auto handle = outcome ? fast.try_fast_byte_list_outcome(1, 2, bytes, status, round) : fast.try_fast_create_byte_list(2, bytes);
            ++(handle != 0 ? hits : misses);
            if (handle == 0) {
                check(fast.snapshot() == reference.snapshot(), label + ": a miss changes nothing");
                handle = make(fast);
            }
            check_equal(handle, make(reference), label + ": handle");
            check(fast.snapshot() == reference.snapshot(), label + ": the heaps are the same");
            const auto list = outcome ? fast.field(fast.find(handle), 2) : handle;
            check_equal(fast.elements(fast.find(list)).length, bytes.size(), label + ": length");
            // Short runs of frees, so that blocks come from free lists too.
            if (round % 64 < 3) {
                for (auto back = round % 5; back < 40 && back + 1 < handle; back += 3) {
                    if (!fast.find(handle - back - 1)) continue;
                    fast.free(handle - back - 1);
                    reference.free(handle - back - 1);
                }
            }
        }
        check(hits > 2'000 && misses > 5, "both ways were taken: " + std::to_string(hits) + " and " + std::to_string(misses));
        check(fast.check().empty(), fast.check());
    }
    // A list whose bytes take a block of the object's class, with one, two and
    // three such blocks at hand.
    H fast, reference;
    check_equal(fast.create_byte_collection(nvm::EntryKind::List, 2, ""), reference.create_byte_collection(nvm::EntryKind::List, 2, ""),
                "a first list, so that blocks of its class are at hand");
    const auto size = H::object_block_bytes(3);
    const auto c = H::allocator_class_of(size);
    const auto object = [&] { check_equal(fast.create_object(1, 3), reference.create_object(1, 3), "three-field object handle"); };
    const auto* pool = fast.native_allocator();
    const auto left = [&] { return static_cast<std::size_t>(pool->end[c] - pool->next[c]) / H::allocator_class_size(c); };
    const std::string bytes(size, 'x');
    for (std::size_t blocks = 1; blocks <= 3; ++blocks) {
        do object();
        while (left() != blocks);
        const auto before = fast.last_handle();
        const auto handle = fast.try_fast_byte_list_outcome(1, 2, bytes, 0, 0);
        check_equal(handle != 0, blocks >= 2, "an outcome with " + std::to_string(blocks) + " blocks of its class");
        if (handle == 0) {
            check(fast.last_handle() == before && fast.snapshot() == reference.snapshot(), "a miss changes nothing");
            continue;
        }
        const auto list = reference.create_byte_collection(nvm::EntryKind::List, 2, bytes);
        check_equal(handle, reference.create_object(1, 3), "outcome handle");
        reference.set_field(reference.find(handle), 0, 0);
        reference.set_field(reference.find(handle), 1, 0);
        reference.set_field(reference.find(handle), 2, list);
        check(fast.snapshot() == reference.snapshot(), "the heaps are the same after an outcome of one class");
    }
}

// A list that is full grows inside native code, in inlined code too: the
// capacity check runs again after Heap::grow, no frame is materialized and
// the activation is not left, so no append is a slow one while the cells
// fit. The run, its steps and its peak heap cells are tier 0's (the heap
// words, capacities included, are compared by the allocation test above); a collection still takes the generic
// slow path.
NEURA_TEST(tier3, a_full_list_grows_in_native_code_without_leaving_it_and_the_heap_is_tier_0s) {
    const auto image = heap_image(environment);
    for (const auto& arguments : {std::vector<std::string>{"append", "100"}, std::vector<std::string>{"inlined", "40"}}) {
        in_each_mode([&] {
            const auto label = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code " : "IR interpreter ") +
                               arguments[0];
            auto options = heap_options();
            options.native_after = 7;
            nvm::TierCache cache(image, options);
            const auto unprofiled = [](nvm::RunLimits& limits) { limits.profile = false; };
            const auto reference = same_as_tier_0(image, cache, label, arguments, unprofiled);
            const auto stats = cache.statistics();
            // NEURA_TIER_EAGER makes programs native before their callees', so nothing is inlined then.
            if (arguments[0] == "inlined" && !nvm::tier_eager()) check(stats.native_inlined > 0, label + ": calls were inlined");
            if (nvm::Heap::native_allocation()) {
                check(stats.native.fast_appends > 0, label + ": appends ran inline");
                // The first value wider than a list's storage widens it, which is
                // the generic append's (at most one per list here); growths, a dozen
                // each before, no longer are.
                check(stats.native.slow_appends <= 2, label + ": no append left native code to grow a list (slow appends " +
                                                          std::to_string(stats.native.slow_appends) + ")");
            }
            // With cells so few that collections come, the generic path still runs and agrees.
            for (const std::uint64_t cells : {reference.result.peak_heap_cells / 2 + 1, reference.result.peak_heap_cells + 1}) {
                same_as_tier_0(image, cache, label + " at heap-cell limit " + std::to_string(cells), arguments,
                               [&](nvm::RunLimits& limits) {
                                   limits.profile = false;
                                   limits.max_heap_cells = cells;
                               });
            }
        });
    }
}

// --- Allocations and appends inside inlined code (design 3.6) ----------------------------

// `inlined` calls push (an append) and fresh (an allocation) in a loop; both
// are inlined, so their slow paths run inside inlined code: they materialize
// the callee's frame, run the helper, and leave at its resume block. Without
// --profile (whose variant inlines nothing), at every heap-cell limit (a
// collection or HeapLimit in the helper, the trap's callers those of tier 0)
// and at every step limit.
NEURA_TEST(tier3, slow_paths_inside_inlined_code_materialize_the_frames_and_match_tier_0) {
    // NEURA_TIER_EAGER=1 turns programs native at their first checkpoint,
    // before the callees' programs exist: nothing is inlined then.
    if (nvm::tier_eager()) return;
    const auto image = heap_image(environment);
    const std::vector<std::string> arguments{"inlined", "40"};
    in_each_mode([&] {
        const auto label = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        // Native at the seventh checkpoint arrival: the callees' programs
        // exist by then, so the caller's inlines them.
        auto options = heap_options();
        options.native_after = 7;
        nvm::TierCache cache(image, options);
        const auto unprofiled = [](nvm::RunLimits& limits) { limits.profile = false; };
        const auto reference = same_as_tier_0(image, cache, label + " inlined", arguments, unprofiled);
        for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 2; ++cells) {
            same_as_tier_0(image, cache, label + " inlined at heap-cell limit " + std::to_string(cells), arguments,
                           [&](nvm::RunLimits& limits) {
                               limits.profile = false;
                               limits.max_heap_cells = cells;
                           });
        }
        for (std::uint64_t steps = 1; steps <= reference.result.steps + 1; steps += 7) {
            same_as_tier_0(image, cache, label + " inlined at step limit " + std::to_string(steps), arguments,
                           [&](nvm::RunLimits& limits) {
                               limits.profile = false;
                               limits.max_steps = steps;
                           });
        }
        const auto stats = cache.statistics();
        check(stats.native_inlined > 0, label + ": calls were inlined");
        check(stats.native.state_traps == 0 && stats.native.references == 0,
              label + ": no heap check of the inlined code fails (each tests what its callee tested)");
        check(stats.native.slow_allocations > 0 && stats.native.slow_appends > 0, label + ": slow paths ran");
        // An allocation and an append whose state has an inlined level.
        bool inside = false;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& block : ir->blocks) {
                for (const auto id : block.insts) {
                    const auto& in = ir->insts[id];
                    if ((in.op == t3::Op::AllocObject || in.op == t3::Op::Append) && ir->states[in.state].caller != t3::none) {
                        inside = true;
                    }
                }
            }
        }
        check(inside, label + ": a fast path sits inside inlined code");
    });
}

// The value a phi carries is the one that cuts it off from every value that is
// no phi, found here by leaving out each value in turn. It does not depend on
// the numbers of the phis, which are in random order against their operands.
NEURA_TEST(tier3, a_phi_carries_the_one_value_all_its_ways_in_pass_through) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    const auto below = [&](std::uint32_t limit) {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        return static_cast<std::uint32_t>((state >> 20U) % limit);
    };
    std::size_t through_phis = 0;
    std::size_t merges = 0;
    std::size_t closed = 0;
    for (std::uint32_t round = 0; round < 20000; ++round) {
        const auto values = 1 + below(3);
        const auto count = values + 1 + below(9);
        t3::Function f;
        f.insts.resize(count);
        f.blocks.resize(1);
        // Values that are no phi take places among the phis.
        std::vector<bool> plain(count);
        for (std::uint32_t left = values; left != 0;) {
            const auto id = below(count);
            if (plain[id]) continue;
            plain[id] = true;
            --left;
        }
        for (std::uint32_t id = 0; id < count; ++id) {
            f.blocks[0].insts.push_back(id);
            auto& in = f.insts[id];
            in.op = plain[id] ? t3::Op::EntryLoad : t3::Op::Phi;
            if (plain[id]) continue;
            in.extra = static_cast<std::uint32_t>(f.extras.size());
            in.count = 1 + below(3);
            for (std::uint32_t i = 0; i < in.count; ++i) f.extras.push_back(below(count));
        }
        // The values that some value which is no phi reaches without `out`.
        const auto reached = [&](std::uint32_t out) {
            auto result = plain;
            if (out < count) result[out] = false;
            for (bool changed = true; changed;) {
                changed = false;
                for (std::uint32_t id = 0; id < count; ++id) {
                    if (result[id] || id == out || plain[id]) continue;
                    for (std::uint32_t i = 0; i < f.insts[id].count; ++i) {
                        if (!result[f.extras[f.insts[id].extra + i]]) continue;
                        result[id] = changed = true;
                        break;
                    }
                }
            }
            return result;
        };
        std::vector<std::vector<bool>> without;
        for (std::uint32_t out = 0; out <= count; ++out) without.push_back(reached(out));
        const auto cuts = [&](std::uint32_t out, std::uint32_t id) {
            return out != id && without[count][id] && !without[out][id];
        };
        const auto carried = t3::detail::carried_values(f);
        check(carried.size() == count, "every value has an answer");
        for (std::uint32_t id = 0; id < count; ++id) {
            auto expected = id;
            for (std::uint32_t out = 0; out < count; ++out) {
                if (!cuts(out, id)) continue;
                bool first = true;
                for (std::uint32_t other = 0; other < count; ++other) first = first && !cuts(other, out);
                if (first) expected = out;
            }
            check(carried[id] == expected, "round " + std::to_string(round) + ": value " + std::to_string(id) +
                                               " carries " + std::to_string(expected) + ", not " +
                                               std::to_string(carried[id]));
            if (plain[id]) continue;
            if (expected != id && !plain[expected]) ++through_phis;
            if (expected == id) ++(without[count][id] ? merges : closed);
        }
    }
    check(through_phis > 1000 && merges > 1000 && closed > 1000, "the graphs have phis of every kind");
}

// A caller's list that goes round an inlined callee's loops, and through the
// block where two of them join, is one value under several phis. The frames
// name one of them, which holds the list for all (rule V7); without any, or
// with another reference in the ring, the verifier refuses the graph.
NEURA_TEST(tier3, a_list_that_goes_round_the_loops_of_an_inlined_callee_is_held_by_its_caller) {
    if (nvm::tier_eager()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "carried.nra"});
    in_each_mode([&] {
        const auto label = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        auto options = heap_options();
        options.native_after = 7;
        nvm::TierCache cache(image, options);
        const auto unprofiled = [](nvm::RunLimits& limits) { limits.profile = false; };
        const auto reference = same_as_tier_0(image, cache, label + " carried", {}, unprofiled);
        for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 2; cells += 3) {
            same_as_tier_0(image, cache, label + " carried at heap-cell limit " + std::to_string(cells), {},
                           [&](nvm::RunLimits& limits) {
                               limits.profile = false;
                               limits.max_heap_cells = cells;
                           });
        }
        for (std::uint64_t steps = 1; steps <= reference.result.steps + 1; steps += 1 + steps / 40) {
            same_as_tier_0(image, cache, label + " carried at step limit " + std::to_string(steps), {},
                           [&](nvm::RunLimits& limits) {
                               limits.profile = false;
                               limits.max_steps = steps;
                           });
        }
        const auto stats = cache.statistics();
        check(stats.native_inlined > 0, label + ": the loops were inlined");
        check(!stats.native_inline_refusals.contains("verification"), label + ": the verifier takes the graph");
    });
    if (!machine_code_runs()) return;

    // The graph before the passes, which remove such phis.
    auto options = heap_options();
    options.native_after = 7;
    options.native_passes = false;
    nvm::TierCache cache(image, options);
    auto limits = heap_limits(2, &cache);
    limits.profile = false;
    run_captured(image, limits, std::nullopt, {});
    const auto refused = [&](const t3::Function& ir) {
        const auto reported = t3::verify(image, ir);
        return std::any_of(reported.begin(), reported.end(), [](const std::string& v) { return v.starts_with("V7"); });
    };
    std::size_t unheld = 0;
    std::size_t mixed = 0;
    for (const auto* ir : native_functions(image, cache)) {
        const auto is_ref_phi = [&](std::uint32_t id) {
            return ir->insts[id].op == t3::Op::Phi && ir->insts[id].type.type == t3::Type::Ref;
        };
        check(t3::verify(image, *ir).empty(), "the graph is well formed");
        for (const auto& block : ir->blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir->insts[id];
                if (in.op != t3::Op::Append || ir->states[in.state].caller == t3::none) continue;
                auto broken = *ir;
                for (auto s = in.state; s != t3::none; s = broken.states[s].caller) {
                    for (auto& slot : broken.states[s].slots) {
                        if (slot.kind == t3::StateSlot::Kind::Value && slot.value < ir->insts.size() &&
                            ir->insts[slot.value].type.type == t3::Type::Ref) {
                            slot = {};
                        }
                    }
                }
                check(refused(broken), "an append with no frame that names a reference is refused");
                ++unheld;
            }
            // Another list for one of the ways into a phi of the ring: the
            // phi is a value of its own then, which no frame names.
            for (const auto id : block.insts) {
                if (!is_ref_phi(id) || ir->insts[id].count < 2) continue;
                for (std::uint32_t other = 0; other < ir->insts.size(); ++other) {
                    if (ir->insts[other].op != t3::Op::EntryLoad || ir->insts[other].type.type != t3::Type::Ref) continue;
                    auto broken = *ir;
                    broken.extras[ir->insts[id].extra + ir->insts[id].count - 1] = other;
                    if (refused(broken)) ++mixed;
                    break;
                }
            }
        }
    }
    check(unheld > 0, "an append sits inside inlined code");
    check(mixed > 0, "a phi that takes a second list is refused");
}

// The lowering's spill homes (design 8.3) read the physical level of a
// state, which a helper's materialization writes as a write-back would: a
// value homed in a slot of the physical frame and live across the slow path
// of an append or allocation inside inlined code is one that level names.
NEURA_TEST(tier3, a_value_homed_in_the_physical_frame_is_named_by_an_inlined_slow_path) {
    // NEURA_TIER_EAGER=1 turns programs native at their first checkpoint,
    // before the callees' programs exist: nothing is inlined then.
    if (nvm::tier_eager()) return;
    if (!jit::native::supported()) return;
    const auto image = heap_image(environment);
    auto options = heap_options();
    options.native_after = 7;
    nvm::TierCache cache(image, options);
    auto limits = heap_limits(2, &cache);
    limits.profile = false;
    run_captured(image, limits, std::nullopt, {"inlined", "40"});
    std::size_t examined = 0;
    std::size_t homed = 0;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& unit : jit::native::entry_units(*ir)) {
            const auto lowered = jit::native::lower(*ir, unit);
            for (const auto& block : lowered.function.blocks) {
                for (const auto& inst : block.insts) {
                    const auto& step = lowered.steps[inst.opcode];
                    if (!step.inlined) continue;
                    ++examined;
                    const auto physical = [&] {
                        auto s = step.state;
                        while (ir->states[s].caller != t3::none) s = ir->states[s].caller;
                        return s;
                    }();
                    // The SSA values each state use (one virtual register) stands for.
                    std::map<std::uint32_t, std::vector<std::uint32_t>> values_of;
                    for (const auto& [use, value] : step.state_values) values_of[use].push_back(value);
                    for (const auto& [use, values] : values_of) {
                        const auto vreg = inst.state_uses.at(use).vreg.id;
                        const auto home = lowered.function.spill_home.at(vreg);
                        if (home < 0) continue;
                        // The physical level names this register's value for its home.
                        const auto& slot = ir->states[physical].slots.at(static_cast<std::size_t>(home));
                        bool named = slot.kind == t3::StateSlot::Kind::Value &&
                                     std::find(values.begin(), values.end(), static_cast<std::uint32_t>(slot.value)) != values.end();
                        for (const auto value : values) {
                            const auto& source = ir->insts.at(value);
                            named = named || (slot.kind == t3::StateSlot::Kind::Unchanged && source.op == t3::Op::EntryLoad &&
                                              source.imm == static_cast<std::uint64_t>(home));
                        }
                        check(named, "a homed value at an inlined slow path is the physical frame's");
                        ++homed;
                    }
                }
            }
        }
    }
    check(examined > 0, "slow paths inside inlined code were lowered");
    check(homed > 0, "a value homed in a physical slot is live across one");
}

// The slow path of an append or allocation outside inlined code writes the
// frame back from its state and goes on in machine code, so a value in a
// frame slot there (its spill home) must be the value the state gives that
// slot: otherwise the write-back overwrites it, and the code after reads
// the state's value instead. tests/backend/tier3/spill.nra keeps a copy of
// a reassigned variable in memory across an append. Its runs match tier 0
// at every heap-cell limit, and in the code of every unit each frame slot
// an append or allocation reads is one its write-back leaves as it is.
NEURA_TEST(tier3, a_value_spilled_to_a_frame_slot_survives_the_write_back_of_a_slow_path) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "spill.nra"});
    const std::vector<std::string> arguments{"30"};
    in_each_mode([&] {
        const auto label = std::string(heap_mode == nvm::TierOptions::Tier3::Native ? "machine code" : "IR interpreter");
        nvm::TierCache cache(image, heap_options());
        const auto unprofiled = [](nvm::RunLimits& limits) { limits.profile = false; };
        const auto reference = same_as_tier_0(image, cache, label + " spill", arguments, unprofiled);
        for (std::uint64_t cells = 1; cells <= reference.result.peak_heap_cells + 2; ++cells) {
            same_as_tier_0(image, cache, label + " spill at heap-cell limit " + std::to_string(cells), arguments,
                           [&](nvm::RunLimits& limits) {
                               limits.profile = false;
                               limits.max_heap_cells = cells;
                           });
        }
        const auto stats = cache.statistics();
        check(stats.native.entered > 0, label + ": native programs were entered");
        check(stats.native.slow_appends > 0, label + ": slow paths of appends ran");
        if (heap_mode != nvm::TierOptions::Tier3::Native || !machine_code_runs()) return;
        std::size_t in_frame = 0;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& unit : jit::native::entry_units(*ir)) {
                const auto lowered = jit::native::lower(*ir, unit);
                const auto allocation = jit::mir::allocate(lowered.function);
                for (std::size_t b = 0; b < lowered.function.blocks.size(); ++b) {
                    const auto& block = lowered.function.blocks[b];
                    for (std::size_t j = 0; j < block.insts.size(); ++j) {
                        const auto& step = lowered.steps[block.insts[j].opcode];
                        if ((step.kind != jit::native::Kind::Append && step.kind != jit::native::Kind::AllocObject) ||
                            step.inlined) {
                            continue;
                        }
                        const auto& uses = allocation.blocks[b].insts[j].uses;
                        // The location the write-back reads each slot's value from.
                        std::map<std::uint32_t, jit::mir::Location> written;
                        auto u = (step.kind == jit::native::Kind::Append ? 2U : 0U) + step.arguments;
                        const auto& state = ir->states[step.state];
                        for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                            const auto& slot = state.slots[r];
                            if (slot.kind == t3::StateSlot::Kind::Const) {
                                written[r] = {};
                                continue;
                            }
                            if (slot.kind != t3::StateSlot::Kind::Value) continue;
                            const bool known = std::any_of(step.state_constants.begin(), step.state_constants.end(),
                                                           [&](const auto& c) { return c.first == slot.value; });
                            written[r] = known ? jit::mir::Location{} : uses.at(u++);
                        }
                        for (const auto& location : uses) {
                            if (location.kind != jit::mir::LocKind::FrameSlot) continue;
                            ++in_frame;
                            const auto it = written.find(location.index);
                            check(it == written.end() || it->second == location,
                                  label + ": a value in frame slot " + std::to_string(location.index) +
                                      " at a slow path is the one its write-back writes there");
                        }
                    }
                }
            }
        }
        check(in_frame > 0, label + ": an append or allocation reads a value from a frame slot");
    });
}

// --- The checkable variant ----------------------------------------------------------------

NEURA_TEST(tier3, the_checkable_variant_writes_through_state_calls) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "objects", {"objects", "6"});
    std::size_t built = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto* program = function_program(cache, function);
        if (!program) continue;
        const auto standard = t3::build(image, *program, true, t3::Variant::Standard);
        const auto checkable = t3::build(image, *program, true, t3::Variant::Checkable);
        if (!standard.program || !checkable.program) continue;
        ++built;
        const auto& s = standard.program->ir;
        const auto& c = checkable.program->ir;
        check_equal(count_ops(c, t3::Op::StoreField) + count_ops(c, t3::Op::StoreElement) + count_ops(c, t3::Op::StoreGlobal) +
                        count_ops(c, t3::Op::Widen) + count_ops(c, t3::Op::AllocObject) + count_ops(c, t3::Op::Append),
                    std::size_t{0}, "the checkable variant writes nothing inline");
        check_equal(count_ops(c, t3::Op::LoadField), count_ops(s, t3::Op::LoadField), "its reads are inline");
    }
    check(built > 0, "programs were built in both variants");
}

// The journal is a deletion log: inserting an object or a list element
// needs no barrier, but an ordinary native store could erase a live edge.
NEURA_TEST(tier3, the_journal_variant_inlines_insertions_but_not_overwrites) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "objects", {"objects", "6"});
    const auto overwrites = [](const t3::Function& f) {
        return count_ops(f, t3::Op::StoreField) + count_ops(f, t3::Op::StoreElement) +
               count_ops(f, t3::Op::StoreGlobal) + count_ops(f, t3::Op::Widen);
    };
    std::size_t allocations = 0, appends = 0, stores = 0;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto* program = function_program(cache, function);
        if (!program) continue;
        const auto standard = t3::build(image, *program, true, t3::Variant::Standard);
        if (!standard.program) continue;
        const auto journal = t3::build(image, *program, true, t3::Variant::Journal);
        check(journal.program && journal.program->ir.variant == t3::Variant::Journal, "built a distinct journal variant");
        const auto& ordinary = standard.program->ir;
        const auto& logged = journal.program->ir;
        check_equal(overwrites(logged), std::size_t{0}, "no inline overwrites in journal mode");
        check_equal(count_ops(logged, t3::Op::StateCall), count_ops(ordinary, t3::Op::StateCall) + overwrites(ordinary),
                    "each overwrite becomes a typed state call");
        for (const auto op : {t3::Op::AllocObject, t3::Op::Append}) {
            check_equal(count_ops(logged, op), count_ops(ordinary, op), "insertion-only fast paths stay inline");
        }
        allocations += count_ops(logged, t3::Op::AllocObject);
        appends += count_ops(logged, t3::Op::Append);
        stores += overwrites(ordinary);
        if (overwrites(ordinary) == 0) continue;
        auto mislabeled = ordinary;
        mislabeled.variant = t3::Variant::Journal;
        const auto violations = t3::verify(image, mislabeled);
        check(std::ranges::any_of(violations, [](const auto& v) { return v.starts_with("V2:"); }),
              "the verifier rejects unchecked stores in a journal program");
    }
    check(allocations && appends && stores, "the image exercised all three paths");
}

// A cache may serve ordinary and journaled runs of the same image. Neither
// a cache hit nor cloning a callee may introduce an unlogged field store.
NEURA_TEST(tier3, journal_callees_keep_typed_stores_in_a_shared_cache) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "wide", {"wide", "30"});
    same_as_tier_0(image, cache, "inlined", {"inlined", "40"});
    bool saw_store = false;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto* program = function_program(cache, function);
        if (!program) continue;
        const auto* ordinary = cache.compile_native(*program, t3::Variant::Standard);
        if (!ordinary) continue;
        const auto* journal = cache.compile_native(*program, t3::Variant::Journal);
        check(journal && journal != ordinary && journal->ir.variant == t3::Variant::Journal,
              "a journal lookup never returns an ordinary program");
        check(cache.native_code(*program, t3::Variant::Standard) == ordinary, "the ordinary program is still cached");
        const auto& ir = journal->generic(image).ir;
        check(t3::verify(image, ir).empty(), "the optimized journal graph verifies");
        for (const auto& block : ir.blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir.insts[id];
                if (in.op == t3::Op::StateCall && in.aux != t3::none && ir.exits[in.aux]->operation == nvr::StateOp::WriteField &&
                    ir.states[in.state].caller != t3::none) saw_store = true;
            }
        }
    }
    check(saw_store, "a cloned field write reached the typed helper");
}

// The owner marks copied rows dirty on inline field stores and appends.
// Raw element overwrites invalidate all copied sequence rows.
NEURA_TEST(tier3, concurrent_stores_keep_their_policy_in_a_shared_cache) {
    const auto image = heap_image(environment);
    for (bool concurrent : {false, true}) {
        auto limits = heap_limits(0);
        limits.gc = concurrent ? nvm::GCMode::Concurrent : nvm::GCMode::Serial;
        nvm::Execution execution(image, std::vector<std::string>{}, limits);
        t3::Program mismatch;
        mismatch.ir.variant = concurrent ? t3::Variant::Standard : t3::Variant::ConcurrentSparse;
        bool refused = false;
        try {
            execution.tier3_run(mismatch, 0);
        } catch (const std::invalid_argument&) { refused = true; }
        check(refused && execution.tier3_frames().empty(), "mismatched write policy rejected before startup");
    }
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (const auto& arguments : std::vector<std::vector<std::string>>{
                 {"objects", "350"}, {"append", "400"}, {"wide", "30"}, {"globals", "20"}, {"inlined", "400"}}) {
            const auto reference = same_as_tier_0(image, cache, arguments[0], arguments);
            auto limits = heap_limits(2, &cache);
            limits.gc = nvm::GCMode::Concurrent;
            check_same_capture(run_captured(image, limits, std::nullopt, arguments), reference, arguments[0]);
        }
        std::map<t3::Op, std::size_t> counts;
        bool rejected = false;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = function_program(cache, function);
            if (!program) continue;
            const auto* ordinary = cache.native_code(*program, t3::Variant::Standard);
            if (!ordinary) ordinary = cache.native_code(*program, t3::Variant::SparseFrames);
            const auto* active = cache.native_code(*program, t3::Variant::Concurrent);
            if (!active) active = cache.native_code(*program, t3::Variant::ConcurrentSparse);
            if (!active) continue;
            check(active != ordinary && t3::concurrent_variant(active->ir.variant), "isolated concurrent cache entry");
            const auto& written = active->generic(image).ir;
            check(t3::verify(image, written).empty(), "optimized concurrent IR verifies");
            for (const auto op : {t3::Op::StoreField, t3::Op::StoreGlobal, t3::Op::StoreElement,
                                  t3::Op::AllocObject, t3::Op::Append})
                counts[op] += count_ops(written, op);
            if (count_ops(written, t3::Op::StoreElement)) {
                auto invalid = written;
                invalid.variant = t3::Variant::Journal;
                const auto failures = t3::verify(image, invalid);
                rejected = std::ranges::any_of(failures, [](const auto& v) { return v.starts_with("V2:"); });
                check(rejected, "verifier rejects concurrent stores in journal mode");
            }
        }
        check(rejected, "the concurrent variant performed an element store");
        for (const auto& [op, count] : counts)
            check(count > 0, "concurrent variant inlined heap op " + std::to_string(static_cast<int>(op)));
        if (heap_mode == nvm::TierOptions::Tier3::Native && machine_code_runs()) {
            std::string reasons;
            for (const auto& [reason, count] : cache.statistics().native_rejections) reasons += " [" + reason + "]";
            check(reasons.empty(), "concurrent code emitted without fallback:" + reasons);
        }
    });
}

// --- Fleets ---------------------------------------------------------------------------------

// Members of a fleet share the cell count (no inline allocation then); each
// member's run is the serial tier-0 run.
void a_fleet_of_heap_runs_matches_serial_tier_0_runs(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    const std::vector<std::vector<std::string>> members{{"objects", "20"}, {"append", "25"}, {"wide", "9"}, {"destroyed", "6"}};
    std::vector<Captured> reference;
    for (const auto& arguments : members) reference.push_back(run_captured(image, heap_limits(0), std::nullopt, arguments));
    nvm::Fleet fleet(image, {heap_limits(2, &cache), nullptr, 3});
    for (const auto& arguments : members) fleet.add(image.entry, arguments);
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    const auto bindings = nvm::bind(image, registry);
    std::size_t finished = 0;
    std::string expected_output;
    nvm::run_fleet(fleet, bindings, [&](std::size_t member, const nvm::RunResult& actual) {
        check_same_run(actual, reference[member].result, "fleet member " + std::to_string(member));
        expected_output += reference[member].output;
        ++finished;
    });
    check_equal(finished, members.size(), "every member finished");
    check_equal(console.output(), expected_output, "fleet output");
    check(cache.statistics().native.entered > 0, "fleet members ran native programs");
}

NEURA_TEST(tier3, a_fleet_of_heap_runs_matches_serial_tier_0_runs) {
    in_each_mode([&] { a_fleet_of_heap_runs_matches_serial_tier_0_runs(environment); });
}

// --- Passes over heap operations ------------------------------------------------------------

// poke(item, by): item.b = item.b + by; return item.a + item.b. The read of
// b after the write is a read of its own: the write may alias it.
void value_numbering_keeps_a_field_read_after_a_write_of_the_field(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "wide", {"wide", "30"});
    // poke's (or a program that inlines it) reads of b, one before its write
    // and one after: both stay.
    bool found = false;
    for (const auto* ir : native_functions(image, cache)) {
        std::map<std::uint64_t, std::pair<std::size_t, std::size_t>> by_field;  // stores, reads
        for (const auto& block : ir->blocks) {
            for (const auto id : block.insts) {
                const auto& in = ir->insts[id];
                if (in.op == t3::Op::StoreField) ++by_field[in.imm].first;
                if (in.op == t3::Op::LoadField) ++by_field[in.imm].second;
            }
        }
        for (const auto& [field, counts] : by_field) {
            if (counts.first >= 1 && counts.second >= 2) found = true;
        }
    }
    check(found, "a field read before and after a write of it stays two reads");
}

NEURA_TEST(tier3, value_numbering_keeps_a_field_read_after_a_write_of_the_field) {
    in_each_mode([&] { value_numbering_keeps_a_field_read_after_a_write_of_the_field(environment); });
}

// The lookup, kind and initialized checks of a field read in a loop over an
// invariant entry leave the loop; a bounds check under `i < list.length`
// goes; the statistics count them.
void heap_checks_are_numbered_removed_and_hoisted(const Environment& environment) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : heap_cases) same_as_tier_0(image, cache, "case " + arguments[0], arguments);
    std::map<std::string, std::uint64_t> totals;
    for (const auto* ir : native_functions(image, cache)) {
        for (const auto& [name, count] : ir->pass_counts) totals[name] += count;
    }
    for (const auto* name : {"gvn.lookup", "gvn.kind", "gvn.nil", "gvn.init", "elim.bounds", "licm.lookup", "licm.kind", "licm.read"}) {
        check(totals[name] > 0, std::string("the passes did ") + name);
    }
    const auto stats = cache.statistics();
    std::uint64_t removed = 0;
    for (const auto& [kind, count] : stats.native_heap_checks) removed += count;
    check(removed > 0, "the statistics count the heap checks the passes removed");
    const auto text = nvm::describe(stats);
    check(text.find("tier: native heap:") != std::string::npos, "the statistics have a heap line: " + text);
}

NEURA_TEST(tier3, heap_checks_are_numbered_removed_and_hoisted) {
    in_each_mode([&] { heap_checks_are_numbered_removed_and_hoisted(environment); });
}

NEURA_TEST(tier3, a_conditional_append_can_skip_a_missing_destination_or_trap_at_the_original_use) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "conditional-append.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        // Let the caller see the method after its program settles.
        same_as_tier_0(image, cache, "first conditional append", {});
        native_functions(image, cache);  // forms the method's program
        const auto ready = same_as_tier_0(image, cache, "conditional append", {});
        check_equal(ready.output, std::string("31200\n400\n"), "the appends reached the destination");
        bool guarded = false;
        for (const auto* ir : native_functions(image, cache)) {
            if (count_ops(*ir, t3::Op::Append) == 0) continue;
            for (const auto& block : ir->blocks) {
                if (!block.preheader) continue;
                for (const auto id : block.insts) {
                    const auto& in = ir->insts[id];
                    guarded |= in.op == t3::Op::Lookup && in.state < ir->states.size() &&
                               ir->states[in.state].loop_preflight;
                }
            }
        }
        if (!nvm::tier_eager()) check(guarded, "checked the destination before the loop");
        const auto replaced = same_as_tier_0(image, cache, "replace destination field", {"replace"});
        check_equal(replaced.output, std::string("31200\n400\n404\n6\n"), "a store changes which list receives an append");
        const auto skipped = same_as_tier_0(image, cache, "skipped nil destination", {"skip"});
        check_equal(skipped.output, std::string("31200\n400\n780\n"), "the skipped append succeeds");
        const auto trap = same_as_tier_0(image, cache, "late nil destination", {"late"});
        check(!trap.result.completed, "nil at a taken append fails");
        check_equal(trap.output, skipped.output, "the earlier output survives the trap");
        for (std::uint64_t limit = 48; limit <= ready.result.peak_heap_cells + 5; limit += 17) {
            same_as_tier_0(image, cache, "growing the list at " + std::to_string(limit), {},
                           [&](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
        }
        for (std::uint64_t steps = 1; steps <= trap.result.steps + 1; steps += 1 + steps / 48) {
            same_as_tier_0(image, cache, "late append step " + std::to_string(steps), {"late"},
                           [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
    });
}

NEURA_TEST(tier3, a_list_field_stays_live_across_an_inlined_append_until_the_activation_ends) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "list-field.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        same_as_tier_0(image, cache, "warm list field copy", {});
        const auto ready = same_as_tier_0(image, cache, "separate lists", {});
        check_equal(ready.output, std::string("640\n16\n64\n"), "self-copy follows the growing length");
        bool lifted = false;
        bool unrooted = false;
        for (const auto* ir : native_functions(image, cache)) {
            if (count_ops(*ir, t3::Op::Append) == 0) continue;
            for (const auto& block : ir->blocks) {
                if (!block.preheader) continue;
                std::vector<std::uint32_t> lists;
                for (const auto id : block.insts) {
                    const auto& in = ir->insts[id];
                    if (in.op == t3::Op::LoadField && in.type.type == t3::Type::Ref) lists.push_back(id);
                }
                if (lists.size() != 2) continue;
                lifted = true;
                // The source length is read first. Remove its owner
                // throughout the chain, including the outermost caller.
                const auto list = lists.front();
                const auto object = ir->insts[ir->insts[list].operands[0]].operands[0];
                auto broken = *ir;
                for (auto& state : broken.states) {
                    for (auto& slot : state.slots) {
                        if (slot.kind == t3::StateSlot::Kind::Value && slot.value == object) slot = {};
                    }
                }
                const auto errors = t3::verify(image, broken);
                const auto name = "V7: reference %" + std::to_string(list) + " ";
                const auto missing = [&](const auto& e) { return e.starts_with(name); };
                const auto dangling = [](const auto& e) { return e.starts_with("V6: pointer"); };
                unrooted |= std::ranges::any_of(errors, missing) && std::ranges::any_of(errors, dangling);
            }
        }
        if (!nvm::tier_eager()) {
            check(lifted, "read both lists before the append loop");
            check(unrooted, "the list handle and its address require the owner in a frame");
        }
        const auto shared = same_as_tier_0(image, cache, "two fields share one list", {"share"});
        check_equal(shared.output, std::string("640\n64\n112\n"), "aliased copy reads the new length");
        for (std::uint64_t limit = 32; limit <= shared.result.peak_heap_cells + 4; limit += 19) {
            same_as_tier_0(image, cache, "inline append with heap limit " + std::to_string(limit), {"share"},
                           [limit](nvm::RunLimits& limits) { limits.max_heap_cells = limit; });
        }
        for (std::uint64_t steps = 1; steps <= shared.result.steps + 1; steps += 1 + steps / 23) {
            same_as_tier_0(image, cache, "list copy with step limit " + std::to_string(steps), {"share"},
                           [steps](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
    });
}

NEURA_TEST(tier3, an_append_to_an_alias_rechecks_the_source_length_and_version) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-alias.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        const auto distinct = same_as_tier_0(image, cache, "distinct lists", {});
        check_equal(distinct.output, std::string("3840\n"), "copied into growing lists");
        std::size_t guards = 0;
        std::size_t folded = 0;
        bool checked_length = false;
        for (const auto* ir : native_functions(image, cache)) {
            for (const auto& [name, count] : ir->pass_counts) {
                if (name == "licm.list_disjoint") guards += count;
                if (name == "fold.same") folded += count;
            }
            if (!ir->pass_counts.contains("licm.list_disjoint")) continue;
            check(t3::verify(image, *ir).empty(), "the guarded append preserves the source length");
            const auto rejects_length = [&](const t3::Function& broken) {
                const auto errors = t3::verify(image, broken);
                return std::ranges::any_of(errors, [](const auto& e) {
                    return (e.starts_with("V10:") || e.starts_with("V16:")) && e.find("may change") != std::string::npos;
                });
            };
            for (const auto& block : ir->blocks) {
                if (!block.preheader) continue;
                for (const auto id : block.insts) {
                    const auto& guard = ir->insts[id];
                    if (guard.op != t3::Op::Guard) continue;
                    const auto& test = ir->insts[guard.operands[0]];
                    if (test.op != t3::Op::Lift || test.lifted.op != lift::Opcode::NotEqual || test.lifted.width != 64)
                        continue;
                    auto broken = *ir;
                    broken.insts[guard.operands[0]].lifted.op = lift::Opcode::Equal;
                    if (!rejects_length(broken)) continue; // Some iterators retain no checked access.
                    checked_length = true;
                    broken = *ir;
                    for (auto& b : broken.blocks) std::erase(b.insts, id);
                    check(rejects_length(broken), "without the guard the append may invalidate the bound");
                    broken = *ir;
                    for (const auto& in : broken.insts) {
                        if (in.op != t3::Op::Append || !in.count) continue;
                        auto& handle = broken.extras[in.extra];
                        handle = handle == test.operands[0] ? test.operands[1] : test.operands[0];
                    }
                    check(rejects_length(broken), "the append helper must use the same destination as the lookup");
                    broken = *ir;
                    broken.insts[guard.operands[0]].lifted.width = 32;
                    check(rejects_length(broken), "half of two handles does not tell the lists apart");
                    // Only lists: two handles of objects can name one storage.
                    broken = *ir;
                    bool named = false;
                    for (auto& in : broken.insts) {
                        if (in.op != t3::Op::CheckKind || ir->insts[in.operands[0]].op != t3::Op::Lookup ||
                            ir->insts[in.operands[0]].operands[0] != test.operands[0]) continue;
                        auto object = broken.type_tests[in.imm];
                        object.kind = static_cast<std::uint8_t>(nvm::EntryKind::Object);
                        in.imm = broken.type_tests.size();
                        broken.type_tests.push_back(object);
                        named = true;
                    }
                    check(named && rejects_length(broken), "the source whose length is kept must be a list");
                }
            }
        }
        check(checked_length, "an element access depends on the list identity guard");
        check(guards >= 2, "both list loops guard distinct handles");
        check(folded > 0, "the iterator sees the same version on every turn of the guarded loop");
        const auto extended = same_as_tier_0(image, cache, "growing source", {"extend"});
        check_equal(extended.output, std::string("3840\n128\n"), "the indexed loop sees each append");
        const auto after_extend = cache.statistics().native;
        check_equal(after_extend.loop_preflight_backoffs, std::uint64_t{1}, "the repeated alias backs off once");
        const auto copied = same_as_tier_0(image, cache, "changed iterator", {"copy"});
        check(!copied.result.completed && copied.result.trap.kind == nvm::TrapKind::Program &&
                  copied.result.trap.reason == 5,
              "the iterator detects the append to its own list");
        check(cache.statistics().native.guards > after_extend.guards, "the iterator fails its guard before trapping");
        same_as_tier_0(image, cache, "distinct lists after backoff", {});
    });
}

// Two lists may be told apart before the loop only when nothing else there
// changes a length (tests/backend/tier3/append-two-lists.nra).
NEURA_TEST(tier3, a_loop_that_changes_a_second_list_reads_its_source_length_again) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-two-lists.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        for (int turn = 0; turn < 3; ++turn) {
            same_as_tier_0(image, cache, "three lists", {});
            same_as_tier_0(image, cache, "the second list is the source", {"one"});
        }
        const auto after = [&](nvm::RunLimits limits) {
            nvm::Execution execution(image, std::vector<std::string>{"one"}, limits);
            const auto event = execution.advance();
            return std::pair{execution.heap_snapshot(), event.kind};
        };
        for (const std::uint64_t cells : {std::uint64_t{1} << 26, std::uint64_t{400}, std::uint64_t{700}, std::uint64_t{1500}}) {
            auto limits = heap_limits(2, &cache);
            auto reference = heap_limits(0);
            limits.max_heap_cells = reference.max_heap_cells = cells;
            check(after(limits) == after(reference), "the heap is tier 0's with " + std::to_string(cells) + " cells");
        }
        for (const auto* ir : native_functions(image, cache)) {
            const auto errors = t3::verify(image, *ir);
            check(errors.empty(), errors.empty() ? "" : errors.front());
        }
    });
}

NEURA_TEST(tier3, a_loop_that_appends_to_its_own_source_reads_the_length_it_ends_at_again) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-to-end.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        bool distinct = false;
        for (int turn = 0; turn < 3; ++turn) {
            const auto run = same_as_tier_0(image, cache, "a source that grows", {});
            check_equal(run.output, std::string("1344\n"), "39 loops of 32 turns and one of 96");
        }
        for (const auto* ir : native_functions(image, cache)) distinct |= ir->pass_counts.contains("licm.list_disjoint");
        check(distinct, "the loop keeps its source's length");
    });
}

// --- Subscripts that are sums --------------------------------------------------------------------

// The functions of tests/backend/tier3/sum-subscripts.nra, and whether a loop
// there has guards in front of it on the ends of its subscripts.
const std::vector<std::pair<std::string, bool>> sum_subscript_cases{
    {"smooth", true},    {"grid", true},      {"falling", true},  {"mirrored", true}, {"ending", true},
    {"skipping", true},  {"fixed", true},     {"leaving", true},  {"cutting", true},
    {"turning", true},   {"again", true},     {"hopeless", true},  {"paired", true},  {"uneven", true},
    {"nearer", true},    {"seldom", false},   {"unsigned", false}, {"few", false},    {"reading", false},
    {"wavering", false}, {"growing", false},  {"replaced", false}, {"striding", false}, {"hopping", false},
    {"distant", false},
};

NEURA_TEST(tier3, subscripts_that_are_sums_are_bounded_in_front_of_the_loop) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "sum-subscripts.nra"});
    constexpr std::int64_t least = std::numeric_limits<std::int32_t>::min();
    constexpr std::int64_t most = std::numeric_limits<std::int32_t>::max();
    // Around both ends of the lists, no turn at all, and next to where an
    // int32 wraps: some of them trap, at the element tier 0 traps at.
    std::vector<std::pair<std::int64_t, std::int64_t>> bounds;
    for (const auto to : {most, std::int64_t{39}, std::int64_t{0}, std::int64_t{8}, std::int64_t{9}, std::int64_t{19},
                          std::int64_t{20}, std::int64_t{37}, std::int64_t{38}, std::int64_t{40}, most - 1, most - 2, least}) {
        bounds.emplace_back(2, to);
    }
    for (const auto from : {least, std::int64_t{1}, std::int64_t{0}, std::int64_t{-1}, std::int64_t{9}, most}) {
        bounds.emplace_back(from, 6);
    }
    bounds.emplace_back(most - 5, most);
    bounds.emplace_back(most - 40, most - 1);
    in_each_mode([&] {
        std::size_t place = 0;
        for (const auto& [name, guarded] : sum_subscript_cases) {
            ++place;
            const auto label = [&](std::int64_t from, std::int64_t to) {
                return name + " from " + std::to_string(from) + " to " + std::to_string(to);
            };
            // Those that keep their checks need no more than a few, and the
            // later ones share the rest.
            const std::size_t every = !guarded ? 6 : place <= 9 ? 1 : 3;
            for (std::size_t k = every == 3 ? place % 3 : 0; k < bounds.size(); k += every) {
                const auto [from, to] = bounds[k];
                nvm::TierCache cache(image, heap_options());
                same_as_tier_0(image, cache, label(from, to), {name, std::to_string(from), std::to_string(to)});
            }
            nvm::TierCache cache(image, heap_options());
            const std::vector<std::string> fits{name, "3", "7"};
            const auto run = same_as_tier_0(image, cache, label(3, 7), fits);
            bool found = false;
            for (const auto* ir : native_functions(image, cache)) {
                check(!ir->pass_counts.contains("guard.heap_refused"), name + " has guards that do not prove its accesses");
                if (t3::standard_variant(ir->variant)) found |= ir->pass_counts.contains("guard.heap_linear");
            }
            if (t3::passes_enabled()) check_equal(found, guarded, name + " has guards on its sums");
            // Where a run enters at its start alone, the ends can be known
            // before it: such a guard is left out if it cannot hold.
            for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
                const auto* program = function_program(cache, function);
                for (unsigned i = 0; program && i < t3::variant_count; ++i) {
                    const auto* code = cache.native_code(*program, static_cast<t3::Variant>(i));
                    if (!code || !code->function_entry) continue;
                    check(!code->function_entry->ir.pass_counts.contains("guard.heap_refused"),
                          name + " has an entry with guards that do not prove its accesses");
                }
            }
            // The first subscript of one loop of `hopeless` lies below the list.
            if (name != "hopeless") {
                check_equal(cache.statistics().native.loop_preflight_backoffs, std::uint64_t{0}, name + " keeps its guards");
            }
            // A limit inside the loop stops at the same step.
            for (std::uint64_t steps = run.result.steps / 2; steps <= run.result.steps + 1; steps += 1 + run.result.steps / 17) {
                same_as_tier_0(image, cache, name + " with step limit " + std::to_string(steps), fits,
                               [steps](nvm::RunLimits& limits) { limits.max_steps = steps; });
            }
        }
    });
}

// A failed guard on a sum takes only its own kind away: the loop keeps the
// guards on the ranges of its inputs, which it had before.
NEURA_TEST(tier3, a_failed_guard_on_a_sum_leaves_the_loop_its_others) {
    if (!t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "sum-subscripts.nra"});
    in_each_mode([&] {
        nvm::TierCache cache(image, heap_options());
        same_as_tier_0(image, cache, "cutting", {"cutting", "10", "30"});
        std::size_t found = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto* program = function_program(cache, function);
            for (unsigned i = 0; program && i < t3::variant_count; ++i) {
                const auto variant = static_cast<t3::Variant>(i);
                const auto* code = cache.native_code(*program, variant);
                if (!code || !code->generic(image).ir.pass_counts.contains("guard.heap_linear")) continue;
                const auto ranges = code->generic(image).ir.pass_counts.at("guard.value_range");
                std::vector<t3::LoopSite> sites;
                const auto* checked = cache.checked_start(*program, variant, sites);
                check(checked != nullptr, "the function has checked code");
                if (!checked) continue;
                ++found;
                check_equal(sites.size(), std::size_t{1}, "one site failed");
                check(sites.front().sums && !sites.front().inputs && !sites.front().starts, "and it is the one of the sums");
                const auto& counts = checked->generic(image).ir.pass_counts;
                check(!counts.contains("guard.heap_linear"), "the sums are checked again");
                check(counts.contains("guard.value_range") && counts.at("guard.value_range") >= ranges, "the ranges stay guarded");
            }
        }
        // The loop is also part of the function that calls it.
        check(found >= 1, "a function has such sums");
        check_equal(cache.statistics().native.loop_preflight_backoffs, static_cast<std::uint64_t>(found), "each backs off once");
    });
}

// Rule V19 makes the ends of such a subscript again and refuses each of the
// changes that could let an access leave its list. Guards on each end are
// exact: they cannot go, and they cannot let one more value in.
NEURA_TEST(tier3, the_verifier_rejects_a_sum_that_its_guards_do_not_bound) {
    if (!t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "sum-subscripts.nra"});
    std::map<std::string, std::size_t> refused;
    std::set<std::string> reasons;
    // The functions with a guard on the greatest sum, on the least and on the
    // last step that is needed as it is. (Of two lists with the same
    // variables, one's guard can imply the other's or be the same.)
    std::set<std::string> above, below, last_steps;
    for (const auto& [name, guarded] : sum_subscript_cases) {
        if (!guarded) continue;
        nvm::TierCache cache(image, heap_options());
        same_as_tier_0(image, cache, name, {name, "2", "7"});
        for (const auto* ir : native_functions(image, cache)) {
            if (!t3::standard_variant(ir->variant) || !ir->pass_counts.contains("guard.heap_linear")) continue;
            const auto valid = t3::verify(image, *ir);
            check(valid.empty(), valid.empty() ? "" : valid.front());
            const auto rejected = [&](const t3::Function& broken) {
                bool found = false;
                for (const auto& violation : t3::verify(image, broken)) {
                    if (!violation.starts_with("V19:")) continue;
                    found = true;
                    // Without the names of the values.
                    std::string reason;
                    for (const char c : violation) if (!std::isdigit(static_cast<unsigned char>(c))) reason += c;
                    reasons.insert(reason);
                }
                return found;
            };
            // Puts a constant in front of the use `operand` of `id`.
            const auto constant = [](t3::Function& broken, std::uint32_t id, unsigned operand, std::int64_t value) {
                t3::Inst in;
                in.op = t3::Op::Const;
                in.type = {t3::Type::Int, broken.insts[id].lifted.width};
                in.imm = in.type.width == 64 ? static_cast<std::uint64_t>(value) : static_cast<std::uint32_t>(value);
                const auto fresh = static_cast<std::uint32_t>(broken.insts.size());
                broken.insts.push_back(in);
                broken.insts[id].operands[operand] = fresh;
                for (auto& block : broken.blocks) {
                    const auto at = std::ranges::find(block.insts, id);
                    if (at == block.insts.end()) continue;
                    block.insts.insert(at, fresh);
                    return;
                }
            };
            using enum lift::Opcode;
            for (std::uint32_t b = 0; b < ir->blocks.size(); ++b) {
                for (const auto id : ir->blocks[b].insts) {
                    const auto& in = ir->insts[id];
                    if (in.op == t3::Op::Guard && (in.flags & t3::SumBound) != 0) {
                        const auto compare = in.operands[0];
                        // Two constants, which are their own proof.
                        if (ir->insts[compare].op == t3::Op::Const) continue;
                        const auto op = ir->insts[compare].lifted.op;
                        const auto label = name + " %" + std::to_string(id);
                        const auto& end = ir->insts[ir->insts[compare].operands[1]];
                        auto plain = *ir;
                        plain.insts[compare].lifted.is_signed = false;
                        auto gone = *ir;
                        std::erase(gone.blocks[b].insts, id);
                        if ((op == LessEqual && end.imm != std::numeric_limits<std::int32_t>::max()) ||
                            (op == GreaterEqual && end.imm != 0)) {
                            // The guard on a step from the last value. In
                            // some loops the guard on an end implies it.
                            if (rejected(plain) && rejected(gone)) last_steps.insert(name);
                            continue;
                        }
                        if (op == Less) {
                            auto later = *ir;
                            later.insts[compare].lifted.op = LessEqual;
                            check(rejected(plain) && rejected(later), label + " is a signed test for less");
                            continue;
                        }
                        check(op == LessEqual || op == GreaterEqual, label + " compares its sum");
                        check(end.op == t3::Op::Const, label + " compares with a constant");
                        auto wider = *ir;
                        constant(wider, compare, 1, static_cast<std::int64_t>(end.imm) + (op == LessEqual ? 1 : -1));
                        auto turned = *ir;
                        turned.insts[compare].lifted.op = op == LessEqual ? GreaterEqual : LessEqual;
                        if (rejected(plain) && rejected(gone) && rejected(wider) && rejected(turned)) {
                            (op == LessEqual ? above : below).insert(name);
                        }
                        continue;
                    }
                    if (in.op != t3::Op::Lift || in.lifted.width != 32) continue;
                    // The tests and the sums of the loop, all of them: some
                    // belong to no such subscript.
                    const auto op = in.lifted.op;
                    if (op == Less || op == LessEqual || op == Greater || op == GreaterEqual) {
                        auto other = *ir;
                        other.insts[id].lifted.op = op == Less ? LessEqual : op == LessEqual ? Less : op == Greater ? GreaterEqual : Greater;
                        refused["a test that lets one more in"] += rejected(other);
                        auto turned = *ir;
                        std::swap(turned.insts[id].operands[0], turned.insts[id].operands[1]);
                        refused["a test the other way"] += rejected(turned);
                        auto without = *ir;
                        without.insts[id].lifted.is_signed = false;
                        refused["an unsigned test"] += rejected(without);
                    }
                    if (op != Add && op != AddWrapping && op != Subtract && op != SubtractWrapping) continue;
                    if (ir->insts[in.operands[1]].op != t3::Op::Const) continue;
                    for (const auto value : {-9, 0, 9}) {
                        auto moved = *ir;
                        constant(moved, id, 1, value);
                        refused["another constant " + std::to_string(value)] += rejected(moved);
                    }
                }
            }
        }
    }
    for (const auto* what : {"a test that lets one more in",
                             "a test the other way", "an unsigned test", "another constant -9", "another constant 0",
                             "another constant 9"}) {
        check(refused[what] >= 5, std::string(what) + ": refused " + std::to_string(refused[what]) + " times");
    }
    check(above.size() >= 4, "guards on the greatest sum are needed: " + std::to_string(above.size()));
    check(below.size() >= 4, "guards on the least sum are needed: " + std::to_string(below.size()));
    for (const auto* name : {"ending", "skipping"}) {
        check(last_steps.contains(name), std::string(name) + " needs its guard on a step from the last value");
    }
    check(std::ranges::any_of(reasons, [](const auto& one) { return one.find("(lift)") != std::string::npos; }),
          "an Index op without a check of its own is refused by itself");
    for (const auto* reason : {"is not below the length", "may reach the length", "may be too large for its  bits", "may be below ",
                               "whose step may wrap", "which no test stops", "which does not count one way"}) {
        check(std::ranges::any_of(reasons, [&](const auto& one) { return one.ends_with(reason); }), std::string("no sum ") + reason);
    }
}

// --- The verifier on heap operations --------------------------------------------------------

NEURA_TEST(tier3, the_verifier_rejects_pointers_where_they_must_not_be) {
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    same_as_tier_0(image, cache, "objects", {"objects", "6"});
    bool ptr_tested = false;
    for (const auto* ir : native_functions(image, cache)) {
        const auto lookup = std::find_if(ir->insts.begin(), ir->insts.end(), [](const t3::Inst& in) { return in.op == t3::Op::Lookup; });
        const auto read = std::find_if(ir->insts.begin(), ir->insts.end(), [](const t3::Inst& in) {
            return in.op == t3::Op::LoadField || in.op == t3::Op::LoadLength;
        });
        if (lookup == ir->insts.end() || read == ir->insts.end()) continue;
        // V2: a read of an entry given an integer.
        {
            auto broken = *ir;
            auto& in = broken.insts[static_cast<std::size_t>(read - ir->insts.begin())];
            in.operands[0] = 0;
            const auto violations = t3::verify(image, broken);
            check(std::any_of(violations.begin(), violations.end(), [](const std::string& v) { return v.starts_with("V2"); }),
                  "V2 rejects an integer where an entry pointer is expected");
        }
        // V6: an entry pointer in a frame state.
        {
            auto broken = *ir;
            const auto id = static_cast<std::uint32_t>(lookup - ir->insts.begin());
            for (auto& in : broken.insts) {
                if (in.state == t3::none || &in == &broken.insts[id]) continue;
                auto& state = broken.states[in.state];
                if (!state.slots.empty()) {
                    state.slots[0] = {t3::StateSlot::Kind::Value, id};
                    break;
                }
            }
            const auto violations = t3::verify(image, broken);
            check(std::any_of(violations.begin(), violations.end(), [](const std::string& v) { return v.starts_with("V6"); }),
                  "V6 rejects an entry pointer in a frame state");
        }
        ptr_tested = true;
        break;
    }
    check(ptr_tested, "an IR with lookups and reads was examined");
}

// --- NEURA_TIER_CHECK=1 ---------------------------------------------------------------------

// Under NEURA_TIER_CHECK=1 (backend-tier3-check sets it, with
// NEURA_TIER3=interp) the region check runs native programs of the
// checkable variant: their writes are logged by state() and undone, tier 1
// runs the same blocks, and every heap write and frame must agree.
void native_programs_run_under_the_region_check(const Environment& environment) {
    const char* check_env = std::getenv("NEURA_TIER_CHECK");
    check(check_env != nullptr && std::string(check_env) == "1", "the suite runs with NEURA_TIER_CHECK=1");
    const auto image = heap_image(environment);
    nvm::TierCache cache(image, heap_options());
    for (const auto& arguments : heap_cases) same_as_tier_0(image, cache, "case " + arguments[0], arguments);
    check(cache.statistics().native.entered > 0, "native programs ran under the region check");
}

NEURA_TEST(tier3_check, native_programs_run_under_the_region_check) {
    in_each_mode([&] { native_programs_run_under_the_region_check(environment); });
}

} // namespace

// The storage width of a list is tested before the furthest loop in which
// nothing can widen it, not again at every entry of the loops in that one. A
// list that is wide already fails the test, and the run goes on as tier 0's.
void a_storage_width_is_tested_once_for_all_the_loops_that_keep_it(const Environment& environment) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "width-guards.nra"});
    auto options = heap_options();
    options.native_inlining = false;
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    const auto function_of = [&](const std::string& name) {
        for (std::uint32_t f = 0; f < names->functions.size(); ++f) {
            const auto& full = names->functions[f];
            if (full == name || full.ends_with("." + name)) return f;
        }
        throw std::runtime_error("no function " + name);
    };
    const auto nested = function_of("nested");
    const auto logged = function_of("logged");
    {
        nvm::TierCache cache(image, options);
        same_as_tier_0(image, cache, "narrow", {"narrow", "9"});
        // The graph of a call of the function: another entry into the outer
        // loop has a test of its own.
        const auto guards_of = [&](std::uint32_t function) {
            std::uint64_t guards = 0;
            const auto resolved = cache.program(function, std::uint64_t{1} << 40);
            check(resolved.region != nullptr, "the function has a program");
            if (!resolved.region) return guards;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*resolved.region, static_cast<t3::Variant>(v));
                if (!code || !code->function_entry) continue;
                const auto& counts = code->function_entry->ir.pass_counts;
                const auto found = counts.find("licm.storage_guard");
                if (found != counts.end()) guards = found->second;
            }
            return guards;
        };
        if (machine_code_runs() && heap_mode == nvm::TierOptions::Tier3::Native && t3::passes_enabled()) {
            check_equal(guards_of(nested), std::uint64_t{1}, "one guard before both loops");
            check_equal(guards_of(logged), std::uint64_t{2}, "a guard before each loop beside an append");
        }
    }
    auto wide = image;
    const auto eight = static_cast<std::uint32_t>(wide.types.size());
    wide.types.push_back({nvr::TypeKind::Signed, 64});
    std::size_t changed = 0;
    for (auto& constant : wide.constants) {
        if (constant.payload != std::vector<std::uint8_t>{0x87, 0xD6, 0x12, 0x00}) continue;
        constant = nvr::Constant{eight, {0x87, 0xD6, 0x12, 0x00, 0x01, 0x00, 0x00, 0x00}};
        ++changed;
    }
    check_equal(changed, std::size_t{1}, "the program has the constant once");
    nvm::TierCache cache(wide, options);
    for (int run = 0; run < 4; ++run) same_as_tier_0(wide, cache, "wide", {"wide", "9"});
    if (machine_code_runs() && heap_mode == nvm::TierOptions::Tier3::Native) {
        const auto stats = cache.statistics();
        check(stats.native.guards > 0, "a guard met the wide list");
        check(stats.native.loop_preflight_backoffs > 0, "the loop is formed again without it");
    }
}

NEURA_TEST(tier3, a_storage_width_is_tested_once_for_all_the_loops_that_keep_it) {
    in_each_mode([&] { a_storage_width_is_tested_once_for_all_the_loops_that_keep_it(environment); });
}

} // namespace neura::testing
