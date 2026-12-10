#include "linker.hpp"

#include "attributes.hpp"
#include "conformance.hpp"
#include "host_binding.hpp"
#include "law_program.hpp"
#include "library_modules.hpp"
#include "tags.hpp"
#include "verifier.hpp"

#include <algorithm>
#include <charconv>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <tuple>

namespace neura {
namespace {

using FileKey = std::pair<bool, std::string>;
using ChildKey = std::tuple<SymbolKind, std::string, std::size_t, std::size_t, std::size_t, std::size_t>;
using RenamedSymbols = std::map<SymbolId, std::string>;

SymbolId index_number(std::string_view text) {
    SymbolId result = no_symbol;
    const auto end = text.data() + text.size();
    const auto [next, error] = std::from_chars(text.data(), end, result);
    return error == std::errc{} && next == end ? result : no_symbol;
}

std::string branch_name(std::string_view name, std::string_view group) {
    const auto suffix = name.rfind('$');
    const auto prefix = name.rfind('$', suffix - 1);
    return std::string(name.substr(0, prefix + 1)) + std::string(group) + std::string(name.substr(suffix));
}

bool numbered_closure_name(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Class && symbol.name.starts_with("$closure") &&
        index_number(std::string_view(symbol.name).substr(8)) != no_symbol;
}

bool lexical_closure_name(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Class && symbol.name.starts_with(stable_closure_prefix);
}

// The descriptor of an HTML template that lowering adds to the file that holds
// it (lowering_ui.inc): "$ui_descriptor" and the number of symbols the program
// had when the template was lowered, so the number depends on what else the
// program held, as a closure's does.
bool ui_descriptor_name(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Global && symbol.name.starts_with("$ui_descriptor") &&
        index_number(std::string_view(symbol.name).substr(14)) != no_symbol;
}

// The class of a generator (lowering_lifetime.inc): "$generator" and the count
// of generators the program had lowered before it.
bool generator_name(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Class && symbol.name.starts_with("$generator") &&
        index_number(std::string_view(symbol.name).substr(10)) != no_symbol;
}

bool cast_name(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Function && symbol.name.starts_with("$as$") &&
        index_number(std::string_view(symbol.name).substr(4)) != no_symbol;
}

// The hidden locals of a `defer` or `using` statement (lowering_lifetime.inc):
// "$defer<N>_<k>", "$using<N>" and "$closed<N>", where N counts the defer and
// using statements the program had lowered before this one, so N depends on
// what else the program held. The name without N, or empty for another name.
std::string lifetime_local_name(const IrSymbol& symbol) {
    if (symbol.kind != SymbolKind::Local) return {};
    const std::string_view name = symbol.name;
    for (const std::string_view prefix : {std::string_view("$using"), std::string_view("$closed")}) {
        if (name.starts_with(prefix) && index_number(name.substr(prefix.size())) != no_symbol)
            return std::string(prefix);
    }
    if (!name.starts_with("$defer")) return {};
    const auto rest = name.substr(6);
    const auto separator = rest.find('_');
    if (separator == std::string_view::npos || index_number(rest.substr(0, separator)) == no_symbol ||
        index_number(rest.substr(separator + 1)) == no_symbol)
        return {};
    return "$defer_" + std::string(rest.substr(separator + 1));
}

std::string stable_name(const IrSymbol& symbol) {
    if (numbered_closure_name(symbol) || lexical_closure_name(symbol)) return "$closure";
    if (cast_name(symbol)) return "$as";
    if (ui_descriptor_name(symbol)) return "$ui_descriptor";
    if (generator_name(symbol)) return "$generator";
    if (auto name = lifetime_local_name(symbol); !name.empty()) return name;
    if (symbol.kind == SymbolKind::Function && legacy_overload_group(symbol.name) != no_symbol)
        return branch_name(symbol.name, "");
    return symbol.name;
}

ChildKey child_key(const IrSymbol& symbol) {
    const auto& span = symbol.span;
    return {symbol.kind, stable_name(symbol), span.offset, span.length, span.line, span.column};
}

FileKey file_key(const IrSymbol& file) {
    return file.library_path.empty() ? FileKey{false, file.name} : FileKey{true, file.library_path};
}

struct Index {
    std::map<FileKey, SymbolId> files;
    std::map<std::string_view, SymbolId> file_names;
    std::vector<std::vector<SymbolId>> children;
    SymbolId umbrella = no_symbol;
};

Index index(const IrProgram& program, const Span& site) {
    Index result;
    result.children.resize(program.symbols.size());
    std::vector<bool> defined(program.symbols.size());
    for (const auto& body : program.bodies) {
        if (body.owner >= defined.size()) throw Diagnostic(site, "invalid body owner in .nir").with_code("E0706");
        defined[body.owner] = true;
    }
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& symbol = program.symbols[id];
        if (symbol.kind == SymbolKind::File) {
            if (symbol.owner != no_symbol || !result.file_names.emplace(symbol.name, id).second ||
                !result.files.emplace(file_key(symbol), id).second)
                throw Diagnostic(site, "invalid or repeated file identity '" + file_key(symbol).second + "' in .nir")
                    .with_code("E0706");
        } else if (symbol.owner < result.children.size()) {
            result.children[symbol.owner].push_back(id);
        } else if (symbol.owner == no_symbol && symbol.kind == SymbolKind::Class && symbol.name == "$class" &&
                   result.umbrella == no_symbol) {
            result.umbrella = id;
        } else {
            throw Diagnostic(site, "invalid owner of '" + symbol.name + "' in .nir").with_code("E0706");
        }
        const auto correct_type = [&](TypeKind kind) {
            return symbol.type.kind == kind && symbol.type.symbol == id;
        };
        const auto is_nominal = symbol.kind == SymbolKind::Class || symbol.kind == SymbolKind::Interface;
        if ((symbol.kind == SymbolKind::Module && !correct_type(TypeKind::Module)) ||
            (is_nominal && !correct_type(TypeKind::Object)) ||
            (symbol.kind == SymbolKind::Enum && !correct_type(TypeKind::Enum))) {
            throw Diagnostic(site, "invalid type of '" + symbol.name + "' in .nir").with_code("E0706");
        }
        if (symbol.kind == SymbolKind::Import &&
            (symbol.type.kind != TypeKind::Module || symbol.type.symbol >= program.symbols.size() ||
             program.symbols[symbol.type.symbol].kind != SymbolKind::Module)) {
            throw Diagnostic(site, "invalid imported module '" + symbol.name + "' in .nir").with_code("E0706");
        }
        if (symbol.kind == SymbolKind::Alias && symbol.type.kind == TypeKind::Object &&
            (symbol.type.symbol >= program.symbols.size() ||
             (program.symbols[symbol.type.symbol].kind != SymbolKind::Class &&
              program.symbols[symbol.type.symbol].kind != SymbolKind::Interface))) {
            throw Diagnostic(site, "invalid type alias '" + symbol.name + "' in .nir").with_code("E0706");
        }
        if (symbol.owner < program.symbols.size() && program.symbols[symbol.owner].kind == SymbolKind::Class &&
            (symbol.name == "init" || symbol.name == "deinit") &&
            (symbol.kind != SymbolKind::Function || symbol.type.kind != TypeKind::Void ||
             symbol.external || !symbol.has_body || !symbol.generics.empty() ||
             (symbol.name == "deinit" && !symbol.parameters.empty()))) {
            throw Diagnostic(site, "invalid lifecycle declaration '" + symbol.name + "' in .nir").with_code("E0706");
        }
        if (symbol.kind == SymbolKind::Function && symbol.has_body && !defined[id])
            throw Diagnostic(site, "missing body of '" + symbol.name + "' in .nir").with_code("E0706");
    }

