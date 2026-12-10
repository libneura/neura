#include "nil_table.hpp"

#include "attributes.hpp"
#include "reference_storage.hpp"
#include "tags.hpp"

#include <atomic>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace neura {
namespace {

enum class State : std::uint8_t { Present, Unknown, Nil };

const char* state_name(State state) {
    switch (state) {
    case State::Present: return "present";
    case State::Unknown: return "unknown";
    case State::Nil: return "nil";
    }
    return "present";
}

bool reference_type(const IrType& type) {
    return type.kind == TypeKind::Object && !is_primitive_reference(type) && !type.name.starts_with("$box");
}

// `Optional<C>` for a reference type `C`: the generic form, or a specialized
// instance (`optional_instances`: the instances whose `Some` holds a reference).
bool optional_reference(const std::set<SymbolId>& optional_instances, const IrType& type) {
    if (type.kind != TypeKind::Enum) return false;
    if (type.name == "Optional") return type.arguments.size() == 1 && reference_type(type.arguments.front());
    return type.name.starts_with("Optional<") && optional_instances.contains(type.symbol);
}

// The element type of an array or list of references, if `type` is one.
const IrType* reference_element(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1 &&
        reference_type(type.arguments.front()))
        return &type.arguments.front();
    return nullptr;
}

std::string type_text(const IrType& type) {
    std::string text;
    if (type.kind == TypeKind::Array) text = "array";
    else if (type.kind == TypeKind::List) text = "list";
    else text = type.name;
    if (!type.arguments.empty()) {
        text += '<';
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            if (i) text += ", ";
            text += type_text(type.arguments[i]);
        }
        text += '>';
    }
    return text;
}

void print_quoted(std::ostream& output, const std::string& text) {
    output << '"';
    for (const char c : text) {
        if (c == '"' || c == '\\') output << '\\';
        output << c;
    }
    output << '"';
}

void print_at(std::ostream& output, const Span& span) {
    if (span.file.empty()) return;
    output << " at ";
    print_quoted(output, span.file);
    output << ':' << span.line << ':' << span.column;
}

// Where a declaration is written, and whether it is exported.
void print_declared(std::ostream& output, const IrSymbol& symbol) {
    if (!symbol.span.file.empty()) {
        output << " declared ";
        print_quoted(output, symbol.span.file);
        output << ':' << symbol.span.line << ':' << symbol.span.column;
    }
    if (symbol.exported) output << " export";
}

const char* kind_name(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Parameter: return "parameter";
    case SymbolKind::Local: return "local";
    case SymbolKind::Field: return "field";
    case SymbolKind::Global: return "global";
    case SymbolKind::Function: return "result";
    default: return "declaration";
    }
}

using SpanKey = std::tuple<std::string, std::size_t, std::size_t>;

SpanKey key_of(const Span& span) { return {span.file, span.offset, span.length}; }

// A source of values for a slot: a fixed state, or the state of another slot.
// An atom read from a slot keeps the read (`read`, the node) and whether the
// nil analysis proves the read present (`narrowed`): the table counts such a
// read as present; the graph prints it with the slot, for the migrator to
// judge against the revised narrowing rule. `cast` numbers the class cast
// the value went through, if any.
struct Atom {
    State state = State::Present;
    std::string reason;
    Span span;
    std::optional<std::size_t> slot;
    bool narrowed = false;
    const IrNode* read = nullptr;
    std::optional<std::size_t> cast{};
};

struct Value {
    std::vector<Atom> atoms;
    // The values written into a collection literal's elements.
    std::vector<Atom> elements;
    // The element slot of the declaration the value was read from.
    std::optional<std::size_t> element_slot;
};

struct Contribution {
    std::size_t destination;
    Atom atom;
    std::string edge;
};

struct Slot {
    SymbolId symbol;
    bool element;
    State state = State::Present;
    std::string reason;
    Span at;
    std::optional<std::size_t> from;
};

