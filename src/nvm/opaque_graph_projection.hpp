#pragma once

#include "nvr/format.hpp"

#include <algorithm>
#include <array>

namespace neura::nvm {

// A validated NVR block may have a compute-only subgraph and a disjoint set
// of whole typed opaque moves. Resident workers are given only the input mask
// and substitute zero there; raw managed words never enter worker wires.
// Only the authority can reconstruct the exact masked outputs after return.
struct OpaqueGraphProjection {
    std::array<std::uint8_t, 2048> opaque_lane{}; // Input ordinal plus one.
    std::array<std::uint16_t, 128> first_lane{};
    std::array<bool, 128> opaque_input{};
    std::size_t moves = 0;

    unsigned source(std::uint32_t wire) const noexcept {
        return wire < opaque_lane.size() ? opaque_lane[wire] : 0;
    }

    // Function/slot ownership, structural typing, initialization and roots
    // are separate checks made by the real dispatcher before frame loan.
    bool prepare(const nvr::Block& block, const nvr::Graph& graph, const nvr::TypeSystem& types) {
        if (graph.input_lanes > opaque_lane.size() || block.inputs.size() > opaque_input.size()) return false;
        std::size_t start = 0;
        for (std::size_t i = 0; i < block.inputs.size(); ++i) {
            const auto& value = block.inputs[i];
            const auto& type = types.type(value.type);
            const auto width = nvr::lane_count(type);
            if (start > graph.input_lanes || width > graph.input_lanes - start) return false;
            if (nvr::is_reference(type.kind)) {
                if (width != 64) return false;
                opaque_input[i] = true;
                first_lane[i] = static_cast<std::uint16_t>(start);
                std::fill_n(opaque_lane.begin() + start, width, static_cast<std::uint8_t>(i + 1));
            } else if (type.kind != nvr::TypeKind::Bool && type.kind != nvr::TypeKind::Signed &&
                       type.kind != nvr::TypeKind::Unsigned) return false;
            start += width;
        }
        if (start != graph.input_lanes) return false;
        for (const auto& node : graph.nodes) for (const auto& edge : node.edges)
            if (source(edge.source)) return false;
        const auto output_source = [&](std::size_t output) { return source(graph.outputs[output]); };
        const auto selector = nvr::selector_lanes(block.exits.size());
        if (block.selector_start > graph.outputs.size() || selector > graph.outputs.size() - block.selector_start)
            return false;
        for (unsigned bit = 0; bit < selector; ++bit)
            if (output_source(block.selector_start + bit)) return false;

        const auto checked_move = [&](const nvr::Value& value, bool checked_receiver) {
            if (value.kind != nvr::ValueKind::Lanes) return true; // Only the authority reads these.
            const auto& target = types.type(value.type);
            const auto width = nvr::lane_count(target);
            if (value.index > graph.outputs.size() || width > graph.outputs.size() - value.index || !width) return false;
            const auto incoming = output_source(value.index);
            if (!nvr::is_reference(target.kind)) {
                for (unsigned bit = 0; bit < width; ++bit)
                    if (output_source(value.index + bit)) return false;
                return true;
            }
            if (!incoming) return false;
            const auto declared = block.inputs[incoming - 1].type;
            // The stock dynamic dispatch thunk projects its receiver at the
            // selected implementation's subtype. This is not a worker-side
            // cast: the full pointer-width word is unchanged, and canonical
            // NVM read/typed_entry still checks the actual receiver.
            if (!types.same(value.type, declared) &&
                !(checked_receiver && target.kind == nvr::TypeKind::Object &&
                  types.type(declared).kind == nvr::TypeKind::Object &&
                  types.assignable(value.type, declared))) return false;
            const auto first = first_lane[incoming - 1];
            for (unsigned bit = 0; bit < width; ++bit)
                if (graph.outputs[value.index + bit] != first + bit) return false;
            ++moves;
            return true;
        };
        for (const auto& exit : block.exits) {
            for (std::size_t i = 0; i < exit.arguments.size(); ++i)
                if (!checked_move(exit.arguments[i], i == 0 && exit.kind == nvr::ExitKind::Call)) return false;
            for (const auto& assignment : exit.assignments)
                if (!checked_move(assignment.value, false)) return false;
        }
        return moves != 0;
    }
};

} // namespace neura::nvm