    for (const auto& symbol : program.symbols) {
        if (symbol.overload_group != no_symbol) {
            const auto encoded = legacy_overload_group(symbol.name);
            if (encoded != no_symbol && encoded != symbol.overload_group)
                throw Diagnostic(site, "inconsistent overload group name in .nir").with_code("E0706");
        }
        if (symbol.base == no_symbol) continue;
        if (symbol.base >= program.symbols.size())
            throw Diagnostic(site, "invalid base symbol in .nir").with_code("E0706");
        const auto kind = program.symbols[symbol.base].kind;
        if (!((symbol.kind == SymbolKind::Module && kind == SymbolKind::Module) ||
              (symbol.kind == SymbolKind::Class && kind == SymbolKind::Class) ||
              (symbol.kind == SymbolKind::Interface && symbol.base == result.umbrella))) {
            throw Diagnostic(site, "invalid base of '" + symbol.name + "' in .nir").with_code("E0706");
        }
    }
    // Lowering and conversion walk these chains without cycle checks.
    for (const auto member : {&IrSymbol::owner, &IrSymbol::base, &IrSymbol::overrides}) {
        enum class State { Unseen, Visiting, Done };
        std::vector<State> state(program.symbols.size(), State::Unseen);
        for (SymbolId id = 0; id < state.size(); ++id) {
            auto cursor = id;
            while (cursor != no_symbol) {
                if (cursor >= state.size()) throw Diagnostic(site, "invalid symbol chain in .nir").with_code("E0706");
                if (state[cursor] == State::Done) break;
                if (state[cursor] == State::Visiting)
                    throw Diagnostic(site, "cyclic owner, base, or override chain in .nir").with_code("E0706");
                state[cursor] = State::Visiting;
                cursor = program.symbols[cursor].*member;
            }
            for (cursor = id; cursor != no_symbol && state[cursor] == State::Visiting;
                 cursor = program.symbols[cursor].*member)
                state[cursor] = State::Done;
        }
    }
    return result;
}

// `what` says which comparison failed (the symbol field, the body, the
// constant, the law), so that a rejected honest file can be diagnosed.
[[noreturn]] void conflict(const Span& site, std::string_view file, std::string_view item,
                           std::string_view what = {}) {
    throw Diagnostic(site, "incompatible definitions of '" + std::string(file) +
                           "' in linked NeuraIR (at '" + std::string(item) + "')" +
                           (what.empty() ? std::string() : ": " + std::string(what)))
        .with_code("E0707")
        .help("rebuild the artifact from its sources with this compiler and the installed standard library");
}

// The dependency a file gains when lowering first reaches a primitive wrapper
// or a concurrency module from it (`$primitive`, `$concurrent`): an import of a
// module of a library file, so that the module initializes first. Whether the
// file has one depends on which of its functions a program used, so a library
// file read from source and the same file inside an artifact can differ in
// these and in nothing else. They are not definitions: the pairing leaves them
// out on both sides, and an artifact's own are kept as new symbols. An
// artifact's one must name a module of a library file and be what lowering
// adds (its name, span, owner and that module's own type, nothing else), or the
// file differs. After the link only the module it names is read, by the order in
// which files initialize (initialization_order.cpp).
bool same_symbol(const IrSymbol& a, const IrSymbol& b);
std::string symbol_difference(const IrSymbol& a, const IrSymbol& b);

bool generated_dependency(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Import && (symbol.name == "$concurrent" || symbol.name == "$primitive");
}

std::vector<SymbolId> without_generated_dependencies(const IrProgram& program, const Index& indexed, SymbolId parent,
                                                     const Span& site, std::string_view file, bool check) {
    std::vector<SymbolId> kept;
    for (const auto child : indexed.children[parent]) {
        const auto& symbol = program.symbols[child];
        if (!generated_dependency(symbol)) {
            kept.push_back(child);
            continue;
        }
        if (!check) continue;
        // Nothing below a generated dependency is paired, so nothing below
        // one would be compared.
        if (!indexed.children[child].empty())
            conflict(site, file, symbol.name, "a generated dependency has members");
        const auto module = symbol.type.symbol;
        const auto owner = module < program.symbols.size() ? source_file(program, module) : no_symbol;
        if (owner == no_symbol || program.symbols[owner].library_path.empty() ||
            program.symbols[module].kind != SymbolKind::Module)
            conflict(site, file, symbol.name, "a generated dependency does not name a module of a library file");
        IrSymbol added{};
        added.kind = symbol.kind;
        added.name = symbol.name;
        added.span = symbol.span;
        added.owner = symbol.owner;
        added.type = program.symbols[module].type;
        if (!same_symbol(added, symbol) || !symbol.payload_names.empty())
            conflict(site, file, symbol.name, "a generated dependency is not what lowering adds: " +
                                                  symbol_difference(added, symbol));
    }
    return kept;
}

// A generated dependency of a library file of an artifact names a module
// lowering adds one for: `$primitive` a primitive's companion
// (conformance.hpp), `$concurrent` a module lowering reaches by path
// (library_modules.hpp). Another would change the order in which the library
// files initialize. Whether the file reaches that module is not checked:
// lowering adds some (a companion's contracts of Std.Core.Arithmetic, a
// spawn's Std.Concurrent.Task) where nothing the pairing compares names it.
void check_generated_dependencies(const IrProgram& program, const Span& site) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& symbol = program.symbols[id];
        if (!generated_dependency(symbol)) continue;
        const auto file = source_file(program, id);
        if (file == no_symbol || program.symbols[file].library_path.empty()) continue;
        const auto module = symbol.type.symbol;
        if (module >= program.symbols.size() || program.symbols[module].kind != SymbolKind::Module) continue;
        const auto owner = source_file(program, module);
        if (owner == no_symbol) continue;
        const auto& path = program.symbols[owner].library_path;
        const auto& name = program.symbols[module].name;
        if (symbol.name == "$primitive" ? primitive_companion(path, name) : library_module_listed(path, name))
            continue;
        conflict(site, program.symbols[file].name, symbol.name,
                 "a generated dependency names a module lowering adds none for");
    }
}

