// The executor's use of the heap: the element width every allocating path
// declares, and what an allocation in flight keeps reachable when it
// collects (docs/runtime/NVM.md, "Garbage collection").

#include "fixtures.hpp"
#include "decompiler/assembly.hpp"
#include "jit/tier3_native.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"

#include "neura_digest.h"
#include "neura_hash.h"
#include "neura_text.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace neura::nvm {
// Kernel arguments passed in place (src/nvm/machine.cpp); for tests only.
extern std::atomic<std::uint64_t> kernel_views_in_place;
} // namespace neura::nvm

namespace neura::testing {
namespace {

using nvr::ValueKind;
using Op = nvr::StateOp;
using Kind = nvr::TypeKind;

nvr::Block one_exit(nvr::Exit exit) {
    nvr::Block block;
    block.exits.push_back(std::move(exit));
    return block;
}

nvr::Block state_block(Op operation, std::uint32_t resume, std::uint32_t result,
                       std::vector<nvr::Value> arguments = {}, std::uint32_t immediate = 0) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::State;
    exit.operation = operation;
    exit.resume = resume;
    exit.result_slot = result;
    exit.arguments = std::move(arguments);
    exit.immediate = immediate;
    return one_exit(std::move(exit));
}

nvr::Block return_block(std::vector<nvr::Value> arguments = {}) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Return;
    exit.arguments = std::move(arguments);
    return one_exit(std::move(exit));
}

nvm::HostValue scalar(std::uint64_t bits) {
    nvm::HostValue value;
    value.bits = bits;
    return value;
}

struct Finished {
    nvm::Event event;
    std::uint64_t peak = 0;
    std::uint64_t live = 0;
    std::vector<nvm::Execution::HeapEntryWidth> entries;
};

// Runs `image` to its end, answering host request i with completions[i]
// (console output with success), and reads the heap the run leaves.
Finished finish(const nvr::Image& image, nvm::RunLimits limits = {}, std::vector<std::string> arguments = {},
                std::vector<nvm::HostCompletion> completions = {}) {
    nvm::Execution execution(image, arguments, limits);
    std::size_t answered = 0;
    for (;;) {
        auto event = execution.advance();
        if (event.kind == nvm::Event::Kind::HostRequest) {
            execution.complete(answered < completions.size() ? completions[answered] : nvm::HostCompletion::ok());
            ++answered;
            continue;
        }
        if (event.kind == nvm::Event::Kind::Poll || event.kind == nvm::Event::Kind::Cancel) continue;
        return {event, execution.peak_heap_cells(), execution.live_heap_cells(), execution.heap_entry_widths()};
    }
}

std::string describe(const Finished& run, const nvr::Image& image) {
    if (run.event.kind == nvm::Event::Kind::Completed) return "completed";
    return run.event.kind == nvm::Event::Kind::Trapped ? nvm::describe(run.event.trap, image) : "did not finish";
}

// Every live entry declares the width of its element type: an array's or
// list's element type, one byte for text and bytes, eight for an object.
// Returns the widths the collections declared.
std::vector<unsigned> check_declared_widths(const Finished& run, const nvr::Image& image) {
    std::vector<unsigned> collections;
    for (const auto& entry : run.entries) {
        const auto kind = static_cast<nvm::EntryKind>(entry.kind);
        nvm::ElementWidth expected = nvm::ElementWidth::W8;
        if (kind == nvm::EntryKind::Array || kind == nvm::EntryKind::List) {
            expected = nvm::element_width(image.types[image.types[entry.type].reference]);
            collections.push_back(entry.width);
        } else if (kind == nvm::EntryKind::Text || kind == nvm::EntryKind::Bytes) {
            expected = nvm::ElementWidth::W1;
        }
        check_equal(static_cast<unsigned>(entry.width), static_cast<unsigned>(expected),
                    "declared width of handle " + std::to_string(entry.handle) + " (kind " +
                        std::to_string(entry.kind) + ", type " + std::to_string(entry.type) + ")");
    }
    return collections;
}

bool has(const std::vector<unsigned>& widths, unsigned width) {
    return std::find(widths.begin(), widths.end(), width) != widths.end();
}

// Types shared by the collection images below.
//   0 void, 1 int32, 2 text, 3 text[], 4 object (layout 0: one uint64 field),
//   5 List<uint64>, 6 uint64, 7 List<object>, 8 uint32
nvr::Image collection_image() {
    nvr::Image image;
    image.types = {{Kind::Void},      {Kind::Signed, 32}, {Kind::Text},         {Kind::Array, 0, 2}, {Kind::Object, 0, 0},
                   {Kind::List, 0, 6}, {Kind::Unsigned, 64}, {Kind::List, 0, 4}, {Kind::Unsigned, 32}};
    image.layouts = {{nvr::absent, {6}}};
    image.graphs = {nvr::Graph{}};
    //   c0 int32 0, c1 uint64 2, c2 uint64 3, c3 uint64 0
    image.constants = {{1, {0, 0, 0, 0}},
                       {6, {2, 0, 0, 0, 0, 0, 0, 0}},
                       {6, {3, 0, 0, 0, 0, 0, 0, 0}},
                       {6, {0, 0, 0, 0, 0, 0, 0, 0}}};
    return image;
}

// Calls a function that allocates two objects (handles 2 and 3, after the
// empty argument array) and returns, so both are unreachable; then runs
// `allocation`, whose elements are the scalars 2 and 3 or 2 and 2.
nvr::Image scalar_elements_image(nvr::Block allocation) {
    auto image = collection_image();
    nvr::Exit call;
    call.kind = nvr::ExitKind::Call;
    call.target = 1;
    call.resume = 1;
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 5};
    entry.blocks = {one_exit(call), std::move(allocation), return_block({{ValueKind::Constant, 1, 0}})};
    nvr::Function make;
    make.frame_types = {4, 4};
    make.blocks = {state_block(Op::AllocateObject, 1, 0), state_block(Op::AllocateObject, 2, 1), return_block()};
    image.functions = {std::move(entry), std::move(make)};
    return nvr::load(nvr::encode(image));
}

} // namespace

