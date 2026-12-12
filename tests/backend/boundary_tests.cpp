// Values of library-internal types at the standard library's public boundary.
//
// A program can name only the library's program-visible declarations (LibraryVisibility) that are not tagged
// .Internal (E0911). This suite lowers a program that imports every public module and lists each place where
// such a member still gives the program a value whose type mentions a declaration it cannot name:
//
// - hand-outs: an exported field, static or module global; a function or method result; a variant payload of
//   a visible enum; a method result of a visible interface; and a parameter of a callback the program supplies
//   (a function-typed parameter or field), since the library calls it with values;
// - members a visible class inherits from a hidden base class, which a program calls through the visible class;
// - replays: a visible function that takes such a value (a parameter, or the result of a callback the program
//   supplies), when the program can hold a value of every hidden type it takes, because a hand-out above or an
//   exported member of a type reached that way gives one.
//
// A type is hidden when LibraryVisibility::internal says so (an `internal` path component, an unexported owner)
// or when it or an enclosing declaration is tagged .Internal. The rows must equal the allowlist below, so a new
// hand-out fails and an entry that no longer applies fails too. A fixture module in a copy of the library holds
// one member of each kind first, so that an empty or unchanged result cannot come from a kind the scan stopped
// seeing.
//
// Not covered: values that reach a program through reflection (the reflect-boundary test), a .nir built by hand,
// and library generics that a program instantiates over hidden arguments, whose declarations mention only the
// type parameter. A class cannot extend a generic class instance (E0503), so a base's type arguments are not
// read.

#include "fixtures.hpp"

#include "cli/module_path.hpp"
#include "cli/source_loader.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/host_binding.hpp"
#include "neura-ir/tags.hpp"
#include "neura-ir/visibility.hpp"
#include "util/diagnostic.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace neura::testing {
namespace {

class BoundaryScan {
public:
    explicit BoundaryScan(const IrProgram& program) : program_(program), visibility_(program) {
        for (const auto& instance : program.instances) instances_.emplace(instance.instance, &instance);
    }

    // The sorted rows, and the types LibraryVisibility calls internal in which no hidden declaration was found.
    std::vector<std::string> rows;
    std::vector<std::string> unexplained;