void pair_symbols(const IrProgram& destination, const Index& indexed, const IrProgram& incoming,
                  const Index& imported, SymbolId previous, SymbolId current, std::string_view file,
                  const Span& site, std::vector<SymbolId>& mapping) {
    std::vector<std::pair<SymbolId, SymbolId>> pending{{previous, current}};
    while (!pending.empty()) {
        const auto [old_id, new_id] = pending.back();
        pending.pop_back();
        mapping[new_id] = old_id;
        const auto old_children = without_generated_dependencies(destination, indexed, old_id, site, file, false);
        const auto new_children = without_generated_dependencies(incoming, imported, new_id, site, file, true);
        if (old_children.size() != new_children.size()) {
            // Name one member that has no partner, to say what differs.
            std::string odd;
            std::multiset<ChildKey> old_keys;
            for (const auto child : old_children) old_keys.insert(child_key(destination.symbols[child]));
            for (const auto child : new_children) {
                const auto found = old_keys.find(child_key(incoming.symbols[child]));
                if (found == old_keys.end()) {
                    odd = ", for instance the artifact's '" + incoming.symbols[child].name + "' (symbol " +
                          std::to_string(child) + ", kind " + std::to_string(static_cast<int>(incoming.symbols[child].kind)) + ")";
                    break;
                }
                old_keys.erase(found);
            }
            conflict(site, file, incoming.symbols[new_id].name,
                     "the library file declares " + std::to_string(old_children.size()) + " members of '" +
                         destination.symbols[old_id].name + "' and the artifact " +
                         std::to_string(new_children.size()) + odd);
        }

        // Spans distinguish same-named locals, constructor branches, and
        // generated declarations. Occurrence order handles identical keys.
        std::map<ChildKey, std::vector<SymbolId>> by_key;
        for (auto it = old_children.rbegin(); it != old_children.rend(); ++it)
            by_key[child_key(destination.symbols[*it])].push_back(*it);
        std::vector<SymbolId> incoming_layout;
        for (const auto child : new_children) {
            const auto& symbol = incoming.symbols[child];
            auto& matches = by_key[child_key(symbol)];
            if (matches.empty())
                conflict(site, file, symbol.name, "the artifact has a member the library file lacks, '" +
                                                      symbol.name + "' (symbol " + std::to_string(child) + ")");
            const auto match = matches.back();
            matches.pop_back();
            const auto& existing = destination.symbols[match];
            if (lexical_closure_name(existing) && lexical_closure_name(symbol) && existing.name != symbol.name)
                conflict(site, file, symbol.name, "a lexical closure is named differently");
            pending.emplace_back(match, child);
            if (symbol.kind == SymbolKind::Field || symbol.kind == SymbolKind::Variant)
                incoming_layout.push_back(match);
        }
        std::vector<SymbolId> existing_layout;
        for (const auto child : old_children) {
            const auto kind = destination.symbols[child].kind;
            if (kind == SymbolKind::Field || kind == SymbolKind::Variant) existing_layout.push_back(child);
        }
        if (incoming_layout != existing_layout)
            conflict(site, file, incoming.symbols[new_id].name, "the order of fields or variants differs");
    }
}