NEURA_TEST(heap, retained_cell_storage_executes_in_every_tier_and_round_trips) {
    auto image = collection_image();
    image.layouts[0].fields[0] = 1;
    image.constants.push_back({1, {42, 0, 0, 0}});
    const nvr::Value cell{ValueKind::Slot, 4, 1};
    const nvr::Value retained{ValueKind::Slot, 4, 2};
    const nvr::Value cloned{ValueKind::Slot, 4, 4};
    const nvr::Value forty_two{ValueKind::Constant, 1, 4};
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 4, 4, 4, 4, 1};
    entry.blocks = {state_block(Op::AllocateObject, 1, 1),
                    state_block(Op::WriteField, 2, nvr::absent, {cell, forty_two}),
                    state_block(Op::RetainCellStorage, 3, 2, {cell}),
                    state_block(Op::RetainCellStorage, 4, 3, {cell}),
                    state_block(Op::RetainCellStorage, 5, 4, {retained}),
                    state_block(Op::FreeObject, 6, nvr::absent, {cell}),
                    state_block(Op::ReadField, 7, 5, {cloned}),
                    return_block({{ValueKind::Slot, 1, 5}})};
    image.functions.push_back(entry);
    const auto bytes = nvr::encode(image);
    image = nvr::load(bytes);
    check_equal(nvr::required_minor_version(image), nvr::pointer_minor_version, "the retained handle needs NVR 1.11");
    check_equal(image.minor_version, nvr::first_post_030_minor, "which is written as 1.18");
    check(decompiler::assemble(decompiler::disassemble(image)) == image, "assembly round-trips the new operation");
    for (std::uint8_t tier = 0; tier <= 2; ++tier) {
        for (const auto mode : {jit::Mode::Off, jit::Mode::On}) {
            if (tier == 2 && mode == jit::Mode::On && !jit::native::supported()) continue;
            nvm::RunLimits limits;
            limits.tier = tier;
            limits.jit = mode;
            // The empty arguments array, the original Cell and two retained
            // handles: each retain of the Cell takes a fresh handle, and
            // retaining a retained handle takes none. No retain adds cells.
            limits.max_handles = 4;
            const auto run = finish(image, limits);
            check(run.event.kind == nvm::Event::Kind::Completed, describe(run, image));
            check_equal(run.event.status, 42, "the retained handle still reads the original storage");
            check_equal(run.peak, std::uint64_t{3}, "retention did not allocate another object");
            // One handle fewer: the second retain of the Cell reaches the
            // limit, whether or not an earlier storage handle was collected.
            limits.max_handles = 3;
            const auto limited = finish(image, limits);
            check(limited.event.kind == nvm::Event::Kind::Trapped &&
                      limited.event.trap.kind == nvm::TrapKind::HandleLimit,
                  "the second retain of the Cell needs a handle of its own");
        }
    }
    auto older = bytes;
    // The last released minor below 1.11: 1.10 itself was never released and
    // is refused at the header.
    older[6] = static_cast<std::uint8_t>(nvr::released_minor_version);
    bool rejected = false;
    try {
        (void)nvr::load(older);
    } catch (const std::exception& error) {
        rejected = std::string_view(error.what()).find("NVR 1.11 features but declares 1.9") != std::string_view::npos;
    }
    check(rejected, "the loader rejects a retained handle in an older image");

    image.functions[0].blocks[6].exits[0].arguments = {cell};
    const auto destroyed = finish(nvr::load(nvr::encode(image)));
    check(destroyed.event.kind == nvm::Event::Kind::Trapped &&
              destroyed.event.trap.kind == nvm::TrapKind::InvalidHandle,
          "retention does not keep a destroyed Cell handle usable");
}

NEURA_TEST(heap, retained_cell_storage_rejects_region_entries) {
    auto image = collection_image();
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 6, 4, 4};
    entry.blocks = {state_block(Op::EnterRegion, 1, 1),
                    state_block(Op::RegionObject, 2, 2, {{ValueKind::Slot, 6, 1}}),
                    state_block(Op::RetainCellStorage, 3, 3, {{ValueKind::Slot, 4, 2}}),
                    return_block({{ValueKind::Constant, 1, 0}})};
    image.functions.push_back(entry);
    const auto run = finish(nvr::load(nvr::encode(image)));
    check(run.event.kind == nvm::Event::Kind::Trapped && run.event.trap.kind == nvm::TrapKind::InvalidRegion,
          "region entries cannot be retained by a managed pointer");
}

NEURA_TEST(heap, transfer_checks_the_retained_handle_inside_a_const_view) {
    auto image = collection_image();
    image.layouts[0].fields[0] = 1;
    image.layouts.push_back({nvr::absent, {4}});
    image.types.push_back({Kind::Object, 0, 1});
    image.transferable_layouts = std::vector<std::uint32_t>{1};
    image.transferable_cell_layouts = {{0}};
    image.constants.push_back({1, {42, 0, 0, 0}});
    const nvr::Value cell{ValueKind::Slot, 4, 1};
    const nvr::Value storage{ValueKind::Slot, 4, 2};
    const nvr::Value view{ValueKind::Slot, 9, 3};
    const auto scheduler = [](nvr::SchedulerOp op, std::uint32_t resume, std::uint32_t result = nvr::absent,
                              std::vector<nvr::Value> args = {}, std::uint32_t target = 0) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Scheduler;
        exit.scheduler = op;
        exit.target = target;
        exit.resume = resume;
        exit.result_slot = result;
        exit.arguments = std::move(args);
        return one_exit(std::move(exit));
    };
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 4, 4, 9, 6, 1};
    entry.blocks = {scheduler(nvr::SchedulerOp::ScopeEnter, 1),
                    state_block(Op::AllocateObject, 2, 1),
                    state_block(Op::WriteField, 3, nvr::absent, {cell, {ValueKind::Constant, 1, 4}}),
                    state_block(Op::RetainCellStorage, 4, 2, {cell}),
                    state_block(Op::AllocateObject, 5, 3, {}, 1),
                    state_block(Op::WriteField, 6, nvr::absent, {view, storage}),
                    scheduler(nvr::SchedulerOp::Spawn, 7, 4, {view}, 1),
                    scheduler(nvr::SchedulerOp::Join, 8, 5, {{ValueKind::Slot, 6, 4}}),
                    scheduler(nvr::SchedulerOp::ScopeExit, 9),
                    return_block({{ValueKind::Slot, 1, 5}})};
    nvr::Function child;
    child.parameter_count = 1;
    child.result_type = 1;
    child.frame_types = {9, 4, 1};
    child.blocks = {state_block(Op::ReadField, 1, 1, {{ValueKind::Slot, 9, 0}}),
                    state_block(Op::ReadField, 2, 2, {{ValueKind::Slot, 4, 1}}),
                    return_block({{ValueKind::Slot, 1, 2}})};
    image.functions = {std::move(entry), std::move(child)};
    auto transferred_image = nvr::load(nvr::encode(image));
    check(decompiler::assemble(decompiler::disassemble(transferred_image)) == transferred_image,
          "assembly round-trips the transferable backing layouts");
    const auto transferable = finish(transferred_image);
    check(transferable.event.kind == nvm::Event::Kind::Completed, "the field retains storage, which can cross a task");
    check_equal(transferable.event.status, 42, "the child reads the original stored value");

    image.functions[0].blocks[5].exits[0].arguments = {view, cell};
    const auto unmarked = finish(nvr::load(nvr::encode(image)));
    check(unmarked.event.kind == nvm::Event::Kind::Trapped &&
              unmarked.event.trap.kind == nvm::TrapKind::InvalidTaskOperation,
          "an ordinary Cell cannot cross a task in the same layout");

    image.layouts[0] = {3, {10}};
    image.layouts.push_back({3, {1, 11}});
    image.layouts.push_back({});
    image.types.push_back({Kind::Object, 0, 2});
    image.types.push_back({Kind::Object, 0, 3});
    image.transferable_cell_layouts = {{0, 2}};
    auto& host = image.functions[0];
    const nvr::Value box{ValueKind::Slot, 10, 6};
    host.frame_types.push_back(10);
    host.blocks[2] = state_block(Op::AllocateObject, 10, 6, {}, 2);
    host.blocks[5].exits[0].arguments = {view, storage};
    host.blocks.push_back(state_block(Op::WriteField, 11, nvr::absent, {box, {ValueKind::Constant, 1, 4}}));
    host.blocks.push_back(state_block(Op::WriteField, 12, nvr::absent, {box, cell}, 1));
    host.blocks.push_back(state_block(Op::WriteField, 3, nvr::absent, {cell, box}));
    // Expire the original handle in the box's owner word after retention. A
    // normal primitive reference still has that lifetime; the const view
    // owns the retained storage and transfers only the primitive payload.
    host.blocks[3].exits[0].resume = 13;
    host.blocks.push_back(state_block(Op::FreeObject, 4, nvr::absent, {cell}));
    auto& reader = image.functions[1];
    reader.frame_types = {9, 4, 10, 1};
    reader.blocks[2] = state_block(Op::ReadField, 3, 3, {{ValueKind::Slot, 10, 2}});
    reader.blocks.push_back(return_block({{ValueKind::Slot, 1, 3}}));
    const auto materialized = nvr::load(nvr::encode(image));
    check(decompiler::assemble(decompiler::disassemble(materialized)) == materialized,
          "assembly round-trips the optional primitive borrow box");
    const auto boxed = finish(materialized);
    check(boxed.event.kind == nvm::Event::Kind::Completed, describe(boxed, materialized));
    check_equal(boxed.event.status, 42, "the child reads a primitive even if its borrow owner is destroyed");
}