    void run() {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (!library(id) || item.name.starts_with('$') || hidden(id)) continue;
            if (item.kind == SymbolKind::Class) inherited(id);
            member(id, qualified(id), "");
        }
        close_over_reached();
        for (const auto& [label, types] : takes) {
            if (std::ranges::all_of(types, [&](SymbolId type) { return reached_.contains(type); }))
                rows.push_back(label + ": " + names(types));
        }
        std::ranges::sort(rows);
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
        std::ranges::sort(unexplained);
        unexplained.erase(std::unique(unexplained.begin(), unexplained.end()), unexplained.end());
    }

private:
    const IrProgram& program_;
    const LibraryVisibility visibility_;
    std::map<SymbolId, const IrInstance*> instances_;
    std::set<SymbolId> reached_;
    std::vector<std::pair<std::string, std::set<SymbolId>>> takes;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id < program_.symbols.size(); }
    bool library(SymbolId id) const { return library_declaration(program_, id); }

    bool tagged(SymbolId id) const {
        const auto file = source_file(program_, id);
        for (auto scope = id; valid(scope) && scope != file; scope = symbol(scope).owner) {
            if (has_tag(symbol(scope), TagId::Internal)) return true;
            if (symbol(scope).owner == scope) break;
        }
        return false;
    }

    bool hidden(SymbolId id) const { return visibility_.internal(id) || tagged(id); }

    // The hidden declarations a type mentions, in itself or an argument. A specialized instance stands for its
    // generic declaration and its type arguments.
    void parts(const IrType& type, std::set<SymbolId>& out, int depth = 0) const {
        if (depth > 64) return;
        if ((type.kind == TypeKind::Object || type.kind == TypeKind::Enum) && valid(type.symbol)) {
            if (const auto found = instances_.find(type.symbol); found != instances_.end()) {
                if (hidden(found->second->generic)) out.insert(found->second->generic);
                for (const auto& argument : found->second->arguments) parts(argument, out, depth + 1);
            } else if (hidden(type.symbol)) {
                out.insert(type.symbol);
            }
        }
        for (const auto& argument : type.arguments) parts(argument, out, depth + 1);
    }

    std::set<SymbolId> hidden_parts(const IrType& type, const std::string& where) {
        std::set<SymbolId> found;
        parts(type, found);
        if (found.empty() && visibility_.internal(type)) unexplained.push_back(where);
        return found;
    }

    std::string qualified(SymbolId id) const {
        std::vector<std::string> names;
        const auto file = source_file(program_, id);
        for (auto scope = id; valid(scope) && scope != file; scope = symbol(scope).owner) {
            if (!is_static_scope(symbol(scope))) names.push_back(symbol(scope).name);
            if (symbol(scope).owner == scope) break;
        }
        std::string out;
        for (auto it = names.rbegin(); it != names.rend(); ++it) out += (out.empty() ? "" : ".") + *it;
        return out;
    }

    std::string names(const std::set<SymbolId>& types) const {
        std::vector<std::string> list;
        for (const auto type : types) list.push_back(qualified(type));
        std::ranges::sort(list);
        std::string out;
        for (const auto& name : list) out += (out.empty() ? "" : ", ") + name;
        return out;
    }

    void handed_out(const std::string& kind, const std::string& name, const std::set<SymbolId>& types) {
        if (types.empty()) return;
        rows.push_back(kind + " " + name + ": " + names(types));
        reached_.insert(types.begin(), types.end());
    }

    // The parameter types of a function value, which the library passes to a callback; and its result, which the
    // program's callback gives the library.
    void callback(const IrType& type, const std::string& label, const std::string& kind) {
        if (!is_function_value(type)) return;
        std::set<SymbolId> arguments;
        for (std::size_t i = 0; i + 1 < type.arguments.size(); ++i)
            arguments.merge(hidden_parts(type.arguments[i], label));
        handed_out(kind, label, arguments);
        const auto result = hidden_parts(type.arguments.back(), label);
        if (!result.empty()) takes.emplace_back("replay-callback-result " + label, result);
    }

    // One member of a program-visible declaration: `name` is how a program reaches it, and `origin` names the
    // hidden base class it is inherited from.
    void member(SymbolId id, const std::string& name, const std::string& origin) {
        const auto& item = symbol(id);
        const auto full = name + origin;
        switch (item.kind) {
        case SymbolKind::Field:
        case SymbolKind::Global: {
            if (!item.exported) return;
            const bool in_static = valid(item.owner) && is_static_scope(symbol(item.owner));
            handed_out(item.kind == SymbolKind::Global ? (in_static ? "static" : "global") : "field", full,
                       hidden_parts(item.type, full));
            callback(item.type, full, "callback-field-parameter");
            return;
        }
        case SymbolKind::Function: {
            const bool interface_method = valid(item.owner) && symbol(item.owner).kind == SymbolKind::Interface;
            if (!item.exported && !interface_method) return;
            handed_out(interface_method ? "interface-result" : "result", full, hidden_parts(item.type, full));
            for (const auto parameter : item.parameters) {
                if (!valid(parameter)) continue;
                const auto& p = symbol(parameter);
                const auto label = name + "(" + p.name + ")" + origin;
                if (is_function_value(p.type)) {
                    callback(p.type, label, "callback-parameter");
                    continue;
                }
                const auto taken = hidden_parts(p.type, label);
                if (!taken.empty()) takes.emplace_back("replay-parameter " + label, taken);
            }
            return;
        }
        case SymbolKind::Variant: {
            std::set<SymbolId> types;
            for (const auto& payload : item.payload_types) types.merge(hidden_parts(payload, full));
            handed_out("variant-payload", full, types);
            return;
        }
        default:
            return;
        }
    }

    // The members declared in a class or enum, its static members included.
    std::vector<SymbolId> members_of(SymbolId owner) const {
        std::vector<SymbolId> out;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.name.starts_with('$') || !valid(item.owner) || item.owner == id) continue;
            const auto& parent = symbol(item.owner);
            if (item.owner == owner || (is_static_scope(parent) && parent.owner == owner)) out.push_back(id);
        }
        return out;
    }

    // The members a visible class inherits from its hidden bases, reached through the visible class.
    void inherited(SymbolId visible) {
        for (auto base = symbol(visible).base; valid(base) && base != visible; base = symbol(base).base) {
            if (hidden(base)) {
                for (const auto id : members_of(base)) {
                    if (tagged(id) || symbol(id).name == "init") continue;
                    member(id, qualified(visible) + "." + symbol(id).name, " (from " + qualified(base) + ")");
                }
            }
            if (symbol(base).base == base) break;
        }
    }

    // An exported field, method result or variant payload of a reached hidden type reaches its hidden types.
    void close_over_reached() {
        for (bool grew = true; grew;) {
            grew = false;
            const auto current = reached_;
            for (const auto type : current) {
                for (auto owner = type; valid(owner); owner = symbol(owner).base) {
                    for (const auto id : members_of(owner)) {
                        const auto& item = symbol(id);
                        std::set<SymbolId> more;
                        if ((item.kind == SymbolKind::Field || item.kind == SymbolKind::Function) && item.exported &&
                            !tagged(id))
                            parts(item.type, more);
                        if (item.kind == SymbolKind::Variant)
                            for (const auto& payload : item.payload_types) parts(payload, more);
                        for (const auto found : more) grew = reached_.insert(found).second || grew;
                    }
                    if (symbol(owner).base == owner) break;
                }
            }
        }
    }
};

// The members one library module calls on another ("plumbing") that a program can still reach: each must be
// tagged .Internal, so a program that names one is E0911. A row is one of
//
// - `hidden NAME`: tagged .Hidden, which only leaves it out of the documentation;
// - `host NAME`: a function bound to a host service, which a program would call directly;
// - `id-parameter NAME(p)`: a function parameter named and typed like a host ID, or a host service's name (a
//   string parameter named `service`);
// - `id-result NAME` and `id-field NAME`: a function result, or a field or global that is not a constant (a
//   class's static constant, a module's `const` or `last`), named and typed like a host ID (a result by its
//   function's name);
// - `id-payload NAME(i)`: a variant payload, by its name when it has one, else by type alone (a 64-bit integer, or
//   a type that holds one);
// - `id-callable NAME`: a field or global holding a function whose parameters or result hold a 64-bit integer.
//
// Named like a host ID: a word of the name (split at '_' and at a capital after a lower-case letter) is id, ids,
// handle, handles, socket, sock, request, opened, descriptor, fd, stream, connection or lease. Typed like one: an
// integer of any width, or a type that holds one (a tuple, an array or list, a variadic parameter, an Optional
// or other generic instance, a function value), except a byte string (a list or array of uint8). This is a name-and-type check: an integer under a name that says
// nothing of an ID is out of its reach (the fixture lists those shapes).
//
// The rows must equal the allowlist, each entry with its reason, so a new member of any kind fails.
class PlumbingScan {
public:
    explicit PlumbingScan(const IrProgram& program) : program_(program), visibility_(program) {
        for (const auto& constant : program.static_constants) constants_.insert(constant.field);
    }

    std::vector<std::string> rows;

