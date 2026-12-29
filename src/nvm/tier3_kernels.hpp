// Which kernels tier 3 calls directly (Op::PureKernel, docs/runtime/NVM.md,
// "Tier 3's direct kernel calls"), decided by their row in the kernel table
// alone, for the builder, the verifier, the IR interpreter and the code
// generator alike.
#pragma once

#include "heap.hpp"
#include "kernel_call.hpp"
#include "kernels/kernel_binding.hpp"
#include "nvr/format.hpp"
#include "tier3.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace neura::nvm::tier3::detail {

// The integer and the floating-point argument registers of the System V AMD64
// calling convention.
inline constexpr unsigned kernel_gpr_arguments = 6;
inline constexpr unsigned kernel_xmm_arguments = 8;

// A result pointer, always the last parameter of a kernel that returns a
// status: the scalar is behind it, and a status that is not NEURA_OK is a
// trap (but see kernel_outcome). Such a pointer may be the one argument past
// the registers.
inline bool kernel_result_pointer(const kernels::KernelInfo& info) { return info.result == kernels::Kind::Status; }

// A kernel whose last two parameters are the places of a 64-bit integer and of
// an error offset: its result in Neura is an object of its status, the offset
// and the integer (kernels::ResultShape::Outcome), and a status that is an
// error is part of it, no trap.
inline bool kernel_outcome(const kernels::KernelInfo& info) {
    if (info.result != kernels::Kind::Status || info.param_count < 3) return false;
    const auto value = info.params[info.param_count - 2];
    return info.params[info.param_count - 1] == kernels::Kind::ResultI64 &&
           std::strcmp(info.param_names[info.param_count - 1], "error_offset") == 0 &&
           (value == kernels::Kind::ResultI64 || value == kernels::Kind::ResultU64);
}

// The words such a kernel leaves in Context::result_words, by Op::ResultWord's
// number.
inline constexpr std::uint64_t outcome_value = 1;
inline constexpr std::uint64_t outcome_offset = 2;
inline constexpr std::size_t outcome_words = 2;

// The statuses from the first to before the last are errors; any other but
// NEURA_OK is a trap (nvm::detail::call_kernel).
inline constexpr std::uint32_t first_kernel_error = NEURA_ERR_INVALID_START_BYTE;
inline constexpr std::uint32_t last_kernel_error = NEURA_TRAP_OFFSET_OUT_OF_RANGE;
inline bool kernel_trap(std::uint32_t status) {
    return status != NEURA_OK && (status < first_kernel_error || status >= last_kernel_error);
}

// How many of the kernel's parameters are arguments of the call.
inline std::size_t pure_kernel_arguments(const kernels::KernelInfo& info) {
    return info.param_count - (kernel_outcome(info) ? outcome_words : kernel_result_pointer(info) ? 1 : 0);
}

// The scalar the call gives: of an outcome, the status.
inline kernels::Kind pure_kernel_result(const kernels::KernelInfo& info) {
    if (kernel_outcome(info)) return kernels::Kind::U32;
    return kernel_result_pointer(info) ? kernels::element_kind(info.params[info.param_count - 1]) : info.result;
}

// The operands an argument takes in Op::PureKernel: a text's entry and its
// length, a scalar's bits.
inline std::uint32_t pure_kernel_operands(const kernels::KernelInfo& info) {
    std::uint32_t count = 0;
    for (std::size_t p = 0; p < pure_kernel_arguments(info); ++p) count += info.params[p] == kernels::Kind::Text ? 2 : 1;
    return count;
}

// The most a length can be: an entry's bytes have addresses, of 48 bits.
inline constexpr std::uint64_t max_length = std::uint64_t{1} << 48;

// Whether tier 3 can compute the kernel's step charge in its IR: from
// lengths, integer arguments and constants, by the operators below, a division
// only by a power of two. A formula's sums saturate and the IR's wrap, so no
// sum may reach 2^64 for any arguments: `most` is the most each term can be.
inline bool pure_kernel_cost(const kernels::KernelInfo& info) {
    using kernels::Kind;
    using kernels::Op;
    struct Term {
        std::uint64_t most;
        bool constant;
    };
    Term terms[16] = {};
    std::size_t depth = 0;
    for (std::size_t i = 0; i < info.cost.step_count; ++i) {
        const auto& step = info.cost.steps[i];
        if (step.op == Op::Const || step.op == Op::Arg) {
            if (depth == 16) return false;
            auto most = step.value;
            if (step.op == Op::Arg) {
                if (step.value >= pure_kernel_arguments(info)) return false;
                switch (info.params[step.value]) {
                case Kind::Text: most = max_length; break;
                case Kind::I64: most = std::uint64_t{1} << 63; break;
                case Kind::U32: most = std::uint64_t{1} << 32; break;
                default: return false;
                }
            }
            terms[depth++] = {most, step.op == Op::Const};
            continue;
        }
        if (depth < 2) return false;
        const auto b = terms[--depth];
        auto& a = terms[depth - 1];
        a.constant = false;
        switch (step.op) {
        case Op::Add:
            if (a.most + b.most < a.most) return false;
            a.most += b.most;
            break;
        case Op::Sub: break;
        case Op::Min: a.most = a.most < b.most ? a.most : b.most; break;
        case Op::Div:
            if (!b.constant || b.most == 0 || (b.most & (b.most - 1)) != 0) return false;
            a.most /= b.most;
            break;
        default: return false;
        }
    }
    return depth == 1;
}

