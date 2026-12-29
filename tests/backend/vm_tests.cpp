// Runtime behavior of NVM: graph exit selection, runtime faults, host
// imports and their continuations, resource limits, and determinism.

#include "fixtures.hpp"
#include "allocation_fault.hpp"
#include "decompiler/assembly.hpp"
#include "nvm/tier1.hpp"
#include "nvm/ui_layouts.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/records.hpp"
#include "platform/host_memory.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <optional>
#include <limits>
#include <utility>

#ifndef _WIN32
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

using nvm::TrapKind;
using nvr::ValueKind;

void expect_trap(const nvr::Image& image, TrapKind kind, std::string_view detail = {}, nvm::RunLimits limits = {},
                 std::source_location where = std::source_location::current()) {
    const auto run = run_captured(nvr::load(nvr::encode(image)), limits);
    if (run.result.completed || run.result.trap.kind != kind ||
        run.result.trap.detail.find(detail) == std::string::npos) {
        fail("expected " + std::string(nvm::describe(kind)) + ", got " + describe_trap(run.result, image), where);
    }
}

// The logic fixture with block 1's selector graph replaced by `graph`.
nvr::Image with_selector_graph(nvr::Graph graph, std::size_t exits) {
    auto image = logic_model();
    image.graphs.push_back(std::move(graph));
    auto& block = image.functions[0].blocks[1];
    block.graph = 3;
    block.inputs.clear();
    while (block.exits.size() < exits) {
        block.exits.push_back(block.exits.back());
    }
    return image;
}

nvr::Graph constant_lanes(std::vector<std::int64_t> values) {
    nvr::Graph graph;
    for (std::size_t i = 0; i < values.size(); ++i) {
        graph.nodes.push_back({nvr::Activation::Identity, values[i], {}});
        graph.outputs.push_back(static_cast<std::uint32_t>(i));
    }
    return graph;
}

class Recorder final : public nvm::HostService {
public:
    Recorder() {
        signature_.name = "neura.console.write_line";
        signature_.version = 1;
        signature_.parameters = {{nvr::TypeKind::Text}};
        signature_.success = {nvr::TypeKind::Void};
        signature_.error = {nvr::TypeKind::Unsigned, 32};
    }
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        requests.push_back(request);
        return nvm::HostCompletion::ok();
    }

    nvm::HostSignature signature_;
    std::vector<nvm::HostRequest> requests;
};

nvr::Block one_exit(nvr::Exit exit) {
    nvr::Block block;
    block.exits.push_back(std::move(exit));
    return block;
}

nvr::Block state_block(nvr::StateOp operation, std::uint32_t resume, std::uint32_t result,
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

nvr::Image garbage_collection_image() {
    using Kind = nvr::TypeKind;
    using Op = nvr::StateOp;
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2},
                   {Kind::Object, 0, 0}, {Kind::List, 0, 4}, {Kind::Unsigned, 64}, {Kind::Unsigned, 32}};
    image.constants = {{1, {0, 0, 0, 0}}, {6, {0, 0, 0, 0, 0, 0, 0, 0}}};
    image.layouts = {{nvr::absent, {4}}};
    image.graphs = {nvr::Graph{}};

    nvr::Exit zero;
    zero.kind = nvr::ExitKind::Return;
    zero.arguments = {{ValueKind::Constant, 1, 0}};
    nvr::Exit call;
    call.kind = nvr::ExitKind::Call;
    call.target = 1;
    call.resume = 1;
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3};
    entry.blocks = {one_exit(call), one_exit(zero)};

    nvr::Function make_cycle;
    make_cycle.frame_types = {4, 4};
    const nvr::Value first{ValueKind::Slot, 4, 0};
    const nvr::Value second{ValueKind::Slot, 4, 1};
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    make_cycle.blocks = {
        state_block(Op::AllocateObject, 1, 0),
        state_block(Op::AllocateObject, 2, 1),
        state_block(Op::WriteField, 3, nvr::absent, {first, second}),
        state_block(Op::WriteField, 4, nvr::absent, {second, first}),
        one_exit(done),
    };
    image.functions = {std::move(entry), std::move(make_cycle)};
    return image;
}

} // namespace

NEURA_TEST(vm, ui_layouts_follow_the_first_frame) {
    nvr::Image image;
    image.layouts.resize(5);
    image.types.push_back({nvr::TypeKind::Object, 0, 4});
    image.kernels.resize(1);
    image.functions.resize(3);
    image.imports.resize(1);
    image.imports[0].name = "neura.ui.commit";
    image.imports[0].interface_version = 1;
    const auto exit = [&](unsigned function, unsigned block, nvr::ExitKind kind) -> nvr::Exit& {
        auto& blocks = image.functions[function].blocks;
        blocks.resize(block + 1);
        auto& edge = blocks.back().exits.emplace_back();
        edge.kind = kind;
        edge.resume = block + 1;
        return edge;
    };
    using Kind = nvr::ExitKind;
    exit(0, 0, Kind::Call).target = 1;
    exit(0, 1, Kind::Host).target = 0;
    exit(0, 2, Kind::State).immediate = 2;
    exit(0, 3, Kind::Return);
    exit(1, 0, Kind::State).operation = nvr::StateOp::RegionObject;
    auto& decode = exit(1, 1, Kind::State);
    decode.operation = nvr::StateOp::TextFromUtf8;
    decode.immediate = 1;
    exit(1, 2, Kind::State).operation = nvr::StateOp::Kernel;
    exit(1, 3, Kind::Return);
    exit(2, 0, Kind::State).immediate = 3;
    exit(2, 1, Kind::Return);
    const nvm::UiLayouts schema(image);
    check(schema.allows(0, true) && !schema.allows(0, false), "mutable region class");
    check(schema.allows(1, false) && !schema.allows(1, true), "UTF-8 result on the heap");
    check(schema.allows(4, false) && !schema.allows(4, true), "kernel outcome on the heap");
    check(!schema.allows(2) && !schema.allows(3), "no post-commit or disconnected allocations");
}

NEURA_TEST(vm, selected_exit_follows_the_graph) {
    // Exit 0 traps and exit 1 continues; a selector of 1 lets the run finish.
    auto image = with_selector_graph(constant_lanes({1}), 2);
    auto run = run_captured(nvr::load(nvr::encode(image)));
    check(run.result.completed && run.result.status == 7, describe_trap(run.result, image));
    image = with_selector_graph(constant_lanes({0}), 2);
    expect_trap(image, TrapKind::Program);
    run = run_captured(nvr::load(nvr::encode(image)));
    check_equal(run.result.trap.reason, 3U, "trap reason of exit 0");
    check_equal(run.result.trap.function, 0U, "trap function");
    check_equal(run.result.trap.block, 1U, "trap block");
}

NEURA_TEST(vm, invalid_selectors_and_lanes_trap) {
    // Two selector lanes encode 3 for a block with three exits.
    expect_trap(with_selector_graph(constant_lanes({1, 1}), 3), TrapKind::InvalidSelector, "selector 3 for 3 exits");
    expect_trap(with_selector_graph(constant_lanes({2}), 2), TrapKind::NonBinaryLane, "holds 2");
    expect_trap(with_selector_graph(constant_lanes({-1}), 2), TrapKind::NonBinaryLane, "holds -1");
    // A returned Boolean decoded from a lane holding 2.
    auto image = logic_model();
    image.graphs[1].nodes[0] = {nvr::Activation::Identity, 1, {{0, 1}}};
    expect_trap(image, TrapKind::NonBinaryLane, "output lane 0 holds 2");
}

NEURA_TEST(vm, graph_overflow_traps_before_the_exit) {
    auto image = logic_model();
    image.graphs[1].nodes[0] = {nvr::Activation::Relu, std::numeric_limits<std::int64_t>::max(), {{0, 1}, {1, 1}}};
    expect_trap(image, TrapKind::GraphOverflow, "node 0");
}

// A loop that starts with every bit of a uint64 set and shifts it left once
// per step. Graph 1 shifts the bits, sums every lane with a distinct weight,
// and ends with a node that overflows once lane `lane` is clear, so the run
// traps on the graph's (lane + 2)th evaluation. Most wires are nonzero.
nvr::Image shifting_overflow_image(std::uint32_t lane) {
    using Kind = nvr::TypeKind;
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}, {Kind::Unsigned, 64}};
    image.constants = {{4, {255, 255, 255, 255, 255, 255, 255, 255}}};
    nvr::Graph shift;
    shift.input_lanes = 64;
    for (std::uint32_t i = 0; i < 64; ++i) {
        nvr::Node node{nvr::Activation::Identity, 0, {}};
        if (i > 0) node.edges.push_back({i - 1, 1});
        shift.nodes.push_back(std::move(node));
        shift.outputs.push_back(64 + i);
    }
    nvr::Node mixed{nvr::Activation::Relu, -3, {}};
    for (std::uint32_t i = 0; i < 64; ++i) mixed.edges.push_back({i, static_cast<std::int64_t>(i) - 20});
    shift.nodes.push_back(std::move(mixed));
    // Nodes 65 and 66 are one exactly when the lane is clear; node 67 then
    // overflows at its second edge.
    shift.nodes.push_back({nvr::Activation::Relu, 1, {{lane, -1}}});
    shift.nodes.push_back({nvr::Activation::Relu, 1, {{lane, -1}}});
    shift.nodes.push_back({nvr::Activation::Identity, 0, {{129, std::numeric_limits<std::int64_t>::max()}, {130, 1}}});
    image.graphs = {nvr::Graph{}, std::move(shift)};

    nvr::Exit start;
    start.kind = nvr::ExitKind::Continue;
    start.resume = 1;
    start.assignments = {{1, {ValueKind::Constant, 4, 0}}};
    nvr::Exit again;
    again.kind = nvr::ExitKind::Continue;
    again.resume = 1;
    again.assignments = {{1, {ValueKind::Lanes, 4, 0}}};
    nvr::Block loop = one_exit(again);
    loop.graph = 1;
    loop.inputs = {{ValueKind::Slot, 4, 1}};
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 4};
    entry.blocks = {one_exit(start), std::move(loop)};
    image.functions = {std::move(entry)};
    return image;
}

NEURA_TEST(vm, graph_overflow_reports_the_same_node_on_every_evaluation) {
    // The evaluator may change how it runs a graph after its first
    // evaluations; the failing node and the step count must not change.
    for (const std::uint32_t lane : {0U, 3U, 6U, 7U, 8U, 40U, 63U}) {
        const auto image = shifting_overflow_image(lane);
        const auto run = run_captured(nvr::load(nvr::encode(image)));
        check(!run.result.completed && run.result.trap.kind == TrapKind::GraphOverflow,
              "lane " + std::to_string(lane) + ": " + describe_trap(run.result, image));
        check_equal(run.result.trap.detail, std::string("graph 1 node 67"), "failing node");
        check_equal(run.result.trap.block, 1U, "trap block");
        check_equal(run.result.steps, std::uint64_t{lane} + 3, "steps of lane " + std::to_string(lane));
    }
}

