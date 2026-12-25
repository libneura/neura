#pragma once

#include "heap.hpp"
#include "machine.hpp"
#include "kernel_binding.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <type_traits>

namespace neura::nvm {
namespace detail {
inline constexpr std::size_t max_kernel_params = 16;

inline std::uint64_t kernel_mask(unsigned width) {
    return width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
}

// The value a formula sees for a scalar argument: a negative or NaN
// value counts as 0 (neura_kernel.h, "Formulas").
inline std::uint64_t formula_scalar(kernels::Kind kind, std::uint64_t bits) {
    const auto width = kernels::scalar_width(kind);
    if (kernels::float_kind(kind)) {
        double value = 0;
        if (kind == kernels::Kind::F32) {
            float single = 0;
            const auto low = static_cast<std::uint32_t>(bits);
            std::memcpy(&single, &low, sizeof single);
            value = single;
        } else {
            std::memcpy(&value, &bits, sizeof value);
        }
        if (!(value > 0)) return 0;
        return value >= 18446744073709551615.0 ? std::numeric_limits<std::uint64_t>::max()
                                               : static_cast<std::uint64_t>(value);
    }
    if (kernels::signed_kind(kind) && ((bits >> (width - 1)) & 1U) != 0) return 0;
    return bits & kernel_mask(width);
}

// Stores slot bits as the C scalar of `kind` at `out`.
inline void store_scalar(kernels::Kind kind, std::uint64_t bits, void* out) {
    using kernels::Kind;
    switch (kind) {
    case Kind::I8: case Kind::U8: { const auto v = static_cast<std::uint8_t>(bits); std::memcpy(out, &v, 1); break; }
    case Kind::Bool: { const std::uint8_t v = bits != 0; std::memcpy(out, &v, 1); break; }
    case Kind::I16: case Kind::U16: { const auto v = static_cast<std::uint16_t>(bits); std::memcpy(out, &v, 2); break; }
    case Kind::I32: case Kind::U32: case Kind::F32: {
        const auto v = static_cast<std::uint32_t>(bits);
        std::memcpy(out, &v, 4);
        break;
    }
    default: std::memcpy(out, &bits, 8); break;
    }
}

// The slot bits of the C scalar of `kind` at `in`.
inline std::uint64_t load_scalar(kernels::Kind kind, const void* in) {
    using kernels::Kind;
    switch (kind) {
    case Kind::I8: case Kind::U8: { std::uint8_t v = 0; std::memcpy(&v, in, 1); return v; }
    case Kind::Bool: { std::uint8_t v = 0; std::memcpy(&v, in, 1); return v != 0; }
    case Kind::I16: case Kind::U16: { std::uint16_t v = 0; std::memcpy(&v, in, 2); return v; }
    case Kind::I32: case Kind::U32: case Kind::F32: { std::uint32_t v = 0; std::memcpy(&v, in, 4); return v; }
    default: { std::uint64_t v = 0; std::memcpy(&v, in, 8); return v; }
    }
}

// What one engine thread reuses between its kernel calls.
struct KernelScratch {
    // A buffer for each parameter that is not passed in place. A buffer only
    // grows; its bytes past what a call wrote are left from earlier calls.
    std::vector<std::vector<std::uint8_t>> buffers;
    // How many read-only arguments pointed into the heap (tests).
    std::uint64_t views_in_place = 0;
};

inline std::size_t element_bytes(kernels::Kind element) { return kernels::scalar_width(element) / 8; }

// Calls a kernel whose binding is direct: one pass over its parameters, in the
// order and with the charge, traps and result of invoke_buffered_kernel. Returns false,
// with nothing charged or run, when a view cannot be passed in place because
// its collection holds its elements at another width.
NEURA_HEAP_OUT_OF_LINE bool invoke_direct_kernel(Heap& heap_, const kernels::Binding& binding, KernelScratch& scratch,
                                 const nvr::Exit& exit, std::span<const std::uint64_t> args, auto typed_entry,
                                 auto charge_kernel_steps, auto fault, std::uint64_t& value) {
    using kernels::Kind;
    const auto& info = *binding.info;
    union Cell {
        Cell() {}
        std::uint64_t scalar;
        neura_bytes view;
        void* result;
    };
    std::array<Cell, max_kernel_params> cells;
    std::array<std::uint64_t, max_kernel_params> values;
    std::array<void*, max_kernel_params> pointers;
    std::uint64_t result = 0;
    std::uint64_t views = 0;
    std::size_t a = 0;
    for (std::size_t p = 0; p < info.param_count; ++p) {
        auto& cell = cells[p];
        pointers[p] = &cell;
        if (p == binding.value_param) {
            values[p] = 0;
            ::new (static_cast<void*>(&cell)) void*(&result);
            continue;
        }
        const auto kind = info.params[p];
        if (kernels::scalar_kind(kind)) {
            values[p] = formula_scalar(kind, args[a]);
            store_scalar(kind, args[a], &cell);
        } else {
            // Valid until the kernel returns: nothing below changes the heap.
            const auto elements = heap_.elements(typed_entry(args[a], exit.arguments[a].type));
            const auto needed = kind == Kind::Text || kind == Kind::Bytes ? 1 : element_bytes(kernels::element_kind(kind));
            if (static_cast<std::size_t>(elements.width) != needed) return false;
            ++views;
            values[p] = elements.length;
            ::new (static_cast<void*>(&cell)) neura_bytes{static_cast<const std::uint8_t*>(elements.data), elements.length};
        }
        ++a;
    }
    charge_kernel_steps(info.cost.compute(values.data()));
    scratch.views_in_place += views;
    alignas(8) unsigned char returned[8]{};
    info.thunk(pointers.data(), returned);
    if (info.result == Kind::Status) {
        neura_status status = NEURA_OK;
        std::memcpy(&status, returned, sizeof status);
        if (status != NEURA_OK) {
            fault(TrapKind::Program, neura_kernel_status_message(status),
                  static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure));
        }
        value = load_scalar(binding.value_kind, &result);
    } else {
        value = load_scalar(binding.value_kind, returned);
    }
    return true;
}

// Calls any other kernel, with a buffer for each parameter that cannot be
// passed in place. All borrowed heap views expire before the first result
// allocation, which may initiate collection.
NEURA_HEAP_OUT_OF_LINE std::uint64_t invoke_buffered_kernel(
    const nvr::Image& image_, Heap& heap_, const kernels::Binding& binding, KernelScratch& scratch,
    const nvr::Exit& exit, std::span<const std::uint64_t> args, auto typed_entry, auto charge_kernel_steps,
    auto allocate_text, auto allocate_bytes, auto allocate_object, auto fault) {
    using kernels::Kind;
    using kernels::Role;
    const auto& info = *binding.info;
    const auto& entry = image_.kernels[exit.immediate];
    const auto count = info.param_count;
    auto& kernel_buffers_ = scratch.buffers;

    // The arrays below have room for any kernel. A call sets only the
    // entries of its own parameters, since most kernels have two or three.
    // Each role below writes its own ABI payload before the thunk runs.
    // Only result slots and scratch space need an initial zero value.
    struct alignas(16) Cell {
        unsigned char bytes[32];
    };
    std::array<Cell, max_kernel_params> cells;
    // Resolve the arguments and the lengths and values the formulas see.
    std::array<std::uint64_t, max_kernel_params> values;
    // The references among the arguments. Only their places are ever set, not
    // all sixteen to null, and no other place is read: the loop below sets
    // one for each argument that is not a scalar, before anything can read
    // it, and the layout and the copy-back read exactly those. A trap half
    // way leaves without reading any. The collector does not know this
    // array: nothing allocates until the kernel's result, by when the
    // references are no longer used, and that allocation names its own roots.
    union Items {
        Items() {}
        Heap::Ref at[max_kernel_params];
    } items;
    static_assert(std::is_trivially_copyable_v<Heap::Ref> && std::is_trivially_destructible_v<Heap::Ref>);
    std::fill_n(values.begin(), count, 0);
    for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
        const auto p = binding.arguments[a];
        const auto kind = info.params[p];
        if (kernels::scalar_kind(kind)) {
            values[p] = formula_scalar(kind, args[a]);
            // The binding already gives us the parameter index. Pack the
            // scalar now instead of searching for its argument again.
            store_scalar(kind, args[a], cells[p].bytes);
        } else {
            const auto item = typed_entry(args[a], exit.arguments[a].type);
            ::new (static_cast<void*>(&items.at[p])) Heap::Ref(item);
            values[p] = heap_.length(item);
        }
    }
    charge_kernel_steps(info.cost.compute(values.data()));