class Table {
public:
    explicit Table(const IrProgram& program, bool graph = false) : program_(program), graph_(graph) {
        for (const auto& [span, binding] : program.non_nil_uses) narrowed_.insert(key_of(span));
        for (const auto& instance : program.instances) instances_.emplace(instance.instance, &instance);
        for (const auto& instance : program.function_instances) function_instances_.emplace(instance.instance, &instance);
        for (const auto& item : program.symbols) {
            if (item.kind == SymbolKind::Module || item.kind == SymbolKind::File) module_spans_.insert(key_of(item.span));
            if (item.kind == SymbolKind::Function && find_attribute(item, AttributeId::Generated))
                generated_sites_.insert({item.owner, key_of(item.span)});
            if (item.kind == SymbolKind::Variant && item.name == "Some" && item.payload_types.size() == 1 &&
                reference_type(item.payload_types.front()))
                optional_instances_.insert(item.owner);
        }
        for (SymbolId id = 0; id < program.symbols.size(); ++id) add_slots(id);
        link_overrides();
        if (graph_) seed_foreign_producers();
        for (const auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || in_template(body.owner)) continue;
            function_ = body.owner;
            // A generated body (a record's equals, hash_code and to_string,
            // and the copies of them made under another name at the same
            // place) compares each reference field with nil to tolerate it;
            // that is not evidence from the author that the field holds nil.
            const auto& owner = program.symbols[body.owner];
            generated_ = generated_sites_.contains({owner.owner, key_of(owner.span)});
            for (const auto& node : body.instructions) visit(node);
        }
        seed_unstored_fields();
        solve();
    }

    void print(std::ostream& output) const {
        output << "nil_table {\n";
        for (const auto& [id, reason] : optionals_) {
            const auto& symbol = program_.symbols[id];
            output << "  " << kind_name(symbol.kind) << " %" << id << ' ';
            print_quoted(output, symbol.name);
            output << " : " << type_text(symbol.type);
            print_declared(output, symbol);
            output << " optional\n";
        }
        for (const auto& slot : slots_) {
            const auto& symbol = program_.symbols[slot.symbol];
            output << "  " << kind_name(symbol.kind) << " %" << slot.symbol << (slot.element ? "[]" : "") << ' ';
            print_quoted(output, symbol.name);
            const auto* element = reference_element(symbol.type);
            output << " : " << type_text(slot.element && element ? *element : symbol.type);
            print_declared(output, symbol);
            output << ' ' << state_name(slot.state);
            if (slot.state != State::Present) {
                output << " reason=" << slot.reason;
                if (slot.from) {
                    const auto& source = slots_[*slot.from];
                    output << " from=%" << source.symbol << (source.element ? "[]" : "");
                }
                print_at(output, slot.at);
            }
            output << '\n';
        }
        output << "}\n";
        output << "nil_reads {\n";
        for (const auto& [span, slot, narrowed] : reads_) {
            const auto& source = slots_[slot];
            output << "  read %" << source.symbol << (source.element ? "[]" : "") << ' '
                   << (narrowed ? "narrowed" : "plain");
            print_at(output, span);
            output << '\n';
        }
        output << "}\n";
        output << "nil_equals {\n";
        for (const auto& call : equals_calls_) {
            // The argument's state, and the declaration it came through.
            auto state = State::Present;
            const Slot* from = nullptr;
            for (const auto& atom : call.argument.atoms) {
                const auto atom_state = atom.slot && !atom.narrowed ? slots_[*atom.slot].state : atom.state;
                const Slot* through = atom.slot ? &slots_[*atom.slot] : nullptr;
                if (atom_state > state) {
                    state = atom_state;
                    from = through;
                } else if (atom_state == state && !from) {
                    from = through;
                }
            }
            output << "  call " << call.kind << ' ' << state_name(state);
            if (from && state != State::Present) output << " from=%" << from->symbol << (from->element ? "[]" : "");
            print_at(output, call.span);
            output << '\n';
        }
        output << "}\n";
        print_constructors(output);
    }

    // The graph for the migrator (nil_table.hpp, print_nil_graph).
    void print_graph(std::ostream& output) const {
        output << "nil_graph {\n";
        // A template's declarations by place, to tell a slot whose written
        // type is a type parameter.
        std::map<std::tuple<std::string, std::size_t, SymbolKind, std::string>, SymbolId> templates;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (!in_template(id) || item.span.file.empty()) continue;
            templates.emplace(std::tuple{item.span.file, item.span.offset, item.kind, item.name}, id);
        }
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto& slot = slots_[i];
            const auto& item = symbol(slot.symbol);
            const auto* element = reference_element(item.type);
            output << "  slot " << i << ' ' << kind_name(item.kind) << ' ';
            print_quoted(output, item.name);
            output << " sym=" << slot.symbol << " elem=" << (slot.element ? 1 : 0) << " type=";
            print_quoted(output, canonical(slot.element && element ? *element : item.type));
            print_extent(output, item.span.file, item.span.offset, item.span.offset + item.span.length);
            output << ':' << item.span.line << ':' << item.span.column;
            // A parameter is part of its function's exported signature.
            const auto& owner = item.kind == SymbolKind::Parameter && valid(item.owner) ? symbol(item.owner) : item;
            output << " export=" << (item.exported || owner.exported ? 1 : 0) << " public=" << (visible(slot.symbol) ? 1 : 0)
                   << " synthetic=" << (synthetic(slot.symbol) ? 1 : 0)
                   << " path=";
            print_quoted(output, owner_path(slot.symbol));
            // A generic function's instance carries its arguments in its
            // name; its result's template is the generic itself.
            auto template_id = no_symbol;
            if (const auto found = templates.find(std::tuple{item.span.file, item.span.offset, item.kind, item.name});
                found != templates.end())
                template_id = found->second;
            else if (const auto function = function_instances_.find(slot.symbol); function != function_instances_.end())
                template_id = function->second->generic;
            if (valid(template_id)) {
                const auto& written = symbol(template_id).type;
                const auto* written_element = reference_element(written);
                const auto* template_element =
                    (written.kind == TypeKind::Array || written.kind == TypeKind::List) && written.arguments.size() == 1
                        ? &written.arguments.front() : nullptr;
                (void)written_element;
                output << " template=";
                print_quoted(output, canonical(slot.element && template_element ? *template_element : written));
            }
            const auto instance = instance_of(slot.symbol);
            if (!instance.empty()) {
                output << " instance=";
                print_quoted(output, instance);
            }
            output << '\n';
        }
        for (const auto& contribution : contributions_) {
            const auto& atom = contribution.atom;
            if (atom.slot) {
                output << "  edge " << *atom.slot << ' ' << contribution.destination << ' ' << contribution.edge;
                print_read(output, atom);
                print_extent(output, atom.span.file, atom.span.offset, atom.span.offset + atom.span.length);
                output << '\n';
            } else if (atom.state == State::Nil) {
                output << "  seed " << contribution.destination << ' ' << atom.reason << ' ' << contribution.edge;
                print_extent(output, atom.span.file, atom.span.offset, atom.span.offset + atom.span.length);
                output << '\n';
            }
        }
        for (const auto& use : uses_) {
            output << "  use " << *use.atom.slot << ' ' << use.kind << " type=";
            print_quoted(output, use.type);
            print_read(output, use.atom);
            if (use.generated) output << " generated";
            print_extent(output, use.file, use.begin, use.end);
            output << '\n';
        }
        for (std::size_t i = 0; i < casts_.size(); ++i) {
            const auto& cast = casts_[i];
            output << "  cast " << i << " type=";
            print_quoted(output, cast.type);
            if (cast.generated) output << " generated";
            print_extent(output, cast.file, cast.begin, cast.end);
            output << '\n';
        }
        for (const auto& call : equals_calls_) {
            output << "  equals " << call.kind << " slots=";
            bool first = true;
            for (const auto& atom : call.argument.atoms) {
                if (!atom.slot) continue;
                if (!first) output << ',';
                first = false;
                output << *atom.slot << ':' << narrowing(atom);
            }
            if (first) output << '-';
            print_extent(output, call.span.file, call.span.offset, call.span.offset + call.span.length);
            output << '\n';
        }
        for (const auto& foreign : foreign_) {
            output << "  foreign " << foreign.kind;
            print_extent(output, foreign.file, foreign.begin, foreign.end);
            if (foreign.receiver_end > foreign.receiver_begin)
                output << " receiver=" << foreign.receiver_begin << ':' << foreign.receiver_end - foreign.receiver_begin;
            output << '\n';
        }
        // Each generic declaration with the number of its instances: the
        // graph holds no slots for the body of a generic this program never
        // instantiates, and the migrator reports those it never saw.
        std::map<SymbolId, std::size_t> instance_counts;
        for (const auto& [instance, record] : instances_) ++instance_counts[record->generic];
        for (const auto& [instance, record] : function_instances_) ++instance_counts[record->generic];
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.generics.empty() || item.span.file.empty()) continue;
            output << "  generic ";
            print_quoted(output, item.name);
            print_extent(output, item.span.file, item.span.offset, item.span.offset + item.span.length);
            output << ':' << item.span.line << ':' << item.span.column << " instances=" << instance_counts[id] << '\n';
        }
        // Each written type once, in the order lowering met them.
        std::set<std::tuple<std::string, std::size_t, std::size_t>> seen;
        for (const auto& written : program_.written_types) {
            if (!seen.insert({written.span.file, written.span.offset, written.span.length}).second) continue;
            output << "  type ";
            print_quoted(output, written.type);
            if (!written.parameter.empty()) {
                output << " parameter=";
                print_quoted(output, written.parameter);
            }
            print_extent(output, written.span.file, written.span.offset, written.span.offset + written.span.length);
            output << '\n';
        }
        // The places a derived JSON codec decodes `null` to nil, in the
        // order lowering met the codecs.
        for (const auto& json : program_.json_nulls) {
            output << "  json ";
            print_quoted(output, json.kind);
            output << " slot=" << json.slot << " optional=" << (json.optional ? 1 : 0);
            print_extent(output, json.place.file, json.place.offset, json.place.offset + json.place.length);
            output << " derive";
            print_extent(output, json.derive.file, json.derive.offset, json.derive.offset + json.derive.length);
            output << ':' << json.derive.line << ':' << json.derive.column << '\n';
        }
        output << "}\n";
        print_constructors(output);
    }