bool same_span(const Span& a, const Span& b) {
    return std::tie(a.file, a.line, a.column, a.offset, a.length) ==
        std::tie(b.file, b.line, b.column, b.offset, b.length);
}

bool same_node(const IrNode& a, const IrNode& b) {
    return std::tie(a.op, a.type, a.symbol, a.text, a.type_arguments) ==
            std::tie(b.op, b.type, b.symbol, b.text, b.type_arguments) &&
        same_span(a.span, b.span) &&
        std::ranges::equal(a.operands, b.operands, same_node) &&
        std::ranges::equal(a.body, b.body, same_node) &&
        std::ranges::equal(a.alternative, b.alternative, same_node);
}

bool same_host(const std::optional<IrHostBinding>& a, const std::optional<IrHostBinding>& b) {
    return a.has_value() == b.has_value() &&
        (!a || std::tie(a->name, a->version, a->started, a->success) ==
                   std::tie(b->name, b->version, b->started, b->success));
}

// The first field of two symbols that differs, for the diagnostic.
std::string symbol_difference(const IrSymbol& a, const IrSymbol& b) {
    if (!(a.attributes == b.attributes)) {
        const auto ids = [](const IrSymbol& symbol) {
            std::string text;
            for (const auto& attribute : symbol.attributes) {
                if (!text.empty()) text += ", ";
                text += attribute_info(attribute.id).name;
                if (attribute.id == AttributeId::Tag && attribute.value.items.size() > 1)
                    text += " " + attribute.value.items[1].text;
            }
            return "[" + text + "]";
        };
        return "the symbol's attributes differ: the library file's " + ids(a) + ", the artifact's " + ids(b);
    }
#define NEURA_FIELD(field) if (!(a.field == b.field)) return "the symbol's " #field " differs"
    NEURA_FIELD(kind); NEURA_FIELD(name); NEURA_FIELD(owner); NEURA_FIELD(base); NEURA_FIELD(overrides);
    NEURA_FIELD(type); NEURA_FIELD(parameters); NEURA_FIELD(generics); NEURA_FIELD(bound); NEURA_FIELD(exported);
    NEURA_FIELD(constant); NEURA_FIELD(external); NEURA_FIELD(has_body); NEURA_FIELD(payload_types);
    NEURA_FIELD(library_path); NEURA_FIELD(interfaces); NEURA_FIELD(additional_bounds);
    NEURA_FIELD(overload_group); NEURA_FIELD(variadic); NEURA_FIELD(user_cast); NEURA_FIELD(singleton_instance);
#undef NEURA_FIELD
    if (!same_span(a.span, b.span)) return "the symbol's span differs";
    if (!same_host(a.host_binding, b.host_binding)) return "the symbol's host binding differs";
    return "the symbol's payload names differ";
}

// Whether `extra`, an attribute the artifact's copy of library function
// `implementation` has and the library file read from source does not, is a
// conformance fact that lowering would derive (lowering_static.inc,
// check_module_conformance, which attaches static.implements to a companion's
// function only when a program asks whether the primitive conforms to a
// contract, so that a program that asks nothing never loads Std.Core.Arithmetic).
// The conditions are the ones check_module_conformance applies, with the
// shared parts in conformance.hpp: the function is in the companion module of
// that primitive; that companion declares a contract that is or extends the
// requirement's interface (companion_declares); the requirement is a bodyless
// static function of that interface and the function has its name and arity,
// is exported, not generic, not variadic, and takes the primitive where the
// requirement names a type parameter; and no other function already implements
// that requirement for that primitive.
bool derived_conformance(const IrProgram& destination, SymbolId implementation_id, const IrAttribute& extra,
                         std::size_t existing) {
    if (extra.id != AttributeId::StaticImplements || extra.value.items.size() != 2) return false;
    const auto& implementation = destination.symbols[implementation_id];
    const auto requirement = extra.value.items[0].symbol;
    const auto& primitive = extra.value.items[1].type;
    if (requirement >= existing || !primitive_type(primitive)) return false;
    const auto& required = destination.symbols[requirement];
    if (required.kind != SymbolKind::Function || required.has_body || required.external ||
        required.owner >= destination.symbols.size() || !is_static_scope(destination.symbols[required.owner])) return false;
    const auto interface = destination.symbols[required.owner].owner;
    if (interface >= destination.symbols.size() || destination.symbols[interface].kind != SymbolKind::Interface)
        return false;
    if (implementation.kind != SymbolKind::Function || !implementation.has_body || !implementation.exported ||
        !implementation.generics.empty() || implementation.variadic != VariadicKind::None ||
        implementation.name != required.name || implementation.owner >= destination.symbols.size() ||
        implementation.parameters.size() != required.parameters.size())
        return false;
    if (!is_companion_of(destination, implementation.owner, primitive) ||
        !companion_declares(destination, primitive, interface))
        return false;
    // The requirement's types may name the interface's type parameters, which
    // the implementation has replaced by the primitive, as in Result<T>.
    const std::function<bool(const IrType&, const IrType&)> fits = [&](const IrType& actual, const IrType& wanted) {
        if (actual == wanted) return true;
        if (wanted.kind == TypeKind::TypeParameter) return actual == primitive;
        if (actual.kind != wanted.kind || actual.symbol != wanted.symbol ||
            actual.arguments.size() != wanted.arguments.size())
            return false;
        for (std::size_t i = 0; i < actual.arguments.size(); ++i)
            if (!fits(actual.arguments[i], wanted.arguments[i])) return false;
        return true;
    };
    for (std::size_t i = 0; i < required.parameters.size(); ++i) {
        if (implementation.parameters[i] >= destination.symbols.size() || required.parameters[i] >= destination.symbols.size() ||
            !fits(destination.symbols[implementation.parameters[i]].type, destination.symbols[required.parameters[i]].type))
            return false;
    }
    if (!fits(implementation.type, required.type)) return false;
    // One implementation of a requirement for a primitive: lowering attaches
    // it once (`attached`), so a second one is not what lowering derives.
    for (SymbolId id = 0; id < destination.symbols.size(); ++id) {
        for (const auto* other : find_attributes(destination.symbols[id], AttributeId::StaticImplements)) {
            const auto& items = other->value.items;
            if (items.size() == 2 && items[0].symbol == requirement && items[1].type == primitive) return false;
        }
    }
    return true;
}

