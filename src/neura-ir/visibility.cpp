#include "visibility.hpp"
#include "value_record.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "host_binding.hpp"
#include "integer.hpp"
#include "optional_layout.hpp"
#include "scheduler_ops.hpp"
#include "tags.hpp"

#include <algorithm>
#include <set>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

// The rule's switches over IrOp and SymbolKind name every enumerator and
// have no default: an enumerator added without a decision here is a compile
// error. GCC and Clang (clang-cl too) name it -Wswitch; MSVC names it C4062,
// a level-4 warning that is off by default, so it is turned on at level 1
// before it is made an error.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic error "-Wswitch"
#elif defined(_MSC_VER)
#pragma warning(1 : 4062)
#pragma warning(error : 4062)
#endif

namespace neura {

bool internal_library_path(std::string_view path) {
    std::size_t start = 0;
    for (;;) {
        const auto end = path.find('/', start);
        if (end == std::string_view::npos) return path.substr(start) == "internal.nra";
        if (path.substr(start, end - start) == "internal") return true;
        start = end + 1;
    }
}

ConstructorChains::ConstructorChains(const IrProgram& program) : program_(program) {
    for (const auto& item : program.symbols) {
        if (item.kind != SymbolKind::Function || item.name != "init" || !item.has_body ||
            item.owner >= program.symbols.size() || program.symbols[item.owner].kind != SymbolKind::Class)
            continue;
        declared_[item.owner] |= item.parameters.empty();
    }
}

SymbolId ConstructorChains::blocking(SymbolId cls) const {
    std::size_t steps = 0;
    for (auto scope = cls; scope < program_.symbols.size() && steps < 4096; scope = program_.symbols[scope].base, ++steps) {
        if (program_.symbols[scope].kind != SymbolKind::Class) return no_symbol;
        if (const auto found = declared_.find(scope); found != declared_.end()) return found->second ? no_symbol : scope;
    }
    return no_symbol;
}

bool library_declaration(const IrProgram& program, SymbolId id) {
    if (id >= program.symbols.size()) return false;
    const auto file = source_file(program, id);
    return file != no_symbol && !program.symbols[file].library_path.empty();
}

LibraryVisibility::LibraryVisibility(const IrProgram& program)
    : program_(program), aliased_(program.symbols.size()), states_(program.symbols.size(), State::Unknown) {
    for (const auto& instance : program.instances) instances_.emplace(instance.instance, &instance);
    // Lowering names a function it specializes at compile time after its
    // template, with `$` and a number, and puts it beside the template
    // (lowering_comptime.inc, specialize_call). No other declaration has such
    // a name: source cannot write `$` in one, and a .nir file cannot add a
    // member to a library file (linker.cpp).
    std::map<std::pair<SymbolId, std::string_view>, SymbolId> templates;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if (item.kind == SymbolKind::Function && has_attribute(item, AttributeId::ComptimeTemplate) &&
            library_declaration(program, id))
            templates.emplace(std::pair{item.owner, std::string_view(item.name)}, id);
    }
    for (SymbolId id = 0; !templates.empty() && id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        const std::string_view name = item.name;
        const auto mark = name.rfind('$');
        if (item.kind != SymbolKind::Function || mark == std::string_view::npos || mark + 1 == name.size() ||
            name.find_first_not_of("0123456789", mark + 1) != std::string_view::npos)
            continue;
        if (const auto found = templates.find({item.owner, name.substr(0, mark)}); found != templates.end())
            templates_.emplace(id, found->second);
    }
    // An exported alias makes the declaration it names visible when the alias
    // itself is; an alias can name a declaration that another alias makes
    // visible, so this repeats until nothing changes.
    for (bool changed = true; changed;) {
        changed = false;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.kind != SymbolKind::Alias || !library_declaration(program, id)) continue;
            const auto target = item.type.symbol;
            if (target >= program.symbols.size() || aliased_[target] || internal(id)) continue;
            aliased_[target] = true;
            changed = true;
            std::ranges::fill(states_, State::Unknown);
        }
    }
}

bool LibraryVisibility::internal(SymbolId id) const {
    if (id >= program_.symbols.size()) return false;
    if (id >= states_.size()) return compute(id);
    if (states_[id] == State::Visible) return false;
    if (states_[id] == State::Internal) return true;
    // A cycle through instance arguments cannot make a declaration visible.
    if (states_[id] == State::Visiting) return true;
    states_[id] = State::Visiting;
    const bool result = compute(id);
    states_[id] = result ? State::Internal : State::Visible;
    return result;
}