NEURA_TEST(vm, traps_map_to_signal_exit_statuses) {
    const auto status = [](TrapKind kind, std::uint32_t reason = 0) {
        nvm::Trap trap;
        trap.kind = kind;
        trap.reason = reason;
        return nvm::exit_status(trap);
    };
    check(status(TrapKind::Program, 1) == 136, "arithmetic traps use ArithmeticError");
    check(status(TrapKind::Program, 2) == 139, "bounds traps use SegmentationFault");
    check(status(TrapKind::Program, 3) == 134, "message traps use Abort");
    check(status(TrapKind::Program, 4) == 132, "invalid dispatch uses IllegalInstruction");
    check(status(TrapKind::Program, 5) == 134, "modification during iteration uses Abort");
    check(status(TrapKind::Program, 99) == 132, "an undefined reason uses IllegalInstruction");
    check(status(TrapKind::InvalidCast) == 134, "a failed cast uses Abort");
    for (const auto kind : {TrapKind::UninitializedSlot, TrapKind::UninitializedField, TrapKind::UninitializedGlobal,
                            TrapKind::InvalidHandle, TrapKind::NilReference, TrapKind::IndexOutOfBounds,
                            TrapKind::FrameLimit})
        check(status(kind) == 139, std::string(nvm::describe(kind)) + " uses SegmentationFault");
    for (const auto kind : {TrapKind::GraphOverflow, TrapKind::NonBinaryLane, TrapKind::InvalidSelector,
                            TrapKind::ReferenceType, TrapKind::InvalidText, TrapKind::InvalidCompletion})
        check(status(kind) == 132, std::string(nvm::describe(kind)) + " uses IllegalInstruction");
    check(status(TrapKind::HeapLimit) == 137 && status(TrapKind::HandleLimit) == 137, "exhaustion uses OutOfMemory");
    check(status(TrapKind::StepLimit) == 152, "the step limit uses CpuTimeExceeded");
}

NEURA_TEST(vm, uninitialized_state_traps) {
    auto image = logic_model();
    // Return slot 3 before anything writes it.
    image.functions[0].blocks[2].exits[0] = image.functions[0].blocks[6].exits[0];
    expect_trap(image, TrapKind::UninitializedSlot, "slot 3");
    image = logic_model();
    // Read the field before writing it.
    image.functions[0].blocks[3].exits[0].resume = 5;
    expect_trap(image, TrapKind::UninitializedField, "field 0");
    image = logic_model();
    image.globals[0].initializer = nvr::absent;
    expect_trap(image, TrapKind::UninitializedGlobal, "global 0");
}

NEURA_TEST(vm, freed_objects_cannot_be_used) {
    auto image = logic_model();
    // Free the object between writing and reading its field.
    nvr::Exit free_object;
    free_object.kind = nvr::ExitKind::State;
    free_object.operation = nvr::StateOp::FreeObject;
    free_object.arguments = {{ValueKind::Slot, 5, 2}};
    free_object.result_slot = nvr::absent;
    free_object.resume = 5;
    nvr::Block block;
    block.exits = {free_object};
    image.functions[0].blocks.push_back(block);
    image.functions[0].blocks[4].exits[0].resume = 7;
    expect_trap(image, TrapKind::InvalidHandle, "handle");
}

NEURA_TEST(vm, nil_is_a_value_and_faults_only_when_dereferenced) {
    using Kind = nvr::TypeKind;
    using Op = nvr::StateOp;
    auto image = garbage_collection_image();
    image.constants.push_back({4, {}});
    image.types.push_back({Kind::Bool});
    const nvr::Value nil{ValueKind::Constant, 4, 2};

    nvr::Function test;
    test.frame_types = {8};
    test.result_type = 8;
    nvr::Exit answer;
    answer.kind = nvr::ExitKind::Return;
    answer.arguments = {{ValueKind::Slot, 8, 0}};
    test.blocks = {state_block(Op::ClassIs, 1, 0, {nil}), one_exit(answer)};
    image.functions.push_back(std::move(test));

    nvr::Function cast;
    cast.frame_types = {4};
    cast.result_type = 4;
    answer.arguments = {{ValueKind::Slot, 4, 0}};
    cast.blocks = {state_block(Op::ClassCast, 1, 0, {nil}), one_exit(answer)};
    image.functions.push_back(std::move(cast));

    nvr::Function dereference;
    dereference.frame_types = {4};
    dereference.result_type = 4;
    dereference.blocks = {state_block(Op::ReadField, 1, 0, {nil}), one_exit(answer)};
    image.functions.push_back(std::move(dereference));
    image = nvr::load(nvr::encode(image));
    const std::vector<std::uint64_t> arguments;
    nvm::Execution testing(image, 2, arguments);
    const auto tested = testing.advance();
    check(tested.kind == nvm::Event::Kind::Completed && tested.result == 0, "nil is not an instance of a class");
    nvm::Execution casting(image, 3, arguments);
    const auto casted = casting.advance();
    check(casted.kind == nvm::Event::Kind::Completed && casted.result == 0, "casting preserves nil");
    nvm::Execution reading(image, 4, arguments);
    const auto invalid = reading.advance();
    check(invalid.kind == nvm::Event::Kind::Trapped && invalid.trap.kind == TrapKind::NilReference,
          "dereferencing nil traps");
}

NEURA_TEST(vm, imports_bind_by_name_version_and_signature) {
    auto image = hello_model();
    nvm::HostRegistry empty;
    try {
        nvm::bind(image, empty);
        fail("binding without a service succeeded");
    } catch (const nvm::BindError& error) {
        check(std::string(error.what()).find("is not available") != std::string::npos, error.what());
    }
    Recorder recorder;
    nvm::HostRegistry registry;
    registry.add(recorder);
    nvm::bind(image, registry);
    image.imports[0].interface_version = 2;
    try {
        nvm::bind(image, registry);
        fail("binding a different interface version succeeded");
    } catch (const nvm::BindError&) {
    }
    image = hello_model();
    image.imports[0].error_type = 2;  // int32 instead of uint32
    try {
        nvm::bind(image, registry);
        fail("binding a mismatched signature succeeded");
    } catch (const nvm::BindError& error) {
        check(std::string(error.what()).find("does not match the signature") != std::string::npos, error.what());
    }
}

NEURA_TEST(vm, failed_console_writes_take_the_error_continuation) {
    // The sink accepts one byte: the partial write stays visible, and the
    // error continuation traps with reason 3.
    const auto run = run_captured(hello_model(), {}, std::size_t{1});
    check(!run.result.completed && run.result.trap.kind == TrapKind::Program && run.result.trap.reason == 3,
          describe_trap(run.result, hello_model()));
    check_equal(run.output, std::string("h"), "partial output");
    check_equal(run.result.trap.block, 2U, "error block");
}

NEURA_TEST(vm, host_requests_suspend_the_run) {
    const auto image = hello_model();
    nvm::Execution execution(image, std::vector<std::string>{});
    auto event = execution.advance();
    check(event.kind == nvm::Event::Kind::HostRequest, "the first event is a host request");
    check_equal(event.request.sequence, std::uint64_t{0}, "first sequence number");
    check_equal(event.request.import, 0U, "import index");
    check_equal(event.request.arguments.at(0).bytes, std::string("hi"), "argument bytes");
    execution.complete(nvm::HostCompletion::failed({7, {}}));
    event = execution.advance();
    check(event.kind == nvm::Event::Kind::Trapped && event.trap.reason == 3, "the error completion selects block 2");

    nvm::Execution invalid(image, std::vector<std::string>{});
    invalid.advance();
    invalid.complete(nvm::HostCompletion::failed({std::uint64_t{1} << 32, {}}));
    event = invalid.advance();
    check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == TrapKind::InvalidCompletion,
          "a uint32 error code wider than 32 bits is rejected");
}

NEURA_TEST(vm, host_request_order_follows_the_program) {
    const auto image = build_program({program_path(environment, "short-circuit")});
    Recorder recorder;
    nvm::HostRegistry registry;
    registry.add(recorder);
    const auto run = nvm::run(image, nvm::bind(image, registry), std::vector<std::string>{});
    check(run.completed, describe_trap(run, image));
    check_equal(run.host_requests, recorder.requests.size(), "requests issued");
    for (std::size_t i = 0; i < recorder.requests.size(); ++i) {
        check_equal(recorder.requests[i].sequence, std::uint64_t{i}, "sequence numbers count up from zero");
    }
    check_equal(recorder.requests.front().arguments[0].bytes, std::string("evaluated left of &&"), "first request");
}

NEURA_TEST(vm, host_compound_values_are_copied_in_both_directions) {
    using Kind = nvr::TypeKind;
    auto image = garbage_collection_image();
    image.types.push_back({Kind::Unsigned, 8});
    image.types.push_back({Kind::List, 0, 8});
    image.types.push_back({Kind::Object, 0, 1});
    image.layouts.push_back({nvr::absent, {2, 9}});
    image.imports = {{"neura.test.get_tuple", 1, {}, 10, 7},
                     {"neura.test.take_tuple", 1, {10}, 0, 7}};
    auto& function = image.functions.front();
    function.frame_types = {3, 10, 7};
    nvr::Exit get;
    get.kind = nvr::ExitKind::Host;
    get.result_slot = 1;
    get.resume = 1;
    get.error_slot = 2;
    get.error_resume = 2;
    nvr::Exit take;
    take.kind = nvr::ExitKind::Host;
    take.target = 1;
    take.arguments = {{ValueKind::Slot, 10, 1}};
    take.resume = 2;
    take.error_slot = 2;
    take.error_resume = 2;
    const auto done = function.blocks.back();
    function.blocks = {one_exit(get), one_exit(take), done};
    image = nvr::load(nvr::encode(image));

    class Stub final : public nvm::HostService {
    public:
        explicit Stub(nvm::HostSignature signature) : signature_(std::move(signature)) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest&) override { return nvm::HostCompletion::ok(); }
    private:
        nvm::HostSignature signature_;
    };
    const nvm::HostType bytes(Kind::List, std::vector<nvm::HostType>{{Kind::Unsigned, 8}});
    const nvm::HostType tuple(Kind::Object, std::vector<nvm::HostType>{{Kind::Text}, bytes});
    Stub producer({"neura.test.get_tuple", 1, {}, tuple, {Kind::Unsigned, 32}});
    Stub consumer({"neura.test.take_tuple", 1, {tuple}, {Kind::Void}, {Kind::Unsigned, 32}});
    nvm::HostRegistry registry;
    registry.add(producer);
    registry.add(consumer);
    check_equal(nvm::bind(image, registry).services.size(), std::size_t{2}, "structural host bindings");

    const nvm::HostValue expected{0, {}, {{0, std::string(240, 'a')}, {0, std::string(32, '\xff')}}};
    nvm::Execution execution(image, std::vector<std::string>{});
    auto event = execution.advance();
    check(event.kind == nvm::Event::Kind::HostRequest && event.request.import == 0, "producer requested");
    execution.complete(nvm::HostCompletion::ok(expected));
    event = execution.advance();
    check(event.kind == nvm::Event::Kind::HostRequest && event.request.import == 1, "consumer requested");
    check(event.request.arguments == std::vector{expected}, "compound transfer survives allocation pressure");
    execution.complete(nvm::HostCompletion::ok());
    check(execution.advance().kind == nvm::Event::Kind::Completed, "completed");

    nvm::Execution bad(image, std::vector<std::string>{});
    bad.advance();
    bad.complete(nvm::HostCompletion::ok());
    const auto invalid = bad.advance();
    check(invalid.kind == nvm::Event::Kind::Trapped && invalid.trap.kind == TrapKind::InvalidCompletion,
          "a tuple completion must have all fields");
}