    // Lay out the C arguments. Read-only text, bytes, and views point
    // into the heap entry when its storage width is the width the
    // parameter reads; other views (a collection whose storage widened),
    // writable views, and states are copied into buffers this state
    // reuses, and writable ones are copied back only when the kernel
    // succeeds.
    std::array<std::uint64_t, max_kernel_params> sizes;
    std::fill_n(sizes.begin(), count, 0);
    for (std::size_t i = 0; i < info.buffer_count; ++i) {
        sizes[info.buffers[i].param] = info.buffers[i].size.compute(values.data());
    }
    if (kernel_buffers_.size() < count) kernel_buffers_.resize(count);
    std::array<std::uint64_t, max_kernel_params> results;
    std::array<void*, max_kernel_params> pointers;
    // The C ABI can pad between a pointer and a uint64_t, as on wasm32.
    // The view declarations all use the same pointer/length layout.
    static constexpr auto output_offset = alignof(neura_out_bytes);
    static constexpr auto state_offset = alignof(neura_state);
    // The records are built where the kernel reads them, and read field by
    // field, not copied as a whole: a copy would load two fields at once
    // right after each was stored by itself, which the processor can only do
    // once both stores have reached the cache.
    const auto view = [](Cell& cell, const void* data, std::uint64_t length) {
        ::new (static_cast<void*>(cell.bytes)) neura_bytes{static_cast<const std::uint8_t*>(data), length};
    };
    const auto output_record = [](Cell& cell) {
        return std::launder(reinterpret_cast<neura_out_bytes*>(cell.bytes + output_offset));
    };
    static_assert(sizeof(neura_bytes) <= sizeof(Cell));
    static_assert(output_offset >= sizeof(void*) && output_offset + sizeof(neura_out_bytes) <= sizeof(Cell));
    static_assert(state_offset >= sizeof(void*) && state_offset + sizeof(neura_state) <= sizeof(Cell));
    static_assert(sizeof(neura_out_bytes) == sizeof(neura_out_text) &&
                  alignof(neura_out_bytes) == alignof(neura_out_text) &&
                  offsetof(neura_out_bytes, len) == offsetof(neura_out_text, len) &&
                  offsetof(neura_out_bytes, cap) == offsetof(neura_out_text, cap));
    const auto buffer_bytes = [](std::uint64_t count, std::size_t width = 1) {
        if (count > detail::addressable_bytes) throw std::bad_array_new_length();
        return detail::allocation_bytes(static_cast<std::size_t>(count), width);
    };
    const auto pack = [&](std::size_t p, Heap::Ref item, Kind element) {
        auto& buffer = kernel_buffers_[p];
        const auto width = element_bytes(element);
        if (heap_.kind(item) == EntryKind::Text || heap_.kind(item) == EntryKind::Bytes) {
            const auto bytes = heap_.text(item);
            buffer.assign(bytes.begin(), bytes.end());
            return;
        }
        buffer.resize(detail::allocation_bytes(heap_.length(item), width));
        heap_.copy_out(item, buffer.data(), static_cast<ElementWidth>(width));
    };
    for (std::size_t p = 0; p < count; ++p) {
        const auto kind = info.params[p];
        auto& cell = cells[p];
        pointers[p] = cell.bytes;
        switch (binding.roles[p]) {
        case Role::Argument: {
            if (kernels::scalar_kind(kind)) break;
            const auto item = items.at[p];
            const auto element = kernels::element_kind(kind);
            const bool read_only = kind == Kind::Text || kind == Kind::Bytes || kernels::view_kind(kind);
            if (read_only) {
                // A read-only view whose storage holds each element at
                // the width the parameter reads is passed in place.
                // Valid while the kernel runs: nothing between here and
                // the copy-back changes the heap.
                const auto elements = heap_.elements(item);
                const auto needed = kind == Kind::Text || kind == Kind::Bytes ? std::size_t{1} : element_bytes(element);
                if (static_cast<std::size_t>(elements.width) == needed) {
                    ++scratch.views_in_place;
                    view(cell, elements.data, elements.length);
                    break;
                }
            }
            pack(p, item, element);
            auto& buffer = kernel_buffers_[p];
            if (kind == Kind::State) {
                void* state = cell.bytes + state_offset;
                ::new (state) neura_state{buffer.data(), buffer.size()};
                std::memcpy(cell.bytes, &state, sizeof state);
            } else {
                view(cell, buffer.data(), buffer.size() / element_bytes(element));
            }
            break;
        }
        case Role::Scratch: {
            const auto element = kernels::element_kind(kind);
            auto& buffer = kernel_buffers_[p];
            buffer.assign(buffer_bytes(sizes[p], element_bytes(element)), 0);
            view(cell, buffer.data(), sizes[p]);
            break;
        }
        case Role::Output:
        case Role::ErrorOffset:
            if (kind == Kind::OutText || kind == Kind::OutBytes) {
                auto& buffer = kernel_buffers_[p];
                // The kernel reports how many bytes it wrote, and only
                // those are read, so the rest needs no value.
                if (const auto room = buffer_bytes(sizes[p]); buffer.size() < room) buffer.resize(room);
                void* out = cell.bytes + output_offset;
                ::new (out) neura_out_bytes{buffer.data(), 0, sizes[p]};
                std::memcpy(cell.bytes, &out, sizeof out);
            } else {
                results[p] = 0;
                void* result = &results[p];
                std::memcpy(cell.bytes, &result, sizeof result);
            }
            break;
        }
    }