// Whether native code may call the kernel itself. By the rules of
// neura_kernel.h it reads only its arguments, writes only what it is given
// and never allocates, calls back or waits; the kinds of its parameters then
// say that it is given nothing to write but the place of its scalars.
inline bool pure_kernel(const kernels::KernelInfo& info) {
    using kernels::Kind;
    if (info.buffer_count != 0 || info.param_count == 0) return false;
    if (kernel_result_pointer(info) && !kernels::result_pointer_kind(info.params[info.param_count - 1])) return false;
    unsigned gprs = 0;
    unsigned xmms = 0;
    for (std::size_t p = 0; p < pure_kernel_arguments(info); ++p) {
        const auto kind = info.params[p];
        if (kind == Kind::Text) gprs += 2;
        else if (kind == Kind::F64) ++xmms;
        // A narrower integer would need its sign or zeros above it.
        else if (kind == Kind::I64 || kind == Kind::U64 || kind == Kind::U32) ++gprs;
        else return false;
    }
    if (kernel_outcome(info)) gprs += outcome_words;
    if (gprs > kernel_gpr_arguments || xmms > kernel_xmm_arguments) return false;
    switch (pure_kernel_result(info)) {
    case Kind::I32: case Kind::U32: case Kind::I64: case Kind::U64: case Kind::Bool: break;
    case Kind::F64: if (kernel_result_pointer(info)) return false; break;
    default: return false;
    }
    return pure_kernel_cost(info);
}

// Whether the type at `index` is the one a scalar or text of `kind` has.
inline bool kernel_type(const nvr::Image& image, std::uint32_t index, kernels::Kind kind) {
    if (index >= image.types.size()) return false;
    const auto& type = image.types[index];
    if (kind == kernels::Kind::Text) return type.kind == nvr::TypeKind::Text;
    if (kind == kernels::Kind::Bool) return type.kind == nvr::TypeKind::Bool;
    if (kernels::float_kind(kind)) return type.kind == nvr::TypeKind::Float && type.width == kernels::scalar_width(kind);
    return type.kind == (kernels::signed_kind(kind) ? nvr::TypeKind::Signed : nvr::TypeKind::Unsigned) &&
           type.width == kernels::scalar_width(kind);
}

// The place in the kernel table of the kernel that the state exit `exit`
// calls, when native code calls it directly.
inline std::optional<std::uint32_t> pure_kernel_exit(const nvr::Image& image, const nvr::Exit& exit) {
    if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::Kernel ||
        exit.immediate >= image.kernels.size()) {
        return std::nullopt;
    }
    const auto& entry = image.kernels[exit.immediate];
    const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
    if (info == nullptr || !pure_kernel(*info) || exit.arguments.size() != pure_kernel_arguments(*info)) return std::nullopt;
    for (std::size_t a = 0; a < exit.arguments.size(); ++a) {
        if (!kernel_type(image, exit.arguments[a].type, info->params[a])) return std::nullopt;
    }
    if (kernel_outcome(*info)) {
        if (entry.result_type >= image.types.size() || image.types[entry.result_type].kind != nvr::TypeKind::Object ||
            image.types[entry.result_type].reference >= image.layouts.size() || exit.result_slot == nvr::absent) {
            return std::nullopt;
        }
        const auto& fields = image.layouts[image.types[entry.result_type].reference].fields;
        const auto value = kernels::element_kind(info->params[info->param_count - 2]);
        if (fields.size() != 1 + outcome_words || !kernel_type(image, fields[0], kernels::Kind::U32) ||
            !kernel_type(image, fields[1], kernels::Kind::I64) || !kernel_type(image, fields[2], value)) {
            return std::nullopt;
        }
    } else if (!kernel_type(image, entry.result_type, pure_kernel_result(*info))) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(info - kernels::kKernels);
}

