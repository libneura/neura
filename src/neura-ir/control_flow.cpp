#include "control_flow.hpp"

#include <algorithm>
#include <cstddef>

namespace neura {
namespace {

bool true_literal(const IrNode& node) {
    return node.op == IrOp::Boolean && node.type.kind == TypeKind::Bool && node.text == "true";
}

} // namespace

bool breaks_out(const std::vector<IrNode>& region) {
    return std::ranges::any_of(region, [](const IrNode& node) {
        switch (node.op) {
        case IrOp::Break: return true;
        case IrOp::Block:
        case IrOp::TaskScope: return breaks_out(node.body);
        case IrOp::Branch: return breaks_out(node.body) || breaks_out(node.alternative);
        default: return false;
        }
    });
}

bool infinite_loop(const IrNode& loop) {
    return loop.op == IrOp::Loop && loop.operands.size() == 1 && true_literal(loop.operands.front()) &&
           !breaks_out(loop.body);
}

bool always_returns(const std::vector<IrNode>& region) {
    return std::ranges::any_of(region, [](const IrNode& node) {
        switch (node.op) {
        case IrOp::Return: return true;
        case IrOp::TrapMessage: return true;
        // A task scope's exits wait for its tasks and then leave as written.
        case IrOp::Block:
        case IrOp::TaskScope: return always_returns(node.body);
        case IrOp::Branch: return always_returns(node.body) && always_returns(node.alternative);
        case IrOp::Loop: return infinite_loop(node);
        default: return false;
        }
    });
}

bool never_completes(const IrNode& statement) {
    switch (statement.op) {
    case IrOp::Return:
    case IrOp::Break:
    case IrOp::Continue:
    case IrOp::TrapMessage:
        return true;
    case IrOp::Block:
    case IrOp::TaskScope:
        return std::ranges::any_of(statement.body, never_completes);
    case IrOp::Branch:
        return std::ranges::any_of(statement.body, never_completes) &&
               std::ranges::any_of(statement.alternative, never_completes);
    case IrOp::Loop:
        return infinite_loop(statement);
    default:
        return false;
    }
}

namespace {

// Visits every node of `region` with its depth (1 for the nodes of the region
// itself) until `stop` returns true, without recursion; returns that node.
template <typename Stop>
const IrNode* each_depth(const std::vector<IrNode>& region, Stop stop) {
    struct Pending {
        const std::vector<IrNode>* nodes;
        std::size_t index;
        std::size_t depth;
    };
    std::vector<Pending> pending{{&region, 0, 1}};
    while (!pending.empty()) {
        auto& top = pending.back();
        if (top.index == top.nodes->size()) {
            pending.pop_back();
            continue;
        }
        const auto& node = (*top.nodes)[top.index++];
        const auto depth = top.depth;
        if (stop(node, depth)) return &node;
        for (const auto* children : {&node.alternative, &node.body, &node.operands})
            if (!children->empty()) pending.push_back({children, 0, depth + 1});
    }
    return nullptr;
}

} // namespace

std::size_t height(const std::vector<IrNode>& region) {
    std::size_t result = 0;
    each_depth(region, [&](const IrNode&, std::size_t depth) {
        if (depth > result) result = depth;
        return false;
    });
    return result;
}

const IrNode* deeper_than(const std::vector<IrNode>& region, std::size_t limit) {
    return each_depth(region, [&](const IrNode&, std::size_t depth) { return depth > limit; });
}

std::vector<const IrNode*> all_deeper_than(const std::vector<IrNode>& region, std::size_t limit) {
    std::vector<const IrNode*> result;
    each_depth(region, [&](const IrNode& node, std::size_t depth) {
        if (depth > limit) result.push_back(&node);
        return false;
    });
    return result;
}

} // namespace neura
