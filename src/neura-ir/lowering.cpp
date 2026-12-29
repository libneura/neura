#include "aggregate.hpp"
#include "util/build_progress.hpp"
#include "reference/evaluator.hpp"
#include "reflect.hpp"
#include "nvr/format.hpp"
#include "specialize.hpp"
#include "util/language_limits.hpp"
#include "any.hpp"
#include "attributes.hpp"
#include "dispatch.hpp"
#include "conformance.hpp"
#include "control_flow.hpp"
#include "definite_assignment.hpp"
#include "derive_json.hpp"
#include "float.hpp"
#include "host_binding.hpp"
#include "initialization_order.hpp"
#include "inline_limit.hpp"
#include "kernel_signature.hpp"
#include "scheduler_ops.hpp"
#include "integer.hpp"
#include "route_patterns.hpp"
#include "ir-optimization/integer_folding.hpp"
#include "ir.hpp"
#include "library_modules.hpp"
#include "lifetime.hpp"
#include "law_program.hpp"
#include "linker.hpp"
#include "monitors.hpp"
#include "pointer_safety.hpp"
#include "frozen.hpp"
#include "presence.hpp"
#include "conversion.hpp"
#include "nominal.hpp"
#include "module_intrinsics.hpp"
#include "purity.hpp"
#include "storage.hpp"
#include "reference_initialization.hpp"
#include "reference_storage.hpp"
#include "init_safety.hpp"
#include "scoped_resources.hpp"
#include "escape_walk.hpp"
#include "sql_island.hpp"
#include "event_guard.hpp"
#include "comparison.hpp"
#include "equality_sites.hpp"
#include "static_initialization.hpp"
#include "tags.hpp"
#include "visibility.hpp"
#include "value_layout.hpp"
#include "value_record.hpp"
#include "parser/html_template.hpp"
#include "parser/syntax.hpp"
#include "lexer/builtin_types.hpp"
#include "lexer/lexer.hpp"
#include "tooling/json.hpp"
#include "module_contract.hpp"
#include "util/sha256.hpp"
#include "util/source_map.hpp"
#include "util/work_counts.hpp"
#include "util/suggest.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <unordered_set>
#include <functional>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <variant>

namespace neura {
namespace {

// Called with each expression that lowering lowers; set only by tests
// (set_lowering_probe_for_testing), to report retired forms without a
// language rule. In every product run it is null, and the cost of the hook
// is the test at the start of Lowering::expression: one load of this plain
// pointer and one branch, with no virtual call and no allocation. It is in
// lowering only; nothing in the optimizer, the converter, the JIT or the
// runtime reads it.
void (*lowering_probe)(const Expr& expr) = nullptr;
// Whether lowering reached its end, where it throws the retired forms and
// the denied warnings that it reported on the way, rather than stopping at
// an error: a '&' is reported as bound by value (E0293) only then.
thread_local bool lowering_reached_end = false;

// The statement or declaration that lowering is in, by a number that no
// other one of the thread has, and the ones that an error left: a typed
// note (E0292, E0287, E0288, E0286) carries the number of the one
// it was made in, and lower() reports the construct of a note made in one
// that an error left without a fix, since the types that its fix depends
// on may not be final there.
// A statement that holds another, such as a block or a lambda's body, is
// left too when the inner one fails; a statement that lowered before the
// error is not. lower() keeps a set of its own.
thread_local std::size_t lowering_scope = 0;
thread_local std::size_t lowering_scopes = 0;
thread_local std::unordered_set<std::size_t> abandoned_scopes;

// One statement or declaration that lowering is in (lowering_scope).
class LoweringScope {
public:
    LoweringScope() : outer_(lowering_scope), exceptions_(std::uncaught_exceptions()) {
        lowering_scope = ++lowering_scopes;
    }
    ~LoweringScope() {
        const auto scope = std::exchange(lowering_scope, outer_);
        if (std::uncaught_exceptions() <= exceptions_) return;
        try {
            abandoned_scopes.insert(scope);
        } catch (...) {
            // Out of memory while unwinding: the scope's notes keep their
            // fixes, which lower() reports with the error that stopped it.
        }
    }
    LoweringScope(const LoweringScope&) = delete;
    LoweringScope& operator=(const LoweringScope&) = delete;

private:
    std::size_t outer_;
    int exceptions_;
};

// A typed note made in the current statement or declaration (LoweringScope).
void report_typing(DiagnosticSink& sink, Diagnostic typing) {
    typing.arg("scope", std::to_string(lowering_scope));
    typing.edit().severity = Severity::Note;
    sink.report(std::move(typing));
}

// Whether `note` was made in a statement or declaration that an error left.
constexpr std::string_view abandoned_reason =
    "the statement that holds it has another error, so the types that its fix depends on are not final";
bool abandoned(const Diagnostic& note) {
    const auto* scope = note.argument("scope");
    return scope && abandoned_scopes.contains(std::stoul(*scope));
}

// Retired forms in source order: lowering visits some bodies late (generic
// instances), so the order it reported them in is not the reader's.
void sort_by_source(std::vector<Diagnostic>& diagnostics) {
    std::ranges::stable_sort(diagnostics, [](const Diagnostic& a, const Diagnostic& b) {
        return std::tie(a.span.file, a.span.offset) < std::tie(b.span.file, b.span.offset);
    });
}

using Names = std::map<std::string, SymbolId, std::less<>>;
using Substitution = std::map<SymbolId, IrType>;
using ExprKind = Expr::Kind;
using StmtKind = Statement::Kind;
using DeclKind = Declaration::Kind;

const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
const IrType string_type{TypeKind::String, "string", no_symbol, {}};
const IrType int32_type{TypeKind::Integer, "int32", no_symbol, {}};
const IrType int64_type{TypeKind::Integer, "int64", no_symbol, {}};
const IrType uint8_type{TypeKind::Integer, "uint8", no_symbol, {}};
const IrType uint64_type{TypeKind::Integer, "uint64", no_symbol, {}};
const IrType uint32_type{TypeKind::Integer, "uint32", no_symbol, {}};
const IrType float64_type{TypeKind::Float, "float64", no_symbol, {}};
const IrType char_type{TypeKind::Char, "char", no_symbol, {}};

// The built-in type that a built-in type name other than `List` names. The
// names come from lexer/builtin_types.hpp, the one list of them, so that a
// type this function knows is also a name no declaration takes (E0589).
std::optional<IrType> primitive(std::string_view name) {
    if (!builtin_type_name(name) || name == "List") return {};
    if (name == "void") return void_type;
    if (name == "bool") return bool_type;
    if (name == "string") return string_type;
    // docs/design/Matching030.md: `any` is a type name wherever a type is read.
    if (name == "any") return any_type;
    if (name == "char") return char_type;
    // `int` and `byte` are aliases of int32 and uint8 (Types.md). Lowering
    // spells every integer type by its sized name, so the aliases are
    // interchangeable with it everywhere.
    if (name == "int") return int32_type;
    if (name == "byte") return IrType{TypeKind::Integer, "uint8", no_symbol, {}};
    if (name == "float") return IrType{TypeKind::Float, "float32", no_symbol, {}};
    if (std::ranges::find(builtin_integer_types, name) != builtin_integer_types.end())
        return IrType{TypeKind::Integer, std::string(name), no_symbol, {}};
    if (std::ranges::find(builtin_float_types, name) != builtin_float_types.end())
        return IrType{TypeKind::Float, std::string(name), no_symbol, {}};
    return {};
}

bool collection(const IrType& type) {
    return type.kind == TypeKind::Array || type.kind == TypeKind::List;
}

std::optional<IrOp> intrinsic_value_member(std::string_view name) {
    if (name == "equals") return IrOp::ValueEquals;
    if (name == "hash_code") return IrOp::ValueHash;
    if (name == "to_string") return IrOp::ValueText;
    return std::nullopt;
}

IrType collection_type(TypeKind kind, const IrType& element) {
    return {kind, {}, no_symbol, {element}};
}

// A type as a message names it. A tuple is written as in source (Types.md,
// Tuples): `(A, B)`, or `(A,)` for one element.
std::string describe(const IrType& type) {
    if (type.kind == TypeKind::TypeParameter) return type.name;
    if (collection(type))
        return type.kind == TypeKind::Array ? describe(type.arguments.front()) + "[" + type.name + "]"
                                            : "List<" + describe(type.arguments.front()) + ">";
    if (type.kind == TypeKind::Tuple && !type.arguments.empty()) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) text += (i ? ", " : "") + describe(type.arguments[i]);
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    if (type.arguments.empty()) return type.name;
    if (type.kind == TypeKind::Record && anonymous_record_name(type.name)) {
        std::vector<std::string> arguments;
        for (const auto& argument : type.arguments) arguments.push_back(describe(argument));
        return anonymous_record_text(type.name, arguments);
    }
    // The library optional is written `T?`. A message has no program to tell it
    // from another enum named Optional, so it goes by name and shape.
    if (type.kind == TypeKind::Enum && type.name == "Optional" && type.arguments.size() == 1)
        return describe(type.arguments.front()) + "?";
    std::string name = type.name + "<";
    for (const auto& arg : type.arguments) {
        if (name.back() != '<') name += ", ";
        name += describe(arg);
    }
    return name + ">";
}

IrNode node(IrOp op, const Span& span, IrType type = void_type) {
    return {op, std::move(type), span, no_symbol, {}, {}, {}, {}, {}};
}

IrNode discard_before(IrNode qualifier, IrNode result) {
    auto region = node(IrOp::ScopedValue, result.span, result.type);
    auto discard = node(IrOp::Discard, qualifier.span);
    discard.operands.push_back(std::move(qualifier));
    region.body.push_back(std::move(discard));
    region.body.push_back(std::move(result));
    return region;
}

std::vector<std::string> components(std::string_view name) {
    std::vector<std::string> parts;
    for (;;) {
        auto dot = name.find('.');
        parts.emplace_back(name.substr(0, dot));
        if (dot == std::string_view::npos) break;
        name.remove_prefix(dot + 1);
    }
    return parts;
}

std::vector<ReferenceFieldInitialization> reference_fields(const Declaration& declaration) {
    std::vector<ReferenceFieldInitialization> result;
    for (const auto& member : declaration.members) {
        if (member.kind == DeclKind::Binding && !member.static_member && member.type && member.type->reference)
            result.push_back({member.name, member.initializer.has_value()});
    }
    return result;
}

struct ClosureEnvironment;

// Bool remains an inference hint for truth-test operands.
enum class ValueUse { Ordinary, TruthOperand };

struct Context {
    SymbolId owner;
    SymbolId function = no_symbol;
    SymbolId receiver = no_symbol;
    unsigned loops = 0;
    std::vector<Names> scopes;
    ClosureEnvironment* closure = nullptr;
    // Enclosing `scope` statements of this function body (Concurrency.md 4.1).
    unsigned task_scopes = 0;
    // The index in `scopes` of the innermost task scope's block. A local
    // found at or above it was declared inside that scope. Without a task
    // scope every local of the function body qualifies; parameters never do.
    std::size_t task_scope_base = 0;
    // Inside a startup block (Modules.md, Startup blocks).
    bool startup_block = false;
    // A field or global initializer resolves names in its enclosing scope,
    // but owns the closures it creates.
    SymbolId initializer = no_symbol;
    bool evaluating = false;
    bool type_value = false;
    bool dependent = false;
    bool untaken = false;
    // Inside the declaration check of a template (check_template): the
    // template's type, value and comptime parameters are opaque.
    bool abstract = false;
    std::optional<unsigned> unroll_depth{};
};

// An aggregate may contain evaluator-only object snapshots at any depth.
bool contains_object(const IrNode& value) {
    return value.op == IrOp::Reflect || std::ranges::any_of(value.operands, contains_object);
}

bool contains_snapshot(const IrNode& value) {
    if ((value.op == IrOp::Reflect && value.text == "object") || value.op == IrOp::AnyPack) return true;
    return std::ranges::any_of(value.operands, contains_snapshot);
}

struct ClosureEnvironment {
    SymbolId layout;
    Context& enclosing;
    std::map<SymbolId, SymbolId> fields;
    std::vector<std::pair<SymbolId, IrNode>> inputs;
};

SymbolId lexical_owner(const Context& context) {
    return context.closure ? lexical_owner(context.closure->enclosing) : context.owner;
}

SymbolId closure_owner(const Context& context) {
    if (context.closure) return context.closure->layout;
    return context.initializer == no_symbol ? context.owner : context.initializer;
}

// Past lowering's nesting limit (E0810). It is not a Diagnostic, so no
// speculative lowering takes it; lower() reports it.
struct LoweringNestingExceeded {
    Diagnostic diagnostic;
};

class Lowering {
public:
    IrProgram run(const std::vector<ParsedFile>& files, LinkedImports linked, std::size_t proof_fuel,
                  const BuildInputs& build);
    IrProgram builtins() {
        root_class();
        return std::move(program_);
    }
    IrProgram reference_builtins(const std::string& name, const Span& span) {
        const auto referent = primitive(name);
        if (!referent || referent->name != name)
            throw Diagnostic(span, "invalid primitive reference layout '&" + name + "'").with_code("E0428");
        primitive_reference(*referent, span);
        return std::move(program_);
    }

private:
    enum class Resolution { Pending, Resolving, Resolved };
    struct PromotedName {
        std::string name;
        SymbolId module = no_symbol;
        std::string member;
        const Declaration::ImportItem* item = nullptr;
    };
    struct Entry {
        const Declaration* declaration = nullptr;
        Names names;
        Resolution resolution = Resolution::Resolved;
        std::optional<IrNode> initializer;
        // The initializer is the implicit absent value of an optional field
        // without one, stored before every written field initializer runs,
        // or of an optional static without one, which the image holds.
        bool starts_absent = false;
        const Statement* destructure = nullptr;
        std::vector<SymbolId> promoted_modules{};
        // `import { A, B as C } from M;` (Modules.md, Imports): each name it
        // binds, with the module and the export the name reaches.
        std::vector<PromotedName> promoted_names{};
        // The places in promoted_names of each name it binds, and of each
        // listed item, in written order, so that a lookup reads only them.
        std::map<std::string, std::vector<std::size_t>, std::less<>> promoted_by_name{};
        std::map<const Declaration::ImportItem*, std::vector<std::size_t>> promoted_by_item{};
        // `import extensions from M;`: the modules whose extension sets the
        // file or module enables, each with the statement's span.
        std::vector<std::pair<SymbolId, Span>> extension_modules{};
        SymbolId static_scope = no_symbol;
        SymbolId singleton_instance = no_symbol;
        std::vector<SymbolId> overloads{};
    };
    struct GlobalDestructure {
        std::vector<SymbolId> bindings;
        Resolution resolution = Resolution::Pending;
        std::vector<IrNode> instructions;
    };

    IrProgram program_;
    BuildInputs build_;
    std::map<std::string, std::string> embedded_;
    std::optional<IrNode> build_call(const Expr&, Context&, SymbolId);
    using BoundNames = std::set<std::string>;
    void check_names(const TypeSyntax&, Context&, const BoundNames&);
    void check_names(const Expr&, Context&, const BoundNames&);
    void check_names(const std::vector<Statement>&, Context&, BoundNames);
    void check_statement_names(const Statement&, Context&, BoundNames&);
    void check_arm_names(const MatchArm&, Context&, BoundNames);
    void check_type_result(const Expr&, Context&);
    std::set<SymbolId> constant_candidates_;
    std::set<SymbolId> type_functions_;
    std::optional<IrType> meta_type(const Expr&, Context&);
    IrType type_view(SymbolId, const Context&) const;
    std::map<SymbolId, IrNode> constants_;
    std::set<SymbolId> lowered_, templates_, instances_, compile_only_;
    std::deque<ParsedFile> template_files_storage_;
    void save_template(SymbolId, const Declaration&);
    void save_snapshot(SymbolId, const IrNode&);
    IrNode load_snapshot(const IrSymbol&, const IrAttributeValue&);
    bool constant_tree(const IrNode&) const;
    void load_comptime(SymbolId);
    void load_instance(SymbolId);
    IrNode frozen_literal(IrType, IrNode, const Span&);
    std::map<std::pair<SymbolId, std::string>, SymbolId> specializations_;
    // Keep the arguments of nominal instances available for structural
    // inference, even though their concrete layouts have no parameters.
    struct InstanceInput {
        IrType type;
        std::optional<IrNode> value;
    };
    std::map<SymbolId, std::vector<InstanceInput>> instance_inputs_;
    void check_inputs(const Declaration&, const std::map<std::string, IrType>&, Context&, const Span&);
    Expr value_argument(const TypeSyntax&);
    std::size_t copies_ = 0;
    std::size_t materialized_ = 0;
    std::set<std::size_t> active_values_;
    std::map<SymbolId, SymbolId> shared_constants_;
    IrNode share_constant(IrNode, const Context&, const Span&, SymbolId = no_symbol);
    bool depends(const Expr&, Context&);
    IrNode evaluate(const Expr&, Context, const IrType* expected = nullptr, bool discard = false);
    IrNode fold(IrNode, const Span&, bool discard = false, const std::vector<Names>* arms = nullptr,
                bool specializing = false);
    bool in_specialization(const Context&) const;
    // A const binding whose initializer evaluates at compile time, for the
    // E1500 fix; and the span of its `const` keyword.
    bool compile_time_initializer(SymbolId);
    std::optional<Span> const_keyword(SymbolId) const;
    std::set<SymbolId> trial_bindings_;
    // Lowered size of unrolled comptime for bodies in this build (E1503).
    std::size_t unrolled_ = 0;
    void bind_inputs(Context&, SymbolId, const Span&, const std::map<std::string, IrType>&,
                     const std::map<std::string, IrNode>&);
    IrNode constant_node(const reference::Value&, const IrType&, const reference::Heap&, const Span&);
    // What a compile-time evaluation reaches: the declarations visited, and
    // the field initializers of the classes that have no body yet.
    struct Preparation {
        std::set<SymbolId> seen;
        std::map<SymbolId, reference::ClassInitializers> classes;
        // The classes constructed and the methods called with dynamic
        // dispatch, which together say which implementations can run.
        std::set<SymbolId> constructed;
        std::set<SymbolId> dispatched;
    };
    void prepare_evaluation(const IrNode&, Preparation&, bool);
    void prepare_construction(SymbolId cls, Preparation&);
    void prepare_dispatch(SymbolId cls, SymbolId method, Preparation&);
    // Classes whose body holds their field initializers.
    std::set<SymbolId> completed_classes_;
    void constant_binding(SymbolId, const Declaration&, Context);
    IrNode compile_statement(const Statement&, Context&);
    IrNode compile_match(const Statement&, Context&, bool, const IrType*, bool selecting_type = false);
    IrNode project(const Expr&, Context&);
    DescriptorTable descriptor_table_;
    IrNode descriptor_node(const IrType*, int, const Span&);
    IrNode embedded_file(SymbolId, const std::string&, const Span&);
    std::set<std::string> source_files_;
    IrNode specialize_call(const Expr&, Context&, IrNode, const IrType*);
    bool needs_specialization(const Declaration&, SymbolId);
    bool depends_on_generics(const Declaration&, SymbolId);
    bool template_callee(SymbolId);
    bool reflection_import(const std::string& name, const std::string& file) const;
    std::map<const Declaration*, bool> template_decisions_;
    std::set<const Declaration*> deciding_;
    bool provisional_ = false;
    // The declaration check of a function template (check_template).
    void check_template(SymbolId, const Declaration&);
    void abstract_statement(std::vector<IrNode>&, const Statement&, Context&);
    IrType abstract_type(const TypeSyntax&, const Context&, const std::string& name);
    std::set<SymbolId> abstract_, abstract_inputs_;
    // Names of the template inputs and of what depends on them; of those,
    // the names whose types are not known exactly.
    BoundNames abstract_names_, abstract_typed_;
    std::size_t dependent_failures_ = 0;
    [[noreturn]] void dependent_use(const Span&, const std::string&);
    bool abstract_result_ = false;
    SymbolId abstract_opaque_ = no_symbol;

    // Every type argument written in this compilation, for E0580 (frozen.hpp).
    std::vector<WrittenTypeArgument> written_type_arguments_;
    std::vector<Entry> entries_;
    std::vector<SymbolId> file_ids_;
    Names linked_files_;
    Names library_files_;
    std::map<SymbolId, std::string> artifact_origins_;
    std::map<std::string, SymbolId, std::less<>> reference_layouts_;
    // The borrow boxes of records (`&R`), by the record's type: two records
    // may share a name.
    std::vector<std::pair<IrType, SymbolId>> record_reference_layouts_;
    std::set<const Statement*> reference_field_bindings_;
    // The single assignments of deferred `last` bindings (definite_assignment.hpp).
    std::set<const Expr*> deferred_assignments_;
    using Decisions = std::map<const Statement*, std::deque<std::size_t>>;
    std::map<SymbolId, Decisions> decisions_;
    bool selected_assignment(const Expr&, const IrNode&, const Context&);
    std::map<SymbolId, std::set<const Expr*>> pending_assignments_;
    // The reads of optional locals and parameters that a test proves present
    // (presence.hpp): each has the payload type.
    std::set<const Expr*> present_reads_;
    // The paths a test proves present, each with whether its root is a
    // binding of its body (presence.hpp).
    std::map<const Expr*, bool> present_paths_;
    bool place_root(const Expr& expr) const;
    void merge_present_reads(PresentReads reads);
    bool field_needs_value(SymbolId owner, const Declaration& member);
    std::vector<InstanceMember> instance_members(SymbolId cls);
    void check_field_initializers(SymbolId cls, const Declaration& declaration);
    struct PresentMirror {
        Lowering& owner;
        std::vector<const Expr*> added{};
        explicit PresentMirror(Lowering& lowering) : owner(lowering) {}
        PresentMirror(const PresentMirror&) = delete;
        PresentMirror& operator=(const PresentMirror&) = delete;
        ~PresentMirror();
    };
    void mirror_present_reads(const Expr& original, const Expr& copy, PresentMirror& mirror);
    bool stable_place(const IrNode& node, bool binding_root) const;
    IrNode narrowed_path(IrNode read, const Expr& expr, bool binding_root);
    std::map<std::pair<std::string, std::string>, SymbolId> linked_modules_;
    std::map<const Statement*, GlobalDestructure> destructures_;
    std::set<std::pair<SymbolId, SymbolId>> wrapper_imports_;
    std::map<SymbolId, std::vector<IrNode>> template_constants_;
    // Stylesheet forms (Html030.md, Stylesheets): the scoped names of each
    // .Scoped constant, and every stylesheet constant with the bundle
    // path of its file, to order the links once lowering is done.
    struct StyleModuleNames {
        std::map<std::string, std::string, std::less<>> classes;
        std::map<std::string, std::string, std::less<>> keyframes;
    };
    std::map<SymbolId, StyleModuleNames> style_modules_;
    std::map<const Expr*, SymbolId> stylesheet_constants_;
    struct StylesheetLink {
        SymbolId constant;
        std::size_t offset;
        std::string path;
    };
    std::vector<StylesheetLink> stylesheet_links_;
    WebAssetUses web_assets_;
    std::deque<Declaration> named_html_;
    const std::vector<ParsedFile>* files_ = nullptr;
    SymbolId root_class_ = no_symbol;
    // Trusted library functions bound to a scheduler operation, by name.
    std::map<SymbolId, std::string> scheduler_bindings_;
    std::map<SymbolId, const Declaration*> law_declarations_;
    std::vector<std::pair<SymbolId, const Declaration*>> law_fulfillments_;

    struct LawEnvironment;
    std::map<SymbolId, std::shared_ptr<LawEnvironment>> law_environments_;
    std::set<SymbolId> resolving_law_statements_;
    void lower_laws(std::size_t proof_fuel, SymbolId first_symbol);
    const IrLawRecord& resolve_law_statement(SymbolId id, const Span& use);
    LawTerm law_term(const Expr& syntax, LawEnvironment& env, const IrType* expected = nullptr,
                     const IrType* nullable_class = nullptr);
    LawTerm law_term(const IrNode& value, LawEnvironment& env);
    void law_binder_side(const Expr& side, const LawEnvironment& env, const IrType* compared);
    std::optional<LawTerm> law_nullable_binder(const IrNode& value, const LawEnvironment& env);
    LawTerm law_nullable_value(const IrNode& value, LawEnvironment& env, const IrType& type);
    LawTerm law_proposition(const PropositionSyntax& syntax, LawEnvironment& env);
    void instantiate_law_term(LawTerm& term, const Substitution& arguments);
    std::uint32_t law_value_binding(LawEnvironment& env, std::string name, const Span& span, const IrType& type);
    LawEnvironment law_statement(IrLawRecord& law, const Declaration& decl);
    LawEnvironment inherited_law_environment(const IrLawRecord& law, SymbolId module);
    void specialize_law_term(LawTerm& term, SymbolId provider, SymbolId scope);
    LawProof law_proof(const ProofSyntax& syntax, LawEnvironment& env, const LawTerm* goal = nullptr);
    LawProof law_evidence(const Expr& syntax, LawEnvironment& env);
    std::optional<LawTerm> law_evidence_type(const LawProof& evidence, const LawEnvironment& env);
    SymbolId law_name(const Expr& syntax, LawEnvironment& env, SymbolId* receiver = nullptr);

    // Source positions that only diagnostics use: the name of a declared
    // symbol, the `const` keyword of a constant binding, and the declared
    // result type of a function.
    std::map<SymbolId, Span> name_spans_;
    std::map<SymbolId, Span> const_spans_;
    std::map<SymbolId, Span> result_spans_;
    // Where the expected type of the next value() comes from, so that a
    // mismatch can label it. value() takes it on entry; nested calls do not
    // see it.
    struct ExpectedOrigin {
        Span span;
        std::string text;
        // The written annotation that gives the expected type, when known,
        // and whether the value initializes the binding it annotates. A
        // target-typed `new` of a fields-only anonymous class takes its
        // field initializers from such a binding annotation.
        const TypeSyntax* syntax = nullptr;
        bool initializes = false;
        bool native_boundary = false;
    };
    std::optional<ExpectedOrigin> expected_origin_;
    // The marked expression whose lowering expression() is inside, so that
    // its '&' is noted as reached only once it has lowered (E0293).
    const Expr* lowering_mark_{};
    // The result type's origin for the arms of a returned conditional,
    // which conditional() passes on to each arm.
    std::optional<ExpectedOrigin> returned_origin_;
    // The origin that value() received for a `new` expression it lowers.
    std::optional<std::pair<const Expr*, ExpectedOrigin>> new_origin_;
    // The list literals and ranges that a `new` initializes (Storage030.md,
    // Construction); every other one where a list is expected is E0450.
    std::set<const Expr*> constructed_lists_;

    // The generic records of anonymous records declared during lowering,
    // lowered after the files (lowering_records.inc).
    std::vector<SymbolId> pending_anonymous_;
    std::map<SymbolId, std::size_t> closure_ordinals_;
    std::map<SymbolId, SymbolId> captured_handles_;
    std::set<SymbolId> family_closure_bindings_;
    void closure_families(IrNode& closure, const ClosureEnvironment& environment);
    void check_family_closures() const;
    void check_parameterized_modules() const;
    std::string canonical_type(const IrType& type, bool lexical = false) const;
    IrNode construct(const Expr& expr, Context& context, const IrType* expected);
    IrNode construct_list(const Expr& expr, Context& context, const IrType& list);
    void require_new_for_list(const Expr& expr, const IrType* expected) const;
    IrNode destructure_source(const Statement& stmt, Context& context, std::vector<std::optional<IrType>>& declared);

    Span name_span(SymbolId id) const;
    // Reserved words used as names (E0284), lowering_reserved.inc.
    bool member_name_allowed(SymbolId id) const;
    // Bindings written `{ label }` in a braced payload pattern.
    std::set<SymbolId> shorthand_bindings_;
    // Members with a reserved name that `find` resolved by their bare name,
    // keyed by where the name is written, with the text that would reach
    // the same member through a receiver there (empty when none does).
    struct BareMemberUse {
        Span span;
        SymbolId member;
        std::string receiver;
    };
    std::map<std::pair<std::string, std::size_t>, BareMemberUse> bare_member_uses_;
    void record_bare_member_use(SymbolId id, const Context& context, const Span& span);
    void qualify_bare_name_of(SymbolId id, const Context& context, const Span& span);
    void check_reserved_names(SymbolId first);
    void record_names(SymbolId id, const Declaration& decl);
    std::vector<std::string> visible_names(const Context& context) const;
    std::vector<std::string> member_names(const IrType& receiver, bool exported) const;
    void suggest_name(Diagnostic& error, const Span& at, std::string_view name,
                      const std::vector<std::string>& candidates, std::string_view what) const;
    void not_exported(Diagnostic& error, SymbolId hidden) const;
    Diagnostic duplicate_local(const Span& at, std::string message, SymbolId earlier) const;
    Diagnostic missing_return(const Span& at, SymbolId function, const Declaration& declaration) const;
    Diagnostic non_exhaustive(const Statement& stmt, const std::vector<SymbolId>& missing, bool produces_value) const;

    IrSymbol& symbol(SymbolId id) { return program_.symbols[id]; }
    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    SymbolId add(SymbolKind kind, std::string name, const Span& span, SymbolId owner = no_symbol);
    void seed(LinkedImports linked);
    SymbolId declare(const Declaration& decl, SymbolId owner, SymbolKind kind, std::string instance = {});
    SymbolId specialize_type(SymbolId, const std::vector<TypeSyntax>&, const Span&, Context);
    SymbolId function_branch(const Declaration& decl, SymbolId owner, std::string name);
    void check_overloads(SymbolId id);
    bool static_member(SymbolId id) const;
    SymbolId static_scope(SymbolId owner);
    SymbolId root_class();
    bool class_reference(const IrType& type) const;
    SymbolId resolve_import(const Expr& expr);
    SymbolId resolve_import_target(const ResolvedImport& import, const Span& span) const;
    void prepare_promotions(const Declaration& decl, SymbolId owner);
    void check_import_items(const Declaration& decl, SymbolId owner);
    Diagnostic misplaced_import(const Declaration& decl, std::string_view where) const;
    void resolve(SymbolId id);
    void resolve_binding(SymbolId id, const Declaration& decl);
    void resolve_generics(SymbolId id, const Declaration& decl, Context& context);
    void lower_declaration(SymbolId id);
    void lower_conditions(SymbolId id, std::vector<IrNode>* instructions);
    void check_override(SymbolId id, const Declaration& decl);
    bool module_requirement(SymbolId id) const;
    std::vector<SymbolId> missing_members(SymbolId module) const;
    bool complete_module(SymbolId module);
    void check_module_contract(SymbolId module);
    void check_module_uses();
    IrType module_type(IrType type, SymbolId provider);
    IrType alias_type(SymbolId id) const;
    bool opaque_type(const IrType& type) const;
    IrType visible_type(IrType type, SymbolId scope) const;
    void erase_opaque_types();
    SymbolId hidden_opaque(const IrType& type) const;
    // With `only`, checks that one expression as code of `scope`: a
    // compile-time evaluation folds its operations away before the
    // program-wide check could see them (Comptime.md, Reflection).
    void check_opaque_uses(const IrNode* only = nullptr, SymbolId scope = no_symbol) const;
    bool opaque_aliases_ = false;
    std::map<SymbolId, SymbolId> digest_fields_;
    void finalize_contracts();
    void check_interfaces(SymbolId id);
    void check_conversions(SymbolId id, const std::vector<IrType>& targets);
    // The alternatives of the member of `scope` itself that implements its
    // Convertible<T> conformances, that member first; none where it
    // declares none.
    std::vector<SymbolId> own_conversions(SymbolId scope);
    // The alternative that converts a value of type `receiver` to `result`:
    // the one `scope` declares, or else the nearest base's.
    SymbolId inherited_conversion(SymbolId scope, const IrType& receiver, const IrType& result);
    // Links an alternative of a class's conversions to what it implements:
    // the base class's alternative with its result type, which it
    // overrides, or else the requirement of its Convertible<T>.
    void link_conversion(SymbolId id, SymbolId owner);
    void check_constructor(SymbolId id, const Declaration& decl);
    // The base constructor that a class without one calls with no
    // arguments, or no_symbol when no base declares one: E0506 when it takes
    // arguments. Its tags are checked by the class directly below its owner
    // (check_implicit_base_use), not here.
    SymbolId require_implicit_constructor(SymbolId cls, const Span& span);
    void check_implicit_base_use(SymbolId id, const Declaration& decl);

    SymbolId own_member(SymbolId owner, std::string_view name) const;
    SymbolId member(SymbolId owner, std::string_view name, bool exported) const;
    SymbolId value_member(const IrType& receiver, std::string_view name, bool exported) const;
    SymbolId find(std::string_view name, const Context& context, const Span& span,
                  SymbolId* promoted_receiver = nullptr);
    SymbolId find_unrecorded(std::string_view name, const Context& context, const Span& span,
                             SymbolId* promoted_receiver = nullptr);
    SymbolId qualified(const std::string& name, const Span& span, const Context& context, bool nominal_type = false);
    bool inside(SymbolId scope, SymbolId owner) const;
    IrType type(const TypeSyntax& syntax, const Context& context);
    IrType written_type(const TypeSyntax& syntax, const Context& context);
    IrType primitive_reference(IrType referent, const Span& span);
    bool mentions_type_parameter(const IrType& type) const;
    IrType borrowed_type(const IrType& type) const;
    IrType canonical_borrow(const IrType& type, const Span& span);
    SymbolId reference_field(const IrType& type) const;
    IrNode read_reference(IrNode handle);
    bool can_bind_reference(const IrNode& place, const IrType& type) const;
    IrNode bind_reference(IrNode place, const IrType& type, const Context* context = nullptr);
    void refuse_element_binding(const IrNode& bound) const;
    IrNode bind_written_reference(const Expr& source, IrNode place, const IrType& type,
                                  const Context* context = nullptr);
    IrType callable_type(std::vector<IrType> signature, const Span& span);
    std::string closure_owner_name(SymbolId owner) const;
    SymbolId closure_layout(const Span& span, const Context& context);
    SymbolId closure_method(SymbolId layout, const IrType& type, const Span& span,
                            const std::vector<std::string>& names);
    IrNode closure_value(const IrType& type, ClosureEnvironment& environment, const Span& span);
    IrNode lambda(const Declaration& declaration, Context& context, const IrType* expected = nullptr);
    class UiLowering;
    IrNode html_factory(const Expr& expr, Context& context);
    IrNode stylesheet(const Expr& expr, Context& context);
    SqlCatalog sql_catalog_;
    IrNode sql_island(const Expr& expr, Context& context);
    std::optional<IrNode> style_module_name(const Expr& expr, Context& context);
    void order_stylesheets();
    std::vector<IrNode> html_body(SymbolId id, const Expr& expression, Context& context);
    IrType html_view_type(const Span& span, const Context& context);
    IrNode bind_function(IrNode callee, Context& context, bool owned = false);
    std::optional<IrNode> static_qualifier(IrNode& callee);
    IrNode closure_field(SymbolId field, const Span& span);
    IrNode capture(ClosureEnvironment& environment, SymbolId key, IrNode input, const Span& span);
    IrNode receiver(SymbolId id, const Span& span, Context& context);
    void reject_captured_mut_receiver(SymbolId record, const Span& span, const Context& context) const;
    Substitution type_arguments(const std::vector<SymbolId>& params,
                                const std::vector<TypeSyntax>& args,
                                const Span& span, const Context& context);
    IrType apply_arguments(IrType type, const Substitution& arguments);
    std::string type_application_message(const IrNode& target) const;
    bool assignable(const IrType& actual, const IrType& expected) const;
    void require_type(const IrType& actual, const IrType& expected, const Span& span,
                      const ExpectedOrigin* origin = nullptr) const;
    IrType receiver_type(const IrType& type) const;
    Substitution receiver_arguments(const IrType& type, SymbolId owner = no_symbol,
                                    SymbolId binding = no_symbol) const;
    Substitution module_arguments(const IrType& type, SymbolId owner, SymbolId binding) const;
    IrType substitute(IrType type, const Substitution& replacements) const;
    SymbolId named_module(const TypeSyntax& syntax, const Context& context);
    void require_provider(SymbolId id, const Span& span);
    void check_module_parameters(SymbolId id, const Declaration& decl);
    std::optional<IrType> associated_projection(const TypeSyntax& syntax, const Context& context);
    void require_family_binding(SymbolId id, const Span& span) const;
    void check_family_access(SymbolId target, const IrNode& receiver, const Span& span) const;

    Context context(SymbolId owner);
    IrNode expression(const Expr& expr, Context& context, const IrType* expected = nullptr,
                      bool call_argument = false, ValueUse use = ValueUse::Ordinary);
    IrNode expression_node(const Expr& expr, Context& context, const IrType* expected, bool call_argument,
                           ValueUse use);
    IrNode value(const Expr& expr, Context& context, const IrType* expected = nullptr,
                 bool call_argument = false, ValueUse use = ValueUse::Ordinary);
    IrNode condition_value(const Expr& expr, Context& context);
    bool optional_reference(const IrType& type) const;
    IrNode reference(SymbolId id, const Span& span, Context& context, bool implicit_receiver = true);
    IrNode select(const Expr& expr, Context& context, bool for_call = false);
    IrNode wrapped_member(const Expr& expr, const IrType& type, Context& context,
                          std::optional<IrNode> receiver = std::nullopt);
    IrNode call(const Expr& expr, Context& context, const IrType* expected = nullptr);
    std::optional<IrNode> primitive_call(const Expr& expr, Context& context);
    IrNode enum_construct(const IrNode& variant, const Expr& expr, Context& context);
    Substitution enum_arguments(const IrType& type) const;
    IrNode tuple(const Expr& expr, Context& context, const IrType* expected);
    IrType table_type(const std::vector<TypeSyntax>& arguments, const Span& span, const Context& context);
    IrNode table_literal(const Expr& expr, Context& context, const IrType* expected);
    IrNode table_lookup(const Expr& expr, Context& context, IrNode receiver);
    struct PageRoutes {
        SymbolId binding;
        SymbolId path = no_symbol;
        SymbolId parse = no_symbol;
    };
    std::map<SymbolId, PageRoutes> page_routes_;
    std::vector<SymbolId> generated_routes_;
    void prepare_routes();
    const PageRoutes& page_routes(const IrType& page, const Span& at) const;
    IrNode route_path(IrNode page, const Span& at);
    std::optional<IrNode> route_call(const Expr& expr, Context& ctx);
    IrNode range(const Expr& expr, Context& context, const IrType* expected, const Statement* each = nullptr);
    IrNode string_chain(const Expr& expr, Context& context, IrNode first);
    void note_string_chain(const Expr& chain, const Span& at, const std::optional<Span>& assignment,
                           std::string declined = {}) const;
    std::vector<IrNode> text_operands(const Expr& chain, const Span& at, const std::optional<Span>& assignment,
                                      std::size_t first, Context& context);
    void chain_operators(const Expr& chain);
    IrNode text_operand(const Expr& syntax, Context& context);
    Diagnostic not_text(const Expr& syntax, const IrType& type) const;
    bool lowers_to_text(const Expr& syntax, Context& context);
    IrNode concatenate_text(std::vector<IrNode> operands, const Span& span);
    IrType parameter_type(const Parameter& parameter, const Context& context);
    IrNode pack_argument(const Expr& expr, const IrType& argument, Context& context, bool native = false);
    IrNode allocate(const Expr& expr, Context& context, const IrType* target = nullptr);
    SymbolId unnameable(SymbolId id, SymbolId scope) const;
    bool aliased(SymbolId cls, SymbolId scope) const;
    void check_constructed(SymbolId cls, const Span& span, const Context& context, const ExpectedOrigin* origin);
    void check_base_constructor(SymbolId constructor, const Span& span, SymbolId scope) const;
    IrNode binary(const Expr& expr, Context& context, const IrType* expected);
    IrNode equals_comparison(const Expr& expr, IrNode left, Context& context, bool negated,
                             std::optional<IrNode> right = std::nullopt);
    // Whether a call argument is typed by its parameter (a numeric literal,
    // nil, a literal collection, a target-typed `new` or an untyped lambda),
    // so that overload selection lowers it for each candidate; every other
    // argument is lowered once, without an expected type.
    bool overload_contextual(const Expr& input) const;
    IrNode identity_comparison(const Expr& expr, IrNode left, Context& context);
    std::optional<std::string> comparison_problem(const IrType& type);
    std::string uncompared_help(const IrType& type, const Span& span) const;
    // The span of the `==` or `!=` whose present values optional_equality
    // is comparing: `a.equals(b)` cannot be written on its optional
    // operands (E0592), so E0413 there says what can.
    std::optional<Span> present_comparison_;
    IrNode aggregate_equality(IrNode left, IrNode right, const Span& span, bool equal);
    IrNode value_comparison(IrNode left, IrNode right, const Span& span, bool equal, bool structural);
    bool class_bounded(const IrType& type) const;
    void reject_value_identity(const Expr& expr, const IrType& type, bool against_nil = false);
    // The `===` or `!==` that became `== nil` (`!= nil`), whose operand is
    // checked for identity once it is lowered (E0597).
    const Expr* identity_against_nil_ = nullptr;
    // The `==` or `!=` whose E0466 is offered the identity fix
    // (owner_identity_fix).
    const Expr* owner_equality_ = nullptr;
    void owner_identity_fix(const Expr& expr, Context& context, Diagnostic& error);
    IrNode comparison_chain(const Expr& expr, Context& context);
    void note_chain_fix(const Expr& expr, const IrNode& subject, const std::vector<IrNode>& alternatives,
                        const Context& context) const;
    // The statements being lowered, innermost last, each directly in a
    // block: where a retired comparison chain's fix may declare its
    // temporary (E0292).
    struct ChainStatement {
        const Statement* statement;
        Span block;
    };
    std::vector<ChainStatement> chain_statements_;
    // The expected type of the call being lowered (call()).
    const IrType* call_result_ = nullptr;
    const Expr* component_mount_ = nullptr;
    IrNode conditional(const Expr& expr, Context& context, const IrType* expected, bool call_argument, ValueUse use);
    IrNode update(const Expr& expr, Context& context);
    IrNode number(const Expr& expr, const IrType* expected, const Span* signed_span = nullptr);
    // Std.Core.Convertible (Types.md, Conversions): whether `id` is that
    // interface, and the `convert` that `source as target` calls.
    bool convertible_interface(SymbolId id) const;
    bool convertible_view(const IrType& view) const;
    // Whether `group` is the member of a class or interface that implements
    // Convertible's requirement for each of its Convertible<T>: its
    // alternatives differ by result alone.
    bool conversion_group(SymbolId group) const;
    // The instance of Convertible<T> through which a call of its
    // requirement on `receiver` goes: the receiver's view of `owner` whose
    // requirement returns `wanted`, where it has several views of it.
    std::optional<IrType> conversion_view(const IrType& receiver, SymbolId requirement, const IrType* wanted,
                                          const Span& span) const;
    IrNode through_view(IrNode receiver, const IrType& view, const Span& span);
    SymbolId cast_method(const IrType& source, const IrType& target);
    IrNode cast_call(SymbolId target, IrNode source, const IrType& type, const Span& span);
    // An argument that converts to its parameter's type only through a
    // conformance (E0584): a note with the fix that writes `as T`.
    IrNode implicit_conversion(SymbolId method, IrNode argument, const Expr& input, const IrType& target,
                               const Context& context, const TypeSyntax* declared = nullptr);
    std::optional<std::string> written_type(const IrType& type, const Context& context, const Span& span);
    SymbolId select_overload(SymbolId group, const Expr& expr, std::size_t first,
                             const Substitution& replacements, Context& context, IrNode& call,
                             const IrType* wrapped_receiver = nullptr);
    void arguments(IrNode& call, const Expr& expr, std::size_t first, SymbolId target,
                   const Substitution& replacements, Context& context, std::size_t leading = 0);
    void place(const IrNode& destination, const Context* context = nullptr) const;
    // `last` bindings (definite_assignment.hpp).
    void mark_last_member(SymbolId id, const Declaration& decl, SymbolKind kind);
    [[noreturn]] void assign_last(const IrNode& destination) const;
    void check_definite_assignment(const Declaration& function, SymbolId id, Context& body_context);
    ArmPresence arm_presence(const PatternSyntax& pattern, const IrType* subject, Context& context);
    // The facts the narrowing analysis was given for each arm pattern, which
    // check_arm_presence compares with the lowered pattern.
    std::map<const PatternSyntax*, std::vector<ArmPresence>> presence_used_;
    PresenceResolver presence_resolver(Context& context);
    void check_arm_presence(const PatternSyntax& pattern, const IrType& subject, bool covers_absent,
                            bool only_present, Context& context);
    IrNode save_temporary(IrNode initializer, std::vector<IrNode>& instructions,
                          Context& context, std::string name, bool constant = true);
    IrNode capture_place(const Expr& expr, std::vector<IrNode>& instructions, Context& context);
    // Stores through a record's components; lowering_record_places.inc.
    bool record_component_place(const IrNode& place) const;
    const IrNode& stored_place(const IrNode& destination, const Context& context) const;
    IrNode& record_place_root(IrNode& place) const;
    bool header_component_store(const IrNode& destination, const Context& context) const;
    void check_record_place(const IrNode& destination, const Context* context,
                            std::string_view use = "assigned") const;
    bool mut_method(SymbolId function) const;
    bool implements_requirement(SymbolId method) const;
    void reject_saved_mut_call(const IrNode& call, const Span& span, const char* how) const;
    std::optional<std::string> borrowed_place(const IrNode& place) const;
    // One borrow of a call: its place's path, the place, and whether it is
    // a `mut` method's receiver.
    struct CallBorrow {
        std::string path;
        const IrNode* place{};
        bool receiver{};
    };
    std::vector<CallBorrow> call_borrows(const IrNode& call) const;
    std::string borrowed_text(const IrNode& place) const;
    const IrNode* borrowed_container(const IrNode& place) const;
    void check_exclusive_borrows(const IrNode& call) const;
    bool record_view_place(const IrNode& place, const IrType& type) const;
    IrNode bind_record_view(IrNode place, const IrType& type, const Context* context);
    void resolve_mut_method(SymbolId id, const Declaration& decl);
    void check_mut_receiver(const IrNode& receiver, SymbolId method, const Context& context);
    void declare_mut_method(SymbolId id, const Declaration& decl, SymbolId record);
    void reject_stored_record_borrow(const IrType& type, const Span& span, const char* what) const;
    bool record_borrow(const IrType& type) const;
    void reject_captured_record_borrow(const IrType& type, const Span& span) const;
    void capture_record_root(IrNode& place, std::vector<IrNode>& instructions, Context& context);
    IrNode record_place_from(const IrNode& place, const IrNode& old) const;
    IrNode rebuilt_record(const IrNode& place, IrNode replacement, const IrNode& old);
    void store_record_component(IrNode place, IrNode value, const Span& span, std::vector<IrNode>& instructions,
                                Context& context);
    IrNode assign_record_component(IrNode destination, const Statement& stmt, Context& context);
    void store_captured(IrNode place, IrNode value, const Span& span, std::vector<IrNode>& instructions,
                        Context& context);
    IrNode statement(const Statement& stmt, Context& context);
    IrNode discard_binding(const Declaration& decl, Context& context);
    void append_statement(std::vector<IrNode>& instructions, const Statement& stmt, Context& context);
    void destructure(std::vector<IrNode>& instructions, const Statement& stmt, Context& context,
                     const std::vector<SymbolId>* globals = nullptr);
    // A multiple declaration (CoreLanguage.md, Multiple declarations) with
    // one value per name, or none; lowering_multiple.inc.
    void listed_declaration(std::vector<IrNode>& instructions, const Statement& stmt, Context& context,
                            const std::vector<SymbolId>* globals);
    SymbolId declared_name(const Statement& stmt, std::size_t index, Context& context,
                           const std::vector<SymbolId>* globals);
    std::vector<std::optional<IrType>> listed_types(const Statement& stmt, Context& context);
    // `a, b = x, y;` (CoreLanguage.md, Multiple assignment);
    // lowering_multiple.inc.
    IrNode multiple_assignment(const Statement& stmt, Context& context);
    bool fixed_operand(const IrNode& operand) const;
    void resolve_destructure(const Statement& stmt, SymbolId file);
    IrNode lower_match(const Statement& stmt, Context& context, bool produces_value,
                       const IrType* expected = nullptr, bool call_argument = false,
                       ValueUse use = ValueUse::Ordinary);
    // The patterns of a match (docs/lang/CoreLanguage.md, Match). The
    // implementation is in lowering_matching.inc.
    struct PatternStep;
    struct CoverPattern;
    std::map<SymbolId, std::vector<SymbolId>> variants_;
    const std::vector<SymbolId>& enum_variants(SymbolId enumeration);
    SymbolId arm_variant(const std::string& name, const Span& span, const Context& context, const IrType& type);
    SymbolId variant_of(const std::string& name, const Span& span, const Context& context, const IrType& type);
    std::optional<IrType> named_type(const std::string& name, const Span& span, const Context& context);
    std::vector<SymbolId> record_components(SymbolId record) const;
    std::vector<SymbolId> resolved_record_components(SymbolId record);
    std::vector<IrType> constructor_arguments(const IrType& type, SymbolId constructor) const;
    bool type_covers(const IrType& earlier, const IrType& later) const;
    std::string unlisted_literal(const IrType& type, const std::set<std::string>& present) const;
    struct CoverRow;
    struct CoverTypes;
    bool useful(const std::vector<const CoverRow*>& matrix, const CoverRow* row, const CoverTypes* types,
                std::size_t columns, std::vector<CoverPattern>& witness);
    bool subsumes(const CoverPattern& general, const CoverPattern& specific) const;
    // The coverage engine's work on the match being checked, in calls of
    // `useful`, and the match (E0810 past coverage_step_limit).
    std::size_t coverage_steps_ = 0;
    const Statement* coverage_match_ = nullptr;
    std::string cover_text(const CoverPattern& pattern, const IrType& type, SymbolId scope = no_symbol) const;
    bool plain_fallback(const MatchArm& arm) const;
    bool fallback_fix(Diagnostic& error, const MatchArm& arm) const;
    Diagnostic non_exhaustive_match(const Statement& stmt, const IrType& subject, const CoverPattern& witness,
                                    bool produces_value, SymbolId scope) const;
    SymbolId pattern_binding(const PatternSyntax& pattern, const IrType& type, std::vector<IrNode>& declarations,
                             Context& context, SymbolId owner);
    CoverPattern lower_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                               std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    CoverPattern variant_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                                 std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    CoverPattern present_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                                 std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    CoverPattern literal_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                                 Context& context);
    std::optional<std::string> literal_key(const IrNode& literal) const;
    CoverPattern record_pattern(const PatternSyntax& pattern, const IrType& record, const IrNode& value,
                                std::vector<PatternStep>& steps, std::vector<IrNode>& declarations, Context& context,
                                SymbolId owner);
    CoverPattern element_pattern(const PatternSyntax& pattern, IrNode projection, std::vector<PatternStep>& steps,
                                 std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    void is_subject(const IrNode& subject) const;
    bool scalar_subject(const IrType& type) const;
    CoverPattern is_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                            std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    CoverPattern any_pattern(const PatternSyntax& pattern, const IrNode& value, std::vector<PatternStep>& steps,
                             std::vector<IrNode>& declarations, Context& context, SymbolId owner);
    CoverPattern optional_pattern(const PatternSyntax& pattern, const IrNode& value, const IrType& tested,
                                  std::vector<PatternStep>& steps, std::vector<IrNode>& declarations, Context& context,
                                  SymbolId owner);
    void wildcard_fix(Diagnostic& error, const Statement& stmt, bool produces_value) const;
    // Optional access, coalescing and propagation (lowering_optional.inc).
    SymbolId library_enum(std::string_view path, std::string_view module, std::string_view name, const Span& span,
                          const Context& context);
    SymbolId library_variant(SymbolId enumeration, std::string_view name, const Span& span) const;
    bool library_enum_type(const IrType& type, std::string_view path, std::string_view module) const;
    IrType generic_enum(SymbolId enumeration, const IrType& argument) const;
    IrType optional_type(IrType payload, const Span& span, const Context& context);
    Diagnostic member_through_optional(const Expr& member, const IrType& optional, const IrNode& receiver, bool target,
                                       const Context& context);
    std::string unnarrowed_reason(const Expr& operand, const IrNode& receiver) const;
    bool nameable_type(const IrType& type, const Context& context, const Span& span);
    void withdraw_optional_access(Diagnostic& error);
    std::optional<Span> member_dot(const Expr& member) const;
    void extend_optional_chain(const Expr& expr, const IrType* expected, Diagnostic& error);
    void optional_chain_operand(const Expr& operand, Diagnostic& error);
    IrNode propagate_absence(const Expr& expr, const IrType& result_type, Context& context);
    const IrType* optional_payload(const IrType& type) const;
    bool absent_default(const IrNode& value, const IrType& type) const;
    IrNode absent_value(const IrType& optional, const Span& span);
    IrNode lift(IrNode value, const IrType& optional, const Span& span);
    IrNode fit_optional(IrNode value, const IrType& expected, const Span& span, Context& context);
    IrNode presence_test(IrNode optional, const Span& span, bool absent);
    IrNode optional_equality(const Expr& expr, IrNode left, IrNode right, Context& context);
    IrNode variant_value(SymbolId variant, const IrType& type, std::optional<IrNode> payload, const Span& span);
    IrNode tag_is(const IrNode& value, SymbolId variant, const Span& span);
    SymbolId hidden_local(const std::string& name, const IrType& type, const Span& span, const Context& context);
    IrNode optional_receiver(const Expr& access, Context& context);
    IrNode optional_access(const Expr& access, const Expr* call, Context& context);
    IrNode member_of_optional(const Expr& member, Context& context, bool for_call);
    IrNode coalesce(const Expr& expr, Context& context);
    IrNode propagate(const Expr& expr, Context& context);
    IrNode plain_cast(const Expr& expr, IrNode source, IrType target, Context& context);
    // `source` converted by the conformance to exactly `target`, or, when
    // there is none and `target` is `U?`, to `U` by the same rule and then
    // lifted; nothing (and `source` untouched) when neither applies.
    std::optional<IrNode> exact_conversion(IrNode& source, const IrType& target, const Span& span);
    bool converted_under_optional(const IrType& from, const IrType& to);
    bool upcast_target(const IrType& source, const IrType& target);
    // The conformance an argument of type `source` would need for a
    // parameter of type `expected`, found as exact_conversion finds it, with
    // the type it converts to.
    std::pair<SymbolId, IrType> argument_conversion(const IrType& source, const IrType& expected);
    // The retired `Character` that the type of the cast being lowered names,
    // if any: a test of a class reference against it declines the fix.
    std::optional<Span> cast_retired_site_;
    IrNode optional_cast(const Expr& expr, IrNode source, const IrType& target, Context& context,
                         const IrType* tested = nullptr);
    IrNode nil_cast(const Expr& expr, const IrType& target);
    IrNode unwrap_optional(IrNode optional, const Span& span, Context& context);
    bool plain_owner_path(const IrNode& read) const;
    IrNode owner_optional_equality(const Expr& expr, IrNode left, IrNode right, bool negated);
    IrNode on_present(IrNode optional, const Span& span, Context& context, const IrType& type, IrNode when_absent,
                      const std::function<IrNode(IrNode)>& when_present);
    // The type any and the scope-bound conversion rule (lowering_any.inc).
    void reject_erasure(const IrType& actual, const IrType& target, const Span& span) const;
    bool unique_owner(const IrType& type) const;
    void reject_owner_erasure(const IrType& actual, const IrType& target, const Span& span) const;
    void reject_owner_test(const IrType& subject, const Span& span) const;
    void reject_owner_target(const IrType& actual, const IrType& target, const Span& span) const;
    void reserve_type_name(const std::string& name, const Span& span, std::string_view what,
                           bool names_type = true) const;
    IrNode pack_any(IrNode inner, const Span& span);
    std::optional<IrNode> optional_variadic(IrNode& input, SymbolId object, const Span& span, Context& context);
    IrNode pack_expression(const Expr& expr, Context& context, bool call_argument);
    IrNode any_tag_of(SymbolId local, const Span& span);
    IrNode any_tag_is(SymbolId local, std::uint32_t tag, const Span& span);
    IrNode any_unpack(SymbolId local, const IrType& type, const Span& span);
    IrNode any_type_test(IrNode source, const IrType& target, const Span& span, const Context& context);
    Diagnostic any_operation(const Span& span, const std::string& what) const;
    Diagnostic any_boundary(const Span& span, const std::string& what) const;
    std::string shown(const IrType& type) const;
    bool lowers_to_any(const Expr& expr, Context& context);
    // Characters (lowering_char.inc).
    IrNode character_cast(IrNode source, const IrType& target, const Expr& expr, Context& context);
    // The retired class Std.Core.Character.Character (E0587): an alias of
    // `char` that stands for it, made on first use, the aliases declared
    // as it, and whether a lookup reports it.
    SymbolId retired_character_ = no_symbol;
    std::unordered_set<SymbolId> retired_character_aliases_;
    bool quiet_retired_character_ = false;
    SymbolId retired_character(SymbolId companion, const Span& span, const std::string& written);
    // A site whose fix would not compile is reported without it (decline):
    // the reason by the site's file and offset; the name sites reported, in
    // order; the bindings declared with the retired name, to the site of
    // that name; a reason for the name sites reported while it is set; and
    // whether the field read being lowered is the destination of an
    // assignment.
    std::unordered_map<std::string, std::string> retired_character_declined_;
    std::vector<Span> retired_character_sites_;
    std::unordered_map<SymbolId, Span> retired_character_bindings_;
    // A variant's ordinal among the variants of its enum. Symbols are only
    // added, so the variants declared before one never change, and the table
    // is read once for each variant instead of once for each test of it.
    std::unordered_map<SymbolId, std::size_t> variant_ordinals_;
    std::size_t variant_ordinal(SymbolId variant) {
        const auto [found, added] = variant_ordinals_.try_emplace(variant, 0);
        if (added) found->second = enum_ordinal(program_, variant);
        return found->second;
    }
    std::string retired_character_reason_;
    bool assigning_code_point_ = false;
    static constexpr const char* character_value_note =
        "a char is a value, never nil and no class reference; Std.Core.Character's class is retired, and its "
        "functions return a char";
    static constexpr const char* class_test_reason =
        "a class reference never holds a char: test an any, or the value before it became a class";
    static constexpr const char* nil_character_reason =
        "a char is a value, never nil: hold a char?, or a chosen character for none";
    void decline_retired_character(const Span& site, const std::string& reason);
    void decline_retired_binding(const IrNode& value, const std::string& reason);
    std::optional<Span> retired_character_since(std::size_t sites) const;
    void decline_deep_conversions(std::size_t first_body);
    void retired_character_import(const Declaration& decl, const Declaration::ImportItem& item);
    bool names_retired_character(const TypeSyntax& syntax, const Context& context);
    IrNode retired_character_new(const Expr& expr, Context& context);
    IrNode retired_code_point(const Expr& expr, IrNode receiver);
    // defer, using and generators (lowering_lifetime.inc).
    void lower_defer(std::vector<IrNode>& instructions, const Statement& stmt, Context& context);
    void require_function_block(const Span& keyword, std::string_view word, const Context& context);
    void hoist_operands(IrNode& call, std::vector<IrNode>& saved, std::size_t number, const Context& context);
    IrNode lower_using(const Statement& stmt, Context& context);
    std::size_t lifetime_statements_ = 0;
    // Lowering's own nesting (docs/lang/CoreLanguage.md, "Limits"; E0810):
    // one level for each expression, statement and type it lowers inside
    // another, and for each declaration it resolves inside another because
    // the declaration is used before it is resolved. `resolving_` holds those
    // declarations, outermost first, for the message.
    std::size_t nesting_ = 0;
    std::vector<SymbolId> resolving_;
    // The template files whose holes are being lowered, innermost last: each
    // declaration that reads a file lowers its holes again, so a bracket
    // literal there may be typed differently by each (note_bracket_literal).
    std::size_t template_files_ = 0;
    class Nest {
    public:
        Nest(Lowering& lowering, const Span& at) : lowering_(lowering) {
            if (lowering.nesting_ >= limits::lowering_nesting) {
                deep_stack::prepare_unwind();
                lowering.nesting_exceeded(at);
            }
            ++lowering.nesting_;
        }
        ~Nest() {
            deep_stack::leave();
            --lowering_.nesting_;
        }
        Nest(const Nest&) = delete;
        Nest& operator=(const Nest&) = delete;

    private:
        Lowering& lowering_;
    };
    [[noreturn]] void nesting_exceeded(const Span& at);
    [[noreturn]] void lowered_code_too_deep(const IrNode& node, SymbolId owner);
    // A generator's state class and the `$resume` method that runs its body.
    struct GeneratorState {
        SymbolId cls = no_symbol;
        SymbolId index = no_symbol;
        SymbolId buffer = no_symbol;
        SymbolId buffered = no_symbol;
        SymbolId finished = no_symbol;
        SymbolId running = no_symbol;
        std::size_t yields = 0;
        // The locals that stand for the parameters, and each moved local's
        // field.
        std::vector<SymbolId> parameters;
        std::map<SymbolId, SymbolId> moved;
    };
    std::map<SymbolId, GeneratorState> generator_states_;
    std::size_t generator_count_ = 0;
    IrType generator_sequence(const IrType& element, const Span& span, const Context& context);
    IrNode generator_lambda(const Declaration& declaration, Context& context);
    std::vector<IrNode> generator_factory(const Declaration& declaration, Context& context, SymbolId factory);
    IrNode lower_yield(const Statement& stmt, Context& context);
    IrNode generator_return(const Statement& stmt);
    void lower_generator_body(SymbolId resume, std::vector<IrNode>& instructions);
    // The `$resume` methods of generators, whose bodies hold no `using`.
    std::set<SymbolId> generator_bodies_;
    IrNode any_guard(const Expr& expr, Context& context, const std::function<IrNode()>& lower);
    // The expressions whose guarded lowering failed on the way out of the
    // error now propagating: an enclosing guard does not lower them again
    // to ask whether they are an `any`, which made a long chain over an
    // error exponential. Cleared when a guarded lowering succeeds.
    std::unordered_set<const Expr*> failed_guards_;
    using ArmRenderer = std::function<void(std::size_t, std::vector<IrNode>&)>;
    IrNode general_match(const Statement& stmt, Context& context, bool produces_value, const IrType* expected,
                         bool call_argument, ValueUse use, std::optional<IrNode> lowered_subject = std::nullopt,
                         std::vector<Names>* bindings = nullptr, const ArmRenderer& render = {});
    IrNode lower_if(const Statement& stmt, Context& context, std::vector<IrNode>* hoisted = nullptr,
                    Names* after = nullptr);
    IrNode narrowing_if(const Statement& stmt, Context& context, std::vector<IrNode>* hoisted = nullptr,
                        Names* after = nullptr);
    IrNode do_loop(const Statement& stmt, Context& context);
    IrNode concatenation_assignment(const Statement& stmt, Context& context);
    IrNode for_loop(const Statement& stmt, Context& context);
    IrNode for_each(const Statement& stmt, Context& context);
    IrNode for_each_iterable(const Statement& stmt, Context& context, IrNode items);
    IrNode for_each_range(const Statement& stmt, Context& context, std::vector<IrNode> prelude, IrNode condition,
                          std::vector<IrNode> before, IrNode element, std::vector<IrNode> after);
    std::vector<IrNode> body(const std::vector<Statement>& stmts, Context& context);
    SymbolId owner_kind(SymbolId id, SymbolKind kind) const;

    // Scoped tasks (Concurrency.md sections 4 and 5).
    bool scope_bound_class(SymbolId id) const;
    // Started host requests (NVR 1.14, NeuraIR 1.20): the class a starting
    // host binding returns, and whether a type is Std.Core.Unit's Unit.
    bool started_class(SymbolId id) const;
    bool pending_class(SymbolId id) const;
    bool timer_class(SymbolId id) const;
    bool unit_enum(const IrType& type) const;
    bool scope_bound(const IrType& type, bool include_families = true) const;
    bool declared_in_task_scope(const IrNode& place, const Context& context) const;
    void require_scope_local(const IrNode& place, const IrType& stored, const Span& span,
                             const Context& context) const;
    SymbolId library_module(std::string_view path, std::string_view module, const Span& span,
                            const Context& context, const std::string& message);
    IrNode task_scope(const Statement& stmt, Context& context);
    IrNode select_statement(const Statement& stmt, Context& context);
    // With `handle`, the Task<T> for the new task; without, the bare spawn
    // of a statement that discards it.
    IrNode spawn(const Expr& expr, Context& context, bool handle = true);

    // Accessors of exported instance fields (Types.md, Accessors). The
    // implementation is in lowering_accessors.inc.
    std::map<SymbolId, const AccessorClause*> accessor_clauses_;
    // The expression that the statement being lowered assigns to, so that a
    // field reached through accessors is kept as a place rather than read.
    const Expr* place_expr_ = nullptr;
    // The outermost expression that the '?.' fix of the E0592 being thrown
    // rewrites so far, or null when that fix has been withdrawn
    // (lowering_optional.inc, extend_optional_chain).
    const Expr* optional_chain_ = nullptr;
    // Whether the expected type where the chain stands is optional.
    bool optional_chain_fits_ = false;
    // Whether withdrawing the chain's '?.' fix leaves a help that says why.
    bool optional_chain_note_ = false;
    void check_accessor_member(const Declaration& decl, SymbolId owner) const;
    void declare_accessors(const Declaration& decl, SymbolId field);
    void lower_accessors(SymbolId field);
    SymbolId accessor(SymbolId field, AccessorKind kind) const;
    IrNode route_field(IrNode field, const Expr& expr, Context& context);
    IrNode place_expression(const Expr& expr, Context& context);
    IrNode read_place(IrNode place, Context& context);
    IrNode store_place(IrNode place, IrNode value, const Span& span);
    [[noreturn]] void accessor_reference(const IrNode& place, const IrType& type) const;

    // Calls: named arguments and constant defaults (docs/design/Calls030.md).
    // The implementation is in lowering_calls.inc.
    struct ArgumentMap {
        // For each parameter after the leading ones, the operand that gives
        // its value, or none when its default does.
        std::vector<std::optional<std::size_t>> source;
        // For each written argument, the parameter it fills.
        std::vector<std::size_t> parameter;
        // Whether the written order differs from the parameter order.
        bool reordered = false;
    };
    // The hidden locals of the last reordered call, which finish_call places
    // before it.
    std::vector<IrNode> named_prelude_;
    static Span argument_span(const Expr& expr, std::size_t index);
    void check_label_order(const Expr& expr, std::size_t first, SymbolId target) const;
    void reject_labels(const Expr& expr, std::size_t first, std::string_view reason, bool order = true) const;
    std::optional<ArgumentMap> map_arguments(SymbolId target, const Expr& expr, std::size_t first,
                                             std::size_t leading, bool diagnose);
    bool named_call(SymbolId target, const Expr& expr) const;
    void named_arguments(IrNode& call, const Expr& expr, std::size_t first, SymbolId target,
                         const Substitution& replacements, Context& context, std::size_t leading);
    void assemble_arguments(IrNode& call, const Expr& expr, std::size_t first, SymbolId target,
                            const ArgumentMap& map, std::vector<IrNode> admitted,
                            const Substitution& replacements, Context& context, std::size_t leading);
    IrNode finish_call(IrNode call);
    std::vector<IrNode> named_call_prelude(IrNode& invocation);
    void check_parameter_names(SymbolId method, SymbolId base);
    void prepare_nil_defaults(SymbolId method);
    void inherit_nil_defaults(SymbolId method, SymbolId base);
    bool inherits_nil_default(SymbolId parameter) const;
    void inherit_interface_nil_defaults(SymbolId method, IrType receiver);
    Diagnostic ambiguous_overload(const Expr& expr, std::size_t first, SymbolId group, SymbolId one, SymbolId other,
                                  const std::map<SymbolId, ArgumentMap>& maps) const;
    bool has_default(SymbolId parameter) const;
    IrNode default_value(SymbolId parameter, const IrType& type, const Span& span);
    IrNode literal_default(const IrAttributeValue& recorded, const IrType& type, const Span& span);
    void record_defaults(SymbolId function, const Declaration& decl, Context& context);
    // Contextual inference of type arguments.
    struct Inference {
        struct Solution {
            IrType type;
            Span source;
            bool from_literal = false;
        };
        std::map<SymbolId, std::optional<Solution>> solutions;
    };
    // Arguments that inference lowered, by call and operand index, until the
    // call assembles them.
    std::map<const Expr*, std::vector<std::optional<IrNode>>> inferred_;
    bool mentions(const IrType& type, const std::vector<SymbolId>& generics) const;
    void unify(const IrType& parameter, const IrType& argument, const std::vector<SymbolId>& generics,
               Inference& inference, const Span& source);
    Substitution call_type_arguments(SymbolId target, const Expr& expr, const Substitution& replacements,
                                     Context& context, const IrType* expected);
    Substitution infer_type_arguments(SymbolId target, const Expr& expr, std::size_t first,
                                      const Substitution& replacements, Context& context, const IrType* expected);
    IrNode argument_value(const Expr& expr, std::size_t index, const IrType& expected, Context& context);
    // Lambdas with untyped parameters.
    IrNode untyped_lambda(const Declaration& declaration, Context& context, const IrType* expected,
                          bool infer_result);
    static bool untyped_lambda_expr(const Expr& expr);
    std::string function_text(const IrType& type) const;
    // Interpolated strings.
    IrNode interpolation(const Expr& expr, Context& context);
    std::optional<IrNode> direct_interpolation(const Expr& expr, std::vector<IrNode> holes, Context& context);
    // nameof.
    IrNode name_of(const Expr& expr, Context& context);
    IrNode type_of(const Expr& expr, Context& context);
    bool names_type(const Expr& operand, Context& context);
    SymbolId name_of_target(const Expr& path, Context& context);
    // Extension sets.
    std::map<std::string, std::vector<SymbolId>, std::less<>> extension_index_;
    std::size_t extensions_indexed_ = 0;
    void check_extension(SymbolId function, const Declaration& decl);
    const std::vector<SymbolId>& extension_functions(std::string_view name);
    SymbolId extension_group(SymbolId function) const;
    std::vector<std::pair<SymbolId, SymbolId>> enabled_extension_sets(const Context& context);
    bool finds_member(const IrNode& receiver, std::string_view name, const Context& context, const Span& span) const;
    bool accepts_receiver(SymbolId function, const IrType& type);
    std::optional<IrNode> extension_member(const Expr& expr, const IrNode& receiver, Context& context, bool for_call);
    IrNode extension_call(const Expr& expr, IrNode callee, Context& context, const IrType* expected);
    static bool lambda_fits(const Expr& expr, const IrType& expected);
    // Startup blocks (Modules.md, Startup blocks); lowering_startup.inc.
    IrNode startup_block(const Statement& stmt, const Context& context);
    static Diagnostic return_in_startup_block(const Statement& stmt);

    // Records (docs/design/Records030.md). The implementation is in
    // lowering_records.inc.
    std::deque<Declaration> generated_declarations_;
    // The value members lowering generated for each record.
    std::map<SymbolId, std::vector<Declaration*>> record_members_;
    bool record_class(SymbolId cls) const;
    void check_record_syntax(const Declaration& decl) const;
    void declare_record(SymbolId id, const Declaration& decl);
    // Anonymous records (Types.md, Anonymous records); lowering_records.inc.
    // The generic record of each set of field names, by its name.
    std::map<std::string, SymbolId, std::less<>> anonymous_records_;
    void check_anonymous_fields(const std::vector<std::pair<std::string, Span>>& fields, const Span& at) const;
    void check_anonymous_field_type(const IrType& type, const std::string& name, const Span& at) const;
    IrType anonymous_record(std::vector<std::pair<std::string, IrType>> fields);
    IrType anonymous_record_type(const TypeSyntax& syntax, const Context& context);
    IrNode record_value(const Expr& expr, Context& context, const IrType* expected);
    // Class headers (Types.md, Class headers); lowering_records.inc.
    std::map<SymbolId, SymbolId> header_constructors_;
    // The number of instructions of a header's constructor that it writes
    // itself, before the field initializers lower_header_constructor moves
    // into it (R2 checks those as initializers, R3 does not).
    std::map<SymbolId, std::size_t> header_constructor_lengths_;
    void declare_header_constructor(SymbolId id, const Declaration& decl);
    void lower_header_constructor(SymbolId id, std::vector<IrNode>& initializers);
    ApplicationOptions application_;
    std::vector<Endpoint> endpoints_;
    std::set<SymbolId> endpoint_support_;
    std::set<SymbolId> endpoint_records_;
    SymbolId endpoint_codec_owner_ = no_symbol;
    std::set<SymbolId> client_stubs_;
    SymbolId endpoint_adapter_ = no_symbol;
    std::optional<IrNode> endpoint_hook(const Expr& expr, SymbolId target, Context& context);
    void prepare_hook(IrNode& call);
    void prepare_endpoints();
    void check_endpoint_ambiguity();
    void lower_endpoints();
    std::vector<CodecShape> wire_schema(const IrType& type, const Span& at, const std::string& endpoint);
    std::vector<SymbolId> derivations_;
    std::map<SymbolId, std::vector<SymbolId>> derived_members_;
    void expand_derivation(SymbolId id);
    using CodecImports = std::map<SymbolId, std::pair<std::string, std::string>>;
    std::string codec_source_name(SymbolId id, const Context& ctx, const Declaration& decl, CodecImports& imports);
    std::size_t codec_shape(const IrType& type, const Span& at, const std::string& path,
                            std::vector<IrType>& active, std::vector<CodecShape>& shapes, bool wire = false);
    // A generated codec or a SQL or URL mapping would read and write an
    // opaque value's representation, and publish it beyond the program. It
    // is refused (E0403) wherever it is written, also inside the alias's own
    // module: the generated code is outside that module.
    void refuse_opaque_crossing(const IrType& type, const Span& at, const std::string& what) const;
    void codec_mappings(std::vector<CodecShape>& shapes, const DeriveSyntax& syntax, const Context& ctx);

    void lower_record_members(SymbolId id);
    std::vector<TagSyntax> record_tags(const Declaration& decl) const;
    std::vector<TagSyntax> declared_tags(const Declaration& decl, SymbolId lexical) const;
    void check_closed_declaration(const Declaration& decl, const Declaration* owner);
    void check_closed_declarations(const Declaration& decl, const Declaration* owner);
    void check_record(SymbolId id);
    IrNode record_equality(IrNode left, IrNode right, const Span& span, bool equal);
    void resolve_records(IrType type, std::set<std::string>& seen);
    bool value_members_supported(const IrType& type);
    IrNode construct_record(const Expr& expr, Context& context, const IrType& type, std::size_t first);
    void retired_record_new(const Expr& expr, const IrType* expected = nullptr);
    IrType written_record_type(const Expr& expr, Context& context, IrType record, const IrType* expected);
    void reject_record_destroy(const IrNode& object) const;
    static void record_call_help(const Expr& initializer, Diagnostic& error);
    IrNode copy(const Expr& expr, Context& context);

    // Interface properties (docs/design/Records030.md). The implementation is
    // in lowering_properties.inc.
    static bool property_requirement_syntax(const Declaration& decl);
    bool property_requirement(SymbolId field) const;
    void check_property_requirement(const Declaration& decl) const;
    void reject_clauseless_property(const Declaration& member) const;
    void declare_requirement_accessors(const Declaration& decl, SymbolId field);
    void type_requirement_accessors(SymbolId field);
    SymbolId hidden_method(SymbolId cls, const std::string& name) const;
    void check_property_requirements(SymbolId id);
    // Virtual accessors and accessor overrides.
    struct AccessorOverride {
        const Declaration* decl;
        SymbolId get;
        SymbolId set;
    };
    struct OverrideClause {
        SymbolId field;
        SymbolId get;
        SymbolId set;
    };
    std::map<SymbolId, std::vector<AccessorOverride>> accessor_overrides_;
    std::optional<OverrideClause> override_clause_;
    static bool accessor_override_syntax(const Declaration& decl);
    std::size_t class_depth(SymbolId cls) const;
    void check_dispatch_words(const Declaration& decl) const;
    SymbolId declare_accessor_override(const Declaration& decl, SymbolId owner);
    SymbolId own_hidden_method(SymbolId cls, const std::string& name) const;
    SymbolId nearest_accessor(SymbolId start, const std::string& name, bool setter) const;
    bool overridable_accessor(SymbolId function) const;
    SymbolId static_accessor(SymbolId function);
    void lower_clause_body(SymbolId function, const AccessorClause& clause, SymbolId field, const IrType& field_type);
    struct PendingTwin {
        SymbolId twin;
        const AccessorClause* clause;
        SymbolId field;
        IrType field_type;
        std::optional<OverrideClause> context;
    };
    std::vector<PendingTwin> pending_twins_;
    std::map<SymbolId, OverrideClause> override_contexts_;
    void lower_accessor_overrides(SymbolId id);
    IrNode override_access(IrNode field, const Expr& expr);
    SymbolId ensure_twin(SymbolId function);
    void lower_pending_twins();

    // Static interface requirements (docs/design/Records030.md). The
    // implementation is in lowering_static.inc.
    // The interface whose static requirement's signature is being resolved,
    // whose type parameters it may use.
    SymbolId requirement_scope_ = no_symbol;
    bool static_requirement(SymbolId function) const;
    void check_static_requirement_syntax(const Declaration& decl) const;
    void check_static_requirements(SymbolId id);
    std::vector<IrType> parameter_bounds(SymbolId parameter) const;
    std::optional<std::pair<SymbolId, Substitution>> bound_requirement(SymbolId parameter, const std::string& name,
                                                                       const Span& at);
    std::optional<IrNode> conformance_call(const Expr& expr, Context& context);
    [[noreturn]] void requirement_misuse(const Span& at, const std::string& name, bool value) const;
    // Primitive conformance through companions.
    std::set<SymbolId> conformance_checked_;
    std::optional<IrType> companion_primitive(SymbolId module) const;
    void check_module_conformance(SymbolId id);
    bool satisfies_by_conformance(const IrType& actual, const IrType& bound, const Span& span, const Context& context);
};

static std::string plural(std::size_t count, std::string_view noun) {
    return std::to_string(count) + " " + std::string(noun) + (count == 1 ? "" : "s");
}

Span Lowering::name_span(SymbolId id) const {
    const auto found = name_spans_.find(id);
    return found != name_spans_.end() ? found->second : symbol(id).span;
}

void Lowering::record_names(SymbolId id, const Declaration& decl) {
    if (decl.constant && !decl.comptime && !decl.last && decl.initializer) {
        const auto literal = [](auto&& self, const Expr& e) -> bool {
            switch (e.kind) {
            case ExprKind::Integer: case ExprKind::Float: case ExprKind::String: case ExprKind::Boolean:
                return true;
            case ExprKind::Binary: case ExprKind::Unary: case ExprKind::Collection: case ExprKind::Conditional:
                return std::ranges::all_of(e.operands, [&](const auto& child) { return self(self, child); });
            default: return false;
            }
        };
        if (literal(literal, *decl.initializer)) constant_candidates_.insert(id);
    }
    if (decl.name_span && !decl.name_span->file.empty()) name_spans_.insert_or_assign(id, *decl.name_span);
    // A constant binding that is neither exported nor static starts with
    // its `const` keyword.
    if (decl.constant && !decl.comptime && !decl.exported && !decl.static_member && decl.kind == DeclKind::Binding &&
        !decl.span.file.empty())
        const_spans_.insert_or_assign(id, Span{decl.span.file, decl.span.line, decl.span.column, decl.span.offset,
                                               decl.last ? 4u : 5u});
}

// The names a reference at `context` could mean: locals from the innermost
// scope out, then the members of each enclosing declaration, then promoted
// module members. Compiler-generated names (with '$') are left out.
std::vector<std::string> Lowering::visible_names(const Context& context) const {
    std::vector<std::string> result;
    std::set<std::string, std::less<>> seen;
    const auto add_name = [&](const std::string& name) {
        if (name.find('$') == std::string::npos && seen.insert(name).second) result.push_back(name);
    };
    for (const auto* current = &context; current; current = current->closure ? &current->closure->enclosing : nullptr) {
        for (auto it = current->scopes.rbegin(); it != current->scopes.rend(); ++it)
            for (const auto& [name, id] : *it) add_name(name);
        for (auto scope = current->owner; scope != no_symbol; scope = symbol(scope).owner) {
            for (const auto& [name, id] : entries_[scope].names) add_name(name);
            for (auto base = symbol(scope).base; base != no_symbol; base = symbol(base).base) {
                for (const auto& [name, id] : entries_[base].names)
                    if (symbol(id).exported) add_name(name);
            }
            for (const auto module : entries_[scope].promoted_modules) {
                for (const auto& [name, id] : entries_[module].names)
                    if (symbol(id).exported) add_name(name);
            }
            for (const auto& selected : entries_[scope].promoted_names) add_name(selected.name);
        }
    }
    return result;
}

// The members of `receiver` that a reference may name: its own (exported
// ones only when `exported`), then those of its bases and interfaces.
std::vector<std::string> Lowering::member_names(const IrType& receiver, bool exported) const {
    std::vector<std::string> result;
    std::set<std::string, std::less<>> seen;
    for (const auto& view : nominal_views(program_, receiver)) {
        if (view.symbol == no_symbol || view.symbol >= entries_.size()) continue;
        bool own = true;
        for (auto scope = view.symbol; scope != no_symbol; scope = symbol(scope).base) {
            for (const auto& [name, id] : entries_[scope].names) {
                if ((exported || !own) && !symbol(id).exported) continue;
                if (name.find('$') == std::string::npos && seen.insert(name).second) result.push_back(name);
            }
            own = false;
        }
    }
    return result;
}

// A "did you mean" suggestion that replaces the text of `name` at the start
// of `at` (or at its end, for a member) with the closest candidate.
void Lowering::suggest_name(Diagnostic& error, const Span& at, std::string_view name,
                            const std::vector<std::string>& candidates, std::string_view what) const {
    const auto close = closest_name(name, candidates);
    if (!close) return;
    error.arg("suggestion", *close);
    for (const auto offset : {at.offset, at.offset + at.length - name.size()}) {
        if (at.length < name.size()) break;
        const auto span = source_span(at.file, offset, name.size());
        if (span && source_text(*span) == name) {
            error.suggest("there is " + std::string(what) + " with a similar name: '" + *close + "'", *span, *close,
                          Applicability::MaybeIncorrect);
            return;
        }
    }
    error.help("there is " + std::string(what) + " with a similar name: '" + *close + "'");
}

// Labels a member that exists but is not exported, and suggests exporting it
// when its declaration is in the program's own source.
void Lowering::not_exported(Diagnostic& error, SymbolId hidden) const {
    const auto& item = symbol(hidden);
    error.label("'" + item.name + "' is not exported");
    error.label(name_span(hidden), "'" + item.name + "' is declared here without 'export'");
    const auto* declaration = hidden < entries_.size() ? entries_[hidden].declaration : nullptr;
    if (declaration && !declaration->span.file.empty() && user_source(declaration->span.file)) {
        if (const auto start = source_span(declaration->span.file, declaration->span.offset, 0)) {
            error.suggest("consider exporting it", *start, "export ", Applicability::MaybeIncorrect);
            return;
        }
    }
    error.note("only exported members are visible outside the declaration that contains them");
}

Diagnostic Lowering::duplicate_local(const Span& at, std::string message, SymbolId earlier) const {
    auto error = Diagnostic(at, std::move(message)).with_code("E0301").label("bound again here");
    const auto& first = symbol(earlier);
    if (!first.span.file.empty()) error.label(name_span(earlier), "first bound here");
    return error;
}

// A body that can reach its end without a return. The error points at the
// declared result type, which is what the body fails to produce.
Diagnostic Lowering::missing_return(const Span& at, SymbolId function, const Declaration& declaration) const {
    const auto type = describe(symbol(function).type);
    const bool typed = declaration.type && !declaration.type->span.file.empty();
    auto error = Diagnostic(typed ? declaration.type->span : at, "function may exit without returning " + type)
        .with_code("E0405").label("the function must return " + type + " on every path");
    if (name_spans_.contains(function)) error.label(name_span(function), "in this function");
    error.note("a path through the body ends without 'return' or a trap");
    return error;
}

// A match on an enum without a wildcard arm that leaves variants out. The
// suggestion adds an arm per variant before the closing brace when that
// brace is on a line of its own after a complete arm.
Diagnostic Lowering::non_exhaustive(const Statement& stmt, const std::vector<SymbolId>& missing,
                                    bool produces_value) const {
    std::string names;
    for (std::size_t i = 0; i < missing.size(); ++i)
        names += (i == 0 ? "'" : i + 1 == missing.size() ? " and '" : ", '") + symbol(missing[i]).name + "'";
    auto error = Diagnostic(Span{stmt.span.file, stmt.span.line, stmt.span.column, stmt.span.offset, 5},
                            "non-exhaustive match, missing variant '" + symbol(missing.front()).name + "'")
        .with_code("E0410").label(names + (missing.size() == 1 ? " is" : " are") + " not covered");
    error.note("a match without a '_' arm needs an arm for every variant");
    std::string qualifier;
    for (const auto& arm : stmt.arms) {
        if (const auto dot = arm.variant.rfind('.'); arm.variant != "_" && dot != std::string::npos) {
            qualifier = arm.variant.substr(0, dot + 1);
            break;
        }
    }
    const auto close = source_span(stmt.span.file, stmt.span.offset + stmt.span.length - 1, 1);
    const auto file = SourceMap::global().find(stmt.span.file);
    if (!close || !file || !user_source(stmt.span.file) || source_text(*close) != "}" || stmt.arms.empty())
        return error;
    const auto& text = file->text();
    const auto line_start = file->line_start(close->line - 1);
    const auto indent = text.substr(line_start, close->offset - line_start);
    if (indent.find_first_not_of(" \t") != std::string::npos) return error;
    auto before = line_start;
    while (before > 0 && std::string_view(" \t\r\n").find(text[before - 1]) != std::string_view::npos) --before;
    if (before == 0 || (text[before - 1] != ',' && text[before - 1] != '{')) return error;
    const auto arm_indent = std::string(stmt.arms.front().span.column - 1, ' ');
    std::string arms;
    for (const auto variant : missing) {
        std::string pattern = qualifier + symbol(variant).name;
        const auto& item = symbol(variant);
        if (!item.payload_types.empty()) {
            std::string fields;
            for (std::size_t i = 0; i < item.payload_types.size(); ++i)
                fields += (i == 0 ? "" : ", ") + (item.payload_names.empty() ? std::string("_") : item.payload_names[i]);
            pattern += item.payload_names.empty() ? "(" + fields + ")" : " { " + fields + " }";
        }
        arms += arm_indent + pattern + (produces_value ? " => <value>,\n" : " => {},\n");
    }
    error.suggest(missing.size() == 1 ? "add an arm for it" : "add an arm for each missing variant",
                  *source_span(stmt.span.file, line_start, 0),
                  arms, Applicability::HasPlaceholders);
    return error;
}

SymbolId Lowering::add(SymbolKind kind, std::string name, const Span& span, SymbolId owner) {
    auto id = program_.symbols.size();
    IrSymbol entry{};
    entry.kind = kind;
    entry.name = std::move(name);
    entry.span = span;
    entry.owner = owner;
    entry.type = void_type;
    program_.symbols.push_back(std::move(entry));
    entries_.emplace_back();
    return id;
}

SymbolId Lowering::function_branch(const Declaration& decl, SymbolId owner, std::string name) {
    const auto id = add(SymbolKind::Function, std::move(name), decl.span, owner);
    record_names(id, decl);
    entries_[id].declaration = &decl;
    entries_[id].resolution = Resolution::Pending;
    symbol(id).constant = decl.constant;
    symbol(id).exported = decl.exported || symbol(owner).kind == SymbolKind::Interface;
    symbol(id).has_body = decl.has_body;
    return id;
}

Declaration named_factory(const Declaration& binding, const Expr& expression, bool primary) {
    Declaration factory{};
    factory.kind = DeclKind::Function;
    factory.name = binding.name;
    factory.name_span = primary ? binding.name_span : std::optional<Span>{expression.span};
    factory.span = primary ? binding.span : expression.span;
    factory.type = TypeSyntax{expression.span, "[html View]", {}, {}};
    factory.parameters = expression.html_factory->parameters;
    factory.initializer = expression;
    factory.constant = binding.constant;
    factory.exported = binding.exported;
    factory.override_member = binding.override_member;
    factory.static_member = binding.static_member;
    factory.has_body = true;
    if (primary) {
        factory.tags = binding.tags;
        for (const auto& alternative : expression.html_factory->overloads)
            factory.overloads.push_back(named_factory(binding, alternative, false));
    }
    return factory;
}

// An import statement stands at file level or directly in a module body
// (Modules.md, Imports): not in a class, interface, record or singleton
// body, nor in a block.
Diagnostic Lowering::misplaced_import(const Declaration& decl, std::string_view where) const {
    return Diagnostic(decl.span, "an import statement cannot stand in " + std::string(where)).with_code("E0704")
        .label("import statement here")
        .help("move it to the top of the file, or into a module body; an import binds a name for the whole file "
              "or module");
}

SymbolId Lowering::declare(const Declaration& decl, SymbolId owner, SymbolKind kind, std::string instance) {
    if (decl.comptime && decl.kind != DeclKind::Binding && decl.kind != DeclKind::Function)
        throw Diagnostic(decl.span, "comptime requires a value or function").with_code("E1501");
    if (decl.import_form != Declaration::ImportForm::None && symbol(owner).kind != SymbolKind::Module &&
        symbol(owner).kind != SymbolKind::File)
        throw misplaced_import(decl, symbol(owner).kind == SymbolKind::Interface ? "an interface body"
                                     : entries_[owner].declaration && entries_[owner].declaration->record
                                         ? "a record body"
                                     : entries_[owner].declaration && entries_[owner].declaration->singleton
                                         ? "a singleton body" : "a class body");
    if (decl.kind == DeclKind::Law || decl.kind == DeclKind::LawProof) {
        const auto& syntax = *decl.law;
        if (syntax.override_word || decl.override_member)
            throw Diagnostic(syntax.override_word.value_or(decl.span), "a law statement cannot be overridden")
                .with_code("E1405").help("supply a proof with 'proof let'");
        if (syntax.invariant) {
            if (symbol(owner).kind != SymbolKind::Class || decl.static_member ||
                (entries_[owner].declaration && entries_[owner].declaration->record))
                throw Diagnostic(*syntax.invariant, "an invariant belongs to a class instance").with_code("E1409");
            if (!decl.generics.empty() || !decl.tags.empty())
                throw Diagnostic(*syntax.invariant, "an invariant cannot take type parameters or tags").with_code("E1409");
        } else if (symbol(owner).kind != SymbolKind::Module)
            throw Diagnostic(syntax.keyword, "Phase 1 supports laws inside modules; class, interface and file laws are deferred")
                .with_code("E1421");
        if (decl.kind == DeclKind::LawProof) {
            if (!decl.tags.empty())
                throw Diagnostic(decl.span, "place a tag on the law declaration, not its proof").with_code("E1409");
            law_fulfillments_.emplace_back(owner, &decl);
            return no_symbol;
        }
    }
    if (accessor_override_syntax(decl) && symbol(owner).kind == SymbolKind::Class)
        return declare_accessor_override(decl, owner);
    if (decl.static_member && decl.kind == DeclKind::Function && !decl.has_body &&
        symbol(owner).kind == SymbolKind::Interface)
        check_static_requirement_syntax(decl);
    if (decl.record) check_record_syntax(decl);
    if (!decl.accessors.empty()) check_accessor_member(decl, owner);
    if (decl.name == "_" && kind != SymbolKind::Variant) {
        if (decl.kind != DeclKind::Binding || decl.exported || decl.override_member ||
            decl.static_member || !decl.initializer ||
            (symbol(owner).kind != SymbolKind::File && symbol(owner).kind != SymbolKind::Module))
            throw Diagnostic(decl.span, "'_' requires a value initializer and does not declare a member")
                .with_code("E0310");
        return no_symbol;
    }
    if (decl.kind == DeclKind::Binding && !decl.last && !decl.type && decl.accessors.empty() &&
        decl.initializer && decl.initializer->html_factory && !decl.initializer->html_factory->retained) {
        named_html_.push_back(named_factory(decl, *decl.initializer, true));
        return declare(named_html_.back(), owner, kind);
    }
    switch (decl.kind) {
    case DeclKind::Module: kind = SymbolKind::Module; break;
    case DeclKind::Class: kind = SymbolKind::Class; break;
    case DeclKind::Interface: kind = SymbolKind::Interface; break;
    case DeclKind::Function: kind = SymbolKind::Function; break;
    case DeclKind::Enum: kind = SymbolKind::Enum; break;
    case DeclKind::Law: kind = SymbolKind::Law; break;
    case DeclKind::LawProof: return no_symbol;
    case DeclKind::Binding: break;
    }
    if (decl.kind == DeclKind::Class || decl.kind == DeclKind::Interface || decl.kind == DeclKind::Enum ||
        decl.kind == DeclKind::Module || (decl.initializer && decl.initializer->kind == ExprKind::Import))
        reserve_type_name(decl.name, decl.name_span.value_or(decl.span), "type, module or alias",
                          decl.kind == DeclKind::Class || decl.kind == DeclKind::Interface ||
                              decl.kind == DeclKind::Enum);
    const auto lexical = owner;
    if (decl.static_member) {
        if (!class_or_interface(symbol(owner).kind) || decl.override_member || decl.promote_import ||
            decl.kind == DeclKind::Module || decl.name == "init" || decl.name == "deinit")
            throw Diagnostic(decl.span, "static requires a non-override class or interface member").with_code("E0501");
        owner = static_scope(owner);
        if (kind == SymbolKind::Field) kind = SymbolKind::Global;
    }
    const auto& name = instance.empty() ? decl.name : instance;
    auto id = add(kind, name, decl.span, owner);
    record_names(id, decl);
    if (decl.mut_word) declare_mut_method(id, decl, lexical);
    if (const auto [earlier, added] = entries_[lexical].names.emplace(name, id); !added) {
        auto error = Diagnostic(decl.name_span.value_or(decl.span), "duplicate declaration of '" + decl.name + "'")
            .with_code("E0302")
            .label("'" + decl.name + "' is declared again here")
            .label(name_span(earlier->second), "'" + decl.name + "' is first declared here");
        if (decl.kind == DeclKind::Function && symbol(earlier->second).kind == SymbolKind::Function)
            error.help("to overload '" + decl.name + "', write the alternatives in one declaration, "
                       "joined with 'or func'");
        else
            error.help("rename one of them");
        throw error;
    }
    entries_[id].declaration = &decl;
    entries_[id].resolution = Resolution::Pending;
    symbol(id).constant = kind == SymbolKind::Law || decl.constant ||
        (decl.static_member && kind == SymbolKind::Global && symbol(lexical).kind == SymbolKind::Interface);
    symbol(id).exported = decl.exported || symbol(lexical).kind == SymbolKind::Interface;
    symbol(id).has_body = decl.has_body;
    if (kind == SymbolKind::Global && decl.constant && !decl.last && !decl.initializer && decl.type &&
        symbol(lexical).kind == SymbolKind::Module && !symbol(lexical).constant && !decl.static_member) {
        set_attribute(symbol(id), AttributeId::ModuleRequirement, attribute_bool(true));
        // A comptime requirement has no value, so nothing else records that
        // its fulfilment must be comptime: an imported contract keeps this
        // mark (Comptime.md, Module requirements).
        if (decl.comptime) set_attribute(symbol(id), AttributeId::Comptime, attribute_bool(true));
    }
    if (instance.empty() && kind != SymbolKind::Function && !decl.generics.empty() && needs_specialization(decl, id)) {
        save_template(id, decl);
        symbol(id).kind = SymbolKind::Alias;
        symbol(id).type = int32_type;
        entries_[id].resolution = Resolution::Resolved;
        return id;
    }
    if (decl.last && decl.kind == DeclKind::Binding) mark_last_member(id, decl, kind);
    // A field initializer is the field's value at its declaration (reflection's FieldInfo.has_default).
    // The attribute's bool, FieldInfo.default_not_nil, is decided once the value is lowered (absent_default).
    if (kind == SymbolKind::Field && decl.kind == DeclKind::Binding && decl.initializer)
        set_attribute(symbol(id), AttributeId::FieldDefault, attribute_bool(true));
    if (!decl.overloads.empty()) {
        const auto valid_branch = [](const Declaration& branch) {
            return branch.has_body && !branch.host_binding && branch.generics.empty() &&
                std::ranges::none_of(branch.parameters, &Parameter::variadic);
        };
        // A class's conversions may override (check_override).
        if ((decl.override_member && symbol(lexical).kind != SymbolKind::Class) ||
            symbol(lexical).kind == SymbolKind::Interface || !valid_branch(decl)) {
            throw Diagnostic(decl.span, "overloads require implemented, non-generic, fixed-arity functions without .override")
                .with_code("E0433");
        }
        for (const auto& branch : decl.overloads) {
            if (!valid_branch(branch))
                throw Diagnostic(branch.span, "overloads require implemented, non-generic, fixed-arity functions")
                    .with_code("E0433");
            auto name = decl.name == "init" && symbol(lexical).kind == SymbolKind::Class ? decl.name
                : decl.name + "$" + std::to_string(id) + "$" +
                    std::to_string(entries_[id].overloads.size() + 1);
            const auto branch_id = function_branch(branch, owner, std::move(name));
            symbol(branch_id).overload_group = id;
            entries_[id].overloads.push_back(branch_id);
        }
    }
    if (kind == SymbolKind::Module)
        symbol(id).type = {TypeKind::Module, decl.name, id, {}};
    if (decl.singleton) {
        if (symbol(owner).kind != SymbolKind::File && symbol(owner).kind != SymbolKind::Module)
            throw Diagnostic(decl.span, "a singleton must be a file, module, or static class member")
                .with_code("E0511");
        const auto instance = add(SymbolKind::Global, decl.name, decl.span, owner);
        entries_[id].singleton_instance = instance;
        symbol(id).singleton_instance = instance;
        symbol(instance).constant = true;
    }
    if (!decl.accessors.empty()) {
        if (symbol(owner).kind == SymbolKind::Interface) declare_requirement_accessors(decl, id);
        else declare_accessors(decl, id);
    }
    attach_tags(program_, id, tag_target(program_, id), declared_tags(decl, lexical),
                decl.name_span.value_or(decl.span), entries_[id].overloads);
    if (has_tag(symbol(id), TagId::Opaque)) opaque_aliases_ = true;
    if (kind == SymbolKind::Module && symbol(id).constant && has_tag(symbol(id), TagId::Sealed))
        throw Diagnostic(*tag_span(symbol(id), TagId::Sealed), "'sealed' contradicts 'const'").with_code("E0907");
    if (kind == SymbolKind::Law) {
        entries_[id].resolution = Resolution::Resolved;
        law_declarations_.emplace(id, &decl);
    }
    auto member_kind = kind == SymbolKind::Class ? SymbolKind::Field
                     : kind == SymbolKind::Enum ? SymbolKind::Variant
                                                : SymbolKind::Global;
    // A header's constructor is declared after its fields, before the body's
    // members.
    const bool header = kind == SymbolKind::Class && decl.header_open;
    bool header_declared = false;
    for (const auto& child : decl.members) {
        if (header && !header_declared && !child.component) {
            declare_header_constructor(id, decl);
            header_declared = true;
        }
        // A property requirement is a field of its interface, without storage.
        const bool property = kind == SymbolKind::Interface && !child.static_member && property_requirement_syntax(child);
        declare(child, id, property ? SymbolKind::Field : member_kind);
    }
    if (header && !header_declared) declare_header_constructor(id, decl);
    if (decl.record) declare_record(id, decl);
    if (decl.derive) derivations_.push_back(id);
    if (kind == SymbolKind::Module && has_tag(symbol(id), TagId::Injectable)) {
        const auto field = add(SymbolKind::Global, "ContractDigest", decl.span, id);
        if (!entries_[id].names.emplace("ContractDigest", field).second)
            throw Diagnostic(decl.span, ".Injectable supplies the member 'ContractDigest'").with_code("E0302");
        symbol(field).exported = symbol(field).constant = true;
        symbol(field).type = string_type;
        digest_fields_.emplace(id, field);
    }
    return id;
}

bool Lowering::static_member(SymbolId id) const {
    const auto owner = symbol(id).owner;
    return owner != no_symbol && is_static_scope(symbol(owner));
}

SymbolId Lowering::static_scope(SymbolId owner) {
    if (entries_[owner].static_scope != no_symbol) return entries_[owner].static_scope;
    const auto scope = add(SymbolKind::Module, static_scope_name, symbol(owner).span, owner);
    symbol(scope).type = {TypeKind::Module, static_scope_name, scope, {}};
    entries_[owner].static_scope = scope;
    return scope;
}

SymbolId Lowering::root_class() {
    if (root_class_ != no_symbol) return root_class_;
    Span span;
    span.file = "<class>";
    root_class_ = add(SymbolKind::Class, "$class", span);
    const IrType root{TypeKind::Object, "class", root_class_, {}};
    symbol(root_class_).type = root;
    const auto make_method = [&](std::string name, const IrType& result, IrOp operation) {
        const auto method = add(SymbolKind::Function, std::move(name), span, root_class_);
        entries_[root_class_].names.emplace(symbol(method).name, method);
        symbol(method).type = result;
        symbol(method).exported = true;
        symbol(method).has_body = true;
        auto value = node(operation, span, result);
        auto self = node(IrOp::Receiver, span, root);
        self.symbol = root_class_;
        value.operands.push_back(std::move(self));
        if (operation == IrOp::Binary) {
            const auto other = add(SymbolKind::Parameter, "other", span, method);
            symbol(other).type = root;
            symbol(method).parameters.push_back(other);
            auto load = node(IrOp::Load, span, root);
            load.symbol = other;
            value.text = "==";
            value.operands.push_back(std::move(load));
        }
        auto ret = node(IrOp::Return, span);
        ret.operands.push_back(std::move(value));
        program_.bodies.push_back({method, {std::move(ret)}});
    };
    make_method("equals", bool_type, IrOp::Binary);
    make_method("hash_code", uint32_type, IrOp::ClassHash);
    make_method("to_string", string_type, IrOp::ClassText);
    return root_class_;
}

bool Lowering::class_reference(const IrType& type) const {
    return receiver_type(type).kind == TypeKind::Object && !is_primitive_reference(receiver_type(type));
}

SymbolId Lowering::resolve_import(const Expr& expr) {
    if (expr.text.ends_with(".*"))
        throw Diagnostic(expr.span, "a wildcard import promotes; write 'import * from' and the path").with_code("E0704");
    auto source = std::ranges::find(*files_, expr.span.file, &ParsedFile::file);
    if (source == files_->end()) throw Diagnostic(expr.span, "cannot locate importing file").with_code("E0899");
    auto import = std::ranges::find_if(source->imports, [&](const ResolvedImport& import) {
        return import.name == expr.text && import.artifact_path == expr.import_path.value_or("");
    });
    if (import == source->imports.end()) {
        // The built-in SysIo and Test modules were retired in favor of the
        // standard library (Stdlib.md section 4.6); name their replacements.
        if (expr.text == "SysIo")
            throw Diagnostic(expr.span, "cannot resolve import 'SysIo': the built-in SysIo module was removed; "
                                        "use Std.Io.Console and Std.Program").with_code("E0701");
        if (expr.text == "Test")
            throw Diagnostic(expr.span, "cannot resolve import 'Test': the built-in Test module was removed; "
                                        "use Std.Test").with_code("E0701");
        throw Diagnostic(expr.span, "cannot resolve import '" + expr.text + "'").with_code("E0701");
    }
    auto result = resolve_import_target(*import, expr.span);
    resolve(result);
    check_tagged_use(program_, result, expr.span, file_ids_[static_cast<std::size_t>(source - files_->begin())]);
    return result;
}

SymbolId Lowering::resolve_import_target(const ResolvedImport& import, const Span& span) const {
    if (import.artifact) {
        const auto linked = linked_modules_.find({import.file, import.target_module});
        if (linked != linked_modules_.end()) return linked->second;
        throw Diagnostic(span, "cannot link module from '" + import.file + "'").with_code("E0899");
    }
    auto target_file = std::ranges::find(*files_, import.file, &ParsedFile::file);
    SymbolId file;
    if (target_file != files_->end()) {
        file = file_ids_[static_cast<std::size_t>(target_file - files_->begin())];
    } else if (const auto linked = linked_files_.find(import.file); linked != linked_files_.end()) {
        file = linked->second;
    } else {
        throw Diagnostic(span, "cannot load source file for import '" + import.name + "'").with_code("E0899");
    }
    auto name = import.name.ends_with(".*") ? import.target_module
        : import.name.substr(import.name.find_last_of('.') + 1);
    if (name.empty())
        throw Diagnostic(span, "imported file '" + import.file + "' must declare a module matching its name")
            .with_code("E0705");
    auto result = own_member(file, name);
    if (result == no_symbol || symbol(result).kind != SymbolKind::Module)
        throw Diagnostic(span, "imported file must declare module '" + name + "'").with_code("E0705");
    if (application_.target == ApplicationTarget::Web && !application_.package_roots.empty() &&
        symbol(file).library_path.empty()) {
        const auto inside = [&](const std::string& path) {
            return std::ranges::any_of(application_.package_roots, [&](const auto& root) {
                return path.starts_with(root + "/") || path.starts_with(root + "\\");
            });
        };
        if (inside(span.file) && !inside(symbol(file).name) && !has_tag(symbol(result), TagId::Server) &&
            !has_tag(symbol(result), TagId::Bridge))
            throw Diagnostic(span, "module '" + import.name + "' is outside the web package closure and is not "
                             "a .Server or .Bridge module").with_code("E1030");
    }
    return result;
}

void Lowering::prepare_promotions(const Declaration& decl, SymbolId owner) {
    if (decl.promote_import || (decl.name == "_" && decl.initializer && decl.initializer->kind == ExprKind::Import)) {
        if (symbol(owner).kind != SymbolKind::Module && symbol(owner).kind != SymbolKind::File)
            throw Diagnostic(decl.span, "promoted and discarded imports require a file or module binding")
                .with_code("E0704");
        if (decl.type || decl.exported || !decl.initializer || decl.initializer->kind != ExprKind::Import)
            throw Diagnostic(decl.span, "a promoting import takes no type or 'export'").with_code("E0704");
        const auto& expr = *decl.initializer;
        if (expr.text.ends_with(".*") && ((!decl.promote_import && decl.import_items.empty()) || decl.name != "_"))
            throw Diagnostic(expr.span, "a wildcard import promotes; write 'import * from' and the path").with_code("E0704");
        const auto source = std::ranges::find(*files_, expr.span.file, &ParsedFile::file);
        if (source == files_->end()) throw Diagnostic(expr.span, "cannot locate importing file").with_code("E0899");
        bool found = false;
        for (const auto& import : source->imports) {
            if (import.name != expr.text || import.artifact_path != expr.import_path.value_or("")) continue;
            found = true;
            const auto target = resolve_import_target(import, expr.span);
            check_tagged_use(program_, target, expr.span, owner);
            // `import extensions from M;` enables the set and binds nothing,
            // as the `let.extensions` alias beside it did not.
            if (decl.import_form == Declaration::ImportForm::Extensions) {
                entries_[owner].extension_modules.emplace_back(target, decl.span);
                continue;
            }
            if (decl.promote_import) entries_[owner].promoted_modules.push_back(target);
            for (const auto& item : decl.import_items) {
                auto& entry = entries_[owner];
                entry.promoted_by_name[item.alias].push_back(entry.promoted_names.size());
                entry.promoted_by_item[&item].push_back(entry.promoted_names.size());
                entry.promoted_names.push_back({item.alias, target, item.name, &item});
            }
            if (decl.name == "_") {
                const auto dependency = add(SymbolKind::Import, "$import", decl.span, owner);
                symbol(dependency).type = symbol(target).type;
            }
        }
        if (!found) throw Diagnostic(expr.span, "cannot resolve import '" + expr.text + "'").with_code("E0701");
    }
    if (!decl.members.empty()) {
        const auto id = own_member(owner, decl.name);
        for (const auto& child : decl.members) prepare_promotions(child, id);
    }
}

// `import { A, B as C } from M;`: every listed name is an export of M, or of
// one of the modules under a `.*` prefix (E0711).
void Lowering::check_import_items(const Declaration& decl, SymbolId owner) {
    for (const auto& item : decl.import_items) {
        std::vector<SymbolId> modules;
        if (const auto found = entries_[owner].promoted_by_item.find(&item);
            found != entries_[owner].promoted_by_item.end())
            for (const auto index : found->second) {
                work::add(work::Count::ImportNamesRead);
                modules.push_back(entries_[owner].promoted_names[index].module);
            }
        bool exported = false;
        bool hidden = false;
        for (const auto module : modules) {
            if (entries_[module].resolution == Resolution::Pending && entries_[module].declaration &&
                entries_[module].declaration->base)
                resolve(module);
            const auto found_member = member(module, item.name, true);
            exported = exported || found_member != no_symbol;
            hidden = hidden || own_member(module, item.name) != no_symbol;
            // An item that binds a type takes no built-in type name (E0589);
            // one that binds a module, a function or a value may.
            if (found_member == no_symbol || item.alias == item.name) continue;
            if (entries_[found_member].resolution == Resolution::Pending && entries_[found_member].declaration &&
                entries_[found_member].declaration->kind == DeclKind::Binding)
                resolve(found_member);
            const auto kind = symbol(found_member).kind;
            if (class_or_interface(kind) || kind == SymbolKind::Enum || kind == SymbolKind::Alias)
                reserve_type_name(item.alias, item.alias_span, "import of a type");
        }
        if (exported) continue;
        // The retired class (E0587): the item goes, and a use of its name
        // is reported where lowering meets it (find).
        if (item.name == "Character" &&
            std::ranges::any_of(modules, [&](SymbolId module) { return is_companion_of(program_, module, char_type); })) {
            retired_character_import(decl, item);
            continue;
        }
        // The exports a suggestion may name, read only for the error.
        std::vector<std::string> names;
        for (const auto module : modules)
            for (const auto& [name, id] : entries_[module].names)
                if (symbol(id).exported && name.find('$') == std::string::npos) names.push_back(name);
        const auto& expr = *decl.initializer;
        const auto from = expr.import_path ? "\"" + *expr.import_path + "\"" + (expr.text.empty() ? "" : "." + expr.text)
                                           : expr.text;
        auto error = Diagnostic(item.name_span, "'" + item.name + "' is not exported by " + from).with_code("E0711")
            .label(hidden ? "a member that is not exported" : "no export of this name");
        suggest_name(error, item.name_span, item.name, names, "an export");
        error.help("list only names that the module exports, or import the module and reach the member through it");
        throw error;
    }
}

SymbolId Lowering::own_member(SymbolId owner, std::string_view name) const {
    auto it = entries_[owner].names.find(name);
    return it == entries_[owner].names.end() ? no_symbol : it->second;
}

SymbolId Lowering::member(SymbolId owner, std::string_view name, bool exported) const {
    for (auto scope = owner; scope != no_symbol; scope = symbol(scope).base) {
        auto id = own_member(scope, name);
        if (id != no_symbol && (!exported || symbol(id).exported)) return id;
        exported = true;
    }
    return no_symbol;
}

SymbolId Lowering::value_member(const IrType& receiver, std::string_view name, bool exported) const {
    const auto views = nominal_views(program_, receiver);
    for (const auto& view : views) {
        if (view.kind == TypeKind::Object && symbol(view.symbol).kind == SymbolKind::Class) {
            if (const auto id = member(view.symbol, name, exported); id != no_symbol) return id;
        }
    }
    for (const auto& view : views) {
        if (view.kind == TypeKind::Object && symbol(view.symbol).kind == SymbolKind::Interface) {
            const auto id = own_member(view.symbol, name);
            if (id != no_symbol && !(static_member(id) && symbol(id).kind == SymbolKind::Function))
                return id;
        }
    }
    return no_symbol;
}

// Every name written without a receiver is resolved here, so this is where a
// member with a reserved name is seen reached by its bare name (E0284).
SymbolId Lowering::find(std::string_view name, const Context& context, const Span& span,
                        SymbolId* promoted_receiver) {
    const auto id = find_unrecorded(name, context, span, promoted_receiver);
    if (id != no_symbol && reserved_name(name)) record_bare_member_use(id, context, span);
    return id;
}

SymbolId Lowering::find_unrecorded(std::string_view name, const Context& context, const Span& span,
                                   SymbolId* promoted_receiver) {
    for (auto it = context.scopes.rbegin(); it != context.scopes.rend(); ++it) {
        if (auto local = it->find(name); local != it->end()) return local->second;
    }
    if (context.closure) return find_unrecorded(name, context.closure->enclosing, span, promoted_receiver);
    bool static_context = false;
    for (auto scope = context.owner; scope != no_symbol; scope = symbol(scope).owner) {
        static_context |= is_static_scope(symbol(scope));
        if (auto id = member(scope, name, false); id != no_symbol) {
            if (static_context && symbol(id).kind == SymbolKind::TypeParameter && class_or_interface(symbol(scope).kind) &&
                scope != requirement_scope_)
                throw Diagnostic(span, "static member cannot use an enclosing class type parameter").with_code("E0501");
            return id;
        }
        if (class_or_interface(symbol(scope).kind)) {
            if (auto id = value_member(symbol(scope).type, name, true); id != no_symbol) return id;
        }
        for (auto base = symbol(scope).base; base != no_symbol; base = symbol(base).base) {
            if (symbol(base).name == name) return base;
        }
    }
    for (auto scope = context.owner; scope != no_symbol; scope = symbol(scope).owner) {
        SymbolId result = no_symbol;
        SymbolId source = no_symbol;
        // Resolving a module can grow the symbol table and invalidate the entries.
        const auto promoted = entries_[scope].promoted_modules;
        // The names `import { ... } from M;` binds, then every export of the
        // modules `import * from M;` promotes; a name two modules give is
        // ambiguous either way.
        std::vector<std::pair<SymbolId, std::string>> sources;
        if (const auto found = entries_[scope].promoted_by_name.find(name);
            found != entries_[scope].promoted_by_name.end())
            for (const auto index : found->second) {
                work::add(work::Count::ImportNamesRead);
                const auto& selected = entries_[scope].promoted_names[index];
                sources.emplace_back(selected.module, selected.member);
            }
        for (auto module : promoted) sources.emplace_back(module, std::string(name));
        for (const auto& [module, exported] : sources) {
            if (entries_[module].resolution == Resolution::Pending && entries_[module].declaration->base)
                resolve(module);
            auto candidate = member(module, exported, true);
            // The retired class reaches E0587 through an import too.
            if (candidate == no_symbol && exported == "Character" && is_companion_of(program_, module, char_type))
                candidate = retired_character(module, span, std::string(name));
            // A module seen again gives the same member; a listed name that
            // reaches another member of it is a second meaning.
            if (candidate == no_symbol || (module == source && candidate == result)) continue;
            if (result != no_symbol)
                throw Diagnostic(span, "ambiguous promoted name '" + std::string(name) + "'").with_code("E0307");
            result = candidate;
            source = module;
        }
        if (result != no_symbol) {
            if (promoted_receiver) *promoted_receiver = source;
            return result;
        }
    }
    return no_symbol;
}

bool Lowering::inside(SymbolId scope, SymbolId owner) const {
    for (; scope != no_symbol; scope = symbol(scope).owner) {
        if (scope == owner) return true;
    }
    return false;
}

SymbolId Lowering::qualified(const std::string& name, const Span& span, const Context& context, bool nominal_type) {
    const auto parts = components(name);
    auto id = find(parts.front(), context, span);
    if (id == no_symbol) {
        auto error = Diagnostic(span, "unknown name '" + parts.front() + "'").with_code("E0304")
            .label("not found in this scope");
        suggest_name(error, Span{span.file, span.line, span.column, span.offset, parts.front().size()}, parts.front(),
                     visible_names(context), "a binding");
        throw error;
    }
    for (std::size_t i = 1; i < parts.size(); ++i) {
        resolve(id);
        auto kind = symbol(id).kind;
        if (kind == SymbolKind::Import) {
            id = symbol(id).type.symbol;
        } else if (kind == SymbolKind::Alias && symbol(id).type.kind == TypeKind::Enum) {
            id = symbol(id).type.symbol;
        } else if (kind != SymbolKind::Module && !class_or_interface(kind) &&
                   kind != SymbolKind::Enum) {
            throw Diagnostic(span, "'" + parts[i - 1] + "' is not a namespace").with_code("E0308");
        }
        const auto owner = id;
        const bool outside = !inside(lexical_owner(context), owner);
        id = member(owner, parts[i], outside);
        if (id == no_symbol && i + 1 == parts.size() && parts[i] == "Character" &&
            is_companion_of(program_, owner, char_type))
            return retired_character(owner, span, name);
        if (id == no_symbol) {
            auto error = Diagnostic(span, "unknown or inaccessible name '" + name + "'").with_code("E0304")
                .arg("kind", "name").arg("name", parts[i]).arg("owner", symbol(owner).name);
            if (const auto hidden = member(owner, parts[i], false); hidden != no_symbol) {
                not_exported(error, hidden);
            } else {
                error.label("'" + symbol(owner).name + "' has no member '" + parts[i] + "'");
                std::size_t prefix = 0;
                for (std::size_t j = 0; j < i; ++j) prefix += parts[j].size() + 1;
                if (span.length >= prefix + parts[i].size())
                    suggest_name(error, Span{span.file, span.line, span.column, span.offset + prefix, parts[i].size()},
                                 parts[i], member_names(symbol(owner).type, outside), "a member");
            }
            throw error;
        }
    }
    if (!(nominal_type && (symbol(id).kind == SymbolKind::Enum || class_or_interface(symbol(id).kind)) &&
          entries_[id].resolution == Resolution::Resolving)) resolve(id);
    check_tagged_use(program_, id, span, lexical_owner(context), [&](std::string_view other) {
        SpeculativeDiagnostics lookup;
        try { return find(other, context, span); } catch (const Diagnostic&) { return no_symbol; }
    });
    return id;
}

#include "lowering_module_parameters.inc"

IrType Lowering::apply_arguments(IrType type, const Substitution& arguments) {
    return substitute(std::move(type), arguments);
}

Substitution Lowering::type_arguments(const std::vector<SymbolId>& params,
                                     const std::vector<TypeSyntax>& args,
                                     const Span& span, const Context& context) {
    if (params.size() != args.size())
        throw Diagnostic(span, "expected " + std::to_string(params.size()) + " type argument(s)").with_code("E0417");
    Substitution result;
    for (std::size_t i = 0; i < args.size(); ++i) {
        IrType actual;
        if (module_parameter(program_, params[i])) {
            const auto provider = named_module(args[i], context);
            require_provider(provider, args[i].span);
            actual = symbol(provider).type;
        } else {
            actual = type(args[i], context);
        }
        if (actual.kind == TypeKind::Void) throw Diagnostic(args[i].span, "void is not a type argument")
            .with_code("E0416");
        if (is_primitive_reference(actual))
            throw Diagnostic(args[i].span, "a primitive reference cannot be a type argument").with_code("E0428");
        if (scope_bound(actual))
            throw Diagnostic(args[i].span, "a value of type " + describe(actual) +
                                           " cannot leave its scope: it cannot be a type argument").with_code("E0605");
        written_type_arguments_.push_back({params[i], actual, args[i].span});
        result.emplace(params[i], std::move(actual));
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        // Copies, not references into program_.symbols: checking a bound by
        // conformance can add symbols, which reallocates the table.
        const auto name = symbol(params[i]).name;
        const auto declared_bound = symbol(params[i]).bound;
        const auto additional_bounds = symbol(params[i]).additional_bounds;
        const auto check = [&](const IrType& declared) {
            const auto bound = substitute(declared, result);
            const auto& actual = result.at(params[i]);
            if (!satisfies_bound(program_, actual, bound) &&
                !satisfies_by_conformance(actual, bound, args[i].span, context)) {
                auto error = Diagnostic(args[i].span, "type argument " + describe(actual) +
                                                      " does not satisfy the bound " + describe(bound) +
                                                      " of type parameter '" + name + "'")
                    .with_code("E0418");
                if (actual.kind == TypeKind::Char)
                    error.note("a char is Ordered<char>, not Comparable<char>: bound the parameter with Ordered");
                throw error;
            }
        };
        if (declared_bound) check(*declared_bound);
        for (const auto& bound : additional_bounds) check(bound);
    }
    return result;
}

IrType Lowering::type(const TypeSyntax& syntax, const Context& context) {
    return written_type(syntax, context);
}

IrType Lowering::written_type(const TypeSyntax& syntax, const Context& context) {
    const Nest nest(*this, syntax.span);
    if (syntax.name == "type")
        throw Diagnostic(syntax.span, "type is available only at compile time").with_code("E1504");
    if (syntax.value_argument || syntax.name.empty())
        throw Diagnostic(syntax.span, "expected a type argument, found a value").with_code("E0417");
    // `Comparable<Character>`: a char is Ordered, not Comparable<char>.
    if (!syntax.arguments.empty() && (syntax.name == "Comparable" || syntax.name.ends_with(".Comparable"))) {
        for (const auto& argument : syntax.arguments)
            if (names_retired_character(argument, context))
                decline_retired_character(argument.span, "a char does not satisfy Comparable<T>; it is Ordered, so "
                                                         "bound or convert to Ordered<char> instead");
    }
    if (syntax.name == "[html View]") return html_view_type(syntax.span, context);
    IrType result;
    if (syntax.name == "table" && !syntax.arguments.empty()) {
        result = table_type(syntax.arguments, syntax.span, context);
    } else if (syntax.name == "[tuple]") {
        result = {TypeKind::Tuple, {}, no_symbol, {}};
        for (const auto& part : syntax.arguments) {
            auto element = type(part, context);
            if (element.kind == TypeKind::Void)
                throw Diagnostic(part.span, "a tuple element cannot have type void").with_code("E0416");
            result.arguments.push_back(std::move(element));
        }
    } else if (syntax.name == "[generator]") {
        // A generator's result (docs/design/Lifetime030.md): Sequence<T>.
        result = generator_sequence(type(syntax.arguments.front(), context), syntax.span, context);
    } else if (syntax.name == "[function]") {
        std::vector<IrType> signature;
        for (const auto& part : syntax.arguments) signature.push_back(type(part, context));
        result = callable_type(std::move(signature), syntax.span);
    } else if (syntax.record_fields) {
        result = anonymous_record_type(syntax, context);
    } else if (syntax.anonymous) {
        // The parser reports every anonymous class (E0298).
        throw Diagnostic(syntax.span, "the anonymous class is retired").with_code("E0298");
    } else if (syntax.name == "class") {
        result = symbol(root_class()).type;
    } else if (syntax.name == "module") {
        const auto base = named_module(syntax.arguments.front(), context);
        if (base == no_symbol || symbol(base).kind != SymbolKind::Module || !symbol(base).generics.empty())
            throw Diagnostic(syntax.span, "a module handle needs a module as its bound").with_code("E0421");
        result = {TypeKind::ModuleHandle, "module<" + symbol(base).name + ">", base, {}};
    } else if (auto projection = associated_projection(syntax, context)) {
        result = std::move(*projection);
    } else if (auto builtin = primitive(syntax.name)) {
        if (!syntax.arguments.empty()) throw Diagnostic(syntax.span, "builtin type takes no arguments")
            .with_code("E0417");
        result = *builtin;
    } else if (syntax.name == "List") {
        // The parser makes `List<T>` the element type with a list suffix;
        // what reaches here is `List` with another number of arguments or
        // with a reference argument (Collections.md).
        if (syntax.arguments.size() != 1)
            throw Diagnostic(syntax.span, "List takes one type argument, its element type").with_code("E0417")
                .help("write 'List<T>', such as 'List<int>'");
        throw Diagnostic(syntax.arguments.front().span, "a primitive reference cannot be a type argument")
            .with_code("E0428");
    } else {
        auto id = qualified(syntax.name, syntax.span, context, true);
        if (module_parameter(program_, id))
            throw Diagnostic(syntax.span, "'" + syntax.name + "' names a module parameter, not a type")
                .with_code("E0421");
        const bool named_instance = templates_.contains(id) && symbol(id).kind == SymbolKind::Alias;
        if (named_instance) id = specialize_type(id, syntax.arguments, syntax.span, context);
        // The unparameterized Router retains its existing imperative API.
        // Router<E> uses the checked page codecs instead of runtime patterns.
        if (symbol(id).name == "Router" && !syntax.arguments.empty()) {
            const auto file = source_file(program_, id);
            if (file != no_symbol && symbol(file).library_path == "std/ui/routing.nra") {
                id = own_member(symbol(id).owner, "PageRouter");
                if (id == no_symbol)
                    throw Diagnostic(syntax.span, "Std.Ui.Routing requires PageRouter").with_code("E0899");
                resolve(id);
            }
        }
        auto kind = symbol(id).kind;
        if (!class_or_interface(kind) && kind != SymbolKind::Alias &&
            kind != SymbolKind::Enum && kind != SymbolKind::TypeParameter) {
            throw Diagnostic(syntax.span, "'" + syntax.name + "' is not a type").with_code("E0421");
        }
        const auto params = symbol(id).generics;
        if (entries_[id].resolution == Resolution::Resolving && kind == SymbolKind::Enum &&
            params.size() != entries_[id].declaration->generics.size())
            throw Diagnostic(syntax.span, "recursive reference in an enum's type parameter bounds").with_code("E0421");
        if (named_instance) {
            result = symbol(id).type;
        } else {
            auto replacements = type_arguments(params, syntax.arguments, syntax.span, context);
            result = apply_arguments(kind == SymbolKind::Alias ? alias_type(id) : symbol(id).type, replacements);
        }
        if (context.function != no_symbol) result = visible_type(std::move(result), lexical_owner(context));
    }
    // Each optional layer is one level of the type (E0810), as a written
    // `Optional<...>` is.
    std::deque<Nest> layers;
    for (std::size_t i = 0; i < syntax.suffixes.size(); ++i) {
        const auto suffix = syntax.suffixes[i];
        if (suffix == TypeSuffix::Optional) {
            const auto& at = i < syntax.suffix_spans.size() ? syntax.suffix_spans[i] : syntax.span;
            layers.emplace_back(*this, at);
            result = optional_type(std::move(result), at, context);
            continue;
        }
        if (result.kind == TypeKind::Void)
            throw Diagnostic(syntax.span, "void is not a collection element type").with_code("E0416");
        result = collection_type(suffix == TypeSuffix::Array ? TypeKind::Array : TypeKind::List, result);
        if (i < syntax.lengths.size() && syntax.lengths[i]) {
            // In a template's declaration check a length that depends on
            // its inputs is unknown: the array has any length there.
            if (context.abstract) {
                auto probe = context;
                if (depends(*syntax.lengths[i], probe)) continue;
            }
            const auto length = evaluate(*syntax.lengths[i], context, &int32_type);
            if (context.untaken && length.op != IrOp::Integer) continue;
            if (length.op != IrOp::Integer || length.text.starts_with('-'))
                throw Diagnostic(length.span, "array length must be a non-negative comptime int32").with_code("E1506");
            result.name = length.text;
        }
    }
    return syntax.reference ? primitive_reference(result, syntax.span) : result;
}

IrType Lowering::primitive_reference(IrType referent, const Span& span) {
    // A record is borrowed as a primitive is (Types.md, Records): the box
    // holds the record's words. A `char` is one word, as a uint32 is
    // (docs/lang/Types.md, Characters).
    // `&T` of a type parameter has a box of its own in the generic code;
    // specialization gives each instance the box of its type argument, which
    // must then be one of these types.
    const bool record = referent.kind == TypeKind::Record || referent.kind == TypeKind::TypeParameter;
    if (referent.kind != TypeKind::Integer && referent.kind != TypeKind::Float &&
        referent.kind != TypeKind::Bool && referent.kind != TypeKind::String && referent.kind != TypeKind::Char &&
        !record)
        throw Diagnostic(span, "a primitive reference needs a Boolean, numeric, character, string or record type")
            .with_code("E0428");
    // The type of a box whose referent names a type parameter carries the
    // referent, so that substituting the parameter substitutes the borrow;
    // canonical_borrow then names the box of the substituted referent.
    const auto with_referent = [&](IrType type) {
        if (mentions_type_parameter(referent)) type.arguments = {referent};
        return type;
    };
    if (record) {
        for (const auto& [type, layout] : record_reference_layouts_)
            if (type == referent) return with_referent(symbol(layout).type);
    } else if (const auto found = reference_layouts_.find(referent.name); found != reference_layouts_.end()) {
        return symbol(found->second).type;
    }

    const auto written = record ? describe(referent) : referent.name;
    // Two type parameters may share a name; each box's file is its own.
    const Span built_in{"<reference:" + written +
                        (mentions_type_parameter(referent) ? " " + std::to_string(program_.symbols.size()) : "") + ">"};
    const auto base = root_class();
    const auto file = add(SymbolKind::File, built_in.file, built_in);
    const auto layout = add(SymbolKind::Class, "$reference", built_in, file);
    const IrType type{TypeKind::Object, "&" + written, layout, {}};
    symbol(layout).type = type;
    symbol(layout).base = base;
    if (record) record_reference_layouts_.emplace_back(referent, layout);
    else reference_layouts_.emplace(referent.name, layout);

    const auto field = add(SymbolKind::Field, "$value", built_in, layout);
    symbol(field).type = referent;
    entries_[layout].names.emplace("$value", field);
    const auto initialize = add(SymbolKind::Function, "init", built_in, layout);
    symbol(initialize).has_body = true;
    const auto parameter = add(SymbolKind::Parameter, "$initial", built_in, initialize);
    symbol(parameter).type = referent;
    symbol(initialize).parameters.push_back(parameter);
    auto load = node(IrOp::Load, built_in, referent);
    load.symbol = parameter;
    auto receiver = node(IrOp::Receiver, built_in, type);
    receiver.symbol = layout;
    auto store = node(IrOp::Store, built_in);
    store.operands = {read_reference(std::move(receiver)), std::move(load)};
    program_.bodies.push_back({initialize, {std::move(store)}});

    const auto empty = add(SymbolKind::Function, "init", built_in, layout);
    symbol(empty).has_body = true;
    symbol(empty).overload_group = initialize;
    program_.bodies.push_back({empty, {}});
    return with_referent(type);
}

bool Lowering::mentions_type_parameter(const IrType& type) const {
    return type.kind == TypeKind::TypeParameter || std::ranges::any_of(type.arguments, [&](const IrType& argument) {
        return mentions_type_parameter(argument);
    });
}

// What the borrow `type` holds: the referent its type carries in generic
// code, which substitution keeps current, or its box's `$value`.
IrType Lowering::borrowed_type(const IrType& type) const {
    if (!type.arguments.empty()) return type.arguments.front();
    return symbol(reference_field(type)).type;
}

// The box of what `type` borrows, after a substitution changed its referent.
IrType Lowering::canonical_borrow(const IrType& type, const Span& span) {
    if (!is_primitive_reference(type) || type.arguments.empty()) return type;
    return primitive_reference(type.arguments.front(), span);
}

SymbolId Lowering::reference_field(const IrType& type) const {
    return own_member(type.symbol, "$value");
}

IrNode Lowering::read_reference(IrNode handle) {
    const auto field = reference_field(handle.type);
    auto result = node(IrOp::Field, handle.span, borrowed_type(handle.type));
    result.symbol = field;
    result.operands.push_back(std::move(handle));
    return result;
}

bool Lowering::can_bind_reference(const IrNode& place, const IrType& type) const {
    if (record_view_place(place, type)) return true;
    return place.type == borrowed_type(type) &&
        (place.op == IrOp::Load || place.op == IrOp::Field) && place.symbol != no_symbol &&
        !record_component_place(place) &&
        !symbol(place.symbol).constant && !symbol(place.symbol).name.starts_with("$capture");
}

IrNode Lowering::bind_reference(IrNode place, const IrType& written, const Context* context) {
    const auto type = canonical_borrow(written, place.span);
    if (place.type == type) return place;
    if (record_view_place(place, type)) return bind_record_view(std::move(place), type, context);
    // `&instance` in a `mut` method: the caller's place, which the method
    // already borrows, passed on for the call (Types.md, Records). A lambda
    // does not reach the receiver (E0452).
    if (place.op == IrOp::Receiver && place.type.kind == TypeKind::Record && context && !context->closure &&
        mut_method(context->function) && place.type == borrowed_type(type) &&
        find_attribute(symbol(context->function), AttributeId::FunctionMut)->value.type == type) {
        auto result = node(IrOp::ReferencePlace, place.span, type);
        result.operands.push_back(std::move(place));
        return result;
    }
    if (!can_bind_reference(place, type) && place.op == IrOp::VirtualCall && place.symbol != no_symbol &&
        has_attribute(symbol(place.symbol), AttributeId::AccessorOf))
        accessor_reference(place, type);
    if (!can_bind_reference(place, type)) {
        // An element that is not a record is a place that a borrow does
        // not reach yet (Status.md, Records).
        const auto referent = borrowed_type(type);
        if (place.type == referent && place.op == IrOp::Index)
            throw Diagnostic(place.span, "a borrow of an array or list element that is not a record is not supported yet")
                .with_code("E0428")
                .label(describe(type) + " would borrow this place in place")
                .help("copy the value into a 'let' binding, pass that, and assign the result back");
        throw Diagnostic(place.span, describe(type) + " requires mutable storage of type " +
                                     describe(referent)).with_code("E0428");
    }
    if (place.op == IrOp::Field && place.symbol == reference_field(type))
        return std::move(place.operands.front());
    auto result = node(IrOp::ReferencePlace, place.span, type);
    result.symbol = place.symbol;
    result.operands.push_back(std::move(place));
    return result;
}

// The '&' before an argument, an initializer or a returned value (E0293): a
// note in the sink each time the expression lowers and each time lowering
// binds it as a reference, so a path that lowering abandons drops it.
void note_reference_mark(const Expr& source, bool bound, bool place = true) {
    auto* sink = DiagnosticSink::current();
    if (!sink || !source.reference_mark) return;
    auto typing = Diagnostic(*source.reference_mark, bound ? "the '&' is bound" : "the '&' is reached")
                      .with_code("E0293");
    typing.arg("bound", bound ? "yes" : "no");
    if (!place) typing.arg("computed", "yes");
    typing.arg("place", std::to_string(source.span.offset));
    typing.edit().severity = Severity::Note;
    sink->report(std::move(typing));
}

// A place bound as a reference without '&' in an argument, an initializer,
// a returned value or an arrow body (E0286): a note in the sink, so a path
// that lowering abandons drops it; lower() reports each position once.
void note_missing_reference_mark(const Expr& source) {
    auto* sink = DiagnosticSink::current();
    if (!sink) return;
    auto typing = Diagnostic(source.span, "the place is bound as a reference").with_code("E0286");
    report_typing(*sink, std::move(typing));
}

// A '&' before what is not a place (E0293), which has no fix.
Diagnostic reference_mark_not_place(const Expr& source) {
    return Diagnostic(source.span, "'&' stands before something that is not a place").with_code("E0293")
        .label("a reference reaches a variable or a field");
}

// `place`, lowered from `source`, bound as a reference of type `type`: an
// argument, a '&T' initializer or a returned value. A '&' before what is
// not a place is E0293.
IrNode Lowering::bind_written_reference(const Expr& source, IrNode place, const IrType& type,
                                        const Context* context) {
    if (!source.reference_mark) {
        // A call returns a reference that no place holds; any other value
        // bound here is a place, which '&' marks (E0286).
        const bool place_bound = place.type != type || place.op == IrOp::Load || place.op == IrOp::Field;
        // In a template's watched part a place of the template is a copy the
        // closure holds, which cannot be borrowed. The missing '&' is the
        // error, as where the part runs inline; with '&' the part runs inline.
        if (source.reference_position && place_bound && context && context->closure &&
            has_attribute(symbol(context->function), AttributeId::UiFactory) &&
            place.type == borrowed_type(canonical_borrow(type, place.span)) &&
            !can_bind_reference(place, canonical_borrow(type, place.span))) {
            auto error = Diagnostic(source.span, "a place bound as a reference is written with '&'").with_code("E0286")
                             .label("bound as a reference here");
            if (const auto at = source_span(source.span.file, source.span.offset, 0))
                error.suggest("write '&' before it", {{*at, "&"}}, Applicability::MachineApplicable);
            else
                error.help("write '&' before it");
            throw error;
        }
        auto result = bind_reference(std::move(place), type, context);
        if (source.reference_position && place_bound) note_missing_reference_mark(source);
        return result;
    }
    note_reference_mark(source, true);
    // A reference already: a variable or a field holds it, while a call
    // returns one that no place holds.
    if (place.type == type && place.op != IrOp::Load && place.op != IrOp::Field)
        throw reference_mark_not_place(source);
    try {
        return bind_reference(std::move(place), type, context);
    } catch (const Diagnostic& error) {
        if (error.code() != "E0428" || std::string_view(error.what()).ends_with("is not supported yet")) throw;
        throw reference_mark_not_place(source).note(error.what());
    }
}

bool Lowering::assignable(const IrType& actual, const IrType& expected) const {
    return nominal_assignable(program_, actual, expected);
}

void Lowering::require_type(const IrType& actual, const IrType& expected, const Span& span,
                            const ExpectedOrigin* origin) const {
    if (origin && origin->native_boundary && contains_pointer_type(program_, actual))
        throw Diagnostic(span, "a managed pointer is not a native value in Std.DynamicForeign").with_code("E0403");
    // A record is a value: no class or interface reference holds one (E0596).
    if (actual.kind == TypeKind::Record && expected.kind == TypeKind::Object && !is_primitive_reference(expected)) {
        auto error = Diagnostic(span, "a record is not converted to " + describe(expected)).with_code("E0596")
                         .label(describe(actual) + " is a value, and " + describe(expected) + " is a reference");
        if (origin && !origin->span.file.empty()) error.label(origin->span, origin->text);
        error.help("hold the record in a class field, or take a type parameter bound by the interface");
        throw error;
    }
    if (assignable(actual, expected)) return;
    if ((contains_pointer_type(program_, actual) && contains_native_type(program_, expected)) ||
        (contains_native_type(program_, actual) && contains_pointer_type(program_, expected)))
        throw Diagnostic(span, "managed pointers cannot cross the Std.DynamicForeign boundary").with_code("E0403")
            .label("no conversion between a managed pointer and a native value");
    const auto display = [&](const IrType& type) {
        return opaque_type(type) ? symbol(symbol(type.symbol).owner).name + "." + type.name : describe(type);
    };
    auto error = Diagnostic(span, "expected " + display(expected) + ", got " + display(actual)).with_code("E0403")
        .label("expected " + describe(expected) + ", found " + describe(actual));
    if (actual.kind == TypeKind::Char && class_reference(expected))
        error.note(character_value_note);
    if (origin && !origin->span.file.empty()) error.label(origin->span, origin->text);
    if (const auto* payload = optional_payload(expected); payload && optional_payload(*payload) &&
                                                          *optional_payload(*payload) == actual)
        error.help("a lift adds exactly one optional layer: cast to " + describe(*payload) + " first, 'value as " +
                   describe(*payload) + "'");
    throw error;
}

IrType Lowering::receiver_type(const IrType& type) const {
    if (type.kind == TypeKind::ModuleHandle) return symbol(type.symbol).type;
    if (type.kind == TypeKind::TypeParameter && symbol(type.symbol).bound && type.arguments.empty())
        return receiver_type(*symbol(type.symbol).bound);
    return type;
}

Substitution Lowering::receiver_arguments(const IrType& type, SymbolId owner, SymbolId binding) const {
    auto nominal = receiver_type(type);
    if (nominal.kind == TypeKind::Module)
        return module_arguments(type, owner, binding);
    Substitution result;
    if (owner != no_symbol && nominal.symbol != owner) {
        const auto views = nominal_views(program_, type);
        const auto view = std::ranges::find(views, owner, &IrType::symbol);
        if (view == views.end()) return result;
        nominal = *view;
    }
    if (nominal.kind == TypeKind::Object || nominal.kind == TypeKind::Record) {
        const auto& parameters = symbol(nominal.symbol).generics;
        for (std::size_t i = 0; i < std::min(parameters.size(), nominal.arguments.size()); ++i)
            result.emplace(parameters[i], nominal.arguments[i]);
    }
    return result;
}

SymbolId Lowering::owner_kind(SymbolId id, SymbolKind kind) const {
    for (; id != no_symbol; id = symbol(id).owner) {
        if (symbol(id).kind == kind) return id;
    }
    return no_symbol;
}

Context Lowering::context(SymbolId owner) {
    Context result{owner, no_symbol, no_symbol, 0, {}};
    for (auto id = owner; id != no_symbol; id = symbol(id).owner) {
        if (class_or_interface(symbol(id).kind) || symbol(id).kind == SymbolKind::Module) {
            result.receiver = id;
            break;
        }
    }
    if (!abstract_.empty()) {
        for (auto id = owner; id != no_symbol; id = symbol(id).owner) {
            if (abstract_.contains(id)) {
                result.abstract = result.untaken = result.dependent = true;
                break;
            }
        }
    }
    return result;
}

IrType Lowering::callable_type(std::vector<IrType> signature, const Span& span) {
    for (std::size_t i = 0; i + 1 < signature.size(); ++i) {
        if (signature[i].kind == TypeKind::Void) {
            throw Diagnostic(span, "a function parameter cannot have type void").with_code("E0416");
        }
    }
    return {TypeKind::Callable, "func", no_symbol, std::move(signature)};
}

std::string closure_name_component(std::string_view name, bool library_path = false) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string escaped;
    for (const unsigned char byte : name) {
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
            byte == '_' || byte == '-' || byte == '.' || (library_path && byte == '/')) {
            escaped += static_cast<char>(byte);
        } else {
            escaped += '%';
            escaped += hex[byte >> 4];
            escaped += hex[byte & 15];
        }
    }
    return escaped;
}

std::string Lowering::closure_owner_name(SymbolId owner) const {
    const auto& item = symbol(owner);
    if (item.kind == SymbolKind::File) {
        if (!item.library_path.empty()) return closure_name_component(item.library_path, true);
        const auto name = std::string_view(item.name);
        const auto separator = name.find_last_of("/\\");
        return closure_name_component(separator == std::string_view::npos ? name : name.substr(separator + 1));
    }
    if (item.kind == SymbolKind::Class && item.name.starts_with(stable_closure_prefix))
        return item.name.substr(stable_closure_prefix.size());

    auto name = closure_name_component(item.name);
    if (item.overload_group != no_symbol) {
        const auto& branches = entries_[item.overload_group].overloads;
        const auto index = std::ranges::find(branches, owner) - branches.begin();
        name = closure_name_component(symbol(item.overload_group).name) + "#" + std::to_string(index + 1);
    }
    if (item.owner == no_symbol) return name;
    const auto separator = symbol(item.owner).kind == SymbolKind::File ? "::" : "/";
    return closure_owner_name(item.owner) + separator + name;
}

SymbolId Lowering::closure_layout(const Span& span, const Context& context) {
    const auto owner = closure_owner(context);
    const auto ordinal = ++closure_ordinals_[owner];
    const auto scope = lexical_owner(context);
    const auto file = owner_kind(scope, SymbolKind::File);
    const auto layout = add(SymbolKind::Class, std::string(stable_closure_prefix) + closure_owner_name(owner) +
                                               "$" + std::to_string(ordinal), span, file);
    symbol(layout).type = {TypeKind::Object, symbol(layout).name, layout, {}};
    // A closure body may use any type parameter in lexical scope, including
    // one that appears only in a local annotation or another generic call.
    for (auto owner = scope; owner != no_symbol; owner = symbol(owner).owner) {
        if (is_static_scope(symbol(owner))) break;
        for (const auto parameter : symbol(owner).generics) {
            symbol(layout).generics.push_back(parameter);
            symbol(layout).type.arguments.push_back(symbol(parameter).type);
        }
    }
    return layout;
}

SymbolId Lowering::closure_method(SymbolId layout, const IrType& type, const Span& span,
                                   const std::vector<std::string>& names) {
    const auto method = add(SymbolKind::Function, "$invoke", span, layout);
    entries_[layout].names.emplace("$invoke", method);
    symbol(method).type = type.arguments.back();
    symbol(method).has_body = true;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto parameter = add(SymbolKind::Parameter, names[i], span, method);
        if (!entries_[method].names.emplace(names[i], parameter).second) {
            throw Diagnostic(span, "duplicate parameter '" + names[i] + "'").with_code("E0303");
        }
        symbol(parameter).type = type.arguments[i];
        symbol(method).parameters.push_back(parameter);
    }
    return method;
}

IrNode Lowering::closure_field(SymbolId field, const Span& span) {
    const auto layout = symbol(field).owner;
    auto input = node(IrOp::Receiver, span, symbol(layout).type);
    input.symbol = layout;
    auto result = node(IrOp::Field, span, symbol(field).type);
    result.symbol = field;
    result.operands.push_back(std::move(input));
    return result;
}

IrNode Lowering::capture(ClosureEnvironment& environment, SymbolId key, IrNode input, const Span& span) {
    if (const auto found = environment.fields.find(key); found != environment.fields.end()) {
        return closure_field(found->second, span);
    }
    if (scope_bound(input.type, false))
        throw Diagnostic(span, "a value of type " + describe(input.type) +
                               " cannot leave its scope: a lambda cannot capture it").with_code("E0605");
    reject_captured_record_borrow(input.type, span);
    const auto field = add(SymbolKind::Field, "$capture" + std::to_string(environment.inputs.size()),
                           span, environment.layout);
    symbol(field).type = input.type;
    if (input.type.kind == TypeKind::ModuleHandle) {
        const auto captured = captured_handles_.find(input.symbol);
        captured_handles_.emplace(field, captured == captured_handles_.end() ? input.symbol : captured->second);
    }
    environment.fields.emplace(key, field);
    environment.inputs.emplace_back(field, std::move(input));
    return closure_field(field, span);
}

IrNode Lowering::receiver(SymbolId id, const Span& span, Context& context) {
    if (context.closure && symbol(id).kind == SymbolKind::Module) {
        // Modules have a static receiver and no runtime handle.
        auto result = node(IrOp::Reference, span, symbol(id).type);
        result.symbol = id;
        return result;
    }
    if (context.closure) {
        reject_captured_mut_receiver(id, span, context);
        return capture(*context.closure, id, receiver(id, span, context.closure->enclosing), span);
    }
    auto result = node(IrOp::Receiver, span, symbol(id).type);
    result.symbol = id;
    return result;
}

IrNode Lowering::closure_value(const IrType& type, ClosureEnvironment& environment, const Span& span) {
    const auto layout = environment.layout;
    const auto constructor = add(SymbolKind::Function, "init", span, layout);
    entries_[layout].names.emplace("init", constructor);
    symbol(constructor).has_body = true;
    std::vector<IrNode> instructions;
    auto super = node(IrOp::BaseInitialize, span);
    auto base = node(IrOp::Receiver, span, type);
    base.symbol = layout;
    super.operands.push_back(std::move(base));
    auto initialize_base = node(IrOp::Discard, span);
    initialize_base.operands.push_back(std::move(super));
    instructions.push_back(std::move(initialize_base));

    auto result = node(IrOp::MakeClosure, span, type);
    result.symbol = constructor;
    result.type_arguments = symbol(layout).type.arguments;
    for (auto& [field, input] : environment.inputs) {
        const auto parameter = add(SymbolKind::Parameter, symbol(field).name, span, constructor);
        symbol(parameter).type = symbol(field).type;
        symbol(constructor).parameters.push_back(parameter);
        auto load = node(IrOp::Load, span, symbol(parameter).type);
        load.symbol = parameter;
        auto store = node(IrOp::Store, span);
        store.operands = {closure_field(field, span), std::move(load)};
        instructions.push_back(std::move(store));
        result.operands.push_back(std::move(input));
    }
    program_.bodies.push_back({constructor, std::move(instructions)});
    closure_families(result, environment);
    return result;
}

IrType Lowering::parameter_type(const Parameter& parameter, const Context& context) {
    if (!parameter.variadic) return type(parameter.type, context);
    if (parameter.type.name == "[variadic argument]") {
        const Expr dependency{ExprKind::Import, parameter.type.span,
                              "Std.Core.Variadic", {}, {}, std::nullopt};
        const auto module = resolve_import(dependency);
        const auto argument = own_member(module, "Argument");
        if (argument == no_symbol || symbol(argument).kind != SymbolKind::Enum)
            throw Diagnostic(parameter.span, "Std.Core.Variadic must export its Argument enum").with_code("E0899");
        resolve(argument);
        return collection_type(TypeKind::Array, symbol(argument).type);
    }
    auto element = type(parameter.type, context);
    if (element.kind == TypeKind::Void)
        throw Diagnostic(parameter.span, "a variadic parameter cannot have elements of type void").with_code("E0416");
    return collection_type(TypeKind::Array, element);
}

IrNode Lowering::lambda(const Declaration& declaration, Context& context, const IrType* expected) {
    if (declaration.untyped_parameters) return untyped_lambda(declaration, context, expected, false);
    const auto& span = declaration.span;
    std::vector<IrType> signature;
    std::vector<std::string> names;
    for (const auto& parameter : declaration.parameters) {
        if (parameter.default_value)
            throw Diagnostic(*parameter.default_span, "a parameter of a lambda takes no default").with_code("E0226")
                .label("a lambda is called through a function value, which carries no defaults");
        if (parameter.variadic)
            throw Diagnostic(parameter.span, "a variadic parameter requires a named function").with_code("E0207");
        signature.push_back(parameter_type(parameter, context));
        names.push_back(parameter.name);
        check_tags(parameter.tags, TagTarget::Parameter, parameter.span);
    }
    signature.push_back(type(*declaration.type, context));
    reject_stored_record_borrow(signature.back(), declaration.type->span, "a result");
    const auto callable = callable_type(std::move(signature), span);
    ClosureEnvironment environment{closure_layout(span, context), context, {}, {}};
    const auto method = closure_method(environment.layout, callable, span, names);
    if (declaration.type && symbol(method).type.kind != TypeKind::Void) result_spans_.emplace(method, declaration.type->span);
    Context inner{method, method, context.receiver, 0, {entries_[method].names}, &environment};
    check_definite_assignment(declaration, no_symbol, inner);
    auto instructions = body(declaration.body, inner);
    if (symbol(method).type.kind != TypeKind::Void && !always_returns(instructions))
        throw missing_return(span, method, declaration);
    program_.bodies.push_back({method, std::move(instructions)});
    return closure_value(callable, environment, span);
}

IrNode Lowering::bind_function(IrNode callee, Context& context, bool owned) {
    if (templates_.contains(callee.symbol) || compile_only_.contains(callee.symbol))
        throw Diagnostic(callee.span, "a comptime function or parameter prevents taking a function value").with_code("E1501");
    const auto target = callee.symbol;
    // A component cannot be turned into an ordinary callable and invoked
    // through an alias. Only the standard mount functions accept its setup.
    if (has_tag(symbol(target), TagId::Component)) {
        const auto& span = callee.span;
        if (!component_mount_ || !std::ranges::any_of(component_mount_->operands, [&](const Expr& argument) {
                return argument.span.file == span.file && argument.span.offset == span.offset &&
                       argument.span.length == span.length;
            }))
            throw Diagnostic(span, "component used as a function value").with_code("E1017")
                .label("use '<" + symbol(target).name + " />' in a template or pass the component to 'mount'");
    }
    if (!entries_[target].overloads.empty())
        throw Diagnostic(callee.span, "an overloaded function must be called directly").with_code("E0433");
    const auto& span = callee.span;
    if (callee.type.name == "super.init") {
        throw Diagnostic(span, "super.init must be called directly in a constructor").with_code("E0506");
    }
    if (!symbol(target).generics.empty()) {
        throw Diagnostic(span, "a generic function must be called with explicit type arguments").with_code("E0419");
    }
    if (callee.operands.empty() && !symbol(target).external && !symbol(target).has_body) {
        throw Diagnostic(span, "function requires an implementation").with_code("E0434");
    }
    auto qualifier = static_qualifier(callee);
    auto replacements = callee.operands.empty() ? Substitution{}
        : receiver_arguments(callee.operands.front().type, symbol(target).owner, callee.operands.front().symbol);
    std::vector<IrType> signature;
    std::vector<std::string> names;
    for (const auto parameter : symbol(target).parameters) {
        signature.push_back(substitute(symbol(parameter).type, replacements));
        names.push_back(symbol(parameter).name);
    }
    signature.push_back(substitute(symbol(target).type, replacements));
    const auto callable = callable_type(std::move(signature), span);
    ClosureEnvironment environment{closure_layout(span, context), context, {}, {}};
    const auto method = closure_method(environment.layout, callable, span, names);
    auto invocation = node(IrOp::Call, span, symbol(method).type);
    invocation.symbol = target;
    if (symbol(target).external) {
        invocation.op = IrOp::ExternalCall;
    } else if (!callee.operands.empty()) {
        invocation.op = IrOp::VirtualCall;
        auto input = std::move(callee.operands.front());
        if (input.type.kind == TypeKind::Module) {
            if (input.op == IrOp::Receiver) {
                input.op = IrOp::Reference;
            }
            invocation.operands.push_back(std::move(input));
        } else {
            invocation.operands.push_back(capture(environment, target, std::move(input), span));
        }
    }
    for (const auto parameter : symbol(method).parameters) {
        auto argument = node(IrOp::Load, span, symbol(parameter).type);
        argument.symbol = parameter;
        invocation.operands.push_back(std::move(argument));
    }
    auto result = node(invocation.type.kind == TypeKind::Void ? IrOp::Discard : IrOp::Return, span);
    result.operands.push_back(std::move(invocation));
    program_.bodies.push_back({method, {std::move(result)}});
    auto closure = closure_value(callable, environment, span);
    if (!closure.operands.empty()) closure.text = owned ? owned_bound : bound_closure;
    return qualifier ? discard_before(std::move(*qualifier), std::move(closure)) : std::move(closure);
}

std::optional<IrNode> Lowering::static_qualifier(IrNode& callee) {
    if (callee.operands.empty() || !static_member(callee.symbol)) return std::nullopt;
    auto qualifier = std::move(callee.operands.front());
    callee.operands.clear();
    return qualifier;
}

void Lowering::resolve_generics(SymbolId id, const Declaration& decl, Context& context) {
    for (const auto& parameter : decl.generics) {
        reserve_type_name(parameter.name, parameter.span, "type parameter");
        auto generic = add(SymbolKind::TypeParameter, parameter.name, parameter.span, id);
        if (!entries_[id].names.emplace(parameter.name, generic).second)
            throw Diagnostic(parameter.span, "duplicate type parameter '" + parameter.name + "'").with_code("E0303");
        symbol(generic).type = {TypeKind::TypeParameter, parameter.name, generic, {}};
        symbol(id).generics.push_back(generic);
    }
    for (std::size_t i = 0; i < decl.generics.size(); ++i) {
        const auto generic = symbol(id).generics[i];
        for (const auto& syntax : decl.generics[i].bounds) {
            if (decl.kind == DeclKind::Module || decl.kind == DeclKind::Function) {
                const auto module = named_module(syntax, context);
                if (module != no_symbol) {
                    if (symbol(module).kind != SymbolKind::Module || !symbol(module).generics.empty() ||
                        decl.generics[i].bounds.size() != 1)
                        throw Diagnostic(syntax.span, "a module parameter needs one module bound").with_code("E0421");
                    symbol(generic).bound = symbol(module).type;
                    continue;
                }
            }
            auto bound = type(syntax, context);
            if (bound.kind != TypeKind::Object) {
                throw Diagnostic(syntax.span, "a type parameter bound must be a class or interface").with_code("E0421");
            }
            auto& parameter = symbol(generic);
            if (!parameter.bound) {
                parameter.bound = std::move(bound);
            } else {
                if (*parameter.bound == bound ||
                    std::ranges::find(parameter.additional_bounds, bound) != parameter.additional_bounds.end()) {
                    throw Diagnostic(syntax.span, "duplicate type parameter bound").with_code("E0303");
                }
                parameter.additional_bounds.push_back(std::move(bound));
            }
        }
    }
}

void Lowering::resolve_binding(SymbolId id, const Declaration& decl) {
    progress::report(progress::Stage::NeuraIR, symbol(id).kind == SymbolKind::Field ? "Check field" : "Check binding",
                     decl.name, &decl.span);
    auto ctx = context(symbol(id).owner);
    ctx.initializer = id;
    if (decl.type && decl.type->name == "type" && !decl.initializer) {
        if (decl.comptime || !has_attribute(symbol(id), AttributeId::ModuleRequirement) ||
            !decl.type->suffixes.empty() || !decl.type->arguments.empty() || decl.type->reference)
            throw Diagnostic(decl.span, "an associated type requires a const binding in an open module")
                .with_code("E0404");
        reserve_type_name(decl.name, decl.name_span.value_or(decl.span), "associated type");
        symbol(id).kind = SymbolKind::Alias;
        symbol(id).type = {TypeKind::TypeParameter, decl.name, id, {}};
        return;
    }
    if (decl.comptime && !decl.initializer && has_attribute(symbol(id), AttributeId::Comptime)) {
        // A comptime requirement of an open module: its type now, its value
        // from each provider (ModuleInterfaces.md, Member roles).
        symbol(id).type = type(*decl.type, ctx);
        return;
    }
    if (decl.comptime) return constant_binding(id, decl, ctx);
    if (decl.initializer && decl.initializer->kind == ExprKind::Stylesheet)
        stylesheet_constants_[&*decl.initializer] = id;
    // A field's or a global's initializer narrows as a body does (Types.md,
    // Optional types): `if (n != nil) n + "!" else "-"` reads a `last` field
    // `n` as present, as a method or a constructor would.
    if (decl.initializer) merge_present_reads(proved_present_reads({}, *decl.initializer, presence_resolver(ctx)));
    if (decl.initializer && decl.initializer->kind == ExprKind::Import) {
        if (decl.type) throw Diagnostic(decl.span, "import aliases cannot have a type annotation").with_code("E0704");
        auto target = resolve_import(*decl.initializer);
        // An import alias of a type is a type name (E0589); one of a module
        // is not.
        if (const auto kind = symbol(target).kind;
            class_or_interface(kind) || kind == SymbolKind::Enum || kind == SymbolKind::Alias)
            reserve_type_name(decl.name, decl.name_span.value_or(decl.span), "import of a type");
        symbol(id).kind = SymbolKind::Import;
        symbol(id).type = symbol(target).type;
        return;
    }
    if (!decl.type && decl.initializer) {
        const auto& init = *decl.initializer;
        if (init.kind == ExprKind::Name && primitive(init.text)) {
            auto builtin = *primitive(init.text);
            reserve_type_name(decl.name, decl.name_span.value_or(decl.span), "type alias");
            symbol(id).kind = SymbolKind::Alias;
            symbol(id).type = std::move(builtin);
            return;
        }
        // In particular, a table with just a wildcard has no key type of its own.
        const auto owner = symbol(id).owner;
        if (symbol(owner).kind == SymbolKind::Module && symbol(owner).base != no_symbol) {
            const auto required = member(symbol(owner).base, decl.name, true);
            if (required != no_symbol && has_attribute(symbol(required), AttributeId::ModuleRequirement)) {
                resolve(required);
                if (symbol(required).kind == SymbolKind::Global) {
                    // Keep the public alias on the binding. The initializer
                    // itself is inside the module that can see its layout.
                    symbol(id).type = module_type(symbol(required).type, owner);
                    const auto expected = visible_type(symbol(id).type, owner);
                    entries_[id].initializer = value(init, ctx, &expected);
                    return;
                }
            }
        }
        auto initializer = [&] {
            try {
                return expression(init, ctx);
            } catch (Diagnostic& error) {
                record_call_help(init, error);
                throw;
            }
        }();
        if (contains_object(initializer))
            throw Diagnostic(init.span, "a compile-time value cannot cross to run time").with_code("E1504");
        if (initializer.op == IrOp::Reference && initializer.symbol != no_symbol) {
            auto kind = symbol(initializer.symbol).kind;
            if (kind == SymbolKind::Alias || class_or_interface(kind) || kind == SymbolKind::Enum) {
                if (templates_.contains(initializer.symbol) ||
                    (!symbol(initializer.symbol).generics.empty() && init.kind != ExprKind::TypeApplication))
                    throw Diagnostic(init.span, "generic type overlays are not supported").with_code("E0421");
                reserve_type_name(decl.name, decl.name_span.value_or(decl.span), "type alias");
                symbol(id).kind = SymbolKind::Alias;
                symbol(id).type = initializer.type;
                if (initializer.symbol == retired_character_ || retired_character_aliases_.contains(initializer.symbol))
                    retired_character_aliases_.insert(id);
                return;
            }
            if (kind == SymbolKind::Variant) {
                if (!symbol(initializer.symbol).payload_types.empty())
                    throw Diagnostic(init.span, "enum variant requires a payload").with_code("E0427");
                if (has_enum_payload(program_, initializer.type.symbol)) initializer.op = IrOp::EnumConstruct;
            }
        }
        if (initializer.op == IrOp::Reference && initializer.type.kind == TypeKind::Callable &&
            initializer.symbol != no_symbol &&
            symbol(initializer.symbol).kind == SymbolKind::Function) {
            initializer = bind_function(std::move(initializer), ctx);
        }
        if (initializer.type.kind == TypeKind::Void || initializer.type.kind == TypeKind::Module ||
            (initializer.type.kind == TypeKind::Callable && !is_function_value(initializer.type)) ||
            initializer.op == IrOp::Reference) {
            if (initializer.symbol == no_symbol ||
                symbol(initializer.symbol).kind != SymbolKind::Variant)
                throw Diagnostic(init.span, "expected a value initializer").with_code("E0422");
        }
        if (scope_bound(initializer.type))
            throw Diagnostic(init.span, "a value of type " + describe(initializer.type) +
                                        " cannot leave its scope: it cannot be stored in a field or global")
                .with_code("E0605");
        symbol(id).type = initializer.type;
        entries_[id].initializer = std::move(initializer);
        return;
    }
    if (!decl.type) throw Diagnostic(decl.span, "declaration needs a type or initializer").with_code("E0205");
    const auto retired_sites = retired_character_sites_.size();
    auto declared = type(*decl.type, ctx);
    if (const auto site = retired_character_since(retired_sites)) {
        retired_character_bindings_.insert_or_assign(id, *site);
        if (decl.initializer && decl.initializer->kind == ExprKind::Nil)
            decline_retired_character(*site, nil_character_reason);
    }
    if (declared.kind == TypeKind::Void) throw Diagnostic(decl.span, "a binding cannot have type void")
        .with_code("E0416");
    reject_stored_record_borrow(declared, decl.type->span, symbol(id).kind == SymbolKind::Field ? "a field" : "a binding");
    if (scope_bound(declared))
        throw Diagnostic(decl.type->span, "a value of type " + describe(declared) +
                                          " cannot leave its scope: it cannot be stored in a field or global")
            .with_code("E0605");
    if (is_primitive_reference(declared)) {
        if (decl.static_member)
            throw Diagnostic(decl.span, "a static binding cannot have a primitive reference type").with_code("E0428");
        if (symbol(id).kind == SymbolKind::Field)
            symbol(id).constant = false; // A constructor can perform the first binding.
    }
    symbol(id).type = declared;
    if (decl.initializer) {
        expected_origin_ = ExpectedOrigin{decl.type->span, "expected because of this type", &*decl.type, true};
        const auto expected = visible_type(declared, lexical_owner(ctx));
        entries_[id].initializer = value(*decl.initializer, ctx, &expected);
        if (has_attribute(symbol(id), AttributeId::FieldDefault))
            set_attribute(symbol(id), AttributeId::FieldDefault,
                          attribute_bool(!absent_default(*entries_[id].initializer, declared)));
    } else if (has_attribute(symbol(id), AttributeId::ModuleRequirement)) {
        return;
    } else if (decl.static_member && !symbol(id).constant) {
        // A static of an optional type starts absent; any other type is never
        // absent and has no value to start with (Types.md, Static
        // initialization).
        if (!optional_payload(declared))
            throw Diagnostic(decl.name_span.value_or(decl.span), "static field '" + decl.name +
                                                                 "' of type " + describe(declared) +
                                                                 " needs an initializer")
                .with_code("E0595")
                .label(describe(declared) + " is never absent, so it has no value to start with")
                .help("give it a value here, or declare it with an optional type, '" + describe(declared) +
                      "?', to start absent");
        entries_[id].initializer = absent_value(declared, decl.span);
        entries_[id].starts_absent = true;
    } else if (symbol(id).kind == SymbolKind::Field && !decl.static_member && !decl.constant && !decl.last &&
               optional_payload(declared)) {
        // A `let` instance field of an optional type starts absent: the
        // object's field initializers store nil before the constructor body
        // runs, so a constructor that leaves it alone reads nil and never an
        // unwritten field (ObjectLifecycle.md, Definite initialization). A
        // `last` one is the constructor's to bind once.
        entries_[id].initializer = absent_value(declared, decl.span);
        entries_[id].starts_absent = true;
    } else if (symbol(id).kind != SymbolKind::Field ||
               (decl.constant && !decl.last && !is_primitive_reference(declared))) {
        auto error = Diagnostic(decl.span, "binding requires an initializer").with_code("E0404");
        // Only fields and class statics start empty (Types.md, Optional
        // types). An optional file global or module member, as a 0.3.0
        // global without a value was, states its absence.
        if (symbol(id).kind == SymbolKind::Global && !decl.static_member && optional_payload(declared) &&
            user_source(decl.type->span.file)) {
            if (const auto at = source_span(decl.type->span.file, decl.type->span.offset + decl.type->span.length, 0))
                error.suggest("write '= nil'", *at, " = nil", Applicability::MachineApplicable);
        }
        throw error;
    }
}

void Lowering::resolve(SymbolId id) {
    auto state = entries_[id].resolution;
    if (state == Resolution::Resolved) return;
    if (state == Resolution::Resolving)
        throw Diagnostic(symbol(id).span, "cyclic declaration of '" + symbol(id).name + "'").with_code("E0309");
    const Nest nest(*this, symbol(id).span);
    const LoweringScope scope;
    resolving_.push_back(id);
    struct Resolved {
        std::vector<SymbolId>& chain;
        ~Resolved() { chain.pop_back(); }
    } resolved{resolving_};
    if (const auto* destructure = entries_[id].destructure) {
        resolve_destructure(*destructure, symbol(id).owner);
        return;
    }
    entries_[id].resolution = Resolution::Resolving;
    // What this resolution reports is pinned once it completes (below).
    auto* const sink = DiagnosticSink::current();
    const auto reported_from = sink ? sink->size() : 0;
    const TagScope tag_scope(id);
    const auto& decl = *entries_[id].declaration;
    // A static requirement's signature may use its interface's type
    // parameters (lowering_static.inc).
    struct RequirementScope {
        SymbolId& scope;
        SymbolId saved;
        ~RequirementScope() { scope = saved; }
    } requirement_scope{requirement_scope_, requirement_scope_};
    if (decl.kind == DeclKind::Function && decl.static_member && !decl.has_body && symbol(id).owner != no_symbol &&
        is_static_scope(symbol(symbol(id).owner)) &&
        symbol(symbol(symbol(id).owner).owner).kind == SymbolKind::Interface)
        requirement_scope_ = symbol(symbol(id).owner).owner;
    auto ctx = context(id);
    if (class_or_interface(symbol(id).kind) || decl.kind == DeclKind::Module) {
        auto kind = decl.kind == DeclKind::Module ? TypeKind::Module
                  : decl.record                   ? TypeKind::Record
                                                  : TypeKind::Object;
        symbol(id).type = {kind, symbol(id).name, id, {}};
        if (const auto instance = entries_[id].singleton_instance; instance != no_symbol)
            symbol(instance).type = symbol(id).type;
        if (!instances_.contains(id)) resolve_generics(id, decl, ctx);
        if (decl.kind == DeclKind::Module) check_module_parameters(id, decl);
        for (auto generic : symbol(id).generics)
            symbol(id).type.arguments.push_back(symbol(generic).type);
        if (decl.base && decl.base->name != "class") {
            const auto reason = std::exchange(retired_character_reason_,
                                              "a char is a value, and no class extends it");
            SymbolId base = no_symbol;
            try {
                base = qualified(decl.base->name, decl.base->span, context(symbol(id).owner));
            } catch (...) {
                retired_character_reason_ = reason;
                throw;
            }
            retired_character_reason_ = reason;
            if (symbol(base).kind == SymbolKind::Import) base = symbol(base).type.symbol;
            if (symbol(base).kind == SymbolKind::Alias && symbol(base).type.kind == TypeKind::Object)
                base = symbol(base).type.symbol;
            if (symbol(base).kind != symbol(id).kind)
                throw Diagnostic(decl.base->span, "base must have the same declaration kind").with_code("E0503");
            if (record_class(base))
                throw Diagnostic(decl.base->span, "a record cannot be extended").with_code("E0503")
                    .label("'" + symbol(base).name + "' is a record, a value type")
                    .help("hold the record in a field of the class instead");
            if (entries_[base].singleton_instance != no_symbol)
                throw Diagnostic(decl.base->span, "a singleton cannot be extended").with_code("E0503");
            if (symbol(base).kind == SymbolKind::Module && symbol(base).constant)
                throw Diagnostic(decl.base->span, "cannot inherit a constant module").with_code("E0503");
            if (!symbol(base).generics.empty() || !decl.base->arguments.empty() ||
                !decl.base->suffixes.empty())
                throw Diagnostic(decl.base->span, "generic inheritance is not supported").with_code("E0503");
            symbol(id).base = base;
        } else if (decl.record) {
            // A record is a value: it has no base, not even `class`.
        } else if (class_or_interface(symbol(id).kind)) {
            if (decl.base && !decl.base->suffixes.empty())
                throw Diagnostic(decl.base->span, "a base must be a class type").with_code("E0421");
            symbol(id).base = root_class();
        } else if (decl.base) {
            throw Diagnostic(decl.base->span, "a module cannot inherit from class").with_code("E0503");
        }
        // A module's list is a companion's conformance (lowering_static.inc).
        for (const auto& syntax : decl.kind == DeclKind::Module ? std::vector<TypeSyntax>{} : decl.interfaces) {
            auto interface = type(syntax, ctx);
            if (interface.kind != TypeKind::Object || symbol(interface.symbol).kind != SymbolKind::Interface) {
                throw Diagnostic(syntax.span, "an interface is required here").with_code("E0421");
            }
            const auto views = nominal_views(program_, interface);
            if (std::ranges::find(views, id, &IrType::symbol) != views.end()) {
                throw Diagnostic(syntax.span, "cyclic interface inheritance").with_code("E0503");
            }
            // Convertible is the one interface a class may list for several
            // type arguments, each once (Types.md, Conversions).
            const bool listed = convertible_interface(interface.symbol)
                ? std::ranges::find(symbol(id).interfaces, interface) != symbol(id).interfaces.end()
                : std::ranges::find(symbol(id).interfaces, interface.symbol, &IrType::symbol) !=
                      symbol(id).interfaces.end();
            if (listed) {
                throw Diagnostic(syntax.span, "interface is listed more than once").with_code("E0503");
            }
            symbol(id).interfaces.push_back(std::move(interface));
        }
    } else if (decl.kind == DeclKind::Enum) {
        // Variants are values of the enum, visible wherever the enum is.
        symbol(id).type = {TypeKind::Enum, symbol(id).name, id, {}};
        if (!instances_.contains(id)) resolve_generics(id, decl, ctx);
        for (const auto generic : symbol(id).generics)
            symbol(id).type.arguments.push_back(symbol(generic).type);
        for (const auto& member : decl.members) {
            auto variant = own_member(id, member.name);
            symbol(variant).type = symbol(id).type;
            symbol(variant).exported = true;
            symbol(variant).constant = true;
            entries_[variant].resolution = Resolution::Resolved;
        }
        for (const auto& member : decl.members) {
            const auto variant = own_member(id, member.name);
            std::set<std::string> names;
            for (const auto& field : member.parameters) {
                if (member.named_payload && !names.insert(field.name).second)
                    throw Diagnostic(field.span, "duplicate enum payload field '" + field.name + "'")
                        .with_code("E0303");
                auto payload = type(field.type, ctx);
                if (payload.kind == TypeKind::Void)
                    throw Diagnostic(field.span, "an enum payload cannot have type void").with_code("E0416");
                if (scope_bound(payload))
                    throw Diagnostic(field.span, "a value of type " + describe(payload) +
                                                 " cannot leave its scope: it cannot be an enum payload")
                        .with_code("E0605");
                symbol(variant).payload_types.push_back(std::move(payload));
                if (member.named_payload) symbol(variant).payload_names.push_back(field.name);
            }
        }
    } else if (decl.kind == DeclKind::Function) {
        if (decl.comptime) {
            if (!decl.has_body)
                throw Diagnostic(decl.span, "a comptime function requires a body").with_code("E1501");
            if (decl.type->name == "type") {
                type_functions_.insert(id);
                set_attribute(symbol(id), AttributeId::ComptimeTypes, attribute_list({}));
            }
            compile_only_.insert(id);
            set_attribute(symbol(id), AttributeId::ComptimeOnly, attribute_bool(true));
        }
        if (!instances_.contains(id) && needs_specialization(decl, id)) {
            save_template(id, decl);
            symbol(id).type = void_type;
        } else {
            if (!instances_.contains(id)) resolve_generics(id, decl, ctx);
            if (decl.comptime && decl.type->name == "type") {
                symbol(id).type = int32_type;
            } else if (abstract_.contains(id)) {
                symbol(id).type = abstract_type(*decl.type, ctx, {});
            } else {
                symbol(id).type = type(*decl.type, ctx);
            }
            reject_stored_record_borrow(symbol(id).type, decl.type->span, "a result");
            resolve_mut_method(id, decl);
            for (const auto& parameter : decl.parameters) {
                if (parameter.comptime) continue;
                auto argument_type = abstract_.contains(id) && !parameter.variadic
                    ? abstract_type(parameter.type, ctx, parameter.name) : parameter_type(parameter, ctx);
                if (progress::listener)
                    progress::report(progress::Stage::NeuraIR, "Check parameter",
                                     parameter.name + ": " + describe(argument_type), &parameter.span);
                if (argument_type.kind == TypeKind::Void)
                    throw Diagnostic(parameter.span, "a parameter cannot have type void").with_code("E0416");
                auto arg = add(SymbolKind::Parameter, parameter.name, parameter.span, id);
                attach_tags(program_, arg, TagTarget::Parameter, parameter.tags, parameter.span);
                if (const auto [earlier, added] = entries_[id].names.emplace(parameter.name, arg); !added) {
                    throw Diagnostic(parameter.span, "duplicate parameter '" + parameter.name + "'").with_code("E0303")
                        .label("'" + parameter.name + "' is declared again here")
                        .label(symbol(earlier->second).span, "'" + parameter.name + "' is first declared here");
                }
                symbol(arg).type = std::move(argument_type);
                symbol(id).parameters.push_back(arg);
                if (parameter.variadic) {
                    symbol(id).variadic = parameter.type.name == "[variadic argument]"
                        ? VariadicKind::Untyped : VariadicKind::Typed;
                }
            }
            if (!instances_.contains(id)) record_defaults(id, decl, ctx);
        }
        check_extension(id, decl);
        if (!decl.has_body && symbol(symbol(id).owner).kind != SymbolKind::Module &&
            !class_or_interface(symbol(symbol(id).owner).kind))
            throw Diagnostic(decl.span, "only class, interface or module members may omit a function body")
                .with_code("E0434");
        if (!decl.has_body && decl.static_member && !static_requirement(id))
            throw Diagnostic(decl.span, "a static function requires a body").with_code("E0501");
        if (decl.host_binding) {
            const auto file = source_file(program_, id);
            if (file == no_symbol || symbol(file).library_path.empty() ||
                symbol(symbol(id).owner).kind != SymbolKind::Module)
                throw Diagnostic(decl.span, "host bindings are only allowed in standard library modules")
                    .with_code("E0710");
            if (!decl.generics.empty() || decl.override_member ||
                std::ranges::any_of(decl.parameters, &Parameter::variadic) ||
                !host_service_name(decl.host_binding->first))
                throw Diagnostic(decl.span, "a host binding needs a non-generic function and a qualified service name")
                    .with_code("E0710");
            for (auto parameter : symbol(id).parameters) {
                if (!host_data_type(symbol(parameter).type))
                    throw Diagnostic(symbol(parameter).span, "this parameter cannot cross the host boundary")
                        .with_code("E0710");
            }
            // A starting binding (NeuraIR 1.20) returns Started<T>: its call
            // starts the request without waiting, and T is what the service
            // answers on success, host data or Unit for no value.
            const auto& result_type = symbol(id).type;
            const bool started = result_type.kind == TypeKind::Object && started_class(result_type.symbol);
            if (started && (result_type.arguments.size() != 1 ||
                            (!host_data_type(result_type.arguments.front()) && !unit_enum(result_type.arguments.front()))))
                throw Diagnostic(decl.span, "a starting host binding returns Started<T> with T host data or Unit")
                    .with_code("E0710");
            if (!started && !host_variants(program_, symbol(id).type))
                throw Diagnostic(decl.span, "a host result needs exactly Ok or Ok(T), and Error(uint32)")
                    .with_code("E0710");
            symbol(id).external = true;
            symbol(id).host_binding = IrHostBinding{decl.host_binding->first, decl.host_binding->second, started};
            if (started && !unit_enum(result_type.arguments.front()))
                symbol(id).host_binding->success = result_type.arguments.front();
        }
        if (decl.kernel_binding) {
            // A built-in C kernel implements the function (Kernels.md,
            // "Binding a kernel"). Like a host binding it is trusted library
            // code only, but a call is a runtime state operation, not a host
            // request: it needs no import, no capability, and no trace entry.
            const auto file = source_file(program_, id);
            if (file == no_symbol || symbol(file).library_path.empty() ||
                symbol(symbol(id).owner).kind != SymbolKind::Module)
                throw Diagnostic(decl.span, "kernel bindings are only allowed in standard library modules")
                    .with_code("E0780");
            if (!decl.generics.empty() || decl.override_member ||
                std::ranges::any_of(decl.parameters, &Parameter::variadic) ||
                !host_service_name(decl.kernel_binding->first))
                throw Diagnostic(decl.span, "a kernel binding needs a non-generic function and a qualified kernel name")
                    .with_code("E0781");
            const auto& [kernel, version] = *decl.kernel_binding;
            if (const auto problem = kernel_signature_problem(program_, symbol(id), kernel, version)) {
                if (kernel_known(kernel, version)) throw Diagnostic(decl.span, *problem).with_code("E0781");
                throw Diagnostic(decl.span, *problem).with_code("E0782");
            }
            symbol(id).external = true;
            set_attribute(symbol(id), AttributeId::KernelBinding, kernel_binding_payload(kernel, version));
        }
        if (decl.scheduler_binding) {
            // The NVM scheduler implements the function (Concurrency.md
            // section 10.1). It is not a host service: it needs no import
            // and no capability, and a call lowers to a SchedulerCall.
            const auto file = source_file(program_, id);
            if (file == no_symbol || symbol(file).library_path.empty() ||
                symbol(symbol(id).owner).kind != SymbolKind::Module)
                throw Diagnostic(decl.span, "scheduler bindings are only allowed in standard library modules")
                    .with_code("E0710");
            const auto operation = scheduler_operation(*decl.scheduler_binding);
            if (!operation)
                throw Diagnostic(decl.span, "unknown scheduler operation '" + *decl.scheduler_binding + "'")
                    .with_code("E0710");
            if (decl.exported || decl.override_member || decl.static_member ||
                std::ranges::any_of(decl.parameters, &Parameter::variadic) ||
                decl.parameters.size() != operation->arguments.size() ||
                (operation->typed && decl.generics.size() != 1))
                throw Diagnostic(decl.span, "a scheduler binding needs a private function with the operation's arguments")
                    .with_code("E0710");
            scheduler_bindings_.emplace(id, *decl.scheduler_binding);
        }
        if (decl.host_callback) {
            // A callback: a function with a body that a host service may
            // call while it serves a request (NVR CALB). Its signature uses
            // host data like a binding's, and its result is host data or
            // void.
            const auto file = source_file(program_, id);
            if (file == no_symbol || symbol(file).library_path.empty() ||
                symbol(symbol(id).owner).kind != SymbolKind::Module)
                throw Diagnostic(decl.span, "host callbacks are only allowed in standard library modules")
                    .with_code("E0710");
            if (!decl.generics.empty() || decl.override_member ||
                std::ranges::any_of(decl.parameters, &Parameter::variadic) ||
                !host_service_name(decl.host_callback->first))
                throw Diagnostic(decl.span, "a host callback needs a non-generic function and a qualified service name")
                    .with_code("E0710");
            for (auto parameter : symbol(id).parameters) {
                if (!host_data_type(symbol(parameter).type))
                    throw Diagnostic(symbol(parameter).span, "this parameter cannot cross the host boundary")
                        .with_code("E0710");
            }
            if (symbol(id).type.kind != TypeKind::Void && !host_data_type(symbol(id).type))
                throw Diagnostic(decl.span, "a host callback result must be void or cross the host boundary")
                    .with_code("E0710");
            symbol(id).host_binding = IrHostBinding{decl.host_callback->first, decl.host_callback->second};
        }
    } else {
        resolve_binding(id, decl);
        if (has_tag(symbol(id), TagId::Opaque) &&
            (symbol(id).kind != SymbolKind::Alias || symbol(symbol(id).owner).kind != SymbolKind::Module ||
             !decl.constant || !decl.initializer))
            throw Diagnostic(*tag_span(symbol(id), TagId::Opaque), ".Opaque requires a const module type alias")
                .with_code("E0901");
    }
    entries_[id].resolution = Resolution::Resolved;
    // The resolution completed here and is kept: the declaration is not
    // resolved again, so what it reported (its initializer's warnings and
    // retired forms) is pinned and survives a speculative reading that
    // asked for it and is abandoned (SpeculativeDiagnostics). A resolution
    // that throws pins nothing; it stays Resolving, and only the source
    // loader's retry, which drops pinned reports too, lowers it again.
    if (sink) sink->pin(reported_from);
    if (decl.kind == DeclKind::Function && !templates_.contains(id) && !instances_.contains(id))
        prepare_nil_defaults(id);
}

bool Lowering::conversion_group(SymbolId group) const {
    const auto owner = symbol(group).owner;
    if (owner >= program_.symbols.size() || !class_or_interface(symbol(owner).kind)) return false;
    return std::ranges::any_of(nominal_views(program_, symbol(owner).type), [&](const IrType& view) {
        return convertible_view(view) && own_member(view.symbol, symbol(group).name) != no_symbol;
    });
}

std::optional<IrType> Lowering::conversion_view(const IrType& receiver, SymbolId requirement,
                                                const IrType* wanted, const Span& span) const {
    const auto owner = symbol(requirement).owner;
    if (!convertible_interface(owner)) return std::nullopt;
    std::vector<IrType> views;
    for (auto& view : nominal_views(program_, receiver))
        if (view.symbol == owner && std::ranges::find(views, view) == views.end()) views.push_back(std::move(view));
    if (views.size() < 2) return std::nullopt;
    for (const auto& view : views)
        if (wanted && substitute(symbol(requirement).type, receiver_arguments(view, owner)) == *wanted) return view;
    std::string targets;
    for (std::size_t i = 0; i < views.size(); ++i)
        targets += (i == 0 ? "" : i + 1 == views.size() ? " and " : ", ") + describe(views[i].arguments.front());
    throw Diagnostic(span, "ambiguous call of '" + symbol(requirement).name + "'")
        .with_code("E0409")
        .label(describe(receiver) + " conforms to Convertible<T> for " + targets)
        .note("the requirement of each Convertible<T> returns its T: write 'value as T', or call it where a T is "
              "expected");
}

// The receiver of a call of Convertible's requirement, as the instance
// `view` it goes through: a cast that always holds, which states the
// instance the call's type comes from.
IrNode Lowering::through_view(IrNode receiver, const IrType& view, const Span& span) {
    auto result = node(IrOp::ClassCast, span, view);
    result.operands.push_back(std::move(receiver));
    return result;
}

// A text that names a type exactly, for keying types in a map.
static void type_key(const IrType& type, std::string& key) {
    key += std::to_string(static_cast<int>(type.kind));
    key += ':';
    key += type.name;
    key += ':';
    key += std::to_string(type.symbol);
    key += '<';
    for (const auto& argument : type.arguments) {
        type_key(argument, key);
        key += ',';
    }
    key += '>';
}

static std::string type_key(const IrType& type) {
    std::string key;
    type_key(type, key);
    return key;
}

void Lowering::check_overloads(SymbolId id) {
    const auto branches = entries_[id].overloads;
    if (branches.empty()) return;
    const bool conversions = conversion_group(id);
    std::vector<SymbolId> seen{id};
    for (const auto branch : branches) {
        resolve(branch);
        const auto equal_type = [&](SymbolId a, SymbolId b) { return symbol(a).type == symbol(b).type; };
        for (const auto previous : seen) {
            // The alternatives of a class's `convert` differ by result
            // alone, one for each of its Convertible<T>: check_conversions
            // checks them.
            if (conversions && symbol(previous).parameters.empty() && symbol(branch).parameters.empty()) continue;
            if (!std::ranges::equal(symbol(previous).parameters, symbol(branch).parameters, equal_type)) continue;
            auto error = Diagnostic(symbol(branch).span, "duplicate overload parameter signature for '" +
                                                         symbol(id).name + "'").with_code("E0433");
            if (symbol(previous).type != symbol(branch).type)
                error.note("alternatives that differ by result alone are allowed only for 'convert', one for each "
                           "Convertible<T> that its class lists");
            throw error;
        }
        seen.push_back(branch);
    }
}

void Lowering::check_override(SymbolId id, const Declaration& decl) {
    auto owner = decl.static_member ? symbol(symbol(id).owner).owner : symbol(id).owner;
    auto base = symbol(owner).base;
    auto inherited = base == no_symbol ? no_symbol : member(base, decl.name, true);
    if (inherited != no_symbol && symbol(inherited).kind == SymbolKind::Law)
        throw Diagnostic(decl.name_span.value_or(decl.span), "inherited law '" + decl.name +
                         "' cannot be overridden or shadowed").with_code("E1405")
            .label(name_span(inherited), "inherited law declaration").help("supply a proof with 'proof let'");
    // The alternatives of a class's conversions, where its base's member
    // of that name converts too or there is none (Types.md, Conversions):
    // each one overrides the base's alternative with its result type, or
    // implements a conformance of its own; check_conversions checks them.
    const auto group = symbol(id).overload_group != no_symbol ? symbol(id).overload_group : id;
    if (symbol(id).kind == SymbolKind::Function && !decl.static_member && symbol(owner).kind == SymbolKind::Class &&
        conversion_group(group)) {
        const auto inherited_group = inherited == no_symbol || symbol(inherited).overload_group == no_symbol
            ? inherited : symbol(inherited).overload_group;
        if (inherited == no_symbol ||
            (symbol(inherited).kind == SymbolKind::Function && conversion_group(inherited_group))) {
            link_conversion(id, owner);
            return;
        }
    }
    if (decl.override_member && !decl.overloads.empty())
        throw Diagnostic(decl.span, "overloads require implemented, non-generic, fixed-arity functions without .override")
            .with_code("E0433");
    if (symbol(owner).kind != SymbolKind::Class || decl.name != "init") {
        for (auto scope = base; scope != no_symbol; scope = symbol(scope).base) {
            const auto ancestor = own_member(scope, decl.name);
            if (ancestor != no_symbol &&
                (!decl.overloads.empty() || !entries_[ancestor].overloads.empty()))
                throw Diagnostic(decl.span, "inherited overload groups cannot be redeclared or overridden")
                    .with_code("E0502");
        }
    }
    if (inherited != no_symbol && (decl.static_member || static_member(inherited))) {
        if (decl.override_member)
            throw Diagnostic(decl.span, "a static member is hidden without 'override'").with_code("E0501");
        if (symbol(id).kind == SymbolKind::Function || symbol(inherited).kind == SymbolKind::Function) {
            resolve(inherited);
            const auto same_parameter = [&](SymbolId a, SymbolId b) { return symbol(a).type == symbol(b).type; };
            if (decl.static_member != static_member(inherited) ||
                symbol(inherited).kind != SymbolKind::Function || symbol(id).kind != SymbolKind::Function ||
                !symbol(id).generics.empty() || !symbol(inherited).generics.empty() ||
                !assignable(symbol(id).type, symbol(inherited).type) ||
                !std::ranges::equal(symbol(id).parameters, symbol(inherited).parameters, same_parameter))
                throw Diagnostic(decl.span, "static function does not match inherited member '" + decl.name + "'")
                    .with_code("E0501");
        }
        return;
    }
    if (inherited != no_symbol && symbol(owner).kind == SymbolKind::Class &&
        (decl.name == "init" || decl.name == "deinit")) inherited = no_symbol;
    if (inherited == no_symbol) {
        // A member that implements an interface's requirement is linked to
        // it, written with or without `override`: the link carries the
        // requirement's closing `const`, deprecation and parameter names to the
        // implementation (docs/lang/Polymorphism.md, Interfaces).
        const bool candidate = decl.override_member ||
                               (!decl.static_member && symbol(id).kind == SymbolKind::Function);
        for (const auto& view : candidate ? nominal_views(program_, symbol(owner).type) : std::vector<IrType>{}) {
            if (view.symbol == owner || symbol(view.symbol).kind != SymbolKind::Interface) continue;
            const auto requirement = own_member(view.symbol, decl.name);
            if (requirement == no_symbol || static_member(requirement)) continue;
            if (!decl.override_member && symbol(requirement).kind != SymbolKind::Function) continue;
            if (decl.override_member) {
                // The requirement replaces no inherited member, so the
                // implementation takes no `override`. The label names every
                // interface that requires the member, as when two give it a
                // default (E0504).
                std::vector<SymbolId> required;
                for (const auto& other : nominal_views(program_, symbol(owner).type)) {
                    if (other.symbol == owner || symbol(other.symbol).kind != SymbolKind::Interface) continue;
                    const auto found = own_member(other.symbol, decl.name);
                    if (found != no_symbol && !static_member(found) &&
                        std::ranges::find(required, found) == required.end())
                        required.push_back(found);
                }
                std::string names;
                for (std::size_t i = 0; i < required.size(); ++i) {
                    if (i > 0) names += i + 1 == required.size() ? " and " : ", ";
                    names += "'" + symbol(symbol(required[i]).owner).name + "." + decl.name + "'";
                }
                auto error = Diagnostic(decl.override_word.value_or(decl.span),
                                        "'" + decl.name + "' overrides nothing").with_code("E0591")
                    .label("'" + decl.name + "' implements " + names + (required.size() > 1 ? "," : "") +
                           " and replaces no inherited member");
                for (const auto found : required)
                    if (user_source(symbol(found).span.file)) error.label(name_span(found), "required here");
                error.note("'override' marks a member that replaces a member of a base class or module");
                if (decl.override_removal)
                    error.suggest("remove 'override'", *decl.override_removal, "",
                                  Applicability::MachineApplicable);
                // Lowering goes on, so that one round of 'check --fix'
                // finds every such member.
                report_retired_form(std::move(error));
                if (!symbol(id).exported) throw Diagnostic(decl.span, "an override must be exported")
                    .with_code("E0502");
            }
            resolve(requirement);
            check_parameter_names(id, requirement);
            symbol(id).overrides = requirement;
            return;
        }
        if (decl.override_member)
            throw Diagnostic(decl.span, "no inherited member named '" + decl.name + "'").with_code("E0502");
        return;
    }
    const bool module = symbol(owner).kind == SymbolKind::Module;
    resolve(inherited);
    const bool fulfilment = module && module_requirement(inherited);
    if (fulfilment && decl.override_member) {
        auto error = Diagnostic(decl.override_word.value_or(decl.span), "'" + decl.name + "' overrides nothing")
            .with_code("E0591").label("this declaration fulfils a module requirement")
            .label(name_span(inherited), "required here");
        if (decl.override_removal)
            error.suggest("remove 'override'", *decl.override_removal, "", Applicability::MachineApplicable);
        report_retired_form(std::move(error));
    }
    if (!decl.override_member && !fulfilment) {
        auto error = Diagnostic(decl.span, "inherited member '" + decl.name + "' requires 'override'").with_code("E0502")
            .label("replaces the inherited '" + decl.name + "'")
            .label(name_span(inherited), "'" + decl.name + "' is inherited from here");
        // The parser records where the word goes among the written
        // modifiers, and leaves the place empty where it would not combine.
        if (decl.override_place && user_source(decl.span.file))
            error.suggest("declare it as an override", *decl.override_place, "override ",
                          Applicability::MaybeIncorrect);
        throw error;
    }
    if (!decl.exported && fulfilment)
        throw Diagnostic(decl.span, "the fulfilment of '" + decl.name + "' must be exported").with_code("E0502")
            .label(name_span(inherited), "required here")
            .help("a provider supplies a requirement with an exported declaration of the same name");
    if (!decl.exported) throw Diagnostic(decl.span, "an override must be exported").with_code("E0502");
    if (symbol(owner).kind == SymbolKind::Class && symbol(id).kind != SymbolKind::Function)
        throw Diagnostic(decl.span, "class field overrides are not supported").with_code("E0502");
    if (module && !fulfilment && symbol(inherited).constant && symbol(inherited).kind != SymbolKind::Function)
        throw Diagnostic(decl.span, "cannot override a const module member").with_code("E0913")
            .label(name_span(inherited), "declared const here");
    if (fulfilment && module_requirement(id))
        throw Diagnostic(decl.span, "a fulfilment needs a body or value").with_code("E0502");
    if (fulfilment && (symbol(inherited).kind != SymbolKind::Function
                           ? !decl.constant || decl.last || decl.comptime != comptime_member(symbol(inherited))
                           : compile_only_.contains(id)))
        throw Diagnostic(decl.span, "expected the same binding kind as the module requirement").with_code("E0502")
            .label(name_span(inherited), "required here");
    if (module && has_tag(symbol(inherited), TagId::Pure) && !has_tag(symbol(id), TagId::Pure))
        throw Diagnostic(decl.span, "implementation of '" + decl.name + "' must be .Pure").with_code("E0917")
            .label(name_span(inherited), "required here");
    if (fulfilment) {
        if (const auto mismatch = fulfilment_tag_mismatch(symbol(inherited), symbol(id)))
            throw Diagnostic(decl.span, "the fulfilment of '" + decl.name + "' " +
                                        (mismatch->required ? "must" : "cannot") + " be ." + mismatch->tag +
                                        (mismatch->required ? ", as its requirement is" : ": its requirement is not"))
                .with_code("E0502").label(name_span(inherited), "required here")
                .note("a fulfilment has the same signature and interface tags as its requirement");
    }
    const auto matches = [&](SymbolId a, SymbolId b) {
        const auto required = module ? module_type(symbol(b).type, owner) : symbol(b).type;
        return symbol(a).type == required;
    };
    bool match = symbol(id).kind == symbol(inherited).kind &&
                 ((fulfilment && symbol(inherited).kind == SymbolKind::Alias) || matches(id, inherited)) &&
                 symbol(id).generics.empty() && symbol(inherited).generics.empty();
    const auto ours = symbol(id).parameters;
    const auto theirs = symbol(inherited).parameters;
    match = match && std::ranges::equal(ours, theirs, matches);
    if (!match && fulfilment)
        throw Diagnostic(decl.span, "the fulfilment of '" + decl.name + "' does not match its requirement")
            .with_code("E0502").label(name_span(inherited), "required here")
            .note("a fulfilment has the same parameter types and result type as its requirement");
    if (!match) throw Diagnostic(decl.span, "override does not match inherited member '" + decl.name + "'")
        .with_code("E0502");
    check_parameter_names(id, inherited);
    symbol(id).overrides = inherited;
}

void Lowering::check_interfaces(SymbolId id) {
    const auto nominal = symbol(id).type;
    std::map<SymbolId, IrType> seen;
    struct Requirement {
        IrType interface;
        SymbolId method;
    };
    std::map<std::string, std::vector<Requirement>> requirements;
    // The Convertible<T> conformances: each T needs a `convert`
    // alternative of its own, so they are checked apart from the others.
    std::vector<IrType> conversions;
    std::set<std::string> converted;
    for (const auto& view : nominal_views(program_, nominal)) {
        if (symbol(view.symbol).kind != SymbolKind::Interface) continue;
        if (convertible_view(view)) {
            if (converted.insert(type_key(view.arguments.front())).second)
                conversions.push_back(view.arguments.front());
            continue;
        }
        const auto [previous, added] = seen.emplace(view.symbol, view);
        if (!added && previous->second != view) {
            throw Diagnostic(symbol(id).span, "cannot inherit different instances of interface '" + view.name + "'")
                .with_code("E0503");
        }
        // resolve() can add entries and reallocate entries_, which would move
        // the map being iterated, so iterate a copy of the names.
        const auto names = entries_[view.symbol].names;
        for (const auto& [name, method] : names) {
            if (symbol(method).kind != SymbolKind::Function || static_member(method)) continue;
            resolve(method);
            requirements[name].push_back({view, method});
        }
    }
    const bool is_class = symbol(id).kind == SymbolKind::Class;
    const auto signature = [&](SymbolId method, const IrType& view) {
        const auto replacements = receiver_arguments(view, symbol(method).owner);
        std::vector<IrType> types;
        for (const auto parameter : symbol(method).parameters) {
            types.push_back(substitute(symbol(parameter).type, replacements));
        }
        types.push_back(substitute(symbol(method).type, replacements));
        return types;
    };
    for (const auto& [name, methods] : requirements) {
        const auto required = signature(methods.front().method, methods.front().interface);
        for (const auto& method : methods) {
            if (signature(method.method, method.interface) != required) {
                throw Diagnostic(symbol(id).span, "incompatible interface requirements for '" + name + "'")
                    .with_code("E0504");
            }
        }
        const auto implementation = is_class ? member(id, name, false) : own_member(id, name);
        if (implementation != no_symbol) {
            resolve(implementation);
            const auto& candidate = symbol(implementation);
            if (candidate.kind != SymbolKind::Function || static_member(implementation) ||
                !entries_[implementation].overloads.empty() ||
                !candidate.exported || !candidate.generics.empty() ||
                signature(implementation, nominal) != required) {
                throw Diagnostic(candidate.span, "member '" + name + "' does not match the interface requirement")
                    .with_code("E0504");
            }
            for (const auto& method : methods) check_parameter_names(implementation, method.method);
            continue;
        }
        std::size_t defaults = 0;
        for (const auto& method : methods) {
            if (!symbol(method.method).has_body) continue;
            const bool shadowed = std::ranges::any_of(methods, [&](const Requirement& other) {
                return other.interface != method.interface && assignable(other.interface, method.interface);
            });
            if (!shadowed) ++defaults;
        }
        if (defaults > 1) {
            const auto kind = record_declaration(program_, id) ? std::string("record")
                              : is_class                       ? std::string("class")
                                                               : std::string("interface");
            throw Diagnostic(symbol(id).span, "more than one interface gives '" + name +
                                                  "' a default; the " + kind + " must declare '" + name + "' itself")
                .with_code("E0504")
                .help("declare '" + name + "' in '" + symbol(id).name + "', without 'override': it implements the "
                      "requirement and replaces no inherited member");
        }
        if (defaults == 0 && is_class) {
            throw Diagnostic(symbol(id).span, std::string(record_declaration(program_, id) ? "record" : "class") +
                                                  " must declare interface method '" + name + "'").with_code("E0504");
        }
    }
    if (!conversions.empty()) check_conversions(id, conversions);
}

// A class's `convert` implements each of its Convertible<T> conformances
// with an alternative of its own: an exported instance method without
// parameters that returns T. Its alternatives differ by their results only,
// which is allowed for this member alone (check_overloads), and each one
// implements one conformance. A derived class inherits its base's
// alternatives: it declares only those it adds, and those it overrides,
// with 'override'. An interface's default `convert` implements its
// conformance as any default does. A record conforms as a class without a
// base does. An interface conforms through its members' classes and
// records, so only a class or a record is checked.
void Lowering::check_conversions(SymbolId id, const std::vector<IrType>& targets) {
    if (symbol(id).kind != SymbolKind::Class) return;
    const auto describe_targets = [&] {
        std::string text;
        for (std::size_t i = 0; i < targets.size(); ++i)
            text += (i == 0 ? "" : i + 1 == targets.size() ? " and " : ", ") + describe(targets[i]);
        return text;
    };
    // A record conforms as a class does, by specialization: it has no base
    // and no interface value (docs/lang/Types.md, Conversions).
    const std::string kind = record_class(id) ? "record" : "class";
    const auto nominal = symbol(id).type;
    // `as` reaches the class itself, its bases and its interfaces without
    // calling user code, so none of them is a conversion's target.
    const auto views = nominal_views(program_, nominal);
    for (const auto& target : targets)
        if (std::ranges::find(views, target) != views.end())
            throw Diagnostic(symbol(id).span, "'" + symbol(id).name + "' converts to " + describe(target) +
                                                  ", which it already is")
                .with_code("E0588")
                .label("conforms to Convertible<" + describe(target) + ">, and " + describe(target) +
                       (target == nominal ? " is the " + kind + " itself" : " is a base or an interface of the " + kind))
                .note(kind == "record" ? "'as' reaches the record itself and its interfaces without calling user code"
                                       : "'as' reaches the class itself, its bases and its interfaces without calling user code");
    const auto own_head = own_member(id, "convert");
    if (own_head != no_symbol && (symbol(own_head).kind != SymbolKind::Function || static_member(own_head)))
        throw Diagnostic(symbol(own_head).span, "'convert' does not implement a Convertible conformance")
            .with_code("E0504")
            .label("an instance method implements Convertible's requirement");
    const auto own = own_conversions(id);
    std::set<std::string> wanted;
    for (const auto& target : targets) wanted.insert(type_key(target));
    std::map<std::string, SymbolId> covered;
    for (const auto branch : own) {
        const auto result = substitute(symbol(branch).type, receiver_arguments(nominal, symbol(branch).owner));
        const auto key = type_key(result);
        const bool fits = symbol(branch).exported && symbol(branch).generics.empty() &&
                          symbol(branch).parameters.empty() && wanted.contains(key);
        if (!fits) {
            throw Diagnostic(symbol(branch).span, "'convert' does not implement a Convertible conformance")
                .with_code("E0504")
                .label("each alternative of 'convert' is exported, takes no parameters, and returns the T of one of "
                       "the " + kind + "'s Convertible<T>: " + describe_targets());
        }
        if (!covered.emplace(key, branch).second)
            throw Diagnostic(symbol(branch).span, "duplicate overload parameter signature for 'convert'")
                .with_code("E0433")
                .label("a second alternative that returns " + describe(result))
                .label(symbol(covered.at(key)).span, "the first");
    }
    // Each alternative that returns what a base's alternative returns
    // overrides it, and is written with 'override'; one that overrides
    // nothing is not. A base's 'convert' that implements no conformance is
    // an ordinary method, which check_override matches.
    const auto inherited = symbol(id).base == no_symbol ? no_symbol : member(symbol(id).base, "convert", true);
    const bool plain_base = inherited != no_symbol &&
        (symbol(inherited).kind != SymbolKind::Function ||
         !conversion_group(symbol(inherited).overload_group != no_symbol ? symbol(inherited).overload_group
                                                                         : inherited));
    if (!own.empty() && !plain_base) {
        const auto& written = *entries_[own.front()].declaration;
        bool overrides = false;
        for (const auto branch : own) {
            const auto result = substitute(symbol(branch).type, receiver_arguments(nominal, symbol(branch).owner));
            const auto base = symbol(id).base == no_symbol ? no_symbol
                : inherited_conversion(symbol(id).base, nominal, result);
            if (base == no_symbol) continue;
            overrides = true;
            if (!written.override_member) {
                auto error = Diagnostic(symbol(branch).span, "inherited conversion to " + describe(result) +
                                                                 " requires 'override'")
                    .with_code("E0502")
                    .label("replaces the inherited conversion to " + describe(result))
                    .label(name_span(base), "inherited from '" + symbol(symbol(base).owner).name + "' here");
                if (written.override_place && user_source(written.span.file))
                    error.suggest("declare it as an override", *written.override_place, "override ",
                                  Applicability::MaybeIncorrect);
                throw error;
            }
        }
        if (written.override_member && !overrides) {
            auto error = Diagnostic(written.override_word.value_or(written.span),
                                    "'convert' overrides no conversion of a base class")
                .with_code("E0502")
                .label("no alternative returns a type that a base class converts to")
                .note("an alternative that returns a type of its own adds a conversion, without 'override'");
            if (written.override_removal)
                error.suggest("remove 'override'", *written.override_removal, "", Applicability::MachineApplicable);
            throw error;
        }
    }
    for (auto scope = symbol(id).base; scope != no_symbol; scope = symbol(scope).base)
        for (const auto branch : own_conversions(scope))
            covered.emplace(type_key(substitute(symbol(branch).type, receiver_arguments(nominal, symbol(branch).owner))),
                            branch);
    // An interface's default.
    for (const auto& view : nominal_views(program_, nominal)) {
        if (symbol(view.symbol).kind != SymbolKind::Interface || convertible_view(view)) continue;
        const auto fallback = own_member(view.symbol, "convert");
        if (fallback == no_symbol || symbol(fallback).kind != SymbolKind::Function || !symbol(fallback).has_body)
            continue;
        resolve(fallback);
        if (!symbol(fallback).parameters.empty() || !symbol(fallback).generics.empty()) continue;
        covered.emplace(type_key(substitute(symbol(fallback).type, receiver_arguments(view, view.symbol))), fallback);
    }
    for (const auto& target : targets) {
        if (covered.contains(type_key(target))) continue;
        if (own.empty() && covered.empty())
            throw Diagnostic(symbol(id).span, kind + " must declare 'convert' for its Convertible conformances")
                .with_code("E0504")
                .label("conforms to Convertible<T> for " + describe_targets())
                .help("declare 'export " + std::string(kind == "record" ? "const" : "let") +
                      " convert = func() -> T => ...', with an 'or func() -> U => ...' alternative for each further "
                      "type");
        throw Diagnostic(own.empty() ? symbol(id).span : symbol(own.front()).span,
                         "'convert' has no alternative that returns " + describe(target))
            .with_code("E0504")
            .label("the " + kind + " conforms to Convertible<" + describe(target) + ">")
            .help("add 'or func() -> " + describe(target) + " => ...'");
    }
}

std::vector<SymbolId> Lowering::own_conversions(SymbolId scope) {
    const auto head = own_member(scope, "convert");
    if (head == no_symbol || symbol(head).kind != SymbolKind::Function || static_member(head) ||
        !conversion_group(head))
        return {};
    resolve(head);
    auto branches = entries_[head].overloads;
    branches.insert(branches.begin(), head);
    for (const auto branch : branches) resolve(branch);
    return branches;
}

SymbolId Lowering::inherited_conversion(SymbolId scope, const IrType& receiver, const IrType& result) {
    for (; scope != no_symbol; scope = symbol(scope).base)
        for (const auto branch : own_conversions(scope))
            if (symbol(branch).parameters.empty() && symbol(branch).generics.empty() &&
                substitute(symbol(branch).type, receiver_arguments(receiver, symbol(branch).owner)) == result)
                return branch;
    return no_symbol;
}

void Lowering::link_conversion(SymbolId id, SymbolId owner) {
    resolve(id);
    if (!symbol(id).parameters.empty() || !symbol(id).generics.empty()) return;
    const auto nominal = symbol(owner).type;
    const auto result = symbol(id).type;
    if (symbol(owner).base != no_symbol)
        if (const auto base = inherited_conversion(symbol(owner).base, nominal, result); base != no_symbol) {
            symbol(id).overrides = base;
            return;
        }
    for (const auto& view : nominal_views(program_, nominal))
        if (convertible_view(view) && view.arguments.front() == result) {
            const auto requirement = own_member(view.symbol, "convert");
            if (requirement == no_symbol) return;
            resolve(requirement);
            symbol(id).overrides = requirement;
            return;
        }
}

IrNode Lowering::reference(SymbolId id, const Span& span, Context& context, bool implicit_receiver) {
    resolve(id);
    if (symbol(id).kind == SymbolKind::Law)
        throw Diagnostic(span, "law '" + symbol(id).name + "' can only be used in a proof").with_code("E1409");
    check_tagged_use(program_, id, span, lexical_owner(context), [&](std::string_view name) {
        SpeculativeDiagnostics lookup;
        try { return find(name, context, span); } catch (const Diagnostic&) { return no_symbol; }
    });
    if (const auto found = constants_.find(id); found != constants_.end()) {
        // An evaluator-only object is data, never an executable Reflect
        // instruction in the body of a separately compiled function.
        if (!context.evaluating && compile_only_.contains(context.function) && contains_object(found->second)) {
            auto read = node(IrOp::Load, span, found->second.type);
            if (has_attribute(symbol(id), AttributeId::ComptimeSnapshot)) read.symbol = id;
            else if (shared_constants_.contains(id)) read.symbol = shared_constants_.at(id);
            else {
                const auto file = source_file(program_, context.owner);
                if (file == no_symbol || context.untaken) return found->second;
                read.symbol = add(SymbolKind::Global, "$data_" + std::to_string(id), span, file);
                symbol(read.symbol).constant = true;
                symbol(read.symbol).type = read.type;
                save_snapshot(read.symbol, found->second);
                constants_[read.symbol] = found->second;
                shared_constants_[id] = read.symbol;
            }
            return read;
        }
        if (!context.evaluating && !compile_only_.contains(context.function) && contains_snapshot(found->second) &&
            found->second.type_arguments.empty())
            throw Diagnostic(span, "a class instance or any cannot cross to run time").with_code("E1504");
        if (!context.evaluating && !compile_only_.contains(context.function) &&
            !contains_snapshot(found->second) && found->second.type.kind == TypeKind::Object)
            return share_constant(found->second, context, span, id);
        auto result = found->second;
        result.span = span;
        return result;
    }
    if (entries_[id].singleton_instance != no_symbol) id = entries_[id].singleton_instance;
    const auto& target = symbol(id);
    if (context.closure && target.owner != context.owner &&
        (target.kind == SymbolKind::Local || target.kind == SymbolKind::Parameter)) {
        return capture(*context.closure, id, reference(id, span, context.closure->enclosing), span);
    }
    if (context.function == no_symbol && target.owner == context.owner &&
        (target.kind == SymbolKind::Global || target.kind == SymbolKind::Field) &&
        target.span.file == span.file && target.span.offset > span.offset) {
        throw Diagnostic(span, "'" + target.name + "' is used before its declaration").with_code("E0306")
            .label("used here")
            .label(name_span(id), "'" + target.name + "' is declared here, later in the file")
            .help("move the declaration of '" + target.name + "' above its first use");
    }
    auto result = node(IrOp::Reference, span, visible_type(
        target.kind == SymbolKind::Alias ? alias_type(id) : target.type, lexical_owner(context)));
    result.symbol = id;
    if (target.kind == SymbolKind::Function)
        result.type = {TypeKind::Callable, target.name, id, {}};
    if (target.kind == SymbolKind::Field || target.kind == SymbolKind::Global ||
        target.kind == SymbolKind::Local || target.kind == SymbolKind::Parameter) {
        result.op = target.kind == SymbolKind::Field ? IrOp::Field : IrOp::Load;
    }
    auto owner = target.owner;
    if (implicit_receiver && owner != no_symbol && context.receiver != no_symbol && !static_member(id)) {
        bool own_receiver = false;
        for (auto current = context.receiver; current != no_symbol; current = symbol(current).base)
            own_receiver |= current == owner;
        if (!own_receiver && class_or_interface(symbol(context.receiver).kind)) {
            const auto views = nominal_views(program_, symbol(context.receiver).type);
            own_receiver = std::ranges::find(views, owner, &IrType::symbol) != views.end();
        }
        if (own_receiver && (target.kind == SymbolKind::Field || target.kind == SymbolKind::Function ||
                             target.kind == SymbolKind::Global)) {
            result.operands.push_back(receiver(context.receiver, span, context));
        }
    }
    if (implicit_receiver && result.operands.empty() && owner != no_symbol &&
        class_or_interface(symbol(owner).kind) &&
        (target.kind == SymbolKind::Field || target.kind == SymbolKind::Function))
        throw Diagnostic(span, "instance member '" + target.name + "' requires a receiver").with_code("E0508");
    return result;
}

IrNode Lowering::wrapped_member(const Expr& expr, const IrType& type, Context& context,
                               std::optional<IrNode> receiver) {
    const auto wrapper = primitive_wrapper(type);
    const auto message = "type " + describe(type) + " has no member '" + expr.text + "'";
    if (!wrapper) throw Diagnostic(expr.span, message).with_code("E0305");
    const auto file = library_files_.find(wrapper->path);
    if (file == library_files_.end()) {
        MissingPrimitiveWrapper missing(expr.span, message, std::string(wrapper->path));
        missing.with_code("E0305");
        throw missing;
    }
    const auto module = own_member(file->second, wrapper->module);
    if (module == no_symbol || symbol(module).kind != SymbolKind::Module)
        throw Diagnostic(expr.span, "invalid primitive wrapper for " + describe(type)).with_code("E0899");
    resolve(module);
    const auto method = member(module, expr.text, true);
    if (method == no_symbol || symbol(method).kind != SymbolKind::Function)
        throw Diagnostic(expr.span, message).with_code("E0305");
    const auto from = source_file(program_, lexical_owner(context));
    if (from != no_symbol && from != file->second && wrapper_imports_.emplace(from, module).second) {
        const auto dependency = add(SymbolKind::Import, "$primitive", expr.span, from);
        symbol(dependency).type = symbol(module).type;
    }
    auto result = reference(method, expr.span, context, false);
    result.operands.push_back(reference(module, expr.span, context, false));
    if (receiver) result.operands.push_back(std::move(*receiver));
    return result;
}

IrNode Lowering::select(const Expr& expr, Context& context, bool for_call) {
    const auto& operand = expr.operands.front();
    if (operand.kind == ExprKind::Name && operand.text == "super") {
        auto receiver = context.receiver;
        if (receiver == no_symbol || context.function == no_symbol || context.closure ||
            symbol(receiver).kind != SymbolKind::Class || symbol(receiver).base == no_symbol ||
            symbol(receiver).base == root_class_ ||
            symbol(context.function).name != "init" || expr.text != "init")
            throw Diagnostic(expr.span, "super.init is only available in a derived constructor").with_code("E0506");
        auto base = symbol(receiver).base;
        auto input = node(IrOp::Receiver, operand.span, symbol(base).type);
        input.symbol = receiver;
        auto target = own_member(base, "init");
        if (target != no_symbol) resolve(target);
        auto result = node(IrOp::Reference, expr.span, {TypeKind::Callable, "super.init", target, {}});
        result.symbol = target;
        result.operands.push_back(std::move(input));
        return result;
    }
    if (operand.kind == ExprKind::Name) {
        const auto builtin = primitive(operand.text);
        if (builtin && primitive_wrapper(*builtin) && find(operand.text, context, operand.span) == no_symbol)
            return wrapped_member(expr, *builtin, context);
        // `T.name` without a call (lowering_static.inc).
        if (const auto parameter = find(operand.text, context, operand.span);
            parameter != no_symbol && symbol(parameter).kind == SymbolKind::TypeParameter &&
            !module_parameter(program_, parameter)) {
            if (bound_requirement(parameter, expr.text, expr.span)) requirement_misuse(expr.span, expr.text, true);
            throw Diagnostic(expr.span, "unknown or inaccessible member '" + expr.text + "' of " + operand.text)
                .with_code("E0305")
                .label("no bound of '" + operand.text + "' requires a static function '" + expr.text + "'");
        }
    }
    // `Interface<...>.name` for a static requirement (lowering_static.inc).
    if (operand.kind == ExprKind::TypeApplication && !operand.operands.empty() &&
        operand.operands.front().kind == ExprKind::Name) {
        const auto named = find(operand.operands.front().text, context, operand.span);
        if (named != no_symbol && symbol(named).kind == SymbolKind::Interface &&
            static_requirement(own_member(named, expr.text)))
            requirement_misuse(expr.span, expr.text, false);
    }
    auto receiver = expression(operand, context);
    if (receiver.type.kind == TypeKind::Module && !symbol(receiver.type.symbol).generics.empty() &&
        operand.kind != ExprKind::TypeApplication)
        throw Diagnostic(operand.span, "a parameterized module requires module arguments").with_code("E0417");
    if (receiver.op == IrOp::Reflect && receiver.text == "object" && !receiver.type_arguments.empty()) {
        for (const auto& slot : receiver.body) {
            if (symbol(slot.symbol).exported && symbol(slot.symbol).name == expr.text)
                return slot.operands.front();
        }
    }
    if (receiver.op == IrOp::Load && !for_call) {
        if (const auto sheet = style_modules_.find(receiver.symbol); sheet != style_modules_.end()) {
            if (const auto name = sheet->second.classes.find(expr.text); name != sheet->second.classes.end()) {
                web_assets_.sheets[lexical_owner(context)].insert(receiver.symbol);
                auto result = node(IrOp::String, expr.span, string_type);
                result.text = name->second;
                return result;
            }
        }
    }
    if (auto extension = extension_member(expr, receiver, context, for_call)) return std::move(*extension);
    // `Optional<T>.None` names a variant of the type; only a value may be absent.
    const bool names_type = receiver.op == IrOp::Reference && receiver.symbol != no_symbol &&
        (symbol(receiver.symbol).kind == SymbolKind::Enum || symbol(receiver.symbol).kind == SymbolKind::Alias);
    // A record's derived members compare, hash and print an optional field
    // as a value (the generated member is marked implicit); a program reads
    // a member of an optional through `?.`, a test or `as` (E0592).
    const bool derived_value_member = expr.implicit && intrinsic_value_member(expr.text);
    if (!names_type && !derived_value_member && optional_payload(receiver.type))
        throw member_through_optional(expr, receiver.type, receiver, place_expr_ == &expr, context);
    auto nominal = receiver_type(receiver.type);
    if (nominal.kind != TypeKind::Object &&
        (receiver.op != IrOp::Reference ||
         (receiver.symbol != no_symbol && symbol(receiver.symbol).kind == SymbolKind::Variant)) &&
        intrinsic_value_member(expr.text)) {
        if (!value_members_supported(nominal)) {
            if (nominal.kind == TypeKind::Enum)
                throw Diagnostic(expr.span, "a payload of " + describe(nominal) + " does not support '" + expr.text + "'")
                    .with_code("E0305");
        } else {
            if (receiver.op == IrOp::Reference && nominal.kind == TypeKind::Enum &&
                has_enum_payload(program_, nominal.symbol)) {
                if (!symbol(receiver.symbol).payload_types.empty())
                    throw Diagnostic(operand.span, "enum variant requires a payload").with_code("E0427");
                receiver.op = IrOp::EnumConstruct;
            }
            // Ensure the root method contracts are available when a generic
            // instantiation or a composite operation encounters a class value.
            root_class();
            auto result = node(IrOp::Reference, expr.span, {TypeKind::Callable, expr.text, no_symbol, {}});
            result.operands.push_back(std::move(receiver));
            return result;
        }
    }
    if (nominal.kind == TypeKind::String && expr.text == "byte_length") {
        auto result = node(IrOp::TextLength, expr.span, int32_type);
        result.operands.push_back(std::move(receiver));
        return result;
    }
    if ((nominal.kind == TypeKind::String && (expr.text == "byte_at" || expr.text == "slice")) ||
        (nominal.kind == TypeKind::Float && expr.text == "to_bits")) {
        auto result = node(IrOp::Reference, expr.span, {TypeKind::Callable, expr.text, no_symbol, {}});
        result.operands.push_back(std::move(receiver));
        return result;
    }
    if (collection(nominal)) {
        if (expr.text == "length") {
            auto result = node(IrOp::Length, expr.span, int32_type);
            result.operands.push_back(std::move(receiver));
            return result;
        }
        if (nominal.kind == TypeKind::List && expr.text == "version") {
            auto result = node(IrOp::CollectionVersion, expr.span, uint64_type);
            result.operands.push_back(std::move(receiver));
            return result;
        }
        if (nominal.kind == TypeKind::List && (expr.text == "append" || expr.text == "remove_at")) {
            auto result = node(IrOp::Reference, expr.span, {TypeKind::Callable, expr.text, no_symbol, {}});
            result.operands.push_back(std::move(receiver));
            return result;
        }
        throw Diagnostic(expr.span, "type " + describe(nominal) + " has no member '" + expr.text + "'")
            .with_code("E0305");
    }
    if (nominal.kind == TypeKind::Char && expr.text == "code_point" && receiver.op != IrOp::Reference)
        return retired_code_point(expr, std::move(receiver));
    if (nominal.kind != TypeKind::Object && nominal.kind != TypeKind::Module &&
        nominal.kind != TypeKind::Enum && nominal.kind != TypeKind::Record) {
        if (for_call && primitive_wrapper(nominal) && receiver.op != IrOp::Reference)
            return wrapped_member(expr, nominal, context, std::move(receiver));
        if (receiver.op == IrOp::Reference && receiver.symbol != no_symbol &&
            symbol(receiver.symbol).kind == SymbolKind::Alias && primitive_wrapper(nominal))
            return wrapped_member(expr, nominal, context);
        throw Diagnostic(expr.span, "type " + describe(nominal) + " has no members").with_code("E0305");
    }
    if (nominal.kind == TypeKind::Enum &&
        (receiver.op != IrOp::Reference || receiver.symbol == no_symbol ||
         (symbol(receiver.symbol).kind != SymbolKind::Enum && symbol(receiver.symbol).kind != SymbolKind::Alias))) {
        throw Diagnostic(expr.span, "qualify a variant with its enum type").with_code("E0427");
    }
    bool type_reference = receiver.op == IrOp::Reference && receiver.symbol != no_symbol &&
        (class_or_interface(symbol(receiver.symbol).kind) ||
         symbol(receiver.symbol).kind == SymbolKind::Alias);
    if (nominal.kind == TypeKind::Object && (expr.text == "init" || expr.text == "deinit"))
        throw Diagnostic(expr.span, "lifecycle functions require new, super.init, or destroy").with_code("E0509");
    const bool exported = !inside(lexical_owner(context), nominal.symbol);
    auto target = type_reference || nominal.kind != TypeKind::Object
        ? member(nominal.symbol, expr.text, exported) : no_symbol;
    // A record's value also has the default members of its interfaces,
    // which specialization copies into the record.
    const bool views = nominal.kind == TypeKind::Object || (nominal.kind == TypeKind::Record && !type_reference);
    if (target == no_symbol && views)
        target = value_member(receiver.type, expr.text, exported);
    // A static requirement is not called through its interface or a value.
    if (static_requirement(target)) requirement_misuse(expr.span, expr.text, false);
    if (target == no_symbol && nominal.kind == TypeKind::Object) {
        for (const auto& view : nominal_views(program_, receiver.type))
            if (symbol(view.symbol).kind == SymbolKind::Interface && static_requirement(own_member(view.symbol, expr.text)))
                requirement_misuse(expr.span, expr.text, false);
    }
    if (target == no_symbol && nominal.kind == TypeKind::Module && expr.text == "Character" &&
        is_companion_of(program_, nominal.symbol, char_type)) {
        auto result = node(IrOp::Reference, expr.span, char_type);
        result.symbol = retired_character(nominal.symbol, expr.span, {});
        return result;
    }
    if (target == no_symbol) {
        auto error = Diagnostic(expr.span, "unknown or inaccessible member '" + expr.text + "' of " +
                                           describe(nominal)).with_code("E0305")
            .arg("kind", "member").arg("name", expr.text).arg("owner", describe(nominal));
        auto hidden = type_reference || nominal.kind != TypeKind::Object
            ? member(nominal.symbol, expr.text, false) : no_symbol;
        if (hidden == no_symbol && views) hidden = value_member(receiver.type, expr.text, false);
        if (hidden != no_symbol && exported) {
            not_exported(error, hidden);
        } else {
            error.label(describe(nominal) + " has no member '" + expr.text + "'");
            suggest_name(error, expr.span, expr.text,
                         member_names(type_reference || nominal.kind != TypeKind::Object ? nominal : receiver.type, exported),
                         "a member");
        }
        throw error;
    }
    auto result = reference(target, expr.span, context, false);
    if (constants_.contains(target)) return result;
    if (static_member(target)) {
        if (!type_reference) {
            const auto kind = symbol(target).kind;
            const auto declaring_type = symbol(symbol(target).owner).owner;
            if ((kind != SymbolKind::Global && kind != SymbolKind::Function) ||
                (kind == SymbolKind::Function && symbol(declaring_type).kind == SymbolKind::Interface)) {
                throw Diagnostic(expr.span, "static member '" + expr.text + "' requires a class or interface name")
                    .with_code("E0501");
            }
            result.operands.push_back(std::move(receiver));
        }
        return result;
    }
    const auto kind = symbol(target).kind;
    if (kind == SymbolKind::Variant) {
        if (!symbol(nominal.symbol).generics.empty() &&
            symbol(receiver.symbol).kind != SymbolKind::Alias &&
            operand.kind != ExprKind::TypeApplication)
            throw Diagnostic(expr.span, "qualify a generic enum variant with explicit type arguments")
                .with_code("E0419");
        result.type = nominal;
    }
    if (kind == SymbolKind::Field || kind == SymbolKind::Function || kind == SymbolKind::Global) {
        if (type_reference)
            throw Diagnostic(expr.span, "member '" + expr.text + "' requires an instance").with_code("E0508");
        check_family_access(target, receiver, expr.span);
        result.type = substitute(std::move(result.type),
                                 receiver_arguments(receiver.type, symbol(target).owner, receiver.symbol));
        result.operands.clear();
        result.operands.push_back(std::move(receiver));
        if (kind == SymbolKind::Field) return route_field(std::move(result), expr, context);
    }
    return result;
}

void Lowering::arguments(IrNode& call, const Expr& expr, std::size_t first, SymbolId target,
                         const Substitution& replacements, Context& context, std::size_t leading) {
    if (named_call(target, expr)) return named_arguments(call, expr, first, target, replacements, context, leading);
    auto params = target == no_symbol ? std::vector<SymbolId>{} : symbol(target).parameters;
    const auto variadic = target == no_symbol ? VariadicKind::None : symbol(target).variadic;
    const bool rest = variadic != VariadicKind::None;
    const auto fixed = params.size() - leading - (rest ? 1 : 0);
    const auto count = expr.operands.size() - first;
    if (count < fixed || (!rest && count != fixed)) {
        auto error = Diagnostic(expr.span, "expected " + std::string(rest ? "at least " : "") +
                                           std::to_string(fixed) + " argument(s)").with_code("E0407")
            .label("expected " + std::string(rest ? "at least " : "") + plural(fixed, "argument") + ", found " +
                   std::to_string(count));
        if (target != no_symbol && !symbol(target).span.file.empty())
            error.label(name_span(target), "'" + symbol(target).name + "' takes " +
                                               std::string(rest ? "at least " : "") + plural(fixed, "parameter"));
        if (count < fixed) error.note("parameter '" + symbol(params[count + leading]).name + "' is not given a value");
        throw error;
    }
    for (std::size_t i = 0; i < fixed; ++i) {
        auto expected = visible_type(substitute(symbol(params[i + leading]).type, replacements), lexical_owner(context));
        const auto& parameter = symbol(params[i + leading]);
        if (!parameter.span.file.empty()) {
            const auto* function = entries_[target].declaration;
            const auto index = i + leading;
            expected_origin_ = ExpectedOrigin{parameter.span, "parameter '" + parameter.name + "' is declared here",
                function && index < function->parameters.size() ? &function->parameters[index].type : nullptr,
                false, native_declaration(program_, target)};
        }
        call.operands.push_back(argument_value(expr, i + first, expected, context));
    }
    if (!rest) return;
    auto pack = node(IrOp::Collection, expr.span, substitute(symbol(params.back()).type, replacements));
    const auto& element = pack.type.arguments.front();
    for (std::size_t i = fixed; i < count; ++i) {
        const auto& input = expr.operands[i + first];
        pack.operands.push_back(variadic == VariadicKind::Untyped
            ? pack_argument(input, element, context, native_declaration(program_, target)) : argument_value(expr, i + first, element, context));
    }
    call.operands.push_back(std::move(pack));
}

// The interface Std.Core.Convertible.Convertible<T>, which the trusted
// library declares in its own module file.
bool Lowering::convertible_interface(SymbolId id) const {
    return neura::convertible_interface(program_, id) && symbol(id).generics.size() == 1;
}

bool Lowering::convertible_view(const IrType& view) const {
    return view.kind == TypeKind::Object && view.arguments.size() == 1 && convertible_interface(view.symbol);
}

// `source as target` on a class, interface or bounded type parameter that
// conforms to Convertible<target> (Types.md, Conversions): the `convert`
// alternative of the class, its base or an interface that returns `target`,
// or else the interface's requirement, which dispatch selects by the
// result type. No symbol where the source does not conform.
SymbolId Lowering::cast_method(const IrType& source, const IrType& target) {
    if (source.kind != TypeKind::Object && source.kind != TypeKind::TypeParameter &&
        !(source.kind == TypeKind::Record && record_class(source.symbol)))
        return no_symbol;
    const auto views = nominal_views(program_, source);
    const auto conformance = std::ranges::find_if(views, [&](const IrType& view) {
        return convertible_view(view) && view.arguments.front() == target;
    });
    if (conformance == views.end()) return no_symbol;
    const auto requirement = own_member(conformance->symbol, "convert");
    // A class's own alternative or its nearest base's: dispatch runs the
    // most derived one.
    if ((source.kind == TypeKind::Object || source.kind == TypeKind::Record) &&
        symbol(source.symbol).kind == SymbolKind::Class)
        if (const auto found = inherited_conversion(source.symbol, source, target); found != no_symbol)
            return found;
    if (requirement == no_symbol) return no_symbol;
    resolve(requirement);
    return requirement;
}

std::optional<IrNode> Lowering::exact_conversion(IrNode& source, const IrType& target, const Span& span) {
    if (const auto method = cast_method(source.type, target); method != no_symbol)
        return cast_call(method, std::move(source), target, span);
    const auto* payload = optional_payload(target);
    if (!payload) return std::nullopt;
    const auto inner = *payload;
    auto converted = exact_conversion(source, inner, span);
    if (!converted) return std::nullopt;
    return lift(std::move(*converted), target, span);
}

std::pair<SymbolId, IrType> Lowering::argument_conversion(const IrType& source, const IrType& expected) {
    if (const auto method = cast_method(source, expected); method != no_symbol) return {method, expected};
    const auto* payload = optional_payload(expected);
    if (!payload) return {no_symbol, {}};
    const auto inner = *payload;
    return argument_conversion(source, inner);
}

IrNode Lowering::cast_call(SymbolId target, IrNode source, const IrType& type, const Span& span) {
    if (const auto view = conversion_view(source.type, target, &type, span))
        source = through_view(std::move(source), *view, span);
    auto result = node(IrOp::VirtualCall, span, type);
    result.symbol = target;
    result.operands.push_back(std::move(source));
    return result;
}

bool has_type_parameter(const IrType& type) {
    return type.kind == TypeKind::TypeParameter || std::ranges::any_of(type.arguments, has_type_parameter);
}

// An optional argument of a variadic parameter (Types.md, Optional types):
// a class or interface reference `C?` packs into `Argument.Object` when that
// variant's payload is optional, its absence included; any other optional
// is refused, since packing it as its text would hide the absence.
std::optional<IrNode> Lowering::optional_variadic(IrNode& input, SymbolId object, const Span& span,
                                                  Context& context) {
    const auto* inner = optional_payload(input.type);
    if (!inner) return std::nullopt;
    // A copy: fitting can add symbols, which moves the table.
    const auto payload = symbol(object).payload_types;
    if (optional_reference(input.type) && !payload.empty() && optional_payload(payload.front())) {
        const auto expected = payload.front();
        auto fitted = fit_optional(std::move(input), expected, span, context);
        require_type(fitted.type, expected, span);
        return fitted;
    }
    throw Diagnostic(span, "cannot pack " + describe(input.type) + " as a variadic argument").with_code("E0403")
        .label("this has type " + describe(input.type) + ", which may be absent")
        .help("give a value for absence with '?" "?', or test it first so that it is present");
}

// Whether `as T` can follow `expr` without parentheses: `as` takes a unary
// operand, so an operand of a binary operator, a range, a conditional, a
// lambda or a test needs them. A parenthesised expression has its own.
bool casts_without_parentheses(const Expr& expr) {
    if (const auto text = source_text(expr.span); text && text->size() >= 2 && text->front() == '(' &&
                                                  text->back() == ')') {
        int depth = 0;
        for (std::size_t i = 0; i < text->size(); ++i) {
            if ((*text)[i] == '(') ++depth;
            else if ((*text)[i] == ')' && --depth == 0) return i + 1 == text->size();
        }
    }
    switch (expr.kind) {
    case ExprKind::Name:
    case ExprKind::Integer:
    case ExprKind::Float:
    case ExprKind::String:
    case ExprKind::Boolean:
    case ExprKind::Unary:
    case ExprKind::Member:
    case ExprKind::Call:
    case ExprKind::Index:
    case ExprKind::Cast:
    case ExprKind::NamedVariant:
    case ExprKind::Nil:
    case ExprKind::TypeApplication:
        return true;
    case ExprKind::New: {
        const auto text = source_text(expr.span);
        return text && text->ends_with(')');
    }
    default:
        return false;
    }
}

// `type` as source can write it where `span` stands: a primitive by its
// name, a declared type by the name or the qualified path that reaches it
// there, with its type arguments; nothing where no written name reaches it.
std::optional<std::string> Lowering::written_type(const IrType& type, const Context& context, const Span& span) {
    // `T?` for an optional, whether or not `Optional` is imported here. A
    // function type before `?` would need parentheses the fix does not
    // write, so it is not named.
    if (const auto* payload = optional_payload(type)) {
        if (payload->kind == TypeKind::Callable) return std::nullopt;
        if (auto inner = written_type(*payload, context, span)) return *inner + "?";
        return std::nullopt;
    }
    switch (type.kind) {
    case TypeKind::Bool:
    case TypeKind::String:
    case TypeKind::Integer:
    case TypeKind::Float:
        return type.name;
    case TypeKind::Array:
    case TypeKind::List:
        if (auto element = written_type(type.arguments.front(), context, span))
            return type.kind == TypeKind::Array ? *element + "[" + type.name + "]" : "List<" + *element + ">";
        return std::nullopt;
    case TypeKind::Tuple: {
        if (type.arguments.empty()) return std::nullopt;
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            auto element = written_type(type.arguments[i], context, span);
            if (!element) return std::nullopt;
            text += (i ? ", " : "") + *element;
        }
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    case TypeKind::Callable: {
        // A function value's type: `func(A, B) -> R`.
        if (!is_function_value(type)) return std::nullopt;
        std::string text = "func(";
        for (std::size_t i = 0; i + 1 < type.arguments.size(); ++i) {
            auto parameter = written_type(type.arguments[i], context, span);
            if (!parameter) return std::nullopt;
            text += (i ? ", " : "") + *parameter;
        }
        text += ")";
        if (type.arguments.back().kind == TypeKind::Void) return text;
        auto result = written_type(type.arguments.back(), context, span);
        if (!result) return std::nullopt;
        return text + " -> " + *result;
    }
    case TypeKind::Object:
    case TypeKind::Enum:
        break;
    default:
        return std::nullopt;
    }
    if (type.symbol == no_symbol || type.symbol >= program_.symbols.size()) return std::nullopt;
    const auto target = type.symbol;
    const auto reaches = [&](const std::string& head, SymbolId expected) {
        SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
        try {
            auto found = find_unrecorded(head, context, span);
            if (found != no_symbol && (symbol(found).kind == SymbolKind::Import || symbol(found).kind == SymbolKind::Alias)) {
                resolve(found);
                found = symbol(found).type.symbol;
            }
            return found == expected;
        } catch (const Diagnostic&) {
            return false;
        }
    };
    std::string name;
    if (reaches(symbol(target).name, target)) {
        name = symbol(target).name;
    } else {
        // The path through an enclosing module that a written name reaches,
        // as an import alias reaches the module it imports.
        std::string suffix = "." + symbol(target).name;
        for (auto owner = symbol(target).owner; owner != no_symbol && name.empty(); owner = symbol(owner).owner) {
            if (symbol(owner).kind == SymbolKind::File) break;
            for (auto scope = context.owner; scope != no_symbol && name.empty(); scope = symbol(scope).owner) {
                const auto names = entries_[scope].names;
                for (const auto& [written, id] : names) {
                    if (written.empty() || written.front() == '$') continue;
                    auto visible = id;
                    if (symbol(id).kind == SymbolKind::Import || symbol(id).kind == SymbolKind::Alias) {
                        resolve(id);
                        visible = symbol(id).type.symbol;
                    }
                    if (visible == owner && reaches(written, owner)) {
                        name = written + suffix;
                        break;
                    }
                }
            }
            suffix = "." + symbol(owner).name + suffix;
        }
    }
    if (name.empty()) return std::nullopt;
    if (type.arguments.empty()) return name;
    name += "<";
    for (const auto& argument : type.arguments) {
        auto written = written_type(argument, context, span);
        if (!written) return std::nullopt;
        name += (name.back() == '<' ? "" : ", ") + *written;
    }
    return name + ">";
}

IrNode Lowering::implicit_conversion(SymbolId method, IrNode argument, const Expr& input, const IrType& target,
                                     const Context& context, const TypeSyntax* declared) {
    // The type as the parameter declares it, where that spelling names it
    // at the argument too, or else as written_type spells it.
    std::optional<std::string> written;
    if (declared && declared->span.file == input.span.file) {
        SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
        try {
            if (type(*declared, context) == target) written = source_text(declared->span);
        } catch (const Diagnostic&) {
        }
    }
    if (!written) written = written_type(target, context, input.span);
    const auto shown = written ? *written : describe(target);
    auto typing = Diagnostic(input.span, "an argument is not converted implicitly; write 'as " + shown + "'")
                      .with_code("E0584");
    typing.arg("target", shown);
    if (written) {
        typing.arg("written", *written);
        if (!casts_without_parentheses(input)) typing.arg("parentheses", "yes");
    } else {
        typing.arg("declined", "the type " + describe(target) + " has no name that reaches it here");
    }
    auto* sink = DiagnosticSink::current();
    if (!sink) throw typing.label("converts to " + shown + " only through its Convertible conformance");
    report_typing(*sink, std::move(typing));
    return cast_call(method, std::move(argument), target, input.span);
}

IrNode Lowering::pack_argument(const Expr& expr, const IrType& argument, Context& context, bool native) {
    auto input = value(expr, context);
    if (native && contains_pointer_type(program_, input.type))
        throw Diagnostic(expr.span, "a managed pointer is not a native value in Std.DynamicForeign").with_code("E0403");
    if (input.type == argument) return input;
    if (input.type.kind == TypeKind::Any)
        throw any_operation(expr.span, "formatting")
            .note("an untyped variadic parameter formats its arguments; an any is not formatted");
    // An argument for native code whose type names a type parameter is
    // checked for a managed pointer at each instantiation (E0403). The
    // carrier keeps its origin until specialization knows the type, and it
    // goes around the value as written: the lift to the optional payload of
    // `Argument.Object`, or an upcast, would hide the parameter.
    const bool deferred = native && has_type_parameter(input.type);
    const auto defer = [&](IrNode value) {
        auto carrier = node(IrOp::ScopedValue, expr.span, value.type);
        carrier.text = native_argument_packing;
        carrier.body.push_back(std::move(value));
        return carrier;
    };
    if (deferred && optional_payload(input.type)) input = defer(std::move(input));
    if (auto object = optional_variadic(input, own_member(argument.symbol, "Object"), expr.span, context)) {
        auto packed = node(IrOp::EnumConstruct, expr.span, argument);
        packed.symbol = own_member(argument.symbol, "Object");
        packed.operands.push_back(std::move(*object));
        return packed;
    }
    auto variant_name = "Text";
    const IrType* numeric_type = nullptr;
    if (auto integer = specified_integer_format(input.type)) {
        variant_name = integer->is_signed ? "Signed" : "Unsigned";
        numeric_type = integer->is_signed ? &int64_type : &uint64_type;
    } else if (input.type.kind == TypeKind::Float) {
        if (input.type.name == "float16") variant_name = "Floating16";
        else if (input.type.name == "bfloat16") variant_name = "BFloating16";
        else if (input.type.name == "float32") variant_name = "Floating32";
        else variant_name = "Floating";
    } else if (input.type.kind == TypeKind::Bool) {
        variant_name = "Boolean";
    } else if (class_reference(input.type)) {
        reject_erasure(input.type, symbol(root_class()).type, expr.span);
        variant_name = "Object";
        if (deferred) input = defer(std::move(input));
        const auto payload = symbol(own_member(argument.symbol, "Object")).payload_types;
        if (!payload.empty() && optional_payload(payload.front()))
            input = fit_optional(std::move(input), IrType(payload.front()), expr.span, context);
    } else if (input.type != string_type) {
        if (!value_members_supported(input.type))
            throw Diagnostic(expr.span, "cannot pack " + describe(input.type) +
                                        " as a variadic argument; pass its text representation explicitly")
                .with_code("E0403");
        auto text = node(IrOp::ValueText, expr.span, string_type);
        if (deferred) text.text = native_argument_packing;
        text.operands.push_back(std::move(input));
        input = std::move(text);
    }
    if (numeric_type && *numeric_type != input.type) {
        auto widened = node(IrOp::Convert, expr.span, *numeric_type);
        widened.operands.push_back(std::move(input));
        input = std::move(widened);
    }
    auto packed = node(IrOp::EnumConstruct, expr.span, argument);
    packed.symbol = own_member(argument.symbol, variant_name);
    packed.operands.push_back(std::move(input));
    return packed;
}

Substitution Lowering::enum_arguments(const IrType& type) const {
    Substitution result;
    const auto& generics = symbol(type.symbol).generics;
    for (std::size_t i = 0; i < generics.size(); ++i)
        result.emplace(generics[i], type.arguments[i]);
    return result;
}

IrNode Lowering::enum_construct(const IrNode& target, const Expr& expr, Context& context) {
    const auto variant = target.symbol;
    const auto names = symbol(variant).payload_names;
    const bool named = expr.kind == ExprKind::NamedVariant;
    reject_labels(expr, 1, "an enum constructor; a named payload is written 'Variant { name: value }'");
    const auto fields = symbol(variant).payload_types;
    if (named && names.empty() && !entries_[variant].declaration)
        throw Diagnostic(expr.span, "imported variant has no named payload fields").with_code("E0427")
            .help("if this variant declares named fields, rebuild its .nir with NeuraIR 1.13");
    if (fields.empty() || !expr.type_arguments.empty() || named != !names.empty())
        throw Diagnostic(expr.span, "use the variant's declared payload constructor").with_code("E0427");
    if (fields.size() != expr.operands.size() - 1)
        throw Diagnostic(expr.span, "expected " + std::to_string(fields.size()) + " enum payload field(s)")
            .with_code("E0427");
    auto result = node(IrOp::EnumConstruct, expr.span, target.type);
    result.symbol = variant;
    const auto replacements = enum_arguments(target.type);
    std::set<std::string> seen;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        auto index = i;
        if (named) {
            const auto& name = expr.field_names[i];
            const auto field = std::ranges::find(names, name);
            if (field == names.end() || !seen.insert(name).second)
                throw Diagnostic(expr.span, "unknown or repeated enum payload field '" + name + "'").with_code("E0427");
            index = static_cast<std::size_t>(field - names.begin());
            if (i != 0) result.text += ',';
            result.text += std::to_string(index);
        }
        const auto field = substitute(fields[index], replacements);
        result.operands.push_back(value(expr.operands[i + 1], context, &field));
    }
    return result;
}

#include "lowering_tables.inc"

IrNode Lowering::tuple(const Expr& expr, Context& context, const IrType* expected) {
    if (expr.operands.empty() || (expected && expr.operands.size() != expected->arguments.size()))
        throw Diagnostic(expr.span, "tuple literal has the wrong number of elements").with_code("E0426");
    auto result = node(IrOp::Tuple, expr.span, expected ? *expected : IrType{TypeKind::Tuple, {}, no_symbol, {}});
    for (std::size_t i = 0; i < expr.operands.size(); ++i) {
        auto element = value(expr.operands[i], context, expected ? &expected->arguments[i] : nullptr);
        if (!expected) result.type.arguments.push_back(element.type);
        result.operands.push_back(std::move(element));
    }
    return result;
}

std::optional<IrNode> Lowering::primitive_call(const Expr& expr, Context& context) {
    const auto& callee = expr.operands.front();
    if (callee.kind != ExprKind::Member || callee.operands.front().kind != ExprKind::Name) return std::nullopt;
    const auto& name = callee.operands.front().text;
    if (find(name, context, expr.span) != no_symbol) return std::nullopt;
    const auto target = primitive(name);
    if (!target) return std::nullopt;
    const bool from_utf8 = target->kind == TypeKind::String && callee.text == "from_utf8";
    const auto bits_type = callee.text == "from_bits" ? float_bits_type(*target) : std::nullopt;
    if (!from_utf8 && !bits_type) return std::nullopt;
    reject_labels(expr, 1, "a call of an intrinsic member");
    if (!expr.type_arguments.empty() || expr.operands.size() != 2)
        throw Diagnostic(expr.span, "expected one argument and no type arguments").with_code("E0407");
    const auto& input = expr.operands[1];
    if (bits_type) {
        auto result = node(IrOp::ReinterpretFloat, expr.span, *target);
        result.operands.push_back(value(input, context, &*bits_type));
        return result;
    }
    const auto byte_array = collection_type(TypeKind::Array, uint8_type);
    auto bytes = value(input, context, input.kind == ExprKind::Collection ? &byte_array : nullptr);
    if (!collection(bytes.type) || bytes.type.arguments.front() != uint8_type)
        throw Diagnostic(input.span, "string.from_utf8 requires an array or list of bytes").with_code("E0403");
    auto result = node(IrOp::TextFromUtf8, expr.span, {TypeKind::Tuple, {}, no_symbol, {bool_type, string_type}});
    result.operands.push_back(std::move(bytes));
    return result;
}

IrNode Lowering::call(const Expr& expr, Context& context, const IrType* expected) {
    if (!expr.operands.empty())
        progress::report(progress::Stage::NeuraIR, "Resolve call", expr.operands.front().text, &expr.span);
    // The type the call is expected to have, which selects among the
    // alternatives of a `convert` (select_overload); every call sets its own.
    struct ExpectedResult {
        const IrType*& slot;
        const IrType* saved;
        ~ExpectedResult() { slot = saved; }
    } expected_result{call_result_, std::exchange(call_result_, expected)};
    if (!expr.operands.empty() && expr.operands.front().kind == ExprKind::Name &&
        expr.operands.front().text == "retain_cell_storage" &&
        trusted_pointer_declaration(program_, lexical_owner(context))) {
        if (expr.operands.size() != 2 || !expr.type_arguments.empty() || !expr.labels.empty())
            throw Diagnostic(expr.span, "retain_cell_storage takes one cell and no type arguments").with_code("E0407");
        auto cell = value(expr.operands[1], context);
        if (cell.type.kind != TypeKind::Object || !cell_class(program_, cell.type.symbol))
            throw Diagnostic(cell.span, "retain_cell_storage requires a live Std.Core.Cell").with_code("E0403");
        auto retained = node(IrOp::RetainCellStorage, expr.span, cell.type);
        retained.operands.push_back(std::move(cell));
        return retained;
    }
    if (!expr.operands.empty() && expr.operands.front().kind == ExprKind::Name &&
        expr.operands.front().text == "register_soft_cell" &&
        trusted_pointer_declaration(program_, lexical_owner(context))) {
        if (expr.operands.size() != 2 || !expr.type_arguments.empty() || !expr.labels.empty())
            throw Diagnostic(expr.span, "register_soft_cell takes one cell and no type arguments").with_code("E0407");
        auto soft = value(expr.operands[1], context);
        if (soft.type.kind != TypeKind::Object)
            throw Diagnostic(soft.span, "register_soft_cell requires a soft cell object").with_code("E0403");
        auto registered = node(IrOp::RegisterSoftCell, expr.span, soft.type);
        registered.operands.push_back(std::move(soft));
        return registered;
    }
    if (!expr.operands.empty() && expr.operands.front().kind == ExprKind::Name &&
        expr.operands.front().text == "retain_object_storage" &&
        trusted_pointer_declaration(program_, lexical_owner(context))) {
        if (expr.operands.size() != 2 || !expr.type_arguments.empty() || !expr.labels.empty())
            throw Diagnostic(expr.span, "retain_object_storage takes one value and no type arguments").with_code("E0407");
        auto target = value(expr.operands[1], context);
        auto retained = node(IrOp::RetainObjectStorage, expr.span, target.type);
        retained.operands.push_back(std::move(target));
        return retained;
    }

    const auto& callee_expr = expr.operands.front();
    if (callee_expr.kind == ExprKind::OptionalMember) return optional_access(callee_expr, &expr, context);
    if (auto result = primitive_call(expr, context)) return std::move(*result);
    if (auto result = style_module_name(expr, context)) return std::move(*result);
    if (auto result = route_call(expr, context)) return std::move(*result);
    if (auto result = conformance_call(expr, context)) return std::move(*result);
    // `spawn (f)(x)` parses as a call of a function named spawn. Without one,
    // say what the form requires (Concurrency.md section 4.4).
    if (callee_expr.kind == ExprKind::Name && callee_expr.text == "spawn" && expr.open &&
        find("spawn", context, callee_expr.span) == no_symbol)
        throw Diagnostic(*expr.open, "a spawn operand begins with a name; bind the callee to a name first")
            .with_code("E0603");
    auto callee = callee_expr.kind == ExprKind::Member
        ? (callee_expr.operands.front().kind == ExprKind::OptionalMember ? member_of_optional(callee_expr, context, true)
                                                                         : select(callee_expr, context, true))
        : expression(callee_expr, context);
    if (callee.symbol != no_symbol && symbol(callee.symbol).kind == SymbolKind::Function)
        if (auto built = build_call(expr, context, callee.symbol)) return std::move(*built);
    if (type_functions_.contains(callee.symbol) && !context.type_value)
        throw Diagnostic(expr.span, "a type value cannot be used as a number").with_code("E1504");
    if (compile_only_.contains(callee.symbol) && !context.evaluating && !compile_only_.contains(context.function))
        throw Diagnostic(expr.span, "a comptime function can only be called at compile time").with_code("E1501");
    if (templates_.contains(callee.symbol) && symbol(callee.symbol).kind == SymbolKind::Alias) {
        const auto cls = specialize_type(callee.symbol, expr.type_arguments, expr.span, context);
        if (!record_class(cls)) throw Diagnostic(expr.span, "expected a record").with_code("E0423");
        return construct_record(expr, context, symbol(cls).type, 1);
    }
    if (templates_.contains(callee.symbol)) return specialize_call(expr, context, std::move(callee), expected);
    if (callee.op == IrOp::Reference && callee.symbol != no_symbol &&
        symbol(callee.symbol).kind == SymbolKind::Variant) {
        return enum_construct(callee, expr, context);
    }
    if (callee.type.kind == TypeKind::Callable && callee.type.name == "[extension]")
        return extension_call(expr, std::move(callee), context, expected);
    if (is_function_value(callee.type)) {
        reject_labels(expr, 1, "a call of a function value");
        if (!expr.type_arguments.empty()) throw Diagnostic(expr.span, "function values take no type arguments")
            .with_code("E0417");
        const auto signature = callee.type.arguments;
        if (expr.operands.size() != signature.size()) {
            throw Diagnostic(expr.span, "expected " + std::to_string(signature.size() - 1) + " argument(s)")
                .with_code("E0407");
        }
        auto result = node(IrOp::CallClosure, expr.span, signature.back());
        result.operands.push_back(std::move(callee));
        for (std::size_t i = 1; i < expr.operands.size(); ++i) {
            result.operands.push_back(value(expr.operands[i], context, &signature[i - 1], true));
        }
        check_exclusive_borrows(result);
        return result;
    }
    // `R(...)`: a record is constructed without `new` (Types.md, Records).
    if (callee.op == IrOp::Reference && callee.type.kind == TypeKind::Record && record_class(callee.symbol) &&
        callee.operands.empty())
        return construct_record(expr, context, written_record_type(expr, context, callee.type, expected), 1);
    if (callee.type.kind != TypeKind::Callable)
        throw Diagnostic(expr.operands.front().span, "expression is not callable").with_code("E0423");
    auto target = callee.symbol;
    auto result = node(IrOp::Call, expr.span);
    result.symbol = target;
    if (callee.type.name == "super.init") {
        const auto& first = entries_[context.function].declaration->body.front();
        if (expr.span.offset != first.expressions.front().span.offset) {
            throw Diagnostic(expr.span, "super.init must be the first statement of the constructor").with_code("E0506");
        }
        if (!expr.type_arguments.empty())
            throw Diagnostic(expr.span, "super.init takes no type arguments").with_code("E0417");
        if (target == no_symbol)
            require_implicit_constructor(callee.operands.front().type.symbol, expr.span);
        else {
            check_base_constructor(target, expr.span, lexical_owner(context));
            check_tagged_use(program_, target, expr.span, lexical_owner(context));
        }
        result.op = IrOp::BaseInitialize;
        result.operands = std::move(callee.operands);
        result.symbol = select_overload(target, expr, 1, {}, context, result);
        return finish_call(std::move(result));
    }
    if (target == no_symbol) {
        reject_labels(expr, 1, "a call of an intrinsic member");
        if (const auto operation = intrinsic_value_member(callee.type.name)) {
            const bool equality = *operation == IrOp::ValueEquals;
            if (!expr.type_arguments.empty() || expr.operands.size() != (equality ? 2U : 1U))
                throw Diagnostic(expr.span, equality ? "equals requires one argument" :
                                                      "hash_code and to_string take no arguments").with_code("E0407");
            auto input = std::move(callee.operands.front());
            const auto input_type = input.type;
            result.op = *operation;
            result.type = equality ? bool_type : *operation == IrOp::ValueHash ? uint32_type : string_type;
            result.operands.push_back(std::move(input));
            if (equality) result.operands.push_back(value(expr.operands[1], context, &input_type));
            return result;
        }
        if (callee.type.name == "to_bits" || callee.type.name == "byte_at" || callee.type.name == "slice") {
            const auto& method = callee.type.name;
            const std::size_t count = method == "to_bits" ? 0 : method == "byte_at" ? 1 : 2;
            if (!expr.type_arguments.empty() || expr.operands.size() != count + 1)
                throw Diagnostic(expr.span, "expected " + std::to_string(count) + " argument(s) and no type arguments")
                    .with_code("E0407");
            auto input = std::move(callee.operands.front());
            if (method == "to_bits") {
                result.op = IrOp::ReinterpretFloat;
                result.type = float_bits_type(input.type).value();
            } else if (method == "byte_at") {
                result.op = IrOp::TextByteAt;
                result.type = uint8_type;
            } else {
                result.op = IrOp::TextSlice;
                result.type = string_type;
            }
            result.operands.push_back(std::move(input));
            for (std::size_t index = 1; index <= count; ++index)
                result.operands.push_back(value(expr.operands[index], context, &int32_type));
            return result;
        }
        if (!expr.type_arguments.empty() || expr.operands.size() != 2)
            throw Diagnostic(expr.span, "expected one argument and no type arguments").with_code("E0407");
        auto receiver = std::move(callee.operands.front());
        if (callee.type.name == "append") {
            result.op = IrOp::Append;
            auto element = value(expr.operands[1], context, &receiver.type.arguments.front());
            require_scope_local(receiver, element.type, element.span, context);
            result.operands = {std::move(receiver), std::move(element)};
        } else {
            result.op = IrOp::RemoveAt;
            auto index = value(expr.operands[1], context);
            if (index.type.kind != TypeKind::Integer)
                throw Diagnostic(index.span, "collection index must be an integer").with_code("E0414");
            result.operands = {std::move(receiver), std::move(index)};
        }
        return result;
    }
    if (symbol(target).kind != SymbolKind::Function)
        throw Diagnostic(expr.span, "expression is not callable").with_code("E0423");
    resolve(target);
    if (has_tag(symbol(target), TagId::Component))
        throw Diagnostic(expr.span, "direct call of a component").with_code("E1017")
            .label("use '<" + symbol(target).name + " />' in a template or pass the component to 'mount'");
    if (endpoint_adapter_ != no_symbol)
        if (auto hook = endpoint_hook(expr, target, context)) return std::move(*hook);
    if (const auto bound = scheduler_bindings_.find(target); bound != scheduler_bindings_.end()) {
        // A copy: type() can add symbols.
        auto replacements = call_type_arguments(target, expr, {}, context, expected);
        arguments(result, expr, 1, target, replacements, context);
        result.op = IrOp::SchedulerCall;
        result.symbol = no_symbol;
        result.text = bound->second;
        result.type = substitute(symbol(target).type, replacements);
        // A typed operation carries its type argument to the scheduler.
        if (scheduler_operation(bound->second)->typed) {
            result.type_arguments.push_back(replacements.at(symbol(target).generics.front()));
        }
        if (bound->second == "request.take" && unit_enum(result.type)) {
            // A service that succeeds with no value: the take carries void
            // and the call is Unit.Value.
            const auto unit_type = result.type;
            result.type_arguments = {IrType{TypeKind::Void, "void", no_symbol, {}}};
            result.type = IrType{TypeKind::Void, "void", no_symbol, {}};
            auto scoped = node(IrOp::ScopedValue, expr.span, unit_type);
            auto discard = node(IrOp::Discard, expr.span);
            discard.operands.push_back(finish_call(std::move(result)));
            scoped.body.push_back(std::move(discard));
            auto value = node(IrOp::Reference, expr.span, unit_type);
            value.symbol = library_variant(unit_type.symbol, "Value", expr.span);
            scoped.body.push_back(std::move(value));
            return scoped;
        }
        return finish_call(std::move(result));
    }
    if (!callee.operands.empty() && symbol(target).owner != callee.operands.front().type.symbol)
        inherit_interface_nil_defaults(target, callee.operands.front().type);
    auto qualifier = static_qualifier(callee);
    // A receiver with several instances of Convertible<T> calls the
    // requirement of the one whose T is expected.
    if (!callee.operands.empty())
        if (const auto view = conversion_view(callee.operands.front().type, target, expected, expr.span))
            callee.operands.front() = through_view(std::move(callee.operands.front()), *view, expr.span);
    auto replacements = callee.operands.empty() ? Substitution{}
        : receiver_arguments(callee.operands.front().type, symbol(target).owner, callee.operands.front().symbol);
    auto generics = symbol(target).generics;
    auto instantiated = call_type_arguments(target, expr, replacements, context, expected);
    for (auto generic : generics) result.type_arguments.push_back(instantiated.at(generic));
    if (module_intrinsic(program_, target, "inject") && !injection_target(program_, result.type_arguments))
        throw Diagnostic(expr.type_arguments.empty() ? expr.span : expr.type_arguments.front().span,
                         "Std.Modules.inject requires module<Base> for an .Injectable contract").with_code("E0418");
    replacements.merge(std::move(instantiated));
    // An argument handed to overload selection below and not taken, as when
    // an error stops the call first, is not left for another lowering of
    // this expression.
    struct HandedArgument {
        std::map<const Expr*, std::vector<std::optional<IrNode>>>& inferred;
        const Expr* key;
        bool handed = false;
        ~HandedArgument() {
            if (!handed) return;
            if (const auto found = inferred.find(key); found != inferred.end() && found->second.size() > 1)
                found->second[1].reset();
        }
    } handed{inferred_, &expr};
    // `equals` of the root class on a type parameter is the value member,
    // as on an unbounded one: an instance of an interface bound may be a
    // value (a float64 is Additive), which has no virtual `equals`, and on a
    // class ValueEquals calls the class's `equals` (Types.md, Equality).
    if (!callee.operands.empty() && callee.operands.front().type.kind == TypeKind::TypeParameter &&
        symbol(target).owner == root_class_ && symbol(target).name == "equals" && expr.operands.size() == 2 &&
        expr.type_arguments.empty()) {
        // An argument of another type keeps the call of the root's
        // `equals(other: class)`. The argument is lowered once: here, or
        // before the call (equals_comparison), and then handed to overload
        // selection through inferred_, which would lower it the same way
        // (without an expected type); an argument typed by its parameter
        // cannot be a T and is left to it.
        std::optional<IrNode> argument;
        if (const auto found = inferred_.find(&expr); found != inferred_.end() && found->second.size() > 1 &&
                                                       found->second[1]) {
            argument = std::move(*found->second[1]);
            found->second[1].reset();
        } else if (!overload_contextual(expr.operands[1])) {
            argument = value(expr.operands[1], context);
        }
        if (argument && argument->type == callee.operands.front().type) {
            result.op = IrOp::ValueEquals;
            result.type = bool_type;
            result.operands.push_back(std::move(callee.operands.front()));
            result.operands.push_back(std::move(*argument));
            return result;
        }
        if (argument) {
            // Taken by select_overload below.
            auto& entry = inferred_[&expr];
            if (entry.size() < 2) entry.resize(2);
            entry[1] = std::move(argument);
            handed.handed = true;
        }
    }
    if (symbol(target).external) {
        result.op = IrOp::ExternalCall;
    } else if (!callee.operands.empty()) {
        result.op = IrOp::VirtualCall;
    } else if (!symbol(target).has_body) {
        throw Diagnostic(expr.span, "function requires an implementation").with_code("E0434");
    }
    std::optional<IrType> wrapped_receiver;
    if (callee.operands.size() == 2) wrapped_receiver = callee.operands[1].type;
    if (result.op != IrOp::ExternalCall) {
        result.operands = std::move(callee.operands);
    } else if (wrapped_receiver) {
        result.operands.push_back(std::move(callee.operands[1]));
    }
    // Only the wrapper module is a dispatch qualifier. The primitive itself
    // is the first ordinary argument and evaluates before the other arguments.
    struct MountArguments {
        const Expr*& slot;
        const Expr* saved;
        ~MountArguments() { slot = saved; }
    } mounting{component_mount_, std::exchange(component_mount_, nullptr)};
    if (symbol(target).name == "mount") {
        const auto file = source_file(program_, target);
        if (file != no_symbol && (symbol(file).library_path == "std/ui.nra" ||
                                  symbol(file).library_path == "std/web.nra"))
            component_mount_ = &expr;
    }
    result.symbol = select_overload(target, expr, 1, replacements, context, result,
                                    wrapped_receiver ? &*wrapped_receiver : nullptr);
    result.type = visible_type(substitute(symbol(result.symbol).type, replacements), lexical_owner(context));
    if (endpoint_adapter_ != no_symbol) prepare_hook(result);
    if (mut_method(result.symbol) && !result.operands.empty())
        check_mut_receiver(result.operands.front().op == IrOp::ScopedValue && !result.operands.front().body.empty()
                               ? result.operands.front().body.back() : result.operands.front(),
                           result.symbol, context);
    if (const auto& bound = symbol(result.symbol).host_binding; bound && bound->started && !symbol(result.symbol).has_body) {
        // A starting host binding: the call starts the request and yields
        // its uint64 handle, which becomes a Started<T>, as a spawn's task
        // identity becomes a Task<T>.
        const auto started_type = result.type;
        const auto init = own_member(started_type.symbol, "init");
        if (init == no_symbol) throw Diagnostic(expr.span, "Started<T> must declare a constructor").with_code("E0899");
        resolve(init);
        result.type = uint64_type;
        auto wrap = node(IrOp::Allocate, expr.span, started_type);
        wrap.symbol = init;
        wrap.operands.push_back(finish_call(std::move(result)));
        return qualifier ? discard_before(std::move(*qualifier), std::move(wrap)) : std::move(wrap);
    }
    result = finish_call(std::move(result));
    return qualifier ? discard_before(std::move(*qualifier), std::move(result)) : std::move(result);
}

IrNode Lowering::allocate(const Expr& expr, Context& context, const IrType* target_type) {
    auto object = target_type ? *target_type : type(*expr.type, context);
    if (object.kind != TypeKind::Object || symbol(object.symbol).kind != SymbolKind::Class)
        throw Diagnostic(expr.span, "new requires a class type").with_code("E0505");
    const auto id = object.symbol;
    if (entries_[id].singleton_instance != no_symbol)
        throw Diagnostic(expr.span, "a singleton cannot be constructed with new").with_code("E0505");
    if (id == root_class_)
        throw Diagnostic(expr.span, "class is an umbrella type and cannot be constructed").with_code("E0505");
    // A private member is the declaring class's own, so no namesake further
    // down implements it (neura-ir/dispatch.hpp).
    Names effective;
    std::vector<std::pair<std::string, SymbolId>> unimplemented;
    for (auto scope = id; scope != no_symbol; scope = symbol(scope).base) {
        for (const auto& [name, member_id] : entries_[scope].names) {
            if (name == "init" || name == "deinit") continue;
            if (!private_member(program_, member_id)) effective.emplace(name, member_id);
            else if (!symbol(member_id).has_body) unimplemented.emplace_back(name, member_id);
        }
    }
    for (const auto& [name, member_id] : unimplemented) effective.insert_or_assign(name, member_id);
    for (const auto& [name, member_id] : effective) {
        if (symbol(member_id).kind == SymbolKind::Function && !symbol(member_id).has_body)
            throw Diagnostic(expr.span, "cannot instantiate abstract class " + describe(object) +
                                        " with unimplemented method '" + name + "'").with_code("E0505");
    }
    auto target = own_member(id, "init");
    if (target != no_symbol) {
        resolve(target);
        const bool pointer_factory = pointer_class(program_, id) == PointerKind::Const &&
                                     trusted_pointer_declaration(program_, lexical_owner(context));
        if (!symbol(target).exported && !inside(lexical_owner(context), id) && !pointer_factory)
            throw Diagnostic(expr.span, "constructor is not exported").with_code("E0507");
        // `new` uses the constructor as a call uses a function: its tags
        // apply here (E0911, W0001, W0002). Alternatives share the group's.
        check_tagged_use(program_, target, expr.span, lexical_owner(context));
    } else {
        require_implicit_constructor(id, expr.span);
    }
    auto result = node(IrOp::Allocate, expr.span, object);
    if (symbol(id).name == "PageRouter" && object.arguments.size() == 1 && expr.operands.empty()) {
        const auto file = source_file(program_, id);
        if (file != no_symbol && symbol(file).library_path == "std/ui/routing.nra") {
            const auto& routes = page_routes(object.arguments.front(), expr.span);
            result.symbol = target;
            for (const auto codec : {routes.parse, routes.path}) {
                auto fn = node(IrOp::Reference, expr.span, {TypeKind::Callable, symbol(codec).name, codec, {}});
                fn.symbol = codec;
                result.operands.push_back(bind_function(std::move(fn), context, true));
            }
            return result;
        }
    }
    result.symbol = select_overload(target, expr, 0, receiver_arguments(object), context, result);
    return finish_call(std::move(result));
}

// A literal in square brackets that lowering makes a tuple (E0288): a note
// in the sink, so a path that lowering abandons drops it; lower() gathers
// the notes into one report per literal. A literal in parentheses is always
// a tuple and needs none. Lowering keeps one typing of most literals: it
// lowers a generic body once (specialization is a pass over NeuraIR),
// resolves each declaration once, and abandons every speculative lowering
// of an operand (overload ranking, lambda bodies, `any` operands) except the
// value reading of `typeof`, which it then keeps alone. A template file is
// the exception: each declaration that reads it lowers its holes with its
// own parameters, so one literal there can be kept as a tuple and as an
// array. An array typing is therefore noted only inside a template file
// (`array`), where it takes the fix away; elsewhere a valid program pays
// nothing for the retired spelling.
void note_bracket_literal(const Expr& expr, bool array = false) {
    auto* sink = DiagnosticSink::current();
    if (!sink || expr.parenthesized_tuple || expr.operands.empty()) return;
    // Its own brackets, inside any parentheses that group it.
    auto typing = Diagnostic(expr.brackets.value_or(expr.span),
                             array ? "the bracket literal is an array" : "the bracket literal is a tuple")
                      .with_code("E0288");
    if (array) typing.arg("array", "yes");
    typing.arg("elements", std::to_string(expr.operands.size()));
    report_typing(*sink, std::move(typing));
}

IrNode Lowering::number(const Expr& expr, const IrType* expected, const Span* signed_span) {
    const bool floating = expr.kind == ExprKind::Float;
    auto kind = floating ? TypeKind::Float : TypeKind::Integer;
    const bool negative = signed_span != nullptr;
    const bool suffixed = !expr.literal_type.empty();
    const auto& span = signed_span ? *signed_span : expr.span;
    const auto& diagnostic_span = suffixed ? span : expr.span;
    // A character literal is a `char` whatever the context, its text the
    // code point in decimal (docs/lang/Types.md, Characters). The lexer
    // admits only a Unicode scalar value.
    if (expr.character) {
        auto result = node(IrOp::Integer, expr.span, char_type);
        result.text = expr.text;
        return result;
    }
    auto result = node(floating ? IrOp::Float : IrOp::Integer, span,
                       suffixed                           ? *primitive(expr.literal_type)
                       : expected && expected->kind == kind ? *expected
                       : floating                         ? float64_type
                                                          : int32_type);
    result.text = negative ? "-" + expr.text : expr.text;
    if (floating) {
        // Literals convert directly from decimal to the target format, so a
        // literal that does not fit is a compile-time error (Numbers.md).
        const auto format = float_format(result.type);
        const auto parsed = parse_float_literal(result.text, *format);
        if (parsed.error == FloatLiteralError::Overflow)
            throw Diagnostic(diagnostic_span, "float literal is outside the range of " + result.type.name)
                .with_code("E0424");
        if (parsed.error == FloatLiteralError::Underflow)
            throw Diagnostic(diagnostic_span, "nonzero float literal rounds to zero in " + result.type.name)
                .with_code("E0424");
        if (parsed.error)
            throw Diagnostic(diagnostic_span, "malformed float literal").with_code("E0105");
        return result;
    }
    const auto& name = result.type.name;
    const bool signed_integer = name.starts_with("int");
    unsigned bits = 32;
    if (name == "byte") {
        bits = 8;
    } else if (name != "int") {
        auto digits = std::string_view(name).substr(signed_integer ? 3 : 4);
        std::from_chars(digits.data(), digits.data() + digits.size(), bits);
    }
    auto width = bits - (signed_integer ? 1U : 0U);
    auto limit = width == 64 ? std::numeric_limits<std::uint64_t>::max()
                             : (std::uint64_t{1} << width) - 1;
    if (negative && signed_integer) ++limit;
    std::uint64_t magnitude = 0;
    auto [end, error] = std::from_chars(expr.text.data(), expr.text.data() + expr.text.size(), magnitude);
    if (error != std::errc{} || end != expr.text.data() + expr.text.size() ||
        magnitude > limit || (negative && !signed_integer && (!suffixed || magnitude != 0))) {
        auto error = Diagnostic(diagnostic_span, "integer literal is outside the range of " + name).with_code("E0424");
        if (expr.byte_literal) error.note("a byte literal is the byte " + expr.text);
        throw error;
    }
    if (negative && !signed_integer) result.text = expr.text;
    return result;
}

// A numeric literal, possibly negated, whose type the context may give. A
// character literal is a `char` and no number.
const Expr* numeric_literal(const Expr& expr) {
    const auto& literal = expr.kind == ExprKind::Unary && expr.text == "-" ? expr.operands.front() : expr;
    return (literal.kind == ExprKind::Integer && !literal.character) || literal.kind == ExprKind::Float ? &literal
                                                                                                         : nullptr;
}

bool contextual_number(const Expr& expr) {
    const auto* literal = numeric_literal(expr);
    return literal && literal->literal_type.empty();
}

// An integer literal, or arithmetic, a negation or a conditional's arms of
// them: an expression whose integer type its context decides.
bool integer_literal_expression(const Expr& expr) {
    switch (expr.kind) {
    case ExprKind::Integer:
        return !expr.character && expr.literal_type.empty();
    case ExprKind::Unary:
        return (expr.text == "-" || expr.text == "~") && integer_literal_expression(expr.operands.front());
    case ExprKind::Binary:
        return (expr.text == "+" || expr.text == "-" || expr.text == "*" || expr.text == "/" || expr.text == "%" ||
                expr.text == "&" || expr.text == "|" || expr.text == "^" || expr.text == "<<" || expr.text == ">>") &&
               integer_literal_expression(expr.operands[0]) && integer_literal_expression(expr.operands[1]);
    case ExprKind::Conditional:
        return integer_literal_expression(expr.operands[1]) && integer_literal_expression(expr.operands[2]);
    default:
        return false;
    }
}

// The integer a literal operand of `as` holds when the conversion runs: the
// lowered operand folded by the integer folding that static initialization
// uses, or a float literal's value in its format truncated toward zero.
// Nothing when the operand is no constant, or when its own arithmetic traps
// at run time (that trap stays in the program).
struct LiteralOperand {
    IntegerLiteral value;
    bool beyond_64_bits = false;
    bool from_float = false;
};

std::optional<LiteralOperand> literal_operand(const IrNode& operand) {
    if (operand.op == IrOp::Float) {
        const auto format = float_format(operand.type);
        if (!format) return std::nullopt;
        const auto parsed = parse_float_literal(operand.text, *format);
        if (parsed.error) return std::nullopt;
        LiteralOperand result;
        result.from_float = true;
        const auto exponent_mask = (std::uint64_t{1} << format->exponent_bits) - 1;
        const auto biased = (parsed.bits >> format->fraction_bits) & exponent_mask;
        const auto exponent = static_cast<std::int64_t>(biased) - static_cast<std::int64_t>(format->bias());
        // A literal is finite. Zero, a subnormal and any |value| < 1 truncate to 0.
        if (biased == 0 || exponent < 0) return result;
        if (exponent >= 64) {
            result.beyond_64_bits = true;
        } else {
            const auto significand = (parsed.bits & ((std::uint64_t{1} << format->fraction_bits) - 1)) |
                                     (std::uint64_t{1} << format->fraction_bits);
            const auto shift = exponent - static_cast<std::int64_t>(format->fraction_bits);
            result.value.magnitude = shift < 0 ? significand >> -shift : significand << shift;
        }
        result.value.negative = ((parsed.bits >> (format->width() - 1)) & 1U) != 0;
        return result;
    }
    auto folded = operand;
    const auto fold = [](const auto& self, IrNode& node) -> bool {
        if (node.op == IrOp::Integer) return true;
        if (node.op != IrOp::Unary && node.op != IrOp::Binary) return false;
        for (auto& child : node.operands)
            if (!self(self, child)) return false;
        return optimization::fold_scalar_literals(node) && node.op == IrOp::Integer;
    };
    if (!fold(fold, folded)) return std::nullopt;
    const auto value = parse_integer_literal(folded.text);
    if (!value) return std::nullopt;
    return LiteralOperand{*value, false, false};
}

std::string literal_spelling(const IntegerLiteral& value) {
    return (value.negative && value.magnitude != 0 ? "-" : "") + std::to_string(value.magnitude);
}

// E0424 for `operand as T` (T an integer type or char) whose operand is a
// literal expression and whose conversion would trap (Numbers.md,
// Conversions; Types.md, Characters). The check is at compile time only for
// these forms: a named value converts, and traps, at run time.
std::optional<Diagnostic> literal_conversion_error(const Expr& operand, const IrNode& source, const IrType& target) {
    if (!integer_literal_expression(operand) && !numeric_literal(operand)) return std::nullopt;
    const auto literal = literal_operand(source);
    if (!literal) return std::nullopt;
    const auto shown = literal->beyond_64_bits ? std::string(source.text) : literal_spelling(literal->value);
    if (target.kind == TypeKind::Char) {
        if (source.type != uint32_type || literal->beyond_64_bits) return std::nullopt;
        const auto code = literal->value.magnitude;
        const bool surrogate = code >= 0xD800 && code <= 0xDFFF;
        if (!surrogate && code <= 0x10FFFF) return std::nullopt;
        char hex[24];
        std::snprintf(hex, sizeof hex, "U+%04llX", static_cast<unsigned long long>(code));
        return Diagnostic(operand.span, shown + " is not a Unicode scalar value").with_code("E0424")
            .note(surrogate ? shown + " is " + hex + ", a surrogate: U+D800 through U+DFFF are not characters"
                            : shown + " is above U+10FFFF, the largest Unicode scalar value")
            .help("a uint32 holds " + shown);
    }
    const auto format = specified_integer_format(target);
    if (!format || (!literal->beyond_64_bits && representable(literal->value, *format))) return std::nullopt;
    auto error = Diagnostic(operand.span, (literal->from_float ? std::string(source.text) : shown) +
                                              " is outside the range of " + target.name)
                     .with_code("E0424");
    if (literal->from_float && !literal->beyond_64_bits)
        error.note("the conversion truncates toward zero, to " + shown);
    if (literal->beyond_64_bits) return error;
    // A wider type of the same signedness, then one of the other.
    for (const bool same : {true, false}) {
        for (const unsigned bits : {8U, 16U, 32U, 64U}) {
            const IntegerFormat candidate{bits, same == format->is_signed};
            if (bits < format->bits || (same && bits == format->bits)) continue;
            if (!representable(literal->value, candidate)) continue;
            return error.help(std::string(candidate.is_signed ? "int" : "uint") + std::to_string(bits) +
                              " holds " + shown);
        }
    }
    return error;
}

bool literal_tree(const Expr& expr) {
    switch (expr.kind) {
    case ExprKind::String:
    case ExprKind::Boolean:
    case ExprKind::Nil:
        return true;
    case ExprKind::Collection:
        return std::ranges::all_of(expr.operands, literal_tree);
    default:
        return numeric_literal(expr) != nullptr;
    }
}

bool Lowering::overload_contextual(const Expr& input) const {
    return contextual_number(input) || input.kind == ExprKind::Nil ||
           (input.kind == ExprKind::Table && input.type_arguments.empty()) ||
           (input.kind == ExprKind::Collection && literal_tree(input)) ||
           (input.kind == ExprKind::New && !input.type) || untyped_lambda_expr(input);
}

SymbolId Lowering::select_overload(SymbolId group, const Expr& expr, std::size_t first,
                                  const Substitution& replacements, Context& context, IrNode& call,
                                  const IrType* wrapped_receiver) {
    const std::size_t leading = wrapped_receiver ? 1 : 0;
    const auto count = expr.operands.size() - first;
    const auto usable_receiver = [&](SymbolId method) {
        return !wrapped_receiver || (!symbol(method).parameters.empty() &&
            symbol(symbol(method).parameters.front()).type == *wrapped_receiver);
    };
    // A class's conversions include those it inherits and does not
    // override (Types.md, Conversions).
    std::vector<SymbolId> inherited;
    if (group != no_symbol && conversion_group(group) && symbol(symbol(group).owner).kind == SymbolKind::Class) {
        const auto owner = symbol(group).owner;
        std::set<std::string> results{type_key(symbol(group).type)};
        for (const auto branch : entries_[group].overloads) results.insert(type_key(symbol(branch).type));
        for (auto scope = symbol(owner).base; scope != no_symbol && symbol(scope).generics.empty();
             scope = symbol(scope).base)
            for (const auto branch : own_conversions(scope))
                if (results.insert(type_key(symbol(branch).type)).second) inherited.push_back(branch);
    }
    if (group == no_symbol || (entries_[group].overloads.empty() && inherited.empty())) {
        if (!usable_receiver(group))
            throw Diagnostic(expr.span, "primitive method '" + symbol(group).name +
                                        "' requires a matching receiver parameter").with_code("E0899");
        arguments(call, expr, first, group, replacements, context, leading);
        return group;
    }
    if (!expr.type_arguments.empty())
        throw Diagnostic(expr.span, "overloaded functions take no type arguments").with_code("E0417");
    auto branches = entries_[group].overloads;
    branches.insert(branches.begin(), group);
    branches.insert(branches.end(), inherited.begin(), inherited.end());
    check_label_order(expr, first, no_symbol);
    std::vector<SymbolId> candidates;
    // Each alternative maps the arguments to its parameters by position and
    // label (Calls030.md, Overloads); without labels or defaults it applies
    // when the counts are equal.
    std::map<SymbolId, ArgumentMap> maps;
    for (const auto branch : branches) {
        resolve(branch);
        if (!usable_receiver(branch)) continue;
        if (auto map = map_arguments(branch, expr, first, leading, false)) {
            maps.emplace(branch, std::move(*map));
            candidates.push_back(branch);
        }
    }
    if (candidates.size() == 1) {
        arguments(call, expr, first, candidates.front(), replacements, context, leading);
        return candidates.front();
    }
    const auto no_match = [&] {
        auto error = Diagnostic(expr.span, "no matching overload of '" + symbol(group).name + "'").with_code("E0408")
            .label("no alternative of '" + symbol(group).name + "' accepts " +
                   (count == 0 ? std::string("no arguments") : count == 1 ? std::string("this argument")
                                                                           : std::string("these arguments")));
        constexpr std::size_t shown = 3;
        for (std::size_t i = 0; i < branches.size() && i < shown; ++i) {
            std::string signature;
            for (std::size_t p = leading; p < symbol(branches[i]).parameters.size(); ++p)
                signature += (signature.empty() ? "" : ", ") + describe(symbol(symbol(branches[i]).parameters[p]).type);
            error.label(name_span(branches[i]), "this alternative takes (" + signature + ")");
        }
        if (branches.size() > shown) error.note("and " + plural(branches.size() - shown, "more alternative"));
        return error;
    };
    if (candidates.empty()) throw no_match();

    // Lower ordinary expressions once. Contextual literal trees can be
    // checked against each signature without creating bindings or calls.
    // A target-typed `new` is contextual too: it fits a parameter whose type
    // is a class it can construct, and it is lowered once, for the chosen one.
    const auto target_typed = [](const Expr& input) { return input.kind == ExprKind::New && !input.type; };
    const auto contextual = [&](const Expr& input) { return overload_contextual(input); };
    std::vector<std::optional<IrNode>> inputs;
    std::vector<std::optional<IrType>> defaults;
    for (std::size_t i = first; i < expr.operands.size(); ++i) {
        const auto& input = expr.operands[i];
        inputs.emplace_back();
        defaults.emplace_back();
        if (const auto lowered = inferred_.find(&expr);
            lowered != inferred_.end() && i < lowered->second.size() && lowered->second[i]) {
            // Lowered before the call, such as the receiver of an extension call.
            inputs.back() = std::move(*lowered->second[i]);
            lowered->second[i].reset();
        } else if (!contextual(input)) {
            inputs.back() = value(input, context);
        } else if (input.kind != ExprKind::Nil && !target_typed(input) && !untyped_lambda_expr(input)) {
            // Lowered again below with the chosen parameter type.
            SpeculativeDiagnostics speculative;
            try {
                defaults.back() = value(input, context).type;
            } catch (const Diagnostic&) {
                // For example, an empty array needs a contextual element type.
            }
        }
    }
    // Packing into `any` ranks below every other match (docs/design/Matching030.md).
    // A lift into `T?` ranks below an exact match, a subclass-to-base
    // conversion and a contextual literal, and above packing into `any`
    // (Types.md, Optional types); two lifts of one argument are not ordered.
    enum class Rank { Exact, Assignable, ReferenceBinding, Contextual, Lift, Packed };
    const auto lifts = [&](const IrType& actual, const IrType& expected) {
        const auto* payload = optional_payload(expected);
        if (!payload || actual == expected) return false;
        if (actual == *payload || (!optional_payload(actual) && assignable(actual, *payload))) return true;
        return false;
    };
    // `D?` where `B?` is expected keeps its layer: an upcast, not a lift.
    const auto optional_upcast = [&](const IrType& actual, const IrType& expected) {
        const auto* payload = optional_payload(expected);
        const auto* inner = optional_payload(actual);
        return payload && inner && *inner != *payload && !optional_payload(*payload) && !optional_payload(*inner) &&
               assignable(*inner, *payload);
    };
    struct Match {
        SymbolId branch;
        std::vector<Rank> ranks;
        std::vector<IrType> types;
        std::vector<SymbolId> casts;
    };
    std::vector<Match> matches;
    std::optional<Diagnostic> missing_new;
    for (const auto branch : candidates) {
        Match match{branch, {}, {}, {}};
        for (std::size_t i = 0; i < count; ++i) {
            const auto& input = expr.operands[i + first];
            auto expected = substitute(symbol(symbol(branch).parameters[maps.at(branch).parameter[i] + leading]).type,
                                       replacements);
            auto conversion = no_symbol;
            Rank rank;
            if (inputs[i]) {
                const auto& argument = *inputs[i];
                const bool read_alias = argument.op == IrOp::Field && !argument.operands.empty() &&
                    is_primitive_reference(argument.operands.front().type);
                if (is_primitive_reference(expected)) {
                    if (!can_bind_reference(argument, expected)) break;
                    // '&' selects a '&T' overload; without it a by-value
                    // overload takes the argument, a reference already held
                    // included, by reading it.
                    rank = input.reference_mark ? Rank::Exact : Rank::ReferenceBinding;
                } else if (argument.type == expected) {
                    rank = read_alias ? Rank::Assignable : Rank::Exact;
                } else if (assignable(argument.type, expected)) {
                    rank = Rank::Assignable;
                } else if (lifts(argument.type, expected)) {
                    rank = Rank::Lift;
                } else if (optional_upcast(argument.type, expected)) {
                    rank = Rank::Assignable;
                } else if ((conversion = argument_conversion(argument.type, expected).first) != no_symbol) {
                    // A conversion has no rank of its own: an alternative
                    // that needs one is chosen only where none applies
                    // without (below), and then ranks it last.
                    rank = Rank::Packed;
                } else if (expected.kind == TypeKind::Any &&
                           (any_holdable(argument.type) || argument.type.kind == TypeKind::TypeParameter)) {
                    rank = Rank::Packed;
                } else {
                    break;
                }
            } else if (untyped_lambda_expr(input)) {
                // Its body is not used to choose (Calls030.md): it fits a
                // function type with as many parameters.
                if (!lambda_fits(input, expected)) break;
                rank = Rank::Contextual;
            } else if (target_typed(input)) {
                const auto& object = expected;
                if (object.kind == TypeKind::List) {
                    // `new(...)` for a list takes no argument or one literal or
                    // range, which must fit this list type. It is lowered once,
                    // for the chosen candidate.
                    if (input.operands.size() > 1) break;
                    if (input.operands.size() == 1) {
                        const auto& payload = input.operands.front();
                        if (payload.kind != ExprKind::Collection && payload.kind != ExprKind::Range) break;
                        if (literal_tree(payload)) {
                            SpeculativeDiagnostics speculative;
                            constructed_lists_.insert(&payload);
                            bool fits = true;
                            try {
                                value(payload, context, &object);
                            } catch (const Diagnostic&) {
                                fits = false;
                            }
                            constructed_lists_.erase(&payload);
                            if (!fits) break;
                        }
                    }
                    match.ranks.push_back(Rank::Contextual);
                    match.types.push_back(std::move(expected));
                    match.casts.push_back(conversion);
                    continue;
                }
                if (object.kind != TypeKind::Object || symbol(object.symbol).kind != SymbolKind::Class ||
                    object.symbol == root_class_ || entries_[object.symbol].singleton_instance != no_symbol)
                    break;
                rank = Rank::Contextual;
            } else {
                SpeculativeDiagnostics speculative;
                try {
                    value(input, context, &expected);
                } catch (const Diagnostic& rejected) {
                    // A bare literal for a list parameter is E0450, not a missing overload.
                    if (rejected.code() == "E0450" && !missing_new) missing_new = rejected;
                    break;
                }
                rank = expected.kind == TypeKind::Any ? Rank::Packed
                     : defaults[i] == expected ? Rank::Exact
                     : optional_payload(expected) && input.kind != ExprKind::Nil ? Rank::Lift
                     : Rank::Contextual;
            }
            // A by-value parameter takes an argument written with '&' only
            // where no overload binds it (E0293).
            if (input.reference_mark && !is_primitive_reference(expected)) rank = Rank::Packed;
            match.ranks.push_back(rank);
            match.types.push_back(std::move(expected));
            match.casts.push_back(conversion);
        }
        if (match.ranks.size() == count) matches.push_back(std::move(match));
    }
    const auto better = [&](const Match& a, const Match& b) {
        bool strictly_better = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (a.ranks[i] > b.ranks[i]) return false;
            if (a.ranks[i] < b.ranks[i]) strictly_better = true;
            else if (a.ranks[i] == Rank::Assignable || expr.operands[i + first].kind == ExprKind::Nil) {
                const bool narrower = assignable(a.types[i], b.types[i]);
                const bool wider = assignable(b.types[i], a.types[i]);
                if (wider && !narrower) return false;
                if (narrower && !wider) strictly_better = true;
            }
        }
        return strictly_better;
    };
    // An argument is converted only where no alternative takes the
    // arguments as written (Types.md, Conversions): an alternative that
    // needs no conversion wins, and one that needs one is chosen, with
    // E0584, only where none applies without.
    const auto converts = [](const Match& match) {
        return std::ranges::any_of(match.casts, [](SymbolId cast) { return cast != no_symbol; });
    };
    if (std::ranges::any_of(matches, [&](const Match& match) { return !converts(match); }))
        std::erase_if(matches, converts);
    std::vector<const Match*> best;
    for (const auto& match : matches) {
        if (std::ranges::none_of(matches, [&](const Match& other) { return better(other, match); }))
            best.push_back(&match);
    }
    // The alternatives of a class's `convert` differ by result alone: the
    // type the call is expected to have selects one (Types.md, Conversions).
    const bool conversion = conversion_group(group);
    if (best.size() > 1 && conversion && call_result_) {
        std::vector<const Match*> fitting;
        for (const auto* match : best)
            if (substitute(symbol(match->branch).type, replacements) == *call_result_) fitting.push_back(match);
        if (fitting.size() == 1) best = std::move(fitting);
    }
    if (best.size() > 1) {
        auto error = ambiguous_overload(expr, first, group, best[0]->branch, best[1]->branch, maps);
        if (conversion)
            error.note("the alternatives of 'convert' differ by result: write 'value as T', or call it where a T "
                       "is expected");
        throw error;
    }
    const Match* selected = best.empty() ? nullptr : best.front();
    if (!selected) {
        if (matches.empty() && missing_new) throw *missing_new;
        throw no_match();
    }
    if (progress::listener) {
        const auto& function = symbol(selected->branch);
        std::string signature;
        if (function.owner != no_symbol && symbol(function.owner).kind != SymbolKind::File)
            signature = symbol(function.owner).name + ".";
        signature += symbol(group).name + "(";
        for (const auto parameter : function.parameters) {
            if (signature.back() != '(') signature += ", ";
            signature += describe(symbol(parameter).type);
        }
        signature += ")";
        if (conversion) signature += " → " + describe(function.type);
        progress::report(progress::Stage::NeuraIR, "Select", signature, &expr.span);
    }
    if (!expr.labels.empty() && symbol(selected->branch).variadic != VariadicKind::None)
        reject_labels(expr, first, "a call of a function with a variadic parameter");
    std::vector<IrNode> admitted;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& input = expr.operands[i + first];
        auto argument = inputs[i] ? std::move(*inputs[i]) : value(input, context, &selected->types[i]);
        // An argument lowered before the alternative was chosen has not been
        // checked against its parameter's type yet (E0466, E0605).
        reject_erasure(argument.type, selected->types[i], input.span);
        if (is_primitive_reference(selected->types[i]))
            argument = bind_written_reference(input, std::move(argument), selected->types[i], &context);
        else if (selected->casts[i] != no_symbol) {
            // The parameter as its declaration writes it.
            const auto* declaration = entries_[selected->branch].declaration;
            const auto index = maps.at(selected->branch).parameter[i];
            const auto* declared = declaration && !leading && index < declaration->parameters.size()
                ? &declaration->parameters[index].type : nullptr;
            // To the parameter's type, or to its payload and then lifted.
            const auto converted = argument_conversion(argument.type, selected->types[i]).second;
            argument = implicit_conversion(selected->casts[i], std::move(argument), input, converted, context,
                                           converted == selected->types[i] ? declared : nullptr);
            argument = fit_optional(std::move(argument), selected->types[i], input.span, context);
        } else if (selected->types[i].kind == TypeKind::Any)
            argument = pack_any(std::move(argument), input.span);
        else
            argument = fit_optional(std::move(argument), selected->types[i], input.span, context);
        admitted.push_back(std::move(argument));
    }
    assemble_arguments(call, expr, first, selected->branch, maps.at(selected->branch), std::move(admitted),
                       replacements, context, leading);
    return selected->branch;
}

bool comparable(const IrProgram& program, const IrType& type, std::string_view op) {
    const bool equality = op == "==" || op == "!=";
    // A character is ordered by its code point (docs/lang/Types.md, Characters).
    return type.kind == TypeKind::Integer || type.kind == TypeKind::Float || type.kind == TypeKind::Char ||
           (equality && (type.kind == TypeKind::Bool || type.kind == TypeKind::Object ||
                         type.kind == TypeKind::String ||
                         (type.kind == TypeKind::Enum && !has_enum_payload(program, type.symbol))));
}

IrNode arithmetic(std::string op, const Span& span, IrNode left, IrNode right) {
    const auto kind = left.type.kind;
    const bool valid = op == "%" || is_bitwise_binary(op) ? kind == TypeKind::Integer
        : kind == TypeKind::Integer || kind == TypeKind::Float ||
          (kind == TypeKind::String && op == "+");
    if (!valid)
        throw Diagnostic(span, "operator '" + op + "' is not defined for " + describe(left.type)).with_code("E0413");
    if (is_shift(op) && right.type.kind != TypeKind::Integer)
        throw Diagnostic(right.span, "a shift count must be an integer").with_code("E0413");
    auto result = node(IrOp::Binary, span, left.type);
    result.text = std::move(op);
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    return result;
}

IrNode Lowering::binary(const Expr& expr, Context& context, const IrType* expected) {
    const auto& op = expr.text;
    // A written equality operator, for the equality migration's site list
    // (equality_sites.hpp): recorded only while that list is asked for, and
    // without effect on what is lowered.
    const bool site = (op == "==" || op == "!=" || op == "===") && expr.operator_span && recording_equality_sites();
    const auto note_site = [&](const char* path, const IrType& left_type, const IrType* right_type) {
        if (!site) return;
        add_equality_site({*expr.operator_span, expr.span, path, describe_equality_type(program_, left_type),
                           right_type ? describe_equality_type(program_, *right_type) : std::string("nil"),
                           has_type_parameter(left_type) || (right_type && has_type_parameter(*right_type))});
    };
    // The equality of 0.3.0, for `check --swap-equality` only
    // (equality_sites.hpp): class `==` compares identity and `===` calls
    // `equals` on any operand.
    const bool before_031 = (op == "==" || op == "!=" || op == "===") && equality_as_030(expr.span.file);
    // An error that only this reading makes says how to read the file as
    // 0.3.1 code (a file migrated by hand, without the marker line).
    const auto read_as_030 = [&](Diagnostic& error, const std::string& meaning) {
        const auto said = [](const std::string& note) { return note.starts_with("check --swap-equality reads"); };
        if (error.data() && std::ranges::any_of(error.data()->notes, said)) return;
        error.note("check --swap-equality reads a file without the line '" + std::string(equality_marker) +
                   "' as 0.3.0 code, in which " + meaning + "; a file migrated by hand needs that line first");
    };
    // `===` read as 0.3.0 calls `equals`, which takes a copy of an owner
    // operand (E0466, at the operand); 0.3.1 compares the references.
    const auto owner_copied = [&](Diagnostic& error) {
        const auto at_operand = [&](const Expr& operand) {
            return error.span.file == operand.span.file && error.span.offset == operand.span.offset &&
                   error.span.length == operand.span.length;
        };
        if (error.code() == "E0466" && (at_operand(expr.operands[0]) || at_operand(expr.operands[1])))
            read_as_030(error, "'" + std::string(op) + "' calls 'equals'");
    };
    // An owner compared with `==` is E0466; the fix is `===`.
    if ((op == "==" || op == "!=") && expr.operator_span && owner_equality_ != &expr && !before_031) {
        const auto outer = std::exchange(owner_equality_, &expr);
        try {
            auto result = binary(expr, context, expected);
            owner_equality_ = outer;
            return result;
        } catch (Diagnostic& error) {
            owner_equality_ = outer;
            if (error.code() == "E0466") owner_identity_fix(expr, context, error);
            throw;
        } catch (...) {
            owner_equality_ = outer;
            throw;
        }
    }
    // `a !== b` arrives here as `!(a === b)`.
    if (op == "===" && (expr.operands[0].kind == ExprKind::Nil || expr.operands[1].kind == ExprKind::Nil)) {
        // `x === nil` is a presence test, as `x == nil` is: no `equals` call.
        auto equal = expr;
        equal.text = "==";
        PresentMirror mirror(*this);
        mirror_present_reads(expr, equal, mirror);
        const auto outer = std::exchange(identity_against_nil_, before_031 ? nullptr : &equal);
        try {
            auto result = binary(equal, context, expected);
            identity_against_nil_ = outer;
            return result;
        } catch (...) {
            identity_against_nil_ = outer;
            throw;
        }
    }
    if (op == "===") {
        // Identity (docs/lang/Types.md, Equality): a class or interface
        // reference, or an optional of one, as itself. An optional tests
        // absence first (optional_equality), and compares two present
        // references by identity.
        auto left = value(expr.operands[0], context);
        const auto identity = [&](const IrType& type) {
            return type.kind != TypeKind::TypeParameter && class_reference(type);
        };
        if (const auto* payload = optional_payload(left.type)) {
            // Every layer: `C??` compares its present payloads as `C?`
            // does, through optional_equality.
            const auto* inner = payload;
            while (const auto* next = optional_payload(*inner)) inner = next;
            if (!identity(*inner) && !before_031) reject_value_identity(expr, left.type);
            IrNode right;
            try {
                right = value(expr.operands[1], context, &left.type);
            } catch (Diagnostic& error) {
                if (error.code() == "E0403") {
                    auto written = value(expr.operands[1], context);
                    if (const auto* inner = optional_payload(written.type); inner && *inner == left.type) {
                        note_site("optional", left.type, &written.type);
                        return optional_equality(expr, std::move(left), std::move(written), context);
                    }
                }
                throw;
            }
            note_site("optional", left.type, &right.type);
            if (!before_031) return optional_equality(expr, std::move(left), std::move(right), context);
            try {
                return optional_equality(expr, std::move(left), std::move(right), context);
            } catch (Diagnostic& error) {
                owner_copied(error);
                throw;
            }
        }
        if (before_031) {
            try {
                return equals_comparison(expr, std::move(left), context, false);
            } catch (Diagnostic& error) {
                owner_copied(error);
                throw;
            }
        }
        if (identity(left.type)) return identity_comparison(expr, std::move(left), context);
        reject_value_identity(expr, left.type);
    }
    if (op == "&&" || op == "||") {
        auto result = node(IrOp::ShortCircuit, expr.span, bool_type);
        result.text = op;
        result.operands.push_back(value(expr.operands[0], context, &bool_type));
        result.body.push_back(value(expr.operands[1], context, &bool_type));
        return result;
    }
    const bool equality = op == "==" || op == "!=";
    const bool comparison = equality || op == "<" || op == "<=" || op == ">" || op == ">=";
    const auto& lhs = expr.operands[0];
    const auto& rhs = expr.operands[1];
    IrNode left = node(IrOp::Binary, lhs.span);
    IrNode right = node(IrOp::Binary, rhs.span);
    // An operand of an equality is lifted exactly as an initializer of the
    // other operand's type would be: one layer, never two.
    const auto against = [&](const Expr& operand, const IrType& other) {
        try {
            return value(operand, context, &other);
        } catch (Diagnostic& error) {
            // An operand one layer deeper than the other is compared as
            // itself, and the other is lifted to it (optional_equality).
            if (equality && error.code() == "E0403") {
                auto written = value(operand, context);
                if (const auto* inner = optional_payload(written.type); inner && *inner == other) return written;
            }
            throw;
        }
    };
    if (is_shift(op)) {
        left = value(lhs, context, expected);
        right = value(rhs, context);
    } else if (contextual_number(lhs) && !contextual_number(rhs)) {
        right = value(rhs, context, comparison ? nullptr : expected);
        left = against(lhs, right.type);
    } else if (equality && (lhs.kind == ExprKind::Nil || rhs.kind == ExprKind::Nil)) {
        // `x == nil`: a presence test of an optional, which never calls
        // `equals`; `nil` takes the other operand's type.
        const auto& other = lhs.kind == ExprKind::Nil ? rhs : lhs;
        const auto& written_nil = lhs.kind == ExprKind::Nil ? lhs : rhs;
        if (other.kind == ExprKind::Nil)
            throw Diagnostic(written_nil.span, "nil requires an optional type").with_code("E0425")
                .label("no optional type is expected here");
        auto tested = value(other, context);
        // A former `Character` compared with nil: the fix that makes it a
        // `char`, which is never absent, would not check.
        if (tested.type.kind == TypeKind::Char) decline_retired_binding(tested, nil_character_reason);
        if (!optional_payload(tested.type)) {
            auto error = Diagnostic(written_nil.span, "nil requires an optional type").with_code("E0425")
                .label("compared with " + describe(tested.type) + ", which is never absent");
            if (tested.type.kind == TypeKind::Char) error.note(character_value_note);
            throw error;
        }
        // `x === nil` on an optional value (E0597): `x == nil` tests absence.
        if (identity_against_nil_ == &expr) {
            identity_against_nil_ = nullptr;
            const auto* payload = optional_payload(tested.type);
            while (const auto* next = optional_payload(*payload)) payload = next;
            if (payload->kind == TypeKind::TypeParameter || !class_reference(*payload))
                reject_value_identity(expr, tested.type, true);
        }
        note_site("nil", tested.type, nullptr);
        return presence_test(std::move(tested), expr.span, op == "==");
    } else {
        left = value(lhs, context, comparison ? nullptr : expected);
        if (opaque_type(left.type))
            throw Diagnostic(expr.span, "an opaque value has no binary operations outside its module")
                .with_code("E0403");
        if (equality && optional_payload(left.type)) {
            right = against(rhs, left.type);
            note_site("optional", left.type, &right.type);
            return optional_equality(expr, std::move(left), std::move(right), context);
        }
        // A type parameter bounded by an interface may stand for a value
        // (a float64 is Additive): its `==` compares as the argument's `==`
        // does, below, and calls `equals` at a class argument.
        const bool parameter_value = equality && !before_031 && left.type.kind == TypeKind::TypeParameter &&
                                     !class_bounded(left.type);
        if (equality && class_reference(left.type) && !parameter_value) {
            // `a == b` on a class or interface reference calls `a.equals(b)`
            // (docs/lang/Types.md, Equality); it compared identity in 0.3.0.
            if (before_031) return identity_comparison(expr, std::move(left), context);
            return equals_comparison(expr, std::move(left), context, op == "!=");
        } else {
            // Against another type, such as the interface bound itself, an
            // interface-bounded T keeps the call of `equals`, which takes
            // any class (the right operand is lowered again there).
            // The right operand is lowered once: an operand that its
            // context does not type is lowered without one and, when it is
            // another type, handed to that call.
            const bool interface_bound = parameter_value && class_reference(left.type);
            if (interface_bound && !overload_contextual(rhs)) {
                right = value(rhs, context);
                if (!optional_payload(right.type) && !assignable(right.type, left.type))
                    return equals_comparison(expr, std::move(left), context, op == "!=", std::move(right));
            } else {
                try {
                    right = value(rhs, context, &left.type);
                } catch (const Diagnostic& error) {
                    if (!interface_bound || error.code() != "E0403") throw;
                    return equals_comparison(expr, std::move(left), context, op == "!=");
                }
                if (interface_bound && !optional_payload(right.type) && !assignable(right.type, left.type))
                    return equals_comparison(expr, std::move(left), context, op == "!=");
            }
        }
        if (equality && optional_payload(right.type)) {
            note_site("optional", left.type, &right.type);
            return optional_equality(expr, std::move(left), std::move(right), context);
        }
    }
    if (!comparison) {
        // Checked as a binary operation, then a string `+` joins as one
        // string join tree.
        auto result = arithmetic(op, expr.span, std::move(left), std::move(right));
        if (result.type.kind == TypeKind::String) return concatenate_text(std::move(result.operands), expr.span);
        return result;
    }
    // `==` of two records compares their components (record_equality).
    if (equality && left.type.kind == TypeKind::Record) {
        require_type(right.type, left.type, rhs.span);
        note_site("value", left.type, &right.type);
        return record_equality(std::move(left), std::move(right), expr.span, op == "==");
    }
    if (equality && (left.type.kind == TypeKind::Tuple ||
                     (left.type.kind == TypeKind::Enum && has_enum_payload(program_, left.type.symbol)))) {
        note_site("value", left.type, &right.type);
        return aggregate_equality(std::move(left), std::move(right), expr.span, op == "==");
    }
    // `==` on a type parameter without a class bound compares as `==` on
    // the type argument does (Types.md, Equality): a structural ValueEquals,
    // which specialization gives the argument's type. 0.3.0 had no such `==`.
    if (equality && left.type.kind == TypeKind::TypeParameter && !before_031 && !class_bounded(left.type)) {
        require_type(right.type, left.type, rhs.span);
        note_site("value", left.type, &right.type);
        return value_comparison(std::move(left), std::move(right), expr.span, op == "==", true);
    }
    if (!comparable(program_, receiver_type(left.type), op)) {
        auto error = Diagnostic(expr.span, "operator '" + op + "' is not defined for " + describe(left.type))
                         .with_code("E0413");
        // A list or an array is compared through `equals`.
        if (equality && (left.type.kind == TypeKind::List || left.type.kind == TypeKind::Array))
            error.help(uncompared_help(left.type, expr.span));
        // Read as 0.3.0 code, a type parameter has no `==`.
        if (equality && left.type.kind == TypeKind::TypeParameter) {
            error.help(std::string("compare with '") + (op == "!=" ? "!" : "") +
                       "a.equals(b)', which compares as the type argument's 'equals' does");
            if (before_031) read_as_030(error, "'" + std::string(op) + "' is not defined on a type parameter");
        }
        throw error;
    }
    if (equality) note_site(class_reference(left.type) ? "identity" : "value", left.type, &right.type);
    const auto op_kind = equality && left.type.kind == TypeKind::String ? IrOp::TextEqual : IrOp::Binary;
    auto result = node(op_kind, expr.span, bool_type);
    result.text = op;
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    return result;
}

// `a.equals(b)` for `a == b` on a class or interface reference, and for
// `a === b` on a value: the lookup, dispatch and argument checks of an
// explicit call, on the left operand already evaluated. An optional right
// operand tests its absence first (optional_equality).
IrNode Lowering::equals_comparison(const Expr& expr, IrNode left, Context& context, bool negated,
                                   std::optional<IrNode> right) {
    const bool site = expr.operator_span && recording_equality_sites();
    const auto note_site = [&](const char* path, const IrType* right_type) {
        if (!site) return;
        add_equality_site({*expr.operator_span, expr.span, path, describe_equality_type(program_, left.type),
                           right_type ? describe_equality_type(program_, *right_type) : std::string("nil"),
                           has_type_parameter(left.type) || (right_type && has_type_parameter(*right_type))});
    };
    const auto saved = hidden_local("$operand", left.type, expr.operands[0].span, context);
    // The right operand is lowered once, as overload selection would lower
    // it (overload_contextual), and the call takes it through inferred_; a
    // copy is kept for an optional operand, compared by optional_equality
    // when no `equals` takes it. An operand typed by its parameter is
    // lowered by the call.
    if (!right && !overload_contextual(expr.operands[1])) right = value(expr.operands[1], context);
    const auto kept = right;
    context.scopes.emplace_back();
    context.scopes.back().emplace("$operand", saved);
    Expr receiver{ExprKind::Name, expr.operands[0].span, "$operand", {}, {}, {}};
    Expr member{ExprKind::Member, expr.span, "equals", {std::move(receiver)}, {}, {}};
    Expr invocation{ExprKind::Call, expr.span, {}, {std::move(member), expr.operands[1]}, {}, {}};
    if (right) inferred_[&invocation] = {std::nullopt, std::move(*right)};
    // The argument is a copy of the right operand: a test that proved it
    // present proves the copy.
    PresentMirror mirror(*this);
    mirror_present_reads(expr.operands[1], invocation.operands[1], mirror);
    IrNode result;
    try {
        result = call(invocation, context);
    } catch (Diagnostic&) {
        inferred_.erase(&invocation);
        context.scopes.pop_back();
        std::optional<IrNode> written = kept;
        if (!written) {
            try {
                written = value(expr.operands[1], context);
            } catch (Diagnostic&) {
            }
        }
        if (written && optional_payload(written->type)) {
            note_site("optional", &written->type);
            return optional_equality(expr, std::move(left), std::move(*written), context);
        }
        throw;
    } catch (...) {
        inferred_.erase(&invocation);
        context.scopes.pop_back();
        throw;
    }
    inferred_.erase(&invocation);
    context.scopes.pop_back();
    require_type(result.type, bool_type, expr.span);
    note_site("equals", result.operands.size() >= 2 ? &result.operands.back().type : nullptr);
    auto scoped = node(IrOp::ScopedValue, expr.span, bool_type);
    auto save = node(IrOp::Initialize, expr.operands[0].span);
    save.symbol = saved;
    save.operands.push_back(std::move(left));
    scoped.body.push_back(std::move(save));
    scoped.body.push_back(std::move(result));
    if (!negated) return scoped;
    auto negation = node(IrOp::Unary, expr.span, bool_type);
    negation.text = "!";
    negation.operands.push_back(std::move(scoped));
    return negation;
}

// `a === b` on two class or interface references: identity. An owner is
// compared as itself, not converted to `class` (E0466): comparing does not
// copy it. An optional right operand is compared as one
// (optional_equality). `!==` arrives as `!(a === b)`.
IrNode Lowering::identity_comparison(const Expr& expr, IrNode left, Context& context) {
    const bool site = expr.operator_span && recording_equality_sites();
    const auto note_site = [&](const char* path, const IrType& right_type) {
        if (!site) return;
        add_equality_site({*expr.operator_span, expr.span, path, describe_equality_type(program_, left.type),
                           describe_equality_type(program_, right_type),
                           has_type_parameter(left.type) || has_type_parameter(right_type)});
    };
    const auto& rhs = expr.operands[1];
    const auto root = symbol(root_class()).type;
    auto right = value(rhs, context);
    if (optional_payload(right.type)) {
        note_site("optional", right.type);
        return optional_equality(expr, std::move(left), std::move(right), context);
    }
    if (!unique_owner(left.type)) require_type(right.type, root, rhs.span);
    if (unique_owner(left.type) && !class_reference(right.type))
        throw Diagnostic(rhs.span, "expected a class or interface reference, got " + describe(right.type))
            .with_code("E0403").label("compared with a " + describe(left.type));
    note_site("identity", right.type);
    auto result = node(IrOp::Binary, expr.span, bool_type);
    // `!=` only in the typing of 0.3.0 (equality_as_030).
    result.text = expr.text == "!=" ? "!=" : "==";
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    return result;
}

IrNode Lowering::conditional(const Expr& expr, Context& context, const IrType* expected, bool call_argument,
                             ValueUse use) {
    // Taken before the condition, which may hold a conditional of its own.
    const auto origin = std::exchange(returned_origin_, std::nullopt);
    auto condition = condition_value(expr.operands[0], context);
    const auto& yes = expr.operands[1];
    const auto& no = expr.operands[2];
    auto result = node(IrOp::SelectValue, expr.span);
    result.operands.push_back(std::move(condition));
    const auto* required = use == ValueUse::Ordinary ? expected : nullptr;
    // Each arm of a returned conditional is checked against the result type
    // with that type's label, as a returned value is; a nested conditional
    // passes it on to its own arms.
    const auto label_arm = [&](const Expr& arm) {
        if (!origin || !required) return;
        expected_origin_ = origin;
        if (arm.kind == ExprKind::Conditional) returned_origin_ = origin;
    };
    if (!required && ((contextual_number(yes) && !contextual_number(no)) || yes.kind == ExprKind::Nil)) {
        auto when_false = value(no, context, expected, false, use);
        result.type = when_false.type;
        result.body.push_back(value(yes, context, &result.type));
        result.alternative.push_back(std::move(when_false));
    } else {
        label_arm(yes);
        auto when_true = value(yes, context, expected, call_argument, use);
        result.type = required ? *required : when_true.type;
        result.body.push_back(std::move(when_true));
        label_arm(no);
        result.alternative.push_back(value(no, context, &result.type, call_argument && expected));
    }
    return result;
}

// A retired comparison chain (E0292, docs/diagnostics/E0292.md): the fix
// writes each alternative as its own comparison, `x == a || x == b`. The
// subject is written again in each when reading it twice cannot be told from
// reading it once; otherwise it is read once into a temporary declared
// before the statement, where that keeps when and how often it is read; and
// otherwise the chain has no fix.

// A subject that may be read more than once: a local, a parameter or a
// constant, or a chain of plain field reads from one (an accessor is a call,
// and `?.` is not a field read).
bool rereadable_place(const IrProgram& program, const IrNode& node) {
    if (node.op == IrOp::Receiver) return true;
    if (node.op == IrOp::Load && node.symbol < program.symbols.size()) {
        const auto& item = program.symbols[node.symbol];
        return item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter ||
               (item.kind == SymbolKind::Global && item.constant);
    }
    return node.op == IrOp::Field && node.operands.size() == 1 && rereadable_place(program, node.operands.front());
}

bool rereadable_subject(const IrProgram& program, const IrNode& node) {
    return node.op != IrOp::Receiver && rereadable_place(program, node);
}

// An alternative evaluated between two reads of the subject: one with no
// call, assignment or update cannot change it.
bool effect_free(const IrNode& node) {
    switch (node.op) {
    case IrOp::Load: case IrOp::Receiver: case IrOp::Field: case IrOp::Index: case IrOp::Integer:
    case IrOp::Float: case IrOp::String: case IrOp::Boolean: case IrOp::Unary: case IrOp::Binary:
    case IrOp::Convert: case IrOp::Tuple: case IrOp::Project: case IrOp::EnumConstruct: case IrOp::EnumTag:
    case IrOp::Nil: case IrOp::TextEqual: case IrOp::TextLength: case IrOp::Length:
        break;
    default:
        return false;
    }
    const auto all = [](const std::vector<IrNode>& nodes) { return std::ranges::all_of(nodes, effect_free); };
    return all(node.operands) && all(node.body) && all(node.alternative);
}

// The fix's edits, as one text for the sink's note: each edit is its offset,
// its length and its text, and the name of a temporary is the byte \x01,
// which lower() replaces with the name it gives the temporary.
std::string encode_chain_edits(const std::vector<std::tuple<std::size_t, std::size_t, std::string>>& edits) {
    std::string encoded;
    for (const auto& [offset, length, text] : edits)
        encoded += std::to_string(offset) + "," + std::to_string(length) + "," + text + "\x1e";
    return encoded;
}

void Lowering::note_chain_fix(const Expr& expr, const IrNode& subject, const std::vector<IrNode>& alternatives,
                              const Context& context) const {
    auto* sink = DiagnosticSink::current();
    if (!sink) return;
    // The chain's own tokens: a group around it widens expr.span to its
    // parentheses, while the parser records the site without them.
    const Span chain = expr.chain_span.length ? expr.chain_span : expr.span;
    const auto& written = expr.operands.front();
    const auto connector = std::string(expr.chain_conjunction ? "&&" : "||");
    std::string binding;
    const auto report = [&](std::string fix, std::string kind, std::string reason, std::optional<Span> block) {
        auto typing = Diagnostic(chain, "the comparison chain is written out").with_code("E0292");
        if (!binding.empty()) typing.arg("binding", binding);
        if (!fix.empty()) typing.arg("fix", fix);
        if (!reason.empty()) typing.arg("declined", reason);
        typing.arg("kind", kind);
        if (block) typing.arg("block", block->file + ":" + std::to_string(block->offset));
        report_typing(*sink, std::move(typing));
    };
    if (expr.chain_connectors.size() + 2 != expr.operands.size()) return;
    const auto subject_text = source_text(written.span);
    const auto chain_text = source_text(chain);
    if (!subject_text || !chain_text) return;
    if (!expr.chain_fits) {
        report({}, "none",
               "written out, its comparisons would nest deeper than the syntax allows (E0809); give parts of it names "
               "with 'let' first",
               std::nullopt);
        return;
    }
    const auto parenthesized = [&](std::vector<std::tuple<std::size_t, std::size_t, std::string>> edits) {
        if (!expr.chain_bare) {
            edits.emplace_back(chain.offset, 0, "(");
            edits.emplace_back(chain.offset + chain.length, 0, ")");
        }
        return edits;
    };
    const auto expanded = [&](const std::string& subject_spelling) {
        std::vector<std::tuple<std::size_t, std::size_t, std::string>> edits;
        for (const auto& at : expr.chain_connectors)
            edits.emplace_back(at.offset, at.length, connector + " " + subject_spelling + " " + expr.text);
        return edits;
    };
    // The subject written again in each comparison.
    if (rereadable_subject(program_, subject) && std::ranges::all_of(alternatives, effect_free)) {
        if (subject_text->find("//") != std::string::npos || subject_text->find('\n') != std::string::npos) {
            report({}, "none", "the subject holds a comment or a line break, which writing it again would repeat",
                   std::nullopt);
            return;
        }
        report(encode_chain_edits(parenthesized(expanded(*subject_text))), "duplicate", {}, std::nullopt);
        return;
    }
    // A temporary declared before the statement, which reads the subject
    // first: a declaration, a `return`, an expression statement, or an `if`
    // that is not an `else if`, directly in a block.
    const auto* current = chain_statements_.empty() ? nullptr : &chain_statements_.back();
    // A subject read once that has no fix: the help shows the binding to
    // write and the comparisons over it.
    const auto decline = [&](const std::string& reason) {
        // The first two comparisons; the help does not grow with the chain.
        std::string compared;
        for (std::size_t i = 1; i < expr.operands.size() && i <= 2; ++i) {
            const auto alternative = source_text(expr.operands[i].span);
            if (!alternative) return report({}, "none", reason, std::nullopt);
            compared += (i == 1 ? "" : " " + connector + " ") + "value " + expr.text + " " + *alternative;
        }
        if (expr.operands.size() > 3) compared += " " + connector + " ...";
        binding = "const value = " + *subject_text + ";' and then '" + compared;
        report({}, "none", reason, std::nullopt);
    };
    const auto inside = [&](const Span& outer) {
        return outer.file == chain.file && outer.offset <= chain.offset &&
               chain.offset + chain.length <= outer.offset + outer.length;
    };
    if (!current || !inside(current->statement->span) || !current->statement->in_block) {
        decline("the subject is read once, and the chain is not in a statement before which its value could be "
                "kept; write the subject's value in a 'const' first");
        return;
    }
    const auto& statement = *current->statement;
    const Expr* first = nullptr;
    switch (statement.kind) {
    case StmtKind::Binding:
        if (statement.declaration && statement.declaration->initializer) first = &*statement.declaration->initializer;
        break;
    case StmtKind::Return: case StmtKind::Expression:
        if (!statement.expressions.empty()) first = &statement.expressions.front();
        break;
    case StmtKind::If:
        if (statement.initializer.empty() && !statement.expressions.empty()) first = &statement.expressions.front();
        break;
    case StmtKind::While: case StmtKind::For: case StmtKind::Do:
        decline("a loop's condition is evaluated each time round the loop, so its subject cannot be read once "
                "before it; write the subject's value in a 'const' inside the loop");
        return;
    default:
        break;
    }
    const bool within = first && first->span.file == chain.file && first->span.offset <= chain.offset &&
                        chain.offset + chain.length <= first->span.offset + first->span.length;
    const auto before = within ? source_span(written.span.file, first->span.offset,
                                             written.span.offset - first->span.offset)
                               : std::nullopt;
    const auto lead = before ? source_text(*before) : std::nullopt;
    const bool reads_first = lead && std::ranges::all_of(*lead, [](char c) {
        return c == '(' || c == '!' || c == ' ' || c == '\t' || c == '\n' || c == '\r';
    });
    if (!first || !reads_first) {
        decline("the subject is read once, and is not the first thing its statement evaluates, so keeping it in a "
                "'const' before the statement would change when it is read");
        return;
    }
    // The temporary's line, indented as the statement is, or on the
    // statement's line when another statement precedes it there.
    const auto line_start = source_span(statement.span.file, statement.span.offset - (statement.span.column - 1),
                                        statement.span.column - 1);
    const auto indentation = line_start ? source_text(*line_start) : std::nullopt;
    const bool own_line = indentation && std::ranges::all_of(*indentation, [](char c) { return c == ' ' || c == '\t'; });
    std::vector<std::tuple<std::size_t, std::size_t, std::string>> edits;
    edits.emplace_back(statement.span.offset, 0,
                       "const \x01 = " + *subject_text + ";" + (own_line ? "\n" + *indentation : std::string(" ")));
    edits.emplace_back(written.span.offset, written.span.length, "\x01");
    for (auto& edit : expanded("\x01")) edits.push_back(std::move(edit));
    // Names the temporary may not take: those visible here.
    std::string taken;
    for (const auto& scope : context.scopes)
        for (const auto& [name, id] : scope)
            if (name.starts_with("chain_subject")) taken += name + " ";
    auto encoded = encode_chain_edits(parenthesized(std::move(edits)));
    if (!taken.empty()) encoded = "taken:" + taken + "\x1d" + encoded;
    // Temporaries are numbered across the whole function, the body of the
    // outermost statement being lowered, so none relies on shadowing one of
    // an enclosing block.
    report(encoded, "temporary", {}, chain_statements_.front().block);
}

IrNode Lowering::comparison_chain(const Expr& expr, Context& context) {
    const auto& subject_expr = expr.operands.front();
    const auto& first_expr = expr.operands[1];
    std::optional<IrNode> first;
    if (contextual_number(subject_expr) && !contextual_number(first_expr)) {
        first = value(first_expr, context);
    }
    auto subject = value(subject_expr, context, first ? &first->type : nullptr);
    const auto subject_type = subject.type;
    if (!comparable(program_, receiver_type(subject_type), expr.text)) {
        throw Diagnostic(subject_expr.span, "operator '" + expr.text + "' is not defined for " + describe(subject_type))
            .with_code("E0413");
    }

    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field) {
        owner = symbol(owner).owner;
    }
    const auto local = add(SymbolKind::Local, "$comparison", subject_expr.span, owner);
    symbol(local).type = subject_type;
    symbol(local).constant = true;
    auto init = node(IrOp::Initialize, subject_expr.span);
    init.symbol = local;
    init.operands.push_back(std::move(subject));
    const auto comparison_type = class_reference(subject_type) ? symbol(root_class()).type : subject_type;

    auto compare = [&](std::size_t index) {
        const auto& input = expr.operands[index];
        auto result = node(subject_type.kind == TypeKind::String ? IrOp::TextEqual : IrOp::Binary,
                           input.span, bool_type);
        result.text = expr.text;
        auto load = node(IrOp::Load, subject_expr.span, subject_type);
        load.symbol = local;
        result.operands.push_back(std::move(load));
        result.operands.push_back(index == 1 && first ? std::move(*first) : value(input, context, &comparison_type));
        return result;
    };

    auto comparisons = compare(1);
    std::vector<IrNode> alternatives{comparisons.operands.back()};
    for (std::size_t i = 2; i < expr.operands.size(); ++i) {
        auto combined = node(IrOp::ShortCircuit, expr.span, bool_type);
        combined.text = expr.chain_conjunction ? "&&" : "||";
        combined.operands.push_back(std::move(comparisons));
        combined.body.push_back(compare(i));
        alternatives.push_back(combined.body.back().operands.back());
        comparisons = std::move(combined);
    }
    note_chain_fix(expr, init.operands.front(), alternatives, context);
    auto result = node(IrOp::ComparisonChain, expr.span, bool_type);
    result.body.push_back(std::move(init));
    result.body.push_back(std::move(comparisons));
    return result;
}

IrNode Lowering::range(const Expr& expr, Context& context, const IrType* expected, const Statement* each) {
    require_new_for_list(expr, expected);
    const auto& span = expr.span;
    const auto* expected_element = expected && collection(*expected) ? &expected->arguments.front() : nullptr;
    auto start = value(expr.operands[0], context, expected_element);
    // docs/design/Expressions030.md, String chains: a string first operand
    // makes the node a chain.
    if (start.type.kind == TypeKind::String) return string_chain(expr, context, std::move(start));
    // A range of `char` (docs/lang/Types.md, Characters) is the range of the
    // scalars' indices, an int32 range with an int32 step: the index of a
    // scalar is its code point less the 2,048 surrogates below it, so the
    // surrogate block is skipped and a step counts scalars. Each element is
    // mapped back to its scalar.
    const bool characters = start.type.kind == TypeKind::Char;
    const auto bound_type = start.type;
    const auto element = characters ? int32_type : start.type;
    const auto format = specified_integer_format(element);
    if (!format) throw Diagnostic(start.span, "a range requires integer bounds and step").with_code("E0429");
    // docs/design/Expressions030.md, Ranges with `..=`: exactly two bounds.
    if (expr.range_operators.size() > 1) {
        if (lowers_to_text(expr.operands[1], context)) throw not_text(expr.operands[0], element);
        const bool mixed = expr.range_inclusive[0] || expr.range_inclusive[1];
        throw Diagnostic(expr.range_operators[1], mixed ? "'..=' and '..' do not combine in one range"
                                                        : "a range has exactly two bounds")
            .with_code("E0263").label(mixed ? "a second range operator" : "a third bound starts here")
            .note("only text is joined by a chain 'a .. b .. c'; an integer range has a start, a stop and an optional step")
            .help("write 'start .. stop', 'start ..= stop', or either with ': step'");
    }
    const bool inclusive = !expr.range_inclusive.empty() && expr.range_inclusive.front();
    auto result = node(IrOp::ScopedValue, span,
                       expected_element ? *expected : collection_type(TypeKind::Array, bound_type));
    const auto integer = [&](const IrType& type, std::string digits) {
        auto literal = node(IrOp::Integer, span, type);
        literal.text = std::move(digits);
        return literal;
    };
    const auto binary = [&](std::string op, const IrType& type, IrNode left, IrNode right) {
        auto operation = node(IrOp::Binary, span, type);
        operation.text = std::move(op);
        operation.operands = {std::move(left), std::move(right)};
        return operation;
    };
    const auto convert = [&](const IrType& type, IrNode operand) {
        if (operand.type == type) return operand;
        auto operation = node(IrOp::Convert, span, type);
        operation.operands.push_back(std::move(operand));
        return operation;
    };
    const auto select = [&](IrNode condition, IrNode yes, IrNode no) {
        auto selection = node(IrOp::SelectValue, span, yes.type);
        selection.operands.push_back(std::move(condition));
        selection.body.push_back(std::move(yes));
        selection.alternative.push_back(std::move(no));
        return selection;
    };
    const auto save = [&](IrNode initializer, std::string name, bool constant = true) {
        return save_temporary(std::move(initializer), result.body, context, std::move(name), constant);
    };
    const auto store = [&](IrNode place, IrNode value) {
        auto operation = node(IrOp::Store, span);
        operation.operands = {std::move(place), std::move(value)};
        return operation;
    };
    // A scalar's index, and the scalar of an index, for a `char` range.
    const auto index_of = [&](IrNode scalar) {
        if (!characters) return scalar;
        const auto code = save(convert(uint32_type, std::move(scalar)), "$range_scalar");
        return convert(int32_type, select(binary(">", bool_type, code, integer(uint32_type, "57343")),
                                          binary("-", uint32_type, code, integer(uint32_type, "2048")), code));
    };
    const auto scalar_of = [&](IrNode index) {
        if (!characters) return index;
        const auto code = convert(uint32_type, std::move(index));
        return convert(char_type, select(binary(">=", bool_type, code, integer(uint32_type, "55296")),
                                         binary("+", uint32_type, code, integer(uint32_type, "2048")), code));
    };
    const auto current = save(index_of(std::move(start)), "$range_current", false);
    const auto stop = save([&] {
        try {
            return index_of(value(expr.operands[1], context, &bound_type));
        } catch (const Diagnostic&) {
            // `3 .. "turn"` is a chain whose integer operand is the error.
            if (lowers_to_text(expr.operands[1], context)) throw not_text(expr.operands[0], element);
            throw;
        }
    }(), "$range_stop");
    if (each && !expr.step_colon && format->bits <= 32) {
        // A for-each over a range with the default step and elements of at
        // most 32 bits compares with the stop instead of counting an index.
        // Its length, `stop - start` (plus one for `..=`), cannot overflow
        // int64; converting it to int32 fails as construction's length does.
        const auto nonempty = save(binary(inclusive ? "<=" : "<", bool_type, current, stop), "$range_nonempty");
        auto difference = binary("-", int64_type, convert(int64_type, stop), convert(int64_type, current));
        if (inclusive) difference = binary("+", int64_type, std::move(difference), integer(int64_type, "1"));
        save(convert(int32_type, select(nonempty, std::move(difference), integer(int64_type, "0"))), "$range_length");
        std::vector<IrNode> advance;
        if (!inclusive) {
            // `current < stop` before the step, so `current + 1` never
            // overflows and the element, `current - 1`, never underflows.
            // The element is computed after the store, not loaded before
            // it: the converter can let a closure that captures a binding
            // initialized from a load see a later store to the loaded local
            // in the same block (reproduced on the base compiler without
            // ranges), and storing first avoids that pattern.
            advance.push_back(store(current, binary("+", element, current, integer(element, "1"))));
            return for_each_range(*each, context, std::move(result.body), binary("<", bool_type, current, stop),
                                  std::move(advance), scalar_of(binary("-", element, current, integer(element, "1"))),
                                  {});
        }
        // `..=` may end at the type's maximum: step only while `current < stop`.
        const auto more = save(nonempty, "$range_more", false);
        advance.push_back(store(more, binary("<", bool_type, current, stop)));
        auto next = node(IrOp::Branch, span);
        next.operands.push_back(more);
        next.body.push_back(store(current, binary("+", element, current, integer(element, "1"))));
        advance.push_back(std::move(next));
        return for_each_range(*each, context, std::move(result.body), more, {}, scalar_of(current), std::move(advance));
    }
    const auto step = save(expr.step_colon ? value(expr.operands[2], context, &element)
                                           : integer(element, "1"), "$range_step");
    const auto& distance_type = format->bits <= 32 ? uint32_type : uint64_type;
    const auto zero = integer(distance_type, "0");
    const auto one = integer(distance_type, "1");

    // Signed ranks preserve order and let even the full int64 distance fit in
    // uint64. Negate the stride one short of its magnitude to handle INT64_MIN.
    const auto rank = [&](IrNode bound) {
        if (!format->is_signed) return convert(distance_type, std::move(bound));
        const auto signed_bound = convert(int64_type, std::move(bound));
        if (format->bits <= 32) {
            const auto bias = std::to_string(std::uint64_t{1} << (format->bits - 1));
            return convert(distance_type, binary("+", int64_type, signed_bound, integer(int64_type, bias)));
        }
        return select(binary("<", bool_type, signed_bound, integer(int64_type, "0")),
                      convert(uint64_type, binary("-", int64_type, signed_bound,
                                                 integer(int64_type, "-9223372036854775808"))),
                      binary("+", uint64_type, convert(uint64_type, signed_bound),
                             integer(uint64_type, "9223372036854775808")));
    };
    const auto from_rank = save(rank(current), "$range_from_rank");
    const auto to_rank = save(rank(stop), "$range_to_rank");
    auto low = from_rank;
    auto high = to_rank;
    auto stride = convert(distance_type, step);
    if (format->is_signed) {
        const auto descending = save(binary("<", bool_type, step, integer(element, "0")), "$range_descending");
        low = save(select(descending, to_rank, from_rank), "$range_low");
        high = save(select(descending, from_rank, to_rank), "$range_high");
        const auto signed_step = convert(int64_type, step);
        auto magnitude = convert(distance_type, binary("-", int64_type,
            integer(int64_type, format->bits <= 32 ? "0" : "-1"), signed_step));
        if (format->bits == 64) magnitude = binary("+", distance_type, std::move(magnitude), one);
        stride = select(descending, std::move(magnitude), std::move(stride));
    }
    const auto has_items = save(binary(inclusive ? "<=" : "<", bool_type, low, high), "$range_nonempty");
    IrNode count = node(IrOp::Binary, span);
    if (!inclusive) {
        auto last_offset = select(has_items, binary("-", distance_type,
                                 binary("-", distance_type, high, low), one), zero);
        // The division also checks a zero step for an empty range.
        count = binary("+", distance_type,
                       binary("/", distance_type, std::move(last_offset), std::move(stride)),
                       select(has_items, one, zero));
    } else {
        // The last offset of `..=` is `high - low`. Limiting the quotient
        // to the int32 maximum before adding one keeps a whole-domain range
        // from overflowing the distance type: its length then fails the
        // conversion below, as an over-long `..` range does.
        auto last_offset = select(has_items, binary("-", distance_type, high, low), zero);
        const auto quotient = save(binary("/", distance_type, std::move(last_offset), std::move(stride)),
                                   "$range_quotient");
        const auto limit = integer(distance_type, "2147483647");
        count = binary("+", distance_type, select(binary(">", bool_type, quotient, limit), limit, quotient),
                       select(has_items, one, zero));
    }
    const auto length = save(convert(int32_type, std::move(count)), "$range_length");
    if (!each && expected && expected->kind == TypeKind::Array && !expected->name.empty()) {
        auto size = node(IrOp::ScopedValue, span, int32_type);
        size.body = result.body;
        size.body.push_back(length);
        if (!context.untaken && fold(std::move(size), span).text != expected->name)
            throw Diagnostic(span, "range does not have the expected array length " + expected->name).with_code("E1506");
    }
    if (each) {
        // As construction's loop below: bind `current`, advance the index,
        // and add the step only while another element remains.
        const auto index = save(integer(int32_type, "0"), "$range_index", false);
        std::vector<IrNode> advance;
        advance.push_back(store(index, binary("+", int32_type, index, integer(int32_type, "1"))));
        auto next = node(IrOp::Branch, span);
        next.operands.push_back(binary("<", bool_type, index, length));
        next.body.push_back(store(current, binary("+", element, current, step)));
        advance.push_back(std::move(next));
        return for_each_range(*each, context, std::move(result.body), binary("<", bool_type, index, length), {},
                              scalar_of(current), std::move(advance));
    }
    auto allocation = node(IrOp::RepeatCollection, span, result.type);
    allocation.operands = {convert(uint64_type, length), scalar_of(current)};
    const auto items = save(std::move(allocation), "$range_items");
    const auto index = save(integer(int32_type, "0"), "$range_index", false);

    auto loop = node(IrOp::Loop, span);
    const auto in_range = binary("<", bool_type, index, length);
    loop.operands.push_back(in_range);
    auto target = node(IrOp::Index, span, bound_type);
    target.operands = {items, index};
    loop.body.push_back(store(std::move(target), scalar_of(current)));
    loop.body.push_back(store(index, binary("+", int32_type, index, integer(int32_type, "1"))));
    auto advance = node(IrOp::Branch, span);
    advance.operands.push_back(in_range);
    advance.body.push_back(store(current, binary("+", element, current, step)));
    loop.body.push_back(std::move(advance));
    result.body.push_back(std::move(loop));
    result.body.push_back(items);
    return result;
}

// docs/design/Expressions030.md, String chains. `first` is the lowered
// first operand, a string.
IrNode Lowering::string_chain(const Expr& expr, Context& context, IrNode first) {
    // A chain whose shape is not '..' alone is noted before its error, and
    // declines its fix.
    if (expr.braced || expr.step_colon || std::ranges::any_of(expr.range_inclusive, [](bool b) { return b; }))
        note_string_chain(expr, expr.span, std::nullopt);
    if (expr.braced)
        throw Diagnostic(expr.span, "braces group a range, not a string chain").with_code("E0263")
            .label("the first operand is a string")
            .help("write the chain without braces, or parenthesize it: '(a .. b)'");
    chain_operators(expr);
    if (expr.step_colon)
        throw Diagnostic(*expr.step_colon, "a string chain takes no step").with_code("E0263")
            .label("a step is written here")
            .note("a step belongs to an integer range; this chain joins text");
    auto operands = text_operands(expr, expr.span, std::nullopt, 1, context);
    operands.insert(operands.begin(), std::move(first));
    return concatenate_text(std::move(operands), expr.span);
}

// The string operands of `chain` from `first` on, lowered, and then the
// chain's note (E0287): an operand that is not a string (E1100) declines
// its fix, since '+' would not join it either.
std::vector<IrNode> Lowering::text_operands(const Expr& chain, const Span& at, const std::optional<Span>& assignment,
                                            std::size_t first, Context& context) {
    std::vector<IrNode> operands;
    try {
        for (std::size_t i = first; i < chain.operands.size(); ++i)
            operands.push_back(text_operand(chain.operands[i], context));
    } catch (const Diagnostic& error) {
        if (error.code() == "E1100")
            note_string_chain(chain, at, assignment, "an operand is not a string (E1100), which '+' does not join either");
        throw;
    }
    note_string_chain(chain, at, assignment);
    return operands;
}

// A string chain (E0287), or the statement `place ..= text;` whose operator
// is `assignment`, noted at `at` with its fix: '+' for each '..', '+=' for
// the statement's '..=', and parentheses around a '??' operand, which binds
// more loosely than '+'. A note in the sink, so a path that lowering
// abandons drops it; lower() reports each position once.
void Lowering::note_string_chain(const Expr& chain, const Span& at, const std::optional<Span>& assignment,
                                 std::string declined) const {
    auto* sink = DiagnosticSink::current();
    if (!sink) return;
    auto typing = Diagnostic(at, "the string chain is joined with '+'").with_code("E0287");
    typing.arg("statement", assignment ? "yes" : "no");
    // A statement's right side in parentheses is a chain of its own, which
    // string_chain notes.
    const bool joined = chain.kind == ExprKind::Range && (!assignment || (!chain.grouped && !chain.braced));
    std::vector<std::tuple<std::size_t, std::size_t, std::string>> edits;
    if (assignment) edits.emplace_back(assignment->offset, assignment->length, "+=");
    if (joined) {
        if (!declined.empty()) {
        } else if (chain.braced || chain.step_colon ||
                   std::ranges::any_of(chain.range_inclusive, [](bool b) { return b; })) {
            declined = "it is not a chain of '..' alone";
        } else if (!chain.chain_fits) {
            declined = "written with '+', it would nest deeper than the syntax allows (E0809); give parts of it names "
                       "with 'let' first";
        }
        for (const auto& at_operator : chain.range_operators) edits.emplace_back(at_operator.offset, at_operator.length, "+");
        for (const auto& operand : chain.operands) {
            if (operand.kind != ExprKind::Coalesce || operand.grouped) continue;
            edits.emplace_back(operand.span.offset, 0, "(");
            edits.emplace_back(operand.span.offset + operand.span.length, 0, ")");
        }
    } else if (!assignment && declined.empty()) {
        declined = "it is not a chain of '..' alone";
    }
    if (chain.braced) declined = "braces group a range, not a string chain";
    if (!declined.empty()) typing.arg("declined", declined);
    else typing.arg("fix", encode_chain_edits(edits));
    report_typing(*sink, std::move(typing));
}

// `..=` never joins text in an expression.
void Lowering::chain_operators(const Expr& chain) {
    for (std::size_t i = 0; i < chain.range_operators.size(); ++i) {
        if (!chain.range_inclusive[i]) continue;
        throw Diagnostic(chain.range_operators[i], "'..=' does not join text in an expression").with_code("E0263")
            .label("'..=' with string operands")
            .note("in an expression, '..=' makes an inclusive integer range; a chain joins text with '..'")
            .help("to append to a string, write the statement 'place ..= text;', or join with 'a .. b'");
    }
}

IrNode Lowering::text_operand(const Expr& syntax, Context& context) {
    auto operand = value(syntax, context);
    if (operand.type.kind != TypeKind::String) throw not_text(syntax, operand.type);
    return operand;
}

// E1100: a chain operand that is not a string, which `..` never converts.
Diagnostic Lowering::not_text(const Expr& syntax, const IrType& type) const {
    auto error = Diagnostic(syntax.span, "a string chain joins only strings, but this operand is " + describe(type))
        .with_code("E1100").label("this is " + describe(type))
        .note("'..' converts nothing to text; call 'to_string()' to join a value");
    if (syntax.kind == ExprKind::Binary && !syntax.grouped)
        error.help("operators bind more tightly than '..'; parenthesize the chain to apply one to the joined text, "
                   "as in '(a .. b) == c'");
    const auto start = source_span(syntax.span.file, syntax.span.offset, 0);
    const auto end = source_span(syntax.span.file, syntax.span.offset + syntax.span.length, 0);
    if (start && end) {
        if (syntax.kind == ExprKind::Name || syntax.grouped)
            error.suggest("convert it to text", *end, ".to_string()", Applicability::MaybeIncorrect);
        else
            error.suggest("convert it to text", {{*start, "("}, {*end, ").to_string()"}}, Applicability::MaybeIncorrect);
    }
    return error;
}

// Whether `syntax` lowers to a string, tried without keeping its
// diagnostics; used only on a path that already reports an error.
bool Lowering::lowers_to_text(const Expr& syntax, Context& context) {
    SpeculativeDiagnostics speculative;
    try {
        return value(syntax, context).type.kind == TypeKind::String;
    } catch (const Diagnostic&) {
        return false;
    }
}

// The text of `operands` in order. A string join tree, any nesting of
// string `+` and string `..` with or without parentheses, is one join
// (docs/lang/CoreLanguage.md, String chains): an operand that is itself a
// join gives its operands in place, so every leaf is evaluated, left to
// right, before the one allocation. Adjacent string constants fold at
// compile time; two or more operands left after folding are one
// `concat text` (NeuraIR 1.15).
IrNode Lowering::concatenate_text(std::vector<IrNode> operands, const Span& span) {
    std::vector<IrNode> folded;
    // A first operand that is a join already holds its folded operands, which
    // are taken whole: a long `a + b + c ...` adds each operand once.
    std::size_t first = 0;
    if (!operands.empty() && operands.front().op == IrOp::ConcatText) {
        folded = std::move(operands.front().operands);
        first = 1;
    }
    const auto append = [&](const auto& self, IrNode operand) -> void {
        if (operand.op == IrOp::ConcatText) {
            for (auto& inner : operand.operands) self(self, std::move(inner));
            return;
        }
        if (operand.op == IrOp::String && !folded.empty() && folded.back().op == IrOp::String) {
            folded.back().text += operand.text;
            return;
        }
        folded.push_back(std::move(operand));
    };
    for (auto index = first; index < operands.size(); ++index) append(append, std::move(operands[index]));
    if (folded.size() == 1) return std::move(folded.front());
    auto result = node(IrOp::ConcatText, span, string_type);
    result.operands = std::move(folded);
    return result;
}

// docs/design/Expressions030.md, `..=` as a statement.
IrNode Lowering::concatenation_assignment(const Statement& stmt, Context& context) {
    auto result = node(IrOp::Block, stmt.span);
    auto destination = capture_place(stmt.expressions[0], result.body, context);
    if (destination.type.kind != TypeKind::String) {
        throw Diagnostic(stmt.keyword, "a '..=' statement appends to a string, but the destination is " +
                                           describe(destination.type))
            .with_code("E0262").label("'..=' as a statement")
            .label(stmt.expressions[0].span, "this has type " + describe(destination.type))
            .note("'..=' makes an inclusive range, 'start ..= stop'; text is appended with 'place += text;'")
            .help("to make an inclusive range, use it as a value: 'let r = start ..= stop;'");
    }
    // As a compound assignment: the place's receiver and index once, the old
    // value once, then the right operands in order (an unparenthesized chain
    // joins after the old value), then the text, then one store.
    std::vector<IrNode> operands;
    operands.push_back(read_place(destination, context));
    const auto& right = stmt.expressions[1];
    if (right.kind == ExprKind::Range && !right.grouped && !right.braced) {
        if (std::ranges::any_of(right.range_inclusive, [](bool b) { return b; }))
            note_string_chain(right, stmt.keyword, stmt.keyword);
        chain_operators(right);
        for (auto& operand : text_operands(right, stmt.keyword, stmt.keyword, 0, context))
            operands.push_back(std::move(operand));
    } else {
        try {
            operands.push_back(text_operand(right, context));
        } catch (const Diagnostic& error) {
            if (error.code() == "E1100")
                note_string_chain(right, stmt.keyword, stmt.keyword,
                                  "the appended value is not a string (E1100), which '+=' does not append either");
            throw;
        }
        note_string_chain(right, stmt.keyword, stmt.keyword);
    }
    auto text = concatenate_text(std::move(operands), stmt.span);
    store_captured(std::move(destination), std::move(text), stmt.span, result.body, context);
    return result;
}

IrNode Lowering::expression(const Expr& expr, Context& context, const IrType* expected, bool call_argument,
                            ValueUse use) {
    work::add(work::Count::LoweredExpressions);
    if (expr.reference_mark && lowering_mark_ != &expr) {
        // A '&' counts as reached only when what it marks has lowered: one
        // whose own expression fails has no note, so the error stands alone.
        const auto outer = std::exchange(lowering_mark_, &expr);
        const struct Restore {
            const Expr*& slot;
            const Expr* value;
            ~Restore() { slot = value; }
        } restore{lowering_mark_, outer};
        auto result = expression(expr, context, expected, call_argument, use);
        note_reference_mark(expr, false, result.op == IrOp::Load || result.op == IrOp::Field);
        return result;
    }
    const Nest nest(*this, expr.span);
    if (lowering_probe) lowering_probe(expr);
    if (expr.kind == ExprKind::Binary && expr.text == "!==") {
        // docs/design/Expressions030.md, Value inequality: `a !== b` is
        // `!(a === b)`, lowered as that form so it builds the same image.
        Expr equal = expr;
        equal.text = "===";
        Expr negation{ExprKind::Unary, expr.span, "!", {std::move(equal)}, {}, {}};
        PresentMirror mirror(*this);
        mirror_present_reads(expr, negation.operands.front(), mirror);
        return expression(negation, context, expected, call_argument, use);
    }
    const bool guarded = expr.kind == ExprKind::Binary || expr.kind == ExprKind::Unary ||
                         expr.kind == ExprKind::PrefixUpdate || expr.kind == ExprKind::PostfixUpdate ||
                         expr.kind == ExprKind::ComparisonChain || expr.kind == ExprKind::Member ||
                         expr.kind == ExprKind::Index || expr.kind == ExprKind::Call;
    const auto lower = [&] { return expression_node(expr, context, expected, call_argument, use); };
    auto result = [&] {
        try {
            return guarded ? any_guard(expr, context, lower) : lower();
        } catch (Diagnostic& error) {
            if (optional_chain_ && error.code() == "E0592") extend_optional_chain(expr, expected, error);
            throw;
        }
    }();
    if (is_primitive_reference(result.type) && (!expected || result.type != *expected))
        return read_reference(std::move(result));
    return result;
}

#include "lowering_ui.inc"

// What a name written with type arguments in a value position is, and what
// it can take: only a generic enum's instance can be named there (a `const`
// alias such as `const IntOptional = Optional<int>;`); the other generic
// declarations take their type arguments where a type is written or in a call.
std::string Lowering::type_application_message(const IrNode& target) const {
    const std::string generic_only = "only an instance of a generic enum can be named here";
    if (target.op != IrOp::Reference || target.symbol == no_symbol) return generic_only;
    const auto& declared = symbol(target.symbol);
    const auto name = "'" + declared.name + "'";
    const bool generic = !declared.generics.empty();
    switch (declared.kind) {
    case SymbolKind::Class:
    case SymbolKind::Interface: {
        const char* what = declared.kind == SymbolKind::Interface ? "interface"
                           : declared.type.kind == TypeKind::Record ? "record" : "class";
        if (!generic) return name + (declared.kind == SymbolKind::Interface ? " is an " : " is a ") + what + " and takes no type arguments";
        return name + " is a generic " + what + ": " + generic_only + "; write " + declared.name +
               "<...> where a type is expected";
    }
    case SymbolKind::Function:
        if (!generic) return name + " is a function and takes no type arguments";
        return name + " is a generic function: write its type arguments in a call, or leave them out to infer them";
    default:
        return name + " is not a generic enum: " + generic_only;
    }
}

IrNode Lowering::expression_node(const Expr& expr, Context& context, const IrType* expected, bool call_argument,
                                 ValueUse use) {
    if (context.type_value && type_functions_.contains(context.function) && expected &&
        *expected == int32_type && (expr.kind == ExprKind::Name || expr.kind == ExprKind::TypeApplication ||
                                    expr.kind == ExprKind::Member)) {
        if (auto t = meta_type(expr, context)) {
            auto index = node(IrOp::Integer, expr.span, int32_type);
            // Type indices are local to this function. The linker remaps
            // nominal symbols in the table along with its other types.
            auto& attrs = symbol(context.function).attributes;
            auto& types = std::ranges::find(attrs, AttributeId::ComptimeTypes, &IrAttribute::id)->value.items;
            index.text = std::to_string(types.size());
            types.push_back(attribute_type(*t));
            return index;
        }
    }
    if (expr.projection) return project(expr, context);
    if (expr.comptime) {
        if (expr.kind == ExprKind::Conditional) {
            const bool yes = evaluate(expr.operands[0], context, &bool_type).text == "true";
            auto result = value(expr.operands[yes ? 1 : 2], context, expected, call_argument, use);
            if (!depends(expr.operands[0], context)) {
                auto other = context;
                other.untaken = true;
                value(expr.operands[yes ? 2 : 1], other, &result.type, call_argument, use);
            } else {
                check_names(expr.operands[yes ? 2 : 1], context, {});
            }
            return result;
        }
        if (expr.kind == ExprKind::Match) return compile_match(*expr.match, context, true, expected);
        if (expr.kind != ExprKind::Unary || expr.text != "comptime")
            throw Diagnostic(expr.span, "expected a comptime expression").with_code("E1501");
        auto result = evaluate(expr.operands.front(), context, expected);
        if (!context.evaluating && contains_snapshot(result))
            throw Diagnostic(expr.span, "a class instance or any cannot cross to run time").with_code("E1504");
        if (!context.evaluating && result.type.kind == TypeKind::Object)
            return share_constant(std::move(result), context, expr.span);
        return result;
    }
    switch (expr.kind) {
    case ExprKind::HtmlFactory:
        return html_factory(expr, context);
    case ExprKind::Stylesheet:
        return stylesheet(expr, context);
    case ExprKind::SqlIsland:
        return sql_island(expr, context);
    case ExprKind::TypeApplication: {
        auto target = expression(expr.operands.front(), context);
        if (templates_.contains(target.symbol) && symbol(target.symbol).kind == SymbolKind::Alias) {
            const auto instance = specialize_type(target.symbol, expr.type_arguments, expr.span, context);
            return reference(instance, expr.span, context, false);
        }
        if (target.op != IrOp::Reference || target.symbol == no_symbol ||
            (symbol(target.symbol).kind != SymbolKind::Enum && target.type.kind != TypeKind::Module))
            throw Diagnostic(expr.span, type_application_message(target)).with_code("E0417");
        // A copy: type() can add symbols.
        const auto generics = symbol(target.type.symbol).generics;
        target.type = apply_arguments(target.type, type_arguments(generics, expr.type_arguments, expr.span, context));
        target.span = expr.span;
        return target;
    }
    case ExprKind::Lambda: {
        auto result = lambda(*expr.lambda, context, expected);
        if (expr.text == "new") result.text = owned_lambda;
        return result;
    }
    case ExprKind::Generator: {
        auto result = generator_lambda(*expr.lambda, context);
        result.text = expr.text == "new" ? owned_lambda : generator_closure;
        return result;
    }
    case ExprKind::Interpolation:
        return interpolation(expr, context);
    case ExprKind::NameOf:
        return name_of(expr, context);
    case ExprKind::TypeOf:
        return type_of(expr, context);
    case ExprKind::Spawn:
        return spawn(expr, context);
    case ExprKind::Name: {
        // `$instance` is the receiver as the constructor shorthand writes it:
        // no source declares that name, so nothing can shadow it.
        if (expr.text == "$instance" && context.receiver != no_symbol && class_or_interface(symbol(context.receiver).kind))
            return receiver(context.receiver, expr.span, context);
        SymbolId promoted_receiver = no_symbol;
        auto id = find(expr.text, context, expr.span, &promoted_receiver);
        if (id == no_symbol && expr.text == "instance" && context.receiver != no_symbol &&
            class_or_interface(symbol(context.receiver).kind)) {
            return receiver(context.receiver, expr.span, context);
        }
        if (id == no_symbol) {
            auto error = Diagnostic(expr.span, "unknown name '" + expr.text + "'").with_code("E0304")
                .label("not found in this scope");
            suggest_name(error, expr.span, expr.text, visible_names(context), "a binding");
            if (expr.text == "defer")
                error.help("to defer a call, write 'defer f();' without parentheses around the call; "
                           "a callee in parentheses is bound to a name first");
            // `with(source)` with no braces after it is not a copy
            // (Types.md, Copy construction), so it reads as a call.
            if (expr.text == "with")
                error.help("a copy lists its replacements in braces after the source, which may be empty: "
                           "'with(source) { }'");
            throw error;
        }
        if (symbol(id).kind == SymbolKind::Function &&
            owner_kind(symbol(id).owner, SymbolKind::Class) != no_symbol &&
            (expr.text == "init" || expr.text == "deinit")) {
            throw Diagnostic(expr.span, "lifecycle functions require new, super.init, or destroy").with_code("E0509");
        }
        auto result = reference(id, expr.span, context, promoted_receiver == no_symbol);
        if (symbol(id).kind == SymbolKind::Field) result = route_field(std::move(result), expr, context);
        // A read that a test proves present has the payload type
        // (docs/lang/Types.md, Narrowing). The binding a place is reached
        // through keeps its optional type unless the payload is a reference,
        // since a projected value would take the store.
        if (const auto path = present_paths_.find(&expr); path != present_paths_.end() && place_expr_ != &expr)
            return narrowed_path(std::move(result), expr, path->second);
        if (present_reads_.contains(&expr) && place_expr_ != &expr) {
            if (const auto* payload = optional_payload(result.type);
                payload && (!place_root(expr) || class_reference(*payload) || payload->kind == TypeKind::List)) {
                auto project = node(IrOp::EnumProject, expr.span, *payload);
                project.symbol = library_variant(result.type.symbol, "Some", expr.span);
                project.text = "0";
                project.operands.push_back(std::move(result));
                return project;
            }
        }
        if (promoted_receiver != no_symbol &&
            (symbol(id).kind == SymbolKind::Function || symbol(id).kind == SymbolKind::Global)) {
            auto module = node(IrOp::Reference, expr.span, symbol(promoted_receiver).type);
            module.symbol = promoted_receiver;
            result.operands.push_back(std::move(module));
        }
        return result;
    }
    case ExprKind::Integer:
    case ExprKind::Float:
        return number(expr, expected);
    case ExprKind::String: {
        auto result = node(IrOp::String, expr.span, string_type);
        result.text = decode_string_literal(expr.text);
        return result;
    }
    case ExprKind::Nil: {
        // `nil` has no type of its own: it is the absent value of the
        // optional type the context expects (docs/lang/Types.md).
        if (use != ValueUse::Ordinary) expected = nullptr;
        if (!expected || !optional_payload(*expected)) {
            auto error = Diagnostic(expr.span, "nil requires an optional type").with_code("E0425");
            if (expected) error.label("expected " + describe(*expected) + ", which is never absent");
            else error.label("no optional type is expected here");
            if (expected && expected->kind == TypeKind::Char) error.note(character_value_note);
            throw error;
        }
        return absent_value(*expected, expr.span);
    }
    case ExprKind::Boolean: {
        auto result = node(IrOp::Boolean, expr.span, bool_type);
        result.text = expr.text;
        return result;
    }
    case ExprKind::Unary: {
        const auto& child = expr.operands.front();
        if (expr.text == "-" && ((child.kind == ExprKind::Integer && !child.character) || child.kind == ExprKind::Float))
            return number(child, expected, &expr.span);
        const bool logical = expr.text == "!";
        // The synthetic negation in a guarded return takes a bool guard.
        const auto operand_use = expr.implicit ? ValueUse::Ordinary : ValueUse::TruthOperand;
        auto input = logical ? value(child, context, &bool_type, false, operand_use)
                             : value(child, context, expected);
        if (logical && optional_reference(input.type)) return presence_test(std::move(input), expr.span, true);
        if (expr.text == "~" && input.type.kind != TypeKind::Integer)
            throw Diagnostic(expr.span, "unary '~' requires an integer operand").with_code("E0413");
        if (expr.text == "-" && input.type.kind != TypeKind::Integer && input.type.kind != TypeKind::Float)
            throw Diagnostic(expr.span, "unary minus requires a numeric operand").with_code("E0413");
        auto result = node(IrOp::Unary, expr.span, input.type);
        result.text = expr.text;
        result.operands.push_back(std::move(input));
        return result;
    }
    case ExprKind::Binary:
        return binary(expr, context, expected);
    case ExprKind::Conditional:
        return conditional(expr, context, expected, call_argument, use);
    case ExprKind::PrefixUpdate:
    case ExprKind::PostfixUpdate:
        return update(expr, context);
    case ExprKind::ComparisonChain:
        return comparison_chain(expr, context);
    case ExprKind::Member: {
        if (expr.operands.front().kind == ExprKind::OptionalMember) return member_of_optional(expr, context, false);
        auto result = select(expr, context);
        if (const auto path = present_paths_.find(&expr); path != present_paths_.end() && place_expr_ != &expr)
            return narrowed_path(std::move(result), expr, path->second);
        return result;
    }
    case ExprKind::OptionalMember:
        return optional_access(expr, nullptr, context);
    case ExprKind::Coalesce:
        return coalesce(expr, context);
    case ExprKind::Propagate:
        return propagate(expr, context);
    case ExprKind::Call:
        return call(expr, context, expected);
    case ExprKind::Index: {
        auto receiver = value(expr.operands[0], context);
        if (receiver.type.kind == TypeKind::Table) return table_lookup(expr, context, std::move(receiver));
        if (receiver.type.kind == TypeKind::Tuple) {
            const auto& index = expr.operands[1];
            const auto field = index.kind == ExprKind::Integer && !index.character ? aggregate_index(index.text, true)
                                                                                    : std::nullopt;
            if (!field || *field >= receiver.type.arguments.size())
                throw Diagnostic(index.span, "tuple indexing requires a nonnegative literal in range")
                    .with_code("E0414");
            auto result = node(IrOp::Project, expr.span, receiver.type.arguments[*field]);
            result.text = std::to_string(*field);
            result.operands.push_back(std::move(receiver));
            return result;
        }
        if (!collection(receiver.type))
            throw Diagnostic(expr.span, "indexing requires an array or list").with_code("E0414");
        auto index = value(expr.operands[1], context);
        if (index.type.kind != TypeKind::Integer)
            throw Diagnostic(index.span, "collection index must be an integer").with_code("E0414");
        if (receiver.type.kind == TypeKind::Array && !receiver.type.name.empty()) {
            const auto known = [](auto&& self, const IrNode& n) -> bool {
                if (n.op == IrOp::Integer) return true;
                return (n.op == IrOp::Binary || n.op == IrOp::Unary || n.op == IrOp::Convert) &&
                    std::ranges::all_of(n.operands, [&](const IrNode& child) { return self(self, child); });
            };
            if (!context.untaken && known(known, index)) index = fold(std::move(index), expr.operands[1].span);
            if (index.op == IrOp::Integer &&
                (index.text.starts_with('-') || std::stoull(index.text) >= std::stoull(receiver.type.name)))
                throw Diagnostic(index.span, "index outside fixed array of length " + receiver.type.name).with_code("E1506");
        }
        auto result = node(IrOp::Index, expr.span, receiver.type.arguments.front());
        result.operands.push_back(std::move(receiver));
        result.operands.push_back(std::move(index));
        return result;
    }
    case ExprKind::Table:
        return table_literal(expr, context, expected);
    case ExprKind::Collection: {
        // A literal in parentheses is always a tuple (Types.md, Tuples); one
        // in brackets is a tuple only where a tuple is expected.
        if (expr.parenthesized_tuple)
            return tuple(expr, context, expected && expected->kind == TypeKind::Tuple ? expected : nullptr);
        const bool tuple_expected = expected && expected->kind == TypeKind::Tuple;
        if (tuple_expected) {
            note_bracket_literal(expr);
            return tuple(expr, context, expected);
        }
        if (template_files_) note_bracket_literal(expr, true);
        require_new_for_list(expr, expected);
        auto result = node(IrOp::Collection, expr.span);
        if (expected && collection(*expected)) {
            if (expected->kind == TypeKind::Array && !expected->name.empty() &&
                expected->name != std::to_string(expr.operands.size()))
                throw Diagnostic(expr.span, "expected " + expected->name + " array elements, found " +
                                 std::to_string(expr.operands.size())).with_code("E1506");
            result.type = *expected;
        } else {
            if (expr.operands.empty())
                throw Diagnostic(expr.span, "empty collection literal needs an expected type").with_code("E0586");
            auto first = value(expr.operands.front(), context);
            result.type = collection_type(TypeKind::Array, first.type);
            result.operands.push_back(std::move(first));
        }
        const auto& element = result.type.arguments.front();
        for (std::size_t i = result.operands.size(); i < expr.operands.size(); ++i)
            result.operands.push_back(value(expr.operands[i], context, &element));
        return result;
    }
    case ExprKind::Range:
        return range(expr, context, expected);
    case ExprKind::New:
        if (expr.text == "bound") {
            auto target = expression(expr.operands.front(), context);
            if (target.op != IrOp::Reference || target.symbol == no_symbol ||
                symbol(target.symbol).kind != SymbolKind::Function || target.operands.empty() ||
                target.operands.front().type.kind == TypeKind::Module || static_member(target.symbol)) {
                throw Diagnostic(expr.operands.front().span, "new bound requires an instance method and its receiver")
                    .with_code("E0423");
            }
            auto result = bind_function(std::move(target), context, true);
            result.span = expr.span;
            return result;
        }
        return construct(expr, context, expected);
    case ExprKind::Copy:
        return copy(expr, context);
    case ExprKind::RecordValue:
        return record_value(expr, context, expected);
    case ExprKind::NamedVariant: {
        const auto target = expression(expr.operands.front(), context);
        if (target.op != IrOp::Reference || target.symbol == no_symbol ||
            symbol(target.symbol).kind != SymbolKind::Variant) {
            throw Diagnostic(expr.span, "expected a named enum variant").with_code("E0427");
        }
        return enum_construct(target, expr, context);
    }
    case ExprKind::Match:
        return lower_match(*expr.match, context, true, expected, call_argument, use);
    case ExprKind::TypeTest:
    case ExprKind::Cast: {
        // The parser admits a narrowing only where narrowing_if lowers it.
        if (expr.narrowing)
            throw Diagnostic(*expr.narrowing, "a narrowing binding is allowed only in the condition of an 'if'")
                .with_code("E0265");
        const auto retired_sites = retired_character_sites_.size();
        auto target = type(*expr.type, context);
        if (progress::listener)
            progress::report(progress::Stage::NeuraIR, expr.kind == ExprKind::Cast ? "Convert to" : "Test type",
                             describe(target), &expr.span);
        const auto retired_site = retired_character_since(retired_sites);
        if (is_primitive_reference(target))
            throw Diagnostic(expr.type->span, "a primitive reference must be bound to storage").with_code("E0428");
        if (expr.operands.front().kind == ExprKind::Nil) return nil_cast(expr, target);
        // The operand of `as char`, or of `as char?`, which converts to char
        // and lifts, is read as an argument for a uint32 parameter: a
        // literal expression adapts (lowering_char.inc).
        const auto* char_payload = optional_payload(target);
        const bool code_point = expr.kind == ExprKind::Cast &&
                                (target.kind == TypeKind::Char ||
                                 (char_payload && char_payload->kind == TypeKind::Char)) &&
                                integer_literal_expression(expr.operands.front());
        auto source = value(expr.operands.front(), context, code_point ? &uint32_type : nullptr);
        if (target.kind == TypeKind::Array && source.type.kind == TypeKind::Array &&
            source.type.arguments == target.arguments && expr.kind == ExprKind::Cast) {
            auto result = node(IrOp::ScopedValue, expr.span, target);
            auto saved = save_temporary(std::move(source), result.body, context, "$array");
            if (!target.name.empty()) {
                auto length = node(IrOp::Length, expr.span, int32_type);
                length.operands.push_back(saved);
                auto size = node(IrOp::Integer, expr.span, int32_type);
                size.text = target.name;
                auto test = node(IrOp::Binary, expr.span, bool_type);
                test.text = "!=";
                test.operands = {std::move(length), std::move(size)};
                auto check = node(IrOp::Branch, expr.span);
                check.operands.push_back(std::move(test));
                auto trap = node(IrOp::TrapMessage, expr.span);
                auto message = node(IrOp::String, expr.span, string_type);
                message.text = "failed array length cast";
                trap.operands.push_back(std::move(message));
                check.body.push_back(std::move(trap));
                result.body.push_back(std::move(check));
            }
            result.body.push_back(std::move(saved));
            return result;
        }
        // The retired `Character` named by this cast's type, for the cast's
        // own rows (plain_cast), not for casts in its operand, which are
        // lowered above.
        struct RestoreSite {
            std::optional<Span>& site;
            std::optional<Span> saved;
            ~RestoreSite() { site = std::move(saved); }
        } restore_site{cast_retired_site_, std::exchange(cast_retired_site_, retired_site)};
        if (optional_payload(source.type) || optional_payload(target))
            return optional_cast(expr, std::move(source), target, context);
        return plain_cast(expr, std::move(source), std::move(target), context);
    }
    case ExprKind::Import:
        throw Diagnostic(expr.span, "import must initialize a module-level alias").with_code("E0704");
    }
    throw Diagnostic(expr.span, "unsupported expression").with_code("E0899");
}

// `e as T` and `e is T` where neither type is optional: a numeric
// conversion, a conversion method, or a class reference cast or test.
IrNode Lowering::plain_cast(const Expr& expr, IrNode source, IrType target, Context& context) {
    {
        if (target.kind == TypeKind::Any) {
            if (expr.kind == ExprKind::TypeTest)
                throw Diagnostic(expr.span, "is requires a type that a value can have, not any").with_code("E0490")
                    .label("every value converts to any; test for the type it holds");
            return pack_any(std::move(source), expr.span);
        }
        if (source.type.kind == TypeKind::Any) {
            if (expr.kind == ExprKind::TypeTest) return any_type_test(std::move(source), target, expr.span, context);
            throw Diagnostic(expr.span, "operation is not defined for any").with_code("E0493")
                .label("'as' is not defined for any")
                .help("match the value instead: a 'match' arm 'name: " + describe(target) + "'");
        }
        if (expr.kind == ExprKind::Cast) {
            const auto source_pointer = pointer_class(program_, source.type.symbol);
            const auto target_pointer = pointer_class(program_, target.symbol);
            if (source_pointer != PointerKind::None && target_pointer != PointerKind::None &&
                source_pointer != target_pointer)
                throw Diagnostic(expr.span, "a cast cannot change a managed pointer's capability").with_code("E0415");
            if ((contains_pointer_type(program_, source.type) && (target.kind == TypeKind::Integer ||
                 contains_native_type(program_, target))) ||
                (contains_pointer_type(program_, target) && (source.type.kind == TypeKind::Integer ||
                 contains_native_type(program_, source.type))))
                throw Diagnostic(expr.span, "managed pointers cannot convert to or from native addresses or values")
                    .with_code("E0415");
            // A built-in upcast wins over a conformance to the base, which
            // E0588 refuses at the class anyway.
            const bool upcast = class_reference(source.type) && class_reference(target) &&
                                assignable(source.type, target);
            if (const auto method = upcast ? no_symbol : cast_method(source.type, target); method != no_symbol)
                return cast_call(method, std::move(source), target, expr.span);
        }
        if (class_reference(source.type) && class_reference(target)) {
            const auto test = expr.kind == ExprKind::TypeTest;
            if (!test) reject_erasure(source.type, target, expr.span);
            else reject_owner_test(source.type, expr.span);
            reject_owner_target(source.type, target, expr.span);
            auto result = node(test ? IrOp::ClassIs : IrOp::ClassCast, expr.span, test ? bool_type : target);
            if (test) result.type_arguments.push_back(target);
            result.operands.push_back(std::move(source));
            return result;
        }
        if (expr.kind == ExprKind::TypeTest && cast_retired_site_ && target.kind == TypeKind::Char &&
            class_reference(source.type))
            decline_retired_character(*cast_retired_site_, class_test_reason);
        if (expr.kind == ExprKind::TypeTest)
            throw Diagnostic(expr.span, "is requires class reference types").with_code("E0415");
        if (target.kind == TypeKind::Integer || target.kind == TypeKind::Char)
            if (auto error = literal_conversion_error(expr.operands.front(), source, target)) throw std::move(*error);
        if (source.type.kind == TypeKind::Char || target.kind == TypeKind::Char)
            return character_cast(std::move(source), target, expr, context);
        const auto numeric = [](const IrType& t) {
            return t.kind == TypeKind::Integer || t.kind == TypeKind::Float;
        };
        const bool allowed = numeric(target) &&
            (numeric(source.type) || (source.type.kind == TypeKind::Enum && target.kind == TypeKind::Integer &&
                                      !has_enum_payload(program_, source.type.symbol)));
        if (!allowed) {
            auto error = Diagnostic(expr.span, "cannot convert " + describe(source.type) + " to " + describe(target))
                .with_code("E0415");
            // A conformance to the optional of the target is not used for
            // the target itself: `as` takes the conformance to exactly T.
            if (expr.kind == ExprKind::Cast && !optional_payload(target) &&
                (source.type.kind == TypeKind::Object || source.type.kind == TypeKind::TypeParameter ||
                 (source.type.kind == TypeKind::Record && record_class(source.type.symbol)))) {
                const auto optional = optional_type(target, expr.span, context);
                if (cast_method(source.type, optional) != no_symbol)
                    error.help(describe(source.type) + " converts to " + describe(optional) + ": write 'as " +
                               describe(optional) + "'");
            }
            // A class or record that declares a `convert` returning the
            // target without listing the conformance: `as` calls only a
            // conformance's `convert` (Types.md, Conversions).
            if (expr.kind == ExprKind::Cast &&
                (source.type.kind == TypeKind::Object || source.type.kind == TypeKind::Record) &&
                source.type.symbol < program_.symbols.size() && symbol(source.type.symbol).kind == SymbolKind::Class) {
                const auto head = own_member(source.type.symbol, "convert");
                if (head != no_symbol && symbol(head).kind == SymbolKind::Function && !static_member(head)) {
                    resolve(head);
                    auto alternatives = entries_[head].overloads;
                    alternatives.insert(alternatives.begin(), head);
                    if (std::ranges::any_of(alternatives, [&](SymbolId branch) {
                            return symbol(branch).parameters.empty() && symbol(branch).type == target;
                        }))
                        error.help("'" + symbol(source.type.symbol).name + "' declares 'convert' to " +
                                   describe(target) + " but does not implement Convertible<" + describe(target) +
                                   ">: add 'implements Convertible<" + describe(target) + ">'");
                }
            }
            throw error;
        }
        auto result = node(IrOp::Convert, expr.span, std::move(target));
        result.operands.push_back(std::move(source));
        return result;
    }
}

IrNode Lowering::value(const Expr& expr, Context& context, const IrType* expected, bool call_argument,
                       ValueUse use) {
    const auto origin = std::exchange(expected_origin_, std::nullopt);
    // A value is packed where an `any` is expected; a conditional or a match
    // packs each of its results (docs/design/Matching030.md).
    if (expected && expected->kind == TypeKind::Any && expr.kind != ExprKind::Conditional &&
        expr.kind != ExprKind::Match)
        return pack_expression(expr, context, call_argument);
    if (expr.kind == ExprKind::New && origin) new_origin_.emplace(&expr, *origin);
    if (expr.reference_mark && expected && is_primitive_reference(*expected)) {
        // A '&T' expected of a computed value reaches its operands, which
        // are not what the '&' marks (E0293).
        try {
            auto result = expression(expr, context, expected, call_argument, use);
            return bind_written_reference(expr, std::move(result), *expected, &context);
        } catch (const Diagnostic& error) {
            if (error.code() != "E0428" || std::string_view(error.what()).ends_with("is not supported yet")) throw;
            note_reference_mark(expr, true);
            throw reference_mark_not_place(expr).note(error.what());
        }
    }
    // Where `T?` is expected, a literal, a collection literal, a lambda or a
    // target-typed `new` takes its type from `T`, and is then lifted.
    const auto* lifted_payload = expected && use == ValueUse::Ordinary ? optional_payload(*expected) : nullptr;
    // An operator's operands are typed against `T` too: the result is lifted
    // once, not each operand.
    const bool contextual_payload = lifted_payload &&
        (contextual_number(expr) || expr.kind == ExprKind::Collection || expr.kind == ExprKind::Table ||
         expr.kind == ExprKind::Lambda ||
         (expr.kind == ExprKind::New && !expr.type) || expr.kind == ExprKind::Binary ||
         expr.kind == ExprKind::Unary);
    const IrType payload_expected = contextual_payload ? *lifted_payload : IrType{};
    auto result = expression(expr, context, contextual_payload ? &payload_expected : expected, call_argument, use);
    if (!context.evaluating && contains_object(result) &&
        !compile_only_.contains(context.function))
        throw Diagnostic(expr.span, "a compile-time descriptor cannot cross to run time").with_code("E1504");
    if (expected && is_primitive_reference(*expected))
        return bind_written_reference(expr, std::move(result), *expected, &context);
    if (result.op == IrOp::Reference && result.symbol != no_symbol &&
        symbol(result.symbol).kind == SymbolKind::Variant) {
        const auto& variant = symbol(result.symbol);
        if (!variant.payload_types.empty())
            throw Diagnostic(expr.span, "enum variant '" + variant.name + "' requires a payload").with_code("E0427");
        if (has_enum_payload(program_, variant.owner)) result.op = IrOp::EnumConstruct;
    }
    if (result.op == IrOp::Reference && result.type.kind == TypeKind::Callable && result.symbol != no_symbol &&
        symbol(result.symbol).kind == SymbolKind::Function) {
        if (mut_method(result.symbol))
            throw Diagnostic(expr.span, "the 'mut' method '" + symbol(result.symbol).name +
                                            "' is called, not taken as a value").with_code("E0402")
                .label("a function value would hold a copy of the record")
                .help("call the method, or wrap the call in a lambda that takes the record as an '&' parameter");
        result = bind_function(std::move(result), context);
    }
    if (result.op == IrOp::Reference && expected &&
        (result.type.kind == TypeKind::Module || module_parameter(program_, result.symbol))) {
        const auto* wanted = optional_payload(*expected);
        if (!wanted) wanted = expected;
        if (wanted->kind == TypeKind::ModuleHandle) {
            const auto provider = result.type.symbol;
            require_provider(provider, expr.span);
            result.symbol = provider;
            const auto base = module_parameter(program_, provider) ? symbol(provider).bound->symbol : provider;
            result.type = {TypeKind::ModuleHandle, "module<" + symbol(base).name + ">", base, {}};
        }
    }
    if (result.type.kind == TypeKind::Void || result.type.kind == TypeKind::Module ||
        (result.type.kind == TypeKind::Callable && !is_function_value(result.type)) ||
        (result.op == IrOp::Reference && result.type.kind != TypeKind::ModuleHandle &&
         (result.symbol == no_symbol || symbol(result.symbol).kind != SymbolKind::Variant))) {
        throw Diagnostic(expr.span, "expected a value").with_code("E0422");
    }
    if (use != ValueUse::Ordinary) {
        // A condition is a bool or an optional class or interface
        // reference, which means present (docs/lang/CoreLanguage.md).
        if (assignable(result.type, bool_type) || optional_reference(result.type)) return result;
        auto error = Diagnostic(expr.span, "expected bool or an optional class or interface reference, got " +
                                               describe(result.type))
            .with_code("E0403").label("expected bool or an optional class or interface reference");
        if (class_reference(result.type)) {
            error.note(describe(result.type) + " is never absent, so it is not a condition");
        } else if (optional_payload(result.type)) {
            error.note("only an optional class or interface reference stands for its presence");
            if (const auto end = source_span(expr.span.file, expr.span.offset + expr.span.length, 0))
                error.suggest("test for presence", *end, " != nil", Applicability::MaybeIncorrect);
        }
        throw error;
    }
    if (expected) reject_erasure(result.type, *expected, expr.span);
    if (expected && call_argument && !assignable(result.type, *expected)) {
        if (const auto [method, converted] = argument_conversion(result.type, *expected); method != no_symbol) {
            auto argument = implicit_conversion(method, std::move(result), expr, converted, context,
                                                converted == *expected && origin ? origin->syntax : nullptr);
            return fit_optional(std::move(argument), *expected, expr.span, context);
        }
    }
    if (expected && expr.byte_literal && expected->kind == TypeKind::Integer && !assignable(result.type, *expected)) {
        // A byte literal is a `byte` whatever the context; another integer
        // type takes it through `as` (docs/lang/CoreLanguage.md, Byte
        // literals).
        try {
            require_type(result.type, *expected, expr.span, origin ? &*origin : nullptr);
        } catch (Diagnostic& error) {
            if (const auto text = source_text(expr.span))
                error.help("a byte literal is a 'byte'; convert it with 'as': " + *text + " as " + expected->name);
            throw;
        }
    }
    if (lifted_payload) result = fit_optional(std::move(result), *expected, expr.span, context);
    if (expected) require_type(result.type, *expected, expr.span, origin ? &*origin : nullptr);
    return result;
}

IrNode Lowering::condition_value(const Expr& expr, Context& context) {
    auto operand = value(expr, context, &bool_type, false, ValueUse::TruthOperand);
    if (optional_reference(operand.type)) return presence_test(std::move(operand), expr.span, false);
    return operand;
}

// An optional class or interface reference, `C?`, which a condition takes
// for its presence.
bool Lowering::optional_reference(const IrType& type) const {
    const auto* payload = optional_payload(type);
    return payload && class_reference(*payload);
}

void Lowering::place(const IrNode& destination, const Context* context) const {
    if (destination.op == IrOp::Index) return;
    if (destination.op != IrOp::Load && destination.op != IrOp::Field)
        throw Diagnostic(destination.span, "assignment requires a mutable binding, field, or element")
            .with_code("E0402");
    if (symbol(destination.symbol).name.starts_with("$capture"))
        throw Diagnostic(destination.span, "a captured binding cannot be reassigned").with_code("E0402");
    // A record's component (Types.md, Records): through a writable place,
    // and every component on the path `let`.
    // A record that an `&R` parameter borrows is changed through its `let`
    // components; its `last` ones never change after construction.
    if (destination.op == IrOp::Field && destination.type.kind == TypeKind::Record &&
        destination.operands.size() == 1 && is_primitive_reference(destination.operands.front().type) &&
        destination.symbol == reference_field(destination.operands.front().type))
        throw Diagnostic(destination.span, "a borrowed record is not replaced as a whole").with_code("E0402")
            .label("this borrows the caller's record")
            .help("assign its 'let' components one by one; the caller replaces the record by assigning its place");
    if (record_component_place(destination)) {
        if (context && header_component_store(destination, *context)) return;
        check_record_place(destination, context);
        return;
    }
    if (const auto& target = symbol(destination.symbol); target.constant) {
        if (last_binding(target)) assign_last(destination);
        auto error = Diagnostic(destination.span, "cannot assign to const '" + target.name + "'")
            .with_code("E0401").label("cannot assign to a constant binding");
        if (!target.span.file.empty()) error.label(name_span(destination.symbol), "declared constant here");
        if (const auto keyword = const_spans_.find(destination.symbol);
            keyword != const_spans_.end() && user_source(keyword->second.file) &&
            source_text(keyword->second) == "const")
            error.suggest("consider declaring it with 'let'", keyword->second, "let", Applicability::MaybeIncorrect);
        throw error;
    }
}

// A `last` member: with a value it is a constant; without one it is a
// deferred instance field that each constructor assigns exactly once.
void Lowering::mark_last_member(SymbolId id, const Declaration& decl, SymbolKind kind) {
    if (!decl.initializer && kind != SymbolKind::Field) {
        const auto at = decl.name_span.value_or(decl.span);
        throw Diagnostic(at, "a deferred 'last' binding must be a local or an instance field").with_code("E0447")
            .label("'" + decl.name + "' is declared without a value")
            .help(decl.static_member ? "give the static field its value where it is declared"
                                     : "give it its value where it is declared, or declare it inside a function body");
    }
    if (kind == SymbolKind::Field) set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(!decl.initializer));
}

// An assignment to a `last` binding that the definite-assignment analysis did
// not accept as its single assignment.
void Lowering::assign_last(const IrNode& destination) const {
    const auto& target = symbol(destination.symbol);
    const auto quoted = "'" + target.name + "'";
    if (deferred_binding(target) && target.kind == SymbolKind::Field) {
        auto error = Diagnostic(destination.span, "cannot assign to 'last' field " + quoted + " here")
            .with_code("E0445").label("only an 'init' of its class can assign it, once");
        if (!target.span.file.empty()) error.label(name_span(destination.symbol), "declared here without a value");
        error.help("assign it in each 'init' as '" + target.name + " = value' or 'instance." + target.name +
                   " = value', outside any closure");
        throw error;
    }
    auto error = deferred_binding(target)
        ? Diagnostic(destination.span, "cannot assign twice to " + quoted).with_code("E0440")
        : Diagnostic(destination.span, "cannot assign twice to " + quoted).with_code("E0401");
    error.label("second assignment");
    if (!target.span.file.empty())
        error.label(name_span(destination.symbol), deferred_binding(target) ? "declared here" : "first assigned here");
    if (const auto keyword = const_spans_.find(destination.symbol);
        !deferred_binding(target) && keyword != const_spans_.end() && user_source(keyword->second.file) &&
        source_text(keyword->second) == "last")
        error.suggest("consider declaring it with 'let' if it should change", keyword->second, "let",
                      Applicability::MaybeIncorrect);
    else if (!deferred_binding(target))
        error.help("consider declaring it with 'let' if it should change");
    throw error;
}

// Runs the definite-assignment analysis on a function or lambda body before
// lowering it. In a constructor it also covers the class's deferred fields.
void Lowering::check_definite_assignment(const Declaration& function, SymbolId id, Context& body_context) {
    std::vector<DeferredField> fields;
    DefiniteAssignmentOptions options;
    const auto owner = id == no_symbol ? no_symbol : symbol(id).owner;
    if (owner != no_symbol && symbol(owner).kind == SymbolKind::Class && function.name == "init" &&
        entries_[owner].declaration) {
        for (const auto& member : entries_[owner].declaration->members) {
            if (member.kind == DeclKind::Binding && member.last && !member.initializer && !member.static_member)
                fields.push_back({member.name, member.name_span.value_or(member.span)});
            else if (field_needs_value(owner, member))
                fields.push_back({member.name, member.name_span.value_or(member.span), false});
        }
        auto ctx = context(id);
        options.instance_is_receiver = find("instance", ctx, function.span) == no_symbol;
        options.trap_is_builtin = find("trap_with_message", ctx, function.span) == no_symbol;
    }
    std::vector<InstanceMember> members;
    if (owner != no_symbol && symbol(owner).kind == SymbolKind::Class && function.name == "init") {
        members = instance_members(owner);
        options.members = members;
    }
    const auto constructor = function.name_span.value_or(function.span);
    if (!fields.empty()) options.constructor = &constructor;
    if (decisions_.contains(id)) {
        options.selected = [&](const Statement& stmt) {
            auto& choices = decisions_.at(id)[&stmt];
            if (choices.empty()) throw Diagnostic(stmt.span, "missing compile-time control decision").with_code("E1501");
            const auto next = choices.front();
            choices.pop_front();
            return next;
        };
    }
    auto accepted = neura::check_definite_assignment(function.parameters, function.body, fields, options);
    if (const auto pending = pending_assignments_.find(id); pending != pending_assignments_.end()) {
        for (const auto* place : pending->second)
            if (!accepted.contains(place))
                throw Diagnostic(place->span, "cannot assign to this closed binding").with_code("E0402");
        pending_assignments_.erase(pending);
    }
    deferred_assignments_.insert(accepted.begin(), accepted.end());
    if (!decisions_.contains(id))
        merge_present_reads(proved_present_reads(function.parameters, function.body, presence_resolver(body_context)));
}

namespace {

// Whether any body in `declaration` names `name` as a bare name or as a
// member of `instance`: the storage of a field with only a getter.
bool names_storage(const Expr& expr, std::string_view name);
bool names_storage_in(const Declaration& declaration, std::string_view name);

bool names_storage(const Statement& stmt, std::string_view name) {
    const auto any = [&](const std::vector<Statement>& list) {
        return std::ranges::any_of(list, [&](const Statement& child) { return names_storage(child, name); });
    };
    if (std::ranges::any_of(stmt.expressions, [&](const Expr& expr) { return names_storage(expr, name); })) return true;
    if (stmt.declaration && stmt.declaration->initializer && names_storage(*stmt.declaration->initializer, name))
        return true;
    if (any(stmt.body) || any(stmt.alternative) || any(stmt.initializer) || any(stmt.step)) return true;
    for (const auto& arm : stmt.arms) {
        if ((arm.guard && names_storage(*arm.guard, name)) || (arm.value && names_storage(*arm.value, name)) ||
            any(arm.body))
            return true;
    }
    for (const auto& arm : stmt.select_arms)
        if ((arm.operation && names_storage(*arm.operation, name)) || any(arm.body)) return true;
    return false;
}

bool names_storage(const Expr& expr, std::string_view name) {
    if (expr.kind == Expr::Kind::Name && expr.text == name) return true;
    if (expr.kind == Expr::Kind::Member && expr.text == name && !expr.operands.empty() &&
        expr.operands.front().kind == Expr::Kind::Name && expr.operands.front().text == "instance")
        return true;
    if (std::ranges::any_of(expr.operands, [&](const Expr& operand) { return names_storage(operand, name); }))
        return true;
    if (expr.lambda && names_storage_in(*expr.lambda, name)) return true;
    return expr.match && names_storage(*expr.match, name);
}

bool names_storage_in(const Declaration& declaration, std::string_view name) {
    if (declaration.initializer && names_storage(*declaration.initializer, name)) return true;
    for (const auto& stmt : declaration.body)
        if (names_storage(stmt, name)) return true;
    for (const auto& clause : declaration.accessors) {
        if (clause.expression && names_storage(*clause.expression, name)) return true;
        for (const auto& stmt : clause.body)
            if (names_storage(stmt, name)) return true;
    }
    for (const auto& member : declaration.members)
        if (names_storage_in(member, name)) return true;
    return false;
}

} // namespace

// The instance members of `cls` and of its bases, for R2 (ObjectLifecycle.md,
// Definite initialization): fields, and as methods its functions and an
// inherited field whose accessor a subclass may supply. A nearer
// declaration hides a base's member of the same name.
std::vector<InstanceMember> Lowering::instance_members(SymbolId cls) {
    std::vector<InstanceMember> members;
    std::set<std::string, std::less<>> seen;
    for (auto scope = cls; scope != no_symbol && scope != root_class_; scope = symbol(scope).base) {
        if (symbol(scope).kind != SymbolKind::Class || scope >= entries_.size()) break;
        for (const auto& [name, id] : entries_[scope].names) {
            const auto kind = symbol(id).kind;
            if ((kind != SymbolKind::Field && kind != SymbolKind::Function) || name == "init" || name == "deinit" ||
                !seen.insert(name).second)
                continue;
            bool method = kind == SymbolKind::Function;
            if (!method && scope != cls && entries_[id].declaration)
                method = std::ranges::any_of(entries_[id].declaration->accessors, [](const AccessorClause& clause) {
                    return clause.dispatch != AccessorClause::Dispatch::None;
                });
            members.push_back({name, method, scope == cls});
        }
    }
    return members;
}

// R2 for field initializers: in declaration order, an initializer reads only
// earlier fields that have a value by then, and uses neither `instance` nor
// a method (E0593). A header's components have their values first: its
// constructor stores them before the body's initializers run.
void Lowering::check_field_initializers(SymbolId cls, const Declaration& declaration) {
    std::set<std::string, std::less<>> unready;
    for (const auto& member : declaration.members)
        if (member.kind == DeclKind::Binding && !member.static_member && !member.component && !member.name.empty())
            unready.insert(member.name);
    if (unready.empty()) return;
    std::vector<InstanceMember> members;
    bool instance_is_receiver = true;
    bool prepared = false;
    const bool header = std::ranges::any_of(declaration.members, [](const Declaration& member) { return member.component; });
    for (const auto& member : declaration.members) {
        if (member.kind != DeclKind::Binding || member.static_member || member.name.empty()) continue;
        const bool deferred = member.last && !member.initializer;
        if (member.initializer) {
            if (!prepared) {
                members = instance_members(cls);
                instance_is_receiver = find("instance", context(cls), declaration.span) == no_symbol;
                prepared = true;
            }
            check_field_initializer(*member.initializer, member.name, members, unready, instance_is_receiver, header);
        }
        if (!deferred && !field_needs_value(cls, member)) unready.erase(member.name);
    }
}

// R1 (Types.md, Definite initialization): a `let` instance field without an
// initializer whose type is not optional needs a value from every
// constructor. A primitive reference field has its own rule (E0513), and a
// field with only a getter whose storage no body of the class names has no
// storage to fill.
bool Lowering::field_needs_value(SymbolId owner, const Declaration& member) {
    if (member.kind != DeclKind::Binding || member.last || member.constant || member.initializer ||
        member.static_member || member.name.empty())
        return false;
    const auto id = own_member(owner, member.name);
    if (id == no_symbol || symbol(id).kind != SymbolKind::Field) return false;
    resolve(id);
    const auto& type = symbol(id).type;
    if (optional_payload(type) || is_primitive_reference(type)) return false;
    const bool getter = std::ranges::any_of(member.accessors, [](const auto& clause) { return !clause.setter; });
    const bool setter = std::ranges::any_of(member.accessors, [](const auto& clause) { return clause.setter; });
    if (getter && !setter && entries_[owner].declaration &&
        !names_storage_in(*entries_[owner].declaration, member.name))
        return false;
    return true;
}

void Lowering::merge_present_reads(PresentReads reads) {
    present_reads_.merge(reads.bindings);
    present_paths_.merge(reads.paths);
}

// Lowering rewrites some expressions as a copy (`!==` as `!(===)`, an
// extension call with its receiver as an argument): the reads a test proves
// present in the original are proved in the copy too.
// The copy is a temporary: the guard removes its entries when it ends, so
// that a later expression at the same address is not taken as proved.
void Lowering::mirror_present_reads(const Expr& original, const Expr& copy, PresentMirror& mirror) {
    if (present_reads_.contains(&original) && present_reads_.insert(&copy).second) mirror.added.push_back(&copy);
    if (const auto path = present_paths_.find(&original); path != present_paths_.end() &&
                                                         present_paths_.emplace(&copy, path->second).second)
        mirror.added.push_back(&copy);
    for (std::size_t i = 0; i < original.operands.size() && i < copy.operands.size(); ++i)
        mirror_present_reads(original.operands[i], copy.operands[i], mirror);
}

Lowering::PresentMirror::~PresentMirror() {
    for (const auto* expr : added) {
        owner.present_reads_.erase(expr);
        owner.present_paths_.erase(expr);
    }
}

// Whether no call can change what `node` reads (docs/lang/Types.md,
// Narrowing): `instance`, a binding of the body when the path is rooted at
// one, a `const` global, and a `last` or `const` field read from such a
// place, through the payload of a step proved present. An accessor, a
// `let` field or global, an element and a captured binding are not.
bool Lowering::stable_place(const IrNode& node, bool binding_root) const {
    switch (node.op) {
    case IrOp::Receiver:
        return true;
    case IrOp::Load: {
        if (node.symbol == no_symbol) return false;
        const auto& item = symbol(node.symbol);
        // A `const` or `last` member of a module, read through the module.
        if (!node.operands.empty())
            return item.kind == SymbolKind::Global && item.constant && node.operands.size() == 1 &&
                   node.operands.front().type.kind == TypeKind::Module;
        if (item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter) return binding_root;
        return item.kind == SymbolKind::Global && item.constant;
    }
    case IrOp::Field:
        // A lambda's copy of a captured binding, which nothing assigns
        // (E0402), is as stable as a `last` field.
        if (node.symbol != no_symbol && symbol(node.symbol).kind == SymbolKind::Field &&
            symbol(node.symbol).name.starts_with("$capture") && node.operands.size() == 1 &&
            node.operands.front().op == IrOp::Receiver)
            return true;
        return node.symbol != no_symbol && symbol(node.symbol).kind == SymbolKind::Field &&
               symbol(node.symbol).constant && node.operands.size() == 1 &&
               stable_place(node.operands.front(), binding_root);
    case IrOp::EnumProject:
        return node.operands.size() == 1 && stable_place(node.operands.front(), binding_root);
    default:
        return false;
    }
}

// A path read that a test proves present has the payload type when no
// call can change the path; otherwise it keeps its optional type.
IrNode Lowering::narrowed_path(IrNode read, const Expr& expr, bool binding_root) {
    const auto* payload = optional_payload(read.type);
    if (!payload || (place_root(expr) && !class_reference(*payload))) return read;
    if (!stable_place(read, binding_root)) return read;
    auto project = node(IrOp::EnumProject, expr.span, *payload);
    project.symbol = library_variant(read.type.symbol, "Some", expr.span);
    project.text = "0";
    project.operands.push_back(std::move(read));
    return project;
}

// Whether `expr` is the binding that the place being assigned is reached
// through, as `x` is in `x.field = value` and `x[i] = value`.
bool Lowering::place_root(const Expr& expr) const {
    for (const auto* at = place_expr_; at; at = at->operands.empty() ? nullptr : &at->operands.front()) {
        if (at == &expr) return true;
        if (at->kind != ExprKind::Member && at->kind != ExprKind::Index) return false;
    }
    return false;
}

IrNode Lowering::discard_binding(const Declaration& decl, Context& context) {
    if (!decl.initializer)
        throw Diagnostic(decl.span, "'_' requires a value initializer").with_code("E0310");
    std::optional<IrType> expected;
    if (decl.type) expected = type(*decl.type, context);
    auto result = node(IrOp::Discard, decl.span);
    result.operands.push_back(value(*decl.initializer, context, expected ? &*expected : nullptr));
    return result;
}

IrNode Lowering::save_temporary(IrNode initializer, std::vector<IrNode>& instructions,
                                Context& context, std::string name, bool constant) {
    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field)
        owner = symbol(owner).owner;
    const auto id = add(SymbolKind::Local, std::move(name), initializer.span, owner);
    symbol(id).type = initializer.type;
    symbol(id).constant = constant;
    auto load = node(IrOp::Load, initializer.span, initializer.type);
    load.symbol = id;
    auto init = node(IrOp::Initialize, initializer.span);
    init.symbol = id;
    init.operands.push_back(std::move(initializer));
    instructions.push_back(std::move(init));
    return load;
}

IrNode Lowering::capture_place(const Expr& expr, std::vector<IrNode>& instructions, Context& context) {
    auto destination = place_expression(expr, context);
    place(destination, &context);
    if (record_component_place(destination)) {
        capture_record_root(destination, instructions, context);
        return destination;
    }
    if (destination.op == IrOp::Load && !destination.operands.empty() &&
        destination.operands.front().type.kind != TypeKind::Module) {
        auto discard = node(IrOp::Discard, destination.operands.front().span);
        discard.operands.push_back(std::move(destination.operands.front()));
        instructions.push_back(std::move(discard));
        destination.operands.clear();
    } else if (destination.op == IrOp::Index || destination.op == IrOp::Field) {
        for (auto& operand : destination.operands)
            operand = save_temporary(std::move(operand), instructions, context, "$update_place");
    }
    return destination;
}

IrNode Lowering::update(const Expr& expr, Context& context) {
    auto result = node(IrOp::ScopedValue, expr.span);
    auto destination = capture_place(expr.operands.front(), result.body, context);
    const auto kind = destination.type.kind;
    if (kind != TypeKind::Integer && kind != TypeKind::Float)
        throw Diagnostic(expr.span, "'" + expr.text + "' requires a mutable numeric operand").with_code("E0413");
    result.type = destination.type;

    const bool postfix = expr.kind == ExprKind::PostfixUpdate;
    auto previous = postfix ? save_temporary(read_place(destination, context), result.body, context, "$update_old")
                            : read_place(destination, context);
    auto one = node(kind == TypeKind::Integer ? IrOp::Integer : IrOp::Float, expr.span, result.type);
    one.text = "1";
    auto updated = arithmetic(expr.text == "++" ? "+" : "-", expr.span, previous, std::move(one));
    if (!postfix)
        updated = save_temporary(std::move(updated), result.body, context, "$update_new");
    store_captured(std::move(destination), updated, expr.span, result.body, context);
    result.body.push_back(postfix ? std::move(previous) : std::move(updated));
    return result;
}

// Task<T> and Scope are the scope-bound classes: the trusted library
// declares each in its own module file.
bool Lowering::scope_bound_class(SymbolId id) const {
    if (id >= program_.symbols.size() || symbol(id).kind != SymbolKind::Class) return false;
    const auto file = source_file(program_, id);
    if (file == no_symbol) return false;
    const auto& path = symbol(file).library_path;
    return (symbol(id).name == "Task" && path == "std/concurrent/task.nra") ||
           (symbol(id).name == "Scope" && path == "std/concurrent/scope.nra");
}

// A type is scope-bound if it is Task<T>, Scope, or an array, list, or
// tuple with a scope-bound element (Concurrency.md section 4.3).
bool Lowering::scope_bound(const IrType& type, bool include_families) const {
    if (include_families && handle_family(program_, type)) return true;
    switch (type.kind) {
    case TypeKind::Table:
        return scope_bound(type.arguments.back(), false);
    case TypeKind::Object:
        return scope_bound_class(type.symbol);
    case TypeKind::Array:
    case TypeKind::List:
    case TypeKind::Tuple:
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return scope_bound(part, false); });
    default:
        return false;
    }
}

// True when `place` is, or is an element of, a local declared inside the
// innermost enclosing task scope. A parameter or an outer local is not.
bool Lowering::declared_in_task_scope(const IrNode& place, const Context& context) const {
    const auto* root = &place;
    while ((root->op == IrOp::Index || root->op == IrOp::Project) && !root->operands.empty())
        root = &root->operands.front();
    if (root->op != IrOp::Load || root->symbol == no_symbol || symbol(root->symbol).kind != SymbolKind::Local)
        return false;
    for (std::size_t i = context.task_scope_base; i < context.scopes.size(); ++i) {
        for (const auto& [name, id] : context.scopes[i]) {
            if (id == root->symbol) return true;
        }
    }
    return false;
}

void Lowering::require_scope_local(const IrNode& place, const IrType& stored, const Span& span,
                                   const Context& context) const {
    if (!scope_bound(stored) || declared_in_task_scope(place, context)) return;
    throw Diagnostic(span, "a value of type " + describe(stored) +
                           " cannot leave its scope: it can be stored only in a local declared inside that scope")
        .with_code("E0605");
}

// The module `module` of trusted library file `path`. The source loader
// supplies the file and retries when the program has not loaded it. The
// file of `context` gains a dependency so that the library file initializes
// first, as a primitive wrapper's does.
SymbolId Lowering::library_module(std::string_view path, std::string_view module, const Span& span,
                                  const Context& context, const std::string& message) {
    // The linker reads the same list (library_modules.hpp) to accept the
    // dependency below in a library file of a .nir.
    if (!library_module_listed(path, module))
        throw Diagnostic(span, "standard library module " + std::string(path) + " is not in library_modules")
            .with_code("E0899");
    const auto file = library_files_.find(path);
    if (file == library_files_.end()) {
        MissingPrimitiveWrapper missing(span, message, std::string(path));
        missing.with_code("E0701");
        throw missing;
    }
    const auto result = own_member(file->second, module);
    if (result == no_symbol || symbol(result).kind != SymbolKind::Module)
        throw Diagnostic(span, "invalid standard library module " + std::string(path)).with_code("E0899");
    resolve(result);
    const auto from = source_file(program_, lexical_owner(context));
    if (from != no_symbol && from != file->second && wrapper_imports_.emplace(from, result).second) {
        const auto dependency = add(SymbolKind::Import, "$concurrent", span, from);
        symbol(dependency).type = symbol(result).type;
    }
    return result;
}

bool Lowering::started_class(SymbolId id) const {
    if (id >= program_.symbols.size()) return false;
    const auto& item = program_.symbols[id];
    if (item.kind != SymbolKind::Class || item.name != "Started" || item.generics.size() != 1) return false;
    const auto file = source_file(program_, id);
    return file != no_symbol && program_.symbols[file].library_path == "std/concurrent/internal/started.nra";
}

bool Lowering::pending_class(SymbolId id) const {
    if (id >= program_.symbols.size()) return false;
    const auto& item = program_.symbols[id];
    if (item.kind != SymbolKind::Class || item.name != "Pending" || item.generics.size() != 1) return false;
    const auto file = source_file(program_, id);
    return file != no_symbol && program_.symbols[file].library_path == "std/concurrent/pending.nra";
}

bool Lowering::timer_class(SymbolId id) const {
    if (id >= program_.symbols.size()) return false;
    const auto& item = program_.symbols[id];
    if (item.kind != SymbolKind::Class || item.name != "Timer") return false;
    const auto file = source_file(program_, id);
    return file != no_symbol && program_.symbols[file].library_path == "std/concurrent/timer.nra";
}

bool Lowering::unit_enum(const IrType& type) const {
    if (type.kind != TypeKind::Enum || type.symbol >= program_.symbols.size()) return false;
    const auto& item = program_.symbols[type.symbol];
    const auto file = source_file(program_, type.symbol);
    return item.name == "Unit" && file != no_symbol && program_.symbols[file].library_path == "std/core/unit.nra";
}

IrNode Lowering::task_scope(const Statement& stmt, Context& context) {
    // Open decision "scope in initialization" (Concurrency.md section 18):
    // decided no. Globals are still being initialized there.
    if (context.function == no_symbol)
        throw Diagnostic(stmt.keyword, "a scope block is only allowed inside a function body").with_code("E0607");
    auto result = node(IrOp::TaskScope, stmt.span);
    const auto base = context.task_scope_base;
    ++context.task_scopes;
    context.task_scope_base = context.scopes.size();
    context.scopes.emplace_back();
    if (!stmt.bindings.empty()) {
        // `scope (name)`: a constant bound to the scope's handle. The scope's
        // identity arrives in a hidden local, and the handle wraps it.
        const auto& name = stmt.bindings.front();
        const auto scope_module = library_module("std/concurrent/scope.nra", "Scope", name.span, context,
                                                 "a scope handle requires Std.Concurrent.Scope");
        const auto scope_class = own_member(scope_module, "Scope");
        if (scope_class == no_symbol || !scope_bound_class(scope_class))
            throw Diagnostic(name.span, "Std.Concurrent.Scope must declare the class Scope").with_code("E0899");
        resolve(scope_class);
        const auto scope_init = own_member(scope_class, "init");
        if (scope_init == no_symbol) throw Diagnostic(name.span, "Std.Concurrent.Scope.Scope needs a constructor")
            .with_code("E0899");
        resolve(scope_init);
        const auto identity = add(SymbolKind::Local, "$scope", name.span, context.owner);
        symbol(identity).type = uint64_type;
        symbol(identity).constant = true;
        result.symbol = identity;
        auto load = node(IrOp::Load, name.span, uint64_type);
        load.symbol = identity;
        auto handle = node(IrOp::Allocate, name.span, symbol(scope_class).type);
        handle.symbol = scope_init;
        handle.operands.push_back(std::move(load));
        const auto binding = add(SymbolKind::Local, name.text, name.span, context.owner);
        symbol(binding).type = symbol(scope_class).type;
        symbol(binding).constant = true;
        context.scopes.back().emplace(name.text, binding);
        auto initialize = node(IrOp::Initialize, name.span);
        initialize.symbol = binding;
        initialize.operands.push_back(std::move(handle));
        result.body.push_back(std::move(initialize));
    }
    for (const auto& inner : stmt.body) append_statement(result.body, inner, context);
    context.scopes.pop_back();
    context.task_scope_base = base;
    --context.task_scopes;
    return result;
}

// select { arms }. Every arm's receiver and arguments are evaluated once, in
// source order, before anything is attempted; then one scheduler operation
// commits exactly one arm, and only that arm's block runs. The operation of
// an arm is a call of a selectable member of a Std.Concurrent handle:
// receive, send, join, or wait. Each such class provides select_handle(),
// what the scheduler waits on, and <member>_selected(code), which turns the
// committed outcome into what the member would have returned on its own.
IrNode Lowering::select_statement(const Statement& stmt, Context& context) {
    if (context.function == no_symbol)
        throw Diagnostic(stmt.keyword, "select is only allowed inside a function body").with_code("E0606");
    struct Arm {
        const SelectArm* syntax = nullptr;
        std::string member;
        std::string receiver_name;
        IrType receiver_type;
    };
    std::vector<Arm> arms;
    const SelectArm* fallback = nullptr;
    auto result = node(IrOp::Block, stmt.span);
    auto call = node(IrOp::SchedulerCall, stmt.span, uint64_type);
    context.scopes.emplace_back();
    const auto synthetic = [](Expr::Kind kind, const Span& span, std::string text) {
        return Expr{kind, span, std::move(text), {}, {}, std::nullopt};
    };
    const auto integer = [&](const IrType& type, std::string digits, const Span& span) {
        auto literal = node(IrOp::Integer, span, type);
        literal.text = std::move(digits);
        return literal;
    };
    for (const auto& arm : stmt.select_arms) {
        if (!arm.operation) {
            if (fallback) throw Diagnostic(arm.span, "a select has at most one '_' arm").with_code("E0606");
            fallback = &arm;
            continue;
        }
        const auto& operation = *arm.operation;
        if (operation.kind != ExprKind::Call || operation.operands.front().kind != ExprKind::Member)
            throw Diagnostic(operation.span, "a select arm is a call of send, receive, join, or wait")
                .with_code("E0606");
        const auto& callee = operation.operands.front();
        const auto kind = callee.text == "receive" ? select_receive : callee.text == "send" ? select_send
                        : callee.text == "join" ? select_join : callee.text == "wait" ? select_timer : 4U;
        const std::size_t expected = kind == select_send ? 1 : 0;
        if (kind == 4U || operation.operands.size() != 1 + expected || !operation.type_arguments.empty())
            throw Diagnostic(operation.span, "a select arm is a call of send, receive, join, or wait")
                .with_code("E0606");
        // The receiver is evaluated once and kept for the committed arm.
        auto receiver = value(callee.operands.front(), context);
        const auto index = std::to_string(arms.size());
        const auto receiver_span = callee.operands.front().span;
        if (receiver.type.kind != TypeKind::Object || value_member(receiver.type, "select_handle", true) == no_symbol ||
            value_member(receiver.type, callee.text + "_selected", true) == no_symbol)
            throw Diagnostic(receiver_span, "type " + describe(receiver.type) + " has no selectable member '" +
                                            callee.text + "'").with_code("E0305");
        Arm lowered{&arm, callee.text, "$select" + index, receiver.type};
        const auto saved = save_temporary(std::move(receiver), result.body, context, lowered.receiver_name);
        context.scopes.back().emplace(lowered.receiver_name, saved.symbol);
        // kind, then select_handle() of the receiver, then a send's value.
        const auto kind_operand = call.operands.size();
        call.operands.push_back(integer(uint32_type, std::to_string(kind), operation.span));
        auto handle_callee = synthetic(ExprKind::Member, receiver_span, "select_handle");
        handle_callee.operands.push_back(synthetic(ExprKind::Name, receiver_span, lowered.receiver_name));
        auto handle_call = synthetic(ExprKind::Call, receiver_span, {});
        handle_call.operands.push_back(std::move(handle_callee));
        auto handle = save_temporary(value(handle_call, context), result.body, context, "$handle" + index);
        if (kind == select_timer) {
            // A wait arm waits on a Std.Concurrent.Timer (kind 3) or on the
            // started host request of a Std.Concurrent.Pending (kind 4, NVR
            // 1.14), decided by the receiver's class: a program's own class
            // cannot stand in for either, whatever its select_handle() gives.
            const bool on_class = lowered.receiver_type.kind == TypeKind::Object;
            if (on_class && pending_class(lowered.receiver_type.symbol) && handle.type == uint64_type) {
                call.operands[kind_operand].text = std::to_string(select_request);
            } else if (!on_class || !timer_class(lowered.receiver_type.symbol) || handle.type.kind != TypeKind::Object) {
                throw Diagnostic(operation.span,
                                 "a wait arm waits on a Std.Concurrent.Timer or a Std.Concurrent.Pending")
                    .with_code("E0606");
            }
        }
        if (kind == select_send) {
            // Type the value as the member's parameter, as the call would.
            // A member has no parameters until it is resolved.
            const auto member = value_member(lowered.receiver_type, "send", true);
            if (member != no_symbol) resolve(member);
            if (member == no_symbol || symbol(member).parameters.size() != 1)
                throw Diagnostic(operation.span, "send takes the value to send").with_code("E0407");
            const auto parameter = substitute(symbol(symbol(member).parameters.front()).type,
                                              receiver_arguments(lowered.receiver_type, symbol(member).owner));
            auto sent = save_temporary(value(operation.operands[1], context, &parameter, true), result.body, context,
                                       "$sent" + index);
            call.operands.push_back(std::move(handle));
            call.operands.push_back(std::move(sent));
        } else {
            call.operands.push_back(std::move(handle));
        }
        arms.push_back(std::move(lowered));
    }
    if (arms.empty()) throw Diagnostic(stmt.span, "a select needs at least one arm that waits").with_code("E0606");
    call.text = std::string(fallback ? select_with_default : select_operation);
    const auto committed = save_temporary(std::move(call), result.body, context, "$selected");
    // The low half of the result is the committed arm, the high half its outcome.
    const auto arm_of = [&](const Span& span) {
        auto mask = node(IrOp::Binary, span, uint64_type);
        mask.text = "&";
        auto selected = committed;
        mask.operands.push_back(std::move(selected));
        mask.operands.push_back(integer(uint64_type, "4294967295", span));
        return mask;
    };
    const auto outcome_of = [&](const Span& span) {
        auto shift = node(IrOp::Binary, span, uint64_type);
        shift.text = ">>";
        auto selected = committed;
        shift.operands.push_back(std::move(selected));
        shift.operands.push_back(integer(uint32_type, "32", span));
        auto narrowed = node(IrOp::Convert, span, uint32_type);
        narrowed.operands.push_back(std::move(shift));
        return narrowed;
    };
    const auto arm_block = [&](const SelectArm& arm, const Arm* waits) {
        auto block = node(IrOp::Block, arm.span);
        context.scopes.emplace_back();
        if (waits) {
            auto outcome_name = synthetic(ExprKind::Name, arm.span, "$outcome");
            auto finisher = synthetic(ExprKind::Member, arm.operation->span, waits->member + "_selected");
            finisher.operands.push_back(synthetic(ExprKind::Name, arm.operation->span, waits->receiver_name));
            auto finish = synthetic(ExprKind::Call, arm.operation->span, {});
            finish.operands.push_back(std::move(finisher));
            finish.operands.push_back(std::move(outcome_name));
            const auto outcome = save_temporary(outcome_of(arm.span), block.body, context, "$outcome");
            context.scopes.back().emplace("$outcome", outcome.symbol);
            auto produced = expression(finish, context);
            if (arm.binding) {
                if (produced.type.kind == TypeKind::Void)
                    throw Diagnostic(arm.binding->span, "this operation has no result to bind").with_code("E0606");
                if (arm.binding->text != "_" && context.scopes.back().contains(arm.binding->text))
                    throw duplicate_local(arm.binding->span, "duplicate local binding '" + arm.binding->text + "'",
                                          context.scopes.back().find(arm.binding->text)->second)
                        .with_code("E0301");
                const auto binding = add(SymbolKind::Local, arm.binding->text, arm.binding->span, context.owner);
                symbol(binding).type = produced.type;
                symbol(binding).constant = arm.constant_binding;
                if (arm.binding->text != "_") context.scopes.back().emplace(arm.binding->text, binding);
                auto initialize = node(IrOp::Initialize, arm.binding->span);
                initialize.symbol = binding;
                initialize.operands.push_back(std::move(produced));
                block.body.push_back(std::move(initialize));
            } else {
                auto discard = node(IrOp::Discard, arm.operation->span);
                discard.operands.push_back(std::move(produced));
                block.body.push_back(std::move(discard));
            }
        }
        for (const auto& inner : arm.body) append_statement(block.body, inner, context);
        context.scopes.pop_back();
        return block;
    };
    // The last listed arm, or the default arm, needs no test: it is what
    // remains when no earlier index matched.
    std::optional<IrNode> chain;
    if (fallback) chain = arm_block(*fallback, nullptr);
    for (std::size_t position = arms.size(); position-- > 0;) {
        auto block = arm_block(*arms[position].syntax, &arms[position]);
        if (!chain) {
            chain = std::move(block);
            continue;
        }
        const auto& span = arms[position].syntax->span;
        auto test = node(IrOp::Binary, span, bool_type);
        test.text = "==";
        test.operands.push_back(arm_of(span));
        test.operands.push_back(integer(uint64_type, std::to_string(position), span));
        auto branch = node(IrOp::Branch, span);
        branch.operands.push_back(std::move(test));
        branch.body.push_back(std::move(block));
        branch.alternative.push_back(std::move(*chain));
        chain = std::move(branch);
    }
    result.body.push_back(std::move(*chain));
    context.scopes.pop_back();
    return result;
}

// `spawn call`. The parent evaluates the callee, a receiver, and the
// arguments exactly as the call would, and the task starts from those
// values: they become the captures of a function value that takes no
// arguments and makes the call. A void call yields Unit, so every task has
// a result to join.
IrNode Lowering::spawn(const Expr& expr, Context& context, bool handle) {
    const auto& operand = expr.operands.front();
    if (context.function == no_symbol || context.task_scopes == 0)
        throw Diagnostic(expr.span, "spawn requires an enclosing scope block in the same function body")
            .with_code("E0603");
    const std::string missing = "spawn requires Std.Concurrent.Task";
    const auto task_module = library_module("std/concurrent/task.nra", "Task", expr.span, context, missing);
    const auto task_class = own_member(task_module, "Task");
    if (task_class == no_symbol || !scope_bound_class(task_class))
        throw Diagnostic(expr.span, "Std.Concurrent.Task must declare the class Task").with_code("E0899");
    resolve(task_class);
    const auto task_init = own_member(task_class, "init");
    if (task_init == no_symbol || symbol(task_class).generics.size() != 1)
        throw Diagnostic(expr.span, "Std.Concurrent.Task.Task must be Task<T> with a constructor").with_code("E0899");
    resolve(task_init);

    auto invocation = call(operand, context);
    std::optional<IrNode> qualifier;
    if (invocation.op == IrOp::ScopedValue && invocation.body.size() == 2 &&
        invocation.body.front().op == IrOp::Discard) {
        // A static member's qualifier is evaluated, then dropped (see call).
        qualifier = std::move(invocation.body.front().operands.front());
        auto inner = std::move(invocation.body.back());
        invocation = std::move(inner);
    }
    // The parent evaluates the arguments of a reordered named call in
    // written order before it starts the task (Calls030.md).
    auto prelude = named_call_prelude(invocation);
    reject_saved_mut_call(invocation, operand.span, "spawned");
    if (invocation.op != IrOp::Call && invocation.op != IrOp::VirtualCall && invocation.op != IrOp::CallClosure)
        throw Diagnostic(operand.span, "spawn requires a call of a function, a method, or a function value")
            .with_code("E0603");
    if (invocation.type.kind == TypeKind::Any) throw any_boundary(operand.span, "the result of a spawned call");

    ClosureEnvironment environment{closure_layout(expr.span, context), context, {}, {}};
    for (std::size_t i = 0; i < invocation.operands.size(); ++i) {
        auto& input = invocation.operands[i];
        if (i == 0 && invocation.op == IrOp::VirtualCall && input.type.kind == TypeKind::Module) {
            // A module receiver is static and has no runtime value.
            if (input.op == IrOp::Receiver) input.op = IrOp::Reference;
            continue;
        }
        if (scope_bound(input.type))
            throw Diagnostic(input.span, "a value of type " + describe(input.type) +
                                         " cannot leave its scope: it cannot be passed to spawn").with_code("E0605");
        // A record borrow is not transferable (task analysis), and the task's
        // captures, which would hold it, are fields that the verifier refuses.
        if (record_borrow(input.type))
            throw Diagnostic(input.span, "a value of type " + describe(input.type) +
                                         " is not transferable, so it cannot be given to a spawned task")
                .with_code("E0602")
                .label("not transferable")
                .note("a record is borrowed by a parameter for one call, and a task does not share it")
                .help("give the task a copy of the record, and assign the result back after 'join'");
        const auto span = input.span;
        const auto field = add(SymbolKind::Field, "$capture" + std::to_string(environment.inputs.size()),
                               span, environment.layout);
        symbol(field).type = input.type;
        environment.fields.emplace(field, field);
        environment.inputs.emplace_back(field, std::move(input));
        input = closure_field(field, span);
    }

    IrType result_type = invocation.type;
    std::vector<IrNode> instructions;
    if (invocation.type.kind == TypeKind::Void) {
        const auto unit_module = library_module("std/core/unit.nra", "Unit", expr.span, context, missing);
        const auto unit = own_member(unit_module, "Unit");
        if (unit == no_symbol || symbol(unit).kind != SymbolKind::Enum)
            throw Diagnostic(expr.span, "Std.Core.Unit must export its Unit enum").with_code("E0899");
        resolve(unit);
        const auto unit_value = own_member(unit, "Value");
        if (unit_value == no_symbol || symbol(unit_value).kind != SymbolKind::Variant)
            throw Diagnostic(expr.span, "Std.Core.Unit.Unit must declare the variant Value").with_code("E0899");
        result_type = symbol(unit).type;
        auto discard = node(IrOp::Discard, operand.span);
        discard.operands.push_back(std::move(invocation));
        instructions.push_back(std::move(discard));
        auto value = node(IrOp::Reference, operand.span, result_type);
        value.symbol = unit_value;
        auto finish = node(IrOp::Return, operand.span);
        finish.operands.push_back(std::move(value));
        instructions.push_back(std::move(finish));
    } else {
        if (scope_bound(result_type))
            throw Diagnostic(operand.span, "a value of type " + describe(result_type) +
                                           " cannot leave its scope: a task cannot return it").with_code("E0605");
        auto finish = node(IrOp::Return, operand.span);
        finish.operands.push_back(std::move(invocation));
        instructions.push_back(std::move(finish));
    }

    const auto callable = callable_type({result_type}, expr.span);
    const auto method = closure_method(environment.layout, callable, expr.span, {});
    program_.bodies.push_back({method, std::move(instructions)});
    auto started = node(IrOp::Spawn, expr.span, uint64_type);
    started.operands.push_back(closure_value(callable, environment, expr.span));
    started.operands.back().text = task_closure;

    if (!handle) {
        // Nothing can join this task, so the runtime need not keep its
        // result until the scope closes.
        auto dropped = node(IrOp::Discard, expr.span);
        dropped.operands.push_back(std::move(started));
        if (!prelude.empty()) {
            auto block = node(IrOp::Block, expr.span);
            block.body = std::move(prelude);
            block.body.push_back(std::move(dropped));
            dropped = std::move(block);
        }
        if (!qualifier) return dropped;
        auto both = node(IrOp::Block, expr.span);
        auto first = node(IrOp::Discard, qualifier->span);
        first.operands.push_back(std::move(*qualifier));
        both.body.push_back(std::move(first));
        both.body.push_back(std::move(dropped));
        return both;
    }
    Substitution arguments{{symbol(task_class).generics.front(), result_type}};
    auto task = node(IrOp::Allocate, expr.span, apply_arguments(symbol(task_class).type, arguments));
    task.symbol = task_init;
    task.operands.push_back(std::move(started));
    if (!prelude.empty()) {
        named_prelude_ = std::move(prelude);
        task = finish_call(std::move(task));
    }
    return qualifier ? discard_before(std::move(*qualifier), std::move(task)) : std::move(task);
}

IrNode Lowering::statement(const Statement& stmt, Context& context) {
    const Nest nest(*this, stmt.span);
    const LoweringScope scope;
    if (stmt.comptime) return compile_statement(stmt, context);
    switch (stmt.kind) {
    case StmtKind::Binding: {
        const auto& declaration = *stmt.declaration;
        if (progress::listener) {
            const auto annotation = declaration.type ? ": " + with_suffixes(*declaration.type, declaration.type->name)
                                                     : std::string{};
            progress::report(progress::Stage::NeuraIR, "Check variable", declaration.name + annotation,
                             &declaration.span, progress::Kind::Variable);
        }
        if (declaration.import_form != Declaration::ImportForm::None)
            throw misplaced_import(declaration, "a block");
        if (declaration.comptime && declaration.kind == DeclKind::Function && !declaration.exported) {
            auto id = add(SymbolKind::Function, declaration.name, declaration.span, context.owner);
            if (!context.scopes.back().emplace(declaration.name, id).second)
                throw Diagnostic(declaration.span, "duplicate local function").with_code("E0301");
            entries_[id].declaration = &declaration;
            entries_[id].resolution = Resolution::Pending;
            symbol(id).constant = symbol(id).has_body = true;
            for (const auto& scope : context.scopes)
                for (auto [name, local] : scope)
                    if (local == id || constants_.contains(local) || compile_only_.contains(local))
                        entries_[id].names[name] = local;
            lower_declaration(id);
            return node(IrOp::Block, stmt.span);
        }
        if (declaration.kind != DeclKind::Binding || declaration.exported ||
            declaration.override_member || declaration.promote_import || declaration.static_member) {
            throw Diagnostic(declaration.span, "expected a local value binding").with_code("E0431");
        }
        if (declaration.name == "_") return discard_binding(declaration, context);
        if (const auto earlier = context.scopes.back().find(declaration.name);
            earlier != context.scopes.back().end()) {
            auto error = Diagnostic(declaration.name_span.value_or(declaration.span),
                                    "duplicate local binding '" + declaration.name + "'")
                .with_code("E0301").label("'" + declaration.name + "' is bound again here");
            const auto& first = symbol(earlier->second);
            if (!first.span.file.empty()) error.label(name_span(earlier->second), "first bound here");
            error.help(first.constant ? "give the second binding another name"
                                      : "give the second binding another name, or assign to the first one");
            throw error;
        }
        if (declaration.comptime) {
            auto id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
            symbol(id).constant = true;
            constant_binding(id, declaration, context);
            context.scopes.back().emplace(declaration.name, id);
            return node(IrOp::Block, stmt.span);
        }
        if (!declaration.initializer && declaration.last && declaration.type) {
            // `last x: T;`: declared now, assigned exactly once later.
            auto declared = type(*declaration.type, context);
            if (declared.kind == TypeKind::Void)
                throw Diagnostic(declaration.type->span, "a binding cannot have type void").with_code("E0416");
            reject_stored_record_borrow(declared, declaration.type->span, "a binding");
            if (is_primitive_reference(declared))
                throw Diagnostic(declaration.type->span, "a deferred 'last' binding cannot have a primitive reference type")
                    .with_code("E0428");
            auto id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
            record_names(id, declaration);
            symbol(id).constant = true;
            symbol(id).type = declared;
            set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(true));
            context.scopes.back().emplace(declaration.name, id);
            auto result = node(IrOp::Initialize, stmt.span);
            result.symbol = id;
            return result;
        }
        if (!declaration.initializer) {
            auto error = Diagnostic(declaration.span, "a local binding requires an initializer").with_code("E0404")
                .label("'" + declaration.name + "' is declared without a value");
            const auto after = declaration.type ? std::optional<Span>(declaration.type->span) : declaration.name_span;
            if (const auto at = after ? source_span(after->file, after->offset + after->length, 0) : std::nullopt)
                error.suggest("give it an initial value", *at, " = <value>", Applicability::HasPlaceholders);
            if (const auto keyword = Span{declaration.span.file, declaration.span.line, declaration.span.column,
                                          declaration.span.offset, 3};
                declaration.type && user_source(keyword.file) && source_text(keyword) == "let")
                error.suggest("or, to assign it exactly once later, declare it with 'last'", keyword, "last",
                              Applicability::MaybeIncorrect);
            throw error;
        }

        std::optional<IrType> declared;
        std::optional<Span> retired_site;
        if (declaration.type) {
            const auto sites = retired_character_sites_.size();
            declared = type(*declaration.type, context);
            retired_site = retired_character_since(sites);
            if (retired_site && declaration.initializer->kind == ExprKind::Nil)
                decline_retired_character(*retired_site, nil_character_reason);
            if (declared->kind == TypeKind::Void) {
                throw Diagnostic(declaration.type->span, "a binding cannot have type void").with_code("E0416");
            }
            reject_stored_record_borrow(*declared, declaration.type->span, "a binding");
        }
        if (declared)
            expected_origin_ = ExpectedOrigin{declaration.type->span, "expected because of this type",
                                              &*declaration.type, true};
        auto initializer = value(*declaration.initializer, context, declared ? &*declared : nullptr);
        if (declared && is_primitive_reference(*declared)) refuse_element_binding(initializer);
        auto id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
        if (retired_site) retired_character_bindings_.insert_or_assign(id, *retired_site);
        record_names(id, declaration);
        symbol(id).constant = declaration.constant;
        if (declaration.last) set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(false));
        symbol(id).type = declared.value_or(initializer.type);
        if (progress::listener && !declared)
            progress::report(progress::Stage::NeuraIR, "Infer variable",
                             declaration.name + ": " + describe(symbol(id).type), &declaration.span);
        context.scopes.back().emplace(declaration.name, id);
        attach_tags(program_, id, TagTarget::Local, declaration.tags, declaration.name_span.value_or(declaration.span));

        auto result = node(IrOp::Initialize, stmt.span);
        result.symbol = id;
        result.operands.push_back(std::move(initializer));
        return result;
    }
    case StmtKind::Expression: {
        const auto& syntax = stmt.expressions.front();
        if (syntax.kind == ExprKind::Call && syntax.operands.size() == 1 && syntax.type_arguments.empty() &&
            syntax.operands.front().kind == ExprKind::Name &&
            (syntax.operands.front().text == "pointer_bounds_failure" ||
             syntax.operands.front().text == "pointer_stale_view") &&
            trusted_pointer_declaration(program_, lexical_owner(context))) {
            auto result = node(IrOp::Fail, syntax.span);
            result.text = syntax.operands.front().text == "pointer_stale_view" ? "stale-list-view" : "view-bounds";
            return result;
        }
        if (syntax.kind == ExprKind::Call && syntax.operands.front().kind == ExprKind::Name &&
            syntax.operands.front().text == "trap_with_message" &&
            find("trap_with_message", context, syntax.span) == no_symbol) {
            if (!syntax.type_arguments.empty() || syntax.operands.size() != 2)
                throw Diagnostic(syntax.span, "trap_with_message requires one string argument and no type arguments")
                    .with_code("E0407");
            auto result = node(IrOp::TrapMessage, syntax.span);
            result.operands.push_back(value(syntax.operands[1], context, &string_type));
            return result;
        }
        if (syntax.kind == ExprKind::Spawn) return spawn(syntax, context, false);
        auto result = node(IrOp::Discard, stmt.span);
        // Expression statements can call functions that return void.
        auto operand = expression(stmt.expressions.front(), context);
        if (operand.op == IrOp::Reference &&
            (operand.symbol == no_symbol || symbol(operand.symbol).kind != SymbolKind::Variant)) {
            throw Diagnostic(operand.span, "expected an executable expression").with_code("E0422");
        }
        if (operand.op == IrOp::Reference && has_enum_payload(program_, operand.type.symbol)) {
            if (!symbol(operand.symbol).payload_types.empty())
                throw Diagnostic(operand.span, "enum variant requires a payload").with_code("E0427");
            operand.op = IrOp::EnumConstruct;
        }
        check_discarded_result(program_, operand, stmt.span, lexical_owner(context));
        result.operands.push_back(std::move(operand));
        return result;
    }
    case StmtKind::Assignment: {
        progress::report(progress::Stage::NeuraIR, "Check assignment", stmt.expressions.front().text, &stmt.span);
        if (reference_field_bindings_.contains(&stmt)) {
            auto destination = expression_node(stmt.expressions[0], context, nullptr, false, ValueUse::Ordinary);
            auto result = node(IrOp::Store, stmt.span);
            auto source = value(stmt.expressions[1], context, &destination.type);
            result.operands = {std::move(destination), std::move(source)};
            return result;
        }
        if (stmt.assignment_operator == "..=") return concatenation_assignment(stmt, context);
        if (stmt.assignment_operator != "=") {
            auto result = node(IrOp::Block, stmt.span);
            auto destination = capture_place(stmt.expressions[0], result.body, context);
            const auto op = stmt.assignment_operator.substr(0, stmt.assignment_operator.size() - 1);
            auto right = value(stmt.expressions[1], context, is_shift(op) ? nullptr : &destination.type);
            auto source = arithmetic(op, stmt.span, read_place(destination, context), std::move(right));
            // `place += text` appends: the old value, then the right
            // operands, then one join.
            if (source.type.kind == TypeKind::String)
                source = concatenate_text(std::move(source.operands), stmt.span);
            store_captured(std::move(destination), std::move(source), stmt.span, result.body, context);
            return result;
        }
        const auto& written = stmt.expressions[0];
        const auto assigning = std::exchange(assigning_code_point_,
                                             written.kind == ExprKind::Member && written.text == "code_point");
        auto destination = place_expression(written, context);
        assigning_code_point_ = assigning;
        if (destination.type.kind == TypeKind::Char && stmt.expressions[1].kind == ExprKind::Nil)
            decline_retired_binding(destination, nil_character_reason);
        if (record_component_place(destination) && !header_component_store(destination, context))
            return assign_record_component(std::move(destination), stmt, context);
        if (!selected_assignment(stmt.expressions[0], destination, context)) place(destination, &context);
        if ((destination.op == IrOp::Load || destination.op == IrOp::Field) && destination.symbol != no_symbol)
            expected_origin_ = ExpectedOrigin{name_span(destination.symbol),
                                              "'" + symbol(destination.symbol).name + "' is declared here with type " +
                                                  describe(destination.type)};
        auto source = value(stmt.expressions[1], context, &destination.type);
        require_scope_local(destination, source.type, source.span, context);
        return store_place(std::move(destination), std::move(source), stmt.span);
    }
    case StmtKind::Block: {
        if (stmt.startup && !context.startup_block)
            throw Diagnostic(stmt.keyword, "a startup block is written at file or module level").with_code("E0218");
        auto result = node(IrOp::Block, stmt.span);
        result.body = body(stmt.body, context);
        return result;
    }
    case StmtKind::If:
        return lower_if(stmt, context);
    case StmtKind::Match:
        return lower_match(stmt, context, false);
    case StmtKind::Destructure:
        throw Diagnostic(stmt.span, "destructuring requires a statement list").with_code("E0899");
    case StmtKind::MultipleAssignment:
        return multiple_assignment(stmt, context);
    case StmtKind::Defer:
        require_function_block(stmt.keyword, "defer", context);
        throw Diagnostic(stmt.span, "'defer' requires a statement list").with_code("E0899");
    case StmtKind::Using:
        return lower_using(stmt, context);
    case StmtKind::Yield:
        return lower_yield(stmt, context);
    case StmtKind::While: {
        auto result = node(IrOp::Loop, stmt.span);
        result.operands.push_back(condition_value(stmt.expressions.front(), context));
        ++context.loops;
        result.body = body(stmt.body, context);
        --context.loops;
        return result;
    }
    case StmtKind::Do:
        return do_loop(stmt, context);
    case StmtKind::For:
        return for_loop(stmt, context);
    case StmtKind::ForEach:
        return for_each(stmt, context);
    case StmtKind::Return: {
        if (context.function == no_symbol && context.startup_block) throw return_in_startup_block(stmt);
        if (context.function == no_symbol) {
            throw Diagnostic(stmt.span, "return is only allowed inside a function").with_code("E0431");
        }
        progress::report(progress::Stage::NeuraIR, "Check return from", symbol(context.function).name, &stmt.span);
        if (generator_bodies_.contains(context.function)) return generator_return(stmt);
        const auto expected = visible_type(symbol(context.function).type, lexical_owner(context));
        const auto result_span = result_spans_.find(context.function);
        auto result = node(IrOp::Return, stmt.span);
        if (stmt.expressions.empty()) {
            if (expected.kind != TypeKind::Void) {
                auto error = Diagnostic(stmt.span, "return requires a value of type " + describe(expected))
                    .with_code("E0406").label("return without a value");
                if (result_span != result_spans_.end())
                    error.label(result_span->second, "the function returns " + describe(expected));
                // A guarded return (`keyword` is its `unless`) gives its
                // value after the guard's ')'.
                if (stmt.keyword.length != 0)
                    error.help("a guarded return writes its value after the guard: 'return unless (g) v;'");
                throw error;
            }
        } else {
            if (expected.kind == TypeKind::Void) {
                auto error = Diagnostic(stmt.span, "a void function cannot return a value").with_code("E0406")
                    .label("returns a value");
                if (name_spans_.contains(context.function))
                    error.label(name_span(context.function), "this function declares no result type");
                error.help("declare the result type with '-> T' after the parameters, or return without a value");
                throw error;
            }
            if (result_span != result_spans_.end()) {
                const auto* function = entries_[context.function].declaration;
                expected_origin_ = ExpectedOrigin{result_span->second, "expected because of this result type",
                                                  function && function->type ? &*function->type : nullptr};
                if (stmt.expressions.front().kind == ExprKind::Conditional) returned_origin_ = expected_origin_;
            }
            if (type_functions_.contains(context.function)) {
                check_type_result(stmt.expressions.front(), context);
                auto returning = context;
                returning.type_value = true;
                result.operands.push_back(value(stmt.expressions.front(), returning, &expected));
            } else {
                result.operands.push_back(value(stmt.expressions.front(), context, &expected));
            }
            // A returned conditional is reported at the whole statement.
            const bool conditional = stmt.expressions.front().kind == ExprKind::Conditional;
            if (scope_bound(result.operands.back().type))
                throw Diagnostic(conditional ? stmt.span : result.operands.back().span,
                                 "a value of type " + describe(result.operands.back().type) +
                                 " cannot leave its scope: it cannot be returned from a function").with_code("E0605");
        }
        return result;
    }
    case StmtKind::Scope:
        return task_scope(stmt, context);
    case StmtKind::Select:
        return select_statement(stmt, context);
    case StmtKind::Break:
    case StmtKind::Continue:
        if (context.unroll_depth == context.loops)
            throw Diagnostic(stmt.span, "break and continue cannot target a comptime for").with_code("E1501");
        if (context.loops == 0) {
            throw Diagnostic(stmt.span, "loop control is only allowed inside a loop").with_code("E0431");
        }
        return node(stmt.kind == StmtKind::Break ? IrOp::Break : IrOp::Continue, stmt.span);
    case StmtKind::Destroy: {
        auto object = value(stmt.expressions.front(), context);
        if (object.type.kind != TypeKind::Object) {
            throw Diagnostic(object.span, "destroy requires an object").with_code("E0514");
        }
        reject_record_destroy(object);
        if (pointer_class(program_, object.type.symbol) != PointerKind::None)
            throw Diagnostic(object.span, "a managed pointer cannot be destroyed explicitly").with_code("E0514");
        if (entries_[object.type.symbol].singleton_instance != no_symbol)
            throw Diagnostic(object.span, "a singleton cannot be destroyed").with_code("E0511");
        auto result = node(IrOp::Destroy, stmt.span);
        result.symbol = object.type.symbol;
        result.operands.push_back(std::move(object));
        return result;
    }
    }
    throw std::logic_error("invalid statement kind");
}

bool has_loop_transfer(const std::vector<IrNode>& region) {
    return std::ranges::any_of(region, [](const IrNode& item) {
        return item.op == IrOp::Break || item.op == IrOp::Continue ||
            ((item.op == IrOp::Block || item.op == IrOp::Branch || item.op == IrOp::TaskScope) &&
             (has_loop_transfer(item.body) || has_loop_transfer(item.alternative)));
    });
}

IrNode Lowering::do_loop(const Statement& stmt, Context& context) {
    std::optional<IrNode> condition;
    if (!stmt.expressions.empty())
        condition = condition_value(stmt.expressions.front(), context);
    ++context.loops;
    auto instructions = body(stmt.body, context);
    --context.loops;
    auto always = node(IrOp::Boolean, stmt.span, bool_type);
    always.text = "true";
    auto loop = node(IrOp::Loop, stmt.span);
    if (!condition || (condition->op == IrOp::Boolean && condition->text == "true") ||
        (always_returns(instructions) && !has_loop_transfer(instructions))) {
        // The last case cannot reach the test, but it was still type-checked.
        loop.operands.push_back(std::move(always));
        loop.body = std::move(instructions);
        return loop;
    }

    // The first visit to the head bypasses the condition. Normal fallthrough
    // and continue re-enter the head after the body has cleared the flag.
    auto result = node(IrOp::Block, stmt.span);
    auto first = save_temporary(std::move(always), result.body, context, "$do_first", false);
    auto test = node(IrOp::ShortCircuit, condition->span, bool_type);
    test.text = "||";
    test.operands.push_back(first);
    test.body.push_back(std::move(*condition));
    loop.operands.push_back(std::move(test));
    auto no = node(IrOp::Boolean, stmt.span, bool_type);
    no.text = "false";
    auto clear = node(IrOp::Store, stmt.span);
    clear.operands.push_back(std::move(first));
    clear.operands.push_back(std::move(no));
    loop.body.push_back(std::move(clear));
    for (auto& instruction : instructions)
        loop.body.push_back(std::move(instruction));
    result.body.push_back(std::move(loop));
    return result;
}

IrNode Lowering::for_loop(const Statement& stmt, Context& context) {
    // for (init; condition; step) body lowers to a block that holds the
    // initializer and a loop whose latch is the step. The initializer's
    // binding is scoped to the loop; `continue` runs the step and then tests
    // the condition (CoreLanguage.md, Loops).
    context.scopes.emplace_back();
    auto result = node(IrOp::Block, stmt.span);
    for (const auto& init : stmt.initializer) {
        if (init.kind != StmtKind::Binding && init.kind != StmtKind::Assignment &&
            init.kind != StmtKind::MultipleAssignment && init.kind != StmtKind::Expression &&
            !(init.kind == StmtKind::Destructure && init.listed_names))
            throw Diagnostic(init.span, "a for loop initializer must be a binding, an assignment, or an expression")
                .with_code("E0432");
        if (init.kind == StmtKind::Destructure) destructure(result.body, init, context);
        else result.body.push_back(statement(init, context));
    }
    auto loop = node(IrOp::Loop, stmt.span);
    if (stmt.expressions.empty()) {
        auto always = node(IrOp::Boolean, stmt.span, bool_type);
        always.text = "true";
        loop.operands.push_back(std::move(always));
    } else {
        loop.operands.push_back(condition_value(stmt.expressions.front(), context));
    }
    ++context.loops;
    loop.body = body(stmt.body, context);
    --context.loops;
    for (const auto& step : stmt.step) {
        if (step.kind != StmtKind::Assignment && step.kind != StmtKind::MultipleAssignment &&
            step.kind != StmtKind::Expression)
            throw Diagnostic(step.span, "a for loop step must be an assignment or an expression").with_code("E0432");
        loop.alternative.push_back(statement(step, context));
    }
    context.scopes.pop_back();
    result.body.push_back(std::move(loop));
    return result;
}

IrNode Lowering::for_each(const Statement& stmt, Context& context) {
    // The collection is evaluated once. A list's structural version is
    // captured and checked before every advance, including the one that ends
    // the loop, so an append or removal through any alias fails at the loop
    // (CoreLanguage.md, Loops). `continue` re-enters the loop head, which
    // checks and advances; `break` and `return` leave without advancing.
    const auto& declaration = *stmt.declaration;
    const auto& source = stmt.expressions.front();
    auto result = node(IrOp::Block, stmt.span);
    // A range literal source is counted, not built (for_each_range); only a
    // string chain comes back as a value.
    const bool counted = source.kind == ExprKind::Range;
    auto items = [&] {
        try {
            return counted ? range(source, context, nullptr, &stmt) : value(source, context);
        } catch (Diagnostic& error) {
            if (optional_chain_ && error.code() == "E0592") optional_chain_operand(source, error);
            throw;
        }
    }();
    if (counted && items.type.kind != TypeKind::String) return items;
    if (!collection(items.type))
        return for_each_iterable(stmt, context, std::move(items));
    const auto element = items.type.arguments.front();
    const bool list = items.type.kind == TypeKind::List;
    auto hidden = [&](std::string name, IrType hidden_type, IrNode initializer, bool constant) {
        auto id = add(SymbolKind::Local, std::move(name), stmt.span, context.owner);
        symbol(id).type = std::move(hidden_type);
        symbol(id).constant = constant;
        auto init = node(IrOp::Initialize, stmt.span);
        init.symbol = id;
        init.operands.push_back(std::move(initializer));
        result.body.push_back(std::move(init));
        return id;
    };
    auto load = [&](SymbolId id) {
        auto loaded = node(IrOp::Load, stmt.span, symbol(id).type);
        loaded.symbol = id;
        return loaded;
    };
    auto version_of = [&](SymbolId id) {
        auto version = node(IrOp::CollectionVersion, stmt.span, uint64_type);
        version.operands.push_back(load(id));
        return version;
    };
    auto binary_node = [&](std::string op, IrType type, IrNode left, IrNode right) {
        auto combined = node(IrOp::Binary, stmt.span, std::move(type));
        combined.text = std::move(op);
        combined.operands.push_back(std::move(left));
        combined.operands.push_back(std::move(right));
        return combined;
    };
    auto integer = [&](std::string text) {
        auto literal = node(IrOp::Integer, stmt.span, int32_type);
        literal.text = std::move(text);
        return literal;
    };

    const auto items_type = items.type;
    const auto items_id = hidden("$items", items_type, std::move(items), true);
    const auto version_id = list ? hidden("$version", uint64_type, version_of(items_id), true) : no_symbol;
    const auto index_id = hidden("$index", int32_type, integer("0"), false);

    auto loop = node(IrOp::Loop, stmt.span);
    auto always = node(IrOp::Boolean, stmt.span, bool_type);
    always.text = "true";
    loop.operands.push_back(std::move(always));
    if (list) {
        auto check = node(IrOp::Branch, stmt.span);
        check.operands.push_back(binary_node("!=", bool_type, version_of(items_id), load(version_id)));
        auto failure = node(IrOp::Fail, stmt.span);
        failure.text = "iteration";
        check.body.push_back(std::move(failure));
        loop.body.push_back(std::move(check));
    }
    {
        auto length = node(IrOp::Length, stmt.span, int32_type);
        length.operands.push_back(load(items_id));
        auto done = node(IrOp::Branch, stmt.span);
        done.operands.push_back(binary_node(">=", bool_type, load(index_id), std::move(length)));
        done.body.push_back(node(IrOp::Break, stmt.span));
        loop.body.push_back(std::move(done));
    }

    context.scopes.emplace_back();
    IrType declared = element;
    if (declaration.type) {
        declared = type(*declaration.type, context);
        require_type(element, declared, declaration.type->span);
    }
    auto access = node(IrOp::Index, stmt.span, element);
    access.operands.push_back(load(items_id));
    access.operands.push_back(load(index_id));
    auto element_id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
    symbol(element_id).type = declared;
    symbol(element_id).constant = declaration.constant;
    context.scopes.back().emplace(declaration.name, element_id);
    auto bind = node(IrOp::Initialize, stmt.span);
    bind.symbol = element_id;
    bind.operands.push_back(std::move(access));
    loop.body.push_back(std::move(bind));
    auto advance = node(IrOp::Store, stmt.span);
    advance.operands.push_back(load(index_id));
    advance.operands.push_back(binary_node("+", int32_type, load(index_id), integer("1")));
    loop.body.push_back(std::move(advance));
    ++context.loops;
    for (const auto& item : stmt.body) {
        append_statement(loop.body, item, context);
    }
    --context.loops;
    context.scopes.pop_back();
    result.body.push_back(std::move(loop));
    return result;
}

// `for (let i in a .. b : s)` and `..=`, built by `range`: `prelude`
// evaluates the bounds and the step once and checks the length as range
// construction does, with the same failures (a zero step, an over-long
// range). Each iteration tests `condition`, runs `before`, binds `element`,
// runs `after`, and runs the body. `before` and `after` move the range's
// current value to the next element only while one remains, so it never
// passes the last element and cannot overflow. Nothing is allocated.
IrNode Lowering::for_each_range(const Statement& stmt, Context& context, std::vector<IrNode> prelude, IrNode condition,
                                std::vector<IrNode> before, IrNode element, std::vector<IrNode> after) {
    const auto& declaration = *stmt.declaration;
    const auto element_type = element.type;
    auto result = node(IrOp::Block, stmt.span);
    result.body = std::move(prelude);
    auto loop = node(IrOp::Loop, stmt.span);
    loop.operands.push_back(std::move(condition));
    context.scopes.emplace_back();
    IrType declared = element_type;
    if (declaration.type) {
        declared = type(*declaration.type, context);
        require_type(element_type, declared, declaration.type->span);
    }
    auto element_id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
    symbol(element_id).type = declared;
    symbol(element_id).constant = declaration.constant;
    context.scopes.back().emplace(declaration.name, element_id);
    for (auto& step : before) loop.body.push_back(std::move(step));
    auto bind = node(IrOp::Initialize, stmt.span);
    bind.symbol = element_id;
    bind.operands.push_back(std::move(element));
    loop.body.push_back(std::move(bind));
    for (auto& step : after) loop.body.push_back(std::move(step));
    ++context.loops;
    for (const auto& item : stmt.body) {
        append_statement(loop.body, item, context);
    }
    --context.loops;
    context.scopes.pop_back();
    result.body.push_back(std::move(loop));
    return result;
}

IrNode Lowering::for_each_iterable(const Statement& stmt, Context& context, IrNode items) {
    const auto views = nominal_views(program_, items.type);
    const auto iterable = std::ranges::find_if(views, [&](const IrType& view) {
        return view.kind == TypeKind::Object && symbol(view.symbol).kind == SymbolKind::Interface &&
               symbol(view.symbol).name == "Iterable" && view.arguments.size() == 1;
    });
    if (iterable == views.end()) {
        throw Diagnostic(items.span, "for-each requires an array or list or Iterable<T>, got " +
                                     describe(items.type)).with_code("E0430");
    }
    const auto invoke = [&](const IrType& view, std::string_view name, IrNode receiver) {
        const auto method = value_member(view, name, true);
        if (method == no_symbol) {
            throw Diagnostic(stmt.span, describe(view) + " must provide '" + std::string(name) + "()'")
                .with_code("E0430");
        }
        resolve(method);
        const auto& declaration = symbol(method);
        if (declaration.kind != SymbolKind::Function || !declaration.generics.empty() ||
            !declaration.parameters.empty()) {
            throw Diagnostic(stmt.span, std::string(name) + "() must take no arguments").with_code("E0430");
        }
        auto call = node(IrOp::VirtualCall, stmt.span, substitute(declaration.type,
                         receiver_arguments(view, declaration.owner)));
        call.symbol = method;
        call.operands.push_back(std::move(receiver));
        return call;
    };

    auto iterator = invoke(*iterable, "iterator", std::move(items));
    const auto iterator_type = iterator.type;
    const auto iterator_id = add(SymbolKind::Local, "$iterator", stmt.span, context.owner);
    symbol(iterator_id).type = iterator_type;
    symbol(iterator_id).constant = true;
    auto result = node(IrOp::Block, stmt.span);
    auto initialize = node(IrOp::Initialize, stmt.span);
    initialize.symbol = iterator_id;
    initialize.operands.push_back(std::move(iterator));
    result.body.push_back(std::move(initialize));
    auto load = node(IrOp::Load, stmt.span, iterator_type);
    load.symbol = iterator_id;
    auto condition = invoke(iterator_type, "has_next", load);
    require_type(condition.type, bool_type, stmt.span);
    auto next = invoke(iterator_type, "next", std::move(load));
    const auto element = iterable->arguments.front();
    require_type(next.type, element, stmt.span);

    const auto& declaration = *stmt.declaration;
    auto declared = declaration.type ? type(*declaration.type, context) : element;
    require_type(element, declared, declaration.type ? declaration.type->span : declaration.span);
    const auto element_id = add(SymbolKind::Local, declaration.name, declaration.span, context.owner);
    symbol(element_id).type = declared;
    symbol(element_id).constant = declaration.constant;
    auto bind = node(IrOp::Initialize, stmt.span);
    bind.symbol = element_id;
    bind.operands.push_back(std::move(next));
    auto loop = node(IrOp::Loop, stmt.span);
    loop.operands.push_back(std::move(condition));
    loop.body.push_back(std::move(bind));
    context.scopes.emplace_back();
    context.scopes.back().emplace(declaration.name, element_id);
    ++context.loops;
    for (const auto& statement : stmt.body) {
        append_statement(loop.body, statement, context);
    }
    --context.loops;
    context.scopes.pop_back();
    result.body.push_back(std::move(loop));
    return result;
}

IrNode Lowering::lower_if(const Statement& stmt, Context& context, std::vector<IrNode>* hoisted, Names* after) {
    const Nest nest(*this, stmt.span);
    const auto branch = [&] {
        if (!stmt.bindings.empty()) return narrowing_if(stmt, context, hoisted, after);
        auto result = node(IrOp::Branch, stmt.span);
        result.operands.push_back(condition_value(stmt.expressions.front(), context));
        result.body = body(stmt.body, context);
        result.alternative = body(stmt.alternative, context);
        return result;
    };
    if (stmt.initializer.empty()) return branch();

    auto result = node(IrOp::Block, stmt.span);
    context.scopes.emplace_back();
    append_statement(result.body, stmt.initializer.front(), context);
    result.body.push_back(branch());
    context.scopes.pop_back();
    return result;
}

void Lowering::append_statement(std::vector<IrNode>& instructions, const Statement& stmt, Context& context) {
    if (stmt.kind == StmtKind::If && stmt.negated_narrowing) {
        // `if (x is not y: T) A` where A cannot complete binds `y` for the
        // rest of the block (docs/design/Expressions030.md, Narrowing).
        Names after;
        auto lowered = lower_if(stmt, context, &instructions, &after);
        auto& names = context.scopes.back();
        for (const auto& [name, id] : after) {
            if (names.contains(name))
                throw duplicate_local(name_span(id), "duplicate local binding '" + name + "'", names.find(name)->second);
        }
        names.insert(after.begin(), after.end());
        instructions.push_back(std::move(lowered));
        return;
    }
    if (stmt.kind == StmtKind::Destructure) {
        destructure(instructions, stmt, context);
    } else if (stmt.kind == StmtKind::Defer) {
        lower_defer(instructions, stmt, context);
    } else {
        instructions.push_back(statement(stmt, context));
    }
}

void Lowering::destructure(std::vector<IrNode>& instructions, const Statement& stmt, Context& context,
                           const std::vector<SymbolId>* globals) {
    if (stmt.listed_names && (stmt.expressions.size() != 1 || stmt.binding_type))
        return listed_declaration(instructions, stmt, context, globals);
    // A multiple declaration with a single tuple, `let a, b: int = pair;`:
    // each name has the type written for it, which the element must be
    // assignable to, or the element's type.
    std::vector<std::optional<IrType>> declared;
    if (stmt.listed_names) declared = listed_types(stmt, context);
    auto source = destructure_source(stmt, context, declared);
    const auto tuple_type = source.type;
    if (stmt.listed_names && (tuple_type.kind != TypeKind::Tuple || tuple_type.arguments.size() != stmt.bindings.size())) {
        const auto names = stmt.bindings.size();
        throw Diagnostic(stmt.expressions.front().span, "a multiple declaration of " + plural(names, "name") +
                                                            " requires " + std::to_string(names) +
                                                            " values or a tuple of " + std::to_string(names) +
                                                            " elements")
            .with_code("E0426")
            .label("this is " + describe(tuple_type));
    }
    if (tuple_type.kind != TypeKind::Tuple || tuple_type.arguments.size() != stmt.bindings.size())
        throw Diagnostic(stmt.span, "destructuring requires a tuple with one element per binding").with_code("E0426");
    for (std::size_t index = 0; index < declared.size(); ++index) {
        if (!declared[index]) continue;
        const auto* written = stmt.binding_type ? &stmt.binding_type->arguments[index]
                              : stmt.binding_types[index] ? &*stmt.binding_types[index] : nullptr;
        const ExpectedOrigin origin{written ? written->span : Span{}, "expected because of this type", nullptr};
        require_type(tuple_type.arguments[index], *declared[index], stmt.expressions.front().span, &origin);
    }
    const auto temporary = add(SymbolKind::Local, "$tuple", stmt.span, context.owner);
    symbol(temporary).type = tuple_type;
    symbol(temporary).constant = true;
    auto save = node(IrOp::Initialize, stmt.span);
    save.symbol = temporary;
    save.operands.push_back(std::move(source));
    instructions.push_back(std::move(save));
    for (std::size_t index = 0; index < stmt.bindings.size(); ++index) {
        const auto& binding = stmt.bindings[index];
        if (binding.text == "_") continue;
        const auto id = declared_name(stmt, index, context, globals);
        symbol(id).type = index < declared.size() && declared[index] ? *declared[index] : tuple_type.arguments[index];
        if (stmt.last_bindings && !globals) set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(false));
        auto load = node(IrOp::Load, binding.span, tuple_type);
        load.symbol = temporary;
        auto element = node(IrOp::Project, binding.span, tuple_type.arguments[index]);
        element.text = std::to_string(index);
        element.operands.push_back(std::move(load));
        auto init = node(IrOp::Initialize, binding.span);
        init.symbol = id;
        init.operands.push_back(std::move(element));
        instructions.push_back(std::move(init));
    }
}

void Lowering::resolve_destructure(const Statement& stmt, SymbolId file) {
    auto& group = destructures_.at(&stmt);
    if (group.resolution == Resolution::Resolved) return;
    if (group.resolution == Resolution::Resolving)
        throw Diagnostic(stmt.span, "cyclic destructuring declaration").with_code("E0309");
    group.resolution = Resolution::Resolving;
    for (const auto id : group.bindings) {
        if (id != no_symbol) entries_[id].resolution = Resolution::Resolving;
    }
    auto* const sink = DiagnosticSink::current();
    const auto reported_from = sink ? sink->size() : 0;
    auto scope = context(file);
    if (const auto first = std::ranges::find_if(group.bindings, [](SymbolId id) { return id != no_symbol; });
        first != group.bindings.end()) scope.initializer = *first;
    destructure(group.instructions, stmt, scope, &group.bindings);
    for (const auto id : group.bindings) {
        if (id != no_symbol) entries_[id].resolution = Resolution::Resolved;
    }
    group.resolution = Resolution::Resolved;
    if (sink) sink->pin(reported_from); // kept, as in resolve()
}

IrNode Lowering::lower_match(const Statement& stmt, Context& context, bool produces_value,
                             const IrType* expected, bool call_argument, ValueUse use) {
    // A `nil` arm without a guard on an optional is its None arm: the match
    // stays a plain dispatch on the tag, as `Optional.None =>` is, and costs
    // no more (Types.md, Optional types).
    const auto nil_arm = [](const MatchArm& arm) {
        return arm.pattern && arm.pattern->kind == PatternSyntax::Kind::Nil && !arm.guard;
    };
    if (std::ranges::any_of(stmt.arms, [&](const MatchArm& arm) { return arm.general && !nil_arm(arm); }))
        return general_match(stmt, context, produces_value, expected, call_argument, use);
    auto subject = value(stmt.expressions.front(), context);
    const auto enum_type = subject.type;
    // Arms in the form of 0.2 on a value that is not an enum, or that name
    // something other than its variants (a type), are general patterns.
    if (enum_type.kind != TypeKind::Enum ||
        std::ranges::any_of(stmt.arms, [&](const MatchArm& arm) {
            return arm.variant != "_" && !nil_arm(arm) &&
                   variant_of(arm.variant, arm.span, context, enum_type) == no_symbol &&
                   (optional_payload(enum_type) || named_type(arm.variant, arm.span, context));
        }) ||
        // A binding that names a type is E0499, which the general match
        // reports.
        std::ranges::any_of(stmt.arms, [&](const MatchArm& arm) {
            return std::ranges::any_of(arm.bindings, [&](const Token& name) {
                return name.text != "_" && named_type(name.text, name.span, context).has_value();
            });
        }))
        return general_match(stmt, context, produces_value, expected, call_argument, use, std::move(subject));
    // A `nil` arm beside another that matches absence (a second `nil`, or
    // None) keeps the general match, which reports the unreachable arm.
    // An arm matches absence when it is `nil` or resolves to Optional's
    // `None`, whatever spells it.
    const auto library_none = optional_payload(enum_type) ? library_variant(enum_type.symbol, "None", stmt.span)
                                                          : no_symbol;
    const auto absent_arms = std::ranges::count_if(stmt.arms, [&](const MatchArm& arm) {
        return nil_arm(arm) || (library_none != no_symbol && arm.variant != "_" &&
                                variant_of(arm.variant, arm.span, context, enum_type) == library_none);
    });
    if (enum_type.kind == TypeKind::Tuple ||
        (std::ranges::any_of(stmt.arms, nil_arm) &&
         (enum_type.kind != TypeKind::Enum || !optional_payload(enum_type) || absent_arms > 1)))
        return general_match(stmt, context, produces_value, expected, call_argument, use, std::move(subject));
    if (enum_type.kind != TypeKind::Enum)
        throw Diagnostic(subject.span, "match requires an enum value").with_code("E0411");
    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field)
        owner = symbol(owner).owner;
    const auto temporary = add(SymbolKind::Local, "$match", subject.span, owner);
    symbol(temporary).type = enum_type;
    symbol(temporary).constant = true;
    auto load_subject = [&](const Span& span) {
        auto load = node(IrOp::Load, span, enum_type);
        load.symbol = temporary;
        return load;
    };
    auto result = node(produces_value ? IrOp::ScopedValue : IrOp::Block, stmt.span);
    std::optional<IrType> match_type;
    if (expected && use == ValueUse::Ordinary) match_type = *expected;
    auto save = node(IrOp::Initialize, subject.span);
    save.symbol = temporary;
    save.operands.push_back(std::move(subject));
    result.body.push_back(std::move(save));

    std::set<SymbolId> seen;
    bool wildcard = false;
    std::vector<std::pair<SymbolId, IrNode>> arms;
    const auto replacements = enum_arguments(enum_type);
    for (const auto& arm : stmt.arms) {
        if (wildcard)
            throw Diagnostic(arm.span, "a wildcard match arm must be last").with_code("E0412");
        wildcard = arm.variant == "_";
        // A `_` after arms for every variant is unreachable (E0491), as in
        // the general match; a plain one is reported and dropped, and the
        // match stays one without a default arm.
        if (wildcard && seen.size() == enum_variants(enum_type.symbol).size()) {
            const auto head = [](const MatchArm& item) {
                if (item.pattern) return item.pattern->span;
                return Span{item.span.file, item.span.line, item.span.column, item.span.offset, item.variant.size()};
            };
            auto error = Diagnostic(head(arm), "unreachable match arm").with_code("E0491")
                .label("no value reaches this arm")
                .label(head(stmt.arms.front()), "the arms from here on cover every value it matches");
            error.help("remove the arm, or move it before the arms that cover it");
            if (!fallback_fix(error, arm)) throw error;
            report_retired_form(std::move(error));
            wildcard = false;
            break;
        }
        const auto variant = wildcard       ? no_symbol
                             : nil_arm(arm) ? library_variant(enum_type.symbol, "None", arm.span)
                                            : arm_variant(arm.variant, arm.span, context, enum_type);
        if (!wildcard && (symbol(variant).kind != SymbolKind::Variant || symbol(variant).owner != enum_type.symbol))
            throw Diagnostic(arm.span, "match arm must name a variant of " + describe(enum_type)).with_code("E0412");
        if (const auto separator = arm.variant.rfind('.'); !wildcard && separator != std::string::npos) {
            const auto qualifier = qualified(arm.variant.substr(0, separator), arm.span, context);
            if (symbol(qualifier).kind == SymbolKind::Alias && symbol(qualifier).type != enum_type)
                throw Diagnostic(arm.span, "match arm must use an overlay of " + describe(enum_type))
                    .with_code("E0412");
        }
        if (!wildcard && !seen.insert(variant).second)
            throw Diagnostic(arm.span, "duplicate match arm for '" + arm.variant + "'").with_code("E0412");
        if (arm.pattern && optional_payload(enum_type))
            check_arm_presence(*arm.pattern, enum_type, wildcard || variant == library_none,
                               !wildcard && variant != library_none, context);
        auto fields = wildcard ? std::vector<IrType>{} : symbol(variant).payload_types;
        for (auto& field : fields) field = substitute(std::move(field), replacements);
        const auto names = wildcard ? std::vector<std::string>{} : symbol(variant).payload_names;
        if (arm.bindings.size() != fields.size() || arm.named != !names.empty())
            throw Diagnostic(arm.span, "match pattern must bind each payload field, using _ to ignore a field")
                .with_code("E0412");

        auto region = node(produces_value ? IrOp::ScopedValue : IrOp::Block, arm.span);
        context.scopes.emplace_back();
        std::set<std::string> seen_fields;
        for (std::size_t i = 0; i < arm.bindings.size(); ++i) {
            auto field = i;
            if (arm.named) {
                const auto& name = arm.fields[i];
                const auto found = std::ranges::find(names, name);
                if (found == names.end() || !seen_fields.insert(name).second)
                    throw Diagnostic(arm.span, "unknown or repeated enum payload field '" + name + "'")
                        .with_code("E0427");
                field = static_cast<std::size_t>(found - names.begin());
            }
            const auto& binding = arm.bindings[i];
            if (binding.text == "_") continue;
            auto& names = context.scopes.back();
            if (names.contains(binding.text))
                throw duplicate_local(binding.span, "duplicate match binding '" + binding.text + "'",
                                      names.find(binding.text)->second);
            const auto local = add(SymbolKind::Local, binding.text, binding.span, owner);
            if (arm.pattern && i < arm.pattern->elements.size() && arm.pattern->elements[i].shorthand)
                shorthand_bindings_.insert(local);
            names.emplace(binding.text, local);
            symbol(local).type = fields[field];
            symbol(local).constant = true;
            auto project = node(IrOp::EnumProject, binding.span, fields[field]);
            project.symbol = variant;
            project.text = std::to_string(field);
            project.operands.push_back(load_subject(binding.span));
            auto init = node(IrOp::Initialize, binding.span);
            init.symbol = local;
            init.operands.push_back(std::move(project));
            region.body.push_back(std::move(init));
        }
        if (produces_value) {
            auto returned = value(*arm.value, context, match_type ? &*match_type : expected,
                                  call_argument && expected, match_type ? ValueUse::Ordinary : use);
            if (!match_type) match_type = returned.type;
            region.type = *match_type;
            region.body.push_back(std::move(returned));
        } else {
            for (const auto& child : arm.body) append_statement(region.body, child, context);
        }
        context.scopes.pop_back();
        arms.emplace_back(variant, std::move(region));
    }
    if (!wildcard) {
        std::vector<SymbolId> missing;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind == SymbolKind::Variant && item.owner == enum_type.symbol && !seen.contains(id))
                missing.push_back(id);
        }
        if (!missing.empty()) throw non_exhaustive(stmt, missing, produces_value);
    }
    if (arms.empty()) throw Diagnostic(stmt.span, "match requires at least one arm").with_code("E0411");
    if (match_type) result.type = *match_type;
    const auto tag_type = has_enum_payload(program_, enum_type.symbol)
        ? IrType{TypeKind::Integer, "uint32", no_symbol, {}} : enum_type;
    auto tag_slot = temporary;
    if (tag_type.kind == TypeKind::Integer && arms.size() > 1) {
        tag_slot = add(SymbolKind::Local, "$tag", stmt.span, owner);
        symbol(tag_slot).type = tag_type;
        symbol(tag_slot).constant = true;
        auto tag = node(IrOp::EnumTag, stmt.span, tag_type);
        tag.operands.push_back(load_subject(stmt.span));
        auto save_tag = node(IrOp::Initialize, stmt.span);
        save_tag.symbol = tag_slot;
        save_tag.operands.push_back(std::move(tag));
        result.body.push_back(std::move(save_tag));
    }
    const auto compare_tag = [&](SymbolId variant, const Span& span, const char* op) {
        auto comparison = node(IrOp::Binary, span, bool_type);
        comparison.text = op;
        auto left = node(IrOp::Load, span, tag_type);
        left.symbol = tag_slot;
        auto right = node(IrOp::Reference, span, enum_type);
        if (tag_type.kind == TypeKind::Integer) {
            right = node(IrOp::Integer, span, tag_type);
            right.text = std::to_string(variant_ordinal(variant));
        } else {
            right.symbol = variant;
        }
        comparison.operands.push_back(std::move(left));
        comparison.operands.push_back(std::move(right));
        return comparison;
    };
    auto remaining = std::move(arms.back().second);
    // The last arm of a match without `_` runs only for its own variant: a
    // value whose tag names no arm's variant, which only a forged artifact
    // can bring, traps by name before the arm reads a payload, as a general
    // match does.
    if (!wildcard && arms.size() > 1) {
        const auto& span = remaining.span;
        auto guard = node(IrOp::Branch, span);
        guard.operands.push_back(compare_tag(arms.back().first, span, "!="));
        auto trap = node(IrOp::TrapMessage, span);
        auto message = node(IrOp::String, span, string_type);
        message.text = std::string(unmatched_trap_reason);
        trap.operands.push_back(std::move(message));
        guard.body.push_back(std::move(trap));
        remaining.body.insert(remaining.body.begin(), std::move(guard));
    }
    arms.pop_back();
    for (auto it = arms.rbegin(); it != arms.rend(); ++it) {
        const auto& span = it->second.span;
        auto comparison = compare_tag(it->first, span, "==");
        auto branch = node(produces_value ? IrOp::SelectValue : IrOp::Branch, span, result.type);
        branch.operands.push_back(std::move(comparison));
        branch.body.push_back(std::move(it->second));
        branch.alternative.push_back(std::move(remaining));
        remaining = std::move(branch);
    }
    result.body.push_back(std::move(remaining));
    return result;
}

std::vector<IrNode> Lowering::body(const std::vector<Statement>& stmts, Context& context) {
    context.scopes.emplace_back();
    std::vector<IrNode> instructions;
    instructions.reserve(stmts.size());
    for (const auto& stmt : stmts) {
        chain_statements_.push_back({&stmt, stmts.front().span});
        struct Pop {
            std::vector<ChainStatement>& statements;
            ~Pop() { statements.pop_back(); }
        } pop{chain_statements_};
        if (context.abstract) abstract_statement(instructions, stmt, context);
        else append_statement(instructions, stmt, context);
    }
    context.scopes.pop_back();
    return instructions;
}

void Lowering::check_constructor(SymbolId id, const Declaration& decl) {
    auto owner = symbol(id).owner;
    if (symbol(owner).kind != SymbolKind::Class || (decl.name != "init" && decl.name != "deinit"))
        return;
    if (decl.kind != DeclKind::Function)
        throw Diagnostic(decl.span, "init and deinit are reserved lifecycle functions").with_code("E0509");
    if (entries_[owner].singleton_instance != no_symbol &&
        (decl.name == "deinit" || !decl.parameters.empty()))
        throw Diagnostic(decl.span, "a singleton can declare only a zero-argument init lifecycle function")
            .with_code("E0511");
    if (!decl.has_body || !decl.generics.empty() || symbol(id).type.kind != TypeKind::Void)
        throw Diagnostic(decl.span, "a lifecycle function needs a body, no type parameters, and void return")
            .with_code("E0509");
    if (decl.name == "deinit" && !decl.parameters.empty())
        throw Diagnostic(decl.span, "deinit takes no parameters").with_code("E0509");
    if (decl.name != "init" || symbol(owner).base == no_symbol || symbol(owner).base == root_class_) return;
    if (!decl.body.empty()) {
        const auto& first = decl.body.front();
        if (first.kind == StmtKind::Expression) {
            const auto& expr = first.expressions.front();
            if (expr.kind == ExprKind::Call && expr.operands.front().kind == ExprKind::Member) {
                const auto& member = expr.operands.front();
                const auto& receiver = member.operands.front();
                if (member.text == "init" && receiver.kind == ExprKind::Name && receiver.text == "super")
                    return;
            }
        }
    }
    throw Diagnostic(decl.span, "derived constructor must start with super.init").with_code("E0506");
}

SymbolId Lowering::require_implicit_constructor(SymbolId cls, const Span& span) {
    for (auto base = symbol(cls).base; base != no_symbol; base = symbol(base).base) {
        const auto inherited = own_member(base, "init");
        if (inherited == no_symbol) continue;
        resolve(inherited);
        const auto branches = entries_[inherited].overloads;
        const auto accepts_zero = [&](SymbolId candidate) {
            resolve(candidate);
            return symbol(candidate).parameters.empty();
        };
        if (!accepts_zero(inherited) && std::ranges::none_of(branches, accepts_zero))
            throw Diagnostic(span, "class '" + symbol(cls).name + "' needs a constructor to initialize its base")
                .with_code("E0506");
        return inherited;
    }
    return no_symbol;
}

// A class without a constructor has an implicit one, which calls its direct
// base's constructor: that is the class's use of it, made once, at the base
// in its header, whether or not the class is ever constructed. A base without
// a constructor of its own makes the same check for the constructor above it.
void Lowering::check_implicit_base_use(SymbolId id, const Declaration& decl) {
    const auto base = symbol(id).base;
    if (!decl.base || base == no_symbol || base == root_class_ || own_member(id, "init") != no_symbol) return;
    const auto inherited = own_member(base, "init");
    if (inherited == no_symbol) return;
    resolve(inherited);
    check_base_constructor(inherited, decl.base->span, id);
    check_tagged_use(program_, inherited, decl.base->span, id);
}

// A derived class uses its direct base's constructor as `new` does: one that
// is not exported is used only inside its own class.
void Lowering::check_base_constructor(SymbolId constructor, const Span& span, SymbolId scope) const {
    const auto base = symbol(constructor).owner;
    if (symbol(constructor).exported || inside(scope, base)) return;
    auto error = Diagnostic(span, "the constructor of base class '" + symbol(base).name + "' is not exported")
        .with_code("E0507")
        .label("a class outside '" + symbol(base).name + "' cannot run this constructor");
    error.label(name_span(constructor), "the constructor is declared here without 'export'");
    throw error;
}

void Lowering::lower_declaration(SymbolId id) {
    if (!lowered_.insert(id).second) return;
    if (client_stubs_.contains(id)) return;
    if (progress::listener) {
        const auto& item = symbol(id);
        const auto& name = entries_[id].declaration->name;
        const bool member = item.owner != no_symbol && symbol(item.owner).kind != SymbolKind::File;
        progress::report(progress::Stage::NeuraIR, "Lower", member ? symbol(item.owner).name + "." + name : name,
                         &item.span);
    }
    const Nest nest(*this, symbol(id).span);
    const LoweringScope scope;
    const TagScope tag_scope(id);
    resolve(id);
    const auto& declaration = *entries_[id].declaration;
    if (templates_.contains(id) && symbol(id).kind == SymbolKind::Alias) return;
    if (has_tag(symbol(id), TagId::Scoped) &&
        (!declaration.initializer || !declaration.initializer->stylesheet || !symbol(id).constant))
        throw Diagnostic(declaration.name_span.value_or(declaration.span), "invalid scoped stylesheet")
            .with_code("E1016").label("'.Scoped' requires a stylesheet constant initialized with 'css'");
    if (has_tag(symbol(id), TagId::Component)) {
        const auto& type = symbol(id).type;
        const auto file = type.symbol == no_symbol ? no_symbol : source_file(program_, type.symbol);
        if (file == no_symbol || symbol(file).library_path != "std/ui.nra" || symbol(type.symbol).name != "View" ||
            type.kind != TypeKind::Object || !declaration.has_body || !declaration.overloads.empty() ||
            !declaration.generics.empty() || symbol(id).variadic != VariadicKind::None)
            throw Diagnostic(declaration.name_span.value_or(declaration.span), "invalid component")
                .with_code("E1016").label("'.Component' needs one fixed signature returning ui.View and a body");
    }
    check_override(id, declaration);
    if (declaration.kind == DeclKind::Law) return;
    check_constructor(id, declaration);
    if (declaration.kind == DeclKind::Function) {
        if (templates_.contains(id)) {
            program_.bodies.push_back({id, {}});
            check_template(id, declaration);
            return;
        }
        check_overloads(id);
        if (!declaration.has_body) {
            lower_conditions(id, nullptr);
            return;
        }
        auto ctx = context(id);
        ctx.function = id;
        ctx.dependent = instances_.contains(id) || instances_.contains(symbol(id).owner);
        const auto owner = symbol(id).owner;
        if (symbol(owner).kind == SymbolKind::Class && declaration.name == "init") {
            const auto fields = reference_fields(*entries_[owner].declaration);
            if (!fields.empty()) {
                const auto base = symbol(owner).base;
                const ReferenceConstructorOptions options{
                    find("instance", ctx, declaration.span) == no_symbol,
                    find("trap_with_message", ctx, declaration.span) == no_symbol,
                    base != no_symbol && base != root_class_};
                const auto bindings = check_reference_constructor(declaration, fields, options);
                reference_field_bindings_.insert(bindings.begin(), bindings.end());
            }
        }
        if (declaration.type && symbol(id).type.kind != TypeKind::Void) result_spans_.emplace(id, declaration.type->span);
        const auto has_control = [](auto&& self, const std::vector<Statement>& statements) -> bool {
            for (const auto& stmt : statements) {
                if (stmt.comptime && stmt.kind != StmtKind::Expression) return true;
                if (self(self, stmt.body) || self(self, stmt.alternative)) return true;
                for (const auto& arm : stmt.arms) if (self(self, arm.body)) return true;
            }
            return false;
        };
        const bool selected_flow = has_control(has_control, declaration.body);
        if (selected_flow) {
            decisions_.try_emplace(id);
            merge_present_reads(proved_present_reads(declaration.parameters, declaration.body, presence_resolver(ctx)));
        } else {
            check_definite_assignment(declaration, id, ctx);
        }
        auto instructions = declaration.generator ? generator_factory(declaration, ctx, id)
            : declaration.initializer && declaration.initializer->html_factory
            ? html_body(id, *declaration.initializer, ctx) : body(declaration.body, ctx);
        if (selected_flow) {
            check_definite_assignment(declaration, id, ctx);
            decisions_.erase(id);
        }
        if (symbol(id).type.kind != TypeKind::Void && !always_returns(instructions))
            throw missing_return(declaration.span, id, declaration);
        lower_conditions(id, &instructions);
        program_.bodies.push_back({id, std::move(instructions)});
        const auto branches = entries_[id].overloads;
        for (const auto branch : branches) lower_declaration(branch);
    } else if (declaration.kind == DeclKind::Module || class_or_interface(symbol(id).kind)) {
        if (declaration.record) check_record(id);
        if (declaration.derive)
            for (const auto child : derived_members_.at(id)) lower_declaration(child);
        // A companion's conformance is checked when a bound needs it
        // (satisfies_by_conformance); any other module's is rejected here.
        if (declaration.kind == DeclKind::Module && !companion_primitive(id)) check_module_conformance(id);
        if (symbol(id).kind == SymbolKind::Class) {
            check_implicit_base_use(id, declaration);
            check_field_initializers(id, declaration);
            const auto fields = reference_fields(declaration);
            if (!fields.empty()) {
                auto ctx = context(id);
                check_reference_field_initializers(declaration, fields,
                    find("instance", ctx, declaration.span) == no_symbol);
                if (own_member(id, "init") == no_symbol) {
                    for (const auto& field : fields) {
                        if (!field.has_initializer) {
                            const auto member = own_member(id, field.name);
                            throw Diagnostic(symbol(member).span, "reference field '" + field.name +
                                                                  "' needs an initializer or constructor")
                                .with_code("E0513");
                        }
                    }
                }
            }
        }
        if (symbol(id).kind == SymbolKind::Class && own_member(id, "init") == no_symbol) {
            for (const auto& member : declaration.members) {
                const bool deferred =
                    member.kind == DeclKind::Binding && member.last && !member.initializer && !member.static_member;
                if (!deferred && !field_needs_value(id, member)) continue;
                throw Diagnostic(member.name_span.value_or(member.span), "class '" + symbol(id).name +
                                 "' has no 'init' to assign " + (deferred ? "'last' field '" : "field '") +
                                 member.name + "'")
                    .with_code("E0446").label("declared here without a value")
                    .help(deferred ? "give it its value here, or add an 'init' that assigns it exactly once"
                                   : "give it its value here, declare it with an optional type, or add an 'init' "
                                     "that assigns it");
            }
        }
        if (symbol(id).kind == SymbolKind::Interface) {
            for (const auto& member : declaration.members) {
                if (member.static_member || property_requirement_syntax(member)) continue;
                if (member.kind == DeclKind::Binding) reject_clauseless_property(member);
                if (member.kind != DeclKind::Function || !member.generics.empty() ||
                    member.name == "init" || member.name == "deinit") {
                    throw Diagnostic(member.span, "interfaces may declare only non-generic methods").with_code("E0504");
                }
            }
        }
        if (class_or_interface(symbol(id).kind)) {
            check_interfaces(id);
            check_property_requirements(id);
            check_static_requirements(id);
        }
        std::vector<IrNode> initializers;
        std::vector<IrNode> static_initializers;
        // The optional fields that start absent are stored first, so no
        // initializer or constructor ever reads one unwritten.
        std::vector<IrNode> absent_initializers;
        // The initializers stay with their fields until every member is
        // lowered: a member may construct the class at compile time
        // (prepare_construction).
        std::map<SymbolId, SymbolId> initialized;
        const auto take_initializers = [&](std::vector<IrNode>& region) {
            for (auto& instruction : region)
                if (instruction.op == IrOp::Initialize && instruction.operands.empty())
                    instruction.operands.push_back(
                        std::move(*entries_[initialized.at(instruction.symbol)].initializer));
        };
        bool header_lowered = false;
        for (const auto& member : declaration.members) {
            // A header's constructor is lowered where it is declared.
            if (!member.component && !header_lowered && header_constructors_.contains(id)) {
                lower_declaration(header_constructors_.at(id));
                header_lowered = true;
            }
            if (member.kind == DeclKind::LawProof ||
                (symbol(id).kind == SymbolKind::Class && accessor_override_syntax(member)))
                continue;
            if (member.name == "_") {
                if (member.initializer->kind != ExprKind::Import) {
                    auto ctx = context(id);
                    initializers.push_back(discard_binding(member, ctx));
                }
                continue;
            }
            auto child = own_member(id, member.name);
            lower_declaration(child);
            if (!member.accessors.empty()) lower_accessors(child);
            if (entries_[child].initializer) {
                auto instruction = node(IrOp::Initialize, member.span);
                const auto instance = entries_[child].singleton_instance;
                instruction.symbol = instance == no_symbol ? child : instance;
                initialized[instruction.symbol] = child;
                auto& region = member.static_member ? static_initializers
                               : entries_[child].starts_absent ? absent_initializers
                                                               : initializers;
                region.push_back(std::move(instruction));
            }
        }
        initializers.insert(initializers.begin(), std::make_move_iterator(absent_initializers.begin()),
                            std::make_move_iterator(absent_initializers.end()));
        for (const auto& block : declaration.startup_blocks) {
            auto ctx = context(id);
            initializers.push_back(startup_block(block, ctx));
        }
        if (header_constructors_.contains(id) && !header_lowered) lower_declaration(header_constructors_.at(id));
        if (declaration.kind == DeclKind::Module) check_module_contract(id);
        lower_record_members(id);
        lower_accessor_overrides(id);
        take_initializers(initializers);
        take_initializers(static_initializers);
        if (header_constructors_.contains(id)) lower_header_constructor(id, initializers);
        completed_classes_.insert(id);
        if (!initializers.empty()) program_.bodies.push_back({id, std::move(initializers)});
        if (!static_initializers.empty())
            program_.bodies.push_back({entries_[id].static_scope, std::move(static_initializers)});
        if (entries_[id].singleton_instance != no_symbol) {
            for (const auto& member : declaration.members) {
                if (member.kind == DeclKind::Function && !member.has_body)
                    throw Diagnostic(member.span, "a singleton cannot have an abstract method").with_code("E0511");
            }
            auto instance = node(IrOp::Allocate, declaration.span, symbol(id).type);
            instance.symbol = own_member(id, "init");
            entries_[id].initializer = std::move(instance);
        }
        const bool singleton = entries_[id].singleton_instance != no_symbol;
        if (singleton || pointer_class(program_, id) != PointerKind::None) {
            // An erased reference still reaches the actual class's cleanup,
            // which rejects destroy before the executor can free the handle.
            const auto cleanup = add(SymbolKind::Function, "deinit", declaration.span, id);
            symbol(cleanup).has_body = true;
            auto trap = node(IrOp::TrapMessage, declaration.span);
            auto message = node(IrOp::String, declaration.span, string_type);
            message.text = singleton ? "a singleton cannot be destroyed" :
                                       "a managed pointer cannot be destroyed explicitly";
            trap.operands.push_back(std::move(message));
            program_.bodies.push_back({cleanup, {std::move(trap)}});
        }
    }
}

void Lowering::seed(LinkedImports linked) {
    program_ = std::move(linked.program);
    linked_modules_ = std::move(linked.modules);
    artifact_origins_ = std::move(linked.artifact_origins);
    entries_.resize(program_.symbols.size());
    for (auto& item : program_.symbols) {
        if (has_tag(item, TagId::Opaque)) opaque_aliases_ = true;
        if (const auto* attr = find_attribute(item, AttributeId::PublicType)) item.type = attr->value.type;
        if (const auto* attr = find_attribute(item, AttributeId::PublicPayload)) {
            item.payload_types.clear();
            for (const auto& payload : attr->value.items) item.payload_types.push_back(payload.type);
        }
    }


    // A singleton's class and value share their source name. Older files
    // identify them by the value's constant self type and declaration span.
    std::set<SymbolId> singleton_values;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::Class && item.singleton_instance != no_symbol) {
            entries_[id].singleton_instance = item.singleton_instance;
            singleton_values.insert(item.singleton_instance);
        }
        if (item.kind != SymbolKind::Global || !item.constant || item.type.kind != TypeKind::Object ||
            item.type.symbol == no_symbol) continue;
        const auto& cls = symbol(item.type.symbol);
        if (cls.kind == SymbolKind::Class && cls.owner == item.owner && cls.name == item.name &&
            cls.span.file == item.span.file && cls.span.offset == item.span.offset) {
            entries_[item.type.symbol].singleton_instance = id;
            singleton_values.insert(id);
        }
    }
    std::vector<SymbolId> legacy_overloads;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::File) {
            linked_files_.emplace(item.name, id);
            if (!item.library_path.empty()) library_files_.emplace(item.library_path, id);
        }
        if (item.kind == SymbolKind::Class && item.owner == no_symbol && item.name == "$class")
            root_class_ = id;
        if (item.kind == SymbolKind::Class && is_primitive_reference(item.type))
            reference_layouts_.emplace(item.type.name.substr(1), id);
        if (item.owner == no_symbol || singleton_values.contains(id)) continue;
        if (item.kind == SymbolKind::Field && item.name == "$value" &&
            is_primitive_reference(symbol(item.owner).type)) {
            if (item.type.kind == TypeKind::Record) record_reference_layouts_.emplace_back(item.type, item.owner);
            entries_[item.owner].names.emplace(item.name, id);
            continue;
        }
        if (is_static_scope(item)) {
            entries_[item.owner].static_scope = id;
            continue;
        }
        if (item.overload_group != no_symbol) {
            entries_[item.overload_group].overloads.push_back(id);
            continue;
        }
        if (item.name.starts_with('$') || item.kind == SymbolKind::Local ||
            item.kind == SymbolKind::Parameter || item.kind == SymbolKind::TypeParameter) continue;
        auto owner = item.owner;
        if (is_static_scope(symbol(owner))) owner = symbol(owner).owner;
        if (item.kind == SymbolKind::Function && item.name.find('$') != std::string::npos) {
            legacy_overloads.push_back(id);
            continue;
        }
        const auto [member, added] = entries_[owner].names.emplace(item.name, id);
        if (!added && item.kind == SymbolKind::Function && item.name == "init" &&
            symbol(owner).kind == SymbolKind::Class)
            entries_[member->second].overloads.push_back(id);
    }
    for (const auto id : legacy_overloads) {
        const auto& item = symbol(id);
        auto owner = item.owner;
        if (is_static_scope(symbol(owner))) owner = symbol(owner).owner;
        const auto name = std::string_view(item.name).substr(0, item.name.find('$'));
        const auto group = own_member(owner, name);
        if (group != no_symbol && symbol(group).kind == SymbolKind::Function)
            entries_[group].overloads.push_back(id);
    }
    // An anonymous record's generic record from a linked module is the one
    // that the same field names written here denote.
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        if (record_class(id) && anonymous_record_name(symbol(id).name) && symbol(id).owner != no_symbol &&
            symbol(symbol(id).owner).kind == SymbolKind::File &&
            symbol(symbol(id).owner).name.starts_with(anonymous_record_file_prefix))
            anonymous_records_.emplace(symbol(id).name, id);
    }
}

IrProgram Lowering::run(const std::vector<ParsedFile>& files, LinkedImports linked, std::size_t proof_fuel,
                        const BuildInputs& build) {
    build_ = build;
    files_ = &files;
    const auto* warnings = DiagnosticSink::current();
    const auto warning_mark = warnings ? warnings->size() : 0;
    application_ = std::move(linked.application);
    sql_catalog_.project_root = application_.project_root;
    seed(std::move(linked));
    const auto linked_symbols = program_.symbols.size();
    const auto linked_bodies = program_.bodies.size();
    for (SymbolId id = 0; id < linked_symbols; ++id) load_comptime(id);
    for (SymbolId id = 0; id < linked_symbols; ++id) load_instance(id);
    for (const auto& file : files)
        for (const auto& stmt : file.statements)
            if (stmt.kind == StmtKind::Binding) check_closed_declarations(*stmt.declaration, nullptr);
    for (const auto& file : files) {
        Span span;
        span.file = file.file;
        progress::report(progress::Stage::NeuraIR, "Declare symbols in", file.file, nullptr, progress::Kind::File);
        source_files_.insert(file.file);
        auto file_id = add(SymbolKind::File, file.file, span);
        symbol(file_id).library_path = file.library_path;
        if (!file.library_path.empty()) library_files_.emplace(file.library_path, file_id);
        file_ids_.push_back(file_id);
        for (const auto& stmt : file.statements) {
            if (stmt.kind == StmtKind::Binding) {
                if (file.library_path.empty() && stmt.declaration->kind == DeclKind::Module &&
                    stmt.declaration->name == "Std")
                    throw Diagnostic(stmt.declaration->span, "the Std module namespace is reserved").with_code("E0311");
                declare(*stmt.declaration, file_id, SymbolKind::Global);
            }
            if (stmt.kind == StmtKind::Destructure) {
                auto& group = destructures_[&stmt];
                for (const auto& binding : stmt.bindings) {
                    if (binding.text == "_") {
                        group.bindings.push_back(no_symbol);
                        continue;
                    }
                    const auto id = add(SymbolKind::Global, binding.text, binding.span, file_id);
                    if (const auto [earlier, added] = entries_[file_id].names.emplace(binding.text, id); !added) {
                        throw Diagnostic(binding.span, "duplicate declaration of '" + binding.text + "'")
                            .with_code("E0302").label("'" + binding.text + "' is declared again here")
                            .label(name_span(earlier->second), "'" + binding.text + "' is first declared here");
                    }
                    entries_[id].resolution = Resolution::Pending;
                    entries_[id].destructure = &stmt;
                    group.bindings.push_back(id);
                }
            }
        }
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        for (const auto& stmt : files[i].statements) {
            if (stmt.kind == StmtKind::Binding) prepare_promotions(*stmt.declaration, file_ids_[i]);
        }
    }
    // The names `import { ... } from M;` lists, once every import is known
    // and before any use of one is lowered (E0711).
    const std::function<void(const Declaration&, SymbolId)> check_items = [&](const Declaration& decl, SymbolId owner) {
        if (!decl.import_items.empty()) check_import_items(decl, owner);
        if (decl.kind != DeclKind::Module || decl.members.empty()) return;
        if (const auto id = own_member(owner, decl.name); id != no_symbol && symbol(id).kind == SymbolKind::Module)
            for (const auto& member : decl.members) check_items(member, id);
    };
    for (std::size_t i = 0; i < files.size(); ++i)
        for (const auto& stmt : files[i].statements)
            if (stmt.kind == StmtKind::Binding) check_items(*stmt.declaration, file_ids_[i]);
    for (const auto id : derivations_) expand_derivation(id);
    prepare_routes();
    for (const auto id : generated_routes_) lower_declaration(id);
    prepare_endpoints();
    if (application_.target == ApplicationTarget::Contracts || application_.target == ApplicationTarget::Server ||
        application_.target == ApplicationTarget::Desktop)
        program_.contracts = endpoint_description(program_, endpoints_);
    if (!endpoints_.empty()) lower_endpoints();
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto id = file_ids_[i];
        auto ctx = context(id);
        std::vector<IrNode> instructions;
        for (const auto& stmt : files[i].statements) {
            if (stmt.kind == StmtKind::Binding) {
                if (stmt.declaration->name == "_") {
                    if (stmt.declaration->initializer->kind != ExprKind::Import)
                        instructions.push_back(discard_binding(*stmt.declaration, ctx));
                    continue;
                }
                auto target = own_member(id, stmt.declaration->name);
                lower_declaration(target);
                if (auto& initializer = entries_[target].initializer) {
                    auto instruction = node(IrOp::Initialize, stmt.span);
                    const auto instance = entries_[target].singleton_instance;
                    instruction.symbol = instance == no_symbol ? target : instance;
                    instruction.operands.push_back(std::move(*initializer));
                    instructions.push_back(std::move(instruction));
                }
            } else if (stmt.kind == StmtKind::Destructure) {
                resolve_destructure(stmt, id);
                for (auto& instruction : destructures_.at(&stmt).instructions)
                    instructions.push_back(std::move(instruction));
            } else {
                const auto accepted = neura::check_definite_assignment({}, std::span(&stmt, 1));
                deferred_assignments_.insert(accepted.begin(), accepted.end());
                merge_present_reads(proved_present_reads({}, std::span(&stmt, 1), presence_resolver(ctx)));
                instructions.push_back(stmt.startup ? startup_block(stmt, ctx) : statement(stmt, ctx));
            }
        }
        if (!instructions.empty()) program_.bodies.push_back({id, std::move(instructions)});
    }
    // Classes written in type positions, including those their own bodies
    // write.
    for (std::size_t i = 0; i < pending_anonymous_.size(); ++i) lower_declaration(pending_anonymous_[i]);
    lower_pending_twins();
    order_stylesheets();
    for (auto& [file, constants] : template_constants_) {
        const auto body = std::ranges::find(program_.bodies, file, &IrBody::owner);
        if (body == program_.bodies.end()) {
            program_.bodies.push_back({file, std::move(constants)});
        } else {
            constants.insert(constants.end(), std::make_move_iterator(body->instructions.begin()),
                             std::make_move_iterator(body->instructions.end()));
            body->instructions = std::move(constants);
        }
    }
    // The passes below recurse over the lowered code, so its height is checked
    // first, without recursion: a match lowers its arms, and a comparison chain
    // its comparisons, one inside the next (E0810).
    for (std::size_t i = linked_bodies; i < program_.bodies.size(); ++i) {
        if (const auto* deep = deeper_than(program_.bodies[i].instructions, limits::lowering_nesting)) {
            deep_stack::prepare_unwind();
            lowered_code_too_deep(*deep, program_.bodies[i].owner);
        }
    }
    // A retired Character's fix, written with `as`, lowers a level deeper
    // than the code it replaces (E0587): within the margin of the limit,
    // which a match's arms or a chain's comparisons reach without deep
    // source, it is declined, so that the fixed file is not E0810.
    decline_deep_conversions(linked_bodies);
    finish_tags(program_, linked_symbols, warning_mark, [&](SymbolId id) -> std::optional<TagDeclarationSpans> {
        if (id >= entries_.size() || !entries_[id].declaration) return std::nullopt;
        const auto& decl = *entries_[id].declaration;
        TagDeclarationSpans spans{decl.base ? std::optional<Span>(decl.base->span) : std::nullopt, {}, name_span(id)};
        for (const auto& item : decl.interfaces) spans.interfaces.push_back(item.span);
        return spans;
    });
    check_module_uses();
    check_family_closures();
    check_parameterized_modules();
    check_opaque_uses();
    erase_opaque_types();
    std::set<SymbolId> singletons;
    std::set<SymbolId> absent_statics;
    for (SymbolId id = 0; id < entries_.size(); ++id) {
        const auto& entry = entries_[id];
        if (entry.singleton_instance != no_symbol) singletons.insert(entry.singleton_instance);
        if (entry.starts_absent && symbol(id).kind == SymbolKind::Global) absent_statics.insert(id);
    }
    progress::report(progress::Stage::NeuraIR, "Lower static initializers");
    lower_static_initializers(program_, singletons, absent_statics, linked_symbols, linked_bodies);
    // The checked tags (Tags.md): #Synchronized, #Immutable, and monitors on
    // what this compilation declared, then #Pure over the whole program. A
    // function of a prebuilt module is pure only when it is marked #Pure,
    // because its tag is part of its interface.
    progress::report(progress::Stage::NeuraIR, "Check tags and frozen storage");
    declare_checked_tags(program_, linked_symbols, [&](SymbolId id) { return name_span(id); });
    // Deeply immutable application data (Components030.md): #Frozen storage
    // and the type arguments of #Frozen classes.
    check_frozen_storage(program_, linked_symbols, linked_bodies, [&](SymbolId id) { return name_span(id); });
    check_frozen_arguments(program_, written_type_arguments_);
    std::set<SymbolId> artifact_files;
    for (SymbolId id = 0; id < linked_symbols; ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::File && item.library_path.empty() && !item.name.starts_with('<')) {
            artifact_files.insert(id);
        }
    }
    const auto prebuilt = [&](SymbolId id) { return artifact_files.contains(source_file(program_, id)); };
    progress::report(progress::Stage::NeuraIR, "Check laws and purity");
    lower_laws(proof_fuel, linked_symbols);
    finalize_contracts();
    check_pure_tags(program_, prebuilt);
    if (!compile_only_.empty()) {
        const PurityAnalysis pure(program_, [&](SymbolId fn) {
            const auto file = source_file(program_, fn);
            return prebuilt(fn) || descriptor_operation(program_, fn) ||
                   (file != no_symbol && symbol(file).library_path == "std/comptime.nra");
        });
        for (auto id : compile_only_) {
            if (prebuilt(id) || templates_.contains(id)) continue;
            if (auto failure = pure.impure(id))
                throw Diagnostic(symbol(id).span, "comptime function must be pure: " + failure->operation)
                    .with_code("E1501").label(failure->span, "impure operation");
        }
    }
    // A `using` resource does not escape its block (Lifetime030.md), judged
    // with the retention summaries of the linked program.
    progress::report(progress::Stage::NeuraIR, "Check scoped resources");
    check_scoped_resources(program_, prebuilt);
    // R3 (ObjectLifecycle.md, Definite initialization): the constructor of a
    // class that can be subclassed lets no overridable code run on
    // `instance`. A `const` class, an anonymous class and a singleton have no
    // subclasses.
    progress::report(progress::Stage::NeuraIR, "Check constructor safety");
    check_init_safety(program_, linked_bodies, [&](SymbolId cls) {
        const auto& item = symbol(cls);
        return !has_tag(item, TagId::Final) && !has_attribute(item, AttributeId::ClassAnonymous) &&
               !item.name.starts_with('$') && entries_[cls].singleton_instance == no_symbol;
    }, prebuilt, [&](SymbolId constructor) {
        const auto found = header_constructor_lengths_.find(constructor);
        return found == header_constructor_lengths_.end() ? std::numeric_limits<std::size_t>::max() : found->second;
    });
    // No event is emitted under a monitor guard (Lifetime030.md, Events).
    progress::report(progress::Stage::NeuraIR, "Check event guards and render factories");
    check_event_guards(program_);
    check_render_factories(program_, prebuilt);
    select_list_projections(program_);
    check_reserved_names(linked_symbols);
    if (!endpoints_.empty()) check_query_writes(program_, endpoints_);
    if (application_.target == ApplicationTarget::Server || application_.target == ApplicationTarget::Desktop) {
        // Only the application call consumes the endpoint budget. Parameter
        // decoding, validation and response encoding use the outer budget.
        for (const auto& ep : endpoints_) {
            if (ep.max_steps.empty()) continue;
            const auto site = *tag_span(symbol(ep.function), TagId::MaxSteps);
            auto scope = node(IrOp::TaskScope, site);
            auto steps = node(IrOp::Integer, site, uint64_type);
            steps.text = ep.max_steps;
            scope.operands.push_back(std::move(steps));
            for (auto& body : program_.bodies) {
                if (body.owner != ep.function) continue;
                scope.body = std::move(body.instructions);
                body.instructions.clear();
                body.instructions.push_back(std::move(scope));
                break;
            }
        }
    }
    // Warnings that #Deny made errors, and the retired forms reported on the
    // way (report_retired_form), end lowering here: a program with either is
    // never returned.
    program_.comptime_instances = specializations_.size();
    lowering_reached_end = true;
    if (auto* sink = DiagnosticSink::current()) {
        sink->deduplicate(warning_mark);
        auto errors = sink->take_errors(warning_mark);
        auto deferred = sink->take_deferred(warning_mark);
        sort_by_source(deferred);
        errors.insert(errors.end(), std::make_move_iterator(deferred.begin()), std::make_move_iterator(deferred.end()));
        if (!errors.empty()) {
            auto error = std::move(errors.front());
            for (std::size_t index = 1; index < errors.size(); ++index) error.also(std::move(errors[index]));
            throw error;
        }
    }
    if (application_.target == ApplicationTarget::Web && !file_ids_.empty())
        partition_web(program_, endpoints_, file_ids_.front(), endpoint_support_, web_assets_);
    return std::move(program_);
}

#include "lowering_modules.inc"
#include "lowering_comptime.inc"
#include "lowering_accessors.inc"
#include "lowering_records.inc"
#include "lowering_sql.inc"
#include "lowering_record_places.inc"
#include "lowering_equality.inc"
#include "lowering_derive.inc"
#include "lowering_endpoints.inc"
#include "lowering_properties.inc"
#include "lowering_static.inc"
#include "lowering_calls.inc"
#include "lowering_matching.inc"
#include "lowering_optional.inc"
#include "lowering_any.inc"
#include "lowering_char.inc"
#include "lowering_startup.inc"
#include "lowering_lifetime.inc"
#include "lowering_laws.inc"
#include "lowering_conditions.inc"
#include "lowering_reserved.inc"
#include "lowering_routes.inc"

// Anonymous classes and target-typed `new` (Types.md, Anonymous classes;
// ObjectLifecycle.md, Target-typed new).

Span join_spans(const Span& first, const Span& last) {
    auto result = first;
    result.length = last.offset + last.length - first.offset;
    return result;
}

#include "lowering_multiple.inc"

std::string Lowering::canonical_type(const IrType& type, bool lexical) const {
    // A type as every compilation spells it: a declared type by the identity
    // of its file and its qualified name, never by a symbol number.
    std::string result = std::to_string(static_cast<int>(type.kind)) + ":";
    if (type.symbol != no_symbol && type.symbol < program_.symbols.size() &&
        (type.kind == TypeKind::Object || type.kind == TypeKind::Enum)) {
        if (lexical) {
            result += closure_owner_name(type.symbol);
        } else {
            std::string qualified = symbol(type.symbol).name;
            auto owner = symbol(type.symbol).owner;
            for (; owner != no_symbol && symbol(owner).kind != SymbolKind::File; owner = symbol(owner).owner)
                qualified = symbol(owner).name + "." + qualified;
            if (owner != no_symbol) {
                const auto& file = symbol(owner);
                result += (file.library_path.empty() ? "file " + file.name : "library " + file.library_path) + "::";
            }
            result += qualified;
        }
    } else {
        result += type.name;
    }
    if (!type.arguments.empty()) {
        result += "<";
        for (const auto& argument : type.arguments) result += canonical_type(argument, lexical) + ",";
        result += ">";
    }
    return result;
}

IrNode Lowering::construct(const Expr& expr, Context& context, const IrType* expected) {
    std::optional<ExpectedOrigin> origin;
    if (new_origin_ && new_origin_->first == &expr) origin = std::move(new_origin_->second);
    new_origin_.reset();
    // `new(v)` whose target is a char was a new Character.
    if (!expr.type && expected && expected->kind == TypeKind::Char) return retired_character_new(expr, context);
    if (expr.type) {
        if (names_retired_character(*expr.type, context)) return retired_character_new(expr, context);
        auto object = type(*expr.type, context);
        if (object.kind == TypeKind::List) return construct_list(expr, context, object);
        if (object.kind == TypeKind::Record) {
            retired_record_new(expr);
            return construct_record(expr, context, object, 0);
        }
        return allocate(expr, context, &object);
    }
    if (expected && expected->kind == TypeKind::List) return construct_list(expr, context, *expected);
    if (expected && expected->kind == TypeKind::Record) {
        retired_record_new(expr, expected);
        return construct_record(expr, context, *expected, 0);
    }
    const auto problem = [&]() -> std::string {
        if (!expected) return {};
        if (expected->kind == TypeKind::TypeParameter) return "a type parameter";
        if (expected->kind != TypeKind::Object) return "not a class";
        if (expected->symbol == root_class_) return "the umbrella type 'class'";
        if (symbol(expected->symbol).kind == SymbolKind::Interface) return "an interface";
        if (symbol(expected->symbol).kind != SymbolKind::Class) return "not a class";
        if (entries_[expected->symbol].singleton_instance != no_symbol) return "a singleton";
        return {};
    }();
    if (!expected || !problem.empty()) {
        auto error = Diagnostic(expr.span, "target-typed 'new' needs a concrete class type here").with_code("E0420");
        if (!expected) {
            error.label("nothing here gives 'new' a type to construct")
                .note("'new' without a class takes the type that its value must have: the annotation of the "
                      "binding or field it initializes, the place it is assigned to, the declared result type "
                      "of a 'return', the parameter of a call argument, or the element type of a typed "
                      "collection");
        } else {
            error.label("this would construct " + describe(*expected) + ", which is " + problem);
            if (origin && !origin->span.file.empty()) error.label(origin->span, origin->text);
        }
        error.help("name the class to construct, as in 'new T(...)'");
        throw error;
    }
    check_constructed(expected->symbol, expr.span, context, origin ? &*origin : nullptr);
    return allocate(expr, context, expected);
}

// The declaration that keeps code in `scope` from writing the name of `id`:
// the first one on its owner chain that is not exported to that scope, or the
// file when it is a module of the standard library that only the library
// imports (E0702). no_symbol when the name can be written. Only the module a
// file is named after is reached from another file.
SymbolId Lowering::unnameable(SymbolId id, SymbolId scope) const {
    const auto file = source_file(program_, id);
    // An anonymous record's file: every program writes its type.
    if (file != no_symbol && symbol(file).name.starts_with(anonymous_record_file_prefix)) return no_symbol;
    for (auto item = id; item != no_symbol && item != file; item = symbol(item).owner) {
        const auto& entry = symbol(item);
        if (is_static_scope(entry)) continue;
        if (entry.owner == file) {
            if (entry.kind != SymbolKind::Module && !inside(scope, file)) return item;
        } else if (!entry.exported && !inside(scope, entry.owner)) {
            return item;
        }
    }
    if (file != no_symbol && internal_library_path(symbol(file).library_path)) {
        const auto user = source_file(program_, scope);
        if (user == no_symbol || symbol(user).library_path.empty()) return file;
    }
    return no_symbol;
}

// Whether code in `scope` can write a name for `cls` through an alias, as in
// `export let Headers = header_maps.Headers;`. The alias counts when it is
// declared where the class itself can be named, in the class's library when
// the class is `.Internal`: a binding of the program's own names nothing for
// it. A binding that is not resolved yet counts when it names a declaration
// called as the class is: this asks without resolving anything, so a member
// `other.Name` of that spelling is taken for the class until it is resolved.
bool Lowering::aliased(SymbolId cls, SymbolId scope) const {
    const bool tagged = has_tag(symbol(cls), TagId::Internal);
    for (SymbolId id = 0; id < program_.symbols.size() && id < entries_.size(); ++id) {
        if (id == cls) continue;
        const auto& item = symbol(id);
        const auto* declaration = entries_[id].declaration;
        if (entries_[id].resolution == Resolution::Resolved) {
            if (item.kind != SymbolKind::Alias || item.type.kind != TypeKind::Object || item.type.symbol != cls)
                continue;
        } else if (entries_[id].resolution != Resolution::Pending || !declaration || declaration->type ||
                   !declaration->initializer ||
                   (declaration->initializer->kind != ExprKind::Member &&
                    declaration->initializer->kind != ExprKind::Name) ||
                   declaration->initializer->text != symbol(cls).name) {
            continue;
        }
        if (unnameable(cls, item.owner) != no_symbol) continue;
        if (tagged && !inside_library_of(program_, cls, item.owner)) continue;
        if (entries_[id].resolution == Resolution::Pending && declaration->initializer->kind == ExprKind::Name) {
            // The nearest declaration of that name around the binding is the one it names.
            auto named = no_symbol;
            for (auto at = item.owner; at != no_symbol && named == no_symbol; at = symbol(at).owner)
                named = member(at, symbol(cls).name, false);
            if (named != no_symbol && named != cls) continue;
        }
        if (unnameable(id, scope) == no_symbol) return true;
    }
    return false;
}

// A `new` that writes no class constructs the class its place expects, and a
// `new with` the record of its source. The class is then held to what its
// written name is held to: its tags, its export, and the module that declares
// it.
void Lowering::check_constructed(SymbolId cls, const Span& span, const Context& context,
                                 const ExpectedOrigin* origin) {
    const auto scope = lexical_owner(context);
    const auto expected_here = [&](Diagnostic& error) {
        if (origin && !origin->span.file.empty()) error.label(origin->span, origin->text);
    };
    try {
        check_tagged_use(program_, cls, span, scope);
    } catch (Diagnostic& error) {
        // An alias that the class's library exports names it for a program.
        if (aliased(cls, scope)) return;
        expected_here(error);
        throw;
    }
    const auto hidden = unnameable(cls, scope);
    // The compiler names a checked wire record by its bound symbol. The
    // adapter can live in a different file, including the synthetic entry
    // used to project a shared .nir. This name is private to the generated
    // codecs and never grants construction to application code.
    if (endpoint_codec_owner_ != no_symbol && inside(scope, endpoint_codec_owner_) &&
        endpoint_records_.contains(cls)) return;
    if (hidden == no_symbol || aliased(cls, scope)) return;
    const auto name = "'" + symbol(cls).name + "'";
    auto error = Diagnostic(span, "this 'new' would construct " + name + ", which cannot be named here")
        .with_code("E0525");
    if (symbol(hidden).kind == SymbolKind::File) {
        error.label(name + " belongs to a module that only the standard library imports");
    } else if (hidden == cls) {
        error.label(name + " is not exported");
        error.label(name_span(cls), name + " is declared here without 'export'");
    } else {
        error.label(name + " is declared in '" + symbol(hidden).name + "', which is not exported");
        error.label(name_span(hidden), "'" + symbol(hidden).name + "' is declared here without 'export'");
    }
    expected_here(error);
    error.note("'new' without a class constructs only a class whose name could be written in its place");
    error.help("get a value of " + name + " from the library that declares it");
    throw error;
}

// `new([1, 2, 3])`, `new(0 .. count)`, `new List<int>(...)`, and `new` alone:
// the list that the literal or range lowers to, built in place. The payload is
// lowered exactly as the bare literal was before `new` was required, so the
// emitted code is the same.
IrNode Lowering::construct_list(const Expr& expr, Context& context, const IrType& list) {
    if (expr.operands.empty()) return node(IrOp::Collection, expr.span, list);
    if (expr.operands.size() != 1)
        throw Diagnostic(expr.span, "'new' for a list takes one list literal or range").with_code("E0420")
            .label("found " + std::to_string(expr.operands.size()) + " arguments")
            .help("write 'new([a, b, c])' or 'new(0 .. count)', or 'new' alone for an empty list");
    const auto& payload = expr.operands.front();
    if (payload.kind != ExprKind::Collection && payload.kind != ExprKind::Range)
        throw Diagnostic(payload.span, "'new' for a list takes a list literal or a range").with_code("E0420")
            .label("this is neither")
            .help("write 'new([a, b, c])' or 'new(0 .. count)'");
    constructed_lists_.insert(&payload);
    auto result = value(payload, context, &list);
    constructed_lists_.erase(&payload);
    return result;
}

// A bare literal or range where a list is expected (E0450). The fix wraps it
// in `new(...)`, or replaces an empty literal with `new`.
void Lowering::require_new_for_list(const Expr& expr, const IrType* expected) const {
    if (!expected || expected->kind != TypeKind::List || constructed_lists_.contains(&expr)) return;
    const bool literal = expr.kind == ExprKind::Collection;
    auto error = Diagnostic(expr.span, std::string("a list is constructed with 'new', and this ") +
                                       (literal ? "list literal" : "range") + " is not").with_code("E0450")
        .label("the expected type is " + describe(*expected))
        .note("a bare literal or range is an array; a list needs 'new'");
    if (user_source(expr.span.file)) {
        if (literal && expr.operands.empty()) {
            error.suggest("write 'new' for an empty list", expr.span, "new", Applicability::MachineApplicable);
        } else {
            const Span front{expr.span.file, expr.span.line, expr.span.column, expr.span.offset, 0};
            const Span back{expr.span.file, expr.span.line, expr.span.column,
                            expr.span.offset + expr.span.length, 0};
            error.suggest("construct the list with 'new'", {{front, "new("}, {back, ")"}},
                          Applicability::MachineApplicable);
        }
    }
    throw error;
}

// The tuple a destructuring takes apart: its single value. A tuple written
// in place is typed against the tuple annotation, or against `declared`, the
// types a multiple declaration writes for its names, when it writes one for
// each; any other value has its own type, whose elements destructure checks
// one by one. The annotation's elements fill `declared`.
IrNode Lowering::destructure_source(const Statement& stmt, Context& context,
                                    std::vector<std::optional<IrType>>& declared) {
    const auto names = stmt.bindings.size();
    const auto* annotation = stmt.binding_type ? &*stmt.binding_type : nullptr;
    if (annotation && annotation->arguments.size() != names) {
        const auto names_span = join_spans(stmt.bindings.front().span, stmt.bindings.back().span);
        throw Diagnostic(annotation->span, "the annotation has " + plural(annotation->arguments.size(), "type") +
                                           " for " + plural(names, "name"))
            .with_code("E0436")
            .label(plural(annotation->arguments.size(), "type"))
            .label(names_span, plural(names, "name"))
            .help("write one type for each name");
    }
    const auto& initializer = stmt.expressions.front();
    if (initializer.kind == ExprKind::Collection) note_bracket_literal(initializer);
    const bool each = !declared.empty() && std::ranges::all_of(declared, [](const auto& type) { return type.has_value(); });
    if (!annotation && !each) {
        return initializer.kind == ExprKind::Collection
            ? tuple(initializer, context, nullptr) : value(initializer, context);
    }
    IrType expected{TypeKind::Tuple, {}, no_symbol, {}};
    if (annotation) {
        expected = type(*annotation, context);
        declared.assign(expected.arguments.begin(), expected.arguments.end());
    } else {
        for (const auto& type : declared) expected.arguments.push_back(*type);
    }
    if (initializer.kind == ExprKind::Collection) return tuple(initializer, context, &expected);
    // Any other value has its own type, and each element is checked against
    // its name's type in destructure (CoreLanguage.md, Multiple
    // declarations): a tuple's element may be a subtype of its name's type.
    return value(initializer, context);
}

void Lowering::nesting_exceeded(const Span& at) {
    static_assert(limits::lowering_nesting == 6144, "the messages below name the limit");
    auto error = Diagnostic(at, "lowering nests more than 6,144 levels deep here").with_code("E0810");
    error.label("this would be level 6,145");
    if (resolving_.size() > 1) {
        const auto& first = symbol(resolving_.front());
        error.label(first.span, "'" + first.name + "' starts a chain of " + std::to_string(resolving_.size()) +
                                    " declarations, each resolved inside the one before");
        error.note("a declaration is resolved where it is first used, inside the declaration that uses it, and "
                   "each level of the expressions, statements and types of every declaration in the chain counts");
        error.help("declare each declaration before the declarations that use it, or make the chain shorter");
    } else {
        error.note("each expression, statement and type inside another counts one level");
        error.help("give part of it a name with 'let', or move it into a function");
    }
    throw LoweringNestingExceeded{std::move(error)};
}

void Lowering::lowered_code_too_deep(const IrNode& node, SymbolId owner) {
    static_assert(limits::lowering_nesting == 6144, "the messages below name the limit");
    auto error = Diagnostic(node.span, "this lowers to code nested more than 6,144 levels deep").with_code("E0810");
    error.label("this would be level 6,145 of the code of '" + symbol(owner).name + "'");
    error.note("the arms of a match and the comparisons of a chain are lowered one inside the next, so each counts "
               "one level, as each level of nested expressions and statements does");
    error.help("split the match or the chain, for example into functions that each handle part of it");
    throw LoweringNestingExceeded{std::move(error)};
}

} // namespace

IrProgram lower(const std::vector<ParsedFile>& files) {
    return lower(files, {});
}

// Every place that lowering bound as a reference without '&' at or after
// `mark` (E0286), once per position, with the fix that writes '&'. A place
// in a statement that lowering left at an error is not reported: how it is
// bound is not final there.
//
// When lowering reached its end, `program` is what it bound, each such place
// already a borrow: a borrow that would outlive its storage there (E0452)
// would be the error of the call once '&' is written, so the fix is offered
// but not applied by `--fix`.
std::vector<Diagnostic> missing_reference_marks(DiagnosticSink* sink, std::size_t mark,
                                                const IrProgram* program = nullptr) {
    std::map<std::pair<std::string, std::size_t>, std::pair<Span, bool>> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0286")) {
            auto& [span, left] = found.try_emplace({note.span.file, note.span.offset}, note.span, false).first->second;
            left = left || abandoned(note);
        }
    std::vector<StorageEscape> escapes;
    if (program && std::ranges::any_of(found, [](const auto& entry) { return !entry.second.second; })) {
        try {
            for (auto& escape : find_storage_escapes(*program, StorageStage::Lowered))
                if (escape.kind == EscapeKind::ReferenceReturned || escape.kind == EscapeKind::ReferenceInField ||
                    escape.kind == EscapeKind::ReferenceCapturedByClosure ||
                    escape.kind == EscapeKind::ReferenceRetainedByCall ||
                    escape.kind == EscapeKind::ReferenceInListElement ||
                    escape.kind == EscapeKind::ReferenceInBoxedPayload ||
                    escape.kind == EscapeKind::ReferenceAssignedToOuterBinding ||
                    escape.kind == EscapeKind::ReferenceInLongerLivedElement)
                    escapes.push_back(std::move(escape));
        } catch (const Diagnostic&) {
        }
    }
    const auto escaping = [&](const Span& span) {
        return std::ranges::any_of(escapes, [&](const StorageEscape& escape) {
            const auto& at = escape.operation;
            return at.file == span.file && at.offset <= span.offset &&
                   span.offset + span.length <= at.offset + at.length;
        });
    };
    std::vector<Diagnostic> result;
    for (const auto& [position, place] : found) {
        const auto& [span, left] = place;
        if (left) continue;
        auto error = Diagnostic(span, "a place bound as a reference is written with '&'").with_code("E0286")
                         .label("bound as a reference here");
        if (escaping(span)) {
            // Writing '&' would make the call E0452: no fix is offered.
            error.note("with '&' the call would keep a borrow that outlives the place's storage, which is E0452");
            error.help("give the callee a parameter that is not '&', or pass a place that outlives the call, a "
                       "global or a class instance's field, whole and with '&'");
        } else if (const auto at = source_span(span.file, span.offset, 0)) {
            error.suggest("write '&' before it", {{*at, "&"}}, Applicability::MachineApplicable);
        } else {
            error.help("write '&' before it");
        }
        result.push_back(std::move(error));
    }
    return result;
}

// Every argument that lowering converted through a Convertible
// conformance at or after `mark` (E0584), once per position. Its fix writes
// `as T`, in parentheses around the argument where `as` would bind to a
// part of it. A position typed in different ways, one whose type has no
// name there, or one in a statement that lowering left at an error, has
// none; the last is not reported.
std::vector<Diagnostic> implicit_conversions(DiagnosticSink* sink, std::size_t mark) {
    struct Typings {
        Span span;
        bool left{};
        std::set<std::tuple<std::string, std::string, bool>> fixes;
        std::string declined;
        std::string target;
    };
    std::map<std::pair<std::string, std::size_t>, Typings> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0584")) {
            auto& typings = found[{note.span.file, note.span.offset}];
            typings.span = note.span;
            if (abandoned(note)) typings.left = true;
            const auto* target = note.argument("target");
            if (target) typings.target = *target;
            if (const auto* declined = note.argument("declined")) typings.declined = *declined;
            else if (const auto* written = note.argument("written"))
                typings.fixes.emplace(target ? *target : "", *written, note.argument("parentheses") != nullptr);
        }
    std::vector<Diagnostic> result;
    for (const auto& [position, typings] : found) {
        if (typings.left) continue;
        const auto& span = typings.span;
        auto error = Diagnostic(span, "an argument is not converted implicitly; write 'as " + typings.target + "'")
                         .with_code("E0584")
                         .label("converts to " + typings.target + " only through its Convertible conformance")
                         .note("'as T' converts a value whose type conforms to 'Convertible<T>'; an argument "
                               "is converted only where it is written");
        std::string reason = typings.declined;
        if (reason.empty() && typings.fixes.size() != 1)
            reason = "lowering converts this argument in more than one way";
        const auto start = source_span(span.file, span.offset, 0);
        const auto end = source_span(span.file, span.offset + span.length, 0);
        if (reason.empty() && (!start || !end)) reason = "the argument's file is not known here";
        if (!reason.empty()) {
            error.note("no fix: " + reason).arg("no-fix", reason)
                .help("write 'as " + typings.target + "' after the argument");
        } else {
            const auto& [target, written, parentheses] = *typings.fixes.begin();
            std::vector<DiagnosticEdit> edits;
            if (parentheses) edits.push_back({*start, "("});
            edits.push_back({*end, (parentheses ? ") as " : " as ") + written});
            error.suggest("write 'as " + written + "'", std::move(edits), Applicability::MachineApplicable);
        }
        result.push_back(std::move(error));
    }
    return result;
}

// Every '&' whose expression lowered at or after `mark` and that lowering
// never bound as a reference (E0293), once per position. Its fix removes
// the '&' and the spaces after it; before a computed value it has none.
// That is evidence that the value was
// bound by value only when lowering reached its end: an error that stops
// it may abandon the call, the overload choice or the statement that would
// have bound the value as a reference, so then none is reported.
std::vector<Diagnostic> unbound_reference_marks(DiagnosticSink* sink, std::size_t mark, bool complete) {
    struct Typings {
        Span span;
        bool bound{};
        bool computed{};
        std::size_t place{};
    };
    std::map<std::pair<std::string, std::size_t>, Typings> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0293")) {
            auto& typings = found[{note.span.file, note.span.offset}];
            typings.span = note.span;
            if (const auto* bound = note.argument("bound"); bound && *bound == "yes") typings.bound = true;
            if (note.argument("computed")) typings.computed = true;
            if (const auto* place = note.argument("place")) typings.place = std::stoul(*place);
        }
    std::vector<Diagnostic> result;
    if (!complete) return result;
    for (const auto& [position, typings] : found) {
        if (typings.bound) continue;
        const auto& span = typings.span;
        auto error = Diagnostic(span, "'&' marks a value that is not bound as a reference").with_code("E0293")
                         .label("not bound as a reference here")
                         .note("'&' is written where a '&T' parameter, a '&T' binding or field, or a function that "
                               "returns '&T' takes the place");
        const auto length = typings.place > span.offset ? typings.place - span.offset : span.length;
        const auto between = source_text(Span{span.file, span.line, span.column, span.offset, length});
        const auto removed = source_span(span.file, span.offset,
                                         between && between->find_first_not_of("& \t") == std::string::npos
                                             ? length : span.length);
        // A computed value is no place for a '&' to mark, so the fix is
        // not to remove it but to see what was meant.
        if (typings.computed)
            error.note("a reference reaches a variable or a field, not a computed value");
        else if (removed)
            error.suggest("remove the '&'", {{*removed, ""}}, Applicability::MachineApplicable);
        result.push_back(std::move(error));
    }
    return result;
}

// Every string chain and `..=` statement that lowering joined at or after
// `mark` (E0287), once per position, with its fix where every typing of the
// position gave the same one and none declined it.
std::vector<Diagnostic> retired_string_chains(DiagnosticSink* sink, std::size_t mark) {
    struct Typings {
        Span span;
        bool statement{};
        bool left{};
        std::set<std::string> fixes;
        std::string declined;
    };
    // A chain in parentheses that begins another chain starts where it does:
    // the length tells them apart.
    std::map<std::tuple<std::string, std::size_t, std::size_t>, Typings> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0287")) {
            auto& typings = found[{note.span.file, note.span.offset, note.span.length}];
            typings.span = note.span;
            if (const auto* statement = note.argument("statement")) typings.statement = *statement == "yes";
            if (const auto* fix = note.argument("fix")) typings.fixes.insert(*fix);
            if (const auto* reason = note.argument("declined")) typings.declined = *reason;
            if (abandoned(note)) typings.left = true;
        }
    std::vector<Diagnostic> result;
    for (const auto& [position, typings] : found) {
        // A chain in a statement that lowering left at another error is not
        // reported: which operands are strings is not final there. Its own
        // errors (E1100, E0263) leave the statement too, and give a reason.
        if (typings.left && typings.declined.empty()) continue;
        auto error = typings.statement
            ? Diagnostic(typings.span, "the statement 'place ..= text;' is retired; append with '+='")
                  .with_code("E0287").label("'..=' appends text here")
            : Diagnostic(typings.span, "a string chain is retired; join strings with '+'")
                  .with_code("E0287").label("these strings are joined with '..'");
        error.note("'..' and '..=' make ranges only; '+' joins strings and '+=' appends to one");
        std::string reason = typings.declined;
        if (reason.empty() && typings.fixes.size() != 1)
            reason = "lowering reads this chain more than once, in ways that give different fixes";
        std::vector<DiagnosticEdit> edits;
        if (reason.empty()) {
            const auto& encoded = *typings.fixes.begin();
            for (std::size_t at = 0; at < encoded.size();) {
                const auto end = encoded.find('\x1e', at);
                const auto edit = encoded.substr(at, end - at);
                at = end + 1;
                const auto first = edit.find(',');
                const auto second = edit.find(',', first + 1);
                const auto span = source_span(typings.span.file, std::stoul(edit.substr(0, first)),
                                              std::stoul(edit.substr(first + 1, second - first - 1)));
                if (!span) {
                    reason = "the chain's file is not known here";
                    break;
                }
                edits.push_back({*span, edit.substr(second + 1)});
            }
        }
        if (reason.empty())
            error.suggest(typings.statement ? "append with '+='" : "join with '+'", std::move(edits),
                          Applicability::MachineApplicable);
        else
            error.note("no fix: " + reason).help(typings.statement ? "write 'place += text;'" : "write 'a + b'");
        result.push_back(std::move(error));
    }
    return result;
}

// Every literal in square brackets that lowering made a tuple at or after
// `mark` (E0288), once per source position. Its fix writes parentheses (a
// ',' before ')' for one element) where every typing of the position made
// it a tuple; where one made it an array it has none. A literal in a
// statement that lowering left at an error is not reported.
std::vector<Diagnostic> retired_bracket_tuples(DiagnosticSink* sink, std::size_t mark) {
    struct Typings {
        Span span;
        bool tuple{};
        bool array{};
        bool left{};
        std::size_t elements{};
    };
    std::map<std::pair<std::string, std::size_t>, Typings> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0288")) {
            auto& typings = found[{note.span.file, note.span.offset}];
            typings.span = note.span;
            if (abandoned(note)) typings.left = true;
            (note.argument("array") ? typings.array : typings.tuple) = true;
            if (const auto* elements = note.argument("elements")) typings.elements = std::stoul(*elements);
        }
    std::vector<Diagnostic> result;
    for (const auto& [position, typings] : found) {
        if (!typings.tuple || typings.left) continue;
        const auto& span = typings.span;
        auto error = Diagnostic(span, "a tuple literal in square brackets is retired; write parentheses")
                         .with_code("E0288").label("this literal is a tuple");
        const auto text = source_text(span);
        const auto open = source_span(span.file, span.offset, 1);
        const auto close = span.length ? source_span(span.file, span.offset + span.length - 1, 1) : std::nullopt;
        if (typings.array) {
            error.help("write it in parentheses where it is a tuple, as in '(a, b)'")
                .note("lowering also makes this literal an array, so no one text replaces it");
        } else if (text && text->starts_with('[') && text->ends_with(']') && open && close) {
            error.suggest("write parentheses", {{*open, "("}, {*close, typings.elements == 1 ? ",)" : ")"}},
                          Applicability::MachineApplicable);
        } else {
            error.help("write it in parentheses, as in '(a, b)', or '(a,)' for one element");
        }
        result.push_back(std::move(error));
    }
    return result;
}

// Every retired comparison chain of `files` (E0292), with the fix that the
// typings lowering noted at or after `mark` give it: one text per chain. A
// chain that lowering did not reach, that it typed in ways that give
// different texts, or whose fix it declined, has none. A temporary is named
// `chain_subject`, with a number after it where a name visible there, any
// identifier of its file, or an earlier temporary of the same function has
// that name: a later binding would otherwise collide (E0301), and a nested
// block's temporary would shadow an outer one.
std::vector<Diagnostic> retired_comparison_chains(const std::vector<ParsedFile>& files, DiagnosticSink* sink,
                                                  std::size_t mark) {
    struct Typings {
        std::set<std::string> fixes;
        std::string declined;
        std::string block;
        std::string binding;
    };
    std::map<std::pair<std::string, std::size_t>, Typings> found;
    if (sink)
        for (const auto& note : sink->take_notes(mark, "E0292")) {
            auto& typings = found[{note.span.file, note.span.offset}];
            if (const auto* fix = note.argument("fix")) typings.fixes.insert(*fix);
            if (const auto* reason = note.argument("declined")) typings.declined = *reason;
            if (abandoned(note)) typings.declined = abandoned_reason;
            if (const auto* block = note.argument("block")) typings.block = *block;
            if (const auto* binding = note.argument("binding")) typings.binding = *binding;
        }
    // The temporaries' names, by block, in source order.
    std::map<std::pair<std::string, std::size_t>, std::string> names;
    std::map<std::string, std::set<std::string>> used;
    std::vector<std::pair<std::pair<std::string, std::size_t>, const Typings*>> temporaries;
    for (const auto& [position, typings] : found)
        if (typings.declined.empty() && typings.fixes.size() == 1 && !typings.block.empty())
            temporaries.emplace_back(position, &typings);
    // The identifiers of each file that begin with `chain_subject`.
    std::map<std::string, std::set<std::string>> written;
    const auto words = [&](const std::string& file) -> const std::set<std::string>& {
        const auto [entry, added] = written.try_emplace(file);
        if (!added) return entry->second;
        const auto source = SourceMap::global().find(file);
        if (!source) return entry->second;
        const auto& text = source->text();
        const auto identifier = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        for (auto at = text.find("chain_subject"); at != std::string::npos; at = text.find("chain_subject", at + 1)) {
            if (at > 0 && identifier(text[at - 1])) continue;
            auto end = at;
            while (end < text.size() && identifier(text[end])) ++end;
            entry->second.insert(text.substr(at, end - at));
        }
        return entry->second;
    };
    for (const auto& [position, typings] : temporaries) {
        auto fix = *typings->fixes.begin();
        std::set<std::string> taken = used[typings->block];
        const auto& in_file = words(position.first);
        taken.insert(in_file.begin(), in_file.end());
        if (fix.starts_with("taken:")) {
            const auto end = fix.find('\x1d');
            std::string word;
            for (const char c : fix.substr(6, end - 6)) {
                if (c == ' ') {
                    if (!word.empty()) taken.insert(word);
                    word.clear();
                } else {
                    word += c;
                }
            }
        }
        std::string name = "chain_subject";
        for (int number = 2; taken.contains(name); ++number) name = "chain_subject" + std::to_string(number);
        used[typings->block].insert(name);
        names[position] = name;
    }
    std::vector<Diagnostic> result;
    std::set<std::pair<std::string, std::size_t>> seen;
    for (const auto& file : files) {
        for (const auto& site : file.comparison_chains) {
            if (!seen.emplace(site.file, site.offset).second) continue;
            const auto typed = found.find({site.file, site.offset});
            std::string reason;
            std::string binding;
            if (typed == found.end()) {
                reason = "lowering did not reach this chain, so the types that its fix depends on are not known";
            } else if (!typed->second.declined.empty()) {
                reason = typed->second.declined;
                binding = typed->second.binding;
            } else if (typed->second.fixes.size() != 1) {
                reason = "lowering reads this chain more than once, in ways that give different fixes";
            }
            if (!reason.empty()) {
                result.push_back(retired_comparison_chain(site, nullptr, reason, binding));
                continue;
            }
            auto encoded = *typed->second.fixes.begin();
            if (encoded.starts_with("taken:")) encoded = encoded.substr(encoded.find('\x1d') + 1);
            const auto name = names.contains({site.file, site.offset}) ? names[{site.file, site.offset}] : "";
            std::vector<DiagnosticEdit> edits;
            bool complete = true;
            for (std::size_t at = 0; at < encoded.size();) {
                const auto end = encoded.find('\x1e', at);
                const auto edit = encoded.substr(at, end - at);
                at = end + 1;
                const auto first = edit.find(',');
                const auto second = edit.find(',', first + 1);
                auto text = edit.substr(second + 1);
                for (std::size_t place; (place = text.find('\x01')) != std::string::npos;) text.replace(place, 1, name);
                const auto span = source_span(site.file, std::stoul(edit.substr(0, first)),
                                              std::stoul(edit.substr(first + 1, second - first - 1)));
                if (!span) complete = false;
                else edits.push_back({*span, std::move(text)});
            }
            result.push_back(retired_comparison_chain(site, complete ? &edits : nullptr,
                                                      complete ? std::string{} : "the chain's file is not known here"));
        }
    }
    return result;
}

IrProgram lower(const std::vector<ParsedFile>& files, LinkedImports linked, std::size_t proof_fuel,
                const BuildInputs& build) {
    auto* sink = DiagnosticSink::current();
    const auto mark = sink ? sink->size() : 0;
    lowering_reached_end = false;
    // The statements and declarations that an error leaves in this lowering
    // (LoweringScope); a lowering inside it keeps its own.
    struct AbandonedScopes {
        std::unordered_set<std::size_t> outer;
        AbandonedScopes() { outer.swap(abandoned_scopes); }
        ~AbandonedScopes() { outer.swap(abandoned_scopes); }
    } abandoned_here;
    // The retired forms are gathered once, at the end of lowering or at
    // the error that stops it.
    bool characters_taken = false;
    const IrProgram* lowered = nullptr;
    const auto characters = [&] {
        characters_taken = true;
        std::vector<Diagnostic> retired;
        auto tuples = retired_bracket_tuples(sink, mark);
        auto marks = unbound_reference_marks(sink, mark, lowering_reached_end);
        auto missing = missing_reference_marks(sink, mark, std::exchange(lowered, nullptr));
        auto conversions = implicit_conversions(sink, mark);
        missing.insert(missing.end(), std::make_move_iterator(conversions.begin()),
                       std::make_move_iterator(conversions.end()));
        auto strings = retired_string_chains(sink, mark);
        missing.insert(missing.end(), std::make_move_iterator(strings.begin()), std::make_move_iterator(strings.end()));
        marks.insert(marks.end(), std::make_move_iterator(missing.begin()), std::make_move_iterator(missing.end()));
        tuples.insert(tuples.end(), std::make_move_iterator(marks.begin()), std::make_move_iterator(marks.end()));
        auto chains = retired_comparison_chains(files, sink, mark);
        tuples.insert(tuples.end(), std::make_move_iterator(chains.begin()), std::make_move_iterator(chains.end()));
        retired.insert(retired.end(), std::make_move_iterator(tuples.begin()), std::make_move_iterator(tuples.end()));
        return retired;
    };
    // An error that stops lowering carries the retired forms reported
    // before it, each once, so that they are not lost and not printed again
    // from the sink. The command line prints them with the error in source
    // order (DiagnosticPrinter::errors), not error first.
    const auto with_retired_forms = [&](Diagnostic& error) {
        auto retired = characters_taken ? std::vector<Diagnostic>{} : characters();
        if (sink) {
            sink->deduplicate(mark);
            auto deferred = sink->take_deferred(mark);
            retired.insert(retired.end(), std::make_move_iterator(deferred.begin()),
                           std::make_move_iterator(deferred.end()));
        }
        sort_by_source(retired);
        for (auto& form : retired) error.also(std::move(form));
    };
    try {
        auto program = Lowering{}.run(files, std::move(linked), proof_fuel, build);
        lowering_reached_end = true;
        lowered = &program;
        // A program with a retired character literal or bracket tuple literal
        // is never returned.
        if (auto retired = characters(); !retired.empty()) {
            sort_by_source(retired);
            auto error = std::move(retired.front());
            for (std::size_t index = 1; index < retired.size(); ++index) error.also(std::move(retired[index]));
            throw error;
        }
        insert_polls(program);
        return program;
    } catch (MissingPrimitiveWrapper& error) {
        // The source loader adds the wrapper and lowers again, which reports
        // the retired forms again and drops these; when it cannot, this is
        // the error, reported with the retired forms found before it.
        with_retired_forms(error);
        throw;
    } catch (const LoweringNestingExceeded& error) {
        // Not a Diagnostic, so that no speculative lowering takes it; it is
        // reported from here, as any other error that stops lowering.
        deep_stack::finish_unwind();
        auto diagnostic = error.diagnostic;
        with_retired_forms(diagnostic);
        throw diagnostic;
    } catch (Diagnostic& error) {
        with_retired_forms(error);
        throw;
    } catch (...) {
        // An exception that is not a diagnostic reports none of the retired
        // forms, and the typings noted for them are internal: none of them
        // is left in the sink for a caller to print.
        if (!characters_taken) {
            try {
                (void)characters();
            } catch (...) {
            }
        }
        throw;
    }
}

void set_lowering_probe_for_testing(void (*probe)(const Expr& expr)) {
    lowering_probe = probe;
}

IrProgram builtin_class_ir() {
    return Lowering{}.builtins();
}

IrProgram builtin_reference_ir(const std::string& name, const Span& span) {
    return Lowering{}.reference_builtins(name, span);
}

} // namespace neura