// The spec of FastOpKind::KernelText for a state exit that calls a kernel
// whose arguments are scalars, texts and byte lists that it only reads and
// whose one buffer, of declared capacity, gives a text or a byte list. A byte
// list may be the value of an outcome: a status, an error offset and the list.
inline std::optional<std::uint64_t> text_kernel_spec(const nvr::Image& image, const nvr::Exit& exit) {
    using kernels::Kind;
    if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::Kernel || exit.immediate >= image.kernels.size() ||
        exit.immediate >= 256) {
        return std::nullopt;
    }
    const auto& entry = image.kernels[exit.immediate];
    const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
    if (info == nullptr || info->result != Kind::Status || info->buffer_count != 1 || info->param_count < 2 ||
        info->param_count > nvm::detail::max_kernel_params) {
        return std::nullopt;
    }
    const bool outcome = info->params[info->param_count - 1] == Kind::ResultI64;
    const auto last = info->param_count - std::size_t{outcome ? 2U : 1U};
    const auto given = info->params[last];
    if ((given != Kind::OutBytes && (given != Kind::OutText || outcome)) || info->buffers[0].param != last ||
        exit.arguments.size() != last) {
        return std::nullopt;
    }
    std::uint64_t bytes_type = 0;
    for (std::size_t p = 0; p < last; ++p) {
        const auto kind = info->params[p];
        const auto type = exit.arguments[p].type;
        if (kind == Kind::Bytes) {
            if (type >= (1U << 16) || (bytes_type != 0 && bytes_type != type)) return std::nullopt;
            bytes_type = type;
        } else if (kind == Kind::Text ? !kernel_type(image, type, kind) : !kernels::scalar_kind(kind)) {
            return std::nullopt;
        }
    }
    auto value_type = entry.result_type;
    if (outcome) {
        if (value_type >= image.types.size() || image.types[value_type].kind != nvr::TypeKind::Object ||
            image.types[value_type].reference >= image.layouts.size() || exit.result_slot == nvr::absent) {
            return std::nullopt;
        }
        const auto& fields = image.layouts[image.types[value_type].reference].fields;
        if (fields.size() != 3 || !kernel_type(image, fields[0], Kind::U32) || !kernel_type(image, fields[1], Kind::I64)) {
            return std::nullopt;
        }
        value_type = fields[2];
    }
    if (given == Kind::OutText ? !kernel_type(image, value_type, Kind::Text)
                               : value_type >= image.types.size() || image.types[value_type].kind != nvr::TypeKind::List ||
                                     !kernel_type(image, image.types[value_type].reference, Kind::U8)) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(FastOpKind::KernelText) | (std::uint64_t{entry.result_type} << 8) |
           ((exit.immediate | (bytes_type << 8)) << 40);
}

// The call as the IR interpreter makes it, through the kernel's thunk:
// `operand(i)` is the word of operand i. False for a trap status, which leaves
// `result` alone. An outcome's value and offset go to `words`.
inline bool call_pure_kernel(const kernels::KernelInfo& info, auto operand, std::uint64_t& result, std::uint64_t* words) {
    struct alignas(8) Cell {
        unsigned char bytes[sizeof(neura_text)];
    };
    Cell cells[kernel_gpr_arguments + kernel_xmm_arguments + 1];
    void* pointers[kernel_gpr_arguments + kernel_xmm_arguments + 1];
    std::uint32_t next = 0;
    for (std::size_t p = 0; p < pure_kernel_arguments(info); ++p) {
        pointers[p] = cells[p].bytes;
        if (info.params[p] == kernels::Kind::Text) {
            const auto entry = operand(next++);
            const neura_text text{reinterpret_cast<const std::uint8_t*>(entry + Heap::inline_data_offset()), operand(next++)};
            std::memcpy(cells[p].bytes, &text, sizeof text);
        } else {
            nvm::detail::store_scalar(info.params[p], operand(next++), cells[p].bytes);
        }
    }
    alignas(8) unsigned char returned[8] = {};
    std::uint64_t value = 0;
    void* place = &value;
    void* offset_place = words + (outcome_offset - 1);
    if (kernel_outcome(info)) {
        for (std::size_t i = 0; i < outcome_words; ++i) words[i] = 0;
        place = words + (outcome_value - 1);
        pointers[info.param_count - 2] = &place;
        pointers[info.param_count - 1] = &offset_place;
    } else if (kernel_result_pointer(info)) {
        pointers[info.param_count - 1] = &place;
    }
    info.thunk(pointers, returned);
    if (kernel_result_pointer(info)) {
        neura_status status = NEURA_OK;
        std::memcpy(&status, returned, sizeof status);
        if (kernel_outcome(info)) {
            result = static_cast<std::uint32_t>(status);
            return !kernel_trap(static_cast<std::uint32_t>(status));
        }
        if (status != NEURA_OK) return false;
        std::memcpy(returned, &value, sizeof returned);
    }
    result = nvm::detail::load_scalar(pure_kernel_result(info), returned);
    return true;
}

} // namespace neura::nvm::tier3::detail
