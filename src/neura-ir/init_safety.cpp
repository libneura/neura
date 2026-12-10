#include "init_safety.hpp"
#include "dispatch.hpp"

#include "tags.hpp"
#include "util/diagnostic.hpp"

#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace neura {
namespace {

// An operation that lets code a subclass can supply reach `instance`, with
// the calls that lead to it from the constructor, innermost last.
struct Violation {
    Span at;
    std::string what;
    std::vector<std::pair<Span, std::string>> chain;
    // The overridable method of a class that the operation runs, which
    // declaring `const` makes safe, or no_symbol.
    SymbolId method = no_symbol;
};

// The parameters of a function that hold what may be `instance`: slot 0 is
// the receiver, slot i + 1 the i-th parameter.
using Slots = std::vector<bool>;

class InitSafety {
public:
    InitSafety(const IrProgram& program, const std::function<bool(SymbolId)>& opaque)
        : program_(program), opaque_(opaque) {
        for (std::size_t i = 0; i < program.bodies.size(); ++i) bodies_.emplace(program.bodies[i].owner, i);
    }

    // The constructor `id` as the check's root, reading only its first
    // `length` instructions.
    std::optional<Violation> constructor(SymbolId id, const Slots& slots, std::size_t length) {
        const auto body = bodies_.find(id);
        if (body == bodies_.end()) return std::nullopt;
        const auto& instructions = program_.bodies[body->second].instructions;
        if (length >= instructions.size()) return function(id, slots);
        Frame frame;
        frame.receiver = !slots.empty() && slots[0];
        const auto& parameters = symbol(id).parameters;
        for (std::size_t i = 0; i < parameters.size(); ++i)
            if (i + 1 < slots.size() && slots[i + 1]) frame.held.insert(parameters[i]);
        return walk(std::span<const IrNode>(instructions.data(), length), frame);
    }

    std::optional<Violation> function(SymbolId id, const Slots& slots) {
        const auto key = std::make_pair(id, slots);
        if (const auto found = memo_.find(key); found != memo_.end()) return found->second;
        // A call cycle adds no operation of its own: assume it safe while
        // its body is being read.
        memo_.emplace(key, std::nullopt);
        std::optional<Violation> result;
        if (const auto body = bodies_.find(id); body != bodies_.end()) {
            Frame frame;
            frame.receiver = !slots.empty() && slots[0];
            const auto& parameters = symbol(id).parameters;
            for (std::size_t i = 0; i < parameters.size(); ++i)
                if (i + 1 < slots.size() && slots[i + 1]) frame.held.insert(parameters[i]);
            result = walk(program_.bodies[body->second].instructions, frame);
        }
        memo_[key] = result;
        return result;
    }

private:
    struct Frame {
        bool receiver = false;
        // The locals and parameters that may hold `instance`.
        std::set<SymbolId> held;
        bool grew = false;
    };

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }

    std::string name(SymbolId id) const {
        if (id >= program_.symbols.size()) return "a function";
        const auto& item = symbol(id);
        auto owner = item.owner;
        // A static member is named by its class, not by the class's static scope.
        if (owner < program_.symbols.size() && is_static_scope(symbol(owner))) owner = symbol(owner).owner;
        for (const auto* prefix : {"$get_", "$set_"})
            if (item.name.starts_with(prefix) && owner < program_.symbols.size())
                return std::string(prefix[1] == 'g' ? "the getter" : "the setter") + " of '" + symbol(owner).name +
                       "." + item.name.substr(5) + "'";
        if (owner < program_.symbols.size() &&
            (symbol(owner).kind == SymbolKind::Class || symbol(owner).kind == SymbolKind::Interface ||
             symbol(owner).kind == SymbolKind::Module))
            return "'" + symbol(owner).name + "." + item.name + "'";
        return "'" + item.name + "'";
    }

    // A member that a subclass, an implementation or a derived module can
    // replace: one that is not `const` in a type that is not `const`. A static
    // member is final: a call to it names its class, so no subclass replaces it.
    // So is a private member (dispatch.hpp): a call that names it runs it, and
    // a subclass's function of the same name is another member.
    bool overridable(SymbolId id) const {
        if (id >= program_.symbols.size()) return true;
        if (private_member(program_, id)) return false;
        const auto& item = symbol(id);
        const auto owner = item.owner;
        if (owner >= program_.symbols.size()) return false;
        if (is_static_scope(symbol(owner))) return false;
        const auto kind = symbol(owner).kind;
        if (kind != SymbolKind::Class && kind != SymbolKind::Interface && kind != SymbolKind::Module) return false;
        if (kind == SymbolKind::Interface) return true;
        return !has_tag(item, TagId::Final) && !has_tag(symbol(owner), TagId::Final);
    }

    // Runs the walk until the set of holding locals stops growing, so that
    // an alias made late in a loop is seen at its top.
    std::optional<Violation> walk(std::span<const IrNode> body, Frame& frame) {
        for (;;) {
            frame.grew = false;
            if (auto found = statements(body, frame)) return found;
            if (!frame.grew) return std::nullopt;
        }
    }

