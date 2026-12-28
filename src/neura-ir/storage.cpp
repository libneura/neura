#include "storage.hpp"

#include "aggregate.hpp"
#include "containment.hpp"

#include "pointer_safety.hpp"

#include "reference_storage.hpp"
#include "host_binding.hpp"
#include "kernel_signature.hpp"
#include "scheduler_ops.hpp"
#include "util/source_map.hpp"
#include "value_record.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <tuple>

namespace neura {

namespace {

constexpr std::size_t no_slot = static_cast<std::size_t>(-1);

// True for a declaration inside a generic class or function, including the
// generic declaration itself. Specialization keeps these, unreachable, and
// gives each instance its own symbols with no generics.
bool in_template(const IrProgram& program, SymbolId id) {
    for (auto scope = id; scope != no_symbol && scope < program.symbols.size(); scope = program.symbols[scope].owner) {
        const auto& item = program.symbols[scope];
        if (!item.generics.empty() || item.kind == SymbolKind::TypeParameter) return true;
        if (is_static_scope(item)) return false;
    }
    return false;
}

bool valid(const IrProgram& program, SymbolId id) { return id != no_symbol && id < program.symbols.size(); }

// Closures and primitive references are classes that lowering synthesizes:
// their constructors store captures and values into fields, which the
// operation that builds them already reports.
bool synthetic_class(const IrProgram& program, SymbolId id) {
    return valid(program, id) && program.symbols[id].kind == SymbolKind::Class &&
           (program.symbols[id].name.starts_with("$closure") || program.symbols[id].name == "$reference");
}

bool synthetic_body(const IrProgram& program, SymbolId owner) {
    if (!valid(program, owner)) return true;
    const auto& item = program.symbols[owner];
    return item.kind == SymbolKind::Function && item.name != "$invoke" && synthetic_class(program, item.owner);
}

bool closure_allocation(const IrProgram& program, const IrNode& node) {
    if (node.op != IrOp::Allocate) return false;
    const auto cls = valid(program, node.symbol) ? program.symbols[node.symbol].owner : node.type.symbol;
    return valid(program, cls) && program.symbols[cls].kind == SymbolKind::Class &&
           program.symbols[cls].name.starts_with("$closure");
}

bool static_field(const IrProgram& program, SymbolId id) {
    if (!valid(program, id)) return false;
    const auto& item = program.symbols[id];
    return item.kind == SymbolKind::Field && valid(program, item.owner) && is_static_scope(program.symbols[item.owner]);
}

// Whether a type is, or contains, an array, and whether it is, or contains, a
// primitive reference (&T). A tuple holds its elements and an enum its
// payloads; a class, list or function value holds a reference to its object.
// For a primitive reference an array also holds its elements.
//
// Enums that hold one another by value form strongly connected groups, and
// every enum of a group holds an array (a primitive reference) exactly when
// one of them does, or when one of them holds an enum outside the group that
// does. Each answer is computed for each group as a whole, so it does not
// depend on which enum is asked about first.
class TypeFacts {
public:
    explicit TypeFacts(const IrProgram& program) : program_(program) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            if (program.symbols[id].kind == SymbolKind::Variant) variants_[program.symbols[id].owner].push_back(id);
        }
        for (const auto& [id, variants] : variants_) {
            if (!valid(program_, id) || program_.symbols[id].kind != SymbolKind::Enum) continue;
            auto& node = nodes_[id];
            for (const auto variant : variants) {
                for (const auto& payload : program_.symbols[variant].payload_types) scan(payload, node);
            }
        }
        for (const auto& entry : nodes_) {
            if (!order_.contains(entry.first)) connect(entry.first);
        }
    }

    bool holds_array(const IrType& type) const {
        switch (type.kind) {
        case TypeKind::Array: return true;
        case TypeKind::Table: return holds_array(type.arguments.back());
        case TypeKind::Tuple:
            return std::ranges::any_of(type.arguments, [&](const IrType& item) { return holds_array(item); });
        case TypeKind::Enum: {
            // An unspecialized instance names its arguments, not its payloads.
            if (std::ranges::any_of(type.arguments, [&](const IrType& item) { return holds_array(item); })) return true;
            return enum_holds_array(type.symbol);
        }
        case TypeKind::Record:
            return any_component(type, [&](const IrType& item) { return holds_array(item); });
        default: return false;
        }
    }

    // Whether a component of a record satisfies `test`. A record on the way
    // to itself (only through `T?` or a tuple, which E0448 refuses later)
    // adds nothing more. The answer depends on the type arguments only
    // through `test`, so a record is on the way to itself when its
    // declaration is, with the same answers for its arguments: a record that
    // holds itself with growing arguments, as `R<T>` holding `R<(T, T)>?`,
    // stops there, and the specializer refuses it (E0808).
    bool any_component(const IrType& type, const std::function<bool(const IrType&)>& test) const {
        auto key = std::to_string(type.symbol) + ":";
        for (const auto& argument : type.arguments) key += test(argument) ? '1' : '0';
        if (std::ranges::find(records_, key) != records_.end()) return false;
        records_.push_back(key);
        const auto components = record_component_types(program_, type);
        const bool found = std::ranges::any_of(components, test);
        records_.pop_back();
        return found;
    }

    bool holds_reference(const IrType& type) const {
        if (is_primitive_reference(type)) return true;
        switch (type.kind) {
        case TypeKind::Table: return holds_reference(type.arguments.back());
        case TypeKind::Array:
        case TypeKind::Tuple:
            return std::ranges::any_of(type.arguments, [&](const IrType& item) { return holds_reference(item); });
        case TypeKind::Enum: {
            // An unspecialized instance names its arguments, not its payloads.
            if (std::ranges::any_of(type.arguments, [&](const IrType& item) { return holds_reference(item); }))
                return true;
            const auto found = reference_memo_.find(type.symbol);
            return found != reference_memo_.end() && found->second;
        }
        case TypeKind::Record:
            return any_component(type, [&](const IrType& item) { return holds_reference(item); });
        default: return false;
        }
    }

    // What the analysis follows: a type that holds an array or a primitive
    // reference.
    bool tracked(const IrType& type) const { return holds_array(type) || holds_reference(type); }

    // True when payload `payload` of `variant` is stored in a heap box: its
    // type holds its own enum by value (containment.hpp, recursive_payloads).
    bool boxed(SymbolId variant, std::size_t payload) const {
        if (!boxed_) boxed_ = recursive_payloads(program_);
        return boxed_->contains(RecursivePayload{variant, payload});
    }

private:
    // An enum's own facts: whether a payload is or holds an array outside
    // any enum, and the enums its payloads hold by value.
    struct Node {
        bool array = false;
        bool reference = false;
        std::vector<SymbolId> holds;
    };

    // Records what a payload type adds to its enum's node, as holds_array
    // and holds_reference would see it: an array (and its elements), a
    // primitive reference, the elements of a tuple, and an enum with its type
    // arguments.
    void scan(const IrType& type, Node& node) const {
        if (is_primitive_reference(type)) {
            node.reference = true;
            return;
        }
        switch (type.kind) {
        case TypeKind::Array:
            // An array is one; its elements may hold a primitive reference.
            node.array = true;
            for (const auto& item : type.arguments) scan(item, node);
            break;
        case TypeKind::Table:
            scan(type.arguments.back(), node);
            break;
        case TypeKind::Tuple:
            for (const auto& item : type.arguments) scan(item, node);
            break;
        case TypeKind::Enum:
            for (const auto& item : type.arguments) scan(item, node);
            if (valid(program_, type.symbol)) node.holds.push_back(type.symbol);
            break;
        case TypeKind::Record: {
            // A record is its components, held inline in the payload. What
            // they add depends on the type arguments only through what each
            // argument adds, so that is the record's key on the way to
            // itself, as in any_component.
            auto key = "scan " + std::to_string(type.symbol) + ":";
            for (const auto& argument : type.arguments) {
                Node part;
                scan(argument, part);
                std::ranges::sort(part.holds);
                part.holds.erase(std::ranges::unique(part.holds).begin(), part.holds.end());
                key += std::string(part.array ? "a" : "") + (part.reference ? "r" : "") + "{";
                for (const auto held : part.holds) key += std::to_string(held) + ",";
                key += "}";
            }
            if (std::ranges::find(records_, key) != records_.end()) break;
            records_.push_back(key);
            for (const auto& item : record_component_types(program_, type)) scan(item, node);
            records_.pop_back();
            break;
        }
        default: break;
        }
    }

    // Tarjan's algorithm. A group is complete when its root is reached, and
    // every group it holds is complete by then, so its answer is final.
    void connect(SymbolId id) {
        order_[id] = low_[id] = next_++;
        stack_.push_back(id);
        on_stack_.insert(id);
        for (const auto target : nodes_[id].holds) {
            if (!nodes_.contains(target)) continue;
            if (!order_.contains(target)) {
                connect(target);
                low_[id] = std::min(low_[id], low_[target]);
            } else if (on_stack_.contains(target)) {
                low_[id] = std::min(low_[id], order_[target]);
            }
        }
        if (low_[id] != order_[id]) return;
        std::vector<SymbolId> group;
        while (true) {
            const auto member = stack_.back();
            stack_.pop_back();
            on_stack_.erase(member);
            group.push_back(member);
            if (member == id) break;
        }
        const std::set<SymbolId> members(group.begin(), group.end());
        bool result = false;
        bool reference = false;
        for (const auto member : group) {
            const auto& node = nodes_[member];
            result = result || node.array;
            reference = reference || node.reference;
            for (const auto target : node.holds) {
                if (members.contains(target)) continue;
                result = result || enum_holds_array(target);
                if (const auto found = reference_memo_.find(target); found != reference_memo_.end())
                    reference = reference || found->second;
            }
        }
        for (const auto member : group) {
            memo_[member] = result;
            reference_memo_[member] = reference;
        }
    }

    bool enum_holds_array(SymbolId id) const {
        const auto found = memo_.find(id);
        return found != memo_.end() && found->second;
    }

