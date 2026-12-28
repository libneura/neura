// IRtoNeuronConversion: the compiled graphs compute what the source says.
// Results are compared with the NeuraIR reference evaluator from the
// optimization tests, which shares no code with the converter or NVM.

#include "fixtures.hpp"

#include "backend/converter.hpp"
#include "cli/source_loader.hpp"
#include "ir-optimization/evaluator.hpp"
#include "lift/hints.hpp"
#include "lift/proof.hpp"
#include "ir-optimization/optimizer.hpp"
#include "neura-ir/float.hpp"
#include "nvr/names.hpp"
#include "neura-ir/integer.hpp"
#include "neura-ir/specialize.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/inline_limit.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <tuple>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

using backend::FunctionOrigin;

fs::path fixture(const Environment& environment, std::string_view name) {
    return backend_dir(environment) / "fixtures" / (std::string(name) + ".nra");
}

struct Compiled {
    IrProgram program;
    backend::Conversion conversion;
    nvr::Image image;
};

// Builds `file` with every function of `module` converted as well, so that
// tests can call those functions directly.
Compiled compile_with_functions(const fs::path& file, std::string_view module) {
    Compiled result;
    result.program = lower_files({file});
    auto optimized = result.program;
    optimize(optimized);
    const auto owner = find_symbol(optimized, module);
    backend::ConversionOptions options;
    for (SymbolId id = 0; id < optimized.symbols.size(); ++id) {
        const auto& symbol = optimized.symbols[id];
        if (symbol.owner == owner && symbol.kind == SymbolKind::Function) {
            options.extra_functions.push_back(id);
        }
    }
    result.conversion = backend::convert(optimized, options);
    result.image = nvr::load(nvr::encode(result.conversion.image));
    return result;
}

std::uint32_t function_index(const Compiled& compiled, SymbolId symbol) {
    for (std::uint32_t i = 0; i < compiled.conversion.functions.size(); ++i) {
        const auto& origin = compiled.conversion.functions[i];
        if (origin.role == FunctionOrigin::Role::Function && origin.symbol == symbol) {
            return i;
        }
    }
    fail("function " + qualified_name(compiled.program, symbol) + " was not converted");
}

std::uint64_t encode(const Value& value, unsigned width) {
    if (value.kind == Value::Kind::Bool) {
        return value.boolean ? 1 : 0;
    }
    const auto mask = width == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
    return (value.negative ? std::uint64_t{0} - value.magnitude : value.magnitude) & mask;
}

Value decode(std::uint64_t bits, const IrType& type) {
    if (type.kind == TypeKind::Bool) {
        return bool_value(bits != 0);
    }
    if (type.kind == TypeKind::Float) {
        Value value;
        value.kind = Value::Kind::Float;
        value.type = type;
        value.magnitude = bits;
        return value;
    }
    const auto format = *specified_integer_format(type);
    if (format.is_signed && format.bits < 64 && ((bits >> (format.bits - 1)) & 1U) != 0) {
        const auto magnitude = (std::uint64_t{1} << format.bits) - bits;
        return integer_value(type, true, magnitude);
    }
    if (format.is_signed && format.bits == 64 && static_cast<std::int64_t>(bits) < 0) {
        return integer_value(type, true, std::uint64_t{0} - bits);
    }
    return integer_value(type, false, bits);
}

std::vector<std::uint64_t> operands(const IrType& type, bool exhaustive) {
    if (type.kind == TypeKind::Bool) {
        return {0, 1};
    }
    if (type.kind == TypeKind::Float) {
        // Zeros, ones, halves, extremes, subnormals, infinities, a NaN, and
        // pseudo-random encodings.
        const auto format = *float_format(type);
        const auto w = format.width();
        const auto f = format.fraction_bits;
        const auto sign = std::uint64_t{1} << (w - 1);
        const auto ones = ((std::uint64_t{1} << format.exponent_bits) - 1) << f;
        const auto one = format.bias() << f;
        std::vector<std::uint64_t> values{0, sign, one, one | sign, one - (std::uint64_t{1} << f), one + 1,
                                          1, sign | 1, ones - 1, ones, ones | sign, ones | (std::uint64_t{1} << (f - 1)),
                                          (format.bias() + 3) << f, (std::uint64_t{1} << f) - 1};
        std::uint64_t state = w * 7919;
        for (int i = 0; i < (exhaustive ? 24 : 10); ++i) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            values.push_back((state >> 11) & (w == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << w) - 1));
        }
        return values;
    }
    const auto format = *specified_integer_format(type);
    const auto mask = format.bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << format.bits) - 1;
    std::vector<std::uint64_t> values;
    if (format.bits == 8) {
        for (std::uint64_t v = 0; v < 256; v += exhaustive ? 1 : 3) {
            values.push_back(v);
        }
        if (!exhaustive) {
            values.push_back(255);
            values.push_back(128);
            values.push_back(127);
        }
        return values;
    }
    values = {0, 1, 2, 3, 5, 10, 49, 50, 100, mask, mask - 1, mask >> 1, (mask >> 1) + 1, (mask >> 1) - 1};
    std::uint64_t state = format.bits;
    for (int i = 0; i < 24; ++i) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        values.push_back((state >> (i % 2 == 0 ? 40 : 3)) & mask);
    }
    return values;
}

// The NVM fault that corresponds to a fault the evaluator reports.
nvm::TrapKind fault_kind(const std::string& reason) {
    if (reason == "index out of bounds") return nvm::TrapKind::IndexOutOfBounds;
    if (reason == "read of an uninitialized field") return nvm::TrapKind::UninitializedField;
    if (reason == "use of a destroyed object") return nvm::TrapKind::InvalidHandle;
    return nvm::TrapKind::Program;
}

struct Comparison {
    std::size_t returned = 0;
    std::size_t trapped = 0;
};

