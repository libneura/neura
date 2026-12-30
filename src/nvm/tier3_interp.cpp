#include "tier3.hpp"

#include "heap.hpp"
#include "lift/evaluate.hpp"
#include "util/stack_bounds.hpp"
#include "tier3_kernels.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace neura::nvm::tier3 {
namespace {

static_assert(offsetof(Context::NoOldWrites, elements) == offsetof(Heap::OldWrites, elements) &&
              offsetof(Context::NoOldWrites, next) == offsetof(Heap::OldWrites, next) &&
              offsetof(Context::NoOldWrites, end) == offsetof(Heap::OldWrites, end),
              "the default record of old writes has the heap's layout");

// A Deferred float operation as the hardware computes it: the result of
// lift::evaluate where it is not a NaN, and the hardware's NaN where it is
// (native code canonicalizes it only where a use observes its bits).
std::uint64_t deferred_arithmetic(const lift::Instruction& l, std::uint64_t a, std::uint64_t b) {
    if (l.format == lift::FloatType::Binary32) {
        float x = 0;
        float y = 0;
        const auto low_a = static_cast<std::uint32_t>(a);
        const auto low_b = static_cast<std::uint32_t>(b);
        std::memcpy(&x, &low_a, 4);
        std::memcpy(&y, &low_b, 4);
        const float z = l.op == lift::Opcode::FloatAdd        ? x + y
                        : l.op == lift::Opcode::FloatSubtract ? x - y
                        : l.op == lift::Opcode::FloatMultiply ? x * y
                                                              : x / y;
        std::uint32_t bits = 0;
        std::memcpy(&bits, &z, 4);
        return bits;
    }
    double x = 0;
    double y = 0;
    std::memcpy(&x, &a, 8);
    std::memcpy(&y, &b, 8);
    const double z = l.op == lift::Opcode::FloatAdd        ? x + y
                     : l.op == lift::Opcode::FloatSubtract ? x - y
                     : l.op == lift::Opcode::FloatMultiply ? x * y
                                                           : x / y;
    std::uint64_t bits = 0;
    std::memcpy(&bits, &z, 8);
    return bits;
}

std::uint64_t square_root(std::uint64_t a, bool deferred) {
    double x = 0;
    std::memcpy(&x, &a, 8);
    const double r = std::sqrt(x);
    if (!deferred && std::isnan(r)) return canonical_nan(a, 64);
    std::uint64_t bits = 0;
    std::memcpy(&bits, &r, 8);
    return bits;
}

// One native activation: the depth it holds in the context, and the program
// the context names while it runs.
struct Activation {
    Context& context;
    const tier2::Region* region;
    Activation(Context& c, const tier2::Region* running) : context(c), region(c.region) {
        ++context.native_depth;
        context.region = running;
    }
    ~Activation() {
        --context.native_depth;
        context.region = region;
    }
    Activation(const Activation&) = delete;
    Activation& operator=(const Activation&) = delete;
};

// Words of the heap at an address, as native code reads and writes them
// (heap.hpp, "Published layout"; host byte order).
std::uint64_t load(std::uint64_t address, unsigned bytes) {
    std::uint64_t value = 0;
    switch (bytes) {
    case 1: { std::uint8_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(address), 1); value = v; break; }
    case 2: { std::uint16_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(address), 2); value = v; break; }
    case 4: { std::uint32_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(address), 4); value = v; break; }
    default: std::memcpy(&value, reinterpret_cast<const void*>(address), 8); break;
    }
    return value;
}

void store(std::uint64_t address, unsigned bytes, std::uint64_t value) {
    switch (bytes) {
    case 1: { const auto v = static_cast<std::uint8_t>(value); std::memcpy(reinterpret_cast<void*>(address), &v, 1); break; }
    case 2: { const auto v = static_cast<std::uint16_t>(value); std::memcpy(reinterpret_cast<void*>(address), &v, 2); break; }
    case 4: { const auto v = static_cast<std::uint32_t>(value); std::memcpy(reinterpret_cast<void*>(address), &v, 4); break; }
    default: std::memcpy(reinterpret_cast<void*>(address), &value, 8); break;
    }
}

// The entry of `handle` through the published handle table, or 0.
std::uint64_t lookup(const Context& context, std::uint64_t handle) {
    const auto* table = static_cast<const Heap::HandleTable*>(context.handle_table);
    if (table == nullptr) return 0;
    if (handle < table->flat_limit) return reinterpret_cast<std::uintptr_t>(table->flat[handle]);
    const auto page = handle >> Heap::handle_page_bits();
    if (page >= table->count) return 0;
    const auto address = reinterpret_cast<std::uintptr_t>(table->pages[page]);
    if (address == 0) return 0;
    return load(load(address + Heap::page_entries_offset(), 8) + 8 * (handle & Heap::handle_page_mask()), 8);
}

bool passes(const TypeTest& test, std::uint64_t entry) {
    if (load(entry + Heap::kind_offset(), 1) != test.kind) return false;
    if (test.any_type) return true;
    const auto type = static_cast<std::uint32_t>(load(entry + Heap::type_offset(), 4));
    return std::binary_search(test.types.begin(), test.types.end(), type);
}