NEURA_TEST(heap, stale_list_pointer_recovers_bounds_trap_class) {
    auto image = collection_image();
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3};
    nvr::Exit stale;
    stale.kind = nvr::ExitKind::Trap;
    stale.reason = static_cast<std::uint32_t>(nvr::TrapReason::StaleCollectionView);
    entry.blocks = {one_exit(stale)};
    image.functions.push_back(entry);
    image = nvr::load(nvr::encode(image));
    check_equal(nvr::required_minor_version(image), nvr::pointer_minor_version, "a stale view needs NVR 1.11");
    check_equal(image.minor_version, nvr::first_post_030_minor, "which is written as 1.18");
    const auto run = finish(image);
    check(run.event.kind == nvm::Event::Kind::Trapped && run.event.trap.kind == nvm::TrapKind::IndexOutOfBounds,
          "a stale view is an ordinary bounds-class trap");
    check_equal(run.event.trap.detail, std::string("stale ListPointer view"), "the trap names the stale view");
}

NEURA_TEST(heap, scalar_elements_do_not_keep_objects_alive) {
    // The argument array (1 cell) and two unreachable two-cell objects leave
    // 2 of 7 cells; the 3-cell list collects first. Rooting the scalars 2 and
    // 3 as references would keep both objects and trap with the heap limit.
    const nvr::Value two{ValueKind::Constant, 6, 1};
    const nvr::Value three{ValueKind::Constant, 6, 2};
    nvm::RunLimits limits;
    limits.max_heap_cells = 7;
    for (const auto& [label, allocation] :
         {std::pair{"AllocateCollection", state_block(Op::AllocateCollection, 2, 1, {two, three}, 5)},
          std::pair{"RepeatCollection", state_block(Op::RepeatCollection, 2, 1, {two, two}, 5)}}) {
        const auto image = scalar_elements_image(allocation);
        const auto run = finish(image, limits);
        check(run.event.kind == nvm::Event::Kind::Completed, std::string(label) + ": " + describe(run, image));
        check_equal(run.peak, std::uint64_t{5}, std::string(label) + ": peak_heap_cells");
        check_equal(run.live, std::uint64_t{4}, std::string(label) + ": live cells after the run");
        std::vector<std::uint64_t> handles;
        for (const auto& entry : run.entries) handles.push_back(entry.handle);
        check(handles == std::vector<std::uint64_t>{1, 4}, std::string(label) + ": the objects were collected");
    }
}

NEURA_TEST(heap, steady_live_set_bounds_serial_collection_slack) {
    // Each allocation overwrites the only object slot in use. At a trace
    // the argument array and the previous object retain three cells. The
    // collector's 256-cell minimum window should remain sufficient however
    // many times this happens. This checks policy, not cross-tier identity.
    const nvr::Value two{ValueKind::Constant, 6, 1};
    auto image = scalar_elements_image(state_block(Op::RepeatCollection, 2, 1, {two, two}, 5));
    auto& make = image.functions[1];
    make.blocks.clear();
    for (std::uint32_t block = 0; block < 1024; ++block)
        make.blocks.push_back(state_block(Op::AllocateObject, block + 1, 0));
    make.blocks.push_back(return_block());
    image = nvr::load(nvr::encode(image));

    nvm::RunLimits limits;
    limits.tier = 0;
    for (const std::uint64_t cap : {128, 4096}) {
        limits.max_heap_cells = cap;
        const auto run = finish(image, limits);
        check(run.event.kind == nvm::Event::Kind::Completed, describe(run, image));
        check(run.peak <= std::min<std::uint64_t>(cap, 3 + 256), "collection slack stays bounded");
    }
}

NEURA_TEST(heap, hard_limit_traces_before_admitting_a_serial_allocation) {
    const nvr::Value repeated{ValueKind::Constant, 6, 1};
    auto image = scalar_elements_image(state_block(Op::RepeatCollection, 2, 1, {repeated, repeated}, 5));
    image.constants[1].payload = {4, 1, 0, 0, 0, 0, 0, 0}; // 260 elements
    constexpr std::uint32_t objects = 130;
    auto& make = image.functions[1];
    make.blocks.clear();
    for (std::uint32_t block = 0; block < objects; ++block)
        make.blocks.push_back(state_block(Op::AllocateObject, block + 1, 0));
    make.blocks.push_back(return_block());
    image = nvr::load(nvr::encode(image));

    // At the list allocation, all 130 two-cell objects are dead. Only the
    // one-cell argument array and the incoming 261-cell list need to fit.
    const auto verify = [&](const std::string& mode, nvm::RunLimits limits) {
        for (int repeat = 0; repeat < 2; ++repeat) {
            limits.max_heap_cells = 262;
            limits.max_handles = objects + 2;
            const auto accepted = finish(image, limits);
            check(accepted.event.kind == nvm::Event::Kind::Completed, mode + ": " + describe(accepted, image));
            check_equal(accepted.live, std::uint64_t{262}, mode + ": admitted cells");
            check_equal(accepted.entries.size(), std::size_t{2}, mode + ": garbage was collected");
            check_equal(accepted.entries.back().handle, std::uint64_t{objects + 2}, mode + ": next handle");

            for (const std::uint64_t limit : {261, 260}) {
                limits.max_heap_cells = limit;
                const auto rejected = finish(image, limits);
                const auto& trap = rejected.event.trap;
                check(rejected.event.kind == nvm::Event::Kind::Trapped && trap.kind == nvm::TrapKind::HeapLimit &&
                          trap.function == 0 && trap.block == 1,
                      mode + ": the list fails at the hard bound");
                check_equal(trap.detail, std::string("allocation of 261 cells"), mode + ": the trap names the request");
                if (limit == 261) {
                    check_equal(rejected.live, std::uint64_t{1}, mode + ": the full trace ran before the trap");
                } else {
                    check(rejected.live > 1, mode + ": a request larger than the whole heap skips the trace");
                }
            }

            limits.max_heap_cells = 262;
            limits.max_handles = objects + 1;
            const auto exhausted = finish(image, limits);
            check(exhausted.event.kind == nvm::Event::Kind::Trapped &&
                      exhausted.event.trap.kind == nvm::TrapKind::HandleLimit &&
                      exhausted.event.trap.function == 0 && exhausted.event.trap.block == 1,
                  mode + ": collection does not reset the handle limit");
        }
    };
    nvm::TierOptions options;
    options.hint_after = 1;
    options.region_after = 1;
    options.native_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Off;
    nvm::TierCache regions(image, options);
    nvm::RunLimits limits;
    limits.jit = jit::Mode::Off;
    limits.tier_cache = &regions;
    for (const std::uint8_t tier : {0, 1, 2}) {
        limits.tier = tier;
        verify("tier " + std::to_string(tier), limits);
    }
    if (nvm::tier_ceiling() >= 2 && jit::native::supported()) {
        limits.jit = jit::Mode::On;
        verify("tier 2 with JIT", limits);
        options.tier3 = nvm::TierOptions::Tier3::Native;
        nvm::TierCache native(image, options);
        limits.tier_cache = &native;
        verify("native tier 3", limits);
    }
}