bool same_symbol(const IrSymbol& a, const IrSymbol& b) {
    return std::tie(a.kind, a.name, a.owner, a.base, a.overrides, a.type, a.parameters, a.generics, a.bound,
                    a.exported, a.constant, a.external, a.has_body, a.payload_types, a.library_path,
                    a.interfaces, a.additional_bounds) ==
        std::tie(b.kind, b.name, b.owner, b.base, b.overrides, b.type, b.parameters, b.generics, b.bound,
                 b.exported, b.constant, b.external, b.has_body, b.payload_types, b.library_path,
                 b.interfaces, b.additional_bounds) &&
        same_span(a.span, b.span) && same_host(a.host_binding, b.host_binding) &&
        std::tie(a.overload_group, a.variadic, a.user_cast, a.singleton_instance, a.attributes) ==
        std::tie(b.overload_group, b.variadic, b.user_cast, b.singleton_instance, b.attributes);
}

class Remapping {
public:
    Remapping(const IrProgram& destination, const IrProgram& incoming,
              const std::vector<SymbolId>& mapping,
              const RenamedSymbols& renamed = {});

    void symbol(IrSymbol& value, SymbolId id) const;
    void node(IrNode& value) const;
    void span(Span& value) const;
    void law(IrLawRecord& value) const;
    SymbolId reference(SymbolId id) const { return id == no_symbol ? id : mapping_.at(id); }

private:
    const std::vector<SymbolId>& mapping_;
    std::vector<std::string> old_names_;
    std::vector<std::string> new_names_;
    std::map<std::string, std::string, std::less<>> file_names_;

    void type(IrType& value) const;
    void term(LawTerm& value) const;
    void proof(LawProof& value) const;
};

Remapping::Remapping(const IrProgram& destination, const IrProgram& incoming,
                     const std::vector<SymbolId>& mapping,
                     const RenamedSymbols& renamed)
    : mapping_(mapping) {
    for (SymbolId id = 0; id < incoming.symbols.size(); ++id) {
        const auto& symbol = incoming.symbols[id];
        const auto mapped = reference(id);
        auto name = symbol.name;
        if (const auto rename = renamed.find(mapped); rename != renamed.end()) {
            name = rename->second;
        } else if (mapped < destination.symbols.size()) {
            name = destination.symbols[mapped].name;
        } else if (numbered_closure_name(symbol)) {
            name = "$closure" + std::to_string(mapped);
        } else if (cast_name(symbol)) {
            name = "$as$" + std::to_string(mapped);
        } else if (symbol.kind == SymbolKind::Function) {
            const auto group = legacy_overload_group(symbol.name);
            if (group < mapping.size()) name = branch_name(symbol.name, std::to_string(reference(group)));
        }
        old_names_.push_back(symbol.name);
        new_names_.push_back(std::move(name));
        if (symbol.kind == SymbolKind::File && symbol.name != new_names_.back())
            file_names_.emplace(symbol.name, new_names_.back());
    }
}

void Remapping::span(Span& value) const {
    if (const auto found = file_names_.find(value.file); found != file_names_.end()) value.file = found->second;
}

void Remapping::type(IrType& value) const {
    if (value.symbol != no_symbol && value.name == old_names_.at(value.symbol))
        value.name = new_names_[value.symbol];
    value.symbol = reference(value.symbol);
    for (auto& argument : value.arguments) type(argument);
}

void Remapping::symbol(IrSymbol& value, SymbolId id) const {
    value.name = new_names_[id];
    value.owner = reference(value.owner);
    value.base = reference(value.base);
    value.overrides = reference(value.overrides);
    value.overload_group = reference(value.overload_group);
    value.singleton_instance = reference(value.singleton_instance);
    span(value.span);
    type(value.type);
    for (auto& parameter : value.parameters) parameter = reference(parameter);
    for (auto& generic : value.generics) generic = reference(generic);
    if (value.bound) type(*value.bound);
    for (auto* types : {&value.payload_types, &value.interfaces, &value.additional_bounds})
        for (auto& item : *types) type(item);
    for_each_attribute_symbol(value.attributes, [&](SymbolId& item) { item = reference(item); });
    for_each_attribute_type(value.attributes, [&](IrType& item) { type(item); });
    for_each_attribute_span(value.attributes, [&](Span& item) { span(item); });
}