// Calls `name` on every combination of operands in the evaluator and in the
// compiled image and requires the same result or the same failure.
Comparison compare_function(const Compiled& compiled, Evaluator& evaluator, std::string_view name, bool exhaustive) {
    const auto symbol = find_symbol(compiled.program, name);
    const auto& function = compiled.program.symbols[symbol];
    const auto index = function_index(compiled, symbol);
    std::vector<std::vector<std::uint64_t>> domains;
    std::vector<IrType> types;
    for (const auto parameter : function.parameters) {
        types.push_back(compiled.program.symbols[parameter].type);
        domains.push_back(operands(types.back(), exhaustive && function.parameters.size() <= 2));
    }
    Comparison comparison;
    std::vector<std::size_t> position(domains.size(), 0);
    for (;;) {
        std::vector<Value> values;
        std::vector<std::uint64_t> raw;
        for (std::size_t i = 0; i < domains.size(); ++i) {
            raw.push_back(domains[i][position[i]]);
            values.push_back(decode(raw.back(), types[i]));
        }
        const auto expected = evaluator.call(symbol, values);
        nvm::Execution execution(compiled.image, index, raw);
        const auto event = execution.advance();
        std::ostringstream label;
        label << name << "(";
        for (std::size_t i = 0; i < values.size(); ++i) {
            label << (i == 0 ? "" : ", ") << describe(values[i]);
        }
        label << ")";
        switch (expected.status) {
        case Status::Returned: {
            check(event.kind == nvm::Event::Kind::Completed,
                  label.str() + ": evaluator returned " + describe(*expected.result) + ", image " +
                      (event.kind == nvm::Event::Kind::Trapped ? nvm::describe(event.trap, compiled.image) : "paused"));
            const auto width = expected.result->kind == Value::Kind::Bool    ? 1U
                               : expected.result->kind == Value::Kind::Float ? float_format(function.type)->width()
                                                                              : specified_integer_format(function.type)->bits;
            check_equal(event.result, encode(*expected.result, width), label.str() + " result bits");
            ++comparison.returned;
            break;
        }
        case Status::Faulted:
            check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == fault_kind(expected.reason),
                  label.str() + ": evaluator faulted (" + expected.reason + "), image " +
                      (event.kind == nvm::Event::Kind::Completed ? "returned " + std::to_string(event.result)
                                                                 : nvm::describe(event.trap, compiled.image)));
            ++comparison.trapped;
            break;
        case Status::Trapped:
            check(event.kind == nvm::Event::Kind::Trapped && event.trap.kind == nvm::TrapKind::Program &&
                      event.trap.reason == expected.trap_reason,
                  label.str() + ": evaluator stopped (" + expected.reason + "), image " +
                      (event.kind == nvm::Event::Kind::Completed ? "returned " + std::to_string(event.result)
                                                                 : nvm::describe(event.trap, compiled.image)));
            ++comparison.trapped;
            break;
        case Status::Unsupported:
            fail(label.str() + ": the evaluator does not model this call: " + expected.reason);
        case Status::Exited:
            // These fixtures call no host service, so none can end the process.
            fail(label.str() + ": the evaluator reports a process exit in a function without host calls");
        case Status::LimitReached:
            break;
        }
        std::size_t i = 0;
        for (; i < position.size(); ++i) {
            if (++position[i] < domains[i].size()) {
                break;
            }
            position[i] = 0;
        }
        if (i == position.size()) {
            break;
        }
    }
    return comparison;
}

// Lines the program printed, according to the evaluator's effect list.
std::string expected_output(const Outcome& outcome) {
    std::string output;
    for (const auto& effect : outcome.effects) {
        output += effect.arguments.at(0).text + "\n";
    }
    return output;
}

} // namespace

NEURA_TEST(conversion, conjunction_is_one_relu_neuron) {
    // docs/Project.md: `left && right` on two Boolean parameters becomes a
    // single ReLU neuron with weights 1, 1 and bias -1.
    const auto compiled = compile_with_functions(fixture(environment, "both"), "Logic");
    const auto index = function_index(compiled, find_symbol(compiled.program, "Logic.both"));
    const auto& function = compiled.image.functions[index];
    check_equal(function.blocks.size(), std::size_t{1}, "blocks in both()");
    const auto& graph = compiled.image.graphs[function.blocks[0].graph];
    check_equal(graph.input_lanes, 2U, "input lanes");
    check_equal(graph.nodes.size(), std::size_t{1}, "neurons");
    const auto& node = graph.nodes[0];
    check(node.activation == nvr::Activation::Relu && node.bias == -1 && node.edges.size() == 2 &&
              node.edges[0].weight == 1 && node.edges[1].weight == 1,
          "the neuron is relu(left + right - 1)");
    check(graph.outputs == std::vector<std::uint32_t>{2}, "the neuron is the only output");
    std::string table;
    for (std::uint64_t left = 0; left < 2; ++left) {
        for (std::uint64_t right = 0; right < 2; ++right) {
            nvm::Execution execution(compiled.image, index, std::vector<std::uint64_t>{left, right});
            const auto event = execution.advance();
            check(event.kind == nvm::Event::Kind::Completed, "both() completes");
            table += std::to_string(event.result);
        }
    }
    check_equal(table, std::string("0001"), "truth table in the order 00, 01, 10, 11");
}

NEURA_TEST(conversion, functions_agree_with_the_reference_evaluator) {
    const auto compiled = compile_with_functions(fixture(environment, "arithmetic"), "Arithmetic");
    Evaluator evaluator(compiled.program);
    evaluator.initialize();
    const std::map<std::string, bool> functions{
        {"Arithmetic.add_i8", true},       {"Arithmetic.sub_u8", true},
        {"Arithmetic.mul_i8", true},       {"Arithmetic.div_i8", true},
        {"Arithmetic.div_u8", false},      {"Arithmetic.negate_i8", true},
        {"Arithmetic.mixed_i8", false},    {"Arithmetic.guarded_i8", true},
        {"Arithmetic.compare_i16", false}, {"Arithmetic.poly_i32", false},
        {"Arithmetic.clamp_i64", false},   {"Arithmetic.triangle_u64", false},
        {"Arithmetic.sum_to_u16", false},  {"Arithmetic.first_root_above_i32", false},
        {"Arithmetic.recursive_sum_u8", false}, {"Arithmetic.swap_difference_u32", false},
        {"Arithmetic.rem_i8", true},       {"Arithmetic.rem_u8", true},
        {"Arithmetic.to_unsigned_i8", true}, {"Arithmetic.to_signed_u8", true},
        {"Arithmetic.narrow_i16", false},  {"Arithmetic.widen_u8", true},
        {"Arithmetic.digit_sum_u8", true},
    };
    Comparison total;
    for (const auto& [name, exhaustive] : functions) {
        const auto comparison = compare_function(compiled, evaluator, name, exhaustive);
        check(comparison.returned > 0, name + " returned for some inputs");
        total.returned += comparison.returned;
        total.trapped += comparison.trapped;
    }
    check(total.trapped > 0, "some inputs reach an undefined result");
}