    void run() {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (!library_declaration(program_, id) || item.name.find('$') != std::string::npos || hidden(id)) continue;
            const bool member = item.kind == SymbolKind::Function || item.kind == SymbolKind::Field ||
                                item.kind == SymbolKind::Global;
            if (member && !item.exported) continue;
            const auto name = qualified(id);
            if (has_tag(item, TagId::Hidden)) rows.push_back("hidden " + name);
            if (item.kind == SymbolKind::Function) {
                if (item.host_binding) rows.push_back("host " + name);
                for (const auto parameter : item.parameters) {
                    if (!valid(parameter)) continue;
                    const auto& p = symbol(parameter);
                    if ((id_name(p.name) && holds_id(p.type)) ||
                        (p.name == "service" && p.type.kind == TypeKind::String))
                        rows.push_back("id-parameter " + name + "(" + p.name + ")");
                }
                if (holds_id(item.type) && id_name(item.name)) rows.push_back("id-result " + name);
            } else if (member && is_function_value(item.type)) {
                if (std::ranges::any_of(item.type.arguments, [](const IrType& part) { return wide_id(part); }))
                    rows.push_back("id-callable " + name);
            } else if (member && !static_constant(id) && id_name(item.name) && holds_id(item.type)) {
                rows.push_back("id-field " + name);
            } else if (item.kind == SymbolKind::Variant) {
                for (std::size_t i = 0; i < item.payload_types.size(); ++i) {
                    const bool named = i < item.payload_names.size() && !item.payload_names[i].empty();
                    if (named ? id_name(item.payload_names[i]) && holds_id(item.payload_types[i])
                              : wide_id(item.payload_types[i]))
                        rows.push_back("id-payload " + name + "(" + std::to_string(i) + ")");
                }
            }
        }
        text_reads();
        std::ranges::sort(rows);
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    }

private:
    const IrProgram& program_;
    const LibraryVisibility visibility_;
    std::set<SymbolId> constants_;
    std::map<SymbolId, const IrBody*> bodies_;

    // `internal-text NAME: MEMBER`: an exported method of a class that returns a string (its `to_string` and any
    // other text a program reads) and reads, in its body or a helper of its class it calls, a member of the class
    // or a base tagged .Internal, or a field the program cannot read that is named and typed like a host ID.
    void text_reads() {
        for (const auto& body : program_.bodies) bodies_[body.owner] = &body;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (!library_declaration(program_, id) || item.name.find('$') != std::string::npos || hidden(id)) continue;
            if (item.kind != SymbolKind::Function || !item.exported || item.type.kind != TypeKind::String ||
                !valid(item.owner) || symbol(item.owner).kind != SymbolKind::Class)
                continue;
            std::set<SymbolId> seen;
            std::set<SymbolId> found;
            read_in(id, chain(item.owner), seen, found);
            for (const auto member : found) rows.push_back("internal-text " + qualified(id) + ": " + qualified(member));
        }
        // A value record's `to_string` is not a method with a body: the text of a record is made from every
        // component, in order (docs/lang/Types.md, Records). So each secret component is read by that text.
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind != SymbolKind::Class || !has_attribute(item, AttributeId::ClassRecord)) continue;
            if (!library_declaration(program_, id) || item.name.find('$') != std::string::npos || hidden(id)) continue;
            for (SymbolId field = 0; field < program_.symbols.size(); ++field)
                if (symbol(field).kind == SymbolKind::Field && symbol(field).owner == id && secret(field))
                    rows.push_back("internal-text " + qualified(id) + ".to_string: " + qualified(field));
        }
    }

    // A class and its bases.
    std::set<SymbolId> chain(SymbolId type) const {
        std::set<SymbolId> out;
        for (auto owner = type; valid(owner) && out.insert(owner).second; owner = symbol(owner).base) {}
        return out;
    }

    // Tagged .Internal itself, or a field a program cannot read named and typed like a host ID.
    bool secret(SymbolId id) const {
        const auto& item = symbol(id);
        if (has_tag(item, TagId::Internal)) return true;
        return item.kind == SymbolKind::Field && !item.exported && id_name(item.name) && holds_id(item.type);
    }

    void read_in(SymbolId function, const std::set<SymbolId>& classes, std::set<SymbolId>& seen,
                 std::set<SymbolId>& found) const {
        if (!seen.insert(function).second) return;
        const auto body = bodies_.find(function);
        if (body == bodies_.end()) return;
        for (const auto& node : body->second->instructions) read_in(node, classes, seen, found);
    }

    void read_in(const IrNode& node, const std::set<SymbolId>& classes, std::set<SymbolId>& seen,
                 std::set<SymbolId>& found) const {
        if (valid(node.symbol) && classes.contains(symbol(node.symbol).owner)) {
            const auto& member = symbol(node.symbol);
            if ((member.kind == SymbolKind::Field || member.kind == SymbolKind::Function) && secret(node.symbol))
                found.insert(node.symbol);
            // A helper of the class: what it reads is read by the text that calls it.
            if (member.kind == SymbolKind::Function && (!member.exported || has_tag(member, TagId::Internal)))
                read_in(node.symbol, classes, seen, found);
        }
        for (const auto& part : node.operands) read_in(part, classes, seen, found);
        for (const auto& part : node.body) read_in(part, classes, seen, found);
        for (const auto& part : node.alternative) read_in(part, classes, seen, found);
    }

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id < program_.symbols.size(); }

    // A constant: a static constant of a class, or a module's `const` or `last` binding (which NeuraIR does not tell
    // apart), fixed when the module starts. Every such integer of the library is a protocol or format number.
    bool static_constant(SymbolId id) const {
        return constants_.contains(id) || (symbol(id).kind == SymbolKind::Global && symbol(id).constant);
    }

    // Hidden from a program: an `internal` path component, an unexported owner, or .Internal on the declaration
    // or an enclosing one.
    bool hidden(SymbolId id) const {
        if (visibility_.internal(id)) return true;
        const auto file = source_file(program_, id);
        for (auto scope = id; valid(scope) && scope != file; scope = symbol(scope).owner) {
            if (has_tag(symbol(scope), TagId::Internal)) return true;
            if (symbol(scope).owner == scope) break;
        }
        return false;
    }

    std::string qualified(SymbolId id) const {
        std::vector<std::string> names;
        const auto file = source_file(program_, id);
        for (auto scope = id; valid(scope) && scope != file; scope = symbol(scope).owner) {
            if (!is_static_scope(symbol(scope))) names.push_back(symbol(scope).name);
            if (symbol(scope).owner == scope) break;
        }
        std::string out;
        for (auto it = names.rbegin(); it != names.rend(); ++it) out += (out.empty() ? "" : ".") + *it;
        return out;
    }

    // The words of a name, split at '_' and before a capital after a lower-case letter, in lower case.
    static std::vector<std::string> words(std::string_view name) {
        std::vector<std::string> out(1);
        for (std::size_t i = 0; i < name.size(); ++i) {
            const char c = name[i];
            if (c == '_') {
                if (!out.back().empty()) out.emplace_back();
                continue;
            }
            const bool upper = c >= 'A' && c <= 'Z';
            if (upper && i > 0 && name[i - 1] >= 'a' && name[i - 1] <= 'z' && !out.back().empty()) out.emplace_back();
            out.back() += upper ? static_cast<char>(c - 'A' + 'a') : c;
        }
        if (out.back().empty()) out.pop_back();
        return out;
    }

    // A name with a word that says it is an ID or a host object.
    static bool id_name(std::string_view name) {
        static const std::set<std::string> said = {"id",     "ids",        "handle", "handles",    "socket",
                                                   "sock",   "request",    "opened", "descriptor", "fd",
                                                   "stream", "connection", "lease"};
        return std::ranges::any_of(words(name), [](const std::string& word) { return said.contains(word); });
    }

    // An integer of any width, or a type that holds one: a tuple, an array or list (a variadic parameter is a
    // list), an Optional or another generic instance, or a function value's parameter or result.
    static bool holds_id(const IrType& type) {
        if (type.kind == TypeKind::Integer) return true;
        if (bytes(type)) return false;
        return std::ranges::any_of(type.arguments, [](const IrType& part) { return holds_id(part); });
    }

    // A byte string (a list or array of uint8): encoded data, never a host ID.
    static bool bytes(const IrType& type) {
        return (type.kind == TypeKind::List || type.kind == TypeKind::Array) && type.arguments.size() == 1 &&
               type.arguments[0].kind == TypeKind::Integer && type.arguments[0].name == "uint8";
    }

    // A place with no name of its own (a result, an unnamed variant payload, a function value's parameter), judged by
    // type alone: a 64-bit integer, the width of every host ID, or a type that holds one.
    static bool wide_id(const IrType& type) {
        if (type.kind == TypeKind::Integer) return type.name == "int64" || type.name == "uint64";
        return std::ranges::any_of(type.arguments, [](const IrType& part) { return wide_id(part); });
    }
};

