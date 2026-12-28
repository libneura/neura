#pragma once

#include "tier3.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <utility>
#include <vector>

namespace neura::nvm::tier3::detail {

// Liveness at the entry to each original image block, before it reads any
// input or charges a step. Only scalar payloads can be omitted: reference
// payloads are roots even when no later image instruction reads them.
//
// A poll and a scheduler step read the whole frame. A host request does not:
// only a run whose driver owns it from start to end has sparse frames
// (State::allow_sparse_frames), and there the service gets the request's
// arguments and a way to call back into the image, never the frames
// (docs/runtime/NVM.md, "Sparse frames").
class FrameLiveness {
public:
    FrameLiveness(const nvr::Image& image, std::uint32_t function) {
        if (function >= image.functions.size()) return;
        const auto& original = image.functions[function];
        const auto slots = original.frame_types.size();
        const auto words = (slots + 63) / 64;
        scalar_.reserve(slots);
        for (const auto type : original.frame_types) {
            scalar_.push_back(type < image.types.size() && scalar(image.types[type].kind));
        }

        std::vector<Flow> flow(original.blocks.size());
        std::vector<std::vector<std::size_t>> predecessors(flow.size());
        for (std::size_t block = 0; block < flow.size(); ++block) {
            const auto& source = original.blocks[block];
            auto& info = flow[block];
            info.reads.resize(words);
            const auto read = [&](const nvr::Value& value) {
                if (value.kind == nvr::ValueKind::Slot && value.index < slots) {
                    info.reads[value.index / 64] |= bit(value.index);
                }
            };
            for (const auto& input : source.inputs) read(input);
            for (const auto& exit : source.exits) {
                // Exit operands, including the RHS of assignments, read the
                // old frame before any assignment or result commits.
                std::vector<std::uint32_t> written;
                for (const auto& assignment : exit.assignments) {
                    read(assignment.value);
                    written.push_back(assignment.slot);
                }
                for (const auto& argument : exit.arguments) read(argument);

                const auto observe = [&] {
                    info.edges.push_back({nvr::absent, written, true});
                };
                const auto follow = [&](std::uint32_t target, std::uint32_t result = nvr::absent,
                                        std::size_t width = 1) {
                    if (target >= flow.size()) {
                        observe();
                        return;
                    }
                    Edge edge{target, written, false};
                    if (result < slots && width <= slots - result) {
                        for (std::size_t word = 0; word < width; ++word) {
                            edge.written.push_back(result + static_cast<std::uint32_t>(word));
                        }
                    }
                    info.edges.push_back(std::move(edge));
                    predecessors[target].push_back(block);
                };
                if (exit.poll) observe();
                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                    follow(exit.resume);
                    break;
                case nvr::ExitKind::Call:
                    if (observers_.empty()) observers_ = observing_functions(image);
                    if (exit.target >= image.functions.size()) {
                        observe();
                        break;
                    }
                    if (observers_[exit.target]) observe();
                    follow(exit.resume, exit.result_slot, image.functions[exit.target].more_results.size() + 1);
                    break;
                case nvr::ExitKind::State:
                    follow(exit.resume, exit.result_slot);
                    break;
                case nvr::ExitKind::Host:
                    // The run goes on at either block, with that block's word.
                    follow(exit.resume, exit.result_slot);
                    follow(exit.error_resume, exit.error_slot);
                    break;
                case nvr::ExitKind::Scheduler:
                    observe();
                    break;
                case nvr::ExitKind::Return:
                case nvr::ExitKind::Trap:
                case nvr::ExitKind::MessageTrap:
                    break;
                default:
                    observe();
                    break;
                }
            }
        }

        live_.assign(flow.size(), Bits(words));
        std::deque<std::size_t> work;
        std::vector<std::uint8_t> queued(flow.size(), 1);
        for (auto block = flow.size(); block > 0; --block) work.push_back(block - 1);
        const Bits all(words, ~std::uint64_t{0});
        while (!work.empty()) {
            const auto block = work.front();
            work.pop_front();
            queued[block] = 0;
            const auto& info = flow[block];
            auto needed = info.reads;
            for (const auto& edge : info.edges) {
                auto continuation = edge.observes ? all : live_[edge.target];
                for (const auto slot : edge.written) {
                    if (slot < slots) continuation[slot / 64] &= ~bit(slot);
                }
                for (std::size_t word = 0; word < words; ++word) needed[word] |= continuation[word];
            }
            if (needed == live_[block]) continue;
            live_[block] = std::move(needed);
            for (const auto predecessor : predecessors[block]) {
                if (queued[predecessor]) continue;
                queued[predecessor] = 1;
                work.push_back(predecessor);
            }
        }
    }

