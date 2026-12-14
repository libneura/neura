#pragma once

#include "parallel_trace.hpp"
#include "resident_fifo_authority.hpp"

#include <limits>
#include <string_view>

namespace neura::nvm::detail {

// For a future separately manifested host-free writer profile, not an
// admitted Execution policy. Neither record authorizes this effect; capture
// and replay both derive it from the live canonical checked preimage.
// Only the non-reused logical allocation handle can go on wire, never Ref,
// an address, worker tenure, or a retained/aliased backing identity.
struct ResidentI32FieldWriteV1 {
    static constexpr std::string_view manifest_domain = "resident-host-free-private-i32-field-write-v1";
    static constexpr std::uint8_t field = 240, words = 241, read_field = 242, read_word = 243;
    using Rows = std::array<parallel_trace::Operation, 2>;

    static std::optional<Rows> encode_read(const nvr::Image& image, ResidentFifoSite site,
                                           std::uint32_t selected, std::uint64_t handle,
                                           std::uint32_t layout, std::uint32_t word) noexcept {
        if (!site.task || site.task == std::numeric_limits<std::uint64_t>::max() ||
            !site.tick || !site.step || !handle || site.function >= image.functions.size() ||
            layout >= image.layouts.size()) return {};
        const auto& fn = image.functions[site.function];
        if (site.block >= fn.blocks.size() || selected >= fn.blocks[site.block].exits.size()) return {};
        const auto& exit = fn.blocks[site.block].exits[selected];
        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::ReadField ||
            exit.poll || !exit.assignments.empty() || exit.arguments.size() != 1 ||
            exit.result_slot >= fn.frame_types.size()) return {};
        const auto& receiver = exit.arguments[0];
        const auto& fields = image.layouts[layout].fields;
        if (receiver.kind != nvr::ValueKind::Slot || receiver.index >= fn.frame_types.size() ||
            receiver.type >= image.types.size() || fn.frame_types[receiver.index] >= image.types.size() ||
            image.types[receiver.type] != nvr::Type{nvr::TypeKind::Object, 0, layout} ||
            image.types[fn.frame_types[receiver.index]] != image.types[receiver.type] ||
            exit.immediate >= fields.size()) return {};
        const auto type = fields[exit.immediate], output = fn.frame_types[exit.result_slot];
        if (type >= image.types.size() || output >= image.types.size() ||
            image.types[type] != nvr::Type{nvr::TypeKind::Signed, 32} || image.types[output] != image.types[type])
            return {};
        const auto pack = [](std::uint32_t a, std::uint32_t b) noexcept { return (std::uint64_t(a) << 32) | b; };
        const auto pc = pack(site.function, site.block);
        using parallel_trace::Kind;
        return Rows{{
            {site.task, pc, site.step, handle, site.tick, pack(layout, exit.immediate), Kind::shared, read_field},
            {site.task, pc, site.step, handle, pack(selected, exit.result_slot), pack(type, word), Kind::shared, read_word},
        }};
    }

    // Layout/preimage/handle are supplied by the authority after ordinary
    // state_receiver checks and the stronger private writer census. This
    // checks the immutable type/exit shape, not the heap lifetime or alias
    // proof. Standard initialized, exact-layout, single-field signed i32
    // objects only. Do not extend this to values with reference identity.
    static std::optional<Rows> encode(const nvr::Image& image, ResidentFifoSite site,
                                      std::uint32_t selected, std::uint64_t handle, std::uint32_t layout,
                                      std::optional<std::uint32_t> initialized_before,
                                      std::uint32_t after) noexcept {
        if (!site.task || site.task == std::numeric_limits<std::uint64_t>::max() ||
            !site.tick || !site.step || !handle || !initialized_before ||
            site.function >= image.functions.size() || layout >= image.layouts.size()) return {};
        const auto& fn = image.functions[site.function];
        if (site.block >= fn.blocks.size()) return {};
        const auto& block = fn.blocks[site.block];
        if (selected >= block.exits.size()) return {};
        const auto& exit = block.exits[selected];
        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::WriteField ||
            exit.poll || exit.result_slot != nvr::absent || exit.arguments.size() != 2) return {};
        const auto& receiver = exit.arguments[0];
        const auto& fields = image.layouts[layout].fields;
        if (receiver.kind != nvr::ValueKind::Slot || receiver.index >= fn.frame_types.size() ||
            receiver.type >= image.types.size() || fn.frame_types[receiver.index] >= image.types.size() ||
            image.types[receiver.type] != nvr::Type{nvr::TypeKind::Object, 0, layout} ||
            image.types[fn.frame_types[receiver.index]] != image.types[receiver.type] ||
            exit.immediate >= fields.size()) return {};
        const auto type = fields[exit.immediate], rhs = exit.arguments[1].type;
        if (type >= image.types.size() || rhs >= image.types.size() ||
            image.types[type] != nvr::Type{nvr::TypeKind::Signed, 32} ||
            image.types[rhs] != image.types[type]) return {};

        const auto pack = [](std::uint32_t a, std::uint32_t b) noexcept { return (std::uint64_t(a) << 32) | b; };
        const auto pc = pack(site.function, site.block);
        using parallel_trace::Kind;
        return Rows{{
            {site.task, pc, site.step, handle, site.tick, pack(layout, exit.immediate), Kind::shared, field},
            {site.task, pc, site.step, handle, pack(selected, *initialized_before), pack(type, after), Kind::shared, words},
        }};
    }
};

} // namespace neura::nvm::detail
