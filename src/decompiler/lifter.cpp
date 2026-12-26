#include "lifter.hpp"

#include "lift/proof.hpp"
#include "lift/recognize.hpp"
#include "nvm/machine.hpp"

#include <algorithm>
#include <cstdio>
#include <map>

namespace neura::decompiler {
namespace {

std::uint64_t mask(unsigned width) { return lift::width_mask(width); }

bool floating(const nvr::Type& type) { return lift::is_floating(type); }

// Graph lanes of each input word, and evaluation with each word set to a
// value, for the exhaustive check.
class Words {
public:
    Words(const nvr::Image& image, const nvr::Block& block) : graph_(image.graphs.at(block.graph)) {
        std::uint32_t lane = 0;
        for (const auto& value : block.inputs) {
            offsets_.push_back(lane);
            widths_.push_back(nvr::lane_count(image.types.at(value.type)));
            lane += widths_.back();
        }
        total_ = lane;
    }

    std::uint32_t total_lanes() const { return total_; }
    const std::vector<unsigned>& widths() const { return widths_; }

    // The block's graph with each input word set to the given value, or
    // nothing when the graph overflows.
    std::optional<std::vector<std::int64_t>> outputs(const std::vector<std::uint64_t>& words) const {
        std::vector<std::int64_t> wires(graph_.input_lanes, 0);
        for (std::size_t i = 0; i < words.size(); ++i) {
            for (unsigned b = 0; b < widths_[i]; ++b) {
                wires[offsets_[i] + b] = static_cast<std::int64_t>((words[i] >> b) & 1U);
            }
        }
        if (nvm::evaluate_graph(graph_, wires)) {
            return std::nullopt;
        }
        std::vector<std::int64_t> result;
        for (const auto output : graph_.outputs) {
            result.push_back(wires[output]);
        }
        return result;
    }

    // A compiled expression on the same words, or nothing when its graph
    // overflows.
    std::optional<std::uint64_t> run(const nvr::Graph& graph, const std::vector<std::uint64_t>& words) const {
        std::vector<std::int64_t> wires(graph.input_lanes, 0);
        std::size_t lane = 0;
        for (std::size_t i = 0; i < words.size(); ++i) {
            for (unsigned b = 0; b < widths_[i]; ++b) {
                wires[lane++] = static_cast<std::int64_t>((words[i] >> b) & 1U);
            }
        }
        if (nvm::evaluate_graph(graph, wires)) {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < graph.outputs.size(); ++i) {
            value |= static_cast<std::uint64_t>(wires[graph.outputs[i]] & 1) << i;
        }
        return value;
    }

    static std::uint64_t word(const std::vector<std::int64_t>& outputs, std::uint32_t first, std::uint32_t count) {
        std::uint64_t value = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            value |= static_cast<std::uint64_t>(outputs[first + i] & 1) << i;
        }
        return value;
    }

private:
    const nvr::Graph& graph_;
    std::vector<std::uint32_t> offsets_;
    std::vector<unsigned> widths_;
    std::uint32_t total_ = 0;
};

// What the lifted form of a block depends on besides its image's tables. The
// search and the replay (lift/recognize.cpp, lift/proof.cpp) read the graph,
// the kinds and types of the inputs, which of them are one input, the kinds
// of the exits, and the lanes the exits read. An exit's other fields the
// replay copies, so they match whatever they are, with two exceptions: the
// replay builds a trap exit from its reason alone, and gives an exit that
// ends the function no assignments.
std::vector<std::uint32_t> lifting_key(const nvr::Block& block) {
    std::vector<std::uint32_t> key{block.graph, block.selector_start, static_cast<std::uint32_t>(block.inputs.size())};
    for (const auto& value : block.inputs) {
        const auto first = std::ranges::find_if(block.inputs, [&](const nvr::Value& other) {
            return other.kind == value.kind && other.index == value.index;
        });
        key.insert(key.end(), {static_cast<std::uint32_t>(value.kind), value.type,
                               static_cast<std::uint32_t>(first - block.inputs.begin())});
    }
    const auto add = [&](const nvr::Value& value) {
        const bool lanes = value.kind == nvr::ValueKind::Lanes;
        key.insert(key.end(),
                   {static_cast<std::uint32_t>(value.kind), lanes ? value.type : 0, lanes ? value.index : 0});
    };
    for (const auto& exit : block.exits) {
        key.insert(key.end(),
                   {static_cast<std::uint32_t>(exit.kind), static_cast<std::uint32_t>(exit.assignments.size()),
                    static_cast<std::uint32_t>(exit.arguments.size())});
        for (const auto& assignment : exit.assignments) {
            add(assignment.value);
        }
        for (const auto& argument : exit.arguments) {
            add(argument);
        }
        if (exit.kind == nvr::ExitKind::Trap) {
            key.insert(key.end(), {exit.reason, exit.poll, static_cast<std::uint32_t>(exit.scheduler), exit.target,
                                   static_cast<std::uint32_t>(exit.operation), exit.immediate, exit.result_slot,
                                   exit.resume, exit.error_slot, exit.error_resume, exit.receiver_non_nil});
        }
    }
    return key;
}

} // namespace

