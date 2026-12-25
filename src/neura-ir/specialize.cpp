#include "specialize.hpp"
#include "aggregate.hpp"
#include "comparison.hpp"
#include "value_record.hpp"
#include "optional_layout.hpp"

#include "frozen.hpp"
#include "ownership.hpp"
#include "pointer_safety.hpp"
#include "any.hpp"
#include "reference_storage.hpp"

#include "attributes.hpp"
#include "type_of.hpp"
#include "reflect.hpp"
#include "conversion.hpp"
#include "instantiation_origin.hpp"
#include "linker.hpp"

#include "monitors.hpp"
#include "purity.hpp"
#include "task_analysis.hpp"
#include "nominal.hpp"
#include "module_intrinsics.hpp"
#include "tags.hpp"
#include "util/source_map.hpp"
#include "util/work_counts.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neura {
namespace {

using Substitution = std::map<SymbolId, IrType>;

// Where a chain of instantiations started in non-generic code, for
// diagnostics about specialization that does not terminate.
struct Origin {
    Span span;
    std::string name;
    // The instance of a standard library generic as a diagnostic names it,
    // with each optional written `T?`; empty for any other origin, whose
    // call shows the instance as the program wrote it.
    std::string shown{};
};

// A body to copy into an instance: a generic function's body into a
// function instance, or a generic class's field initializers into a class
// instance.
struct Work {
    std::size_t body = 0;
    SymbolId owner = no_symbol;
    Substitution substitution;
    // Parameters of the original function mapped to the instance's.
    std::map<SymbolId, SymbolId> symbols;
    // The declaration that owns locals in the original body.
    SymbolId original = no_symbol;
    // The class instance that the body belongs to, if any.
    SymbolId instance = no_symbol;
    Origin origin;
};

struct Context {
    const Substitution* substitution = nullptr;
    std::map<SymbolId, SymbolId>* symbols = nullptr;
    SymbolId original = no_symbol;
    SymbolId owner = no_symbol;
    SymbolId instance = no_symbol;
    Origin origin;
    // True while copying a generic body into an instance. Instantiations
    // found while copying continue the chain that created the instance.
    bool copying = false;
};

std::string type_text(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1)
        return type.kind == TypeKind::Array ? type_text(type.arguments.front()) + "[" + type.name + "]"
                                            : "List<" + type_text(type.arguments.front()) + ">";
    if (type.kind == TypeKind::Tuple) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + type_text(type.arguments[i]);
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    if (type.arguments.empty()) return type.name;
    std::string text = type.name + "<";
    for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + type_text(type.arguments[i]);
    return text + ">";
}

// A type name for a diagnostic: an instance's name holds the names of its
// arguments, so a long one keeps its start and ends in "...".
std::string bounded(const std::string& name) {
    constexpr std::size_t budget = 120;
    if (name.size() <= budget) return name;
    auto end = budget - 3;
    while (end > 0 && (static_cast<unsigned char>(name[end]) & 0xC0) == 0x80) --end;
    return name.substr(0, end) + "...";
}

// An instantiation as a diagnostic names it.
InstantiationOrigin named_origin(const Origin& origin) {
    return {origin.span, origin.shown.empty() ? std::string{} : bounded(origin.shown)};
}

bool concrete(const IrType& type) {
    if (type.kind == TypeKind::TypeParameter) {
        return false;
    }
    return std::ranges::all_of(type.arguments, concrete);
}

std::string key(const IrType& type) {
    std::string result = std::to_string(static_cast<int>(type.kind)) + ":" + type.name + "#" +
                         (type.symbol == no_symbol ? std::string("-") : std::to_string(type.symbol));
    if (!type.arguments.empty()) {
        result += "<";
        for (const auto& argument : type.arguments) {
            result += key(argument) + ",";
        }
        result += ">";
    }
    return result;
}

std::string display(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1) {
        return type.kind == TypeKind::Array ? display(type.arguments.front()) + "[" + type.name + "]"
                                            : "List<" + display(type.arguments.front()) + ">";
    }
    // A tuple as the source spells it, `(A, B)` and `(A,)`: an instance's
    // name reaches typeof and reflection.
    if (type.kind == TypeKind::Tuple && !type.arguments.empty()) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + display(type.arguments[i]);
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    if (type.kind == TypeKind::Record && !type.arguments.empty() && anonymous_record_name(type.name)) {
        std::vector<std::string> arguments;
        for (const auto& argument : type.arguments) arguments.push_back(display(argument));
        return anonymous_record_text(type.name, arguments);
    }
    std::string result = type.name;
    if (!type.arguments.empty()) {
        result += "<";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            result += (i == 0 ? "" : ", ") + display(type.arguments[i]);
        }
        result += ">";
    }
    return result;
}

std::string display(const std::vector<IrType>& arguments) {
    std::string result = "<";
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        result += (i == 0 ? "" : ", ") + display(arguments[i]);
    }
    return result + ">";
}

IrNode node_at(IrOp op, const IrType& type, const Span& span) {
    IrNode result{};
    result.op = op;
    result.type = type;
    result.span = span;
    return result;
}

IrNode native_argument_failure(const IrType& type, const Span& span) {
    auto message = node_at(IrOp::String, type, span);
    message.text = "invalid argument: argument does not fit the native layout";
    auto failure = node_at(IrOp::TrapMessage, {}, span);
    failure.operands.push_back(std::move(message));

    auto result = node_at(IrOp::ScopedValue, type, span);
    result.body.push_back(std::move(failure));
    result.body.push_back(node_at(IrOp::String, type, span));
    return result;
}

#include "specialize_modules.inc"

class Specializer {
    // Static requirements (docs/design/Records030.md): by requirement and
    // type key, the function that implements it.
    bool implementations_built_ = false;
    std::map<std::pair<SymbolId, std::string>, SymbolId> implementations_;

public:
    Specializer(IrProgram& program, const SpecializationLimits& limits)
        : program_(program), limits_(limits), original_symbols_(program.symbols.size()),
          original_bodies_(program.bodies.size()) {}

    // The instantiations, for the passes after specialization.
    InstantiationOrigins origins() const {
        InstantiationOrigins result;
        for (const auto* items : {&instance_origin_, &function_origin_})
            for (const auto& [id, origin] : *items)
                if (!origin.span.file.empty()) result.origins.emplace(id, named_origin(origin));
        return result;
    }

    void run() {
        for (SymbolId id = 0; id < original_symbols_; ++id) {
            const auto owner = program_.symbols[id].owner;
            if (owner != no_symbol) {
                members_[owner].push_back(id);
                const auto& item = symbol(id);
                if (item.kind == SymbolKind::Function && !item.generics.empty() &&
                    symbol(owner).kind == SymbolKind::Module && item.overrides != no_symbol)
                    module_defaults_[item.overrides].push_back(id);
            }
        }
        for (std::size_t i = 0; i < original_bodies_; ++i) {
            body_of_[program_.bodies[i].owner] = i;
        }

        // Non-generic declarations keep their symbols; only the types they
        // mention are rewritten. Their bodies are rewritten in place.
        Substitution none;
        std::map<SymbolId, SymbolId> identity;
        for (SymbolId id = 0; id < original_symbols_; ++id) {
            if (in_template(id)) {
                continue;
            }
            Context context{&none, &identity, no_symbol, no_symbol, no_symbol,
                            {program_.symbols[id].span, program_.symbols[id].name}, false};
            // type() can append symbols, so it gets copies, not references
            // into the symbol table.
            const auto original = program_.symbols[id].type;
            const auto span = program_.symbols[id].span;
            auto rewritten = type(original, context, span);
            program_.symbols[id].type = std::move(rewritten);
            const auto payload = program_.symbols[id].payload_types;
            for (std::size_t field = 0; field < payload.size(); ++field) {
                auto rewritten_field = type(payload[field], context, span);
                program_.symbols[id].payload_types[field] = std::move(rewritten_field);
            }
            const auto interfaces = program_.symbols[id].interfaces;
            for (std::size_t interface = 0; interface < interfaces.size(); ++interface) {
                auto rewritten_interface = type(interfaces[interface], context, span);
                program_.symbols[id].interfaces[interface] = std::move(rewritten_interface);
            }
            auto attributes = specialized_attributes(program_.symbols[id].attributes, context, span);
            program_.symbols[id].attributes = std::move(attributes);
            specialize_default_variant(id);
        }
        for (std::size_t i = 0; i < original_bodies_; ++i) {
            const auto owner = program_.bodies[i].owner;
            if (in_template(owner)) {
                continue;
            }
            Context context{&none, &identity, no_symbol, owner, no_symbol, {program_.symbols[owner].span, ""}, false};
            auto instructions = program_.bodies[i].instructions;
            program_.bodies[i].instructions = region(instructions, context);
        }
        while (!work_.empty()) {
            auto item = std::move(work_.front());
            work_.pop_front();
            Context context{&item.substitution, &item.symbols, item.original, item.owner, item.instance,
                            item.origin, true};
            const auto instructions = program_.bodies[item.body].instructions;
            auto copied = region(instructions, context);
            program_.bodies.push_back({item.owner, std::move(copied)});
            if (!item.origin.span.file.empty()) sites_.emplace(item.owner, item.origin.span);
        }
        for (const auto& [instance, origin] : instance_origin_)
            if (!origin.span.file.empty()) sites_.emplace(instance, origin.span);
        check_result();
        // Template bodies belong to pre-specialization IR. Their references
        // still use structural types, while concrete declarations have been
        // rewritten to layouts. Only instantiated bodies enter optimization.
        std::erase_if(program_.bodies, [&](const IrBody& body) { return in_template(body.owner); });
    }

private:
    IrSymbol& symbol(SymbolId id) { return program_.symbols.at(id); }

    // True for a declaration inside a generic class or function, including
    // the generic declaration itself and its parameters and locals.
    // Whether `id` is a static requirement of an interface, or one of its
    // parameters, and `scope` the interface's static scope.
    bool requirement_signature(SymbolId id, const IrSymbol& scope) const {
        if (scope.owner == no_symbol || program_.symbols[scope.owner].kind != SymbolKind::Interface) return false;
        auto function = id;
        if (program_.symbols[function].kind == SymbolKind::Parameter) function = program_.symbols[function].owner;
        const auto& item = program_.symbols[function];
        return item.kind == SymbolKind::Function && !item.has_body && !item.external &&
               &program_.symbols[item.owner] == &scope;
    }

    bool in_template(SymbolId id) const {
        // Abstract associated types are placeholders just like generic
        // parameters. They persist only on the original declaration.
        if (id < original_symbols_) {
            const auto& item = program_.symbols[id];
            if (item.kind == SymbolKind::Import && item.type.kind == TypeKind::Module &&
                !item.type.arguments.empty()) return true;
            if (dependent_declaration(program_, item.type)) return true;
        }
        for (auto scope = id; scope != no_symbol && scope < original_symbols_;
             scope = program_.symbols[scope].owner) {
            const auto& item = program_.symbols[scope];
            if (!item.generics.empty() || item.kind == SymbolKind::TypeParameter || generic_borrow(scope)) {
                return true;
            }
            // Class static members are shared across all instances and
            // Static interface requirements specialize with their declaring
            // type.
            if (is_static_scope(item) && !requirement_signature(id, item)) return false;
        }
        return false;
    }

    std::size_t depth(const IrType& type) const {
        if (!type.arguments.empty()) {
            return 1 + depth(type.arguments);
        }
        if (type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record) {
            const auto found = instance_depth_.find(type.symbol);
            return found == instance_depth_.end() ? 0 : found->second;
        }
        return 0;
    }

    std::size_t depth(const std::vector<IrType>& arguments) const {
        std::size_t result = 0;
        for (const auto& argument : arguments) {
            result = std::max(result, depth(argument));
        }
        return result;
    }

    // Whether `generic` is declared in a standard library file.
    bool library_generic(SymbolId generic) const {
        for (SymbolId id = generic, steps = 0; id < program_.symbols.size() && steps < 256; ++steps) {
            const auto& item = program_.symbols[id];
            if (item.kind == SymbolKind::File) return !item.library_path.empty();
            if (item.owner == id) break;
            id = item.owner;
        }
        return false;
    }

    // The instance of a standard library generic as a diagnostic names it,
    // or nothing for a generic of the program.
    std::string shown_instance(SymbolId generic, const std::vector<IrType>& arguments) const {
        return library_generic(generic) ? program_.symbols[generic].name + written(arguments) : std::string{};
    }

