// The executor's use of the heap: the element width every allocating path
// declares, and what an allocation in flight keeps reachable when it
// collects (docs/runtime/NVM.md, "Garbage collection").

#include "fixtures.hpp"
#include "decompiler/assembly.hpp"
#include "jit/tier3_native.hpp"
#include "kernels/kernel_table.hpp"
#include "nvm/heap.hpp"
#include "nvm/kernel_call.hpp"
#include "nvm/parallel_scheduler.hpp"
#include "nvm/providers.hpp"

#include "neura_digest.h"
#include "neura_hash.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <vector>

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

// What an answer costs, by the documented rule and not against another tier,
// since every tier builds answers in the same code: a list or tuple holds one
// cell and one per element, a text one and one per byte, each is one handle,
// and a collection comes before the allocation that would take the live
// cells past the collection point.
NEURA_TEST(heap, host_answers_count_their_handles_and_cells_and_collect_when_due) {
    if (std::getenv("NEURA_GC_WINDOW")) return; // It replaces the windows below.
    // types: 0 void, 1 int32, 2 text, 3 text[], 4 int16,
    // 5 object (layout 0: int16, text), 6 List<object>, 7 uint32
    constexpr std::size_t requests = 12;
    nvr::Image image;
    image.types = {{Kind::Void},      {Kind::Signed, 32},   {Kind::Text},       {Kind::Array, 0, 2},
                   {Kind::Signed, 16}, {Kind::Object, 0, 0}, {Kind::List, 0, 5}, {Kind::Unsigned, 32}};
    image.layouts = {{nvr::absent, {4, 2}}};
    image.graphs = {nvr::Graph{}};
    image.constants = {{1, {0, 0, 0, 0}}};
    image.imports = {{"test.rows", 1, {}, 6, 7}};
    const auto program = [&](bool hold, std::size_t count) {
        auto result = image;
        nvr::Function entry;
        entry.parameter_count = 1;
        entry.result_type = 1;
        entry.frame_types = {3, 7};
        entry.frame_types.resize(2 + requests, 6);
        for (std::uint32_t i = 0; i < count; ++i) {
            nvr::Exit exit;
            exit.kind = nvr::ExitKind::Host;
            exit.target = 0;
            exit.result_slot = hold ? 2 + i : 2; // Its own slot, or that of the last answer.
            exit.resume = exit.error_resume = i + 1;
            exit.error_slot = 1;
            entry.blocks.push_back(one_exit(std::move(exit)));
        }
        entry.blocks.push_back(return_block({{ValueKind::Constant, 1, 0}}));
        result.functions = {std::move(entry)};
        return nvr::load(nvr::encode(result));
    };
    nvm::HostValue rows;
    const std::vector<std::string> texts{"word", "", "a longer text"};
    std::vector<std::uint64_t> allocations; // In order: the parts of an entry before the entry.
    for (const auto& text : texts) {
        nvm::HostValue bytes, row;
        bytes.bytes = text;
        row.elements = {scalar(7), bytes};
        rows.elements.push_back(row);
        allocations.push_back(1 + text.size());
        allocations.push_back(1 + 2);
    }
    allocations.push_back(1 + texts.size());
    std::uint64_t answer = 0;
    for (const auto cells : allocations) answer += cells;
    const std::vector<nvm::HostCompletion> answers(requests, nvm::HostCompletion::ok(rows));

    nvm::RunLimits serial;
    serial.gc = nvm::GCMode::Serial;
    const auto run = [&](const nvr::Image& program_image, const nvm::RunLimits& limits) {
        return finish(program_image, limits, {}, answers);
    };
    const auto traps = [&](const Finished& ended, nvm::TrapKind kind) {
        return ended.event.kind == nvm::Event::Kind::Trapped && ended.event.trap.kind == kind;
    };
    const auto none = run(program(true, 0), serial);
    const auto held = program(true, requests);
    const auto all = run(held, serial);
    check(all.event.kind == nvm::Event::Kind::Completed, describe(all, held));
    check_equal(all.live, none.live + requests * answer, "the cells of the answers");
    check_equal(all.peak, all.live, "the peak without garbage");
    std::uint64_t first_handles = 0;
    for (const auto& entry : none.entries) first_handles = std::max<std::uint64_t>(first_handles, entry.handle);

    // One handle or one cell less than the answers need, of whatever kind the
    // entry is that no longer fits.
    for (std::size_t kept = 0; kept <= allocations.size(); ++kept) {
        const auto label = std::to_string(kept) + " entries of the last answer";
        auto limits = serial;
        limits.max_handles = static_cast<decltype(limits.max_handles)>(first_handles + (requests - 1) * allocations.size() + kept);
        const auto by_handles = run(held, limits);
        std::uint64_t cells = none.live + (requests - 1) * answer;
        for (std::size_t i = 0; i < kept; ++i) cells += allocations[i];
        limits = serial;
        limits.max_heap_cells = cells;
        const auto by_cells = run(held, limits);
        if (kept == allocations.size()) {
            check(by_handles.event.kind == nvm::Event::Kind::Completed, label + " fit the handles: " + describe(by_handles, held));
            check(by_cells.event.kind == nvm::Event::Kind::Completed, label + " fit the cells: " + describe(by_cells, held));
        } else {
            check(traps(by_handles, nvm::TrapKind::HandleLimit), label + ", handles: " + describe(by_handles, held));
            check(traps(by_cells, nvm::TrapKind::HeapLimit), label + ", cells: " + describe(by_cells, held));
            check_equal(by_handles.live, cells, label + " are live at the handle limit");
        }
    }

    // Every answer replaces the last, which is garbage once it has.
    const auto replaced = program(false, requests);
    std::size_t collected = 0;
    for (std::uint64_t window = 2 * answer + none.live; window < 5 * answer; ++window) {
        auto limits = serial;
        limits.soft_heap_window = window;
        std::uint64_t live = none.live, peak = none.live, next = window;
        for (std::size_t request = 0; request < requests; ++request) {
            std::uint64_t building = 0;
            for (const auto cells : allocations) {
                if (live + cells > next) {
                    live = none.live + (request > 0 ? answer : 0) + building;
                    next = live + std::max(window, live / 2);
                    ++collected;
                }
                live += cells;
                building += cells;
                peak = std::max(peak, live);
            }
        }
        const auto ended = run(replaced, limits);
        const auto label = "a window of " + std::to_string(window);
        check(ended.event.kind == nvm::Event::Kind::Completed, label + ": " + describe(ended, replaced));
        check_equal(ended.peak, peak, label + ": the peak");
        check_equal(ended.live, live, label + ": the cells left");
    }
    check(collected > 0, "runs collect while an answer is built");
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
    nvm::Execution execution(image, std::uint32_t{0}, std::span<const std::uint64_t>{});
    KernelRun run;
    run.event = execution.advance();
    run.in_place = execution.debug_kernel_views_in_place();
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

NEURA_TEST(heap, writable_kernel_views_are_written_in_place_on_success_only) {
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
    check(sorted.collection == std::vector<std::uint64_t>{bits(-1), 0, 3, 7, 9}, "sort writes the list");
    check_equal(sorted.in_place, std::uint64_t{1}, "a writable view is passed in place");

    // An empty separator traps: the list keeps its elements.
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
    check_equal(failed.in_place, std::uint64_t{3}, "the two texts and the offsets are passed in place");
}

// A run of appends may read the list that it appends to, whose buffer it moves.
NEURA_TEST(heap, a_byte_run_of_a_list_onto_itself_reads_the_buffer_it_grew) {
    for (const std::size_t length : {64, 100, 5'000, 300'000}) {
        nvm::Heap heap;
        auto bytes = nvm::Heap::Builder::collection(nvm::EntryKind::List, 1, nvm::ElementWidth::W1);
        for (std::size_t i = 0; i < length; ++i) bytes.push((i * 7 + i / 256) & 0xffU);
        const auto list = heap.find(heap.create(std::move(bytes)));
        // Twice, so that a buffer with room to spare grows too.
        for (int round = 0; round < 2; ++round) {
            const auto before = heap.length(list);
            heap.append_byte_run(list, list, 0, static_cast<std::uint8_t>(heap.element(list, 0)), before);
            check_equal(heap.length(list), 2 * before, "the list's length");
            for (std::size_t i = 0; i < before; ++i) {
                check_equal(heap.element(list, before + i), heap.element(list, i), "byte " + std::to_string(i) + " of " + std::to_string(before));
                check_equal(heap.element(list, i), std::uint64_t{(i % length * 7 + i % length / 256) & 0xffU}, "the bytes before it");
            }
        }
    }
}

namespace {

// A kernel call outside a run: what it asks of its caller, in order.
struct KernelCaller {
    struct Stopped {};

    nvr::Image image;
    nvm::Heap heap;
    nvm::detail::KernelScratch scratch;
    std::vector<std::string> events;
    bool stop_at_charge = false;

    // types: 0 void, 1 text, 2 uint8, 3 List<uint8>, 4 int32, 5 int64, 6 to
    // 9 outcomes without a value and with one of type 1, 3 and 5
    KernelCaller() {
        image.types = {{Kind::Void},     {Kind::Text},      {Kind::Unsigned, 8}, {Kind::List, 0, 2}, {Kind::Signed, 32},
                       {Kind::Signed, 64}, {Kind::Object, 0, 0}, {Kind::Object, 0, 1}, {Kind::Object, 0, 2}, {Kind::Object, 0, 3}};
        for (const auto& fields : {std::vector<std::uint32_t>{4, 5}, {4, 5, 1}, {4, 5, 3}, {4, 5, 5}}) {
            nvr::Layout layout;
            layout.fields = fields;
            image.layouts.push_back(layout);
        }
        heap.track_gc_writes();
    }

    std::uint64_t text(std::string_view text) { return heap.create_text(nvm::EntryKind::Text, 1, text); }

    static std::uint32_t result_type(const kernels::Binding& binding) {
        using kernels::ResultShape;
        const auto value = binding.value_kind;
        const std::uint32_t type = value == kernels::Kind::OutText ? 1 : value == kernels::Kind::OutBytes ? 3 : 5;
        if (binding.result != ResultShape::Outcome) return type;
        return value == kernels::Kind::Status ? 6 : type == 1 ? 7 : type == 3 ? 8 : 9;
    }

    // Runs kernel `info` and says what happened, with its result spelled out.
    std::vector<std::string> call(const kernels::KernelInfo& info, const std::vector<std::uint64_t>& arguments, bool general) {
        const auto binding = kernels::plan_binding(info);
        check(binding.problem == nullptr, std::string(info.name) + " can be bound");
        image.kernels = {{info.name, info.version, {}, result_type(binding)}};
        nvr::Exit exit;
        exit.arguments.resize(arguments.size());
        events.clear();
        const auto roots_of = [](auto roots) {
            std::string text;
            for (const auto root : roots) text += root != 0 ? " root" : " nothing";
            return text;
        };
        const auto shown = [&](std::uint64_t handle) {
            const auto item = heap.find(handle);
            return "'" + std::string(heap.kind(item) == nvm::EntryKind::Text ? heap.text(item) : elements(handle)) + "'";
        };
        const auto plan = nvm::detail::plan_kernel(image, image.kernels[0], binding);
        scratch.general_only = general;
        const auto views = scratch.views_in_place;
        const auto direct = scratch.direct_calls;
        const auto each_list = [&](auto&& visit) {
            for (std::size_t a = 0; a < arguments.size(); ++a) {
                const auto kind = info.params[binding.arguments[a]];
                if (!kernels::scalar_kind(kind) && kind != kernels::Kind::Text) visit(arguments[a]);
            }
        };
        each_list([&](std::uint64_t list) { heap.clear_gc_dirty(heap.find(list)); });
        try {
            const auto result = nvm::detail::call_kernel(image, heap, plan, scratch, exit, arguments,
                [&](std::uint64_t handle, std::uint32_t) { return heap.find(handle); },
                [&](std::uint64_t cost) {
                    events.push_back("charge " + std::to_string(cost));
                    if (stop_at_charge) throw Stopped{};
                },
                [&](nvm::EntryKind kind, std::uint32_t type, std::string_view value, auto roots) {
                    const auto handle = heap.create_text(kind, type, value);
                    events.push_back("text of type " + std::to_string(type) + " " + shown(handle) + roots_of(roots));
                    return handle;
                },
                [&](std::uint32_t type, std::string_view value, auto roots) {
                    const auto handle = heap.create_byte_collection(nvm::EntryKind::List, type, value);
                    events.push_back("list of type " + std::to_string(type) + " " + shown(handle) + roots_of(roots));
                    return handle;
                },
                [&](std::uint32_t layout, std::span<const std::uint64_t> fields, auto roots) {
                    auto text = "object of layout " + std::to_string(layout) + ":";
                    const bool reference = layout == 1 || layout == 2;
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        text += " " + (i == 2 && reference ? shown(fields[i]) : std::to_string(fields[i]));
                    }
                    events.push_back(text + roots_of(roots));
                    return std::uint64_t{0};
                },
                [&](nvm::TrapKind kind, std::string text = {}, std::uint32_t reason = 0) {
                    events.push_back("trap " + std::to_string(static_cast<int>(kind)) + " " + text + " " + std::to_string(reason));
                    throw Stopped{};
                });
            const bool reference = binding.result == kernels::ResultShape::Text || binding.result == kernels::ResultShape::Bytes;
            events.push_back("result " + (reference ? shown(result) : std::to_string(result)));
        } catch (const Stopped&) {
        }
        // The planned route also passes the lists that the kernel writes in place.
        const auto written = std::ranges::count_if(binding.arguments, [&](auto p) { return kernels::mut_kind(info.params[p]); });
        events.push_back(std::to_string(scratch.views_in_place - views -
                                        (scratch.direct_calls != direct ? static_cast<std::uint64_t>(written) : 0)) + " read views");
        // The collector hears of each list written, except that a trap in
        // place may have reported one and written nothing.
        const bool trapped = std::ranges::any_of(events, [](const auto& event) { return event.starts_with("trap"); });
        each_list([&](std::uint64_t list) {
            events.push_back(elements(list) + (!trapped && heap.gc_dirty(heap.find(list)) ? " written" : ""));
        });
        return events;
    }

private:
    std::string elements(std::uint64_t handle) const {
        const auto item = heap.find(handle);
        std::string text;
        for (std::size_t i = 0; i < heap.length(item); ++i) text += std::to_string(heap.element(item, i)) + ",";
        return text;
    }
};

std::string joined(const std::vector<std::string>& lines) {
    std::string text;
    for (const auto& line : lines) text += line + "\n";
    return text;
}

// A kernel that does what `scripted` says, and reports what it was given.
struct ScriptedKernel {
    neura_status status = NEURA_OK;
    std::string bytes;
    std::uint64_t reported = 0;
    std::uint64_t needed = 0;
    std::int64_t error_offset = 0;
    std::int64_t number = 0;
    // Where a call says what it was given.
    std::vector<std::string>* events = nullptr;
} scripted;

neura_status scripted_output(void* const* args) {
    auto& out = **static_cast<neura_out_bytes* const*>(args[2]);
    auto& error = **static_cast<std::int64_t* const*>(args[3]);
    scripted.events->push_back("length " + std::to_string(static_cast<const neura_text*>(args[0])->len) + ", capacity " +
                               std::to_string(out.cap) + ", so far " + std::to_string(out.len) + " and " + std::to_string(error));
    if (scripted.needed > out.cap) {
        out.len = scripted.needed;
        return NEURA_NEED_CAPACITY;
    }
    std::copy_n(scripted.bytes.begin(), std::min<std::uint64_t>(scripted.bytes.size(), out.cap), out.data);
    out.len = scripted.reported;
    if (scripted.error_offset != 0) error = scripted.error_offset;
    return scripted.status;
}

neura_status scripted_number(void* const* args) {
    auto& number = **static_cast<std::int64_t* const*>(args[2]);
    auto& error = **static_cast<std::int64_t* const*>(args[3]);
    scripted.events->push_back("so far " + std::to_string(number) + " and " + std::to_string(error));
    if (scripted.number != 0) number = scripted.number;
    if (scripted.error_offset != 0) error = scripted.error_offset;
    return scripted.status;
}

} // namespace

