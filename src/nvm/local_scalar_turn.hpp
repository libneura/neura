#pragma once

#include "nvr/format.hpp"
#include "nvm/scalar_cell_port.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <optional>
#include <span>

namespace neura::nvm {

namespace detail {
std::optional<std::size_t> evaluate_resident_graph(const nvr::Graph&, std::span<std::int64_t>,
                                                  void (*)(void*) noexcept, void*) noexcept;
}

// Immutable verified subset of a loaded numeric NVR function. Compiled
// code is deep-copied at admission; no frame, State, type table or heap
// pointer enters a command. Everything writable stays within its arena.
class LocalScalarFragment {
public:
    static constexpr std::size_t max_slots = 128, max_blocks = 4, max_credit = 8;
    static constexpr std::size_t max_inputs = 512, max_nodes = 4096, max_edges = 16384, max_outputs = 1024;

    struct Cell {
        std::uint32_t slot;
        std::uint64_t bits;
    };

    class Arena {
        friend class LocalScalarFragment;
    public:
        std::uint32_t cursor() const noexcept { return cursor_; }
        std::optional<std::uint64_t> cell(std::size_t index) const noexcept {
            if (index >= max_slots) return {};
            return slots_[index];
        }
    private:
        bool apply(std::span<const ScalarCellWrite> writes) noexcept {
            // The immutable descriptor already proved the complete batch.
            for (const auto& write : writes) slots_[write.slot] = write.bits;
            return true;
        }
        Arena(std::uint64_t code, std::uint32_t cursor) noexcept : code_(code), cursor_(cursor) {}
        std::array<std::optional<std::uint64_t>, max_slots> slots_{};
        std::uint64_t code_;
        std::uint32_t cursor_;
    };

    enum class Stop : std::uint8_t { Credit, Boundary, Poll, Trap, Overflow, Uninitialized, Invalid, WriteRefused };
    struct Row {
        std::uint32_t cursor = nvr::absent, exit = nvr::absent;
        std::uint32_t reason = 0;
        std::optional<std::size_t> node;
    };

    struct Outcome {
        Arena arena;
        std::array<Row, max_credit> rows{};
        std::size_t attempts = 0;
        Stop stop = Stop::Invalid;
    };
    struct PortOutcome {
        std::array<Row, max_credit> rows{};
        std::size_t attempts = 0;
        Stop stop = Stop::Invalid;
        std::uint32_t cursor = nvr::absent;
    };
    struct CanonicalWires {
        std::array<std::int64_t, max_inputs> inputs{};
        std::array<std::int64_t, max_outputs> outputs{};
        std::size_t input_count = 0, output_count = 0;
    };

