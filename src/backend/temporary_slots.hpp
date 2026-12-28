#pragma once

#include "nvr/image.hpp"

#include <bitset>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace neura::backend::detail {

// The host can see the whole frame, even temporaries with no more reads.
// Give dead scalar temporaries a definite value on the way out of a loop
// so the machine need not carry their last values around every iteration.
// This is an ordinary parallel assignment, visible to every execution tier.
template <class Flow, class Set, class Zero>
void clear_loop_temporaries(nvr::Function& fn, const std::vector<Flow>& flow, const std::vector<Set>& members,
                            Zero zero) {
    // Peel from both ends. A remaining outgoing edge means a cycle
    // is reachable, a remaining incoming edge means one reaches us.
    // Their intersection can include paths between cycles, which is
    // harmless: only liveness below decides whether we may reset a word.
    std::vector<std::size_t> incoming(flow.size()), outgoing(flow.size());
    std::vector<bool> visible(flow.size());
    std::deque<std::uint32_t> work;
    for (std::uint32_t b = 0; b < flow.size(); ++b) {
        incoming[b] = flow[b].predecessors.size();
        for (const auto& edge : flow[b].edges) outgoing[b] += edge.target != nvr::absent;
        for (const auto& exit : fn.blocks[b].exits) {
            if (exit.poll || exit.kind == nvr::ExitKind::Host || exit.kind == nvr::ExitKind::Call) visible[b] = true;
        }
        if (outgoing[b] == 0) work.push_back(b);
    }
    while (!work.empty()) {
        const auto b = work.front();
        work.pop_front();
        for (const auto p : flow[b].predecessors) {
            if (visible[b]) visible[p] = true;
            if (--outgoing[p] == 0) work.push_back(p);
        }
    }
    for (std::uint32_t b = 0; b < flow.size(); ++b) {
        if (incoming[b] == 0) work.push_back(b);
    }
    while (!work.empty()) {
        const auto b = work.front();
        work.pop_front();
        for (const auto& edge : flow[b].edges) {
            if (edge.target != nvr::absent && --incoming[edge.target] == 0) work.push_back(edge.target);
        }
    }
    Set modified;
    for (std::size_t b = 0; b < flow.size(); ++b) {
        if (!incoming[b] || !outgoing[b]) continue;
        for (const auto& edge : flow[b].edges) {
            if (edge.target != nvr::absent && outgoing[edge.target]) modified |= edge.writes;
        }
    }
    if (modified.none()) return;

    // Only on branches into an acyclic tail that can show the frame.
    // Bound the extra image space even for a loop with many breaks.
    unsigned left = 32;
    for (std::size_t b = 0; b < flow.size(); ++b) {
        if (!incoming[b] || !outgoing[b]) continue;
        for (auto& exit : fn.blocks[b].exits) {
            if (exit.kind != nvr::ExitKind::Continue || outgoing[exit.resume] || !visible[exit.resume]) continue;
            Set assigned;
            for (const auto& assignment : exit.assignments) assigned.set(assignment.slot);
            for (std::uint32_t word = 0; word < fn.frame_types.size(); ++word) {
                // 'assigned' uses new numbers. The other sets use the
                // original numbers of every temporary sharing this word.
                if (assigned.test(word) || (members[word] & modified).none() ||
                    (members[word] & flow[exit.resume].live).any()) continue;
                const auto type = fn.frame_types[word];
                exit.assignments.push_back({word, {nvr::ValueKind::Constant, type, zero(type)}});
                if (--left == 0) return;
            }
        }
    }
}