    const IrProgram& program_;
    std::map<SymbolId, std::vector<SymbolId>> variants_;
    std::map<SymbolId, Node> nodes_;
    std::map<SymbolId, std::size_t> order_;
    std::map<SymbolId, std::size_t> low_;
    std::vector<SymbolId> stack_;
    std::set<SymbolId> on_stack_;
    std::size_t next_ = 0;
    std::map<SymbolId, bool> memo_;
    std::map<SymbolId, bool> reference_memo_;
    mutable std::optional<std::set<RecursivePayload>> boxed_;
    // The records being walked, against a record that reaches itself.
    mutable std::vector<std::string> records_;
};

// -- Origins -----------------------------------------------------------------

struct Origin {
    enum class Kind : std::uint8_t {
        Owned,     // an array that `scope` owns
        Parameter, // reached through the parameter `symbol`, which is `slot`
        Global,
        Field,
        Static, // storage a callee's summary knows only to be static
        Local,  // a primitive reference to frame storage `symbol`
        Unknown,
    };
    Kind kind = Kind::Unknown;
    SymbolId symbol = no_symbol;
    std::size_t slot = no_slot;
    StorageOwner scope;
    Span span;

    bool operator<(const Origin& other) const {
        const auto left = std::tie(kind, symbol, slot, span.line, span.column, span.offset);
        const auto right = std::tie(other.kind, other.symbol, other.slot, other.span.line, other.span.column,
                                    other.span.offset);
        if (left != right) return left < right;
        return scope < other.scope;
    }
    bool operator==(const Origin& other) const { return !(*this < other) && !(other < *this); }
};

using OriginSet = std::set<Origin>;

struct ReturnFact {
    Span span;
    OriginSet origins;
};

struct BodyFacts {
    std::vector<ArrayCreation> creations;
    std::vector<StorageEscape> escapes;
    std::vector<ReturnFact> returns;
    std::set<const IrNode*> retained_arrays;
};

bool opens_scope(IrOp op, Region region) {
    switch (op) {
    case IrOp::Block: return region == Region::Body;
    case IrOp::Branch:
    case IrOp::TaskScope: return region == Region::Body || region == Region::Alternative;
    case IrOp::Loop: return true;
    default: return false;
    }
}

class Analyzer {
public:
    Analyzer(const IrProgram& program, const PurityAnalysis& purity, const TypeFacts& facts, const IrBody& body)
        : program_(program), purity_(purity), facts_(facts), body_(body) {
        root_.function = body.owner;
        root_.arm = Region::Function;
    }

    BodyFacts run() {
        traverse_all(Phase::Declare);
        do {
            changed_ = false;
            traverse_all(Phase::Flow);
        } while (changed_);
        traverse_all(Phase::Emit);
        return std::move(out_);
    }

private:
    enum class Phase { Declare, Flow, Emit };

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool known(SymbolId id) const { return valid(program_, id); }

    void traverse_all(Phase phase) {
        std::vector<OwnerStep> path;
        next_scope_ = 0;
        for (std::size_t i = 0; i < body_.instructions.size(); ++i) {
            path.push_back({Region::Function, i});
            traverse(body_.instructions[i], path, root_, phase);
            path.pop_back();
        }
    }

    void traverse(const IrNode& node, std::vector<OwnerStep>& path, const StorageOwner& scope, Phase phase) {
        visit(node, scope, phase);
        const std::pair<Region, const std::vector<IrNode>*> regions[] = {
            {Region::Operands, &node.operands}, {Region::Body, &node.body}, {Region::Alternative, &node.alternative}};
        for (const auto& [region, children] : regions) {
            // Every phase meets the same scopes in the same order, so the first one keeps them for the others.
            const StorageOwner* inner = &scope;
            if (!children->empty() && opens_scope(node.op, region)) {
                if (phase == Phase::Declare)
                    scopes_.push_back({body_.owner, scope.path.then(std::span(path).subspan(scope.path.size())), region,
                                       node.op == IrOp::Loop});
                inner = &scopes_[next_scope_++];
            }
            for (std::size_t i = 0; i < children->size(); ++i) {
                path.push_back({region, i});
                traverse((*children)[i], path, *inner, phase);
                path.pop_back();
            }
        }
    }

    // -- The operand of a call that a slot names ------------------------------

    const IrNode* slot_operand(const IrNode& call, std::size_t slot) const {
        std::size_t index = slot;
        if (call.op != IrOp::VirtualCall && call.op != IrOp::BaseInitialize) {
            if (slot == 0) return nullptr;
            index = slot - 1;
        }
        return index < call.operands.size() ? &call.operands[index] : nullptr;
    }

    std::size_t parameter_slot(SymbolId parameter) const {
        const auto owner = symbol(parameter).owner;
        if (!known(owner)) return no_slot;
        const auto& list = symbol(owner).parameters;
        const auto found = std::ranges::find(list, parameter);
        return found == list.end() ? no_slot : static_cast<std::size_t>(found - list.begin()) + 1;
    }

    // -- Origins ----------------------------------------------------------------

    static Origin make(Origin::Kind kind, SymbolId id = no_symbol, std::size_t slot = no_slot) {
        Origin origin;
        origin.kind = kind;
        origin.symbol = id;
        origin.slot = slot;
        return origin;
    }

    static OriginSet unknown() { return {make(Origin::Kind::Unknown)}; }

    Origin owned(const IrNode& node, const StorageOwner& scope) const {
        auto origin = make(Origin::Kind::Owned);
        origin.scope = scope;
        origin.span = node.span;
        return origin;
    }

    template <class T>
    void add_to(std::set<T>& destination, const std::set<T>& source) {
        const auto before = destination.size();
        destination.insert(source.begin(), source.end());
        changed_ = changed_ || before != destination.size();
    }

    // The slot of the object that a field operand reads, when it is a slot.
    std::size_t owner_slot(const IrNode& field) const {
        if (field.operands.empty()) return no_slot;
        const auto& receiver = field.operands.front();
        if (receiver.op == IrOp::Receiver) return 0;
        if (receiver.op == IrOp::Load && known(receiver.symbol) && symbol(receiver.symbol).kind == SymbolKind::Parameter) {
            return parameter_slot(receiver.symbol);
        }
        return no_slot;
    }

    Origin field_origin(const IrNode& field) const {
        if (static_field(program_, field.symbol)) return make(Origin::Kind::Global, field.symbol);
        if (is_primitive_reference(field.type) && known(field.symbol) && symbol(field.symbol).name.starts_with("$capture"))
            return make(Origin::Kind::Local, field.symbol);
        return make(Origin::Kind::Field, field.symbol, owner_slot(field));
    }

    OriginSet origins(const IrNode& node, const StorageOwner& scope) const {
        OriginSet out;
        switch (node.op) {
        case IrOp::Collection:
        case IrOp::RepeatCollection:
            if (node.type.kind == TypeKind::Array) {
                out.insert(owned(node, scope));
            }
            break;
        case IrOp::Load:
            if (!known(node.symbol)) break;
            if (symbol(node.symbol).kind == SymbolKind::Parameter) {
                if (facts_.tracked(node.type)) out.insert(make(Origin::Kind::Parameter, node.symbol, parameter_slot(node.symbol)));
                const auto found = table_.find(node.symbol);
                if (found != table_.end()) out.insert(found->second.begin(), found->second.end());
            } else if (symbol(node.symbol).kind == SymbolKind::Local) {
                const auto found = table_.find(node.symbol);
                if (found != table_.end()) out = found->second;
            } else if (symbol(node.symbol).kind == SymbolKind::Global && facts_.tracked(node.type)) {
                out.insert(make(Origin::Kind::Global, node.symbol));
            }
            break;
        case IrOp::Field:
            if (facts_.tracked(node.type)) out.insert(field_origin(node));
            // A captured value that holds a primitive reference, as a
            // captured reference itself, may borrow the creator's frame.
            if (!is_primitive_reference(node.type) && facts_.holds_reference(node.type) && known(node.symbol) &&
                symbol(node.symbol).name.starts_with("$capture"))
                out.insert(make(Origin::Kind::Local, node.symbol));
            break;
        case IrOp::Index:
            if (!node.operands.empty() && node.operands.front().type.kind == TypeKind::Array) {
                for (const auto& array : origins(node.operands.front(), scope)) {
                    const auto children = elements_.find(array);
                    if (children == elements_.end()) out.insert(array);
                    else out.insert(children->second.begin(), children->second.end());
                }
            }
            break;
        case IrOp::Project:
        case IrOp::EnumProject:
        case IrOp::Convert:
        case IrOp::ClassCast:
        case IrOp::AnyPack:
        case IrOp::AnyUnpack:
            if (!node.operands.empty()) out = origins(node.operands.front(), scope);
            break;
        case IrOp::Allocate:
            // A record's construction holds what its components hold.
            if (node.type.kind != TypeKind::Record) break;
            [[fallthrough]];
        case IrOp::Tuple:
        case IrOp::EnumConstruct:
            for (const auto& child : node.operands) {
                const auto part = origins(child, scope);
                out.insert(part.begin(), part.end());
            }
            break;
        case IrOp::ScopedValue:
            if (!node.body.empty()) out = origins(node.body.back(), scope);
            break;
        case IrOp::SelectValue:
            for (const auto* arm : {&node.body, &node.alternative}) {
                if (arm->empty()) continue;
                const auto part = origins(arm->back(), scope);
                out.insert(part.begin(), part.end());
            }
            break;
        case IrOp::ReferencePlace: {
            if (!known(node.symbol) && node.operands.size() == 1 && is_primitive_reference(node.type)) {
                // A borrow of an element or a component (Types.md,
                // Exclusivity) is a box that this frame allocates, whatever
                // holds the place: it borrows the frame, under the name of
                // the local or parameter that holds the place when one does.
                const auto* root = &node.operands.front();
                while (root->op == IrOp::ScopedValue && !root->body.empty()) root = &root->body.back();
                const bool view = root->op == IrOp::Index || root->op == IrOp::Project ||
                                  (root->op == IrOp::Field && root->operands.size() == 1 &&
                                   root->operands.front().type.kind == TypeKind::Record);
                if (view) {
                    while ((root->op == IrOp::Project || root->op == IrOp::Index ||
                            (root->op == IrOp::Field && root->operands.size() == 1 &&
                             root->operands.front().type.kind == TypeKind::Record)) &&
                           !root->operands.empty()) {
                        root = &root->operands.front();
                        while (root->op == IrOp::ScopedValue && !root->body.empty()) root = &root->body.back();
                    }
                    auto origin = root->op == IrOp::Load && known(root->symbol) && local_or_parameter(root->symbol)
                        ? make(Origin::Kind::Local, root->symbol,
                               symbol(root->symbol).kind == SymbolKind::Parameter ? parameter_slot(root->symbol) : no_slot)
                        : make(Origin::Kind::Local);
                    origin.span = node.span;
                    out.insert(origin);
                    break;
                }
            }
            if (!known(node.symbol)) {
                out = unknown();
                break;
            }
            const auto kind = symbol(node.symbol).kind;
            if (kind == SymbolKind::Local || kind == SymbolKind::Parameter) {
                out.insert(make(Origin::Kind::Local, node.symbol, kind == SymbolKind::Parameter ? parameter_slot(node.symbol) : no_slot));
            } else if (kind == SymbolKind::Global || static_field(program_, node.symbol)) {
                out.insert(make(Origin::Kind::Global, node.symbol));
            } else if (kind == SymbolKind::Field && !node.operands.empty() && node.operands.front().op == IrOp::Field) {
                out.insert(field_origin(node.operands.front()));
            } else {
                out = unknown();
            }
            break;
        }
        case IrOp::Call:
        case IrOp::VirtualCall:
        case IrOp::ExternalCall:
            out = call_origins(node, scope);
            break;
        case IrOp::CallClosure:
        case IrOp::SchedulerCall:
            if (facts_.holds_array(node.type)) out.insert(owned(node, scope));
            else if (node.op == IrOp::CallClosure && facts_.holds_reference(node.type))
                out.insert(make(Origin::Kind::Static));
            break;
        default: break;
        }
        if (!facts_.tracked(node.type)) return {};
        return out;
    }