const LiftedBlock& BlockLifter::lift(std::uint32_t function, std::uint32_t block) {
    const auto [found, added] = known_.try_emplace(lifting_key(image_.functions.at(function).blocks.at(block)));
    if (added) found->second = lift_block(image_, function, block, options_);
    return found->second;
}

LiftedBlock lift_block(const nvr::Image& image, std::uint32_t function_index, std::uint32_t block_index,
                       const LiftOptions& options) {
    const auto& block = image.functions.at(function_index).blocks.at(block_index);
    auto recognition = lift::recognize(image, function_index, block_index);
    LiftedBlock lifted;
    switch (recognition.status) {
    case lift::Recognition::Status::Trivial:
        lifted.evidence = Evidence::None;
        return lifted;
    case lift::Recognition::Status::Lifted:
        static_cast<lift::LiftedForm&>(lifted) = std::move(recognition.form);
        lifted.evidence = Evidence::Structural;
        return lifted;
    case lift::Recognition::Status::Unrecognized:
        break;
    }
    lifted.evidence = Evidence::Circuit;
    if (!recognition.searched) {
        return lifted;
    }

    // No structural match. A small block whose values agree with the graph on
    // every input is lifted by exhaustive evaluation.
    const Words model(image, block);
    std::size_t normal_exits = 0;
    for (const auto& exit : block.exits) {
        normal_exits += exit.kind == nvr::ExitKind::Trap ? 0 : 1;
    }
    // The type of each value the exits read, keyed by its first lane.
    std::map<std::uint32_t, std::uint32_t> targets;
    for (const auto& exit : block.exits) {
        for (const auto& value : exit.arguments) {
            if (value.kind == nvr::ValueKind::Lanes) targets.emplace(value.index, value.type);
        }
        for (const auto& assignment : exit.assignments) {
            if (assignment.value.kind == nvr::ValueKind::Lanes) targets.emplace(assignment.value.index, assignment.value.type);
        }
    }
    const auto& options_per_value = recognition.candidates;
    if (model.total_lanes() <= options.exhaustive_lanes && !options_per_value.empty() &&
        std::all_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& e) { return e.kind != nvr::ExitKind::Trap; }) &&
        normal_exits <= 1) {
        const auto total = std::uint64_t{1} << model.total_lanes();
        for (const auto& [lane, found] : options_per_value) {
            const auto width = nvr::lane_count(image.types.at(targets.at(lane)));
            ExpressionPtr proven;
            for (const auto& candidate : found) {
                const auto compiled = lift::expression_circuit(image, model.widths(), *candidate);
                bool equal = true;
                for (std::uint64_t bits = 0; bits < total && equal; ++bits) {
                    std::vector<std::uint64_t> words;
                    std::uint64_t rest = bits;
                    for (const auto w : model.widths()) {
                        words.push_back(rest & mask(w));
                        rest >>= w;
                    }
                    const auto outputs = model.outputs(words);
                    const auto got = model.run(compiled, words);
                    equal = outputs && got && Words::word(*outputs, lane, width) == *got;
                }
                if (equal) {
                    proven = candidate;
                    break;
                }
            }
            if (!proven) {
                lifted.evidence = Evidence::Circuit;
                lifted.values.clear();
                return lifted;
            }
            lifted.values[lane] = proven;
        }
        lifted.evidence = Evidence::Exhaustive;
        lifted.lanes_checked = model.total_lanes();
        return lifted;
    }
    return lifted;
}

