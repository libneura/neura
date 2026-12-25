#include "reachable.hpp"

#include "neura-ir/dispatch.hpp"
#include "neura-ir/module_dispatch.hpp"

#include <map>

namespace neura::optimization {

namespace {

class Reachable {
public:
    explicit Reachable(const IrProgram& program) : program_(program), dispatch_(program), modules_(program) {
        for (const auto& body : program.bodies) bodies_[body.owner].push_back(&body);
    }

    std::set<SymbolId> run(const std::vector<SymbolId>& entries) {
        for (const auto entry : entries) add(entry);
        for (const auto& body : program_.bodies) {
            if (!valid(body.owner)) continue;
            const auto kind = program_.symbols[body.owner].kind;
            if (kind != SymbolKind::Function && kind != SymbolKind::Class) add(body.owner);
        }
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            // A host callback is emitted once its module is reached.
            if (program_.symbols[id].host_binding && program_.symbols[id].has_body) add(id);
        }
        for (const auto& constant : program_.static_constants) visit(constant.value);
        while (!pending_.empty()) {
            const auto owner = pending_.back();
            pending_.pop_back();
            const auto found = bodies_.find(owner);
            if (found == bodies_.end()) continue;
            for (const auto* body : found->second)
                for (const auto& node : body->instructions) visit(node);
        }
        std::set<SymbolId> result;
        for (const auto& [owner, bodies] : bodies_)
            if (reached_.contains(owner)) result.insert(owner);
        return result;
    }

private:
    const IrProgram& program_;
    DispatchTargets dispatch_;
    ModuleDispatch modules_;
    std::map<SymbolId, std::vector<const IrBody*>> bodies_;
    std::set<SymbolId> reached_;
    std::vector<SymbolId> pending_;

    bool valid(SymbolId id) const { return id < program_.symbols.size(); }

    void add(SymbolId id) {
        if (valid(id) && reached_.insert(id).second) pending_.push_back(id);
    }

    // A class with its bases: what runs without being named when one of its
    // objects is made, called as a function value, or destroyed.
    void add_class(SymbolId cls) {
        for (; valid(cls) && program_.symbols[cls].kind == SymbolKind::Class && !reached_.contains(cls);
             cls = program_.symbols[cls].base) {
            add(cls);
            for (const auto* name : {"deinit", "$invoke"})
                for (const auto id : dispatch_.declared(cls, name)) add(id);
            for (const auto id : dispatch_.declared(cls, "init"))
                if (program_.symbols[id].parameters.empty()) add(id);
        }
    }

    void add_type(const IrType& type) {
        if (type.kind == TypeKind::Object) add_class(type.symbol);
        for (const auto& argument : type.arguments) add_type(argument);
    }

    void visit(const IrNode& node) {
        add_type(node.type);
        if (valid(node.symbol)) {
            const auto& item = program_.symbols[node.symbol];
            if (item.kind == SymbolKind::Class) add_class(node.symbol);
            if (item.kind == SymbolKind::Function) {
                add(node.symbol);
                add_class(item.owner);
            }
        }
        if (node.op == IrOp::VirtualCall) {
            for (const auto id : dispatch_.of(node)) add(id);
            add(modules_.target(node));
        }
        if ((node.op == IrOp::ValueEquals || node.op == IrOp::ValueHash || node.op == IrOp::ValueText) &&
            !node.operands.empty()) {
            bool deferred = false;
            for (const auto id : dispatch_.value_members(node.operands.front().type, node.op, deferred)) add(id);
        }
        for (const auto& child : node.operands) visit(child);
        for (const auto& child : node.body) visit(child);
        for (const auto& child : node.alternative) visit(child);
    }
};

} // namespace

std::set<SymbolId> reachable_bodies(const IrProgram& program, const std::vector<SymbolId>& entries) {
    return Reachable(program).run(entries);
}

} // namespace neura::optimization