// Every kernel of the table, called by its plan and by invoke_kernel: both
// charge, trap, allocate, write back and return the same.
NEURA_TEST(heap, a_planned_call_of_every_kernel_is_the_general_one) {
    using kernels::Role;
    const std::vector<std::string> contents{"", "7", "-12", "7f", "zz", "Zm9v", "abcdefgh", "a,b,,c", "0123456789abcdef0", "\xc3\xa9t\xc3\xa9",
                                            std::string(70, 'q'), "9223372036854775808"};
    const std::vector<std::uint64_t> numbers{0, 1, 2, 10, 16, 0x7fff'ffff, ~std::uint64_t{0}, 0x4000'0000'0000'0000, 0x7ff8'0000'0000'0000};
    std::size_t direct = 0;
    std::size_t widened = 0;
    for (const auto& info : kernels::kKernels) {
        const auto binding = kernels::plan_binding(info);
        if (binding.problem) continue;
        KernelCaller planned;
        KernelCaller general;
        for (std::size_t round = 0; round < 220; ++round) {
            // Both callers make the same heap entries, so handles agree.
            const auto arguments = [&](KernelCaller& caller) {
                std::vector<std::uint64_t> values;
                for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
                    const auto kind = info.params[binding.arguments[a]];
                    const auto pick = round * (2 * a + 1) + round / 11 + a;
                    const auto& content = contents[pick % contents.size()];
                    if (kind == kernels::Kind::Text) {
                        values.push_back(caller.text(content));
                    } else if (kernels::scalar_kind(kind)) {
                        values.push_back(numbers[pick % numbers.size()] & nvm::detail::kernel_mask(kernels::scalar_width(kind)));
                    } else {
                        const auto width = nvm::detail::element_bytes(kernels::element_kind(kind));
                        auto list = nvm::Heap::Builder::collection(nvm::EntryKind::List, 3, static_cast<nvm::ElementWidth>(width));
                        for (const char c : content) list.push(static_cast<unsigned char>(c));
                        const auto handle = caller.heap.create(std::move(list));
                        if (round % 4 == 3 && width < 8 && !content.empty()) {
                            // Stored wider than the kernel reads.
                            caller.heap.set_element(caller.heap.find(handle), 0, 0x1'0000'0041);
                            ++widened;
                        }
                        values.push_back(handle);
                    }
                }
                caller.stop_at_charge = round % 50 == 49;
                return values;
            };
            const auto expected = joined(general.call(info, arguments(general), true));
            check_equal(joined(planned.call(info, arguments(planned), false)), expected,
                        std::string(info.name) + ", round " + std::to_string(round));
        }
        const bool simple = std::ranges::none_of(std::views::iota(std::size_t{0}, info.param_count), [&](std::size_t p) {
            return info.params[p] == kernels::Kind::State;
        });
        check_equal(planned.scratch.direct_calls > 0, simple, std::string(info.name) + ": its route");
        check_equal(general.scratch.direct_calls, std::uint64_t{0}, std::string(info.name) + ": the general route");
        direct += planned.scratch.direct_calls;
    }
    check(direct > 5000 && widened > 100, "calls take the planned route, and some lists are stored wider");
}