    // A type as the program writes it, an optional as `T?`, for the name of
    // an instantiation in a diagnostic.
    std::string written(const IrType& type) const {
        // An instance already made of the library Optional is written as its
        // payload's optional, and an anonymous record as its header.
        if (type.kind == TypeKind::Enum && type.arguments.empty())
            if (const auto found = instance_of_.find(type.symbol);
                found != instance_of_.end() && found->second.second.size() == 1 &&
                is_library_optional(program_, found->second.first))
                return written(found->second.second.front()) + "?";
        if (type.kind == TypeKind::Record && !type.arguments.empty() && anonymous_record_name(type.name)) {
            std::vector<std::string> arguments;
            for (const auto& argument : type.arguments) arguments.push_back(written(argument));
            return anonymous_record_text(type.name, arguments);
        }
        if (type.kind == TypeKind::Enum && type.symbol < program_.symbols.size()) {
            if (type.arguments.size() == 1 && is_library_optional(program_, type.symbol))
                return written(type.arguments.front()) + "?";
            if (type.arguments.empty())
                if (const auto payload = library_optional_payload(program_, type.symbol)) return written(*payload) + "?";
        }
        if (type.kind == TypeKind::Array && type.arguments.size() == 1) return written(type.arguments.front()) + "[" + type.name + "]";
        if (type.kind == TypeKind::Table && type.arguments.size() == 2)
            return "table<" + written(type.arguments.front()) + ", " + written(type.arguments.back()) + ">";
        if (type.kind == TypeKind::List && type.arguments.size() == 1) return "List" + written(type.arguments);
        if (type.kind == TypeKind::Tuple) {
            std::string text = "(";
            for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + written(type.arguments[i]);
            return text + (type.arguments.size() == 1 ? ",)" : ")");
        }
        if (type.kind == TypeKind::Any) return "any";
        if (type.kind == TypeKind::Callable || type.arguments.empty()) return display(type);
        return type.name + written(type.arguments);
    }

    std::string written(const std::vector<IrType>& arguments) const {
        std::string text = "<";
        for (std::size_t i = 0; i < arguments.size(); ++i) text += (i ? ", " : "") + written(arguments[i]);
        return text + ">";
    }

    // E0466 (docs/lang/Neura0.3.1.md, UniquePointer): a generic can copy what
    // its type parameter stands for, so a UniquePointer is never a type
    // argument, nor part of one: not of Optional, Cell, a collection, a task
    // or a generic function. Checked on each instantiation.
    bool holds_owner(const IrType& type) const { return holds_unique_owner(program_, type); }

    void check_owner_arguments(const std::string& name, const std::vector<IrType>& arguments, const Span& where,
                               const Origin& origin, SymbolId generic = no_symbol) {
        // `UniquePointer<T>?` is the owner reference itself once C? is one
        // word (optional_layout.hpp): an owner that may be absent, which the
        // ownership check follows as it follows the owner. A deeper layer
        // stays an enum payload.
        if (limits_.one_word_optionals && generic != no_symbol && is_library_optional(program_, generic) &&
            arguments.size() == 1 && arguments.front().kind == TypeKind::Object &&
            pointer_class(program_, arguments.front().symbol) == PointerKind::Unique)
            return;
        for (const auto& argument : arguments) {
            if (!holds_owner(argument)) continue;
            auto error = Diagnostic(where, "a UniquePointer cannot be a type argument")
                .with_code("E0466").label("'" + bounded(name) + "' would hold an owner the compiler cannot follow");
            label_instantiation(error, named_origin(origin));
            error.note("a generic type or function can copy what its type parameter stands for; a UniquePointer "
                       "is a local, a parameter, a result, a field or a global, and nil stands for no owner");
            error.help("keep the owner in a field of a class, or pass the value its with_read callback returns");
            throw error;
        }
    }

    // The targets each pointer kind accepts (docs/lang/Neura0.3.1.md, section
    // 2): UniquePointer owns a class instance; SharedPointer, WeakPointer, and
    // SoftPointer share a managed object, which an array or list also is; an
    // AtomicPointer holds a deeply immutable class instance; LockedPointer
    // guards any value. Checked on each concrete instantiation.
    void check_pointer_target(PointerKind pointer, const std::string& name, const IrType& target, const Span& where,
                              const Origin& origin) {
        if (target.kind == TypeKind::TypeParameter) return;
        const bool object = target.kind == TypeKind::Object && !is_primitive_reference(target);
        const bool interface = object && target.symbol < program_.symbols.size() &&
                               symbol(target.symbol).kind == SymbolKind::Interface;
        std::string needs;
        switch (pointer) {
        case PointerKind::Unique:
            if (!object) needs = "a class or interface type, whose instance it owns";
            break;
        case PointerKind::Shared:
        case PointerKind::Weak:
        case PointerKind::Soft:
            if (!object && target.kind != TypeKind::Array && target.kind != TypeKind::List)
                needs = "a managed object type: a class, an interface, an array, or a list";
            break;
        case PointerKind::Atomic:
            if (!object || interface) needs = "an .Immutable class type";
            break;
        default:
            break;
        }
        const auto label = [&](Diagnostic& error) { label_instantiation(error, named_origin(origin)); };
        if (!needs.empty()) {
            auto error = Diagnostic(where, std::string(pointer_kind_name(pointer)) + " needs " + needs + ", not " +
                                               bounded(type_text(target)))
                .with_code("E0418").label("in '" + bounded(name) + "'");
            label(error);
            if (pointer != PointerKind::Atomic) error.help("hold a value in a LockedPointer, or in a Pointer to a Cell");
            throw error;
        }
        if (pointer == PointerKind::Atomic) {
            if (const auto problem = mutable_part(program_, target)) {
                auto error = Diagnostic(where, "an AtomicPointer can hold only a deeply immutable value")
                    .with_code("E0580")
                    .label("'" + bounded(name) + "' would publish a mutable " + bounded(type_text(target)));
                if (problem->span) error.label(*problem->span, problem->text);
                label(error);
                error.help("mark the class .Immutable, or guard mutable state with a LockedPointer");
                throw error;
            }
        }
    }

    // The Convertible<T> conformances of a class instance (Types.md,
    // Conversions): its type arguments make no two of them one, and none
    // converts to the instance itself, a base or an interface it
    // implements, which `as` reaches without calling a conversion.
    void check_conversions(SymbolId instance, const Span& where, const Origin& origin) {
        if (symbol(instance).kind != SymbolKind::Class) return;
        const auto name = bounded(symbol(instance).name);
        const auto start = [&](Diagnostic& error) {
            if (!origin.name.empty() && origin.span.file != where.file && origin.span.offset != where.offset)
                error.label(origin.span, "in this instantiation of '" + bounded(origin.name) + "'");
        };
        const auto symbol_of = [&](const IrType& type) {
            if (type.arguments.empty()) return type.symbol;
            const auto found = instances_.find(key(IrType{type.kind, "", type.symbol, type.arguments}));
            return found == instances_.end() ? type.symbol : found->second;
        };
        const auto views = nominal_views(program_, symbol(instance).type);
        std::vector<SymbolId> seen;
        for (const auto& interface : symbol(instance).interfaces) {
            const auto conformance = symbol_of(interface);
            const auto generic = instance_of_.find(conformance);
            if (!convertible_interface(program_, conformance) || generic == instance_of_.end() ||
                generic->second.second.size() != 1)
                continue;
            const auto& target = generic->second.second.front();
            if (std::ranges::find(seen, conformance) != seen.end()) {
                auto error = Diagnostic(where, "'" + name + "' conforms to Convertible<" + display(target) +
                                                   "> more than once")
                    .with_code("E0503")
                    .label("its type arguments make two of its Convertible<T> conformances one");
                start(error);
                error.note("a class conforms to each Convertible<T> once, with one 'convert' alternative for it");
                throw error;
            }
            seen.push_back(conformance);
            const auto converted = symbol_of(target);
            if (target.kind == TypeKind::Object && converted != no_symbol &&
                std::ranges::any_of(views, [&](const IrType& view) { return symbol_of(view) == converted; })) {
                auto error = Diagnostic(where, "'" + name + "' converts to " + display(target) +
                                                   ", which it already is")
                    .with_code("E0588")
                    .label("its type arguments make a Convertible<T> conformance convert to the class, a base or "
                           "an interface it implements");
                start(error);
                error.note("'as' reaches the class itself, its bases and its interfaces without calling user code");
                throw error;
            }
        }
    }

    void check_limits(const std::string& full_name, std::size_t nesting, const Span& where, const Origin& origin) {
        const auto name = bounded(full_name);
        // The instantiation that the program wrote, where the chain starts.
        const auto start = [&](Diagnostic& error) {
            error.label(origin.span, origin.name.empty() ? "the chain of instantiations starts here"
                                                         : "in this instantiation of '" + bounded(origin.name) + "'");
        };
        if (nesting > limits_.max_depth) {
            auto error = Diagnostic(where, "generic specialization does not terminate: the type arguments of '" + name +
                                               "' nest deeper than " + std::to_string(limits_.max_depth) + " levels")
                .with_code("E0808").label("instantiates '" + name + "'");
            start(error);
            error.note("each instantiation here instantiates a deeper one, so specialization would never finish");
            throw error;
        }
        if (instances_.size() + program_.comptime_instances >= limits_.max_instances) {
            auto error = Diagnostic(where, "generic specialization creates more than " +
                                               std::to_string(limits_.max_instances) + " instances")
                .with_code("E0808").label("instantiates '" + name + "'");
            start(error);
            throw error;
        }
    }

    static std::size_t add_parts(std::size_t a, std::size_t b) {
        return a > std::numeric_limits<std::size_t>::max() - b ? std::numeric_limits<std::size_t>::max() : a + b;
    }

    // The parts of `type`: the type and its arguments, at any depth. An
    // instance counts with its own type arguments (instance_parts_), so a
    // type that grows inside a generic wrapper such as W<[T, T]> is counted
    // as it grows. The count saturates.
    std::size_t parts(const IrType& type) const {
        if (type.arguments.empty() &&
            (type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record)) {
            if (const auto found = instance_parts_.find(type.symbol); found != instance_parts_.end())
                return found->second;
        }
        return add_parts(1, parts(type.arguments));
    }

    std::size_t parts(const std::vector<IrType>& arguments) const {
        std::size_t count = 0;
        for (const auto& argument : arguments) {
            count = add_parts(count, parts(argument));
            if (count > limits_.max_type_size) break;
        }
        return count;
    }


    // True when the chain of instantiations that leads to this one, with
    // `generic` itself, names some generic twice: the chain of instances
    // being copied, or the owners of a copied method, leads back to an
    // instance of a generic already on it, as E<W<T>> inside E<T> does. Only
    // then can type arguments keep growing.
    bool recurring(SymbolId generic, const Context& context) const {
        if (!context.copying) return false;
        std::set<SymbolId> generics{generic};
        std::set<SymbolId> seen;
        for (auto at = context.owner; at < program_.symbols.size() && seen.insert(at).second;) {
            if (const auto link = instantiated_by_.find(at); link != instantiated_by_.end()) {
                if (!generics.insert(link->second.first).second) return true;
                at = link->second.second;
            } else {
                at = program_.symbols[at].owner;
            }
        }
        return false;
    }

    // Records that `instance` of `generic` was created while `context` was
    // copying its owner (recurring).
    void record_instantiation(SymbolId instance, SymbolId generic, const Context& context) {
        instantiated_by_[instance] = {generic, context.copying ? context.owner : no_symbol};
    }

    // E0808 before an instance's name is built. Type arguments that grow at
    // each instantiation would otherwise double the work at
    // each level, long before the nesting limit. A finite instantiation
    // over the limit is told only its size.
    void check_size(SymbolId generic, const std::vector<IrType>& arguments, const Span& where,
                    const Context& context) {
        const auto count = parts(arguments);
        if (count <= limits_.max_type_size) return;
        const auto name = bounded(program_.symbols[generic].name) + "<...>";
        const Origin origin = context.copying ? context.origin : Origin{where, name};
        const auto start = [&](Diagnostic& error) {
            if (!origin.span.file.empty() && origin.span.offset != where.offset)
                error.label(origin.span, origin.name.empty() ? "the chain of instantiations starts here"
                                                             : "in this instantiation of '" + bounded(origin.name) +
                                                                   "'");
        };
        const auto limit = std::to_string(limits_.max_type_size);
        if (!recurring(generic, context)) {
            auto error = Diagnostic(where, "the type arguments of '" + name + "' have " + std::to_string(count) +
                                               " parts, more than the limit of " + limit)
                .with_code("E0808").label("instantiates '" + name + "'");
            start(error);
            error.note("a type counts once, with each of its type arguments, at any depth");
            throw error.help("use a smaller type argument, or a class that holds the large value");
        }
        auto error = Diagnostic(where, "generic specialization does not terminate: the type arguments of '" + name +
                                           "' grow past " + limit + " parts")
            .with_code("E0808").label("instantiates '" + name + "' with larger type arguments");
        start(error);
        error.note("each instantiation here instantiates one with larger type arguments, so specialization would "
                   "never finish");
        throw error;
    }

