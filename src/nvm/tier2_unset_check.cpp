// The second road to Region::Entry::unset (tier2.hpp, check_unset_reads): the
// entry analysis of tier2.cpp says that no run reads such a slot unset, and
// this file looks for a run that does. It shares nothing with the analysis:
// it reads the image alone, keeps the flag and the constant of every slot and
// not only of those the analysis chose, takes the exit the reference evaluator
// takes for a block's graph, and carries the entries a run passed forwards to
// the reads. NEURA_TIER3_VERIFY runs it on every program.
#include "tier2.hpp"

#include "machine.hpp"

#include <map>
#include <optional>
#include <set>

namespace neura::nvm::tier2 {
namespace {

constexpr std::uint32_t none = nvr::absent;

struct Slot {
    bool written = false;
    std::optional<std::uint64_t> holds;
    // The first entry passed with the slot unset that lists it, and whose
    // program is still running.
    std::uint32_t passed = none;
    auto operator<=>(const Slot&) const = default;
};
using Frame = std::vector<Slot>;

std::optional<std::uint64_t> held(const nvr::Image& image, const Frame& frame, const nvr::Value& value) {
    if (value.kind == nvr::ValueKind::Slot) return frame.at(value.index).holds;
    if (value.kind != nvr::ValueKind::Constant) return std::nullopt;
    const auto& constant = image.constants.at(value.index);
    switch (image.types.at(constant.type).kind) {
    case nvr::TypeKind::Bool:
    case nvr::TypeKind::Signed:
    case nvr::TypeKind::Unsigned: break;
    default: return std::nullopt;
    }
    std::uint64_t word = 0;
    if (constant.payload.size() > sizeof(word)) return std::nullopt;
    for (auto byte = constant.payload.rbegin(); byte != constant.payload.rend(); ++byte) word = (word << 8) | *byte;
    return word;
}

// The exit tier 0 takes for `block` in `frame`, when the frame holds every input.
std::optional<std::uint32_t> reference_exit(const nvr::Image& image, const nvr::Block& block, const Frame& frame) {
    if (block.exits.size() == 1) return 0;
    const auto& graph = image.graphs.at(block.graph);
    std::vector<std::int64_t> wires;
    for (const auto& input : block.inputs) {
        const auto word = held(image, frame, input);
        if (!word) return std::nullopt;
        const auto lanes = nvr::lane_count(image.types.at(input.type));
        if (lanes > 64) return std::nullopt;
        for (unsigned lane = 0; lane < lanes; ++lane) wires.push_back(static_cast<std::int64_t>((*word >> lane) & 1U));
    }
    if (evaluate_graph(graph, wires)) return std::nullopt;
    std::uint32_t exit = 0;
    for (unsigned j = 0; j < nvr::selector_lanes(static_cast<std::uint32_t>(block.exits.size())); ++j) {
        if (wires.at(graph.outputs.at(block.selector_start + j)) != 0) exit |= std::uint32_t{1} << j;
    }
    return exit < block.exits.size() ? std::optional(exit) : std::nullopt;
}

} // namespace

UnsetReadCheck check_unset_reads(const nvr::Image& image, const Region& region,
                                 const std::function<bool(std::uint32_t, const nvr::Exit*)>& leaves) {
    constexpr std::size_t max_frames = 20'000;
    UnsetReadCheck result;
    if (std::ranges::all_of(region.entries, [](const auto& entry) { return entry.unset.empty(); })) return result;
    const auto& function = image.functions.at(region.function);

    std::set<std::pair<std::uint32_t, Frame>> seen;
    std::vector<std::pair<std::uint32_t, Frame>> work;
    const auto arrive = [&](std::uint32_t block, Frame frame) {
        if (const auto* entry = region.entry_at(block)) {
            for (const auto slot : entry->unset) {
                if (!frame.at(slot).written && frame[slot].passed == none) frame[slot].passed = block;
            }
        }
        if (seen.emplace(block, frame).second) work.emplace_back(block, std::move(frame));
    };
    Frame start(function.frame_types.size());
    for (std::uint32_t slot = 0; slot < function.parameter_count; ++slot) start[slot].written = true;
    arrive(0, std::move(start));

    while (!work.empty()) {
        if (seen.size() > max_frames) {
            result.gave_up = true;
            return result;
        }
        auto [at, frame] = std::move(work.back());
        work.pop_back();
        const auto& block = function.blocks.at(at);
        const auto stop = [&](Frame& now) {
            for (auto& slot : now) slot.passed = none;
        };
        if (leaves(at, nullptr)) stop(frame);
        const auto read = [&](const nvr::Value& value) {
            if (value.kind != nvr::ValueKind::Slot || result.refuted) return;
            const auto& slot = frame.at(value.index);
            if (!slot.written && slot.passed != none) result = {false, true, slot.passed, at, value.index};
        };
        for (const auto& input : block.inputs) read(input);
        const auto only = reference_exit(image, block, frame);
        for (std::uint32_t e = 0; e < block.exits.size(); ++e) {
            if (only && *only != e) continue;
            const auto& exit = block.exits[e];
            const bool left = leaves(at, &exit);
            if (!left) {
                for (const auto& assignment : exit.assignments) read(assignment.value);
                for (const auto& argument : exit.arguments) read(argument);
            }
            if (result.refuted) return result;
            const auto go = [&](std::uint32_t target, std::uint32_t answer, std::uint32_t type, std::uint32_t other) {
                auto next = frame;
                for (const auto& assignment : exit.assignments) {
                    auto& slot = next.at(assignment.slot);
                    slot.holds = exit.kind == nvr::ExitKind::Scheduler ? std::nullopt : held(image, frame, assignment.value);
                    slot.written = slot.written || exit.kind != nvr::ExitKind::Scheduler;
                }
                if (answer != none) {
                    std::uint32_t count = 1;
                    if (exit.kind == nvr::ExitKind::Call) {
                        count += static_cast<std::uint32_t>(image.functions.at(exit.target).more_results.size());
                    }
                    const bool writes = exit.kind != nvr::ExitKind::Scheduler &&
                                        (type == none || image.types.at(type).kind != nvr::TypeKind::Void);
                    for (std::uint32_t word = 0; word < count && writes; ++word) {
                        next.at(answer + word) = {true, std::nullopt, none};
                    }
                    if (!writes && answer < next.size()) next[answer].holds.reset();
                }
                if (other < next.size()) next[other].holds.reset();
                for (auto& slot : next) {
                    if (slot.written) slot.passed = none;
                }
                if (left) stop(next);
                arrive(target, std::move(next));
            };
            switch (exit.kind) {
            case nvr::ExitKind::Return:
            case nvr::ExitKind::Trap:
            case nvr::ExitKind::MessageTrap: break;
            case nvr::ExitKind::Host: {
                const auto& import = image.imports.at(exit.target);
                // Two continuations at one block: either slot may be the one written.
                const bool both = exit.resume == exit.error_resume;
                go(exit.resume, both ? none : exit.result_slot, import.success_type, both ? exit.result_slot : exit.error_slot);
                go(exit.error_resume, both ? none : exit.error_slot, import.error_type, both ? exit.error_slot : exit.result_slot);
                break;
            }
            default: go(exit.resume, exit.result_slot, none, none); break;
            }
        }
    }
    return result;
}

} // namespace neura::nvm::tier2