NEURA_TEST(heap, reference_elements_keep_objects_alive) {
    // Handle 2 is the list's only element and, after the exit's parallel
    // assignment overwrites its slot, reachable only through the list being
    // allocated. Handle 3 is garbage. 7 of 8 cells are live, so the 2-cell
    // list collects first; handle 2 must survive it.
    auto image = collection_image();
    const nvr::Value a{ValueKind::Slot, 4, 1};
    const nvr::Value b{ValueKind::Slot, 4, 2};
    const nvr::Value list{ValueKind::Slot, 7, 3};
    const nvr::Value fetched{ValueKind::Slot, 4, 4};
    auto allocate = state_block(Op::AllocateCollection, 4, 3, {a}, 7);
    allocate.exits[0].assignments = {{1, b}};
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 4, 4, 7, 4, 8};
    entry.blocks = {state_block(Op::AllocateObject, 1, 1),
                    state_block(Op::AllocateObject, 2, 2),
                    state_block(Op::AllocateObject, 3, 2),
                    std::move(allocate),
                    state_block(Op::ReadElement, 5, 4, {list, {ValueKind::Constant, 6, 3}}),
                    state_block(Op::ReadTag, 6, 5, {fetched}),
                    return_block({{ValueKind::Constant, 1, 0}})};
    image.functions = {std::move(entry)};
    image = nvr::load(nvr::encode(image));
    nvm::RunLimits limits;
    limits.max_heap_cells = 8;
    const auto run = finish(image, limits);
    check(run.event.kind == nvm::Event::Kind::Completed, describe(run, image));
    check_equal(run.peak, std::uint64_t{7}, "peak_heap_cells");
    check_equal(run.live, std::uint64_t{7}, "live cells after the run");
    std::vector<std::uint64_t> handles;
    for (const auto& entry : run.entries) handles.push_back(entry.handle);
    check(handles == std::vector<std::uint64_t>{1, 2, 4, 5}, "the list's element survived, the garbage did not");
}