    IrType type(const IrType& original, const Context& context, const Span& where) {
        if (original.kind == TypeKind::TypeParameter) {
            if (!context.substitution) return original;
            const auto found = context.substitution->find(original.symbol);
            if (found != context.substitution->end() && family_projection(program_, original)) {
                const auto selected = provider_type(program_, original.arguments.front(), found->second.symbol);
                if (module_alias(program_, selected))
                    throw Diagnostic(where, "module argument leaves associated type '" + selected.name +
                                             "' unbound").with_code("E0434");
                return type(selected, context, where);
            }
            return found == context.substitution->end() ? original : found->second;
        }
        // Built from the substituted arguments, not from a copy of
        // `original` whose arguments are then replaced: that copy took time
        // in the size of the whole type at each level, so a type nested d
        // deep cost d squared, and a nested literal's d nodes d cubed.
        IrType result{original.kind, original.name, original.symbol, {}};
        work::add(work::Count::SpecializedTypeNodes);
        result.arguments.reserve(original.arguments.size());
        for (const auto& argument : original.arguments) {
            result.arguments.push_back(type(argument, context, where));
        }
        if (is_function_value(result) && std::ranges::all_of(result.arguments, concrete)) {
            return callable_type(result, where);
        }
        if (result.kind == TypeKind::Object && generic_borrow(result.symbol)) {
            const auto referent = result.arguments.empty() ? type(symbol(box_value(result.symbol)).type, context, where)
                                                           : result.arguments.front();
            if (concrete(referent)) return borrow_box(referent, where, context);
            return result;
        }
        if ((result.kind == TypeKind::Object || result.kind == TypeKind::Enum ||
             result.kind == TypeKind::Module || result.kind == TypeKind::Record) &&
            result.symbol < original_symbols_ &&
            !program_.symbols[result.symbol].generics.empty() && !result.arguments.empty() &&
            std::ranges::all_of(result.arguments, concrete)) {
            const auto instance = nominal_instance(result.symbol, result.arguments, where, context);
            return program_.symbols[instance].type;
        }
        return result;
    }

    SymbolId add(IrSymbol item) {
        program_.symbols.push_back(std::move(item));
        return program_.symbols.size() - 1;
    }

    // The `$value` field of the borrow box `layout`, if it is one.
    SymbolId box_value(SymbolId layout) const {
        if (layout >= program_.symbols.size() || program_.symbols[layout].kind != SymbolKind::Class ||
            !is_primitive_reference(program_.symbols[layout].type))
            return no_symbol;
        if (const auto found = box_values_.find(layout); found != box_values_.end()) return found->second;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (program_.symbols[id].owner == layout && program_.symbols[id].kind == SymbolKind::Field &&
                program_.symbols[id].name == "$value") {
                box_values_.emplace(layout, id);
                return id;
            }
        return no_symbol;
    }

    // The box of `&T` in generic code, whose record or type parameter is
    // not concrete; each instance has the box of its type argument.
    bool generic_borrow(SymbolId layout) const {
        const auto value = box_value(layout);
        return value != no_symbol && !concrete(program_.symbols[value].type);
    }

    // The box that borrows `referent`: the one lowering made, or a new one
    // like it, so that one type has one box.
    IrType borrow_box(const IrType& referent, const Span& where, const Context& context) {
        const auto wanted = key(referent);
        if (const auto found = borrow_boxes_.find(wanted); found != borrow_boxes_.end())
            return program_.symbols[found->second].type;
        for (SymbolId id = 0; id < original_symbols_; ++id) {
            const auto value = box_value(id);
            if (value == no_symbol || generic_borrow(id)) continue;
            Context plain{nullptr, nullptr, no_symbol, no_symbol, no_symbol, context.origin, false};
            const auto held = program_.symbols[value].type;
            if (key(held) == wanted || key(type(held, plain, where)) == wanted) {
                borrow_boxes_.emplace(wanted, id);
                return program_.symbols[id].type;
            }
        }
        if (referent.kind != TypeKind::Integer && referent.kind != TypeKind::Float &&
            referent.kind != TypeKind::Bool && referent.kind != TypeKind::String &&
            referent.kind != TypeKind::Char && referent.kind != TypeKind::Record) {
            auto error = Diagnostic(where, "'&' borrows a Boolean, numeric, character, string or record type, and " +
                                               type_text(referent) + " is none of them").with_code("E0428");
            if (!context.origin.span.file.empty()) error.label(context.origin.span, "instantiated here");
            throw error;
        }
        return make_borrow_box(referent);
    }

    IrType make_borrow_box(const IrType& referent) {
        const auto type = make_reference_box(program_, referent, type_text(referent));
        box_values_.erase(type.symbol);
        borrow_boxes_.emplace(key(referent), type.symbol);
        return type;
    }

    // `&T` of a type parameter as the type of a field, a binding or a
    // result: at an instance whose `T` is a record that is E0428, as in code
    // that names the record (Types.md, Records).
    void reject_stored_record_borrow(const IrType& stored, const Span& span, const char* what,
                                     const Context& context) const {
        if (!is_primitive_reference(stored)) return;
        const auto value = box_value(stored.symbol);
        if (value == no_symbol || program_.symbols[value].type.kind != TypeKind::Record) return;
        auto error = Diagnostic(span, "a record is borrowed only by a parameter, and " + stored.name +
                                          " is the type of " + what).with_code("E0428")
                         .label("a stored record borrow");
        if (!context.origin.span.file.empty()) error.label(context.origin.span, "instantiated here");
        throw error.help("take " + stored.name + " as a parameter, or hold a copy of the record");
    }

    // `x = v` through `&T` in generic code replaces what `x` borrows: at an
    // instance whose `T` is a record that is E0402, as it is in code that
    // names the record (Types.md, Records): through a borrow a function
    // assigns a record's `let` components, and the place's owner replaces it.
    void check_generic_borrow_store(const IrNode& node, const IrNode& result, const Context& context) {
        const auto& destination = node.operands.front();
        if (destination.op != IrOp::Field || destination.operands.size() != 1 ||
            !generic_borrow(destination.operands.front().type.symbol) ||
            symbol(destination.symbol).type.kind != TypeKind::TypeParameter)
            return;
        const auto& stored = result.operands.front().type;
        if (stored.kind != TypeKind::Record) return;
        auto error = Diagnostic(destination.span, "a record that '&' borrows is not replaced whole through the borrow")
                         .with_code("E0402")
                         .label("this replaces the " + type_text(stored) + " that the '&' parameter borrows");
        if (!context.origin.span.file.empty()) error.label(context.origin.span, "instantiated here");
        throw error.note("through a borrow, a function assigns the record's 'let' components; the owner of the "
                         "place replaces the record")
            .help("assign the components one by one, or return the new record and let the caller assign it");
    }

    // A copy's attributes (attributes.hpp): types are substituted like the
    // copy's own, and a reference to a member of a generic class, or to a
    // parameter or local of the function being copied, names that member's
    // copy in the instance. A deferred method it names is copied now.
    std::vector<IrAttribute> specialized_attributes(std::vector<IrAttribute> attributes, const Context& context,
                                                    const Span& where) {
        if (attributes.empty()) return attributes;
        for_each_attribute_type(attributes, [&](IrType& item) { item = type(item, context, where); });
        for_each_attribute_symbol(attributes, [&](SymbolId& item) {
            if (context.symbols) {
                if (const auto found = context.symbols->find(item); found != context.symbols->end()) {
                    item = found->second;
                    return;
                }
            }
            if (context.instance != no_symbol && owned_by_generic_class(item))
                item = member_of(item, context.instance);
        });
        return attributes;
    }

    void specialize_attributes(SymbolId id, const Context& context) {
        if (program_.symbols[id].attributes.empty()) return;
        const auto span = program_.symbols[id].span;
        auto attributes = specialized_attributes(program_.symbols[id].attributes, context, span);
        program_.symbols[id].attributes = std::move(attributes);
        specialize_default_variant(id);
    }