    // Caller passes a validated NVR image (e.g. from nvr::load). The
    // bounds/type/topology gates here also protect the detached executor
    // itself; the source need not stay alive after this function returns.
    static std::shared_ptr<const LocalScalarFragment> verify(const nvr::Image& image, std::uint32_t function,
                                                              std::span<const std::uint32_t> cursors) {
        if (function >= image.functions.size() || cursors.empty() || cursors.size() > max_blocks)
            return {};
        const auto& fn = image.functions[function];
        if (fn.frame_types.size() > max_slots) return {};
        auto serial = next_code_.load(std::memory_order_relaxed);
        while (serial != UINT64_MAX &&
               !next_code_.compare_exchange_weak(serial, serial + 1, std::memory_order_relaxed)) {}
        if (serial == UINT64_MAX) return {};
        auto code = std::shared_ptr<LocalScalarFragment>(new LocalScalarFragment(serial));
        for (std::size_t i = 0; i < fn.frame_types.size(); ++i) {
            if (fn.frame_types[i] >= image.types.size()) return {};
            code->widths_[i] = width(image.types[fn.frame_types[i]]);
        }
        const auto operand = [&](const nvr::Value& value, std::size_t outputs,
                                 bool allow_lanes) -> std::optional<Operand> {
            if (value.type >= image.types.size()) return {};
            const auto bits = width(image.types[value.type]);
            if (!bits) return {};
            std::uint64_t data = value.index;
            switch (value.kind) {
            case nvr::ValueKind::Slot:
                if (value.index >= fn.frame_types.size() || fn.frame_types[value.index] != value.type)
                    return {};
                break;
            case nvr::ValueKind::Constant: {
                if (value.index >= image.constants.size()) return {};
                const auto& constant = image.constants[value.index];
                if (constant.type != value.type || constant.payload.size() != (bits + 7U) / 8U) return {};
                data = 0;
                for (std::size_t i = 0; i < constant.payload.size(); ++i)
                    data |= std::uint64_t{constant.payload[i]} << (i * 8);
                if (!in_width(bits, data)) return {};
                break;
            }
            case nvr::ValueKind::Lanes:
                if (!allow_lanes || value.index > outputs || bits > outputs - value.index) return {};
                break;
            default: return {};
            }
            return Operand{value.kind, bits, data};
        };

        for (const auto cursor : cursors) {
            if (cursor >= fn.blocks.size() || code->find(cursor)) return {};
            const auto& src = fn.blocks[cursor];
            if (src.graph >= image.graphs.size() || src.inputs.size() > max_slots ||
                src.exits.empty() || src.exits.size() > 8) return {};
            const auto& graph = image.graphs[src.graph];
            if (graph.input_lanes > max_inputs || graph.nodes.empty() || graph.nodes.size() > max_nodes ||
                graph.outputs.size() > max_outputs) return {};
            std::size_t edges = 0, available = graph.input_lanes;
            for (const auto& node : graph.nodes) {
                if (node.edges.size() > max_edges - edges ||
                    (node.activation != nvr::Activation::Identity && node.activation != nvr::Activation::Relu) ||
                    std::ranges::any_of(node.edges, [&](const auto& edge) { return edge.source >= available; })) return {};
                edges += node.edges.size();
                ++available;
            }
            if (std::ranges::any_of(graph.outputs, [&](auto output) { return output >= available; })) return {};
            auto& frozen = code->blocks_[code->count_++];
            frozen.cursor = cursor;
            frozen.selector = src.selector_start;
            frozen.selector_width = nvr::selector_lanes(src.exits.size());
            if (frozen.selector_width && (frozen.selector > graph.outputs.size() ||
                frozen.selector_width > graph.outputs.size() - frozen.selector)) return {};
            std::size_t inputs = 0;
            for (const auto& input : src.inputs) {
                const auto resolved = operand(input, 0, false);
                if (!resolved) return {};
                inputs += resolved->width;
                frozen.inputs.push_back(*resolved);
            }
            if (inputs != graph.input_lanes) return {};
            for (const auto& exit : src.exits) {
                if (!exit.arguments.empty() || exit.assignments.size() > max_slots) return {};
                if (exit.kind == nvr::ExitKind::Trap) {
                    if (exit.poll || !exit.assignments.empty()) return {};
                } else if (exit.kind != nvr::ExitKind::Continue || exit.resume >= fn.blocks.size()) return {};
                Branch branch{exit.kind, exit.poll, exit.resume, exit.reason, {}};
                for (const auto& assignment : exit.assignments) {
                    const auto resolved = operand(assignment.value, graph.outputs.size(), true);
                    if (!resolved || assignment.slot >= fn.frame_types.size() ||
                        fn.frame_types[assignment.slot] != assignment.value.type) return {};
                    branch.writes.push_back({assignment.slot, *resolved});
                }
                frozen.exits.push_back(std::move(branch));
            }
            frozen.graph = graph;
        }
        return code;
    }

    std::optional<Arena> capture(std::uint32_t cursor, std::span<const Cell> cells) const noexcept {
        if (!find(cursor) || cells.size() > max_slots) return {};
        Arena result(code_, cursor);
        for (const auto cell : cells) {
            if (cell.slot >= max_slots || !widths_[cell.slot] || result.slots_[cell.slot] ||
                !in_width(widths_[cell.slot], cell.bits)) return {};
            result.slots_[cell.slot] = cell.bits;
        }
        return result;
    }

    // No allocation, callback into State, or guest credit publication.
    // Stop before the first unsupported block; a Poll is only a proposal
    // and cannot elect another task from this arena.
    Outcome run(Arena arena, std::size_t credit, CanonicalWires* one_row = nullptr,
                void (*checkpoint)(void*) noexcept = nullptr, void* context = nullptr) const noexcept {
        Outcome result{std::move(arena)};
        if (one_row) {
            one_row->input_count = one_row->output_count = 0;
            if (credit != 1) return result;
        }
        if (result.arena.code_ == code_)
            execute_port(result.arena, result.arena.cursor_, credit, result,
                         one_row ? std::span(one_row, 1) : std::span<CanonicalWires>{}, checkpoint, context);
        return result;
    }