    std::optional<Violation> statements(std::span<const IrNode> region, Frame& frame) {
        for (const auto& node : region) {
            bool held = false;
            if (auto found = expression(node, frame, held)) return found;
        }
        return std::nullopt;
    }

    void hold(SymbolId id, Frame& frame) {
        if (id != no_symbol && frame.held.insert(id).second) frame.grew = true;
    }

    bool local(SymbolId id) const {
        if (id >= program_.symbols.size()) return false;
        const auto kind = symbol(id).kind;
        return kind == SymbolKind::Local || kind == SymbolKind::Parameter;
    }

    static Violation at(const IrNode& node, std::string what) { return {node.span, std::move(what), {}, no_symbol}; }

    // A call that is given what may be `instance` in `slots`.
    std::optional<Violation> callee(const IrNode& node, SymbolId target, const Slots& slots, bool receiver) {
        if (node.op == IrOp::ExternalCall || (target < program_.symbols.size() && symbol(target).host_binding))
            return at(node, "gives 'instance' to the host binding " + name(target) +
                                ", whose effects say nothing about it");
        if (overridable(target)) {
            auto found = at(node, receiver ? "calls " + name(target) + ", which a subclass can override, on 'instance'"
                                           : "gives 'instance' to " + name(target) + ", which a subclass can override");
            if (target < program_.symbols.size() && symbol(target).owner < program_.symbols.size() &&
                symbol(symbol(target).owner).kind == SymbolKind::Class && !symbol(target).name.starts_with('$'))
                found.method = target;
            return found;
        }
        if (target >= program_.symbols.size() || opaque_(target))
            return at(node, "gives 'instance' to " + name(target) +
                                ", whose body is in an imported .nir artifact and not available to the check");
        if (!bodies_.contains(target))
            return at(node, "gives 'instance' to " + name(target) + ", whose body is not known");
        if (auto inner = function(target, slots)) {
            Violation outer = at(node, "gives 'instance' to " + name(target));
            outer.method = inner->method;
            outer.chain.emplace_back(inner->at, inner->what);
            for (auto& step : inner->chain) outer.chain.push_back(std::move(step));
            return outer;
        }
        return std::nullopt;
    }

    std::optional<Violation> call(const IrNode& node, Frame& frame, std::size_t first_slot) {
        Slots slots(std::max<std::size_t>(node.operands.size() + first_slot, 1), false);
        bool any = false;
        for (std::size_t i = 0; i < node.operands.size(); ++i) {
            bool held = false;
            if (auto found = expression(node.operands[i], frame, held)) return found;
            slots[i + first_slot] = held;
            any = any || held;
        }
        if (!any) return std::nullopt;
        return callee(node, node.symbol, slots, first_slot == 0 && slots[0]);
    }

    std::optional<Violation> operands(const IrNode& node, Frame& frame, bool& held) {
        for (const auto& operand : node.operands) {
            bool inner = false;
            if (auto found = expression(operand, frame, inner)) return found;
            held = held || inner;
        }
        return std::nullopt;
    }