    // A parameter's default `Optional<int>.None` names the variant of the
    // generic enum as written. Like a Reference to it in a body, the default
    // names that variant's copy in the enum instance that is the parameter's
    // (already specialized) type. A variant of a non-generic enum stays.
    void specialize_default_variant(SymbolId parameter) {
        if (program_.symbols[parameter].kind != SymbolKind::Parameter) return;
        const auto type = program_.symbols[parameter].type;
        if (type.kind != TypeKind::Enum || type.symbol == no_symbol) return;
        const auto count = program_.symbols[parameter].attributes.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (program_.symbols[parameter].attributes[i].id != AttributeId::ParameterDefaultVariant) continue;
            const auto written = program_.symbols[parameter].attributes[i].value.symbol;
            // A variant of `E` lifted into the default of an `E?`
            // parameter names its copy in the instance of E.
            auto owner = type.symbol;
            if (const auto found = instance_of_.find(type.symbol);
                found != instance_of_.end() && is_library_optional(program_, found->second.first) &&
                found->second.second.size() == 1 && found->second.second.front().kind == TypeKind::Enum &&
                !is_library_optional(program_, program_.symbols[written].owner))
                owner = found->second.second.front().symbol;
            const auto variant = member_of(written, owner);
            program_.symbols[parameter].attributes[i].value.symbol = variant;
        }
    }

    IrType callable_type(const IrType& signature, const Span& span) {
        const auto signature_key = key(signature);
        if (const auto found = callable_types_.find(signature_key); found != callable_types_.end()) {
            return symbol(found->second).type;
        }
        IrSymbol layout{};
        layout.kind = SymbolKind::Class;
        layout.name = "$signature" + std::to_string(callable_types_.size());
        layout.span = span;
        const auto layout_id = add(std::move(layout));
        std::string name = "func(";
        for (std::size_t i = 0; i + 1 < signature.arguments.size(); ++i) {
            name += (i == 0 ? "" : ", ") + display(signature.arguments[i]);
        }
        name += ") -> " + display(signature.arguments.back());
        symbol(layout_id).type = {TypeKind::Object, std::move(name), layout_id, {}};
        instance_depth_[layout_id] = 1 + depth(signature.arguments);
        instance_parts_[layout_id] = add_parts(1, parts(signature.arguments));
        callable_types_.emplace(signature_key, layout_id);

        IrSymbol method{};
        method.kind = SymbolKind::Function;
        method.name = "$invoke";
        method.span = span;
        method.owner = layout_id;
        method.type = signature.arguments.back();
        const auto method_id = add(std::move(method));
        for (std::size_t i = 0; i + 1 < signature.arguments.size(); ++i) {
            IrSymbol parameter{};
            parameter.kind = SymbolKind::Parameter;
            parameter.name = "$arg" + std::to_string(i);
            parameter.span = span;
            parameter.owner = method_id;
            parameter.type = signature.arguments[i];
            const auto id = add(std::move(parameter));
            symbol(method_id).parameters.push_back(id);
        }
        callable_methods_.emplace(layout_id, method_id);
        program_.instances.push_back({layout_id, no_symbol, signature.arguments});
        return symbol(layout_id).type;
    }

    // A type as the source writes it, for the text of an anonymous record
    // type: display(), with an instance of the library optional as `T?`.
    SymbolId nominal_instance(SymbolId generic, const std::vector<IrType>& arguments, const Span& where,
                              const Context& context) {
        check_size(generic, arguments, where, context);
        const auto kind = symbol(generic).type.kind;
        const auto name = key(IrType{kind, "", generic, arguments});
        if (const auto found = instances_.find(name); found != instances_.end()) {
            return found->second;
        }
        IrSymbol copy = program_.symbols[generic];
        // An anonymous record's instance is named by its type's text,
        // `record (x: A, y: B)`, which typeof and to_string print.
        const auto display_name = kind == TypeKind::Record && anonymous_record_name(copy.name)
            ? written(IrType{kind, copy.name, generic, arguments}) : copy.name + display(arguments);
        const Origin origin =
            context.copying ? context.origin : Origin{where, display_name, shown_instance(generic, arguments)};
        check_limits(display_name, 1 + depth(arguments), where, origin);
        check_owner_arguments(display_name, arguments, where, origin, generic);

        copy.name = display_name;
        copy.generics.clear();
        const auto instance = add(std::move(copy));
        symbol(instance).type = {kind, display_name, instance, {}};
        instances_.emplace(name, instance);
        instance_depth_[instance] = 1 + depth(arguments);
        instance_parts_[instance] = add_parts(1, parts(arguments));
        instance_of_[instance] = {generic, arguments};
        program_.instances.push_back({instance, generic, arguments});
        record_instantiation(instance, generic, context);
        if (const auto pointer = pointer_class(program_, instance); pointer != PointerKind::None && !arguments.empty()) {
            program_.pointer_pointees.emplace_back(instance, arguments.front());
            check_pointer_target(pointer, display_name, arguments.front(), where, origin);
        }

        Substitution substitution;
        const auto generics = program_.symbols[generic].generics;
        for (std::size_t i = 0; i < generics.size() && i < arguments.size(); ++i) {
            substitution.emplace(generics[i], arguments[i]);
        }
        Context inner{&substitution, nullptr, no_symbol, instance, instance, origin, true};
        const auto interfaces = program_.symbols[generic].interfaces;
        for (std::size_t interface = 0; interface < interfaces.size(); ++interface) {
            auto concrete_interface = type(interfaces[interface], inner, where);
            symbol(instance).interfaces[interface] = std::move(concrete_interface);
        }
        check_conversions(instance, where, origin);
        // Variants, fields and the non-generic methods that dispatch can reach
        // are copied now so that variant remapping and dispatch can find
        // them. Other methods of a class are copied when first referenced, so
        // a method whose signature names a larger instance of its own class
        // (Sequence<T>.enumerate() -> Sequence<[int, T]>) instantiates that
        // class only when the program calls it.
        instance_origin_[instance] = origin;
        std::set<std::string> dispatched;
        if (kind == TypeKind::Object && symbol(generic).kind == SymbolKind::Class) {
            std::set<SymbolId> seen;
            for (const auto& interface : symbol(instance).interfaces) {
                interface_methods(interface.symbol, dispatched, seen);
            }
            for (auto base = symbol(generic).base; base != no_symbol; base = symbol(base).base) {
                for (const auto& interface : symbol(base).interfaces) {
                    interface_methods(interface.symbol, dispatched, seen);
                }
            }
        }
        for (const auto member : members_[generic]) {
            // A copy: creating instances appends to the symbol table.
            const IrSymbol item = program_.symbols[member];
            if (item.kind == SymbolKind::Variant) {
                IrSymbol variant = item;
                variant.owner = instance;
                variant.type = symbol(instance).type;
                for (auto& payload : variant.payload_types) {
                    payload = type(payload, inner, item.span);
                }
                member_map_[instance][member] = add(std::move(variant));
            } else if (item.kind == SymbolKind::Field ||
                       (kind == TypeKind::Module && item.kind == SymbolKind::Global)) {
                IrSymbol field = item;
                field.owner = instance;
                field.type = type(item.type, inner, item.span);
                reject_stored_record_borrow(field.type, item.span, "a field", inner);
                member_map_[instance][member] = add(std::move(field));
            } else if (item.kind == SymbolKind::Function && item.generics.empty()) {
                if (deferrable(item, instance, dispatched)) {
                    deferred_[instance].insert(member);
                } else {
                    member_map_[instance][member] = clone_function(member, instance, substitution, item.name, inner);
                }
            }
        }
        // Every eager member exists now, so links between members resolve.
        specialize_attributes(instance, inner);
        std::vector<SymbolId> copies;
        for (const auto& [member, copy] : member_map_[instance]) copies.push_back(copy);
        for (const auto copy : copies) {
            specialize_overload_group(copy, instance);
            specialize_attributes(copy, inner);
            for (const auto parameter : std::vector<SymbolId>(symbol(copy).parameters))
                specialize_attributes(parameter, inner);
        }
        if (const auto body = body_of_.find(generic); body != body_of_.end()) {
            work_.push_back({body->second, instance, substitution, {}, generic, instance, origin});
        }
        return instance;
    }

    SymbolId clone_function(SymbolId original, SymbolId owner, const Substitution& substitution, std::string name,
                            const Context& context) {
        const IrSymbol declaration = program_.symbols[original];
        IrSymbol copy = declaration;
        copy.name = std::move(name);
        copy.owner = owner;
        copy.generics.clear();
        copy.parameters.clear();
        Context inner{&substitution, nullptr, no_symbol, owner, context.instance, context.origin, true};
        copy.type = type(declaration.type, inner, declaration.span);
        reject_stored_record_borrow(copy.type, declaration.span, "a result", inner);
        const auto parameters = declaration.parameters;
        const auto function = add(std::move(copy));
        function_origin_[function] = context.origin;
        Work item{0, function, substitution, {}, original, context.instance, context.origin};
        for (const auto parameter : parameters) {
            IrSymbol cloned = program_.symbols[parameter];
            cloned.owner = function;
            cloned.type = type(cloned.type, inner, cloned.span);
            const auto id = add(std::move(cloned));
            symbol(function).parameters.push_back(id);
            item.symbols[parameter] = id;
        }
        Context links = inner;
        links.symbols = &item.symbols;
        specialize_attributes(function, links);
        for (const auto parameter : std::vector<SymbolId>(symbol(function).parameters))
            specialize_attributes(parameter, links);
        if (const auto body = body_of_.find(original); body != body_of_.end()) {
            item.body = body->second;
            work_.push_back(std::move(item));
        }
        return function;
    }

    // The instance of a generic function or method for `arguments`, owned by
    // `owner`: the class instance for a method of a generic class, otherwise
    // the declaration's own owner.
    SymbolId function_instance(SymbolId generic, SymbolId owner, const std::vector<IrType>& arguments,
                               const Span& where, const Context& context) {
        check_size(generic, arguments, where, context);
        const auto name = "F" + std::to_string(generic) + "@" + std::to_string(owner) +
                          key(IrType{TypeKind::Callable, "", no_symbol, arguments});
        if (const auto found = instances_.find(name); found != instances_.end()) {
            return found->second;
        }
        const auto display_name = program_.symbols[generic].name + display(arguments);
        const Origin origin = context.copying
                                  ? context.origin
                                  : Origin{where, display_name, shown_instance(generic, arguments)};
        check_limits(display_name, depth(arguments), where, origin);
        check_owner_arguments(display_name, arguments, where, origin);
        Substitution substitution;
        if (const auto found = instance_of_.find(owner); found != instance_of_.end()) {
            const auto& class_generics = program_.symbols[found->second.first].generics;
            for (std::size_t i = 0; i < class_generics.size(); ++i) {
                substitution.emplace(class_generics[i], found->second.second[i]);
            }
        }
        const auto generics = program_.symbols[generic].generics;
        for (std::size_t i = 0; i < generics.size() && i < arguments.size(); ++i) {
            substitution.emplace(generics[i], arguments[i]);
        }
        Context inner = context;
        inner.origin = origin;
        inner.instance = instance_of_.contains(owner) ? owner : no_symbol;
        const auto function = clone_function(generic, owner, substitution, display_name, inner);
        if (module_intrinsic(program_, generic, "inject")) {
            if (!injection_target(program_, arguments))
                throw Diagnostic(where, "Std.Modules.inject requires an injectable module handle").with_code("E0418");
            injections_.emplace(function, arguments.front().symbol);
        }
        record_instantiation(function, generic, context);
        instances_.emplace(name, function);
        return function;
    }

    // The copy of `member` in a class instance, or `member` itself when its
    // owner is not generic. A deferred method is copied on first use.
    SymbolId member_of(SymbolId member, SymbolId instance) {
        if (const auto found = member_map_.find(instance); found != member_map_.end()) {
            if (const auto copy = found->second.find(member); copy != found->second.end()) {
                return copy->second;
            }
        }
        if (const auto deferred = deferred_.find(instance);
            deferred != deferred_.end() && deferred->second.erase(member) != 0) {
            const auto& [generic, arguments] = instance_of_.at(instance);
            Substitution substitution;
            const auto& generics = program_.symbols[generic].generics;
            for (std::size_t i = 0; i < generics.size() && i < arguments.size(); ++i) {
                substitution.emplace(generics[i], arguments[i]);
            }
            Context inner{&substitution, nullptr, no_symbol, instance, instance, instance_origin_.at(instance), true};
            const auto name = program_.symbols[member].name;
            const auto copy = clone_function(member, instance, substitution, name, inner);
            member_map_[instance][member] = copy;
            specialize_overload_group(copy, instance);
            return copy;
        }
        return member;
    }

    void specialize_overload_group(SymbolId function, SymbolId instance) {
        const auto group = symbol(function).overload_group;
        if (group == no_symbol) return;
        const auto specialized = member_of(group, instance);
        symbol(function).overload_group = symbol(specialized).owner == instance ? specialized : no_symbol;
    }

    // Whether a method of a class instance can be copied on first use: it
    // is not a constructor, destructor, override, interface implementation,
    // or compiler-generated member, so no dispatch reaches it by name.
    bool deferrable(const IrSymbol& method, SymbolId instance, const std::set<std::string>& dispatched) const {
        if (program_.symbols[instance].type.kind != TypeKind::Object) {
            return false;
        }
        const auto generic = instance_of_.at(instance).first;
        if (program_.symbols[generic].kind != SymbolKind::Class) {
            return false;
        }
        return method.overrides == no_symbol && method.name != "init" && method.name != "deinit" &&
               !method.name.starts_with("$") && !dispatched.contains(method.name);
    }

    // The method names of an interface and of the interfaces it extends.
    void interface_methods(SymbolId interface, std::set<std::string>& names, std::set<SymbolId>& seen) const {
        auto declaration = interface;
        if (const auto found = instance_of_.find(interface); found != instance_of_.end()) {
            declaration = found->second.first;
        }
        if (declaration == no_symbol || !seen.insert(declaration).second) {
            return;
        }
        if (const auto found = members_.find(declaration); found != members_.end()) {
            for (const auto member : found->second) {
                if (program_.symbols[member].kind == SymbolKind::Function) {
                    names.insert(program_.symbols[member].name);
                }
            }
        }
        for (const auto& base : program_.symbols[declaration].interfaces) {
            interface_methods(base.symbol, names, seen);
        }
    }

    bool owned_by_generic_class(SymbolId member) const {
        if (member == no_symbol || member >= original_symbols_) {
            return false;
        }
        const auto owner = program_.symbols[member].owner;
        return owner != no_symbol && owner < original_symbols_ &&
               (class_or_interface(program_.symbols[owner].kind) ||
                program_.symbols[owner].kind == SymbolKind::Module) && !program_.symbols[owner].generics.empty();
    }

    // Whether a specialized type names a managed pointer, as
    // contains_pointer_type does before specialization: an instance of a
    // generic class or enum, `Optional<T>` included, keeps its type
    // arguments in its instance record, not in the type.
    bool holds_pointer(const IrType& item) const {
        if (contains_pointer_type(program_, item) || std::ranges::any_of(item.arguments, [&](const IrType& argument) {
                return holds_pointer(argument);
            }))
            return true;
        if (item.kind != TypeKind::Object && item.kind != TypeKind::Enum) return false;
        return std::ranges::any_of(program_.instances, [&](const IrInstance& instance) {
            return instance.instance == item.symbol && instance.generic != no_symbol &&
                   std::ranges::any_of(instance.arguments, [&](const IrType& argument) { return holds_pointer(argument); });
        });
    }

    std::vector<IrNode> region(const std::vector<IrNode>& nodes, Context& context) {
        std::vector<IrNode> result;
        result.reserve(nodes.size());
        for (const auto& node : nodes) {
            result.push_back(rewrite(node, context));
        }
        return result;
    }

    IrNode rewrite(const IrNode& node, Context& context) {
        IrNode result;
        result.op = node.op;
        result.span = node.span;
        result.text = node.text;
        result.symbol = node.symbol;
        result.poll = node.poll;
        // `scope (name)` introduces the local that carries the scope's
        // identity, and its body reads it. The instance gets its own copy
        // before the body is rewritten, as an Initialize gives one to a
        // declared local.
        if (node.op == IrOp::TaskScope && node.symbol != no_symbol && context.original != no_symbol &&
            context.symbols && program_.symbols[node.symbol].kind == SymbolKind::Local &&
            program_.symbols[node.symbol].owner == context.original && !context.symbols->contains(node.symbol)) {
            IrSymbol local = program_.symbols[node.symbol];
            local.owner = context.owner;
            local.type = type(local.type, context, local.span);
            local.attributes = specialized_attributes(std::move(local.attributes), context, local.span);
            const auto copy = add(std::move(local));
            (*context.symbols)[node.symbol] = copy;
        }
        result.operands = region(node.operands, context);
        result.body = region(node.body, context);
        result.alternative = region(node.alternative, context);
        if (default_copies_.contains(context.owner)) check_default_receiver(node, result, context);
        result.type = type(node.type, context, node.span);
        for (const auto& argument : node.type_arguments) {
            result.type_arguments.push_back(type(argument, context, node.span));
        }
        // `==` on a type parameter compares as `==` on its argument does
        // (Types.md, Equality), so an argument that holds a part `==` does
        // not compare (uncompared_part) is refused at the instance that
        // makes it: E0413 names each type argument and the instantiation.
        // A generic whose body has no source here (read from a .nir) is
        // reported at the instantiation.
        if (node.op == IrOp::ValueEquals && node.text == "==" && context.substitution && !result.operands.empty())
            if (const auto part = uncompared_part(program_, result.operands.front().type)) {
                const auto& compared = result.operands.front().type;
                const auto name = uncompared_part_name(program_, *part);
                const bool readable = SourceMap::global().find(node.span.file) != nullptr;
                const auto& call = context.origin.span;
                auto error = Diagnostic(readable || call.file.empty() ? node.span : call,
                                        "operator '==' is not defined for " + bounded(written(compared)))
                                 .with_code("E0413")
                                 .label(readable ? "compared here as '==' on the type argument, which holds " + name
                                                 : "instantiates a generic that compares " +
                                                       bounded(written(compared)) + " with '=='");
                std::vector<SymbolId> parameters;
                const auto collect = [&](const auto& self, const IrType& item) -> void {
                    if (item.kind == TypeKind::TypeParameter &&
                        std::ranges::find(parameters, item.symbol) == parameters.end())
                        parameters.push_back(item.symbol);
                    for (const auto& argument : item.arguments) self(self, argument);
                };
                for (const auto& operand : node.operands) collect(collect, operand.type);
                for (const auto parameter : parameters)
                    if (const auto found = context.substitution->find(parameter);
                        found != context.substitution->end() && parameter < program_.symbols.size())
                        error.note("'" + program_.symbols[parameter].name + "' is " + bounded(written(found->second)) +
                                   " here, and '==' does not compare " + name);
                if (readable) label_instantiation(error, named_origin(context.origin));
                error.help("compare with 'a.equals(b)' in the generic code, or instantiate it with a type that '==' "
                           "compares");
                throw error;
            }
        const bool native_object_carrier = node.op == IrOp::ScopedValue && result.body.size() == 1;
        const bool native_text_carrier = node.op == IrOp::ValueText && result.operands.size() == 1;
        if (node.text == native_argument_packing && (native_object_carrier || native_text_carrier)) {
            const auto& argument = (native_object_carrier ? result.body.front() : result.operands.front()).type;
            if (holds_pointer(argument)) {
                auto error = Diagnostic(node.span, "a managed pointer is not a native value in Std.DynamicForeign")
                    .with_code("E0403");
                label_instantiation(error, named_origin(context.origin));
                throw error;
            }
            if (native_object_carrier) return std::move(result.body.front());
            if (argument.kind == TypeKind::Any) {
                // Keep evaluation of the erased operand, then fail before packing.
                auto evaluated = node_at(IrOp::Discard, {}, node.span);
                evaluated.operands.push_back(std::move(result.operands.front()));
                auto failure = native_argument_failure(result.type, node.span);
                failure.body.insert(failure.body.begin(), std::move(evaluated));
                return failure;
            }
            // The late guard checks erased classes destined for Text.
            if (argument.kind != TypeKind::Object || is_primitive_reference(argument))
                result.text.clear();
        }
        // A function value has become an object layout of a callable type,
        // which an any does not take for a reference.
        const auto function_layout = [&](const IrType& item) {
            if (item.kind != TypeKind::Object) return false;
            for (auto scope = item.symbol; scope != no_symbol && scope < program_.symbols.size();
                 scope = program_.symbols[scope].base)
                if (callable_methods_.contains(scope)) return true;
            return false;
        };
        if (node.op == IrOp::AnyPack && !result.operands.empty() &&
            (!any_holdable(result.operands.front().type) || function_layout(result.operands.front().type))) {
            // What an `any` holds is checked on the specialized program
            // (docs/design/Matching030.md, E0492).
            const auto& packed = result.operands.front().type;
            // A T? packed into any? packs T, the payload projected from the
            // T?, which is an optional where T is instantiated with one
            // (Types.md, The type any); a T packed into any is one too.
            const auto optional = library_optional_payload(program_, packed.symbol);
            const auto shown = optional ? type_text(*optional) + "?" : type_text(packed);
            const auto& operand = result.operands.front();
            const bool lifted = optional && operand.op == IrOp::EnumProject && !operand.operands.empty() &&
                                library_optional_payload(program_, operand.operands.front().type.symbol);
            const auto title = lifted ? "a value of type " + bounded(shown + "?") + " cannot be held in any?"
                                      : "a value of type " + bounded(shown) + " cannot be held in any";
            auto error = Diagnostic(node.span, title).with_code("E0492").label("packed here in a generic body");
            label_instantiation(error, named_origin(context.origin));
            if (lifted) {
                error.note("an any is never absent: a T? packs into any? only when T is not itself optional, and here "
                           "T is " + bounded(shown));
                error.help("instantiate the function with the payload type, or remove a layer with '?" "?' first");
            } else if (optional) {
                error.note("an any is never absent, and here T is " + bounded(shown) + ", which may be absent");
                error.help("instantiate the function with the payload type, or take a T? and return any?");
            } else {
                error.help("hold it in a class and pack the reference");
            }
            throw error;
        }
        if (node.op == IrOp::VirtualCall && node.symbol < program_.symbols.size() &&
            !result.operands.empty()) {
            const auto& called = symbol(node.symbol);
            const auto pointer = pointer_class(program_, called.owner);
            if ((pointer == PointerKind::Const && called.name == "read") ||
                (pointer == PointerKind::Mutable && called.name == "as_const") ||
                (pointer == PointerKind::Locked && called.name == "read")) {
                const auto& receiver = result.operands.front().type;
                const auto instance = instance_of_.find(receiver.symbol);
                if (instance != instance_of_.end() && !instance->second.second.empty()) {
                    const auto& stored = instance->second.second.front();
                    if (const auto problem = mutable_part(program_, stored)) {
                        auto error = Diagnostic(node.span, pointer == PointerKind::Locked
                                                               ? "a LockedPointer can read only a deeply immutable value"
                                                               : "a ConstPointer can read only a deeply immutable value")
                            .with_code("E0580")
                            .label("the pointer would expose a mutable " + bounded(type_text(stored)));
                        if (problem->span) error.label(*problem->span, problem->text);
                        if (context.copying) label_instantiation(error, named_origin(context.origin));
                        throw error;
                    }
                }
            }
        }
        // Only a class instance can be destroyed through another handle, so
        // only it needs a private storage handle; an array or list target
        // is kept as it is.
        if (node.op == IrOp::RetainObjectStorage && !result.operands.empty() &&
            (result.type.kind != TypeKind::Object || is_primitive_reference(result.type)))
            return std::move(result.operands.front());
        if (node.op == IrOp::Reflect) {
            // What Std.Reflect can hold and proxy is checked on the specialized
            // types (docs/design/Reflect030.md, E1300 and E1301), at the call
            // that instantiated the library function when there is one.
            const auto at = context.origin.span.file.empty() ? node.span : context.origin.span;
            // `pack` and `ordinal` put their operand in an any, which never
            // holds a function value: E0492, as `let a: any = f` is, at the
            // program's call that reached them through a type parameter.
            if ((node.text == "pack" || node.text == "ordinal") && !result.operands.empty()) {
                const auto& held = result.operands.front().type;
                if (held.kind == TypeKind::Callable || function_layout(held)) {
                    auto error = Diagnostic(at, "a value of type " + bounded(type_text(held)) +
                                                    " cannot be held in any")
                        .with_code("E0492").label("a function value reaches Std.Reflect's any through this call");
                    error.note("Std.Reflect would hold a function value in an any, which does not hold one");
                    error.help("hold the function in a class and reflect the reference");
                    throw error;
                }
            }
            if (node.text == "pack" || node.text == "unpack") {
                std::vector<IrType> held;
                for (const auto& operand : result.operands) held.push_back(operand.type);
                for (const auto& argument : result.type_arguments) held.push_back(argument);
                for (const auto& item : held) {
                    const auto problem = reflection_hold_problem(program_, item);
                    if (!problem) continue;
                    throw Diagnostic(at, *problem + " cannot be held by a Std.Reflect dynamic value")
                        .with_code("E1301").label("reflects a value of type " + bounded(type_text(item)))
                        .help("reflect a value that can be copied out of its scope; copy an array into a list");
                }
            }
            if (node.text == "proxy" && !result.type_arguments.empty()) {
                const auto& face = result.type_arguments.front();
                if (const auto problem = reflection_proxy_problem(program_, face))
                    throw Diagnostic(at, "the type " + bounded(type_text(face)) + " cannot be proxied")
                        .with_code("E1300")
                        .label(*problem).help("proxy an interface whose requirements are non-generic instance methods");
            }
        }
        if (node.op == IrOp::Store && node.operands.size() == 2) check_generic_borrow_store(node, result, context);
        if (node.op == IrOp::CallClosure) {
            result.op = IrOp::VirtualCall;
            result.symbol = callable_methods_.at(result.operands.front().type.symbol);
            return result;
        }
        if (node.op == IrOp::MakeClosure) {
            const auto generic = symbol(node.symbol).owner;
            const auto layout = result.type_arguments.empty()
                ? generic : nominal_instance(generic, result.type_arguments, node.span, context);
            const auto base = result.type.symbol;
            symbol(layout).base = base;
            const auto method = callable_methods_.at(base);
            for (const auto member : members_[generic]) {
                if (symbol(member).name == "$invoke") {
                    symbol(member_of(member, layout)).overrides = method;
                    break;
                }
            }
            result.op = IrOp::Allocate;
            result.symbol = member_of(node.symbol, layout);
            result.type_arguments.clear();
            return result;
        }
        if (node.symbol == no_symbol) {
            return result;
        }
        if (context.symbols) {
            if (const auto found = context.symbols->find(node.symbol); found != context.symbols->end()) {
                result.symbol = found->second;
                return result;
            }
        }
        switch (node.op) {
        case IrOp::ConformanceCall:
            // docs/design/Records030.md: the direct call of the implementation
            // for the type the call now goes through, once it is concrete.
            if (concrete(result.type_arguments.front())) {
                result.op = IrOp::Call;
                result.symbol = implementation(node.symbol, result.type_arguments.front(), node.span);
                result.type_arguments.clear();
            }
            break;
        case IrOp::Reference:
        case IrOp::EnumConstruct:
            if (result.type.kind == TypeKind::ModuleHandle && module_parameter(program_, node.symbol)) {
                result.symbol = context.substitution->at(node.symbol).symbol;
            } else if (result.type.kind == TypeKind::Module &&
                       (module_parameter(program_, node.symbol) || !node.type.arguments.empty())) {
                result.symbol = result.type.symbol;
            } else if (result.type.kind == TypeKind::Enum) {
                result.symbol = member_of(node.symbol, result.type.symbol);
            }
            break;
        case IrOp::EnumProject:
            if (!result.operands.empty()) {
                result.symbol = member_of(node.symbol, result.operands.front().type.symbol);
            }
            break;
        case IrOp::Initialize:
            if (context.original != no_symbol && context.symbols &&
                program_.symbols[node.symbol].kind == SymbolKind::Local &&
                program_.symbols[node.symbol].owner == context.original) {
                IrSymbol local = program_.symbols[node.symbol];
                local.owner = context.owner;
                local.type = type(local.type, context, local.span);
                reject_stored_record_borrow(local.type, local.span, "a binding", context);
                local.attributes = specialized_attributes(std::move(local.attributes), context, local.span);
                result.symbol = add(std::move(local));
                (*context.symbols)[node.symbol] = result.symbol;
            } else if (owned_by_generic_class(node.symbol)) {
                result.symbol = member_of(node.symbol, context.instance);
            }
            break;
        case IrOp::Load:
            if (!result.operands.empty() && result.operands.front().type.kind == TypeKind::Module &&
                owned_by_generic_class(node.symbol))
                result.symbol = member_of(node.symbol, result.operands.front().type.symbol);
            break;
        case IrOp::Field:
            if (owned_by_generic_class(node.symbol) && !result.operands.empty()) {
                result.symbol = member_of(node.symbol, result.operands.front().type.symbol);
            } else if (generic_borrow(symbol(node.symbol).owner) && !result.operands.empty()) {
                // `$value` of `&T`: the field of the box its instance has.
                if (const auto value = box_value(result.operands.front().type.symbol); value != no_symbol)
                    result.symbol = value;
            }
            break;
        case IrOp::ReferencePlace: {
            const auto* place = &result.operands.front();
            while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
            // A borrow of an element or of a record's component names no
            // binding; its place is what it borrows.
            const bool view = place->op == IrOp::Index ||
                (place->op == IrOp::Field && place->operands.size() == 1 &&
                 place->operands.front().type.kind == TypeKind::Record);
            result.symbol = view ? no_symbol : place->symbol;
            break;
        }
        case IrOp::Receiver:
        case IrOp::Destroy:
            if (node.op == IrOp::Receiver && default_copies_.contains(context.owner) &&
                node.symbol < program_.symbols.size() && symbol(node.symbol).kind == SymbolKind::Interface) {
                // An interface default copied into a record: its receiver is
                // the record.
                result.symbol = context.instance;
                result.type = symbol(context.instance).type;
                break;
            }
            if (node.symbol < original_symbols_ && !program_.symbols[node.symbol].generics.empty()) {
                result.symbol = node.op == IrOp::Receiver ? context.instance : result.operands.front().type.symbol;
            }
            break;
        case IrOp::Allocate:
            if (owned_by_generic_class(node.symbol)) {
                result.symbol = member_of(node.symbol, result.type.symbol);
            }
            break;
        case IrOp::Call:
        case IrOp::VirtualCall: {
            auto target = node.symbol;
            SymbolId owner = program_.symbols[target].owner;
            if (const auto copies = module_defaults_.find(target);
                copies != module_defaults_.end() && !result.operands.empty()) {
                // The default is generic both in its own arguments and
                // in the receiver's associated types. Pick the concrete
                // copy when known. An inherited call that still has an
                // open receiver dispatches among the specialized copies.
                const auto receiver = result.operands.front().type.symbol;
                for (const auto copy : copies->second) {
                    const auto provider = symbol(copy).owner;
                    if (module_derives(program_, receiver, provider)) {
                        target = copy;
                        owner = provider;
                        break;
                    }
                    if (module_derives(program_, provider, receiver))
                        function_instance(copy, provider, result.type_arguments, node.span, context);
                }
            }
            if (owned_by_generic_class(target) && node.op == IrOp::VirtualCall && !result.operands.empty()) {
                if (symbol(owner).kind == SymbolKind::Interface) {
                    // The receiver's instance of the interface. A class may
                    // conform to several instances of Convertible<T>, whose
                    // requirements differ by result: the call's type selects
                    // one.
                    std::vector<SymbolId> instances;
                    for (const auto& view : nominal_views(program_, result.operands.front().type)) {
                        const auto instance = instance_of_.find(view.symbol);
                        if (instance != instance_of_.end() && instance->second.first == owner &&
                            std::ranges::find(instances, view.symbol) == instances.end())
                            instances.push_back(view.symbol);
                    }
                    if (!instances.empty()) owner = instances.front();
                    if (instances.size() > 1 && program_.symbols[target].generics.empty()) {
                        for (const auto instance : instances) {
                            if (symbol(member_of(target, instance)).type == result.type) {
                                owner = instance;
                                break;
                            }
                        }
                    }
                } else {
                    owner = result.operands.front().type.symbol;
                }
            }
            if (!program_.symbols[target].generics.empty()) {
                result.symbol = function_instance(target, owner, result.type_arguments, node.span, context);
                result.type_arguments.clear();
            } else if (owned_by_generic_class(target)) {
                result.symbol = member_of(target, owner);
            }
            if (!result.operands.empty() && result.operands.front().type.kind == TypeKind::Record) {
                const auto copy = record_default(result.operands.front().type.symbol, result.symbol, node.span, context);
                if (copy != no_symbol) result.symbol = copy;
            }
            break;
        }
        default:
            break;
        }
        return result;
    }

    // The function that implements static requirement `requirement` for
    // `type`: the one whose static.implements names the requirement and the
    // type, or the nearest base of a class type that has one. A class
    // instance is looked up as its generic class.
    SymbolId implementation(SymbolId requirement, const IrType& type, const Span& span) {
        if (!implementations_built_) {
            implementations_built_ = true;
            for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                for (const auto* attribute : find_attributes(program_.symbols[id], AttributeId::StaticImplements)) {
                    const auto& items = attribute->value.items;
                    implementations_.emplace(std::pair{items[0].symbol, key(items[1].type)}, id);
                }
            }
        }
        const auto lookup = [&](const IrType& item) -> SymbolId {
            const auto found = implementations_.find({requirement, key(item)});
            return found == implementations_.end() ? no_symbol : found->second;
        };
        if (type.kind == TypeKind::Object) {
            std::set<SymbolId> seen;
            for (auto cls = type.symbol; cls < program_.symbols.size() && seen.insert(cls).second;
                 cls = program_.symbols[cls].base) {
                auto generic = cls;
                if (const auto instance = instance_of_.find(cls); instance != instance_of_.end())
                    generic = instance->second.first;
                if (const auto found = lookup(program_.symbols[generic].type); found != no_symbol) return found;
            }
        } else if (const auto found = lookup(type); found != no_symbol) {
            return found;
        }
        throw Diagnostic(span, "no implementation of the static requirement '" + program_.symbols[requirement].name +
                                   "' for " + display(type)).with_code("E0899");
    }

    void check_type(const IrType& type, const std::string& where) const {
        if (!concrete(type)) {
            throw std::logic_error("specialization left a type parameter in " + where);
        }
    }

    void check_nodes(const std::vector<IrNode>& nodes, const std::string& where) const {
        for (const auto& node : nodes) {
            check_type(node.type, where);
            // A type test names its target, and a typed scheduler operation its
            // element type, as a concrete type argument.
            if (node.op == IrOp::SchedulerCall || node.op == IrOp::TypeOf || node.op == IrOp::Reflect ||
                node.op == IrOp::Fail) {
                for (const auto& argument : node.type_arguments) check_type(argument, where);
            } else if (!node.type_arguments.empty() && node.op != IrOp::ClassIs) {
                throw std::logic_error("specialization left type arguments in " + where);
            }
            check_nodes(node.operands, where);
            check_nodes(node.body, where);
            check_nodes(node.alternative, where);
        }
    }

    void check_result() const {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (id >= original_symbols_ || !in_template(id)) {
                check_type(program_.symbols[id].type, "symbol " + program_.symbols[id].name);
                for (const auto& payload : program_.symbols[id].payload_types) {
                    check_type(payload, "payload of " + program_.symbols[id].name);
                }
                for (const auto& interface : program_.symbols[id].interfaces) {
                    check_type(interface, "interface of " + program_.symbols[id].name);
                }
            }
        }
        for (const auto& body : program_.bodies) {
            if (body.owner >= original_symbols_ || !in_template(body.owner)) {
                check_nodes(body.instructions, "the body of " + program_.symbols[body.owner].name);
            }
        }
    }

    // Records (Types.md, Records): a record gets the default members of the
    // interfaces it implements by specialization, with no interface value.
    // A call of an interface member on a record whose own members do not
    // include it runs the most specific default of that name among the
    // record's interfaces, as dispatch would for a class, copied into the
    // record with the record as its receiver. The copy is made once per
    // record and default, before its body is copied, so defaults that call
    // one another end.
    SymbolId record_default(SymbolId record, SymbolId called, const Span& span, const Context& context) {
        if (!record_declaration(program_, record) || called >= program_.symbols.size()) return no_symbol;
        const auto& wanted = symbol(called);
        const auto owner = wanted.owner;
        if (wanted.kind != SymbolKind::Function || owner >= program_.symbols.size() ||
            symbol(owner).kind != SymbolKind::Interface)
            return no_symbol;
        const auto name = wanted.name;
        const auto arity = wanted.parameters.size();
        const auto functions = [&](SymbolId scope) {
            std::vector<SymbolId> found;
            for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                const auto& item = program_.symbols[id];
                if (item.owner == scope && item.kind == SymbolKind::Function && item.name == name &&
                    item.parameters.size() == arity && !default_copies_.contains(id))
                    found.push_back(id);
            }
            return found;
        };
        if (const auto found = record_defaults_.find({record, called}); found != record_defaults_.end())
            return found->second;
        // The record's own member runs; the eraser calls it directly.
        if (!functions(record).empty()) {
            record_defaults_.emplace(std::pair{record, called}, no_symbol);
            return no_symbol;
        }
        // The candidates: each interface of the record that has a default of
        // that name; the one that derives from every other is chosen.
        std::vector<SymbolId> candidates;
        for (const auto& view : nominal_views(program_, symbol(record).type)) {
            if (view.kind != TypeKind::Object || symbol(view.symbol).kind != SymbolKind::Interface) continue;
            for (const auto function : functions(view.symbol))
                if (symbol(function).has_body) candidates.push_back(function);
        }
        SymbolId chosen = no_symbol;
        for (const auto candidate : candidates) {
            const auto views = nominal_views(program_, symbol(symbol(candidate).owner).type);
            if (std::ranges::all_of(candidates, [&](SymbolId other) {
                    return std::ranges::any_of(views, [&](const IrType& view) {
                        return view.symbol == symbol(other).owner;
                    });
                })) {
                chosen = candidate;
                break;
            }
        }
        if (chosen == no_symbol) return no_symbol;
        // The declaration to copy, and the type arguments of the interface
        // instance that owns it (an interface declares no generic method).
        auto original = chosen;
        Substitution substitution;
        if (const auto instance = instance_of_.find(symbol(chosen).owner); instance != instance_of_.end()) {
            const auto& [generic, arguments] = instance->second;
            const auto& generics = program_.symbols[generic].generics;
            for (std::size_t i = 0; i < generics.size() && i < arguments.size(); ++i)
                substitution.emplace(generics[i], arguments[i]);
            for (const auto& [member, copy] : member_map_[symbol(chosen).owner])
                if (copy == chosen) original = member;
        }
        // A copy made from code that is itself a copy keeps that chain's
        // start; otherwise the call is where the copy is needed.
        const auto origin = context.copying ? context.origin : Origin{span, name};
        Context inner{&substitution, nullptr, no_symbol, record, record, origin, true};
        const auto copy = clone_function(original, record, substitution, name, inner);
        record_defaults_.emplace(std::pair{record, called}, copy);
        default_copies_.insert(copy);
        default_origin_.emplace(copy, original);
        default_calls_.emplace(copy, std::pair{span, context.copying ? context.origin.span : Span{}});
        return copy;
    }

    // In a default copied into a record, the receiver is the record, a value:
    // the copy may call members on it, but may not use it as a value of the
    // interface, which no record is converted to (E0596).
    // Every position is checked, a region's (a selection's arm, a scoped
    // value's result) as well as an operand.
    void check_default_receiver(const IrNode& node, const IrNode& result, const Context& context) const {
        std::vector<const IrNode*> parts;
        for (const auto* region : {&result.operands, &result.body, &result.alternative})
            for (const auto& part : *region) parts.push_back(&part);
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& operand = *parts[i];
            if (operand.op != IrOp::Receiver || operand.type.kind != TypeKind::Record) continue;
            if (i == 0 && !result.operands.empty() && (node.op == IrOp::Call || node.op == IrOp::VirtualCall) &&
                node.symbol < program_.symbols.size()) {
                const auto& called = program_.symbols[node.symbol];
                const auto owner = called.owner;
                if (owner < program_.symbols.size() && program_.symbols[owner].kind == SymbolKind::Interface) continue;
                if ((called.name == "to_string" || called.name == "hash_code") && result.operands.size() == 1) continue;
            }
            const auto& record = program_.symbols[context.instance];
            const auto& original = program_.symbols[default_origin_.at(context.owner)];
            const auto& interface = program_.symbols[original.owner];
            auto error = Diagnostic(operand.span, "the default member '" + original.name + "' of '" + interface.name +
                                                      "' uses its receiver as a value, and the record '" + record.name +
                                                      "' is not converted to '" + interface.name + "'")
                .with_code("E0596")
                .label("the receiver is used here other than to call one of its members");
            // The call that needed the copy, and, when it is in generic code,
            // where the program instantiated that code.
            const auto& [call, instantiated] = default_calls_.at(context.owner);
            if (!call.file.empty()) error.label(call, "the default is called on '" + record.name + "' here");
            if (!instantiated.file.empty() && (instantiated.file != call.file || instantiated.offset != call.offset))
                error.label(instantiated, "instantiated here");
            error.note("a record gets an interface's default member as a copy whose receiver is the record");
            error.help("declare '" + original.name + "' in '" + record.name + "', or declare '" + record.name +
                       "' as a class");
            throw error;
        }
    }

