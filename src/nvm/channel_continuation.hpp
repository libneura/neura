#pragma once

#include "lift/lowered_block.hpp"
#include "nvm/heap.hpp"
#include "nvm/parallel_frame_stack.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace neura::nvm {

// A short observed path between channel operations. A send or receive
// typically returns through several wrappers, performs some arithmetic
// in its caller, then enters another wrapper. Forward the values through
// those transient frames in scratch. Only the two surviving frames need
// materializing. The actual channel operations always use the scheduler.
class ChannelContinuation {
public:
    struct Entry {
        std::uint32_t caller, function, block, resume, result;
        bool operator==(const Entry&) const = default;

        static Entry from(const ParallelFrameStack& fs) {
            const auto& top = fs.current();
            return {fs.frames()[fs.depth() - 2].function, top.function, top.current_block,
                    top.caller_resume_block, top.return_slot};
        }
    };

    struct Step {
        const nvr::Exit* exit;
        const lift::LoweredBlock* lowered;
    };

    static constexpr unsigned max_steps = 48;
    unsigned steps = 0;
    unsigned extra_depth = 0;
    bool reads_heap = false;
    std::uint32_t take_type = nvr::absent;

    // Build from a contiguous interpreter sample. Never infer a value
    // from the sample, including the receiver, outcome or branch selector.
    bool build(const nvr::Image& image, const std::vector<std::uint64_t>& constants,
               Entry start, std::span<const Step> sample) {
        using Kind = nvr::ExitKind;
        using State = nvr::StateOp;
        struct Frame {
            std::uint32_t fn, block, resume, result;
            std::vector<unsigned> slots;
        };
        if (sample.empty() || sample.size() > max_steps) return false;
        // Zero denotes an unwritten virtual slot. Each first read
        // of an entry slot, constant or new result gets a fresh word.
        const auto size = [&](auto fn) { return image.functions[fn].frame_types.size(); };
        if (size(start.caller) + size(start.function) > max_slots) return false;
        std::vector<Frame> stack;
        stack.push_back({start.caller, 0, 0, 0, std::vector<unsigned>(size(start.caller))});
        stack.push_back({start.function, start.block, start.resume, start.result,
                         std::vector<unsigned>(size(start.function))});
        bool returned = false;
        unsigned next = 1;
        for (const auto& step : sample) {
            auto& f = stack.back();
            const auto& block = image.functions[f.fn].blocks[f.block];
            const auto& e = *step.exit;
            const auto* lb = step.lowered;
            const auto& graph = image.graphs[block.graph];
            if (next + block.inputs.size() + e.arguments.size() + e.assignments.size() + 16 >= words.size())
                return false;
            const auto out = next;
            bool valid = true;
            const auto read = [&](nvr::Value value) -> unsigned {
                if (value.kind == nvr::ValueKind::Constant) {
                    words[next] = constants[value.index];
                    return next++;
                }
                if (value.kind == nvr::ValueKind::Slot) {
                    auto& reg = f.slots[value.index];
                    if (!reg) {
                        // Only the two original frames can have live inputs.
                        if (stack.size() > 2 || (stack.size() == 2 && returned)) {
                            valid = false;
                            return 0;
                        }
                        const auto offset = stack.size() == 2 ? size(start.caller) : 0;
                        loads.push_back({static_cast<unsigned>(offset + value.index), next});
                        reg = next++;
                    }
                    return reg;
                }
                if (lb) {
                    for (unsigned i = 0; i < lb->outputs.size(); ++i) {
                        const auto& output = lb->outputs[i];
                        if (output.first_lane == value.index &&
                            output.lanes == nvr::lane_count(image.types[value.type])) return out + i;
                    }
                }
                valid = false;
                return 0;
            };
            if (lb) {
                if (lb->uses_float || lb->outputs.size() > 8 || block.inputs.size() > 4 ||
                    lb->code.size() > 60 || lb->input_widths.size() != block.inputs.size()) return false;
                if (lb->selection == lift::LoweredBlock::Selection::Dispatch &&
                    (lb->outputs.size() != 1 || block.inputs.size() != 2)) return false;
                next += static_cast<unsigned>(lb->outputs.size());
                Op op{lb, out, static_cast<unsigned>(&e - block.exits.data())};
                for (unsigned i = 0; i < block.inputs.size(); ++i) op.input[i] = read(block.inputs[i]);
                ops.push_back(op);
            } else if (!block.inputs.empty() || !graph.outputs.empty() || !graph.nodes.empty() ||
                       block.exits.size() != 1) return false;
            // Assignments and arguments all read the state before the exit.
            std::vector<unsigned> assigned, values;
            for (const auto& a : e.assignments) assigned.push_back(read(a.value));
            for (const auto& a : e.arguments) values.push_back(read(a));
            for (unsigned i = 0; i < assigned.size(); ++i) f.slots[e.assignments[i].slot] = assigned[i];
            if (!valid) return false;
            switch (e.kind) {
            case Kind::Continue:
                f.block = e.resume;
                break;
            case Kind::Call: {
                if (size(e.target) > max_slots || image.functions[e.target].max_steps) return false;
                values.resize(size(e.target));
                stack.push_back({e.target, 0, e.resume, e.result_slot, std::move(values)});
                extra_depth = std::max(extra_depth, static_cast<unsigned>(stack.size() - 2));
                break;
            }
            case Kind::Return: {
                if (stack.size() == 1) return false;
                if (stack.size() == 2) returned = true;
                auto& caller = stack[stack.size() - 2];
                caller.block = f.resume;
                if (f.result != nvr::absent)
                    for (unsigned i = 0; i < values.size(); ++i) caller.slots[f.result + i] = values[i];
                stack.pop_back();
                break;
            }
            case Kind::State: {
                if (e.result_slot == nvr::absent) return false;
                reads_heap = true;
                Op op{nullptr, next, e.immediate};
                if (e.operation == State::ReadGlobal && values.empty()) {
                    op.kind = Read::Global;
                } else if ((e.operation == State::ReadTag || e.operation == State::ReadField) &&
                           values.size() == 1) {
                    op.kind = e.operation == State::ReadTag ? Read::Tag : Read::Field;
                    op.input[0] = values[0];
                } else return false;
                ops.push_back(op);
                f.slots[e.result_slot] = next++;
                f.block = e.resume;
                break;
            }
            case Kind::Scheduler:
                if (e.scheduler != nvr::SchedulerOp::Take || take_type != nvr::absent) return false;
                take_type = image.functions[f.fn].frame_types[e.result_slot];
                take_word = f.slots[e.result_slot] = next++;
                f.block = e.resume;
                break;
            default:
                return false;
            }
        }
        if (!returned || stack.size() != 2 || stack.back().slots.size() > size(start.function)) return false;
        const auto& top = stack.back();
        target = {top.fn, top.block, top.resume, top.result, 0, static_cast<unsigned>(top.slots.size())};
        caller_block = stack.front().block;
        unsigned slot = 0;
        for (const auto& f : stack) {
            for (auto reg : f.slots) {
                if (reg) stores.push_back({slot, reg});
                ++slot;
            }
        }
        steps = static_cast<unsigned>(sample.size());
        return true;
    }