    // Reads `node`; `held` is set when its value may be `instance`.
    std::optional<Violation> expression(const IrNode& node, Frame& frame, bool& held) {
        held = false;
        switch (node.op) {
        case IrOp::Receiver:
            held = frame.receiver;
            return std::nullopt;
        case IrOp::Load:
            if (auto found = operands(node, frame, held)) return found;
            held = frame.held.contains(node.symbol);
            return std::nullopt;
        case IrOp::Initialize: {
            if (auto found = operands(node, frame, held)) return found;
            if (held) hold(node.symbol, frame);
            held = false;
            return std::nullopt;
        }
        case IrOp::Store: {
            if (node.operands.size() < 2) break;
            const auto& destination = node.operands[0];
            bool ignored = false;
            for (const auto& part : destination.operands)
                if (auto found = expression(part, frame, ignored)) return found;
            bool value = false;
            if (auto found = expression(node.operands[1], frame, value)) return found;
            if (!value) return std::nullopt;
            if ((destination.op == IrOp::Load || destination.op == IrOp::Reference) && local(destination.symbol)) {
                hold(destination.symbol, frame);
                return std::nullopt;
            }
            return at(node, "stores 'instance' where it outlives the call");
        }
        case IrOp::Return: {
            if (auto found = operands(node, frame, held)) return found;
            if (held) return at(node, "returns 'instance'");
            return std::nullopt;
        }
        case IrOp::VirtualCall:
            return call(node, frame, 0);
        case IrOp::Call:
        case IrOp::ExternalCall:
            return call(node, frame, 1);
        case IrOp::Allocate: {
            const bool closure = node.symbol < program_.symbols.size() &&
                                 symbol(node.symbol).owner < program_.symbols.size() &&
                                 symbol(symbol(node.symbol).owner).name.starts_with("$closure");
            if (closure) {
                bool captured = false;
                if (auto found = operands(node, frame, captured)) return found;
                if (captured) return at(node, "captures 'instance' in a closure");
                return std::nullopt;
            }
            return call(node, frame, 1);
        }
        case IrOp::MakeClosure: {
            bool captured = false;
            if (auto found = operands(node, frame, captured)) return found;
            if (captured) return at(node, "captures 'instance' in a closure");
            return std::nullopt;
        }
        case IrOp::CallClosure: {
            bool given = false;
            if (auto found = operands(node, frame, given)) return found;
            if (given) return at(node, "gives 'instance' to a function value, whose body is not known");
            return std::nullopt;
        }
        case IrOp::BaseInitialize: {
            // The base's constructor is checked with its own class; R2
            // keeps `instance` out of its arguments.
            bool ignored = false;
            for (std::size_t i = 1; i < node.operands.size(); ++i)
                if (auto found = expression(node.operands[i], frame, ignored)) return found;
            return std::nullopt;
        }
        // The value passes through.
        case IrOp::ClassCast:
        case IrOp::Discard:
            return operands(node, frame, held);
        // These read what they are given and run no code of the class.
        case IrOp::Field:
        case IrOp::ClassIs:
        case IrOp::Binary:
        case IrOp::Unary:
        case IrOp::TypeOf:
        case IrOp::Nil: {
            if (auto found = operands(node, frame, held)) return found;
            held = false;
            return std::nullopt;
        }
        case IrOp::Block:
            if (auto found = operands(node, frame, held)) return found;
            held = false;
            return statements(node.body, frame);
        case IrOp::Branch:
        case IrOp::Loop:
        case IrOp::ShortCircuit:
        case IrOp::ScopedValue:
        case IrOp::SelectValue: {
            if (auto found = operands(node, frame, held)) return found;
            held = false;
            for (const auto* region : {&node.body, &node.alternative}) {
                for (std::size_t i = 0; i < region->size(); ++i) {
                    bool value = false;
                    if (auto found = expression((*region)[i], frame, value)) return found;
                    if (i + 1 == region->size() && (*region)[i].type.kind != TypeKind::Void) held = held || value;
                }
            }
            return std::nullopt;
        }
        default:
            break;
        }
        // Default-deny: any other operation given what may be `instance`.
        bool given = false;
        if (auto found = operands(node, frame, given)) return found;
        for (const auto* region : {&node.body, &node.alternative})
            if (auto found = statements(*region, frame)) return found;
        if (given) {
            switch (node.op) {
            case IrOp::Spawn: return at(node, "starts a task with 'instance'");
            case IrOp::Append:
            case IrOp::Collection:
            case IrOp::Tuple:
            case IrOp::EnumConstruct:
            case IrOp::AnyPack: return at(node, "stores 'instance' in a value that can outlive the call");
            case IrOp::ValueEquals:
            case IrOp::ValueHash:
            case IrOp::ValueText:
                return at(node, "runs 'equals', 'hash_code' or 'to_string' on 'instance', which a subclass can "
                                "override");
            case IrOp::ConformanceCall: return at(node, "calls an interface member on 'instance'");
            default: return at(node, "uses 'instance' in an operation the check does not follow");
            }
        }
        return std::nullopt;
    }

    const IrProgram& program_;
    const std::function<bool(SymbolId)>& opaque_;
    std::map<SymbolId, std::size_t> bodies_;
    std::map<std::pair<SymbolId, Slots>, std::optional<Violation>> memo_;
};

} // namespace

void check_init_safety(const IrProgram& program, std::size_t first_body,
                       const std::function<bool(SymbolId)>& subclassable,
                       const std::function<bool(SymbolId)>& opaque,
                       const std::function<std::size_t(SymbolId)>& own_length) {
    std::optional<InitSafety> safety;
    for (std::size_t i = first_body; i < program.bodies.size(); ++i) {
        const auto id = program.bodies[i].owner;
        if (id >= program.symbols.size()) continue;
        const auto& function = program.symbols[id];
        if (function.kind != SymbolKind::Function || function.name != "init") continue;
        const auto cls = function.owner;
        if (cls >= program.symbols.size() || program.symbols[cls].kind != SymbolKind::Class || !subclassable(cls))
            continue;
        if (!safety) safety.emplace(program, opaque);
        Slots slots(function.parameters.size() + 1, false);
        slots[0] = true;
        const auto found = safety->constructor(id, slots, own_length(id));
        if (!found) continue;
        const auto& name = program.symbols[cls].name;
        auto error = Diagnostic(found->at, "the constructor of '" + name + "', which can be subclassed, " +
                                               found->what)
            .with_code("E0594")
            .label(found->chain.empty() ? "here, while a subclass's fields are still unassigned"
                                        : "'instance' leaves the constructor here");
        for (const auto& [span, what] : found->chain) error.label(span, "this " + what);
        error.note("a subclass's own fields are assigned only after its base's constructor returns, so code it "
                   "supplies would read them unassigned");
        if (found->method != no_symbol) {
            const auto& method = program.symbols[found->method];
            error.help("make '" + program.symbols[method.owner].name + "." + method.name +
                       "' private or declare it 'const', declare '" + name +
                       "' 'const', or pass 'instance' after construction");
        } else {
            error.help("declare '" + name + "' 'const' so that it has no subclasses, or pass 'instance' to this code "
                       "after construction, from the caller");
        }
        throw error;
    }
}

} // namespace neura