// std/core/string-builder.nra is Std.Core.StringBuilder.
std::string module_name(const std::string& path) {
    std::string out;
    bool upper = true;
    for (const char c : std::string_view(path).substr(0, path.size() - 4)) {
        if (c == '/') {
            out += '.';
            upper = true;
        } else if (c == '-') {
            upper = true;
        } else {
            out += upper && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
            upper = false;
        }
    }
    return out;
}

// Every module a program can import, as the source loader maps names to files (E0702 refuses the others).
std::vector<std::string> public_modules(const fs::path& library) {
    std::vector<std::string> names;
    for (const auto& entry : fs::recursive_directory_iterator(library / "std")) {
        if (!entry.is_regular_file() || entry.path().extension() != ".nra") continue;
        const auto path = entry.path().lexically_relative(library).generic_string();
        const auto name = module_name(path);
        if (!internal_library_path(path) && module_path(name).generic_string() == path) names.push_back(name);
    }
    std::ranges::sort(names);
    return names;
}

fs::path write_walk(const fs::path& directory, const std::vector<std::string>& modules) {
    const auto path = directory / "walk.nra";
    std::ofstream out(path);
    out << "import Std.Program as program;\n";
    for (std::size_t i = 0; i < modules.size(); ++i) out << "import " << modules[i] << " as m" << i << ";\n";
    out << "\nexport let Main = module : program.Entry (\n"
           "    export override let main = func(args: string[]) -> program.ExitCode {\n"
           "        return program.ExitCode.Ok;\n"
           "    };\n"
           ");\n";
    out.close();
    return fs::canonical(path);
}

BoundaryScan scan(const fs::path& walk, const fs::path& library) {
    IrProgram program;
    try {
        program = lower_sources({walk}, {walk.parent_path()}, fs::canonical(library));
    } catch (const Diagnostic& error) {
        fail(std::string("the walk program does not lower: ") + std::string(error.code()) + " " + error.what());
    }
    BoundaryScan result(program);
    result.run();
    return result;
}

std::string listed(const std::vector<std::string>& rows) {
    std::string out;
    for (const auto& row : rows) out += "\n    " + row;
    return out.empty() ? "\n    (none)" : out;
}

void check_rows(const BoundaryScan& found, const std::vector<std::string>& expected, std::string_view what) {
    check(found.unexplained.empty(),
          std::string(what) + ": LibraryVisibility calls these types internal but no hidden declaration was found:" +
              listed(found.unexplained));
    auto wanted = expected;
    std::ranges::sort(wanted);
    check(found.rows == wanted,
          std::string(what) + ": rows differ.\n  found:" + listed(found.rows) + "\n  expected:" + listed(wanted));
}

