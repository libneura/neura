#pragma once

#include "nvr/format.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace neura::nvm {

// Eligibility only. This is not runnable-queue ownership: the real scheduler
// must bind a strict claim and a complete root publication for each selected
// frame before it may send either graph to a resident worker.
class ResidentTurnPlan {
public:
    enum class ExitShape : std::uint8_t { Numeric, PollOrTrap };

    static std::optional<ResidentTurnPlan> inspect(const nvr::Image& image, const nvr::TypeSystem& types,
                                                   std::uint32_t function, std::uint32_t cursor) {
        if (function >= image.functions.size()) return std::nullopt;
        const auto& fn = image.functions[function];
        if (cursor >= fn.blocks.size()) return std::nullopt;
        const auto& block = fn.blocks[cursor];
        if (block.graph >= image.graphs.size()) return std::nullopt;
        const auto& graph = image.graphs[block.graph];
        if (graph.nodes.empty() || graph.input_lanes > 2048 || graph.nodes.size() > 32768 ||
            graph.outputs.size() > 2048 || block.inputs.size() > 128 || block.exits.empty()) return std::nullopt;

        const auto scalar = [&](std::uint32_t id) {
            if (id >= image.types.size()) return false;
            const auto& type = image.types[id];
            return type.kind == nvr::TypeKind::Bool ||
                ((type.kind == nvr::TypeKind::Signed || type.kind == nvr::TypeKind::Unsigned) &&
                 type.width > 0 && type.width <= 64);
        };
        const auto slot = [&](std::uint32_t id, std::uint32_t word) {
            return word < fn.frame_types.size() && scalar(fn.frame_types[word]) &&
                types.same(id, fn.frame_types[word]);
        };
        const auto value = [&](const nvr::Value& operand, bool lanes_allowed) {
            if (!scalar(operand.type)) return false;
            switch (operand.kind) {
            case nvr::ValueKind::Slot:
                return slot(operand.type, operand.index);
            case nvr::ValueKind::Constant:
                return operand.index < image.constants.size() &&
                    scalar(image.constants[operand.index].type) && types.same(operand.type, image.constants[operand.index].type);
            case nvr::ValueKind::Lanes:
                return lanes_allowed && operand.index <= graph.outputs.size() &&
                    nvr::lane_count(image.types[operand.type]) <= graph.outputs.size() - operand.index;
            }
            return false;
        };
        std::size_t input_lanes = 0;
        for (const auto& operand : block.inputs) {
            if (!value(operand, false)) return std::nullopt;
            input_lanes += nvr::lane_count(image.types[operand.type]);
        }
        if (input_lanes != graph.input_lanes) return std::nullopt;

        bool continues = false, all_continuations_poll = true;
        for (const auto& exit : block.exits) {
            if (!exit.arguments.empty()) return std::nullopt;
            if (exit.kind == nvr::ExitKind::Trap) {
                if (exit.poll || !exit.assignments.empty()) return std::nullopt;
                continue;
            }
            if (exit.kind != nvr::ExitKind::Continue || exit.resume >= fn.blocks.size()) return std::nullopt;
            continues = true;
            all_continuations_poll &= exit.poll;
            for (const auto& assignment : exit.assignments)
                if (!value(assignment.value, true) || !slot(assignment.value.type, assignment.slot))
                    return std::nullopt;
        }
        if (!continues) return std::nullopt;
        return ResidentTurnPlan{function, cursor, block.graph,
                                all_continuations_poll ? ExitShape::PollOrTrap : ExitShape::Numeric};
    }

    std::uint32_t function() const noexcept { return function_; }
    std::uint32_t cursor() const noexcept { return cursor_; }
    std::uint32_t graph() const noexcept { return graph_; }
    ExitShape shape() const noexcept { return shape_; }

    // The authority must know that the only nonterminal outcome both hits
    // a poll and exhausts the current quantum. This does NOT preselect a
    // branch: arithmetic/trap/selector checking still runs canonically.
    bool guarantees_yield_if_successful(std::uint64_t consumed_polls, std::uint64_t quantum) const noexcept {
        return shape_ == ExitShape::PollOrTrap && quantum != 0 && consumed_polls == quantum - 1;
    }

private:
    ResidentTurnPlan(std::uint32_t function, std::uint32_t cursor, std::uint32_t graph, ExitShape shape)
        : function_(function), cursor_(cursor), graph_(graph), shape_(shape) {}
    std::uint32_t function_, cursor_, graph_;
    ExitShape shape_;
};

// Physical frame pointer/root-packet identity stays runtime-local. These
// logical fields are copied to a worker receipt. No app/shared object can
// be observed by the resulting packet.
struct ResidentTurnIdentity {
    std::uint64_t task, scope, claim_generation, root_generation;
    std::uint64_t call_steps_remaining;
    std::uint32_t function, cursor;
    std::size_t frame_depth;
    bool operator==(const ResidentTurnIdentity&) const = default;
};

// Two one-block credits, captured before the first authority commit. A
// successful first poll must be observed before the peer may spend any
// logical credit. There is no buffered peer result across advance slices,
// trap, changed queue order, cancellation or resource exhaustion.
class ResidentPairRetirement {
public:
    static std::optional<ResidentPairRetirement> admit(ResidentTurnIdentity primary, ResidentTurnIdentity peer,
                                                       std::uint64_t tick, std::uint64_t step,
                                                       std::uint64_t allowance, std::uint64_t global_remaining) {
        constexpr auto max = std::numeric_limits<std::uint64_t>::max();
        if (allowance < 2 || global_remaining < 2 || tick > max - 2 || step > max - 2 ||
            primary.task == peer.task || !primary.claim_generation || !peer.claim_generation ||
            !primary.root_generation || !peer.root_generation || primary.root_generation == peer.root_generation ||
            !primary.frame_depth || !peer.frame_depth ||
            !primary.call_steps_remaining || !peer.call_steps_remaining)
            return std::nullopt;
        return ResidentPairRetirement{primary, peer, tick, step};
    }

    ResidentPairRetirement(const ResidentPairRetirement&) = delete;
    ResidentPairRetirement& operator=(const ResidentPairRetirement&) = delete;
    ResidentPairRetirement(ResidentPairRetirement&& other) noexcept
        : primary_(other.primary_), peer_(other.peer_), tick_(other.tick_), step_(other.step_),
          spent_(std::exchange(other.spent_, true)) {}

    // Caller supplies canonical post-primary evidence and the physically
    // restored peer root/strict-frame identity. Any refused retirement
    // permanently revokes the token without spending a logical step.
    bool settle_peer(ResidentTurnIdentity primary, ResidentTurnIdentity peer, std::uint64_t tick,
                     std::uint64_t step, std::uint64_t actual_ready_head, bool primary_yielded,
                     bool terminal_or_cancellation) noexcept {
        if (std::exchange(spent_, true)) return false;
        return primary_yielded && !terminal_or_cancellation && tick == tick_ && step == step_ + 1 &&
            actual_ready_head == peer.task && primary == primary_ && peer == peer_;
    }

    void revoke() noexcept { spent_ = true; }

private:
    ResidentPairRetirement(ResidentTurnIdentity primary, ResidentTurnIdentity peer, std::uint64_t tick, std::uint64_t step)
        : primary_(primary), peer_(peer), tick_(tick), step_(step) {}
    ResidentTurnIdentity primary_, peer_;
    std::uint64_t tick_, step_;
    bool spent_ = false;
};

} // namespace neura::nvm