    // Run it. An output that turned out too small (which a correct
    // capacity formula rules out) is grown and the call repeated without
    // a second charge.
    alignas(8) unsigned char returned[8]{};
    neura_status status = NEURA_OK;
    for (int attempt = 0;; ++attempt) {
        info.thunk(pointers.data(), returned);
        if (info.result != Kind::Status) break;
        std::memcpy(&status, returned, sizeof status);
        if (status != NEURA_NEED_CAPACITY || attempt == 1 || binding.value_param == kernels::Binding::none) break;
        auto& out = *output_record(cells[binding.value_param]);
        if (out.len <= out.cap) break;
        auto& buffer = kernel_buffers_[binding.value_param];
        buffer.assign(buffer_bytes(out.len), 0);
        out.data = buffer.data();
        out.cap = out.len;
        out.len = 0;
    }
    const bool error = status >= NEURA_ERR_INVALID_START_BYTE && status < NEURA_TRAP_OFFSET_OUT_OF_RANGE;
    if (status != NEURA_OK && !(error && binding.result == kernels::ResultShape::Outcome)) {
        // A trap status is the program trap the Neura implementation
        // raises, with the same message (reason 3).
        fault(TrapKind::Program, neura_kernel_status_message(status),
              static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure));
    }

    // Copy writable arguments back.
    for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
        const auto p = binding.arguments[a];
        const auto kind = info.params[p];
        if (kind != Kind::State && !kernels::mut_kind(kind)) continue;
        const auto element = kernels::element_kind(kind);
        const auto& buffer = kernel_buffers_[p];
        const auto width = element_bytes(element);
        heap_.copy_in(items.at[p], buffer.data(), buffer.size() / width, static_cast<ElementWidth>(width));
    }

    // The result, allocated as ConstructText and collection allocation
    // allocate: the same cell accounting, safepoint, and handle order.
    const auto value_bits = [&]() -> std::uint64_t {
        if (binding.value_param == kernels::Binding::none) return load_scalar(binding.value_kind, returned);
        return load_scalar(binding.value_kind, &results[binding.value_param]);
    };
    const auto allocate_value = [&](std::uint32_t value_type, bool empty,
                                    std::span<const std::uint64_t> roots) -> std::uint64_t {
        const auto kind = binding.value_kind;
        if (kind != Kind::OutText && kind != Kind::OutBytes) {
            if (empty) return 0;
            return value_bits() & kernel_mask(kernels::scalar_width(kind));
        }
        const auto& out = *output_record(cells[binding.value_param]);
        const auto length = empty ? 0 : static_cast<std::size_t>(std::min(out.len, out.cap));
        if (kind == Kind::OutText) {
            const std::string_view bytes(reinterpret_cast<const char*>(out.data), length);
            if (!nvr::valid_utf8(bytes)) fault(TrapKind::InvalidText);
            return allocate_text(EntryKind::Text, value_type, bytes, roots);
        }
        // A bytes result is a List<uint8> (kernel_signature.cpp), whose
        // storage holds one byte for each element.
        return allocate_bytes(value_type, std::string_view(reinterpret_cast<const char*>(out.data), length), roots);
    };
    switch (binding.result) {
    case kernels::ResultShape::Void:
        return 0;
    case kernels::ResultShape::Scalar:
    case kernels::ResultShape::Text:
    case kernels::ResultShape::Bytes:
        return allocate_value(entry.result_type, false, {});
    case kernels::ResultShape::Outcome: {
        const auto layout = image_.types[entry.result_type].reference;
        const auto& fields = image_.layouts[layout].fields;
        std::array<std::uint64_t, 3> outcome{static_cast<std::uint64_t>(status),
                                             error ? results[binding.error_param] : 0, 0};
        std::array<std::uint64_t, 1> roots{};
        if (fields.size() == 3) {
            const auto value = allocate_value(fields[2], error, {});
            outcome[2] = value;
            if (nvr::is_reference(image_.types[fields[2]].kind)) roots[0] = value;
        }
        return allocate_object(layout, std::span(outcome).first(fields.size() == 3 ? 3 : 2), roots);
    }
    }
    return 0;
}

// Runs a Kernel operation. Both engines use the same binding plan and ABI.
inline std::uint64_t invoke_kernel(const nvr::Image& image, Heap& heap, const kernels::Binding& binding,
                                   KernelScratch& scratch, const nvr::Exit& exit, std::span<const std::uint64_t> args,
                                   auto typed_entry, auto charge_kernel_steps, auto allocate_text,
                                   auto allocate_bytes, auto allocate_object, auto fault) {
    if (std::uint64_t value = 0; binding.direct && invoke_direct_kernel(heap, binding, scratch, exit, args, typed_entry,
                                                                        charge_kernel_steps, fault, value)) {
        return value;
    }
    return invoke_buffered_kernel(image, heap, binding, scratch, exit, args, typed_entry, charge_kernel_steps,
                                  allocate_text, allocate_bytes, allocate_object, fault);
}

} // namespace detail
} // namespace neura::nvm
