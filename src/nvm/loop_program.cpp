#include "nvm/loop_program.hpp"

#ifndef NEURA_WASM_RUNTIME

#include "jit/tier3_native.hpp"
#include "lift/evaluate.hpp"
#include "nvm/tier3_passes.hpp"
#include "util/stack_bounds.hpp"

#include <algorithm>
#include <iterator>

namespace neura::nvm::tier3 {

bool value_only(Op op) {
    switch (op) {
    case Op::Const:
    case Op::RunConst:
    case Op::EntryLoad:
    case Op::EntryFlag:
    case Op::EntryCounter:
    case Op::Phi:
    case Op::Lift:
    case Op::Mask:
    case Op::Gather:
    case Op::CounterAdd:
    case Op::Budget:
    case Op::WriteBack:  // to the frame it was entered with, a private copy
    case Op::SwitchCheck:
    case Op::Guard:
    case Op::Jump:
    case Op::Branch:
    case Op::Switch:
    case Op::Leave:
    case Op::Deopt:
    case Op::Select:
    case Op::Canon:
    case Op::LoopBound:
    case Op::BudgetHeld: return true;
    // Everything else touches the heap, a global, a frame or the run. An
    // operation added later is refused until it is listed above.
    default: return false;
    }
}

namespace {

// Checks the graph of a loop program and makes its code. The reason it gets
// none, or nothing.
std::string finish(const tier2::Region& loop, Program& program, bool verify) {
    const auto& ir = program.ir;
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) {
            if (!value_only(ir.insts[id].op)) return "an operation on shared state";
        }
    }
    // A commit writes the slots the region says it writes.
    for (const auto& state : ir.states) {
        if (state.caller != none) return "an inlined frame";
        for (const auto slot : state.writes) {
            if (std::ranges::none_of(loop.written, [&](std::uint32_t r) { return loop.slots[r] == slot; })) {
                return "a slot the region does not write";
            }
        }
    }
    auto generated = jit::native::generate(ir, verify);
    if (generated.failure.empty()) program.machine = jit::Program::load(generated.code.bytes, generated.failure);
    if (!program.machine) return generated.failure.empty() ? "no machine code" : generated.failure;
    jit::native::profile(ir, 0, "loop", program.machine->address(), generated.code);
    program.entry_code = std::move(generated.code.entries);
    program.trampoline = generated.code.trampoline;
    return {};
}

} // namespace

std::unique_ptr<LoopProgram> build_loop_program(const nvr::Image& image, const tier2::Region& loop,
                                                const std::function<tier2::BlockForm(std::uint32_t block)>& form,
                                                bool verify, std::string& reason) {
    // Without the blocks that reach shared state: the program leaves there.
    std::vector<std::uint32_t> members;
    const auto& blocks = image.functions.at(loop.function).blocks;
    std::ranges::copy_if(loop.blocks, std::back_inserter(members), [&](std::uint32_t b) {
        return std::ranges::all_of(blocks[b].exits, [](const nvr::Exit& exit) {
            return exit.kind == nvr::ExitKind::Continue || exit.kind == nvr::ExitKind::Call ||
                   exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
                   exit.kind == nvr::ExitKind::MessageTrap;
        });
    });
    if (std::ranges::find(members, loop.entry) == members.end()) {
        reason = "the loop's entry reaches shared state";
        return nullptr;
    }
    auto formation = tier2::form_loop(image, loop.function, members, form);
    if (!formation.region) {
        reason = formation.reason;
        return nullptr;
    }
    auto built = build(image, *formation.region, verify, Variant::Standard);
    if (!built.program) {
        reason = built.reason;
        return nullptr;
    }
    // The loop's own entry first. Others are worth their code only where a
    // loop lies inside this one.
    constexpr std::size_t most_entries = 4;
    const auto& entries = built.program->ir.entries;
    std::vector<std::uint32_t> chosen;
    for (std::uint32_t i = 0; i < entries.size(); ++i) {
        const auto* entry = formation.region->entry_at(entries[i].block);
        if (entries[i].block == loop.entry) {
            chosen.insert(chosen.begin(), i);
        } else if (entry && entry->loop_header) {
            chosen.push_back(i);
        }
    }
    if (chosen.empty() || entries[chosen.front()].block != loop.entry) {
        reason = "the loop's entry is no checkpoint";
        return nullptr;
    }
    if (chosen.size() > most_entries) chosen.resize(most_entries);
    auto result = std::make_unique<LoopProgram>();
    for (const auto index : chosen) {
        auto program = specialize_entry(image, built.program->ir, index, verify, {});
        std::string failure = "no loop without shared state";
        if (program) failure = finish(loop, *program, verify);
        if (failure.empty()) {
            result->programs.push_back(std::move(program));
        } else if (index == chosen.front()) {
            reason = failure;
            return nullptr;
        }
    }
    result->region = std::move(formation.region);
    return result;
}

