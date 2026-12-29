// The emission of tier 3 (tier3_native.hpp): machine IR, allocated, to
// x86-64 code.
//
// - Layout: the machine blocks in the lowering's order (entries first, loops
//   together, loop heads aligned to 16 bytes, edges out of the middle of a
//   loop behind them all: Lowered::code_order), then the cold code: the
//   deoptimization stubs, the slow paths of helper statuses, the shared
//   endings, and the trampoline. Jumps are relaxed by the encoder
//   (rel8 where the displacement fits, else rel32).
// - A native activation's stack frame: the argument array of helper calls at
//   [rsp], the spill slots after it, then the saved `program` of the
//   context; its size keeps rsp 16-byte aligned at every call.
// - Integer operations follow lift::evaluate (src/lift/evaluate.hpp)
//   expression by expression, on the operand values the IR's types allow
//   (an Int(w) value is below 2^w): the processor's flags where they are
//   exactly the failure condition (32 and 64 bits), else the sign extension
//   and range tests of evaluate. Floats of binary32 and binary64 live in XMM
//   registers (design 7.1). A raw heap word retains all its bits and a fresh
//   binary32 arithmetic result clears its upper word. Their
//   operations are the scalar SSE2 instructions of lift::evaluate_float; a
//   Deferred result keeps the hardware's NaN (tier3_float.cpp), a Canon and
//   a frame write of a deferred value replace it by the canonical NaN.
//   Everything else (16-bit float formats, a truncation outside the 64-bit
//   range) calls lift::evaluate through the evaluate helper, saving the
//   registers the call would destroy, so it is the interpreter's code by
//   construction. Float constants and masks are read from a pool after the
//   code (16-byte aligned entries).
#include "jit/tier3_native.hpp"

#include "jit/mir_check.hpp"
#include "jit/regalloc.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/x64.hpp"
#include "lift/evaluate.hpp"
#include "nvm/tier3_kernels.hpp"
#include "nvm/environment.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier3.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace neura::jit::native {
namespace {

namespace t3 = nvm::tier3;
namespace off = nvm::tier3::offsets;
namespace frame_off = nvm::tier3::frame_offsets;
using x64::Alu;
using x64::Assembler;
using x64::Bit;
using x64::Cond;
using x64::Gpr;
using x64::Imm32;
using x64::Imm8;
using x64::Mem;
using x64::Prec;
using x64::Rm;
using x64::Shift;
using x64::Size;
using x64::Xmm;
using x64::XmmRm;
using x64::S16;
using x64::S32;
using x64::S64;
using x64::S8;
using lift::Opcode;

struct EmitError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// A register of one file read as one of the other: an error of the code
// generator, never a limit of it.
struct WrongFile : EmitError {
    using EmitError::EmitError;
};

constexpr Gpr context = x64::r13;
constexpr Gpr counter = x64::r12;
constexpr Gpr frame = x64::r15;
constexpr Gpr scratch = x64::r11;

constexpr std::uint64_t canonical_nan32 = 0x7FC00000ULL;
constexpr std::uint64_t canonical_nan64 = 0x7FF8000000000000ULL;

std::int32_t displacement(std::uint64_t value) {
    if (value > 0x7FFFFFFFULL) throw EmitError("a displacement out of range");
    return static_cast<std::int32_t>(value);
}

Imm32 imm32(std::uint64_t value) { return Imm32{static_cast<std::int32_t>(static_cast<std::uint32_t>(value))}; }

unsigned float_width(lift::FloatType type) {
    switch (type) {
    case lift::FloatType::Binary16:
    case lift::FloatType::BFloat16: return 16;
    case lift::FloatType::Binary32: return 32;
    default: return 64;
    }
}

// The trampoline: void(Context*, const void* entry). It saves the
// registers C++ expects kept, takes the context, C and the frame, enters the
// code at `entry`, and stores the outcome.
x64::Label trampoline(Assembler& a) {
    const auto label = a.label();
    a.align(16);
    a.bind(label);
    for (const auto r : {x64::rbx, x64::rbp, x64::r12, x64::r13, x64::r14, x64::r15}) a.push(r);
    a.alu(Alu::sub, S64, x64::rsp, Imm32{8});
    a.mov(S64, context, x64::rdi);
    a.mov(S64, Mem::at(context, off::object_limit), Imm32{0});
    a.mov(S64, counter, Mem::at(context, off::C));
    a.mov(S64, frame, Mem::at(context, off::slots));
    a.mov(S64, scratch, Mem::at(context, off::program));
    a.mov(S64, Mem::at(context, off::native_base), x64::rsp);
    a.call(Rm(x64::rsi));
    a.mov(S32, Mem::at(context, off::outcome), x64::rcx);
    a.alu(Alu::add, S64, x64::rsp, Imm32{8});
    for (const auto r : {x64::r15, x64::r14, x64::r13, x64::r12, x64::rbp, x64::rbx}) a.pop(r);
    a.ret();
    return label;
}

// Include incoming phi edges and reads by deoptimization stubs.
std::vector<unsigned> use_counts(const mir::Function& fn) {
    std::vector<unsigned> uses(fn.vreg_count);
    for (const auto& b : fn.blocks) {
        for (const auto& phi : b.phis) for (const auto& v : phi.inputs) ++uses[v.id];
        for (const auto& i : b.insts) {
            for (const auto& u : i.uses) ++uses[u.vreg.id];
            for (const auto& u : i.state_uses) ++uses[u.vreg.id];
        }
    }
    return uses;
}

// Write a straight-line constructor's initialization bits with the header.
// Fresh data words are zero, so the first zero stores can go away too.
// Later field stores can use the new entry directly as a second result of
// the allocation. Both the pool and the helper publish a live handle.
// Do this before register allocation. Keep every CounterAdd, and reject a
// check, branch, alias, merge or helper anywhere in the run. An allocation
// in an inlined frame is eligible too: its slow path ends the activation
// at the allocation's resume block, before the original field stores.
void fold_initial_fields(const t3::Function& f, Lowered& l) {
#ifdef NEURA_TEST_FRAME_HOOKS
    return;
#endif
    if (!t3::inline_overwrites(f.variant) || f.check_heap || std::getenv("NEURA_TIER3_COUNTS")) return;
    if (std::none_of(l.steps.begin(), l.steps.end(), [](const auto& s) { return s.kind == Kind::AllocObject; })) return;
    auto& fn = l.function;
    const auto uses = use_counts(fn);
    std::vector<bool> zero(fn.vreg_count);
    for (const auto& b : fn.blocks) {
        for (const auto& i : b.insts) {
            const auto& s = l.steps[i.opcode];
            if (s.kind == Kind::Const && s.imm == 0 && i.defs.size() == 1)
                zero[i.defs[0].vreg.id] = true;
        }
    }
    std::vector<bool> omit(l.steps.size());
    for (std::size_t b = 0; b < fn.blocks.size(); ++b) {
        auto& block = fn.blocks[b];
        for (std::size_t n = 0; n < block.insts.size(); ++n) {
            auto& alloc = block.insts[n];
            auto& made = l.steps[alloc.opcode];
            if (made.kind != Kind::AllocObject || made.imm == 0 || made.imm > 31 || made.arguments != 0 ||
                alloc.defs.size() != 1) continue;
            const auto handle = alloc.defs[0].vreg.id;
            std::uint32_t ptr = t3::none, lookup_op = t3::none, mask = 0;
            std::vector<std::uint32_t> folded_stores;
            mir::Operand pointer;
            std::uint32_t written = 0, zeros = 0;
            std::size_t at = b, j = n + 1;
            for (unsigned k = 0; k < 96; ++k) {
                const auto& here = fn.blocks[at];
                if (j == here.insts.size()) {
                    if (here.succs.size() != 1 || here.succs.front() <= at) break;
                    at = here.succs.front();
                    if (fn.blocks[at].preds.size() != 1 || !fn.blocks[at].phis.empty()) break;
                    j = 0;
                    continue;
                }
                const auto& i = here.insts[j++];
                const auto& s = l.steps[i.opcode];
                if (s.kind == Kind::CounterAdd || s.kind == Kind::Const) continue;
                if (ptr == t3::none && s.kind == Kind::Lookup && i.uses.size() == 1 &&
                    i.uses[0].vreg.id == handle && i.defs.size() == 1) {
                    ptr = i.defs[0].vreg.id;
                    lookup_op = i.opcode;
                    pointer = i.defs[0];
                } else if (ptr != t3::none && s.kind == Kind::StoreField && i.uses.size() == 2 &&
                           i.uses[0].vreg.id == ptr && s.imm < made.imm &&
                           s.index == nvm::Heap::initialized_words(made.imm)) {
                    const auto bit = 1U << s.imm;
                    mask |= bit;
                    // A zero after a nonzero write still has to clear it.
                    if ((written & bit) == 0 && zero[i.uses[1].vreg.id]) {
                        folded_stores.push_back(i.opcode);
                        zeros |= bit;
                    } else {
                        written |= bit;
                        l.steps[i.opcode].initialized = true;
                    }
                } else break;
            }
            if (mask) {
                if (std::getenv("NEURA_TIER_DUMP")) {
                    if (zeros) std::fprintf(stderr, "zero constructor f%u mask %u\n", f.function, zeros);
                    if (mask != zeros) std::fprintf(stderr, "constructor bits f%u mask %u\n", f.function, mask);
                }
                made.b_value = mask;
                for (const auto op : folded_stores) omit[op] = true;
                omit[lookup_op] = true;
                if (folded_stores.size() != uses[ptr]) alloc.defs.push_back(pointer);
            }
        }
    }
    for (auto& b : fn.blocks) std::erase_if(b.insts, [&](const auto& i) { return omit[i.opcode]; });
}

// Only for the second entry selected by can_probe(). A failed check
// unwinds to the original call, so this copy never writes a frame back
// or reads a recovery operand. A successful call neither writes the heap
// nor collects. The same handle therefore still names the checked entry.
// Keep the normal program and its recovery states intact.
bool reuse_probe_lookups(Lowered& unit) {
    auto& fn = unit.function;
    std::vector<std::uint32_t> alias(fn.vreg_count, t3::none);
    std::map<std::tuple<Kind, std::uint64_t, bool, std::uint32_t>, std::uint32_t> seen;
    bool reused = false;
    for (std::size_t b = 0; b < fn.blocks.size(); ++b) {
        auto& block = fn.blocks[b];
        // Follow just the straight path through consecutive blocks.
        if (!b || block.preds.size() != 1 || block.preds.front() != b - 1) seen.clear();
        std::erase_if(block.insts, [&](const mir::Inst& inst) {
            const auto& step = unit.steps[inst.opcode];
            if (step.kind == Kind::WriteBack) return true;
            if (step.kind != Kind::Lookup && step.kind != Kind::CheckKind && step.kind != Kind::CheckInit)
                return false;
            const auto v = inst.uses.front().vreg.id;
            const auto input = alias[v] == t3::none ? v : alias[v];
            const auto result = step.kind == Kind::Lookup ? inst.defs.front().vreg.id : t3::none;
            const auto key = std::tuple{step.kind, step.imm, step.checked, input};
            const auto [it, inserted] = seen.try_emplace(key, result);
            if (inserted) return false;
            if (result != t3::none) alias[result] = it->second;
            reused = true;
            return true;
        });
    }
    if (!reused) return false;
    const auto rename = [&](mir::VReg& v) {
        if (alias[v.id] != t3::none) v.id = alias[v.id];
    };
    for (auto& block : fn.blocks) {
        for (auto& phi : block.phis) for (auto& v : phi.inputs) rename(v);
        for (auto& inst : block.insts) {
            inst.state_uses.clear();
            for (auto& use : inst.uses) rename(use.vreg);
        }
    }
    return true;
}

void verify_allocation(std::uint32_t function, const mir::Function& fn, const mir::Allocation& allocation) {
    const auto problems = mir::check(fn, allocation);
    if (problems.empty()) return;
    std::fprintf(stderr, "tier 3: the register allocation of function %u is invalid: %s\n",
                 function, problems.front().c_str());
    for (std::size_t i = 1; i < problems.size(); ++i) std::fprintf(stderr, "  %s\n", problems[i].c_str());
    std::abort();
}

// The code of one unit of a function (entry_units).
class Emitter {
public:
    Emitter(const t3::Function& f, const Lowered& lowered, const mir::Allocation& allocation, Assembler& assembler)
        : f_(f), l_(lowered), alloc_(allocation), a_(assembler) {}

    // Emits the unit's code; returns the label of each of its entries, in
    // Lowered::entry_blocks order.
    std::vector<x64::Label> run(bool initial, bool verify, bool probe = false) {
        probe_ = probe;
        if (initial && !probe && can_probe()) {
            std::optional<Lowered> unit;
            if (probe_fields_ || std::ranges::any_of(l_.steps, [](const auto& s) { return s.kind == Kind::Lookup; }))
                unit.emplace(l_);
            mir::Allocation allocation;
            bool reuse = unit && (probe_fields_ ? prepare_build(*unit) : reuse_probe_lookups(*unit));
            if (reuse) {
                try {
                    allocation = mir::allocate(unit->function);
                    if (verify) verify_allocation(f_.function, unit->function, allocation);
                    reuse = probe_fits(allocation);
                } catch (const mir::AllocationError&) {
                    // Keeping the entry across a call can need another spill.
                    reuse = false;
                }
            }
            // The private allocation path must never use the original
            // lookups: its handles are not in the table until it returns.
            if (!probe_fields_ || reuse) {
                if (std::getenv("NEURA_TIER_DUMP")) {
                    std::fprintf(stderr, "%s recursion f%u\n", probe_fields_ ? "allocating" : "read-only", f_.function);
                    if (reuse && !probe_fields_) std::fprintf(stderr, "read-only reuse f%u\n", f_.function);
                }
                Emitter other(f_, reuse ? *unit : l_, reuse ? allocation : alloc_, a_);
                other.probe_fields_ = probe_fields_;
                register_argument_ = other.register_argument_ = other.can_pass_in_scratch();
                if (register_argument_ && std::getenv("NEURA_TIER_DUMP"))
                    std::fprintf(stderr, "recursive register argument f%u\n", f_.function);
                probe_entry_ = other.run(true, verify, true).front();
                probe_bytes_ = other.frame_bytes();
            }
        }
        if (initial) own_entry_ = true;
        const auto& blocks = l_.function.blocks;
        const auto argument_bytes = std::uint64_t{8} * l_.argument_words;
        spill_base_ = static_cast<std::uint32_t>(argument_bytes);
        saved_program_ = spill_base_ + 8 * alloc_.stack_slots;
        std::uint64_t need = std::uint64_t{saved_program_} + 8;
#if defined(__linux__) && defined(__x86_64__) && !defined(NEURA_TEST_FRAME_HOOKS)
        // (The table adds steps to C without the polls among them.)
        if (t3::inline_overwrites(f_.variant) && !t3::task_variant(f_.variant) && !f_.inline_kernels &&
            need + 48 <= max_frame_bytes) {
            for (std::uint32_t h = 1; h < blocks.size() && !memo_; ++h) memo_ = recurrence(h);
            if (memo_) {
                need += 32;
                if (std::getenv("NEURA_TIER_DUMP")) {
                    std::fprintf(stderr, "scalar suffix table f%u head %u step %u\n", f_.function, memo_->head, memo_->cost);
                }
            }
        }
#endif
        if (probe_) need += 8 * f_.slot_count;
        if (need % 16 != 8) need += 8;
        if (std::ranges::any_of(l_.steps, [](const auto& s) { return s.kind == Kind::Call; })) {
            need = std::max(need, t3::activation_bytes - 8);
        }
        if (need + 8 > max_frame_bytes) throw EmitError("a stack frame over 2 KiB");
        frame_bytes_ = static_cast<std::uint32_t>(need);

        for (std::size_t b = 0; b < blocks.size(); ++b) block_labels_.push_back(a_.label());
        ret_outcome_ = a_.label();
        if (probe_) {
            probe_entry_ = block_labels_.at(l_.entry_blocks.front());
            failed_probe_ = a_.label();
        }
        exception_exit_ = a_.label();
        trapped_exit_ = a_.label();
        left_exit_ = a_.label();
        std::vector<bool> entry(blocks.size(), false);
        for (const auto b : l_.entry_blocks) entry[b] = true;
        find_empty(entry);
        const auto pending_in = pending_counts(entry);
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            // A forward edge is skipped when no step has to be added on it.
            if (empty_[b] && !flushes_[blocks[b].preds[0]] && pending_in[b] != 0) empty_[b] = false;
        }
        // Before the labels: a loop that keeps a bound needs the block in
        // front of it.
        find_append_runs(entry);
        find_append_loops();
        next_block_.assign(blocks.size(), 0);
        place_.assign(blocks.size(), 0);
        auto next = static_cast<std::uint32_t>(blocks.size());
        for (auto i = l_.code_order.size(); i-- > 0;) {
            const auto b = l_.code_order[i];
            next_block_[b] = next;
            place_[b] = static_cast<std::uint32_t>(i);
            if (empty_[b]) block_labels_[b] = block_labels_[blocks[b].succs[0]];
            else next = b;
        }

        for (const auto b : l_.code_order) {
            const auto& block = blocks[b];
            const auto& allocated = alloc_.blocks[b];
            if (empty_[b]) continue;
            if (l_.loop_head[b]) a_.align(16);
            a_.bind(block_labels_[b]);
            if (entry[b]) {
                prologue();
                if (memo_) memo_start();
            }
            if (memo_ && b == memo_->head) memo_head(*memo_);
            if (memo_ && b == memo_->exit) memo_exit(*memo_);
            pending_ = pending_in[b];
#if defined(__linux__) && defined(__x86_64__) && !defined(NEURA_TEST_FRAME_HOOKS)
            if (pending_ == 0 && !probe_ && !memo_ && t3::inline_overwrites(f_.variant) &&
                !t3::task_variant(f_.variant)) grouped_loop(b);
#endif
            // The moves of an edge from a block with several successors.
            if (block.preds.size() == 1 && blocks[block.preds[0]].succs.size() > 1) {
                const auto p = block.preds[0];
                const auto& succs = blocks[p].succs;
                const auto k = static_cast<std::size_t>(std::find(succs.begin(), succs.end(), b) - succs.begin());
                for (const auto& move : alloc_.blocks[p].edges.at(k)) emit_move(move);
            }
            for (std::size_t j = 0; j < block.insts.size(); ++j) {
                block_ = b;
                const auto& ia = allocated.insts[j];
                if (flushes_[b] && j + 1 == block.insts.size()) materialize();
                for (const auto& move : ia.before) emit_move(move);
                next_ = j + 1 < block.insts.size() ? &l_.steps[block.insts[j + 1].opcode] : nullptr;
                if (next_ && next_->kind == Kind::Lift && !(flushes_[b] && j + 2 == block.insts.size()) &&
                    emit_element_arithmetic(block.insts[j], ia, block.insts[j + 1], allocated.insts[j + 1])) {
                    ++j;
                } else {
                    emit(block.insts[j], ia);
                }
                for (const auto& move : allocated.insts[j].after) emit_move(move);
            }
            if (block.succs.size() == 1) {
                if (blocks[block.succs[0]].preds.size() > 1) materialize();
                for (const auto& move : allocated.edges.at(0)) emit_move(move);
                if (!append_preheaders_.empty() && append_preheaders_[b]) {
                    discard_object_limit();
                    a_.mov(S64, append_end(), Imm32{0});
                }
                if (memo_ && b == memo_->pre) {
                    a_.mov(S64, book(2), memo_->key);
                    a_.mov(S64, book(3), memo_->tally);
                }
                if (const auto tail = scalar_tails_.find(b); tail != scalar_tails_.end()) a_.jmp(tail->second);
                else if (landing(block.succs[0]) != next_block_[b]) a_.jmp(block_labels_[block.succs[0]]);
            }
        }

        // Cold code.
        for (std::size_t i = 0; i < cold_.size(); ++i) {
            // Cold code can have cold code of its own (append_run_copy).
            const auto part = std::move(cold_[i]);
            part();
        }
        cold_emitted_ = true;
        if (have_decoder_) stub_decoder();
        if (have_renewal_) room_renewal();
        for (const auto& [key, label] : tails_) {
            a_.bind(label);
            sync_frames();
            store_program(scratch);
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rsi, imm32(key.first));
            a_.mov(S32, x64::rdx, imm32(key.second));
            a_.call(Mem::at(context, off::deoptimize));
            a_.mov(S64, frame, Mem::at(context, off::slots));
            a_.mov(S32, x64::rcx, imm32(static_cast<std::uint32_t>(t3::Outcome::Deopt)));
            a_.jmp(ret_outcome_);
        }
        const auto ending = [&](Label label, t3::Outcome outcome) {
            a_.bind(label);
            a_.mov(S32, x64::rcx, imm32(static_cast<std::uint32_t>(outcome)));
            a_.jmp(ret_outcome_);
        };
        ending(exception_exit_, t3::Outcome::Exception);
        ending(trapped_exit_, t3::Outcome::Trapped);
        ending(left_exit_, t3::Outcome::Leave);
        if (probe_) {
            a_.bind(failed_probe_);
            // Return a nonzero status and ZF clear. The recursive caller
            // can branch on the flag, the original caller tests the word.
            a_.alu(Alu::or_, S32, x64::rcx, Imm32{1});
        }
        a_.bind(ret_outcome_);
        if (probe_) a_.lea(S64, x64::rsp, Mem::at(x64::rsp, displacement(frame_bytes_)));
        else a_.alu(Alu::add, S64, x64::rsp, Imm32{static_cast<std::int32_t>(frame_bytes_)});
        a_.ret();
        // Constant data the code reads (the tables of type tests).
        for (std::size_t i = 0; i < data_.size(); ++i) data_[i]();

        // The constant pool: 16 bytes each (the packed forms read 16).
        if (!pool_.empty()) {
            a_.align(16);
            for (const auto& [bits, label] : pool_) {
                a_.bind(label);
                a_.data64(bits.first);
                a_.data64(bits.second);
            }
        }

        std::vector<x64::Label> entries;
        for (const auto b : l_.entry_blocks) entries.push_back(block_labels_[b]);
        return entries;
    }

    std::uint32_t frame_bytes() const { return std::max(frame_bytes_, probe_bytes_); }
    std::uint32_t append_runs() const { return static_cast<std::uint32_t>(runs_.size()); }
    std::uint32_t packed_append_runs() const {
        return static_cast<std::uint32_t>(std::ranges::count(runs_, true, &AppendRun::packed));
    }
    std::uint32_t back_branches() const { return back_branches_; }

private:
    using Label = x64::Label;

    const t3::Function& f_;
    const Lowered& l_;
    const mir::Allocation& alloc_;
    Assembler& a_;
#ifdef NEURA_TEST_FRAME_HOOKS
    const std::optional<std::uint64_t> frame_replay_seed_ = t3::frame_replay_seed();
#endif
    std::vector<Label> block_labels_;
    std::uint32_t spill_base_ = 0;
    std::uint32_t saved_program_ = 0;
    std::uint32_t frame_bytes_ = 0;
    std::uint32_t probe_bytes_ = 0;
    std::uint32_t block_ = 0;
    // The step after the one being emitted, in the same block.
    const Step* next_ = nullptr;
    std::vector<unsigned> element_uses_;
    // Block steps counted but not yet added to r12 (design 4.1: one add per
    // straight-line run): C is r12 + pending_.
    std::uint64_t pending_ = 0;
    Label ret_outcome_, exception_exit_, trapped_exit_, left_exit_;
    std::vector<std::function<void()>> cold_;
    // Appends to one list with nothing but pure ops between them, in a line of
    // blocks: `members[k]` is the k-th append's place, a block and a position.
    struct AppendRun {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> members;
        Label copy;
        Label join;
        bool packed = false;
    };

    std::vector<AppendRun> runs_;
    // The run and the place in it of an append, by its opcode.
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> run_of_;
    // How to emit each byte extraction after a packed run's room check.
    enum class PackedByte { Omit, Word, Reverse32, Reverse64 };
    std::map<std::uint32_t, PackedByte> packed_bytes_;
    // The uses of each value (use_counts), once something asks.
    std::vector<unsigned> uses_;
    // The appends are emitted one by one (append_run_copy).
    bool in_copy_ = false;
    bool cold_emitted_ = false;
    // Calls between machine code with native frames (t3::Context::native_frame).
    bool own_entry_ = false;
    const bool native_frames_ = t3::fast_calls(f_.variant) && (t3::native_frames_enabled() ||
        (t3::inline_overwrites(f_.variant) && f_.call_frames.contains(f_.function)));
    // The target of an unchecked operation's failure branch (cold: ud2).
    Label unreachable_;
    bool have_unreachable_ = false;

    // A failure the passes proved impossible: an unchecked operation
    // reaches it only if a proof is wrong, and then stops the process.
    Label unreachable() {
        if (!have_unreachable_) {
            unreachable_ = a_.label();
            have_unreachable_ = true;
            const auto label = unreachable_;
            cold_.push_back([this, label] {
                a_.bind(label);
                a_.ud2();
            });
        }
        return unreachable_;
    }
    std::map<std::pair<std::uint32_t, std::uint32_t>, Label> tails_;
    std::map<std::vector<std::uint64_t>, Label> stubs_;
    // The constant pool, by the two halves of an entry; a scalar's high one is 0.
    std::map<std::pair<std::uint64_t, std::uint64_t>, Label> pool_;

    Mem constant(std::uint64_t low, std::uint64_t high = 0) {
        const std::pair bits{low, high};
        auto found = pool_.find(bits);
        if (found == pool_.end()) found = pool_.emplace(bits, a_.label()).first;
        return Mem::rip_relative(found->second);
    }

    // A second machine entry for self recursion. It can read the heap
    // or build objects in unused blocks, never modify an existing object.
    // A failed check unwinds to the original call site. Only the counters
    // need restoring there.
    bool probe_ = false;
    bool register_argument_ = false;
    std::uint32_t probe_fields_ = 0; // zero for a read-only probe
    // Live across every call of an allocating probe. These three are
    // removed from its register pool in prepare_build().
    static constexpr Gpr build_last = x64::r14, build_next = x64::rbp, build_limit = x64::rbx;
    Label probe_entry_, failed_probe_;
    bool probe_fits(const mir::Allocation& allocation) const {
        return std::uint64_t{8} * (l_.argument_words + allocation.stack_slots + f_.slot_count) + 32 <= max_frame_bytes;
    }

    bool can_probe() {
#ifdef NEURA_TEST_FRAME_HOOKS
        return false;
#endif
        // (A probe pushes no frame, whose cells a task's peak must hold.)
        if (!t3::inline_overwrites(f_.variant) || t3::task_variant(f_.variant) || f_.uses_float || f_.enters_region ||
            f_.inline_kernels ||
            f_.check_heap || count_operations_ || f_.slot_count > 32 || f_.parameter_count > 8 ||
            l_.steps.size() > 256 || !f_.call_widths.contains(f_.function) ||
            f_.call_widths.at(f_.function).size() != f_.parameter_count || !probe_fits(alloc_))
            return false;
        for (const auto c : l_.function.classes) if (c != mir::RegClass::Gpr) return false;
        for (bool loop : l_.loop_head) if (loop) return false;
        bool recursive = false, reads = false, stores = false, locals = false;
        std::uint32_t fields = 0;
        for (const auto& s : l_.steps) {
            switch (s.kind) {
            case Kind::EntryLoad:
                if (s.index >= f_.parameter_count) locals = true;
                break;
            case Kind::AllocObject:
                // One size class, one page, one charge per object.
                if (!s.imm || s.imm > 3 || (fields && fields != s.imm) || s.arguments) return false;
                fields = static_cast<std::uint32_t>(s.imm);
                break;
            case Kind::StoreField: stores = true; break;
            case Kind::Call:
                if (s.imm != f_.function || f_.insts[s.inst].count != f_.parameter_count) return false;
                recursive = true;
                break;
            case Kind::Return: if (s.index != 0) return false; break;
            case Kind::Lift:
            case Kind::CompareBranch:
            case Kind::GuardCompare:
                if (lift_shape(f_.insts[s.inst].lifted, s).evaluate) return false;
                break;
            case Kind::Const: case Kind::CounterAdd: case Kind::Mask: case Kind::Budget:
            case Kind::Guard: case Kind::WriteBack: case Kind::Deopt: case Kind::Branch:
            case Kind::Lookup: case Kind::CheckNotNil: break;
            case Kind::CheckKind: case Kind::CheckInit:
            case Kind::LoadField: case Kind::LoadLength: case Kind::LoadTag: case Kind::CheckIndex:
                reads = true;
                break;
            default: return false;
            }
        }
        if (!recursive) return false;
        if (!fields) return !stores && !locals;
        // Use an integer depth argument to skip large subtrees. The
        // estimate is only for profitability. Each allocation is guarded.
        if (reads || f_.parameter_count != 1 || f_.slot_types.empty() || f_.slot_types[0].type != t3::Type::Int)
            return false;
        probe_fields_ = fields;
        return true;
    }

    // Every write must name an object we have just made. The probe calls
    // no helper and has no safepoint. Its private raw pointers live through
    // nested calls. Give all lookups of such a handle the second result of
    // the allocation instead of installing an entry in the handle table.
    bool prepare_build(Lowered& unit) const {
        auto& fn = unit.function;
        fn.allocatable_gpr &= ~((1ULL << build_last.n) | (1ULL << build_next.n) | (1ULL << build_limit.n));
        // Allocation operands describe the helper's recovery state.
        // The private path uses neither the helper nor these operands.
        std::vector<mir::Inst*> objects(fn.vreg_count);
        std::vector<std::uint32_t> pointer(fn.vreg_count, t3::none);
        for (auto& b : fn.blocks) for (auto& i : b.insts) {
            const auto& s = unit.steps[i.opcode];
            if (s.kind != Kind::AllocObject) continue;
            if (i.defs.empty() || i.defs.size() > 2) return false;
            objects[i.defs.front().vreg.id] = &i;
            if (i.defs.size() == 2) {
                const auto p = i.defs.back().vreg.id;
                pointer[p] = p;
            }
            i.uses.clear();
            i.temps_gpr = 0;
        }
        // Require an exact SSA definition, even for the receiver of a
        // store after another recursive call. A parameter or phi may
        // name an object outside this range.
        for (auto& b : fn.blocks) for (auto& i : b.insts) {
            if (unit.steps[i.opcode].kind != Kind::Lookup) continue;
            auto* a = objects[i.uses.front().vreg.id];
            if (!a) return false;
            if (a->defs.size() == 1) a->defs.push_back(i.defs.front());
            pointer[i.defs.front().vreg.id] = a->defs.back().vreg.id;
        }
        const auto rename = [&](mir::VReg& v) {
            if (pointer[v.id] != t3::none) v.id = pointer[v.id];
        };
        for (auto& b : fn.blocks) {
            std::erase_if(b.insts, [&](const auto& i) {
                const auto k = unit.steps[i.opcode].kind;
                return k == Kind::Lookup || k == Kind::WriteBack;
            });
            for (auto& phi : b.phis) for (auto& in : phi.inputs) rename(in);
            for (auto& i : b.insts) {
                const auto& s = unit.steps[i.opcode];
                if (s.kind == Kind::StoreField && (pointer[i.uses.front().vreg.id] == t3::none ||
                    s.imm >= probe_fields_ || s.index != H::initialized_words(probe_fields_))) return false;
                i.state_uses.clear();
                for (auto& u : i.uses) rename(u.vreg);
            }
        }
        return true;
    }

    // The probe prologue leaves scratch intact. Before the single load
    // of the argument, allow only zeroing fresh locals with no moves.
    // Any later load would need the caller's stack copy as usual.
    bool can_pass_in_scratch() const {
        if (f_.parameter_count != 1) return false;
        const auto entry = l_.entry_blocks.front();
        const auto& block = l_.function.blocks[entry];
        if (!block.preds.empty()) return false;
        for (std::size_t i = 0; i < block.insts.size(); ++i) {
            const auto& step = l_.steps[block.insts[i].opcode];
            const auto& ia = alloc_.blocks[entry].insts[i];
            if (step.kind != Kind::EntryLoad || !ia.before.empty()) return false;
            if (step.index == 0) {
                return std::ranges::count_if(l_.steps, [](const auto& s) {
                    return s.kind == Kind::EntryLoad && s.index == 0;
                }) == 1;
            }
            if (!ia.after.empty()) return false;
        }
        return false;
    }

    void argument_widths(Label fail) {
        const auto& widths = f_.call_widths.at(f_.function);
        for (std::uint32_t i = 0; i < widths.size(); ++i) {
            if (widths[i] >= 64) continue;
            a_.mov(S64, scratch, Mem::at(x64::rsp, displacement(8ULL * i)));
            a_.shift(Shift::shr, S64, scratch, Imm8{widths[i]});
            a_.jcc(Cond::ne, fail);
        }
    }

    // The root of a probe starts at an ordinary self call with its arguments
    // in the stack array. R15 holds the lowest permitted stack pointer.
    // All code below this root is integer-only and calls no helpers.
    void enter_probe(const Step& step, Label fallback, Label done) {
        a_.alu(Alu::cmp, S8, Mem::at(context, offsetof(t3::Context, probe_failed)), Imm32{0});
        a_.jcc(Cond::ne, fallback);
        argument_widths(fallback);
        if (probe_fields_) begin_build(fallback);
        a_.mov(S64, x64::rdx, Mem::at(context, off::callee_cells));
        a_.lea(S64, scratch, Mem::rip_relative(block_labels_.at(l_.entry_blocks.front())));
        a_.alu(Alu::cmp, S64, scratch, Mem::at(x64::rdx, displacement(
            step.imm * t3::cell_offsets::size + t3::cell_offsets::entry)));
        a_.jcc(Cond::ne, fallback);
        // What the machine stack holds above the chain's floor, in frames of
        // the probe rounded up to a power of two, and what the frame limit
        // leaves (t3::Context::call_floor).
        a_.mov(S64, x64::rax, x64::rsp);
        a_.alu(Alu::sub, S64, x64::rax, Mem::at(context, off::stack_floor));
        a_.jcc(Cond::be, fallback);
        a_.shift(Shift::shr, S64, x64::rax, Imm8{static_cast<std::uint8_t>(std::bit_width(probe_bytes_ + 7))});
        a_.jcc(Cond::e, fallback);
        a_.mov(S64, x64::rdx, x64::rsp);
        a_.alu(Alu::sub, S64, x64::rdx, Mem::at(context, off::call_floor));
        a_.jcc(Cond::be, fallback);
        a_.shift(Shift::shr, S64, x64::rdx, Imm8{std::countr_zero(t3::activation_bytes)});
        a_.jcc(Cond::e, fallback);
        a_.alu(Alu::cmp, S64, x64::rax, x64::rdx);
        a_.cmov(Cond::a, S64, x64::rax, x64::rdx);
        // Every self call consumes exactly the same stack space, including
        // the return address. The count above is at most what the stack holds.
        a_.imul(S64, x64::rax, x64::rax, imm32(probe_bytes_ + 8));
        a_.mov(S64, x64::rdx, x64::rsp);
        a_.alu(Alu::sub, S64, x64::rdx, x64::rax);
        a_.jcc(Cond::b, fallback);
        a_.movq(x64::xmm10, frame);
        a_.mov(S64, frame, x64::rdx);
        a_.mov(S64, scratch, Mem::at(context, off::cell_entries));
        a_.movq(x64::xmm11, scratch);
        if (register_argument_) a_.mov(S64, scratch, Mem::at(x64::rsp));
        a_.call(probe_entry_);
        a_.movq(frame, x64::xmm10);
        a_.movq(scratch, x64::xmm11);
        a_.test(S32, x64::rcx, x64::rcx);
        const auto success = a_.label();
        a_.jcc(Cond::e, success);
        // Exhausting the current chunk is local to this allocation
        // attempt. The ordinary call may immediately refill it.
        if (!probe_fields_) a_.mov(S8, Mem::at(context, offsetof(t3::Context, probe_failed)), Imm32{1});
        a_.mov(S64, Mem::at(context, off::cell_entries), scratch);
        a_.mov(S64, counter, Mem::at(context, off::C));
        a_.jmp(fallback);
        a_.bind(success);
        if (counting()) {
            a_.mov(S64, x64::rdx, Mem::at(context, off::cell_entries));
            a_.alu(Alu::sub, S64, x64::rdx, scratch);
            a_.alu(Alu::add, S64, Mem::at(context, off::inline_calls), x64::rdx);
            a_.alu(Alu::add, S64, Mem::at(context, off::inline_returns), x64::rdx);
        }
        if (probe_fields_) finish_build();
        // The result is in rax only (native_call says why that is enough).
        a_.jmp(done);
    }

    // ---- locations ----------------------------------------------------------

    static bool in_register(const mir::Location& l) { return l.kind == mir::LocKind::Reg; }
    static Gpr gpr(const mir::Location& l) {
        if (!in_register(l)) throw EmitError("a register operand in memory");
        if (l.file != mir::RegClass::Gpr) throw WrongFile("a vector register read as a general register");
        return Gpr{static_cast<std::uint8_t>(l.index)};
    }
    static Xmm xmm(const mir::Location& l) {
        if (!in_register(l)) throw EmitError("an XMM operand in memory");
        if (l.file != mir::RegClass::Xmm) throw WrongFile("a general register read as a vector register");
        return Xmm{static_cast<std::uint8_t>(l.index)};
    }
    Mem memory(const mir::Location& l) const {
        switch (l.kind) {
        case mir::LocKind::Stack: return Mem::at(x64::rsp, displacement(std::uint64_t{spill_base_} + 8ULL * l.index));
        case mir::LocKind::FrameSlot: return slot(l.index);
        default: throw EmitError("a memory operand in a register");
        }
    }
    Mem slot(std::uint32_t r) const {
        if (probe_) return Mem::at(x64::rsp, displacement(saved_program_ + 8ULL * r));
        return Mem::at(frame, displacement(8ULL * r));
    }
    // A general register or memory location as an r/m operand.
    Rm rm(const mir::Location& l) const {
        if (in_register(l)) return Rm(gpr(l));
        return Rm(memory(l));
    }
    // An XMM register or memory location as an r/m operand.
    XmmRm xmm_rm(const mir::Location& l) const {
        if (in_register(l)) return XmmRm(xmm(l));
        return XmmRm(memory(l));
    }
    // The 8 bytes at a location of either file into `to`.
    void load(Gpr to, const mir::Location& l) {
        if (in_register(l) && l.file == mir::RegClass::Xmm) {
            a_.movq(to, xmm(l));
        } else if (in_register(l)) {
            if (gpr(l) != to) a_.mov(S64, to, gpr(l));
        } else {
            a_.mov(S64, to, memory(l));
        }
    }

    void emit_move(const mir::Move& move) {
        const bool from_reg = in_register(move.from);
        const bool to_reg = in_register(move.to);
        if (move.cls == mir::RegClass::Gpr) {
            if (from_reg && to_reg) {
                if (move.from.index != move.to.index) a_.mov(S64, gpr(move.to), gpr(move.from));
            } else if (from_reg) {
                a_.mov(S64, memory(move.to), gpr(move.from));
            } else if (to_reg) {
                a_.mov(S64, gpr(move.to), memory(move.from));
            } else {
                throw EmitError("a move between two memory locations");
            }
            return;
        }
        if (from_reg && to_reg) {
            if (move.from.index != move.to.index) a_.movaps(xmm(move.to), xmm(move.from));
        } else if (from_reg) {
            a_.movs(Prec::dbl, memory(move.to), xmm(move.from));
            const auto format = move.to.kind == mir::LocKind::FrameSlot && move.vreg < l_.canon_vreg.size()
                                    ? l_.canon_vreg[move.vreg]
                                    : std::uint8_t{0};
            if (format != 0) {
                // A deferred value's home holds no NaN but the canonical one:
                // stored in place with immediates (no register is free in a
                // parallel move).
                const auto skip = a_.label();
                a_.ucomis(format == 32 ? Prec::single : Prec::dbl, xmm(move.from), xmm(move.from));
                a_.jcc(Cond::np, skip);
                const auto bits = format == 32 ? canonical_nan32 : canonical_nan64;
                a_.mov(S32, memory(move.to), imm32(static_cast<std::uint32_t>(bits)));
                a_.mov(S32, Mem::at(frame, displacement(8ULL * move.to.index + 4)), imm32(static_cast<std::uint32_t>(bits >> 32)));
                a_.bind(skip);
            }
        } else if (to_reg) {
            a_.movs(Prec::dbl, xmm(move.to), memory(move.from));
        } else {
            throw EmitError("a move between two memory locations");
        }
    }

    // ---- the counter ----------------------------------------------------------

    // Whether an instruction needs C in r12 itself: a helper that reads it
    // from the context, a native call (the callee counts on from r12), a
    // return (its helper is passed r12), and an ending.
    static bool reads_counter(Kind kind) {
        return kind == Kind::Helper || kind == Kind::Call || kind == Kind::Return || kind == Kind::Leave;
    }

    // The blocks that are nothing but an edge: no instruction and no move.
    // A branch to one goes to its successor (block_labels_), and no code is
    // made for it. The steps its predecessor counted are added at the end of
    // the edge; on a loop's back edge, where that would be the edge's only
    // instruction, the predecessor adds them before its branch (flushes_).
    std::vector<bool> empty_, flushes_;
    // The next block in the layout that has code.
    std::vector<std::uint32_t> next_block_;
    std::vector<std::uint32_t> place_;  // by block: its position in the layout
    std::uint32_t back_branches_ = 0;

    std::uint32_t landing(std::uint32_t b) const { return empty_[b] ? l_.function.blocks[b].succs[0] : b; }

    void find_empty(const std::vector<bool>& entry) {
        const auto& blocks = l_.function.blocks;
        empty_.assign(blocks.size(), false);
        flushes_.assign(blocks.size(), false);
        for (std::uint32_t b = 0; b < blocks.size(); ++b) {
            const auto& block = blocks[b];
            if (entry[b] || l_.loop_head[b] || !block.insts.empty() || block.preds.size() != 1 || block.succs.size() != 1) continue;
            if (block.succs[0] == b || !alloc_.blocks[b].edges.at(0).empty()) continue;
            const auto p = block.preds[0];
            const auto& succs = blocks[p].succs;
            // A block after another of one successor falls through already.
            if (succs.size() < 2 || blocks[block.succs[0]].preds.size() < 2) continue;
            const auto k = static_cast<std::size_t>(std::find(succs.begin(), succs.end(), b) - succs.begin());
            if (!alloc_.blocks[p].edges.at(k).empty()) continue;
            if (memo_ && (b == memo_->pre || b == memo_->exit || block.succs[0] == memo_->exit)) continue;
            empty_[b] = true;
            if (block.succs[0] <= p) flushes_[p] = true;
        }
    }

    // The pending count at each block's start: 0 at an entry and at a block
    // with several predecessors (each adds its own before the jump), else the
    // count its predecessor ends with.
    std::vector<std::uint64_t> pending_counts(const std::vector<bool>& entry) const {
        const auto& blocks = l_.function.blocks;
        std::vector<std::uint64_t> in(blocks.size(), 0), out(blocks.size(), 0);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t b = 0; b < blocks.size(); ++b) {
                const auto& block = blocks[b];
                std::uint64_t start = 0;
                if (!entry[b] && block.preds.size() == 1) start = out[block.preds[0]];
                auto count = start;
                for (const auto& inst : block.insts) {
                    const auto& step = l_.steps[inst.opcode];
                    if (step.kind == Kind::CounterAdd) count += step.imm;
                    else if (reads_counter(step.kind)) count = 0;
                }
                if (block.succs.size() == 1 && blocks[block.succs[0]].preds.size() > 1) count = 0;
                if (flushes_[b]) count = 0;
                if (start != in[b] || count != out[b]) {
                    in[b] = start;
                    out[b] = count;
                    changed = true;
                }
            }
        }
        return in;
    }

    // Keep a single upper bound on the count at which the next append
    // can start. It covers both the pool's remaining live cells and the
    // list's unused capacity. It is local to this activation, just above
    // the saved program, and starts at zero on every entry to the loop.
    std::vector<bool> append_loops_, append_preheaders_;
    Mem append_end() const { return Mem::at(x64::rsp, displacement(saved_program_ + 8)); }

    bool uses_append_end(const mir::Inst& inst) const {
        return !in_copy_ && !append_loops_.empty() && append_loops_[inst.opcode];
    }

    // Allow one append or one whole run, to the same invariant entry,
    // and otherwise just reads, control, arithmetic and scalar field and
    // element writes. None can change list storage, spend the cell allowance
    // or collect. A single append still logs its reference write.
    std::uint32_t append_site(std::uint32_t head, std::uint32_t back) const {
        const auto& blocks = l_.function.blocks;
        auto first = t3::none;
        auto list = t3::none;
        for (auto b = head; b <= back; ++b) {
            const auto& block = blocks[b];
            if (b != head) {
                if (block.preds.empty() || l_.loop_head[b]) return t3::none;
                for (const auto p : block.preds) if (p < head || p >= b) return t3::none;
            }
            for (const auto& inst : block.insts) {
                const auto& step = l_.steps[inst.opcode];
                switch (step.kind) {
                case Kind::CounterAdd: case Kind::Budget: case Kind::Const: case Kind::RunConst:
                case Kind::EntryLoad: case Kind::EntryFlag: case Kind::Lift: case Kind::Guard:
                case Kind::CompareBranch: case Kind::Branch: case Kind::Dispatch: case Kind::Lookup:
                case Kind::CheckKind: case Kind::CheckInit: case Kind::CheckIndex: case Kind::CheckNotNil:
                case Kind::LoadLength: case Kind::LoadElement: case Kind::LoadData: case Kind::LoadField:
                case Kind::LoadVersion: case Kind::LoadTag: case Kind::Mask: case Kind::Gather:
                case Kind::GuardCompare: case Kind::SwitchCheck: case Kind::Switch: case Kind::Select:
                case Kind::LoadStorage: case Kind::LoadGlobal: case Kind::CheckGlobalInit: case Kind::TestKind:
                case Kind::Convert: case Kind::Sqrt: case Kind::Abs: case Kind::RotateRight: case Kind::AndNot:
                case Kind::TextEqual: break;
                case Kind::StoreField: case Kind::StoreElement:
                    if (step.ref_write) return t3::none;
                    break;
                case Kind::Append: {
                    auto start = inst.opcode;
                    if (const auto run = run_of_.find(start); run != run_of_.end()) {
                        const auto& members = runs_[run->second.first].members;
                        const auto [opening, at] = members.front();
                        if (opening < head || members.back().first > back) return t3::none;
                        start = blocks[opening].insts[at].opcode;
                    } else if (step.words != 0 || step.checked) {
                        return t3::none;
                    }
                    if (first != t3::none && first != start) return t3::none;
                    first = start;
                    list = inst.uses[0].vreg.id;
                    break;
                }
                default: return t3::none;
                }
            }
        }
        if (first == t3::none) return first;
        for (auto b = head; b <= back; ++b) {
            for (const auto& phi : blocks[b].phis) if (phi.def.id == list) return t3::none;
            for (const auto& inst : blocks[b].insts) {
                for (const auto& def : inst.defs) if (def.vreg.id == list) return t3::none;
            }
        }
        return first;
    }

    void find_append_loops() {
        if (probe_ || memo_ || t3::task_variant(f_.variant) || frame_bytes_ + 24 > max_frame_bytes) return;
        const auto& blocks = l_.function.blocks;
        for (std::uint32_t h = 1; h < blocks.size(); ++h) {
            const auto& preds = blocks[h].preds;
            if (!l_.loop_head[h] || preds.size() < 2) continue;
            const auto pre = std::ranges::min(preds);
            const auto back = std::ranges::max(preds);
            if (back <= h || back - h > 64 || std::ranges::count_if(preds, [h](auto p) { return p < h; }) != 1 ||
                blocks[pre].succs.size() != 1) continue;
            const auto first = append_site(h, back);
            if (first == t3::none) continue;
            if (append_loops_.empty()) {
                append_loops_.assign(l_.steps.size(), false);
                append_preheaders_.assign(blocks.size(), false);
                if (frame_bytes_ < saved_program_ + 16) frame_bytes_ += 16;
            }
            append_loops_[first] = append_preheaders_[pre] = true;
            // The bound starts there, also when nothing else does.
            empty_[pre] = false;
            if (std::getenv("NEURA_TIER_DUMP"))
                std::fprintf(stderr, "append room f%u head %u back %u\n", f_.function, h, back);
        }
    }

    // On a miss, reset the bound before anything can take the slow path.
    // A full list can grow here for a single append. A run without room
    // for every member must still grow or collect at the original append.
    void loop_append_room(Gpr e, Gpr live, Gpr storage, Gpr count, Label slow, std::uint64_t width, std::size_t total) {
        namespace o3 = nvm::tier3::offsets;
        const auto refresh = a_.label();
        const auto store = a_.label();
        a_.mov(S64, count, Mem::at(e, static_cast<std::int32_t>(H::count_offset())));
        a_.alu(Alu::cmp, S64, count, append_end());
        a_.jcc(Cond::ae, refresh);
        a_.bind(store);
        cold_.push_back([=, this] {
            const auto grow = a_.label();
            a_.bind(refresh);
            a_.mov(S64, append_end(), Imm32{0});
            a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
            a_.jcc(Cond::e, slow);
            a_.test(S8, Mem::at(e, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
            a_.jcc(Cond::ne, slow);
            if (total != 1) {
                a_.alu(Alu::cmp, S8, Mem::at(e, static_cast<std::int32_t>(H::storage_width_offset())), imm32(width));
                a_.jcc(Cond::ne, slow);
            }
            a_.mov(S64, live, Mem::at(context, o3::next_collection));
            a_.mov(S64, live, Mem::at(live));
            a_.mov(S64, storage, Mem::at(context, o3::live_cells));
            a_.alu(Alu::sub, S64, live, Mem::at(storage));
            a_.jcc(Cond::be, slow);
            a_.mov(S64, scratch, Mem::at(e, static_cast<std::int32_t>(H::list_capacity_offset())));
            a_.alu(Alu::sub, S64, scratch, count);
            a_.jcc(Cond::be, total == 1 ? grow : slow);
            a_.alu(Alu::cmp, S64, live, scratch);
            a_.cmov(Cond::a, S64, live, scratch);
            // count < end iff at least total cells and elements fit.
            // Taking the minimum before adding count bounds end by capacity.
            if (total > 1) {
                a_.alu(Alu::sub, S64, live, imm32(total - 1));
                a_.jcc(Cond::be, slow);
            }
            a_.alu(Alu::add, S64, live, count);
            a_.mov(S64, append_end(), live);
            a_.jmp(store);
            a_.bind(grow);
            if (total != 1) return;
            // The first buffer, when a block is at hand. Either way `count` has
            // been written over.
            const auto grown = a_.label();
            first_list_buffer(e, count, storage, width, grown);
            grow_entry(e, grown, exception_exit_);
            a_.bind(grown);
            a_.mov(S64, count, Mem::at(e, displacement(H::count_offset())));
            a_.jmp(refresh);
        });
    }

    void charge_appended(std::uint64_t cells, Gpr live) {
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::live_cells));
        if (!f_.check_peak) {
            a_.alu(Alu::add, S64, Mem::at(scratch), imm32(cells));
        } else {
            a_.mov(S64, live, Mem::at(scratch));
            count_cells(cells, live);
        }
    }


    // Recognize the low four or eight bytes of one word in either byte order.
    // The first extraction precedes the room check and the slow copy uses it.
    // For the others, only replace an extraction whose result belongs solely
    // to its append, including all recovery and phi uses. The last one's
    // operand then gives us the whole word in its allocated location.
    bool pack_appends(const AppendRun& run) {
        const auto n = run.members.size();
        if (n != 4 && n != 8) return false;
        if (uses_.empty()) uses_ = use_counts(l_.function);
        std::array<std::uint32_t, 8> extracts{};
        auto source = t3::none;
        bool little = false;
        for (std::size_t k = 0; k < n; ++k) {
            const auto [block, position] = run.members[k];
            const auto& insts = l_.function.blocks[block].insts;
            const auto& append = insts[position];
            const auto byte = append.uses[1].vreg.id;
            // A list lookup and kind check can separate the first byte
            // from the append. Never move past a preceding append: later
            // extractions must be on the guarded path and in its copy.
            auto at = position;
            while (at != 0) {
                const auto& candidate = insts[at - 1];
                if (l_.steps[candidate.opcode].kind == Kind::Append) return false;
                if (candidate.defs.size() == 1 && candidate.defs[0].vreg.id == byte) break;
                --at;
            }
            if (at == 0) return false;
            const auto& extract = insts[at - 1];
            if (extract.uses.size() != 1) return false;
            // The append can name its element twice, once for the helper.
            const auto own = std::ranges::count_if(append.uses, [byte](const auto& use) { return use.vreg.id == byte; });
            if (k != 0 && uses_[byte] != own) return false;
            const auto& step = l_.steps[extract.opcode];
            unsigned offset = 0;
            if (step.kind == Kind::Gather && step.runs.size() == 1 && step.runs[0].length == 8 &&
                step.runs[0].repeat == 0) {
                offset = step.runs[0].first;
            } else if (step.kind != Kind::Mask || step.width != 8) {
                return false;
            }
            const auto word = extract.uses[0].vreg.id;
            if (k == 0) {
                source = word;
                little = offset == 0;
            }
            if (source != word || offset != (little ? k : n - 1 - k) * 8) return false;
            extracts[k] = extract.opcode;
        }
        for (std::size_t k = 1; k + 1 < n; ++k) packed_bytes_.emplace(extracts[k], PackedByte::Omit);
        packed_bytes_.emplace(extracts[n - 1], little ? PackedByte::Word
                                                     : n == 4 ? PackedByte::Reverse32 : PackedByte::Reverse64);
        return true;
    }

    // The intervening moves and spills copy full words. Keep the original
    // byte extractions in the slow copy, where any append might fail.
    bool emit_packed_byte(const mir::Inst& inst, const mir::InstAllocation& ia) {
        if (in_copy_ || packed_bytes_.empty()) return false;
        const auto found = packed_bytes_.find(inst.opcode);
        if (found == packed_bytes_.end()) return false;
        if (found->second == PackedByte::Omit) return true;
        const auto d = gpr(ia.defs[0]);
        load(d, ia.uses[0]);
        if (found->second == PackedByte::Reverse32) a_.bswap(S32, d);
        if (found->second == PackedByte::Reverse64) a_.bswap(S64, d);
        return true;
    }

    // Two or more appends whose values fit the list's declared width, with
    // no reference among them (append_in_run).
    void find_append_runs(const std::vector<bool>& entry) {
        constexpr std::size_t most = 16;
        const auto& blocks = l_.function.blocks;
        const auto step_at = [&](std::uint32_t b, std::uint32_t j) -> const Step& { return l_.steps[blocks[b].insts[j].opcode]; };
        const auto fits = [&](const Step& step) { return step.kind == Kind::Append && step.words == 0 && !step.checked && !step.ref_write; };
        const auto pure = [](const Step& step) {
            switch (step.kind) {
            case Kind::Const:
            case Kind::Mask:
            case Kind::Gather:
            case Kind::CounterAdd: return true;
            case Kind::Lift: return !step.checked;
            default: return false;
            }
        };
        for (std::uint32_t first = 0; first < blocks.size(); ++first) {
            for (std::uint32_t at = 0; at < blocks[first].insts.size(); ++at) {
                const auto& opening = blocks[first].insts[at];
                const auto& step = l_.steps[opening.opcode];
                if (!fits(step) || run_of_.contains(opening.opcode)) continue;
                const auto list = opening.uses[0].vreg.id;
                const auto width = f_.insts[step.inst].imm;
                AppendRun run;
                run.members.emplace_back(first, at);
                auto b = first;
                auto j = at + 1;
                while (run.members.size() < most) {
                    if (j == blocks[b].insts.size()) {
                        if (blocks[b].succs.size() != 1 || flushes_[b]) break;
                        const auto next = blocks[b].succs[0];
                        if (blocks[next].preds.size() != 1 || entry[next] || empty_[next] || l_.loop_head[next] || memo_) break;
                        b = next;
                        j = 0;
                        continue;
                    }
                    // The steps are added before this op, in the run's code alone.
                    if (flushes_[b] && j + 1 == blocks[b].insts.size()) break;
                    const auto& here = step_at(b, j);
                    if (fits(here) && blocks[b].insts[j].uses[0].vreg.id == list && f_.insts[here.inst].imm == width) {
                        run.members.emplace_back(b, j);
                    } else if (!pure(here)) {
                        break;
                    }
                    ++j;
                }
                if (run.members.size() < 2) continue;
                if (width == 1) run.packed = pack_appends(run);
                run.copy = a_.label();
                run.join = a_.label();
                const auto index = static_cast<std::uint32_t>(runs_.size());
                for (std::uint32_t k = 0; k < run.members.size(); ++k) {
                    const auto [block, position] = run.members[k];
                    run_of_.emplace(blocks[block].insts[position].opcode, std::pair{index, k});
                }
                runs_.push_back(std::move(run));
            }
        }
    }

    void materialize() {
        if (pending_ == 0) return;
        if (simm32(pending_)) {
            a_.alu(Alu::add, S64, counter, imm32(pending_));
        } else {
            a_.mov_constant(scratch, pending_);
            a_.alu(Alu::add, S64, counter, scratch);
        }
        pending_ = 0;
    }

    // Once a group fails or reaches a short suffix, keep its back
    // edge in the scalar code, bypassing the group check.
    std::map<std::uint32_t, Label> scalar_tails_;

    template <std::size_t N, class Busy>
    static std::optional<std::array<Gpr, N>> spare_registers(Busy busy) {
        static constexpr Gpr order[] = {x64::rax, x64::rcx, x64::rdx, x64::rsi, x64::rdi, x64::r8,
                                        x64::r9,  x64::r10, x64::rbx, x64::rbp, x64::r14};
        std::array<Gpr, N> found;
        std::size_t n = 0;
        for (const auto r : order) {
            if (!busy(r)) found[n++] = r;
            if (n == found.size()) return found;
        }
        return std::nullopt;
    }

    // A short, straight-line loop with one back edge, one Budget and
    // one counted test, optionally exiting on a byte match. Record the
    // original position of the Budget since a rotated loop can charge
    // part of its turn before reaching it.
    struct CountedLoop {
        std::uint32_t head, back = t3::none, edge = t3::none;
        std::uint32_t tested = t3::none, limit = t3::none, kernel = t3::none;
        // The limit where it is a constant and `limit` is none.
        std::int32_t fixed_limit = 0;
        std::uint32_t cost = 0, budget = 0, prefix = 0;
        const lift::Instruction* compare = nullptr;
        const mir::Inst* match = nullptr;
        std::uint32_t hit = t3::none, bound = t3::none;
        std::array<const mir::Inst*, 16> body{};
        unsigned size = 0;
        bool stores = false, loads_entry = false;
    };

    void grouped_loop(std::uint32_t h) {
        const auto& bs = l_.function.blocks;
        const auto& head = bs[h];
        if (head.preds.size() < 2 || head.phis.empty() || head.phis.size() > 64) return;
        CountedLoop loop{h};
        auto exit = t3::none;
        for (auto b = h; b < bs.size() && b - h <= 16; ++b) {
            const auto& block = bs[b];
            if (b != h && (block.preds.size() != 1 || block.preds[0] != b - 1 || !block.phis.empty())) return;
            if (block.succs.empty() || block.succs.size() > 2) return;
            unsigned continuation = 0;
            if (block.succs.size() == 2 && (block.insts.empty() ||
                l_.steps[block.insts.back().opcode].kind != Kind::CompareBranch)) return;
            for (const auto& i : block.insts) {
                const auto& s = l_.steps[i.opcode];
                if (i.is_call) return;
                if (s.kind == Kind::Budget) {
                    if (loop.budget || i.uses.size() > 1 || !s.imm || s.imm > 65535) return;
                    if (!i.uses.empty()) loop.kernel = i.uses[0].vreg.id;
                    loop.prefix = loop.cost;
                    loop.budget = static_cast<std::uint32_t>(s.imm);
                } else if (s.kind == Kind::CounterAdd) {
                    if (s.imm > 64 || loop.cost > 65535) return;
                    loop.cost += static_cast<std::uint32_t>(s.imm);
                } else if (s.kind == Kind::CompareBranch) {
                    // A branch on some bits of a value compares those with
                    // 0, not the value with b_value.
                    if (block.succs.size() != 2 || s.test != 0) return;
                    const auto& op = f_.insts[s.inst].lifted;
                    if (!loop.compare && s.b_constant && i.uses.size() == 1 && op.op == Opcode::Less && op.is_signed &&
                        op.width == 32 && s.a_width <= 32 && s.b_value > 0 && s.b_value <= 0x7fffffff) {
                        loop.compare = &op;
                        exit = block.succs[1];
                        loop.tested = i.uses[0].vreg.id;
                        loop.fixed_limit = static_cast<std::int32_t>(s.b_value);
                        continue;
                    }
                    // The match test comes after the bound test, or before
                    // it in a loop that tests its bound at the end.
                    if (loop.compare || (s.b_constant && i.uses.size() == 1)) {
                        if (loop.match || i.uses.size() != 1 || !s.b_constant || s.b_value > 255 ||
                            op.width < 8 || (op.op != Opcode::Equal && op.op != Opcode::NotEqual)) return;
                        loop.match = &i;
                        continuation = op.op == Opcode::Equal ? 1 : 0;
                        loop.hit = block.succs[1 - continuation];
                        continue;
                    }
                    if (i.uses.size() != 2 || s.b_constant) return;
                    loop.bound = f_.insts[s.inst].operands[1];
                    if ((op.op != Opcode::Less && op.op != Opcode::LessEqual) || !op.is_signed ||
                        (op.width != 32 && op.width != 64) || s.a_width > op.width || s.b_width > op.width) return;
                    loop.compare = &op;
                    exit = block.succs[1];
                    loop.tested = i.uses[0].vreg.id;
                    loop.limit = i.uses[1].vreg.id;
                } else if (s.kind == Kind::EntryLoad || s.kind == Kind::EntryFlag) {
                    // Lazy frame loads cannot contribute to the store,
                    // test or stride. Those inputs must all be live at h.
                    loop.loads_entry = true;
                } else {
                    if (loop.size == loop.body.size()) return;
                    loop.body[loop.size++] = &i;
                    if (s.kind == Kind::StoreElement) loop.stores = true;
                }
            }
            const auto successor = block.succs[continuation];
            if (successor == h) {
                loop.back = b;
                break;
            }
            if (successor != b + 1) return;
        }
        if (loop.back == t3::none || !loop.compare || exit <= loop.back || !loop.cost || loop.cost > loop.budget)
            return;
        const auto pred = std::find(head.preds.begin(), head.preds.end(), loop.back);
        if (pred == head.preds.end()) return;
        loop.edge = static_cast<std::uint32_t>(pred - head.preds.begin());
        if (loop.fixed_limit) {
            if (!loop.match && !loop.stores) grouped_sum(loop);
            return;
        }
        if (loop.match) byte_search(loop);
        else if (loop.stores) strided_fill(loop);
        else {
            grouped_sum(loop);
            if (!loop.loads_entry) byte_reduction(loop);
        }
    }

    const mir::Location* loop_location(const CountedLoop& loop, std::uint32_t id) const {
        for (const auto& [v, loc] : alloc_.blocks[loop.head].entry)
            if (v == id && in_register(loc)) return &loc;
        return nullptr;
    }

    // The constant that a value of the loop's head has in the first turn,
    // whichever way leads there. Every way into the machine code of a loop
    // ends in an edge to its head.
    std::optional<std::int32_t> loop_start(const CountedLoop& loop, std::uint32_t id) const {
        const auto& head = l_.function.blocks[loop.head];
        const auto phi = std::ranges::find(head.phis, id, [](const mir::Phi& p) { return p.def.id; });
        if (phi == head.phis.end()) return {};
        std::optional<std::int32_t> start;
        for (std::uint32_t edge = 0; edge < phi->inputs.size(); ++edge) {
            if (edge == loop.edge) continue;
            const mir::Inst* from = nullptr;
            for (const auto& block : l_.function.blocks) {
                for (const auto& i : block.insts) {
                    if (i.defs.size() == 1 && i.defs[0].vreg.id == phi->inputs[edge].id) from = &i;
                }
            }
            if (!from || l_.steps[from->opcode].kind != Kind::Const) return {};
            const auto imm = l_.steps[from->opcode].imm;
            if (imm > 65535 || (start && static_cast<std::uint64_t>(*start) != imm)) return {};
            start = static_cast<std::int32_t>(imm);
        }
        return start;
    }

    Gpr loop_register(const CountedLoop& loop, std::uint32_t id) const {
        const auto* loc = loop_location(loop, id);
        return loc ? gpr(*loc) : scratch;
    }

    // Where a value that the loop does not change is, or none where it is not
    // live at the head.
    const mir::Location* loop_value(const CountedLoop& loop, std::uint32_t id) const {
        for (const auto& [v, loc] : alloc_.blocks[loop.head].entry)
            if (v == id) return &loc;
        return nullptr;
    }

    Rm loop_operand(const CountedLoop& loop, std::uint32_t id) const {
        const auto& at = *loop_value(loop, id);
        return in_register(at) ? Rm(gpr(at)) : Rm(memory(at));
    }

    // Its low 32 bits.
    void loop_low(Gpr to, const CountedLoop& loop, std::uint32_t id) {
        const auto& at = *loop_value(loop, id);
        if (in_register(at)) a_.mov(S32, to, gpr(at));
        else a_.mov(S32, to, memory(at));
    }

    void loop_alu(Alu op, Size size, Gpr to, const CountedLoop& loop, std::uint32_t id) {
        const auto& at = *loop_value(loop, id);
        if (in_register(at)) a_.alu(op, size, to, gpr(at));
        else a_.alu(op, size, to, memory(at));
    }

    // The back edge of the loop goes to `scalar`, also where a branch takes
    // it without code of its own.
    void stay_scalar(const CountedLoop& loop, Label scalar) {
        if (l_.function.blocks[loop.back].succs.size() != 1) return;
        scalar_tails_.emplace(loop.back, scalar);
        if (empty_[loop.back]) block_labels_[loop.back] = scalar;
    }

    // A value other than the index that every turn moves by the same amount:
    // by the value `stride`, or by `change`.
    struct SumWalk {
        std::uint32_t value = t3::none, stride = t3::none;
        std::int32_t change = 0;
    };

    // One list a sum reads. Its element is `data[at]` with `at` computed in 32
    // bits by `steps` from the index, or from a value that every turn moves by
    // the same amount. `at` is linear in the turns, and so is what each step
    // gives: where the first turn and the last one pass a check, all do.
    struct SumStream {
        enum class At : std::uint8_t { Add, Subtract, SubtractFrom, Multiply };
        struct AtStep {
            At op;
            // The operand, or none for `constant`.
            std::uint32_t value;
            std::int32_t constant;
        };
        std::uint32_t data = t3::none;
        unsigned scale = 0;
        // Whether the element, 32 bits, is taken as a signed 64-bit value.
        bool extended = false;
        // The value the steps start from: the index, or a walk.
        std::uint32_t from = t3::none;
        SumWalk walk;
        std::vector<AtStep> steps;
        // Whether the loop checks the arithmetic or the subscript, or the group
        // has to. The latter is compared with `length`, or with `length_constant`.
        bool checked = false, bounded = false;
        std::uint32_t length = t3::none;
        std::uint64_t length_constant = 0;
        // What a turn adds to `at`: the value `stride`, or `change`.
        std::uint32_t stride = t3::none;
        std::int64_t change = 0;
        // Where the group keeps its place: the address of the element, or
        // `at` itself where the list is crossed by `stride`.
        Gpr base{0}, place{0};
        bool own_place = false;
    };

    // A sum over one list, or over the products of two:
    //     sum += a[...] * b[...]
    // for int32 and int64, with an optional mask on the sum. Each subscript
    // is made of sums, differences and products of the index, or of a value
    // that moves along with it, and values that do not change in the loop.
    // What the loop checks about a subscript is checked once for all turns
    // that are left, before the first group. A group keeps the index, the sum and the
    // counter until its last addition has succeeded: on overflow the scalar
    // loop repeats the group, and the same operation traps at the same step.
    // Every instruction of the loop has to be part of the sum.
    void grouped_sum(const CountedLoop& loop) {
        if (loop.kernel != t3::none || loop.compare->width != 32 || !loop.size || loop.size > loop.body.size()) return;
        const auto& head = l_.function.blocks[loop.head];
        std::uint32_t seen = 0;
        const auto definition = [&](std::uint32_t id) -> const mir::Inst* {
            for (unsigned j = 0; j < loop.size; ++j) {
                const auto& i = *loop.body[j];
                if (i.defs.size() != 1 || i.defs[0].vreg.id != id) continue;
                if (i.defs[0].vreg.cls != mir::RegClass::Gpr) return nullptr;
                seen |= 1U << j;
                return &i;
            }
            return nullptr;
        };
        // A value that every turn finds as the first one did.
        const auto unchanging = [&](std::uint32_t id) {
            for (unsigned j = 0; j < loop.size; ++j) {
                for (const auto& d : loop.body[j]->defs) {
                    if (d.vreg.id == id) return false;
                }
            }
            for (const auto& phi : head.phis) {
                if (phi.def.id == id && phi.inputs[loop.edge].id != id) return false;
            }
            return loop_value(loop, id) != nullptr;
        };
        // The same in a register.
        const auto constant_value = [&](std::uint32_t id) {
            return unchanging(id) && loop_register(loop, id) != scratch;
        };
        const auto lift_of = [&](const mir::Inst* i) -> const t3::Inst* {
            if (!i || l_.steps[i->opcode].kind != Kind::Lift) return nullptr;
            const auto& in = f_.insts[l_.steps[i->opcode].inst];
            const auto& s = l_.steps[i->opcode];
            const bool fits = s.a_width <= in.lifted.width && (i->uses.size() < 2 || s.b_width <= in.lifted.width);
            return in.lifted.format == lift::FloatType::None && fits ? &in : nullptr;
        };
        const auto is_checked = [](const t3::Inst& in) { return (in.flags & t3::Checked) != 0; };
        const auto constant_of = [this](const mir::Inst& i) -> std::optional<std::int32_t> {
            const auto& s = l_.steps[i.opcode];
            if (i.uses.size() != 1 || !s.b_constant || s.b_value > 0xffffffff) return std::nullopt;
            return static_cast<std::int32_t>(static_cast<std::uint32_t>(s.b_value));
        };

        // The index, the sum and what moves along with the index are the values
        // a turn changes.
        auto index = t3::none, sum = t3::none, next_sum = t3::none;
        std::int32_t turn = 0;
        std::vector<SumWalk> walks;
        for (const auto& phi : head.phis) {
            const auto from = phi.inputs[loop.edge].id, id = phi.def.id;
            if (from == id) continue;
            if (phi.def.cls != mir::RegClass::Gpr) return;
            const auto before = seen;
            const auto* step = definition(from);
            const auto* in = lift_of(step);
            if (in && in->lifted.width == 32 && in->lifted.is_signed &&
                (in->lifted.op == Opcode::Add || in->lifted.op == Opcode::AddWrapping ||
                 (in->lifted.op == Opcode::Subtract && step->uses.size() == 1))) {
                auto by = constant_of(*step);
                if (by && in->lifted.op == Opcode::Subtract) {
                    if (*by < 0) return;
                    by = -*by;
                }
                if (by && step->uses[0].vreg.id == id) {
                    if (index == t3::none && *by >= 1 && *by <= 64 && (loop.tested == id || loop.tested == from)) {
                        index = id;
                        turn = *by;
                        continue;
                    }
                    if (*by >= -4096 && *by <= 4096) {
                        walks.push_back({id, t3::none, *by});
                        continue;
                    }
                }
                if (step->uses.size() == 2) {
                    const auto a = step->uses[0].vreg.id, b = step->uses[1].vreg.id;
                    if ((a == id && unchanging(b)) || (b == id && unchanging(a))) {
                        walks.push_back({id, a == id ? b : a, 0});
                        continue;
                    }
                }
            }
            seen = before;
            if (sum != t3::none) return;
            sum = id;
            next_sum = from;
        }
        if (index == t3::none || sum == t3::none ||
            (!walks.empty() && turn != 1) ||
            (loop.fixed_limit ? loop.fixed_limit <= static_cast<std::int32_t>(group_turns) * turn : !unchanging(loop.limit))) return;

        // next = sum + term, perhaps masked.
        const auto* last = definition(next_sum);
        const auto* in = lift_of(last);
        std::optional<std::uint32_t> mask;
        if (in && in->lifted.op == Opcode::BitAnd && last->uses.size() == 1) {
            const auto& s = l_.steps[last->opcode];
            if (!s.b_constant || s.b_value > 0x7fffffff) return;
            mask = static_cast<std::uint32_t>(s.b_value);
            last = definition(last->uses[0].vreg.id);
            in = lift_of(last);
        }
        if (!in || last->uses.size() != 2 || (in->lifted.op != Opcode::Add && in->lifted.op != Opcode::AddWrapping)) return;
        const auto width = in->lifted.width;
        const bool addition_checked = in->flags & t3::Checked, addition_signed = in->lifted.is_signed;
        if (width != 32 && width != 64) return;
        const auto left = last->uses[0].vreg.id, right = last->uses[1].vreg.id;
        if ((left == sum) == (right == sum)) return;
        const auto term = left == sum ? right : left;

        // The subscript of a list, from its last step back to the index.
        const auto subscript = [&](std::uint32_t at, SumStream& stream) {
            using At = SumStream::At;
            // The checks of the 64-bit subscript come before the load.
            for (unsigned j = 0; j < loop.size; ++j) {
                const auto& i = *loop.body[j];
                const auto& s = l_.steps[i.opcode];
                if (s.kind != Kind::CheckIndex || i.uses[0].vreg.id != at || stream.bounded) continue;
                if (s.b_constant && s.b_value <= 0x7fffffff) stream.length_constant = s.b_value;
                else if (i.uses.size() == 2 && unchanging(i.uses[1].vreg.id)) stream.length = i.uses[1].vreg.id;
                else return false;
                stream.checked = stream.bounded = true;
                seen |= 1U << j;
            }
            if (const auto* op = lift_of(definition(at)); op && op->lifted.op == Opcode::Index) {
                if (op->lifted.width != 32 || !op->lifted.is_signed) return false;
                at = definition(at)->uses[0].vreg.id;
            }
            const auto walk = [&] { return std::ranges::find(walks, at, &SumWalk::value); };
            std::vector<SumStream::AtStep> steps;
            while (at != index && walk() == walks.end()) {
                const auto* i = definition(at);
                const auto* op = lift_of(i);
                if (!op || op->lifted.width != 32 || !op->lifted.is_signed || steps.size() == 6) return false;
                At kind;
                switch (op->lifted.op) {
                case Opcode::Add:
                case Opcode::AddWrapping: kind = At::Add; break;
                case Opcode::Subtract:
                case Opcode::SubtractWrapping: kind = At::Subtract; break;
                case Opcode::Multiply: kind = At::Multiply; break;
                default: return false;
                }
                stream.checked |= is_checked(*op) || kind == At::Subtract || i->uses.size() == 1;
                if (const auto c = constant_of(*i)) {
                    steps.push_back({kind, t3::none, *c});
                    at = i->uses[0].vreg.id;
                    continue;
                }
                if (i->uses.size() != 2) return false;
                const auto a = i->uses[0].vreg.id, b = i->uses[1].vreg.id;
                // A constant to subtract from is loaded in every turn.
                if (const auto* c = kind == At::Subtract ? definition(a) : nullptr; c && l_.steps[c->opcode].kind == Kind::Const) {
                    steps.push_back({At::SubtractFrom, t3::none,
                                     static_cast<std::int32_t>(static_cast<std::uint32_t>(l_.steps[c->opcode].imm))});
                    at = b;
                    continue;
                }
                if (unchanging(b) == unchanging(a)) return false;
                if (unchanging(b)) {
                    steps.push_back({kind, b, 0});
                    at = a;
                } else {
                    steps.push_back({kind == At::Subtract ? At::SubtractFrom : kind, a, 0});
                    at = b;
                }
            }
            std::ranges::reverse(steps);
            stream.steps = std::move(steps);
            stream.from = at;
            stream.own_place = !stream.steps.empty() || at != index;
            stream.change = turn;
            if (at != index) {
                stream.checked = true;
                stream.walk = *walk();
                stream.stride = stream.walk.stride;
                stream.change = stream.walk.change;
            }
            for (const auto& step : stream.steps) {
                if (step.op == At::SubtractFrom) {
                    stream.change = -stream.change;
                } else if (step.op == At::Multiply && step.value == t3::none) {
                    stream.change *= step.constant;
                } else if (step.op == At::Multiply) {
                    if (stream.stride != t3::none || stream.change != 1) return false;
                    stream.stride = step.value;
                    continue;
                } else {
                    continue;
                }
                if (stream.stride != t3::none || stream.change < -4096 || stream.change > 4096) return false;
            }
            return true;
        };
        std::array<SumStream, 2> lists;
        unsigned count = 0;
        const auto element = [&](std::uint32_t id) {
            const auto* i = definition(id);
            if (!i || count == lists.size()) return false;
            auto& stream = lists[count];
            if (l_.steps[i->opcode].kind == Kind::Gather) {
                const auto& runs = l_.steps[i->opcode].runs;
                if (width != 64 || runs.size() != 1 || runs[0].first != 0 || runs[0].length != 32 || runs[0].repeat != 32 ||
                    i->uses.size() != 1) return false;
                stream.extended = true;
                i = definition(i->uses[0].vreg.id);
                if (!i) return false;
            }
            const auto& s = l_.steps[i->opcode];
            if (s.kind != Kind::LoadElement || !s.b_constant || i->uses.size() != 2 ||
                s.imm != (stream.extended ? 4U : width / 8U) || !constant_value(i->uses[0].vreg.id)) return false;
            stream.data = i->uses[0].vreg.id;
            stream.scale = static_cast<unsigned>(s.imm);
            ++count;
            return subscript(i->uses[1].vreg.id, stream);
        };
        // The term: an element, or its product with another, a constant or a
        // value that does not change.
        bool product = false, product_checked = false;
        auto factor = t3::none;
        std::optional<std::int32_t> scaled;
        const auto before = seen;
        const auto* multiply = definition(term);
        seen = before;
        if (const auto* op = lift_of(multiply); op && op->lifted.op == Opcode::Multiply) {
            if (op->lifted.width != width) return;
            product = true;
            product_checked = op->flags & t3::Checked;
            if (product_checked && !op->lifted.is_signed) return;
            definition(term);
            const auto& s = l_.steps[multiply->opcode];
            if (multiply->uses.size() == 1 && s.b_constant && s.b_value <= 0x7fffffff) {
                scaled = static_cast<std::int32_t>(s.b_value);
                if (!element(multiply->uses[0].vreg.id)) return;
            } else if (multiply->uses.size() == 2) {
                const auto a = multiply->uses[0].vreg.id, b = multiply->uses[1].vreg.id;
                if (constant_value(a) || constant_value(b)) {
                    factor = constant_value(a) ? a : b;
                    if (!element(factor == a ? b : a)) return;
                } else if (!element(a) || !element(b)) {
                    return;
                }
            } else {
                return;
            }
        } else if (!element(term)) {
            return;
        }
        // The step of the index was seen above. A value nothing here has seen
        // is computed for something else.
        if (seen != (std::uint32_t{1} << loop.size) - 1) return;

        const auto i = loop_register(loop, index);
        const auto* total = loop_value(loop, sum);
        if (i == scratch || !total) return;
        // The sum, the second element where it has to be extended first, and a
        // place for each list the index alone does not lead through.
        const bool second = count == 2 && lists[1].extended;
        const auto places = std::ranges::count_if(lists.begin(), lists.begin() + count, [](const auto& s) {
            return s.own_place;
        });
        const auto wanted = 1U + second + static_cast<std::size_t>(places);
        // Registers that hold nothing at the loop's head. Where they are too
        // few, a value the turns do not read waits in an XMM register: first
        // one the group does not read at all, then one it needs only before
        // its turns, for the subscripts.
        std::vector<std::uint32_t> read{index, loop.limit, sum, factor}, before_turns;
        for (unsigned k = 0; k < count; ++k) {
            read.push_back(lists[k].data);
            read.push_back(lists[k].stride);
            before_turns.push_back(lists[k].length);
            for (const auto& step : lists[k].steps) before_turns.push_back(step.value);
        }
        for (const auto& walk : walks) {
            // Its own overflow is seen where it is the subscript of a list.
            if (loop_register(loop, walk.value) == scratch ||
                std::ranges::find(lists, walk.value, &SumStream::from) == lists.end()) return;
            read.push_back(walk.value);
            read.push_back(walk.stride);
        }
        const auto& machine = l_.function;
        auto free_xmm = machine.allocatable_xmm;
        auto free_gpr = machine.allocatable_gpr, unused = free_gpr, early = std::uint64_t{0};
        for (const auto& [id, at] : alloc_.blocks[loop.head].entry) {
            if (!in_register(at)) continue;
            const auto bit = std::uint64_t{1} << at.index;
            if (machine.classes[id] == mir::RegClass::Xmm) {
                free_xmm &= ~bit;
                continue;
            }
            free_gpr &= ~bit;
            if (std::ranges::find(read, id) != read.end()) unused &= ~bit;
            else if (std::ranges::find(before_turns, id) != before_turns.end()) early |= bit;
        }
        std::vector<Gpr> spare, lent;
        std::vector<std::pair<Gpr, Xmm>> waiting;
        for (std::uint8_t r = 0; r < 16; ++r) {
            if (free_gpr >> r & 1) spare.push_back(Gpr{r});
            else if (unused >> r & 1) lent.insert(early >> r & 1 ? lent.begin() : lent.end(), Gpr{r});
        }
        while (spare.size() < wanted && !lent.empty() && free_xmm != 0) {
            const Xmm x{static_cast<std::uint8_t>(std::countr_zero(free_xmm))};
            free_xmm &= free_xmm - 1;
            waiting.emplace_back(lent.back(), x);
            spare.insert(spare.begin(), lent.back());
            lent.pop_back();
        }
        if (spare.size() < wanted) return;
        const auto take = [&spare] {
            const auto r = spare.back();
            spare.pop_back();
            return r;
        };
        const auto held = take();
        const auto other = second ? take() : scratch;
        for (unsigned k = 0; k < count; ++k) {
            lists[k].base = loop_register(loop, lists[k].data);
            lists[k].place = lists[k].own_place ? take() : i;
        }
        // Mostly known, and then one comparison tells whether the loop is long
        // enough for a group.
        const auto start = loop.fixed_limit ? std::nullopt : loop_start(loop, index);
        if (std::getenv("NEURA_TIER_DUMP"))
            std::fprintf(stderr, "strided reduction f%u head %u step %u%s%s\n", f_.function, loop.head, loop.cost,
                         std::ranges::any_of(lists, &SumStream::checked) ? " checked" : "", start ? " from a constant" : "");

        const auto grouped = a_.label(), scalar = a_.label();
        // Whether a group and one turn after it are left. The scalar loop's
        // back edge does not come here again.
        const auto ahead = static_cast<std::int32_t>(group_turns) * turn;
        const auto fixed = loop.fixed_limit;
        const auto enough = [this, i, ahead, fixed, loop] {
            a_.lea(S64, scratch, Mem::at(i, ahead));
            if (fixed) a_.alu(Alu::cmp, S64, scratch, Imm32{fixed});
            else loop_alu(Alu::cmp, S64, scratch, loop, loop.limit);
        };
        if (start) {
            const auto& limit = *loop_value(loop, loop.limit);
            if (in_register(limit)) a_.alu(Alu::cmp, S64, gpr(limit), Imm32{*start + ahead});
            else a_.alu(Alu::cmp, S64, memory(limit), Imm32{*start + ahead});
            a_.jcc(Cond::a, grouped);
        } else {
            enough();
            a_.jcc(Cond::b, grouped);
        }
        // The test is not part of the loop, so its head is aligned again.
        a_.align(16);
        a_.bind(scalar);
        // An index that no turn of a group passes. The turn at an inclusive
        // limit always stays with the scalar loop.
        const auto last_index = [this, loop, fixed] {
            if (fixed) {
                a_.mov(S32, scratch, imm32(static_cast<std::uint32_t>(fixed - 1)));
                return;
            }
            const auto n = loop_source(scratch, loop, loop.limit, {});
            a_.lea(S64, scratch, Mem::at(n, -1));
        };
        const auto factor_register = factor == t3::none ? scratch : loop_register(loop, factor);
        cold_.push_back([=, this, lists = std::move(lists)] {
            const auto size = width == 64 ? S64 : S32;
            const auto again = a_.label(), leave = waiting.empty() ? scalar : a_.label();
            a_.bind(grouped);
            // A negative limit or index is a large one here.
            if (!fixed) {
                a_.alu(Alu::cmp, S64, loop_source(scratch, loop, loop.limit, {}), Imm32{0x7fffffff});
                a_.jcc(Cond::a, scalar);
            }
            for (const auto& [r, x] : waiting) a_.movq(x, r);
            for (unsigned k = 0; k < count; ++k) {
                const auto& stream = lists[k];
                const auto at = stream.place;
                if (stream.checked) {
                    subscript_ends(loop, stream, i, held, waiting, last_index, leave);
                    if (stream.stride != t3::none || !stream.own_place) continue;
                } else if (!stream.own_place) {
                    continue;
                } else {
                    a_.mov(S32, at, i);
                    for (const auto& step : stream.steps) {
                        const auto value = loop_source(scratch, loop, step.value, waiting);
                        if (step.op == SumStream::At::Multiply) a_.imul(S32, at, value);
                        else a_.alu(Alu::add, S32, at, value);
                    }
                    if (stream.stride != t3::none) continue;
                    // The element's address goes on without the 32-bit wrap
                    // of the subscript, so no turn before the limit may wrap.
                    last_index();
                    a_.alu(Alu::sub, S64, scratch, i);
                    a_.alu(Alu::add, S64, scratch, at);
                    a_.shift(Shift::shr, S64, scratch, Imm8{32});
                    a_.jcc(Cond::ne, leave);
                }
                a_.lea(S64, at, Mem::at(stream.base, at, stream.scale, 0));
            }
            // The low bits of a sum are the same whether the others are cut
            // off in every turn or at the end. An unsigned sum that keeps them
            // is never the smaller one, so it overflows wherever the other
            // does. A signed one says nothing about that: the mask makes a
            // large number of a negative one, which the next turn can push
            // over the top.
            const bool low_bits = mask && std::has_single_bit(*mask + 1U) && !(addition_checked && addition_signed);
            // Leave at least one turn to the scalar exit and its frame state.
            a_.bind(again);
            enough();
            a_.jcc(Cond::ae, leave);
            group_room(loop, leave);
            if (in_register(*total)) a_.mov(S64, held, gpr(*total));
            else a_.mov(S64, held, memory(*total));
            for (unsigned t = 0; t < group_turns; ++t) {
                const auto at = [&](const SumStream& stream) {
                    if (stream.stride != t3::none) return Mem::at(stream.base, stream.place, stream.scale, 0);
                    const auto offset = static_cast<std::int32_t>(stream.change * t * stream.scale);
                    return stream.own_place ? Mem::at(stream.place, offset) : Mem::at(stream.base, i, stream.scale, offset);
                };
                const auto load = [&](Gpr r, const SumStream& stream) {
                    if (stream.extended) a_.movsxd(r, Rm(at(stream)));
                    else a_.mov(size, r, at(stream));
                };
                if (!product && !lists[0].extended) {
                    a_.alu(Alu::add, size, held, at(lists[0]));
                } else {
                    load(scratch, lists[0]);
                    if (scaled) {
                        a_.imul(size, scratch, scratch, imm32(*scaled));
                    } else if (factor != t3::none) {
                        a_.imul(size, scratch, factor_register);
                    } else if (count == 2 && lists[1].extended) {
                        load(other, lists[1]);
                        a_.imul(size, scratch, other);
                    } else if (count == 2) {
                        a_.imul(size, scratch, at(lists[1]));
                    }
                    if (product_checked) a_.jcc(Cond::o, leave);
                    a_.alu(Alu::add, size, held, scratch);
                }
                if (addition_checked) a_.jcc(addition_signed ? Cond::o : Cond::b, leave);
                if (mask && !low_bits) a_.alu(Alu::and_, size, held, imm32(*mask));
                for (unsigned k = 0; k < count; ++k) {
                    if (lists[k].stride != t3::none) loop_alu(Alu::add, S32, lists[k].place, loop, lists[k].stride);
                }
            }
            for (unsigned k = 0; k < count; ++k) {
                if (lists[k].own_place && lists[k].stride == t3::none) {
                    a_.alu(Alu::add, S64, lists[k].place, Imm32{static_cast<std::int32_t>(lists[k].change * group_turns * lists[k].scale)});
                }
            }
            if (low_bits) a_.alu(Alu::and_, size, held, imm32(*mask));
            if (in_register(*total)) a_.mov(S64, gpr(*total), held);
            else a_.mov(S64, memory(*total), held);
            a_.alu(Alu::add, S32, i, imm32(static_cast<std::uint32_t>(ahead)));
            for (const auto& walk : walks) {
                const auto r = loop_register(loop, walk.value);
                if (walk.stride == t3::none) {
                    a_.alu(Alu::add, S32, r, Imm32{walk.change * static_cast<std::int32_t>(group_turns)});
                } else {
                    a_.imul(S32, scratch, loop_operand(loop, walk.stride), Imm32{static_cast<std::int32_t>(group_turns)});
                    a_.alu(Alu::add, S32, r, scratch);
                }
            }
            a_.alu(Alu::add, S64, counter, imm32(group_turns * loop.cost));
            a_.jmp(again);
            if (waiting.empty()) return;
            a_.bind(leave);
            for (const auto& [r, x] : waiting) a_.movq(r, x);
            a_.jmp(scalar);
        });
        stay_scalar(loop, scalar);
    }

    using Waiting = std::vector<std::pair<Gpr, Xmm>>;

    // The low 32 bits of a value the loop does not change, whose register may
    // have been lent out.
    void load_waiting(Gpr to, const CountedLoop& loop, std::uint32_t id, const Waiting& waiting) {
        const auto& at = *loop_value(loop, id);
        for (const auto& [r, x] : waiting) {
            if (in_register(at) && at.index == r.n) {
                a_.movd(to, x);
                return;
            }
        }
        loop_low(to, loop, id);
    }

    // A register with such a value in its low 32 bits: its own, or else `spare`.
    Gpr loop_source(Gpr spare, const CountedLoop& loop, std::uint32_t id, const Waiting& waiting) {
        const auto& at = *loop_value(loop, id);
        if (in_register(at) && std::ranges::find(waiting, gpr(at).n, [](const auto& w) { return w.first.n; }) == waiting.end()) return gpr(at);
        load_waiting(spare, loop, id, waiting);
        return spare;
    }

    // Puts the subscript of the next turn in `stream.place`, as a 64-bit
    // number, and goes to `fail` unless that turn and the last one stay within
    // 32 bits in every step and within the list. Changes `spare` and the
    // scratch register.
    template <class LastIndex>
    void subscript_ends(const CountedLoop& loop, const SumStream& stream, Gpr index, Gpr spare, const Waiting& waiting,
                        LastIndex last_index, Label fail) {
        const auto first = stream.place, last = scratch;
        const auto operand = [&](std::uint32_t id) {
            a_.movsxd(spare, Rm(loop_source(spare, loop, id, waiting)));
        };
        const auto fits = [&](Gpr r) {
            a_.movsxd(spare, Rm(r));
            a_.alu(Alu::cmp, S64, spare, r);
            a_.jcc(Cond::ne, fail);
        };
        last_index();
        if (stream.own_place) a_.movsxd(first, Rm(loop_register(loop, stream.from)));
        if (stream.walk.value != t3::none) {
            // As many turns as the index has left. One moves it by one.
            a_.movsxd(spare, Rm(index));
            a_.alu(Alu::sub, S64, last, spare);
            if (stream.walk.stride != t3::none) {
                operand(stream.walk.stride);
                a_.imul(S64, last, spare);
            } else {
                a_.imul(S64, last, last, Imm32{stream.walk.change});
            }
            a_.alu(Alu::add, S64, last, first);
            fits(last);
        }
        for (const auto& step : stream.steps) {
            if (step.value != t3::none) operand(step.value);
            for (const auto r : {first, last}) {
                switch (step.op) {
                case SumStream::At::Add:
                    if (step.value == t3::none) a_.alu(Alu::add, S64, r, Imm32{step.constant});
                    else a_.alu(Alu::add, S64, r, spare);
                    break;
                case SumStream::At::Subtract:
                    if (step.value == t3::none) a_.alu(Alu::sub, S64, r, Imm32{step.constant});
                    else a_.alu(Alu::sub, S64, r, spare);
                    break;
                case SumStream::At::SubtractFrom:
                    a_.neg(S64, r);
                    if (step.value == t3::none) a_.alu(Alu::add, S64, r, Imm32{step.constant});
                    else a_.alu(Alu::add, S64, r, spare);
                    break;
                case SumStream::At::Multiply:
                    if (step.value == t3::none) a_.imul(S64, r, r, Imm32{step.constant});
                    else a_.imul(S64, r, spare);
                    break;
                }
            }
            fits(first);
            fits(last);
        }
        if (!stream.bounded) return;
        // The index itself, below zero, is a large 64-bit number here, and
        // below the last one.
        if (stream.length != t3::none) load_waiting(spare, loop, stream.length, waiting);
        for (const auto r : {first, last}) {
            if (stream.length != t3::none) a_.alu(Alu::cmp, S64, r, spare);
            else a_.alu(Alu::cmp, S64, r, imm32(stream.length_constant));
            a_.jcc(Cond::ae, fail);
        }
    }

    static constexpr unsigned group_turns = 8;

    // Preflight every original Budget, also leaving room for the first
    // scalar turn. Include any kernel steps since entry as Budget does.
    // Where a request's next clock read is what a group does not fit, the
    // clock is read here, as at a Budget: the scalar loop does not come back.
    void group_room(const CountedLoop& loop, Label scalar, unsigned count = group_turns) {
        auto fail = scalar;
        if (renews_room()) {
            // The head has no steps to add, whatever is being emitted now.
            const auto pending = std::exchange(pending_, 0);
            fail = renew_room(loop.kernel == t3::none ? nullptr : loop_location(loop, loop.kernel), scalar);
            pending_ = pending;
        }
        if (loop.kernel == t3::none) {
            a_.mov(S64, scratch, counter);
        } else {
            a_.mov(S64, scratch, loop_register(loop, loop.kernel));
            a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
            a_.jcc(Cond::b, scalar);
            a_.alu(Alu::add, S64, scratch, counter);
            a_.jcc(Cond::b, scalar);
        }
        a_.alu(Alu::add, S64, scratch, imm32(count * loop.cost + loop.prefix + loop.budget));
        a_.jcc(Cond::b, scalar);
        check_room(fail);
    }

    // Whether one scalar turn after a group leaves every value as the group's
    // own turns would have. A group keeps the index and the value `exact`;
    // any other phi has to come from that turn alone: from what it computes,
    // from the index or the value at its start (a local of an inlined
    // callee), or from itself. During that turn such a phi is still that of
    // the turn before the group. The turn's Budget has room and its other
    // checks hold, so only code after a loop that tests at its end can read
    // it, which then leaves without another turn.
    bool restored_by_a_turn(const CountedLoop& loop, std::uint32_t index, std::uint32_t exact = t3::none) const {
        const auto& bs = l_.function.blocks;
        const auto& head = bs[loop.head];
        std::vector<std::uint32_t> stale;
        for (const auto& phi : head.phis) {
            const auto from = phi.inputs[loop.edge].id;
            if (phi.def.id == index || phi.def.id == exact || from == phi.def.id) continue;
            stale.push_back(phi.def.id);
            if (from == index || (exact != t3::none && from == exact)) continue;
            for (const auto& other : head.phis) {
                if (from == other.def.id) return false;
            }
        }
        if (loop.tested == index || stale.empty()) return true;
        const auto read = [&stale](const auto& operands, auto id) {
            return std::any_of(operands.begin(), operands.end(), [&](const auto& o) {
                return std::find(stale.begin(), stale.end(), id(o)) != stale.end();
            });
        };
        const auto of_operand = [](const mir::Operand& o) { return o.vreg.id; };
        const auto of_input = [](const auto& v) { return v.id; };
        for (std::uint32_t b = 0; b < bs.size(); ++b) {
            if (b >= loop.head && b <= loop.back) continue;
            for (const auto& phi : bs[b].phis) {
                if (read(phi.inputs, of_input)) return false;
            }
            for (const auto& i : bs[b].insts) {
                if (read(i.uses, of_operand) || read(i.state_uses, of_operand)) return false;
            }
        }
        return true;
    }

    // Write the same primitive value, a constant or one held in a register,
    // at a positive stride. Only the induction variable may change at the
    // loop header. Without an index check of its own the scalar turn is known
    // to stay in bounds, and a group makes only turns that loop would make. No read, helper,
    // mutable bound, reference barrier or change of storage is allowed.
    void strided_fill(const CountedLoop& loop) {
        auto index = t3::none, next = t3::none;
        for (const auto& phi : l_.function.blocks[loop.head].phis) {
            if (phi.inputs[loop.edge].id == phi.def.id) continue;
            if (index != t3::none) return;
            index = phi.def.id;
            next = phi.inputs[loop.edge].id;
        }
        if (index == t3::none || (loop.tested != index && loop.tested != next) ||
            loop.limit == index || loop.kernel != t3::none) return;
        auto cursor = index, length = t3::none, data = t3::none, value = t3::none;
        auto stride = t3::none, widened = t3::none, source = t3::none;
        std::uint32_t scale = 0, fixed = 0;
        const Step* constant = nullptr;
        for (unsigned j = 0; j < loop.size; ++j) {
            const auto& i = *loop.body[j];
            const auto& s = l_.steps[i.opcode];
            if (s.kind == Kind::Const && !constant && value == t3::none && i.defs.size() == 1 &&
                i.defs[0].vreg.cls == mir::RegClass::Gpr) {
                constant = &s;
                value = i.defs[0].vreg.id;
            } else if (s.kind == Kind::CheckIndex && i.uses.size() == 2 && length == t3::none &&
                       i.uses[0].vreg.id == cursor) {
                length = i.uses[1].vreg.id;
            } else if (s.kind == Kind::StoreElement && s.b_constant && !s.ref_write && !scale &&
                       i.uses.size() == 3 && i.uses[1].vreg.id == cursor &&
                       (i.uses[2].vreg.id == value || (!constant && i.uses[2].vreg.cls == mir::RegClass::Gpr))) {
                value = i.uses[2].vreg.id;
                scale = static_cast<std::uint32_t>(s.imm);
                data = i.uses[0].vreg.id;
            } else if (s.kind == Kind::Lift && i.defs.size() == 1 && !i.uses.empty()) {
                const auto& op = f_.insts[s.inst].lifted;
                const auto a = i.uses[0].vreg.id, d = i.defs[0].vreg.id;
                if (op.width < 32) return;
                if (op.op == Opcode::Index || (op.op == Opcode::ConvertInteger && op.to_width >= 32)) {
                    if (a == cursor) cursor = d;
                    else if (widened == t3::none) {
                        widened = d;
                        source = a;
                    } else return;
                } else if ((op.op == Opcode::Add || op.op == Opcode::AddWrapping) && a == index && d == next) {
                    if (s.b_constant && s.b_value && s.b_value <= 0x7fffffff / (8 * group_turns)) {
                        fixed = static_cast<std::uint32_t>(s.b_value);
                    } else if (!s.b_constant && i.uses.size() == 2) stride = i.uses[1].vreg.id;
                    else return;
                } else return;
            } else return;
        }
        if (!scale || value == index || value == next ||
            (constant && ((scale == 1 && constant->imm > 0xff) || (scale == 2 && constant->imm > 0xffff) ||
                          (scale == 8 && !simm32(constant->imm))))) return;
        if (widened != t3::none) {
            if (stride != widened) return;
            stride = source;
        }
        if (stride == index || length == index || data == index) return;
        const auto i = loop_register(loop, index), n = loop_register(loop, loop.limit);
        const auto len = loop_register(loop, length), p = loop_register(loop, data), step = loop_register(loop, stride);
        const auto held = loop_register(loop, value);
        if (i == scratch || n == scratch || p == scratch || (length != t3::none && len == scratch) ||
            (!fixed && step == scratch) || (!constant && held == scratch)) return;
        if (i == step || i == n || i == len || i == p) return;
        if (std::getenv("NEURA_TIER_DUMP"))
            std::fprintf(stderr, "strided fill f%u head %u step %u\n", f_.function, loop.head, loop.cost);
        const auto grouped = a_.label(), scalar = a_.label();
        // Whether more turns than a group are left, in uint64. One test keeps
        // short fills in the scalar loop, whose back edge does not come here
        // again: fewer turns than a group are left then.
        const auto below = [this, i, n, step, fixed] {
            if (fixed) a_.lea(S64, scratch, Mem::at(i, static_cast<std::int32_t>(group_turns * fixed)));
            else a_.lea(S64, scratch, Mem::at(i, step, group_turns, 0));
            a_.alu(Alu::cmp, S64, scratch, n);
        };
        below();
        a_.jcc(Cond::b, grouped);
        a_.align(16);
        a_.bind(scalar);
        cold_.push_back([this, i, n, len, p, step, fixed, scale, constant, held, below, grouped, scalar, loop] {
            const auto again = a_.label();
            a_.bind(grouped);
            // In these bounds every cast, index check and checked increment
            // succeeds, even for int32.
            a_.alu(Alu::cmp, S64, n, Imm32{0x7fffffff});
            a_.jcc(Cond::a, scalar);
            a_.alu(Alu::cmp, S64, i, n);
            a_.jcc(Cond::a, scalar);
            if (len != scratch) a_.alu(Alu::cmp, S64, n, len);
            if (len != scratch) a_.jcc(loop.compare->op == Opcode::Less ? Cond::a : Cond::ae, scalar);
            if (!fixed) {
                a_.lea(S64, scratch, Mem::at(step, -1));
                a_.alu(Alu::cmp, S64, scratch, Imm32{0x7ffffffe});
                a_.jcc(Cond::a, scalar);
            }
            a_.bind(again);
            below();
            a_.jcc(Cond::ae, scalar);
            group_room(loop, scalar);
            const auto width = scale == 1 ? S8 : scale == 2 ? S16 : scale == 4 ? S32 : S64;
            for (unsigned j = 0; j < group_turns; ++j) {
                const auto at = Mem::at(p, i, scale, static_cast<std::int32_t>(j * fixed * scale));
                if (constant) a_.mov(width, at, imm32(constant->imm));
                else a_.mov(width, at, held);
                if (!fixed) a_.alu(Alu::add, S64, i, step);
            }
            if (fixed) a_.alu(Alu::add, S64, i, imm32(group_turns * fixed));
            a_.alu(Alu::add, S64, counter, imm32(group_turns * loop.cost));
            a_.jmp(again);
        });
        stay_scalar(loop, scalar);
    }

    // A counted scan for a byte. The length and data must come from
    // the same entry. Staying on the back edge changes only the index
    // and temporaries replaced by one complete scalar turn.
    void byte_search(const CountedLoop& loop) {
        const auto& head = l_.function.blocks[loop.head];
        if (loop.loads_entry || loop.stores || head.preds.size() != 2 || loop.hit <= loop.back ||
            l_.function.blocks[loop.back].succs.size() != 1 ||
            loop.compare->op != Opcode::Less || loop.compare->width != 32 || loop.kernel != t3::none) return;
        std::uint32_t index = t3::none, data = t3::none, next = t3::none, byte = t3::none;
        auto from = t3::none;
        const auto& bound = f_.insts[loop.bound];
        if (bound.op != t3::Op::Lift || bound.lifted.op != Opcode::ConvertInteger ||
            bound.lifted.to_width != 32) return;
        const auto& length = f_.insts[bound.operands[0]];
        if (length.op != t3::Op::LoadLength) return;
        for (unsigned j = 0; j < loop.size; ++j) {
            const auto& i = *loop.body[j];
            const auto& s = l_.steps[i.opcode];
            if (s.kind == Kind::Const) continue;
            if (i.defs.size() != 1) return;
            if (s.kind == Kind::LoadElement && s.imm == 1 && s.b_constant &&
                byte == t3::none && i.uses.size() == 2) {
                const auto& load = f_.insts[s.inst];
                const auto& pointer = f_.insts[load.operands[0]];
                if (pointer.op != t3::Op::LoadData || pointer.operands[0] != length.operands[0]) return;
                data = i.uses[0].vreg.id;
                index = i.uses[1].vreg.id;
                byte = i.defs[0].vreg.id;
            } else if (s.kind == Kind::Lift && s.b_constant && s.b_value == 1 && next == t3::none &&
                       i.uses.size() == 1) {
                const auto& add = f_.insts[s.inst].lifted;
                if (add.op != Opcode::AddWrapping || add.width != 32) return;
                next = i.defs[0].vreg.id;
                from = i.uses[0].vreg.id;
            } else return;
        }
        if (next == t3::none || byte == t3::none || from != index || loop.match->uses[0].vreg.id != byte ||
            (loop.tested != index && loop.tested != next)) return;
        bool carried = false;
        for (const auto& phi : head.phis) {
            if (phi.def.id == loop.limit || phi.def.id == data) return;
            if (phi.def.id == index) carried = phi.inputs[loop.edge].id == next;
        }
        if (!carried || !restored_by_a_turn(loop, index)) return;
        const auto i = loop_register(loop, index), n = loop_register(loop, loop.limit), p = loop_register(loop, data);
        if (i == scratch || n == scratch || p == scratch || i == n || i == p) return;
        const auto needle = l_.steps[loop.match->opcode].b_value;
        const auto word = needle * 0x0101010101010101ULL;
        if (std::getenv("NEURA_TIER_DUMP"))
            std::fprintf(stderr, "byte search f%u head %u step %u value %u\n",
                         f_.function, loop.head, loop.cost, unsigned(needle));
        // Skip the vector path entirely on short inputs. Enter it once
        // per scan. Leave one known miss for the scalar loop to restore
        // every phi before the next possible match or deoptimization.
        constexpr unsigned lanes = 16;
        const auto vector = a_.label(), scalar = a_.label();
        a_.alu(Alu::cmp, S32, n, imm32(2 * lanes));
        a_.jcc(Cond::ge, vector);
        a_.align(16);
        a_.bind(scalar);
        cold_.push_back([this, i, n, p, vector, scalar, loop, word] {
            const auto again = a_.label(), found = a_.label();
            a_.bind(vector);
            a_.alu(Alu::cmp, S64, n, imm32(0x7fffffff));
            a_.jcc(Cond::a, scalar);
            a_.bind(again);
            a_.lea(S64, scratch, Mem::at(i, lanes));
            a_.alu(Alu::cmp, S64, scratch, n);
            a_.jcc(Cond::a, scalar);
            group_room(loop, scalar, lanes);
            a_.movups(x64::xmm15, Mem::at(p, i, 1));
            a_.pcmpeqb(x64::xmm15, constant(word, word));
            a_.pmovmskb(scratch, x64::xmm15);
            a_.bsf(S32, scratch, scratch);
            a_.jcc(Cond::ne, found);
            a_.alu(Alu::add, S32, i, imm32(lanes - 1));
            a_.alu(Alu::add, S64, counter, imm32((lanes - 1) * loop.cost));
            a_.jmp(again);
            // Go to the miss before the match, unless the match is here.
            a_.bind(found);
            a_.alu(Alu::sub, S32, scratch, imm32(1));
            a_.jcc(Cond::be, scalar);
            a_.alu(Alu::add, S32, i, scratch);
            a_.imul(S32, scratch, scratch, imm32(loop.cost));
            a_.alu(Alu::add, S64, counter, scratch);
            a_.jmp(scalar);
        });
        stay_scalar(loop, scalar);
    }

    // An affine reduction x = (x * a + bytes[i]) & (2^k - 1).
    // Recognize only a straight line with a single invariant bound, one
    // budget and one byte read whose index and width were already proved.
    // No condition or side exit besides that budget and the counted test
    // can observe the intermediate values once the arithmetic fits.
    void byte_reduction(const CountedLoop& loop) {
        const auto h = loop.head, prev = loop.edge, tested = loop.tested, limit = loop.limit;
        const auto kernel = loop.kernel, cost = loop.cost;
        const auto& head = l_.function.blocks[h];
        if (head.preds.size() != 2 || head.phis.size() < 2 || head.preds[1 - prev] >= h ||
            loop.back <= h || loop.compare->width != 32 || loop.compare->op != Opcode::Less) return;
        auto index = t3::none, next = t3::none, data = t3::none, byte = t3::none;
        auto value = t3::none, product = t3::none, sum = t3::none, result = t3::none;
        std::uint32_t factor = 0, mask = 0;
        for (unsigned j = 0; j < loop.size; ++j) {
            const auto& i = *loop.body[j];
            const auto& step = l_.steps[i.opcode];
            if (step.kind == Kind::Const) continue;
            if (i.uses.empty()) return;
            const auto a = i.uses[0].vreg.id;
            if (i.defs.size() != 1) return;
            const auto d = i.defs[0].vreg.id;
            if (step.kind == Kind::LoadElement && byte == t3::none && step.imm == 1 && step.b_constant &&
                i.uses.size() == 2) {
                index = i.uses[1].vreg.id;
                data = a;
                byte = d;
                continue;
            }
            if (step.kind != Kind::Lift) return;
            const auto& op = f_.insts[step.inst].lifted;
            if (op.op == Opcode::AddWrapping && op.width == 32 && a == index && next == t3::none &&
                step.b_constant && step.b_value == 1 && i.uses.size() == 1) {
                next = d;
            } else if (op.op == Opcode::Multiply && op.width == 64 && product == t3::none &&
                       step.b_constant && step.b_value <= 0x7fffffff && i.uses.size() == 1) {
                value = a;
                factor = static_cast<std::uint32_t>(step.b_value);
                product = d;
            } else if (op.op == Opcode::Add && op.width == 64 && sum == t3::none && i.uses.size() == 2 &&
                       ((a == product && i.uses[1].vreg.id == byte) ||
                        (a == byte && i.uses[1].vreg.id == product))) {
                sum = d;
            } else if (op.op == Opcode::BitAnd && op.width == 64 && a == sum && result == t3::none &&
                       step.b_constant && step.b_value <= 0x7fffffff && i.uses.size() == 1) {
                mask = static_cast<std::uint32_t>(step.b_value);
                result = d;
            } else return;
        }
        if (!factor || !mask || (mask & (mask + 1)) || value == index) return;
        // Either a while test on entry or a rotated loop testing i+1.
        if (tested == t3::none || next == t3::none || (tested != index && tested != next)) return;
        bool carried_index = false, carried_value = false;
        for (const auto& p : head.phis) {
            if (p.def.id == limit || p.def.id == data || p.def.id == kernel) return;
            if (p.def.id == index) carried_index = p.inputs[prev].id == next;
            if (p.def.id == value) carried_value = p.inputs[prev].id == result;
        }
        if (!carried_index || !carried_value || !restored_by_a_turn(loop, index, value)) return;
        const auto i = loop_register(loop, index), n = loop_register(loop, limit);
        const auto x = loop_register(loop, value), p = loop_register(loop, data);
        if (i == scratch || n == scratch || x == scratch || p == scratch) return;
        const auto k = loop_register(loop, kernel);
        if (kernel != t3::none && k == scratch) return;
        if (std::getenv("NEURA_TIER_DUMP"))
            std::fprintf(stderr, "byte reduction f%u head %u step %u\n", f_.function, h, cost);
        // With both constants and the starting x below 2^31, every checked
        // product plus an unsigned byte fits even signed int64. Modulo a
        // power of two the low bits of the expanded polynomial are exact.
        std::array<std::uint32_t, group_turns + 1> powers{1};
        for (unsigned j = 1; j <= group_turns; ++j) powers[j] = powers[j - 1] * factor;
        // One test keeps short texts in the scalar loop, whose back edge does
        // not come here again: fewer turns than a group are left then.
        const auto grouped = a_.label(), scalar = a_.label();
        a_.alu(Alu::cmp, S32, n, imm32(group_turns + 1));
        a_.jcc(Cond::ge, grouped);
        a_.align(16);
        a_.bind(scalar);
        cold_.push_back([this, i, n, x, p, grouped, scalar, loop, mask, powers] {
            const auto again = a_.label();
            a_.bind(grouped);
            a_.alu(Alu::cmp, S64, x, imm32(mask));
            a_.jcc(Cond::a, scalar);
            a_.test(S32, i, i);
            a_.jcc(Cond::s, scalar);
            a_.bind(again);
            // Leave at least one scalar turn, including room for its Budget.
            // A rotated loop charges prefix steps before that check. As in
            // Budget, include the kernel steps since entry when present.
            // That turn restores the exact phis for exits and deoptimization.
            a_.lea(S64, scratch, Mem::at(i, group_turns));
            a_.alu(Alu::cmp, S64, scratch, n);
            a_.jcc(Cond::ae, scalar);
            group_room(loop, scalar);
            a_.imul(S32, x, x, imm32(powers[group_turns]));
            for (unsigned j = 0; j < group_turns; ++j) {
                a_.movzx(S32, scratch, S8, Mem::at(p, i, 1, static_cast<std::int32_t>(j)));
                if (powers[group_turns - 1 - j] != 1) a_.imul(S32, scratch, scratch, imm32(powers[group_turns - 1 - j]));
                a_.alu(Alu::add, S32, x, scratch);
            }
            a_.alu(Alu::and_, S32, x, imm32(mask));
            a_.alu(Alu::add, S32, i, imm32(group_turns));
            a_.alu(Alu::add, S64, counter, imm32(group_turns * loop.cost));
            a_.jmp(again);
        });
        stay_scalar(loop, scalar);
    }

    // Recognize a closed integer recurrence in allocated MIR. At its header
    // only two values change: x, whose updates depend solely on x, and an
    // int64 trip count. All paths through the body have equal NVM step cost.
    // Cache the remaining trips for the starting x only after normal exit.
    struct Recurrence {
        std::uint32_t head, pre, exit, cost, room;
        std::uint64_t terminal;
        Gpr key, tally, temp, table;
    };
    std::optional<Recurrence> memo_;
    static constexpr std::uint32_t trip_limit = t3::Context::trip_capacity;
    Mem book(int n) const { return Mem::at(x64::rsp, static_cast<std::int32_t>(saved_program_) + 8 * n); }
    // Only a contiguous, forward, single-entry body with one latch.
    // Restrict the head to a budget and an integer != constant test.
    // known marks values determined by the current key and constants.
    // No state or memory read may feed a branch or the next key. The count
    // has exactly one use in the body besides deoptimization snapshots,
    // a signed 64-bit increment at the latch. An observed successful
    // suffix can therefore be reused if that increment cannot overflow
    // and every original budget would have succeeded.
    std::optional<Recurrence> recurrence(std::uint32_t h) const {
        const auto& bs = l_.function.blocks;
        const auto& head = bs[h];
        if (head.phis.size() != 2 || head.preds.size() != 2 || head.succs.size() != 2 || head.insts.size() < 2)
            return {};
        const auto back = std::max(head.preds[0], head.preds[1]);
        const auto pre = std::min(head.preds[0], head.preds[1]);
        const auto exit = head.succs[1];
        if (pre >= h || back <= h || back - h > 32 || exit <= back || bs[exit].preds.size() != 1 ||
            bs[pre].succs.size() != 1 || bs[back].succs.size() != 1 || head.succs[0] != h + 1)
            return {};
        const auto& test = head.insts.back();
        const auto& check = l_.steps[test.opcode];
        if (check.kind != Kind::CompareBranch || check.test != 0 || !check.b_constant || test.uses.size() != 1 ||
            f_.insts[check.inst].lifted.op != Opcode::NotEqual || f_.insts[check.inst].lifted.width != 64)
            return {};
        const unsigned x = head.phis[0].def.id == test.uses[0].vreg.id ? 0 : 1;
        const auto key = head.phis[x].def.id;
        const auto count = head.phis[1 - x].def.id;
        const auto prev = head.preds[0] == back ? 0 : 1;
        if (key != test.uses[0].vreg.id) return {};
        auto location = [&](std::uint32_t id) -> Gpr {
            for (auto [v, loc] : alloc_.blocks[h].entry)
                if (v == id && loc.kind == mir::LocKind::Reg) return gpr(loc);
            return scratch;
        };
        auto k = location(key), c = location(count);
        if (k == scratch || c == scratch || k == c) return {};
        std::vector<Gpr> spare;
        for (auto r : {x64::r10, x64::r9, x64::r8, x64::rdi, x64::rsi, x64::rax, x64::rcx, x64::rdx}) {
            bool used = false;
            for (auto [v, loc] : alloc_.blocks[h].entry)
                if (loc.kind == mir::LocKind::Reg && loc.index == r.n) used = true;
            if (!used) spare.push_back(r);
        }
        if (spare.size() < 2) return {};
        // Require the same registers through the test and into the exit. The
        // head and the exit's edge may store registers to frame slots: both
        // run after a hit too, with what the loop would have left in them.
        const auto& ah = alloc_.blocks[h];
        const auto only_stores = [](const auto& moves) {
            return std::all_of(moves.begin(), moves.end(), [](const auto& move) {
                return move.from.kind == mir::LocKind::Reg && move.to.kind == mir::LocKind::FrameSlot;
            });
        };
        if (!only_stores(ah.edges.at(1))) return {};
        std::uint32_t budget = 0;
        for (std::size_t i = 0; i < head.insts.size(); ++i) {
            const auto& inst = head.insts[i];
            const auto& ia = ah.insts[i];
            if (!only_stores(ia.before) || !only_stores(ia.after)) return {};
            if (i + 1 == head.insts.size()) break;
            const auto& step = l_.steps[inst.opcode];
            if (step.kind == Kind::Budget && !budget && inst.uses.empty() && step.imm <= 65535) {
                budget = static_cast<std::uint32_t>(step.imm);
                continue;
            }
            if (step.kind != Kind::EntryLoad || ia.defs.size() != 1 || ia.defs[0].kind != mir::LocKind::FrameSlot ||
                ia.defs[0].index != step.index)
                return {};
        }
        if (!budget || !ah.edges.at(0).empty()) return {};
        std::vector<bool> known(l_.function.vreg_count);
        known[key] = true;
        bool increment = false;
        std::vector<std::uint32_t> costs(back - h + 1);
        for (auto b = h + 1; b <= back; ++b) {
            const auto& block = bs[b];
            if (block.preds.empty() || block.succs.empty()) return {};
            auto& cost = costs[b - h];
            for (const auto p : block.preds) {
                if (p < h || p >= b) return {};
                if (p == block.preds.front())
                    cost = costs[p - h];
                else if (costs[p - h] != cost)
                    return {};
            }
            for (const auto s : block.succs)
                if (b == back ? s != h : (s <= b || s > back)) return {};
            for (const auto& phi : block.phis) {
                for (const auto v : phi.inputs)
                    if (!known[v.id]) return {};
                known[phi.def.id] = true;
            }
            for (std::size_t j = 0; j < block.insts.size(); ++j) {
                const auto& inst = block.insts[j];
                const auto& step = l_.steps[inst.opcode];
                if (inst.is_call) return {};
                if (step.kind == Kind::CounterAdd) {
                    if (step.imm > 64) return {};
                    cost += step.imm;
                    continue;
                }
                // Rematerialized unchanged slots for a deoptimization only.
                if (step.kind == Kind::EntryLoad) {
                    const auto& defs = alloc_.blocks[b].insts[j].defs;
                    if (defs.size() != 1 || defs[0].kind != mir::LocKind::FrameSlot || defs[0].index != step.index)
                        return {};
                    continue;
                }
                if (step.kind == Kind::Lift || step.kind == Kind::CompareBranch || step.kind == Kind::GuardCompare) {
                    const auto& op = f_.insts[step.inst].lifted;
                    if (op.op >= Opcode::ValueHash) return {};
                    if (b == back && step.kind == Kind::Lift && op.op == Opcode::Add && op.width == 64 &&
                        op.is_signed && step.b_constant && step.b_value == 1 && inst.uses.size() == 1 &&
                        inst.uses[0].vreg.id == count && inst.defs.size() == 1 &&
                        inst.defs[0].vreg.id == head.phis[1 - x].inputs[prev].id) {
                        increment = true;
                        continue;
                    }
                } else if (step.kind != Kind::Const && step.kind != Kind::Mask && step.kind != Kind::Branch)
                    return {};
                for (const auto& u : inst.uses)
                    if (!known[u.vreg.id]) return {};
                for (const auto& v : inst.defs)
                    known[v.vreg.id] = true;
            }
            // No writes to spill homes in the skipped path.
            const auto writes_frame = [](const auto& moves) {
                for (const auto& m : moves)
                    if (m.to.kind == mir::LocKind::FrameSlot) return true;
                return false;
            };
            for (const auto& edge : alloc_.blocks[b].edges)
                if (writes_frame(edge)) return {};
            for (const auto& ia : alloc_.blocks[b].insts)
                if (writes_frame(ia.before) || writes_frame(ia.after)) return {};
        }
        if (costs.back() > budget || !increment || !known[head.phis[x].inputs[prev].id] || costs.back() == 0 ||
            costs.back() > 8 || (costs.back() & (costs.back() - 1)))
            return {};
        // A single traversal cannot reuse its own result. Only allocate
        // a table if the exit has a path back to the preheader.
        std::vector<bool> seen(bs.size());
        std::vector<std::uint32_t> work{exit};
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (b == pre) return Recurrence{h, pre, exit, costs.back(), budget, check.b_value, k, c, spare[0], spare[1]};
            if (seen[b]) continue;
            seen[b] = true;
            for (const auto next : bs[b].succs) work.push_back(next);
        }
        return {};
    }

    // The extra words hold the table, starting key, starting trip count
    // and the exclusive high-water mark of the populated prefix. A zero
    // high-water mark also protects the null-table fallback.
    void memo_start() {
        a_.mov(S64, x64::rdi, context);
        a_.lea(S64, x64::rsi, Mem::at(x64::rsp, static_cast<std::int32_t>(frame_bytes_) + 8));
        a_.call(Mem::at(context, offsetof(t3::Context, reserve_trips)));
        a_.mov(S64, book(1), x64::rax);
        a_.mov(S64, book(4), Imm32{0});
    }
    void memo_head(const Recurrence& r) {
        const auto miss = a_.label();
        a_.alu(Alu::cmp, S64, r.key, book(4));
        a_.jcc(Cond::ae, miss);
        a_.mov(S64, r.table, book(1));
        a_.movzx(S32, scratch, S16, Mem::at(r.table, r.key, 2));
        a_.test(S32, scratch, scratch);
        a_.jcc(Cond::e, miss);
        // Keep all inputs intact on a miss, near overflow or near a step
        // limit. The original Budget and the terminal comparison still run.
        a_.lea(S64, r.temp, Mem::at(counter, scratch, r.cost));
        a_.alu(Alu::cmp, S64, r.temp, counter);
        a_.jcc(Cond::b, miss);
        a_.mov(S64, r.table, Mem::at(context, off::room));
        a_.alu(Alu::sub, S64, r.table, imm32(r.room));
        a_.jcc(Cond::b, miss);
        a_.alu(Alu::cmp, S64, r.temp, r.table);
        a_.jcc(Cond::a, miss);
        a_.alu(Alu::add, S64, scratch, r.tally);
        a_.jcc(Cond::o, miss);
        a_.mov(S64, r.tally, scratch);
        a_.mov(S64, counter, r.temp);
        a_.mov_constant(r.key, r.terminal);
        a_.bind(miss);
    }
    void memo_exit(const Recurrence& r) {
        const auto done = a_.label();
        a_.mov(S64, r.temp, book(2));
        a_.alu(Alu::cmp, S64, r.temp, imm32(trip_limit));
        a_.jcc(Cond::ae, done);
        a_.mov(S64, r.table, book(1));
        a_.test(S64, r.table, r.table);
        a_.jcc(Cond::e, done);
        a_.mov(S64, scratch, r.tally);
        a_.alu(Alu::sub, S64, scratch, book(3));
        a_.alu(Alu::cmp, S64, scratch, Imm32{65535});
        a_.jcc(Cond::a, done);
        a_.mov(S16, Mem::at(r.table, r.temp, 2), scratch);
        a_.alu(Alu::add, S64, r.temp, Imm32{1});
        a_.alu(Alu::cmp, S64, r.temp, book(4));
        a_.cmov(Cond::b, S64, r.temp, book(4));
        a_.mov(S64, book(4), r.temp);
        a_.bind(done);
    }

    // ---- small sequences ----------------------------------------------------

    void prologue() {
        a_.alu(Alu::sub, S64, x64::rsp, Imm32{static_cast<std::int32_t>(frame_bytes_)});
        if (probe_) {
            if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::cell_entries), Imm32{1});
            return;
        }
        // Whoever enters the code passes its program in the scratch register.
        a_.mov(S64, Mem::at(x64::rsp, static_cast<std::int32_t>(saved_program_)), scratch);
    }

    // The running activation's program into the context, for a helper that
    // reads it, with `t`; the stack is `pushed` bytes lower than the code's.
    void store_program(Gpr t, std::uint32_t pushed = 0) {
        a_.mov(S64, t, Mem::at(x64::rsp, displacement(std::uint64_t{saved_program_} + pushed)));
        a_.mov(S64, Mem::at(context, off::program), t);
    }

    // r &= mask(w).
    // r = the lanes of `run` of the value at `from`, from bit 0, the bits
    // above them zero.
    void gather_run(Gpr r, const mir::Location& from, const GatherRun& run) {
        const unsigned end = unsigned{run.first} + run.length;
        const unsigned lanes = run.lanes();
        if (run.repeat == 0) {
            load(r, from);
            if (run.first != 0) a_.shift(Shift::shr, S64, r, Imm8{run.first});
            if (end < 64) mask(r, run.length);
            return;
        }
        // The run's bits with the last of them at bit 63, then shifted down
        // arithmetically: the last bit fills every bit above the run's.
        if (run.first == 0 && run.length == 32) {
            a_.movsxd(r, rm(from));
        } else {
            load(r, from);
            if (end < 64) a_.shift(Shift::shl, S64, r, Imm8{static_cast<std::uint8_t>(64 - end)});
            a_.shift(Shift::sar, S64, r, Imm8{static_cast<std::uint8_t>(64 - run.length)});
        }
        mask(r, lanes);
    }

    void mask(Gpr r, unsigned w) {
        if (w >= 64) return;
        if (w == 32) {
            a_.mov(S32, r, r);
        } else if (w == 16) {
            a_.movzx(S32, r, S16, r);
        } else if (w == 8) {
            a_.movzx(S32, r, S8, r);
        } else if (w < 32) {
            a_.alu(Alu::and_, S32, r, imm32(lift::mask_of(w)));
        } else {
            a_.shift(Shift::shl, S64, r, Imm8{static_cast<std::uint8_t>(64 - w)});
            a_.shift(Shift::shr, S64, r, Imm8{static_cast<std::uint8_t>(64 - w)});
        }
    }

    // r = sign_extend(r, w) for r below 2^w.
    void sign_extend_fitting(Gpr r, unsigned w) {
        if (w >= 64) return;
        if (w == 32) {
            a_.movsxd(r, r);
        } else if (w == 16) {
            a_.movsx(S64, r, S16, r);
        } else if (w == 8) {
            a_.movsx(S64, r, S8, r);
        } else {
            a_.shift(Shift::shl, S64, r, Imm8{static_cast<std::uint8_t>(64 - w)});
            a_.shift(Shift::sar, S64, r, Imm8{static_cast<std::uint8_t>(64 - w)});
        }
    }

    // r = (r ^ s) - s with s = 2^(w - 1): lift::sign_extend of any value.
    void sign_extend_any(Gpr r, unsigned w) {
        if (w >= 64) return;
        const auto s = std::uint64_t{1} << (w - 1);
        if (simm32(s)) {
            a_.alu(Alu::xor_, S64, r, imm32(s));
            a_.alu(Alu::sub, S64, r, imm32(s));
        } else {
            a_.mov_constant(scratch, s);
            a_.alu(Alu::xor_, S64, r, scratch);
            a_.alu(Alu::sub, S64, r, scratch);
        }
    }

    void sign_extend(Gpr r, unsigned w, bool fits) {
        if (fits) sign_extend_fitting(r, w);
        else sign_extend_any(r, w);
    }

    // cmp r, value (64 bits), through r11 when it is no 32-bit immediate.
    void compare_constant(Gpr r, std::uint64_t value) {
        if (simm32(value)) {
            a_.alu(Alu::cmp, S64, r, imm32(value));
        } else {
            a_.mov_constant(scratch, value);
            a_.alu(Alu::cmp, S64, r, scratch);
        }
    }

    // Branches to `fail` unless lo <= r <= hi (signed).
    void range(Gpr r, std::int64_t lo, std::int64_t hi, Label fail) {
        compare_constant(r, static_cast<std::uint64_t>(hi));
        a_.jcc(Cond::g, fail);
        compare_constant(r, static_cast<std::uint64_t>(lo));
        a_.jcc(Cond::l, fail);
    }

    bool goes_back(std::uint32_t to) const { return place_[landing(to)] <= place_[block_]; }

    void branch(Cond cc, std::uint32_t taken, std::uint32_t other) {
        if (landing(other) == next_block_[block_]) {
            a_.jcc(cc, block_labels_[taken]);
        } else if (landing(taken) == next_block_[block_]) {
            a_.jcc(x64::invert(cc), block_labels_[other]);
        } else if (goes_back(other) && !goes_back(taken)) {
            // The way back into a loop is the one that is taken: as the
            // conditional jump it takes one instruction, not two.
            a_.jcc(x64::invert(cc), block_labels_[other]);
            a_.jmp(block_labels_[taken]);
            ++back_branches_;
        } else {
            a_.jcc(cc, block_labels_[taken]);
            a_.jmp(block_labels_[other]);
        }
    }

    // ---- stubs ----------------------------------------------------------------

    // The deoptimization stub of a check: it stores every value the frame
    // state names, from where the allocation keeps it at this instruction,
    // into the context's value array, then calls the deoptimization helper.
    // Checks with the same state, reason and locations share a stub.
    Label stub(const mir::Inst& inst, const mir::InstAllocation& ia,
               std::optional<t3::Reason> reason_override = std::nullopt) {
        const auto& step = l_.steps[inst.opcode];
        if (probe_) return failed_probe_;
        if (!step.undone.empty()) {
            // The result's register holds its first operand again before the
            // stub proper stores it.
            const auto again = state_stub(inst, ia, reason_override);
            const auto label = a_.label();
            const auto& in = f_.insts[step.inst].lifted;
            const auto inverse = in.op == lift::Opcode::Add ? Alu::sub : Alu::add;
            const auto size = in.width == 64 ? S64 : S32;
            const auto d = gpr(ia.defs[0]);
            const auto y = step.undo_with == t3::none ? std::nullopt : std::optional(ia.state_uses.at(step.undo_with));
            cold_.push_back([this, label, again, inverse, size, d, y, b = step.b_value] {
                a_.bind(label);
                if (!y) a_.alu(inverse, size, d, imm32(b));
                else if (in_register(*y)) a_.alu(inverse, size, d, gpr(*y));
                else a_.alu(inverse, size, d, memory(*y));
                a_.jmp(again);
            });
            return label;
        }
        return state_stub(inst, ia, reason_override);
    }

    Label state_stub(const mir::Inst& inst, const mir::InstAllocation& ia, std::optional<t3::Reason> reason_override) {
        const auto& step = l_.steps[inst.opcode];
        if (step.state == t3::none) throw EmitError("a check without a frame state");
        auto reason = reason_override ? static_cast<std::uint8_t>(*reason_override) : step.reason;
#ifdef NEURA_TEST_FRAME_HOOKS
        if (step.inst != t3::none && f_.insts[step.inst].op == t3::Op::Lift && (f_.insts[step.inst].flags & t3::Kept) != 0) {
            reason = static_cast<std::uint8_t>(t3::Reason::Kept);
        }
#endif
        // Each value with its location and whether that is an XMM register.
        struct Named {
            mir::Location location;
            std::uint32_t value;
            bool xmm;
        };
        std::vector<Named> values;
        for (const auto& [use, value] : step.state_values) {
            values.push_back({ia.state_uses.at(use), value, inst.state_uses.at(use).vreg.cls == mir::RegClass::Xmm});
        }
        for (const auto value : step.undone) values.push_back({ia.defs[0], value, false});
        std::vector<std::uint64_t> key{step.state, reason, pending_};
        for (const auto& named : values) {
            key.push_back(named.value);
            key.push_back((static_cast<std::uint64_t>(named.xmm) << 40) |
                          (static_cast<std::uint64_t>(named.location.kind) << 32) | named.location.index);
        }
        const auto constants = step.state_constants;
        const auto pending = pending_;
        if (const auto found = stubs_.find(key); found != stubs_.end()) return found->second;
        const auto label = a_.label();
        stubs_.emplace(std::move(key), label);
        const auto blocks = f_.states[step.state].blocks;
        // A state of more than a few values is a table the unit's one
        // decoder reads (stub_decoder): four bytes a value in place of a
        // store of seven, or a load and a store of fifteen. Stubs that
        // differ only in their reason or pending steps share a table; the
        // stub pushes those two as one word (the reason in its low byte).
        if (values.size() >= min_table_values) {
            // The table as its words: the state and the value that takes C
            // (32 bits each), the two counts (16 each), a value and its
            // place per named value (16 each), then a value (32) and its
            // bits (64) per constant.
            std::vector<std::uint64_t> table{step.state, blocks, values.size(), constants.size()};
            bool fits = pending <= 0x7FFFFFULL && values.size() <= 0xFFFF &&
                        constants.size() <= 0xFFFF && spill_base_ % 8 == 0;
            for (const auto& named : values) {
                // Where the decoder finds the value, in words: from its
                // stack pointer (the saved registers, the stub's word,
                // then this code's stack), or below zero from the frame
                // register.
                std::int64_t where = 0;
                switch (named.location.kind) {
                case mir::LocKind::Reg: where = (named.xmm ? 16 : 0) + std::int64_t{named.location.index}; break;
                case mir::LocKind::Stack:
                    where = saved_words + 1 + spill_base_ / 8 + std::int64_t{named.location.index};
                    break;
                case mir::LocKind::FrameSlot: where = -1 - std::int64_t{named.location.index}; break;
                }
                fits = fits && named.value <= 0xFFFF && where >= -0x8000 && where <= 0x7FFF;
                table.push_back(named.value);
                table.push_back(static_cast<std::uint16_t>(static_cast<std::int16_t>(where)));
            }
            // Flags use the same four-byte format as register values.
            // Neither rsp nor the decoder's scratch can hold a live value.
            for (const auto& [value, bits] : constants) {
                if (bits > 1 || value > 0xFFFF) continue;
                table.push_back(value);
                table.push_back(bits ? scratch.n : x64::rsp.n);
                ++table[2];
                --table[3];
            }
            fits = fits && table[2] <= 0xFFFF;
            for (const auto& [value, bits] : constants) {
                if (bits <= 1 && value <= 0xFFFF) continue;
                table.push_back(value);
                table.push_back(bits);
            }
            if (fits) {
                auto found = tables_.find(table);
                if (found == tables_.end()) {
                    const auto data = a_.label();
                    found = tables_.emplace(table, data).first;
                    data_.push_back([this, data, table = std::move(table)] {
                        a_.bind(data);
                        a_.data32(static_cast<std::uint32_t>(table[0]));
                        a_.data32(static_cast<std::uint32_t>(table[1]));
                        a_.data16(static_cast<std::uint16_t>(table[2]));
                        a_.data16(static_cast<std::uint16_t>(table[3]));
                        std::size_t i = 4;
                        for (std::uint64_t k = 0; k < 2 * table[2]; ++k) a_.data16(static_cast<std::uint16_t>(table[i++]));
                        for (std::uint64_t k = 0; k < table[3]; ++k) {
                            a_.data32(static_cast<std::uint32_t>(table[i++]));
                            a_.data64(table[i++]);
                        }
                    });
                }
                if (!have_decoder_) {
                    decoder_ = a_.label();
                    have_decoder_ = true;
                }
                const auto data = found->second;
                const auto decoder = decoder_;
                cold_.push_back([this, label, data, decoder, pending, reason] {
                    a_.bind(label);
                    a_.alu(Alu::sub, S64, x64::rsp, Imm32{8});
                    a_.mov(S64, Mem::at(x64::rsp), Imm32{static_cast<std::int32_t>((pending << 8) | reason)});
                    a_.lea(S64, scratch, Mem::rip_relative(data));
                    a_.jmp(decoder);
                });
                return label;
            }
        }
        const auto tail = tail_for(step.state, reason);
        cold_.push_back([this, label, tail, blocks, values, constants, pending] {
            a_.bind(label);
            a_.mov(S64, scratch, Mem::at(context, off::values));
            const auto at = [&](std::uint32_t value) { return Mem::at(scratch, displacement(8ULL * value)); };
            for (const auto& named : values) {
                if (!in_register(named.location)) continue;
                if (named.xmm) a_.movs(Prec::dbl, at(named.value), xmm(named.location));
                else a_.mov(S64, at(named.value), gpr(named.location));
            }
            // C: r12 and the steps not yet added to it.
            if (pending == 0) {
                a_.mov(S64, at(blocks), counter);
            } else {
                a_.lea(S64, x64::rax, Mem::at(counter, displacement(pending)));
                a_.mov(S64, at(blocks), x64::rax);
            }
            for (const auto& named : values) {
                if (in_register(named.location)) continue;
                a_.mov(S64, x64::rax, memory(named.location));
                a_.mov(S64, at(named.value), x64::rax);
            }
            for (const auto& [value, bits] : constants) {
                if (simm32(bits)) {
                    a_.mov(S64, at(value), imm32(bits));
                } else {
                    a_.mov_constant(x64::rax, bits);
                    a_.mov(S64, at(value), x64::rax);
                }
            }
            a_.jmp(tail);
        });
        return label;
    }

    static constexpr std::size_t min_table_values = 5;
    static constexpr std::int32_t saved_words = 32;  // sixteen general registers, sixteen XMM
    std::map<std::vector<std::uint64_t>, Label> tables_;  // by a table's words (stub)
    Label decoder_;
    bool have_decoder_ = false;
    Label renewal_;
    bool have_renewal_ = false;

    // The unit's one decoder of stub tables, entered with the table's
    // address in the scratch register, the stub's word (its pending steps
    // above its reason's byte) on the stack, and every other register as the
    // check left it. It does what a stub's own code does: every named value into the
    // context's value array, C, the constants, then the deoptimization
    // helper with the table's state and the reason.
    void stub_decoder() {
        const auto table = scratch, array = x64::rdi, at = x64::rsi, left = x64::rcx, value = x64::rax,
                   word = x64::rdx;
        const auto header = [&](std::int32_t offset) { return Mem::at(table, offset); };
        a_.bind(decoder_);
        a_.alu(Alu::sub, S64, x64::rsp, Imm32{8 * saved_words});
        for (std::uint8_t r = 0; r < 16; ++r) {
            if (Gpr{r} == x64::rsp || Gpr{r} == scratch) continue;
            a_.mov(S64, Mem::at(x64::rsp, 8 * r), Gpr{r});
        }
        a_.mov(S64, Mem::at(x64::rsp, 8 * x64::rsp.n), Imm32{0});
        a_.mov(S64, Mem::at(x64::rsp, 8 * scratch.n), Imm32{1});
        for (std::uint8_t r = 0; r < 16; ++r) a_.movs(Prec::dbl, Mem::at(x64::rsp, 8 * (16 + r)), Xmm{r});
        a_.mov(S64, array, Mem::at(context, off::values));
        a_.lea(S64, at, header(12));
        a_.movzx(S32, left, S16, Rm(header(8)));
        const auto values = a_.label(), from_frame = a_.label(), store = a_.label(), values_done = a_.label();
        a_.test(S32, left, left);
        a_.jcc(Cond::e, values_done);
        a_.bind(values);
        a_.movzx(S32, value, S16, Rm(Mem::at(at, 0)));
        a_.movsx(S64, word, S16, Rm(Mem::at(at, 2)));
        a_.test(S64, word, word);
        a_.jcc(Cond::s, from_frame);
        a_.mov(S64, word, Mem::at(x64::rsp, word, 8, 0));
        a_.jmp(store);
        a_.bind(from_frame);
        a_.not_(S64, Rm(word));
        a_.mov(S64, word, Mem::at(frame, word, 8, 0));
        a_.bind(store);
        a_.mov(S64, Mem::at(array, value, 8, 0), word);
        a_.alu(Alu::add, S64, at, Imm32{4});
        a_.alu(Alu::sub, S32, left, Imm32{1});
        a_.jcc(Cond::ne, values);
        a_.bind(values_done);
        // C: r12 and the steps not yet added to it.
        a_.mov(S64, value, Mem::at(x64::rsp, 8 * saved_words));
        a_.shift(Shift::shr, S64, Rm(value), Imm8{8});
        a_.alu(Alu::add, S64, value, counter);
        a_.mov(S32, word, header(4));
        a_.mov(S64, Mem::at(array, word, 8, 0), value);
        const auto constants = a_.label(), constants_done = a_.label();
        a_.movzx(S32, left, S16, Rm(header(10)));
        a_.test(S32, left, left);
        a_.jcc(Cond::e, constants_done);
        a_.bind(constants);
        a_.mov(S32, value, Mem::at(at, 0));
        a_.mov(S64, word, Mem::at(at, 4));
        a_.mov(S64, Mem::at(array, value, 8, 0), word);
        a_.alu(Alu::add, S64, at, Imm32{12});
        a_.alu(Alu::sub, S32, left, Imm32{1});
        a_.jcc(Cond::ne, constants);
        a_.bind(constants_done);
        a_.movzx(S32, x64::rdx, S8, Rm(Mem::at(x64::rsp, 8 * saved_words)));
        a_.alu(Alu::add, S64, x64::rsp, Imm32{8 * (saved_words + 1)});
        sync_frames();
        store_program(value);
        a_.mov(S64, x64::rdi, context);
        a_.mov(S32, x64::rsi, header(0));
        a_.call(Mem::at(context, off::deoptimize));
        a_.mov(S64, frame, Mem::at(context, off::slots));
        a_.mov(S32, x64::rcx, imm32(static_cast<std::uint32_t>(t3::Outcome::Deopt)));
        a_.jmp(ret_outcome_);
    }

    Label tail_for(std::uint32_t state, std::uint32_t reason) {
        const auto key = std::make_pair(state, reason);
        const auto found = tails_.find(key);
        if (found != tails_.end()) return found->second;
        const auto label = a_.label();
        tails_.emplace(key, label);
        return label;
    }

    // The context's K = uses[index] when the instruction has it (a function
    // with inline kernels), before a helper, a call, a return or a leave;
    // the room, which is for C with the context's K taken off, loses the
    // kernel steps charged since (a callee entered without a flush, or a
    // caller returned to, compares C + P with it).
    void store_kernel_steps(const mir::InstAllocation& ia, std::size_t index) {
        if (index >= ia.uses.size()) return;
        const auto& location = ia.uses[index];
        a_.mov(S64, scratch, Mem::at(context, off::K));
        if (in_register(location)) {
            a_.alu(Alu::sub, S64, scratch, gpr(location));
            a_.alu(Alu::add, S64, Mem::at(context, off::room), scratch);
            a_.mov(S64, Mem::at(context, off::K), gpr(location));
        } else {
            a_.alu(Alu::sub, S64, scratch, memory(location));
            a_.alu(Alu::add, S64, Mem::at(context, off::room), scratch);
            a_.mov(S64, scratch, memory(location));
            a_.mov(S64, Mem::at(context, off::K), scratch);
        }
    }

    // To `fail` unless the count in `scratch` is within the room, which for
    // the Tasks variant holds the steps and the polls (t3::packed::fits).
    void check_room(Label fail) {
        if (t3::task_variant(f_.variant)) {
            a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::room));
            a_.jcc(Cond::ns, fail);
            a_.test(S32, scratch, imm32(t3::packed::guard));
            a_.jcc(Cond::e, fail);
            return;
        }
        a_.alu(Alu::cmp, S64, scratch, Mem::at(context, off::room));
        a_.jcc(Cond::a, fail);
    }

    // Whether a Budget asks for more room before it deoptimizes: the code of
    // an ordinary run. A probe writes no counter.
    bool renews_room() const { return !probe_ && t3::fast_calls(f_.variant); }

    // Where a Budget that does not fit goes (cold): C, and K when `kernel`
    // holds it, into the context, then t3::Context::HeapFunctions::renew_room.
    // With more room the Budget, whose code starts here, is tested again;
    // else `fail`. The clock is not read twice at a step, so the second
    // failure of a Budget deoptimizes.
    // `turns`: a register with the steps of a TextRun, which are to fit
    // besides `ahead`, up to 1024; where they are more than a reading gives
    // them, none is made.
    Label renew_room(const mir::Location* kernel, Label fail, std::optional<Gpr> turns = std::nullopt,
                     std::uint64_t ahead = 0) {
        const auto again = a_.label(), full = a_.label();
        a_.bind(again);
        if (!have_renewal_) {
            renewal_ = a_.label();
            have_renewal_ = true;
        }
        const auto steps = kernel ? std::optional<Gpr>(gpr(*kernel)) : std::nullopt;
        cold_.push_back([this, again, full, fail, steps, turns, ahead, pending = pending_] {
            a_.bind(full);
            if (turns) {
                a_.alu(Alu::cmp, S64, *turns, imm32(nvm::tier3::append_run_clock_interval - nvm::tier3::clock_interval - ahead));
                a_.jcc(Cond::a, fail);
            }
            if (steps) {
                // The room is for C with the context's K taken off: it goes
                // with K, for code that goes on without more room.
                a_.mov(S64, scratch, Mem::at(context, off::K));
                a_.alu(Alu::sub, S64, scratch, *steps);
                a_.alu(Alu::add, S64, Mem::at(context, off::room), scratch);
                a_.mov(S64, Mem::at(context, off::K), *steps);
            }
            if (pending == 0) {
                a_.mov(S64, Mem::at(context, off::C), counter);
            } else {
                a_.lea(S64, scratch, Mem::at(counter, displacement(pending)));
                a_.mov(S64, Mem::at(context, off::C), scratch);
            }
            if (turns) {
                a_.lea(S64, scratch, Mem::at(*turns, displacement(ahead)));
                a_.mov(S64, Mem::at(context, off::run_steps), scratch);
            }
            // The executor credits the steps to the context's program.
            store_program(scratch);
            a_.call(renewal_);
            a_.jcc(Cond::ne, again);
            a_.jmp(fail);
        });
        return full;
    }

    // The unit's one call of renew_room, with every allocatable register
    // kept: "not equal" when there is more room. Its own return address and
    // the eight registers leave the stack 8 bytes short of aligned.
    void room_renewal() {
        static constexpr Gpr saved[] = {x64::rax, x64::rcx, x64::rdx, x64::rsi, x64::rdi, x64::r8, x64::r9, x64::r10};
        a_.bind(renewal_);
        for (const auto r : saved) a_.push(r);
        a_.alu(Alu::sub, S64, x64::rsp, Imm32{136});
        for (std::uint8_t x = 0; x < 15; ++x) a_.movs(Prec::dbl, Mem::at(x64::rsp, 8 * x), Xmm{x});
        a_.mov(S64, x64::rdi, context);
        a_.call(Mem::at(context, off::renew_room));
        for (std::uint8_t x = 0; x < 15; ++x) a_.movs(Prec::dbl, Xmm{x}, Mem::at(x64::rsp, 8 * x));
        a_.test(S64, x64::rax, x64::rax);
        // Neither lea nor pop changes the flags.
        a_.lea(S64, x64::rsp, Mem::at(x64::rsp, 136));
        for (auto i = std::size(saved); i > 0; --i) a_.pop(saved[i - 1]);
        a_.ret();
    }

    // The cells of this function's frame off the live cells, as it is popped
    // (Tasks variant), and the peak they reached before. `scratch` is
    // destroyed.
    void leave_cells(std::uint64_t cells) {
        const auto kept = a_.label();
        a_.push(x64::rax);
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::live_cells));
        a_.mov(S64, x64::rax, Mem::at(scratch));
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::peak_cells));
        a_.alu(Alu::cmp, S64, Mem::at(scratch), x64::rax);
        a_.jcc(Cond::ae, kept);
        a_.mov(S64, Mem::at(scratch), x64::rax);
        a_.bind(kept);
        a_.pop(x64::rax);
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::live_cells));
        a_.alu(Alu::sub, S64, Mem::at(scratch), imm32(cells));
        if (!f_.check_peak) return;
        // NEURA_TIER3_VERIFY=1 or =code: the peak just taken is not below the most
        // cells there were (t3::Context::most_cells).
        const auto taken = a_.label();
        a_.push(x64::rax);
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::most_cells));
        a_.mov(S64, x64::rax, Mem::at(scratch));
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::peak_cells));
        a_.alu(Alu::cmp, S64, x64::rax, Mem::at(scratch));
        a_.pop(x64::rax);
        a_.jcc(Cond::be, taken);
        a_.mov(S64, x64::rdi, context);
        a_.call(Mem::at(context, nvm::tier3::offsets::check_peak));  // does not return
        a_.bind(taken);
    }

    // value = Canon(value) in `width` bits: ucomis finds a NaN (unordered
    // with itself), and the cold fix loads the canonical NaN.
    void canonicalize(Xmm value, unsigned width) {
        const auto fix = a_.label();
        const auto back = a_.label();
        a_.ucomis(width == 32 ? Prec::single : Prec::dbl, value, value);
        a_.jcc(Cond::p, fix);
        a_.bind(back);
        cold_.push_back([this, fix, back, value, width] {
            a_.bind(fix);
            a_.movs(Prec::dbl, value, constant(width == 32 ? canonical_nan32 : canonical_nan64));
            a_.jmp(back);
        });
    }

    // A Canon that settles an Unsettled store as well: one test of both
    // values, unordered when either is a NaN. The cold code asks which, and
    // writes the store's cell again.
    void settle(const Step& step, const mir::InstAllocation& ia) {
        const auto value = xmm(ia.defs[0]);
        const auto stored = xmm(ia.uses[1]);
        const auto precision = step.width == 32 ? Prec::single : Prec::dbl;
        const auto fix = a_.label();
        const auto back = a_.label();
        a_.ucomis(precision, value, stored);
        a_.jcc(Cond::p, fix);
        a_.bind(back);
        cold_.push_back([this, fix, back, value, stored, precision, width = step.width, settles = step.settles, ia] {
            const auto& late = f_.insts[settles];
            const auto canonical = width == 32 ? canonical_nan32 : canonical_nan64;
            const auto second = a_.label();
            a_.bind(fix);
            a_.ucomis(precision, stored, stored);
            a_.jcc(Cond::np, second);
            a_.mov_constant(scratch, canonical);
            const bool field_store = late.op == t3::Op::StoreField;
            const auto bytes = field_store ? 8U : static_cast<unsigned>(late.imm);
            const auto base = gpr(ia.uses[2]);
            a_.mov(width_size(bytes), field_store ? field(base, late.imm, late.aux) : Mem::at(base, gpr(ia.uses[3]), bytes, 0), scratch);
            a_.bind(second);
            a_.ucomis(precision, value, value);
            a_.jcc(Cond::np, back);
            a_.movs(Prec::dbl, value, constant(canonical));
            a_.jmp(back);
        });
    }

    // ---- helper calls ---------------------------------------------------------

    void discard_object_limit() {
        a_.mov(S64, Mem::at(context, off::object_limit), Imm32{0});
    }

    // With native frames: the frames past the stack's innermost one written
    // to it (t3::Context::sync_frames) when the frame register is past it,
    // keeping every register a helper's arguments use. rsp is aligned.
    void sync_frames() {
        if (!native_frames_) return;
        const auto cold = a_.label();
        const auto back = a_.label();
        // Every caller-saved register (a helper's arguments, the stub
        // decoder's table), on a stack aligned for the call: the deoptimize
        // paths run with words pushed.
        const auto body = [this] {
            // One native frame (the usual case): its header written here, as
            // FrameStack::set_native writes it, when the stack has room
            // for it. The call's checks have counted it against the frame
            // limit and the arena.
            const auto full = a_.label(), written = a_.label();
            const auto record = x64::rax, size = x64::rcx, base = x64::rdx, header = x64::rdi, t = x64::rsi,
                       link = x64::r8, at = x64::r9;
            static constexpr Gpr used[] = {x64::rax, x64::rcx, x64::rdx, x64::rdi, x64::rsi, x64::r8, x64::r9};
            for (const auto r : used) a_.push(r);
            a_.mov(S64, t, Mem::at(frame, -16));
            a_.alu(Alu::cmp, S64, t, Mem::at(context, off::slots));
            a_.jcc(Cond::ne, full);
            a_.mov(S64, record, Mem::at(context, off::frames));
            a_.mov(S64, size, Mem::at(record, frame_off::size));
            a_.alu(Alu::cmp, S64, size, Mem::at(record, frame_off::capacity));
            a_.jcc(Cond::ae, full);
            a_.mov(S64, base, frame);
            a_.alu(Alu::sub, S64, base, Mem::at(record, frame_off::slots));
            a_.shift(Shift::shr, S64, base, Imm8{3});
            a_.lea(S64, header, Mem::at(size, size, 4));
            a_.shift(Shift::shl, S64, header, Imm8{3});
            a_.alu(Alu::add, S64, header, Mem::at(record, frame_off::headers));
            a_.mov(S64, link, Mem::at(frame, -8));
            a_.mov(S32, t, Mem::at(link, 0));
            a_.mov(S32, Mem::at(header, frame_off::function), t);
            // The innermost block is in the caller's header, where the
            // context's block points; the caller's own is in the link.
            a_.mov(S64, at, Mem::at(context, off::block));
            a_.mov(S32, t, Mem::at(at));
            a_.mov(S32, Mem::at(header, frame_off::block), t);
            a_.mov(S32, t, Mem::at(link, 16));
            a_.mov(S32, Mem::at(at), t);
            a_.mov(S32, t, Mem::at(link, 8));
            a_.mov(S32, Mem::at(header, frame_off::return_slot), t);
            a_.mov(S32, t, Mem::at(link, 12));
            a_.mov(S32, Mem::at(header, frame_off::return_block), t);
            a_.mov(S64, Mem::at(header, frame_off::base), base);
            a_.mov(S8, Mem::at(header, frame_off::boundary), Imm32{0});
            a_.mov(S64, t, Mem::at(link, 24));
            a_.mov(S64, Mem::at(header, frame_off::called_from), t);
            a_.alu(Alu::add, S64, size, Imm32{1});
            a_.mov(S64, Mem::at(record, frame_off::size), size);
            a_.mov(S32, t, Mem::at(link, 4));
            a_.alu(Alu::add, S64, t, base);
            a_.mov(S64, Mem::at(record, frame_off::slot_size), t);
            a_.mov(S64, Mem::at(context, off::slots), frame);
            a_.mov(S64, t, Mem::at(record, frame_off::initialized));
            a_.alu(Alu::add, S64, t, base);
            a_.mov(S64, Mem::at(context, off::flags), t);
            a_.lea(S64, t, Mem::at(header, frame_off::block));
            a_.mov(S64, Mem::at(context, off::block), t);
            a_.jmp(written);
            a_.bind(full);
            for (auto i = std::size(used); i-- > 0;) a_.pop(used[i]);
            static constexpr Gpr kept[] = {x64::rdi, x64::rsi, x64::rdx, x64::rcx, x64::r8,
                                           x64::r9,  x64::rax, x64::r10, x64::r11, x64::r11};
            const auto done = a_.label();
            a_.push(x64::rbp);
            a_.mov(S64, x64::rbp, x64::rsp);
            a_.alu(Alu::and_, S64, x64::rsp, Imm32{-16});
            for (const auto r : kept) a_.push(r);
            a_.mov(S64, Mem::at(context, off::native_frame), frame);
            a_.mov(S64, x64::rdi, context);
            a_.call(Mem::at(context, off::sync_frames));
            for (auto i = std::size(kept); i-- > 0;) a_.pop(kept[i]);
            a_.mov(S64, x64::rsp, x64::rbp);
            a_.pop(x64::rbp);
            a_.jmp(done);
            a_.bind(written);
            for (auto i = std::size(used); i-- > 0;) a_.pop(used[i]);
            a_.bind(done);
        };
        a_.alu(Alu::cmp, S64, frame, Mem::at(context, off::slots));
        if (cold_emitted_) {
            // Already in the cold code (a deoptimization tail): in line.
            a_.jcc(Cond::e, back);
            body();
            a_.bind(back);
            return;
        }
        a_.jcc(Cond::ne, cold);
        a_.bind(back);
        cold_.push_back([this, cold, back, body] {
            a_.bind(cold);
            body();
            a_.jmp(back);
        });
    }

    // The address of the initialized flag of the slot at `at` bytes from the
    // frame register, in `d`.
    void native_flags(Gpr d) {
        a_.mov(S64, d, frame);
        a_.shift(Shift::shr, S64, d, Imm8{3});
        a_.alu(Alu::add, S64, d, Mem::at(context, off::flag_bias));
    }

    // The address of the running frame's initialized flags, in `d`. The
    // context's are those of the stack's innermost frame, which a native
    // frame is past.
    void frame_flags(Gpr d) {
        if (native_frames_) native_flags(d);
        else a_.mov(S64, d, Mem::at(context, off::flags));
    }

    void call_helper(std::int32_t offset, std::uint32_t pushed = 0) {
        // A helper can collect, recycle pages, or change the cell count.
        // Direct native calls share the allowance with the caller.
        if (offset != off::evaluate && offset != off::check_reference && offset != off::enter && offset != off::check_heap)
            discard_object_limit();
        // The enter helper runs with the callee's frame pushed (and the
        // native frames written before the push). The fast-op helper reads
        // no frame and leaves the context's frame fields, collects nothing,
        // and fails only by returning 0: native frames stay as they are.
        // So does the one for storage regions, which only reads the links,
        // and the one that grows a list into a block at hand.
        const bool frameless = native_frames_ && (offset == off::fast_op || offset == off::region_op ||
                                                  offset == off::try_grow_list);
        if (offset != off::enter && !frameless) sync_frames();
        if (offset != off::check_reference && offset != off::set_element && offset != off::check_heap &&
            offset != off::grow_list && offset != off::fast_op && offset != off::try_grow_list) {
            store_program(scratch, pushed);
        }
        a_.call(Mem::at(context, offset));
        // A push or pop may have moved the frame arenas.
        if (!frameless) a_.mov(S64, frame, Mem::at(context, off::slots));
    }

    void store_arguments(const mir::Inst& inst, const mir::InstAllocation& ia, std::size_t first, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const auto& location = ia.uses[first + i];
            const auto to = Mem::at(x64::rsp, static_cast<std::int32_t>(8 * i));
            if (in_register(location) && inst.uses[first + i].vreg.cls == mir::RegClass::Xmm) {
                a_.movs(Prec::dbl, to, xmm(location));
            } else if (in_register(location)) {
                a_.mov(S64, to, gpr(location));
            } else {
                a_.mov(S64, scratch, memory(location));
                a_.mov(S64, to, scratch);
            }
        }
    }

    // Branches to the slow path unless the status is Ok; the slow path goes
    // to `fault` for Fault (when given) and to the ending of any other status.
    void check_status(Label fault, bool has_fault) {
        const auto slow = a_.label();
        a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
        a_.jcc(Cond::ne, slow);
        cold_.push_back([this, slow, fault, has_fault] {
            a_.bind(slow);
            const auto status = Mem::at(context, off::status);
            if (has_fault) {
                a_.alu(Alu::cmp, S32, status, imm32(static_cast<std::uint32_t>(t3::NativeStatus::Fault)));
                a_.jcc(Cond::e, fault);
            }
            a_.alu(Alu::cmp, S32, status, imm32(static_cast<std::uint32_t>(t3::NativeStatus::Trapped)));
            a_.jcc(Cond::e, trapped_exit_);
            a_.alu(Alu::cmp, S32, status, imm32(static_cast<std::uint32_t>(t3::NativeStatus::Left)));
            a_.jcc(Cond::e, left_exit_);
            a_.jmp(exception_exit_);
        });
    }

    // A call inside an instruction must preserve every allocatable register
    // the ABI allows it to destroy. Keep the result in scratch.
    template<typename EmitCall>
    void preserving_registers(EmitCall emit_call) {
        static constexpr Gpr saved[] = {x64::rax, x64::rcx, x64::rdx, x64::rsi, x64::rdi, x64::r8, x64::r9, x64::r10};
        for (const auto r : saved) a_.push(r);
        // And xmm0-xmm14, which hold floats (8 bytes each; 128 keeps rsp
        // aligned).
        a_.alu(Alu::sub, S64, x64::rsp, Imm32{128});
        for (std::uint8_t x = 0; x < 15; ++x) a_.movs(Prec::dbl, Mem::at(x64::rsp, 8 * x), Xmm{x});
        emit_call(static_cast<std::uint32_t>(8 * std::size(saved) + 128));
        a_.mov(S64, scratch, x64::rax);
        for (std::uint8_t x = 0; x < 15; ++x) a_.movs(Prec::dbl, Xmm{x}, Mem::at(x64::rsp, 8 * x));
        a_.alu(Alu::add, S64, x64::rsp, Imm32{128});
        for (auto i = std::size(saved); i > 0; --i) a_.pop(saved[i - 1]);
    }

    // lift::evaluate of IR instruction `inst`, or `fail` when its check
    // fails and the instruction is checked.
    void call_evaluate(std::uint32_t inst, const Gpr* a, const Gpr* b, Gpr result, const Label* fail) {
        preserving_registers([&](std::uint32_t pushed) {
            if (b) a_.mov(S64, scratch, *b);
            if (a) a_.mov(S64, x64::rdx, *a);
            if (b) a_.mov(S64, x64::rcx, scratch);
            a_.mov(S32, x64::rsi, imm32(inst));
            a_.mov(S64, x64::rdi, context);
            call_helper(off::evaluate, pushed);
        });
        if (fail) {
            a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
            a_.jcc(Cond::ne, *fail);
        }
        a_.mov(S64, result, scratch);
    }

    // ---- instructions ---------------------------------------------------------

    bool count_operations_ = [] {
        const auto* mode = std::getenv("NEURA_TIER3_COUNTS");
        return mode && std::string_view(mode) == "1";
    }();

    // Whether to add to the statistics-only counters: when the cache
    // records statistics, and for NEURA_TIER3_COUNTS, which prints them.
    bool counting() const { return f_.count_native || count_operations_; }

    void count_operation(const Step& step) {
        using Counts = t3::Context::Operations;
        std::int32_t offset;
        switch (step.kind) {
        case Kind::Helper: offset = offsetof(Counts, helper); break;
        case Kind::FastOp: offset = offsetof(Counts, fast_op); break;
        case Kind::Lookup: offset = offsetof(Counts, lookup); break;
        case Kind::AllocObject: offset = offsetof(Counts, allocate); break;
        case Kind::Append:
        case Kind::StoreField:
        case Kind::StoreElement:
            if (!step.ref_write) return;
            offset = offsetof(Counts, barrier);
            break;
        default: return;
        }
        a_.alu(Alu::add, S64, Mem::at(context, static_cast<std::int32_t>(offsetof(t3::Context, operations)) + offset),
               Imm32{1});
    }

    void emit(const mir::Inst& inst, const mir::InstAllocation& ia) {
        const auto& step = l_.steps[inst.opcode];
        if (count_operations_) count_operation(step);
        if (reads_counter(step.kind)) materialize();
        switch (step.kind) {
        case Kind::Const:
            if (inst.defs[0].vreg.cls == mir::RegClass::Xmm) {
                const auto d = xmm(ia.defs[0]);
                if (step.imm == 0) a_.xorpd(d, d);
                else a_.movs(Prec::dbl, d, constant(step.imm));
                return;
            }
            a_.mov_constant(gpr(ia.defs[0]), step.imm);
            return;
        case Kind::Convert: {
            const bool to_xmm = inst.defs[0].vreg.cls == mir::RegClass::Xmm;
            if (to_xmm) {
                if (step.width == 32) a_.movd(xmm(ia.defs[0]), gpr(ia.uses[0]));
                else a_.movq(xmm(ia.defs[0]), gpr(ia.uses[0]));
            } else {
                if (step.width == 32) a_.movd(gpr(ia.defs[0]), xmm(ia.uses[0]));
                else a_.movq(gpr(ia.defs[0]), xmm(ia.uses[0]));
            }
            return;
        }
        case Kind::KernelLoad: a_.mov(S64, gpr(ia.defs[0]), Mem::at(context, off::K)); return;
        case Kind::KernelAdd: {
            const auto d = gpr(ia.defs[0]);
            if (simm32(step.imm)) {
                a_.alu(Alu::add, S64, d, imm32(step.imm));
            } else {
                a_.mov_constant(scratch, step.imm);
                a_.alu(Alu::add, S64, d, scratch);
            }
            return;
        }
        case Kind::Canon:
            if (step.settles != t3::none) settle(step, ia);
            else canonicalize(xmm(ia.defs[0]), step.width);
            return;
        case Kind::Sqrt: {
            const auto d = xmm(ia.defs[0]);
            a_.arith(x64::Fp::sqrt, Prec::dbl, d, xmm_rm(ia.uses[0]));
            if (step.checked) canonicalize(d, 64);
            return;
        }
        case Kind::Abs:
            a_.andpd(xmm(ia.defs[0]), constant(step.width == 32 ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL));
            return;
        case Kind::RotateRight:
        {
            const auto size = step.width == 32 ? S32 : S64;
            const auto count = Imm8{static_cast<std::uint8_t>(step.imm)};
            // Another register than the operand's only where there is rorx.
            if (gpr(ia.defs[0]) == gpr(ia.uses[0])) a_.shift(Shift::ror, size, gpr(ia.defs[0]), count);
            else a_.rorx(size, gpr(ia.defs[0]), gpr(ia.uses[0]), count);
            return;
        }
        case Kind::AndNot: a_.andn(S64, gpr(ia.defs[0]), gpr(ia.uses[0]), gpr(ia.uses[1])); return;
        case Kind::RunConst: {
            const auto d = gpr(ia.defs[0]);
            a_.mov(S64, d, Mem::at(context, off::run_constants));
            a_.mov(S64, d, Mem::at(d, displacement(8ULL * step.index)));
            mask(d, step.width);
            return;
        }
        case Kind::HostReady: {
            const auto d = gpr(ia.defs[0]);
            a_.mov(S64, d, Mem::at(context, off::host_ready));
            a_.movzx(S32, d, S8, Rm(Mem::at(d, displacement(step.index))));
            return;
        }
        case Kind::EntryLoad: {
            if (probe_ && register_argument_ && step.index == 0) {
                const auto& to = ia.defs.front();
                if (in_register(to)) a_.mov(S64, gpr(to), scratch);
                else a_.mov(S64, memory(to), scratch);
                return;
            }
            // A recursive probe only enters a fresh frame. Its nonparameter
            // slots are uninitialized and have no caller argument word.
            if (probe_ && step.index >= f_.parameter_count) {
                const auto& out = ia.defs.front();
                if (in_register(out)) a_.alu(Alu::xor_, S32, gpr(out), gpr(out));
                else a_.mov(S64, memory(out), Imm32{0});
                return;
            }
            // The caller's argument array remains intact until return.
            // Initialize a private spill home only for a value in memory.
            const auto from = probe_ ? Mem::at(x64::rsp, displacement(frame_bytes_ + 8 + 8ULL * step.index))
                                     : slot(step.index);
            const auto& to = ia.defs[0];
            if (in_register(to) && inst.defs[0].vreg.cls == mir::RegClass::Xmm) {
                a_.movs(Prec::dbl, xmm(to), from);
            } else if (in_register(to)) {
                a_.mov(S64, gpr(to), from);
            } else if (probe_ || !(to.kind == mir::LocKind::FrameSlot && to.index == step.index)) {
                a_.mov(S64, scratch, from);
                a_.mov(S64, memory(to), scratch);
            }
            return;
        }
        case Kind::EntryFlag: {
            const auto d = gpr(ia.defs[0]);
            frame_flags(d);
            a_.movzx(S32, d, S8, Mem::at(d, displacement(step.index)));
            return;
        }
        case Kind::CounterAdd: pending_ += step.imm; return;
        case Kind::Lift: return lift(inst, ia, step);
        case Kind::Mask:
            if (emit_packed_byte(inst, ia)) return;
            if (step.a_width > step.width) mask(gpr(ia.defs[0]), step.width);
            return;
        case Kind::Gather: {
            if (emit_packed_byte(inst, ia)) return;
            // One run is computed in the result's register, which the run's
            // source is read into first. Several collect in a temporary.
            const bool one = step.runs.size() == 1;
            const auto d = gpr(ia.defs[0]);
            const auto t = one ? d : Gpr{ia.temps_gpr.at(0)};
            if (!one) a_.alu(Alu::xor_, S32, t, t);
            unsigned lane = 0;
            for (std::size_t i = 0; i < step.runs.size(); ++i) {
                const auto& run = step.runs[i];
                const auto r = one ? d : scratch;
                gather_run(r, ia.uses[i], run);
                if (lane != 0) a_.shift(Shift::shl, S64, r, Imm8{static_cast<std::uint8_t>(lane)});
                if (!one) a_.alu(Alu::or_, S64, t, r);
                lane += run.lanes();
            }
            if (!one) a_.mov(S64, d, t);
            return;
        }
        case Kind::LoopBound: {
            // The turns that fit what the block's Budget left of the room,
            // 1 + ((room - C - P) >> shift) with the kernel steps as the
            // Budget counts them, and the counter moved on by the lesser of
            // that and its distance to the limit. The Budget before it
            // passed, so the difference does not wrap, and the shift (at
            // least 1) leaves room for the one.
            const auto d = gpr(ia.defs[0]);
            const auto limit = gpr(ia.uses[1]);
            const auto t = Gpr{ia.temps_gpr.at(0)};
            a_.mov(S64, scratch, Mem::at(context, off::room));
            a_.alu(Alu::sub, S64, scratch, counter);
            if (ia.uses.size() > 2) {
                a_.alu(Alu::sub, S64, scratch, gpr(ia.uses[2]));
                a_.alu(Alu::add, S64, scratch, Mem::at(context, off::K));
            }
            if (step.imm + pending_ <= 0x7FFFFFFFULL) {
                a_.alu(Alu::sub, S64, scratch, Imm32{static_cast<std::int32_t>(step.imm + pending_)});
            } else {
                a_.mov_constant(t, step.imm + pending_);
                a_.alu(Alu::sub, S64, scratch, t);
            }
            a_.shift(Shift::shr, S64, scratch, Imm8{static_cast<std::uint8_t>(step.index)});
            a_.alu(Alu::add, S64, scratch, Imm32{1});
            a_.mov(S64, t, limit);
            a_.alu(Alu::sub, S64, t, d);
            mask(t, step.width);
            a_.alu(Alu::cmp, S64, t, scratch);
            a_.cmov(Cond::a, S64, t, scratch);
            a_.alu(Alu::add, S64, d, t);
            mask(d, step.width);
            return;
        }
        case Kind::Budget: {
            // Deoptimizes when C + P > room (unsigned, wrapping as the
            // interpreter's sum); with inline kernels, C + (K - context.K) +
            // P (the room is for C, the chain's K taken off).
            const bool kernel = !inst.uses.empty();
            auto fail = stub(inst, ia);
            if (renews_room()) fail = renew_room(kernel ? &ia.uses[0] : nullptr, fail);
            if (step.imm + pending_ <= 0x7FFFFFFFULL) {
                if (kernel) {
                    a_.lea(S64, scratch, Mem::at(counter, gpr(ia.uses[0]), 1, static_cast<std::int32_t>(step.imm + pending_)));
                } else {
                    a_.lea(S64, scratch, Mem::at(counter, static_cast<std::int32_t>(step.imm + pending_)));
                }
            } else {
                a_.mov_constant(scratch, step.imm + pending_);
                a_.alu(Alu::add, S64, scratch, counter);
                if (kernel) a_.alu(Alu::add, S64, scratch, gpr(ia.uses[0]));
            }
            if (kernel) a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
            check_room(fail);
#ifdef NEURA_TEST_FRAME_HOOKS
            if (frame_replay_seed_) {
                // Sample by original continuation and executed block count. The
                // same seed visits the same points with full and sparse frames.
                const auto& state = f_.states[step.state];
                auto sample = *frame_replay_seed_ ^ (std::uint64_t{state.function} << 32) ^ state.block;
                sample = (sample ^ (sample >> 30)) * 0xbf58476d1ce4e5b9ULL;
                sample = (sample ^ (sample >> 27)) * 0x94d049bb133111ebULL;
                const auto selected = static_cast<std::int32_t>((sample ^ (sample >> 31)) & 15U);
                const auto shift = static_cast<std::int32_t>(pending_ & 15U) - selected;
                a_.mov(S32, scratch, counter);
                a_.alu(Alu::add, S32, scratch, Imm32{shift});
                a_.test(S32, scratch, Imm32{15});
                a_.jcc(Cond::e, stub(inst, ia, t3::Reason::FrameReplay));
            }
#endif
            return;
        }
        case Kind::FrameEnter: {
            const Gpr t{ia.temps_gpr.at(0)}, live{ia.temps_gpr.at(1)};
            enter_cells(step.imm, t, live, stub(inst, ia));
            return;
        }
        case Kind::FrameLeave: leave_cells(step.imm); return;
        case Kind::SwitchCheck: {
            const auto label = stub(inst, ia);
            if (step.imm == 0) {
                a_.jmp(label);
                return;
            }
            compare_constant(gpr(ia.uses[0]), step.imm);
            a_.jcc(Cond::ae, label);
            return;
        }
        case Kind::Guard:
            a_.test(S8, gpr(ia.uses[0]), Imm32{1});
            a_.jcc(Cond::e, stub(inst, ia));
            return;
        case Kind::GuardCompare: {
            const auto& in = f_.insts[step.inst].lifted;
            const auto holds = compare(in, step, lift_shape(in, step), ia);
            a_.jcc(x64::invert(holds), stub(inst, ia));
            return;
        }
        case Kind::Take: {
            // Leave a missing or differently typed receipt untouched.
            // Tier 1 owns the full assignability check and any trap.
            const auto fail = stub(inst, ia);
            a_.mov(S64, scratch, Mem::at(context, off::receipt));
            a_.test(S64, scratch, scratch);
            a_.jcc(Cond::e, fail);
            a_.alu(Alu::cmp, S32, Mem::at(scratch, offsetof(nvm::TaskReceipt, type)), imm32(step.index));
            a_.jcc(Cond::ne, fail);
            const auto ready = Mem::at(scratch, offsetof(nvm::TaskReceipt, ready));
            a_.alu(Alu::cmp, S8, ready, Imm32{0});
            a_.jcc(Cond::e, fail);
            a_.mov(S8, ready, Imm32{0});
            a_.mov(S64, gpr(ia.defs[0]), Mem::at(scratch, offsetof(nvm::TaskReceipt, value)));
            return;
        }
        case Kind::StateCall: {
            const auto count = static_cast<std::uint32_t>(inst.uses.size());
            store_arguments(inst, ia, 0, count);
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rsi, imm32(step.index));
            a_.mov(S64, x64::rdx, x64::rsp);
            a_.mov(S32, x64::rcx, imm32(count));
            call_helper(off::state);
            check_status(stub(inst, ia), true);
            return;
        }
        case Kind::CheckReference:
            // The bits are in rdx.
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rsi, imm32(step.index));
            call_helper(off::check_reference);
            check_status(stub(inst, ia), true);
            return;
        case Kind::WriteBack:
            if (probe_) return;
            return write_back(inst, ia, step);
        case Kind::Helper: {
            const auto count = f_.insts[step.inst].count;
            a_.mov(S64, Mem::at(context, off::C), counter);
            store_kernel_steps(ia, count);
            store_arguments(inst, ia, 0, count);
            const auto call = [this, index = step.index, count](std::int32_t helper) {
                a_.mov(S64, x64::rdi, context);
                a_.mov(S32, x64::rsi, imm32(index));
                a_.mov(S64, x64::rdx, x64::rsp);
                a_.mov(S32, x64::rcx, imm32(count));
                call_helper(helper);
            };
            const auto& exit = *f_.exits[step.index];
            if (exit.kind != nvr::ExitKind::State || !t3::is_fast_region_operation(exit.operation)) {
                call(off::helper);
                check_status(Label{}, false);
                return;
            }
            // First without the frames; the helper when that declines.
            const auto slow = a_.label(), done = a_.label();
            a_.mov(S64, x64::r8, frame);
            call(off::region_op);
            a_.test(S64, x64::rax, x64::rax);
            a_.jcc(Cond::e, slow);
            if (exit.operation == nvr::StateOp::ReleaseRegion) a_.alu(Alu::xor_, S32, x64::rax, x64::rax);
            check_heap();
            a_.bind(done);
            cold_.push_back([this, slow, done, call] {
                a_.bind(slow);
                call(off::helper);
                check_status(Label{}, false);
                a_.jmp(done);
            });
            return;
        }
        case Kind::Call: return call(inst, ia, step);
        case Kind::Return: {
            // b_constant: whether a value is returned (uses[0], in rsi);
            // K after it.
            if (!step.b_constant) a_.alu(Alu::xor_, S32, x64::rsi, x64::rsi);
            if (probe_) {
                a_.alu(Alu::add, S64, counter, Imm32{1});
                a_.mov(S64, x64::rax, x64::rsi);
                // Return zero with ZF set. Restoring the stack with LEA
                // leaves the flag for the caller's failure branch.
                a_.alu(Alu::xor_, S32, x64::rcx, x64::rcx);
                a_.lea(S64, x64::rsp, Mem::at(x64::rsp, displacement(frame_bytes_)));
                a_.ret();
                return;
            }
            // The words after the first (step.index of them) go to the
            // context, where the helper and the caller's ResultWords read
            // them; the helper writes them to the caller's frame.
            const std::size_t first_word = step.b_constant ? 1 : 0;
            for (std::size_t i = 0; i < step.index; ++i) {
                const auto& location = ia.uses[first_word + i];
                const auto to = Mem::at(context, off::result_words + static_cast<std::int32_t>(8 * i));
                if (in_register(location)) {
                    a_.mov(S64, to, gpr(location));
                } else {
                    a_.mov(S64, scratch, memory(location));
                    a_.mov(S64, to, scratch);
                }
            }
            store_kernel_steps(ia, first_word + step.index);
            // A function that may return with a storage region open (NVR 1.7)
            // does so through the helper, which releases the regions its
            // frame left open.
            if (t3::fast_calls(f_.variant) && !f_.returns_open) inline_pop();
            a_.mov(S64, x64::rdx, counter);
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rcx, imm32(step.index));
            call_helper(off::ret);
            check_status(stub(inst, ia), true);
            // The value comes back in rax; C counts the return block.
            a_.mov(S64, counter, Mem::at(context, off::C));
            a_.mov(S32, x64::rcx, imm32(static_cast<std::uint32_t>(t3::Outcome::Return)));
            a_.jmp(ret_outcome_);
            return;
        }
        case Kind::Leave:
            store_kernel_steps(ia, 0);
            a_.mov(S64, Mem::at(context, off::C), counter);
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rsi, imm32(step.imm));
            call_helper(off::leave);
            a_.jmp(left_exit_);
            return;
        case Kind::Deopt: a_.jmp(stub(inst, ia)); return;
        case Kind::Branch: {
            no_moves_after(ia);
            const auto& succs = l_.function.blocks[block_].succs;
            a_.test(S8, gpr(ia.uses[0]), Imm32{1});
            branch(Cond::ne, succs[0], succs[1]);
            return;
        }
        case Kind::CompareBranch: {
            no_moves_after(ia);
            const auto& in = f_.insts[step.inst].lifted;
            if (step.test != 0) {
                const auto x = gpr(ia.uses[0]);
                if (step.test <= 0xFF) a_.test(S8, x, imm32(step.test));
                else a_.test(S32, x, Imm32{static_cast<std::int32_t>(static_cast<std::uint32_t>(step.test))});
                const auto& succs = l_.function.blocks[block_].succs;
                branch(in.op == Opcode::Equal ? Cond::e : Cond::ne, succs[0], succs[1]);
                return;
            }
            const auto shape = lift_shape(in, step);
            if (shape.a_xmm) {
                float_compare(in, step, shape, ia);
                const auto& succs = l_.function.blocks[block_].succs;
                // Unordered (PF): Equal is false, NotEqual true.
                if (in.op == Opcode::FloatEqual) a_.jcc(Cond::p, block_labels_[succs[1]]);
                if (in.op == Opcode::FloatNotEqual) a_.jcc(Cond::p, block_labels_[succs[0]]);
                branch(float_condition(in.op), succs[0], succs[1]);
                return;
            }
            const auto cc = compare(in, step, shape, ia);
            const auto& succs = l_.function.blocks[block_].succs;
            branch(cc, succs[0], succs[1]);
            return;
        }
        case Kind::Switch: {
            no_moves_after(ia);
            const auto& succs = l_.function.blocks[block_].succs;
            const auto index = gpr(ia.uses[0]);
            for (std::size_t i = 0; i + 1 < succs.size(); ++i) {
                a_.alu(Alu::cmp, S64, index, imm32(i));
                a_.jcc(Cond::e, block_labels_[succs[i]]);
            }
            a_.jmp(block_labels_[succs.back()]);
            return;
        }
        case Kind::Dispatch: {
            no_moves_after(ia);
            const auto& succs = l_.function.blocks[block_].succs;
            const auto& table = f_.dispatch_tables[step.imm];
            const auto tag = gpr(ia.uses[0]);
            for (const auto& [value, exit] : table.exits) {
                compare_constant(tag, value);
                a_.jcc(Cond::e, block_labels_[succs[exit]]);
            }
            a_.jmp(block_labels_[succs[table.fallback]]);
            return;
        }
        default: return heap(inst, ia, step);
        }
        throw EmitError("an unknown machine instruction");
    }

    static void no_moves_after(const mir::InstAllocation& ia) {
        if (!ia.after.empty()) throw EmitError("moves after a branch");
    }

    // Constant bytes at `base` + `at` on, in the widest stores that cover
    // exactly them: eight or four at once, single bytes for fewer (a 16-bit
    // immediate store has a length-changing prefix). `t` is free.
    void store_bytes(Gpr base, std::int32_t at, std::span<const std::uint8_t> bytes, Gpr t) {
        for (std::size_t i = 0; i < bytes.size();) {
            // The last bytes of a longer row go in a store that overlaps the
            // one before it.
            const auto left = bytes.size() - i;
            const auto width = bytes.size() >= 8 && left > 4 ? 8U : bytes.size() >= 4 ? 4U : 1U;
            if (left < width) i = bytes.size() - width;
            const auto where = Mem::at(base, displacement(static_cast<std::uint64_t>(at) + i));
            std::uint64_t bits = 0;
            for (unsigned j = 0; j < width; ++j) bits |= std::uint64_t{bytes[i + j]} << (8 * j);
            if (width == 8 && simm32(bits)) {
                a_.mov(S64, where, imm32(bits));
            } else if (width == 8) {
                a_.mov_constant(t, bits);
                a_.mov(S64, where, t);
            } else {
                a_.mov(width == 4 ? S32 : S8, where, imm32(bits));
            }
            i += width;
        }
    }

    // The physical frame from the state: each slot whose entry is not
    // Unchanged (a value already in its own frame slot needs no store; a
    // deferred float value is stored canonical), each initialized flag, and
    // the block.
    void write_back(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        write_back_from(inst, ia, step, 0, Gpr{ia.temps_gpr.at(0)});
    }

    // The write-back of `step`'s state from the uses at `first` on, with the
    // temporary register `t`.
    void write_back_from(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step, std::size_t first, Gpr t) {
        const auto& state = f_.states[step.state];
        const auto constant = [&](std::uint64_t v, std::uint64_t& bits) {
            for (const auto& [value, known] : step.state_constants) {
                if (value == v) {
                    bits = known;
                    return true;
                }
            }
            return false;
        };
        const auto store_bits = [&](std::uint32_t r, std::uint64_t bits) {
            if (simm32(bits)) {
                a_.mov(S64, slot(r), imm32(bits));
            } else {
                a_.mov_constant(t, bits);
                a_.mov(S64, slot(r), t);
            }
        };
        std::size_t u = first;
        for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
            const auto& entry = state.slots[r];
            std::uint64_t bits = 0;
            if (entry.kind == t3::StateSlot::Kind::Value && constant(entry.value, bits)) {
                store_bits(r, bits);
            } else if (entry.kind == t3::StateSlot::Kind::Value) {
                const bool in_xmm = inst.uses[u].vreg.cls == mir::RegClass::Xmm;
                const auto& location = ia.uses[u++];
                const bool home = location.kind == mir::LocKind::FrameSlot && location.index == r;
                const auto v = static_cast<std::uint32_t>(entry.value);
                const unsigned format = v < f_.frame_canon.size() ? f_.frame_canon[v] : 0U;
                if (home && format == 0) continue;
                if (format != 0) {
                    // Into an XMM register (xmm15 unless it is in one), the
                    // store (none when it is spilled in its home), then the
                    // canonical NaN over a NaN.
                    auto value = x64::xmm15;
                    if (in_register(location) && in_xmm) value = xmm(location);
                    else if (in_register(location)) a_.movq(value, gpr(location));
                    else a_.movs(Prec::dbl, value, memory(location));
                    if (!home) a_.movs(Prec::dbl, slot(r), value);
                    const auto skip = a_.label();
                    a_.ucomis(format == 32 ? Prec::single : Prec::dbl, value, value);
                    a_.jcc(Cond::np, skip);
                    a_.mov_constant(scratch, format == 32 ? canonical_nan32 : canonical_nan64);
                    a_.mov(S64, slot(r), scratch);
                    a_.bind(skip);
                } else if (in_register(location) && in_xmm) {
                    a_.movs(Prec::dbl, slot(r), xmm(location));
                } else if (in_register(location)) {
                    a_.mov(S64, slot(r), gpr(location));
                } else {
                    a_.mov(S64, t, memory(location));
                    a_.mov(S64, slot(r), t);
                }
            } else if (entry.kind == t3::StateSlot::Kind::Const) {
                store_bits(r, entry.value);
            }
        }
        bool flags = false;
        const auto flags_base = [&] {
            if (!flags) frame_flags(scratch);
            flags = true;
        };
        // Known flags of slots in a row go in one store (store_bytes); a
        // flag that is not written, or comes from a value, ends the row.
        std::vector<std::uint8_t> known_flags;
        std::uint32_t first_known = 0;
        const auto store_known = [&] {
            if (known_flags.empty()) return;
            flags_base();
            store_bytes(scratch, static_cast<std::int32_t>(displacement(first_known)), known_flags, t);
            known_flags.clear();
        };
        for (std::uint32_t r = 0; r < state.flags.size(); ++r) {
            const auto& entry = state.flags[r];
            std::uint64_t bits = 0;
            if (entry.kind == t3::StateFlag::Kind::One ||
                (entry.kind == t3::StateFlag::Kind::Value && constant(entry.value, bits))) {
                if (entry.kind == t3::StateFlag::Kind::One) bits = 1;
                if (known_flags.empty()) first_known = r;
                known_flags.push_back(static_cast<std::uint8_t>(bits & 1U));
                continue;
            }
            store_known();
            if (entry.kind == t3::StateFlag::Kind::Value) {
                if (inst.uses[u].vreg.cls == mir::RegClass::Xmm) throw EmitError("an initialized flag in an XMM register");
                load(t, ia.uses[u++]);
                a_.alu(Alu::and_, S32, t, Imm32{1});
                flags_base();
                a_.mov(S8, Mem::at(scratch, displacement(r)), t);
            }
        }
        store_known();
        // A native call keeps the caller's block in its link (native_call).
        if (step.kind == Kind::WriteBack && next_ != nullptr && next_->kind == Kind::Call && calls_natively(*next_)) return;
        store_block(state.block);
    }

    // The innermost frame's block. Code that enters a native frame or comes
    // back from one leaves it as it is: every path to a reader (a helper
    // that reads frames, a deoptimization, a leave) writes it first.
    void store_block(std::uint32_t block) {
        a_.mov(S64, scratch, Mem::at(context, off::block));
        a_.mov(S32, Mem::at(scratch), imm32(block));
    }

    // A call not inlined: the push through the call helper, then the
    // callee's native code, which continues C in r12.
    // Larger frames clear their unused slots with a repeated store, keeping
    // the emitted code bounded. The helper pushes frames above this limit.
    static constexpr std::uint32_t max_unrolled_frame = 64;
    static constexpr std::uint32_t max_inline_frame = 128;

    // The callee's frame pushed in place, as FrameStack::push does: the
    // header (block 0, the return slot and block, the base, not a boundary,
    // called from this program), every slot uninitialized, the arguments (on
    // the stack) in the first slots with their flags set, and the stack's
    // sizes. Unlike FrameStack::push it leaves the words of the slots after
    // the arguments as they are: the bits of an uninitialized slot are read
    // by nothing (the collector, the entry checks and the shadow of
    // NEURA_TIER_CHECK=2 go by the flag), and a slot's first write sets
    // them. Only where the stack has room
    // for it without growing and the frame limit lets it be pushed (else
    // `slow`); the innermost frame in the context becomes the callee's.
    void inline_push(const Step& step, std::uint32_t count, std::uint32_t slots, Label slow) {
        const auto& exit = *f_.exits[step.index];
        const auto record = x64::rax, size = x64::rcx, base = x64::rdx, end = x64::rsi, header = x64::rdi,
                   t = x64::r8, values = x64::r9, flags = x64::r10;
        a_.mov(S64, record, Mem::at(context, off::frames));
        a_.mov(S64, size, Mem::at(record, frame_off::size));
        a_.alu(Alu::cmp, S64, size, Mem::at(record, frame_off::capacity));
        a_.jcc(Cond::ae, slow);
        a_.alu(Alu::cmp, S64, size, Mem::at(context, off::max_frames));
        a_.jcc(Cond::ae, slow);
        a_.mov(S64, base, Mem::at(record, frame_off::slot_size));
        a_.lea(S64, end, Mem::at(base, static_cast<std::int32_t>(slots)));
        a_.alu(Alu::cmp, S64, end, Mem::at(record, frame_off::slot_capacity));
        a_.jcc(Cond::a, slow);
        if (t3::task_variant(f_.variant)) enter_cells(std::uint64_t{slots} + 1, t, header, slow);
        a_.lea(S64, header, Mem::at(size, size, 4));
        a_.shift(Shift::shl, S64, header, Imm8{3});
        a_.alu(Alu::add, S64, header, Mem::at(record, frame_off::headers));
        a_.mov(S32, Mem::at(header, frame_off::function), imm32(step.imm));
        a_.mov(S32, Mem::at(header, frame_off::block), Imm32{0});
        a_.mov(S32, Mem::at(header, frame_off::return_slot), imm32(exit.result_slot));
        a_.mov(S32, Mem::at(header, frame_off::return_block), imm32(exit.resume));
        a_.mov(S64, Mem::at(header, frame_off::base), base);
        a_.mov(S8, Mem::at(header, frame_off::boundary), Imm32{0});
        a_.mov_constant(t, reinterpret_cast<std::uint64_t>(f_.programs.front()));
        a_.mov(S64, Mem::at(header, frame_off::called_from), t);
        a_.mov(S64, values, Mem::at(record, frame_off::slots));
        a_.lea(S64, values, Mem::at(values, base, 8));
        a_.mov(S64, flags, Mem::at(record, frame_off::initialized));
        a_.alu(Alu::add, S64, flags, base);
        const auto prefix = slots <= max_unrolled_frame ? slots : count;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto at = static_cast<std::int32_t>(8 * i);
            a_.mov(S64, t, Mem::at(x64::rsp, at));
            a_.mov(S64, Mem::at(values, at), t);
        }
        // The flags of those slots: set for the arguments, clear after them.
        std::vector<std::uint8_t> pushed_flags(prefix, 0);
        std::fill_n(pushed_flags.begin(), std::min(count, prefix), std::uint8_t{1});
        store_bytes(flags, 0, pushed_flags, t);
        a_.alu(Alu::add, S64, size, Imm32{1});
        a_.mov(S64, Mem::at(record, frame_off::size), size);
        a_.mov(S64, Mem::at(record, frame_off::slot_size), end);
        a_.mov(S64, Mem::at(context, off::slots), values);
        a_.mov(S64, Mem::at(context, off::flags), flags);
        a_.lea(S64, t, Mem::at(header, frame_off::block));
        a_.mov(S64, Mem::at(context, off::block), t);
        if (prefix < slots) {
            // System V leaves the direction flag clear. All capacity checks
            // have passed, and no helper sees the frame until its flags are
            // clear. REP consumes the header, size, and record registers,
            // which the push has finished using.
            a_.alu(Alu::xor_, S32, x64::rax, x64::rax);
            a_.lea(S64, x64::rdi, Mem::at(flags, displacement(prefix)));
            a_.mov(S32, x64::rcx, imm32(slots - prefix));
            a_.rep_stos(S8);
        }
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::inline_calls), Imm32{1});
    }

    // A return to a native caller with the innermost frame popped in place,
    // as commit_exit's Return does when the frame is not the last nor a
    // callback's (else the return helper, which deoptimizes): the stack's
    // sizes go back to the caller's and its block is the return block. The
    // return block's step is C's; the value (in rsi) comes back in rax, and
    // the words after it stay in the context. An activation the dispatcher
    // entered returns through the helper, which ends it as a Leave.
    //
    // The caller's result slots and their flags are not written, unlike in
    // the helper: only native code comes here, and it goes on after its call
    // with rax and the context's words, as after a native frame's return. A
    // state after the call names the result as values (see native_call), so
    // whatever shows the frame to other code writes them first.
    void inline_pop() {
        const auto slow = a_.label();
        const auto record = x64::rax, size = x64::rcx, t = x64::rdx, header = x64::rdi, caller = x64::r8,
                   at = x64::r9, arena = x64::r10;
        if (native_frames_) {
            // A native frame (past the stack's innermost one) returns to its
            // caller's code, which takes the first word of the result from rax
            // and the others from the context (native_call): the frame
            // register goes back to the caller's slots from the link.
            const auto stacked = a_.label();
            a_.alu(Alu::cmp, S64, frame, Mem::at(context, off::slots));
            a_.jcc(Cond::e, stacked);
            if (t3::task_variant(f_.variant)) leave_cells(std::uint64_t{f_.slot_count} + 1);
            a_.alu(Alu::add, S64, counter, Imm32{1});
            a_.mov(S64, x64::rax, x64::rsi);
            a_.mov(S64, frame, Mem::at(frame, -16));
            static_assert(static_cast<std::uint32_t>(t3::Outcome::Return) == 0);
            a_.alu(Alu::xor_, S32, x64::rcx, x64::rcx);
            a_.alu(Alu::add, S64, x64::rsp, Imm32{static_cast<std::int32_t>(frame_bytes_)});
            a_.ret();
            a_.bind(stacked);
            // A written native frame returns to native code too.
            a_.lea(S64, x64::rcx, Mem::at(x64::rsp, static_cast<std::int32_t>(frame_bytes_) + 8));
            a_.alu(Alu::cmp, S64, x64::rcx, Mem::at(context, off::native_base));
            a_.jcc(Cond::ae, slow);
        } else {
            a_.alu(Alu::cmp, S32, Mem::at(context, off::native_depth), Imm32{1});
            a_.jcc(Cond::be, slow);
        }
        a_.mov(S64, record, Mem::at(context, off::frames));
        a_.mov(S64, size, Mem::at(record, frame_off::size));
        a_.alu(Alu::cmp, S64, size, Imm32{2});
        a_.jcc(Cond::b, slow);
        a_.lea(S64, header, Mem::at(size, size, 4, -1 * 5));
        a_.shift(Shift::shl, S64, header, Imm8{3});
        a_.alu(Alu::add, S64, header, Mem::at(record, frame_off::headers));
        a_.alu(Alu::cmp, S8, Mem::at(header, frame_off::boundary), Imm32{0});
        a_.jcc(Cond::ne, slow);
        if (t3::task_variant(f_.variant)) leave_cells(std::uint64_t{f_.slot_count} + 1);
        a_.mov(S64, t, Mem::at(header, frame_off::base));
        a_.mov(S64, Mem::at(record, frame_off::slot_size), t);
        a_.alu(Alu::sub, S64, size, Imm32{1});
        a_.mov(S64, Mem::at(record, frame_off::size), size);
        a_.lea(S64, caller, Mem::at(header, -frame_off::header_bytes));
        a_.mov(S32, t, Mem::at(header, frame_off::return_block));
        a_.mov(S32, Mem::at(caller, frame_off::block), t);
        a_.mov(S32, Mem::at(context, off::next_block), t);
        a_.mov(S64, at, Mem::at(caller, frame_off::base));
        a_.mov(S64, arena, Mem::at(record, frame_off::slots));
        a_.lea(S64, arena, Mem::at(arena, at, 8));
        a_.mov(S64, Mem::at(context, off::slots), arena);
        a_.mov(S64, frame, arena);
        a_.mov(S64, arena, Mem::at(record, frame_off::initialized));
        a_.alu(Alu::add, S64, arena, at);
        a_.mov(S64, Mem::at(context, off::flags), arena);
        a_.lea(S64, arena, Mem::at(caller, frame_off::block));
        a_.mov(S64, Mem::at(context, off::block), arena);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::inline_returns), Imm32{1});
        a_.alu(Alu::add, S64, counter, Imm32{1});
        a_.mov(S64, x64::rax, x64::rsi);
        a_.mov(S32, x64::rcx, imm32(static_cast<std::uint32_t>(t3::Outcome::Return)));
        a_.jmp(ret_outcome_);
        a_.bind(slow);
    }

    // The entry of the callee's native code from its cell, once its frame is
    // pushed: what the enter helper (State::tier3_native_entry) decides from
    // the call, done here, with the helper as the way for everything the cell
    // does not settle. The cell (t3::CalleeCell, the run's, by callee) is
    // filled by the helper when it enters a same-variant callee without
    // clean-slot conditions. It is cleared when the callee's program changes
    // or a floating-point callee can no longer run in the new chain's
    // environment. Goes to `helper_path` (the frame stays
    // pushed) when the cell is empty, an argument does not fit its
    // parameter, or the stack pointer is past the call floor
    // (t3::Context::call_floor); else the activation depth is one more, the frame
    // register is the callee's, the scratch register its program, rax its
    // entry, and the code continues at `entered`.
    void enter_from_cell(const Step& step, std::uint32_t count, Label helper_path, Label entered) {
        const auto widths = f_.call_widths.find(static_cast<std::uint32_t>(step.imm));
        if (widths == f_.call_widths.end() || widths->second.size() != count) return;
        const auto cell = [&](std::int32_t field) {
            return Mem::at(x64::rdx, displacement(std::uint64_t{static_cast<std::uint32_t>(step.imm)} *
                                                      static_cast<std::uint32_t>(t3::cell_offsets::size) +
                                                  static_cast<std::uint32_t>(field)));
        };
        for (std::uint32_t i = 0; i < count; ++i) {
            if (widths->second[i] >= 64) continue;
            a_.mov(S64, x64::rcx, Mem::at(x64::rsp, static_cast<std::int32_t>(8 * i)));
            a_.shift(Shift::shr, S64, x64::rcx, Imm8{widths->second[i]});
            a_.jcc(Cond::ne, helper_path);
        }
        a_.mov(S64, x64::rdx, Mem::at(context, off::callee_cells));
        a_.mov(S64, x64::rax, cell(t3::cell_offsets::entry));
        a_.test(S64, x64::rax, x64::rax);
        a_.jcc(Cond::e, helper_path);
        a_.alu(Alu::cmp, S64, x64::rsp, Mem::at(context, off::call_floor));
        a_.jcc(Cond::b, helper_path);
        a_.mov(S64, scratch, cell(t3::cell_offsets::program));
        a_.alu(Alu::add, S32, Mem::at(context, off::native_depth), Imm32{1});
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::cell_entries), Imm32{1});
        a_.mov(S64, frame, Mem::at(context, off::slots));
        save_call_floor();
        a_.jmp(entered);
    }

    // The call floor holds while the activation that calls runs, or one below
    // it. A callee whose frames were counted may have a lower one, for itself.
    void save_call_floor() {
        a_.mov(S64, x64::rdx, Mem::at(context, off::call_floor));
        a_.push(x64::rdx);
        a_.push(x64::rdx);
    }
    // The bound that `call_room` leaves an activation called from here.
    void own_call_floor() {
        a_.mov(S64, x64::rdx, x64::rsp);
        a_.alu(Alu::sub, S64, x64::rdx, Mem::at(context, off::call_room));
        a_.alu(Alu::cmp, S64, x64::rdx, Mem::at(context, off::stack_floor));
        a_.cmov(Cond::b, S64, x64::rdx, Mem::at(context, off::stack_floor));
        a_.mov(S64, Mem::at(context, off::call_floor), x64::rdx);
    }
    // Stands between a native call and its callee (`call_entry`), which gets
    // a call floor of its own.
    Label lowering_{};
    void lower_call_floor() {
        a_.align(16);
        a_.bind(lowering_);
        a_.mov(S64, x64::rdx, Mem::at(context, off::call_floor));
        a_.push(x64::rdx);
        own_call_floor();
        a_.call(Mem::at(context, off::call_entry));
        a_.pop(x64::rdx);
        a_.mov(S64, Mem::at(context, off::call_floor), x64::rdx);
        a_.ret();
    }
    void restore_call_floor() {
        a_.pop(x64::rdx);
        a_.pop(x64::rdx);
        a_.mov(S64, Mem::at(context, off::call_floor), x64::rdx);
    }

    void call(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        const auto count = f_.insts[step.inst].count;
        if (probe_) {
            if (register_argument_) {
                load(scratch, ia.uses.front());
                const auto width = f_.call_widths.at(f_.function).front();
                if (width < 64) {
                    a_.mov(S64, x64::rcx, scratch);
                    a_.shift(Shift::shr, S64, x64::rcx, Imm8{width});
                    a_.jcc(Cond::ne, failed_probe_);
                }
            } else {
                store_arguments(inst, ia, 0, count);
                argument_widths(failed_probe_);
            }
            a_.alu(Alu::cmp, S64, x64::rsp, frame);
            a_.jcc(Cond::be, failed_probe_);
            a_.call(probe_entry_);
            a_.jcc(Cond::ne, failed_probe_);
            return;
        }
        const auto frame_size = f_.call_frames.find(static_cast<std::uint32_t>(step.imm));
        const bool in_place = t3::fast_calls(f_.variant) && frame_size != f_.call_frames.end() &&
                              frame_size->second <= max_inline_frame && count <= max_unrolled_frame &&
                              count <= frame_size->second;
        const auto pushed = a_.label();
        const auto entered = a_.label();
        auto done = a_.label();
        const bool native = calls_natively(step);
        const bool probe_self = probe_entry_.id != Label{}.id && step.imm == f_.function;
        store_kernel_steps(ia, count);
        // The arguments go from where they are to the callee's native frame
        // when enough registers are free of them for the call's checks.
        const auto temps = native && !probe_self ? native_call_temps(inst, ia, count) : std::nullopt;
        const auto to_context = [&] {
            a_.mov(S64, Mem::at(context, off::C), counter);
            store_arguments(inst, ia, 0, count);
        };
        if (!temps) to_context();
        if (probe_self) {
            const auto miss = a_.label();
            enter_probe(step, miss, done);
            a_.bind(miss);
        }
        if (native) {
            const auto fallback = a_.label();
            native_call(inst, ia, step, count, frame_size->second, temps, fallback);
            a_.jmp(done);
            a_.bind(fallback);
            if (temps) to_context();
            store_block(f_.states[f_.insts[step.inst].state].block);
        }
        if (in_place) {
            const auto slow = a_.label();
            sync_frames();
            inline_push(step, count, frame_size->second, slow);
            const auto helper_path = a_.label();
            enter_from_cell(step, count, helper_path, entered);
            a_.bind(helper_path);
            a_.mov(S64, x64::rdi, context);
            a_.mov(S32, x64::rsi, imm32(step.imm));
            call_helper(off::enter);
            a_.jmp(pushed);
            a_.bind(slow);
        }
        a_.mov(S64, x64::rdi, context);
        a_.mov(S32, x64::rsi, imm32(step.index));
        a_.mov(S32, x64::rdx, imm32(step.imm));
        a_.mov(S64, x64::rcx, x64::rsp);
        a_.mov(S32, x64::r8, imm32(count));
        call_helper(off::call);
        if (in_place) a_.bind(pushed);
        check_status(Label{}, false);
        a_.mov(S64, scratch, Mem::at(context, off::program));
        // The helper counted the frames: the callee's own call floor.
        save_call_floor();
        own_call_floor();
        a_.bind(entered);
        a_.call(Rm(x64::rax));
        restore_call_floor();
        // The callee's activation is over: the frame arenas may have moved.
        a_.alu(Alu::sub, S32, Mem::at(context, off::native_depth), Imm32{1});
        a_.mov(S64, frame, Mem::at(context, off::slots));
        a_.test(S32, x64::rcx, x64::rcx);
        a_.jcc(Cond::ne, ret_outcome_);
        if (native || probe_self) a_.bind(done);
    }

    // Whether a call tries a native frame first.
    static constexpr std::uint32_t link_words = 3;
    bool calls_natively(const Step& step) const {
        if (!native_frames_ || probe_) return false;
        const auto callee = static_cast<std::uint32_t>(step.imm);
        const auto count = f_.insts[step.inst].count;
        const auto frame_size = f_.call_frames.find(callee);
        const auto widths = f_.call_widths.find(callee);
        return frame_size != f_.call_frames.end() && count <= frame_size->second &&
               frame_size->second + link_words <= max_unrolled_frame && widths != f_.call_widths.end() &&
               widths->second.size() == count && f_.insts[step.inst].state != t3::none &&
               (t3::native_frames_enabled() || (own_entry_ && callee == f_.function));
    }

    // Five registers for native_call that hold no argument, if there are (a
    // call destroys every register the allocator uses).
    using CallTemps = std::array<Gpr, 5>;
    std::optional<CallTemps> native_call_temps(const mir::Inst& inst, const mir::InstAllocation& ia, std::uint32_t count) const {
        return spare_registers<5>([&](Gpr r) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (in_register(ia.uses[i]) && inst.uses[i].vreg.cls != mir::RegClass::Xmm && gpr(ia.uses[i]) == r)
                    return true;
            }
            return false;
        });
    }

    // A call with a native frame (t3::Context::native_frame): the callee's
    // slots after the caller's and three link words (one unused, the
    // caller's slots, the call's t3::NativeLink), with the flags
    // FrameStack::push gives them, and no header. The checks of
    // enter_from_cell and inline_push, with the native frames counted in the
    // frame stack and the arena; `fallback` when one fails, with the
    // arguments' registers as they were. With `temps` the arguments are still
    // where `ia` has them, else they are on the stack.
    //
    // The callee returns with the frame register at the caller's slots
    // (inline_pop) and the result in rax. Nothing is written into the
    // caller's frame: a state after the call names the result as a value,
    // never as what the slot holds (the verifier's rule V3 counts the
    // result slot and its flag as written by the call), so whatever shows
    // the frame to other code writes them first; and see store_block.
    void native_call(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step, std::uint32_t count,
                     std::uint32_t slots, const std::optional<CallTemps>& temps, Label fallback) {
        const auto& exit = *f_.exits[step.index];
        const auto callee = static_cast<std::uint32_t>(step.imm);
        const auto& widths = f_.call_widths.at(callee);
        const auto& call = f_.insts[step.inst];
        const auto [entry, frames, cells, t, live] =
            temps.value_or(CallTemps{x64::rax, x64::rcx, x64::rdx, x64::rsi, x64::rdi});
        const auto cell = [callee, cells = cells](std::int32_t field) {
            return Mem::at(cells, displacement(std::uint64_t{callee} * static_cast<std::uint32_t>(t3::cell_offsets::size) +
                                               static_cast<std::uint32_t>(field)));
        };
        for (std::uint32_t i = 0; i < count; ++i) {
            // A value fits its type, which may show that it fits the slot.
            const auto& type = f_.insts[f_.extras[call.extra + i]].type;
            if (widths[i] >= 64 || (type.type == t3::Type::Int && type.width <= widths[i])) continue;
            if (!temps) a_.mov(S64, scratch, Mem::at(x64::rsp, static_cast<std::int32_t>(8 * i)));
            else if (in_register(ia.uses[i]) && inst.uses[i].vreg.cls == mir::RegClass::Xmm) a_.movq(scratch, xmm(ia.uses[i]));
            else load(scratch, ia.uses[i]);
            a_.shift(Shift::shr, S64, scratch, Imm8{widths[i]});
            a_.jcc(Cond::ne, fallback);
        }
        a_.mov(S64, cells, Mem::at(context, off::callee_cells));
        a_.mov(S64, entry, cell(t3::cell_offsets::entry));
        a_.test(S64, entry, entry);
        a_.jcc(Cond::e, fallback);
        // The selective path may use links only with a callee that
        // implements the same protocol. Match this exact native entry.
        if (!t3::native_frames_enabled()) {
            a_.lea(S64, scratch, Mem::rip_relative(block_labels_.at(l_.entry_blocks.front())));
            a_.alu(Alu::cmp, S64, entry, scratch);
            a_.jcc(Cond::ne, fallback);
        }
        // The machine stack and the frame limit (t3::Context::call_floor).
        const auto low = a_.label(), nests = a_.label();
        a_.alu(Alu::cmp, S64, x64::rsp, Mem::at(context, off::call_floor));
        a_.jcc(Cond::b, low);
        a_.bind(nests);
        cold_.push_back([=, this, in_place = temps.has_value(), entry = entry, cells = cells] {
            // Past the call floor: with the frames counted, the call goes
            // through lower_call_floor.
            a_.bind(low);
            const auto arguments = [&](const auto& each) {
                for (std::uint32_t i = 0; in_place && i < count; ++i) {
                    if (in_register(ia.uses[i])) {
                        each(Mem::at(x64::rsp, static_cast<std::int32_t>(8 * i)), ia.uses[i],
                             inst.uses[i].vreg.cls == mir::RegClass::Xmm);
                    }
                }
            };
            arguments([&](const Mem& at, const mir::Location& from, bool real) {
                if (real) a_.movs(Prec::dbl, at, xmm(from));
                else a_.mov(S64, at, gpr(from));
            });
            a_.mov(S64, Mem::at(context, off::native_frame), frame);
            a_.mov(S64, x64::rdi, context);
            a_.call(Mem::at(context, off::count_frames));
            a_.mov(S64, scratch, x64::rax);
            arguments([&](const Mem& at, const mir::Location& to, bool real) {
                if (real) a_.movs(Prec::dbl, xmm(to), at);
                else a_.mov(S64, gpr(to), at);
            });
            a_.test(S64, scratch, scratch);
            a_.jcc(Cond::e, fallback);
            a_.mov(S64, cells, Mem::at(context, off::callee_cells));
            a_.mov(S64, entry, cell(t3::cell_offsets::entry));
            a_.mov(S64, Mem::at(context, off::call_entry), entry);
            if (lowering_.id == Label{}.id) {
                lowering_ = a_.label();
                data_.push_back([this] { lower_call_floor(); });
            }
            a_.lea(S64, entry, Mem::rip_relative(lowering_));
            a_.jmp(nests);
        });
        // The arena, with room for the flags' last store to pass the frame.
        std::vector<std::uint8_t> flags(slots <= 1 ? slots : slots <= 4 ? 4 : std::max(slots, 8U), 0);
        std::fill_n(flags.begin(), count, std::uint8_t{1});
        const auto callee_at = 8 * (std::uint64_t{f_.slot_count} + link_words);
        a_.lea(S64, t, Mem::at(frame, displacement(callee_at + 8 * flags.size())));
        a_.alu(Alu::cmp, S64, t, Mem::at(context, off::slot_end));
        a_.jcc(Cond::a, fallback);
        if (t3::task_variant(f_.variant)) enter_cells(std::uint64_t{slots} + 1, t, live, fallback);
        // The links.
        const auto link = a_.label();
        a_.lea(S64, t, Mem::rip_relative(link));
        a_.mov(S64, Mem::at(frame, displacement(callee_at - 8)), t);
        a_.mov(S64, Mem::at(frame, displacement(callee_at - 16)), frame);
        data_.push_back([this, link, callee, slots, result_slot = exit.result_slot, resume = exit.resume,
                         block = f_.states[call.state].block] {
            a_.align(8);
            a_.bind(link);
            a_.data32(callee);
            a_.data32(slots);
            a_.data32(result_slot);
            a_.data32(resume);
            a_.data32(block);
            a_.data32(0);
            a_.data64(reinterpret_cast<std::uint64_t>(f_.programs.front()));
        });
        // The arguments and the flags.
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto to = Mem::at(frame, displacement(callee_at + 8 * i));
            if (temps && in_register(ia.uses[i])) {
                if (inst.uses[i].vreg.cls == mir::RegClass::Xmm) a_.movs(Prec::dbl, to, xmm(ia.uses[i]));
                else a_.mov(S64, to, gpr(ia.uses[i]));
                continue;
            }
            if (temps) a_.mov(S64, scratch, memory(ia.uses[i]));
            else a_.mov(S64, scratch, Mem::at(x64::rsp, static_cast<std::int32_t>(8 * i)));
            a_.mov(S64, to, scratch);
        }
        a_.alu(Alu::add, S64, frame, imm32(callee_at));
        native_flags(t);
        store_bytes(t, 0, flags, frames);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::native_calls), Imm32{1});
        a_.mov(S64, scratch, cell(t3::cell_offsets::program));
        a_.call(Rm(entry));
        // The callee's activation is over: the frame register is ours again.
        a_.test(S32, x64::rcx, x64::rcx);
        a_.jcc(Cond::ne, ret_outcome_);
    }

    // ---- heap access ------------------------------------------------------------
    //
    // What the IR interpreter does for each heap operation
    // (src/nvm/tier3_interp.cpp) on the published layout (src/nvm/heap.hpp),
    // instruction for instruction; a failing check jumps to its stub.

    using H = nvm::Heap;

    // Constant data emitted after the code.
    std::vector<std::function<void()>> data_;

    // Jumps to `fail` unless entry `e` passes type test `index`: its kind
    // byte, then (unless the kind is enough) its type word against each type
    // of the set or, for a larger set, a bit of a table after the code. `t`
    // is destroyed.
    void type_test(Gpr e, std::uint32_t index, Label fail, Gpr t) {
        const auto& test = f_.type_tests.at(index);
        a_.alu(Alu::cmp, S8, Mem::at(e, static_cast<std::int32_t>(H::kind_offset())), imm32(test.kind));
        a_.jcc(Cond::ne, fail);
        if (test.any_type) return;
        if (test.types.empty()) {
            a_.jmp(fail);
            return;
        }
        if (test.types.size() == 1) {
            a_.alu(Alu::cmp, S32, Mem::at(e, static_cast<std::int32_t>(H::type_offset())), imm32(test.types.front()));
            a_.jcc(Cond::ne, fail);
            return;
        }
        a_.mov(S32, t, Mem::at(e, static_cast<std::int32_t>(H::type_offset())));
        // A run of consecutive accepted types is one unsigned range test.
        if (test.types.size() > 1 &&
            std::adjacent_find(test.types.begin(), test.types.end(), [](auto a, auto b) {
                return std::uint64_t{a} + 1 != b;
            }) == test.types.end()) {
            if (test.types.front() != 0) a_.alu(Alu::sub, S32, t, imm32(test.types.front()));
            a_.alu(Alu::cmp, S32, t, imm32(test.types.size() - 1));
            a_.jcc(Cond::a, fail);
            return;
        }
        if (test.types.size() <= 4) {
            const auto passed = a_.label();
            for (std::size_t i = 0; i + 1 < test.types.size(); ++i) {
                a_.alu(Alu::cmp, S32, t, imm32(test.types[i]));
                a_.jcc(Cond::e, passed);
            }
            a_.alu(Alu::cmp, S32, t, imm32(test.types.back()));
            a_.jcc(Cond::ne, fail);
            a_.bind(passed);
            return;
        }
        const auto table = a_.label();
        const auto largest = test.types.back();
        std::vector<std::uint64_t> words(largest / 64 + 1, 0);
        for (const auto type : test.types) words[type / 64] |= std::uint64_t{1} << (type % 64);
        data_.push_back([this, table, words] {
            a_.align(8);
            a_.bind(table);
            for (const auto w : words) a_.data64(w);
        });
        a_.alu(Alu::cmp, S32, t, imm32(largest));
        a_.jcc(Cond::a, fail);
        a_.bit(Bit::bt, S64, Rm(Mem::rip_relative(table)), t);
        a_.jcc(Cond::ae, fail);
    }

    // The address of a field: after the entry's extra flag words, `words`
    // of them when known, else as many as its count needs (in `scratch`).
    Mem field(Gpr e, std::uint64_t index, std::uint32_t words) {
        const auto base = H::initialized_offset() + 8 * index;
        if (words != t3::none) return Mem::at(e, displacement(base + 8ULL * words));
        a_.mov(S64, scratch, Mem::at(e, static_cast<std::int32_t>(H::count_offset())));
        // ceil((count - header_bits) / 64), including zero for small objects.
        a_.alu(Alu::add, S64, scratch, Imm32{63 - H::header_bits});
        a_.shift(Shift::shr, S64, scratch, Imm8{6});
        return Mem::at(e, scratch, 8, displacement(base));
    }

    static Size width_size(std::uint64_t bytes) {
        switch (bytes) {
        case 1: return S8;
        case 2: return S16;
        case 4: return S32;
        default: return S64;
        }
    }

    // The scalar moves copy payload bits, including NaNs and signed zero.
    void load_heap_payload(mir::RegClass cls, const mir::Location& to, const Mem& at, std::uint64_t bytes) {
        if (cls == mir::RegClass::Xmm) {
            a_.movs(bytes == 4 ? Prec::single : Prec::dbl, xmm(to), at);
        } else if (bytes <= 2) {
            a_.movzx(S32, gpr(to), width_size(bytes), at);
        } else {
            a_.mov(width_size(bytes), gpr(to), at);
        }
    }

    void store_heap_payload(mir::RegClass cls, const mir::Location& from, const Mem& at, std::uint64_t bytes) {
        if (cls == mir::RegClass::Xmm) a_.movs(bytes == 4 ? Prec::single : Prec::dbl, at, xmm(from));
        else a_.mov(width_size(bytes), at, gpr(from));
    }

    // Calls `offset`'s helper (context first) keeping every allocatable
    // caller-saved register; the helper's result is in `scratch` after it.
    void call_saving(std::int32_t offset, const std::function<void()>& arguments) {
        static constexpr Gpr saved[] = {x64::rax, x64::rcx, x64::rdx, x64::rsi, x64::rdi, x64::r8, x64::r9, x64::r10};
        for (const auto r : saved) a_.push(r);
        arguments();
        a_.mov(S64, x64::rdi, context);
        call_helper(offset, static_cast<std::uint32_t>(8 * std::size(saved)));
        a_.mov(S64, scratch, x64::rax);
        for (auto i = std::size(saved); i > 0; --i) a_.pop(saved[i - 1]);
    }

    // Gives the full list whose entry `list` holds room for another element:
    // into a block at hand without leaving, or by the heap's helper. Then on
    // to `grown`; to `failed` when that helper fails. Keeps the registers of
    // call_saving.
    void grow_entry(Gpr list, Label grown, Label failed) {
        call_saving(off::try_grow_list, [&] { a_.mov(S64, x64::rsi, list); });
        a_.test(S64, scratch, scratch);
        a_.jcc(Cond::ne, grown);
        call_saving(off::grow_list, [&] { a_.mov(S64, x64::rsi, list); });
        a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
        a_.jcc(Cond::e, grown);
        a_.jmp(failed);
    }

    // NEURA_TIER3_VERIFY=1: the heap's consistency after an inline
    // allocation or append.
    void check_heap() {
        if (!f_.check_heap) return;
        call_saving(off::check_heap, [] {});
    }

    // The slow path of an allocation or append: the frame written back, the
    // block's step in the context, then the helper of exits[index] on the
    // argument uses, every allocatable register kept; its result into `d`
    // (when it has one), and on to `done`. A trap or an exception ends the
    // activation.
    void slow_path(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step, std::size_t arguments,
                   Label slow, Label done, const Gpr* d, Gpr t) {
        const auto pending = pending_;
        cold_.push_back([this, inst, ia, step, arguments, slow, done, d_reg = d ? *d : Gpr{0}, has_d = d != nullptr, t,
                         pending] {
            a_.bind(slow);
            if (step.inlined) return inlined_slow_path(inst, ia, step, arguments, t, pending);
            write_back_from(inst, ia, step, arguments + step.arguments, t);
            if (pending == 0) {
                a_.mov(S64, Mem::at(context, off::C), counter);
            } else {
                a_.lea(S64, scratch, Mem::at(counter, displacement(pending)));
                a_.mov(S64, Mem::at(context, off::C), scratch);
            }
            if (step.b_constant) store_kernel_steps(ia, inst.uses.size() - 1);
            store_arguments(inst, ia, arguments, step.arguments);
            call_saving(off::helper, [&] {
                a_.mov(S32, x64::rsi, imm32(step.index));
                a_.lea(S64, x64::rdx, Mem::at(x64::rsp, 64));
                a_.mov(S32, x64::rcx, imm32(step.arguments));
            });
            const auto failed = a_.label();
            a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
            a_.jcc(Cond::ne, failed);
            if (has_d) a_.mov(S64, d_reg, scratch);
            // A helper that succeeded just published this handle, including
            // a page-table entry even when there is no flat table.
            if (step.kind == Kind::AllocObject && step.b_value) {
                a_.mov(S64, t, Mem::at(context, off::handle_table));
                a_.mov(S64, t, Mem::at(t, static_cast<std::int32_t>(offsetof(H::HandleTable, pages))));
                a_.shift(Shift::shr, S64, scratch, Imm8{static_cast<std::uint8_t>(H::handle_page_bits())});
                a_.mov(S64, t, Mem::at(t, scratch, 8));
                a_.mov(S32, scratch, d_reg);
                a_.alu(Alu::and_, S32, scratch, imm32(H::handle_page_mask()));
                a_.mov(S64, t, Mem::at(t, static_cast<std::int32_t>(H::page_entries_offset())));
                a_.mov(S64, t, Mem::at(t, scratch, 8));
                if (ia.defs.size() == 2) a_.mov(S64, gpr(ia.defs[1]), t);
                a_.mov(S16, Mem::at(t, displacement(H::header_flags_offset())), imm32(step.b_value & 0xffff));
                if (const auto extra = step.b_value >> H::header_bits) {
                    a_.mov(S64, Mem::at(t, displacement(H::initialized_offset())), imm32(extra));
                }
                if (t3::concurrent_variant(f_.variant)) {
                    a_.alu(Alu::or_, S8, Mem::at(t, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::gc_dirty_flag_mask()});
                }
            }
            a_.jmp(done);
            a_.bind(failed);
            a_.alu(Alu::cmp, S32, Mem::at(context, off::status), imm32(static_cast<std::uint32_t>(t3::NativeStatus::Trapped)));
            a_.jcc(Cond::e, trapped_exit_);
            a_.jmp(exception_exit_);
        });
    }

    // The slow path inside inlined code: the values of every level of the
    // state into the context's value array (as a stub stores them), C in the
    // context, then the helper that materializes the frames, runs the
    // reference operation and leaves at its resume block; the activation
    // ends.
    void inlined_slow_path(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step, std::size_t arguments,
                           Gpr t, std::uint64_t pending) {
        a_.mov(S64, t, Mem::at(context, off::values));
        const auto at = [&](std::uint32_t value) { return Mem::at(t, displacement(8ULL * value)); };
        for (const auto& [use, value] : step.state_values) {
            const auto& location = ia.state_uses.at(use);
            if (in_register(location) && inst.state_uses.at(use).vreg.cls == mir::RegClass::Xmm) {
                a_.movs(Prec::dbl, at(value), xmm(location));
            } else if (in_register(location)) {
                a_.mov(S64, at(value), gpr(location));
            } else {
                a_.mov(S64, scratch, memory(location));
                a_.mov(S64, at(value), scratch);
            }
        }
        for (const auto& [value, bits] : step.state_constants) {
            if (simm32(bits)) {
                a_.mov(S64, at(value), imm32(bits));
            } else {
                a_.mov_constant(scratch, bits);
                a_.mov(S64, at(value), scratch);
            }
        }
        if (pending == 0) {
            a_.mov(S64, Mem::at(context, off::C), counter);
        } else {
            a_.lea(S64, scratch, Mem::at(counter, displacement(pending)));
            a_.mov(S64, Mem::at(context, off::C), scratch);
        }
        store_arguments(inst, ia, arguments, step.arguments);
        a_.mov(S64, x64::rdi, context);
        a_.mov(S32, x64::rsi, imm32(step.index));
        a_.mov(S64, x64::rdx, x64::rsp);
        a_.mov(S32, x64::rcx, imm32(step.arguments));
        a_.mov(S32, x64::r8, imm32(step.state));
        call_helper(nvm::tier3::offsets::inlined_helper);
        a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
        a_.jcc(Cond::e, left_exit_);
        a_.alu(Alu::cmp, S32, Mem::at(context, off::status), imm32(static_cast<std::uint32_t>(t3::NativeStatus::Trapped)));
        a_.jcc(Cond::e, trapped_exit_);
        a_.jmp(exception_exit_);
    }

    // Jumps to `slow` unless `cells` cells fit below the collection
    // threshold: live <= next and cells <= next - live. Leaves live in `t`.
    void cells_fit(std::uint64_t cells, Gpr t, Label slow, Gpr live_ptr = scratch) {
        a_.mov(S64, live_ptr, Mem::at(context, nvm::tier3::offsets::live_cells));
        a_.mov(S64, t, Mem::at(live_ptr));
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::next_collection));
        a_.mov(S64, scratch, Mem::at(scratch));
        if (cells == 1) {
            a_.alu(Alu::cmp, S64, t, scratch);
            a_.jcc(Cond::ae, slow);
            return;
        }
        a_.alu(Alu::sub, S64, scratch, t);
        a_.jcc(Cond::b, slow);
        if (simm32(cells)) {
            a_.alu(Alu::cmp, S64, scratch, imm32(cells));
        } else {
            a_.push(t);
            a_.mov_constant(t, cells);
            a_.alu(Alu::cmp, S64, scratch, t);
            a_.pop(t);
        }
        a_.jcc(Cond::b, slow);
    }

    // live += cells (live is in `t`). The peak follows when the live cells
    // fall or it is read (t3::Context::peak_cells).
    void count_cells(std::uint64_t cells, Gpr t, Gpr live_ptr = scratch) {
        if (simm32(cells)) {
            a_.alu(Alu::add, S64, t, imm32(cells));
        } else {
            a_.mov_constant(scratch, cells);
            a_.alu(Alu::add, S64, t, scratch);
        }
        if (live_ptr == scratch) {
            a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::live_cells));
            a_.mov(S64, Mem::at(scratch), t);
        } else {
            a_.mov(S64, Mem::at(live_ptr), t);
        }
        raise_most_cells(t);
    }

    // NEURA_TIER3_VERIFY=1 or =code: the live cells grew to `live`
    // (t3::Context::most_cells). Every register is kept.
    void raise_most_cells(Gpr live) {
        if (!f_.check_peak) return;
        const auto below = a_.label();
        a_.push(scratch);
        a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::most_cells));
        a_.alu(Alu::cmp, S64, Mem::at(scratch), live);
        a_.jcc(Cond::ae, below);
        a_.mov(S64, Mem::at(scratch), live);
        a_.bind(below);
        a_.pop(scratch);
    }

    // The cells of a frame that is pushed, as push_frame charges them in a
    // run with a scheduler: `slow` when they do not fit below the collection
    // threshold. They take from what small allocations share, whose
    // allowance ends.
    void enter_cells(std::uint64_t cells, Gpr t, Gpr live_ptr, Label slow) {
        cells_fit(cells, t, slow, live_ptr);
        count_cells(cells, t, live_ptr);
        discard_object_limit();
    }

    void heap(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        switch (step.kind) {
        case Kind::Lookup: {
            const auto h = gpr(ia.uses[0]);
            const auto d = gpr(ia.defs[0]);
            const auto fail = stub(inst, ia);
            const auto done = a_.label();
            if ((step.imm & 1U) != 0) {
                const auto handle = a_.label();
                a_.test(S64, h, h);
                a_.jcc(Cond::ne, handle);
                a_.alu(Alu::xor_, S32, d, d);
                a_.jmp(done);
                a_.bind(handle);
            }
            const auto slow_lookup = a_.label();
            a_.alu(Alu::cmp, S64, h, Mem::at(context, o3::flat_capacity));
            a_.jcc(Cond::ae, slow_lookup);
            a_.mov(S64, scratch, Mem::at(context, o3::flat_handles));
            if (d != h) {
                a_.mov(S64, d, Mem::at(scratch, h, 8, 0));
                a_.test(S64, d, d);
                a_.jcc(Cond::e, fail);
            } else {
                a_.mov(S64, scratch, Mem::at(scratch, h, 8, 0));
                a_.test(S64, scratch, scratch);
                a_.jcc(Cond::e, fail);
                a_.mov(S64, d, scratch);
            }
            a_.bind(done);
            cold_.push_back([this, slow_lookup, done, fail, h, d] {
                const auto pick = [&](Gpr avoid1, Gpr avoid2, Gpr avoid3) {
                    for (const auto r : {x64::rax, x64::rcx, x64::rdx, x64::rsi}) {
                        if (r != avoid1 && r != avoid2 && r != avoid3) return r;
                    }
                    return x64::rdi;
                };
                const auto tmp1 = pick(h, d, x64::r11);
                const auto tmp2 = pick(h, d, tmp1);
                const auto slow_fail = a_.label();
                a_.bind(slow_lookup);
                a_.push(tmp1);
                a_.push(tmp2);
                a_.mov(S32, tmp1, h);
                a_.alu(Alu::and_, S32, tmp1, imm32(H::handle_page_mask()));
                a_.mov(S64, scratch, h);
                a_.shift(Shift::shr, S64, scratch, Imm8{static_cast<std::uint8_t>(H::handle_page_bits())});
                a_.mov(S64, tmp2, Mem::at(context, nvm::tier3::offsets::handle_table));
                a_.alu(Alu::cmp, S64, scratch,
                       Mem::at(tmp2, static_cast<std::int32_t>(offsetof(H::HandleTable, count))));
                a_.jcc(Cond::ae, slow_fail);
                a_.mov(S64, tmp2, Mem::at(tmp2, static_cast<std::int32_t>(offsetof(H::HandleTable, pages))));
                a_.mov(S64, tmp2, Mem::at(tmp2, scratch, 8, 0));
                a_.test(S64, tmp2, tmp2);
                a_.jcc(Cond::e, slow_fail);
                a_.mov(S64, tmp2, Mem::at(tmp2, static_cast<std::int32_t>(H::page_entries_offset())));
                a_.mov(S64, tmp2, Mem::at(tmp2, tmp1, 8, 0));
                a_.test(S64, tmp2, tmp2);
                a_.jcc(Cond::e, slow_fail);
                a_.mov(S64, d, tmp2);
                a_.pop(tmp2);
                a_.pop(tmp1);
                a_.jmp(done);
                a_.bind(slow_fail);
                a_.pop(tmp2);
                a_.pop(tmp1);
                a_.jmp(fail);
            });
            return;
        }
        case Kind::CheckNotNil: {
            const auto h = gpr(ia.uses[0]);
            a_.test(S64, h, h);
            a_.jcc(Cond::e, stub(inst, ia));
            return;
        }
        case Kind::CheckKind: {
            const auto e = gpr(ia.uses[0]);
            const auto fail = stub(inst, ia);
            const auto passed = a_.label();
            if (step.checked) {
                a_.test(S64, e, e);
                a_.jcc(Cond::e, passed);
            }
            type_test(e, step.index, fail, scratch);
            a_.bind(passed);
            return;
        }
        case Kind::CheckInit: {
            const auto e = gpr(ia.uses[0]);
            const auto byte = Mem::at(e, displacement(H::field_flag_offset(step.imm)));
            a_.test(S8, byte, imm32(H::field_flag_mask(step.imm)));
            a_.jcc(Cond::e, stub(inst, ia));
            return;
        }
        case Kind::CheckIndex: {
            const auto i = gpr(ia.uses[0]);
            if (step.b_constant) {
                a_.alu(Alu::cmp, S64, i, imm32(step.b_value));
            } else if (in_register(ia.uses[1])) {
                a_.alu(Alu::cmp, S64, i, gpr(ia.uses[1]));
            } else {
                a_.alu(Alu::cmp, S64, i, memory(ia.uses[1]));
            }
            a_.jcc(Cond::ae, stub(inst, ia));
            return;
        }
        case Kind::CheckGlobalInit: {
            a_.mov(S64, scratch, Mem::at(context, o3::global_initialized));
            a_.movzx(S32, scratch, S8, Mem::at(scratch, displacement(step.imm)));
            a_.test(S32, scratch, scratch);
            a_.jcc(Cond::e, stub(inst, ia));
            return;
        }
        case Kind::TestKind: {
            const auto e = gpr(ia.uses[0]);
            const auto d = gpr(ia.defs[0]);
            const auto t = Gpr{ia.temps_gpr.at(0)};
            const auto done = a_.label();
            a_.alu(Alu::xor_, S32, t, t);
            a_.test(S64, e, e);
            a_.jcc(Cond::e, done);
            type_test(e, step.index, done, scratch);
            a_.mov(S32, t, Imm32{1});
            a_.bind(done);
            a_.mov(S64, d, t);
            return;
        }
        case Kind::LoadTag:
            a_.mov(S32, gpr(ia.defs[0]), Mem::at(gpr(ia.uses[0]), static_cast<std::int32_t>(H::type_offset())));
            return;
        case Kind::LoadField: {
            const auto at = field(gpr(ia.uses[0]), step.imm, step.index);
            load_heap_payload(inst.defs[0].vreg.cls, ia.defs[0], at, 8);
            return;
        }
        case Kind::LoadLength:
            a_.mov(S64, gpr(ia.defs[0]), Mem::at(gpr(ia.uses[0]), static_cast<std::int32_t>(H::length_offset())));
            return;
        case Kind::LoadData:
            a_.mov(S64, gpr(ia.defs[0]), Mem::at(gpr(ia.uses[0]), static_cast<std::int32_t>(H::data_offset())));
            return;
        case Kind::LoadStorage:
            a_.movzx(S32, gpr(ia.defs[0]), S8, Mem::at(gpr(ia.uses[0]), static_cast<std::int32_t>(H::storage_width_offset())));
            return;
        case Kind::LoadVersion:
            a_.mov(S64, gpr(ia.defs[0]), Mem::at(gpr(ia.uses[0]), static_cast<std::int32_t>(H::list_version_offset())));
            return;
        case Kind::LoadElement:
        case Kind::StoreElement: {
            const auto p = gpr(ia.uses[0]);
            const auto i = gpr(ia.uses[1]);
            const bool load = step.kind == Kind::LoadElement;
            if (!load && step.ref_write && t3::concurrent_variant(f_.variant)) {
                // All width paths below commit the store without a safepoint.
                a_.mov(S64, scratch, Mem::at(context, o3::gc_sequence_write));
                a_.mov(S8, Mem::at(scratch, 0), Imm32{1});
            }
            const auto val_use = step.b_constant ? 2U : 3U;
            if (!load && step.ref_write) {
                if (ia.uses.size() > val_use + 1) {
                    mark_old_dirty(gpr(ia.uses[val_use + 1]));
                } else {
                    a_.mov(S64, scratch, Mem::at(context, o3::old_gen_dirty));
                    a_.mov(S8, Mem::at(scratch, H::old_elements_offset()), Imm32{1});
                }
            }
            if (step.from_entry) a_.mov(S64, scratch, Mem::at(p, static_cast<std::int32_t>(H::data_offset())));
            const auto access = [&](std::uint64_t bytes) {
                const auto at = Mem::at(step.from_entry ? scratch : p, i, static_cast<unsigned>(bytes), 0);
                if (load) load_heap_payload(inst.defs[0].vreg.cls, ia.defs[0], at, bytes);
                else store_heap_payload(inst.uses[val_use].vreg.cls, ia.uses[val_use], at, bytes);
            };
            if (step.imm == 8 || step.b_constant) {
                access(step.imm);
                return;
            }
            // The storage is the declared width, or eight bytes once widened.
            const auto wide = a_.label();
            const auto done = a_.label();
            if (step.from_entry) {
                a_.alu(Alu::cmp, S8, Mem::at(p, static_cast<std::int32_t>(H::storage_width_offset())), imm32(step.imm));
            } else if (in_register(ia.uses[2])) a_.alu(Alu::cmp, S64, gpr(ia.uses[2]), imm32(step.imm));
            else a_.alu(Alu::cmp, S64, memory(ia.uses[2]), imm32(step.imm));
            a_.jcc(Cond::ne, wide);
            access(step.imm);
            if (step.from_entry) {
                // A combined load checks the width at each access. Let
                // the declared width fall through. The other edge still
                // has the data in scratch and the original index in i.
                const auto cls = inst.defs[0].vreg.cls;
                const auto to = ia.defs[0];
                cold_.push_back([this, wide, done, cls, to, i] {
                    a_.bind(wide);
                    load_heap_payload(cls, to, Mem::at(scratch, i, 8, 0), 8);
                    a_.jmp(done);
                });
            } else {
                a_.jmp(done);
                a_.bind(wide);
                access(8);
            }
            a_.bind(done);
            return;
        }
        case Kind::ResultWord:
            a_.mov(S64, gpr(ia.defs[0]), Mem::at(context, off::result_words + static_cast<std::int32_t>(8 * (step.imm - 1))));
            return;
        case Kind::LoadGlobal:
            a_.mov(S64, scratch, Mem::at(context, o3::globals));
            load_heap_payload(inst.defs[0].vreg.cls, ia.defs[0], Mem::at(scratch, displacement(8 * step.imm)), 8);
            return;
        case Kind::StoreGlobal:
            a_.mov(S64, scratch, Mem::at(context, o3::globals));
            store_heap_payload(inst.uses[0].vreg.cls, ia.uses[0], Mem::at(scratch, displacement(8 * step.imm)), 8);
            a_.mov(S64, scratch, Mem::at(context, o3::global_initialized));
            a_.mov(S8, Mem::at(scratch, displacement(step.imm)), Imm32{1});
            return;
        case Kind::StoreField: {
            const auto e = gpr(ia.uses[0]);
            store_heap_payload(inst.uses[1].vreg.cls, ia.uses[1], field(e, step.imm, step.index), 8);
            // The snapshot records outgoing handles, not scalar payloads.
            // An allocating probe stores only into its own new objects,
            // which cannot be old, but still need the snapshot barrier.
            if (step.ref_write) {
                dirty_row(e);
                if (!probe_) mark_old_dirty(e);
            }
            if (!step.initialized) {
                a_.alu(Alu::or_, S8, Mem::at(e, displacement(H::field_flag_offset(step.imm))), imm32(H::field_flag_mask(step.imm)));
            }
            return;
        }
        case Kind::Select: {
            const auto index = gpr(ia.uses[0]);
            const auto d = gpr(ia.defs[0]);
            const auto done = a_.label();
            for (std::uint64_t k = 0; k + 1 < step.imm; ++k) {
                const auto next = a_.label();
                a_.alu(Alu::cmp, S64, index, imm32(k));
                a_.jcc(Cond::ne, next);
                load(d, ia.uses[1 + k]);
                a_.jmp(done);
                a_.bind(next);
            }
            load(d, ia.uses[step.imm]);
            a_.bind(done);
            return;
        }
        case Kind::Widen:
            a_.mov(S64, x64::rdi, context);
            call_helper(o3::set_element);
            check_status(Label{}, false);
            return;
        case Kind::AllocObject: return allocate(inst, ia, step);
        case Kind::Append:
            if (const auto run = run_of_.find(inst.opcode); run != run_of_.end() && !in_copy_) {
                if (run->second.second == 0 && !uses_append_end(inst)) discard_object_limit();
                return append_in_run(inst, ia, step, run->second.first, run->second.second);
            }
            if (!uses_append_end(inst)) discard_object_limit();
            return append(inst, ia, step);
        case Kind::FastOp: return fast_op(inst, ia, step);
        case Kind::TextEqual: return text_equal(ia);
        case Kind::PureKernel: return pure_kernel(inst, ia, step);
        case Kind::TextKernel: return text_kernel(inst, ia, step);
        case Kind::TextRun: return step.literal ? literal_run(ia, step) : text_run(ia, step);
        case Kind::RunByte: return run_byte(ia, step);
        default: break;
        }
        throw EmitError("an unknown machine instruction");
    }

    void text_equal(const mir::InstAllocation& ia) {
        const auto e1 = gpr(ia.uses[0]);
        const auto e2 = gpr(ia.uses[1]);
        const auto d = gpr(ia.defs[0]);
        const Gpr rem{ia.temps_gpr.at(0)}, off_r{ia.temps_gpr.at(1)};
        const auto done = a_.label();
        const auto words = a_.label();
        const auto short2 = a_.label();
        const auto tiny = a_.label();
        const auto wide = a_.label();
        const auto loop = a_.label();
        const auto base = static_cast<std::int32_t>(H::inline_data_offset());

        // Every path reaches done with ZF set exactly for equal texts.
        a_.alu(Alu::cmp, S64, e1, e2);
        a_.jcc(Cond::e, done);
        a_.mov(S64, rem, Mem::at(e1, static_cast<std::int32_t>(H::length_offset())));
        a_.alu(Alu::cmp, S64, rem, Mem::at(e2, static_cast<std::int32_t>(H::length_offset())));
        a_.jcc(Cond::ne, done);

        // At lengths [n, 2n), the first and last n bytes cover the text
        // without reading padding, even if both loads overlap.
        const auto ends = [&](Size size, std::int32_t n) {
            a_.mov(size, scratch, Mem::at(e1, base));
            a_.alu(Alu::cmp, size, scratch, Mem::at(e2, base));
            a_.jcc(Cond::ne, done);
            a_.mov(size, scratch, Mem::at(e1, rem, 1, base - n));
            a_.alu(Alu::cmp, size, scratch, Mem::at(e2, rem, 1, base - n));
            a_.jmp(done);
        };
        a_.alu(Alu::cmp, S64, rem, Imm32{8});
        a_.jcc(Cond::ae, words);
        a_.alu(Alu::cmp, S64, rem, Imm32{4});
        a_.jcc(Cond::b, short2);
        ends(S32, 4);
        a_.bind(short2);
        a_.alu(Alu::cmp, S64, rem, Imm32{2});
        a_.jcc(Cond::b, tiny);
        ends(S16, 2);
        a_.bind(tiny);
        a_.test(S64, rem, rem);
        a_.jcc(Cond::e, done);
        a_.movzx(S32, scratch, S8, Mem::at(e1, base));
        a_.alu(Alu::cmp, S8, scratch, Mem::at(e2, base));
        a_.jmp(done);
        a_.bind(words);
        a_.alu(Alu::cmp, S64, rem, Imm32{16});
        a_.jcc(Cond::ae, wide);
        ends(S64, 8);

        // Compare whole vectors, then one at the very end. Neither
        // inline payload has to be aligned for the vector loads.
        a_.bind(wide);
        const auto chunk = [&](Gpr at) {
            const Xmm tmp{ia.temps_xmm.at(0)};
            a_.movups(x64::xmm15, Mem::at(e1, at, 1, base));
            a_.movups(tmp, Mem::at(e2, at, 1, base));
            a_.pcmpeqb(x64::xmm15, tmp);
            a_.pmovmskb(scratch, x64::xmm15);
            a_.alu(Alu::cmp, S32, scratch, Imm32{0xffff});
        };
        a_.alu(Alu::xor_, S32, off_r, off_r);
        a_.alu(Alu::sub, S64, rem, Imm32{16});
        a_.bind(loop);
        chunk(off_r);
        a_.jcc(Cond::ne, done);
        a_.alu(Alu::add, S64, off_r, Imm32{16});
        a_.alu(Alu::cmp, S64, off_r, rem);
        a_.jcc(Cond::b, loop);
        chunk(rem);
        a_.bind(done);
        a_.setcc(Cond::e, d);
        a_.movzx(S32, d, S8, d);
    }

    // Leaves by `fail` unless C, the kernel steps charged up to `k_next` and
    // the blocks that follow fit the room.
    void check_kernel_steps(Gpr k_next, const Step& step, Label fail) {
        if (t3::task_variant(f_.variant)) {
            // The kernel's own steps, which may be many, must not carry into
            // the polls.
            a_.mov(S64, scratch, k_next);
            a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
            a_.alu(Alu::cmp, S64, scratch, imm32(t3::packed::kernel_steps));
            a_.jcc(Cond::a, fail);
        }
        const auto add_p = static_cast<std::uint64_t>(step.index) + pending_;
        if (add_p <= 0x7FFFFFFFULL) {
            a_.lea(S64, scratch, Mem::at(counter, k_next, 1, static_cast<std::int32_t>(add_p)));
        } else {
            a_.mov_constant(scratch, add_p);
            a_.alu(Alu::add, S64, scratch, counter);
            a_.alu(Alu::add, S64, scratch, k_next);
        }
        a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
        check_room(fail);
    }

    // The kernel is called as C calls it: the allocator put the arguments
    // where the convention takes them and keeps nothing else in a register
    // the call destroys. It touches neither the frame nor the heap, so
    // nothing is written back for it.
    void pure_kernel(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        namespace t3d = t3::detail;
        const auto& info = kernels::kKernels[step.imm];
        check_kernel_steps(gpr(ia.uses[0]), step, stub(inst, ia));
        // A text is its entry so far.
        std::size_t use = 1;
        for (std::size_t p = 0; p < t3d::pure_kernel_arguments(info); ++p) {
            if (info.params[p] != kernels::Kind::Text) {
                ++use;
                continue;
            }
            a_.alu(Alu::add, S64, gpr(ia.uses[use]), imm32(static_cast<std::uint32_t>(H::inline_data_offset())));
            use += 2;
        }
        const bool outcome = t3d::kernel_outcome(info);
        const bool status = !outcome && t3d::kernel_result_pointer(info);
        bool pushed = false;
        if (outcome || status) {
            static constexpr Gpr registers[] = {x64::rdi, x64::rsi, x64::rdx, x64::rcx, x64::r8, x64::r9};
            const auto before = static_cast<std::size_t>(
                std::count_if(inst.uses.begin() + 1, inst.uses.end(),
                              [](const mir::Operand& operand) { return operand.vreg.cls == mir::RegClass::Gpr; }));
            const auto place = Mem::at(context, static_cast<std::int32_t>(offsetof(t3::Context, kernel_result)));
            if (outcome) {
                // Both start as 0, so that neither is an earlier call's.
                for (std::uint32_t i = 0; i < t3d::outcome_words; ++i) {
                    const auto word = Mem::at(context, off::result_words + static_cast<std::int32_t>(8 * i));
                    a_.mov(S64, word, Imm32{0});
                    a_.lea(S64, registers[before + i], word);
                }
            } else if (before < std::size(registers)) {
                a_.lea(S64, registers[before], place);
            } else {
                a_.lea(S64, scratch, place);
                a_.alu(Alu::sub, S64, x64::rsp, Imm32{16});
                a_.mov(S64, Mem::at(x64::rsp), scratch);
                pushed = true;
            }
        }
        a_.mov(S64, scratch, Mem::at(context, static_cast<std::int32_t>(offsetof(t3::Context, kernel_functions))));
        a_.call(Mem::at(scratch, static_cast<std::int32_t>(step.imm * sizeof(kernels::Function))));
        if (pushed) a_.alu(Alu::add, S64, x64::rsp, Imm32{16});
        const auto place = Mem::at(context, static_cast<std::int32_t>(offsetof(t3::Context, kernel_result)));
        if (status) {
            // Any status but success is a trap, which tier 1 raises.
            a_.test(S32, x64::rax, x64::rax);
            a_.jcc(Cond::ne, stub(inst, ia, t3::Reason::StateTraps));
        }
        if (outcome) {
            // An error is a result; the other statuses are traps.
            const auto good = a_.label();
            a_.test(S32, x64::rax, x64::rax);
            a_.jcc(Cond::e, good);
            a_.lea(S32, scratch, Mem::at(x64::rax, -static_cast<std::int32_t>(t3d::first_kernel_error)));
            a_.alu(Alu::cmp, S32, scratch, imm32(t3d::last_kernel_error - t3d::first_kernel_error));
            a_.jcc(Cond::ae, stub(inst, ia, t3::Reason::StateTraps));
            a_.bind(good);
        }
        const auto result = t3d::pure_kernel_result(info);
        if (f_.check_heap && !status && result != kernels::Kind::F64 && kernels::scalar_width(result) < 64) {
            // NEURA_TIER3_VERIFY=1: the convention leaves the bits above a
            // narrow result open, whatever this kernel's compiler put there.
            a_.mov_constant(scratch, ~std::uint64_t{0} << kernels::scalar_width(result));
            a_.alu(Alu::or_, S64, x64::rax, scratch);
        }
        switch (result) {
        case kernels::Kind::F64: return;
        case kernels::Kind::Bool:
            if (status) a_.movzx(S32, x64::rax, S8, place);
            else a_.movzx(S32, x64::rax, S8, x64::rax);
            return;
        case kernels::Kind::I32:
        case kernels::Kind::U32:
            // The bits above are the convention's to leave as they are.
            if (status) a_.mov(S32, x64::rax, place);
            else a_.mov(S32, x64::rax, x64::rax);
            return;
        default:
            if (status) a_.mov(S64, x64::rax, place);
            return;
        }
    }

    // The rest of a text's hash from the byte at `index` on, 0 or 1, so that
    // an even number is left: the odd pair, the odd four bytes, then eight at
    // a time. No load reaches past the text. pmaddubsw makes 31 * a + b of
    // each two bytes, at most 8,160, and pmaddwd 961 * p + q of each two of
    // those, the hash of four bytes. The hash of eight is 31^4 * x + y, the
    // high half of the 64-bit product of y:x and 31^4:1.
    template <typename Pair>
    void hash_blocks(Gpr e, const Mem& length, std::int32_t base_off, Gpr hash, Gpr index, const Pair& pair,
                     Label done) {
        constexpr std::uint32_t power4 = 923521;      // 31^4
        constexpr std::uint32_t power8 = 2487512833;  // 31^8 modulo 2^32
        const Xmm x = x64::xmm15;
        const auto fours = a_.label(), eights = a_.label(), loop = a_.label();
        const auto fold = [&] {
            a_.pmaddubsw(x, constant(0x011F011F011F011F, 0x011F011F011F011F));
            a_.pmaddwd(x, constant(0x000103C1000103C1, 0x000103C1000103C1));
        };
        a_.test(S32, length, Imm32{2});
        a_.jcc(Cond::e, fours);
        pair();
        a_.bind(fours);
        a_.test(S32, length, Imm32{4});
        a_.jcc(Cond::e, eights);
        a_.movs(Prec::single, x, Mem::at(e, index, 1, base_off));
        fold();
        a_.imul(S32, hash, hash, imm32(power4));
        a_.movd(scratch, x);
        a_.alu(Alu::add, S32, hash, scratch);
        a_.alu(Alu::add, S64, index, Imm32{4});
        a_.bind(eights);
        a_.alu(Alu::cmp, S64, index, length);
        a_.jcc(Cond::ae, done);
        a_.bind(loop);
        a_.movs(Prec::dbl, x, Mem::at(e, index, 1, base_off));
        fold();
        a_.movq(scratch, x);
        a_.imul(S64, scratch, constant(std::uint64_t{power4} << 32 | 1));
        a_.shift(Shift::shr, S64, scratch, Imm8{32});
        a_.imul(S32, hash, hash, Imm32{static_cast<std::int32_t>(power8)});
        a_.alu(Alu::add, S32, hash, scratch);
        a_.alu(Alu::add, S64, index, Imm32{8});
        a_.alu(Alu::cmp, S64, index, length);
        a_.jcc(Cond::b, loop);
    }

    void text_kernel(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        const auto e = gpr(ia.uses[0]);
        const auto k_next = gpr(ia.uses[1]);
        const auto d = gpr(ia.defs[0]);
        const Gpr t1{ia.temps_gpr.at(0)}, t2{ia.temps_gpr.at(1)};
        check_kernel_steps(k_next, step, stub(inst, ia));
        const auto base_off = static_cast<std::int32_t>(H::inline_data_offset());
        const auto loop = a_.label();
        const auto done = a_.label();
        switch (static_cast<t3::TextKernelKind>(step.imm)) {
        case t3::TextKernelKind::SpacePrefix: {
            const auto cont = a_.label();
            a_.alu(Alu::xor_, S32, t1, t1);
            a_.mov(S64, t2, Mem::at(e, static_cast<std::int32_t>(H::length_offset())));
            a_.bind(loop);
            a_.alu(Alu::cmp, S64, t1, t2);
            a_.jcc(Cond::ae, done);
            a_.movzx(S32, scratch, S8, Mem::at(e, t1, 1, base_off));
            a_.alu(Alu::cmp, S32, scratch, Imm32{32});
            a_.jcc(Cond::e, cont);
            a_.alu(Alu::sub, S32, scratch, Imm32{9});
            a_.alu(Alu::cmp, S32, scratch, Imm32{4});
            a_.jcc(Cond::a, done);
            a_.bind(cont);
            a_.alu(Alu::add, S64, t1, Imm32{1});
            a_.jmp(loop);
            a_.bind(done);
            a_.mov(S64, d, t1);
            return;
        }
        case t3::TextKernelKind::SpaceSuffix: {
            const auto cont = a_.label();
            a_.mov(S64, t1, Mem::at(e, static_cast<std::int32_t>(H::length_offset())));
            a_.bind(loop);
            a_.test(S64, t1, t1);
            a_.jcc(Cond::e, done);
            a_.movzx(S32, scratch, S8, Mem::at(e, t1, 1, base_off - 1));
            a_.alu(Alu::cmp, S32, scratch, Imm32{32});
            a_.jcc(Cond::e, cont);
            a_.alu(Alu::sub, S32, scratch, Imm32{9});
            a_.alu(Alu::cmp, S32, scratch, Imm32{4});
            a_.jcc(Cond::a, done);
            a_.bind(cont);
            a_.alu(Alu::sub, S64, t1, Imm32{1});
            a_.jmp(loop);
            a_.bind(done);
            a_.mov(S64, d, t1);
            return;
        }
        case t3::TextKernelKind::BlankPrefix:
            a_.alu(Alu::xor_, S32, t1, t1);
            a_.mov(S64, t2, Mem::at(e, static_cast<std::int32_t>(H::length_offset())));
            a_.bind(loop);
            a_.alu(Alu::cmp, S64, t1, t2);
            a_.jcc(Cond::ae, done);
            a_.movzx(S32, scratch, S8, Mem::at(e, t1, 1, base_off));
            a_.alu(Alu::cmp, S32, scratch, Imm32{32});
            a_.jcc(Cond::a, done);
            a_.alu(Alu::add, S64, t1, Imm32{1});
            a_.jmp(loop);
            a_.bind(done);
            a_.mov(S64, d, t1);
            return;
        case t3::TextKernelKind::BlankSuffix:
            a_.mov(S64, t1, Mem::at(e, static_cast<std::int32_t>(H::length_offset())));
            a_.bind(loop);
            a_.test(S64, t1, t1);
            a_.jcc(Cond::e, done);
            a_.movzx(S32, scratch, S8, Mem::at(e, t1, 1, base_off - 1));
            a_.alu(Alu::cmp, S32, scratch, Imm32{32});
            a_.jcc(Cond::a, done);
            a_.alu(Alu::sub, S64, t1, Imm32{1});
            a_.jmp(loop);
            a_.bind(done);
            a_.mov(S64, d, t1);
            return;
        case t3::TextKernelKind::HashString: {
            // Return empty, single-byte and two-byte hashes directly.
            const auto length = Mem::at(e, static_cast<std::int32_t>(H::length_offset()));
            a_.mov(S64, t2, length);
            a_.alu(Alu::xor_, S32, t1, t1);
            a_.alu(Alu::cmp, S64, t2, Imm32{1});
            a_.jcc(Cond::b, done);
            a_.movzx(S32, t1, S8, Mem::at(e, base_off));
            a_.jcc(Cond::e, done);
            const auto longer = a_.label();
            a_.alu(Alu::cmp, S64, t2, Imm32{2});
            a_.jcc(Cond::ne, longer);
            a_.imul(S32, t1, t1, Imm32{31});
            a_.movzx(S32, scratch, S8, Mem::at(e, base_off + 1));
            a_.alu(Alu::add, S32, t1, scratch);
            a_.jmp(done);

            // The budget check above covers both paths. Only large inputs
            // can use the vectorized loop in neura_hash.c. The pure kernel
            // reads the text without a safepoint or any change to the VM.
            const auto large = a_.label();
            a_.bind(longer);
            a_.alu(Alu::cmp, S64, t2, Imm32{4096});
            a_.jcc(Cond::ae, large);
            cold_.push_back([this, large, length, e, t1, done] {
                a_.bind(large);
                preserving_registers([&](std::uint32_t) {
                    // System V AMD64 passes neura_text in rdi and rsi.
                    // Read both parts before clobbering either possible base.
                    a_.lea(S64, scratch, Mem::at(e, base_off));
                    a_.mov(S64, x64::rsi, length);
                    a_.mov(S64, x64::rdi, scratch);
                    a_.call(Mem::at(context, offsetof(t3::Context, hash_string)));
                });
                a_.mov(S32, t1, scratch);
                a_.jmp(done);
            });

            // At odd lengths the first byte is already in t1. Fold the
            // remaining pairs as (31 * 31) * h + 31 * a + b modulo 2^32.
            const auto pair = [this, e, base_off, t1, t2] {
                a_.imul(S32, t1, t1, Imm32{961});
                a_.movzx(S32, scratch, S8, Mem::at(e, t2, 1, base_off));
                a_.imul(S32, scratch, scratch, Imm32{31});
                a_.alu(Alu::add, S32, t1, scratch);
                a_.movzx(S32, scratch, S8, Mem::at(e, t2, 1, base_off + 1));
                a_.alu(Alu::add, S32, t1, scratch);
                a_.alu(Alu::add, S64, t2, Imm32{2});
            };
            // The first byte of an odd length is in t1, an even one starts at zero.
            const auto start = [this, t1, t2] {
                const auto odd = a_.label();
                a_.test(S32, t2, Imm32{1});
                a_.mov(S32, t2, Imm32{1});
                a_.jcc(Cond::ne, odd);
                a_.alu(Alu::xor_, S32, t1, t1);
                a_.alu(Alu::xor_, S32, t2, t2);
                a_.bind(odd);
            };
            if (features().ssse3) {
                // Up to four bytes go in pairs, without a jump: there the
                // vector unit does not pay.
                const auto more = a_.label();
                a_.alu(Alu::cmp, S64, t2, Imm32{4});
                a_.jcc(Cond::a, more);
                cold_.push_back([this, more, start, pair, e, length, base_off, t1, t2, done] {
                    a_.bind(more);
                    start();
                    hash_blocks(e, length, base_off, t1, t2, pair, done);
                    a_.jmp(done);
                });
            }
            start();
            a_.bind(loop);
            pair();
            a_.alu(Alu::cmp, S64, t2, length);
            a_.jcc(Cond::b, loop);
            a_.bind(done);
            a_.mov(S32, d, t1);
            return;
        }
        }
    }

    void fast_op(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        if (t3::removes_last(step.imm)) return remove_last(inst, ia, step);
        namespace o3 = nvm::tier3::offsets;
        const auto d = gpr(ia.defs[0]);
        const Gpr t{ia.temps_gpr.at(0)};
        const auto slow = a_.label();
        const auto done = a_.label();
        slow_path(inst, ia, step, 0, slow, done, &d, t);
        // The call keeps no vector register, and when it makes nothing the slow
        // path reads the arguments and the frame's values again: those that are
        // in vector registers wait on the stack. The slow path does not leave
        // native code before it has made its result, so nothing reads the
        // frame's values there today; an early exit in it would.
        std::vector<Xmm> waiting;
#ifdef NEURA_TEST_FRAME_HOOKS
        // For tests: two registers that need not wait do too, before the
        // others, and the helper's caller overwrites them all below. In plain
        // code more values stay in registers than under NEURA_TIER3_VERIFY=1.
        const bool more = std::getenv("NEURA_TIER3_TEST_WAITING") != nullptr;
        for (std::uint8_t r = 0; more && r < 15 && waiting.size() < 2; ++r) {
            const auto used = [&](const mir::Location& use) { return in_register(use) && use.file == mir::RegClass::Xmm && xmm(use) == Xmm{r}; };
            if (std::ranges::none_of(ia.uses, used)) waiting.push_back(Xmm{r});
        }
#else
        constexpr bool more = false;
#endif
        for (std::size_t i = 0; i < ia.uses.size(); ++i) {
            if (!in_register(ia.uses[i]) || inst.uses[i].vreg.cls != mir::RegClass::Xmm) continue;
            const auto value = xmm(ia.uses[i]);
            if (std::find(waiting.begin(), waiting.end(), value) == waiting.end()) waiting.push_back(value);
        }
        const auto held = static_cast<std::uint32_t>((8 * waiting.size() + 15) / 16 * 16);
        const auto refused = a_.label();
        if (held != 0) {
            cold_.push_back([this, waiting, held, refused, slow] {
                a_.bind(refused);
                for (std::size_t i = 0; i < waiting.size(); ++i) a_.movs(Prec::dbl, waiting[i], Mem::at(x64::rsp, displacement(8 * i)));
                a_.alu(Alu::add, S64, x64::rsp, imm32(held));
                a_.jmp(slow);
            });
        }
        const auto call = [this, inst, ia, step, slow, refused, waiting, held, d, more = more] {
            if (t3::charges_steps(step.imm)) {
                if (pending_ == 0) {
                    a_.mov(S64, Mem::at(context, off::C), counter);
                } else {
                    a_.lea(S64, scratch, Mem::at(counter, displacement(pending_)));
                    a_.mov(S64, Mem::at(context, off::C), scratch);
                }
                if (step.b_constant) store_kernel_steps(ia, inst.uses.size() - 1);
            }
            store_arguments(inst, ia, 0, step.arguments);
            if (held != 0) {
                a_.alu(Alu::sub, S64, x64::rsp, imm32(held));
                for (std::size_t i = 0; i < waiting.size(); ++i) a_.movs(Prec::dbl, Mem::at(x64::rsp, displacement(8 * i)), waiting[i]);
            }
            call_saving(o3::fast_op, [&] {
                a_.mov_constant(x64::rsi, step.imm);
                a_.lea(S64, x64::rdx, Mem::at(x64::rsp, static_cast<std::int32_t>(64 + held)));
                a_.mov(S32, x64::rcx, imm32(step.arguments));
            });
            if (f_.check_heap || more) {
                // NEURA_TIER3_VERIFY=1 (not =code, whose code is that of a plain
                // run): a call keeps no vector register, whichever the helper
                // happened to leave alone.
                for (std::uint8_t r = 0; r < 15; ++r) a_.movs(Prec::dbl, Xmm{r}, constant(canonical_nan64));
            }
            a_.test(S64, scratch, scratch);
            a_.jcc(Cond::e, held != 0 ? refused : slow);
            if (held != 0) a_.alu(Alu::add, S64, x64::rsp, imm32(held));
            a_.mov(S64, d, scratch);
            check_heap();
        };
        if (inline_text_slice(ia, step) || inline_empty_list(ia, step) || inline_int_text(ia, step) ||
            inline_concat_text(ia, step)) {
            // The common case in machine code; anything else is the call.
            const auto helper = a_.label();
            if (inline_empty_list(ia, step)) empty_list(ia, step, d, helper);
            else if (inline_int_text(ia, step)) int_text(ia, step, d, helper);
            else if (inline_concat_text(ia, step)) concat_text(ia, step, d, helper);
            else text_slice(ia, step, d, helper);
            check_heap();
            a_.bind(done);
            cold_.push_back([this, helper, done, call] {
                a_.bind(helper);
                call();
                a_.jmp(done);
            });
            return;
        }
        call();
        a_.bind(done);
    }

    // TextSlice (FastOpKind) inline: the fast op's work, done when the
    // source is a text in the flat handle table, the range is in bounds
    // on code point boundaries, the slice's block (at most 128 bytes) comes
    // off its class's free list, and the handle's page exists. Otherwise
    // `miss` before anything is written, and the call decides. A concurrent
    // variant's allocations need the dirty flag and page charge: those
    // keep the call.
    bool inline_text_slice(const mir::InstAllocation& ia, const Step& step) const {
        return (step.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::TextSlice) && step.arguments == 3 &&
               inline_text(ia);
    }

    // The most bytes of a text made inline: with a 24-byte header they are the
    // 128-byte class, below which the classes are 8 bytes apart.
    static constexpr std::uint64_t max_inline_text = 128 - H::inline_data_offset();

    // Whether a fast op may make a text of up to 104 bytes
    // inline (allocate_text).
    bool inline_text(const mir::InstAllocation& ia) const {
        return ia.temps_gpr.size() >= 6 && !t3::concurrent_variant(f_.variant) && H::allocator_largest() >= 128;
    }

    // IntText (FastOpKind) of an integer inline: magnitudes below 2^32,
    // under allocate_text's conditions.
    bool inline_int_text(const mir::InstAllocation& ia, const Step& step) const {
        const auto kind = (step.imm >> 40) & 0xFFU;
        const auto width = (step.imm >> 48) & 0xFFU;
        return (step.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::IntText) && step.arguments == 1 &&
               (kind == 1 || kind == 2) && (width == 8 || width == 16 || width == 32 || width == 64) && inline_text(ia);
    }

    // ConcatText (FastOpKind) of two to max_fast_concat texts inline, under
    // allocate_text's conditions for the whole.
    bool inline_concat_text(const mir::InstAllocation& ia, const Step& step) const {
        return (step.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::ConcatText) && step.arguments >= 2 &&
               step.arguments <= t3::max_fast_concat && inline_text(ia);
    }

    // AllocCollection (FastOpKind) of a list inline: the fast op's
    // work, done as an inline AllocObject does it (one cell, within the
    // small-object allowance) and writing what
    // Heap::try_fast_create_collection writes. Otherwise `miss`
    // before anything is written, and the call decides. A concurrent
    // variant's allocations need the dirty flag: those keep the call.
    bool inline_empty_list(const mir::InstAllocation& ia, const Step& step) const {
        return (step.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::AllocCollection) &&
               step.arguments == 0 && ((step.imm >> 40) & 1U) != 0 && ia.temps_gpr.size() >= 4 &&
               !t3::concurrent_variant(f_.variant) && H::list_entry_bytes() <= H::allocator_largest();
    }

    void empty_list(const mir::InstAllocation& ia, const Step& step, Gpr d, Label miss) {
        namespace o3 = nvm::tier3::offsets;
        const Gpr words{ia.temps_gpr.at(0)}, h{ia.temps_gpr.at(1)}, t{ia.temps_gpr.at(2)}, page{ia.temps_gpr.at(3)};
        const auto type = static_cast<std::uint32_t>((step.imm >> 8) & 0xFFFFFFFFU);
        const auto width = static_cast<std::uint8_t>((step.imm >> 41) & 0xFU);
        const auto last_at = Mem::at(words, static_cast<std::int32_t>(offsetof(H::NativeAllocator, last)));
        static_assert(H::list_capacity_offset() == 24 && H::list_version_offset() == 32 && H::data_offset() == 16);
        a_.mov(S64, words, Mem::at(context, o3::allocator));
        a_.mov(S64, h, last_at);
        // One cell: within the allowance small objects share (four cells
        // a handle), or a new one, as allocate() takes it.
        {
            const auto checked = a_.label();
            const auto refill = a_.label();
            a_.alu(Alu::cmp, S64, h, Mem::at(context, o3::object_limit));
            a_.jcc(Cond::ae, refill);
            a_.mov(S64, page, Mem::at(context, o3::object_page));
            a_.alu(Alu::add, S64, h, Imm32{1});
            a_.bind(checked);
            cold_.push_back([this, refill, checked, h, page, t, miss] {
                a_.bind(refill);
                check_allocation(h, page, t, miss, 0, true);
                a_.jmp(checked);
            });
        }
        take_block(words, H::list_entry_class(), t, miss);
        // The list: header, no elements, the shared empty buffer, capacity
        // and version 0.
        a_.mov_constant(t, std::uint64_t{static_cast<std::uint8_t>(nvm::EntryKind::List)} |
                               (std::uint64_t{width} << 16) | (std::uint64_t{width} << 24) |
                               (std::uint64_t{type} << 32));
        a_.mov(S64, Mem::at(scratch, 0), t);
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::count_offset())), Imm32{0});
        a_.mov_constant(t, reinterpret_cast<std::uint64_t>(H::empty_list_data()));
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::data_offset())), t);
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::list_capacity_offset())), Imm32{0});
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::list_version_offset())), Imm32{0});
        // Its handle: the flat table, which holds the page's slots (the
        // allowance is below its limit), its place in the page's count
        // (which leaves out a list's cells), the last handle.
        a_.mov(S64, t, Mem::at(context, o3::flat_handles));
        a_.mov(S64, Mem::at(t, h, 8, 0), scratch);
        a_.alu(Alu::add, S64, Mem::at(page, static_cast<std::int32_t>(H::page_counts_offset())), imm32(H::page_count(0)));
        a_.mov(S64, last_at, h);
        a_.mov(S64, page, Mem::at(context, o3::live_cells));
        a_.mov(S64, t, Mem::at(page));
        count_cells(1, t, page);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_allocations), Imm32{1});
        a_.mov(S64, d, h);
    }

    void text_slice(const mir::InstAllocation& ia, const Step& step, Gpr d, Label miss) {
        namespace o3 = nvm::tier3::offsets;
        const Gpr e{ia.temps_gpr.at(0)}, s{ia.temps_gpr.at(1)}, n{ia.temps_gpr.at(2)};
        const Gpr h{ia.temps_gpr.at(3)}, page{ia.temps_gpr.at(4)}, w{ia.temps_gpr.at(5)};
        load(e, ia.uses[0]);
        load(s, ia.uses[1]);
        load(n, ia.uses[2]);
        find_text(e, miss);
        // start <= end <= length, both on code point boundaries.
        a_.alu(Alu::cmp, S64, s, n);
        a_.jcc(Cond::a, miss);
        a_.mov(S64, w, Mem::at(e, static_cast<std::int32_t>(H::length_offset())));
        a_.alu(Alu::cmp, S64, n, w);
        a_.jcc(Cond::a, miss);
        a_.mov(S64, scratch, Mem::at(e, static_cast<std::int32_t>(H::data_offset())));
        for (const auto at : {s, n}) {
            const auto inside = a_.label();
            a_.alu(Alu::cmp, S64, at, w);
            a_.jcc(Cond::ae, inside);
            a_.movzx(S32, h, S8, Mem::at(scratch, at, 1, 0));
            a_.alu(Alu::and_, S32, h, Imm32{0xC0});
            a_.alu(Alu::cmp, S32, h, Imm32{0x80});
            a_.jcc(Cond::e, miss);
            a_.bind(inside);
        }
        a_.alu(Alu::sub, S64, n, s);  // n: the slice's length
        a_.alu(Alu::add, S64, s, scratch);  // s: its first byte
        allocate_text(step, e, n, h, page, w, miss);
        // The bytes: e is the slice's data. Whole words, then the last
        // word again (overlapping); below eight bytes, two overlapping
        // halves or single bytes. Nothing outside either range is read or
        // written.
        {
            const auto small = a_.label();
            const auto words = a_.label();
            const auto copied = a_.label();
            a_.alu(Alu::cmp, S64, n, Imm32{8});
            a_.jcc(Cond::b, small);
            a_.alu(Alu::xor_, S32, page, page);
            a_.bind(words);
            a_.mov(S64, w, Mem::at(s, page, 1, 0));
            a_.mov(S64, Mem::at(e, page, 1, 0), w);
            a_.alu(Alu::add, S64, page, Imm32{8});
            a_.lea(S64, w, Mem::at(page, 8));
            a_.alu(Alu::cmp, S64, w, n);
            a_.jcc(Cond::be, words);
            a_.mov(S64, w, Mem::at(s, n, 1, -8));
            a_.mov(S64, Mem::at(e, n, 1, -8), w);
            a_.jmp(copied);
            a_.bind(small);
            const auto tiny = a_.label();
            a_.alu(Alu::cmp, S64, n, Imm32{4});
            a_.jcc(Cond::b, tiny);
            a_.mov(S32, w, Mem::at(s));
            a_.mov(S32, page, Mem::at(s, n, 1, -4));
            a_.mov(S32, Mem::at(e), w);
            a_.mov(S32, Mem::at(e, n, 1, -4), page);
            a_.jmp(copied);
            // One to three: the first, the middle and the last byte.
            a_.bind(tiny);
            a_.test(S64, n, n);
            a_.jcc(Cond::e, copied);
            a_.movzx(S32, w, S8, Mem::at(s));
            a_.mov(S8, Mem::at(e), w);
            a_.mov(S64, page, n);
            a_.shift(Shift::shr, S64, page, Imm8{1});
            a_.movzx(S32, w, S8, Mem::at(s, page, 1, 0));
            a_.mov(S8, Mem::at(e, page, 1, 0), w);
            a_.movzx(S32, w, S8, Mem::at(s, n, 1, -1));
            a_.mov(S8, Mem::at(e, n, 1, -1), w);
            a_.bind(copied);
        }
        count_text(n, page, w);
        a_.mov(S64, d, h);
    }

    // The text entry of the handle in `e` through the flat table, else
    // `miss`. `scratch` is destroyed.
    void find_text(Gpr e, Label miss) {
        namespace o3 = nvm::tier3::offsets;
        a_.alu(Alu::cmp, S64, e, Mem::at(context, o3::flat_capacity));
        a_.jcc(Cond::ae, miss);
        a_.mov(S64, scratch, Mem::at(context, o3::flat_handles));
        a_.mov(S64, e, Mem::at(scratch, e, 8, 0));
        a_.test(S64, e, e);
        a_.jcc(Cond::e, miss);
        a_.alu(Alu::cmp, S8, Mem::at(e, static_cast<std::int32_t>(H::kind_offset())),
               imm32(static_cast<std::uint8_t>(nvm::EntryKind::Text)));
        a_.jcc(Cond::ne, miss);
    }

    // A new text of the fast op's result type with n bytes, at most 104, for
    // the caller to write at `e`; h: its handle. Otherwise `miss` before
    // anything is written. Keeps n; page, w and `scratch` are destroyed. The
    // caller counts it with count_text.
    void allocate_text(const Step& step, Gpr e, Gpr n, Gpr h, Gpr page, Gpr w, Label miss) {
        namespace o3 = nvm::tier3::offsets;
        const auto type = static_cast<std::uint32_t>((step.imm >> 8) & 0xFFFFFFFFU);
        // A text charges more cells than the small-object allowance
        // (object_limit) reserves for its handle: it ends the allowance.
        discard_object_limit();
        static_assert(H::inline_data_offset() == 24);
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, miss);
        a_.alu(Alu::cmp, S64, n, imm32(max_inline_text));
        a_.jcc(Cond::a, miss);
        // 1 + n cells fit before the next collection.
        a_.mov(S64, scratch, Mem::at(context, o3::live_cells));
        a_.mov(S64, w, Mem::at(scratch));
        a_.mov(S64, scratch, Mem::at(context, o3::next_collection));
        a_.mov(S64, scratch, Mem::at(scratch));
        a_.alu(Alu::sub, S64, scratch, w);
        a_.jcc(Cond::b, miss);
        a_.lea(S64, h, Mem::at(n, 1));
        a_.alu(Alu::cmp, S64, scratch, h);
        a_.jcc(Cond::b, miss);
        // The next handle, under the limit, on a page that exists.
        a_.mov(S64, e, Mem::at(context, o3::allocator));
        const auto last_at = Mem::at(e, static_cast<std::int32_t>(offsetof(H::NativeAllocator, last)));
        a_.mov(S64, h, last_at);
        a_.alu(Alu::cmp, S64, h, Mem::at(context, o3::max_handles));
        a_.jcc(Cond::ae, miss);
        a_.alu(Alu::add, S64, h, Imm32{1});
        a_.mov(S64, page, h);
        a_.shift(Shift::shr, S64, page, Imm8{static_cast<std::uint8_t>(H::handle_page_bits())});
        a_.mov(S64, scratch, Mem::at(context, o3::handle_table));
        a_.alu(Alu::cmp, S64, page, Mem::at(scratch, static_cast<std::int32_t>(offsetof(H::HandleTable, count))));
        a_.jcc(Cond::ae, miss);
        a_.mov(S64, scratch, Mem::at(scratch, static_cast<std::int32_t>(offsetof(H::HandleTable, pages))));
        a_.mov(S64, page, Mem::at(scratch, page, 8, 0));
        a_.test(S64, page, page);
        a_.jcc(Cond::e, miss);
        // A free block of the class of 24 + n bytes: class (n + 23) / 8.
        static_assert(H::allocator_class_size(15) == 128 && H::allocator_class_of(24) == 2 &&
                      H::allocator_class_of(128) == 15 && H::allocator_class_of(25) == 3);
        constexpr auto next_from_free =
            static_cast<std::int32_t>(offsetof(H::NativeAllocator, next) - offsetof(H::NativeAllocator, free));
        constexpr auto end_from_free =
            static_cast<std::int32_t>(offsetof(H::NativeAllocator, end) - offsetof(H::NativeAllocator, free));
        a_.lea(S64, w, Mem::at(n, 23));
        a_.shift(Shift::shr, S64, w, Imm8{3});
        a_.lea(S64, w, Mem::at(e, w, 8, static_cast<std::int32_t>(offsetof(H::NativeAllocator, free))));
        const auto refill = a_.label();
        const auto have = a_.label();
        a_.mov(S64, scratch, Mem::at(w, next_from_free));
        a_.alu(Alu::cmp, S64, scratch, Mem::at(w, end_from_free));
        a_.jcc(Cond::e, refill);
        a_.bind(have);
        cold_.push_back([this, refill, have, miss, w, e, n] {
            // As in take_block(), with e for its temporary.
            const auto single = a_.label();
            const auto taken = a_.label();
            a_.bind(refill);
            a_.mov(S64, scratch, Mem::at(w));
            a_.test(S64, scratch, scratch);
            a_.jcc(Cond::e, miss);
            a_.mov(S64, e, scratch);
            a_.alu(Alu::and_, S32, e, Imm32{1});
            a_.jcc(Cond::ne, single);
            a_.mov(S64, e, Mem::at(scratch, 8));
            a_.jmp(taken);
            a_.bind(single);
            a_.alu(Alu::sub, S64, scratch, Imm32{1});
            a_.lea(S64, e, Mem::at(n, 31));
            a_.alu(Alu::and_, S64, e, Imm32{-8});
            a_.alu(Alu::add, S64, e, scratch);
            a_.bind(taken);
            a_.mov(S64, Mem::at(w, end_from_free), e);
            a_.mov(S64, e, Mem::at(scratch));
            a_.mov(S64, Mem::at(w), e);
            a_.mov(S64, e, Mem::at(context, o3::allocator));
            a_.jmp(have);
        });
        // Every condition holds: what Blocks::try_allocate_fast,
        // Heap::try_fast_create_text and the fast op's count write. The
        // block is 24 + n bytes rounded up to eight.
        a_.mov(S64, last_at, h);
        a_.lea(S64, e, Mem::at(n, 31));
        a_.alu(Alu::and_, S64, e, Imm32{-8});
        a_.alu(Alu::add, S64, e, scratch);
        a_.mov(S64, Mem::at(w, next_from_free), e);
        a_.prefetch(Mem::at(scratch, H::allocator_prefetch_distance()));
        a_.mov_constant(e, std::uint64_t{static_cast<std::uint8_t>(nvm::EntryKind::Text)} |
                               (std::uint64_t{H::inline_flag_mask()} << 8) |
                               (std::uint64_t{static_cast<std::uint8_t>(nvm::ElementWidth::W1)} << 16) |
                               (std::uint64_t{static_cast<std::uint8_t>(nvm::ElementWidth::W1)} << 24) |
                               (std::uint64_t{type} << 32));
        a_.mov(S64, Mem::at(scratch, 0), e);
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::length_offset())), n);
        a_.lea(S64, e, Mem::at(scratch, static_cast<std::int32_t>(H::inline_data_offset())));
        a_.mov(S64, Mem::at(scratch, static_cast<std::int32_t>(H::data_offset())), e);
        // Its handle: the page's slot, the page's counts (1 + n cells).
        store_page_slot(h, page, w);
        a_.lea(S64, w, Mem::at(n, 1));
        a_.shift(Shift::shl, S64, w, Imm8{static_cast<std::uint8_t>(H::page_cells_shift())});
        a_.alu(Alu::add, S64, w, imm32(H::page_count(0)));
        a_.alu(Alu::add, S64, Mem::at(page, static_cast<std::int32_t>(H::page_counts_offset())), w);
    }

    // The cells of a text of n bytes that allocate_text made, and the
    // counts of it. page and w are destroyed.
    void count_text(Gpr n, Gpr page, Gpr w) {
        namespace o3 = nvm::tier3::offsets;
        // The cells (count_cells), then the statistics.
        a_.mov(S64, page, Mem::at(context, o3::live_cells));
        a_.mov(S64, w, Mem::at(page));
        a_.lea(S64, w, Mem::at(w, n, 1, 1));
        a_.mov(S64, Mem::at(page), w);
        raise_most_cells(w);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_allocations), Imm32{1});
        a_.mov(S64, page, Mem::at(context, o3::text_counters));
        a_.alu(Alu::add, S64, Mem::at(page, 0), Imm32{1});
        a_.alu(Alu::add, S64, Mem::at(page, 8), n);
    }

    // The decimal digits of an integer. s: the magnitude, below 2^32.
    void int_text(const mir::InstAllocation& ia, const Step& step, Gpr d, Label miss) {
        const Gpr e{ia.temps_gpr.at(0)}, s{ia.temps_gpr.at(1)}, n{ia.temps_gpr.at(2)};
        const Gpr h{ia.temps_gpr.at(3)}, page{ia.temps_gpr.at(4)}, w{ia.temps_gpr.at(5)};
        const bool is_signed = ((step.imm >> 40) & 0xFFU) == 2;
        const auto width = static_cast<unsigned>((step.imm >> 48) & 0xFFU);
        const auto size = width == 64 ? S64 : S32;
        // The value in `size` bits. The bits of a float may still be in its
        // vector register.
        const auto value = [&](Gpr to) {
            load(to, ia.uses[0]);
            if (width >= 32) return;
            const auto from = width == 8 ? S8 : S16;
            if (is_signed) a_.movsx(S32, to, from, to);
            else a_.movzx(S32, to, from, to);
        };
        value(s);
        if (is_signed) {
            const auto positive = a_.label();
            a_.test(size, s, s);
            a_.jcc(Cond::ns, positive);
            a_.neg(size, s);
            a_.bind(positive);
        }
        if (width == 64) {
            a_.mov(S64, w, s);
            a_.shift(Shift::shr, S64, w, Imm8{32});
            a_.jcc(Cond::ne, miss);
        } else {
            a_.mov(S32, s, s);
        }
        // n: ten, less one for each power of ten above the magnitude.
        a_.alu(Alu::xor_, S32, w, w);
        for (std::uint32_t power = 10;; power *= 10) {
            a_.alu(Alu::cmp, S32, s, imm32(power));
            a_.alu(Alu::adc, S32, w, Imm32{0});
            if (power == 1'000'000'000) break;
        }
        a_.mov(S32, n, Imm32{10});
        a_.alu(Alu::sub, S32, n, w);
        if (is_signed) {
            value(w);
            a_.shift(Shift::shr, size, w, Imm8{static_cast<std::uint8_t>(width == 64 ? 63 : 31)});
            a_.alu(Alu::add, S64, n, w);
        }
        allocate_text(step, e, n, h, page, w, miss);
        count_text(n, page, w);
        if (is_signed) {
            const auto positive = a_.label();
            value(w);
            a_.test(size, w, w);
            a_.jcc(Cond::ns, positive);
            a_.mov(S8, Mem::at(e), Imm32{'-'});
            a_.bind(positive);
        }
        // Two digits at a time from the last: r / 10 = r * 103 >> 10 below
        // 100, and the bytes '0' + r / 10 and '0' + r % 10 are the word
        // 256 r - 2559 (r / 10) + 0x3030.
        const auto two = [&](Gpr r) {
            a_.imul(S32, scratch, r, Imm32{103});
            a_.shift(Shift::shr, S32, scratch, Imm8{10});
            a_.imul(S32, scratch, scratch, Imm32{-2559});
            a_.shift(Shift::shl, S32, r, Imm8{8});
            a_.lea(S32, r, Mem::at(r, scratch, 1, 0x3030));
            a_.mov(S16, Mem::at(e, n, 1, -2), r);
        };
        const auto more = a_.label();
        const auto last = a_.label();
        const auto one = a_.label();
        const auto written = a_.label();
        a_.bind(more);
        a_.alu(Alu::cmp, S32, s, Imm32{100});
        a_.jcc(Cond::b, last);
        // w: s / 100, exact below 2^32.
        a_.mov_constant(scratch, 0x51EB851FU);
        a_.mov(S64, w, s);
        a_.imul(S64, w, scratch);
        a_.shift(Shift::shr, S64, w, Imm8{37});
        a_.imul(S32, scratch, w, Imm32{100});
        a_.alu(Alu::sub, S32, s, scratch);
        two(s);
        a_.mov(S32, s, w);
        a_.alu(Alu::sub, S64, n, Imm32{2});
        a_.jmp(more);
        a_.bind(last);
        a_.alu(Alu::cmp, S32, s, Imm32{10});
        a_.jcc(Cond::b, one);
        two(s);
        a_.jmp(written);
        a_.bind(one);
        a_.alu(Alu::add, S32, s, Imm32{'0'});
        a_.mov(S8, Mem::at(e, n, 1, -1), s);
        a_.bind(written);
        a_.mov(S64, d, h);
    }

    void concat_text(const mir::InstAllocation& ia, const Step& step, Gpr d, Label miss) {
        const Gpr e{ia.temps_gpr.at(0)}, s{ia.temps_gpr.at(1)}, n{ia.temps_gpr.at(2)};
        const Gpr h{ia.temps_gpr.at(3)}, page{ia.temps_gpr.at(4)}, w{ia.temps_gpr.at(5)};
        // At most max_fast_concat lengths, each of a text: the sum does not wrap.
        a_.alu(Alu::xor_, S32, n, n);
        for (std::uint32_t i = 0; i < step.arguments; ++i) {
            load(s, ia.uses[i]);
            find_text(s, miss);
            a_.alu(Alu::add, S64, n, Mem::at(s, static_cast<std::int32_t>(H::length_offset())));
            // A result that is too long already goes to the call without a
            // look at the rest.
            if (i >= 3 && i + 1 < step.arguments) {
                a_.alu(Alu::cmp, S64, n, imm32(max_inline_text));
                a_.jcc(Cond::a, miss);
            }
        }
        allocate_text(step, e, n, h, page, w, miss);
        count_text(n, page, w);
        for (std::uint32_t i = 0; i < step.arguments; ++i) {
            const auto empty = a_.label();
            load(s, ia.uses[i]);
            a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::flat_handles));
            a_.mov(S64, s, Mem::at(scratch, s, 8, 0));
            a_.mov(S64, w, Mem::at(s, static_cast<std::int32_t>(H::length_offset())));
            a_.test(S64, w, w);
            a_.jcc(Cond::e, empty);
            a_.mov(S64, s, Mem::at(s, static_cast<std::int32_t>(H::data_offset())));
            copy_bytes(e, s, w);
            a_.alu(Alu::add, S64, e, w);
            a_.bind(empty);
        }
        a_.mov(S64, d, h);
    }

    // Takes a block of size class c into `scratch`: the next of its bump
    // range or, once that is used up, the first of the next free run
    // (Heap::NativeAllocator), and `miss` with nothing written when there is
    // none. `words` holds the allocator's address. Uses t.
    void take_block(Gpr words, std::size_t c, Gpr t, Label miss) {
        const auto size = static_cast<std::int32_t>(H::allocator_class_size(c));
        const auto free_at = Mem::at(words, static_cast<std::int32_t>(offsetof(H::NativeAllocator, free) + 8 * c));
        const auto next_at = Mem::at(words, static_cast<std::int32_t>(offsetof(H::NativeAllocator, next) + 8 * c));
        const auto end_at = Mem::at(words, static_cast<std::int32_t>(offsetof(H::NativeAllocator, end) + 8 * c));
        const auto refill = a_.label();
        const auto have = a_.label();
        a_.mov(S64, scratch, next_at);
        a_.alu(Alu::cmp, S64, scratch, end_at);
        a_.jcc(Cond::e, refill);
        a_.bind(have);
        a_.lea(S64, t, Mem::at(scratch, size));
        a_.mov(S64, next_at, t);
        // Free runs are mostly out of cache: start loading the memory the
        // allocations a few blocks ahead will take. Prefetching never
        // faults, so running past a chunk is harmless.
        a_.prefetch(Mem::at(scratch, H::allocator_prefetch_distance()));
        cold_.push_back([this, refill, have, free_at, end_at, size, t, miss] {
            const auto single = a_.label();
            const auto taken = a_.label();
            a_.bind(refill);
            a_.mov(S64, scratch, free_at);
            a_.test(S64, scratch, scratch);
            a_.jcc(Cond::e, miss);
            a_.mov(S64, t, scratch);
            a_.alu(Alu::and_, S32, t, Imm32{1});
            a_.jcc(Cond::ne, single);
            a_.mov(S64, t, Mem::at(scratch, 8));
            a_.jmp(taken);
            a_.bind(single);
            a_.alu(Alu::sub, S64, scratch, Imm32{1});
            a_.lea(S64, t, Mem::at(scratch, size));
            a_.bind(taken);
            a_.mov(S64, end_at, t);
            a_.mov(S64, t, Mem::at(scratch));
            a_.mov(S64, free_at, t);
            a_.jmp(have);
        });
    }

    // Writes the entry in `scratch` into the slot of handle h, which `page`
    // owns. Uses t; keeps h, page and scratch.
    void store_page_slot(Gpr h, Gpr page, Gpr t) {
        a_.mov(S32, t, h);
        a_.alu(Alu::and_, S32, t, imm32(H::handle_page_mask()));
        a_.shift(Shift::shl, S32, t, Imm8{3});
        a_.alu(Alu::add, S64, t, Mem::at(page, static_cast<std::int32_t>(H::page_entries_offset())));
        a_.mov(S64, Mem::at(t), scratch);
    }

    // h is the last assigned handle on entry. On success it names the
    // new slot and page points to its owner. Small objects can share a
    // conservative allowance until the page, handle or cell limit.
    void check_allocation(Gpr h, Gpr page, Gpr t, Label slow, std::uint64_t fields, bool small) {
        namespace o3 = nvm::tier3::offsets;
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, slow);
        a_.alu(Alu::cmp, S64, h, Mem::at(context, o3::max_handles));
        a_.jcc(Cond::ae, slow);
        cells_fit(1 + fields, t, slow);
        if (small) {
            // For one cell cells_fit leaves next_collection in scratch and
            // live in t: make it the room as for more.
            if (fields == 0) a_.alu(Alu::sub, S64, scratch, t);
            // scratch holds next_collection - live. Reserve conservatively
            // for four cells per handle, including mixed object layouts.
            // Clamp before adding to avoid wrapping near the handle limit.
            a_.shift(Shift::shr, S64, scratch, Imm8{2});
            a_.mov(S64, t, Mem::at(context, o3::max_handles));
            a_.alu(Alu::sub, S64, t, h);
            a_.alu(Alu::cmp, S64, t, scratch);
            a_.cmov(Cond::a, S64, t, scratch);
            a_.alu(Alu::add, S64, t, h);
        }
        // The page of the handle exists.
        a_.alu(Alu::add, S64, h, Imm32{1});
        a_.mov(S64, page, h);
        a_.shift(Shift::shr, S64, page, Imm8{static_cast<std::uint8_t>(H::handle_page_bits())});
        a_.mov(S64, scratch, Mem::at(context, o3::handle_table));
        a_.alu(Alu::cmp, S64, page, Mem::at(scratch, static_cast<std::int32_t>(offsetof(H::HandleTable, count))));
        a_.jcc(Cond::ae, slow);
        a_.mov(S64, scratch, Mem::at(scratch, static_cast<std::int32_t>(offsetof(H::HandleTable, pages))));
        a_.mov(S64, page, Mem::at(scratch, page, 8, 0));
        a_.test(S64, page, page);
        a_.jcc(Cond::e, slow);
        if (small) {
            a_.mov(S64, scratch, Mem::at(context, o3::handle_table));
            a_.mov(S64, scratch, Mem::at(scratch, static_cast<std::int32_t>(offsetof(H::HandleTable, flat_limit))));
            a_.alu(Alu::cmp, S64, h, scratch);
            a_.jcc(Cond::ae, slow);
            a_.alu(Alu::sub, S64, scratch, Imm32{1});
            a_.alu(Alu::cmp, S64, t, scratch);
            a_.cmov(Cond::a, S64, t, scratch);
            a_.mov(S64, scratch, h);
            a_.alu(Alu::or_, S64, scratch, imm32(H::handle_page_mask()));
            a_.alu(Alu::cmp, S64, t, scratch);
            a_.cmov(Cond::a, S64, t, scratch);
            a_.mov(S64, Mem::at(context, o3::object_page), page);
            a_.mov(S64, Mem::at(context, o3::object_limit), t);
        }
    }

    // Only the owner's active bump range is available. No refill, free
    // chain or new page can be needed. The existing small-object permit
    // covers the page, the flat table, handle and collection limits, and
    // at least four cells for every remaining handle.
    void begin_build(Label fallback) {
        a_.alu(Alu::cmp, S64, Mem::at(x64::rsp), imm32(H::handle_page_bits() - 1));
        a_.jcc(Cond::a, fallback);
        const auto c = H::allocator_class_of(H::object_block_bytes(probe_fields_));
        const auto size = H::allocator_class_size(c);
        const auto alloc = x64::rcx, h = x64::rdx, next = x64::r8, count = x64::r9;
        a_.mov(S64, scratch, Mem::at(context, off::object_limit));
        a_.test(S64, scratch, scratch);
        a_.jcc(Cond::e, fallback);
        a_.mov(S64, alloc, Mem::at(context, off::allocator));
        a_.mov(S64, h, Mem::at(alloc, displacement(offsetof(H::NativeAllocator, last))));
        a_.alu(Alu::cmp, S64, h, scratch);
        a_.jcc(Cond::ae, fallback);
        a_.mov(S64, next, Mem::at(alloc, displacement(offsetof(H::NativeAllocator, next) + 8 * c)));
        a_.mov(S64, count, Mem::at(alloc, displacement(offsetof(H::NativeAllocator, end) + 8 * c)));
        a_.alu(Alu::sub, S64, count, next);
        a_.jcc(Cond::be, fallback);
        // Round the stride up for a conservative limit without division.
        a_.shift(Shift::shr, S64, count, Imm8{static_cast<std::uint8_t>(std::bit_width(size - 1))});
        a_.alu(Alu::add, S64, count, h);
        a_.alu(Alu::cmp, S64, count, scratch);
        a_.cmov(Cond::a, S64, count, scratch);
        // Estimate a binary tree of the given depth. An underestimate
        // is harmless: allocate() checks the actual cursor on every step.
        a_.mov(S64, x64::rcx, Mem::at(x64::rsp));
        a_.mov(S32, scratch, Imm32{2});
        a_.shift_cl(Shift::shl, S64, scratch);
        a_.lea(S64, scratch, Mem::at(scratch, h, 1, -1));
        a_.alu(Alu::cmp, S64, count, scratch);
        a_.jcc(Cond::b, fallback);
        a_.mov(S64, build_limit, count);
        a_.mov(S64, build_last, h);
        a_.mov(S64, build_next, next);
    }

    // After a successful return nothing can fail. Publish the objects
    // in allocation order and charge the single page and the heap once.
    // Until here neither the allocator nor the handle table was changed.
    void finish_build() {
        const auto c = H::allocator_class_of(H::object_block_bytes(probe_fields_));
        const auto size = H::allocator_class_size(c);
        const auto words = x64::rdi, n = x64::rsi, h = x64::r8, p = x64::r9, table = x64::rcx, limit = x64::rdx;
        const auto last = Mem::at(words, displacement(offsetof(H::NativeAllocator, last)));
        const auto next = Mem::at(words, displacement(offsetof(H::NativeAllocator, next) + 8 * c));
        const auto loop = a_.label(), empty = a_.label();
        a_.mov(S64, words, Mem::at(context, off::allocator));
        a_.mov(S64, h, last);
        a_.mov(S64, limit, build_last);
        a_.mov(S64, n, limit);
        a_.alu(Alu::sub, S64, n, h);
        a_.jcc(Cond::e, empty);
        a_.mov(S64, p, next);
        a_.mov(S64, table, Mem::at(context, off::flat_handles));
        a_.bind(loop);
        a_.alu(Alu::add, S64, h, Imm32{1});
        a_.mov(S64, Mem::at(table, h, 8), p);
        a_.alu(Alu::add, S64, p, imm32(size));
        a_.alu(Alu::cmp, S64, h, limit);
        a_.jcc(Cond::ne, loop);
        a_.mov(S64, last, limit);
        a_.mov(S64, next, p);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, off::fast_allocations), n);
        a_.mov(S64, p, Mem::at(context, off::object_page));
        a_.imul(S64, h, n, imm32(H::page_count(1 + probe_fields_)));
        a_.alu(Alu::add, S64, Mem::at(p, displacement(H::page_counts_offset())), h);
        if (t3::concurrent_variant(f_.variant)) {
            a_.imul(S64, h, n, imm32(H::page_charge(1 + probe_fields_)));
            a_.alu(Alu::add, S64, Mem::at(p, displacement(H::page_charge_offset())), h);
        }
        a_.mov(S64, p, Mem::at(context, off::live_cells));
        a_.imul(S64, h, n, imm32(1 + probe_fields_));
        a_.alu(Alu::add, S64, h, Mem::at(p));
        a_.mov(S64, Mem::at(p), h);
        raise_most_cells(h);
        a_.bind(empty);
    }

    // AllocObject (design 6.7): inline when the pool is in use and the
    // reference would allocate without a collection, a limit, a new window,
    // a new page or a new chunk; every condition is decided before the first
    // write. What it writes is what Blocks::allocate, the object's
    // initialization, store_new() and the executor's count write.
    void allocate(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        const auto d = gpr(ia.defs[0]);
        const auto fields = step.imm;
        const auto layout = std::uint64_t{f_.exits.at(step.index)->immediate};
        const auto bytes = H::object_block_bytes(static_cast<std::size_t>(fields));
        if (probe_) {
            const auto size = H::allocator_class_size(H::allocator_class_of(bytes));
            a_.alu(Alu::cmp, S64, build_last, build_limit);
            a_.jcc(Cond::ae, failed_probe_);
            a_.alu(Alu::add, S64, build_last, Imm32{1});
            a_.mov(S64, scratch, build_next);
            a_.alu(Alu::add, S64, build_next, imm32(size));
            a_.prefetch(Mem::at(scratch, H::allocator_prefetch_distance()));
            initialize_object(ia, step, fields, layout, d);
            a_.mov(S64, d, build_last);
            return;
        }
        const Gpr words{ia.temps_gpr.at(0)}, h{ia.temps_gpr.at(1)}, t{ia.temps_gpr.at(2)}, page{ia.temps_gpr.at(3)};
        const auto slow = a_.label();
        const auto done = a_.label();
        slow_path(inst, ia, step, 0, slow, done, &d, words);
        if (bytes > H::allocator_largest()) {
            a_.jmp(slow);
            a_.bind(done);
            return;
        }
        const auto c = H::allocator_class_of(bytes);
        const auto last_at = Mem::at(words, static_cast<std::int32_t>(offsetof(H::NativeAllocator, last)));
        a_.mov(S64, words, Mem::at(context, o3::allocator));
        a_.mov(S64, h, last_at);
        // Concurrent code uses the owner's current capture limit in
        // cells_fit, and every helper that can lower it drops the permit.
        const bool small = fields <= 3;
        if (small) {
            const auto checked = a_.label();
            const auto refill = a_.label();
            a_.alu(Alu::cmp, S64, h, Mem::at(context, o3::object_limit));
            a_.jcc(Cond::ae, refill);
            a_.mov(S64, page, Mem::at(context, o3::object_page));
            a_.alu(Alu::add, S64, h, Imm32{1});
            a_.bind(checked);
            cold_.push_back([this, refill, checked, h, page, t, slow, fields] {
                a_.bind(refill);
                check_allocation(h, page, t, slow, fields, true);
                a_.jmp(checked);
            });
        } else {
            discard_object_limit();
            check_allocation(h, page, t, slow, fields, false);
        }
        take_block(words, c, t, slow);
        initialize_object(ia, step, fields, layout, t);
        // Its handle: the page's slot, its counts, the last handle. A
        // small object's allowance is below the flat table's limit.
        if (small) {
            a_.mov(S64, t, Mem::at(context, o3::flat_handles));
            a_.mov(S64, Mem::at(t, h, 8, 0), scratch);
        } else {
            store_page_slot(h, page, t);
        }
        a_.alu(Alu::add, S64, Mem::at(page, static_cast<std::int32_t>(H::page_counts_offset())),
               imm32(H::page_count(1 + fields)));
        if (t3::concurrent_variant(f_.variant))
            a_.alu(Alu::add, S64, Mem::at(page, static_cast<std::int32_t>(H::page_charge_offset())),
                   imm32(H::page_charge(1 + fields)));
        a_.mov(S64, last_at, h);
        // The cells.
        a_.mov(S64, page, Mem::at(context, o3::live_cells));
        a_.mov(S64, t, Mem::at(page));
        count_cells(1 + fields, t, page);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_allocations), Imm32{1});
        check_heap();
        a_.mov(S64, d, h);
        a_.bind(done);
    }

    // The object: header, identity 0, the folded stores' mask, every field 0.
    // Its address is in scratch, which stays; `t` and the flags are written.
    void initialize_object(const mir::InstAllocation& ia, const Step& step, std::uint64_t fields, std::uint64_t layout,
                           Gpr t) {
        const std::uint64_t dirty_flag =
            (t3::concurrent_variant(f_.variant) && step.b_value != 0)
                ? (static_cast<std::uint64_t>(H::gc_dirty_flag_mask()) << 8)
                : 0;
        // Pairs of words up to the exact end of the object. It need only
        // have eight-byte alignment. Nothing can see it until publication.
        // The flags of the fields it starts out with, folded stores or all.
        const auto set = step.arguments != 0 ? (std::uint64_t{1} << step.arguments) - 1 : step.b_value;
        const auto header = ((set & 0xffff) << 16) | dirty_flag | (layout << 32);
        const auto extra = set >> H::header_bits;
        const auto x = x64::xmm15;
        a_.movups(x, constant(header, fields));
        a_.movups(Mem::at(scratch, 0), x);
        const auto flag_words = H::initialized_words(fields);
        const auto cleared = flag_words + fields;
        if (step.arguments != 0) {
            // It has all its fields, which are scalars, from the start.
            a_.mov(S64, Mem::at(scratch, displacement(H::identity_offset())), Imm32{0});
            if (flag_words != 0) {
                a_.mov(S64, Mem::at(scratch, displacement(H::initialized_offset())), imm32(extra));
            }
            for (std::uint32_t i = 0; i < step.arguments; ++i) {
                const auto& location = ia.uses.at(i);
                const auto field = Mem::at(scratch, displacement(H::initialized_offset() + 8 * (flag_words + i)));
                if (!in_register(location)) a_.mov(S64, t, memory(location));
                a_.mov(S64, field, in_register(location) ? gpr(location) : t);
            }
        } else if (cleared == 0) {
            a_.mov(S64, Mem::at(scratch, displacement(H::identity_offset())), Imm32{0});
        } else {
            if (extra) a_.movups(x, constant(0, extra));
            else a_.xorpd(x, x);
            a_.movups(Mem::at(scratch, displacement(H::identity_offset())), x);
            if (extra && cleared >= 3) a_.xorpd(x, x);
            std::uint64_t k = 1;
            for (; k + 1 < cleared; k += 2)
                a_.movups(Mem::at(scratch, displacement(H::initialized_offset() + 8 * k)), x);
            if (k < cleared)
                a_.mov(S64, Mem::at(scratch, displacement(H::initialized_offset() + 8 * k)), Imm32{0});
        }
        if (ia.defs.size() == 2) a_.mov(S64, gpr(ia.defs[1]), scratch);
    }

    void dirty_row(Gpr entry) {
        if (t3::concurrent_variant(f_.variant))
            a_.alu(Alu::or_, S8, Mem::at(entry, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::gc_dirty_flag_mask()});
    }

    // A reference was written into `entry`. If it is an old entry
    // (Heap::OldWrites), log its owner once and clear the flag.
    void mark_old_dirty(Gpr entry) {
        const auto dirty = a_.label();
        const auto back = a_.label();
        const auto flags = Mem::at(entry, static_cast<std::int32_t>(H::flags_offset()));
        a_.test(S8, flags, Imm32{H::old_gen_flag_mask()});
        a_.jcc(Cond::ne, dirty);
        a_.bind(back);
        cold_.push_back([this, dirty, back, entry, flags] {
            a_.bind(dirty);
            a_.mov(S64, scratch, Mem::at(context, nvm::tier3::offsets::old_gen_dirty));
            if (entry == scratch) {
                a_.mov(S8, Mem::at(scratch, 0), Imm32{1});
                a_.jmp(back);
                return;
            }
            const auto full = a_.label();
            const auto spare = entry == x64::rax ? x64::rcx : x64::rax;
            a_.push(spare);
            a_.mov(S64, spare, Mem::at(scratch, H::old_log_next_offset()));
            a_.alu(Alu::cmp, S64, spare, Mem::at(scratch, H::old_log_end_offset()));
            a_.jcc(Cond::e, full);
            a_.mov(S64, Mem::at(spare, 0), entry);
            a_.alu(Alu::add, S64, Mem::at(scratch, H::old_log_next_offset()), Imm32{8});
            a_.alu(Alu::and_, S8, flags, Imm32{static_cast<std::int8_t>(~H::old_gen_flag_mask())});
            a_.pop(spare);
            a_.jmp(back);
            a_.bind(full);
            a_.mov(S8, Mem::at(scratch, 0), Imm32{1});
            a_.pop(spare);
            a_.jmp(back);
        });
    }

    // A full list of length zero has no buffer to copy or release. The
    // append has checked the pool and cell budget. Even an inline aggregate
    // (at most eight words) fits the first block, so the append will dirty
    // the row before any safepoint. Leave old lists and widened storage
    // to Heap::grow. On a miss fall through with the list untouched.
    void first_list_buffer(Gpr e, Gpr count, Gpr storage, std::uint64_t declared, Label retry) {
        const auto helper = a_.label();
        const auto refill = a_.label();
        a_.test(S64, count, count);
        a_.jcc(Cond::ne, helper);
        a_.test(S8, Mem::at(e, displacement(H::flags_offset())), Imm32{H::old_gen_flag_mask()});
        a_.jcc(Cond::ne, helper);
        if (declared != 8) {
            a_.alu(Alu::cmp, S8, Mem::at(e, displacement(H::storage_width_offset())), imm32(declared));
            a_.jcc(Cond::ne, helper);
        }
        const auto c = H::allocator_class_of(declared * H::initial_list_capacity(declared));
        // The retry reloads count. Keep the storage width or live-cell
        // pointer across both the bump allocation and the free-list path.
        a_.push(storage);
        a_.mov(S64, count, Mem::at(context, off::allocator));
        take_block(count, c, storage, refill);
        a_.pop(storage);
        a_.mov(S64, Mem::at(e, displacement(H::data_offset())), scratch);
        a_.mov(S64, Mem::at(e, displacement(H::list_capacity_offset())), imm32(H::allocator_class_size(c) / declared));
        a_.jmp(retry);
        a_.bind(refill);
        a_.pop(storage);
        a_.bind(helper);
    }

    // Append (design 6.8): inline when the pool is in use, the cell fits
    // below the collection threshold, the value fits the storage and the
    // list has room; then what append() and the count write.
    void append(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        if (step.words != 0) return append_words(inst, ia, step);
        namespace o3 = nvm::tier3::offsets;
        const auto e = gpr(ia.uses[0]);
        const auto v = gpr(ia.uses[1]);
        const Gpr live{ia.temps_gpr.at(0)}, storage{ia.temps_gpr.at(1)}, count{ia.temps_gpr.at(2)};
        const auto declared = f_.insts[step.inst].imm;
        const auto slow = a_.label();
        const auto done = a_.label();
        slow_path(inst, ia, step, 2, slow, done, nullptr, live);
        const bool keep_live_ptr = !step.checked;
        if (uses_append_end(inst)) {
            loop_append_room(e, live, storage, count, slow, declared, 1);
        } else {
            a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
            a_.jcc(Cond::e, slow);
            cells_fit(1, live, slow, keep_live_ptr ? storage : scratch);
            // A region list (NVR 1.7) counts stack cells: the reference path appends.
            a_.test(S8, Mem::at(e, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
            a_.jcc(Cond::ne, slow);
            if (step.checked) {
                a_.movzx(S32, storage, S8, Mem::at(e, displacement(H::storage_width_offset())));
                // The value fits the storage: no bit above it.
                const auto fits = a_.label();
                a_.alu(Alu::cmp, S32, storage, Imm32{8});
                a_.jcc(Cond::e, fits);
                for (const std::uint64_t w : {1, 2}) {
                    const auto other = a_.label();
                    a_.alu(Alu::cmp, S32, storage, imm32(w));
                    a_.jcc(Cond::ne, other);
                    a_.alu(Alu::cmp, S64, v, imm32((std::uint64_t{1} << (8 * w)) - 1));
                    a_.jcc(Cond::a, slow);
                    a_.jmp(fits);
                    a_.bind(other);
                }
                a_.mov(S64, scratch, v);
                a_.shift(Shift::shr, S64, scratch, Imm8{32});
                a_.jcc(Cond::ne, slow);
                a_.bind(fits);
            }
            // A full list grows in a cold path and retries without
            // materializing a frame. The cells check above already ran,
            // so a collection still takes the generic slow path.
            const auto retry = a_.label();
            const auto grow = a_.label();
            a_.bind(retry);
            a_.mov(S64, count, Mem::at(e, static_cast<std::int32_t>(H::count_offset())));
            a_.alu(Alu::cmp, S64, count, Mem::at(e, static_cast<std::int32_t>(H::list_capacity_offset())));
            a_.jcc(Cond::ae, grow);
            cold_.push_back([this, grow, retry, e, count, storage, declared] {
                a_.bind(grow);
                first_list_buffer(e, count, storage, declared, retry);
                grow_entry(e, retry, exception_exit_);
            });
        }
        a_.mov(S64, scratch, Mem::at(e, static_cast<std::int32_t>(H::data_offset())));
        const auto store = [&](std::uint64_t bytes) {
            a_.mov(width_size(bytes), Mem::at(scratch, count, static_cast<unsigned>(bytes), 0), v);
        };
        if (declared == 8) {
            store(8);
        } else {
            const auto wide = a_.label();
            const auto stored = a_.label();
            // A value proved to fit can use either the declared width or
            // a buffer widened by an earlier write. In this case storage
            // is free for cell accounting, even on a loop bound hit.
            if (step.checked) a_.alu(Alu::cmp, S32, storage, imm32(declared));
            else a_.alu(Alu::cmp, S8, Mem::at(e, displacement(H::storage_width_offset())), imm32(declared));
            a_.jcc(Cond::ne, wide);
            store(declared);
            // The wide store stays here. With it out of line, a processor on
            // which this was measured let loads of later loops wait for
            // older stores.
            a_.jmp(stored);
            a_.bind(wide);
            store(8);
            a_.bind(stored);
        }
        a_.alu(Alu::add, S64, count, Imm32{1});
        a_.mov(S64, Mem::at(e, static_cast<std::int32_t>(H::count_offset())), count);
        a_.alu(Alu::add, S64, Mem::at(e, static_cast<std::int32_t>(H::list_version_offset())), Imm32{1});
        dirty_row(e);
        if (step.ref_write) mark_old_dirty(e);
        if (uses_append_end(inst)) charge_appended(1, live);
        else count_cells(1, live, keep_live_ptr ? storage : scratch);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_appends), Imm32{1});
        check_heap();
        a_.bind(done);
    }

    // The removal of a list's last element (FastOpKind::RemoveLast): what
    // Heap::remove or remove_words writes when no element follows, and the
    // cells as the executor takes them off, the peak first. The element's
    // bytes stay behind the count, as they do there.
    void remove_last(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        const auto e = gpr(ia.uses[0]);
        const Gpr count{ia.temps_gpr.at(0)}, index{ia.temps_gpr.at(1)};
        const auto words = t3::removed_words(step.imm);
        const auto slow = a_.label();
        const auto done = a_.label();
        slow_path(inst, ia, step, 1, slow, done, nullptr, count);
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, slow);
        // A region list (NVR 1.7) counts stack cells.
        a_.test(S8, Mem::at(e, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
        a_.jcc(Cond::ne, slow);
        // The bits of a float may still be in its vector register.
        if (in_register(ia.uses[2]) && inst.uses[2].vreg.cls == mir::RegClass::Xmm) a_.movq(index, xmm(ia.uses[2]));
        else load(index, ia.uses[2]);
        a_.mov(S64, count, Mem::at(e, static_cast<std::int32_t>(H::count_offset())));
        if (words != 1) {
            // Below the count first: then the product cannot wrap.
            a_.alu(Alu::cmp, S64, index, count);
            a_.jcc(Cond::ae, slow);
            a_.imul(S64, index, index, imm32(words));
        }
        a_.alu(Alu::sub, S64, count, imm32(words));
        a_.jcc(Cond::b, slow);
        a_.alu(Alu::cmp, S64, count, index);
        a_.jcc(Cond::ne, slow);
        a_.mov(S64, Mem::at(e, static_cast<std::int32_t>(H::count_offset())), count);
        a_.alu(Alu::add, S64, Mem::at(e, static_cast<std::int32_t>(H::list_version_offset())), Imm32{1});
        dirty_row(e);
        if (step.ref_write) mark_old_dirty(e);
        leave_cells(words);
        check_heap();
        a_.bind(done);
    }

    // The k-th append of a run. The first asks once what each append of the run
    // would ask: with room for all their cells and elements, none of them can
    // collect, widen, grow or fail, and nothing between them reads the heap or
    // leaves the code. So each is its store, and the last writes the counts
    // for all. When the answer is no, the run's copy does them one by one.
    void append_in_run(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step, std::uint32_t index,
                       std::uint32_t k) {
        namespace o3 = nvm::tier3::offsets;
        const auto e = gpr(ia.uses[0]);
        const auto v = gpr(ia.uses[1]);
        const Gpr live{ia.temps_gpr.at(0)}, count{ia.temps_gpr.at(2)};
        const auto width = f_.insts[step.inst].imm;
        const auto total = runs_[index].members.size();
        const auto all = imm32(total);
        const auto word = [&](std::size_t offset) { return Mem::at(e, static_cast<std::int32_t>(offset)); };
        if (k == 0) {
            const auto copy = runs_[index].copy;
            cold_.push_back([this, inst, ia, index, pending = pending_] { append_run_copy(inst, ia, index, pending); });
            if (uses_append_end(inst)) {
                loop_append_room(e, live, Gpr{ia.temps_gpr.at(1)}, count, copy, width, total);
            } else {
                a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
                a_.jcc(Cond::e, copy);
                cells_fit(total, live, copy);
                a_.test(S8, word(H::flags_offset()), Imm32{H::region_entry_flag()});
                a_.jcc(Cond::ne, copy);
                a_.alu(Alu::cmp, S8, word(H::storage_width_offset()), imm32(width));
                a_.jcc(Cond::ne, copy);
                a_.mov(S64, count, word(H::count_offset()));
                a_.lea(S64, scratch, Mem::at(count, static_cast<std::int32_t>(total)));
                a_.alu(Alu::cmp, S64, scratch, word(H::list_capacity_offset()));
                a_.jcc(Cond::a, copy);
            }
        }
        const bool packed = runs_[index].packed;
        if (packed && k + 1 != total) return;
        if (k != 0) a_.mov(S64, count, word(H::count_offset()));
        a_.mov(S64, scratch, word(H::data_offset()));
        if (packed) {
            a_.mov(total == 4 ? S32 : S64, Mem::at(scratch, count, 1), v);
        } else {
            const auto offset = static_cast<std::int32_t>(k * width);
            a_.mov(width_size(width), Mem::at(scratch, count, static_cast<unsigned>(width), offset), v);
        }
        if (k + 1 != total) return;
        a_.alu(Alu::add, S64, word(H::count_offset()), all);
        a_.alu(Alu::add, S64, word(H::list_version_offset()), all);
        dirty_row(e);
        charge_appended(total, live);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_appends), all);
        check_heap();
        a_.bind(runs_[index].join);
    }

    // Everything from the first append of a run to its last again, each
    // append on its own. The registers are the run's at every op, and so are
    // the steps not yet added.
    void append_run_copy(const mir::Inst& first, const mir::InstAllocation& first_ia, std::uint32_t index, std::uint64_t pending) {
        const auto members = runs_[index].members;
        const auto& blocks = l_.function.blocks;
        a_.bind(runs_[index].copy);
        const auto pending_before = std::exchange(pending_, pending);
        const auto block_before = block_;
        in_copy_ = true;
        auto [b, j] = members.front();
        block_ = b;
        emit(first, first_ia);
        for (const auto& move : first_ia.after) emit_move(move);
        ++j;
        for (;;) {
            if (j == blocks[b].insts.size()) {
                for (const auto& move : alloc_.blocks[b].edges.at(0)) emit_move(move);
                b = blocks[b].succs[0];
                block_ = b;
                j = 0;
                continue;
            }
            const auto& ia = alloc_.blocks[b].insts[j];
            for (const auto& move : ia.before) emit_move(move);
            emit(blocks[b].insts[j], ia);
            if (std::pair{b, j} == members.back()) break;
            for (const auto& move : ia.after) emit_move(move);
            ++j;
        }
        a_.jmp(runs_[index].join);
        in_copy_ = false;
        block_ = block_before;
        pending_ = pending_before;
    }

    // The append of an aggregate element (NVR 1.7): the same conditions for
    // all its words, which the list holds at eight bytes each, so none widens
    // it; then the words in order, as one change of the list's version.
    void append_words(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        const auto e = gpr(ia.uses[0]);
        const Gpr live{ia.temps_gpr.at(0)}, data{ia.temps_gpr.at(1)}, count{ia.temps_gpr.at(2)};
        const auto words = step.words;
        const auto slow = a_.label();
        const auto done = a_.label();
        slow_path(inst, ia, step, 1, slow, done, nullptr, live);
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, slow);
        cells_fit(words, live, slow);
        a_.test(S8, Mem::at(e, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
        a_.jcc(Cond::ne, slow);
        // The list grows as in append, until it has room for every word. A
        // growth starts from the capacity alone, so the capacities are those
        // of a list that grows between the words.
        const auto retry = a_.label();
        const auto grow = a_.label();
        a_.bind(retry);
        a_.mov(S64, count, Mem::at(e, static_cast<std::int32_t>(H::count_offset())));
        a_.lea(S64, scratch, Mem::at(count, static_cast<std::int32_t>(words)));
        a_.alu(Alu::cmp, S64, scratch, Mem::at(e, static_cast<std::int32_t>(H::list_capacity_offset())));
        a_.jcc(Cond::a, grow);
        cold_.push_back([this, grow, retry, e, words, inst, ia] {
            a_.bind(grow);
            // The call destroys the XMM registers, and a word may be in one.
            std::vector<Xmm> kept;
            for (std::uint32_t k = 0; k < words; ++k) {
                if (in_register(ia.uses[2 + k]) && inst.uses[2 + k].vreg.cls == mir::RegClass::Xmm) {
                    kept.push_back(xmm(ia.uses[2 + k]));
                }
            }
            const auto room = static_cast<std::int32_t>((8 * kept.size() + 15) / 16 * 16);
            if (room == 0) return grow_entry(e, retry, exception_exit_);
            a_.alu(Alu::sub, S64, x64::rsp, Imm32{room});
            for (std::size_t k = 0; k < kept.size(); ++k) {
                a_.movs(Prec::dbl, Mem::at(x64::rsp, static_cast<std::int32_t>(8 * k)), kept[k]);
            }
            const auto grown = a_.label();
            const auto failed = a_.label();
            grow_entry(e, grown, failed);
            a_.bind(failed);
            a_.alu(Alu::add, S64, x64::rsp, Imm32{room});
            a_.jmp(exception_exit_);
            a_.bind(grown);
            for (std::size_t k = 0; k < kept.size(); ++k) {
                a_.movs(Prec::dbl, kept[k], Mem::at(x64::rsp, static_cast<std::int32_t>(8 * k)));
            }
            a_.alu(Alu::add, S64, x64::rsp, Imm32{room});
            a_.jmp(retry);
        });
        a_.mov(S64, Mem::at(e, static_cast<std::int32_t>(H::count_offset())), scratch);
        a_.mov(S64, data, Mem::at(e, static_cast<std::int32_t>(H::data_offset())));
        a_.lea(S64, data, Mem::at(data, count, 8, 0));
        // The uses are the entry, the list's handle and the words.
        for (std::uint32_t k = 0; k < words; ++k) {
            const auto& location = ia.uses[2 + k];
            const auto to = Mem::at(data, static_cast<std::int32_t>(8 * k));
            if (in_register(location) && inst.uses[2 + k].vreg.cls == mir::RegClass::Xmm) {
                a_.movs(Prec::dbl, to, xmm(location));
            } else if (in_register(location)) {
                a_.mov(S64, to, gpr(location));
            } else {
                a_.mov(S64, scratch, memory(location));
                a_.mov(S64, to, scratch);
            }
        }
        a_.alu(Alu::add, S64, Mem::at(e, static_cast<std::int32_t>(H::list_version_offset())), Imm32{1});
        dirty_row(e);
        if (step.ref_write) mark_old_dirty(e);
        count_cells(words, live);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_appends), Imm32{1});
        check_heap();
        a_.bind(done);
    }

    // The turns of a copy loop at once (Op::TextRun): every condition first,
    // then, with nothing left that can fail but growing the list, the charge,
    // the list's words, the cells and the bytes.
    void text_run(const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        const auto i = gpr(ia.uses[0]);
        const auto end = gpr(ia.uses[1]);
        const auto list = gpr(ia.uses[2]);
        const auto text = gpr(ia.uses[3]);
        const auto d = gpr(ia.defs[0]);
        const Gpr n{ia.temps_gpr.at(0)}, live{ia.temps_gpr.at(1)}, t{ia.temps_gpr.at(2)};
        const auto group = t3::run_group(step.imm);
        const auto charge = t3::run_charge(step.imm);
        // to = from / group, for from below 2^31; `scratch` is destroyed.
        // Rounding 2^34 / group up adds at most group / 2^34 to the factor,
        // so less than 1 / group to the quotient, and the product is below
        // 2^64. A group of 1 to 8 is all there is (V2).
        const auto turns_of = [&](Gpr to, Gpr from) {
            if (std::has_single_bit(group)) {
                a_.mov(S64, to, from);
                if (group != 1) a_.shift(Shift::shr, S64, to, Imm8{static_cast<std::uint8_t>(std::countr_zero(group))});
                return;
            }
            a_.mov_constant(scratch, (std::uint64_t{1} << 34) / group + 1);
            a_.mov(S64, to, from);
            a_.imul(S64, to, scratch);
            a_.shift(Shift::shr, S64, to, Imm8{34});
        };
        const auto none = a_.label();
        const auto done = a_.label();
        cold_.push_back([this, none, done, d, i] {
            a_.bind(none);
            if (d != i) a_.mov(S32, d, i);
            a_.jmp(done);
        });
        // n: the bytes of the whole turns from an index of at least 0.
        a_.mov(S32, n, end);
        a_.alu(Alu::sub, S32, n, i);
        if (step.to_length) {
            // The end is not negative, so an index past it or below 0 is
            // above it unsigned.
            a_.jcc(Cond::be, none);
        } else {
            a_.jcc(Cond::le, none);
            a_.test(S32, i, i);
            a_.jcc(Cond::s, none);
        }
        if (std::has_single_bit(group)) {
            if (group != 1) {
                a_.alu(Alu::and_, S32, n, Imm32{-static_cast<std::int32_t>(group)});
                a_.jcc(Cond::e, none);
            }
        } else {
            turns_of(n, n);
            a_.imul(S32, n, n, imm32(group));
            a_.test(S32, n, n);
            a_.jcc(Cond::e, none);
        }
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, none);
        // They are in the text.
        if (!step.to_length) {
            a_.mov(S32, t, i);
            a_.alu(Alu::add, S64, t, n);
            a_.alu(Alu::cmp, S64, t, Mem::at(text, static_cast<std::int32_t>(H::length_offset())));
            a_.jcc(Cond::a, none);
        }
        // The list holds bytes, and is no region's (NVR 1.7), which counts
        // stack cells.
        a_.test(S8, Mem::at(list, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
        a_.jcc(Cond::ne, none);
        a_.alu(Alu::cmp, S8, Mem::at(list, static_cast<std::int32_t>(H::storage_width_offset())), Imm32{1});
        a_.jcc(Cond::ne, none);
        // The cells fit below the collection threshold.
        a_.mov(S64, live, Mem::at(context, o3::live_cells));
        a_.mov(S64, live, Mem::at(live));
        a_.mov(S64, scratch, Mem::at(context, o3::next_collection));
        a_.mov(S64, scratch, Mem::at(scratch));
        a_.alu(Alu::sub, S64, scratch, live);
        a_.jcc(Cond::b, none);
        a_.alu(Alu::cmp, S64, scratch, n);
        a_.jcc(Cond::b, none);
        // t: the charge, which fits the room with what follows (as a Budget).
        if (t3::task_variant(f_.variant)) {
            // The steps must not carry into the polls.
            const auto turns = t3::packed::kernel_steps / t3::packed::steps(charge);
            a_.alu(Alu::cmp, S64, n, imm32(turns * group));
            a_.jcc(Cond::a, none);
        }
        turns_of(t, n);
        a_.imul(S64, t, t, imm32(charge));
        // A request's clock read that falls into the turns is made here, if
        // they fit what it gives. Otherwise it would be made again at every
        // turn of the loop's own code. (The charge of a run with tasks holds
        // polls too: there the loop's own Budget makes the reading.)
        const auto fail = renews_room() && !t3::task_variant(f_.variant) && step.index <= t3::clock_interval
                              ? renew_room(ia.uses.size() > 4 ? &ia.uses[4] : nullptr, none, t, step.index)
                              : none;
        const auto after = static_cast<std::uint64_t>(step.index) + pending_;
        if (after <= 0x7FFFFFFFULL) {
            a_.lea(S64, scratch, Mem::at(counter, t, 1, static_cast<std::int32_t>(after)));
        } else {
            a_.mov_constant(scratch, after);
            a_.alu(Alu::add, S64, scratch, counter);
            a_.alu(Alu::add, S64, scratch, t);
        }
        if (ia.uses.size() > 4) {
            a_.alu(Alu::add, S64, scratch, gpr(ia.uses[4]));
            a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
        }
        check_room(fail);
        // The list grows as the reference's appends grow it.
        const auto retry = a_.label();
        const auto grow = a_.label();
        a_.bind(retry);
        a_.mov(S64, scratch, Mem::at(list, static_cast<std::int32_t>(H::count_offset())));
        a_.alu(Alu::add, S64, scratch, n);
        a_.alu(Alu::cmp, S64, scratch, Mem::at(list, static_cast<std::int32_t>(H::list_capacity_offset())));
        a_.jcc(Cond::a, grow);
        cold_.push_back([this, grow, retry, list, n, spec = step.imm] {
            a_.bind(grow);
            call_saving(nvm::tier3::offsets::grow_run, [&] {
                a_.push(n);
                a_.mov(S64, x64::rsi, list);
                a_.pop(x64::rdx);
                a_.mov_constant(x64::rcx, spec);
            });
            a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
            a_.jcc(Cond::e, retry);
            a_.jmp(exception_exit_);
        });
        a_.alu(Alu::add, S64, counter, t);
        a_.mov(S64, Mem::at(list, static_cast<std::int32_t>(H::count_offset())), scratch);
        a_.alu(Alu::add, S64, Mem::at(list, static_cast<std::int32_t>(H::list_version_offset())), n);
        dirty_row(list);
        // The bytes take from what small allocations share, whose allowance
        // ends.
        discard_object_limit();
        a_.alu(Alu::add, S64, live, n);
        a_.mov(S64, t, Mem::at(context, o3::live_cells));
        a_.mov(S64, Mem::at(t), live);
        raise_most_cells(live);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_appends), n);
        // From t to live, n bytes that do not overlap.
        a_.mov(S64, live, scratch);
        a_.alu(Alu::sub, S64, live, n);
        a_.alu(Alu::add, S64, live, Mem::at(list, static_cast<std::int32_t>(H::data_offset())));
        a_.mov(S32, t, i);
        a_.alu(Alu::add, S64, t, Mem::at(text, static_cast<std::int32_t>(H::data_offset())));
        copy_bytes(live, t, n);
        check_heap();
        // The registers of the uses may be the result's.
        a_.alu(Alu::add, S32, n, i);
        a_.mov(S32, d, n);
        a_.bind(done);
    }

    // text_run for a short text constant: from index 0 it makes all turns, of
    // one byte each, and their number, their charge and their bytes are in
    // the code.
    void literal_run(const mir::InstAllocation& ia, const Step& step) {
        namespace o3 = nvm::tier3::offsets;
        const auto i = gpr(ia.uses[0]);
        const auto list = gpr(ia.uses[1]);
        const auto* kernel = ia.uses.size() > 2 ? &ia.uses[2] : nullptr;
        const auto d = gpr(ia.defs[0]);
        const Gpr live{ia.temps_gpr.at(0)}, t{ia.temps_gpr.at(1)};
        const auto& bytes = *step.literal;
        const auto n = static_cast<std::uint64_t>(bytes.size());
        const auto charge = n * t3::run_charge(step.imm);
        const auto none = a_.label();
        const auto done = a_.label();
        cold_.push_back([this, none, done, d, i] {
            a_.bind(none);
            if (d != i) a_.mov(S32, d, i);
            a_.jmp(done);
        });
        a_.test(S32, i, i);
        a_.jcc(Cond::ne, none);
        a_.alu(Alu::cmp, S64, Mem::at(context, o3::fast_allocation), Imm32{0});
        a_.jcc(Cond::e, none);
        // The list holds bytes, and is no region's.
        a_.test(S8, Mem::at(list, static_cast<std::int32_t>(H::flags_offset())), Imm32{H::region_entry_flag()});
        a_.jcc(Cond::ne, none);
        a_.alu(Alu::cmp, S8, Mem::at(list, static_cast<std::int32_t>(H::storage_width_offset())), Imm32{1});
        a_.jcc(Cond::ne, none);
        // The cells fit below the collection threshold.
        a_.mov(S64, live, Mem::at(context, o3::live_cells));
        a_.mov(S64, live, Mem::at(live));
        a_.mov(S64, scratch, Mem::at(context, o3::next_collection));
        a_.mov(S64, scratch, Mem::at(scratch));
        a_.alu(Alu::sub, S64, scratch, live);
        a_.jcc(Cond::b, none);
        a_.alu(Alu::cmp, S64, scratch, imm32(n));
        a_.jcc(Cond::b, none);
        // The charge fits the room with what follows, or a request's clock
        // read makes the room.
        const auto fail = renews_room() && !t3::task_variant(f_.variant) && step.index + charge <= t3::clock_interval
                              ? renew_room(kernel, none)
                              : none;
        const auto after = static_cast<std::uint64_t>(step.index) + pending_ + charge;
        if (after <= 0x7FFFFFFFULL) {
            a_.lea(S64, scratch, Mem::at(counter, static_cast<std::int32_t>(after)));
        } else {
            a_.mov_constant(scratch, after);
            a_.alu(Alu::add, S64, scratch, counter);
        }
        if (kernel) {
            a_.alu(Alu::add, S64, scratch, gpr(*kernel));
            a_.alu(Alu::sub, S64, scratch, Mem::at(context, off::K));
        }
        check_room(fail);
        // The list grows as the reference's appends grow it.
        const auto retry = a_.label();
        const auto grow = a_.label();
        a_.bind(retry);
        a_.mov(S64, t, Mem::at(list, static_cast<std::int32_t>(H::count_offset())));
        a_.lea(S64, scratch, Mem::at(t, static_cast<std::int32_t>(n)));
        a_.alu(Alu::cmp, S64, scratch, Mem::at(list, static_cast<std::int32_t>(H::list_capacity_offset())));
        a_.jcc(Cond::a, grow);
        cold_.push_back([this, grow, retry, list, n, spec = step.imm] {
            a_.bind(grow);
            call_saving(nvm::tier3::offsets::grow_run, [&] {
                a_.mov(S64, x64::rsi, list);
                a_.mov_constant(x64::rdx, n);
                a_.mov_constant(x64::rcx, spec);
            });
            a_.alu(Alu::cmp, S32, Mem::at(context, off::status), Imm32{0});
            a_.jcc(Cond::e, retry);
            a_.jmp(exception_exit_);
        });
        a_.mov(S64, Mem::at(list, static_cast<std::int32_t>(H::count_offset())), scratch);
        a_.alu(Alu::add, S64, t, Mem::at(list, static_cast<std::int32_t>(H::data_offset())));
        store_bytes(t, bytes);
        if (charge <= 0x7FFFFFFFULL) {
            a_.alu(Alu::add, S64, counter, imm32(charge));
        } else {
            a_.mov_constant(scratch, charge);
            a_.alu(Alu::add, S64, counter, scratch);
        }
        a_.alu(Alu::add, S64, Mem::at(list, static_cast<std::int32_t>(H::list_version_offset())), imm32(n));
        dirty_row(list);
        // As in text_run.
        discard_object_limit();
        a_.alu(Alu::add, S64, live, imm32(n));
        a_.mov(S64, t, Mem::at(context, o3::live_cells));
        a_.mov(S64, Mem::at(t), live);
        raise_most_cells(live);
        if (counting()) a_.alu(Alu::add, S64, Mem::at(context, o3::fast_appends), imm32(n));
        check_heap();
        a_.mov(S32, d, imm32(n));
        a_.bind(done);
    }

    // Stores `bytes` at `to`; `scratch` is destroyed. A rest that no one
    // store covers is stored with bytes before it once more, where there are.
    void store_bytes(Gpr to, const std::string& bytes) {
        const auto word = [&](std::size_t at, std::size_t size) {
            std::uint64_t value = 0;
            for (std::size_t k = 0; k < size; ++k) {
                value |= std::uint64_t{static_cast<std::uint8_t>(bytes[at + k])} << (8 * k);
            }
            return value;
        };
        const auto n = bytes.size();
        std::size_t at = 0;
        for (; n - at >= 8; at += 8) {
            a_.mov_constant(scratch, word(at, 8));
            a_.mov(S64, Mem::at(to, static_cast<std::int32_t>(at)), scratch);
        }
        const auto store = [&](std::size_t from, std::size_t size) {
            const auto place = Mem::at(to, static_cast<std::int32_t>(from));
            const auto value = Imm32{static_cast<std::int32_t>(static_cast<std::uint32_t>(word(from, size)))};
            a_.mov(size == 4 ? S32 : size == 2 ? S16 : S8, place, value);
        };
        const auto rest = n - at;
        if (rest >= 4) {
            store(at, 4);
            if (rest > 4) rest == 5 ? store(at + 4, 1) : rest == 6 ? store(at + 4, 2) : store(n - 4, 4);
        } else if (rest == 3) {
            if (n > 3) {
                store(n - 4, 4);
            } else {
                store(0, 2);
                store(2, 1);
            }
        } else if (rest != 0) {
            store(at, rest);
        }
    }

    // Copies n >= 1 bytes from `from` to `to`, which do not overlap: the first
    // and the last word of a size that covers n, or 16 bytes at a time. n
    // keeps its value; `scratch` and xmm15 are destroyed.
    void copy_bytes(Gpr to, Gpr from, Gpr n) {
        const auto done = a_.label();
        const auto below8 = a_.label();
        const auto below4 = a_.label();
        const auto long_run = a_.label();
        const auto ends = [&](Size size, std::int32_t bytes) {
            a_.mov(size, scratch, Mem::at(from));
            a_.mov(size, Mem::at(to), scratch);
            a_.mov(size, scratch, Mem::at(from, n, 1, -bytes));
            a_.mov(size, Mem::at(to, n, 1, -bytes), scratch);
        };
        a_.alu(Alu::cmp, S64, n, Imm32{8});
        a_.jcc(Cond::b, below8);
        a_.alu(Alu::cmp, S64, n, Imm32{16});
        a_.jcc(Cond::a, long_run);
        ends(S64, 8);
        a_.jmp(done);
        a_.bind(below8);
        a_.alu(Alu::cmp, S64, n, Imm32{4});
        a_.jcc(Cond::b, below4);
        ends(S32, 4);
        a_.jmp(done);
        a_.bind(below4);
        a_.movzx(S32, scratch, S8, Mem::at(from));
        a_.mov(S8, Mem::at(to), scratch);
        a_.alu(Alu::cmp, S64, n, Imm32{1});
        a_.jcc(Cond::e, done);
        a_.movzx(S32, scratch, S16, Mem::at(from, n, 1, -2));
        a_.mov(S16, Mem::at(to, n, 1, -2), scratch);
        a_.jmp(done);
        a_.bind(long_run);
        const auto loop = a_.label();
        const Xmm x = x64::xmm15;
        a_.alu(Alu::xor_, S32, scratch, scratch);
        a_.alu(Alu::sub, S64, n, Imm32{16});
        a_.bind(loop);
        a_.movups(x, Mem::at(from, scratch, 1, 0));
        a_.movups(Mem::at(to, scratch, 1, 0), x);
        a_.alu(Alu::add, S64, scratch, Imm32{16});
        a_.alu(Alu::cmp, S64, scratch, n);
        a_.jcc(Cond::b, loop);
        a_.movups(x, Mem::at(from, n, 1, 0));
        a_.movups(Mem::at(to, n, 1, 0), x);
        a_.alu(Alu::add, S64, n, Imm32{16});
        a_.bind(done);
    }

    void run_byte(const mir::InstAllocation& ia, const Step& step) {
        const auto run = gpr(ia.uses[0]);
        const auto i = gpr(ia.uses[1]);
        const auto text = gpr(ia.uses[2]);
        const auto d = gpr(ia.defs[0]);
        const Gpr t{ia.temps_gpr.at(0)};
        const auto old = a_.label();
        const auto done = a_.label();
        a_.alu(Alu::cmp, S32, run, i);
        a_.jcc(Cond::e, old);
        // t: the turn whose byte the slot has, the last one or, where the
        // reference makes one append-run of them, the first.
        a_.mov(S32, t, run);
        a_.alu(Alu::sub, S32, t, imm32(t3::byte_group(step.imm)));
        if (const auto batch = t3::byte_batch(step.imm); batch != 0) {
            a_.mov(S32, scratch, run);
            a_.alu(Alu::sub, S32, scratch, i);
            a_.alu(Alu::cmp, S32, scratch, imm32(batch));
            a_.cmov(Cond::ae, S32, t, i);
        }
        a_.alu(Alu::add, S64, t, Mem::at(text, static_cast<std::int32_t>(H::data_offset())));
        a_.movzx(S32, d, S8, Mem::at(t, static_cast<std::int32_t>(t3::byte_place(step.imm))));
        a_.jmp(done);
        a_.bind(old);
        load(d, ia.uses[3]);
        a_.bind(done);
    }

    // ---- lifted operations ------------------------------------------------------

    struct Operands {
        Gpr a{0}, b{0}, d{0};
        bool has_a = false, has_b = false, has_d = false;
        std::vector<Gpr> temps;
        std::vector<Xmm> xmm_temps;
    };

    Operands operands(const LiftShape& shape, const mir::InstAllocation& ia) const {
        using U = LiftShape::Use;
        Operands o;
        std::size_t u = 0;
        if (shape.a != U::None && shape.a != U::Immediate) {
            o.a = gpr(ia.uses.at(u++));
            o.has_a = true;
        }
        if (shape.b != U::None && shape.b != U::Immediate) {
            o.b = gpr(ia.uses.at(u++));
            o.has_b = true;
        }
        if (!ia.defs.empty()) {
            o.d = gpr(ia.defs[0]);
            o.has_d = true;
        }
        for (const auto t : ia.temps_gpr) o.temps.push_back(Gpr{t});
        for (const auto t : ia.temps_xmm) o.xmm_temps.push_back(Xmm{t});
        return o;
    }

    // `op` d, b-or-immediate at `size`.
    void alu_b(Alu op, Size size, Gpr d, const Operands& o, const Step& step) {
        if (o.has_b) a_.alu(op, size, d, o.b);
        else a_.alu(op, size, d, imm32(step.b_value));
    }

    // r11 = b << k (b fits its width, so no bit is lost).
    void shifted_b(const Operands& o, const Step& step, unsigned k) {
        if (o.has_b) {
            a_.mov(S64, scratch, o.b);
            a_.shift(Shift::shl, S64, scratch, Imm8{static_cast<std::uint8_t>(k)});
        } else {
            a_.mov_constant(scratch, step.b_value << k);
        }
    }

    void lift(const mir::Inst& inst, const mir::InstAllocation& ia, const Step& step) {
        const auto& ir = f_.insts[step.inst];
        const auto& in = ir.lifted;
        const auto shape = lift_shape(in, step);
        const bool checked = (ir.flags & t3::Checked) != 0;
        Label fail_label;
        bool have_fail = false;
        const auto fail = [&]() -> Label {
            if (!checked) return unreachable();
            if (!have_fail) {
                fail_label = stub(inst, ia);
                have_fail = true;
            }
            return fail_label;
        };
        if (shape.a_xmm || shape.b_xmm || shape.def_xmm) return float_xmm(ir, step, shape, ia, fail);
        const auto o = operands(shape, ia);
        if (shape.evaluate) {
            Label label;
            if (checked) label = fail();
            call_evaluate(step.inst, o.has_a ? &o.a : nullptr, o.has_b ? &o.b : nullptr, o.d, checked ? &label : nullptr);
            return;
        }
        if (lift::float_opcode(in.op)) return float_op(in, step, o, fail);
        const unsigned w = in.width;
        const bool signed_op = in.is_signed;
        const bool fits_a = step.a_width <= w;
        const bool fits_b = step.b_width <= w;
        const bool fits = fits_a && (lift_arity(in) < 2 || fits_b);
        const auto d = o.d;
        if (!checked) {
            // lift::evaluate's result where it reports no failure, which the
            // passes proved; the other unchecked operations take their
            // checked code below, whose failure branches go to unreachable().
            switch (in.op) {
            case Opcode::Multiply:
                // The low half of a product depends on the operands' low
                // halves alone, and a 32-bit result clears the rest.
                {
                    const auto size = w == 32 ? S32 : S64;
                    if (o.has_b) {
                        a_.imul(size, d, o.b);
                    } else if (std::has_single_bit(step.b_value)) {
                        const auto count = static_cast<std::uint8_t>(std::countr_zero(step.b_value));
                        if (count != 0 || size == S32) shift_left(size, d, count);
                    } else {
                        a_.imul(size, d, d, imm32(step.b_value));
                    }
                }
                if (w != 32) mask(d, w);
                return;
            case Opcode::Negate:
                a_.neg(S64, d);
                mask(d, w);
                return;
            case Opcode::Index: return;
            case Opcode::ConvertInteger:
                if (signed_op) sign_extend(d, w, fits_a);
                mask(d, in.to_width);
                return;
            default: break;
            }
        }
        switch (in.op) {
        case Opcode::Constant: a_.mov_constant(d, in.immediate); return;
        case Opcode::Add:
        case Opcode::Subtract: {
            const bool add = in.op == Opcode::Add;
            const auto op = add ? Alu::add : Alu::sub;
            if (w == 64 || (w == 32 && fits)) {
                alu_b(op, w == 64 ? S64 : S32, d, o, step);
                a_.jcc(signed_op ? Cond::o : Cond::b, fail());
                return;
            }
            if (!signed_op) {
                alu_b(op, S64, d, o, step);
                if (!add) {
                    // a < b, as 64-bit values.
                    a_.jcc(Cond::b, fail());
                    mask(d, w);
                } else if (fits) {
                    // a + b < 2^(w + 1): it fails when bit w is set.
                    a_.bit(Bit::bt, S64, d, Imm8{static_cast<std::uint8_t>(w)});
                    a_.jcc(Cond::b, fail());
                } else {
                    compare_constant(d, lift::mask_of(w));
                    a_.jcc(Cond::a, fail());
                }
                return;
            }
            if (fits) {
                // In the top w bits, the processor's overflow is the range
                // test of the width.
                const unsigned k = 64 - w;
                a_.shift(Shift::shl, S64, d, Imm8{static_cast<std::uint8_t>(k)});
                shifted_b(o, step, k);
                a_.alu(op, S64, d, scratch);
                a_.jcc(Cond::o, fail());
                a_.shift(Shift::shr, S64, d, Imm8{static_cast<std::uint8_t>(k)});
                return;
            }
            // evaluate's expressions on any operand values.
            const auto t0 = o.temps.at(0);
            const auto t1 = o.temps.at(1);
            a_.mov(S64, t0, o.a);
            sign_extend_any(t0, w);
            a_.mov(S64, t1, o.b);
            sign_extend_any(t1, w);
            a_.alu(op, S64, t0, t1);
            if (add) a_.jcc(Cond::o, fail());
            a_.mov(S64, t1, o.a);
            a_.alu(op, S64, t1, o.b);
            mask(t1, w);
            range(t0, lift::signed_min(w), lift::signed_max(w), fail());
            a_.mov(S64, d, t1);
            return;
        }
        case Opcode::AddWrapping:
        case Opcode::SubtractWrapping: {
            const auto op = in.op == Opcode::AddWrapping ? Alu::add : Alu::sub;
            // The destination starts with a. A narrow write leaves the
            // zero bits above it alone and discards any carry or borrow.
            if (fits && (w == 8 || w == 16)) {
                alu_b(op, w == 8 ? S8 : S16, d, o, step);
                return;
            }
            alu_b(op, w <= 32 ? S32 : S64, d, o, step);
            if (w != 32) mask(d, w);
            return;
        }
        case Opcode::Negate:
            if (!signed_op) {
                a_.test(S64, o.a, o.a);
                a_.jcc(Cond::ne, fail());
                a_.alu(Alu::xor_, S32, d, d);
                return;
            }
            if (w == 64 || (w == 32 && fits_a)) {
                a_.neg(w == 64 ? S64 : S32, d);
                a_.jcc(Cond::o, fail());
                return;
            }
            compare_constant(d, std::uint64_t{1} << (w - 1));
            a_.jcc(Cond::e, fail());
            a_.neg(S64, d);
            mask(d, w);
            return;
        case Opcode::Multiply:
            if (!signed_op && w == 64) {
                // rdx:rax = rax * b; it fails when rdx is not zero.
                a_.mul(S64, o.b);
                a_.jcc(Cond::o, fail());
                return;
            }
            if (!signed_op) {
                if (w <= 32 && fits && !o.has_b && step.b_value != 0) {
                    // For positive b, a*b fits exactly when a <= (2^w - 1)/b.
                    // Once checked, the low 32 bits are the whole product,
                    // including when the immediate has its sign bit set.
                    a_.alu(Alu::cmp, S32, o.a, imm32(lift::mask_of(w) / step.b_value));
                    a_.jcc(Cond::a, fail());
                    a_.imul(S32, d, o.a, imm32(step.b_value));
                    return;
                }
                // The wrapping 64-bit product, which fails above the mask.
                if (o.has_b) a_.imul(S64, d, o.b);
                else a_.imul(S64, d, d, imm32(step.b_value));
                a_.mov(S64, scratch, d);
                a_.shift(Shift::shr, S64, scratch, Imm8{static_cast<std::uint8_t>(w)});
                a_.jcc(Cond::ne, fail());
                return;
            }
            if (w == 64 || (w == 32 && fits)) {
                const auto size = w == 64 ? S64 : S32;
                if (o.has_b) a_.imul(size, d, o.b);
                else a_.imul(size, d, d, imm32(step.b_value));
                a_.jcc(Cond::o, fail());
                return;
            }
            if (fits) {
                // (x << k) * y overflows exactly when x * y is outside the
                // width's range; its top w bits are the result.
                const unsigned k = 64 - w;
                a_.shift(Shift::shl, S64, d, Imm8{static_cast<std::uint8_t>(k)});
                if (o.has_b) {
                    a_.mov(S64, scratch, o.b);
                    sign_extend_fitting(scratch, w);
                } else {
                    a_.mov_constant(scratch, static_cast<std::uint64_t>(lift::sign_extend(step.b_value, w)));
                }
                a_.imul(S64, d, scratch);
                a_.jcc(Cond::o, fail());
                a_.shift(Shift::shr, S64, d, Imm8{static_cast<std::uint8_t>(k)});
                return;
            }
            {
                const auto t0 = o.temps.at(0);
                const auto t1 = o.temps.at(1);
                a_.mov(S64, t0, o.a);
                sign_extend_any(t0, w);
                a_.mov(S64, t1, o.b);
                sign_extend_any(t1, w);
                a_.imul(S64, t0, t1);
                a_.jcc(Cond::o, fail());
                a_.mov(S64, t1, o.a);
                a_.imul(S64, t1, o.b);
                mask(t1, w);
                range(t0, lift::signed_min(w), lift::signed_max(w), fail());
                a_.mov(S64, d, t1);
            }
            return;
        case Opcode::Divide:
        case Opcode::Remainder:
            if (const auto reciprocal = o.has_b ? std::nullopt : short_reciprocal(in, step)) {
                return short_division(in, o, *reciprocal);
            }
            if (!o.has_b) return constant_division(in, step, o, fail);
            return division(in, step, fail);
        case Opcode::Equal:
        case Opcode::NotEqual:
        case Opcode::Less:
        case Opcode::LessEqual:
        case Opcode::Greater:
        case Opcode::GreaterEqual: {
            const bool zero_first = d != o.a && !(o.has_b && d == o.b);
            if (zero_first) a_.alu(Alu::xor_, S32, d, d);
            const auto cc = compare(in, step, shape, ia);
            a_.setcc(cc, d);
            if (!zero_first) a_.movzx(S32, d, S8, d);
            return;
        }
        case Opcode::And:
        case Opcode::Or:
            a_.alu(in.op == Opcode::And ? Alu::and_ : Alu::or_, S64, d, o.b);
            if (step.a_width > 1 || step.b_width > 1) a_.alu(Alu::and_, S32, d, Imm32{1});
            return;
        case Opcode::Not:
            a_.alu(Alu::xor_, S64, d, Imm32{1});
            if (step.a_width > 1) a_.alu(Alu::and_, S32, d, Imm32{1});
            return;
        case Opcode::BitAnd:
            if (!o.has_b && !simm32(step.b_value)) a_.alu(Alu::and_, S32, d, imm32(step.b_value));
            else alu_b(Alu::and_, S64, d, o, step);
            return;
        case Opcode::BitOr: alu_b(Alu::or_, S64, d, o, step); return;
        case Opcode::BitXor: alu_b(Alu::xor_, S64, d, o, step); return;
        case Opcode::BitNot:
            if (w == 32) {
                a_.not_(S32, d);
            } else {
                a_.not_(S64, d);
                mask(d, w);
            }
            return;
        case Opcode::ShiftLeft:
        case Opcode::ShiftRight: return shift(in, step, o, fail);
        case Opcode::Index:
            if (step.sign_index) {
                if (w == 32) a_.movsxd(d, o.a);
                else sign_extend(d, w, fits_a);
                return;
            }
            if (signed_op && step.checked) {
                a_.bit(Bit::bt, S64, d, Imm8{static_cast<std::uint8_t>(w - 1)});
                a_.jcc(Cond::b, fail());
            }
            return;
        case Opcode::ConvertInteger: {
            const unsigned to = in.to_width;
            if (!signed_op) {
                if (step.checked) {
                    const auto limit = in.to_signed ? static_cast<std::uint64_t>(lift::signed_max(to)) : lift::mask_of(to);
                    if (limit != ~std::uint64_t{0}) {
                        compare_constant(d, limit);
                        a_.jcc(Cond::a, fail());
                    }
                }
                return;
            }
            if (step.checked) {
                sign_extend(d, w, fits_a);
                if (in.to_signed) {
                    if (to < 64) range(d, lift::signed_min(to), lift::signed_max(to), fail());
                } else {
                    a_.test(S64, d, d);
                    a_.jcc(Cond::s, fail());
                    if (to < 64) {
                        compare_constant(d, lift::mask_of(to));
                        a_.jcc(Cond::a, fail());
                    }
                }
            } else if (to > w) {
                sign_extend(d, w, fits_a);
            }
            mask(d, to);
            return;
        }
        case Opcode::ValueHash:
            if (w == 1) {
                a_.test(S8, d, Imm32{1});
                a_.mov(S32, d, Imm32{1237});
                a_.mov(S32, scratch, Imm32{1231});
                a_.cmov(Cond::ne, S32, d, scratch);
            } else if (w >= 64) {
                a_.mov(S64, scratch, d);
                a_.shift(Shift::shr, S64, scratch, Imm8{32});
                a_.alu(Alu::xor_, S64, d, scratch);
                a_.mov(S32, d, d);
            } else if (signed_op) {
                sign_extend(d, w, fits_a);
                a_.mov(S32, d, d);
            } else {
                mask(d, w);
            }
            return;
        default: break;
        }
        throw EmitError("an integer operation the code generator does not compile");
    }

    // Sets the flags for a compare and returns the condition that holds when
    // it is true.
    Cond compare(const lift::Instruction& in, const Step& step, const LiftShape&, const mir::InstAllocation& ia) {
        const auto shape = lift_shape(in, step);
        const auto o = operands(shape, ia);
        const unsigned w = in.width;
        const bool signed_op = in.is_signed && in.op != Opcode::Equal && in.op != Opcode::NotEqual;
        const bool fits = step.a_width <= w && step.b_width <= w;
        Cond cc = Cond::e;
        switch (in.op) {
        case Opcode::Equal: cc = Cond::e; break;
        case Opcode::NotEqual: cc = Cond::ne; break;
        case Opcode::Less: cc = signed_op ? Cond::l : Cond::b; break;
        case Opcode::LessEqual: cc = signed_op ? Cond::le : Cond::be; break;
        case Opcode::Greater: cc = signed_op ? Cond::g : Cond::a; break;
        case Opcode::GreaterEqual: cc = signed_op ? Cond::ge : Cond::ae; break;
        default: throw EmitError("a compare of another operation");
        }
        if (!signed_op || w >= 64) {
            if (o.has_b) a_.alu(Alu::cmp, S64, o.a, o.b);
            else a_.alu(Alu::cmp, S64, o.a, imm32(step.b_value));
        } else if ((w == 32 || w == 16 || w == 8) && fits) {
            const auto size = w == 32 ? S32 : w == 16 ? S16 : S8;
            if (o.has_b) a_.alu(Alu::cmp, size, o.a, o.b);
            else a_.alu(Alu::cmp, size, o.a, imm32(step.b_value));
        } else if (fits) {
            const unsigned k = 64 - w;
            const auto t = o.temps.at(0);
            a_.mov(S64, t, o.a);
            a_.shift(Shift::shl, S64, t, Imm8{static_cast<std::uint8_t>(k)});
            shifted_b(o, step, k);
            a_.alu(Alu::cmp, S64, t, scratch);
        } else {
            const auto t0 = o.temps.at(0);
            const auto t1 = o.temps.at(1);
            a_.mov(S64, t0, o.a);
            sign_extend_any(t0, w);
            a_.mov(S64, t1, o.b);
            sign_extend_any(t1, w);
            a_.alu(Alu::cmp, S64, t0, t1);
        }
        return cc;
    }

    // Division and remainder as lift::evaluate computes them: a zero
    // divisor fails; unsigned, the whole values; signed, the sign-extended
    // values, with a divisor of -1 as negation (MIN / -1 fails, a remainder
    // by -1 is 0), masked. a is in rax, b in rcx.
    template <typename Fail>
    void division(const lift::Instruction& in, const Step& step, const Fail& fail) {
        const bool remainder = in.op == Opcode::Remainder;
        const unsigned w = in.width;
        const auto rax = x64::rax;
        const auto rcx = x64::rcx;
        const auto rdx = x64::rdx;
#if defined(__SIZEOF_INT128__)
        __extension__ using u128 = unsigned __int128;
        if (step.b_constant) {
            if (!in.is_signed) {
                const auto d = step.b_value;
                if (d >= 3 && (d & (d - 1)) != 0 && d < (std::uint64_t{1} << 62)) {
                    const unsigned s = static_cast<unsigned>(63 - std::countl_zero(d));
                    const u128 two64 = static_cast<u128>(1) << 64;
                    const u128 nc = ((two64 - 1) / d) * d - 1;
                    const u128 p_val = static_cast<u128>(1) << (64 + s);
                    const u128 e = d - (p_val % d);
                    const bool add = !(e * nc < p_val);
                    const std::uint64_t m = add
                        ? static_cast<std::uint64_t>(((static_cast<u128>(1) << (64 + s + 1)) + d - 1) / d - two64)
                        : static_cast<std::uint64_t>((p_val + e) / d);
                    if (remainder || add) a_.mov(S64, scratch, rax);
                    a_.mov_constant(rcx, m);
                    a_.mul(S64, rcx);
                    if (add) {
                        a_.mov(S64, rcx, scratch);
                        a_.alu(Alu::sub, S64, rcx, rdx);
                        a_.shift(Shift::shr, S64, rcx, Imm8{1});
                        a_.alu(Alu::add, S64, rdx, rcx);
                    }
                    if (s != 0) a_.shift(Shift::shr, S64, rdx, Imm8{static_cast<std::uint8_t>(s)});
                    if (remainder) {
                        if (simm32(d)) {
                            a_.imul(S64, rdx, rdx, imm32(d));
                        } else {
                            a_.mov_constant(rcx, d);
                            a_.imul(S64, rdx, rcx);
                        }
                        a_.alu(Alu::sub, S64, scratch, rdx);
                        a_.mov(S64, rdx, scratch);
                    } else {
                        a_.mov(S64, rax, rdx);
                    }
                    return;
                }
            } else {
                const auto y = lift::sign_extend(step.b_value, w);
                if (y >= 3) {
                    const auto d = static_cast<std::uint64_t>(y);
                    if ((d & (d - 1)) != 0 && d < (std::uint64_t{1} << 62)) {
                        const u128 two63 = static_cast<u128>(1) << 63;
                        const u128 nc = two63 - 1 - (two63 % d);
                        unsigned p = 64;
                        while (p < 127) {
                            const u128 pow2 = static_cast<u128>(1) << p;
                            if (pow2 > nc * (d - (pow2 % d))) break;
                            ++p;
                        }
                        if (p < 127) {
                            const u128 pow2 = static_cast<u128>(1) << p;
                            const std::uint64_t m = static_cast<std::uint64_t>((pow2 + d - (pow2 % d)) / d);
                            const unsigned s = p - 64;
                            const bool add = (m >> 63) != 0;
                            sign_extend(rax, w, step.a_width <= w);
                            if (remainder || add) a_.mov(S64, scratch, rax);
                            a_.mov_constant(rcx, m);
                            a_.imul1(S64, rcx);
                            if (add) a_.alu(Alu::add, S64, rdx, scratch);
                            if (s != 0) a_.shift(Shift::sar, S64, rdx, Imm8{static_cast<std::uint8_t>(s)});
                            a_.mov(S64, rcx, rdx);
                            a_.shift(Shift::shr, S64, rcx, Imm8{63});
                            a_.alu(Alu::add, S64, rdx, rcx);
                            if (remainder) {
                                if (simm32(d)) {
                                    a_.imul(S64, rdx, rdx, imm32(d));
                                } else {
                                    a_.mov_constant(rcx, d);
                                    a_.imul(S64, rdx, rcx);
                                }
                                a_.alu(Alu::sub, S64, scratch, rdx);
                                a_.mov(S64, rdx, scratch);
                                mask(rdx, w);
                            } else {
                                a_.mov(S64, rax, rdx);
                                mask(rax, w);
                            }
                            return;
                        }
                    }
                }
            }
        }
#endif
        a_.test(S64, rcx, rcx);
        a_.jcc(Cond::e, fail());
        if (!in.is_signed) {
            a_.alu(Alu::xor_, S32, rdx, rdx);
            a_.div(S64, rcx);
            return;
        }
        sign_extend(rax, w, step.a_width <= w);
        sign_extend(rcx, w, step.b_width <= w);
        const auto minus_one = a_.label();
        const auto done = a_.label();
        a_.alu(Alu::cmp, S64, rcx, Imm32{-1});
        a_.jcc(Cond::e, minus_one);
        a_.cqo();
        a_.idiv(S64, rcx);
        mask(remainder ? rdx : rax, w);
        a_.jmp(done);
        a_.bind(minus_one);
        if (remainder) {
            a_.alu(Alu::xor_, S32, rdx, rdx);
        } else {
            compare_constant(rax, static_cast<std::uint64_t>(lift::signed_min(w)));
            a_.jcc(Cond::e, fail());
            a_.neg(S64, rax);
            mask(rax, w);
        }
        a_.bind(done);
    }

    // Division and remainder of at most 32 bits by a constant, through a
    // product of 64 bits (ShortReciprocal). It cannot fail.
    void short_division(const lift::Instruction& in, const Operands& o, const ShortReciprocal& by) {
        const bool remainder = in.op == Opcode::Remainder;
        const auto d = o.d;
        const auto shift = Imm8{static_cast<std::uint8_t>(by.shift)};
        if (in.is_signed) sign_extend_fitting(d, in.width);
        a_.mov_constant(scratch, by.multiplier);
        a_.imul(S64, scratch, d);
        if (!in.is_signed) {
            a_.shift(Shift::shr, S64, scratch, shift);
        } else if (remainder) {
            const auto negative = o.temps.at(0);
            a_.mov(S64, negative, scratch);
            a_.shift(Shift::shr, S64, negative, Imm8{63});
            a_.shift(Shift::sar, S64, scratch, shift);
            a_.alu(Alu::add, S64, scratch, negative);
        } else {
            a_.shift(Shift::sar, S64, scratch, shift);
            a_.shift(Shift::sar, S64, d, Imm8{63});
            a_.alu(Alu::sub, S64, scratch, d);
        }
        if (!remainder) {
            a_.mov(S64, d, scratch);
        } else {
            // The low bits of the product and the difference are enough where
            // the result is masked to the width; a divisor has at most 32.
            a_.imul(S32, scratch, scratch, imm32(by.divisor));
            a_.alu(Alu::sub, S32, d, scratch);
        }
        if (in.is_signed && (!remainder || in.width < 32)) mask(d, in.width);
    }

    // Division and remainder by a constant (constant_divisor), as division()
    // computes them: by zero, a failure; unsigned by 2^k, a shift and a mask
    // of the whole value; signed, of x = sign_extend(a): by 1, x masked (and
    // a remainder of 0); by -1, the negation (MIN fails); by 2^k, the
    // quotient truncated toward zero, (x + ((x >> 63) >>> (64 - k))) >> k,
    // and the remainder x minus the quotient times 2^k, masked. A 32-bit
    // value with no bit above its width is divided in 32 bits, where x is a
    // itself and the result needs no mask.
    template <typename Fail>
    void constant_division(const lift::Instruction& in, const Step& step, const Operands& o, const Fail& fail) {
        const bool remainder = in.op == Opcode::Remainder;
        const unsigned w = in.width;
        const auto d = o.d;
        const auto v = step.b_value;
        if (v == 0) {
            a_.jmp(fail());
            return;
        }
        const auto log2 = [](std::uint64_t power) {
            unsigned k = 0;
            while ((std::uint64_t{1} << k) != power) ++k;
            return k;
        };
        if (!in.is_signed) {
            const auto k = log2(v);
            if (remainder) {
                if (k == 0) a_.alu(Alu::xor_, S32, d, d);
                else if (k < 32) a_.alu(Alu::and_, S32, d, imm32(v - 1));
                else if (k < 64) mask(d, k);
            } else if (k != 0) {
                a_.shift(Shift::shr, S64, d, Imm8{static_cast<std::uint8_t>(k)});
            }
            return;
        }
        const auto y = lift::sign_extend(v, w);
        // A 32-bit x needs no extension where the division is made in 32 bits.
        const bool half = w == 32 && step.a_width <= w && y > 1;
        const auto size = half ? S32 : S64;
        const unsigned bits = half ? 32 : 64;
        if (!half) sign_extend(d, w, step.a_width <= w);
        if (y == 1) {
            if (remainder) a_.alu(Alu::xor_, S32, d, d);
            else mask(d, w);
            return;
        }
        if (y == -1) {
            if (remainder) {
                a_.alu(Alu::xor_, S32, d, d);
                return;
            }
            compare_constant(d, static_cast<std::uint64_t>(lift::signed_min(w)));
            a_.jcc(Cond::e, fail());
            a_.neg(S64, d);
            mask(d, w);
            return;
        }
        const auto k = log2(static_cast<std::uint64_t>(y));
        // r11 = 2^k - 1 when x is negative, else 0; for k = 1 that is x's sign bit.
        a_.mov(size, scratch, d);
        if (k != 1) a_.shift(Shift::sar, size, scratch, Imm8{static_cast<std::uint8_t>(bits - 1)});
        a_.shift(Shift::shr, size, scratch, Imm8{static_cast<std::uint8_t>(bits - k)});
        if (remainder) {
            // x - ((x + r11) with its low k bits clear)
            a_.alu(Alu::add, size, scratch, d);
            if (k < 31) {
                a_.alu(Alu::and_, size, scratch, Imm32{-(std::int32_t{1} << k)});
            } else {
                a_.shift(Shift::sar, size, scratch, Imm8{static_cast<std::uint8_t>(k)});
                a_.shift(Shift::shl, size, scratch, Imm8{static_cast<std::uint8_t>(k)});
            }
            a_.alu(Alu::sub, size, d, scratch);
        } else {
            a_.alu(Alu::add, size, d, scratch);
            a_.shift(Shift::sar, size, d, Imm8{static_cast<std::uint8_t>(k)});
        }
        if (!half) mask(d, w);
    }

    // r <<= count at `size`; the 32-bit form clears the upper half, a count
    // of 0 included.
    void shift_left(Size size, Gpr r, std::uint8_t count) {
        if (count != 0) a_.shift(Shift::shl, size, r, Imm8{count});
        else a_.mov(size, r, r);
    }

    template <typename Fail>
    void shift(const lift::Instruction& in, const Step& step, const Operands& o, const Fail& fail) {
        const unsigned w = in.width;
        const bool left = in.op == Opcode::ShiftLeft;
        const bool fits = step.a_width <= w;
        if (!o.has_b) {
            const auto c = step.b_value;
            if (c >= w) {
                // The count is never below the width: it always fails.
                a_.jmp(fail());
                return;
            }
            const auto d = o.d;
            const auto count = Imm8{static_cast<std::uint8_t>(c)};
            if (left) {
                if (w == 32) {
                    shift_left(S32, d, count.value);
                    return;
                }
                if (c != 0) a_.shift(Shift::shl, S64, d, count);
                mask(d, w);
            } else if (!in.is_signed) {
                if (c != 0) a_.shift(Shift::shr, S64, d, count);
                if (!fits) mask(d, w);
            } else if (fits && (w == 32 || w == 64)) {
                if (c != 0) a_.shift(Shift::sar, w == 32 ? S32 : S64, d, count);
                else if (w == 32) a_.mov(S32, d, d);
            } else {
                sign_extend(d, w, fits);
                if (c != 0) a_.shift(Shift::sar, S64, d, count);
                mask(d, w);
            }
            return;
        }
        // The count in rcx, read as unsigned.
        const auto t = o.temps.at(0);
        a_.alu(Alu::cmp, S64, x64::rcx, imm32(w));
        a_.jcc(Cond::ae, fail());
        a_.mov(S64, t, o.a);
        if (left) {
            a_.shift_cl(Shift::shl, S64, t);
            mask(t, w);
        } else if (!in.is_signed) {
            a_.shift_cl(Shift::shr, S64, t);
            if (!fits) mask(t, w);
        } else if (fits && (w == 32 || w == 64)) {
            a_.shift_cl(Shift::sar, w == 32 ? S32 : S64, t);
        } else {
            sign_extend(t, w, fits);
            a_.shift_cl(Shift::sar, S64, t);
            mask(t, w);
        }
        a_.mov(S64, o.d, t);
    }

    // FloatNegate of a 16-bit format: a ^ the format's sign bit, in a
    // general register.
    template <typename Fail>
    void float_op(const lift::Instruction& in, const Step&, const Operands& o, const Fail&) {
        if (in.op != Opcode::FloatNegate) throw EmitError("a float operation the code generator does not compile");
        const auto sign = std::uint64_t{1} << (float_width(in.format) - 1);
        if (simm32(sign)) {
            a_.alu(Alu::xor_, S64, o.d, imm32(sign));
        } else {
            a_.mov_constant(scratch, sign);
            a_.alu(Alu::xor_, S64, o.d, scratch);
        }
    }

    // The condition that holds after float_compare when the comparison is
    // true and the operands are ordered; an unordered result (a NaN) sets
    // ZF, PF and CF, so `a` and `ae` are false for it, and Equal and
    // NotEqual test PF too.
    static Cond float_condition(Opcode op) {
        switch (op) {
        case Opcode::FloatEqual: return Cond::e;
        case Opcode::FloatNotEqual: return Cond::ne;
        case Opcode::FloatGreater:
        case Opcode::FloatLess: return Cond::a;
        default: return Cond::ae;
        }
    }

    // ucomis of a binary32 or binary64 comparison: a against b, or b against
    // a for Less and LessEqual (a < b is b > a).
    void float_compare(const lift::Instruction& in, const Step& step, const LiftShape& shape,
                       const mir::InstAllocation& ia) {
        const auto prec = in.format == lift::FloatType::Binary64 ? Prec::dbl : Prec::single;
        const auto a = ia.uses.at(0);
        const bool b_constant = shape.b == LiftShape::Use::Immediate;
        if (in.op == Opcode::FloatLess || in.op == Opcode::FloatLessEqual) {
            Xmm b = x64::xmm15;
            if (b_constant) {
                b = Xmm{ia.temps_xmm.at(0)};
                a_.movs(Prec::dbl, b, constant(step.b_value));
            } else {
                b = xmm(ia.uses.at(1));
            }
            a_.ucomis(prec, b, xmm_rm(a));
            return;
        }
        a_.ucomis(prec, xmm(a), b_constant ? XmmRm(constant(step.b_value)) : xmm_rm(ia.uses.at(1)));
    }

    // Fold after register allocation so grouped loops still see every
    // load. With no moves in between, the base and index still name
    // the checked address. Preserve the load if another instruction,
    // phi or frame state also needs the value.
    bool emit_element_arithmetic(const mir::Inst& load, const mir::InstAllocation& ia,
                                 const mir::Inst& use, const mir::InstAllocation& arithmetic) {
        const auto& s = l_.steps[load.opcode];
        if (s.kind != Kind::LoadElement || !s.b_constant || s.from_entry || count_operations_ ||
            !ia.after.empty() || !arithmetic.before.empty() || load.defs[0].vreg.cls != mir::RegClass::Xmm ||
            use.uses.size() != 2 || use.uses[1].vreg.id != load.defs[0].vreg.id) return false;
        const auto& ir = f_.insts[next_->inst];
        const auto& in = ir.lifted;
        if (in.op != Opcode::FloatAdd && in.op != Opcode::FloatSubtract &&
            in.op != Opcode::FloatMultiply && in.op != Opcode::FloatDivide) return false;
        if (!((in.format == lift::FloatType::Binary64 && s.imm == 8) ||
              (in.format == lift::FloatType::Binary32 && s.imm == 4))) return false;
        if (element_uses_.empty()) element_uses_ = use_counts(l_.function);
        if (element_uses_[load.defs[0].vreg.id] != 1) return false;
        const auto at = Mem::at(gpr(ia.uses[0]), gpr(ia.uses[1]), static_cast<unsigned>(s.imm), 0);
        float_arithmetic(ir, *next_, arithmetic, XmmRm(at));
        return true;
    }

    void float_arithmetic(const t3::Inst& ir, const Step& step, const mir::InstAllocation& ia, XmmRm b) {
        const auto& in = ir.lifted;
        const bool dbl = in.format == lift::FloatType::Binary64;
        const auto prec = dbl ? Prec::dbl : Prec::single;
        const unsigned width = dbl ? 64 : 32;
        const auto d = xmm(ia.defs.at(0));
        const auto op = in.op == Opcode::FloatAdd        ? x64::Fp::add
                        : in.op == Opcode::FloatSubtract ? x64::Fp::sub
                        : in.op == Opcode::FloatMultiply ? x64::Fp::mul
                                                         : x64::Fp::div;
        // Without AVX the allocation gives `a` the result's register. The
        // operands keep their order: it decides the payload of a NaN.
        const auto a = xmm(ia.uses.at(0));
        if (a == d) a_.arith(op, prec, d, b);
        else a_.arith(op, prec, d, a, b);
        // ADDSS and its peers preserve the high lanes of their left
        // input. A binary32 arithmetic result is a zero-extended word.
        if (!dbl && step.a_width > 32) a_.andpd(d, constant(0xFFFFFFFFULL));
        // The hardware's NaN stays only in a Deferred result.
        if ((ir.flags & t3::Deferred) == 0) canonicalize(d, width);
    }

    // A Lift whose operands or result are floats in XMM registers (design
    // 7.1), each the scalar SSE2 form of lift::evaluate_float, or its AVX form with
    // a separate result.
    template <typename Fail>
    void float_xmm(const t3::Inst& ir, const Step& step, const LiftShape& shape, const mir::InstAllocation& ia,
                   const Fail& fail) {
        const auto& in = ir.lifted;
        const bool dbl = in.format == lift::FloatType::Binary64;
        const auto prec = dbl ? Prec::dbl : Prec::single;
        const auto b = [&]() -> XmmRm {
            if (shape.b == LiftShape::Use::Immediate) return XmmRm(constant(step.b_value));
            return xmm_rm(ia.uses.at(1));
        };
        switch (in.op) {
        case Opcode::FloatAdd:
        case Opcode::FloatSubtract:
        case Opcode::FloatMultiply:
        case Opcode::FloatDivide: {
            float_arithmetic(ir, step, ia, b());
            return;
        }
        case Opcode::FloatNegate:
            // The sign bit flipped, of a NaN too.
            {
                const auto sign = constant(dbl ? 0x8000000000000000ULL : 0x80000000ULL);
                const auto a = xmm(ia.uses.at(0));
                const auto d = xmm(ia.defs.at(0));
                if (a == d) a_.xorpd(d, sign);
                else a_.vxorpd(d, a, sign);
            }
            return;
        case Opcode::FloatEqual:
        case Opcode::FloatNotEqual:
        case Opcode::FloatLess:
        case Opcode::FloatLessEqual:
        case Opcode::FloatGreater:
        case Opcode::FloatGreaterEqual: {
            const auto d = gpr(ia.defs.at(0));
            a_.alu(Alu::xor_, S32, d, d);
            float_compare(in, step, shape, ia);
            a_.setcc(float_condition(in.op), d);
            if (in.op == Opcode::FloatEqual) {
                a_.setcc(Cond::np, scratch);
                a_.alu(Alu::and_, S8, d, scratch);
            } else if (in.op == Opcode::FloatNotEqual) {
                a_.setcc(Cond::p, scratch);
                a_.alu(Alu::or_, S8, d, scratch);
            }
            return;
        }
        case Opcode::FloatConvert: {
            // binary32 to binary64 exactly, binary64 to binary32 rounded to
            // nearest even; a NaN becomes the target's canonical NaN (the
            // explicit test: the hardware keeps a quieted payload).
            const auto a = xmm(ia.uses.at(0));
            const auto d = xmm(ia.defs.at(0));
            if (in.to_format == lift::FloatType::Binary64) {
                a_.cvtss2sd(d, a);
                canonicalize(d, 64);
                return;
            }
            // Into a zeroed temporary: bits 32 to 63 of a binary32 are zero.
            const auto t = Xmm{ia.temps_xmm.at(0)};
            a_.xorpd(t, t);
            a_.cvtsd2ss(t, a);
            canonicalize(t, 32);
            a_.movaps(d, t);
            return;
        }
        case Opcode::FloatFromInteger: {
            // Signed: the sign-extended value. Unsigned: as a signed 64-bit
            // value below 2^63 (whatever its width: the reference does not
            // mask it); else (v >> 1) | (v & 1), converted, then doubled.
            const bool to_dbl = in.to_format == lift::FloatType::Binary64;
            const auto to = to_dbl ? Prec::dbl : Prec::single;
            const auto d = xmm(ia.defs.at(0));
            a_.xorpd(d, d);
            if (converts_in_place(in, step)) {
                a_.cvtsi2s(to, d, in.is_signed && in.width == 32 ? S32 : S64, gpr(ia.uses.at(0)));
                return;
            }
            const auto t = Gpr{ia.temps_gpr.at(0)};
            a_.mov(S64, t, gpr(ia.uses.at(0)));
            if (in.is_signed) {
                sign_extend(t, in.width, step.a_width <= in.width);
                a_.cvtsi2s(to, d, S64, t);
                return;
            }
            const auto large = a_.label();
            const auto done = a_.label();
            a_.bit(Bit::bt, S64, t, Imm8{63});
            a_.jcc(Cond::b, large);
            a_.cvtsi2s(to, d, S64, t);
            a_.jmp(done);
            a_.bind(large);
            a_.mov(S64, scratch, t);
            a_.alu(Alu::and_, S32, scratch, Imm32{1});
            a_.shift(Shift::shr, S64, t, Imm8{1});
            a_.alu(Alu::or_, S64, t, scratch);
            a_.cvtsi2s(to, d, S64, t);
            a_.arith(x64::Fp::add, to, d, d);
            a_.bind(done);
            return;
        }
        case Opcode::FloatToInteger: {
            // The truncation t; where it is not INT64_MIN it is exact, and the
            // bounds are those of the target. INT64_MIN (a NaN, a value
            // outside the signed 64-bit range, or -2^63) is lift::evaluate's.
            const auto a = xmm(ia.uses.at(0));
            const auto d = gpr(ia.defs.at(0));
            const auto t = Gpr{ia.temps_gpr.at(0)};
            const unsigned to = in.to_width;
            a_.cvtts2si(prec, S64, t, a);
            const auto slow = a_.label();
            const auto done = a_.label();
            // t - 1 overflows exactly when t is INT64_MIN.
            a_.alu(Alu::cmp, S64, t, Imm32{1});
            a_.jcc(Cond::o, slow);
            if (in.to_signed) {
                if (to < 64) range(t, lift::signed_min(to), lift::signed_max(to), fail());
                mask(t, to);
            } else {
                a_.test(S64, t, t);
                a_.jcc(Cond::s, fail());
                if (to < 64) {
                    compare_constant(t, lift::mask_of(to));
                    a_.jcc(Cond::a, fail());
                }
            }
            a_.mov(S64, d, t);
            a_.bind(done);
            const auto label = fail();
            const auto inst = step.inst;
            cold_.push_back([this, slow, done, label, a, d, inst, dbl] {
                a_.bind(slow);
                if (dbl) a_.movq(scratch, a);
                else a_.movd(scratch, a);
                call_evaluate(inst, &scratch, nullptr, d, &label);
                a_.jmp(done);
            });
            return;
        }
        case Opcode::ValueHash: {
            // value_hash: a NaN of the format is its canonical NaN, the sign
            // ignored; 64 bits fold their halves, fewer are masked.
            const auto a = xmm(ia.uses.at(0));
            const auto d = gpr(ia.defs.at(0));
            const bool hash_dbl = in.format == lift::FloatType::Binary64;
            if (hash_dbl) a_.movq(d, a);
            else a_.movd(d, a);
            const auto skip = a_.label();
            a_.ucomis(hash_dbl ? Prec::dbl : Prec::single, a, a);
            a_.jcc(Cond::np, skip);
            a_.mov_constant(d, hash_dbl ? canonical_nan64 : canonical_nan32);
            a_.bind(skip);
            if (in.width >= 64) {
                a_.mov(S64, scratch, d);
                a_.shift(Shift::shr, S64, scratch, Imm8{32});
                a_.alu(Alu::xor_, S64, d, scratch);
                a_.mov(S32, d, d);
            } else {
                mask(d, in.width);
            }
            return;
        }
        default: break;
        }
        throw EmitError("a float operation the code generator does not compile");
    }
};

} // namespace

const Features& features() {
    static const Features found = [] {
        Features f;
#if defined(__x86_64__) && defined(__linux__)
        nvm::require_bound_environment("NEURA_TIER3_CPU");
        const char* text = std::getenv("NEURA_TIER3_CPU");
        if (text != nullptr && std::string_view(text) == "baseline") return f;
        __builtin_cpu_init();
        f.ssse3 = __builtin_cpu_supports("ssse3");
        f.bmi = __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2");
        // Also asks the system (XGETBV) whether it saves the registers.
        f.avx = __builtin_cpu_supports("avx");
#endif
        return f;
    }();
    return found;
}

bool supported() {
#if defined(__x86_64__) && defined(__linux__)
    return true;
#else
    return false;
#endif
}

void undo_on_overflow(const t3::Function& f, Lowered& l) {
    for (auto& block : l.function.blocks) {
        for (auto& inst : block.insts) {
            auto& step = l.steps[inst.opcode];
            if (step.kind != Kind::Lift || !step.checked || step.sign_index || step.state == t3::none) continue;
            const auto& in = f.insts[step.inst].lifted;
            if (in.op != lift::Opcode::Add && in.op != lift::Opcode::Subtract) continue;
            // The widths at which the result is x op y of the processor, so
            // that the inverse op gives the exact old word.
            if (in.width != 64 && (in.width != 32 || step.a_width > 32 || step.b_width > 32)) continue;
            const auto shape = lift_shape(in, step);
            if (shape.evaluate || shape.a_xmm || shape.def != LiftShape::Def::SameAsA) continue;
            const auto x = inst.uses.at(0).vreg.id;
            if (inst.uses.size() > 1 && inst.uses[1].vreg.id == x) continue;
            const auto named = std::ranges::find_if(inst.state_uses, [&](const auto& use) { return use.vreg.id == x; });
            if (named == inst.state_uses.end()) continue;
            const auto gone = static_cast<std::uint32_t>(named - inst.state_uses.begin());
            inst.state_uses.erase(named);
            for (auto& [use, value] : step.state_values) {
                if (use == gone) step.undone.push_back(value);
            }
            std::erase_if(step.state_values, [&](const auto& entry) { return entry.first == gone; });
            for (auto& [use, value] : step.state_values) use -= use > gone ? 1 : 0;
            if (inst.uses.size() == 1) continue;
            const auto y = inst.uses[1].vreg;
            const auto held = std::ranges::find_if(inst.state_uses, [&](const auto& use) { return use.vreg.id == y.id; });
            step.undo_with = static_cast<std::uint32_t>(held - inst.state_uses.begin());
            if (held == inst.state_uses.end()) inst.state_uses.push_back({y, mir::Constraint::Any, 0, 0});
        }
    }
}

namespace {

// Code::cost of one unit. Its blocks are in reverse postorder and its loops
// are reducible, so an edge to an earlier or the same block closes a loop.
std::uint64_t estimated_cost(const mir::Function& function, const mir::Allocation& allocation) {
    constexpr std::uint32_t deepest = 8;
    const auto& blocks = function.blocks;
    std::vector<std::uint32_t> depth(blocks.size(), 0);
    std::vector<std::uint32_t> work;
    std::vector<std::uint32_t> loop_of(blocks.size(), 0);  // the last loop head a block was reached for, plus 1
    for (std::uint32_t head = 0; head < blocks.size(); ++head) {
        for (const auto p : blocks[head].preds) {
            if (p >= head) work.push_back(p);
        }
        if (work.empty()) continue;
        loop_of[head] = head + 1;
        ++depth[head];
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (loop_of[b] == head + 1) continue;
            loop_of[b] = head + 1;
            ++depth[b];
            for (const auto p : blocks[b].preds) work.push_back(p);
        }
    }
    std::uint64_t cost = 0;
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        const auto& allocated = allocation.blocks[b];
        std::uint64_t once = blocks[b].insts.size();
        for (const auto& inst : allocated.insts) once += inst.before.size() + inst.after.size();
        for (const auto& edge : allocated.edges) once += edge.size();
        cost += once << (3 * std::min(depth[b], deepest));
    }
    return cost;
}

// The code of `units` of `function` in one piece, with the trampoline when
// `with_trampoline`; the entries of other units are `lazy`. Joins that
// `long_join_texts` lets grow the code past its limit are calls in a second try.
Generated generate_units(const nvm::tier3::Function& function, const std::vector<std::vector<std::uint32_t>>& units,
                         bool with_trampoline, bool verify, std::uint32_t long_join_texts = max_long_join_texts) {
    Generated result;
    if (!supported()) {
        result.failure = "no tier 3 code generator for this platform";
        return result;
    }
    try {
        Assembler assembler;
        std::vector<x64::Label> entries(function.entries.size());
        std::vector<bool> here(function.entries.size(), false);
        std::uint32_t frame_bytes = 0;
        std::uint64_t cost = 0;
        for (const auto& unit : units) {
            auto lowered = lower(function, unit, long_join_texts / static_cast<std::uint32_t>(units.size()));
            fold_initial_fields(function, lowered);
            undo_on_overflow(function, lowered);
            mir::Allocation allocation;
            try {
                allocation = mir::allocate(lowered.function);
            } catch (const mir::AllocationError& error) {
                result.failure = std::string("the register allocator: ") + error.what();
                return result;
            }
            if (std::getenv("NEURA_TIER3_ALLOC_TRACE")) {
                static const char* const kind_names[] = {
                    "Const", "RunConst", "EntryLoad", "EntryFlag", "CounterAdd", "Lift", "Mask", "Gather", "Budget",
                    "SwitchCheck", "Guard", "GuardCompare", "StateCall", "Take", "CheckReference", "WriteBack", "Helper", "Call", "Return",
                    "Leave", "Deopt", "Branch", "CompareBranch", "Switch", "Dispatch", "Lookup", "CheckNotNil",
                    "CheckKind", "CheckInit", "CheckIndex", "CheckGlobalInit", "TestKind", "LoadTag", "LoadField",
                    "LoadLength", "LoadData", "LoadStorage", "LoadElement", "LoadVersion", "LoadGlobal", "Select",
                    "StoreField", "StoreElement", "StoreGlobal", "Widen", "AllocObject", "Append", "Convert",
                    "KernelLoad", "KernelAdd", "Canon", "Sqrt", "Abs", "RotateRight", "AndNot", "ResultWord", "TextEqual", "PureKernel", "TextKernel",
                    "FastOp", "LoopBound", "HostReady", "FrameEnter", "FrameLeave", "TextRun", "RunByte"};
                static_assert(std::size(kind_names) == static_cast<std::size_t>(Kind::RunByte) + 1,
                              "one name for every step kind");
                const auto text = mir::describe(lowered.function, allocation, [&](std::uint32_t op) {
                    const auto& step = lowered.steps[op];
                    auto name = std::string(kind_names[static_cast<unsigned>(step.kind)]);
                    if (step.kind == Kind::Lift) name += "#" + std::to_string(step.inst);
                    return name;
                });
                std::fprintf(stderr, "tier 3 allocation of function %u, unit entries:", function.function);
                for (const auto e : unit) std::fprintf(stderr, " %u", e);
                std::fprintf(stderr, "\n%s", text.c_str());
            }
            if (verify) verify_allocation(function.function, lowered.function, allocation);
            cost += estimated_cost(lowered.function, allocation);
            mir::name_files(lowered.function, allocation);
            Emitter emitter(function, lowered, allocation, assembler);
            const auto labels = emitter.run(unit.size() == 1 && unit.front() == 0, verify);
            for (std::size_t k = 0; k < unit.size(); ++k) {
                entries[unit[k]] = labels[k];
                here[unit[k]] = true;
            }
            frame_bytes = std::max(frame_bytes, emitter.frame_bytes());
            result.code.append_runs += emitter.append_runs();
            result.code.packed_append_runs += emitter.packed_append_runs();
            result.code.back_branches += emitter.back_branches();
            result.code.long_join_texts += lowered.long_join_texts;
        }
        x64::Label stub;
        if (with_trampoline) stub = trampoline(assembler);
        auto& code = result.code;
        code.bytes = assembler.finish();
        if (code.bytes.size() > max_code_bytes && code.long_join_texts != 0) {
            return generate_units(function, units, with_trampoline, verify, 0);
        }
        if (code.bytes.size() > max_code_bytes) throw EmitError("code size over 1 MiB");
        for (std::size_t e = 0; e < entries.size(); ++e) {
            code.entries.push_back(here[e] ? static_cast<std::uint32_t>(assembler.offset(entries[e])) : lazy);
        }
        if (with_trampoline) code.trampoline = static_cast<std::uint32_t>(assembler.offset(stub));
        code.frame_bytes = frame_bytes;
        code.cost = cost;
    } catch (const LoweringError& error) {
        result.failure = error.what();
    } catch (const WrongFile& error) {
        // The function stays without native code; the check stops the run.
        if (verify) {
            std::fprintf(stderr, "tier 3: the code generator mixes the register files in function %u: %s\n",
                         function.function, error.what());
            std::abort();
        }
        result.failure = error.what();
    } catch (const EmitError& error) {
        result.failure = error.what();
    } catch (const std::logic_error& error) {
        result.failure = std::string("the encoder: ") + error.what();
    }
    if (!result.failure.empty()) result.code = {};
    return result;
}

} // namespace

Generated generate(const nvm::tier3::Function& function, bool verify) {
    try {
        const auto units = entry_units(function);
        return generate_units(function, {units.front()}, true, verify);
    } catch (const LoweringError& error) {
        Generated result;
        result.failure = error.what();
        return result;
    }
}

Generated generate_entry(const nvm::tier3::Function& function, std::uint32_t entry, bool verify) {
    return generate_units(function, {{entry}}, false, verify);
}

} // namespace neura::jit::native