    bool dead_scalar(std::uint32_t block, std::uint32_t slot) const {
        return block < live_.size() && slot < scalar_.size() && scalar_[slot] &&
               (live_[block][slot / 64] & bit(slot)) == 0;
    }

    // Whether something can read this function's frame between a step through
    // `exit` and its resume block. An observer edge does not count the slots
    // the step assigns as needed, so `dead_scalar` does not answer this. A
    // state at a host request itself stays complete.
    bool observed(const nvr::Exit& exit) const {
        if (exit.poll) return true;
        if (exit.kind == nvr::ExitKind::State) return false;
        return exit.kind != nvr::ExitKind::Call || observed_in(exit.target);
    }

    // Whether a run in `callee`, called from this function, can show this frame.
    bool observed_in(std::uint32_t callee) const { return callee >= observers_.size() || observers_[callee] != 0; }

    // Whether scalar `slot` is written before it is read once an unobserved
    // step through `exit` is done: by the result, or after the resume block.
    bool dead_after(const nvr::Exit& exit, std::uint32_t slot) const {
        return slot < scalar_.size() && scalar_[slot] && (slot == exit.result_slot || dead_scalar(exit.resume, slot));
    }

private:
    using Bits = std::vector<std::uint64_t>;

    static std::uint64_t bit(std::uint32_t slot) {
        return std::uint64_t{1} << (slot % 64);
    }

    struct Edge {
        std::uint32_t target;
        std::vector<std::uint32_t> written;
        bool observes;
    };

    struct Flow {
        Bits reads;
        std::vector<Edge> edges;
    };

    static bool scalar(nvr::TypeKind kind) {
        switch (kind) {
        case nvr::TypeKind::Bool:
        case nvr::TypeKind::Unsigned:
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Float:
        case nvr::TypeKind::BFloat: return true;
        default: return false;
        }
    }

    // A poll or scheduler boundary in any transitive callee can expose the
    // suspended caller frame. The image's call exits include
    // every possible direct, closure and dispatch target.
    static std::vector<std::uint8_t> observing_functions(const nvr::Image& image) {
        std::vector<std::uint8_t> result(image.functions.size());
        std::vector<std::vector<std::size_t>> callers(image.functions.size());
        std::vector<std::size_t> work;
        const auto mark = [&](std::size_t function) {
            if (result[function]) return;
            result[function] = 1;
            work.push_back(function);
        };
        for (std::size_t function = 0; function < image.functions.size(); ++function) {
            for (const auto& block : image.functions[function].blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.poll || exit.kind == nvr::ExitKind::Scheduler) {
                        mark(function);
                    }
                    if (exit.kind != nvr::ExitKind::Call) continue;
                    if (exit.target < callers.size()) callers[exit.target].push_back(function);
                    else mark(function);
                }
            }
        }
        while (!work.empty()) {
            const auto function = work.back();
            work.pop_back();
            for (const auto caller : callers[function]) mark(caller);
        }
        return result;
    }

    std::vector<std::uint8_t> scalar_;
    std::vector<Bits> live_;
    // Filled when the function has a Call exit.
    std::vector<std::uint8_t> observers_;
};

inline bool precommit_deopt(const Inst& inst) {
    switch (inst.op) {
    case Op::Deopt:
    case Op::Guard:
    case Op::Budget:
    case Op::TextKernel:
    case Op::PureKernel:
    case Op::SwitchCheck:
    case Op::CheckNotNil:
    case Op::Lookup:
    case Op::CheckKind:
    case Op::CheckInit:
    case Op::CheckIndex:
    case Op::CheckGlobalInit: return true;
    // The native return stub uses its entry state only when the return
    // helper refuses before charging a step or popping the frame.
    case Op::Return: return true;
    case Op::Lift: return (inst.flags & Checked) != 0;
    case Op::StateCall: return (inst.flags & CheckReference) != 0;
    default: return false;
    }
}

// An op that writes the frame from its state, runs the reference operation of
// its exit and goes on after it (a WriteBack before a Call or Helper writes
// that op's state). The operation has its arguments apart from the frame, and
// a collection in it scans references only.
inline bool resumes_after_exit(const Inst& inst) {
    switch (inst.op) {
    case Op::AllocObject:
    case Op::Append:
    case Op::FastOp:
    case Op::Call:
    case Op::Helper: return true;
    default: return false;
    }
}

