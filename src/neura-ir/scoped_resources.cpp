#include "scoped_resources.hpp"

#include "escape_walk.hpp"
#include "purity.hpp"
#include "util/diagnostic.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace neura {
namespace {

bool is_token(const IrProgram& program, const IrNode& node) {
    return node.op == IrOp::Initialize && node.symbol < program.symbols.size() &&
           program.symbols[node.symbol].kind == SymbolKind::Local &&
           program.symbols[node.symbol].name.starts_with("$using") && node.operands.size() == 1 &&
           node.operands.front().op == IrOp::Load;
}

std::string how(Escape kind, const std::string& callee) {
    switch (kind) {
    case Escape::StoredOutside: return "stored outside it";
    case Escape::Returned: return "returned";
    case Escape::OuterBinding: return "stored in a binding of an outer block";
    case Escape::Field: return "stored in a field";
    case Escape::Element: return "stored in an element";
    case Escape::Global: return "stored in a global";
    case Escape::List: return "stored in a list";
    case Escape::Sent: return "sent on a channel";
    case Escape::CapturedRetained: return "captured by a function value that '" + callee + "' retains";
    case Escape::Retained: return "retained by '" + callee + "'";
    case Escape::FunctionValue: return "passed to a function value, which may retain it";
    case Escape::KeptByClosure: return "captured by a function value whose body keeps it";
    case Escape::Task:
        return "captured by a task that is not joined inside the block: put the 'scope' inside the 'using' block";
    case Escape::ReturnedToCallee: return "captured by a function value that returns it to '" + callee + "'";
    case Escape::Unlisted: return "given to an operation the check does not follow ('" + callee + "')";
    }
    return "used outside it";
}

class ScopeCheck {
public:
    ScopeCheck(const IrProgram& program, const PurityAnalysis& purity)
        : program_(program),
          purity_(purity),
          walker_(program, purity, [this](Escape kind, const Span& at, const std::string& callee) {
              throw Diagnostic(at, "'" + name_ + "' is closed at the end of its 'using' block and cannot be " +
                                       how(kind, callee))
                  .with_code("E0475")
                  .label(keyword_, "'" + name_ + "' is bound here, and closed when this block is left")
                  .help("use the resource inside the block, or keep what it produced instead of the resource");
          }) {}

    // Finds the `using` blocks of a statement list and of the statement
    // regions nested in it.
    void find(const std::vector<IrNode>& region) {
        for (std::size_t i = 0; i < region.size(); ++i) {
            const auto& node = region[i];
            if (is_token(program_, node)) analyze(region, i);
            if (node.op == IrOp::Block || node.op == IrOp::Branch || node.op == IrOp::Loop ||
                node.op == IrOp::TaskScope || node.op == IrOp::Cleanup) {
                find(node.body);
                find(node.alternative);
            }
        }
    }

private:
    const IrProgram& program_;
    const PurityAnalysis& purity_;
    EscapeWalker walker_;

    // The block's close is a call on the token, the last call that receives
    // the resource: like a call in the body, it may not keep it (RULINGS-14).
    // Every `close` the token's static type can reach counts, through the
    // walk's dispatch, and the summaries are default-deny.
    void closing(const IrNode& cleanup, SymbolId token, SymbolId binding) const {
        const std::function<void(const IrNode&)> scan = [&](const IrNode& node) {
            if ((node.op == IrOp::Call || node.op == IrOp::VirtualCall) && !node.operands.empty()) {
                const IrNode* receiver = &node.operands.front();
                const bool on_token = receiver->op == IrOp::Load && receiver->symbol == token;
                const bool close = node.symbol < program_.symbols.size() && program_.symbols[node.symbol].name == "close";
                // Fail closed (RULINGS-15): lowering always calls close on the
                // token, so a close call on any other receiver shape cannot be
                // followed and is refused. No source program reaches it.
                if (close && !on_token) may_keep(binding, "the close call's receiver could not be followed");
                if (on_token && walker_.keeps_receiver(node))
                    may_keep(binding, "'close' is the last call that receives the resource; like a call in the block, "
                                      "it may not store it or hand it to code that may keep it");
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) scan(child);
        };
        scan(cleanup);
    }

    [[noreturn]] void may_keep(SymbolId binding, const std::string& note) const {
        throw Diagnostic(keyword_, "'" + name_ + "' is closed at the end of its 'using' block, and its 'close' may keep it")
            .with_code("E0475")
            .label(program_.symbols[binding].span, "'close' runs on this resource when the block is left")
            .note(note)
            .help("make 'close' keep nothing of the resource");
    }

    // The block being checked: its binding's name and `using` keyword.
    std::string name_;
    Span keyword_;

    void analyze(const std::vector<IrNode>& region, std::size_t token_index) {
        const auto& token = region[token_index];
        const auto binding = token.operands.front().symbol;
        name_ = program_.symbols[binding].name;
        keyword_ = token.span;
        // The Cleanup after the token is the block's own close.
        auto first = token_index + 1;
        if (first < region.size() && region[first].op == IrOp::Cleanup) ++first;
        walker_.walk(region, first, {binding, token.symbol});
        if (token_index + 1 < region.size() && region[token_index + 1].op == IrOp::Cleanup)
            closing(region[token_index + 1], token.symbol, binding);
    }
};

bool uses_using(const std::vector<IrNode>& nodes, const IrProgram& program) {
    return std::ranges::any_of(nodes, [&](const IrNode& node) {
        return is_token(program, node) || uses_using(node.body, program) || uses_using(node.alternative, program);
    });
}

// The static types of the program's `using` bindings.
void resource_types(const std::vector<IrNode>& nodes, const IrProgram& program, std::set<SymbolId>& out) {
    for (const auto& node : nodes) {
        if (is_token(program, node)) {
            const auto& type = program.symbols[node.operands.front().symbol].type;
            if (type.kind == TypeKind::Object && type.symbol < program.symbols.size()) out.insert(type.symbol);
        }
        resource_types(node.body, program, out);
        resource_types(node.alternative, program, out);
    }
}

// Every class a `using` binding may hold: those assignable to a binding's
// type. The purity analysis leaves immutable values out, and takes a call
// that receives one as keeping it in an unknown way, so a call on an
// #Immutable resource would always be an escape; the analysis follows the
// values of these classes, and of the types that may hold them, instead.
std::set<SymbolId> resource_classes(const IrProgram& program) {
    std::set<SymbolId> types;
    for (const auto& body : program.bodies) resource_types(body.instructions, program, types);
    std::set<SymbolId> classes;
    if (types.empty()) return classes;
    const DispatchTargets dispatch(program);
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        if (program.symbols[id].kind != SymbolKind::Class) continue;
        for (const auto type : types)
            if (dispatch.derives(id, type)) classes.insert(id);
    }
    return classes;
}

} // namespace

void check_scoped_resources(const IrProgram& program, const std::function<bool(SymbolId)>& opaque) {
    if (std::ranges::none_of(program.bodies, [&](const IrBody& body) { return uses_using(body.instructions, program); }))
        return;
    const PurityAnalysis purity(program, opaque, resource_classes(program));
    ScopeCheck check(program, purity);
    for (const auto& body : program.bodies) check.find(body.instructions);
}

} // namespace neura