// The address of field `field` of an object entry: after its initialized
// words, `words` of them when known, else as many as its count needs.
std::uint64_t field_address(std::uint64_t entry, std::uint64_t field, std::uint32_t words) {
    const auto count = words != none ? words
        : Heap::initialized_words(static_cast<std::size_t>(load(entry + Heap::count_offset(), 8)));
    return entry + Heap::initialized_offset() + 8 * (count + field);
}

// The width an element is stored at: the declared width while the storage
// is that, else eight bytes.
unsigned element_bytes(std::uint64_t storage, std::uint64_t declared) {
    return storage == declared ? static_cast<unsigned>(declared) : 8U;
}

} // namespace

bool allocate_inline(Context& context, std::uint32_t layout, std::uint64_t fields, std::uint64_t& handle) {
    if (context.fast_allocation == 0) return false;
    const auto bytes = Heap::object_block_bytes(static_cast<std::size_t>(fields));
    if (bytes > Heap::allocator_largest()) return false;
    auto& words = *static_cast<Heap::NativeAllocator*>(context.allocator);
    if (words.last >= context.max_handles) return false;
    const auto cells = 1 + fields;
    const auto live = *context.live_cells;
    const auto next = *context.next_collection;
    if (live > next || cells > next - live) return false;
    const auto h = words.last + 1;
    const auto* table = static_cast<const Heap::HandleTable*>(context.handle_table);
    const auto page_index = h >> Heap::handle_page_bits();
    if (page_index >= table->count) return false;
    const auto page = reinterpret_cast<std::uintptr_t>(table->pages[page_index]);
    if (page == 0) return false;
    const auto c = Heap::allocator_class_of(bytes);
    const auto size = Heap::allocator_class_size(c);
    if (words.next[c] == words.end[c] && words.free[c] == nullptr) return false;
    // Every condition holds: what Blocks::allocate, the new object's
    // initialization, store_new() and the executor's count do.
    if (words.next[c] == words.end[c]) {
        // The next free run becomes the bump range (Heap::NativeAllocator).
        const auto run = reinterpret_cast<std::uintptr_t>(words.free[c]);
        const auto start = run & ~std::uintptr_t{1};
        words.next[c] = reinterpret_cast<unsigned char*>(start);
        words.end[c] = reinterpret_cast<unsigned char*>(
            start != run ? start + size : static_cast<std::uintptr_t>(load(start + 8, 8)));
        words.free[c] = reinterpret_cast<void*>(static_cast<std::uintptr_t>(load(start, 8)));
    }
    auto* block = words.next[c];
    words.next[c] += size;
    const auto address = reinterpret_cast<std::uintptr_t>(block);
    store(address, 8, std::uint64_t{layout} << 32);
    store(address + Heap::count_offset(), 8, fields);
    store(address + Heap::identity_offset(), 8, 0);
    const auto zeroed = Heap::initialized_words(fields) + fields;
    if (zeroed != 0) std::memset(block + Heap::initialized_offset(), 0, static_cast<std::size_t>(8 * zeroed));
    store(load(page + Heap::page_entries_offset(), 8) + 8 * (h & Heap::handle_page_mask()), 8, address);
    store(page + Heap::page_counts_offset(), 8, load(page + Heap::page_counts_offset(), 8) + Heap::page_count(cells));
    if (context.gc_sequence_write)
        store(page + Heap::page_charge_offset(), 8, load(page + Heap::page_charge_offset(), 8) + Heap::page_charge(cells));
    words.last = h;
    *context.live_cells = live + cells;
    if (*context.peak_cells < live + cells) *context.peak_cells = live + cells;
    handle = h;
    return true;
}

bool append_inline(Context& context, std::uint64_t entry, std::uint64_t value, bool* failed) {
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
    // This writes a list's count and its new element itself; the heap's append
    // keeps the sanitizer's annotation of the buffer in step with the count.
    static_cast<void>(context);
    static_cast<void>(entry);
    static_cast<void>(value);
    static_cast<void>(failed);
    return false;
#endif
    if (context.fast_allocation == 0) return false;
    const auto live = *context.live_cells;
    const auto next = *context.next_collection;
    if (live >= next) return false;
    // A region list (NVR 1.7) counts stack cells: the reference path appends.
    if ((load(entry + Heap::flags_offset(), 1) & Heap::region_entry_flag()) != 0) return false;
    const auto storage = static_cast<unsigned>(load(entry + Heap::storage_width_offset(), 1));
    if (storage < 8 && (value >> (8 * storage)) != 0) return false;
    const auto count = load(entry + Heap::count_offset(), 8);
    if (count >= load(entry + Heap::list_capacity_offset(), 8)) {
        // A full list grows where it is, as machine code does, and the
        // append goes on; without the helper (a context that is not the
        // run's) the generic append grows it.
        if (context.heap_functions.grow_list == nullptr) return false;
        context.heap_functions.grow_list(&context, reinterpret_cast<void*>(entry));
        if (context.status != static_cast<std::uint32_t>(NativeStatus::Ok)) {
            if (failed != nullptr) *failed = true;
            return false;
        }
    }
    // What append() does without widening or growing, and the count.
    store(load(entry + Heap::data_offset(), 8) + count * storage, storage, value);
    store(entry + Heap::count_offset(), 8, count + 1);
    store(entry + Heap::list_version_offset(), 8, load(entry + Heap::list_version_offset(), 8) + 1);
    *context.live_cells = live + 1;
    if (*context.peak_cells < live + 1) *context.peak_cells = live + 1;
    return true;
}