// A loaded image's edge lists are cut from one block that the image owns.
// Assigning over a loaded image, by move or by copy, must not let that block
// go while the graphs being replaced are still in it, and a copy of a graph or
// a node may outlive the image it was copied from. (Run under the address
// sanitizer, this is the check that no list frees into, grows in or reads
// from a block that is gone.)
NEURA_TEST(conversion, a_loaded_image_may_be_assigned_over_and_its_graphs_copied_out) {
    const auto bytes = nvr::encode(build_program({backend_dir(environment) / "programs" / "computation.nra"}));
    const auto reference = nvr::load(bytes);
    // A graph whose last node has edges.
    std::size_t g = 0;
    while (g < reference.graphs.size() &&
           (reference.graphs[g].nodes.empty() || reference.graphs[g].nodes.back().edges.empty())) {
        ++g;
    }
    check(g < reference.graphs.size(), "the image has a graph with edges");
    if (g == reference.graphs.size()) return;
    const auto& edges = reference.graphs[g].nodes.back().edges;
    // Move assignment over a loaded image, from a temporary and from a name.
    auto image = nvr::load(bytes);
    image = nvr::load(bytes);
    auto other = nvr::load(bytes);
    image = std::move(other);
    other = nvr::load(bytes);
    check(image.graphs == reference.graphs && other.graphs == reference.graphs, "an image moved over a loaded image");
    // Copy assignment over a loaded image, twice, then growth of a list that
    // stayed in the image's block, then a move over the result.
    image = reference;
    image = other;
    check(image.graphs == reference.graphs, "an image copied over a loaded image");
    for (int i = 0; i < 64; ++i) image.graphs[g].nodes.back().edges.push_back({0, i});
    check_equal(image.graphs[g].nodes.back().edges.size(), edges.size() + 64, "a list grown after the copy");
    image = nvr::load(bytes);
    auto copy = reference;
    copy = image;
    copy = reference;
    check(copy.graphs == reference.graphs, "an image copied over a copy");
    // Copies of an image, a graph and a node that outlive the image.
    nvr::Image whole;
    nvr::Graph graph;
    nvr::Node node;
    std::vector<nvr::Graph> graphs;
    {
        auto loaded = nvr::load(bytes);
        whole = loaded;
        graph = loaded.graphs[g];
        node = loaded.graphs[g].nodes.back();
        graphs = loaded.graphs;
        loaded = nvr::Image{};
    }
    check(whole.graphs == reference.graphs, "a copy that outlives its image");
    check(graph == reference.graphs[g], "a graph copied out of its image");
    check(node == reference.graphs[g].nodes.back(), "a node copied out of its image");
    check(graphs == reference.graphs, "the graphs copied out of an image");
    // A list given to another node, and a moved image that carries its block.
    graph.nodes.front().edges.assign(edges.begin(), edges.end());
    graph.nodes.front().edges.push_back({0, 1});
    node.edges = std::move(graph.nodes.front().edges);
    check_equal(node.edges.size(), edges.size() + 1, "a list moved to another node");
    auto moved = std::move(image);
    image = nvr::Image{};
    check(moved.graphs == reference.graphs, "a moved image");
    check(nvr::load(nvr::encode(moved)).graphs == reference.graphs, "the image encodes and loads as before");
}

NEURA_TEST(conversion, floats_agree_with_the_reference_evaluator) {
    // Float arithmetic, comparisons, and conversions in compiled functions,
    // including literal operands, a loop, and traps on out-of-range
    // conversions.
    const auto compiled = compile_with_functions(fixture(environment, "floats"), "Floats");
    Evaluator evaluator(compiled.program);
    evaluator.initialize();
    Comparison total;
    for (const auto* name : {"Floats.add16", "Floats.multiply_bf16", "Floats.divide32", "Floats.subtract64",
                             "Floats.ordered32", "Floats.scaled32", "Floats.truncate32", "Floats.from_int16",
                             "Floats.narrow64", "Floats.polynomial64"}) {
        const auto comparison = compare_function(compiled, evaluator, name, true);
        check(comparison.returned > 0, std::string(name) + " returned for some inputs");
        total.returned += comparison.returned;
        total.trapped += comparison.trapped;
    }
    check(total.trapped > 0, "out-of-range conversions trap");
}

NEURA_TEST(conversion, structures_agree_with_the_reference_evaluator) {
    // Objects, collections, and loops: results, program traps, and runtime
    // faults must match the evaluator on every input of each 8-bit domain.
    const auto compiled = compile_with_functions(fixture(environment, "structures"), "Structures");
    Evaluator evaluator(compiled.program);
    evaluator.initialize();
    Comparison total;
    for (const auto* name : {"Structures.two_counters", "Structures.construction_order", "Structures.list_sum",
                             "Structures.element", "Structures.remove", "Structures.grow_while_iterating",
                             "Structures.skip_and_stop"}) {
        const auto comparison = compare_function(compiled, evaluator, name, true);
        check(comparison.returned > 0, std::string(name) + " returned for some inputs");
        total.returned += comparison.returned;
        total.trapped += comparison.trapped;
    }
    check(total.trapped > 0, "some inputs trap or fault");
}

NEURA_TEST(conversion, programs_print_what_the_evaluator_records) {
    // Whole programs within the evaluator's model: the evaluator's effect
    // list and NVM's captured stdout must agree byte for byte.
    const std::map<std::string, std::string> programs{
        {"computation", "Computation"}, {"short-circuit", "ShortCircuit"}, {"integers", "Integers"},
        {"loops", "Loops"}, {"objects", "Objects"}, {"collections", "Collections"},
    };
    for (const auto& [name, module] : programs) {
        const auto path = program_path(environment, name);
        const auto program = lower_files({path});
        Evaluator evaluator(program);
        for (const auto& outcome : evaluator.initialize()) {
            check(outcome.status == Status::Returned, std::string(name) + ": initializer " + describe(outcome));
        }
        const auto main = find_symbol(program, module + ".main");
        const auto expected = evaluator.call(main, {Value{}});
        check(expected.status == Status::Returned, std::string(name) + ": " + describe(expected));
        const auto image = build_program({path});
        const auto run = run_captured(image);
        check(run.result.completed, std::string(name) + ": " + describe_trap(run.result, image));
        check_equal(run.output, expected_output(expected), std::string(name) + ": stdout");
    }
}