    // The caller serializes shared reads. Only charge after every guard
    // passes, immediately before the nonthrowing frame commit. If another
    // worker consumed the last credits the interpreter takes the exact trap.
    template<class Charge>
    bool run(ParallelFrameStack& fs, const Heap& heap, const std::vector<std::uint64_t>& globals,
             const std::vector<std::uint8_t>& initialized, std::uint64_t take, Charge charge) {
        auto& caller = fs.frames()[fs.depth() - 2];
        auto* slots = fs.current_slot_data() - caller.slot_count;
        auto* flags = fs.current_init_data() - caller.slot_count;
        for (auto [slot, reg] : loads) {
            if (!flags[slot]) return false;
            words[reg] = slots[slot];
        }
        words[take_word] = take;
        for (const auto& op : ops) {
            if (op.lb) {
                const auto& lb = *op.lb;
                if (lb.selection == lift::LoweredBlock::Selection::Dispatch) {
                    const auto tag = static_cast<std::uint32_t>(words[op.input[0]]);
                    const auto it = std::lower_bound(lb.dispatch.begin(), lb.dispatch.end(), tag,
                        [](const auto& item, auto key) { return item.first < key; });
                    if ((it != lb.dispatch.end() && it->first == tag ? it->second : lb.dispatch_default) != op.arg)
                        return false;
                    words[op.out] = words[op.input[1]];
                } else {
                    std::uint64_t args[4];
                    for (unsigned i = 0; i < lb.input_widths.size(); ++i) args[i] = words[op.input[i]];
                    if (lift::execute(lb, args, std::span(words).subspan(op.out), registers) != op.arg) return false;
                }
            } else if (op.kind == Read::Global) {
                if (op.arg >= initialized.size() || !initialized[op.arg]) return false;
                words[op.out] = globals[op.arg];
            } else {
                if (!words[op.input[0]]) return false;
                const auto ref = heap.find(words[op.input[0]]);
                if (!ref || heap.kind(ref) != EntryKind::Object) return false;
                if (op.kind == Read::Tag) words[op.out] = heap.type(ref);
                else {
                    if (op.arg >= heap.field_count(ref) || !heap.initialized(ref, op.arg)) return false;
                    words[op.out] = heap.field(ref, op.arg);
                }
            }
        }
        if (!charge(steps)) return false;
        caller.current_block = caller_block;
        target.base_slot = fs.current().base_slot;
        fs.current() = target;
        std::fill_n(flags + caller.slot_count, target.slot_count, 0);
        for (auto [slot, reg] : stores) {
            slots[slot] = words[reg];
            flags[slot] = 1;
        }
        return true;
    }

private:
    enum class Read { Global, Tag, Field };
    struct Op {
        const lift::LoweredBlock* lb;
        unsigned out, arg;
        unsigned input[4]{};
        Read kind = Read::Global;
    };
    static constexpr unsigned max_slots = 256;
    std::vector<Op> ops;
    std::vector<std::pair<unsigned, unsigned>> loads, stores;
    std::array<std::uint64_t, 256> words{};
    std::array<std::uint64_t, 64> registers{};
    ParallelFrameStack::Frame target;
    unsigned caller_block = 0, take_word = 0;
};

} // namespace neura::nvm
