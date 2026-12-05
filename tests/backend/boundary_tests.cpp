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
    out << "let program = import:Std.Program;\n";
    for (std::size_t i = 0; i < modules.size(); ++i) out << "let m" << i << " = import:" << modules[i] << ";\n";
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

constexpr const char* fixture_boundary = R"(let hidden = import:Std.Zz.Internal.Hidden;
let.promote _ = import:Std.Core.Optional;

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

    export let global_core: hidden.Core[list] = new;
    export let maybe = func -> Optional<Secret> => Optional<Secret>.None;
    export let many = func -> Tagged[list] => new;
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
        export static let shared: Secret[list] = new;
        export last on_secret: func(Secret) -> void;
        export let held: Optional<Tagged> = Optional<Tagged>.None;
            | get: held;
        export let init = func(callback: func(Secret) -> void) {
            on_secret = callback;
        };
    );
    export let Choice = enum (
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

} // namespace neura::testing