std::optional<nvr::Block> regenerate(const nvr::Image& image, std::uint32_t function, std::uint32_t block,
                                     const LiftedBlock& lifted, nvr::Graph& graph) {
    const auto& original = image.functions.at(function).blocks.at(block);
    if (lifted.evidence != Evidence::Structural || !lifted.dispatch.empty()) {
        return std::nullopt;
    }
    // The order in which the recognition matched the block: the order its
    // values are computed in, which fixes the order of its checks. A block
    // that several values leave through one exit, such as a tuple returned
    // in words, has that order only from the match.
    const auto ordered = lifted.computation_order();
    return lift::replay(image, original, ordered, lifted.condition, lifted.exit_when_true, graph, nullptr,
                        lifted.shared ? &lifted.schedule : nullptr);
}


std::string render(const nvr::Image& image, const Expression& e, const std::vector<std::string>& names) {
    switch (e.kind) {
    case Expression::Kind::Input:
        return e.input < names.size() ? names[e.input] : "in" + std::to_string(e.input);
    case Expression::Kind::Immediate: {
        const auto& t = image.types.at(e.type);
        if (t.kind == nvr::TypeKind::Bool) {
            return e.bits != 0 ? "true" : "false";
        }
        if (nvr::is_reference(t.kind) && e.bits == 0) {
            return "nil";
        }
        if (t.kind == nvr::TypeKind::Signed) {
            const auto value = t.width < 64 && ((e.bits >> (t.width - 1)) & 1U) != 0
                                   ? static_cast<std::int64_t>(e.bits | ~mask(t.width))
                                   : static_cast<std::int64_t>(e.bits);
            return std::to_string(value);
        }
        if (floating(t)) {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "float%u(0x%llx)", t.width, static_cast<unsigned long long>(e.bits));
            return buffer;
        }
        return std::to_string(e.bits);
    }
    case Expression::Kind::Unary: {
        const auto operand = render(image, *e.operands[0], names);
        if (e.op == "!") return "!" + operand;
        if (e.op == "index") return "index(" + operand + ")";
        return "-" + operand;
    }
    case Expression::Kind::Convert: {
        const auto& t = image.types.at(e.type);
        std::string name;
        switch (t.kind) {
        case nvr::TypeKind::Signed: name = "int" + std::to_string(t.width); break;
        case nvr::TypeKind::Unsigned: name = "uint" + std::to_string(t.width); break;
        case nvr::TypeKind::Float: name = "float" + std::to_string(t.width); break;
        case nvr::TypeKind::BFloat: name = "bfloat16"; break;
        default: name = "t" + std::to_string(e.type); break;
        }
        return "(" + render(image, *e.operands[0], names) + " as " + name + ")";
    }
    case Expression::Kind::Select:
        return "(" + render(image, *e.operands[0], names) + " ? " + render(image, *e.operands[1], names) + " : " +
               render(image, *e.operands[2], names) + ")";
    case Expression::Kind::Binary:
        if (e.op == "+~") {
            return "(" + render(image, *e.operands[0], names) + " + " + render(image, *e.operands[1], names) +
                   " /* unchecked */)";
        }
        if (e.op == "==" || e.op == "!=") {
            // Two object references compared as words are compared by
            // identity, which the language writes `===` (`!==`); a
            // comparison with nil is the presence test `==` (`!=`). Texts,
            // arrays and lists have no identity comparison in the language
            // and keep the word comparison's `==`.
            const auto handle = [&](const Expression& operand) {
                return image.types.at(operand.type).kind == nvr::TypeKind::Object &&
                       !(operand.kind == Expression::Kind::Immediate && operand.bits == 0);
            };
            if (handle(*e.operands[0]) && handle(*e.operands[1]))
                return "(" + render(image, *e.operands[0], names) + (e.op == "==" ? " === " : " !== ") +
                       render(image, *e.operands[1], names) + ")";
        }
        return "(" + render(image, *e.operands[0], names) + " " + e.op + " " + render(image, *e.operands[1], names) +
               ")";
    }
    return "?";
}

} // namespace neura::decompiler