const Program* LoopProgram::at(std::uint32_t block) const {
    for (const auto& program : programs) {
        if (program->ir.entries.front().block == block) return program.get();
    }
    return nullptr;
}

std::size_t LoopProgram::bytes() const {
    std::size_t total = 0;
    for (const auto& program : programs) total += program->machine->size();
    return total;
}

void LoopRunner::size(std::size_t slots) {
    if (slots_.size() < slots) {
        slots_.resize(slots);
        flags_.resize(slots);
    }
}

bool LoopRunner::admits(const LoopProgram& loop, const Program& program) const {
    const auto& ir = program.ir;
    const auto* entry = loop.region->entry_at(ir.entries.front().block);
    if (!entry || !tier2::entry_reads_hold(*loop.region, *entry, slots_.data(), flags_.data())) return false;
    if (ir.clean_slots.empty()) return true;
    return std::ranges::all_of(ir.clean_slots.front(), [&](std::uint32_t slot) {
        return !flags_[slot] || canonical_nan(slots_[slot], ir.slot_types[slot].width) == slots_[slot];
    });
}

std::uint64_t LoopRunner::leave(Context* context, std::uint32_t block) {
    context->next_block = block;
    context->reason = Reason::Exits;
    context->status = static_cast<std::uint32_t>(NativeStatus::Ok);
    return 0;
}

std::uint64_t LoopRunner::deoptimize(Context* context, std::uint32_t state, std::uint32_t reason) {
    const auto& ir = context->program->ir;
    const auto& leaf = ir.states[state];
    write_level(ir, leaf, context->values, context->slots, context->flags);
    context->C = context->values[leaf.blocks];
    context->next_block = leaf.block;
    context->reason = static_cast<Reason>(reason);
    context->status = static_cast<std::uint32_t>(NativeStatus::Ok);
    return 0;
}

std::uint64_t LoopRunner::evaluate(Context* context, std::uint32_t inst, std::uint64_t a, std::uint64_t b) {
    bool failed = false;
    const auto value = lift::evaluate(context->program->ir.insts[inst].lifted, a, b, failed);
    context->status = static_cast<std::uint32_t>(failed ? NativeStatus::Fault : NativeStatus::Ok);
    return value;
}

LoopRunner::Result LoopRunner::run(const LoopProgram& loop, const Program& program, const std::uint64_t* constants,
                                   std::uint64_t room) {
    if (values_.size() < program.ir.insts.size()) values_.resize(program.ir.insts.size());
    block_ = program.ir.entries.front().block;
    auto& context = context_;
    context.C = context.K = 0;
    context.room = context.allowance = room;
    context.slots = slots_.data();
    context.flags = flags_.data();
    context.flag_bias = reinterpret_cast<std::intptr_t>(flags_.data()) -
                        static_cast<std::intptr_t>(reinterpret_cast<std::uintptr_t>(slots_.data()) >> 3);
    context.block = &block_;
    context.program = &program;
    context.region = loop.region.get();
    context.values = values_.data();
    context.run_constants = constants;
    context.status = 0;
    context.next_block = block_;
    context.native_depth = 1;
    context.reason = Reason::Exits;
    // The rest stay null: value_only admits no operation that calls them.
    context.functions = {};
    context.functions.leave = &LoopRunner::leave;
    context.functions.deoptimize = &LoopRunner::deoptimize;
    context.functions.evaluate = &LoopRunner::evaluate;
    context.sync_frames = [](Context*) {};
    program.enter(context, program.machine->address() + program.entry_code.front(), util::stack_bounds::chain_floor());
    return {context.C, context.next_block, context.reason == Reason::Budget};
}

} // namespace neura::nvm::tier3

#endif