fs::path scratch(std::string_view name) {
    const auto directory = fs::temp_directory_path() /
                           (std::string(name) + "-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::remove_all(directory);
    fs::create_directories(directory);
    return directory;
}

// One member of each kind in a copy of the library. Secret is hidden by its unexported owner, Tagged by its tag
// and Hidden.Core and Hidden.Unreached by their module's `internal` path component.
constexpr const char* fixture_hidden = R"(export let Hidden = module (
    export let Core = class (
        export let n: int32 = 0;
    );
    export let Unreached = class (
        export let n: int32 = 0;
    );
);
)";

constexpr const char* fixture_boundary = R"(import Std.Zz.Internal.Hidden as hidden;
import * from Std.Core.Optional;

export let Boundary = module (
    let Secret = class (
        export let n: int32 = 0;
    );
    .Internal
    export let Tagged = class (
        export let n: int32 = 0;
    );
    let Probe = interface (
        let n = func -> int32;
    );
    let Probed = class implements Probe (
        export let n = func -> int32 => 1;
    );
    let Base = class (
        export let leak = func -> Secret => new Secret();
        export let take_back = func(t: Tagged) -> int32 => t.n;
    );

    export let global_core: List<hidden.Core> = new;
    export let maybe = func -> Secret? => nil;
    export let many = func -> List<Tagged> => new;
    export let maker = func -> func() -> Secret => new func() -> Secret => new Secret();
    export let probe = func -> Probe => new Probed();
    export let take = func(core: hidden.Core) -> int32 => core.n;
    export let sealed = func(u: hidden.Unreached) -> int32 => u.n;
    export let visit = func(each: func(Tagged) -> void) {
        each(new Tagged());
    };
    export let supply = func(make: func() -> hidden.Core) -> int32 => make().n;
    .Internal
    export let tagged_member = func -> Secret => new Secret();

    export let Holder = class (
        export static let shared: List<Secret> = new;
        export last on_secret: func(Secret) -> void;
        export let held: Tagged? = nil;
            | get: held;
        export let init = func(callback: func(Secret) -> void) {
            on_secret = callback;
        };
    );
    export const Choice = enum (
        Held(Secret),
        Empty,
    );
    export let Source = interface (
        let core = func -> Tagged;
    );
    export let Built = class (
        .Internal
        export let init = func(core: hidden.Core) {};
    );
    export let Derived = class:Base ();
);
)";

} // namespace

NEURA_TEST(boundary, each_kind_of_hand_out_and_replay_is_found) {
    const auto directory = scratch("neura-boundary-fixture");
    const auto library = directory / "library";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    fs::create_directories(library / "std" / "zz" / "internal");
    std::ofstream(library / "std" / "zz" / "internal" / "hidden.nra") << fixture_hidden;
    std::ofstream(library / "std" / "zz" / "boundary.nra") << fixture_boundary;
    const auto walk = write_walk(directory, {"Std.Zz.Boundary"});
    const auto found = scan(walk, library);
    fs::remove_all(directory);
    // `tagged_member`, Built's tagged constructor and `sealed` (whose Unreached nothing hands out) give no row.
    check_rows(found,
               {
                   "callback-field-parameter Boundary.Holder.on_secret: Boundary.Secret",
                   "callback-parameter Boundary.Holder.init(callback): Boundary.Secret",
                   "callback-parameter Boundary.visit(each): Boundary.Tagged",
                   "field Boundary.Holder.held: Boundary.Tagged",
                   "field Boundary.Holder.on_secret: Boundary.Secret",
                   "global Boundary.global_core: Hidden.Core",
                   "interface-result Boundary.Source.core: Boundary.Tagged",
                   "replay-callback-result Boundary.supply(make): Hidden.Core",
                   "replay-parameter Boundary.Derived.take_back(t) (from Boundary.Base): Boundary.Tagged",
                   "replay-parameter Boundary.take(core): Hidden.Core",
                   "result Boundary.Derived.leak (from Boundary.Base): Boundary.Secret",
                   "result Boundary.maker: Boundary.Secret",
                   "result Boundary.many: Boundary.Tagged",
                   "result Boundary.maybe: Boundary.Secret",
                   "result Boundary.probe: Boundary.Probe",
                   "static Boundary.Holder.shared: Boundary.Secret",
                   "variant-payload Boundary.Choice.Held: Boundary.Secret",
               },
               "the fixture module");
}

NEURA_TEST(boundary, public_library_members_hand_out_only_the_listed_internal_types) {
    const auto library = environment.source_dir / "stdlib";
    const auto modules = public_modules(library);
    check(modules.size() > 300, "the public module list is complete (" + std::to_string(modules.size()) + ")");
    const auto directory = scratch("neura-boundary-library");
    const auto walk = write_walk(directory, modules);
    const auto found = scan(walk, library);
    fs::remove_all(directory);
    check_rows(found,
               {
                   // A route's and a group's middleware: the program built every layer in the list.
                   "field Http.Route.layers: Http.Layer",
                   "field Http.Routes.layers: Http.Layer",
                   // Sequence's internal constructor form: Pull is a one-variant argument that only keeps the
                   // type of the library's callbacks apart from `func() -> T`. A program receives Pull.Next and
                   // can only pass it back.
                   "callback-parameter Sequence.Sequence.init(more): Sequence.Pull",
                   "callback-parameter Sequence.Sequence.init(pull): Sequence.Pull",
                   // The same family: the value a program passes back here is the Pull the library handed its
                   // callbacks above.
                   "replay-parameter Sequence.Sequence.init(request): Sequence.Pull",
               },
               "the public standard library");
}

std::vector<std::string> plumbing(const fs::path& walk, const fs::path& library) {
    IrProgram program;
    try {
        program = lower_sources({walk}, {walk.parent_path()}, fs::canonical(library));
    } catch (const Diagnostic& error) {
        fail(std::string("the walk program does not lower: ") + std::string(error.code()) + " " + error.what());
    }
    PlumbingScan found(program);
    found.run();
    return found.rows;
}