    OriginSet call_origins(const IrNode& call, const StorageOwner& scope) const {
        if (!facts_.tracked(call.type)) return {};
        std::vector<SymbolId> targets;
        if (call.op == IrOp::VirtualCall) {
            targets = purity_.targets(call);
        } else {
            targets.push_back(call.symbol);
        }
        if (targets.empty()) {
            // All legal implementations of an array-returning Neura
            // signature return an owned result, including function values.
            if (facts_.holds_array(call.type)) return {owned(call, scope)};
            if (facts_.holds_reference(call.type) && call.op == IrOp::VirtualCall)
                return {make(Origin::Kind::Static)};
            return unknown();
        }
        OriginSet out;
        for (const auto target : targets) {
            const auto* summary = known(target) ? purity_.summary(target) : nullptr;
            if (facts_.holds_reference(call.type) && !facts_.holds_array(call.type) &&
                call.op != IrOp::ExternalCall && known(target) && symbol(target).has_body) {
                // The callee is checked independently. Its returned borrow,
                // or the borrows its result holds, must have a global or
                // retained object owner.
                out.insert(make(Origin::Kind::Static, target));
                continue;
            }
            if (!summary) {
                if (facts_.holds_array(call.type) && call.op != IrOp::ExternalCall && known(target) &&
                    symbol(target).has_body) out.insert(owned(call, scope));
                else out.insert(make(Origin::Kind::Unknown));
                continue;
            }
            switch (summary->ownership) {
            case PurityAnalysis::Ownership::Fresh: {
                out.insert(owned(call, scope));
                break;
            }
            case PurityAnalysis::Ownership::Borrowed: {
                const auto* argument = slot_operand(call, summary->borrowed_slot);
                if (!argument) return unknown();
                const auto part = origins(*argument, scope);
                out.insert(part.begin(), part.end());
                break;
            }
            case PurityAnalysis::Ownership::Static: out.insert(make(Origin::Kind::Static)); break;
            case PurityAnalysis::Ownership::Unknown:
                if (facts_.holds_array(call.type) && call.op != IrOp::ExternalCall && symbol(target).has_body)
                    out.insert(owned(call, scope));
                else out.insert(make(Origin::Kind::Unknown));
                break;
            }
        }
        return out;
    }

    OriginSet owned_graph(OriginSet roots) const {
        OriginSet result;
        std::vector<Origin> pending(roots.begin(), roots.end());
        while (!pending.empty()) {
            const auto origin = std::move(pending.back());
            pending.pop_back();
            if (!result.insert(origin).second) continue;
            if (const auto found = elements_.find(origin); found != elements_.end())
                pending.insert(pending.end(), found->second.begin(), found->second.end());
        }
        return result;
    }

    const StorageOwner& binding_scope(SymbolId binding) const {
        const auto declared = declared_.find(binding);
        return declared == declared_.end() ? root_ : declared->second;
    }

    using Closures = std::set<const IrNode*>;

    Closures closures(const IrNode& value) const {
        if (value.op == IrOp::MakeClosure || closure_allocation(program_, value)) return {&value};
        if (value.op == IrOp::Load) {
            const auto found = closures_.find(value.symbol);
            return found == closures_.end() ? Closures{} : found->second;
        }
        Closures result;
        const auto add = [&](const IrNode& part) {
            const auto found = closures(part);
            result.insert(found.begin(), found.end());
        };
        // A record's construction is its components, as a tuple's is.
        if (value.op == IrOp::Allocate && value.type.kind == TypeKind::Record) {
            for (const auto& part : value.operands) add(part);
            return result;
        }
        switch (value.op) {
        case IrOp::Collection:
        case IrOp::Tuple:
        case IrOp::EnumConstruct:
        case IrOp::Convert:
        case IrOp::ClassCast:
        case IrOp::Project:
        case IrOp::Index:
        case IrOp::EnumProject:
            for (const auto& part : value.operands) add(part);
            break;
        case IrOp::ScopedValue:
        case IrOp::SelectValue:
            if (!value.body.empty()) add(value.body.back());
            if (!value.alternative.empty()) add(value.alternative.back());
            break;
        default: break;
        }
        return result;
    }

    void escape_closures(const IrNode& value) {
        add_to(escaping_, closures(value));
    }

    void bind(SymbolId binding, const IrNode& value, const StorageOwner& scope) {
        if (facts_.tracked(value.type)) add_to(table_[binding], origins(value, scope));
        for (const auto* closure : closures(value)) {
            if (binding_scope(binding).encloses(closure_scopes_.at(closure))) {
                add_to(escaping_, Closures{closure});
            }
        }
        add_to(closures_[binding], closures(value));
    }

    bool scoped_virtual(const IrNode& call) const {
        return call.op == IrOp::VirtualCall && known(call.symbol) && symbol(call.symbol).name == "$invoke";
    }

    // A Neura function-value call borrows its receiver while dispatching.
    // All body-bearing implementations are checked at the storage boundary.
    bool may_retain(const IrNode& call, std::size_t index, bool closure) const {
        if (call.op == IrOp::CallClosure || scoped_virtual(call)) return closure && index != 0;
        if (call.op == IrOp::ExternalCall && known(call.symbol) && kernel_bound(symbol(call.symbol))) return false;
        const auto targets = call.op == IrOp::VirtualCall ? purity_.targets(call) : std::vector{call.symbol};
        const bool has_receiver = call.op == IrOp::VirtualCall || call.op == IrOp::BaseInitialize;
        const std::size_t slot = index + (has_receiver ? 0 : 1);
        if (targets.empty()) return closure && index != 0;
        return std::ranges::any_of(targets, [&](SymbolId id) {
            const auto* summary = known(id) ? purity_.summary(id) : nullptr;
            if (!known(id)) return false; // allocation using the implicit constructor
            if (!summary || slot >= summary->retention.size()) return !symbol(id).has_body;
            // A closure is kept only when the callee keeps the closure object
            // itself: a call of it may keep or return what it captured
            // (purity.hpp, keeps_object), which is not the closure.
            if (closure && summary->retention[slot] != PurityAnalysis::Retention::NotRetained)
                return purity_.keeps_object(id, slot);
            switch (summary->retention[slot]) {
            case PurityAnalysis::Retention::Elsewhere: return true;
            case PurityAnalysis::Retention::Unknown: return closure || !symbol(id).has_body;
            case PurityAnalysis::Retention::ByResult: return closure;
            case PurityAnalysis::Retention::NotRetained: return false;
            }
            return true;
        });
    }

    // Whether a call may keep, or return, an object reached from argument
    // `index`: for a closure, what it captured. A frame closure that another
    // closure captured escapes when that is kept, though the outer closure
    // itself may not be.
    bool captures_kept(const IrNode& call, std::size_t index) const {
        if (call.op == IrOp::CallClosure || scoped_virtual(call)) return index != 0;
        if (call.op == IrOp::ExternalCall && known(call.symbol) && kernel_bound(symbol(call.symbol))) return false;
        const auto targets = call.op == IrOp::VirtualCall ? purity_.targets(call) : std::vector{call.symbol};
        const bool has_receiver = call.op == IrOp::VirtualCall || call.op == IrOp::BaseInitialize;
        const std::size_t slot = index + (has_receiver ? 0 : 1);
        if (targets.empty()) return index != 0;
        return std::ranges::any_of(targets, [&](SymbolId id) {
            if (!known(id)) return false; // allocation using the implicit constructor
            const auto* summary = purity_.summary(id);
            if (!summary || slot >= summary->retention.size()) return !symbol(id).has_body;
            return summary->retention[slot] != PurityAnalysis::Retention::NotRetained;
        });
    }