// Entries inside entries: what the inner ones needed while they were built is
// no part of the outer ones, whichever follow them, also when the heap
// collects between two parts of an answer.
NEURA_TEST(vm, nested_host_answers_arrive_whole) {
    using Kind = nvr::TypeKind;
    using nvm::HostValue;
    auto image = garbage_collection_image();
    // Row = (List<int32>, int32, (text, int32), text); the answer is a list of rows.
    image.types.push_back({Kind::List, 0, 1});    // 8
    image.types.push_back({Kind::Object, 0, 1});  // 9
    image.types.push_back({Kind::Object, 0, 2});  // 10
    image.types.push_back({Kind::List, 0, 10});   // 11
    image.layouts.push_back({nvr::absent, {2, 1}});
    image.layouts.push_back({nvr::absent, {8, 1, 9, 2}});
    image.imports = {{"neura.test.get_rows", 1, {}, 11, 7}, {"neura.test.take_rows", 1, {11}, 0, 7}};
    auto& function = image.functions.front();
    function.frame_types = {3, 11, 7};
    nvr::Exit get;
    get.kind = nvr::ExitKind::Host;
    get.result_slot = 1;
    get.resume = 1;
    get.error_slot = 2;
    get.error_resume = 2;
    nvr::Exit take;
    take.kind = nvr::ExitKind::Host;
    take.target = 1;
    take.arguments = {{ValueKind::Slot, 11, 1}};
    take.resume = 2;
    take.error_slot = 2;
    take.error_resume = 2;
    const auto done = function.blocks.back();
    function.blocks = {one_exit(get), one_exit(take), done};
    image = nvr::load(nvr::encode(image));

    const auto number = [](std::uint64_t bits) { return HostValue{bits, {}, {}}; };
    const auto text = [](std::string bytes) { return HostValue{0, std::move(bytes), {}}; };
    for (const std::size_t rows : {1, 2, 40}) {
        HostValue expected;
        for (std::size_t row = 0; row < rows; ++row) {
            HostValue numbers;
            for (std::size_t i = 0; i < row % 5; ++i) numbers.elements.push_back(number(100 * row + i));
            const HostValue pair{0, {}, {text("inner " + std::to_string(row)), number(7000 + row)}};
            expected.elements.push_back(HostValue{0, {}, {numbers, number(row), pair, text(std::string(row % 7, 'x'))}});
        }
        for (const std::uint64_t window : {std::uint64_t{1}, std::uint64_t{32768}}) {
            const auto what = std::to_string(rows) + " rows, window " + std::to_string(window);
            nvm::RunLimits limits;
            limits.soft_heap_window = window;
            nvm::Execution execution(image, std::vector<std::string>{}, limits);
            auto event = execution.advance();
            check(event.kind == nvm::Event::Kind::HostRequest && event.request.import == 0, what + ": asked for");
            execution.complete(nvm::HostCompletion::ok(expected));
            event = execution.advance();
            check(event.kind == nvm::Event::Kind::HostRequest && event.request.import == 1, what + ": handed back");
            check(event.request.arguments == std::vector{expected}, what + ": every part is where it was");
            execution.complete(nvm::HostCompletion::ok());
            check(execution.advance().kind == nvm::Event::Kind::Completed, what + ": completed");
        }
    }
}

NEURA_TEST(vm, terminal_host_completions_record_and_replay) {
    using Kind = nvr::TypeKind;
    auto image = garbage_collection_image();
    image.constants.push_back({1, {37, 0, 0, 0}});
    image.imports = {{"neura.process.exit", 1, {1}, 0, 7}};
    auto& function = image.functions.front();
    function.frame_types = {3, 7};
    nvr::Exit stop;
    stop.kind = nvr::ExitKind::Host;
    stop.arguments = {{ValueKind::Constant, 1, 2}};
    stop.resume = 1;
    stop.error_slot = 1;
    stop.error_resume = 1;
    function.blocks.front() = one_exit(stop);
    image = nvr::load(nvr::encode(image));

    class ExitService final : public nvm::HostService {
    public:
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
            return nvm::HostCompletion::terminate(static_cast<std::int32_t>(request.arguments.at(0).bits));
        }
    private:
        const nvm::HostSignature signature_{"neura.process.exit", 1, {{Kind::Signed, 32}}, {Kind::Void},
                                            {Kind::Unsigned, 32}};
    };
    ExitService service;
    nvm::HostRegistry registry;
    registry.add(service);
    const auto bindings = nvm::bind(image, registry);
    const auto trace = nvm::record(image, bindings, {});
    check(trace.outcome.completed && trace.outcome.status == 37 && trace.entries.size() == 1,
          "terminal completion skips the normal success continuation");
    check(nvm::replay(image, trace, {}).matches, "terminal completion replays without a registry");
    auto changed = trace;
    changed.entries[0].completion = nvm::HostCompletion::terminate(38);
    check(!nvm::replay(image, changed, {}).matches, "replay detects a different terminal result");
    image.imports[0].name = "neura.other.service";
    nvm::Execution unauthorized(image, std::vector<std::string>{});
    unauthorized.advance();
    unauthorized.complete(nvm::HostCompletion::terminate(37));
    const auto invalid = unauthorized.advance();
    check(invalid.kind == nvm::Event::Kind::Trapped && invalid.trap.kind == TrapKind::InvalidCompletion,
          "only the process exit service can return a terminal completion");
}

NEURA_TEST(vm, resource_limits_trap) {
    const auto image = nvr::load(nvr::encode(logic_model()));
    nvm::RunLimits steps;
    steps.max_steps = 3;
    auto run = run_captured(image, steps);
    check(!run.result.completed && run.result.trap.kind == TrapKind::StepLimit, describe_trap(run.result, image));
    nvm::RunLimits frames;
    frames.max_frames = 1;
    run = run_captured(image, frames);
    check(!run.result.completed && run.result.trap.kind == TrapKind::FrameLimit, describe_trap(run.result, image));
    check_equal(run.result.trap.block, 0U, "the call exit that would exceed the frame limit");
    nvm::RunLimits heap;
    heap.max_heap_cells = 2;  // the argument array and the object do not both fit
    run = run_captured(image, heap);
    check(!run.result.completed && run.result.trap.kind == TrapKind::HeapLimit, describe_trap(run.result, image));
    check_equal(run.result.trap.block, 2U, "the allocation that would exceed the heap limit");
    nvm::RunLimits handles;
    handles.max_handles = 1;
    run = run_captured(image, handles);
    check(!run.result.completed && run.result.trap.kind == TrapKind::HandleLimit, describe_trap(run.result, image));
}

NEURA_TEST(vm, arguments_reach_the_entry_frame) {
    // Two arguments plus the array take three handles; the fixture's object
    // needs a fourth.
    const auto image = nvr::load(nvr::encode(logic_model()));
    nvm::RunLimits handles;
    handles.max_handles = 3;
    const auto run = run_captured(image, handles, std::nullopt, {"one", "two"});
    check(!run.result.completed && run.result.trap.kind == TrapKind::HandleLimit, describe_trap(run.result, image));
    try {
        nvm::Execution execution(image, std::vector<std::string>{std::string("\xc3\x28")});
        fail("an invalid UTF-8 argument was accepted");
    } catch (const std::invalid_argument&) {
    }
}

NEURA_TEST(vm, garbage_collection_reclaims_cycles_after_a_return) {
    auto image = garbage_collection_image();
    auto& blocks = image.functions[0].blocks;
    auto another_call = blocks.front();
    another_call.exits[0].resume = 2;
    blocks.insert(blocks.begin() + 1, std::move(another_call));
    image = nvr::load(nvr::encode(image));

    nvm::RunLimits limits;
    limits.max_heap_cells = 5; // entry arguments and exactly two two-cell objects
    const auto first = run_captured(image, limits);
    const auto second = run_captured(image, limits);
    check(first.result.completed && second.result.completed, describe_trap(first.result, image));
    check_equal(first.result.steps, second.result.steps, "collection does not change the step count");
    limits.max_handles = 4; // the second cycle still requires a fresh fifth handle
    expect_trap(image, TrapKind::HandleLimit, {}, limits);
}

// A slice of more than a pooled block whose copy precedes the collection
// (machine.cpp, copy_text). Every tier runs that code, so comparing tiers
// cannot show a wrong charge or a limit checked late: the numbers here are
// fixed ones. The program joins two constants of 1,500 bytes and slices all
// but the first byte out of the join. With `dies` the slice's exit also
// assigns the constant to the join's slot, so the slice's own collection can
// free the join. A second join of the same size follows.
nvr::Image large_slice_image(bool dies) {
    using Kind = nvr::TypeKind;
    using Op = nvr::StateOp;
    nvr::Image image;
    image.types = {{Kind::Void}, {Kind::Signed, 32}, {Kind::Text}, {Kind::Array, 0, 2}, {Kind::Unsigned, 64}};
    image.constants = {{2, std::vector<std::uint8_t>(1500, 'a')}, {4, {1, 0, 0, 0, 0, 0, 0, 0}}, {4, {0xb8, 0x0b, 0, 0, 0, 0, 0, 0}},
                       {1, {0, 0, 0, 0}}};
    image.graphs = {nvr::Graph{}};
    const nvr::Value half{ValueKind::Constant, 2, 0};
    nvr::Exit done;
    done.kind = nvr::ExitKind::Return;
    done.arguments = {{ValueKind::Constant, 1, 3}};
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 2, 2, 2, 4};
    entry.blocks = {
        state_block(Op::ConcatText, 1, 1, {half, half}),
        state_block(Op::TextSlice, 2, 2,
                    {{ValueKind::Slot, 2, 1}, {ValueKind::Constant, 4, 1}, {ValueKind::Constant, 4, 2}}),
        state_block(Op::ConcatText, 3, 3, {half, half}),
        state_block(Op::ReadLength, 4, 4, {{ValueKind::Slot, 2, 2}}),
        one_exit(done),
    };
    if (dies) entry.blocks[1].exits[0].assignments = {{1, half}};
    image.functions = {std::move(entry)};
    return nvr::load(nvr::encode(image));
}

NEURA_TEST(vm, a_large_slice_copied_before_its_collection_is_charged_and_limited_exactly) {
    // A text charges one cell and one for each byte: the empty argument array
    // 1, the constant 1,501, a join 3,001 and the slice 3,000.
    constexpr std::uint64_t until_slice = 1 + 1501 + 3001 + 3000;
    // The array, the constant, a join and the slice; a second join is one more.
    constexpr std::uint64_t handles_until_slice = 4;
    const auto stops = [](const nvr::Image& image, TrapKind kind, std::uint32_t block, std::uint64_t cells, std::uint64_t handles,
                          const std::string& label) {
        nvm::RunLimits limits;
        limits.max_heap_cells = cells;
        limits.max_handles = handles;
        const auto run = run_captured(image, limits);
        check(!run.result.completed && run.result.trap.kind == kind, label + ": " + describe_trap(run.result, image));
        check_equal(run.result.trap.block, block, label + ": the exit that traps");
    };
    constexpr std::uint64_t many = 1000;

    // The first join stays: the slice needs room beside it.
    const auto kept = large_slice_image(false);
    stops(kept, TrapKind::HeapLimit, 1, until_slice - 1, many, "one cell too few for the slice");
    stops(kept, TrapKind::HeapLimit, 2, until_slice, many, "just enough for the slice");
    stops(kept, TrapKind::HandleLimit, 1, until_slice - 1, handles_until_slice - 1, "handles and cells both too few");

    // The first join dies at the slice, which has one cell too few until the
    // collection. The second join then needs what the first one did, less the
    // cell that is missing: a slice charged for one cell less would let it in.
    const auto dies = large_slice_image(true);
    stops(dies, TrapKind::HeapLimit, 2, until_slice - 1, many, "the slice is charged in full");
    stops(dies, TrapKind::HandleLimit, 1, until_slice - 1, handles_until_slice - 1, "one handle too few for the slice");
    stops(dies, TrapKind::HandleLimit, 2, until_slice - 1, handles_until_slice, "just enough handles for the slice");
    const auto free = run_captured(dies);
    check(free.result.completed, describe_trap(free.result, dies));
    check_equal(free.result.peak_heap_cells, until_slice + 3001, "nothing collects without a limit");
}