public:
    // Where the program instantiated each instance and copied body: the
    // start of its chain of instantiations.
    const std::map<SymbolId, Span>& instantiation_sites() const { return sites_; }
    const std::map<SymbolId, SymbolId>& injections() const { return injections_; }

private:
    std::map<SymbolId, Span> sites_;
    std::map<SymbolId, SymbolId> injections_;
    IrProgram& program_;
    SpecializationLimits limits_;
    const std::size_t original_symbols_;
    const std::size_t original_bodies_;
    std::map<SymbolId, std::vector<SymbolId>> members_;
    std::map<SymbolId, std::size_t> body_of_;
    std::map<SymbolId, std::vector<SymbolId>> module_defaults_;
    std::map<std::string, SymbolId> instances_;
    // Borrow boxes: each box's `$value`, and the box of each borrowed type.
    mutable std::map<SymbolId, SymbolId> box_values_;
    std::map<std::string, SymbolId> borrow_boxes_;
    std::map<SymbolId, std::size_t> instance_depth_;
    // The parts of each instance's type: itself and its type arguments at
    // any depth, an instance among them by its own count.
    std::map<SymbolId, std::size_t> instance_parts_;
    // For each instance: its generic, and the instance whose copy created
    // it (no_symbol from non-generic code).
    std::map<SymbolId, std::pair<SymbolId, SymbolId>> instantiated_by_;
    std::map<SymbolId, std::pair<SymbolId, std::vector<IrType>>> instance_of_;
    std::map<SymbolId, std::map<SymbolId, SymbolId>> member_map_;
    // Methods of class instances not copied yet, and where each instance's
    // chain of instantiations started.
    std::map<SymbolId, std::set<SymbolId>> deferred_;
    std::map<SymbolId, Origin> instance_origin_;
    // The instantiation each function instance was copied for.
    std::map<SymbolId, Origin> function_origin_;
    std::map<std::string, SymbolId> callable_types_;
    std::map<SymbolId, SymbolId> callable_methods_;
    std::deque<Work> work_;
    // Interface defaults copied into records: by record and the member
    // called, the copy; the copies; and the declaration each was copied from.
    std::map<std::pair<SymbolId, SymbolId>, SymbolId> record_defaults_;
    std::set<SymbolId> default_copies_;
    std::map<SymbolId, SymbolId> default_origin_;
    std::map<SymbolId, std::pair<Span, Span>> default_calls_;
};