// A kernel that writes one list from another: the second reversed, plus what
// its scratch space held before, which it then uses.
neura_status reversed_sum(void* const* args) {
    const auto& to = *static_cast<const neura_mut_i32*>(args[0]);
    const auto& from = *static_cast<const neura_view_i32*>(args[1]);
    const auto& room = *static_cast<const neura_mut_i32*>(args[2]);
    if (from.len != to.len || room.len != to.len) return NEURA_TRAP_SCRATCH_TOO_SMALL;
    for (std::uint64_t i = 0; i < to.len; ++i) {
        to.data[i] = from.data[from.len - 1 - i] + room.data[i];
        room.data[i] = 1000;
    }
    return NEURA_OK;
}

// A list that a kernel writes is its own storage, except when the kernel gets
// it twice or it is stored wider; the kernel's scratch space starts as zeros.
NEURA_TEST(heap, a_planned_call_writes_a_list_as_the_general_one_does) {
    using KernelKind = kernels::Kind;
    static const char* const names[] = {"to", "from", "room"};
    static const KernelKind params[] = {KernelKind::MutI32, KernelKind::ViewI32, KernelKind::MutI32};
    const kernels::BufferSize buffers[] = {{2, {"to", nullptr, 0, [](const std::uint64_t* args) { return args[0]; }}}};
    kernels::KernelInfo info{};
    info.name = "test";
    info.version = 1;
    info.cost = {"", nullptr, 0, [](const std::uint64_t* args) { return args[0] + args[1] + args[2]; }};
    info.params = params;
    info.param_names = names;
    info.param_count = 3;
    info.result = KernelKind::Status;
    info.buffers = buffers;
    info.buffer_count = 1;
    info.thunk = [](void* const* args, void* result) { *static_cast<neura_status*>(result) = reversed_sum(args); };

    KernelCaller planned;
    KernelCaller general;
    enum class Shape { Two, Same, WideTo, WideFrom, Uneven };
    for (const auto shape : {Shape::Two, Shape::Same, Shape::WideTo, Shape::WideFrom, Shape::Uneven, Shape::Two}) {
        for (const std::size_t length : {0, 1, 2, 5, 40}) {
            const auto once = [&](KernelCaller& caller, bool general_only) {
                const auto list = [&](std::size_t count, std::uint64_t first, bool wide) {
                    auto items = nvm::Heap::Builder::collection(nvm::EntryKind::List, 3, nvm::ElementWidth::W4);
                    for (std::size_t i = 0; i < count; ++i) items.push(first + i);
                    const auto handle = caller.heap.create(std::move(items));
                    if (wide && count != 0) caller.heap.set_element(caller.heap.find(handle), 0, 0x1'0000'0041);
                    return handle;
                };
                const auto to = list(length, 7, shape == Shape::WideTo);
                const auto from = shape == Shape::Same ? to : list(length + (shape == Shape::Uneven ? 1 : 0), 100, shape == Shape::WideFrom);
                return joined(caller.call(info, {to, from}, general_only));
            };
            const auto before = planned.scratch.direct_calls;
            const auto label = "shape " + std::to_string(static_cast<int>(shape)) + ", length " + std::to_string(length);
            check_equal(once(planned, false), once(general, true), label);
            const bool copies = shape == Shape::Same || (length != 0 && (shape == Shape::WideTo || shape == Shape::WideFrom));
            check_equal(planned.scratch.direct_calls - before, copies ? std::uint64_t{0} : std::uint64_t{1}, label + ": its route");
        }
    }
}