NEURA_TEST(vm, garbage_collection_preserves_references_during_parallel_assignment) {
    using Op = nvr::StateOp;
    auto image = garbage_collection_image();
    auto& entry = image.functions[0];
    entry.frame_types = {3, 4, 4, 5, 4, 7};
    const nvr::Value first{ValueKind::Slot, 4, 1};
    const nvr::Value second{ValueKind::Slot, 4, 2};
    const nvr::Value list{ValueKind::Slot, 5, 3};
    const nvr::Value index{ValueKind::Constant, 6, 1};
    const nvr::Value fetched{ValueKind::Slot, 4, 4};
    const auto call = entry.blocks.front();
    const auto done = entry.blocks.back();
    auto append = state_block(Op::AppendElement, 5, nvr::absent, {list, first});
    // The argument is read before the assignment. At the safepoint the
    // pending append is its sole root.
    append.exits[0].assignments = {{1, second}};
    entry.blocks = {call,
                    state_block(Op::AllocateObject, 2, 1),
                    state_block(Op::AllocateObject, 3, 2),
                    state_block(Op::AllocateCollection, 4, 3, {}, 5),
                    std::move(append),
                    state_block(Op::ReadElement, 6, 4, {list, index}),
                    state_block(Op::ReadTag, 7, 5, {fetched}),
                    done};

    nvm::RunLimits limits;
    limits.max_heap_cells = 10; // appending exceeds the limit until the cycle is collected
    auto run = run_captured(nvr::load(nvr::encode(image)), limits);
    check(run.result.completed, describe_trap(run.result, image));

    // The same pending reference is the sole child of an unborn list.
    auto allocate = state_block(Op::AllocateCollection, 5, 3, {first}, 5);
    allocate.exits[0].assignments = {{1, second}};
    entry.blocks[3].exits[0].resume = 4;
    entry.blocks[4] = std::move(allocate);
    run = run_captured(nvr::load(nvr::encode(image)), limits);
    check(run.result.completed, describe_trap(run.result, image));
}

NEURA_TEST(vm, garbage_collection_traces_objects_from_globals) {
    using Op = nvr::StateOp;
    auto image = garbage_collection_image();
    image.globals = {{4, nvr::absent}};
    auto rooted_cycle = image.functions[1];
    rooted_cycle.blocks.insert(rooted_cycle.blocks.begin() + 4,
                               state_block(Op::WriteGlobal, 5, nvr::absent, {{ValueKind::Slot, 4, 0}}));
    image.functions.push_back(std::move(rooted_cycle));
    auto& entry = image.functions[0];
    entry.frame_types = {3, 4, 4, 7};
    auto keep_cycle = entry.blocks.front();
    keep_cycle.exits[0].target = 2;
    auto drop_cycle = entry.blocks.front();
    drop_cycle.exits[0].resume = 2;
    const auto done = entry.blocks.back();
    entry.blocks = {
        std::move(keep_cycle),
        std::move(drop_cycle),
        state_block(Op::AllocateObject, 3, 1),
        state_block(Op::ReadGlobal, 4, 1),
        state_block(Op::ReadField, 5, 2, {{ValueKind::Slot, 4, 1}}),
        state_block(Op::ReadTag, 6, 3, {{ValueKind::Slot, 4, 2}}),
        done,
    };
    nvm::RunLimits limits;
    limits.max_heap_cells = 9; // both cycles fit, but the next allocation forces collection
    const auto run = run_captured(nvr::load(nvr::encode(image)), limits);
    check(run.result.completed, describe_trap(run.result, image));
}

NEURA_TEST(vm, garbage_collection_preserves_startup_arguments) {
    auto image = garbage_collection_image();
    image.imports = {{"neura.console.write_line", 1, {2}, 0, 7}};
    auto& entry = image.functions[0];
    entry.frame_types = {3, 2, 7};
    nvr::Exit print;
    print.kind = nvr::ExitKind::Host;
    print.arguments = {{ValueKind::Slot, 2, 1}};
    print.resume = 2;
    print.error_slot = 2;
    print.error_resume = 2;
    const auto done = entry.blocks.back();
    entry.blocks = {
        state_block(nvr::StateOp::ReadElement, 1, 1, {{ValueKind::Slot, 3, 0}, {ValueKind::Constant, 6, 1}}),
        one_exit(print),
        done,
    };
    image = nvr::load(nvr::encode(image));
    // Preparing the second argument crosses the collector's initial growth
    // threshold while the first argument belongs to an unpublished array.
    const std::vector<std::string> arguments{std::string(240, 'a'), std::string(30, 'b')};
    const auto run = run_captured(image, {}, std::nullopt, arguments);
    check(run.result.completed, describe_trap(run.result, image));
    check_equal(run.output, arguments.front() + '\n', "first launch argument survives collection");
    nvm::RunLimits limits;
    limits.max_heap_cells = 274; // two strings plus the array require 275
    const auto exhausted = run_captured(image, limits, std::nullopt, arguments);
    check(!exhausted.result.completed && exhausted.result.trap.kind == TrapKind::HeapLimit,
          describe_trap(exhausted.result, image));
}

NEURA_TEST(vm, repeated_runs_are_identical) {
    for (const auto* name : {"computation", "objects", "short-circuit", "collections"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto first = run_captured(image);
        const auto second = run_captured(image);
        check(first.result.completed, std::string(name) + ": " + describe_trap(first.result, image));
        check_equal(second.output, first.output, std::string(name) + ": output of a repeated run");
        check_equal(second.result.steps, first.result.steps, std::string(name) + ": steps of a repeated run");
    }
}

} // namespace neura::testing

namespace neura::testing {

NEURA_TEST(vm, list_versions_count_structural_changes) {
    // The hand-assembled 1.1 fixture reads a fresh list's version and traps
    // with reason 5. A compiled program then shows that element writes keep
    // a list's version and that an append during for-each changes it.
    const auto image = nvr::load(version_bytes(1));
    nvm::Execution execution(image, std::vector<std::string>{});
    const auto event = execution.advance();
    check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == nvm::TrapKind::Program &&
              event.trap.reason == 5,
          "the version fixture traps with reason 5");
    const auto path = scratch_path("neura-vm-tests") / "versions.nra";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << R"(import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let values: List<int32> = new([1, 2]);
        let seen: int32 = 0;
        for (let value in values) {
            values[1] = 5;
            seen = seen + value;
        }
        if (seen == 6) {
            console.print_line("element writes keep the version");
        }
        values.append(3);
        values.remove_at(0);
        for (let value in values) {
            values.append(value);
        }
        return program.ExitCode.Ok;
    };
);
)";
    const auto run = run_captured(build_program({path}));
    check_equal(run.output, std::string("element writes keep the version\n"), "output before the trap");
    check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::Program && run.result.trap.reason == 5,
          "appending during for-each traps with reason 5");
}

} // namespace neura::testing

namespace neura::testing {

// docs/design/Expressions030.md, String chains, Allocation: a chain of k
// runtime string operands creates one text entry and copies its B bytes
// once (NVR 1.9 concat-text); the same chains written with `+` are string
// join trees and do the same (docs/lang/CoreLanguage.md, String chains).
// Built optimized and unoptimized. The counts are the heap's
// test-only counters (RunResult::text_allocations), not the heap peak.
NEURA_TEST(vm, string_chains_allocate_once) {
    const auto directory = scratch_path("neura-vm-tests");
    fs::create_directories(directory);
    const auto program = [&](std::string_view name, std::string_view op) {
        const auto chain = [&](std::initializer_list<std::string_view> operands) {
            std::string text;
            for (const auto operand : operands) {
                if (!text.empty()) text += " " + std::string(op) + " ";
                text += operand;
            }
            return text;
        };
        const auto path = directory / (std::string(name) + ".nra");
        std::ofstream out(path);
        out << "import Std.Program as program;\n\n"
            << "const two = func(a: string, b: string) -> string => " << chain({"a", "b"}) << ";\n"
            << "const four = func(a: string, b: string, c: string, d: string) -> string => "
            << chain({"a", "b", "c", "d"}) << ";\n"
            << "const sixteen = func(a: string, b: string) -> string => "
            << chain({"a", "b", "a", "b", "a", "b", "a", "b", "a", "b", "a", "b", "a", "b", "a", "b"}) << ";\n\n"
            << "export let Main = module : program.Entry (\n"
            << "    export let main = func(args: string[]) -> program.ExitCode {\n"
            << "        if (two(\"ab\", \"\u00e9\") != \"ab\u00e9\") { return program.ExitCode.Failure; }\n"
            << "        if (four(\"a\", \"\", \"bc\", \"d\") != \"abcd\") { return program.ExitCode.Failure; }\n"
            << "        if (sixteen(\"x\", \"yz\") != \"xyzxyzxyzxyzxyzxyzxyzxyz\") { return program.ExitCode.Failure; }\n"
            << "        return program.ExitCode.Ok;\n"
            << "    };\n"
            << ");\n";
        return path;
    };
    // B = 4 + 4 + 24 bytes over the three chains.
    const auto chains = program("text-chains", "+");
    const auto plus = program("text-plus", "+");
    for (const bool optimize : {true, false}) {
        const auto mode = std::string(optimize ? " (optimized)" : " (unoptimized)");
        const auto image = build_program({chains}, {}, optimize);
        const auto run = run_captured(image);
        check(run.result.completed && run.result.status == 0, "chains" + mode + ": " + describe_trap(run.result, image));
        check_equal(run.result.text_allocations, std::uint64_t{3}, "one text allocation per chain" + mode);
        check_equal(run.result.text_bytes_copied, std::uint64_t{32}, "each result byte copied once" + mode);
        const auto added = build_program({plus}, {}, optimize);
        const auto control = run_captured(added);
        check(control.result.completed && control.result.status == 0,
              "plus" + mode + ": " + describe_trap(control.result, added));
        check_equal(control.result.text_allocations, std::uint64_t{3}, "one text allocation per '+' join" + mode);
        check_equal(control.result.text_bytes_copied, std::uint64_t{32}, "each '+' result byte copied once" + mode);
    }
}

// Edge case 41: a chain whose one allocation exceeds the heap budget traps
// with resource exhaustion after every operand ran, and stores nothing.
NEURA_TEST(vm, string_chain_heap_budget_traps_after_operands) {
    const auto path = scratch_path("neura-vm-tests") / "text-chain-budget.nra";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << R"(import Std.Io.Console as console;
import Std.Program as program;

const note = func(text: string, label: string) -> string {
    console.print_line(label);
    return text;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let block = "0123456789012345678901234567890123456789012345678901234567890123";
        let result = note(block, "first") + note(block, "second") + note(block, "third") + block + block + block
            + block + block + block + block + block + block + block + block + block + block;
        console.print_line("stored");
        return program.ExitCode.Ok;
    };
);
)";
    const auto image = build_program({path});
    const auto free = run_captured(image);
    check(free.result.completed, describe_trap(free.result, image));
    check_equal(free.output, std::string("first\nsecond\nthird\nstored\n"), "unlimited run");
    nvm::RunLimits limits;
    // The chain's 1,024-byte result is the run's largest allocation (about
    // 130 cells): a budget 64 cells under the peak fails there.
    limits.max_heap_cells = free.result.peak_heap_cells - 64;
    const auto limited = run_captured(image, limits);
    check(!limited.result.completed && limited.result.trap.kind == TrapKind::HeapLimit,
          "the chain's allocation exceeds the budget: " + describe_trap(limited.result, image));
    check_equal(limited.output, std::string("first\nsecond\nthird\n"), "every operand ran before the trap");
}

} // namespace neura::testing