// NeuraIR 1.20: a `request.take` of Std.Core.Unit, which a generic
// Started<T>.wait makes once T is Unit, takes void (the service answers no
// value) and its value is Unit.Value. Lowering rewrites a direct one; this
// rewrites the ones specialization creates.
void take_unit_as_void(IrProgram& program) {
    const auto unit_value = [&](const IrType& type) -> SymbolId {
        if (type.kind != TypeKind::Enum || type.symbol >= program.symbols.size()) return no_symbol;
        const auto& item = program.symbols[type.symbol];
        SymbolId file = type.symbol;
        while (file < program.symbols.size() && program.symbols[file].kind != SymbolKind::File) {
            file = program.symbols[file].owner;
        }
        if (item.name != "Unit" || file >= program.symbols.size() ||
            program.symbols[file].library_path != "std/core/unit.nra") return no_symbol;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& variant = program.symbols[id];
            if (variant.kind == SymbolKind::Variant && variant.owner == type.symbol && variant.name == "Value") return id;
        }
        return no_symbol;
    };
    const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
    const auto rewrite = [&](const auto& self, IrNode& node) -> void {
        for (auto* nodes : {&node.operands, &node.body, &node.alternative}) {
            for (auto& child : *nodes) self(self, child);
        }
        if (node.op != IrOp::SchedulerCall || node.text != "request.take") return;
        const auto value = unit_value(node.type);
        if (value == no_symbol) return;
        const auto unit_type = node.type;
        auto take = std::move(node);
        take.type = void_type;
        take.type_arguments = {void_type};
        IrNode discard;
        discard.op = IrOp::Discard;
        discard.span = take.span;
        IrNode result;
        result.op = IrOp::Reference;
        result.span = take.span;
        result.type = unit_type;
        result.symbol = value;
        IrNode scoped;
        scoped.op = IrOp::ScopedValue;
        scoped.span = take.span;
        scoped.type = unit_type;
        discard.operands.push_back(std::move(take));
        scoped.body.push_back(std::move(discard));
        scoped.body.push_back(std::move(result));
        node = std::move(scoped);
    };
    for (auto& body : program.bodies) {
        for (auto& node : body.instructions) rewrite(rewrite, node);
    }
}