    // Separate write authority: the exact captured numeric/initialized
    // preimage must match the exclusively owned cell port before any step.
    // Refusal is mechanical and not a canonical program fault.
    template<class Port>
    PortOutcome run_on_port(const Arena& captured, Port& port, std::size_t credit,
                            std::span<CanonicalWires> rows = {}) const noexcept {
        PortOutcome result;
        result.cursor = captured.cursor_;
        if (rows.size() > max_credit) return result;
        for (auto& row : rows) row.input_count = row.output_count = 0;
        if (captured.code_ != code_ || (!rows.empty() && rows.size() != credit)) return result;
        for (std::size_t i = 0; i < widths_.size(); ++i)
            if (widths_[i] && captured.cell(i) != port.cell(i)) return result;
        execute_port(port, result.cursor, credit, result, rows);
        return result;
    }

private:
    template<class Port, class Progress>
    void execute_port(Port& port, std::uint32_t& cursor, std::size_t credit, Progress& result,
                      std::span<CanonicalWires> captured, void (*checkpoint)(void*) noexcept = nullptr,
                      void* context = nullptr) const noexcept {
        if (!credit || credit > max_credit) return;
        std::array<std::int64_t, max_inputs + max_nodes> wires{};
        std::array<ScalarCellWrite, max_slots> writes{};
        while (result.attempts < credit) {
            const auto* block = find(cursor);
            if (!block) { result.stop = Stop::Boundary; return; }
            auto* one_row = captured.empty() ? nullptr : &captured[result.attempts];
            auto& row = result.rows[result.attempts++];
            row.cursor = block->cursor;
            const auto read = [&](const Operand& operand) -> std::optional<std::uint64_t> {
                if (operand.kind == nvr::ValueKind::Slot) return port.cell(operand.data);
                if (operand.kind == nvr::ValueKind::Constant) return operand.data;
                std::uint64_t bits = 0;
                for (unsigned i = 0; i < operand.width; ++i) {
                    const auto wire = wires[block->graph.outputs[operand.data + i]];
                    if (wire != 0 && wire != 1) return {};
                    bits |= static_cast<std::uint64_t>(wire) << i;
                }
                return bits;
            };
            std::size_t lane = 0;
            for (const auto& input : block->inputs) {
                const auto value = read(input);
                if (!value) { result.stop = Stop::Uninitialized; return; }
                for (unsigned i = 0; i < input.width; ++i)
                    wires[lane++] = static_cast<std::int64_t>((*value >> i) & 1U);
            }
            if (one_row) {
                one_row->input_count = lane;
                std::copy_n(wires.begin(), lane, one_row->inputs.begin());
            }
            const auto active_wires = std::span(wires).first(lane + block->graph.nodes.size());
            row.node = detail::evaluate_resident_graph(block->graph, active_wires,
                 checkpoint ? checkpoint : [](void*) noexcept {}, context);
            if (row.node) { result.stop = Stop::Overflow; return; }
            if (one_row) {
                one_row->output_count = block->graph.outputs.size();
                for (std::size_t i = 0; i < one_row->output_count; ++i)
                    one_row->outputs[i] = wires[block->graph.outputs[i]];
            }
            unsigned selection = 0;
            for (unsigned i = 0; i < block->selector_width; ++i) {
                const auto wire = wires[block->graph.outputs[block->selector + i]];
                if (wire != 0 && wire != 1) return;
                selection |= static_cast<unsigned>(wire) << i;
            }
            if (selection >= block->exits.size()) return;
            row.exit = selection;
            const auto& exit = block->exits[selection];
            if (exit.kind == nvr::ExitKind::Trap) {
                row.reason = exit.reason;
                result.stop = Stop::Trap;
                return;
            }
            for (std::size_t i = 0; i < exit.writes.size(); ++i) {
                const auto& value = exit.writes[i].value;
                const auto bits = read(value);
                if (!bits) {
                    if (value.kind == nvr::ValueKind::Slot) result.stop = Stop::Uninitialized;
                    return; // Simultaneous writes never partially publish.
                }
                writes[i] = {exit.writes[i].slot, *bits};
            }
            if (!port.apply(std::span(writes).first(exit.writes.size()))) {
                result.stop = Stop::WriteRefused;
                return;
            }
            cursor = exit.resume;
            if (exit.poll) { result.stop = Stop::Poll; return; }
        }
        result.stop = Stop::Credit;
    }

    struct Operand { nvr::ValueKind kind; unsigned width; std::uint64_t data; };
    struct Write { std::uint32_t slot; Operand value; };
    struct Branch { nvr::ExitKind kind; bool poll; std::uint32_t resume, reason; std::vector<Write> writes; };
    struct Block {
        std::uint32_t cursor = nvr::absent, selector = 0;
        unsigned selector_width = 0;
        nvr::Graph graph;
        std::vector<Operand> inputs;
        std::vector<Branch> exits;
    };

    explicit LocalScalarFragment(std::uint64_t code) noexcept : code_(code) {}
    static unsigned width(const nvr::Type& type) noexcept {
        if (type.reference) return 0;
        if (type.kind == nvr::TypeKind::Bool && !type.width) return 1;
        if ((type.kind == nvr::TypeKind::Signed || type.kind == nvr::TypeKind::Unsigned) && type.width <= 64)
            return type.width;
        return 0;
    }
    static bool in_width(unsigned width, std::uint64_t bits) noexcept {
        return width == 64 || bits < (std::uint64_t{1} << width);
    }
    const Block* find(std::uint32_t cursor) const noexcept {
        for (std::size_t i = 0; i < count_; ++i) if (blocks_[i].cursor == cursor) return &blocks_[i];
        return nullptr;
    }

    inline static std::atomic<std::uint64_t> next_code_{1};
    const std::uint64_t code_;
    std::array<unsigned, max_slots> widths_{};
    std::array<Block, max_blocks> blocks_{};
    std::size_t count_ = 0;
};

} // namespace neura::nvm