    void flow(const IrNode& node, const StorageOwner& scope) {
        const bool closure = node.op == IrOp::MakeClosure || closure_allocation(program_, node);
        if (closure) {
            if (escaping_.contains(&node) || explicitly_owned_closure(node)) {
                for (const auto& value : node.operands) escape_closures(value);
            }
            return;
        }
        switch (node.op) {
        case IrOp::Initialize:
            if (node.operands.empty()) break;
            if (local_or_parameter(node.symbol)) bind(node.symbol, node.operands.front(), scope);
            else escape_closures(node.operands.front());
            break;
        case IrOp::Store: {
            const auto& to = node.operands.front();
            const auto& from = node.operands.back();
            if (to.op == IrOp::Load && local_or_parameter(to.symbol)) {
                if (!is_primitive_reference(to.type)) bind(to.symbol, from, scope);
            } else {
                escape_closures(from);
                if (to.op == IrOp::Index && to.operands.front().type.kind == TypeKind::Array &&
                    facts_.tracked(from.type)) {
                    for (const auto& array : origins(to.operands.front(), scope))
                        add_to(elements_[array], origins(from, scope));
                }
            }
            break;
        }
        case IrOp::Collection:
        case IrOp::RepeatCollection:
            for (const auto& value : node.operands) {
                escape_closures(value);
                if (node.type.kind == TypeKind::Array && facts_.tracked(value.type))
                    add_to(elements_[owned(node, scope)], origins(value, scope));
            }
            break;
        case IrOp::Return:
        case IrOp::Append:
        case IrOp::SchedulerCall:
            for (const auto& value : node.operands) escape_closures(value);
            break;
        case IrOp::Allocate:
        case IrOp::BaseInitialize:
        case IrOp::Call:
        case IrOp::VirtualCall:
        case IrOp::CallClosure:
        case IrOp::ExternalCall:
            for (std::size_t i = 0; i < node.operands.size(); ++i) {
                if (may_retain(node, i, true)) {
                    escape_closures(node.operands[i]);
                } else if (captures_kept(node, i)) {
                    for (const auto* closure : closures(node.operands[i]))
                        for (const auto& captured : closure->operands) escape_closures(captured);
                }
            }
            break;
        default: break;
        }
    }

    // -- Visiting a node ----------------------------------------------------------

    bool local_or_parameter(SymbolId id) const {
        return known(id) && (symbol(id).kind == SymbolKind::Local || symbol(id).kind == SymbolKind::Parameter);
    }

    void visit(const IrNode& node, const StorageOwner& scope, Phase phase) {
        switch (phase) {
        case Phase::Declare:
            if ((node.op == IrOp::Collection || node.op == IrOp::RepeatCollection) && node.type.kind == TypeKind::Array)
                array_sites_.emplace(owned(node, scope), &node);
            if (node.op == IrOp::Initialize && local_or_parameter(node.symbol)) declared_.emplace(node.symbol, scope);
            if (node.op == IrOp::MakeClosure || closure_allocation(program_, node)) closure_scopes_.emplace(&node, scope);
            break;
        case Phase::Flow: flow(node, scope); break;
        case Phase::Emit: emit(node, scope); break;
        }
    }

    // The declaration that names a value: the local or parameter that a load
    // or reference reads.
    SymbolId named(const IrNode& value) const {
        const IrNode* at = &value;
        while ((at->op == IrOp::Convert || at->op == IrOp::ClassCast) && !at->operands.empty()) at = &at->operands.front();
        if ((at->op == IrOp::Load || at->op == IrOp::ReferencePlace) && local_or_parameter(at->symbol)) {
            // A temporary that lowering introduces names no declaration.
            const auto& name = symbol(at->symbol).name;
            if (name.empty() || name.front() == '$' || name.front() == '#') return no_symbol;
            return at->symbol;
        }
        return no_symbol;
    }

    void report(EscapeKind kind, const IrNode& at, const IrNode& value, const Origin& origin, SymbolId target = no_symbol) {
        StorageEscape escape;
        escape.kind = kind;
        escape.function = body_.owner;
        escape.operation = at.span;
        const auto binding = named(value);
        if (binding != no_symbol) {
            escape.symbol = binding;
            escape.storage = symbol(binding).span;
        } else if (known(origin.symbol)) {
            escape.symbol = origin.symbol;
            escape.storage = symbol(origin.symbol).span;
        } else {
            escape.storage = origin.span;
        }
        escape.target = target;
        escape.value_type = value.type;
        // Only an element's or a component's borrow gives a frame origin a
        // span (origins, ReferencePlace).
        escape.view = origin.kind == Origin::Kind::Local && !origin.span.file.empty();
        out_.escapes.push_back(std::move(escape));
    }

    // An array stored where the region rules do not allow one, or a reference
    // to frame storage where it would outlive the frame.
    void arrays_into(EscapeKind kind, const IrNode& at, const IrNode& value, const StorageOwner& scope,
                     SymbolId target = no_symbol) {
        if (!facts_.holds_array(value.type)) return;
        const auto set = origins(value, scope);
        if (set.empty() && value.type.kind == TypeKind::Array) report(kind, at, value, owned(value, scope), target);
        // A borrow of frame storage in the same value is references_into's.
        for (const auto& origin : set)
            if (origin.kind != Origin::Kind::Local) report(kind, at, value, origin, target);
    }

    void references_into(EscapeKind kind, const IrNode& at, const IrNode& value, const StorageOwner& scope,
                         SymbolId target = no_symbol) {
        if (!facts_.holds_reference(value.type)) return;
        for (const auto& origin : owned_graph(origins(value, scope))) {
            if (origin.kind == Origin::Kind::Local) report(kind, at, value, origin, target);
        }
    }

    // A static initializer creates the storage of the class it belongs to, as
    // a global's initializer does: neither is a store into storage that exists.
    bool initializer() const { return known(body_.owner) && is_static_initializer(symbol(body_.owner)); }

    void stored(const IrNode& at, const IrNode& destination, const IrNode& value, const StorageOwner& scope) {
        if (!facts_.tracked(value.type)) return;
        if (initializer() && (static_field(program_, destination.symbol) ||
                              (destination.op == IrOp::Load && known(destination.symbol) &&
                               symbol(destination.symbol).kind == SymbolKind::Global))) {
            return;
        }
        if (destination.op == IrOp::Field) {
            const auto kind = static_field(program_, destination.symbol) ? EscapeKind::ArrayInGlobal : EscapeKind::ArrayInField;
            // A constructor of the trusted pointer implementation stores the
            // array that a view or shared pointer keeps; the allocation was
            // retained where the program constructed the pointer.
            const bool view_backing = known(destination.symbol) && known(body_.owner) &&
                symbol(body_.owner).name == "init" &&
                symbol(destination.symbol).owner == symbol(body_.owner).owner &&
                trusted_pointer_declaration(program_, symbol(destination.symbol).owner);
            // A soft or weak pointer moves the array its group's soft cell
            // keeps back into the group: both are fields of the trusted
            // implementation, and the array was retained where the shared
            // pointer was made.
            const auto moved_kept = [&] {
                if (!known(destination.symbol) || !known(body_.owner) ||
                    !trusted_pointer_declaration(program_, body_.owner) ||
                    !trusted_pointer_declaration(program_, symbol(destination.symbol).owner))
                    return false;
                const auto set = origins(value, scope);
                return !set.empty() && std::ranges::all_of(set, [](const Origin& origin) {
                    return origin.kind == Origin::Kind::Field;
                });
            };
            if (!view_backing && !moved_kept()) arrays_into(kind, at, value, scope, destination.symbol);
            references_into(EscapeKind::ReferenceInField, at, value, scope, destination.symbol);
        } else if (destination.op == IrOp::Load && known(destination.symbol) &&
                   symbol(destination.symbol).kind == SymbolKind::Global) {
            arrays_into(EscapeKind::ArrayInGlobal, at, value, scope, destination.symbol);
            references_into(EscapeKind::ReferenceInField, at, value, scope, destination.symbol);
        } else if (destination.op == IrOp::Load && local_or_parameter(destination.symbol)) {
            if (is_primitive_reference(destination.type)) return;
            const auto& home = binding_scope(destination.symbol);
            const auto set = origins(value, scope);
            for (const auto& origin : set) {
                if (origin.kind == Origin::Kind::Owned && home.encloses(origin.scope)) {
                    report(EscapeKind::ArrayAssignedToOuterBinding, at, value, origin, destination.symbol);
                }
            }
            // A borrow of a local of an inner block, held anywhere in the
            // value, outlives it in a binding of an outer block.
            if (facts_.holds_reference(value.type)) {
                for (const auto& origin : owned_graph(set)) {
                    if (borrows_inner_local(origin, home))
                        report(EscapeKind::ReferenceAssignedToOuterBinding, at, value, origin, destination.symbol);
                }
            }
        } else if (destination.op == IrOp::Index && !destination.operands.empty()) {
            if (destination.operands.front().type.kind == TypeKind::List) {
                arrays_into(EscapeKind::ArrayInListElement, at, value, scope);
                references_into(EscapeKind::ReferenceInListElement, at, value, scope);
            } else if (facts_.tracked(value.type)) {
                const auto destinations = origins(destination.operands.front(), scope);
                const auto set = origins(value, scope);
                for (const auto& from : facts_.holds_reference(value.type) ? owned_graph(set) : set) {
                    if (from.kind == Origin::Kind::Local) {
                        // A borrow of a local fits in an array that its own
                        // block, or a block inside it, owns.
                        if (!known(from.symbol) || !local_or_parameter(from.symbol)) continue;
                        const auto& lives = binding_scope(from.symbol);
                        const bool safe = !destinations.empty() && std::ranges::all_of(destinations, [&](const auto& to) {
                            return to.kind == Origin::Kind::Owned && (to.scope == lives || lives.encloses(to.scope));
                        });
                        if (!safe) report(EscapeKind::ReferenceInLongerLivedElement, at, value, from);
                        continue;
                    }
                    if (!facts_.holds_array(value.type) || !set.contains(from)) continue;
                    const bool safe = !destinations.empty() && std::ranges::all_of(destinations, [&](const auto& to) {
                        if (from == to) return true;
                        if (to.kind != Origin::Kind::Owned) return false;
                        if (from.kind != Origin::Kind::Owned) return from.kind != Origin::Kind::Unknown;
                        return from.scope == to.scope || from.scope.encloses(to.scope);
                    });
                    if (!safe) report(EscapeKind::ArrayInLongerLivedElement, at, value, from);
                }
            }
        }
    }

    // True when `origin` borrows a local or parameter whose block lies inside
    // `home`, the block of the binding that would keep the borrow.
    bool borrows_inner_local(const Origin& origin, const StorageOwner& home) const {
        if (origin.kind != Origin::Kind::Local || !known(origin.symbol) || !local_or_parameter(origin.symbol))
            return false;
        return home.encloses(binding_scope(origin.symbol));
    }