// What no kernel of the table does: a text that is not valid UTF-8, a length
// past the buffer, a capacity formula that is too small, and an error after a
// longer success.
NEURA_TEST(heap, a_planned_call_trusts_a_kernel_no_more_than_the_general_one) {
    using KernelKind = kernels::Kind;
    const auto capacity = [](const std::uint64_t* args) { return args[1]; };
    const auto cost = [](const std::uint64_t* args) { return args[0] + 3 + args[2] + args[3]; };
    static const char* const names[] = {"text", "room", "out", "error_offset"};
    const kernels::BufferSize buffers[] = {{2, {"room", nullptr, 0, capacity}}};
    const auto kernel = [&](const KernelKind* params, std::size_t count, neura_kernel_thunk thunk, bool buffered) {
        kernels::KernelInfo info{};
        info.name = "test";
        info.version = 1;
        info.cost = {"", nullptr, 0, cost};
        info.params = params;
        info.param_names = names;
        info.param_count = count;
        info.result = KernelKind::Status;
        info.buffers = buffers;
        info.buffer_count = buffered ? 1 : 0;
        info.thunk = thunk;
        return info;
    };
    const auto output = [](void* const* args, void* result) { *static_cast<neura_status*>(result) = scripted_output(args); };
    const auto number = [](void* const* args, void* result) { *static_cast<neura_status*>(result) = scripted_number(args); };
    static const KernelKind text_params[] = {KernelKind::Text, KernelKind::U64, KernelKind::OutText, KernelKind::ResultI64};
    static const KernelKind bytes_params[] = {KernelKind::Text, KernelKind::U64, KernelKind::OutBytes, KernelKind::ResultI64};
    static const KernelKind number_params[] = {KernelKind::Text, KernelKind::U64, KernelKind::ResultI64, KernelKind::ResultI64};
    const auto text = kernel(text_params, 4, output, true);
    const auto bytes = kernel(bytes_params, 4, output, true);
    const auto integer = kernel(number_params, 4, number, false);

    KernelCaller planned;
    KernelCaller general;
    const auto run = [&](const kernels::KernelInfo& info, std::uint64_t room, const ScriptedKernel& script) {
        const auto once = [&](KernelCaller& caller, bool general_only) {
            scripted = script;
            scripted.events = &caller.events;
            return caller.call(info, {caller.text("four"), room}, general_only);
        };
        const auto before = planned.scratch.direct_calls;
        const auto expected = once(general, true);
        const auto actual = once(planned, false);
        check_equal(joined(actual), joined(expected), "a scripted kernel");
        check_equal(planned.scratch.direct_calls, before + 1, "it takes the planned route");
        return joined(actual);
    };
    const auto has_line = [](const std::string& lines, const std::string& part, bool expected = true) {
        check_equal(lines.find(part) != std::string::npos, expected, "'" + part + "' in\n" + lines);
    };
    const auto invalid_text = "trap " + std::to_string(static_cast<int>(nvm::TrapKind::InvalidText));

    // A bad byte anywhere in a text is a trap, and nothing is allocated; a
    // list keeps it.
    for (const std::size_t length : {1, 2, 7, 8, 9, 16, 17, 40}) {
        for (std::size_t at = 0; at < length; ++at) {
            ScriptedKernel script;
            script.bytes = std::string(length, 'x');
            script.reported = length;
            has_line(run(text, 64, script), "result");
            script.bytes[at] = '\xff';
            const auto lines = run(text, 64, script);
            has_line(lines, invalid_text);
            has_line(lines, "text of type", false);
            has_line(run(bytes, 64, script), "255,");
        }
    }
    // A length past the buffer reads the buffer only.
    ScriptedKernel past;
    past.bytes = "abcdef";
    past.reported = 1000;
    has_line(run(text, 6, past), "'abcdef'");
    has_line(run(bytes, 0, past), "''");
    // Once more with the room asked for, charged once, and not a third time.
    ScriptedKernel more;
    more.bytes = "twelve bytes";
    more.reported = more.needed = 12;
    const auto repeated = run(text, 3, more);
    has_line(repeated, "capacity 3, so far 0 and 0");
    has_line(repeated, "capacity 12, so far 0 and 0");
    has_line(repeated, "'twelve bytes'");
    ScriptedKernel liar;
    liar.status = NEURA_NEED_CAPACITY;
    has_line(run(text, 3, liar), "trap");
    // An error after a success with a value, a longer text and an offset.
    ScriptedKernel good;
    good.bytes = "a much longer text than the next";
    good.reported = good.bytes.size();
    good.error_offset = 77;
    good.number = 1234;
    for (const auto* info : {&text, &bytes, &integer}) {
        has_line(run(*info, 64, good), "charge 7");
        auto bad = ScriptedKernel{};
        bad.status = NEURA_ERR_INVALID_CHARACTER;
        bad.bytes = "left";
        bad.reported = 4;
        has_line(run(*info, 64, bad), info == &integer ? "19 0 0" : "19 0 ''");
        bad.error_offset = 5;
        bad.number = 9;
        has_line(run(*info, 64, bad), info == &integer ? "19 5 0" : "19 5 ''");
        for (const auto status : {NEURA_ERR_INVALID_START_BYTE, NEURA_ERR_PARSE_OUT_OF_RANGE}) {
            bad.status = status;
            has_line(run(*info, 64, bad), "trap", false);
        }
        bad.status = NEURA_TRAP_OFFSET_OUT_OF_RANGE;
        has_line(run(*info, 64, bad), neura_kernel_status_message(NEURA_TRAP_OFFSET_OUT_OF_RANGE));
        has_line(run(*info, 64, {}), "0 0 ");
    }
}