bool LibraryVisibility::internal(const IrType& type) const {
    if ((type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record) && internal(type.symbol)) return true;
    return std::ranges::any_of(type.arguments, [&](const IrType& part) { return internal(part); });
}

bool LibraryVisibility::compute(SymbolId id) const {
    if (const auto found = instances_.find(id); found != instances_.end()) {
        if (internal(found->second->generic)) return true;
        return std::ranges::any_of(found->second->arguments, [&](const IrType& part) { return internal(part); });
    }
    return declared_internal(declaration(id));
}

SymbolId LibraryVisibility::declaration(SymbolId id) const {
    const auto found = templates_.find(id);
    return found == templates_.end() ? id : found->second;
}

bool LibraryVisibility::declared_internal(SymbolId id) const {
    const auto file = source_file(program_, id);
    if (file == no_symbol) return false;
    const auto& path = program_.symbols[file].library_path;
    if (path.empty()) return false;
    for (auto scope = id; scope < program_.symbols.size() && scope != file; scope = program_.symbols[scope].owner) {
        if (scope < aliased_.size() && aliased_[scope]) return false;
        const auto& item = program_.symbols[scope];
        if (is_static_scope(item)) continue;
        if (item.kind == SymbolKind::Variant || item.kind == SymbolKind::Parameter ||
            item.kind == SymbolKind::Local || item.kind == SymbolKind::TypeParameter)
            continue;
        // `.Internal` hides a declaration from programs as a missing export
        // hides it from other modules.
        if (!item.exported || has_tag(item, TagId::Internal)) return true;
    }
    return internal_library_path(path);
}

} // namespace neura

namespace neura {
namespace {

class VisibilityCheck {
public:
    explicit VisibilityCheck(const IrProgram& program) : program_(program), visibility_(program) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.kind == SymbolKind::Variant) ++variants_[item.owner];
            if (item.kind != SymbolKind::Function || item.name != "init") continue;
            constructed_.insert(item.owner);
            if (!valid(item.owner) || symbol(item.owner).kind != SymbolKind::Class) continue;
            constructors_[item.owner].push_back(id);
        }
    }

    std::vector<VerificationIssue> run() {
        for (const auto& body : program_.bodies) {
            if (library_declaration(program_, body.owner)) continue;
            body_owner_ = body.owner;
            visit_region(body.instructions);
        }
        body_owner_ = no_symbol;
        for (const auto& constant : program_.static_constants) {
            if (library_declaration(program_, constant.field)) continue;
            visit(constant.value);
        }
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (source_file(program_, id) == no_symbol || library_declaration(program_, id)) continue;
            check_declaration(id);
        }
        return std::move(issues_);
    }