namespace neura::testing {
namespace {

// Host completions are checked before they become values (machine.cpp,
// host_to_value; docs/design/MemorySafety031.md, gap 15): a Boolean other
// than 0 or 1, text that is not UTF-8, a collection given in the other
// representation, and nesting past 128 levels trap InvalidCompletion, and a
// valid completion of each shape completes. A forged replay trace reaches
// the same checks.
NEURA_TEST(vm, host_completions_are_checked_before_they_become_values) {
    using Kind = nvr::TypeKind;
    // One request whose success type is the last of `extra` (types added to
    // garbage_collection_image's eight), answered with `value`.
    const auto answer = [](const std::vector<nvr::Type>& extra, const nvm::HostValue& value) {
        auto image = garbage_collection_image();
        for (const auto& t : extra) image.types.push_back(t);
        const auto result = static_cast<std::uint32_t>(image.types.size() - 1);
        image.imports = {{"neura.test.get", 1, {}, result, 7}};
        auto& function = image.functions.front();
        function.frame_types = {3, result, 7};
        nvr::Exit get;
        get.kind = nvr::ExitKind::Host;
        get.result_slot = 1;
        get.resume = 1;
        get.error_slot = 2;
        get.error_resume = 1;
        const auto done = function.blocks.back();
        function.blocks = {one_exit(get), done};
        image = nvr::load(nvr::encode(image));
        nvm::Execution execution(image, std::vector<std::string>{});
        auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::HostRequest, "the request is issued");
        execution.complete(nvm::HostCompletion::ok(value));
        return execution.advance();
    };
    const auto rejected = [&](const std::vector<nvr::Type>& extra, const nvm::HostValue& value, const std::string& detail) {
        const auto event = answer(extra, value);
        check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == TrapKind::InvalidCompletion &&
                  event.trap.detail.find(detail) != std::string::npos,
              "rejected: " + detail + (event.kind == nvm::Event::Kind::Trapped ? ", got " + event.trap.detail : ", not trapped"));
    };
    const auto accepted = [&](const std::vector<nvr::Type>& extra, const nvm::HostValue& value, const std::string& label) {
        check(answer(extra, value).kind == nvm::Event::Kind::Completed, "accepted: " + label);
    };

    accepted({{Kind::Bool}}, {1, {}, {}}, "a Boolean 1");
    rejected({{Kind::Bool}}, {2, {}, {}}, "Boolean completion is not zero or one");
    accepted({{Kind::Text}}, {0, "h\xc3\xa9", {}}, "UTF-8 text");
    rejected({{Kind::Text}}, {0, "\xff\xfe", {}}, "text completion is not valid UTF-8");
    rejected({{Kind::Text}}, {0, "\xc3", {}}, "text completion is not valid UTF-8");
    // A list of uint8 (type 8 is uint8 here) is bytes; a list of int32
    // (type 1) is elements.
    accepted({{Kind::Unsigned, 8}, {Kind::List, 0, 8}}, {0, "ab", {}}, "bytes as bytes");
    rejected({{Kind::Unsigned, 8}, {Kind::List, 0, 8}}, {0, {}, {{1, {}, {}}}}, "the wrong collection representation");
    accepted({{Kind::List, 0, 1}}, {0, {}, {{1, {}, {}}, {2, {}, {}}}}, "elements as elements");
    rejected({{Kind::List, 0, 1}}, {0, "ab", {}}, "the wrong collection representation");
    // 128 and 129 nested lists of int32: the innermost value is at depth 128
    // or 129, and the limit is 128.
    for (const unsigned levels : {128U, 129U}) {
        std::vector<nvr::Type> nested{{Kind::List, 0, 1}};
        for (unsigned k = 1; k < levels; ++k) nested.push_back({Kind::List, 0, static_cast<std::uint32_t>(8 + k - 1)});
        nvm::HostValue value{7, {}, {}};
        for (unsigned k = 0; k < levels; ++k) value = nvm::HostValue{0, {}, {value}};
        if (levels == 128U) {
            accepted(nested, value, "128 nested lists");
        } else {
            rejected(nested, value, "host value nesting exceeds 128");
        }
    }
}

NEURA_TEST(vm, concurrent_gc_requires_ordinary_execution) {
    const auto image = nvr::load(nvr::encode(garbage_collection_image()));
    const auto enabled = [&](nvm::RunLimits limits) {
        nvm::TierTimes times(nvm::TierTimes::Clock::now());
        limits.gc = nvm::GCMode::Concurrent;
        limits.tier_times = &times;
        limits.tier = 0;
        const auto result = nvm::run(image, {}, {}, limits);
        check(result.completed && result.status == 0, "GC eligibility control completed");
        return times.describe(nvm::TierTimes::Clock::now()).find("tier: concurrent GC:") != std::string::npos;
    };
    if (!nvm::tier_check_enabled() && !nvm::tier_shadow_enabled() && !std::getenv("NEURA_VERIFY_VM_ROOTS") &&
        !std::getenv("NEURA_EXPERIMENT_GC_JOURNAL"))
        check(enabled({}), "ordinary execution admits the collector");
    nvm::RunLimits debug;
    debug.keep_regions_at_end = true;
    check(!enabled(debug), "debugger keeps serial GC");
    nvm::RunLimits coverage;
    coverage.block_observer = [](auto, auto) {};
    check(!enabled(coverage), "coverage keeps serial GC");
    nvm::RunLimits scoped;
    scoped.host_scope_tracking = true;
    check(!enabled(scoped), "private host scope tracking keeps serial GC");
}

// Each callback keeps its input across allocation churn and a reentrant host
// request. The host converts arrays larger than the initial collection
// threshold, so even a partially built answer needs temporary roots.
NEURA_TEST(vm, concurrent_gc_preserves_nested_callback_values) {
    using Kind = nvr::TypeKind;
    using nvm::HostCompletion;
    using nvm::HostType;
    using nvm::HostValue;
    auto model = garbage_collection_image();
    model.imports = {{"neura.test.exchange", 1, {3}, 3, 7}};
    const auto exchange = [](std::uint32_t input, std::uint32_t resume, std::uint32_t error) {
        nvr::Exit host;
        host.kind = nvr::ExitKind::Host;
        host.arguments = {{ValueKind::Slot, 3, input}};
        host.result_slot = 1;
        host.resume = resume;
        host.error_slot = 2;
        host.error_resume = error;
        return one_exit(host);
    };
    auto& main = model.functions.front();
    main.frame_types = {3, 3, 7};
    main.blocks = {exchange(0, 1, 2), exchange(1, 2, 2), main.blocks.back()};

    nvr::Function callback;
    callback.parameter_count = 1;
    callback.result_type = 3;
    callback.frame_types = {3, 3, 7, 4};
    // Keep one full capture slice rooted in each suspended callback.
    // Otherwise the small-graph policy would exercise only serial fallback.
    callback.frame_types.resize(68, 4);
    for (std::uint32_t slot = 4; slot < callback.frame_types.size(); ++slot) {
        const auto next = static_cast<std::uint32_t>(callback.blocks.size() + 1);
        callback.blocks.push_back(state_block(nvr::StateOp::AllocateObject, next, slot));
    }
    const auto churn = [&] {
        for (unsigned i = 0; i < 256; ++i) {
            const auto next = static_cast<std::uint32_t>(callback.blocks.size() + 1);
            callback.blocks.push_back(state_block(nvr::StateOp::AllocateObject, next, 3));
        }
    };
    churn();
    const auto call = static_cast<std::uint32_t>(callback.blocks.size());
    callback.blocks.push_back(exchange(0, call + 1, 0));
    churn();
    nvr::Exit back;
    back.kind = nvr::ExitKind::Return;
    back.arguments = {{ValueKind::Slot, 3, 1}};
    callback.blocks.push_back(one_exit(back));
    // Recover from a failed request with the original argument.
    callback.blocks[call].exits.front().error_resume = static_cast<std::uint32_t>(callback.blocks.size());
    back.arguments.front().index = 0;
    callback.blocks.push_back(one_exit(back));
    model.functions.push_back(std::move(callback));
    model.callbacks = {{"neura.test.nested", 1, 2}};
    const auto image = nvr::load(nvr::encode(model));

    class Exchange final : public nvm::HostService {
    public:
        explicit Exchange(bool reject) : reject_(reject) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        HostCompletion invoke(const nvm::HostRequest& request) override {
            const auto seq = request.sequence;
            check(seq == requests++ && seq < 4, "nested exchange order");
            const auto expected = payload(reject_ ? 'b' : 'c');
            const auto input = seq == 0 ? HostValue{} : seq == 1 ? payload('a') : seq == 2 ? payload('b') : expected;
            check(request.arguments == std::vector<HostValue>{input}, "guest forwarded all text elements in order");
            if (seq == 3) return HostCompletion::ok();
            if (seq == 2) return reject_ ? HostCompletion::failed({17, {}, {}}) : HostCompletion::ok(expected);
            if (!request.callbacks) fail("nested exchange needs callbacks");
            const auto answer = request.callbacks->call("neura.test.nested", 1, {payload(seq == 0 ? 'a' : 'b')});
            check(answer && *answer == expected, "callback returned the complete array");
            return HostCompletion::ok(answer.value_or(HostValue{}));
        }
        std::uint64_t requests = 0;

    private:
        static HostValue payload(char tag) {
            HostValue value;
            for (unsigned i = 0; i < 8; ++i)
                value.elements.push_back({0, std::string(72, tag) + std::to_string(i), {}});
            return value;
        }
        const HostType array_{Kind::Array, std::vector<HostType>{HostType(Kind::Text)}};
        const nvm::HostSignature signature_{"neura.test.exchange", 1, {array_}, array_, HostType(Kind::Unsigned, 32)};
        bool reject_;
    };
    for (const bool reject : {false, true}) {
        const auto run = [&](bool concurrent) {
            Exchange host(reject);
            nvm::HostRegistry registry;
            registry.add(host);
            nvm::RunLimits limits;
            nvm::TierTimes times(nvm::TierTimes::Clock::now());
            limits.tier_times = &times;
            limits.gc = concurrent ? nvm::GCMode::Concurrent : nvm::GCMode::Serial;
            limits.max_heap_cells = 2400;
            // Soft collections inside the 2400 cells, for a traversal to start at.
            limits.soft_heap_window = 256;
            const auto result = nvm::run(image, nvm::bind(image, registry), {}, limits);
            check(result.completed && result.status == 0 && host.requests == 4 && result.host_requests == 4,
                  "nested callback run: " + describe_trap(result, image));
            if (concurrent && !nvm::tier_check_enabled() && !nvm::tier_shadow_enabled()) {
                const auto report = times.describe(nvm::TierTimes::Clock::now());
                if (report.find("tier: concurrent GC:") != std::string::npos)
                    check(report.find("started 0,") == std::string::npos, "callback traversal never started");
            }
            return result;
        };
        const auto serial = run(false);
        const auto concurrent = run(true);
        check_equal(concurrent.steps, serial.steps, "nested callback steps");
        check_equal(concurrent.peak_heap_cells, serial.peak_heap_cells, "nested callback peak cells");
    }
}