    void captured(const IrNode& closure, bool task, const StorageOwner& scope) {
        const bool explicit_owner = explicitly_owned_closure(closure);
        if (!task && !explicit_owner && !escaping_.contains(&closure)) return;
        if (!task && !explicit_owner && !closure.operands.empty()) {
            report(closure.text == bound_closure       ? EscapeKind::BoundNeedsOwnership
                   : closure.text == generator_closure ? EscapeKind::GeneratorNeedsOwnership
                                                       : EscapeKind::ClosureNeedsOwnership,
                   closure, closure, owned(closure, scope));
        }
        for (const auto& value : closure.operands) {
            arrays_into(task ? EscapeKind::ArrayInTaskArgument : EscapeKind::ArrayCapturedByClosure, closure, value, scope);
            references_into(EscapeKind::ReferenceCapturedByClosure, closure, value, scope);
        }
    }

    // All externally supplied arrays need known allocation sites. The
    // storage walk includes nested origins, so a view cannot keep a region
    // array indirectly through an aggregate element.
    void retain_view_array(const IrNode& call, const StorageOwner& scope) {
        const auto& argument = call.operands.front();
        // A subview only uses the source of an already checked view.
        if (known(body_.owner) && symbol(body_.owner).name == "sub" &&
            pointer_class(program_, symbol(body_.owner).owner) == PointerKind::List)
            return;
        const auto set = owned_graph(origins(argument, scope));
        if (set.empty() || (!argument.type.arguments.empty() && facts_.holds_array(argument.type.arguments.front()))) {
            report(EscapeKind::ArrayBacksManagedView, argument, argument, owned(argument, scope), call.symbol);
            return;
        }
        for (const auto& origin : set) {
            if (const auto site = array_sites_.find(origin); site != array_sites_.end()) {
                out_.retained_arrays.insert(site->second);
            } else {
                report(EscapeKind::ArrayBacksManagedView, argument, argument, origin, call.symbol);
            }
        }
    }

    void retained(const IrNode& call, const StorageOwner& scope) {
        // The trusted pointer implementation passes a retained array on to
        // its own classes.
        if (call.op == IrOp::Allocate && known(body_.owner) && trusted_pointer_declaration(program_, body_.owner) &&
            trusted_pointer_declaration(program_, call.type.symbol))
            return;
        const auto pointer = call.op == IrOp::Allocate ? pointer_class(program_, call.type.symbol) : PointerKind::None;
        const bool view = (pointer == PointerKind::List || pointer == PointerKind::Shared) &&
                          !call.operands.empty() && call.operands.front().type.kind == TypeKind::Array;
        if (view) retain_view_array(call, scope);
        for (std::size_t i = view ? 1 : 0; i < call.operands.size(); ++i) {
            const auto& argument = call.operands[i];
            if (facts_.holds_array(argument.type) && may_retain(call, i, false))
                arrays_into(EscapeKind::ArrayRetainedByCall, call, argument, scope, call.symbol);
            if (facts_.holds_reference(argument.type) && may_retain(call, i, true))
                references_into(EscapeKind::ReferenceRetainedByCall, call, argument, scope, call.symbol);
        }
    }

    void emit(const IrNode& node, const StorageOwner& scope) {
        switch (node.op) {
        case IrOp::Collection:
        case IrOp::RepeatCollection: {
            if (node.type.kind == TypeKind::Array) {
                out_.creations.push_back({body_.owner, node.op, no_symbol, node.span, scope});
            } else if (node.type.kind == TypeKind::List) {
                // The elements of a list literal, or the value a list repeats.
                const std::size_t first = node.op == IrOp::RepeatCollection ? 1 : 0;
                for (std::size_t i = first; i < node.operands.size(); ++i) {
                    arrays_into(EscapeKind::ArrayInListElement, node.operands[i], node.operands[i], scope);
                    references_into(EscapeKind::ReferenceInListElement, node.operands[i], node.operands[i], scope);
                }
            }
            break;
        }
        case IrOp::CallClosure:
        case IrOp::BaseInitialize:
        case IrOp::Call:
        case IrOp::VirtualCall:
        case IrOp::ExternalCall: {
            if (node.type.kind == TypeKind::Array) fresh_call(node, scope);
            retained(node, scope);
            break;
        }
        case IrOp::Allocate:
            if (closure_allocation(program_, node)) {
                captured(node, tasks_.contains(&node), scope);
            } else if (node.type.kind == TypeKind::Record) {
                // A record's construction keeps its components in the value,
                // as a tuple does; where the value goes is followed instead.
            } else {
                retained(node, scope);
            }
            break;
        case IrOp::MakeClosure:
            captured(node, tasks_.contains(&node), scope);
            break;
        case IrOp::Initialize:
            // A global's initializer creates its storage; only a field's is a
            // store into an object.
            if (known(node.symbol) && symbol(node.symbol).kind == SymbolKind::Field && !node.operands.empty() &&
                !(initializer() && static_field(program_, node.symbol)) && facts_.tracked(node.operands.front().type)) {
                const auto kind = static_field(program_, node.symbol) ? EscapeKind::ArrayInGlobal : EscapeKind::ArrayInField;
                arrays_into(kind, node, node.operands.front(), scope, node.symbol);
                references_into(EscapeKind::ReferenceInField, node, node.operands.front(), scope, node.symbol);
            } else if (known(node.symbol) && symbol(node.symbol).kind == SymbolKind::Global && !node.operands.empty()) {
                references_into(EscapeKind::ReferenceInField, node, node.operands.front(), scope, node.symbol);
            }
            break;
        case IrOp::Store:
            if (node.operands.size() == 2) stored(node, node.operands[0], node.operands[1], scope);
            break;
        case IrOp::Append:
            for (std::size_t i = 1; i < node.operands.size(); ++i) {
                arrays_into(EscapeKind::ArrayInListElement, node, node.operands[i], scope);
                references_into(EscapeKind::ReferenceInListElement, node, node.operands[i], scope);
            }
            break;
        case IrOp::Spawn:
            if (!node.operands.empty()) task_closure(node.operands.front());
            break;
        case IrOp::EnumConstruct:
            // A boxed payload is kept in a heap object, as a class field is,
            // so it may not keep an activation array (docs/lang/Types.md,
            // "Recursive enums").
            if (known(node.symbol)) {
                const auto order = enum_field_order(node.text, node.operands.size());
                if (!order) {
                    // The construct's payload order is unreadable, so which
                    // operand goes into a box is unknown: never "nothing to
                    // check" (the converter cannot build it either).
                    for (std::size_t p = 0; p < node.operands.size(); ++p)
                        if (facts_.boxed(node.symbol, p))
                            throw std::logic_error("unreadable payload order '" + node.text +
                                                   "' of a construct of a variant with a boxed payload");
                }
                for (std::size_t i = 0; order && i < node.operands.size(); ++i) {
                    if (!facts_.boxed(node.symbol, (*order)[i])) continue;
                    arrays_into(EscapeKind::ArrayInBoxedPayload, node, node.operands[i], scope);
                    references_into(EscapeKind::ReferenceInBoxedPayload, node, node.operands[i], scope);
                }
            }
            break;
        case IrOp::SchedulerCall: scheduler(node, scope); break;
        case IrOp::Return: returned(node, scope); break;
        default: break;
        }
    }

    // Marks the closure that a task starts, which the traversal reaches next.
    void task_closure(const IrNode& value) { tasks_.insert(&value); }

    void fresh_call(const IrNode& call, const StorageOwner& scope) {
        std::vector<SymbolId> targets;
        if (call.op == IrOp::VirtualCall) {
            targets = purity_.targets(call);
        } else {
            targets.push_back(call.symbol);
        }
        if (targets.empty()) return;
        for (const auto target : targets) {
            const auto* summary = known(target) ? purity_.summary(target) : nullptr;
            if (!summary || summary->ownership != PurityAnalysis::Ownership::Fresh) return;
        }
        out_.creations.push_back({body_.owner, call.op, targets.front(), call.span, scope});
    }

    void scheduler(const IrNode& node, const StorageOwner& scope) {
        const auto& name = node.text;
        if ((name == "channel.send" || name == "channel.try_send") && node.operands.size() > 1) {
            arrays_into(EscapeKind::ArrayInChannelMessage, node, node.operands[1], scope);
        } else if ((name == select_operation || name == select_with_default)) {
            // Arms in source order: a kind, then that kind's operands.
            for (std::size_t i = 0; i < node.operands.size();) {
                const auto& kind = node.operands[i];
                if (kind.op != IrOp::Integer) break;
                const auto arm = std::strtoul(kind.text.c_str(), nullptr, 10);
                if (arm == select_send && i + 2 < node.operands.size()) {
                    arrays_into(EscapeKind::ArrayInChannelMessage, node, node.operands[i + 2], scope);
                    i += 3;
                } else {
                    i += 2;
                }
            }
        } else if (name == "parallel.start" && !node.operands.empty()) {
            task_closure(node.operands.front());
        }
    }

    void returned(const IrNode& node, const StorageOwner& scope) {
        if (node.operands.empty() || !facts_.tracked(node.operands.front().type)) return;
        const auto& value = node.operands.front();
        const auto set = owned_graph(origins(value, scope));
        out_.returns.push_back({node.span, set});
        // A primitive reference, or a value that holds one, may not return a
        // borrow of this frame or of a parameter; an array, or a value that
        // holds one, may not return storage it does not own. A value that
        // holds both is held to the array rule first, as before it was
        // followed for borrows, and to the borrow rule for this frame.
        const bool reference = facts_.holds_reference(value.type);
        const bool array = facts_.holds_array(value.type);
        for (const auto& origin : set) {
            const bool borrowed = origin.kind == Origin::Kind::Parameter || origin.kind == Origin::Kind::Global ||
                                  origin.kind == Origin::Kind::Field || origin.kind == Origin::Kind::Static;
            if (origin.kind == Origin::Kind::Local) {
                if (reference) report(EscapeKind::ReferenceReturned, node, value, origin);
            } else if (array) {
                if (origin.kind == Origin::Kind::Field && known(body_.owner) &&
                    trusted_pointer_declaration(program_, body_.owner)) {
                    // A shared pointer returns the array it keeps, whose
                    // allocation was retained on the managed heap where the
                    // pointer was made.
                } else if (borrowed || origin.kind == Origin::Kind::Unknown) {
                    report(EscapeKind::ArrayReturnedBorrowed, node, value, origin);
                }
            } else if (reference &&
                       (origin.kind == Origin::Kind::Parameter || origin.kind == Origin::Kind::Unknown)) {
                report(EscapeKind::ReferenceReturned, node, value, origin);
            }
        }
    }