void check_plumbing(const std::vector<std::string>& found, std::vector<std::string> wanted, std::string_view what) {
    std::ranges::sort(wanted);
    check(found == wanted,
          std::string(what) + ": plumbing rows differ.\n  found:" + listed(found) + "\n  expected:" + listed(wanted));
}

// One member of each kind, two the scan leaves out (one tagged .Internal, one not exported), and the shapes of a
// host ID written to slip past a name-and-type check. Every member whose name starts with `out_` is out of reach:
// the check judges a value by the name that holds it, so an integer whose name does not say it is an ID (a
// parameter, field, global or tuple named otherwise, a function's result named otherwise) gives no row, and
// neither does a module constant, whatever its name, or a byte string. `out_root` is the shape of the `root: uint64`
// parameters of `Std.Ui.Host` and its implementations (`ModelHost`, the web host): "root" is not an ID word, since
// that number is one the host implementer chooses, not a host ID. The test
// lists them as giving none, so that a change in what the scan sees changes this statement too.
constexpr const char* fixture_plumbing = R"nra(import Std.Core.Optional as optional;

export let Plumbing = module (
    const IdOutcome = enum (Ok(int64), Error(uint32));
    export let listen = func(host: string, port: int) -> IdOutcome host("neura.net.listen", 1);
    .Hidden
    export let shown = func -> int => 1;
    .[Hidden, Internal]
    export let tagged = func(socket: int64) -> int64 => socket;

    export const Event = enum (Accepted(int64), Closed);
    export const Rec = record (handle: int64, label: string);

    export let plain = func(handle: int64) -> int => 0;
    export let defaulted = func(handle: int64 = 3) -> int => 0;
    export let tuple = func(handle_pair: (int64, string)) -> int => 0;
    export let by_abbreviation = func(sock: int64) -> int => 0;
    export let by_link = func(connection: int64) -> int => 0;
    export let by_flow = func(stream: int64) -> int => 0;
    export let by_loan = func(lease: int64) -> int => 0;
    export let by_number = func(descriptor: int32) -> int => 0;
    export let plural = func(handles: List<int64>) -> int => 0;
    export let variadic = func(ids: ...int64) -> int => 0;
    export let camel = func(socketId: int64) -> int => 0;
    export let narrow = func(handle: int32) -> int => 0;
    export let word = func(handle: int) -> int => 0;
    export let short = func(handle: uint16) -> int => 0;
    export let maybe = func(handle: int64?) -> int => 0;
    export let listed = func(handle: List<int64>) -> int => 0;
    export let array = func(handle: int64[]) -> int => 0;
    export let fd_result = func -> int64? => nil;
    export let out_bytes = func(request: List<uint8>) -> int => 0;
    export let out_root = func(root: uint64) -> int => 0;
    export let stream_pair = func -> (int64, string) => (0, "");
    export let callback: func(int64) -> int = func(handle: int64) -> int => 0;

    export let out_tuple = func(pair: (int64, string)) -> int => 0;
    export let out_result = func -> int64 => 0;
    export let out_result_tuple = func -> (int64, string) => (0, "");
    export let out_result_optional = func -> int64? => nil;
    export let out_global: int64 = 0;
    export const OutConstantStream: int64 = 3;
    export last out_last_handle: int64 = 4;

    export let Holder = class (
        export last handle: uint32;
        export last handles: List<int64>;
        export last out_number: int64;
        export let init = func(opened: int64) {
            handle = 0;
            handles = new;
            out_number = opened;
        };
        export static const make = func(sock: int64) -> Holder => new Holder(sock);
        export static const make_sock = func(fd_number: int64) -> Holder => new Holder(fd_number);
        export let socket_id = func -> uint64 => 0;
        export let ask = func(service: string) -> int => 0;
        let unexported = func(id: int64) -> int64 => id;
    );

    // A program's own UI host chooses the number; the text of the class must not hand it back.
    export let Root = class (
        let handle: uint64;
        let label: string;
        .Internal
        export let host_handle = func -> uint64 => handle;
        export let init = func(name: string) {
            handle = 0;
            label = name;
        };
        export override let to_string = func -> string => "Root(handle " + handle.to_string() + ")";
        export let describe = func -> string => text();
        let text = func -> string => host_handle().to_string();
        export let out_label = func -> string => label;
    );
    export const Tagged = record (.Internal secret: int, shown: int);
);
)nra";