// A host answer must use exactly the representation of its type: bits for a
// Boolean or a number, bytes for text and a byte list, elements for a tuple
// and any other list or array, nothing for void; the empty value (`0` in a
// trace) is valid for every type but a tuple (machine.cpp, host_to_value and
// apply_completion; docs/runtime/NVM.md, "Determinism, limits, and
// observability"). A tuple is the exception: it must hold one element per
// field. Each kind is answered with each representation it does not
// use, live through a stub service and replayed from an edited trace, at every
// tier: the run ends with the invalid completion trap (status 132) naming the
// type and what it held, and the replay reports that trap. The right
// representation and the empty value still complete and replay.
NEURA_TEST(vm, a_host_answer_must_use_exactly_its_types_representation) {
    using Kind = nvr::TypeKind;
    using nvm::HostValue;
    // An image whose entry makes one request of neura.test.get and returns 0.
    // Its success type is the last of `extra` (types after
    // garbage_collection_image's eight; layout 1 is the tuple (int32, text)),
    // or void when `extra` is empty. Function 2 is the callback
    // neura.test.callback, which takes one argument of that type.
    const auto image_for = [](const std::vector<nvr::Type>& extra) {
        auto image = garbage_collection_image();
        for (const auto& t : extra) image.types.push_back(t);
        image.layouts.push_back({nvr::absent, {1, 2}});
        const bool none = extra.empty();
        const auto result = none ? 0U : static_cast<std::uint32_t>(image.types.size() - 1);
        image.imports = {{"neura.test.get", 1, {}, result, 7}};
        auto& function = image.functions.front();
        function.frame_types = {3, none ? 1U : result, 7};
        nvr::Exit get;
        get.kind = nvr::ExitKind::Host;
        get.result_slot = none ? nvr::absent : 1;
        get.resume = 1;
        get.error_slot = 2;
        get.error_resume = 1;
        const auto done = function.blocks.back();
        function.blocks = {one_exit(get), done};
        if (!none) {
            nvr::Function callback;
            callback.parameter_count = 1;
            callback.frame_types = {result};
            nvr::Exit back;
            back.kind = nvr::ExitKind::Return;
            callback.blocks = {one_exit(back)};
            image.functions.push_back(std::move(callback));
            image.callbacks = {{"neura.test.callback", 1, 2}};
        }
        return nvr::load(nvr::encode(image));
    };
    const std::function<nvm::HostType(const nvr::Image&, std::uint32_t)> host_type =
        [&](const nvr::Image& image, std::uint32_t index) {
            const auto& t = image.types[index];
            if (t.kind == Kind::Object) {
                std::vector<nvm::HostType> fields;
                for (const auto field : image.layouts[t.reference].fields) fields.push_back(host_type(image, field));
                return nvm::HostType(t.kind, std::move(fields));
            }
            if (t.kind == Kind::Array || t.kind == Kind::List)
                return nvm::HostType(t.kind, std::vector<nvm::HostType>{host_type(image, t.reference)});
            return nvm::HostType(t);
        };
    // Answers with `value`, after calling the callback with `argument` when
    // that is set.
    class Stub final : public nvm::HostService {
    public:
        Stub(nvm::HostType success, HostValue value, std::optional<HostValue> argument)
            : value_(std::move(value)), argument_(std::move(argument)) {
            signature_ = {"neura.test.get", 1, {}, std::move(success), nvm::HostType(Kind::Unsigned, 32)};
        }
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
            if (argument_ && request.callbacks) request.callbacks->call("neura.test.callback", 1, {*argument_});
            return nvm::HostCompletion::ok(value_);
        }

    private:
        nvm::HostSignature signature_;
        HostValue value_;
        std::optional<HostValue> argument_;
    };
    const auto record = [&](const nvr::Image& image, const nvm::RunLimits& limits, const HostValue& value,
                            std::optional<HostValue> argument = std::nullopt) {
        Stub stub(host_type(image, image.imports.front().success_type), value, std::move(argument));
        nvm::HostRegistry registry;
        registry.add(stub);
        return nvm::record(image, nvm::bind(image, registry), {}, limits);
    };
    const HostValue number{5, {}, {}};
    const HostValue text{0, "x", {}};
    const HostValue list{0, {}, {HostValue{1, {}, {}}}};
    struct Case {
        std::string type;
        std::vector<nvr::Type> extra;
        HostValue right;
        std::vector<std::pair<HostValue, std::string>> wrong;
    };
    std::vector<Case> cases;
    for (const auto& [name, t] : std::vector<std::pair<std::string, nvr::Type>>{
             {"bool", {Kind::Bool}}, {"uint8", {Kind::Unsigned, 8}}, {"uint16", {Kind::Unsigned, 16}},
             {"uint64", {Kind::Unsigned, 64}}, {"int8", {Kind::Signed, 8}}, {"int16", {Kind::Signed, 16}},
             {"int32", {Kind::Signed, 32}}, {"int64", {Kind::Signed, 64}}, {"float32", {Kind::Float, 32}},
             {"float64", {Kind::Float, 64}}, {"bfloat16", {Kind::BFloat, 16}}})
        cases.push_back({name, {t}, HostValue{1, {}, {}}, {{text, "text"}, {list, "a list"}}});
    cases.push_back({"text", {{Kind::Text}}, HostValue{0, "ok", {}}, {{number, "a number"}, {list, "a list"}}});
    cases.push_back({"bytes", {{Kind::Bytes}}, HostValue{0, "ab", {}}, {{number, "a number"}, {list, "a list"}}});
    cases.push_back({"List<uint8>", {{Kind::Unsigned, 8}, {Kind::List, 0, 8}}, HostValue{0, "ab", {}},
                     {{number, "a number"}}});
    cases.push_back({"List<int32>", {{Kind::List, 0, 1}}, HostValue{0, {}, {HostValue{1, {}, {}}, HostValue{2, {}, {}}}},
                     {{number, "a number"}}});
    cases.push_back({"text[]", {{Kind::Array, 0, 2}}, HostValue{0, {}, {HostValue{0, "a", {}}}}, {{number, "a number"}}});
    const HostValue tuple{0, {}, {HostValue{7, {}, {}}, HostValue{0, "a", {}}}};
    cases.push_back({"a tuple", {{Kind::Object, 0, 1}}, tuple, {{number, "a number"}}});
    // A list of tuples whose second field, text, holds a number.
    cases.push_back({"text", {{Kind::Object, 0, 1}, {Kind::List, 0, 8}}, HostValue{0, {}, {tuple}},
                     {{HostValue{0, {}, {HostValue{0, {}, {HostValue{7, {}, {}}, number}}}}, "a number"}}});
    cases.push_back({"void", {}, HostValue{}, {{number, "a number"}, {text, "text"}, {list, "a list"}}});

    for (const auto& item : cases) {
        const auto image = image_for(item.extra);
        const bool callbacks = !item.extra.empty();
        at_every_tier(image, {}, [&](const nvm::RunLimits& limits, const std::string& tier) {
            const auto where = item.type + " at " + tier;
            // The empty value is valid for every type but a tuple, which must
            // hold one element per field.
            std::vector<HostValue> right{item.right};
            if (item.type != "a tuple") right.push_back(HostValue{});
            for (const auto& value : right) {
                const auto answered = record(image, limits, value);
                check(answered.outcome.completed && answered.outcome.status == 0,
                      where + ": the right representation completes: " + answered.trap.detail);
                const auto replayed = nvm::replay(image, nvm::read_trace(nvm::write_trace(answered)), {}, limits);
                check(replayed.matches, where + ": its trace replays: " + replayed.difference);
                if (!callbacks) continue;
                const auto called = record(image, limits, item.right, value);
                check(called.outcome.completed && called.outcome.status == 0,
                      where + ": a callback argument of the right representation completes: " + called.trap.detail);
            }
            for (const auto& [value, held] : item.wrong) {
                const auto detail = "host completion for " + item.type + " holds " + held;
                const auto ends = [&](const nvm::Trace& trace, const std::string& what) {
                    check(!trace.outcome.completed && trace.outcome.trap == nvm::TrapKind::InvalidCompletion &&
                              trace.trap.detail == detail && nvm::exit_status(trace.trap) == 132,
                          where + ": " + what + " holding " + held + " ends with '" + detail + "', got '" +
                              trace.trap.detail + "'");
                };
                const auto replays = [&](nvm::Trace edited, const std::string& what) {
                    const auto replayed = nvm::replay(image, nvm::read_trace(nvm::write_trace(edited)), {}, limits);
                    check_equal(replayed.difference,
                                "the run ended with ill-typed host completion: " + detail +
                                    " instead of completion with status 0",
                                where + ": " + what + " holding " + held + " replayed");
                };
                // Live, through the stub.
                ends(record(image, limits, value), "an answer");
                // Replayed: the honest trace with the answer edited.
                auto edited = record(image, limits, item.right);
                edited.entries.front().completion.value = value;
                replays(edited, "a recorded answer");
                if (!callbacks) continue;
                // A callback argument, live and from an edited trace.
                ends(record(image, limits, item.right, value), "a callback argument");
                auto called = record(image, limits, item.right, item.right);
                check(called.entries.size() == 1 && called.entries.front().callbacks.size() == 1,
                      where + ": the trace records the callback");
                if (called.entries.size() != 1 || called.entries.front().callbacks.size() != 1) continue;
                called.entries.front().callbacks.front().arguments.front() = value;
                replays(called, "a recorded callback argument");
            }
        });
    }
}

// Hand-built images (tests/backend/runtime-checks/README.md;
// docs/design/MemorySafety031.md, gaps 10, 13, 14, 17 and 29). A file whose
// first line is `; expect: STATUS DETAIL` loads and its run traps with that
// exit status and a detail containing DETAIL, the same at tier 0 and at tier
// 2 with a tier cache, with one and two parallel workers, and twice in a row.
// A file whose first line is `; expect-load: FRAGMENT` is rejected by the
// loader as an invalid image with a message containing FRAGMENT.
NEURA_TEST(vm, hand_built_images_are_refused_where_the_loader_or_the_runtime_checks_them) {
    const auto directory = backend_dir(environment) / "runtime-checks";
    std::vector<fs::path> files;
    for (const auto& item : fs::directory_iterator(directory)) {
        if (item.path().extension() == ".nvra") files.push_back(item.path());
    }
    std::sort(files.begin(), files.end());
    std::size_t traps = 0;
    std::size_t rejections = 0;
    for (const auto& path : files) {
        std::ifstream file(path);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto label = path.filename().string();
        const auto first = text.substr(0, text.find('\n'));
        const std::string trap_prefix = "; expect: ";
        const std::string load_prefix = "; expect-load: ";
        if (first.rfind(load_prefix, 0) == 0) {
            ++rejections;
            const auto fragment = first.substr(load_prefix.size());
            try {
                nvr::load(nvr::encode(decompiler::assemble(text)));
                fail(label + ": the loader accepted it");
            } catch (const nvr::LoadError& error) {
                const std::string message = error.what();
                check(error.kind == nvr::LoadError::Kind::Invalid && message.find(fragment) != std::string::npos,
                      label + ": rejected as an invalid image mentioning '" + fragment + "', got " + message);
            }
            continue;
        }
        check(first.rfind(trap_prefix, 0) == 0, label + ": starts with its expectation");
        ++traps;
        const auto line = first.substr(trap_prefix.size());
        const auto space = line.find(' ');
        const int status = std::stoi(line.substr(0, space));
        const auto detail = line.substr(space + 1);
        const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
        // An optional second line `; max-steps: N` gives the run that step limit.
        std::optional<std::uint64_t> step_limit;
        {
            const auto second_start = text.find('\n') + 1;
            const auto second = text.substr(second_start, text.find('\n', second_start) - second_start);
            const std::string prefix = "; max-steps: ";
            if (second.rfind(prefix, 0) == 0) step_limit = std::stoull(second.substr(prefix.size()));
        }
        for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
            for (const std::uint32_t workers : {1U, 2U}) {
                nvm::TierCache cache(image, {});
                nvm::RunLimits limits;
                if (step_limit) limits.max_steps = *step_limit;
                limits.tier = tier;
                limits.tier_cache = tier == 0 ? nullptr : &cache;
                limits.parallel_workers = workers;
                const auto where = label + " at tier " + std::to_string(tier) + " with " + std::to_string(workers) + " workers";
                for (int repeat = 0; repeat < 2; ++repeat) {
                    const auto run = run_captured(image, limits);
                    check(!run.result.completed, where + ": traps");
                    check_equal(nvm::exit_status(run.result.trap), status, where + ": exit status");
                    check(run.result.trap.detail.find(detail) != std::string::npos,
                          where + ": detail '" + run.result.trap.detail + "' contains '" + detail + "'");
                }
            }
        }
    }
    check(traps >= 15 && rejections >= 15, "the corpus has its run-time and load-time cases");
}