// The removal of the last element of a list, of `words` words. False, with
// nothing changed, for any other index and where the helper has to do it.
bool remove_last_inline(Context& context, std::uint64_t entry, std::uint64_t index, std::uint64_t words) {
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
    // As append_inline.
    static_cast<void>(context);
    static_cast<void>(entry);
    static_cast<void>(index);
    static_cast<void>(words);
    return false;
#endif
    if (context.fast_allocation == 0) return false;
    if ((load(entry + Heap::flags_offset(), 1) & Heap::region_entry_flag()) != 0) return false;
    const auto count = load(entry + Heap::count_offset(), 8);
    if (count < words || index >= count || index * words != count - words) return false;
    store(entry + Heap::count_offset(), 8, count - words);
    store(entry + Heap::list_version_offset(), 8, load(entry + Heap::list_version_offset(), 8) + 1);
    if (*context.peak_cells < *context.live_cells) *context.peak_cells = *context.live_cells;
    *context.live_cells -= words;
    return true;
}

bool append_words_inline(Context& context, std::uint64_t entry, std::span<const std::uint64_t> words, bool* failed) {
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
    // As append_inline.
    static_cast<void>(context);
    static_cast<void>(entry);
    static_cast<void>(words);
    static_cast<void>(failed);
    return false;
#endif
    if (context.fast_allocation == 0) return false;
    const auto live = *context.live_cells;
    const auto next = *context.next_collection;
    const std::uint64_t n = words.size();
    if (live > next || next - live < n) return false;
    if ((load(entry + Heap::flags_offset(), 1) & Heap::region_entry_flag()) != 0) return false;
    const auto count = load(entry + Heap::count_offset(), 8);
    // A growth starts from the capacity alone, so growing before the words are
    // written gives the capacities that growing between them does.
    while (count + n > load(entry + Heap::list_capacity_offset(), 8)) {
        if (context.heap_functions.grow_list == nullptr) return false;
        context.heap_functions.grow_list(&context, reinterpret_cast<void*>(entry));
        if (context.status != static_cast<std::uint32_t>(NativeStatus::Ok)) {
            if (failed != nullptr) *failed = true;
            return false;
        }
    }
    const auto end = load(entry + Heap::data_offset(), 8) + 8 * count;
    for (std::uint64_t k = 0; k < n; ++k) store(end + 8 * k, 8, words[k]);
    store(entry + Heap::count_offset(), 8, count + n);
    store(entry + Heap::list_version_offset(), 8, load(entry + Heap::list_version_offset(), 8) + 1);
    *context.live_cells = live + n;
    if (*context.peak_cells < live + n) *context.peak_cells = live + n;
    return true;
}

// The turns of the copy loop `in` (Op::TextRun) from `index`, all at once: the
// index after them, or `index` when it makes none. `used`: C + (K -
// context.K) + P. `literal`: the bytes, when the text is a constant (`text` is
// no entry then), whose turns are made only from index 0.
std::uint64_t text_run_inline(Context& context, const Inst& in, std::uint64_t list, std::uint64_t text,
                              const std::string* literal, std::uint64_t index, std::uint64_t end, std::uint64_t used, bool tasks, bool* failed) {
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
    // As append_inline.
    static_cast<void>(context);
    static_cast<void>(in);
    static_cast<void>(list);
    static_cast<void>(text);
    static_cast<void>(literal);
    static_cast<void>(end);
    static_cast<void>(used);
    static_cast<void>(tasks);
    static_cast<void>(failed);
    return index;
#endif
    const auto first = static_cast<std::int32_t>(static_cast<std::uint32_t>(index));
    const auto last = static_cast<std::int32_t>(static_cast<std::uint32_t>(end));
    if (context.fast_allocation == 0 || first < 0 || last <= first) return index;
    const auto group = run_group(in.imm);
    const auto turns = static_cast<std::uint64_t>(last - first) / group;
    const auto n = turns * group;
    if (n == 0) return index;
    const auto start = static_cast<std::uint64_t>(first);
    if (literal ? first != 0 || n != literal->size() : start + n > load(text + Heap::length_offset(), 8)) return index;
    if ((load(list + Heap::flags_offset(), 1) & Heap::region_entry_flag()) != 0) return index;
    if (load(list + Heap::storage_width_offset(), 1) != 1) return index;
    const auto live = *context.live_cells;
    const auto next = *context.next_collection;
    if (live > next || n > next - live) return index;
    const auto charge = turns * run_charge(in.imm);
    if (tasks ? turns > packed::kernel_steps / packed::steps(run_charge(in.imm)) || !packed::fits(used + charge, context.room)
              : used + charge > context.room) {
        return index;
    }
    const auto count = load(list + Heap::count_offset(), 8);
    if (count + n > load(list + Heap::list_capacity_offset(), 8)) {
        if (context.heap_functions.grow_run == nullptr) return index;
        context.heap_functions.grow_run(&context, reinterpret_cast<void*>(list), n, in.imm);
        if (context.status != static_cast<std::uint32_t>(NativeStatus::Ok)) {
            *failed = true;
            return index;
        }
    }
    std::memcpy(reinterpret_cast<void*>(load(list + Heap::data_offset(), 8) + count),
                literal ? literal->data() : reinterpret_cast<const char*>(load(text + Heap::data_offset(), 8) + start),
                static_cast<std::size_t>(n));
    store(list + Heap::count_offset(), 8, count + n);
    store(list + Heap::list_version_offset(), 8, load(list + Heap::list_version_offset(), 8) + n);
    *context.live_cells = live + n;
    if (*context.peak_cells < live + n) *context.peak_cells = live + n;
    context.fast_appends += n;
    return start + n;
}