NEURA_TEST(conversion, initialization_order_matches_the_evaluator) {
    // Two files, top-level statements, literal and computed module globals,
    // and a top-level object: the start function and the evaluator must
    // produce the same output in the same order.
    const auto path = backend_dir(environment) / "initialization" / "main.nra";
    const auto program = lower_files({path, backend_dir(environment) / "initialization" / "settings.nra"});
    Evaluator evaluator(program);
    std::string expected;
    for (const auto& outcome : evaluator.initialize()) {
        check(outcome.status == Status::Returned, "initialization: " + describe(outcome));
        expected += expected_output(outcome);
    }
    const auto run = evaluator.call(find_symbol(program, "App.main"), {Value{}});
    check(run.status == Status::Returned, "main: " + describe(run));
    expected += expected_output(run);
    const auto image = build_program({path});
    const auto captured = run_captured(image);
    check(captured.result.completed, describe_trap(captured.result, image));
    check_equal(captured.output, expected, "stdout of the initialization program");
    std::ifstream file(backend_dir(environment) / "initialization" / "main.out");
    const std::string recorded((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    check_equal(captured.output, recorded, "stdout matches main.out");
}

NEURA_TEST(conversion, any_keeps_the_same_mebibyte_text_handle) {
    const auto path = environment.source_dir / "tests" / "matching" / "programs" / "any-storage.nra";
    const auto image = build_program({path});
    const auto names = nvr::decode_names(image).value();
    const auto original = std::ranges::find(names.globals, "original");
    const auto packed = std::ranges::find(names.globals, "erased.text");
    check(original != names.globals.end() && packed != names.globals.end(), "the original and packed text storage");
    const std::vector<std::string> inputs{std::string(1U << 20, 'q')};
    nvm::Execution execution(image, inputs);
    const auto event = execution.advance();
    check(event.kind == nvm::Event::Kind::HostRequest, "the packed text compared equal");
    const auto globals = execution.debug_snapshot().globals;
    const auto handle = globals[original - names.globals.begin()].bits;
    check(handle != 0, "the source text is a live entry");
    check_equal(globals[packed - names.globals.begin()].bits, handle, "packing retained precisely the same handle");
    CapturingConsole console;
    execution.complete(console.invoke(event.request));
    const auto finish = execution.advance();
    check(finish.kind == nvm::Event::Kind::Completed && finish.status == 0, "collection and field round trip");
}

NEURA_TEST(conversion, any_marks_only_its_active_reference) {
    const auto path = backend_dir(environment) / "any" / "collector.nra";
    // The first run finds the real handle. In the second image an integer
    // with exactly those bits replaces that same object in the global any.
    std::uint64_t handle = 0;
    for (const bool overwrite : {false, true}) {
        auto program = lower_files({path});
        if (overwrite) {
            bool replaced = false;
            const std::function<void(IrNode&)> set_bits = [&](IrNode& node) {
                if (node.op == IrOp::Integer && node.text == "123456") {
                    node.text = std::to_string(handle);
                    replaced = true;
                }
                for (auto* region : {&node.operands, &node.body, &node.alternative})
                    for (auto& child : *region) set_bits(child);
            };
            for (auto& body : program.bodies)
                for (auto& instruction : body.instructions) set_bits(instruction);
            check(replaced, "the scalar overwrite uses the observed handle bits");
        }
        const auto image = nvr::load(nvr::encode(backend::build(std::move(program)).image));
        const auto names = nvr::decode_names(image).value();
        const auto raw = std::ranges::find(names.globals, "stored.reference");
        const auto scalar = std::ranges::find(names.globals, "stored.bits");
        check(raw != names.globals.end() && scalar != names.globals.end(), "the carrier has distinct typed roots");
        nvm::RunLimits limits;
        limits.max_heap_cells = 768;
        nvm::Execution execution(image, std::span<const std::string>{}, limits);
        CapturingConsole console;
        auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::HostRequest, "the object survived bounded allocation");
        const auto stored = execution.debug_snapshot().globals[raw - names.globals.begin()].bits;
        check(stored > 0, "the reference word contains a live handle");
        if (!overwrite) {
            handle = stored;
            continue;
        }
        check_equal(stored, handle, "both runs reached the same object");
        execution.complete(console.invoke(event.request));
        event = execution.advance();
        check(event.kind == nvm::Event::Kind::HostRequest, "the scalar overwrite completed");
        const auto globals = execution.debug_snapshot().globals;
        check_equal(globals[raw - names.globals.begin()].bits, std::uint64_t{0}, "the inactive reference was cleared");
        check_equal(globals[scalar - names.globals.begin()].bits, handle, "the scalar equals the old handle");
        const auto entries = execution.heap_entry_widths();
        check(std::ranges::none_of(entries, [&](const auto& entry) { return entry.handle == handle; }),
              "the scalar word did not keep the old object alive");
        execution.complete(console.invoke(event.request));
        check(execution.advance().kind == nvm::Event::Kind::Completed, "the run completed");
        check_equal(console.output(), std::string("kept\nreleased\n"), "both collection checkpoints");
    }
}

NEURA_TEST(conversion, optimized_and_unoptimized_images_agree) {
    for (const auto& entry : fs::directory_iterator(backend_dir(environment) / "programs")) {
        if (entry.path().extension() != ".nra") {
            continue;
        }
        const auto optimized = build_program({entry.path()}, {}, true);
        const auto unoptimized = build_program({entry.path()}, {}, false);
        const auto a = run_captured(optimized);
        const auto b = run_captured(unoptimized);
        const auto label = entry.path().filename().string();
        check(a.result.completed == b.result.completed && a.result.status == b.result.status,
              label + ": " + describe_trap(a.result, optimized) + " vs " + describe_trap(b.result, unoptimized));
        check_equal(a.output, b.output, label + ": stdout");
    }
}

NEURA_TEST(conversion, scalar_temporaries_share_words_across_loops_and_calls) {
    for (const std::string name : {"loops", "collections", "objects"}) {
        auto program = lower_files({program_path(environment, name)});
        optimize(program);
        const auto build = [&](bool reuse, bool debug = false) {
            backend::ConversionOptions options;
            options.reuse_temporary_slots = reuse;
            options.debug_statements = debug;
            return nvr::encode(backend::convert(program, options).image);
        };
        const auto before = nvr::load(build(false));
        const auto after = nvr::load(build(true));
        const auto a = run_captured(before);
        const auto b = run_captured(after);
        check(a.result.completed && b.result.completed, name + " completes");
        check_equal(b.output, a.output, name + " output");
        check_equal(b.result.steps, a.result.steps, name + " steps");
        check_equal(b.result.host_requests, a.result.host_requests, name + " requests");
        const auto named = [](const nvr::Image& image) {
            const auto names = nvr::decode_names(image).value();
            std::vector<std::tuple<std::size_t, std::string, std::uint32_t>> result;
            for (std::size_t f = 0; f < names.slots.size(); ++f) {
                for (std::size_t s = 0; s < names.slots[f].size(); ++s) {
                    if (!names.slots[f][s].empty())
                        result.emplace_back(f, names.slots[f][s], image.functions.at(f).frame_types.at(s));
                }
            }
            return result;
        };
        check(named(before) == named(after), name + " retains every named variable and its type");
        bool smaller = false;
        check_equal(after.functions.size(), before.functions.size(), name + " function count");
        for (std::size_t f = 0; f < after.functions.size(); ++f) {
            const auto old_words = before.functions[f].frame_types.size();
            const auto new_words = after.functions[f].frame_types.size();
            check(new_words <= old_words, name + " no frame grows");
            smaller |= new_words < old_words;
        }
        check(smaller, name + " shares temporary words");
        check(build(true, true) == build(false, true), name + " preserves the debug layout");
    }
}

NEURA_TEST(conversion, loop_exit_clears_dead_scalars_before_a_host_call) {
    auto program = lower_files({fixture(environment, "temporary-loop")});
    optimize(program);
    const auto build = [&](bool reuse) {
        backend::ConversionOptions options;
        options.reuse_temporary_slots = reuse;
        return nvr::load(nvr::encode(backend::convert(program, options).image));
    };
    const auto before = build(false);
    const auto after = build(true);
    const auto a = run_captured(before);
    const auto b = run_captured(after);
    check(a.result.completed && b.result.completed, "both loops complete");
    check_equal(a.output, std::string("sum\n"), "the sum stays live on exit");
    check_equal(b.output, a.output, "same output");
    check_equal(b.result.steps, a.result.steps, "same steps");
    check_equal(b.result.host_requests, a.result.host_requests, "same requests");

    const auto names = nvr::decode_names(after).value();
    const auto main = std::ranges::find(names.functions, "TemporaryLoop.main");
    check(main != names.functions.end(), "found the loop function");
    const auto index = main - names.functions.begin();
    const auto& fn = after.functions.at(index);
    const auto& original = before.functions.at(index);
    const auto& slots = names.slots.at(index);
    std::size_t resets = 0;
    for (std::size_t i = 0; i < fn.blocks.size(); ++i) {
        const auto& block = fn.blocks[i];
        for (std::size_t j = 0; j < block.exits.size(); ++j) {
            const auto& exit = block.exits[j];
            const auto first = original.blocks.at(i).exits.at(j).assignments.size();
            for (std::size_t k = first; k < exit.assignments.size(); ++k) {
                const auto& assignment = exit.assignments[k];
                const auto slot = assignment.slot;
                check(exit.kind == nvr::ExitKind::Continue && slot >= fn.parameter_count, "clears a local on a branch");
                check(slot >= slots.size() || slots[slot].empty(), "clears an anonymous temporary");
                const auto& value = assignment.value;
                check(value.kind == nvr::ValueKind::Constant && !nvr::is_reference(after.types.at(value.type).kind),
                      "clears a scalar");
                const auto& bytes = after.constants.at(value.index).payload;
                check(std::ranges::all_of(bytes, [](auto byte) { return byte == 0; }), "writes zero");
                ++resets;
            }
        }
    }
    check(resets != 0, "a branch clears a loop temporary");
}

NEURA_TEST(conversion, unsupported_operations_are_diagnosed) {
    for (const auto& entry : fs::directory_iterator(backend_dir(environment) / "unsupported")) {
        std::ifstream input(entry.path());
        std::string header;
        std::getline(input, header);
        const std::string prefix = "// expect: ";
        check(header.starts_with(prefix), entry.path().string() + " starts with an expectation");
        std::istringstream expectation(header.substr(prefix.size()));
        std::size_t line = 0;
        std::size_t column = 0;
        char colon = 0;
        expectation >> line >> colon >> column;
        std::string message;
        std::getline(expectation >> std::ws, message);
        const auto label = entry.path().filename().string();
        try {
            backend::build(lower_files({entry.path()}));
            fail(label + ": the build succeeded");
        } catch (const Diagnostic& error) {
            check(std::string(error.what()).find(message) != std::string::npos,
                  label + ": expected '" + message + "', got '" + error.what() + "'");
            check(error.span.line == line && error.span.column == column,
                  label + ": expected " + std::to_string(line) + ":" + std::to_string(column) + ", got " +
                      describe(error.span));
        }
    }
}

NEURA_TEST(conversion, identical_operations_share_one_graph) {
    const auto image = build_program({fixture(environment, "shared-multiplier")});
    std::size_t multipliers = 0;
    std::size_t sites = 0;
    for (std::uint32_t g = 0; g < image.graphs.size(); ++g) {
        if (image.graphs[g].input_lanes == 64 && image.graphs[g].nodes.size() > 300) {
            ++multipliers;
            for (const auto& function : image.functions) {
                for (const auto& block : function.blocks) {
                    sites += block.graph == g ? 1 : 0;
                }
            }
        }
    }
    check_equal(multipliers, std::size_t{1}, "int32 multiplier graphs");
    check_equal(sites, std::size_t{2}, "blocks using the multiplier");
    check_equal(run_captured(image).output, std::string("24\n"), "output");
}

// Jump threading: no exit resumes at a block that evaluates nothing and only
// continues elsewhere (a poll is an effect, so a block that only polls stays), except inside a cycle of such blocks (an empty endless
// loop, kept so that it still runs) or the entry block.
NEURA_TEST(conversion, exits_skip_jump_only_blocks) {
    std::size_t checked = 0;
    for (const auto& entry : fs::directory_iterator(backend_dir(environment) / "programs")) {
        if (entry.path().extension() != ".nra") continue;
        const auto image = build_program({entry.path()});
        for (const auto& function : image.functions) {
            const auto jump_only = [&](std::uint32_t index) {
                const auto& block = function.blocks.at(index);
                return block.inputs.empty() && image.graphs[block.graph].nodes.empty() && block.exits.size() == 1 &&
                       block.exits.front().kind == nvr::ExitKind::Continue && block.exits.front().assignments.empty() &&
                       !block.exits.front().poll;
            };
            for (const auto& block : function.blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::Continue && exit.kind != nvr::ExitKind::Call &&
                        exit.kind != nvr::ExitKind::State) {
                        continue;
                    }
                    ++checked;
                    if (!jump_only(exit.resume)) continue;
                    // Allowed only when the jump-only chain returns to itself.
                    auto target = exit.resume;
                    bool cycle = false;
                    for (std::size_t hops = 0; hops <= function.blocks.size() && jump_only(target); ++hops) {
                        target = function.blocks[target].exits.front().resume;
                        if (target == exit.resume) {
                            cycle = true;
                            break;
                        }
                    }
                    check(cycle, entry.path().filename().string() + ": an exit resumes at a jump-only block");
                }
            }
        }
    }
    check(checked > 1000, "too few exits were checked");
}