void Remapping::node(IrNode& value) const {
    value.symbol = reference(value.symbol);
    span(value.span);
    type(value.type);
    for (auto& argument : value.type_arguments) type(argument);
    for (auto* region : {&value.operands, &value.body, &value.alternative})
        for (auto& child : *region) node(child);
}

void Remapping::term(LawTerm& value) const {
    span(value.span);
    type(value.type);
    value.symbol = reference(value.symbol);
    value.receiver = reference(value.receiver);
    for (auto& child : value.terms) term(child);
}

void Remapping::proof(LawProof& value) const {
    span(value.span);
    value.symbol = reference(value.symbol);
    value.receiver = reference(value.receiver);
    for (auto& child : value.terms) term(child);
    for (auto& child : value.proofs) proof(child);
}

void Remapping::law(IrLawRecord& value) const {
    value.law_symbol = reference(value.law_symbol);
    value.owner = reference(value.owner);
    term(value.statement);
    for (auto& dependency : value.footprint) dependency = reference(dependency);
    std::ranges::sort(value.footprint);
    for (auto& abbreviation : value.abbreviations) term(abbreviation.value);
    if (value.certificate) proof(*value.certificate);
}

RenamedSymbols lexical_names(const IrProgram& destination, const IrProgram& incoming,
                             const std::vector<SymbolId>& mapping) {
    RenamedSymbols renamed;
    for (SymbolId id = 0; id < incoming.symbols.size(); ++id) {
        const auto mapped = mapping[id];
        if (mapped < destination.symbols.size() && lexical_closure_name(incoming.symbols[id]) &&
            numbered_closure_name(destination.symbols[mapped])) {
            renamed.emplace(mapped, incoming.symbols[id].name);
        }
    }
    return renamed;
}

void apply_lexical_names(IrProgram& destination, const RenamedSymbols& renamed) {
    if (renamed.empty()) return;

    // Old and new artifacts can contain the same source file. Keep its new
    // names in either import order, including every existing type use and
    // attribute that has already copied the old class name.
    std::vector<SymbolId> identity(destination.symbols.size());
    std::iota(identity.begin(), identity.end(), SymbolId{0});
    const Remapping names(destination, destination, identity, renamed);
    for (SymbolId id = 0; id < destination.symbols.size(); ++id)
        names.symbol(destination.symbols[id], id);
    for (auto& body : destination.bodies)
        for (auto& node : body.instructions) names.node(node);
    for (auto& constant : destination.static_constants) names.node(constant.value);
    for (auto& law : destination.laws) names.law(law);
}

} // namespace

SymbolId legacy_overload_group(std::string_view name) {
    const auto suffix = name.rfind('$');
    if (suffix == std::string_view::npos || suffix == 0) return no_symbol;
    const auto prefix = name.rfind('$', suffix - 1);
    if (prefix == std::string_view::npos || prefix == 0 || index_number(name.substr(suffix + 1)) == no_symbol)
        return no_symbol;
    return index_number(name.substr(prefix + 1, suffix - prefix - 1));
}