    const IrProgram& program_;
    const PurityAnalysis& purity_;
    const TypeFacts& facts_;
    const IrBody& body_;
    StorageOwner root_;
    std::deque<StorageOwner> scopes_;
    std::size_t next_scope_ = 0;
    std::map<SymbolId, StorageOwner> declared_;
    std::map<SymbolId, OriginSet> table_;
    std::map<Origin, OriginSet> elements_;
    std::map<Origin, const IrNode*> array_sites_;
    std::map<const IrNode*, StorageOwner> closure_scopes_;
    std::map<SymbolId, Closures> closures_;
    Closures escaping_;
    bool changed_ = false;
    std::set<const IrNode*> tasks_;
    BodyFacts out_;
};

// The bodies a program analyzes at `stage`.
bool analyzed(const IrProgram& program, const IrBody& body, StorageStage stage) {
    if (synthetic_body(program, body.owner)) return false;
    if (stage == StorageStage::Specialized && in_template(program, body.owner)) return false;
    return true;
}

} // namespace

// -- OwnerPath ------------------------------------------------------------------

// The first `count` steps of a path, from the last of them to the first.
class OwnerPath::Backwards {
public:
    Backwards(const OwnerPath& path, std::size_t count) : part_(path.last_.get()), left_(count) { settle(); }

    // The steps that are left are the same shared ones, when as many are left in both.
    bool meets(const Backwards& other) const { return part_ == other.part_; }
    const OwnerStep& next() {
        const auto& step = part_->steps[--left_ - (part_->size - part_->steps.size())];
        settle();
        return step;
    }

private:
    void settle() {
        while (part_ && left_ <= part_->size - part_->steps.size()) part_ = part_->before.get();
    }

    const Part* part_;
    std::size_t left_; // steps to read, which end in part_
};

OwnerPath OwnerPath::then(std::span<const OwnerStep> steps) const {
    OwnerPath result;
    result.last_ = std::make_shared<const Part>(Part{last_, {steps.begin(), steps.end()}, size() + steps.size()});
    return result;
}

std::optional<Region> OwnerPath::leads_into(const OwnerPath& longer) const {
    if (longer.size() <= size()) return std::nullopt;
    Backwards mine(*this, size());
    Backwards other(longer, size() + 1);
    const auto region = other.next().region;
    while (!mine.meets(other))
        if (mine.next() != other.next()) return std::nullopt;
    return region;
}

bool OwnerPath::operator==(const OwnerPath& other) const {
    return size() == other.size() && (*this <=> other) == 0;
}

std::strong_ordering OwnerPath::operator<=>(const OwnerPath& other) const {
    const auto common = std::min(size(), other.size());
    Backwards left(*this, common);
    Backwards right(other, common);
    // The first step that differs decides, and it is read last.
    auto order = size() <=> other.size();
    while (!left.meets(right))
        if (const auto step = left.next() <=> right.next(); step != 0) order = step;
    return order;
}

// -- StorageOwner ---------------------------------------------------------------

bool StorageOwner::encloses(const StorageOwner& inner) const {
    // The first step below this scope's own node must enter its arm.
    return function == inner.function && path.leads_into(inner.path) == arm;
}

bool StorageOwner::operator<(const StorageOwner& other) const {
    if (function != other.function) return function < other.function;
    if (arm != other.arm) return arm < other.arm;
    if (iteration != other.iteration) return iteration < other.iteration;
    return path < other.path;
}

// -- Storage classes ------------------------------------------------------------

std::string_view describe_storage_class(StorageClass storage) {
    switch (storage) {
    case StorageClass::Frame: return "frame";
    case StorageClass::Static: return "static";
    case StorageClass::InObject: return "inside a heap object";
    case StorageClass::Borrow: return "borrow";
    }
    return "frame";
}

HeldStorage held_storage(const IrProgram& program, const IrType& type) {
    const TypeFacts facts(program);
    return {facts.holds_array(type), facts.holds_reference(type)};
}

std::optional<StorageClass> storage_class(const IrProgram& program, SymbolId id) {
    if (!valid(program, id)) return std::nullopt;
    const TypeFacts facts(program);
    const auto& item = program.symbols[id];
    const bool reference = is_primitive_reference(item.type);
    switch (item.kind) {
    case SymbolKind::Local: return reference ? StorageClass::Borrow : StorageClass::Frame;
    case SymbolKind::Parameter:
        return reference || facts.holds_array(item.type) ? StorageClass::Borrow : StorageClass::Frame;
    case SymbolKind::Field:
        if (static_field(program, id)) return StorageClass::Static;
        return reference ? StorageClass::Borrow : StorageClass::InObject;
    case SymbolKind::Global: return reference ? StorageClass::Borrow : StorageClass::Static;
    default: return std::nullopt;
    }
}

// -- Creations ------------------------------------------------------------------

std::vector<ArrayCreation> find_array_creations(const IrProgram& program, const PurityAnalysis& purity,
                                                StorageStage stage) {
    const TypeFacts facts(program);
    std::vector<ArrayCreation> out;
    for (const auto& body : program.bodies) {
        if (!analyzed(program, body, stage)) continue;
        auto found = Analyzer(program, purity, facts, body).run();
        out.insert(out.end(), std::make_move_iterator(found.creations.begin()),
                   std::make_move_iterator(found.creations.end()));
    }
    return out;
}

std::vector<ArrayCreation> find_array_creations(const IrProgram& program, StorageStage stage) {
    return find_array_creations(program, PurityAnalysis(program), stage);
}

// -- Result transfer --------------------------------------------------------------

namespace {

using Transfer = ResultTransfer;

bool function_result_tracked(const IrProgram& program, SymbolId function, const TypeFacts& facts) {
    return valid(program, function) && program.symbols[function].kind == SymbolKind::Function &&
           facts.tracked(program.symbols[function].type);
}

Transfer unknown_transfer() {
    Transfer transfer;
    transfer.kind = Transfer::Kind::Unknown;
    transfer.origin = Transfer::Origin::Unknown;
    return transfer;
}

Transfer transfer_of(const Origin& origin) {
    Transfer transfer;
    transfer.kind = Transfer::Kind::Borrowed;
    transfer.symbol = origin.symbol;
    transfer.slot = origin.slot;
    switch (origin.kind) {
    case Origin::Kind::Owned:
        transfer.kind = Transfer::Kind::Fresh;
        transfer.symbol = no_symbol;
        transfer.slot = no_slot;
        break;
    case Origin::Kind::Parameter: transfer.origin = Transfer::Origin::Parameter; break;
    case Origin::Kind::Global:
    case Origin::Kind::Static: transfer.origin = Transfer::Origin::Global; break;
    case Origin::Kind::Field: transfer.origin = Transfer::Origin::Field; break;
    case Origin::Kind::Local: transfer.origin = Transfer::Origin::Local; break;
    case Origin::Kind::Unknown: return unknown_transfer();
    }
    return transfer;
}

} // namespace

std::string describe_result_transfer(const IrProgram& program, const ResultTransfer& transfer) {
    const auto name = [&](SymbolId id) { return valid(program, id) ? program.symbols[id].name : std::string("?"); };
    switch (transfer.kind) {
    case Transfer::Kind::None: return "none";
    case Transfer::Kind::Fresh: return "fresh";
    case Transfer::Kind::Unknown: return "unknown";
    case Transfer::Kind::Borrowed: break;
    }
    switch (transfer.origin) {
    case Transfer::Origin::Parameter:
        return transfer.slot == 0 ? "borrowed from the receiver" : "borrowed from parameter " + std::to_string(transfer.slot);
    case Transfer::Origin::Global: return "borrowed from global " + name(transfer.symbol);
    case Transfer::Origin::Field:
        return "borrowed from field " + name(transfer.symbol) +
               (transfer.slot == no_slot ? "" : " of slot " + std::to_string(transfer.slot));
    case Transfer::Origin::Local: return "borrowed from frame storage " + name(transfer.symbol);
    default: return "borrowed from an unknown origin";
    }
}

ResultTransfer recorded_result_transfer(const IrProgram& program, const PurityAnalysis& purity, SymbolId function) {
    const TypeFacts facts(program);
    if (!function_result_tracked(program, function, facts)) return {};
    const auto* summary = purity.summary(function);
    if (!summary) return unknown_transfer();
    Transfer transfer;
    switch (summary->ownership) {
    case PurityAnalysis::Ownership::Fresh: transfer.kind = Transfer::Kind::Fresh; break;
    case PurityAnalysis::Ownership::Borrowed:
        transfer.kind = Transfer::Kind::Borrowed;
        transfer.origin = Transfer::Origin::Parameter;
        transfer.slot = summary->borrowed_slot;
        break;
    case PurityAnalysis::Ownership::Static:
        transfer.kind = Transfer::Kind::Borrowed;
        transfer.origin = Transfer::Origin::Global;
        break;
    case PurityAnalysis::Ownership::Unknown: return unknown_transfer();
    }
    return transfer;
}