NEURA_TEST(boundary, each_kind_of_plumbing_is_found) {
    const auto directory = scratch("neura-boundary-plumbing-fixture");
    const auto library = directory / "library";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    fs::create_directories(library / "std" / "zz");
    std::ofstream(library / "std" / "zz" / "plumbing.nra") << fixture_plumbing;
    const auto walk = write_walk(directory, {"Std.Zz.Plumbing"});
    auto found = plumbing(walk, library);
    fs::remove_all(directory);
    // Only the fixture's rows: the walk imports one module, but the library it loads has rows of its own.
    std::erase_if(found, [](const std::string& row) { return row.find(" Plumbing.") == std::string::npos; });
    check_plumbing(found,
                   {
                       "hidden Plumbing.shown",
                       "host Plumbing.listen",
                       "id-callable Plumbing.callback",
                       "id-field Plumbing.Holder.handle",
                       "id-field Plumbing.Holder.handles",
                       "id-field Plumbing.Rec.handle",
                       "id-parameter Plumbing.Holder.ask(service)",
                       "id-parameter Plumbing.Holder.init(opened)",
                       "id-parameter Plumbing.Holder.make(sock)",
                       "id-parameter Plumbing.Holder.make_sock(fd_number)",
                       "id-parameter Plumbing.Rec.init(handle)",
                       "id-parameter Plumbing.array(handle)",
                       "id-parameter Plumbing.by_abbreviation(sock)",
                       "id-parameter Plumbing.by_flow(stream)",
                       "id-parameter Plumbing.by_link(connection)",
                       "id-parameter Plumbing.by_loan(lease)",
                       "id-parameter Plumbing.by_number(descriptor)",
                       "id-parameter Plumbing.camel(socketId)",
                       "id-parameter Plumbing.defaulted(handle)",
                       "id-parameter Plumbing.listed(handle)",
                       "id-parameter Plumbing.maybe(handle)",
                       "id-parameter Plumbing.narrow(handle)",
                       "id-parameter Plumbing.plain(handle)",
                       "id-parameter Plumbing.plural(handles)",
                       "id-parameter Plumbing.short(handle)",
                       "id-parameter Plumbing.tuple(handle_pair)",
                       "id-parameter Plumbing.variadic(ids)",
                       "id-parameter Plumbing.word(handle)",
                       "id-payload Plumbing.Event.Accepted(0)",
                       "id-result Plumbing.Holder.socket_id",
                       "internal-text Plumbing.Root.describe: Plumbing.Root.handle",
                       "internal-text Plumbing.Root.describe: Plumbing.Root.host_handle",
                       "internal-text Plumbing.Root.to_string: Plumbing.Root.handle",
                       "internal-text Plumbing.Tagged.to_string: Plumbing.Tagged.secret",
                       "id-result Plumbing.fd_result",
                       "id-result Plumbing.stream_pair",
                   },
                   "the fixture module");
}