std::vector<SymbolId> link_ir(IrProgram& destination, IrProgram incoming, const Span& import_site,
                              std::size_t proof_fuel) {
    // One image holds one native library: an imported artifact may bring
    // one only when the program has none or the same one.
    if (incoming.native_library) {
        if (destination.native_library && !(*destination.native_library == *incoming.native_library))
            throw Diagnostic(import_site, "the imported NeuraIR artifact links a different native library; "
                                          "an image holds one native library").with_code("E0707");
        destination.native_library = incoming.native_library;
    }
    for (auto& unit : incoming.native_units) destination.native_units.push_back(std::move(unit));
    const auto imported = index(incoming, import_site);
    if (const auto issues = verify_ir(incoming); !issues.empty())
        throw Diagnostic(import_site, "invalid imported NeuraIR: " + issues.front().message).with_code("E0706");
    check_program_laws(incoming, proof_fuel, LawCheckOrigin::Artifact);
    check_generated_dependencies(incoming, import_site);
    const auto indexed = index(destination, import_site);
    std::vector<SymbolId> mapping(incoming.symbols.size(), no_symbol);
    for (const auto& [key, current] : imported.files) {
        const auto& file = incoming.symbols[current];
        if (const auto existing_name = indexed.file_names.find(file.name);
            existing_name != indexed.file_names.end() && file_key(destination.symbols[existing_name->second]) != key) {
            conflict(import_site, file.name, "file identity");
        }
        if (const auto previous = indexed.files.find(key); previous != indexed.files.end()) {
            pair_symbols(destination, indexed, incoming, imported, previous->second, current,
                         key.second, import_site, mapping);
        }
    }
    if (indexed.umbrella != no_symbol && imported.umbrella != no_symbol)
        pair_symbols(destination, indexed, incoming, imported, indexed.umbrella, imported.umbrella,
                     "<class>", import_site, mapping);

    const auto existing = destination.symbols.size();
    // A generated dependency is not paired, but one equal to it, under the
    // same file and naming the same module, may already be there: linking
    // the same artifact again then adds nothing.
    std::set<SymbolId> reused;
    for (SymbolId id = 0; id < incoming.symbols.size(); ++id) {
        const auto& symbol = incoming.symbols[id];
        if (mapping[id] != no_symbol || !generated_dependency(symbol) || symbol.owner >= incoming.symbols.size() ||
            symbol.type.symbol >= incoming.symbols.size())
            continue;
        const auto owner = mapping[symbol.owner];
        const auto module = mapping[symbol.type.symbol];
        if (owner >= existing || module >= existing) continue;
        for (const auto child : indexed.children[owner]) {
            const auto& candidate = destination.symbols[child];
            if (generated_dependency(candidate) && candidate.name == symbol.name &&
                candidate.type.symbol == module && same_span(candidate.span, symbol.span) && reused.insert(child).second) {
                mapping[id] = child;
                break;
            }
        }
    }
    const auto in_library_file = [&](SymbolId id) {
        const auto file = source_file(destination, id);
        return file != no_symbol && !destination.symbols[file].library_path.empty();
    };
    auto next = existing;
    for (auto& id : mapping)
        if (id == no_symbol) id = next++;

    const auto renamed = lexical_names(destination, incoming, mapping);
    const Remapping remapping(destination, incoming, mapping);
    for (SymbolId id = 0; id < incoming.symbols.size(); ++id) {
        auto& symbol = incoming.symbols[id];
        const auto mapped = mapping[id];
        remapping.symbol(symbol, id);
        // For a coalesced symbol the chosen name is the existing one. Its
        // original name and scope were checked when pairing the definitions.
        if (mapped < existing) {
            auto& previous = destination.symbols[mapped];
            // Conformance facts that lowering derives on demand may follow the
            // attributes the library file has (derived_conformance). Each
            // accepted fact is added to the library symbol before the next is
            // judged, so that a repeated one is seen; when one is refused the
            // symbol goes back to the library file's own and the comparison
            // below reports the difference.
            const auto library_attributes = previous.attributes.size();
            if (symbol.attributes.size() > library_attributes &&
                std::equal(previous.attributes.begin(), previous.attributes.end(), symbol.attributes.begin())) {
                for (auto i = library_attributes; i < symbol.attributes.size(); ++i) {
                    if (!derived_conformance(destination, mapped, symbol.attributes[i], existing)) {
                        previous.attributes.resize(library_attributes);
                        break;
                    }
                    previous.attributes.push_back(symbol.attributes[i]);
                }
            }
            // Payload names are read after the link (a variant's text and
            // reflection), so a library file's are compared like any other
            // field. A file that only artifacts brought may have arrived
            // first in one that did not carry them.
            const bool names_differ = previous.payload_names != symbol.payload_names &&
                (in_library_file(mapped) || (!previous.payload_names.empty() && !symbol.payload_names.empty()));
            if (names_differ || !same_symbol(previous, symbol))
                conflict(import_site, previous.span.file, previous.name, symbol_difference(previous, symbol));
            if (previous.payload_names.empty()) previous.payload_names = symbol.payload_names;
        }
    }

    std::map<SymbolId, const IrBody*> old_bodies;
    for (const auto& body : destination.bodies) old_bodies.emplace(body.owner, &body);
    for (auto& body : incoming.bodies) {
        body.owner = remapping.reference(body.owner);
        for (auto& node : body.instructions) remapping.node(node);
        if (body.owner >= existing) continue;
        const auto previous = old_bodies.find(body.owner);
        if (previous == old_bodies.end() ||
            !std::ranges::equal(previous->second->instructions, body.instructions, same_node)) {
            const auto& symbol = destination.symbols[body.owner];
            conflict(import_site, symbol.span.file, symbol.name,
                     previous == old_bodies.end() ? "the body is not in the library file"
                                                  : "the body differs from the library file's");
        }
        old_bodies.erase(previous);
    }
    std::map<SymbolId, const IrNode*> old_constants;
    for (const auto& entry : destination.static_constants) old_constants.emplace(entry.field, &entry.value);
    for (auto& entry : incoming.static_constants) {
        entry.field = remapping.reference(entry.field);
        remapping.node(entry.value);
        if (entry.field >= existing) continue;
        const auto previous = old_constants.find(entry.field);
        if (previous == old_constants.end() || !same_node(*previous->second, entry.value)) {
            const auto& symbol = destination.symbols[entry.field];
            conflict(import_site, symbol.span.file, symbol.name,
                     previous == old_constants.end() ? "the static constant is not in the library file"
                                                     : "the static constant differs from the library file's");
        }
        old_constants.erase(previous);
    }
    for (const auto id : mapping) {
        if (old_bodies.contains(id) || old_constants.contains(id)) {
            const auto& symbol = destination.symbols[id];
            conflict(import_site, symbol.span.file, symbol.name,
                     old_bodies.contains(id) ? "the library file has a body the artifact lacks"
                                             : "the library file has a static constant the artifact lacks");
        }
    }

    std::map<std::pair<SymbolId, SymbolId>, const IrLawRecord*> old_laws;
    for (const auto& law : destination.laws) old_laws.emplace(std::pair{law.law_symbol, law.owner}, &law);
    for (auto& law : incoming.laws) {
        remapping.law(law);
        if (law.owner >= existing) continue;
        const auto previous = old_laws.find({law.law_symbol, law.owner});
        if (previous == old_laws.end() || !same_law_record(*previous->second, law)) {
            const auto& item = destination.symbols[law.owner];
            conflict(import_site, item.span.file, item.name, "a law record differs");
        }
        old_laws.erase(previous);
    }
    const std::set<SymbolId> mapped_ids(mapping.begin(), mapping.end());
    for (const auto& entry : old_laws) {
        if (mapped_ids.contains(entry.first.second)) {
            const auto& item = destination.symbols[entry.first.second];
            conflict(import_site, item.span.file, item.name, "the library file has a law the artifact lacks");
        }
    }

    destination.symbols.reserve(next);
    destination.bodies.reserve(destination.bodies.size() + incoming.bodies.size());
    destination.static_constants.reserve(destination.static_constants.size() + incoming.static_constants.size());
    for (SymbolId id = 0; id < incoming.symbols.size(); ++id)
        if (mapping[id] >= existing) destination.symbols.push_back(std::move(incoming.symbols[id]));
    for (auto& body : incoming.bodies)
        if (body.owner >= existing) destination.bodies.push_back(std::move(body));
    for (auto& entry : incoming.static_constants)
        if (entry.field >= existing) destination.static_constants.push_back(std::move(entry));
    for (auto& law : incoming.laws)
        if (law.owner >= existing) destination.laws.push_back(std::move(law));
    if (!incoming.non_nil_uses.empty()) {
        // Record paths by value: appending to the destination can move its
        // spans, including file names held by a short-string buffer.
        const auto key = [](const std::pair<Span, SymbolId>& entry) {
            return std::tuple{entry.first.file, entry.first.offset, entry.first.length, entry.second};
        };
        std::set<std::tuple<std::string, std::size_t, std::size_t, SymbolId>> seen;
        for (const auto& use : destination.non_nil_uses) seen.insert(key(use));
        for (auto& use : incoming.non_nil_uses) {
            remapping.span(use.first);
            use.second = remapping.reference(use.second);
            if (seen.insert(key(use)).second) destination.non_nil_uses.push_back(std::move(use));
        }
    }
    for (auto& written : incoming.written_types) {
        remapping.span(written.span);
        destination.written_types.push_back(std::move(written));
    }
    for (auto& json : incoming.json_nulls) {
        remapping.span(json.place);
        remapping.span(json.derive);
        destination.json_nulls.push_back(std::move(json));
    }
    std::set<SymbolId> nil_records;
    for (const auto& record : destination.nil_bindings) nil_records.insert(record.binding);
    for (auto& record : incoming.nil_bindings) {
        record.binding = remapping.reference(record.binding);
        remapping.span(record.initializer);
        if (nil_records.insert(record.binding).second) destination.nil_bindings.push_back(std::move(record));
    }
    nil_records.clear();
    for (const auto& record : destination.nil_results) nil_records.insert(record.function);
    for (auto& record : incoming.nil_results) {
        record.function = remapping.reference(record.function);
        remapping.span(record.nil_return);
        if (nil_records.insert(record.function).second) destination.nil_results.push_back(std::move(record));
    }
    apply_lexical_names(destination, renamed);
    return mapping;
}