// What the call site declares, and what the collection is, are looked at in
// each call and not once for the kernel.
NEURA_TEST(heap, a_planned_call_checks_its_arguments_each_time) {
    // types: 0 void, 1 uint8, 2 List<uint8>, 3 uint32, 4 List<uint8> again, 5
    // object of layout 2, 6 text, 7 uint8[]
    nvr::Image base;
    base.types = {{Kind::Void}, {Kind::Unsigned, 8}, {Kind::List, 0, 1}, {Kind::Unsigned, 32}, {Kind::List, 0, 1},
                  {Kind::Object, 0, 2}, {Kind::Text}, {Kind::Array, 0, 1}};
    base.layouts.resize(8);
    for (auto& layout : base.layouts) layout.fields = {3};
    base.graphs = {nvr::Graph{}};
    base.constants = {{1, {0xff}}, {1, {0x10}}, {3, {0, 0, 0, 0}}, {6, {'a', 'b'}}};
    base.kernels = {{"neura.hash.list_u8", 1, {2}, 3}};
    const nvr::Value byte{ValueKind::Constant, 1, 0};
    const auto kernel = [](std::uint32_t resume, std::uint32_t result, std::uint32_t type, std::uint32_t slot) {
        return state_block(Op::Kernel, resume, result, {{ValueKind::Slot, type, slot}}, 0);
    };
    const auto run = [](const nvr::Image& image, bool general, std::uint64_t max_steps = 1'000'000) {
        nvm::RunLimits limits;
        limits.max_steps = max_steps;
        nvm::Execution execution(image, std::uint32_t{0}, std::span<const std::uint64_t>{}, limits);
        if (general) execution.debug_general_kernel_calls();
        const auto event = execution.advance();
        return std::tuple(describe_event(event, image), event.result, execution.steps(), execution.debug_direct_kernel_calls());
    };
    const auto same = [&](const nvr::Image& image, std::uint64_t direct, const std::string& what) {
        const auto planned = run(image, false);
        const auto general = run(image, true);
        check_equal(std::get<0>(planned), std::get<0>(general), what);
        check_equal(std::get<1>(planned), std::get<1>(general), what + ": the result");
        check_equal(std::get<2>(planned), std::get<2>(general), what + ": the steps");
        check_equal(std::get<3>(planned), direct, what + ": planned calls");
        for (std::uint64_t steps = 1; steps <= std::get<2>(planned); ++steps) {
            const auto stopped = run(image, false, steps);
            const auto expected = run(image, true, steps);
            check_equal(std::get<0>(stopped), std::get<0>(expected), what + " with " + std::to_string(steps) + " steps");
            check_equal(std::get<2>(stopped), std::get<2>(expected), what + " with " + std::to_string(steps) + " steps: steps");
        }
        return planned;
    };

    // Two sites of one kernel, whose lists have the same type at two indexes.
    auto sites = base;
    nvr::Function function;
    function.result_type = 3;
    function.frame_types = {2, 4, 3};
    function.blocks = {state_block(Op::AllocateCollection, 1, 0, {byte, byte}, 2), state_block(Op::AllocateCollection, 2, 1, {byte}, 4),
                       kernel(3, 2, 2, 0), kernel(4, 2, 4, 1), kernel(5, 2, 2, 1), kernel(6, 2, 4, 0),
                       return_block({{ValueKind::Slot, 3, 2}})};
    sites.functions = {function};
    check(std::get<0>(same(sites, 4, "two sites")).find("trap") == std::string::npos, "both types are accepted at both sites");

    // An entry that is no list: an object whose layout has the index of the
    // list's type, an array, and nothing at all. The loader would
    // refuse these images.
    const auto layout = state_block(Op::AllocateObject, 1, 0, {}, 2);
    for (const auto& [label, first] :
         {std::pair{"an object", layout}, std::pair{"an array", state_block(Op::AllocateCollection, 1, 0, {byte}, 7)},
          std::pair{"no entry", state_block(Op::AllocateCollection, 1, nvr::absent, {byte}, 2)}}) {
        auto wrong = base;
        auto& body = wrong.functions.emplace_back();
        body.result_type = 3;
        body.frame_types = {2, 3};
        body.blocks = {first, kernel(2, 1, 2, 0), return_block({{ValueKind::Slot, 3, 1}})};
        const auto event = std::get<0>(run(wrong, false));
        check_equal(event, std::get<0>(run(wrong, true)), label);
        check(event.find("result") == std::string::npos, std::string(label) + " is refused: " + event);
        check_equal(std::get<3>(run(wrong, false)), std::uint64_t{0}, std::string(label) + ": no kernel runs");
    }

    // The first call of a run traps; other runs of the image, before, after
    // and between, are not concerned.
    nvm::RunLimits limits;
    nvm::Execution first(sites, std::uint32_t{0}, std::span<const std::uint64_t>{}, limits);
    const auto expected = run(sites, false);
    limits.max_steps = 3;
    nvm::Execution second(sites, std::uint32_t{0}, std::span<const std::uint64_t>{}, limits);
    check(second.advance().kind == nvm::Event::Kind::Trapped, "a run with three steps stops");
    check_equal(first.advance().result, std::get<1>(expected), "a run beside it goes on");
    check_equal(std::get<1>(run(sites, false)), std::get<1>(expected), "and so does a later one");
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
    std::uint64_t steps = 0;
    std::uint64_t peak = 0;
    std::uint64_t direct_kernels = 0;
    std::uint64_t views_in_place = 0;
};