NEURA_TEST(conversion, conversion_is_deterministic) {
    for (const auto& entry : fs::directory_iterator(backend_dir(environment) / "programs")) {
        if (entry.path().extension() == ".nra") {
            check(nvr::encode(backend::build(lower_files({entry.path()})).image) ==
                      nvr::encode(backend::build(lower_files({entry.path()})).image),
                  entry.path().filename().string() + ": two builds differ");
        }
    }
}

NEURA_TEST(conversion, lift_hints_are_optional) {
    // The LIFT section is optional metadata (docs/runtime/NVR.md, "Lift
    // hints"): leaving it out changes nothing else, raises no format
    // version, and every hint the converter writes passes the structural
    // proof against its block.
    const auto program = program_path(environment, "computation");
    auto with_hints = backend::build(lower_files({program})).image;
    backend::BuildOptions options;
    options.lift_hints = false;
    const auto without_hints = backend::build(lower_files({program}), options).image;
    const auto hints = lift::decode_hints(with_hints);
    check(!hints.empty(), "the default build records lift hints");
    check(lift::decode_hints(without_hints).empty(), "--no-lift-hints omits LIFT");
    for (const auto& [key, form] : hints) {
        const auto& block = with_hints.functions[key.first].blocks[key.second];
        check(lift::prove_structure(with_hints, block, with_hints.graphs[block.graph], *form),
              "hint for function " + std::to_string(key.first) + " block " + std::to_string(key.second) +
                  " regenerates its block");
    }
    check(nvr::encode(with_hints).size() > nvr::encode(without_hints).size(), "the section takes bytes");
    check(nvr::load(nvr::encode(with_hints)).minor_version == nvr::load(nvr::encode(without_hints)).minor_version,
          "the section raises no format version");
    check(lift::strip_hints(with_hints), "the default build has a LIFT section");
    check(with_hints == without_hints, "the hints are the only difference");
}

