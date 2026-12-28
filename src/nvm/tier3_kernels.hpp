// Which kernels tier 3 calls directly (Op::PureKernel, docs/runtime/NVM.md,
// "Tier 3's direct kernel calls"), decided by their row in the kernel table
// alone, for the builder, the verifier, the IR interpreter and the code
// generator alike.
#pragma once

#include "heap.hpp"
#include "kernel_call.hpp"
#include "kernels/kernel_binding.hpp"
#include "nvr/format.hpp"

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
// trap. Such a pointer may be the one argument past the registers.
inline bool kernel_result_pointer(const kernels::KernelInfo& info) { return info.result == kernels::Kind::Status; }

// How many of the kernel's parameters are arguments of the call.
inline std::size_t pure_kernel_arguments(const kernels::KernelInfo& info) {
    return info.param_count - (kernel_result_pointer(info) ? 1 : 0);
}

// The scalar the call gives.
inline kernels::Kind pure_kernel_result(const kernels::KernelInfo& info) {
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
// say that it is given nothing to write but the place of its one scalar.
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
    if (!kernel_type(image, entry.result_type, pure_kernel_result(*info))) return std::nullopt;
    return static_cast<std::uint32_t>(info - kernels::kKernels);
}

// The call as the IR interpreter makes it, through the kernel's thunk:
// `operand(i)` is the word of operand i. False for a trap status, which leaves
// `result` alone.
inline bool call_pure_kernel(const kernels::KernelInfo& info, auto operand, std::uint64_t& result) {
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
    if (kernel_result_pointer(info)) pointers[info.param_count - 1] = &place;
    info.thunk(pointers, returned);
    if (kernel_result_pointer(info)) {
        neura_status status = NEURA_OK;
        std::memcpy(&status, returned, sizeof status);
        if (status != NEURA_OK) return false;
        std::memcpy(returned, &value, sizeof returned);
    }
    result = nvm::detail::load_scalar(pure_kernel_result(info), returned);
    return true;
}

} // namespace neura::nvm::tier3::detail