// The IR interpreter (docs/runtime/NVM.md, "Execution tiers"). It does for
// each op what native code does, through the same helpers: values are in an
// array, the frame is written only by WriteBack, Return and the endings.
// `values` is one array per depth of activations, so a nested activation
// never moves its caller's.
Result interpret(Context& context, const Program& program, std::uint32_t entry_index, bool from_native) {
    const auto& fn = program.ir;
    const auto dirty_row = [&](std::uint64_t entry) {
        if (concurrent_variant(fn.variant)) {
            const auto flags = entry + Heap::flags_offset();
            store(flags, 1, load(flags, 1) | Heap::gc_dirty_flag_mask());
        }
    };
    const auto& helpers = *context.helpers;
    if (context.pool.empty()) context.pool.resize(max_native_depth + 2);
    if (!from_native) context.stack_floor = util::stack_bounds::chain_floor();
    const Activation activation(context, fn.region);
    auto& values = context.pool[context.native_depth - 1];
    values.assign(fn.insts.size(), 0);
    std::uint64_t* slots = nullptr;
    std::uint8_t* initialized = nullptr;
    helpers.frame(&context, &slots, &initialized);

    const auto heap_reason = [](const Inst& in) {
        return (in.flags & ReferenceCheck) != 0 ? Reason::References : Reason::StateTraps;
    };
    const auto deoptimize = [&](const Inst& in, Reason reason) {
        helpers.deoptimize(&context, &fn, in.state, reason, values.data());
        return Result{Outcome::Deopt, 0};
    };
    std::vector<std::uint64_t> arguments;
    std::vector<std::uint64_t> carried;
    std::uint32_t block = fn.entries.at(entry_index).ir_block;
    std::uint32_t previous = none;
    for (;;) {
        const auto& current = fn.blocks[block];
        // Phis read the values of the edge taken, all before any is written.
        std::size_t first = 0;
        if (previous != none) {
            const auto edge = static_cast<std::size_t>(
                std::find(current.preds.begin(), current.preds.end(), previous) - current.preds.begin());
            carried.clear();
            while (first < current.insts.size() && fn.insts[current.insts[first]].op == Op::Phi) {
                const auto& phi = fn.insts[current.insts[first]];
                carried.push_back(values[fn.extras[phi.extra + edge]]);
                ++first;
            }
            for (std::size_t i = 0; i < carried.size(); ++i) values[current.insts[i]] = carried[i];
        }
        std::uint32_t next = none;
        for (std::size_t k = first; k < current.insts.size(); ++k) {
            const auto id = current.insts[k];
            const auto& in = fn.insts[id];
            const auto operand = [&](unsigned i) { return in.operands[i] == none ? std::uint64_t{0} : values[in.operands[i]]; };
            const auto gather_arguments = [&] {
                arguments.clear();
                for (std::uint32_t i = 0; i < in.count; ++i) arguments.push_back(values[fn.extras[in.extra + i]]);
            };
            switch (in.op) {
            case Op::Const: values[id] = in.imm; break;
            case Op::RunConst:
                values[id] = helpers.run_constant(&context, static_cast<std::uint32_t>(in.imm)) &
                             lift::mask_of(in.type.width);
                break;
            case Op::HostReady: values[id] = context.host_ready[in.imm]; break;
            case Op::EntryLoad: values[id] = slots[in.imm]; break;
            case Op::EntryFlag: values[id] = initialized[in.imm]; break;
            case Op::EntryCounter: values[id] = in.imm == 0 ? context.C : context.K; break;
            case Op::Phi: break;
            case Op::Lift: {
                if ((in.flags & Deferred) != 0) {
                    values[id] = deferred_arithmetic(in.lifted, operand(0), operand(1));
                    break;
                }
                bool failed = false;
                const auto result = lift::evaluate(in.lifted, operand(0), operand(1), failed);
                if (failed && (in.flags & Checked) != 0) {
                    return deoptimize(in, (in.flags & Kept) != 0 ? Reason::Kept : Reason::Checks);
                }
                values[id] = result;
                break;
            }
            case Op::Mask: values[id] = operand(0) & lift::mask_of(static_cast<unsigned>(in.imm)); break;
            case Op::Gather: {
                std::uint64_t result = 0;
                for (std::uint32_t i = 0; i < in.imm; ++i) {
                    const auto source = values[fn.extras[in.extra + 2 * i]];
                    result |= ((source >> fn.extras[in.extra + 2 * i + 1]) & 1U) << i;
                }
                values[id] = result;
                break;
            }
            case Op::CounterAdd: values[id] = operand(0) + in.imm; break;
            case Op::Canon: {
                values[id] = canonical_nan(operand(0), in.type.width);
                if (in.aux == none) break;
                // The Unsettled store again, with the reference's bits.
                const auto& late = fn.insts[in.aux];
                const auto bits = canonical_nan(values[late.operands[late.op == Op::StoreField ? 1 : 3]], in.type.width);
                if (late.op == Op::StoreField) {
                    store(field_address(values[late.operands[0]], late.imm, late.aux), 8, bits);
                } else {
                    store(values[late.operands[0]] + values[late.operands[1]] * late.imm, late.imm, bits);
                }
                break;
            }
            case Op::Sqrt: values[id] = square_root(operand(0), (in.flags & Deferred) != 0); break;
            case Op::Budget: {
                // C, the kernel steps charged since the room was computed, and P.
                const auto used = operand(0) + (in.operands[1] != none ? operand(1) - context.K : 0) + in.imm;
                if (task_variant(fn.variant) ? !packed::fits(used, context.room) : used > context.room) {
                    return deoptimize(in, Reason::Budget);
                }
                break;
            }
            case Op::FrameEnter: {
                if ((in.flags & Charged) == 0) throw std::logic_error("tier 3: a call that is not inlined charges its frame's cells");
                const auto live = *context.live_cells;
                const auto next = *context.next_collection;
                if (live > next || in.imm > next - live) return deoptimize(in, Reason::Exits);
                *context.live_cells = live + in.imm;
                if (*context.peak_cells < live + in.imm) *context.peak_cells = live + in.imm;
                break;
            }
            case Op::FrameLeave:
                if (*context.peak_cells < *context.live_cells) *context.peak_cells = *context.live_cells;
                *context.live_cells -= in.imm;
                break;
            case Op::BudgetHeld:
                // A Budget that the loop's LoopBound has shown to hold.
                if (operand(0) + (in.operands[1] != none ? operand(1) - context.K : 0) + in.imm > context.room) {
                    throw std::logic_error("tier 3: a loop with a bound ran past the room its Budget left");
                }
                break;
            case Op::LoopBound: {
                // Its block's Budget passed, so `used` is within the room.
                const auto used = operand(0) + (in.operands[1] != none ? operand(1) - context.K : 0) + in.imm;
                const auto turns = ((context.room - used) >> in.aux) + 1;
                const auto mask = lift::mask_of(in.lifted.width);
                const auto distance = (operand(3) - operand(2)) & mask;
                values[id] = (operand(2) + std::min(distance, turns)) & mask;
                break;
            }
            case Op::SwitchCheck:
                if (operand(0) >= in.imm) return deoptimize(in, Reason::Selectors);
                break;
            case Op::Guard:
                if ((operand(0) & 1U) == 0) return deoptimize(in, Reason::Guards);
                break;
            case Op::StateCall: {
                if ((in.flags & CheckReference) != 0) {
                    const auto status =
                        helpers.check_reference(&context, static_cast<std::uint32_t>(in.imm), operand(0));
                    if (status == Status::Fault) return deoptimize(in, Reason::References);
                    if (status == Status::Exception) return {Outcome::Exception, 0};
                    break;
                }
                gather_arguments();
                std::uint64_t result = 0;
                const auto status = helpers.state(&context, fn.exits[in.aux], arguments.data(),
                                                  static_cast<std::uint32_t>(arguments.size()), &result);
                if (status == Status::Fault) return deoptimize(in, Reason::StateTraps);
                if (status == Status::Exception) return {Outcome::Exception, 0};
                values[id] = result;
                break;
            }
            case Op::WriteBack: helpers.write_back(&context, &fn, in.state, values.data()); break;
            case Op::Helper: {
                gather_arguments();
                context.C = operand(0);
                if (in.operands[1] != none) context.K = operand(1);
                std::uint64_t result = 0;
                const auto status = helpers.helper(&context, fn.exits[in.aux], arguments.data(),
                                                   static_cast<std::uint32_t>(arguments.size()), &result);
                if (status == Status::Trapped) return {Outcome::Trapped, 0};
                if (status == Status::Left) return {Outcome::Leave, 0};
                if (status == Status::Exception) return {Outcome::Exception, 0};
                values[id] = result;
                break;
            }
            case Op::Call: {
                gather_arguments();
                context.C = operand(0);
                if (in.operands[1] != none) context.K = operand(1);
                const auto callee = static_cast<std::uint32_t>(in.imm);
                const auto status = helpers.call(&context, fn.exits[in.aux], callee, arguments.data(),
                                                 static_cast<std::uint32_t>(arguments.size()), fn.programs[0]);
                if (status == Status::Trapped) return {Outcome::Trapped, 0};
                const auto* code = helpers.callee_code(&context, callee);
                if (!code || context.native_depth >= max_native_depth || util::stack_bounds::here() < context.stack_floor) {
                    // The callee's frame is pushed and the call has completed:
                    // the dispatcher runs the callee from its first block.
                    helpers.leave(&context, 0);
                    return {Outcome::Leave, 0};
                }
                const auto result = interpret(context, *code, 0, true);
                // Any ending but a return ends this activation too, touching
                // nothing: every frame is canonical.
                if (result.outcome != Outcome::Return) return result;
                values[id] = result.value;
                break;
            }
            case Op::ResultWord:
                // The words a Return left for the Call that precedes this op.
                values[id] = context.result_words[in.imm - 1];
                break;
            case Op::Return: {
                const bool has_value = in.operands[1] != none;
                const auto value = has_value ? values[in.operands[1]] : 0;
                // A function with several result words hands the others over in
                // the context, for the helper and for the caller's ResultWords.
                for (std::uint32_t i = 0; i < in.count; ++i) context.result_words[i] = values[fn.extras[in.extra + i]];
                if (in.operands[2] != none) context.K = operand(2);
                const auto status = helpers.ret(&context, value, has_value, operand(0), in.count);
                if (status == Status::Fault) return deoptimize(in, Reason::Exits);
                if (status == Status::Trapped) return {Outcome::Trapped, 0};
                if (from_native) return {Outcome::Return, value};
                return {Outcome::Leave, 0};
            }
            case Op::Jump: next = current.succs[0]; break;
            case Op::Branch: next = (operand(0) & 1U) != 0 ? current.succs[0] : current.succs[1]; break;
            case Op::Switch: {
                const auto index = operand(0);
                if (index >= current.succs.size()) throw std::logic_error("tier 3: a switch selects past its exits");
                next = current.succs[index];
                break;
            }
            case Op::Dispatch: {
                const auto& table = fn.dispatch_tables[in.imm];
                const auto tag = operand(0);
                const auto found = std::lower_bound(table.exits.begin(), table.exits.end(), tag,
                                                    [](const auto& entry, std::uint64_t key) { return entry.first < key; });
                const auto exit = found != table.exits.end() && found->first == tag ? found->second : table.fallback;
                if (helpers.record != nullptr && in.imm < fn.dispatch_origins.size()) {
                    const auto [program, index] = fn.dispatch_origins[in.imm];
                    helpers.record(&context, fn.programs[program], index, tag);
                }
                next = current.succs.at(exit);
                break;
            }
            case Op::Leave:
                context.C = operand(0);
                if (in.operands[1] != none) context.K = operand(1);
                helpers.leave(&context, static_cast<std::uint32_t>(in.imm));
                return {Outcome::Leave, 0};
            case Op::Deopt: return deoptimize(in, Reason::Exits);
            case Op::CheckNotNil:
                if (operand(0) == 0) return deoptimize(in, heap_reason(in));
                break;
            case Op::Lookup: {
                const auto handle = operand(0);
                if (handle == 0 && (in.imm & 1U) != 0) {
                    values[id] = 0;
                    break;
                }
                const auto entry = lookup(context, handle);
                if (entry == 0) return deoptimize(in, heap_reason(in));
                values[id] = entry;
                break;
            }
            case Op::CheckKind: {
                const auto entry = operand(0);
                if (entry != 0 && !passes(fn.type_tests[in.imm], entry)) return deoptimize(in, heap_reason(in));
                break;
            }
            case Op::CheckInit: {
                const auto byte = load(operand(0) + Heap::field_flag_offset(in.imm), 1);
                if ((byte & Heap::field_flag_mask(in.imm)) == 0) return deoptimize(in, heap_reason(in));
                break;
            }
            case Op::CheckIndex:
                if (operand(0) >= operand(1)) return deoptimize(in, heap_reason(in));
                break;
            case Op::CheckGlobalInit:
                if (context.global_initialized[in.imm] == 0) return deoptimize(in, heap_reason(in));
                break;
            case Op::TestKind: {
                const auto entry = operand(0);
                values[id] = entry != 0 && passes(fn.type_tests[in.imm], entry) ? 1 : 0;
                break;
            }
            case Op::LoadTag: values[id] = load(operand(0) + Heap::type_offset(), 4); break;
            case Op::LoadField: values[id] = load(field_address(operand(0), in.imm, in.aux), 8); break;
            case Op::LoadLength: values[id] = load(operand(0) + Heap::length_offset(), 8); break;
            case Op::LoadData: values[id] = load(operand(0) + Heap::data_offset(), 8); break;
            case Op::LoadStorage: values[id] = load(operand(0) + Heap::storage_width_offset(), 1); break;
            case Op::LoadElement: {
                const auto bytes = element_bytes(operand(2), in.imm);
                values[id] = load(operand(0) + operand(1) * bytes, bytes);
                break;
            }
            case Op::LoadVersion: values[id] = load(operand(0) + Heap::list_version_offset(), 8); break;
            case Op::LoadGlobal: values[id] = context.globals[in.imm]; break;
            case Op::Select: {
                const auto index = operand(0);
                if (index >= in.count) throw std::logic_error("tier 3: a select past its values");
                values[id] = values[fn.extras[in.extra + index]];
                break;
            }
            case Op::StoreField: {
                const auto entry = operand(0);
                store(field_address(entry, in.imm, in.aux), 8, operand(1));
                if ((in.flags & RefWrite) != 0) dirty_row(entry);
                if ((in.flags & RefWrite) != 0 && context.old_gen_dirty != nullptr &&
                    (load(entry + Heap::flags_offset(), 1) & Heap::old_gen_flag_mask()) != 0) {
                    Heap::log_old_write(context.old_gen_dirty, entry);
                }
                const auto byte = entry + Heap::field_flag_offset(in.imm);
                store(byte, 1, load(byte, 1) | Heap::field_flag_mask(in.imm));
                break;
            }
            case Op::StoreElement: {
                const auto bytes = element_bytes(operand(2), in.imm);
                store(operand(0) + operand(1) * bytes, bytes, operand(3));
                if ((in.flags & RefWrite) != 0 && concurrent_variant(fn.variant)) *context.gc_sequence_write = 1;
                if ((in.flags & RefWrite) != 0 && context.old_gen_dirty != nullptr) {
                    const auto& data = fn.insts[in.operands[0]];
                    if (data.op != Op::LoadData) {
                        Heap::note_old_elements(context.old_gen_dirty);
                    } else {
                        const auto owner = values[data.operands[0]];
                        if (load(owner + Heap::flags_offset(), 1) & Heap::old_gen_flag_mask())
                            Heap::log_old_write(context.old_gen_dirty, owner);
                    }
                }
                break;
            }
            case Op::StoreGlobal:
                context.globals[in.imm] = operand(0);
                context.global_initialized[in.imm] = 1;
                break;
            case Op::AllocObject:
            case Op::Append:
            case Op::FastOp: {
                bool fast = false;
                std::uint64_t result = 0;
                if (in.op == Op::AllocObject) {
                    fast = allocate_inline(context, static_cast<std::uint32_t>(fn.exits[in.aux]->immediate), in.imm, result);
                    context.fast_allocations += fast ? 1 : 0;
                    if (fast && in.count != 0) {
                        const auto entry = lookup(context, result);
                        for (std::uint32_t i = 0; i < in.count; ++i) {
                            store(field_address(entry, i, static_cast<std::uint32_t>(Heap::initialized_words(in.count))), 8,
                                  values[fn.extras[in.extra + i]]);
                            const auto byte = entry + Heap::field_flag_offset(i);
                            store(byte, 1, load(byte, 1) | Heap::field_flag_mask(i));
                        }
                    }
                } else if (in.op == Op::FastOp) {
                    gather_arguments();
                    if (removes_last(in.imm)) {
                        fast = remove_last_inline(context, operand(1), arguments[1], removed_words(in.imm));
                        if (fast) {
                            dirty_row(operand(1));
                            if ((in.flags & RefWrite) != 0 && context.old_gen_dirty != nullptr &&
                                (load(operand(1) + Heap::flags_offset(), 1) & Heap::old_gen_flag_mask()) != 0) {
                                Heap::log_old_write(context.old_gen_dirty, operand(1));
                            }
                        }
                    } else if (context.heap_functions.fast_op != nullptr) {
                        if (charges_steps(in.imm)) {
                            context.C = operand(0);
                            if (const auto k = fn.states[in.state].kernel_steps; k != none) {
                                context.room -= values[k] - context.K;
                                context.K = values[k];
                            }
                        }
                        result = context.heap_functions.fast_op(&context, in.imm, arguments.data(),
                                                                static_cast<std::uint32_t>(arguments.size()));
                        fast = result != 0;
                    }
                } else {
                    bool failed = false;
                    if (in.operands[2] == none) {
                        gather_arguments();
                        fast = append_words_inline(context, operand(1), std::span<const std::uint64_t>(arguments).subspan(1), &failed);
                    } else {
                        fast = append_inline(context, operand(1), operand(2), &failed);
                    }
                    if (failed) return {Outcome::Exception, 0};
                    if (fast) {
                        dirty_row(operand(1));
                        if ((in.flags & RefWrite) != 0 && context.old_gen_dirty != nullptr &&
                            (load(operand(1) + Heap::flags_offset(), 1) & Heap::old_gen_flag_mask()) != 0) {
                            Heap::log_old_write(context.old_gen_dirty, operand(1));
                        }
                        ++context.fast_appends;
                    }
                }
                if (fast) {
                    if (fn.check_heap) helpers.check_heap(&context);
                    values[id] = result;
                    break;
                }
                if (in.op != Op::FastOp) gather_arguments();
                context.C = operand(0);
                if (fn.states[in.state].caller != none) {
                    // Inside inlined code: every frame materialized, the
                    // helper, and the activation ends at its resume block.
                    const auto status = helpers.inlined_helper(&context, &fn, in.state, values.data(), fn.exits[in.aux],
                                                               arguments.data(), static_cast<std::uint32_t>(arguments.size()),
                                                               &result);
                    if (status == Status::Trapped) return {Outcome::Trapped, 0};
                    if (status == Status::Exception) return {Outcome::Exception, 0};
                    return {Outcome::Leave, 0};
                }
                // The helper (R3), after the frame is written back.
                if (fn.states[in.state].kernel_steps != none) context.K = values[fn.states[in.state].kernel_steps];
                helpers.write_back(&context, &fn, in.state, values.data());
                const auto status = helpers.helper(&context, fn.exits[in.aux], arguments.data(),
                                                   static_cast<std::uint32_t>(arguments.size()), &result);
                if (status == Status::Trapped) return {Outcome::Trapped, 0};
                if (status == Status::Exception) return {Outcome::Exception, 0};
                values[id] = result;
                break;
            }
            case Op::TextRun: {
                const auto list = values[fn.extras[in.extra]];
                const auto kernel = in.operands[1] == none ? 0 : operand(1) - context.K;
                bool failed = false;
                const auto source = fn.extras[in.extra + 1];
                const auto* literal = fn.insts[source].op == Op::RunConst
                                          ? &fn.literals.at(static_cast<std::uint32_t>(fn.insts[source].imm))
                                          : nullptr;
                values[id] = text_run_inline(context, in, list, values[source], literal, operand(2), operand(3),
                                             operand(0) + kernel + in.aux, task_variant(fn.variant), &failed);
                if (failed) return {Outcome::Exception, 0};
                if (values[id] != operand(2)) {
                    dirty_row(list);
                    if (fn.check_heap) helpers.check_heap(&context);
                }
                break;
            }
            case Op::RunCounter:
                values[id] = operand(0) + (operand(1) - operand(2)) / run_group(in.imm) * run_charge(in.imm);
                break;
            case Op::RunByte: {
                const auto run = operand(0);
                const auto start = operand(1);
                if (run == start) {
                    values[id] = operand(3);
                    break;
                }
                const auto batch = byte_batch(in.imm);
                const auto turn = batch != 0 && run - start >= batch ? start : run - byte_group(in.imm);
                values[id] = load(load(operand(2) + Heap::data_offset(), 8) + turn + byte_place(in.imm), 1);
                break;
            }
            case Op::Widen:
                if (helpers.set_element(&context, operand(0), operand(1), operand(2)) != Status::Ok) {
                    return {Outcome::Exception, 0};
                }
                break;
            case Op::TextEqual: {
                const auto a = operand(0);
                const auto b = operand(1);
                if (a == b) {
                    values[id] = 1;
                    break;
                }
                const auto len = load(a + Heap::length_offset(), 8);
                if (len != load(b + Heap::length_offset(), 8)) {
                    values[id] = 0;
                    break;
                }
                const auto* pa = reinterpret_cast<const void*>(a + Heap::inline_data_offset());
                const auto* pb = reinterpret_cast<const void*>(b + Heap::inline_data_offset());
                values[id] = (len == 0 || std::memcmp(pa, pb, static_cast<std::size_t>(len)) == 0) ? 1 : 0;
                break;
            }
            case Op::PureKernel: {
                const auto kernel_steps = operand(2) - context.K;
                const auto total = operand(0) + kernel_steps + in.aux;
                if (task_variant(fn.variant)
                        ? kernel_steps > packed::kernel_steps || !packed::fits(total, context.room)
                        : total > context.room) {
                    return deoptimize(in, Reason::Budget);
                }
                if (!detail::call_pure_kernel(kernels::kKernels[in.imm], [&](std::uint32_t i) {
                        return values[fn.extras[in.extra + i]];
                    }, values[id], context.result_words)) {
                    return deoptimize(in, Reason::StateTraps);
                }
                break;
            }
            case Op::TextKernel: {
                const auto c = operand(0);
                const auto entry = operand(1);
                const auto k_next = operand(2);
                const auto total = c + (k_next - context.K) + in.aux;
                if (task_variant(fn.variant)
                        ? k_next - context.K > packed::kernel_steps || !packed::fits(total, context.room)
                        : total > context.room) {
                    return deoptimize(in, Reason::Budget);
                }
                const auto len = static_cast<std::size_t>(load(entry + Heap::length_offset(), 8));
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(entry + Heap::inline_data_offset());
                const auto is_space = [](std::uint8_t b) { return b == 32U || (b >= 9U && b <= 13U); };
                switch (static_cast<TextKernelKind>(in.imm)) {
                case TextKernelKind::SpacePrefix: {
                    std::size_t i = 0;
                    while (i < len && is_space(bytes[i])) ++i;
                    values[id] = i;
                    break;
                }
                case TextKernelKind::SpaceSuffix: {
                    std::size_t i = len;
                    while (i > 0 && is_space(bytes[i - 1])) --i;
                    values[id] = i;
                    break;
                }
                case TextKernelKind::BlankPrefix: {
                    std::size_t i = 0;
                    while (i < len && bytes[i] <= 32U) ++i;
                    values[id] = i;
                    break;
                }
                case TextKernelKind::BlankSuffix: {
                    std::size_t i = len;
                    while (i > 0 && bytes[i - 1] <= 32U) --i;
                    values[id] = i;
                    break;
                }
                case TextKernelKind::HashString: {
                    std::uint32_t h = 0;
                    for (std::size_t i = 0; i < len; ++i) h = h * 31U + bytes[i];
                    values[id] = h;
                    break;
                }
                }
                break;
            }
            }
        }
        if (next == none) throw std::logic_error("tier 3: a block ended without a terminator");
        previous = block;
        block = next;
    }
}

} // namespace neura::nvm::tier3