// Defer the native codec guard until after linking and specialization.
// Loading Pointer's generic templates does not create a managed pointer.
void guard_managed_pointers_in_native_packing(IrProgram& program) {
    SymbolId marker = no_symbol;
    SymbolId codec = no_symbol;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& symbol = program.symbols[id];
        if (symbol.kind == SymbolKind::File && symbol.library_path == "std/dynamic-foreign/internal/codec.nra") {
            codec = id;
        } else if (symbol.kind == SymbolKind::Class && symbol.name == "ManagedPointer" &&
                   trusted_pointer_declaration(program, id)) {
            marker = id;
        }
    }
    const auto makes_pointer = [&](const auto& self, const IrNode& node) -> bool {
        if (node.op == IrOp::RetainCellStorage || node.op == IrOp::RetainObjectStorage ||
            (node.op == IrOp::Allocate && pointer_class(program, node.type.symbol) != PointerKind::None)) return true;
        for (const auto* nodes : {&node.operands, &node.body, &node.alternative}) {
            if (std::ranges::any_of(*nodes, [&](const IrNode& child) { return self(self, child); })) return true;
        }
        return false;
    };
    const bool used = marker != no_symbol && std::ranges::any_of(program.bodies, [&](const IrBody& body) {
        return std::ranges::any_of(body.instructions, [&](const IrNode& node) { return makes_pointer(makes_pointer, node); });
    });
    const auto marker_type = used ? program.symbols[marker].type : IrType{};
    const auto guard = [&](const auto& self, std::vector<IrNode>& region, SymbolId owner, bool in_codec) -> void {
        for (auto& test : region) {
            // Prerelease artifacts could already contain the codec guard.
            if (in_codec && test.op == IrOp::ScopedValue && test.body.size() == 2 &&
                test.body.front().op == IrOp::Initialize) {
                const auto held = test.body.front().symbol;
                if (held < program.symbols.size() && program.symbols[held].name == "$native_object") continue;
            }
            self(self, test.operands, owner, in_codec);
            self(self, test.body, owner, in_codec);
            self(self, test.alternative, owner, in_codec);
            const bool generic = test.op == IrOp::ValueText && test.text == native_argument_packing;
            if (generic) {
                test.text.clear();
                if (!used) continue;
            } else {
                if (!in_codec || test.op != IrOp::ClassIs || test.type_arguments.size() != 1 ||
                    test.operands.size() != 1) continue;
                const auto target = test.type_arguments.front().symbol;
                if (target >= program.symbols.size() || program.symbols[target].name != "MemorySegment" ||
                    !native_declaration(program, target)) continue;
            }

            auto receiver = std::move(test.operands.front());
            IrSymbol local{};
            local.kind = SymbolKind::Local;
            local.name = "$native_object";
            local.span = receiver.span;
            local.owner = owner;
            local.type = receiver.type;
            local.constant = true;
            const auto hold = static_cast<SymbolId>(program.symbols.size());
            program.symbols.push_back(std::move(local));

            auto save = node_at(IrOp::Initialize, {}, receiver.span);
            save.symbol = hold;
            auto load = node_at(IrOp::Load, receiver.type, receiver.span);
            load.symbol = hold;
            save.operands.push_back(std::move(receiver));

            const IrType boolean{TypeKind::Bool, "bool", no_symbol, {}};
            auto pointer_test = node_at(IrOp::ClassIs, boolean, test.span);
            pointer_test.type_arguments.push_back(marker_type);
            pointer_test.operands.push_back(load);
            auto rejected = generic ? native_argument_failure(test.type, test.span)
                                    : node_at(IrOp::Boolean, boolean, test.span);
            if (!generic) rejected.text = "false";

            auto selected = node_at(IrOp::SelectValue, test.type, test.span);
            selected.operands.push_back(std::move(pointer_test));
            selected.body.push_back(std::move(rejected));
            test.operands.front() = std::move(load);
            selected.alternative.push_back(std::move(test));

            auto checked = node_at(IrOp::ScopedValue, selected.type, selected.span);
            checked.body.push_back(std::move(save));
            checked.body.push_back(std::move(selected));
            test = std::move(checked);
        }
    };
    for (auto& body : program.bodies) {
        const bool in_codec = used && codec != no_symbol && source_file(program, body.owner) == codec;
        guard(guard, body.instructions, body.owner, in_codec);
    }
}

} // namespace

namespace {

// E0465 (docs/lang/Neura0.3.1.md, SharedPointer and UniquePointer): a
// SharedPointer or a UniquePointer takes ownership of a value that nothing
// else refers to, so that its owners alone decide what reaches the target
// and no other handle can destroy it. The
// value is fresh when it is a new object whose constructor does not keep its
// receiver, an array or list literal, or a local whose only definition is
// such a value and whose only use is this argument. Only the root object is
// checked: what its constructor's arguments refer to may be shared.
class PointerConstruction {
public:
    explicit PointerConstruction(const IrProgram& program) : program_(program) {}

    void check() {
        for (const auto& body : program_.bodies) {
            if (body.owner >= program_.symbols.size() || trusted_pointer_declaration(program_, body.owner) ||
                in_template(body.owner))
                continue;
            for (const auto& node : body.instructions) visit(node, body);
        }
    }

private:
    bool in_template(SymbolId id) const {
        for (std::set<SymbolId> seen; id < program_.symbols.size() && seen.insert(id).second;
             id = program_.symbols[id].owner)
            if (!program_.symbols[id].generics.empty()) return true;
        return false;
    }

    void visit(const IrNode& node, const IrBody& body) {
        if (node.op == IrOp::Allocate &&
            (pointer_class(program_, node.type.symbol) == PointerKind::Shared ||
             pointer_class(program_, node.type.symbol) == PointerKind::Unique) &&
            node.symbol < program_.symbols.size() && program_.symbols[node.symbol].parameters.size() == 1 &&
            node.operands.size() == 1)
            require_fresh(node.operands.front(), body, pointer_class(program_, node.type.symbol));
        if (node.op == IrOp::Loop) loops_.push_back(&node);
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) visit(child, body);
        if (node.op == IrOp::Loop) loops_.pop_back();
    }

    // Whether `local` is initialized somewhere inside `scope`.
    static bool defines(const IrNode& scope, SymbolId local) {
        if (scope.op == IrOp::Initialize && scope.symbol == local) return true;
        for (const auto* region : {&scope.operands, &scope.body, &scope.alternative})
            for (const auto& child : *region)
                if (defines(child, local)) return true;
        return false;
    }

    // The constructor of a new object does not store its receiver anywhere
    // that outlives the call.
    bool keeps_receiver(const IrNode& allocation, std::string& why) {
        if (allocation.symbol >= program_.symbols.size()) return false;
        // Purity does not track the receiver of an #Immutable class. Such an
        // object never changes, and the pointer keeps its own storage handle,
        // so another reference can neither change nor destroy what it owns.
        const auto cls = allocation.type.symbol;
        if (cls < program_.symbols.size() && has_tag(program_.symbols[cls], TagId::Immutable)) return false;
        if (!purity_) purity_.emplace(program_);
        const auto* summary = purity_->summary(allocation.symbol);
        if (!summary || summary->retention.empty()) return false;
        const auto kept = summary->retention.front();
        if (kept == PurityAnalysis::Retention::NotRetained || kept == PurityAnalysis::Retention::ByResult) return false;
        why = "the constructor of '" + program_.symbols[program_.symbols[allocation.symbol].owner].name +
              "' keeps its receiver where another reference can reach it";
        if (const auto cause = summary->retained_at.find(0); cause != summary->retained_at.end())
            why += ": it " + cause->second.operation;
        return true;
    }