// Record descriptors (NVR 1.17): an image with the section is written as
// 1.18, and the described image loads and runs; such an image
// without the section loads, and a RECD section of an image of a minor 0.3.0
// released is opaque.
NEURA_TEST(vm, record_descriptors_load_from_1_17_and_stay_opaque_before) {
    const auto path = backend_dir(environment) / "record-descriptors.nvra";
    std::ifstream file(path);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto bytes = nvr::encode(decompiler::assemble(text));
    check(bytes[6] == nvr::first_post_030_minor && bytes[7] == 0, "an image with RECD is written as 1.18");
    const auto image = nvr::load(bytes);
    check(image.minor_version == nvr::first_post_030_minor, "the described image loads as 1.18");
    // The section is metadata: a 1.17 image without it loads.
    auto stripped = image;
    std::erase_if(stripped.other_sections,
                  [](const nvr::RawSection& raw) { return raw.tag == nvr::record_descriptors_tag; });
    const auto stripped_bytes = nvr::encode(stripped);
    check(stripped_bytes[6] == nvr::first_post_030_minor, "the image without RECD keeps 1.18");
    check(!nvr::decode_record_descriptors(nvr::load(stripped_bytes)), "an image of it without RECD loads");
    auto older = bytes;
    older[6] = nvr::released_minor_version;
    check(nvr::load(older).minor_version == nvr::released_minor_version, "a RECD section of a 1.9 image is opaque");
}

// Managed list runs (docs/runtime/NVM.md; docs/design/MemorySafety031.md,
// gap 13): a batch is clamped by the remaining steps, the heap room below the
// collection threshold and the storage limit, and must stop where the
// element-wise loop stops. A block observer makes every append-run take the
// element-wise path, so the run of tests/fuzz/seeds/append-run-clamps.nra is
// compared with the same run under one, at tier 1, with a step limit and then
// a heap limit at every value up to the run's total (sampled past 1,500
// values): outcome, detail, steps, peak heap cells and output must be equal,
// and each limit must land after a batch at least once. image-fuzz-append-runs
// does the same for mutants of the fuzzer's append-run seeds. The storage
// clamp (Heap::max_elements) cannot bind before the heap limit on a 64-bit
// host and is not tested.
NEURA_TEST(vm, append_runs_stop_where_the_element_wise_loop_stops) {
    const auto image =
        build_program({backend_dir(environment).parent_path() / "fuzz" / "seeds" / "append-run-clamps.nra"});
    struct Outcome {
        Captured run;
        std::uint64_t batched = 0;
    };
    const auto run = [&](nvm::RunLimits limits, bool element_wise) {
        nvm::TierCache cache(image, {});
        limits.tier = 1;
        limits.tier_cache = &cache;
        if (element_wise) limits.block_observer = [](std::uint32_t, std::uint32_t) {};
        Outcome outcome{run_captured(image, limits), 0};
        outcome.batched = cache.statistics().steps.list_run;
        return outcome;
    };
    const auto compare = [&](const nvm::RunLimits& limits, const std::string& where) {
        const auto batched = run(limits, false);
        const auto single = run(limits, true);
        check(single.batched == 0, where + ": a block observer takes the element-wise path");
        const auto& a = batched.run.result;
        const auto& b = single.run.result;
        const bool same = a.completed == b.completed && a.status == b.status && a.trap.kind == b.trap.kind &&
                          a.trap.detail == b.trap.detail && a.steps == b.steps &&
                          a.peak_heap_cells == b.peak_heap_cells && batched.run.output == single.run.output;
        check(same, where + ": batched " + describe_trap(a, image) + ", " + std::to_string(a.steps) + " steps, peak " +
                        std::to_string(a.peak_heap_cells) + "; element-wise " + describe_trap(b, image) + ", " +
                        std::to_string(b.steps) + " steps, peak " + std::to_string(b.peak_heap_cells));
        return batched;
    };
    const auto points = [](std::uint64_t last) {
        std::vector<std::uint64_t> values;
        if (last <= 1500) {
            for (std::uint64_t v = 1; v <= last; ++v) values.push_back(v);
            return values;
        }
        for (std::uint64_t v = 1; v <= 500; ++v) values.push_back(v);
        for (std::uint64_t i = 1; i < 500; ++i) values.push_back(500 + (last - 1000) * i / 500);
        for (std::uint64_t v = last - 499; v <= last; ++v) values.push_back(v);
        return values;
    };
    const auto whole = compare({}, "no limit");
    check(whole.run.result.completed && whole.batched != 0, "the program completes with batched runs");
    for (const bool steps : {true, false}) {
        const auto total = steps ? whole.run.result.steps : whole.run.result.peak_heap_cells;
        std::size_t landed = 0;
        for (const auto value : points(total + 2)) {
            nvm::RunLimits limits;
            (steps ? limits.max_steps : limits.max_heap_cells) = value;
            const auto batched = compare(limits, (steps ? "--max-steps " : "--max-heap-cells ") + std::to_string(value));
            const auto kind = steps ? TrapKind::StepLimit : TrapKind::HeapLimit;
            if (!batched.run.result.completed && batched.run.result.trap.kind == kind && batched.batched != 0) ++landed;
        }
        check(landed != 0, std::string(steps ? "a step" : "a heap") + " limit lands after a batch");
    }
}

#ifndef _WIN32
// How a child process ended, and what it wrote to standard error.
struct Ended {
    bool exited = false;
    int status = -1;
    std::string error;
};

// Runs `body` in a child process with its standard error on a pipe. A body
// that returns ends the child with status 0, and one that throws with 2.
template <class Body>
Ended in_child(Body body) {
    int fds[2];
    check(::pipe(fds) == 0, "a pipe for the child's standard error");
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        ::dup2(fds[1], 2);
        ::close(fds[0]);
        ::close(fds[1]);
        try {
            body();
        } catch (...) {
            std::_Exit(2);
        }
        std::_Exit(0);
    }
    ::close(fds[1]);
    Ended ended;
    char buffer[4096];
    for (;;) {
        const auto count = ::read(fds[0], buffer, sizeof buffer);
        if (count > 0) ended.error.append(buffer, static_cast<std::size_t>(count));
        else if (count < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(fds[0]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ended.exited = WIFEXITED(status);
    ended.status = ended.exited ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
    return ended;
}

// Host memory (docs/runtime/NVM.md; docs/design/MemorySafety031.md, gap 13).
// A child installs the handler every Neura tool installs and runs a program
// whose Nth allocation fails, for N over the whole run (every N up to 40,
// then 40 spread short of the last, so that a child that allocates a little
// less still reaches it), at tier 0 and at tier 3: each child
// ends with status 71 and exactly the one-line diagnostic on standard error,
// never a trap, an exception or a completed run.
NEURA_TEST(vm, a_failed_host_allocation_ends_the_process_with_one_diagnostic) {
    const auto image = build_program({program_path(environment, "collections")});
    const std::string diagnostic(platform::host_memory_diagnostic);
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{3}}) {
        nvm::RunLimits limits;
        limits.tier = tier;
        // The second count, after anything a first run caches for the
        // process, is what a child forked from here allocates.
        std::size_t total = 0;
        for (int i = 0; i < 2; ++i) {
            AllocationFault count;
            const auto run = run_captured(image, limits);
            check(run.result.completed, "collections completes");
            total = count.allocations();
        }
        check(total > 100, "the run allocates");
        std::vector<std::size_t> nths;
        for (std::size_t n = 1; n <= 40; ++n) nths.push_back(n);
        for (std::size_t i = 1; i <= 40; ++i) nths.push_back(40 + (total - 40) * i / 41);
        for (const auto nth : nths) {
            const auto ended = in_child([&] {
                platform::end_process_when_host_memory_runs_out();
                AllocationFault fault(nth);
                run_captured(image, limits);
                std::_Exit(fault.fired() ? 3 : 4);
            });
            const auto where = "tier " + std::to_string(tier) + ", allocation " + std::to_string(nth) + " of " +
                               std::to_string(total);
            check(ended.exited && ended.status == platform::host_memory_exit_status,
                  where + ": exit status " + std::to_string(ended.status) + "\n" + ended.error);
            check_equal(ended.error, diagnostic, where + ": standard error");
        }
    }
}

// A size refused before it is asked for (docs/runtime/NVM.md, "Host
// memory"): tests/backend/size-refusal-in-item.nvra repeats, in a parallel
// item, an array whose bytes pass PTRDIFF_MAX, and the heap throws
// std::bad_array_new_length. run_item ends the process with status 70 and one
// "neura: fatal: internal error: " line, with one and with two workers; it is
// not the item's trap. backend-cli reaches the tool's top level the same way.
NEURA_TEST(vm, sizes_refused_before_allocation_end_as_internal_errors) {
    std::ifstream file(backend_dir(environment) / "size-refusal-in-item.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    const std::string prefix = "neura: fatal: internal error: ";
    for (const std::uint32_t workers : {1U, 2U}) {
        nvm::RunLimits limits;
        limits.parallel_workers = workers;
        // An item's heap budget is the fewer of its declared cells (2^62 here) and the cells the run
        // has left (gap 35), so the run's limit must admit the size for the refusal to be the
        // heap's arithmetic and not the heap limit, as in tests/backend/host-memory.nvra.
        limits.max_heap_cells = std::uint64_t{1} << 62;
        const auto ended = in_child([&] {
            platform::end_process_when_host_memory_runs_out();
            run_captured(image, limits);
        });
        const auto where = std::to_string(workers) + " workers";
        check(ended.exited && ended.status == platform::internal_error_exit_status,
              where + ": exit status " + std::to_string(ended.status) + "\n" + ended.error);
        check(ended.error.rfind(prefix, 0) == 0 && ended.error.size() > prefix.size() + 1 &&
                  ended.error.back() == '\n' && ended.error.find('\n') == ended.error.size() - 1,
              where + ": one internal-error line\n" + ended.error);
    }
}

// A real failure: tests/backend/host-memory.nvra asks for a list of 2^46
// eight-byte elements, past the address space of every supported host, under
// a heap limit that admits it. Under AddressSanitizer the sanitizer's
// allocator reports the request and ends the process itself (no new handler
// runs), so the case is skipped there; backend-cli runs it through neura.
NEURA_TEST(vm, a_request_past_host_memory_ends_the_process) {
#if defined(__SANITIZE_ADDRESS__)
    return;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return;
#endif
#endif
    std::ifstream file(backend_dir(environment) / "host-memory.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{3}}) {
        nvm::RunLimits limits;
        limits.tier = tier;
        limits.max_heap_cells = std::uint64_t{1} << 62;
        const auto ended = in_child([&] {
            platform::end_process_when_host_memory_runs_out();
            run_captured(image, limits);
        });
        const auto where = "tier " + std::to_string(tier);
        check(ended.exited && ended.status == platform::host_memory_exit_status,
              where + ": exit status " + std::to_string(ended.status) + "\n" + ended.error);
        // The C library may write its own lines first (macOS: malloc's
        // "can't allocate region"); the process's own line is the last.
        const std::string diagnostic(platform::host_memory_diagnostic);
        check(ended.error.size() >= diagnostic.size() &&
                  ended.error.compare(ended.error.size() - diagnostic.size(), diagnostic.size(), diagnostic) == 0,
              where + ": standard error ends with the diagnostic\n" + ended.error);
    }
}
#endif

} // namespace
// Gap 34 of docs/design/MemorySafety031.md. A parallel item's step budget is
// the program's (Parallel.limits), and the run's --max-steps bounds the run:
// an item gets the fewer of its declared steps and the steps the run has left
// when it starts, and one that uses up a clamped budget ends the run with the
// run's step-limit trap (Concurrency.md section 12). The image of the same
// shape, with a budget of 7.7e11 steps, is runtime-checks/
// parallel-item-budget-past-the-run-limit.nvra.
namespace {

struct ParallelProgram {
    // `body` is the worker's body; `limit_expression` the ItemLimits it runs under.
    static fs::path write(const std::string& name, const std::string& worker, const std::string& main_body) {
        const auto path = scratch_path("neura-vm-tests") / (name + ".nra");
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "import Std.Program as program;\nimport Std.Concurrent.Parallel as parallel;\n\n"
                            << worker << "\nlet Main = module : program.Entry (\n"
                            << "    export let main = func(args: string[]) -> program.ExitCode {\n"
                            << main_body << "        return program.ExitCode.Ok;\n    };\n);\n";
        return path;
    }
};

const char* spin_worker = R"(const spin = func(start: int) -> int {
    let total = start;
    while (true) {
        total = total + 1;
    }
    return total;
};
)";