NEURA_TEST(conversion, source_map_is_optional) {
    auto with_map = backend::build(lower_files({program_path(environment, "computation")})).image;
    backend::BuildOptions options;
    options.source_map = false;
    auto without_map = backend::build(lower_files({program_path(environment, "computation")}), options).image;
    // The LIFT section is optional metadata of its own (lift_hints_are_optional).
    check(lift::strip_hints(with_map) && lift::strip_hints(without_map), "both builds carry lift hints");
    check(with_map.source_map.has_value() && !with_map.source_map->empty(), "the default build has a source map");
    check(!without_map.source_map.has_value(), "--no-source-map omits SMAP");
    check(without_map.other_sections.empty(), "--no-source-map omits NAME");
    check(with_map.other_sections.size() == 1 && with_map.other_sections.front().tag == nvr::names_tag,
          "the default build has a NAME section");
    with_map.source_map.reset();
    with_map.other_sections.clear();
    check(with_map == without_map, "the source map and names are the only differences");
    const auto rebuilt = backend::build(lower_files({program_path(environment, "computation")}));
    // Program files are labeled relative to their common directory and
    // standard library files by their path below the library root.
    bool program_label = false;
    for (const auto& location : *rebuilt.image.source_map) {
        if (location.path == "computation.nra") {
            program_label = true;
            continue;
        }
        check(location.path.starts_with("std/") && location.path.ends_with(".nra"),
              "source map label " + location.path + " is relative");
    }
    check(program_label, "the program's own blocks are labeled computation.nra");
}

// A payload enum is a run of value words: a uint32 tag, then its payload words pooled by type. Optional and Result
// over a payload that needs no allocation allocate nothing, a function returns an enum's words, a word that the
// variant does not use is zero, empty text or the nil collection, and the words carry the binding's name.
NEURA_TEST(conversion, payload_enums_are_value_words) {
    using Kind = nvr::TypeKind;
    // The functions use generic library enums, so the program is specialized as `neura build` does.
    Compiled compiled;
    compiled.program = lower_files({fixture(environment, "enum-words")});
    auto specialized = compiled.program;
    materialize_reference_storage(specialized);
    specialize(specialized);
    check_inline_limit(specialized);
    optimize(specialized);
    backend::ConversionOptions options;
    const auto module = find_symbol(specialized, "Words");
    for (SymbolId id = 0; id < specialized.symbols.size(); ++id) {
        const auto& symbol = specialized.symbols[id];
        if (symbol.owner == module && symbol.kind == SymbolKind::Function) options.extra_functions.push_back(id);
    }
    compiled.conversion = backend::convert(specialized, options);
    compiled.image = nvr::load(nvr::encode(compiled.conversion.image));
    const auto names = nvr::decode_names(compiled.image).value();
    const auto index_of = [&](std::string_view name) {
        return function_index(compiled, find_symbol(compiled.program, "Words." + std::string(name)));
    };
    const auto words_of = [&](std::string_view name) {
        return compiled.image.functions[index_of(name)].more_results.size() + 1;
    };
    check_equal(words_of("some"), std::size_t{2}, "Optional<int> is a tag and an int32");
    // Ok(int) and Err(Error) share the int32 word: the tag, then int32, then Error's words but its int32.
    check_equal(words_of("ok"), std::size_t{8}, "Result<int> is 1 + 7 words");
    check_equal(words_of("count"), std::size_t{4}, "Token is a tag, an int32, a text and a list");
    for (const auto* name : {"some", "unwrap", "ok", "count", "tag"}) {
        for (const auto& block : compiled.image.functions[index_of(name)].blocks) {
            for (const auto& exit : block.exits) {
                check(exit.kind != nvr::ExitKind::State || (exit.operation != nvr::StateOp::AllocateObject &&
                                                            exit.operation != nvr::StateOp::ReadField),
                      std::string(name) + " allocates no object and reads no field");
            }
        }
    }
    // Token.Count leaves its text word empty and its list word nil.
    const auto count = index_of("count");
    bool empty_text = false;
    bool nil_list = false;
    for (const auto& block : compiled.image.functions[count].blocks) {
        for (const auto& exit : block.exits) {
            if (exit.kind != nvr::ExitKind::Return) continue;
            for (const auto& value : exit.arguments) {
                if (value.kind != nvr::ValueKind::Constant) continue;
                const auto& constant = compiled.image.constants[value.index];
                const auto kind = compiled.image.types[constant.type].kind;
                empty_text = empty_text || (kind == Kind::Text && constant.payload.empty());
                nil_list = nil_list || (kind == Kind::List && constant.payload.empty());
            }
        }
    }
    check(empty_text, "an unused text word is the empty text");
    check(nil_list, "an unused list word is the nil collection constant");
    check_equal(compiled.image.minor_version, std::uint16_t{7}, "enum results make the image NVR 1.7");
    const auto& slots = names.slots[index_of("tag")];
    check(slots.size() >= 4 && slots[0] == "token.tag" && slots[1] == "token.Count.0" && slots[2] == "token.Name.0" &&
              slots[3] == "token.Items.0",
          "an enum parameter's words are named by tag and payload");
}