// A temporary slot holds a value across one or more graph edges. After
// conversion, share a word between temporaries of the same scalar type
// whose lifetimes do not overlap. References remain roots even after
// their last read. Parameters and named variables keep their own slots.
// The caller excludes debug builds and functions with record placements.
template <class Zero>
void share_temporary_slots(const nvr::Image& image, nvr::Function& fn, std::vector<std::string>& names, Zero zero) {
    // Bound both the live sets and the cost of coloring a large function.
    constexpr std::size_t max_slots = 256;
    using Set = std::bitset<max_slots>;
    const auto count = fn.frame_types.size();
    if (count > max_slots || count < 2 || names.size() != count || fn.blocks.empty() || fn.blocks.size() > 4096) return;
    Set fixed;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (i < fn.parameter_count || !names[i].empty()) fixed.set(i);
        switch (image.types[fn.frame_types[i]].kind) {
        case nvr::TypeKind::Bool:
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Unsigned:
        case nvr::TypeKind::Float:
        case nvr::TypeKind::BFloat: break;
        default: fixed.set(i); break;
        }
    }
    if (count - fixed.count() < 2) return;

    struct Edge {
        std::uint32_t target;
        Set writes;
    };
    struct Flow {
        Set reads, live;
        std::vector<Edge> edges;
        std::vector<std::uint32_t> predecessors;
    };
    std::vector<Flow> flow(fn.blocks.size());
    bool regions = false;
    std::size_t exits = 0;
    for (std::uint32_t b = 0; b < flow.size(); ++b) {
        auto& here = flow[b];
        const auto& block = fn.blocks[b];
        const auto read = [&](const nvr::Value& value) {
            if (value.kind == nvr::ValueKind::Slot) here.reads.set(value.index);
        };
        for (const auto& input : block.inputs) read(input);
        for (const auto& exit : block.exits) {
            if (++exits > 8192) return;
            // Assignments and arguments read the old frame before any
            // writes. The destinations of one exit must remain distinct,
            // including destinations with no later use.
            Set written;
            for (const auto& assignment : exit.assignments) {
                read(assignment.value);
                written.set(assignment.slot);
            }
            for (const auto& argument : exit.arguments) read(argument);
            const auto follow = [&](std::uint32_t target, std::uint32_t result) {
                auto writes = written;
                if (result != nvr::absent) writes.set(result);
                here.edges.push_back({target, writes});
                if (target != nvr::absent) flow[target].predecessors.push_back(b);
            };
            switch (exit.kind) {
            case nvr::ExitKind::Continue:
                follow(exit.resume, nvr::absent);
                break;
            case nvr::ExitKind::State:
                // Append runs have extra requirements on index and bound slots.
                if (exit.operation == nvr::StateOp::AppendRun) return;
                regions |= exit.operation == nvr::StateOp::EnterRegion;
                follow(exit.resume, exit.result_slot);
                break;
            case nvr::ExitKind::Call: {
                // Multiple return words occupy consecutive slots.
                const auto extra = image.functions[exit.target].more_results.size();
                if (extra && exit.result_slot != nvr::absent) {
                    for (std::size_t i = 0; i <= extra; ++i) {
                        fixed.set(exit.result_slot + i);
                        written.set(exit.result_slot + i);
                    }
                }
                follow(exit.resume, exit.result_slot);
                break;
            }
            case nvr::ExitKind::Host:
                if (exit.result_slot != nvr::absent) fixed.set(exit.result_slot);
                if (exit.error_slot != nvr::absent) fixed.set(exit.error_slot);
                follow(exit.resume, exit.result_slot);
                follow(exit.error_resume, exit.error_slot);
                break;
            case nvr::ExitKind::Return:
            case nvr::ExitKind::Trap:
            case nvr::ExitKind::MessageTrap:
                follow(nvr::absent, nvr::absent);
                break;
            default: return;  // Keep task continuations intact.
            }
        }
    }
    if (regions) {
        // The loader tracks the region token and all copies by slot.
        for (std::size_t i = 0; i < count; ++i) {
            const auto& type = image.types[fn.frame_types[i]];
            if (type.kind == nvr::TypeKind::Unsigned && type.width == 64) fixed.set(i);
        }
    }

    // Backwards liveness at block entry. A write kills the previous
    // contents on just that edge, including the two outcomes of a host call.
    const auto after = [&](const Edge& edge) { return edge.target == nvr::absent ? Set{} : flow[edge.target].live; };
    std::deque<std::uint32_t> work;
    std::vector<bool> queued(flow.size(), true);
    for (auto i = static_cast<std::uint32_t>(flow.size()); i > 0; --i) work.push_back(i - 1);
    while (!work.empty()) {
        const auto b = work.front();
        work.pop_front();
        queued[b] = false;
        auto& here = flow[b];
        auto needed = here.reads;
        for (const auto& edge : here.edges) needed |= after(edge) & ~edge.writes;
        if (needed == here.live) continue;
        here.live = needed;
        for (const auto p : here.predecessors) {
            if (!queued[p]) work.push_back(p);
            queued[p] = true;
        }
    }
    // Preserve an uninitialized read if there is a path to it from entry.
    fixed |= flow.front().live;
    if (count - fixed.count() < 2) return;
    std::vector<Set> conflicts(count);
    for (const auto& here : flow) {
        for (const auto& edge : here.edges) {
            const auto together = after(edge) | edge.writes;
            for (std::size_t i = 0; i < count; ++i)
                if (together.test(i)) conflicts[i] |= together;
        }
    }

    // Assign words in source order. An empty member set reserves a word
    // exclusively for a fixed slot. Original parameter numbers never move.
    std::vector<Set> members(count);
    std::vector<std::uint32_t> index(count), types;
    std::vector<std::string> labels;
    for (std::size_t i = 0; i < count; ++i) {
        const auto type = fn.frame_types[i];
        auto word = types.size();
        if (!fixed.test(i)) {
            for (std::size_t j = 0; j < types.size(); ++j) {
                if (types[j] == type && members[j].any() && (members[j] & conflicts[i]).none()) {
                    word = j;
                    break;
                }
            }
            members[word].set(i);
        }
        index[i] = static_cast<std::uint32_t>(word);
        if (word == types.size()) {
            types.push_back(type);
            labels.push_back(std::move(names[i]));
        }
    }
    names = std::move(labels);
    if (types.size() == count) {
        clear_loop_temporaries(fn, flow, members, zero);
        return;
    }
    fn.frame_types = std::move(types);
    const auto remap = [&](nvr::Value& v) {
        if (v.kind == nvr::ValueKind::Slot) v.index = index[v.index];
    };
    for (auto& block : fn.blocks) {
        for (auto& input : block.inputs) remap(input);
        for (auto& exit : block.exits) {
            for (auto& assignment : exit.assignments) {
                assignment.slot = index[assignment.slot];
                remap(assignment.value);
            }
            for (auto& argument : exit.arguments) remap(argument);
            if (exit.result_slot != nvr::absent) exit.result_slot = index[exit.result_slot];
            if (exit.error_slot != nvr::absent) exit.error_slot = index[exit.error_slot];
        }
    }
    clear_loop_temporaries(fn, flow, members, zero);
}

} // namespace neura::backend::detail