NEURA_TEST(heap, state_operations_and_host_values_declare_element_widths) {
    // types: 0 void, 1 int32, 2 text, 3 text[], 4 uint8, 5 List<uint8>,
    // 6 uint64, 7 int32[], 8 uint32, 9 int16, 10 List<int16>, 11 bool,
    // 12 bool[], 13 object (layout 0: int16, text), 14 List<float32>, 15 float32
    nvr::Image image;
    image.types = {{Kind::Void},          {Kind::Signed, 32},  {Kind::Text},          {Kind::Array, 0, 2},
                   {Kind::Unsigned, 8},   {Kind::List, 0, 4},  {Kind::Unsigned, 64},  {Kind::Array, 0, 1},
                   {Kind::Unsigned, 32},  {Kind::Signed, 16},  {Kind::List, 0, 9},    {Kind::Bool},
                   {Kind::Array, 0, 11},  {Kind::Object, 0, 0}, {Kind::List, 0, 15},  {Kind::Float, 32}};
    image.layouts = {{nvr::absent, {9, 2}}};
    image.graphs = {nvr::Graph{}};
    //   c0 int32 0, c1 uint64 3, c2 int16 0x7fff, c3 bool 1, c4 bool 0, c5 float32 1.0
    image.constants = {{1, {0, 0, 0, 0}}, {6, {3, 0, 0, 0, 0, 0, 0, 0}}, {9, {0xff, 0x7f}}, {11, {1}}, {11, {0}},
                       {15, {0, 0, 0x80, 0x3f}}};
    image.imports = {{"test.bytes", 1, {}, 5, 8}, {"test.integers", 1, {}, 7, 8}, {"test.tuple", 1, {}, 13, 8}};
    const auto host = [](std::uint32_t import, std::uint32_t slot, std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Host;
        exit.target = import;
        exit.result_slot = slot;
        exit.resume = resume;
        exit.error_slot = 8;
        exit.error_resume = resume;
        return one_exit(std::move(exit));
    };
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 5, 7, 13, 10, 12, 14, 10, 8};
    entry.blocks = {host(0, 1, 1),
                    host(1, 2, 2),
                    host(2, 3, 3),
                    state_block(Op::RepeatCollection, 4, 4, {{ValueKind::Constant, 6, 1}, {ValueKind::Constant, 9, 2}}, 10),
                    state_block(Op::AllocateCollection, 5, 5, {{ValueKind::Constant, 11, 3}, {ValueKind::Constant, 11, 4}}, 12),
                    state_block(Op::AllocateCollection, 6, 6, {{ValueKind::Constant, 15, 5}}, 14),
                    state_block(Op::AllocateCollection, 7, 7, {}, 10),
                    return_block({{ValueKind::Constant, 1, 0}})};
    image.functions = {std::move(entry)};
    image = nvr::load(nvr::encode(image));

    nvm::HostValue bytes;
    bytes.bytes = std::string("\x01\x02\xff", 3);
    nvm::HostValue integers;
    integers.elements = {scalar(5), scalar(0xffff'fff0)};
    nvm::HostValue tuple;
    nvm::HostValue word;
    word.bytes = "word";
    tuple.elements = {scalar(7), word};
    const auto run = finish(image, {}, {"launch", "arguments"},
                            {nvm::HostCompletion::ok(bytes), nvm::HostCompletion::ok(integers),
                             nvm::HostCompletion::ok(tuple)});
    check(run.event.kind == nvm::Event::Kind::Completed, describe(run, image));
    const auto widths = check_declared_widths(run, image);
    // text[] (launch arguments), List<uint8> (host), int32[] (host),
    // List<int16> (repeat, empty allocate), bool[], List<float32>.
    check_equal(widths.size(), std::size_t{7}, "collections");
    for (const unsigned width : {1U, 2U, 4U, 8U}) check(has(widths, width), "a collection of width " + std::to_string(width));
}

NEURA_TEST(heap, compiled_paths_declare_element_widths) {
    // Kernel results (a digest's List<uint8>), parallel results and the
    // values a parallel item returns (int32[] and string[] of imported
    // text), collection literals, and the launch arguments.
    const auto path = scratch_path("neura-heap-tests") / "widths.nra";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << R"(import Std.Io.Console as console;
import Std.Digest.Sha256 as sha256s;
import Std.Program as program;
import Std.Concurrent.Parallel as parallel;

const twice = func(x: int) -> int => x + x;
const echo = func(text: string) -> string => text + "!";

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let bytes: List<uint8> = new([1, 2, 3]);
        let flags: bool[] = [true, false];
        let reals: List<float64> = new([1.5]);
        let numbers: List<int> = new([1, 2, 3]);
        let words: string[] = ["a", "b"];
        let digest = sha256s.of(bytes);
        let doubled = parallel.map<int, int>([1, 2, 3], twice, parallel.limits(100000, 100000));
        let echoed = parallel.map<string, string>(words, echo, parallel.limits(100000, 100000));
        console.print_line(digest.length.to_string() + " " + doubled[2].to_string() + " " + echoed[1] + " " +
                           args[0] + " " + flags.length.to_string() + " " + reals.length.to_string() + " " +
                           numbers.length.to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto image = build_program({path});
    const auto run = finish(image, {}, {"argument"});
    check(run.event.kind == nvm::Event::Kind::Completed, describe(run, image));
    const auto widths = check_declared_widths(run, image);
    check(has(widths, 1) && has(widths, 4) && has(widths, 8), "collections of widths 1, 4, and 8 are live");
}

namespace {

// A function that allocates a collection of `type_index` from `elements`
// (constants), calls kernel 0 on it, and returns the kernel's result slot
// (`result_type`) or, for a void kernel, the collection.
nvr::Function kernel_function(std::uint32_t collection_type, std::uint32_t result_type,
                              const std::vector<nvr::Value>& elements, std::vector<nvr::Value> arguments) {
    const nvr::Value collection{ValueKind::Slot, collection_type, 0};
    for (auto& argument : arguments) {
        if (argument.kind == ValueKind::Slot) argument = collection;
    }
    nvr::Function function;
    function.result_type = result_type == 0 ? collection_type : result_type;
    function.frame_types = {collection_type, result_type == 0 ? collection_type : result_type};
    auto call = state_block(Op::Kernel, 2, result_type == 0 ? nvr::absent : 1, std::move(arguments), 0);
    function.blocks = {state_block(Op::AllocateCollection, 1, 0, elements, collection_type), std::move(call),
                       return_block({result_type == 0 ? collection : nvr::Value{ValueKind::Slot, result_type, 1}})};
    return function;
}

struct KernelRun {
    nvm::Event event;
    std::uint64_t in_place = 0;
    std::vector<std::uint64_t> collection;
};

// Runs function 0 of `image` from its start and reads the collection in
// slot 0 of the innermost frame (after a trap) or the returned one (when
// `returns_collection`).
KernelRun run_kernel_image(const nvr::Image& image, std::uint32_t collection_type, bool returns_collection) {
    const auto before = nvm::kernel_views_in_place.load();
    nvm::Execution execution(image, std::uint32_t{0}, std::span<const std::uint64_t>{});
    KernelRun run;
    run.event = execution.advance();
    run.in_place = nvm::kernel_views_in_place.load() - before;
    std::uint64_t handle = 0;
    if (run.event.kind == nvm::Event::Kind::Trapped) {
        const auto snapshot = execution.debug_snapshot();
        check(!snapshot.threads.empty() && !snapshot.threads[0].frames.empty(), "the trapped frame is kept");
        handle = snapshot.threads[0].frames[0].slots[0].bits;
    } else if (returns_collection) {
        handle = run.event.result;
    }
    if (handle != 0) {
        for (const auto& child : execution.debug_children(collection_type, handle, 0, 1000)) {
            run.collection.push_back(child.bits);
        }
    }
    return run;
}

// Gives `image` an entry function of the entry signature that returns 0,
// after its other functions; the tests start function 0 directly.
void add_entry(nvr::Image& image) {
    const auto text = static_cast<std::uint32_t>(image.types.size());
    image.types.push_back({Kind::Text});
    image.types.push_back({Kind::Array, 0, text});
    image.types.push_back({Kind::Signed, 32});
    image.constants.push_back({text + 2, {0, 0, 0, 0}});
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = text + 2;
    entry.frame_types = {text + 1};
    entry.blocks = {return_block({{ValueKind::Constant, text + 2, static_cast<std::uint32_t>(image.constants.size() - 1)}})};
    image.entry = static_cast<std::uint32_t>(image.functions.size());
    image.functions.push_back(std::move(entry));
}

std::string describe_event(const nvm::Event& event, const nvr::Image& image) {
    Finished run;
    run.event = event;
    return describe(run, image);
}

std::vector<std::uint8_t> le_bytes(std::uint64_t bits, unsigned bytes) {
    std::vector<std::uint8_t> out;
    for (unsigned i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
    return out;
}

} // namespace

NEURA_TEST(heap, trim_edge_kernels_match_the_c_implementation_and_charge_at_the_exit) {
    const std::vector<std::string> cases{
        "", "untouched", "\t\n\v\f\r ", std::string{"\0 \t", 3}, " \té\v", "\xc2\xa0",
        std::string(64, ' '), "\r" + std::string(126, 'a') + "\n",
    };
    for (const auto& bytes : cases) {
        const neura_text view{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
        for (const bool prefix : {false, true}) {
            nvr::Image image;
            image.types = {{Kind::Void}, {Kind::Text}, {Kind::Signed, 64}};
            image.graphs = {nvr::Graph{}};
            image.constants.push_back({1, std::vector<std::uint8_t>(bytes.begin(), bytes.end())});
            image.kernels = {{prefix ? "neura.text.space_prefix_length" : "neura.text.space_suffix_start", 1, {1}, 2}};
            nvr::Function function;
            function.result_type = 2;
            function.frame_types = {2};
            function.blocks = {state_block(Op::Kernel, 1, 0, {{ValueKind::Constant, 1, 0}}),
                               return_block({{ValueKind::Slot, 2, 0}})};
            image.functions = {std::move(function)};
            add_entry(image);
            image = nvr::load(nvr::encode(image));
            const auto expected = prefix ? neura_k_text_space_prefix_length(view) : neura_k_text_space_suffix_start(view);
            const std::uint64_t cost = 1 + bytes.size() / 64;
            for (std::uint64_t budget = 1; budget <= cost + 2; ++budget) {
                nvm::RunLimits limits;
                limits.max_steps = budget;
                nvm::Execution run(image, 0, std::span<const std::uint64_t>{}, limits);
                const auto event = run.advance();
                if (budget == cost + 2) {
                    check(event.kind == nvm::Event::Kind::Completed, describe_event(event, image));
                    check_equal(event.result, static_cast<std::uint64_t>(expected), "trim edge offset");
                    check_equal(run.steps(), cost + 2, "two blocks plus the kernel charge");
                } else {
                    check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == nvm::TrapKind::StepLimit,
                          "trim edge budget trap");
                    check_equal(event.trap.block, budget <= cost ? 0U : 1U, "trim edge budget location");
                    check_equal(run.steps(), budget <= cost ? std::uint64_t{1} : cost + 1, "no partial kernel charge");
                }
            }
        }
    }
}

NEURA_TEST(heap, narrow_read_only_kernel_views_run_in_place) {
    // types: 0 void, 1 uint8, 2 List<uint8>, 3 uint32, 4 uint8[], 5 int64,
    // 6 List<int64>
    nvr::Image base;
    base.types = {{Kind::Void},          {Kind::Unsigned, 8}, {Kind::List, 0, 1}, {Kind::Unsigned, 32},
                  {Kind::Array, 0, 1},   {Kind::Signed, 64},  {Kind::List, 0, 5}};
    base.graphs = {nvr::Graph{}};
    const std::vector<std::uint8_t> bytes{0xff, 0x80, 0x01, 0x00, 0x7f, 0x10, 0xfe};
    const std::vector<std::int64_t> integers{-5, 3, std::numeric_limits<std::int64_t>::min(), 0, 1};
    std::vector<nvr::Value> byte_elements;
    std::vector<nvr::Value> integer_elements;
    for (const auto b : bytes) {
        byte_elements.push_back({ValueKind::Constant, 1, static_cast<std::uint32_t>(base.constants.size())});
        base.constants.push_back({1, {b}});
    }
    for (const auto i : integers) {
        integer_elements.push_back({ValueKind::Constant, 5, static_cast<std::uint32_t>(base.constants.size())});
        base.constants.push_back({5, le_bytes(static_cast<std::uint64_t>(i), 8)});
    }
    const neura_view_u8 view{bytes.data(), bytes.size()};
    const neura_bytes byte_view{bytes.data(), bytes.size()};
    const neura_view_i64 integer_view{integers.data(), integers.size()};
    struct Case {
        const char* label;
        nvr::KernelEntry kernel;
        std::uint32_t collection;
        bool bytes;
        std::uint32_t expected;
    };
    for (const auto& c : {Case{"hash.list_u8 of a uint8 list", {"neura.hash.list_u8", 1, {2}, 3}, 2, true,
                               neura_k_hash_list_u8(view)},
                          Case{"hash.list_u8 of a uint8 array", {"neura.hash.list_u8", 1, {4}, 3}, 4, true,
                               neura_k_hash_list_u8(view)},
                          Case{"crc32 of a uint8 list", {"neura.digest.crc32", 1, {2}, 3}, 2, true,
                               neura_k_digest_crc32(byte_view)},
                          Case{"hash.list_i64 of an int64 list", {"neura.hash.list_i64", 1, {6}, 3}, 6, false,
                               neura_k_hash_list_i64(integer_view)}}) {
        auto image = base;
        image.kernels = {c.kernel};
        image.functions = {kernel_function(c.collection, 3, c.bytes ? byte_elements : integer_elements,
                                           {{ValueKind::Slot, c.collection, 0}})};
        add_entry(image);
        image = nvr::load(nvr::encode(image));
        const auto run = run_kernel_image(image, c.collection, false);
        check(run.event.kind == nvm::Event::Kind::Completed, std::string(c.label) + ": " + describe_event(run.event, image));
        check_equal(run.event.result, std::uint64_t{c.expected}, std::string(c.label) + ": the kernel's result");
        check_equal(run.in_place, std::uint64_t{1}, std::string(c.label) + ": the view is passed in place");
    }
}

NEURA_TEST(heap, utf8_conversion_preserves_a_dying_source_and_both_allocation_limits) {
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Bool}, {Kind::Text}, {Kind::Unsigned, 8}, {Kind::List, 0, 3},
                   {Kind::Object, 0, 0}, {Kind::Unsigned, 64}};
    image.layouts = {{nvr::absent, {1, 2}}};
    image.graphs = {nvr::Graph{}};
    image.constants = {{6, le_bytes(128, 8)}, {3, {'x'}}};
    // The assignment overwrites the only slot holding the 128 input bytes
    // before the state allocation can collect. Its empty replacement costs
    // one cell. The result text costs 129 cells and the box three more.
    const nvr::Value source{ValueKind::Slot, 4, 0}, spare{ValueKind::Slot, 4, 1};
    auto convert = state_block(Op::TextFromUtf8, 3, 2, {source});
    convert.exits[0].assignments = {{0, spare}};
    nvr::Function function;
    function.result_type = 6;
    function.frame_types = {4, 4, 5, 2, 6};
    function.blocks = {state_block(Op::RepeatCollection, 1, 0, {{ValueKind::Constant, 6, 0}, {ValueKind::Constant, 3, 1}}, 4),
                       state_block(Op::AllocateCollection, 2, 1, {}, 4), std::move(convert),
                       state_block(Op::ReadField, 4, 3, {{ValueKind::Slot, 5, 2}}, 1),
                       state_block(Op::ReadLength, 5, 4, {{ValueKind::Slot, 2, 3}}),
                       return_block({{ValueKind::Slot, 6, 4}})};
    image.functions = {std::move(function)};
    add_entry(image);
    image = nvr::load(nvr::encode(image));
    for (const bool valid : {true, false}) {
        image.constants[1].payload[0] = valid ? 'x' : 0xff;
        for (std::uint8_t tier = 0; tier <= 2; ++tier) {
            for (const auto handles : {2U, 3U, 4U}) {
                for (const auto cells : {132U, 133U}) {
                    nvm::RunLimits limits;
                    limits.tier = tier;
                    limits.max_handles = handles;
                    limits.max_heap_cells = cells;
                    nvm::Execution run(image, 0, std::span<const std::uint64_t>{}, limits);
                    const auto event = run.advance();
                    if (handles < 4 || (valid && cells < 133)) {
                        check(event.kind == nvm::Event::Kind::Trapped && event.trap.block == 2,
                              "conversion traps at the state exit");
                        check(event.trap.kind == (handles < 4 ? nvm::TrapKind::HandleLimit : nvm::TrapKind::HeapLimit),
                              "conversion reports the original resource");
                    } else {
                        check(event.kind == nvm::Event::Kind::Completed, describe_event(event, image));
                        check_equal(event.result, valid ? std::uint64_t{128} : std::uint64_t{0}, "text byte length");
                    }
                }
            }
        }
    }
}

NEURA_TEST(heap, a_repeated_utf8_snapshot_observes_a_same_length_mutation) {
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Bool}, {Kind::Text}, {Kind::Unsigned, 8}, {Kind::List, 0, 3},
                   {Kind::Object, 0, 0}, {Kind::Unsigned, 64}};
    image.layouts = {{nvr::absent, {1, 2}}};
    image.graphs = {nvr::Graph{}};
    image.constants = {{6, le_bytes(64, 8)}, {3, {'x'}}, {6, le_bytes(0, 8)}, {3, {0xff}}};
    const nvr::Value source{ValueKind::Slot, 4, 0}, result{ValueKind::Slot, 5, 1};
    nvr::Function function;
    function.result_type = 1;
    function.frame_types = {4, 5, 1};
    function.blocks = {state_block(Op::RepeatCollection, 1, 0, {{ValueKind::Constant, 6, 0}, {ValueKind::Constant, 3, 1}}, 4),
                       state_block(Op::TextFromUtf8, 2, 1, {source}),
                       state_block(Op::TextFromUtf8, 3, 1, {source}),
                       state_block(Op::WriteElement, 4, nvr::absent, {source, {ValueKind::Constant, 6, 2}, {ValueKind::Constant, 3, 3}}),
                       state_block(Op::TextFromUtf8, 5, 1, {source}),
                       state_block(Op::ReadField, 6, 2, {result}), return_block({{ValueKind::Slot, 1, 2}})};
    image.functions = {std::move(function)};
    add_entry(image);
    image = nvr::load(nvr::encode(image));
    for (int repeat = 0; repeat < 2; ++repeat) {
        nvm::Execution run(image, 0, std::span<const std::uint64_t>{});
        const auto event = run.advance();
        check(event.kind == nvm::Event::Kind::Completed, describe_event(event, image));
        check_equal(event.result, std::uint64_t{0}, "an indexed write invalidates the previous byte proof");
        check_equal(run.text_allocations(), std::uint64_t{3}, "three logical text allocations");
        check_equal(run.text_bytes_copied(), std::uint64_t{64}, "only the first valid snapshot copies bytes");
    }
}