private:
    const IrProgram& program_;
    LibraryVisibility visibility_;
    std::vector<VerificationIssue> issues_;
    // The function whose body is being visited.
    SymbolId body_owner_ = no_symbol;
    // The constructors each class declares itself.
    std::unordered_map<SymbolId, std::vector<SymbolId>> constructors_;
    // The owners of a function named `init`, so that an allocation is
    // answered without reading every symbol again.
    std::unordered_set<SymbolId> constructed_;
    // How many variants each enum declares, for the same reason.
    std::unordered_map<SymbolId, std::size_t> variants_;
    // The identity locals of the enclosing scope blocks.
    std::vector<SymbolId> scopes_;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id < program_.symbols.size(); }

    std::string qualified(SymbolId id) const {
        std::string name = symbol(id).name;
        for (auto owner = symbol(id).owner; valid(owner) && symbol(owner).kind != SymbolKind::File;
             owner = symbol(owner).owner)
            if (!is_static_scope(symbol(owner))) name = symbol(owner).name + "." + name;
        return name;
    }

    std::string library_file(SymbolId id) const {
        const auto file = source_file(program_, id);
        return file == no_symbol ? std::string() : symbol(file).library_path;
    }

    // Whether the declaration, or one that contains it, carries `.Internal`.
    bool carries_tag(SymbolId id) const {
        for (auto scope = id; valid(scope) && symbol(scope).kind != SymbolKind::File; scope = symbol(scope).owner) {
            if (has_tag(symbol(scope), TagId::Internal)) return true;
            if (symbol(scope).owner == scope) break;
        }
        return false;
    }

    void report(const Span& span, SymbolId target, std::string_view what) {
        issues_.push_back({span, std::string(what) + (carries_tag(target) ? " .Internal-tagged '" : " library-internal '") +
                                     qualified(target) + "' of " + library_file(target) +
                                     " outside the standard library"});
    }

    // For a rule about a library declaration that may be visible (a base
    // class, a constructor's class, a fixed field): names it without
    // calling it library-internal.
    void report_library(const Span& span, SymbolId target, std::string_view what) {
        issues_.push_back({span, std::string(what) + " '" + qualified(target) + "' of " + library_file(target) +
                                     " outside the standard library"});
    }

    // A non-static field or method of a class or interface.
    bool member(SymbolId id) const {
        const auto& item = symbol(id);
        if (item.kind != SymbolKind::Function && item.kind != SymbolKind::Field) return false;
        if (!valid(item.owner) || is_static_scope(symbol(item.owner))) return false;
        const auto kind = symbol(item.owner).kind;
        return kind == SymbolKind::Class || kind == SymbolKind::Interface;
    }

    // The library-internal declaration `type` mentions, or no_symbol.
    SymbolId internal_in(const IrType& type) const {
        if ((type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record) && visibility_.internal(type.symbol))
            return type.symbol;
        for (const auto& argument : type.arguments)
            if (const auto found = internal_in(argument); found != no_symbol) return found;
        return no_symbol;
    }

    // The library-internal enum a value of `type` holds in place, whose
    // default value is one of its variants, or no_symbol.
    SymbolId internal_value_in(const IrType& type) const {
        std::set<SymbolId> records;
        return internal_value_in(type, records);
    }

    SymbolId internal_value_in(const IrType& type, std::set<SymbolId>& records) const {
        if (type.kind == TypeKind::Enum) return internal_in(type);
        // A record holds its components in place, as a tuple its elements.
        if (type.kind == TypeKind::Record) {
            if (!records.insert(type.symbol).second) return no_symbol;
            for (const auto& component : record_component_types(program_, type))
                if (const auto found = internal_value_in(component, records); found != no_symbol) return found;
            return no_symbol;
        }
        if (type.kind == TypeKind::Table && type.arguments.size() == 2)
            return internal_value_in(type.arguments.back(), records);
        if (type.kind != TypeKind::Tuple && type.kind != TypeKind::Array) return no_symbol;
        for (const auto& argument : type.arguments)
            if (const auto found = internal_value_in(argument, records); found != no_symbol) return found;
        return no_symbol;
    }

    // ---- what lowering generates ----------------------------------------

    bool in_module(SymbolId id, std::string_view path, std::string_view module) const {
        if (library_file(id) != path) return false;
        for (auto scope = id; valid(scope); scope = symbol(scope).owner)
            if (symbol(scope).kind == SymbolKind::Module) return symbol(scope).name == module;
        return false;
    }

    bool constructor_of(SymbolId id, std::string_view path, std::string_view cls) const {
        return valid(id) && symbol(id).name == "init" && valid(symbol(id).owner) &&
               symbol(symbol(id).owner).name == cls && library_file(id) == path;
    }

    bool generated(const IrNode& node) const {
        const auto target = node.symbol;
        // `spawn` with a handle: new Task<T>(spawn ...).
        if (node.op == IrOp::Allocate && constructor_of(target, "std/concurrent/task.nra", "Task"))
            return node.operands.size() == 1 && node.operands.front().op == IrOp::Spawn;
        // `scope (name)`: new Scope(identity), the identity the scope binds.
        if (node.op == IrOp::Allocate && constructor_of(target, "std/concurrent/scope.nra", "Scope"))
            return node.operands.size() == 1 && node.operands.front().op == IrOp::Load && !scopes_.empty() &&
                   node.operands.front().symbol == scopes_.back();
        // `using`: Std.Io.Internal.CloseOutcome.close_outcome.
        if (in_module(target, "std/io/internal/close-outcome.nra", "CloseOutcome"))
            return (node.op == IrOp::Reference && symbol(target).kind == SymbolKind::Module) ||
                   ((node.op == IrOp::Call || node.op == IrOp::VirtualCall) && symbol(target).name == "close_outcome");
        // An input-only list projection selected by template lowering.
        if (in_module(target, "std/ui/controls.nra", "Controls") && symbol(target).name == "projected_list")
            return node.op == IrOp::Call || node.op == IrOp::VirtualCall;
        // HTML factories and stylesheets: Std.Ui.Internal.Build.
        if (in_module(target, "std/ui/internal/build.nra", "Build")) {
            if (node.op == IrOp::Reference && symbol(target).kind == SymbolKind::Module) return true;
            static constexpr std::string_view functions[]{"begin", "put", "finish", "stylesheet", "style_module",
                                                          "begin_order", "append_item", "finish_items", "watch", "mount_component",
                                                          "mount_keyed", "argument_key", "no_sources", "source_key",
                                                          "read_value",
                                                          "read_checked", "bind_value", "bind_checked"};
            return (node.op == IrOp::Call || node.op == IrOp::VirtualCall) &&
                   std::ranges::find(functions, symbol(target).name) != std::end(functions);
        }
        return false;
    }

    // ---- the rule --------------------------------------------------------

    void check_target(const IrNode& node) {
        const auto target = node.symbol;
        // A base initialization that names no constructor runs the direct
        // base's own one, as a class without a constructor does.
        if (node.op == IrOp::BaseInitialize && !valid(target) && valid(body_owner_))
            if (const auto constructor = unnamed_base_constructor(symbol(body_owner_).owner); constructor != no_symbol)
                report(node.span, constructor, "a base initialization that names no constructor runs the");
        if (!valid(target)) return;
        const auto kind = symbol(target).kind;
        if (kind == SymbolKind::Local || kind == SymbolKind::Parameter) return;
        if (generated(node)) return;
        // A member reached through a value: as source, only its own export
        // and its own `.Internal` tag. A constructor is named, not reached.
        const bool through_value = !node.operands.empty() && node.operands.front().type.kind != TypeKind::Module;
        if (member(target) && through_value && node.op != IrOp::Allocate && node.op != IrOp::BaseInitialize) {
            if (!library_declaration(program_, target)) return;
            const auto& declared = symbol(visibility_.declaration(target));
            if (!declared.exported)
                report(node.span, target, "a member reached through a value is the unexported");
            else if (has_tag(declared, TagId::Internal))
                report_library(node.span, target, "a member reached through a value is the .Internal-tagged");
            return;
        }
        if (visibility_.internal(target)) report(node.span, target, "a program names the");
    }

    // How each operation may yield a value whose type mentions a
    // library-internal declaration. The switch names every IrOp and has no
    // default, so a new operation does not compile (GCC, Clang) until it is decided here.
    //   Passes on  the value was made by another node the rule checks: a
    //              read of a slot whose writers are checked (see the table
    //              of reads below), a call's result, a part of an aggregate.
    //   Named      the operation names its type: refused when the type
    //              mentions an internal declaration, unless lowering made it.
    //   Projected  EnumProject: passed on only where a test of the same
    //              value for the same variant guards it (check_projection).
    //   Nothing    the operation would make the value from nothing (a
    //              literal, nil, a conversion, a result typed by the node
    //              alone): refused when the type mentions one.
    //
    // Reads of a slot that the runtime does not check against the value it
    // holds, and what makes the value read one a checked producer wrote:
    //   Load        a local or parameter: written by Initialize/Store of a
    //               checked value, or by the caller; a deferred local read
    //               before its store traps. A program global: its type may
    //               not hold an internal enum by default (declarations).
    //   Field       written by its class's constructor or a Store of a
    //               checked value; a program field may not hold an internal
    //               enum by default; a program body writes no fixed library
    //               field; an unset field traps on read.
    //   Index, RemoveAt  elements written by Collection, RepeatCollection,
    //               Append or Store of checked values; no operation makes
    //               default elements.
    //   Project     a tuple's parts, all written by its Tuple producer.
    //   EnumProject the payload slots of another variant read as zero or nil
    //               (no trap): the projection must be guarded by its test.
    //   ClassCast   checked at run time; a named type besides.
    //   AnyUnpack   the verifier requires its tag test; a named type besides.
    //   Receiver    the object a checked allocation made.
    enum class Yield { PassesOn, Named, Projected, Nothing };
    static Yield yield_of(IrOp op) {
        switch (op) {
        case IrOp::Load: case IrOp::Field: case IrOp::Index: case IrOp::RemoveAt: case IrOp::Project:
        case IrOp::Call: case IrOp::VirtualCall: case IrOp::CallClosure: case IrOp::Receiver:
        case IrOp::Reference: case IrOp::MakeClosure: case IrOp::ScopedValue: case IrOp::SelectValue:
        case IrOp::Tuple: case IrOp::Collection: case IrOp::RepeatCollection: case IrOp::Pending:
        case IrOp::ConformanceCall:
            return Yield::PassesOn;
        case IrOp::Allocate: case IrOp::EnumConstruct: case IrOp::ClassIs: case IrOp::ClassCast:
        case IrOp::AnyUnpack:
            return Yield::Named;
        case IrOp::EnumProject:
            return Yield::Projected;
        case IrOp::Initialize: case IrOp::Store: case IrOp::Integer: case IrOp::Float: case IrOp::String:
        case IrOp::Boolean: case IrOp::Unary: case IrOp::Binary: case IrOp::ShortCircuit: case IrOp::ExternalCall:
        case IrOp::BaseInitialize: case IrOp::Length: case IrOp::Append: case IrOp::Return: case IrOp::Block:
        case IrOp::Branch: case IrOp::Loop: case IrOp::Break: case IrOp::Continue: case IrOp::Destroy:
        case IrOp::Discard: case IrOp::Convert: case IrOp::CollectionVersion: case IrOp::Fail:
        case IrOp::EnumTag: case IrOp::ComparisonChain: case IrOp::TextLength: case IrOp::TextByteAt:
        case IrOp::TextSlice: case IrOp::TextFromUtf8: case IrOp::TextEqual: case IrOp::ReinterpretFloat:
        case IrOp::TrapMessage: case IrOp::Nil: case IrOp::ClassHash: case IrOp::ClassText:
        case IrOp::ValueEquals: case IrOp::ValueHash: case IrOp::ValueText: case IrOp::ReferencePlace:
        case IrOp::TaskScope: case IrOp::Spawn: case IrOp::SchedulerCall:
        case IrOp::AnyPack: case IrOp::AnyTag: case IrOp::Cleanup: case IrOp::Yield:
        case IrOp::ConcatText: case IrOp::TypeOf: case IrOp::Reflect: case IrOp::RetainCellStorage:
        case IrOp::RetainObjectStorage: case IrOp::RegisterSoftCell:
            return Yield::Nothing;
        }
        return Yield::Nothing;
    }

    // Variants known to be held, by an enclosing test, for a constant local:
    // (local, variant ordinal).
    std::vector<std::pair<SymbolId, std::size_t>> facts_;

    // A projection of variant V of a constant local's value: guarded when an
    // enclosing test of the same local is known to hold V (check_facts).
    void check_projection(const IrNode& node) {
        const auto found = internal_in(node.type);
        if (found == no_symbol) return;
        // The present value of an optional class or interface reference, one
        // word once specialized: specialization tests every such read that is
        // not the unwrap's own tested one (optional_layout.hpp), so an
        // unguarded read traps when absent and otherwise gives the object the
        // program already holds, never another one. Narrowing reads it this
        // way where a test that exits proves it present (Types.md, Narrowing).
        if (!node.operands.empty() && present_reference(node.operands.front().type, node.symbol)) return;
        const bool guarded = !node.operands.empty() && node.operands.front().op == IrOp::Load &&
                             constant_local(node.operands.front().symbol) && valid(node.symbol) &&
                             std::ranges::find(facts_, std::pair{node.operands.front().symbol,
                                                                 enum_ordinal(program_, node.symbol)}) != facts_.end();
        if (!guarded) report(node.span, found, "a projection that no test of its variant guards yields a value of the");
    }

    bool present_reference(const IrType& type, SymbolId variant) const {
        if (type.kind != TypeKind::Enum || !valid(type.symbol) || !valid(variant) || symbol(variant).name != "Some")
            return false;
        // The rule runs on lowered NeuraIR, before specialization (every
        // caller is require_valid_lowered_ir), where the type is the generic
        // Optional with its argument; an instance of it is not admitted.
        // Exactly the optionals that specialization makes one word and tests.
        return is_library_optional(program_, type.symbol) && type.arguments.size() == 1 &&
               one_word_optional_payload(program_, type.arguments.front());
    }

    // A local that holds one value for as long as it is in scope: constant,
    // and not a deferred `last` binding, which receives its value by stores
    // that the verifier does not count. The verifier admits one Initialize
    // of such a local and no store to it, and refuses a load of it outside
    // the scope that Initialize opens.
    bool constant_local(SymbolId id) const {
        return valid(id) && symbol(id).kind == SymbolKind::Local && symbol(id).constant &&
               !deferred_binding(symbol(id));
    }

    // Constant locals that hold the tag of a constant local's value, as a
    // `match` expression saves it: `Initialize T (EnumTag(Load L))`, T -> L.
    std::unordered_map<SymbolId, SymbolId> saved_tags_;

    void note_saved_tag(const IrNode& node) {
        if (node.op != IrOp::Initialize || node.operands.size() != 1 || !constant_local(node.symbol)) return;
        const auto& tag = node.operands.front();
        if (tag.op == IrOp::EnumTag && tag.operands.size() == 1 && tag.operands.front().op == IrOp::Load &&
            constant_local(tag.operands.front().symbol))
            saved_tags_[node.symbol] = tag.operands.front().symbol;
    }

    // The constant local whose tag `value` is: EnumTag(Load L), or the Load
    // of a local that saved it.
    std::optional<SymbolId> tag_of(const IrNode& value) const {
        if (value.op == IrOp::EnumTag && value.operands.size() == 1 && value.operands.front().op == IrOp::Load &&
            constant_local(value.operands.front().symbol))
            return value.operands.front().symbol;
        if (value.op == IrOp::Load && value.operands.empty())
            if (const auto found = saved_tags_.find(value.symbol); found != saved_tags_.end()) return found->second;
        return std::nullopt;
    }

    // `EnumTag(Load L) == k`, or a saved tag of L compared with k (in either
    // order): (L, k).
    std::optional<std::pair<SymbolId, std::size_t>> tag_test(const IrNode& test) const {
        if (test.op != IrOp::Binary || test.text != "==" || test.operands.size() != 2) return std::nullopt;
        for (int side = 0; side < 2; ++side) {
            const auto subject = tag_of(test.operands[side]);
            const auto& number = test.operands[1 - side];
            if (!subject || number.op != IrOp::Integer) continue;
            // By value, as the verifier reads a literal; a negative k is no
            // variant's ordinal.
            const auto k = parse_integer_literal(number.text);
            if (!k || k->negative) return std::nullopt;
            return std::pair{*subject, static_cast<std::size_t>(k->magnitude)};
        }
        return std::nullopt;
    }

    // The other variant of a two-variant enum, for a test known to fail.
    std::optional<std::pair<SymbolId, std::size_t>> other(const std::pair<SymbolId, std::size_t>& fact) const {
        const auto& type = symbol(fact.first).type;
        if (type.kind != TypeKind::Enum || !valid(type.symbol)) return std::nullopt;
        const auto count = variants_.find(type.symbol);
        if (count == variants_.end() || count->second != 2 || fact.second > 1) return std::nullopt;
        return std::pair{fact.first, 1 - fact.second};
    }

    static bool ends_in_return(const std::vector<IrNode>& region) {
        return !region.empty() && region.back().op == IrOp::Return;
    }

    // The statements of a region in order; after `if (tag(L) == k) { ... return; }`
    // with no else, the rest of the region knows L holds the other variant.
    void visit_region(const std::vector<IrNode>& region) {
        const auto mark = facts_.size();
        for (const auto& node : region) {
            visit(node);
            if (node.op == IrOp::Branch && node.alternative.empty() && ends_in_return(node.body) &&
                !node.operands.empty())
                if (const auto test = tag_test(node.operands.front()))
                    if (const auto rest = other(*test)) facts_.push_back(*rest);
        }
        facts_.resize(mark);
    }

    void check_value_type(const IrNode& node) {
        switch (yield_of(node.op)) {
        case Yield::Nothing:
            if (const auto found = internal_in(node.type); found != no_symbol)
                report(node.span, found, "an operation makes from nothing a value of the");
            break;
        case Yield::Projected:
            check_projection(node);
            break;
        case Yield::PassesOn: case Yield::Named:
            break;
        }
        switch (node.op) {
        // Named by its type: allocation, variant construction, type test or
        // cast, unpack from any.
        case IrOp::Allocate: case IrOp::EnumConstruct: case IrOp::ClassIs: case IrOp::ClassCast:
        case IrOp::AnyUnpack:
            if (const auto found = internal_in(node.type); found != no_symbol) {
                // A Task<T> that lowering makes around a Spawn: T is the
                // spawned call's result, which the closure's type carries.
                const bool task = generated(node) && node.op == IrOp::Allocate && !node.operands.empty() &&
                                  !node.operands.front().operands.empty() &&
                                  mentions(node.operands.front().operands.front().type, found);
                if (!task && !(generated(node) && !constructor_of(node.symbol, "std/concurrent/task.nra", "Task")))
                    report(node.span, found, "a program names the type");
            }
            break;
        default:
            break;
        }
        if (node.op == IrOp::Allocate) check_allocation(node);
        // A scheduler result whose type the call states (a join, a take, a
        // guard's state, a value passed through, the results of parallel
        // items) comes only from the library's own bindings (source cannot
        // declare one, E0710); a program body that makes one is E0899 here.
        if (node.op == IrOp::SchedulerCall)
            if (const auto operation = scheduler_operation(node.text);
                operation && (operation->result == 'v' || operation->result == 'a'))
                issues_.push_back({node.span, "a program body makes a scheduler result of the type it states ('" +
                                                  node.text + "') outside the standard library"});
        if (node.op == IrOp::Store && !node.operands.empty()) check_store(node.operands.front());
        // A type argument a program could not write, unless an argument of
        // the same operation holds a value of a type that mentions it, from
        // which it was inferred.
        for (const auto& argument : node.type_arguments) {
            const auto found = internal_in(argument);
            if (found == no_symbol) continue;
            const bool held = std::ranges::any_of(node.operands, [&](const IrNode& operand) {
                return mentions(operand.type, found);
            });
            if (!held && !generated(node)) report(node.span, found, "a type argument names the");
        }
    }

    // An allocation of a library class runs one of that class's constructors
    // when it has any, as `new` does in source.
    void check_allocation(const IrNode& node) {
        const auto cls = node.type.symbol;
        if (node.type.kind != TypeKind::Object || !valid(cls) || !library_declaration(program_, cls)) return;
        if (valid(node.symbol)) {
            if (symbol(node.symbol).owner != cls)
                report_library(node.span, cls, "an allocation runs a constructor of another class than the library's");
            return;
        }
        if (constructed_.contains(cls)) report_library(node.span, cls, "an allocation skips every constructor of the library's");
    }

    // A program body is never the constructor of a library class, so it
    // writes no `last` or `const` field of one.
    void check_store(const IrNode& destination) {
        if (destination.op != IrOp::Field || !valid(destination.symbol)) return;
        const auto& field = symbol(destination.symbol);
        if (!library_declaration(program_, destination.symbol)) return;
        if (field.constant || find_attribute(field, AttributeId::BindingLast))
            report_library(destination.span, destination.symbol, "a program writes the library's fixed field");
    }

    bool mentions(const IrType& type, SymbolId target) const {
        if ((type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record) && type.symbol == target) return true;
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return mentions(part, target); });
    }

    void visit(const IrNode& node) {
        note_saved_tag(node);
        check_target(node);
        check_value_type(node);
        const bool scope = node.op == IrOp::TaskScope && valid(node.symbol);
        if (scope) scopes_.push_back(node.symbol);
        for (const auto& child : node.operands) visit(child);
        // A Branch or SelectValue on a tag test: its body knows the variant,
        // and its alternative knows the other one of a two-variant enum.
        std::optional<std::pair<SymbolId, std::size_t>> test;
        if ((node.op == IrOp::Branch || node.op == IrOp::SelectValue) && !node.operands.empty())
            test = tag_test(node.operands.front());
        const auto mark = facts_.size();
        if (test) facts_.push_back(*test);
        visit_region(node.body);
        facts_.resize(mark);
        if (test)
            if (const auto rest = other(*test)) facts_.push_back(*rest);
        visit_region(node.alternative);
        facts_.resize(mark);
        if (scope) scopes_.pop_back();
    }

    // The library-internal constructor of `cls`'s direct base that a base
    // initialization naming no constructor runs, as the implicit constructor
    // of a class without one does: the direct base's own constructor. A base
    // without a constructor of its own makes the same use of the one above it
    // (a program base in its declaration; a library base as the library).
    SymbolId unnamed_base_constructor(SymbolId cls) const {
        if (!valid(cls)) return no_symbol;
        const auto found = constructors_.find(symbol(cls).base);
        if (found == constructors_.end()) return no_symbol;
        for (const auto constructor : found->second)
            if (visibility_.internal(constructor)) return constructor;
        return no_symbol;
    }

    void check_implicit_constructor(SymbolId cls) {
        if (constructors_.contains(cls)) return;
        if (const auto constructor = unnamed_base_constructor(cls); constructor != no_symbol)
            report(symbol(cls).span, constructor, "a program class without a constructor runs the");
    }

    // A program class may extend a library class only as source can: not a
    // `const` or `sealed` one (E0912, E0913). Its constructors run the base's
    // as verify_ir requires of every derived class.
    void check_library_base(SymbolId cls, SymbolId base) {
        if (has_tag(symbol(base), TagId::Final) || has_tag(symbol(base), TagId::Sealed))
            report_library(symbol(cls).span, base, "a program class extends the library's final or sealed");
    }

    // Every type-bearing field of a program declaration (IrSymbol), and what
    // the rule does with it. A type the source states (a payload, a bound, an
    // alias target, a base or interface, an attribute) cannot mention an
    // internal declaration in source, which cannot name one: refused. A type
    // lowering may infer (a field's, a global's, a local's, a parameter's of
    // a lambda, a function's result) can, from the type of the value that
    // fills it, which a checked producer made (the table of reads above):
    // allowed, except that a field or global whose default would be such a
    // value (an enum, or a tuple or array of one) is refused.
    //   type             per kind below
    //   payload_types    stated (Variant): refused
    //   bound, additional_bounds  stated (TypeParameter): refused
    //   interfaces       stated: refused
    //   base             stated, named: program-visible, and the library
    //                    base rules (check_library_base)
    //   overrides        a library method overridden: exported or visible
    //   attributes       symbols named: visible; types: refused
    //   parameters       each is a Parameter symbol of its own (below)
    //   generics         each is a TypeParameter symbol of its own (below)
    //   singleton_instance, overload_group  program symbols
    //   instance arguments  not on IrSymbol before specialization
    // The switch names every SymbolKind and has no default.
    void check_declaration(SymbolId id) {
        const auto& item = symbol(id);
        const auto& span = item.span;
        const auto named = [&](SymbolId target) {
            if (valid(target) && visibility_.internal(target)) report(span, target, "a program declaration names the");
        };
        const auto stated = [&](const IrType& type, std::string_view what) {
            if (const auto found = internal_in(type); found != no_symbol) report(span, found, what);
        };
        named(item.base);
        if (item.kind == SymbolKind::Class && valid(item.base) && library_declaration(program_, item.base))
            check_library_base(id, item.base);
        if (item.kind == SymbolKind::Class) check_implicit_constructor(id);
        if (valid(item.overrides) && library_declaration(program_, item.overrides) &&
            !(member(item.overrides) ? symbol(item.overrides).exported : !visibility_.internal(item.overrides)))
            report(span, item.overrides, "a program declaration overrides the");
        else if (valid(item.overrides) && library_declaration(program_, item.overrides) && member(item.overrides) &&
                 has_tag(symbol(item.overrides), TagId::Internal))
            report_library(span, item.overrides, "a program declaration overrides the .Internal-tagged");
        for (const auto& face : item.interfaces) stated(face, "a program declaration implements the");
        for_each_attribute_symbol(item.attributes, [&](SymbolId target) { named(target); });
        auto attributes = item.attributes;
        for_each_attribute_type(attributes, [&](IrType& type) { stated(type, "a program attribute states the"); });
        switch (item.kind) {
        case SymbolKind::File: case SymbolKind::Module: case SymbolKind::Class: case SymbolKind::Interface:
        case SymbolKind::Enum:
            // Their type is themselves.
            break;
        case SymbolKind::Import:
            // Generated dependency imports name library modules; the
            // references a body makes through any import are checked there.
            break;
        case SymbolKind::Alias:
            stated(item.type, "a program alias names the");
            break;
        case SymbolKind::Variant:
            for (const auto& payload : item.payload_types) stated(payload, "a program variant's payload states the");
            break;
        case SymbolKind::TypeParameter:
            if (item.bound) stated(*item.bound, "a program type parameter's bound states the");
            for (const auto& bound : item.additional_bounds)
                stated(bound, "a program type parameter's bound states the");
            break;
        case SymbolKind::Field: case SymbolKind::Global:
            if (const auto found = internal_value_in(item.type); found != no_symbol)
                report(span, found, "a program field or global holds, by default, a value of the");
            break;
        case SymbolKind::Function: case SymbolKind::Parameter: case SymbolKind::Local:
            // Inferred or filled by a caller or a checked producer.
            break;
        case SymbolKind::Law:
            stated(item.type, "a program law states the");
            break;
        }
    }
};

} // namespace

std::vector<VerificationIssue> verify_library_visibility(const IrProgram& program) {
    return VisibilityCheck(program).run();
}

} // namespace neura