    // A range literal is a scoped value that allocates its list, `$range_items`, fills it in a loop and ends with a load
    // of it (lowering.cpp, `range`). It is fresh when nothing else can name the list: in the body the symbol is
    // initialized once, at the top, from a RepeatCollection; it is used as the list of an element store, and as the
    // final load; any other mention of it, such as a load mid-body, a store of it or a capture, makes it not fresh.
    // The test is structural, since NeuraIR from a .nir file can carry any shape; every route to an image runs it,
    // because the check is part of specialization.
    bool private_range(const IrNode& value) const {
        if (value.body.empty() || value.body.back().op != IrOp::Load) return false;
        const auto items = value.body.back().symbol;
        if (items >= program_.symbols.size() || program_.symbols[items].name != "$range_items") return false;
        std::size_t allocations = 0;
        for (const auto& statement : value.body) {
            if (statement.op == IrOp::Initialize && statement.symbol == items && !statement.operands.empty() &&
                statement.operands.back().op == IrOp::RepeatCollection) {
                ++allocations;
            }
        }
        if (allocations != 1) return false;
        // The loads that are allowed: the last statement, and the list operand of the destination of a store.
        std::set<const IrNode*> allowed{&value.body.back()};
        const std::function<void(const IrNode&)> allow = [&](const IrNode& node) {
            if (node.op == IrOp::Store && !node.operands.empty() && node.operands.front().op == IrOp::Index &&
                !node.operands.front().operands.empty()) {
                const auto& list = node.operands.front().operands.front();
                if (list.op == IrOp::Load && list.symbol == items) allowed.insert(&list);
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) allow(child);
        };
        for (const auto& statement : value.body) allow(statement);
        bool private_list = true;
        const std::function<void(const IrNode&, bool)> scan = [&](const IrNode& node, bool top) {
            if (node.symbol == items && !allowed.contains(&node) &&
                !(top && node.op == IrOp::Initialize && !node.operands.empty() &&
                  node.operands.back().op == IrOp::RepeatCollection)) {
                private_list = false;
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) scan(child, false);
        };
        for (const auto& statement : value.body) scan(statement, true);
        return private_list;
    }

    bool fresh_value(const IrNode& value, std::string& why) {
        if (value.op == IrOp::Collection || value.op == IrOp::RepeatCollection) return true;
        if (value.op == IrOp::Allocate) return !keeps_receiver(value, why);
        if (value.op == IrOp::ScopedValue) return private_range(value);
        return false;
    }

    void count(const IrNode& node, SymbolId local, std::size_t& definitions, std::size_t& loads,
               const IrNode*& initializer) {
        if (node.symbol == local) {
            if (node.op == IrOp::Initialize) {
                ++definitions;
                if (!node.operands.empty()) initializer = &node.operands.back();
            } else if (node.op == IrOp::Load) {
                ++loads;
            } else if (node.op == IrOp::Store) {
                definitions += 2;
            }
        }
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) count(child, local, definitions, loads, initializer);
    }

    void require_fresh(const IrNode& argument, const IrBody& body, PointerKind kind) {
        std::string why;
        bool fresh = fresh_value(argument, why);
        if (!fresh && argument.op == IrOp::Load && argument.symbol < program_.symbols.size() &&
            program_.symbols[argument.symbol].kind == SymbolKind::Local) {
            std::size_t definitions = 0;
            std::size_t loads = 0;
            const IrNode* initializer = nullptr;
            for (const auto& node : body.instructions) count(node, argument.symbol, definitions, loads, initializer);
            fresh = definitions == 1 && loads == 1 && initializer && fresh_value(*initializer, why);
            // The construction runs once per iteration of the innermost loop
            // around it, so its target must be defined in that loop too:
            // otherwise each iteration would take the same object again.
            if (fresh && !loops_.empty() && !defines(*loops_.back(), argument.symbol)) {
                fresh = false;
                why = "the pointer is made in every iteration of a loop, but '" +
                      program_.symbols[argument.symbol].name + "' is defined outside it";
            }
            if (!fresh && why.empty())
                why = loads > 1 ? "'" + program_.symbols[argument.symbol].name + "' is used again elsewhere"
                                : "'" + program_.symbols[argument.symbol].name +
                                      "' is not defined once by a new object or a literal";
        }
        if (fresh) return;
        auto error = Diagnostic(argument.span, "a " + std::string(pointer_kind_name(kind)) +
                                                   " takes ownership of a value that nothing else refers to")
            .with_code("E0465").label("this value may be referred to elsewhere");
        if (!why.empty()) error.note(why);
        error.help(kind == PointerKind::Unique
                       ? "construct it in place, as in new(new Node(1)), or pass a local that holds a new object and "
                         "is used only here"
                       : "construct it in place, as in new(new Node(1)), or pass an array or list literal, or a local "
                         "that holds one and is used only here");
        throw error;
    }

    const IrProgram& program_;
    std::optional<PurityAnalysis> purity_;
    // The loops around the node being visited, innermost last.
    std::vector<const IrNode*> loops_;
};

// The purity and isolation analyses defer a value's text, equality or hash
// through a type parameter, as they defer a conformance call: before
// specialization they see no member to run, and each specialization runs
// its type's own member. Their verdicts after specialization, which the
// .Pure and parallel worker checks and the optimizer use, rest on no such
// node remaining outside a generic declaration.
void require_concrete_value_members(const IrProgram& program) {
    const auto valid = [&](SymbolId id) { return id < program.symbols.size(); };
    const auto in_template = [&](SymbolId id) {
        std::set<SymbolId> seen;
        for (auto scope = id; valid(scope) && seen.insert(scope).second; scope = program.symbols[scope].owner) {
            if (!program.symbols[scope].generics.empty()) return true;
        }
        return false;
    };
    const DispatchTargets dispatch(program);
    // A part, at any depth of tuples, records and payload enums, that `==`
    // does not compare (Types.md, Equality; uncompared_part, the rule
    // lowering and the verifier use): lowering refuses such a `==` when it
    // sees the type, and the verifier a structural ValueEquals read with
    // one; a type parameter's `==` (ValueEquals "==") is refused here, at
    // the argument that has one.
    const auto uncompared = [&](const IrType& root) -> std::optional<std::string> {
        if (const auto part = uncompared_part(program, root)) return uncompared_part_name(program, *part);
        return std::nullopt;
    };
    const auto visit = [&](const auto& self, const std::vector<IrNode>& nodes) -> void {
        for (const auto& node : nodes) {
            if ((node.op == IrOp::ValueText || node.op == IrOp::ValueEquals || node.op == IrOp::ValueHash) &&
                !node.operands.empty()) {
                bool deferred = false;
                (void)dispatch.value_members(node.operands.front().type, node.op, deferred);
                if (deferred) {
                    throw Diagnostic(node.span, "a value member of a type parameter remains after specialization")
                        .with_code("E0899");
                }
                if (node.op == IrOp::ValueEquals && node.text == "==")
                    if (const auto part = uncompared(node.operands.front().type))
                        throw Diagnostic(node.span, "operator '==' is not defined for a type argument that holds " +
                                                        *part)
                            .with_code("E0413")
                            .label("compared here as '==' on the type argument, and '==' does not compare " + *part)
                            .help("compare with 'a.equals(b)' in the generic code");
            }
            self(self, node.operands);
            self(self, node.body);
            self(self, node.alternative);
        }
    };
    for (const auto& body : program.bodies) {
        if (!in_template(body.owner)) visit(visit, body.instructions);
    }
}

} // namespace

// The boxes of `&T` in generic code have served their instances, which use
// the box of each type argument; their constructors run nowhere.
void erase_generic_borrow_boxes(IrProgram& program) {
    std::set<SymbolId> generic;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& field = program.symbols[id];
        if (field.kind != SymbolKind::Field || field.name != "$value" || field.owner >= program.symbols.size() ||
            program.symbols[field.owner].kind != SymbolKind::Class ||
            !is_primitive_reference(program.symbols[field.owner].type) || concrete(field.type))
            continue;
        generic.insert(field.owner);
    }
    if (generic.empty()) return;
    std::erase_if(program.bodies, [&](const IrBody& body) {
        return body.owner < program.symbols.size() && generic.contains(program.symbols[body.owner].owner);
    });
}

std::unique_ptr<PurityAnalysis> specialize(IrProgram& program, const SpecializationLimits& limits) {
    erase_laws(program);
    // Imports have been specialized. No compile-only body or recipe for
    // reconstructing a constant belongs to the executable program.
    std::set<SymbolId> compile_only;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        auto& item = program.symbols[id];
        if (auto value = find_attribute(item, AttributeId::ComptimeValue)) compile_only.insert(value->value.symbol);
        if (has_attribute(item, AttributeId::ComptimeOnly) ||
            (item.kind != SymbolKind::Module && has_attribute(item, AttributeId::ComptimeTemplate)))
            compile_only.insert(id);
        std::erase_if(item.attributes, [](const auto& attr) {
            return attr.id == AttributeId::ComptimeValue || attr.id == AttributeId::ComptimeOnly ||
                   attr.id == AttributeId::ComptimeTemplate || attr.id == AttributeId::ComptimeTypes ||
                   attr.id == AttributeId::ComptimeSnapshot || attr.id == AttributeId::ComptimeInstance;
        });
    }
    for (auto id : compile_only) {
        auto& item = program.symbols.at(id);
        item.has_body = item.exported = false;
        item.attributes.clear();
    }
    std::erase_if(program.bodies, [&](const IrBody& body) { return compile_only.contains(body.owner); });
    // Std.Reflect (docs/design/Reflect030.md): calls of the trusted
    // intrinsics become Reflect nodes, which specialization makes concrete.
    const bool reflects = prepare_reflection(program);
    // A generic record that holds itself whatever its arguments is refused
    // at its declaration, before an instance of it, which may grow without
    // end (E0808), is made.
    check_generic_record_containment(program);
    ModuleInstances modules(program, limits);
    modules.prepare();
    Specializer specializer(program, limits);
    specializer.run();
    modules.finish(specializer.injections());
    const auto origins = specializer.origins();
    program.instantiation_sites = specializer.instantiation_sites();
    erase_generic_borrow_boxes(program);
    take_unit_as_void(program);
    // typeof (docs/design/Expressions030.md) needs the concrete types and
    // the program's classes, which exist only now. It and reflection run
    // before C? becomes one word, so that the names and descriptors they
    // build see the optional as written; the code they generate is then
    // erased with the rest.
    for (const auto& instance : program.instances)
        if (instance.arguments.size() == 1 && is_library_optional(program, instance.generic))
            program.optional_instances.emplace(instance.instance, instance.arguments.front());
    check_record_containment(program);
    expand_type_of(program);
    if (reflects) expand_reflection(program, &origins);
    // A record is its components' words from here on (value_record.hpp),
    // before a one-word optional is chosen: R? stays a tag and words.
    erase_value_records(program);
    // C? is one word from here on (optional_layout.hpp), before anything
    // below reads a type's layout.
    if (limits.one_word_optionals) erase_reference_optionals(program);
    guard_managed_pointers_in_native_packing(program);
    // Polls are a property of the whole program, and the isolation rules of
    // Concurrency.md section 5 need the concrete types that exist only now:
    // a generic function is checked at each specialization.
    insert_polls(program);
    require_concrete_value_members(program);
    // #Pure on a generic function holds when each specialization is pure:
    // a call through a type parameter has its targets only now. The whole
    // program is checked, so a function whose callee is a specialization, or
    // an implementation in another module, is checked with it too.
    auto purity = check_pure_tags(program, {}, true);
    check_render_factories(program, {}, true);
    // Synchronized methods take their receiver's guard only in a program that
    // spawns; the guard operations are then part of what the isolation
    // checks see.
    if (lower_synchronized(program)) purity.reset();
    check_task_safety(program);
    check_ownership(program, &origins);
    PointerConstruction(program).check();
    return purity;
}

} // namespace neura