Observed observe(const nvr::Image& image, nvm::RunLimits limits, const std::vector<std::string>& arguments,
                 bool watch = false, std::optional<std::uint8_t> kernel_fill = {}, bool general_kernels = false) {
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
    if (kernel_fill) execution.debug_fill_kernel_buffers(*kernel_fill, 4096);
    if (general_kernels) execution.debug_general_kernel_calls();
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
    observed.steps = execution.steps();
    observed.peak = execution.peak_heap_cells();
    observed.direct_kernels = execution.debug_direct_kernel_calls();
    observed.views_in_place = execution.debug_kernel_views_in_place();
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

// The soft window (RunLimits::soft_heap_window) decides how often the
// collector runs and nothing else: a run's output, the smallest heap it
// completes in and the heap-limit trap one cell below are the same for a
// window of one cell, the fleet's 256, the default and one larger than the
// run allocates. A larger window collects no more often, and the peak each
// run reports is a limit it completes in.
NEURA_TEST(heap, kernel_results_do_not_depend_on_old_buffer_bytes) {
    // Output buffers are not cleared between kernel calls. Every kernel with
    // an output buffer runs here, with successes and failures, and prints the
    // same whatever the buffers held before.
    const auto path = scratch_path("neura-heap-tests") / "kernel-buffers.nra";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << R"(import Std.Core.Int64 as int64s;
import Std.Core.UInt64 as uint64s;
import Std.Core.Error as error;
import Std.Crypto.Hash.Sha2 as sha2;
import Std.Crypto.Mac.Hmac as hmac;
import Std.Digest.Sha256 as sha256s;
import Std.Encoding.Base64 as base64;
import Std.Encoding.Hex as hex;
import Std.Encoding.Utf8 as utf8;
import Std.Io.Console as console;
import Std.Program as program;
import Std.Text.Strings as strings;
import * from Std.Core.Result;

const show = func(decoded: Result<List<uint8>>) -> string => match (decoded) {
    Result.Ok(value) => value.length.to_string() + ":" + hex.encode(value),
    Result.Err(failure) => "error " + error.message(failure),
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        for (let text in args) {
            let bytes = utf8.encode(text);
            console.print_line(hex.encode(sha256s.of(bytes)));
            console.print_line(hex.encode(hmac.mac<sha2.Sha256>(bytes, bytes)));
            let streamed = sha256s.create();
            streamed.update(bytes);
            console.print_line(hex.encode(streamed.finish()));
            console.print_line(base64.encode(bytes) + " " + base64.encode_unpadded(bytes));
            console.print_line(show(base64.decode(base64.encode(bytes))) + " " + show(base64.decode(text)));
            console.print_line(show(hex.decode(hex.encode(bytes))) + " " + show(hex.decode(text)));
            console.print_line(show(hex.decode(hex.encode(bytes) + "0")));
            console.print_line(strings.to_ascii_lower(text) + strings.to_ascii_upper(text));
            console.print_line("[" + strings.replace(text, "a", "") + "][" + strings.replace(text, "a", "bcd") + "]");
            console.print_line(int64s.to_string_radix(0 - bytes.length as int64, 2) + " " +
                               uint64s.to_string_radix(bytes.length as uint64, 16));
        }
        return program.ExitCode.Ok;
    };
);
)";
    const auto image = build_program({path});
    std::set<std::string> named;
    for (const auto& kernel : image.kernels) named.insert(kernel.name);
    for (const auto& info : kernels::kKernels) {
        for (std::size_t p = 0; p < info.param_count; ++p) {
            if (info.params[p] != kernels::Kind::OutText && info.params[p] != kernels::Kind::OutBytes) continue;
            check(named.contains(info.name), std::string("the program calls ") + info.name);
        }
    }
    const std::vector<std::string> arguments{"", "a", "aaaa", "Zm9v", "00ffA", "a longer text with a few letters in it, and more than a block of 64 bytes"};
    for (const auto& [name, limits] : tier_limits()) {
        const auto zeros = observe(image, limits, arguments, false, std::uint8_t{0});
        check(completed(zeros), std::string(name) + ": completes");
        for (const std::uint8_t fill : {0xAA, 0xFF}) {
            const auto filled = observe(image, limits, arguments, false, fill);
            check(completed(filled), std::string(name) + ": completes with filled buffers");
            check_equal(filled.output, zeros.output, std::string(name) + ": the output with filled buffers");
        }
    }

    // The planned route stops at the same place as the general one at every
    // limit, with the same steps, heap and output before it.
    for (const auto& [name, limits] : tier_limits()) {
        const auto same = [&](const nvm::RunLimits& adjusted, const std::string& where) {
            const auto planned = observe(image, adjusted, arguments);
            const auto general = observe(image, adjusted, arguments, false, {}, true);
            const auto what = std::string(name) + ", " + where;
            const auto text = [&](const Observed& run) {
                return describe_event(run.event, image) + ", " + std::to_string(run.steps) + " steps, " +
                       std::to_string(run.peak) + " cells, " + std::to_string(run.collections) +
                       " collections, " + std::to_string(run.views_in_place) + " views";
            };
            check_equal(text(planned), text(general), what);
            check_equal(planned.output, general.output, what + ": the output");
            check_equal(general.direct_kernels, std::uint64_t{0}, what + ": the switch sends every call the general way");
            return planned;
        };
        const auto whole = same(limits, "no limit");
        check(completed(whole) && whole.direct_kernels > 100, std::string(name) + ": most calls take the planned route");
        const auto steps = whole.steps;
        for (std::uint64_t at = 1; at <= steps + 1; at += at + 40 < steps ? steps / 150 + 1 : 1) {
            auto adjusted = limits;
            adjusted.max_steps = at;
            same(adjusted, std::to_string(at) + " steps");
        }
        const auto smallest = smallest_heap(image, limits, arguments);
        for (std::uint64_t cells = smallest > 300 ? smallest - 300 : 1; cells <= smallest + 20; cells += 4) {
            auto adjusted = limits;
            adjusted.max_heap_cells = cells;
            same(adjusted, std::to_string(cells) + " cells");
        }
        for (const std::uint64_t handles : {40, 80, 120, 160, 200}) {
            auto adjusted = limits;
            adjusted.max_handles = handles;
            same(adjusted, std::to_string(handles) + " handles");
        }
    }

    // The parallel engine's workers have buffers of their own.
    const auto expected = observe(image, tier_limits().front().second, arguments, false, std::uint8_t{0}).output;
    for (const std::size_t workers : {1, 4}) {
        for (const std::uint8_t fill : {0x00, 0xAA, 0xFF}) {
            const auto what = std::to_string(workers) + " workers, buffers filled with " + std::to_string(fill);
            CapturingConsole console;
            nvm::HostRegistry registry;
            registry.add(console);
            const auto bindings = nvm::bind(image, registry);
            nvm::RunLimits limits;
            limits.scheduler_mode = nvm::SchedulerMode::Parallel;
            limits.parallel_config.workers = workers;
            nvm::ParallelScheduler scheduler(image, bindings, arguments, limits);
            scheduler.debug_fill_kernel_buffers(fill, 4096);
            const auto run = scheduler.run();
            check(run.completed, what + ": completes");
            check_equal(console.output(), expected, what + ": the output");
        }
    }
}