namespace {

struct Derived {
    ResultTransfer transfer;
    Span span;
};

Derived derive(const IrProgram& program, const PurityAnalysis& purity, const TypeFacts& facts, SymbolId function) {
    Derived result;
    result.transfer = unknown_transfer();
    result.span = valid(program, function) ? program.symbols[function].span : Span{};
    if (!function_result_tracked(program, function, facts)) {
        result.transfer = {};
        return result;
    }
    std::optional<Transfer> joined;
    bool conflict = false;
    bool first = true;
    for (const auto& body : program.bodies) {
        if (body.owner != function) continue;
        auto found = Analyzer(program, purity, facts, body).run();
        for (const auto& item : found.returns) {
            if (first) result.span = item.span;
            first = false;
            // A value that holds no tracked storage, such as `nil`, says nothing.
            if (item.origins.empty()) {
                conflict = true;
                continue;
            }
            for (const auto& origin : item.origins) {
                const auto one = transfer_of(origin);
                if (!joined) joined = one;
                else if (!(*joined == one)) conflict = true;
            }
        }
    }
    result.transfer = !joined || conflict ? unknown_transfer() : *joined;
    return result;
}

// Whether what a summary says contradicts what the body does.
bool agrees(const ResultTransfer& recorded, const ResultTransfer& derived) {
    using Kind = ResultTransfer::Kind;
    using Origin = ResultTransfer::Origin;
    if (recorded.kind == Kind::Unknown || derived.kind == Kind::Unknown) return true;
    if (recorded.kind != derived.kind) {
        // A reference to a local is a box until references stop being promoted.
        return false;
    }
    if (recorded.kind != Kind::Borrowed) return true;
    switch (recorded.origin) {
    case Origin::Parameter:
        if (derived.origin == Origin::Parameter) return derived.slot == recorded.slot;
        if (derived.origin == Origin::Field) return derived.slot == no_slot || derived.slot == recorded.slot;
        return false;
    case Origin::Global:
        // The summary knows a static place, not which: a field of an object
        // the analysis cannot name counts as one.
        return derived.origin == Origin::Global || derived.origin == Origin::Field;
    default: return true;
    }
}

} // namespace

ResultTransfer derived_result_transfer(const IrProgram& program, const PurityAnalysis& purity, SymbolId function) {
    const TypeFacts facts(program);
    return derive(program, purity, facts, function).transfer;
}

std::optional<TransferMismatch> check_result_transfer(const IrProgram& program, const PurityAnalysis& purity,
                                                      SymbolId function, const ResultTransfer& recorded) {
    const TypeFacts facts(program);
    const auto derived = derive(program, purity, facts, function);
    // A reference to frame storage is a fresh box once references are
    // materialized, and an unknown result before: both agree with it.
    if (derived.transfer.kind == ResultTransfer::Kind::Borrowed && derived.transfer.origin == ResultTransfer::Origin::Local &&
        (recorded.kind == ResultTransfer::Kind::Fresh || recorded.kind == ResultTransfer::Kind::Unknown)) {
        return std::nullopt;
    }
    if (agrees(recorded, derived.transfer)) return std::nullopt;
    return TransferMismatch{function, derived.span, recorded, derived.transfer};
}

std::vector<TransferMismatch> check_result_transfer(const IrProgram& program, const PurityAnalysis& purity,
                                                    StorageStage stage) {
    const TypeFacts facts(program);
    std::vector<TransferMismatch> out;
    std::set<SymbolId> seen;
    for (const auto& body : program.bodies) {
        if (!analyzed(program, body, stage) || !seen.insert(body.owner).second) continue;
        if (!function_result_tracked(program, body.owner, facts)) continue;
        if (auto mismatch = check_result_transfer(program, purity, body.owner,
                                                  recorded_result_transfer(program, purity, body.owner))) {
            out.push_back(std::move(*mismatch));
        }
    }
    return out;
}

// -- Escapes ----------------------------------------------------------------------

std::string_view describe_escape_kind(EscapeKind kind) {
    switch (kind) {
    case EscapeKind::ArrayInField: return "array stored in a field";
    case EscapeKind::ArrayInGlobal: return "array stored in a global";
    case EscapeKind::ArrayInListElement: return "array stored in a list element";
    case EscapeKind::ArrayInChannelMessage: return "array sent on a channel";
    case EscapeKind::ArrayInTaskArgument: return "array passed to a task";
    case EscapeKind::ArrayCapturedByClosure: return "array captured by an escaping closure";
    case EscapeKind::ArrayAssignedToOuterBinding: return "array assigned to a binding of an outer block";
    case EscapeKind::ArrayReturnedBorrowed: return "array returned but not created";
    case EscapeKind::ReferenceReturned: return "primitive borrow returned without a long-lived owner";
    case EscapeKind::ReferenceInField: return "reference to a local stored in a field or global";
    case EscapeKind::ReferenceCapturedByClosure: return "reference to a local captured by a closure";
    case EscapeKind::ReferenceRetainedByCall: return "reference to a local retained by a call";
    case EscapeKind::ArrayInLongerLivedElement: return "array stored in an element that can outlive it";
    case EscapeKind::ArrayBacksManagedView: return "ListPointer cannot retain an array with an unknown allocation site";
    case EscapeKind::ArrayRetainedByCall: return "array passed to a call that may retain it";
    case EscapeKind::ClosureNeedsOwnership: return "escaping closure requires new func";
    case EscapeKind::BoundNeedsOwnership: return "escaping bound method requires new bound";
    case EscapeKind::GeneratorNeedsOwnership: return "escaping capturing generator requires new iterator";
    case EscapeKind::ArrayInBoxedPayload: return "array stored in a boxed payload";
    case EscapeKind::ReferenceInListElement: return "reference to a local stored in a list element";
    case EscapeKind::ReferenceInBoxedPayload: return "reference to a local stored in a boxed payload";
    case EscapeKind::ReferenceAssignedToOuterBinding: return "reference to a local assigned to a binding of an outer block";
    case EscapeKind::ReferenceInLongerLivedElement: return "reference to a local stored in a longer-lived array element";
    }
    return "";
}

std::vector<StorageEscape> find_storage_escapes(const IrProgram& program, const PurityAnalysis& purity,
                                                StorageStage stage) {
    const TypeFacts facts(program);
    std::vector<StorageEscape> out;
    for (const auto& body : program.bodies) {
        if (!analyzed(program, body, stage)) continue;
        auto found = Analyzer(program, purity, facts, body).run();
        out.insert(out.end(), std::make_move_iterator(found.escapes.begin()),
                   std::make_move_iterator(found.escapes.end()));
    }
    return out;
}

std::vector<StorageEscape> find_storage_escapes(const IrProgram& program, StorageStage stage) {
    return find_storage_escapes(program, PurityAnalysis(program), stage);
}

std::set<const IrNode*> retained_view_arrays(const IrProgram& program) {
    bool has_view = false;
    for (SymbolId id = 0; id < program.symbols.size() && !has_view; ++id)
        has_view = pointer_class(program, id) == PointerKind::List;
    if (!has_view) return {};

    const PurityAnalysis purity(program);
    const TypeFacts facts(program);
    std::set<const IrNode*> result;
    for (const auto& body : program.bodies) {
        if (!analyzed(program, body, StorageStage::Specialized)) continue;
        auto found = Analyzer(program, purity, facts, body).run();
        for (const auto& escape : found.escapes)
            if (escape.kind == EscapeKind::ArrayBacksManagedView)
                throw Diagnostic(escape.operation, "ListPointer has no proven managed backing array").with_code("E0451");
        result.merge(found.retained_arrays);
    }
    return result;
}

namespace {

std::string type_display(const IrProgram& program, const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1)
        return type.kind == TypeKind::Array ? type_display(program, type.arguments.front()) + "[]"
                                            : "List<" + type_display(program, type.arguments.front()) + ">";
    if (type.kind == TypeKind::Tuple) {
        // Types.md, Tuples: `(A, B)`, or `(A,)` for one element.
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i)
            text += (i ? ", " : "") + type_display(program, type.arguments[i]);
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    std::string text = valid(program, type.symbol) && (type.kind == TypeKind::Enum || type.kind == TypeKind::Object)
                           ? program.symbols[type.symbol].name
                           : type.name;
    if (!type.arguments.empty()) {
        text += "<";
        for (std::size_t i = 0; i < type.arguments.size(); ++i)
            text += (i ? ", " : "") + type_display(program, type.arguments[i]);
        text += ">";
    }
    return text.size() > 120 ? text.substr(0, 117) + "..." : text;
}

bool library_code(const IrProgram& program, SymbolId owner) {
    const auto file = source_file(program, owner);
    return file != no_symbol && !program.symbols[file].library_path.empty();
}

bool mentions(const IrType& type, SymbolId symbol) {
    if (type.symbol == symbol) return true;
    return std::ranges::any_of(type.arguments, [&](const IrType& item) { return mentions(item, symbol); });
}

// Where the program's own code reaches the standard-library function
// `owner`: the nearest call of it outside the library, or else the first
// node of the program whose type is the library instance that owns it (a
// method copied for dispatch may never be called). Nothing when neither
// exists.
std::optional<Span> user_site(const IrProgram& program, SymbolId owner) {
    std::map<SymbolId, std::vector<std::pair<SymbolId, Span>>> callers;
    const std::function<void(SymbolId, const std::vector<IrNode>&)> walk = [&](SymbolId body,
                                                                              const std::vector<IrNode>& nodes) {
        for (const auto& node : nodes) {
            if ((node.op == IrOp::Call || node.op == IrOp::VirtualCall || node.op == IrOp::Allocate) &&
                valid(program, node.symbol))
                callers[node.symbol].emplace_back(body, node.span);
            for (const auto* region : {&node.operands, &node.body, &node.alternative}) walk(body, *region);
        }
    };
    for (const auto& body : program.bodies) walk(body.owner, body.instructions);
    std::vector<SymbolId> pending{owner};
    std::set<SymbolId> seen{owner};
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const auto found = callers.find(pending[i]);
        if (found == callers.end()) continue;
        for (const auto& [caller, span] : found->second) {
            if (!library_code(program, caller) && !span.file.empty()) return span;
            if (seen.insert(caller).second) pending.push_back(caller);
        }
    }
    const auto instance = valid(program, owner) ? program.symbols[owner].owner : no_symbol;
    if (!valid(program, instance)) return std::nullopt;
    std::optional<Span> first;
    const std::function<void(const std::vector<IrNode>&)> find = [&](const std::vector<IrNode>& nodes) {
        for (const auto& node : nodes) {
            if (first) return;
            if (mentions(node.type, instance) && !node.span.file.empty()) {
                first = node.span;
                return;
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative}) find(*region);
        }
    };
    for (const auto& body : program.bodies) {
        if (first) break;
        if (!library_code(program, body.owner)) find(body.instructions);
    }
    return first;
}