void erase_laws(IrProgram& program) {
    if (program.laws.empty()) return;
    std::vector<SymbolId> mapping(program.symbols.size(), no_symbol);
    SymbolId count = 0;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto owner = program.symbols[id].owner;
        if (program.symbols[id].kind != SymbolKind::Law &&
            (owner == no_symbol || program.symbols[owner].kind != SymbolKind::Law))
            mapping[id] = count++;
    }
    const Remapping remapping(IrProgram{}, program, mapping);
    const auto purity_requirements = law_purity_requirements(program);
    std::vector<IrSymbol> symbols;
    symbols.reserve(count);
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        if (mapping[id] == no_symbol) continue;
        auto& entry = program.symbols[id];
        if (purity_requirements.contains(id)) {
            std::erase_if(entry.attributes, [](const IrAttribute& attribute) {
                return attribute.id == AttributeId::Tag && !attribute.value.items.empty() &&
                       attribute.value.items.front().integer == static_cast<std::uint16_t>(TagId::Pure);
            });
        }
        remapping.symbol(entry, id);
        symbols.push_back(std::move(entry));
    }
    program.symbols = std::move(symbols);
    program.laws.clear();
    for (auto& body : program.bodies) {
        body.owner = remapping.reference(body.owner);
        for (auto& instruction : body.instructions) remapping.node(instruction);
    }
    for (auto& entry : program.static_constants) {
        entry.field = remapping.reference(entry.field);
        remapping.node(entry.value);
    }
    for (auto& site : program.inline_sites) {
        site.callee = remapping.reference(site.callee);
        site.caller = remapping.reference(site.caller);
    }
    std::erase_if(program.name_uses, [&](const auto& use) {
        return remapping.reference(use.second) == no_symbol;
    });
    for (auto& use : program.name_uses) use.second = remapping.reference(use.second);
    std::erase_if(program.non_nil_uses, [&](const auto& use) {
        return remapping.reference(use.second) == no_symbol;
    });
    for (auto& use : program.non_nil_uses) use.second = remapping.reference(use.second);
    for (auto& record : program.nil_bindings) record.binding = remapping.reference(record.binding);
    for (auto& record : program.nil_results) record.function = remapping.reference(record.function);
    for (auto& codec : program.derived_codecs) {
        codec.module = remapping.reference(codec.module);
        for (auto& member : codec.members) member.symbol = remapping.reference(member.symbol);
    }
}

} // namespace neura