NEURA_TEST(heap, the_soft_window_changes_how_often_the_collector_runs_and_nothing_else) {
    const auto image = build_program({environment.source_dir / "tests" / "pointer" / "heap-limit.nra"});
    check_equal(nvm::RunLimits{}.soft_heap_window, std::uint64_t{32768}, "the default window");
    for (const auto* mode : {"plain", "churn", "mixed"}) {
        const std::vector<std::string> arguments{mode};
        std::optional<std::uint64_t> smallest;
        std::optional<std::string> output;
        std::optional<std::uint64_t> collections;
        for (const std::uint64_t window : {std::uint64_t{1}, std::uint64_t{256}, std::uint64_t{32768}, std::uint64_t{1} << 22}) {
            const auto what = std::string(mode) + " with a window of " + std::to_string(window);
            nvm::RunLimits limits;
            limits.soft_heap_window = window;
            limits.task_quantum = std::uint64_t{1} << 40;
            const auto free = observe(image, limits, arguments);
            check(completed(free), what + " completes");
            if (output) check_equal(free.output, *output, what + ": the output");
            output = free.output;
            if (collections) check(free.collections <= *collections, what + ": no more collections than a smaller window");
            collections = free.collections;
            const auto cells = smallest_heap(image, limits, arguments);
            if (smallest) check_equal(cells, *smallest, what + ": the smallest heap");
            smallest = cells;
            limits.max_heap_cells = cells - 1;
            check(heap_trap(observe(image, limits, arguments)), what + ": one cell less traps with HeapLimit");
            const auto watched = [&] {
                auto bounded = limits;
                bounded.max_heap_cells = cells;
                return observe(image, bounded, arguments, true);
            }();
            check(completed(watched) && watched.next_within_limit && !watched.live_above_next,
                  what + ": the collection point stays inside the limit");
        }
        if (std::string_view(mode) == "churn") {
            nvm::RunLimits narrow;
            narrow.soft_heap_window = 1;
            narrow.task_quantum = std::uint64_t{1} << 40;
            check(observe(image, narrow, arguments).collections > *collections,
                  "a window of one cell collects more often than one the run never fills");
            // Under a heap limit the window is at most an eighth of the
            // limit, so a limit below the default window is not the only
            // place the run collects.
            nvm::RunLimits limited;
            limited.task_quantum = std::uint64_t{1} << 40;
            limited.max_heap_cells = *smallest + 4096;
            auto eighth = limited;
            eighth.soft_heap_window = std::max<std::uint64_t>(256, limited.max_heap_cells / 8);
            const auto by_default = observe(image, limited, arguments);
            check(completed(by_default), "churn under a limit below the default window completes");
            check_equal(by_default.collections, observe(image, eighth, arguments).collections,
                        "under a limit the default window is an eighth of the limit");
            check(by_default.collections > *collections,
                  "which collects more often than the window the run never fills");
        }
    }
}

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