NEURA_TEST(heap, writable_kernel_views_are_copied_and_written_back_on_success_only) {
    // types: 0 void, 1 int64, 2 List<int64>, 3 text
    nvr::Image base;
    base.types = {{Kind::Void}, {Kind::Signed, 64}, {Kind::List, 0, 1}, {Kind::Text}};
    base.graphs = {nvr::Graph{}};
    std::vector<nvr::Value> elements;
    for (const std::int64_t v : {9, -1, 7, 0, 3}) {
        elements.push_back({ValueKind::Constant, 1, static_cast<std::uint32_t>(base.constants.size())});
        base.constants.push_back({1, le_bytes(static_cast<std::uint64_t>(v), 8)});
    }
    const auto text = static_cast<std::uint32_t>(base.constants.size());
    base.constants.push_back({3, {'a', ',', 'b'}});
    base.constants.push_back({3, {}});
    base.constants.push_back({1, le_bytes(10, 8)});

    auto sort = base;
    sort.kernels = {{"neura.sort.i64", 1, {2}, 0}};
    sort.functions = {kernel_function(2, 0, elements, {{ValueKind::Slot, 2, 0}})};
    add_entry(sort);
    sort = nvr::load(nvr::encode(sort));
    const auto sorted = run_kernel_image(sort, 2, true);
    check(sorted.event.kind == nvm::Event::Kind::Completed, "sort: " + describe_event(sorted.event, sort));
    const auto bits = [](std::int64_t v) { return static_cast<std::uint64_t>(v); };
    check(sorted.collection == std::vector<std::uint64_t>{bits(-1), 0, 3, 7, 9}, "sort writes the list back");
    check_equal(sorted.in_place, std::uint64_t{0}, "a writable view is copied");

    // An empty separator traps after the offsets were packed: the list
    // keeps its elements.
    auto split = base;
    split.kernels = {{"neura.text.split", 1, {3, 3, 1, 2}, 1}};
    split.functions = {kernel_function(2, 1, elements,
                                       {{ValueKind::Constant, 3, text}, {ValueKind::Constant, 3, text + 1},
                                        {ValueKind::Constant, 1, text + 2}, {ValueKind::Slot, 2, 0}})};
    add_entry(split);
    split = nvr::load(nvr::encode(split));
    const auto failed = run_kernel_image(split, 2, false);
    check(failed.event.kind == nvm::Event::Kind::Trapped && failed.event.trap.kind == nvm::TrapKind::Program,
          "split: " + describe_event(failed.event, split));
    check(failed.collection == std::vector<std::uint64_t>{9, bits(-1), 7, 0, 3}, "a failed kernel leaves the list unchanged");
    check_equal(failed.in_place, std::uint64_t{2}, "the two texts are passed in place, the offsets are copied");
}