#ifndef _WIN32

// A tuple crosses a host call, and a host callback, as one word in its heap layout. The program's tuples are
// words inline: the call boxes its argument, unboxes the payload of its result, and the callback is a boundary
// function that unboxes its parameter and boxes its result.
NEURA_TEST(conversion, tuples_cross_host_calls_and_callbacks_boxed) {
    using Kind = nvr::TypeKind;
    const auto fixtures = backend_dir(environment) / "fixtures" / "tuple-host";
    // The trusted library tree: the standard library with one more module.
    const auto library = fs::temp_directory_path() / ("neura-tuple-host-" + std::to_string(::getpid()));
    fs::remove_all(library);
    // A copy, not links: the loader trusts a file by its real path below the root.
    fs::create_directories(library);
    fs::copy(library_root() / "std", library / "std", fs::copy_options::recursive);
    fs::copy(fixtures / "probe", library / "std" / "probe", fs::copy_options::recursive);
    const auto main = fs::canonical(fixtures / "main.nra");
    auto program = lower_sources({main}, {main.parent_path()}, library);
    const auto converted = backend::build(std::move(program));
    fs::remove_all(library);
    const auto image = nvr::load(nvr::encode(converted.image));

    // The callback and the import carry boxed tuples; no function of either has result words.
    check_equal(image.callbacks.size(), std::size_t{1}, "one callback");
    const auto& callback = image.functions[image.callbacks.front().function];
    check_equal(callback.parameter_count, std::uint32_t{1}, "the callback takes one word");
    check(callback.more_results.empty() && image.types[callback.result_type].kind == Kind::Object,
          "the callback returns one boxed tuple");
    check(image.types[callback.frame_types[0]].kind == Kind::Object, "the callback takes a boxed tuple");
    check_equal(image.imports.size() >= 1, true, "the host call is imported");

    const nvm::HostType word{Kind::Signed, 32};
    const nvm::HostType flag{Kind::Bool};
    const nvm::HostType text{Kind::Text};
    const nvm::HostType inner(Kind::Object, std::vector<nvm::HostType>{text, flag});
    const nvm::HostType pair(Kind::Object, std::vector<nvm::HostType>{word, inner});
    const nvm::HostType visited(Kind::Object, std::vector<nvm::HostType>{word, text});

    class Echo final : public nvm::HostService {
    public:
        explicit Echo(nvm::HostSignature signature) : signature_(std::move(signature)) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
            arguments = request.arguments;
            const nvm::HostValue sent{0, {}, {{7, {}, {}}, {0, "seven", {}}}};
            if (request.callbacks != nullptr) visited = request.callbacks->call("neura.test.visit", 1, {sent});
            return nvm::HostCompletion::ok(request.arguments.front());
        }
        std::vector<nvm::HostValue> arguments;
        std::optional<nvm::HostValue> visited;

    private:
        nvm::HostSignature signature_;
    };
    Echo echo({"neura.test.echo", 1, {pair}, pair, {Kind::Unsigned, 32}});
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    registry.add(echo);
    const auto run = nvm::run(image, nvm::bind(image, registry), std::vector<std::string>{});
    check(run.completed, describe_trap(run, image));
    check_equal(console.output(), std::string("seven7true\n"), "the program sees the tuple the host returned");
    const nvm::HostValue expected{0, {}, {{7, {}, {}}, {0, {}, {{0, "seven", {}}, {1, {}, {}}}}}};
    check(echo.arguments == std::vector{expected}, "the host receives the argument as one tuple");
    const nvm::HostValue visit_result{0, {}, {{8, {}, {}}, {0, "seven?", {}}}};
    check(echo.visited.has_value() && *echo.visited == visit_result, "the callback takes and gives one tuple");
}