private:
    const IrProgram& program_;
    const bool graph_;
    std::map<SymbolId, const IrInstance*> instances_;
    std::map<SymbolId, const IrInstance*> function_instances_;
    struct Use {
        Atom atom;
        std::string kind;
        std::string file;
        std::size_t begin;
        std::size_t end;
        std::string type;
        bool generated;
    };
    std::vector<Use> uses_;
    struct Cast {
        std::string file;
        std::size_t begin;
        std::size_t end;
        std::string type;
        bool generated;
    };
    std::vector<Cast> casts_;
    struct Foreign {
        const char* kind;
        std::string file;
        std::size_t begin;
        std::size_t end;
        std::size_t receiver_begin;
        std::size_t receiver_end;
    };
    std::vector<Foreign> foreign_;
    std::vector<Slot> slots_;
    std::map<std::pair<SymbolId, bool>, std::size_t> index_;
    std::vector<std::pair<SymbolId, std::string>> optionals_;
    std::vector<Contribution> contributions_;
    std::set<SpanKey> narrowed_;
    std::set<SpanKey> module_spans_;
    std::set<SymbolId> optional_instances_;
    mutable std::set<SymbolId> helper_stored_;
    struct EqualsCall {
        Span span;
        const char* kind;
        Value argument;
    };
    std::vector<EqualsCall> equals_calls_;
    std::set<std::pair<SymbolId, SpanKey>> generated_sites_;
    bool generated_ = false;
    std::multiset<SymbolId> tested_;
    std::set<std::size_t> stored_;
    std::vector<std::tuple<Span, std::size_t, bool>> reads_;
    SymbolId function_ = no_symbol;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id != no_symbol && id < program_.symbols.size(); }

    // A declaration inside a generic class or function: specialization gives
    // each instance its own symbols, so the template's are not listed.
    bool in_template(SymbolId id) const {
        for (auto scope = id; valid(scope); scope = symbol(scope).owner) {
            const auto& item = symbol(scope);
            if (!item.generics.empty() || item.kind == SymbolKind::TypeParameter) return true;
            if (is_static_scope(item)) return false;
        }
        return false;
    }

    static void print_extent(std::ostream& output, const std::string& file, std::size_t begin, std::size_t end) {
        output << " at ";
        print_quoted(output, file);
        output << ':' << begin << ':' << (end > begin ? end - begin : 0);
    }

    // Whether the revised narrowing rule keeps a read that today's nil
    // analysis proves present: a local or a parameter, or a `last` or
    // `const` field or global; a `let` field or global is never narrowed.
    const char* narrowing(const Atom& atom) const {
        if (!atom.narrowed) return "plain";
        if (!atom.read) return "lost";
        const auto& read = *atom.read;
        if ((read.op == IrOp::Load || read.op == IrOp::Reference) && valid(read.symbol)) {
            const auto kind = symbol(read.symbol).kind;
            if (kind == SymbolKind::Local || kind == SymbolKind::Parameter) return "kept";
            if (kind == SymbolKind::Global && symbol(read.symbol).constant) return "kept";
        }
        if (read.op == IrOp::Field && valid(read.symbol) && symbol(read.symbol).constant) return "kept";
        return "lost";
    }

    void print_read(std::ostream& output, const Atom& atom) const {
        output << " narrowed=" << narrowing(atom);
        if (atom.cast) output << " cast=" << *atom.cast;
        if (atom.read) output << " read=" << ir_op_spelling(atom.read->op);
    }

    // A declaration the compiler made: a name beginning with `$`, a field
    // of a closure's environment or a parameter of its constructor.
    bool synthetic(SymbolId id) const {
        const auto& item = symbol(id);
        if (item.name.starts_with('$')) return true;
        auto owner = item.owner;
        if (item.kind == SymbolKind::Parameter && valid(owner) && symbol(owner).name == "init") owner = symbol(owner).owner;
        else if (item.kind != SymbolKind::Field) return false;
        return valid(owner) && symbol(owner).kind == SymbolKind::Class && symbol(owner).name.starts_with('$');
    }

    // The names of the declarations that hold `id`, outermost first, ending
    // with its own: a key that does not change when lines move.
    // Whether a declaration is reachable from outside its file: it and every
    // declaration that encloses it, up to the file, is exported and not
    // tagged `.Internal` (a parameter through its function). An instance
    // counts as its generic declaration.
    bool visible(SymbolId id) const {
        if (symbol(id).kind == SymbolKind::Parameter) id = symbol(id).owner;
        for (auto scope = id; valid(scope); scope = symbol(scope).owner) {
            const auto& item = symbol(scope);
            if (item.kind == SymbolKind::File) return true;
            auto declared = scope;
            if (const auto found = instances_.find(scope); found != instances_.end() && valid(found->second->generic))
                declared = found->second->generic;
            else if (const auto function = function_instances_.find(scope); function != function_instances_.end())
                declared = function->second->generic;
            if (!symbol(declared).exported || has_tag(symbol(declared), TagId::Internal)) return false;
        }
        return false;
    }

    std::string owner_path(SymbolId id) const {
        std::vector<std::string> names;
        for (auto scope = id; valid(scope); scope = symbol(scope).owner) {
            const auto& item = symbol(scope);
            if (item.kind == SymbolKind::File) break;
            names.push_back(item.name);
        }
        std::string path;
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            if (!path.empty()) path += '.';
            path += *it;
        }
        return path;
    }

    // The specialized instance a declaration belongs to, as its generic
    // declaration and type arguments; empty outside every instance.
    std::string instance_of(SymbolId id) const {
        std::string text;
        for (auto scope = symbol(id).owner; valid(scope); scope = symbol(scope).owner) {
            std::string part;
            if (const auto found = instances_.find(scope); found != instances_.end() && valid(found->second->generic)) {
                part = canonical(symbol(found->second->generic).type);
                const auto bracket = part.find('<');
                if (bracket != std::string::npos) part.resize(bracket);
                IrType arguments{TypeKind::Callable, "", no_symbol, found->second->arguments};
                part += canonical(arguments).substr(std::string("[func]").size());
            } else if (const auto function = function_instances_.find(scope); function != function_instances_.end()) {
                const auto& generic = symbol(function->second->generic);
                part = generic.name + "@" + generic.span.file + "#" + std::to_string(generic.span.offset);
                IrType arguments{TypeKind::Callable, "", no_symbol, function->second->arguments};
                part += canonical(arguments).substr(std::string("[func]").size());
            } else {
                continue;
            }
            text = text.empty() ? part : part + "::" + text;
        }
        return text;
    }

    void add_slots(SymbolId id) {
        const auto& item = symbol(id);
        switch (item.kind) {
        case SymbolKind::Parameter:
        case SymbolKind::Local:
        case SymbolKind::Field:
        case SymbolKind::Global:
        case SymbolKind::Function: break;
        default: return;
        }
        if (in_template(id) || item.external) return;
        if (optional_reference(optional_instances_, item.type)) {
            optionals_.emplace_back(id, "optional");
            return;
        }
        if (reference_type(item.type)) {
            index_.emplace(std::pair{id, false}, slots_.size());
            slots_.push_back(Slot{id, false, State::Present, {}, {}, std::nullopt});
        }
        if (reference_element(item.type)) {
            index_.emplace(std::pair{id, true}, slots_.size());
            slots_.push_back(Slot{id, true, State::Present, {}, {}, std::nullopt});
        }
    }

    std::string canonical(const IrType& type) const { return canonical_type(program_, type, &instances_); }

    // Under the revised foreign interface a segment made from an address is
    // absent for the address 0 (the null pointer), so these producers'
    // results start the flow of a value that can be absent.
    void seed_foreign_producers() {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (!memory_segment_function(id, "of_address") && !memory_segment_function(id, "get_address")) continue;
            if (const auto slot = slot_of(id)) contribute(*slot, fixed(State::Nil, "foreign-null", symbol(id).span), "seed");
        }
    }

    std::optional<std::size_t> slot_of(SymbolId id, bool element = false) const {
        const auto found = index_.find({id, element});
        if (found == index_.end()) return std::nullopt;
        return found->second;
    }

    void contribute(std::size_t destination, const Atom& atom, const std::string& edge) {
        contributions_.push_back({destination, atom, edge});
    }

    // A value written into a declaration: into its own slot, and, for an
    // array or list of references, into its element slot.
    void flow(SymbolId id, const Value& value, const std::string& edge) {
        if (!valid(id)) return;
        if (const auto slot = slot_of(id)) {
            stored_.insert(*slot);
            for (const auto& atom : value.atoms) contribute(*slot, atom, edge);
        }
        if (const auto element = slot_of(id, true)) {
            for (const auto& atom : value.elements) contribute(*element, atom, "element");
            if (value.element_slot && *value.element_slot != *element) {
                // A collection is a reference: both declarations see the same elements.
                contribute(*element, Atom{State::Present, {}, {}, value.element_slot}, "alias");
                contribute(*value.element_slot, Atom{State::Present, {}, {}, element}, "alias");
            }
        }
    }

    void link_overrides() {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind != SymbolKind::Function || !valid(item.overrides)) continue;
            const auto& base = symbol(item.overrides);
            link(slot_of(id), slot_of(item.overrides));
            for (std::size_t i = 0; i < item.parameters.size() && i < base.parameters.size(); ++i)
                link(slot_of(item.parameters[i]), slot_of(base.parameters[i]));
        }
    }

    void link(std::optional<std::size_t> first, std::optional<std::size_t> second) {
        if (!first || !second) return;
        contribute(*first, Atom{State::Present, {}, {}, second}, "override");
        contribute(*second, Atom{State::Present, {}, {}, first}, "override");
    }

    static Atom fixed(State state, std::string reason, const Span& span) {
        return Atom{state, std::move(reason), span, std::nullopt};
    }

    Value read(const IrNode& node, std::optional<std::size_t> slot, SymbolId id) {
        Value value;
        if (!slot) {
            value.atoms.push_back(fixed(State::Present, {}, node.span));
        } else {
            Atom atom{State::Present, {}, node.span, slot};
            atom.narrowed = narrowed_.contains(key_of(node.span));
            atom.read = &node;
            value.atoms.push_back(std::move(atom));
        }
        value.element_slot = slot_of(id, true);
        return value;
    }

    // The source extent of an expression: its span and, in the same file,
    // those of its operands (a field read's span begins at its receiver; a
    // call's may not).
    static std::pair<std::size_t, std::size_t> extent(const IrNode& node) {
        auto begin = node.span.offset, end = node.span.offset + node.span.length;
        for (const auto& operand : node.operands) {
            if (operand.span.file != node.span.file || operand.span.file.empty()) continue;
            const auto [b, e] = extent(operand);
            begin = std::min(begin, b);
            end = std::max(end, e);
        }
        return {begin, end};
    }

    // A use of the value `operand` evaluated to that is not a flow into
    // another slot: listed in the graph for each slot the value can come from.
    void consume(const Value& value, const IrNode& operand, const char* kind, IrOp by = IrOp::Discard) {
        if (!graph_) return;
        for (const auto& atom : value.atoms) {
            if (!atom.slot) continue;
            const auto [begin, end] = extent(operand);
            uses_.push_back({atom, kind ? std::string(kind) : std::string(ir_op_spelling(by)), operand.span.file, begin,
                             end, canonical(operand.type), generated_ || module_spans_.contains(key_of(operand.span))});
        }
    }

    // A read used as a receiver: listed for the count of reads that need an unwrap.
    void receiver(const IrNode& node) {
        if (node.op != IrOp::Load && node.op != IrOp::Field) return;
        if (const auto slot = slot_of(node.symbol)) reads_.emplace_back(node.span, *slot, narrowed_.contains(key_of(node.span)));
    }

    // `equals(other: class)` and its overrides. Under the revised rules an
    // equality operator tests absence first and calls `equals` only with two
    // present values, so no argument flows from an operator into `other`; a
    // written `a.equals(b)` with a `b` that can be absent does not check, so
    // it is listed instead of marking the parameter.
    bool equals_method(SymbolId callee) const {
        if (!valid(callee)) return false;
        const auto& item = symbol(callee);
        return item.kind == SymbolKind::Function && item.name == "equals" && item.parameters.size() == 1 &&
            item.type.kind == TypeKind::Bool && symbol(item.parameters.front()).type.kind == TypeKind::Object &&
            symbol(item.parameters.front()).type.name == "class";
    }

    // A function of Std.DynamicForeign's MemorySegment, by name: the
    // producers of a segment from an address, `null_segment` and `is_null`.
    bool memory_segment_function(SymbolId callee, std::string_view name) const {
        if (!valid(callee) || symbol(callee).name != name) return false;
        for (auto owner = symbol(callee).owner; valid(owner); owner = symbol(owner).owner) {
            if (symbol(owner).kind == SymbolKind::File)
                return symbol(owner).library_path.find("dynamic-foreign/memory-segment") != std::string::npos ||
                       symbol(owner).name.find("dynamic-foreign/memory-segment") != std::string::npos;
        }
        return false;
    }

    void note_foreign(const char* kind, const IrNode& node, const IrNode* receiver_node) {
        if (!graph_) return;
        const auto [begin, end] = extent(node);
        std::size_t receiver_begin = 0, receiver_end = 0;
        if (receiver_node) std::tie(receiver_begin, receiver_end) = extent(*receiver_node);
        foreign_.push_back({kind, node.span.file, begin, end, receiver_begin, receiver_end});
    }

    // The arguments of a call: each flows into its parameter. `receiver`
    // is the number of leading operands that are not arguments (a virtual
    // call's receiver, an allocation's none); a direct call of a method has
    // one operand more than its parameters, its receiver.
    void arguments(const IrNode& node, SymbolId callee, std::size_t first) {
        std::vector<Value> values;
        for (const auto& operand : node.operands) values.push_back(visit(operand));
        if (!valid(callee)) {
            for (std::size_t i = 0; i < values.size(); ++i) consume(values[i], node.operands[i], "unfollowed-argument");
            return;
        }
        const auto& parameters = symbol(callee).parameters;
        auto skip = first;
        if (values.size() == parameters.size() + 1 && skip == 0) skip = 1;
        if (skip == 1 && node.op != IrOp::Allocate && node.op != IrOp::MakeClosure && !values.empty()) {
            if (node.op == IrOp::BaseInitialize) {
                // the receiver is `instance`
            } else if (graph_ && memory_segment_function(callee, "is_null")) {
                // `s.is_null()` is retired for `s == nil`: a comparison with nil.
                for (const auto& atom : values.front().atoms)
                    if (atom.slot) contribute(*atom.slot, fixed(State::Nil, "is-null", node.span), "seed");
                note_foreign("is_null", node, &node.operands.front());
            } else {
                consume(values.front(), node.operands.front(), "receiver");
            }
        }
        if (equals_method(callee) && values.size() >= 2) {
            // `a === b` lowers to the call `a.equals(b)` at the operator's span,
            // which ends where `b` ends; a written call ends at its `)`.
            const auto& argument = node.operands.back();
            const bool operator_call = argument.span.file == node.span.file &&
                argument.span.offset + argument.span.length == node.span.offset + node.span.length;
            equals_calls_.push_back({node.span, generated_ ? "generated" : operator_call ? "operator" : "written",
                                     values.back()});
            return;
        }
        const bool host = symbol(callee).external || symbol(callee).host_binding;
        for (std::size_t i = skip, p = 0; i < values.size(); ++i, ++p) {
            if (p < parameters.size() && (slot_of(parameters[p]) || slot_of(parameters[p], true) ||
                                           !reference_type(symbol(parameters[p]).type))) {
                flow(parameters[p], values[i], "argument");
            } else {
                consume(values[i], node.operands[i], host ? "host-argument" : "unslotted-argument");
            }
        }
    }

    Value result_of(const IrNode& node, SymbolId callee) {
        Value value;
        if (!reference_type(node.type)) {
            value.atoms.push_back(fixed(State::Present, {}, node.span));
            // An array or list result shares its elements with the callee's.
            if (valid(callee)) value.element_slot = slot_of(callee, true);
            return value;
        }
        if (graph_ && memory_segment_function(callee, "null_segment")) {
            // Retired for `nil`, which is the null pointer.
            note_foreign("null_segment", node, nullptr);
            value.atoms.push_back(fixed(State::Nil, "null-segment", node.span));
            return value;
        }
        if (valid(callee) && (symbol(callee).external || symbol(callee).host_binding)) {
            value.atoms.push_back(fixed(State::Unknown, "host-result", node.span));
            return value;
        }
        if (const auto slot = valid(callee) ? slot_of(callee) : std::nullopt) {
            Atom atom{State::Present, {}, node.span, slot};
            atom.read = &node;
            value.atoms.push_back(std::move(atom));
        } else {
            value.atoms.push_back(fixed(State::Unknown, "unfollowed-result", node.span));
        }
        if (valid(callee)) value.element_slot = slot_of(callee, true);
        return value;
    }

    // The declaration a branch's condition tests with `is` (`class_is` of a
    // load or a field read), whose then-arm then holds a value that is not nil.
    static std::optional<SymbolId> tested_symbol(const IrNode& node) {
        if (node.operands.empty() || node.operands.front().op != IrOp::ClassIs || node.operands.front().operands.empty())
            return std::nullopt;
        const auto& value = node.operands.front().operands.front();
        if (value.op != IrOp::Load && value.op != IrOp::Field) return std::nullopt;
        return value.symbol;
    }

    void compared_with_nil(const IrNode& node) {
        if (generated_ || node.op != IrOp::Binary || (node.text != "==" && node.text != "!=") || node.operands.size() != 2)
            return;
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& other = node.operands[1 - i];
            if (node.operands[i].op != IrOp::Nil) continue;
            if (other.op != IrOp::Load && other.op != IrOp::Field) continue;
            if (const auto slot = slot_of(other.symbol)) contribute(*slot, fixed(State::Nil, "compared-with-nil", node.span), "seed");
        }
    }

    Value last_of(const std::vector<IrNode>& nodes) {
        Value value;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto item = visit(nodes[i]);
            if (i + 1 == nodes.size()) value = std::move(item);
        }
        return value;
    }

    static void join(Value& into, const Value& other) {
        into.atoms.insert(into.atoms.end(), other.atoms.begin(), other.atoms.end());
        into.elements.insert(into.elements.end(), other.elements.begin(), other.elements.end());
        if (!into.element_slot) into.element_slot = other.element_slot;
    }

    Value present(const IrNode& node) {
        Value value;
        value.atoms.push_back(fixed(State::Present, {}, node.span));
        return value;
    }

    Value opaque(const IrNode& node, const char* reason) {
        Value value;
        value.atoms.push_back(fixed(reference_type(node.type) ? State::Unknown : State::Present, reason, node.span));
        return value;
    }

    // The store of `value` into a place: a declaration, or an element of a
    // collection held by one.
    void store(const IrNode& destination, const Value& value) {
        switch (destination.op) {
        case IrOp::Load:
        case IrOp::Reference: flow(destination.symbol, value, "assignment"); return;
        case IrOp::Field:
            for (std::size_t i = 0; i < destination.operands.size(); ++i) {
                const auto place = visit(destination.operands[i]);
                if (i == 0) consume(place, destination.operands[i], "receiver");
            }
            flow(destination.symbol, value, "assignment");
            return;
        case IrOp::Index: {
            if (destination.operands.empty()) return;
            const auto collection = visit(destination.operands.front());
            for (std::size_t i = 1; i < destination.operands.size(); ++i) visit(destination.operands[i]);
            if (collection.element_slot)
                for (const auto& atom : value.atoms) contribute(*collection.element_slot, atom, "element");
            return;
        }
        default: visit(destination); return;
        }
    }

    Value visit(const IrNode& node) {
        switch (node.op) {
        case IrOp::Nil: {
            // Reflection's generated bodies carry the span of the module they
            // are generated for; their `nil` is not one the program wrote.
            if (module_spans_.contains(key_of(node.span))) return present(node);
            Value value;
            value.atoms.push_back(fixed(State::Nil, "nil", node.span));
            return value;
        }
        case IrOp::Load:
        case IrOp::Reference: return read(node, slot_of(node.symbol), node.symbol);
        case IrOp::Field: {
            if (!node.operands.empty()) {
                const auto object = visit(node.operands.front());
                receiver(node.operands.front());
                consume(object, node.operands.front(), "receiver");
            }
            return read(node, slot_of(node.symbol), node.symbol);
        }
        case IrOp::Index: {
            if (node.operands.empty()) return present(node);
            const auto collection = visit(node.operands.front());
            for (std::size_t i = 1; i < node.operands.size(); ++i) visit(node.operands[i]);
            if (!reference_type(node.type)) return present(node);
            Value value;
            if (collection.element_slot) {
                Atom atom{State::Present, {}, node.span, collection.element_slot};
                atom.read = &node;
                value.atoms.push_back(std::move(atom));
            } else {
                value.atoms.push_back(fixed(State::Unknown, "unfollowed-element", node.span));
            }
            return value;
        }
        case IrOp::Collection:
        case IrOp::RepeatCollection: {
            Value value = present(node);
            for (const auto& operand : node.operands) {
                auto item = visit(operand);
                if (node.op == IrOp::Collection || &operand == &node.operands.front())
                    value.elements.insert(value.elements.end(), item.atoms.begin(), item.atoms.end());
            }
            if (node.op == IrOp::RepeatCollection) value.elements.resize(std::min<std::size_t>(value.elements.size(), 1));
            return value;
        }
        case IrOp::Initialize: {
            auto value = node.operands.empty() ? Value{} : visit(node.operands.front());
            {
                // The value a static of class type starts with when it has no
                // initializer: a `nil` at the declaration itself.
                const auto& declared = symbol(node.symbol).span;
                if (!node.operands.empty() && node.operands.front().op == IrOp::Nil &&
                    node.operands.front().span.line == declared.line &&
                    node.operands.front().span.column == declared.column && node.operands.front().span.file == declared.file)
                    value.atoms = {fixed(State::Nil, "default-nil", declared)};
                flow(node.symbol, value, "initializer");
            }
            return present(node);
        }
        case IrOp::Store: {
            if (node.operands.size() < 2) return present(node);
            // The value is evaluated first, then the place.
            const auto value = visit(node.operands[1]);
            store(node.operands[0], value);
            return present(node);
        }
        case IrOp::Append: {
            if (node.operands.size() < 2) return last_of(node.operands);
            const auto collection = visit(node.operands[0]);
            const auto value = visit(node.operands[1]);
            if (collection.element_slot) {
                for (const auto& atom : value.atoms) contribute(*collection.element_slot, atom, "element");
            }
            return present(node);
        }
        case IrOp::Return: {
            if (node.operands.empty()) return present(node);
            const auto value = visit(node.operands.front());
            if (valid(function_) && symbol(function_).kind == SymbolKind::Function) flow(function_, value, "return");
            return present(node);
        }
        case IrOp::Call:
        case IrOp::ConformanceCall:
            arguments(node, node.symbol, 0);
            return result_of(node, node.symbol);
        case IrOp::VirtualCall:
            if (!node.operands.empty()) receiver(node.operands.front());
            arguments(node, node.symbol, 1);
            return result_of(node, node.symbol);
        case IrOp::Allocate:
            arguments(node, node.symbol, 0);
            return present(node);
        case IrOp::BaseInitialize:
            arguments(node, node.symbol, 1);
            return present(node);
        case IrOp::ExternalCall:
            for (const auto& operand : node.operands) consume(visit(operand), operand, "host-argument");
            return opaque(node, "host-result");
        case IrOp::CallClosure:
            for (std::size_t i = 0; i < node.operands.size(); ++i)
                consume(visit(node.operands[i]), node.operands[i], i == 0 ? "closure" : "closure-argument");
            return opaque(node, "function-value-result");
        case IrOp::AnyUnpack:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "any");
        case IrOp::EnumProject:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "enum-payload");
        case IrOp::Project:
            for (const auto& operand : node.operands) visit(operand);
            return opaque(node, "tuple-element");
        case IrOp::ClassCast:
            // A pattern's binding: the cast of a value that the enclosing
            // branch tested with `is`, which is false for nil.
            if (!node.operands.empty() && (node.operands.front().op == IrOp::Load || node.operands.front().op == IrOp::Field) &&
                tested_.contains(node.operands.front().symbol)) {
                visit(node.operands.front());
                return present(node);
            }
            if (!node.operands.empty()) {
                // The value passes through the cast, which is numbered so that
                // the migrator can find what consumes it.
                auto value = visit(node.operands.front());
                for (std::size_t i = 1; i < node.operands.size(); ++i) visit(node.operands[i]);
                if (graph_) {
                    const auto [begin, end] = extent(node);
                    const auto number = casts_.size();
                    casts_.push_back({node.span.file, begin, end, canonical(node.type),
                                      generated_ || module_spans_.contains(key_of(node.span))});
                    for (auto& atom : value.atoms)
                        if (atom.slot && !atom.cast) atom.cast = number;
                }
                return value;
            }
            [[fallthrough]];
        case IrOp::Convert:
        case IrOp::HookRead:
        case IrOp::HookAdmit:
            if (node.operands.empty()) return present(node);
            {
                auto value = visit(node.operands.front());
                for (std::size_t i = 1; i < node.operands.size(); ++i) visit(node.operands[i]);
                return value;
            }
        case IrOp::Binary:
            compared_with_nil(node);
            for (const auto& operand : node.operands) visit(operand);
            return present(node);
        case IrOp::ScopedValue:
            for (const auto& operand : node.operands) visit(operand);
            return last_of(node.body);
        case IrOp::SelectValue: {
            for (const auto& operand : node.operands) visit(operand);
            const auto tested = tested_symbol(node);
            if (tested) tested_.insert(*tested);
            auto value = last_of(node.body);
            if (tested) tested_.erase(tested_.find(*tested));
            join(value, last_of(node.alternative));
            return value;
        }
        case IrOp::Branch: {
            for (const auto& operand : node.operands) visit(operand);
            const auto tested = tested_symbol(node);
            if (tested) tested_.insert(*tested);
            for (const auto& item : node.body) visit(item);
            if (tested) tested_.erase(tested_.find(*tested));
            for (const auto& item : node.alternative) visit(item);
            return present(node);
        }
        case IrOp::EnumConstruct: {
            // `Some(e)` of an optional, whose payload is listed apart: an
            // absent `e` there is today's `Some(nil)`.
            const bool optional = node.type.kind == TypeKind::Enum &&
                (node.type.name == "Optional" || node.type.name.starts_with("Optional<"));
            for (const auto& operand : node.operands)
                consume(visit(operand), operand, optional ? "some" : "enum-payload");
            return opaque(node, "unfollowed-expression");
        }
        case IrOp::MakeClosure:
            // The captured values are the arguments of the closure's
            // constructor, which stores them in its fields.
            arguments(node, node.symbol, 0);
            return present(node);
        case IrOp::Receiver:
        case IrOp::String:
        case IrOp::Integer:
        case IrOp::Float:
        case IrOp::Boolean:
            for (const auto& operand : node.operands) visit(operand);
            return present(node);
        default:
            for (const auto& operand : node.operands) consume(visit(operand), operand, nullptr, node.op);
            for (const auto& item : node.body) visit(item);
            for (const auto& item : node.alternative) visit(item);
            return opaque(node, "unfollowed-expression");
        }
    }

    // A field that nothing stores and that has no initializer starts without
    // a value; under the migration it is a field that may stay absent.
    //
    // For the migrator's graph, a get-only property whose storage no body
    // names is left out: every read calls its getter, so the storage is never
    // read and the getter's result says whether the property holds a value.
    void seed_unstored_fields() {
        std::set<SymbolId> named;
        if (graph_)
            for (const auto& body : program_.bodies)
                for (const auto& node : body.instructions) fields_named(node, named);
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto& slot = slots_[i];
            if (slot.element || stored_.contains(i)) continue;
            const auto& item = symbol(slot.symbol);
            if (item.kind != SymbolKind::Field) continue;
            if (graph_ && find_attribute(item, AttributeId::AccessorGet) &&
                !find_attribute(item, AttributeId::AccessorSet) && !named.contains(slot.symbol))
                continue;
            contribute(i, fixed(State::Nil, "never-stored", item.span), "seed");
        }
    }

    static void fields_named(const IrNode& node, std::set<SymbolId>& named) {
        if (node.op == IrOp::Field) named.insert(node.symbol);
        for (const auto& operand : node.operands) fields_named(operand, named);
        for (const auto& item : node.body) fields_named(item, named);
        for (const auto& item : node.alternative) fields_named(item, named);
    }

    void solve() {
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& contribution : contributions_) {
                auto& destination = slots_[contribution.destination];
                const auto& atom = contribution.atom;
                const auto state = atom.slot && !atom.narrowed ? slots_[*atom.slot].state : atom.state;
                if (state <= destination.state) continue;
                destination.state = state;
                destination.at = atom.span;
                if (atom.slot) {
                    destination.reason = contribution.edge;
                    destination.from = atom.slot;
                } else {
                    destination.reason = atom.reason;
                    destination.from.reset();
                }
                changed = true;
            }
        }
    }

    // Constructors against the definite-initialization rules: the fields a
    // path through `init` leaves unassigned, and the uses of `instance`
    // before every such field is assigned (partial) or, in a class that can
    // be subclassed, a call that dispatches on it or passes it on.
    struct Walk {
        std::set<SymbolId> assigned;
        bool ended = false;
    };

    void print_constructors(std::ostream& output) const {
        output << "constructor_table {\n";
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& type = symbol(id);
            if (type.kind != SymbolKind::Class || in_template(id) || type.name.starts_with('$')) continue;
            std::vector<SymbolId> required;
            std::set<SymbolId> initialized;
            for (const auto& body : program_.bodies) {
                if (body.owner != id) continue;
                for (const auto& node : body.instructions)
                    if (node.op == IrOp::Initialize) initialized.insert(node.symbol);
            }
            // The fields the class's own bodies name as storage (`x` or
            // `instance.x`), and those its methods other than `init` assign.
            std::set<SymbolId> named;
            helper_stored_.clear();
            for (const auto& body : program_.bodies) {
                if (body.owner != id && (!valid(body.owner) || symbol(body.owner).owner != id)) continue;
                const bool helper = body.owner != id && symbol(body.owner).name != "init";
                for (const auto& node : body.instructions) storage_uses(node, named, helper);
            }
            std::vector<SymbolId> constructors;
            for (SymbolId member = 0; member < program_.symbols.size(); ++member) {
                const auto& item = symbol(member);
                if (item.owner != id) continue;
                // A field of optional type starts absent under the revised rules,
                // so a constructor need not assign it.
                const bool optional = item.type.kind == TypeKind::Enum &&
                    (item.type.name == "Optional" || item.type.name.starts_with("Optional<"));
                // A get-only accessor field whose storage the class never names
                // has nothing to initialize.
                const bool storage_unused = item.kind == SymbolKind::Field &&
                    find_attribute(item, AttributeId::AccessorGet) && !find_attribute(item, AttributeId::AccessorSet) &&
                    !named.contains(member);
                if (item.kind == SymbolKind::Field && !initialized.contains(member) && !optional && !storage_unused)
                    required.push_back(member);
                if (item.kind == SymbolKind::Function && item.name == "init") constructors.push_back(member);
            }
            const bool open = !has_tag(type, TagId::Final);
            if (constructors.empty() && !required.empty()) {
                output << "  class %" << id << ' ';
                print_quoted(output, type.name);
                output << (open ? " open" : " final") << " no-init";
                for (const auto field : required) print_unassigned(output, field);
                print_at(output, type.span);
                output << '\n';
            }
            for (const auto constructor : constructors) {
                const IrBody* body = nullptr;
                for (const auto& item : program_.bodies)
                    if (item.owner == constructor) body = &item;
                if (!body) continue;
                std::vector<std::set<SymbolId>> completions;
                Walk walk;
                std::vector<std::string> uses;
                walk_statements(body->instructions, walk, completions, required, open, uses, output, constructor);
                if (!walk.ended) completions.push_back(walk.assigned);
                std::set<SymbolId> unassigned;
                for (const auto& done : completions)
                    for (const auto field : required)
                        if (!done.contains(field)) unassigned.insert(field);
                output << "  init %" << constructor << " of %" << id << ' ';
                print_quoted(output, type.name);
                output << (open ? " open" : " final");
                for (const auto field : unassigned) print_unassigned(output, field);
                print_at(output, symbol(constructor).span);
                output << '\n';
                for (const auto& use : uses) output << use;
            }
        }
        output << "}\n";
    }

    void print_unassigned(std::ostream& output, SymbolId field) const {
        output << " unassigned=%" << field << ':';
        print_quoted(output, symbol(field).name);
        output << (reference_type(symbol(field).type) ? ":reference" : ":value");
        if (helper_stored_.contains(field)) output << ":helper";
    }

    // Collects the fields named as storage through the receiver, and, in a
    // helper's body, those it assigns.
    void storage_uses(const IrNode& node, std::set<SymbolId>& named, bool helper) const {
        if (node.op == IrOp::Field && !node.operands.empty() && is_receiver(node.operands.front())) named.insert(node.symbol);
        if (helper && node.op == IrOp::Store && node.operands.size() == 2 && node.operands[0].op == IrOp::Field &&
            !node.operands[0].operands.empty() && is_receiver(node.operands[0].operands.front()))
            helper_stored_.insert(node.operands[0].symbol);
        for (const auto& operand : node.operands) storage_uses(operand, named, helper);
        for (const auto& item : node.body) storage_uses(item, named, helper);
        for (const auto& item : node.alternative) storage_uses(item, named, helper);
    }

    static bool contains_receiver(const IrNode& node) {
        if (is_receiver(node)) return true;
        for (const auto& operand : node.operands)
            if (contains_receiver(operand)) return true;
        for (const auto& item : node.body)
            if (contains_receiver(item)) return true;
        for (const auto& item : node.alternative)
            if (contains_receiver(item)) return true;
        return false;
    }

    static bool is_receiver(const IrNode& node) { return node.op == IrOp::Receiver; }

    void note_use(std::vector<std::string>& uses, const char* rule, const char* what, SymbolId constructor,
                  const Span& span) const {
        std::string line = "  init %" + std::to_string(constructor) + ' ' + rule + ' ' + what;
        if (!span.file.empty()) {
            line += " at \"";
            for (const char c : span.file) {
                if (c == '"' || c == '\\') line += '\\';
                line += c;
            }
            line += "\":" + std::to_string(span.line) + ':' + std::to_string(span.column);
        }
        uses.push_back(line + '\n');
    }

    // The uses of `instance` in an expression, classified against the
    // fields assigned so far.
    void scan_uses(const IrNode& node, const Walk& walk, const std::vector<SymbolId>& required, bool open,
                   std::vector<std::string>& uses, SymbolId constructor) const {
        bool partial = false;
        for (const auto field : required)
            if (!walk.assigned.contains(field)) partial = true;
        const char* rule = partial ? "r2" : "r3";
        const auto escape = [&](const char* what) {
            if (partial || open) note_use(uses, rule, what, constructor, node.span);
        };
        switch (node.op) {
        case IrOp::VirtualCall:
            if (!node.operands.empty() && is_receiver(node.operands.front())) {
                if (partial || open) note_use(uses, rule, "dispatch-on-instance", constructor, node.span);
            }
            for (std::size_t i = 1; i < node.operands.size(); ++i)
                if (is_receiver(node.operands[i])) escape("instance-passed");
            break;
        case IrOp::Call: {
            const auto& parameters = valid(node.symbol) ? symbol(node.symbol).parameters : std::vector<SymbolId>{};
            const bool method = node.operands.size() == parameters.size() + 1;
            for (std::size_t i = 0; i < node.operands.size(); ++i) {
                if (!is_receiver(node.operands[i])) continue;
                if (i == 0 && method) {
                    if (partial) note_use(uses, "r2", "method-on-instance", constructor, node.span);
                } else {
                    escape("instance-passed");
                }
            }
            break;
        }
        case IrOp::BaseInitialize:
            // In the arguments of `super.init(...)` the instance is not yet
            // usable at all: no field of the class or its bases is set.
            for (std::size_t i = 1; i < node.operands.size(); ++i) {
                if (contains_receiver(node.operands[i])) {
                    note_use(uses, "r2", "in-base-initializer", constructor, node.span);
                    break;
                }
            }
            break;
        case IrOp::CallClosure:
        case IrOp::Allocate:
        case IrOp::Spawn:
        case IrOp::Append:
        case IrOp::Collection:
            for (const auto& operand : node.operands)
                if (is_receiver(operand)) escape("instance-passed");
            break;
        case IrOp::MakeClosure:
            for (const auto& operand : node.operands)
                if (is_receiver(operand)) escape("instance-captured");
            break;
        case IrOp::Store:
            if (node.operands.size() == 2 && is_receiver(node.operands[1])) escape("instance-stored");
            break;
        case IrOp::Return:
            if (!node.operands.empty() && is_receiver(node.operands.front())) escape("instance-returned");
            break;
        default: break;
        }
        for (const auto& operand : node.operands) scan_uses(operand, walk, required, open, uses, constructor);
        if (node.op == IrOp::Branch || node.op == IrOp::Block) return;
        for (const auto& item : node.body) scan_uses(item, walk, required, open, uses, constructor);
        for (const auto& item : node.alternative) scan_uses(item, walk, required, open, uses, constructor);
    }

    void walk_statements(const std::vector<IrNode>& nodes, Walk& walk, std::vector<std::set<SymbolId>>& completions,
                         const std::vector<SymbolId>& required, bool open, std::vector<std::string>& uses,
                         std::ostream& output, SymbolId constructor) const {
        for (const auto& node : nodes) {
            if (walk.ended) return;
            scan_uses(node, walk, required, open, uses, constructor);
            switch (node.op) {
            case IrOp::Store:
                if (node.operands.size() == 2 && node.operands[0].op == IrOp::Field &&
                    !node.operands[0].operands.empty() && is_receiver(node.operands[0].operands.front()))
                    walk.assigned.insert(node.operands[0].symbol);
                break;
            case IrOp::Return:
                completions.push_back(walk.assigned);
                walk.ended = true;
                break;
            case IrOp::Fail:
            case IrOp::TrapMessage:
                walk.ended = true;
                break;
            case IrOp::Branch: {
                Walk then = walk, otherwise = walk;
                walk_statements(node.body, then, completions, required, open, uses, output, constructor);
                walk_statements(node.alternative, otherwise, completions, required, open, uses, output, constructor);
                if (then.ended && otherwise.ended) {
                    walk.ended = true;
                } else if (then.ended) {
                    walk.assigned = otherwise.assigned;
                } else if (otherwise.ended) {
                    walk.assigned = then.assigned;
                } else {
                    std::set<SymbolId> both;
                    for (const auto field : then.assigned)
                        if (otherwise.assigned.contains(field)) both.insert(field);
                    walk.assigned = std::move(both);
                }
                break;
            }
            case IrOp::Block: {
                walk_statements(node.body, walk, completions, required, open, uses, output, constructor);
                break;
            }
            default: break;
            }
        }
    }
};

} // namespace