NEURA_TEST(heap, narrow_collections_through_state_operations) {
    // For each narrow element type: allocate a list of boundary values,
    // append past several growth steps, write, remove, and read it back
    // through the debugger; and repeat a value into an array.
    struct Element {
        nvr::Type type;
        std::vector<std::uint64_t> values;
    };
    const auto max = ~std::uint64_t{0};
    for (const auto& element : {Element{{Kind::Signed, 8}, {0x80, 0x7f, 0xff, 0}},
                                Element{{Kind::Unsigned, 8}, {0xff, 0x80, 1}},
                                Element{{Kind::Signed, 16}, {0x8000, 0x7fff, 0xffff, 1}},
                                Element{{Kind::Signed, 32}, {0x8000'0000, 0x7fff'ffff, 0xffff'ffff, 1}},
                                Element{{Kind::Float, 32}, {0x3f80'0000, 0xffff'ffff, 0x8000'0000}},
                                Element{{Kind::Bool}, {1, 0}},
                                Element{{Kind::Unsigned, 64}, {max, 0x8000'0000'0000'0000ULL, 1}}}) {
        const auto width = element.type.kind == Kind::Bool ? 8U : element.type.width;
        const auto what = std::string("element of ") + std::to_string(width) + " bits, kind " +
                          std::to_string(static_cast<int>(element.type.kind));
        // types: 0 void, 1 element, 2 List<element>, 3 uint64, 4 element[]
        nvr::Image image;
        image.types = {{Kind::Void}, element.type, {Kind::List, 0, 1}, {Kind::Unsigned, 64}, {Kind::Array, 0, 1}};
        image.graphs = {nvr::Graph{}};
        std::vector<nvr::Value> values;
        for (const auto v : element.values) {
            values.push_back({ValueKind::Constant, 1, static_cast<std::uint32_t>(image.constants.size())});
            image.constants.push_back({1, le_bytes(v, width / 8)});
        }
        const auto index = [&](std::uint64_t i) {
            image.constants.push_back({3, le_bytes(i, 8)});
            return nvr::Value{ValueKind::Constant, 3, static_cast<std::uint32_t>(image.constants.size() - 1)};
        };
        const nvr::Value list{ValueKind::Slot, 2, 0};
        std::vector<std::uint64_t> expected = element.values;
        nvr::Function function;
        function.result_type = 2;
        function.frame_types = {2, 4};
        function.blocks.push_back(state_block(Op::AllocateCollection, 1, 0, values, 2));
        for (std::uint32_t i = 0; i < 40; ++i) {
            const auto v = i % values.size();
            function.blocks.push_back(state_block(Op::AppendElement, i + 2, nvr::absent, {list, values[v]}));
            expected.push_back(element.values[v]);
        }
        auto next = static_cast<std::uint32_t>(function.blocks.size()) + 1;
        function.blocks.push_back(state_block(Op::WriteElement, next++, nvr::absent, {list, index(5), values[0]}));
        expected[5] = element.values[0];
        function.blocks.push_back(state_block(Op::RemoveElement, next++, nvr::absent, {list, index(0)}));
        expected.erase(expected.begin());
        function.blocks.push_back(
            state_block(Op::RepeatCollection, next++, 1, {index(3), values[values.size() - 1]}, 4));
        function.blocks.push_back(return_block({list}));
        image.functions = {std::move(function)};
        add_entry(image);
        image = nvr::load(nvr::encode(image));
        nvm::Execution execution(image, std::uint32_t{0}, std::span<const std::uint64_t>{});
        const auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::Completed, what + ": " + describe_event(event, image));
        std::vector<std::uint64_t> read;
        for (const auto& child : execution.debug_children(2, event.result, 0, 1000)) read.push_back(child.bits);
        check(read == expected, what + ": every element reads back its bits");
        // The list holds 1 + n + 40 cells after the appends and one fewer
        // after the removal; the array of 3 then adds 4.
        check_equal(execution.peak_heap_cells(), std::uint64_t{element.values.size() + 44},
                    what + ": cells count one per element");
    }
}

namespace {

// One run of a source fixture with its console captured, and what the
// collector did. With `watch`, the run is at tier 0 and every block checks
// the collection point against the limit and the live size.
struct Observed {
    nvm::Event event;
    std::string output;
    std::uint64_t collections = 0;
    std::uint64_t evictions = 0;
    bool next_within_limit = true;
    bool live_above_next = false;
};

Observed observe(const nvr::Image& image, nvm::RunLimits limits, const std::vector<std::string>& arguments,
                 bool watch = false) {
    CapturingConsole console;
    Observed observed;
    const nvm::Execution* current = nullptr;
    if (watch) {
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        const auto maximum = limits.max_heap_cells;
        limits.block_observer = [&observed, &current, maximum](std::uint32_t, std::uint32_t) {
            if (current == nullptr) return;
            const auto next = current->next_collection();
            if (next > maximum) observed.next_within_limit = false;
            if (current->live_heap_cells() > next) observed.live_above_next = true;
        };
    }
    nvm::Execution execution(image, arguments, limits);
    current = &execution;
    for (;;) {
        auto event = execution.advance();
        if (event.kind == nvm::Event::Kind::HostRequest) {
            execution.complete(console.invoke(event.request));
            continue;
        }
        if (event.kind == nvm::Event::Kind::Poll || event.kind == nvm::Event::Kind::Cancel) continue;
        observed.event = event;
        break;
    }
    observed.output = console.output();
    observed.collections = execution.collections();
    observed.evictions = execution.soft_evictions();
    return observed;
}

bool completed(const Observed& run) {
    return run.event.kind == nvm::Event::Kind::Completed && run.event.status == 0;
}

bool heap_trap(const Observed& run) {
    return run.event.kind == nvm::Event::Kind::Trapped && run.event.trap.kind == nvm::TrapKind::HeapLimit;
}

// The tiers a backend test can choose: 0, 1 and 2 without native code, and 2
// with it where this host supports it. Tier 3 is chosen per process
// (NEURA_TIER3); tests/pointer/qualify.py runs it.
std::vector<std::pair<std::string, nvm::RunLimits>> tier_limits() {
    std::vector<std::pair<std::string, nvm::RunLimits>> tiers;
    for (std::uint8_t tier = 0; tier <= 2; ++tier) {
        nvm::RunLimits limits;
        limits.tier = tier;
        limits.jit = jit::Mode::Off;
        tiers.emplace_back("tier " + std::to_string(tier), limits);
    }
    if (jit::native::supported()) {
        nvm::RunLimits limits;
        limits.tier = 2;
        limits.jit = jit::Mode::On;
        tiers.emplace_back("tier 2 native", limits);
    }
    return tiers;
}

// The smallest max_heap_cells at which the run completes, by bisection; a
// run that completes in a heap completes in every larger one.
std::uint64_t smallest_heap(const nvr::Image& image, nvm::RunLimits limits, const std::vector<std::string>& arguments) {
    std::uint64_t low = 64;
    std::uint64_t high = std::uint64_t{1} << 20;
    limits.max_heap_cells = high;
    check(completed(observe(image, limits, arguments)), "the run completes in a large heap");
    while (high - low > 1) {
        const auto middle = low + (high - low) / 2;
        limits.max_heap_cells = middle;
        if (completed(observe(image, limits, arguments))) {
            high = middle;
        } else {
            low = middle;
        }
    }
    return high;
}

} // namespace

// The semantic heap limit with soft eviction: a request traps
// exactly when the cells reachable at it, once every soft-only target is
// dropped, plus the request exceed the limit. So the smallest heap a run
// completes in is the same in every tier, whatever garbage was collected
// before, and one cell less traps with HeapLimit. Every path that adds cells
// checks them first (ensure_heap_cells): the scheduler's scope, task,
// channel, timer and guard records before the operation, and an append run
// stops at the collection point. So at every block the live size is at most
// the collection point, which is at most the limit, also while 200 tasks
// and 40 nested scopes are open ("spawn", "scope").
NEURA_TEST(heap, semantic_heap_limit_holds_with_soft_eviction) {
    const auto image = build_program({environment.source_dir / "tests" / "pointer" / "heap-limit.nra"});
    std::map<std::string, std::uint64_t> smallest;
    for (const auto* mode : {"plain", "churn", "spawn", "mixed", "scope", "cache", "owned"}) {
        const std::vector<std::string> arguments{mode};
        std::optional<std::uint64_t> agreed;
        std::optional<std::string> output;
        for (auto [name, base] : tier_limits()) {
            // Churn takes steps, so with a short quantum it would move where
            // the spawning loop is switched out, and with it how many task
            // records are live at once: a schedule difference, not a
            // collection one. A quantum longer than the run keeps the
            // schedule the same in every mode.
            base.task_quantum = std::uint64_t{1} << 40;
            const auto what = std::string(mode) + " at " + name;
            const auto cells = smallest_heap(image, base, arguments);
            if (agreed) check_equal(cells, *agreed, what + ": the smallest heap is the same in every tier");
            agreed = cells;
            auto limits = base;
            limits.max_heap_cells = cells;
            const auto run = observe(image, limits, arguments);
            check(completed(run), what + " completes in its smallest heap");
            check(run.collections > 0, what + ": a collection ran");
            if (output) check_equal(run.output, *output, what + ": the output is the same in every tier");
            output = run.output;
            check_equal(run.evictions, std::uint64_t{std::string_view(mode) == "cache" ? 1U : 0U},
                        what + ": only the soft-only target is evicted");
            limits.max_heap_cells = cells - 1;
            check(heap_trap(observe(image, limits, arguments)), what + ": one cell less traps with HeapLimit");
        }
        smallest[mode] = *agreed;
        nvm::RunLimits limits;
        limits.max_heap_cells = *agreed;
        limits.task_quantum = std::uint64_t{1} << 40;
        const auto watched = observe(image, limits, arguments, true);
        check(completed(watched), std::string(mode) + " completes while watched");
        check(watched.next_within_limit, std::string(mode) + ": the collection point never exceeds the limit");
        check(!watched.live_above_next, std::string(mode) + ": no path adds cells past the collection point");
    }
    check_equal(smallest["churn"], smallest["plain"], "collected garbage does not change the smallest heap");
    check_equal(smallest["mixed"], smallest["spawn"], "nor does it after the scheduler records");
    check_equal(smallest["scope"], smallest["plain"], "closed scopes and finished tasks leave no cells");
    // Eviction drops the soft-only target, so the soft run needs only the
    // plain run's heap and the cleared cell; an owned target needs room.
    check(smallest["cache"] >= smallest["plain"] && smallest["cache"] < smallest["plain"] + 16,
          "the soft run fits where the plain run does, apart from the soft cell");
    check(smallest["owned"] > smallest["plain"] + 400, "a target that an owner claim holds is not evicted");
}

// Neura0.3.1.md section 6.3, item 13: collections run between and inside
// AtomicPointer swap, compare_exchange and store sequences, while their old
// targets and claims become unreachable, in a heap only just large enough.
// Every tier completes with the same output, repeated runs are identical,
// and one cell less traps.
NEURA_TEST(heap, atomic_pointer_sequences_survive_collections) {
    const auto image = build_program({environment.source_dir / "tests" / "pointer" / "atomic-collections.nra"});
    for (const auto& arguments : {std::vector<std::string>{}, std::vector<std::string>{"tasks"}}) {
        const auto mode = arguments.empty() ? std::string("one task") : std::string("four tasks");
        for (const auto quantum : {std::uint64_t{1}, std::uint64_t{1024}}) {
            std::optional<std::uint64_t> agreed;
            std::optional<std::string> output;
            for (auto [name, limits] : tier_limits()) {
                const auto what = mode + ", quantum " + std::to_string(quantum) + ", " + name;
                limits.task_quantum = quantum;
                const auto cells = smallest_heap(image, limits, arguments);
                if (agreed) check_equal(cells, *agreed, what + ": the smallest heap is the same in every tier");
                agreed = cells;
                limits.max_heap_cells = cells;
                const auto first = observe(image, limits, arguments);
                const auto second = observe(image, limits, arguments);
                check(completed(first), what + " completes");
                // Each of the 1000 rounds per task allocates at least a new
                // Version, its payload text, a SharedPointer and its group,
                // far more than the heap holds, so collections ran.
                check(first.collections > 10, what + ": collections ran during the sequences");
                check_equal(second.output, first.output, what + ": a repeated run is identical");
                check_equal(second.collections, first.collections, what + ": and collects at the same points");
                if (output) check_equal(first.output, *output, what + ": the output is the same in every tier");
                output = first.output;
                limits.max_heap_cells = cells - 1;
                check(heap_trap(observe(image, limits, arguments)), what + ": one cell less traps with HeapLimit");
            }
        }
    }
}

} // namespace neura::testing