// A starting host binding (NeuraIR 1.20, Concurrency.md section 6): a host
// binding whose result is Started<T>. Lowering accepts T as host data or
// Unit and records the success type; any other T is E0710 at the
// declaration. The library is copied with one more module, as above.
NEURA_TEST(conversion, starting_host_bindings_are_checked_in_lowering) {
    const auto library = fs::temp_directory_path() / ("neura-starting-" + std::to_string(::getpid()));
    const auto program_dir = library.string() + "-program";
    fs::remove_all(library);
    fs::remove_all(program_dir);
    fs::create_directories(library / "std" / "probe");
    fs::create_directories(program_dir);
    fs::copy(library_root() / "std", library / "std", fs::copy_options::recursive | fs::copy_options::skip_existing);
    const auto main = fs::path(program_dir) / "main.nra";
    std::ofstream(main, std::ios::binary) << R"(import Std.Probe.Starting as probe;
import Std.Program as program;
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last value = probe.number(4);
        return program.ExitCode.Ok;
    };
);
)";
    const auto probe = [&](const std::string& success, const std::string& extra = {}) {
        std::ofstream(library / "std" / "probe" / "starting.nra", std::ios::binary)
            << "import Std.Concurrent.Internal.Started as started;\n"
               "export let Starting = module (\n"
               "    export let Box = class (\n"
               "        export let init = func { };\n"
               "    );\n"
               "    export let number = func(n: int64) -> int64 {\n"
               "        last request = start_number(n);\n"
               "        return match (request.wait()) {\n"
               "            started.HostOutcome.Ok(_) => 1,\n"
               "            started.HostOutcome.Error(_) => -1,\n"
               "        };\n"
               "    };\n"
               "    let start_number = func(n: int64) -> started.Started<" + success +
                   "> host(\"neura.probe.number\", 1);\n" + extra +
               ");\n";
    };
    const auto cleanup = [&] {
        fs::remove_all(library);
        fs::remove_all(program_dir);
    };
    try {
        probe("int64");
        const auto program = lower_sources({fs::canonical(main)}, {fs::canonical(program_dir)}, library);
        bool found = false;
        for (const auto& symbol : program.symbols) {
            if (symbol.name != "start_number") continue;
            found = true;
            check(symbol.host_binding && symbol.host_binding->started, "start_number is a starting binding");
            check_equal(symbol.host_binding->success.name, std::string("int64"), "its success type");
            check_equal(symbol.host_binding->version, std::uint32_t{1}, "its version");
        }
        check(found, "start_number is in the program");

        probe("Box");
        bool rejected = false;
        try {
            lower_sources({fs::canonical(main)}, {fs::canonical(program_dir)}, library);
        } catch (const Diagnostic& error) {
            rejected = true;
            check_equal(std::string(error.code()), std::string("E0710"), "the code");
            check_equal(std::string(error.what()),
                        std::string("a starting host binding returns Started<T> with T host data or Unit"),
                        "the message");
            check_equal(error.span.line, std::size_t{13}, "reported at the declaration");
            check(error.span.file.ends_with("starting.nra"), "in the library module: " + error.span.file);
        }
        check(rejected, "Started<Box> is rejected");

        // Started<T> is declared in std/concurrent and has only a uint64
        // field, so the Std.Concurrent handle rule alone would make it
        // transferable; #NotThreadSafe is checked first (Concurrency.md
        // section 5.1), so even library code cannot spawn with one.
        probe("int64", "    let keep = func(request: started.Started<int64>) -> int64 => 0;\n"
                       "    export let give_away = func() -> int64 {\n"
                       "        last request = start_number(1);\n"
                       "        scope {\n"
                       "            spawn keep(request);\n"
                       "        }\n"
                       "        return 0;\n"
                       "    };\n");
        std::ofstream(main, std::ios::binary) << R"(import Std.Probe.Starting as probe;
import Std.Program as program;
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last value = probe.give_away();
        return program.ExitCode.Ok;
    };
);
)";
        bool kept = false;
        try {
            // Transfers are checked on the specialized program, which the build makes.
            backend::build(lower_sources({fs::canonical(main)}, {fs::canonical(program_dir)}, library));
        } catch (const Diagnostic& error) {
            kept = true;
            check_equal(std::string(error.code()), std::string("E0602"), "a started request is not transferable");
            check(std::string(error.what()).find("is not transferable") != std::string::npos, error.what());
            // The library's spawn is reported at the program's call that reaches it.
            check(error.span.file.ends_with("main.nra"), "reported in the program: " + error.span.file);
            check_equal(error.span.line, std::size_t{5}, "at the call of give_away");
        }
        check(kept, "a spawn with a Started<int64> is rejected");
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
}

// A `T?` of a record is no host data: a host binding cannot answer one or
// take one, and a host callback cannot take or give one, each E0710 at the
// declaration. So no host answer, and no foreign call through the host
// services of Std.DynamicForeign, writes the tag word of such an optional:
// a construction in the program writes 0 or 1.
NEURA_TEST(conversion, a_record_optional_does_not_cross_the_host_boundary) {
    const auto library = fs::temp_directory_path() / ("neura-record-host-" + std::to_string(::getpid()));
    const auto program_dir = library.string() + "-program";
    fs::remove_all(library);
    fs::remove_all(program_dir);
    fs::create_directories(library / "std" / "probe");
    fs::create_directories(program_dir);
    fs::copy(library_root() / "std", library / "std", fs::copy_options::recursive | fs::copy_options::skip_existing);
    const auto main = fs::path(program_dir) / "main.nra";
    std::ofstream(main, std::ios::binary) << R"(import Std.Probe.Answers as probe;
import Std.Program as program;
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last value = probe.used();
        return program.ExitCode.Ok;
    };
);
)";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"    let answer = func -> Answer host(\"neura.probe.answer\", 1);\n",
         "a host result needs exactly Ok or Ok(T), and Error(uint32)"},
        {"    let take = func(p: P?) -> Plain host(\"neura.probe.take\", 1);\n",
         "this parameter cannot cross the host boundary"},
        {"    let called = func(p: P?) -> int64 { return 0; } callback(\"neura.probe.called\", 1);\n",
         "this parameter cannot cross the host boundary"},
        {"    let given = func(n: int64) -> P? { return nil; } callback(\"neura.probe.given\", 1);\n",
         "a host callback result must be void or cross the host boundary"},
    };
    const auto cleanup = [&] {
        fs::remove_all(library);
        fs::remove_all(program_dir);
    };
    try {
        for (const auto& [declaration, message] : cases) {
            std::ofstream(library / "std" / "probe" / "answers.nra", std::ios::binary)
                << "export let Answers = module (\n"
                   "    export const P = record (name: string, n: int64);\n"
                   "    export const Answer = enum (Ok(P?), Error(uint32));\n"
                   "    export const Plain = enum (Ok(int64), Error(uint32));\n"
                << declaration
                << "    export let used = func -> int64 => 0;\n"
                   ");\n";
            bool rejected = false;
            try {
                lower_sources({fs::canonical(main)}, {fs::canonical(program_dir)}, library);
            } catch (const Diagnostic& error) {
                rejected = true;
                check_equal(std::string(error.code()), std::string("E0710"), "the code for " + declaration);
                check_equal(std::string(error.what()), message, "the message for " + declaration);
                check(error.span.file.ends_with("answers.nra"), "in the library module: " + error.span.file);
            }
            check(rejected, "refused: " + declaration);
        }
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
}

#endif


} // namespace neura::testing