bool reference_escape(EscapeKind kind) {
    switch (kind) {
    case EscapeKind::ReferenceReturned:
    case EscapeKind::ReferenceInField:
    case EscapeKind::ReferenceCapturedByClosure:
    case EscapeKind::ReferenceRetainedByCall:
    case EscapeKind::ReferenceInListElement:
    case EscapeKind::ReferenceInBoxedPayload:
    case EscapeKind::ReferenceAssignedToOuterBinding:
    case EscapeKind::ReferenceInLongerLivedElement:
        return true;
    default:
        return false;
    }
}

bool array_escape(EscapeKind kind) {
    switch (kind) {
    case EscapeKind::ArrayReturnedBorrowed:
    case EscapeKind::ArrayInField:
    case EscapeKind::ArrayInGlobal:
    case EscapeKind::ArrayInListElement:
    case EscapeKind::ArrayRetainedByCall:
    case EscapeKind::ArrayCapturedByClosure:
    case EscapeKind::ArrayInBoxedPayload:
        return true;
    default:
        return false;
    }
}

// An escape inside the standard library, reached from the program with a
// type argument that is, or holds, an array or a borrow: reported where the
// program uses it, with the library's operation as a secondary label.
std::optional<Diagnostic> library_escape(const IrProgram& program, const StorageEscape& escape) {
    if (!library_code(program, escape.function)) return std::nullopt;
    const bool reference = reference_escape(escape.kind);
    if (!reference && !array_escape(escape.kind)) return std::nullopt;
    const auto site = user_site(program, escape.function);
    if (!site) return std::nullopt;
    const auto type = type_display(program, escape.value_type);
    const bool itself = reference ? is_primitive_reference(escape.value_type) : escape.value_type.kind == TypeKind::Array;
    const auto what = reference ? (itself ? "is a borrow" : "holds a borrow") : (itself ? "is an array" : "holds an array");
    const auto message = "the standard library would keep or return a value of type '" + type + "', which " +
                         std::string(what) + ", beyond its owner's lifetime";
    auto diagnostic = reference ? Diagnostic(*site, message).with_code("E0452") : Diagnostic(*site, message).with_code("E0451");
    diagnostic.label("this use instantiates library code with '" + type + "'");
    const bool returned = escape.kind == EscapeKind::ReferenceReturned || escape.kind == EscapeKind::ArrayReturnedBorrowed;
    diagnostic.label(escape.operation, returned ? "the library returns the value here, without creating it"
                                                : "the library keeps the value here");
    diagnostic.note("a value that " + std::string(reference ? "holds a borrow" : "holds an array") +
                    " obeys the same rules as the " + (reference ? "borrow" : "array") + " itself, in library code too");
    return diagnostic.help(reference ? "hold the value itself rather than a borrow of it, or keep the borrow in a type "
                                       "that this generic does not store or return"
                                     : "use a list, which library containers may keep");
}

} // namespace

void check_storage(const IrProgram& program, StorageStage stage) {
    const auto escapes = find_storage_escapes(program, stage);
    for (const auto& escape : escapes) {
        if (auto diagnostic = library_escape(program, escape)) throw *diagnostic;
        auto message = std::string(describe_escape_kind(escape.kind));
        // A borrow of a component whose record no local or parameter holds,
        // such as a global's or a field's, borrows no local: it is the
        // function's own box (Types.md, Exclusivity).
        if (escape.view && escape.symbol == no_symbol)
            message = "a borrow of a record's component lasts only as long as the function that makes it";
        // A value that holds a borrow, rather than one, is named.
        if (reference_escape(escape.kind) && escape.value_type.kind != TypeKind::Void &&
            !is_primitive_reference(escape.value_type))
            message += " (held in a value of type '" + type_display(program, escape.value_type) + "')";
        const auto with_rebuild_hint = [&](Diagnostic result) {
            if (!escape.operation.file.empty() && !escape.operation.file.starts_with('<') &&
                !SourceMap::global().find(escape.operation.file))
                result.note("regenerate prebuilt NeuraIR from its source with the current SDK");
            return result;
        };
        switch (escape.kind) {
        case EscapeKind::ArrayBacksManagedView: {
            auto diagnostic = with_rebuild_hint(Diagnostic(escape.operation, message).with_code("E0451"));
            if (!escape.storage.file.empty()) diagnostic.label(escape.storage, "this array may belong to another region");
            if (const auto source = SourceMap::global().find(escape.storage.file);
                source && escape.storage.offset + escape.storage.length <= source->text().size()) {
                const auto spelling =
                    std::string_view(source->text()).substr(escape.storage.offset, escape.storage.length);
                // `T[]` becomes `List<T>` (Collections.md).
                if (spelling.ends_with("[]") && spelling.find('\n') == std::string_view::npos)
                    diagnostic.suggest("accept a managed list and update the callers", escape.storage,
                                       "List<" + std::string(spelling.substr(0, spelling.size() - 2)) + ">",
                                       Applicability::MaybeIncorrect);
            }
            throw diagnostic.help("create the array here so its allocation can use managed storage, or pass a list");
        }
        case EscapeKind::ReferenceReturned:
        case EscapeKind::ReferenceInField:
        case EscapeKind::ReferenceCapturedByClosure:
        case EscapeKind::ReferenceRetainedByCall:
        case EscapeKind::ReferenceInListElement:
        case EscapeKind::ReferenceInBoxedPayload:
        case EscapeKind::ReferenceAssignedToOuterBinding:
        case EscapeKind::ReferenceInLongerLivedElement: {
            auto diagnostic = with_rebuild_hint(Diagnostic(escape.operation, message).with_code("E0452"));
            if (escape.kind == EscapeKind::ReferenceInBoxedPayload)
                diagnostic.label("this payload holds its own enum, so it is kept on the heap");
            if (!escape.storage.file.empty()) diagnostic.label(escape.storage, "borrow starts here");
            if (escape.view) {
                diagnostic.note("a borrow of a component or an element is held by the function that writes it, "
                                "whatever holds the place, so it ends when that function returns");
                if (escape.kind == EscapeKind::ReferenceReturned)
                    throw diagnostic.help("return the component's value, or the record, rather than a borrow of it");
                // A copy in a `let` binding is a local too, so the callee
                // that keeps its parameter is given another way in.
                if (escape.kind == EscapeKind::ReferenceRetainedByCall && escape.symbol == no_symbol)
                    throw diagnostic.help("pass the class instance or the global that holds the record and reach the "
                                          "component through it, or give the callee a parameter that is not '&'");
                if (escape.kind == EscapeKind::ReferenceRetainedByCall)
                    throw diagnostic.help("give the callee a parameter that is not '&', or hold the record in a class "
                                          "instance's field and pass the callee the instance");
                throw diagnostic.help("keep the component's value rather than a borrow of it, and assign it back to "
                                      "the component where it changes");
            }
            throw diagnostic.help("keep the borrow within the binding's lifetime or use a field of a long-lived owner");
        }
        case EscapeKind::ClosureNeedsOwnership:
        case EscapeKind::BoundNeedsOwnership:
            // Prefer a specific illegal capture over a missing 'new' on the same value.
            if (std::ranges::any_of(escapes, [&](const auto& other) {
                return other.operation.file == escape.operation.file && other.operation.offset == escape.operation.offset &&
                       (other.kind == EscapeKind::ArrayCapturedByClosure || other.kind == EscapeKind::ReferenceCapturedByClosure);
            })) continue;
            {
                auto diagnostic = with_rebuild_hint(Diagnostic(escape.operation, message).with_code("E0453"));
                auto start = escape.operation;
                start.length = 0;
                if (escape.kind == EscapeKind::ClosureNeedsOwnership) {
                    diagnostic.suggest("construct an owned closure", start, "new ", Applicability::MachineApplicable);
                } else {
                    auto end = start;
                    end.offset += escape.operation.length;
                    if (const auto file = SourceMap::global().find(end.file)) {
                        const auto line = file->line_of(end.offset);
                        end.line = line + 1;
                        end.column = end.offset - file->line_start(line) + 1;
                    }
                    diagnostic.suggest("construct an owned bound method", {{start, "new bound("}, {end, ")"}},
                                       Applicability::MachineApplicable);
                }
                throw diagnostic;
            }
        case EscapeKind::GeneratorNeedsOwnership: {
            // docs/design/Lifetime030.md, Generators: the generator's state
            // keeps its captures, so one that escapes owns them.
            if (std::ranges::any_of(escapes, [&](const auto& other) {
                return other.operation.file == escape.operation.file && other.operation.offset == escape.operation.offset &&
                       (other.kind == EscapeKind::ArrayCapturedByClosure || other.kind == EscapeKind::ReferenceCapturedByClosure);
            })) continue;
            auto start = escape.operation;
            start.length = 0;
            auto diagnostic = with_rebuild_hint(
                Diagnostic(escape.operation, "a generator that captures outer bindings escapes here").with_code("E0479"));
            diagnostic.label("its state keeps the captures after the call that creates it");
            diagnostic.suggest("construct an owned generator", start, "new ", Applicability::MachineApplicable);
            throw diagnostic.help("write 'new iterator(...) -> T { ... }', or capture nothing");
        }
        case EscapeKind::ArrayInBoxedPayload: {
            auto diagnostic = with_rebuild_hint(Diagnostic(escape.operation, message).with_code("E0451"));
            diagnostic.label("this payload holds its own enum, so it is kept on the heap");
            if (!escape.storage.file.empty()) diagnostic.label(escape.storage, "array storage originates here");
            throw diagnostic.help("keep the array within its owner's lifetime, or use an explicitly constructed list");
        }
        default: {
            auto diagnostic = with_rebuild_hint(Diagnostic(escape.operation, message).with_code("E0451"));
            if (!escape.storage.file.empty()) diagnostic.label(escape.storage, "array storage originates here");
            throw diagnostic.help("keep the array within its owner's lifetime, or use an explicitly constructed list");
        }
        }
    }
}

} // namespace neura