void print_nil_table(std::ostream& output, const IrProgram& program) {
    Table(program).print(output);
}

namespace {
std::atomic<bool> written_types_wanted{false};
}

void record_written_types(bool wanted) { written_types_wanted.store(wanted, std::memory_order_relaxed); }

bool written_types_recorded() { return written_types_wanted.load(std::memory_order_relaxed); }

void print_nil_graph(std::ostream& output, const IrProgram& program) {
    Table(program, true).print_graph(output);
}

std::string canonical_type(const IrProgram& program, const IrType& type,
                           const std::map<SymbolId, const IrInstance*>* instances) {
    const auto nominal = [&](SymbolId id) {
        const auto& item = program.symbols[id];
        if (item.span.file.empty() || item.span.file.front() == '<') return item.name;
        return item.name + "@" + item.span.file + "#" + std::to_string(item.span.offset);
    };
    const auto with_arguments = [&](std::string text, const std::vector<IrType>& arguments) {
        if (arguments.empty()) return text;
        text += '<';
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i) text += ',';
            text += canonical_type(program, arguments[i], instances);
        }
        return text + '>';
    };
    const bool known = type.symbol != no_symbol && type.symbol < program.symbols.size();
    switch (type.kind) {
    case TypeKind::Array: return with_arguments("[array]", type.arguments);
    case TypeKind::List: return with_arguments("[list]", type.arguments);
    case TypeKind::Tuple: return with_arguments("[tuple]", type.arguments);
    case TypeKind::Callable: return with_arguments("[func]", type.arguments);
    case TypeKind::TypeParameter: return "$" + (known ? nominal(type.symbol) : type.name);
    case TypeKind::Object:
    case TypeKind::Enum:
        if (!known) return with_arguments(type.name, type.arguments);
        if (instances) {
            if (const auto found = instances->find(type.symbol);
                found != instances->end() && found->second->generic != no_symbol)
                return with_arguments(nominal(found->second->generic), found->second->arguments);
        }
        return with_arguments(nominal(type.symbol), type.arguments);
    default: return with_arguments(type.name, type.arguments);
    }
}

} // namespace neura