NEURA_TEST(boundary, plumbing_of_the_public_library_is_internal) {
    const auto library = environment.source_dir / "stdlib";
    const auto directory = scratch("neura-boundary-plumbing");
    const auto walk = write_walk(directory, public_modules(library));
    const auto found = plumbing(walk, library);
    fs::remove_all(directory);
    std::vector<std::string> wanted = {
        // The members a `select` calls: the statement's lowering calls them from the program's own function, so
        // they cannot be .Internal until a generated call can be told from a written one. What select_handle
        // returns is accepted by no program-reachable member (Task's and Pending's constructors are not
        // exported or take a library seal; a channel State goes back only through constructors that take a
        // library seal). Called by hand, a finisher whose result carries a value takes it from the operation or
        // traps; send_selected and Timer.wait_selected only translate the code, so code 0 reads Sent on a closed
        // channel and Fired on a timer that has not fired, an answer outside the select protocol that a select
        // itself never gives (tests/concurrency/select-by-hand.nra, `typed` and `honest`).
        "hidden Channel.Receiver.receive_selected",
        "hidden Channel.Receiver.select_handle",
        "hidden Channel.Sender.select_handle",
        "hidden Channel.Sender.send_selected",
        "hidden Pending.Pending.select_handle",
        "hidden Pending.Pending.wait_selected",
        "hidden Task.Task.join_selected",
        "hidden Task.Task.select_handle",
        "hidden Timer.Timer.select_handle",
        "hidden Timer.Timer.wait_selected",
        "id-result Pending.Pending.select_handle",
        "id-result Task.Task.select_handle",
        // Public desktop API (Stdlib.md, Std.Desktop): a window by its handle, and a call's request ID, which a
        // program builds a Call around to test its Dispatcher. Replies go through Context.run. The window host
        // refuses a window number it never handed out or whose window is closed, and drops a reply to a call ID
        // it never sent (tests/desktop/bridge_test.js).
        "id-field Desktop.Call.id",
        "id-field Desktop.Window.handle",
        "id-parameter Desktop.Call.init(call_id)",
        "id-parameter Desktop.Context.window(handle)",
        "id-parameter Desktop.Host.window(handle)",
        // The host checks that the handle is one of this run's and of the stated kind (program or map; a stream
        // socket); the eBPF group is its own capability; the library's tests build these from made-up numbers.
        "id-field Ebpf.LoadedMap.handle",
        "id-field Ebpf.LoadedProgram.handle",
        "id-parameter Ebpf.LoadedMap.init(host_handle)",
        "id-parameter Ebpf.LoadedProgram.init(host_handle)",
        "id-parameter Ebpf.map_update(socket_handle)",
        // Protocol stream, session and setting IDs (QUIC, HTTP/2, HTTP/3, WebTransport), not host objects.
        "id-field H2.FrameHeader.stream_id",
        "id-field QuicStream.QuicStream.id",
        "id-field Session.WebTransportSession.session_id",
        "id-parameter H3.H3Connection.send_frame(stream_id)",
        "id-parameter H3.Settings.add(id)",
        "id-parameter H3.Settings.get_or(id)",
        "id-parameter H3.is_reserved_setting(id)",
        "id-parameter StreamId.PeerStreams.receive(id)",
        "id-parameter StreamId.index_of(id)",
        "id-parameter StreamId.is_bidirectional(id)",
        "id-parameter StreamId.is_client_initiated(id)",
        "id-parameter StreamId.may_receive(id)",
        "id-parameter StreamId.may_send(id)",
        "id-parameter StreamId.type_of(id)",
        "id-parameter Wire.Datagram.init(session_id)",
        "id-parameter Wire.is_bidirectional(id)",
        "id-parameter Wire.is_client_initiated(id)",
        "id-parameter Wire.is_valid_session_id(id)",
        "id-parameter Wire.stream_type(id)",
        "id-result StreamId.StreamIdAllocator.opened",
        "id-result Wire.nth_stream_id",
        // gRPC and DNS service names, not host service names.
        "id-parameter Health.HealthService.check(service)",
        "id-parameter Health.HealthService.clear_status(service)",
        "id-parameter Health.HealthService.set_status(service)",
        "id-parameter Health.HealthService.watch(service)",
        "id-parameter Health.check_remote(service)",
        "id-parameter Health.encode_request(service)",
        "id-parameter HealthServer.HealthRegistry.check(service)",
        "id-parameter HealthServer.HealthRegistry.clear_status(service)",
        "id-parameter HealthServer.HealthRegistry.set_status(service)",
        "id-parameter HealthServer.HealthRegistry.subscribe(service)",
        "id-parameter NaptrLookup.NaptrLookup.follow(service)",
        "id-parameter NaptrLookup.NaptrRule.offers(service)",
        "id-parameter NaptrLookup.matching_rules(service)",
        "id-parameter Reflection.ReflectionRegistry.methods_of(service)",
        "id-parameter SrvLookup.SrvLookup.lookup(service)",
        "id-parameter SrvLookup.SrvLookup.socket_addresses(service)",
        "id-parameter SrvLookup.service_name(service)",
        // QUIC stream numbers inside the connection the object holds: the host looks a stream up in that
        // connection's own table, and a number that is a live stream of another connection is InvalidInput there
        // (tests/host-standalone/quic-provider.cpp). The numbers a connection returns are its own streams.
        "id-parameter QuicConnection.QuicConnection.close_stream(stream)",
        "id-parameter QuicConnection.QuicConnection.finish_stream(stream)",
        "id-parameter QuicConnection.QuicConnection.receive_on(stream)",
        "id-parameter QuicConnection.QuicConnection.send_on(stream)",
        "id-result QuicConnection.QuicConnection.accept_stream",
        "id-result QuicConnection.QuicConnection.open_stream",
        // The same calls of a WebTransport session: its constructor is .Internal and no library function makes
        // one, so a program holds none; its QUIC calls are stubs that trap.
        "id-parameter Session.WebTransportSession.finish_stream(stream)",
        "id-parameter Session.WebTransportSession.receive_on(stream)",
        "id-parameter Session.WebTransportSession.send_on(stream)",
        "id-result Session.WebTransportSession.accept_stream",
        "id-result Session.WebTransportSession.open_stream",
        // A count: the most streams a QUIC connection takes over its life.
        "id-field QuicConfig.QuicConfig.stream_lifetime",
        // Protocol numbers: HTTP/2 stream IDs, settings and window sizes, HTTP/3 setting IDs, a DNS message ID,
        // HPKE algorithm IDs and the stream type a WebTransport stream header carries.
        "id-field H2.H2Settings.connection_buffer",
        "id-field H2.H2Settings.stream_window",
        "id-field H2.Settings.ids",
        "id-field H3.Settings.ids",
        "id-field Message.Header.id",
        "id-parameter H2.FrameHeader.init(stream)",
        "id-parameter H2.Settings.add(id)",
        "id-parameter H2.Settings.get_or(id)",
        "id-parameter Message.query(id)",
        "id-result H2.H2ServerStream.id",
        "id-result H2.H2Stream.id",
        "id-result Hpke.aead_id",
        "id-result Hpke.kdf_id",
        "id-result Hpke.kem_id",
        "id-result Wire.read_stream_header",
        // Plain values: integers a Biscuit fact, a foreign call or a variadic argument carries, a date, cache
        // lifetimes in seconds and a body length.
        "id-payload BiscuitExternals.ExternalMapKey.Integer(0)",
        "id-payload BiscuitExternals.ExternalValue.Date(0)",
        "id-payload BiscuitExternals.ExternalValue.Integer(0)",
        "id-payload Cache.Lifetime.Expires(0)",
        "id-payload Cache.Lifetime.Heuristic(0)",
        "id-payload Cache.Lifetime.MaxAge(0)",
        "id-payload Cache.Lifetime.SharedMaxAge(0)",
        "id-payload ForeignValue.ForeignValue.Int64(0)",
        "id-payload ForeignValue.ForeignValue.UInt64(0)",
        "id-payload Variadic.Argument.Signed(0)",
        "id-payload Variadic.Argument.Unsigned(0)",
        "id-payload Wire.BodyFraming.Length(0)",
        // Counters the program owns: health watcher numbers that a HealthService or HealthRegistry hands out and
        // looks up in its own table.
        "id-field Health.Watcher.id",
        "id-parameter Health.HealthService.cancel_watch(id)",
        "id-parameter HealthServer.HealthRegistry.unsubscribe(id)",
        "id-parameter Health.Watcher.init(watcher_id)",
        // A command ticket: a Root's own counter, consumed by Root.complete through Commands.run, which looks it up
        // in that root's tickets. No host service takes a ticket. A program's TaskHost that reports one that has
        // not completed drops that run: its command forgets the ticket and stays Running.
        "id-payload Ui.Wake.Completed(0)",
        // A test transport's next message ID.
        "id-field DnsTransport.MemoryTransport.wrong_id_next",
        // Text that reads an internal member or a hidden ID-like field, and names only what the program knows:
        // the window number Window.handle gives, the counts of streams this side opened, and the URL and CSS
        // value the program passed to Std.Ui.url and to the CSS value functions of Std.Ui.
        "internal-text Desktop.Call.to_string: Desktop.Call.window_handle",
        "internal-text StreamId.StreamIdAllocator.to_string: StreamId.StreamIdAllocator.bidirectional_opened",
        "internal-text StreamId.StreamIdAllocator.to_string: StreamId.StreamIdAllocator.unidirectional_opened",
        "internal-text Ui.CssValue.to_string: Ui.CssValue.unit",
        "internal-text Ui.CssValue.to_string: Ui.CssValue.value",
        "internal-text Ui.Url.to_string: Ui.Url.text",
    };
    check_plumbing(found, wanted, "the public standard library");
}

} // namespace neura::testing