// Runs `image` under `max_steps` at tier 0 and tier 2, with one and two workers, twice each.
template <typename Check>
void in_every_configuration(const nvr::Image& image, std::uint64_t max_steps, const std::string& label, Check check_run) {
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
        for (const std::uint32_t workers : {1U, 2U}) {
            nvm::TierCache cache(image, {});
            nvm::RunLimits limits;
            limits.max_steps = max_steps;
            limits.tier = tier;
            limits.tier_cache = tier == 0 ? nullptr : &cache;
            limits.parallel_workers = workers;
            for (int repeat = 0; repeat < 2; ++repeat) {
                check_run(run_captured(image, limits),
                          label + " at tier " + std::to_string(tier) + " with " + std::to_string(workers) + " workers");
            }
        }
    }
}

} // namespace

NEURA_TEST(vm, a_parallel_items_declared_steps_do_not_outlast_the_runs_step_limit) {
    // The item may take 5 million steps, the run 4,000: the run's trap, at the join.
    const auto path = ParallelProgram::write("parallel-clamp", spin_worker,
        "        let results = parallel.map([1], spin, parallel.limits(5000000, 1000000));\n");
    const auto image = build_program({path});
    in_every_configuration(image, 4000, "clamp", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::StepLimit, where + ": the run ends on the step limit");
        check_equal(nvm::exit_status(run.result.trap), 152, where + ": status");
        check(run.result.trap.detail.rfind("4000 steps", 0) == 0, where + ": the run's limit, not the item's: " + run.result.trap.detail);
        check(run.result.trap.detail.find("(item") == std::string::npos, where + ": not reported as the item's");
    });
}

NEURA_TEST(vm, a_parallel_items_own_smaller_limit_still_traps_as_the_item) {
    // Control: the item's declared 1,000 steps are fewer than the run's remaining 100,000.
    const auto path = ParallelProgram::write("parallel-own-limit", spin_worker,
        "        let results = parallel.map([1], spin, parallel.limits(1000, 1000000));\n");
    const auto image = build_program({path});
    in_every_configuration(image, 100000, "own limit", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::StepLimit, where + ": step limit");
        check_equal(nvm::exit_status(run.result.trap), 152, where + ": status");
        check(run.result.trap.detail.find("1000 steps (item 0 of a parallel map)") != std::string::npos,
              where + ": the item's own trap: " + run.result.trap.detail);
    });
}

NEURA_TEST(vm, parallel_items_inside_their_clamp_but_over_the_sum_trap_at_the_join) {
    // Control: each of 20 items takes a few hundred steps, well inside what the run has left at its
    // start; together they pass the run's 20,000. The run's trap comes at the join, as before.
    const auto path = ParallelProgram::write("parallel-sum", R"(const work = func(start: int) -> int {
    let total = start;
    for (let i = 0; i < 300; i++) {
        total = total + i;
    }
    return total;
};
)", "        let items: int[] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20];\n"
    "        let results = parallel.map(items, work, parallel.limits(5000000, 1000000));\n");
    const auto image = build_program({path});
    const auto free = run_captured(image);
    check(free.result.completed, "the program completes under the default limit");
    const auto total = free.result.steps;
    check(total > 3000, "it takes more than 3,000 steps");
    in_every_configuration(image, total - 1, "sum", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::StepLimit, where + ": step limit at the join");
        check(run.result.trap.detail.rfind(std::to_string(total - 1) + " steps", 0) == 0, where + ": the run's text: " + run.result.trap.detail);
        check(run.result.trap.detail.find("(item") == std::string::npos, where + ": the run's, not an item's");
    });
}


// Gap 35: the same for heap cells. An item's heap budget is the fewer of its
// declared cells and the cells the run has left (the run's limit less its live
// cells, counted after a collection so that it does not depend on collection
// timing), and an item that uses up a clamped budget ends the run with the
// run's heap-limit trap.
namespace {

const char* build_worker = R"(const build = func(count: int) -> int {
    let values: List<int> = new;
    for (let i = 0; i < count; i++) {
        values.append(i);
    }
    return values.length;
};
)";

template <typename Check>
void in_every_heap_configuration(const nvr::Image& image, std::uint64_t max_heap_cells, const std::string& label,
                                 Check check_run) {
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
        for (const std::uint32_t workers : {1U, 2U}) {
            nvm::TierCache cache(image, {});
            nvm::RunLimits limits;
            limits.max_heap_cells = max_heap_cells;
            limits.tier = tier;
            limits.tier_cache = tier == 0 ? nullptr : &cache;
            limits.parallel_workers = workers;
            for (int repeat = 0; repeat < 2; ++repeat) {
                check_run(run_captured(image, limits),
                          label + " at tier " + std::to_string(tier) + " with " + std::to_string(workers) + " workers");
            }
        }
    }
}

} // namespace

NEURA_TEST(vm, a_parallel_items_declared_heap_does_not_outlast_the_runs_heap_limit) {
    // The item may hold 100 billion cells and builds a list of 100,000; the run has 1,000.
    const auto path = ParallelProgram::write("parallel-heap-clamp", build_worker,
        "        let results = parallel.map([100000], build, parallel.limits(100000000, 100000000000));\n");
    const auto image = build_program({path});
    in_every_heap_configuration(image, 1000, "heap clamp", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::HeapLimit, where + ": the run ends on the heap limit");
        check_equal(nvm::exit_status(run.result.trap), 137, where + ": status");
        check(run.result.trap.detail.rfind("a parallel item passed the cells the run had left of its 1000-cell limit", 0) == 0,
              where + ": the run's text, not the item's: " + run.result.trap.detail);
    });
}

NEURA_TEST(vm, a_parallel_items_own_smaller_heap_limit_still_traps_as_the_item) {
    // Control: the item's declared 500 cells are fewer than the run's million.
    const auto path = ParallelProgram::write("parallel-own-heap", build_worker,
        "        let results = parallel.map([100000], build, parallel.limits(100000000, 500));\n");
    const auto image = build_program({path});
    in_every_heap_configuration(image, 1000000, "own heap limit", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::HeapLimit, where + ": heap limit");
        check_equal(nvm::exit_status(run.result.trap), 137, where + ": status");
        check(run.result.trap.detail.find("(item 0 of a parallel map)") != std::string::npos,
              where + ": the item's own trap: " + run.result.trap.detail);
    });
}

NEURA_TEST(vm, parallel_items_inside_their_heap_clamp_but_over_the_run_limit_trap_at_the_join) {
    // Control: three items each build a text of 300 bytes inside what the run has left when they start
    // and return it; the run's limit one cell below its peak is passed when the results are imported,
    // and the trap is the run's own, as before.
    const auto path = ParallelProgram::write("parallel-heap-sum", R"(import Std.Text.Strings as strings;

const make = func(count: int) -> string {
    let text = "";
    for (let i = 0; i < count; i++) {
        text = text + "x";
    }
    return text;
};
)", "        let results = parallel.map([300, 300, 300], make, parallel.limits(5000000, 100000000000));\n"
    "        let total = strings.to_bytes(results[0]).length + strings.to_bytes(results[1]).length + strings.to_bytes(results[2]).length;\n"
    "        if (total != 900) { return program.ExitCode.Failure; }\n");
    const auto image = build_program({path});
    // With a window of one cell every allocation collects first, so the
    // peak holds no garbage: it is what the run needs.
    nvm::RunLimits tight;
    tight.soft_heap_window = 1;
    const auto free = run_captured(image, tight);
    check(free.result.completed && free.result.status == 0, "the program completes under the default limit: " + describe_trap(free.result, image));
    const auto peak = free.result.peak_heap_cells;
    in_every_heap_configuration(image, peak - 1, "sum", [&](const auto& run, const std::string& where) {
        check(!run.result.completed && run.result.trap.kind == TrapKind::HeapLimit,
              where + ": heap limit at the join, with " + std::to_string(peak - 1) + " cells: " + describe_trap(run.result, image));
        check(run.result.trap.detail.find("(item") == std::string::npos &&
                  run.result.trap.detail.find("a parallel item passed") == std::string::npos,
              where + ": the join's own trap, not a clamp: " + run.result.trap.detail);
    });
}

// Every heap limit from 1 to the unconstrained peak of a parallel program: each run equals the
// unconstrained one or ends on the heap limit, and the answer does not depend on the worker count.
NEURA_TEST(vm, every_heap_limit_of_a_parallel_program_ends_as_the_free_run_did_or_on_the_heap_limit) {
    const auto path = ParallelProgram::write("parallel-heap-sweep", R"(const make = func(count: int) -> int {
    let values: List<int> = new;
    for (let i = 0; i < count; i++) {
        values.append(i);
    }
    return values.length;
};
)", "        let results = parallel.map([20, 40, 60], make, parallel.limits(5000000, 100000000000));\n"
    "        if (results[0] + results[1] + results[2] != 120) { return program.ExitCode.Failure; }\n");
    const auto image = build_program({path});
    const auto free = run_captured(image);
    check(free.result.completed && free.result.status == 0, "the free run completes: " + describe_trap(free.result, image));
    const auto peak = free.result.peak_heap_cells;
    check(peak > 1, "the program allocates");
    for (std::uint64_t limit = 1; limit <= peak; ++limit) {
        std::optional<std::pair<bool, std::uint64_t>> first;
        for (const std::uint32_t workers : {1U, 2U}) {
            nvm::RunLimits limits;
            limits.max_heap_cells = limit;
            limits.parallel_workers = workers;
            const auto run = run_captured(image, limits);
            const auto label = "limit " + std::to_string(limit) + " with " + std::to_string(workers) + " workers";
            if (run.result.completed) {
                check_equal(run.result.status, free.result.status, label + ": status");
                check_equal(run.result.steps, free.result.steps, label + ": steps");
            } else {
                check(run.result.trap.kind == TrapKind::HeapLimit, label + ": ended on the heap limit, not " + run.result.trap.detail);
            }
            const std::pair<bool, std::uint64_t> outcome{run.result.completed, run.result.steps};
            if (!first) first = outcome;
            check(*first == outcome, label + ": the same outcome as with one worker");
        }
    }
}

} // namespace neura::testing