// A state shared with another commit or a possible observer still has its full
// payload. An op that resumes after an unobserved exit omits the scalars dead
// both at the state's block and after the exit.
// Deopt-only states (including inlined callee frames and their deopt-only
// callers) omit scalar slots proven overwritten before read on the reference
// continuation. The slot's initialized flag is as dead as its word: the
// write that ends the slot's old value sets it. It becomes Unchanged, so a
// loop carries no value for it. The frame's own flag is then 1 only where
// the reference's is; where the reference already wrote the slot it can
// still be 0. analyse_flags (tier2.cpp) shares no flag between such a slot
// and one whose flag is exact.
inline std::size_t prune_dead_frame_slots(const nvr::Image& image, Function& function) {
    if (!sparse_frames(function.variant) || function.entries.size() != 1 ||
        function.function >= image.functions.size()) {
        return 0;
    }
    enum class Use : std::uint8_t { None, Sparse, Full };
    std::vector<Use> uses(function.states.size(), Use::None);
    std::vector<std::vector<std::uint32_t>> children(function.states.size());
    std::vector<std::vector<const nvr::Exit*>> exits(function.states.size());
    std::map<std::uint32_t, FrameLiveness> liveness_cache;
    const auto liveness_of = [&](std::uint32_t fn) -> const FrameLiveness& {
        auto it = liveness_cache.find(fn);
        if (it == liveness_cache.end()) it = liveness_cache.emplace(fn, FrameLiveness(image, fn)).first;
        return it->second;
    };
    for (std::uint32_t i = 0; i < function.states.size(); ++i) {
        if (function.states[i].caller < children.size()) {
            children[function.states[i].caller].push_back(i);
        }
    }
    const auto mark_chain = [&](std::uint32_t s, Use kind) {
        while (s < uses.size()) {
            if (kind == Use::Full) {
                if (uses[s] == Use::Full) break;
                uses[s] = Use::Full;
            } else if (uses[s] == Use::None) {
                uses[s] = Use::Sparse;
            }
            s = function.states[s].caller;
        }
    };
    for (const auto& block : function.blocks) {
        for (std::size_t at = 0; at < block.insts.size(); ++at) {
            const auto& inst = function.insts[block.insts[at]];
            if (inst.state >= uses.size()) continue;
            if (inst.op == Op::WriteBack && at + 1 < block.insts.size()) {
                const auto& next = function.insts[block.insts[at + 1]];
                if (next.state == inst.state && resumes_after_exit(next)) continue;
            }
            const bool resumes = resumes_after_exit(inst) && function.states[inst.state].function < image.functions.size() &&
                                 !liveness_of(function.states[inst.state].function).observed(*function.exits[inst.aux]);
            if (resumes) exits[inst.state].push_back(function.exits[inst.aux]);
            mark_chain(inst.state, resumes || precommit_deopt(inst) ? Use::Sparse : Use::Full);
        }
    }

    if (std::none_of(uses.begin(), uses.end(), [](Use use) { return use == Use::Sparse; })) return 0;
    std::size_t pruned = 0;
    for (std::size_t i = 0; i < function.states.size(); ++i) {
        auto& frame = function.states[i];
        if (uses[i] != Use::Sparse || frame.function >= image.functions.size()) continue;
        const auto& live = liveness_of(frame.function);
        for (std::uint32_t slot = 0; slot < frame.slots.size(); ++slot) {
            auto& value = frame.slots[slot];
            if (value.kind == StateSlot::Kind::Unchanged || value.kind == StateSlot::Kind::Dead) continue;
            if (!live.dead_scalar(frame.block, slot)) continue;
            if (!std::ranges::all_of(exits[i], [&](const auto* exit) { return live.dead_after(*exit, slot); })) continue;
            // For a caller frame suspended at an inlined call, execution resumes
            // at each child's return_block (with its return_slot written on return),
            // NOT at frame.block's pre-call assignments. Require the slot to also
            // be dead at every child's return continuation. A callee that can
            // show the frame shows the slots the call's own step assigned.
            bool dead_at_returns = true;
            for (const auto child_id : children[i]) {
                const auto& child = function.states[child_id];
                if (live.observed_in(child.function)) {
                    dead_at_returns = false;
                    break;
                }
                const auto width = 1 + image.functions[child.function].more_results.size();
                const bool overwritten_by_return =
                    child.return_slot != none && slot >= child.return_slot && slot - child.return_slot < width;
                if (!overwritten_by_return && !live.dead_scalar(child.return_block, slot)) {
                    dead_at_returns = false;
                    break;
                }
            }
            if (!dead_at_returns) continue;
            value = {StateSlot::Kind::Dead, 0};
            frame.flags[slot] = {};
            ++pruned;
        }
    }
    return pruned;
}

} // namespace neura::nvm::tier3::detail
