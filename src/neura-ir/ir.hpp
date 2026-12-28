#pragma once

#include "util/diagnostic.hpp"
#include "comptime.hpp"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

namespace neura {

struct ParsedFile;
struct Expr;
struct LinkedImports;

using SymbolId = std::size_t;
inline constexpr SymbolId no_symbol = static_cast<SymbolId>(-1);

enum class TypeKind {
    Void, Bool, String, Integer, Float, Array, List, Object, TypeParameter, Module, Enum, Callable,
    Tuple,
    // NeuraIR 1.12 (docs/design/Matching030.md): one value of a fixed set
    // of types together with which type it is (any.hpp).
    Any,
    // NeuraIR minor nir_char_minor (docs/lang/Types.md, Characters): one Unicode scalar
    // value, a code point in 0..0x10FFFF that is not a surrogate. It is not
    // an integer: no arithmetic, and `as` converts it only to and from
    // uint32. The converter gives it one uint32 word.
    Char,
    // NeuraIR nir_value_records_minor (value_record.hpp): a value record,
    // a nominal value type whose words are its components'. `symbol` is the
    // record's declaration (a class symbol carrying class.record) and
    // `arguments` its type arguments (none after specialization, which
    // names the record's instance). Its words are laid out as the tuple of
    // its components' types.
    // Its kind follows Char so that a file without records keeps its bytes;
    // the reader checks each kind against its own minor (type_minor).
    Record,
    // NeuraIR 1.25. An immutable finite mapping. Its two arguments are
    // the key and value types. Tuple and Project use the key's ordinals.
    Table,
    ModuleHandle
};

struct IrType {
    TypeKind kind = TypeKind::Void;
    std::string name;
    SymbolId symbol = no_symbol;
    std::vector<IrType> arguments;

    bool operator==(const IrType&) const = default;
};

#include "law_records.inc"

inline constexpr std::size_t default_proof_fuel = 1000000;

// Callable references to named declarations and built-in methods have no
// structural signature. Function values list parameter types then the result.
inline bool is_function_value(const IrType& type) {
    return type.kind == TypeKind::Callable && type.symbol == no_symbol && !type.arguments.empty();
}

enum class SymbolKind {
    File, Module, Class, Alias, Import, Field, Function, Parameter, Local, Global,
    TypeParameter, Enum, Variant, Interface, Law
};

struct IrHostBinding {
    std::string name;
    std::uint32_t version = 0;
    // NeuraIR 1.20: a starting binding, whose declared result is
    // Std.Concurrent.Internal.Started.Started<T>. Its call starts the request
    // without waiting (NVR request-start) and yields the request's uint64
    // handle, which lowering wraps in Started<T>; the service succeeds with
    // `success`, T or void when T is Unit, and fails with a uint32 code.
    // Specialization replaces Started<T> with an instance class, so the
    // binding keeps T itself.
    bool started = false;
    IrType success{TypeKind::Void, "void", no_symbol, {}};
};

enum class VariadicKind { None, Typed, Untyped };

// NeuraIR 1.10 symbol attributes: typed, registered facts about a declaration
// that later stages or a downstream compilation need. attributes.def is the
// registry (stable ids, the symbol kinds that may carry each one, and its
// payload schema); attributes.hpp is the API to attach, find, and check them.
enum class AttributeId : std::uint16_t {
#define NEURA_ATTRIBUTE(identifier, id, name, kinds, repeats, schema) identifier = id,
#include "attributes.def"
#undef NEURA_ATTRIBUTE
};

// The kinds of attribute payload values, in .nir tag order.
enum class AttributeValueKind : std::uint8_t { Bool, Signed, Unsigned, Text, Symbol, Type, Span, List };

// A small tagged value tree. Only the fields of `kind` are meaningful, and
// equality and the .nir encoding consider only those: Bool, Signed (two's
// complement), and Unsigned use `integer`; Text uses `text`; Symbol uses
// `symbol`; Type uses `type`; Span uses `span`; List uses `items`.
struct IrAttributeValue {
    AttributeValueKind kind = AttributeValueKind::Bool;
    std::uint64_t integer = 0;
    std::string text{};
    SymbolId symbol = no_symbol;
    IrType type{};
    Span span{};
    std::vector<IrAttributeValue> items{};
};

bool operator==(const IrAttributeValue& a, const IrAttributeValue& b);

struct IrAttribute {
    AttributeId id;
    IrAttributeValue value;

    bool operator==(const IrAttribute&) const = default;
};

struct IrSymbol {
    SymbolKind kind;
    std::string name;
    Span span;
    SymbolId owner = no_symbol;
    SymbolId base = no_symbol;
    SymbolId overrides = no_symbol;
    IrType type;
    std::vector<SymbolId> parameters;
    std::vector<SymbolId> generics;
    std::optional<IrType> bound;
    bool exported = false;
    bool constant = false;
    bool external = false;
    bool has_body = false;
    // Only enum variants have payload types, in declaration order.
    std::vector<IrType> payload_types{};
    // Set on files loaded from the trusted standard library root.
    std::string library_path{};
    std::optional<IrHostBinding> host_binding{};
    // Implemented or extended interfaces, with their type arguments.
    std::vector<IrType> interfaces{};
    // The first bound stays in bound for compatibility with older NIR.
    std::vector<IrType> additional_bounds{};
    // Source-level signatures needed when another compilation imports this IR.
    SymbolId overload_group = no_symbol;
    VariadicKind variadic = VariadicKind::None;
    SymbolId singleton_instance = no_symbol;
    // NeuraIR 1.10. Registered attributes in the order they were attached.
    std::vector<IrAttribute> attributes{};
    // Written field names of a named enum variant, in payload order (NeuraIR 1.13).
    std::vector<std::string> payload_names{};
};

// Class-owned namespace for class-level storage and receiver-free functions.
inline constexpr const char* static_scope_name = "$static";

// The text lowering gave an omitted nil default while a class parameter
// could default to nil; IR written then may still carry it, and a nil
// default is no default now (Lowering::has_default).
inline constexpr std::string_view default_argument_nil = "$default_nil";

inline bool is_static_scope(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Module && symbol.name == static_scope_name;
}

inline bool is_static_initializer(const IrSymbol& symbol) {
    return symbol.kind == SymbolKind::Function && symbol.name == "$static_init";
}

// An operation that transfers control out of the region it stands in, as
// Return, Yield, Break and Continue do, must also be named by `leaving` in
// verifier.cpp, which keeps a derived constructor from leaving before its
// base's constructor runs.
enum class IrOp {
    Initialize, Store, Load, Reference, Receiver, Field, Index, Collection,
    Integer, Float, String, Boolean, Unary, Binary, ShortCircuit,
    Call, VirtualCall, ExternalCall, BaseInitialize, Allocate, Length, Append, RemoveAt,
    Return, Block, Branch, Loop, Break, Continue, Destroy, Discard,
    // NeuraIR 1.1.
    Convert, CollectionVersion, Fail,
    // NeuraIR 1.2. Projections use a zero-based decimal index in text.
    Tuple, Project, EnumConstruct, EnumTag, EnumProject, ComparisonChain,
    // ScopedValue has local statements followed by a result expression in
    // body. SelectValue evaluates one result region based on its operand.
    ScopedValue, SelectValue,
    // NeuraIR 1.3. Specialization gives structural function values concrete
    // object layouts and rewrites these operations to allocation and dispatch.
    MakeClosure, CallClosure,
    TextLength, TextByteAt, TextSlice, TextFromUtf8, TextEqual, ReinterpretFloat, TrapMessage,
    Nil, ClassHash, ClassText, ClassIs, ClassCast,
    ValueEquals, ValueHash, ValueText,
    // NeuraIR 1.4. Allocate an array or list filled with one value.
    RepeatCollection,
    // NeuraIR 1.7. Materialized into shared storage before specialization.
    ReferencePlace,
    // NeuraIR 1.9 (docs/lang/Concurrency.md). TaskScope is a statement whose
    // body runs inside a task scope: every exit from the body, including
    // return, break, and continue, first waits for the tasks the scope owns.
    // Its symbol is the constant local bound to the scope handle, if any.
    // Spawn starts its operand, a function value that takes no arguments, as
    // a task of the innermost enclosing TaskScope of the same function and
    // yields the uint64 task identity. SchedulerCall asks the NVM scheduler
    // for the operation its text names; the scheduler defines each
    // operation's arguments and result.
    TaskScope, Spawn, SchedulerCall,
    // 64 and 65 are retired and never reused: they were the class hook
    // events HookRead and HookAdmit, which no .nir file holds. The reader
    // refuses both tags (nir_format.cpp).
    // NeuraIR 1.12 (docs/design/Matching030.md, any.hpp). AnyPack has one
    // operand of a type an `any` can hold and yields an `any`. AnyTag
    // yields the uint32 tag of its `any` operand. AnyUnpack yields the
    // value of the node's type from its `any` operand, which is the load of
    // a constant local inside the region that a Branch or SelectValue
    // selects when that local's AnyTag equals the tag of the node's type; a
    // reference is unpacked as the root class.
    AnyPack = 66, AnyTag, AnyUnpack,
    // NeuraIR nir_records_minor (docs/design/Records030.md, Static interface
    // requirements). A call of a static requirement through a type: its
    // symbol is the bodyless static function of an interface, its one type
    // argument the type the call goes through, a type parameter bounded by
    // the interface, and its operands the arguments. Specialization replaces
    // it with a direct call of the implementation; none remains after it.
    ConformanceCall,
    // NeuraIR 1.14 (docs/design/Lifetime030.md, lifetime.hpp). Cleanup is a
    // direct statement of a block: from where it stands to every exit of
    // that block it is registered, and each exit runs its body, or on a
    // return its alternative when that is not empty, last registered first,
    // before the block's task scope is joined. Pending is the value a return
    // carries, read and assigned only in a Cleanup's alternative. Yield is a
    // statement of a function that carries generator.resume; its text is
    // its suspension index, 1 to n.
    Cleanup, Pending, Yield,
    // NeuraIR nir_expressions_minor (docs/design/Expressions030.md, String
    // chains). ConcatText is the text of its two or more string operands in
    // written order, built with one allocation; it may trap (length limit,
    // heap budget) and is never merged, split or reassociated.
    ConcatText = 73,
    // NeuraIR nir_expressions_minor (docs/design/Expressions030.md, typeof).
    // TypeOf yields the parts [int32, string, string] (kind ordinal, name,
    // qualified name) of a type: the dynamic type of its one operand, the
    // load of a constant local, or with no operand the static type in
    // type_arguments[0]. specialize() expands it into existing operations
    // once types are concrete; none reaches conversion.
    TypeOf = 74,
    // docs/design/Reflect030.md. Reflect is a call of a function of the trusted
    // module Std.Reflect.Internal.Intrinsics, named by its text, with the call's
    // operands and type arguments. It exists only inside specialize():
    // prepare_reflection makes it from the call before specialization and
    // expand_reflection replaces it with existing operations after it, so it
    // is never written to .nir and never reaches conversion.
    Reflect = 75,
    // NeuraIR 1.17. Produces an independently owned, private handle to the
    // storage of a live Std.Core.Cell. Its result and operand share a type.
    RetainCellStorage = 76,
    // NeuraIR 1.18. Produces a private handle to the storage of a live class
    // instance that a shared pointer owns, so that destroy through another
    // handle cannot invalidate it. Its result and operand share a type.
    RetainObjectStorage = 77,
    // NeuraIR 1.19. Registers the soft-pointer cell of a shared target with
    // the runtime, which clears the cell when the heap limit would otherwise
    // be exceeded. Its result is its operand.
    RegisterSoftCell = 78
};

// A MakeClosure (or its specialized Allocate) carries the written
// construction form in its text. The empty form is a bare lambda or named
// function; a bare bound value records the receiver form for diagnostics.
inline constexpr std::string_view bound_closure = "$bound";
inline constexpr std::string_view owned_lambda = "$new_func";
// The reason of the trap that ends a match with no arm for the value
// (Types.md, Match). Every value of the subject's type matches an arm, so
// only a forged artifact reaches it. A law's prover decides the trap's
// branch from its own facts, never from this text (law_core.cpp).
inline constexpr std::string_view unmatched_trap_reason = "no match arm matches the value";
// A bare generator expression (docs/design/Lifetime030.md): a capturing one
// that escapes needs `new iterator` (E0479). `new iterator` is owned_lambda.
inline constexpr std::string_view generator_closure = "$iterator";
inline constexpr std::string_view owned_bound = "$new_bound";
inline constexpr std::string_view task_closure = "$task_closure";
inline constexpr std::string_view region_reference = "$region_reference";
inline constexpr std::string_view static_reference = "$static_reference";

// The text of a ValueText that writes a field of a format pattern
// (format_fields): the program did not write the join that takes it.
inline constexpr std::string_view format_field_text = "field";

struct IrNode {
    IrOp op;
    IrType type;
    Span span;
    SymbolId symbol = no_symbol;
    std::string text;
    // Operands are evaluated left to right. Store uses its first operand as a
    // destination. ShortCircuit evaluates its right operand in body lazily.
    // A Loop keeps its condition as its operand, its statements in body, and
    // an optional latch in alternative: the latch runs after the body
    // completes and when the body continues, before the condition is tested
    // again. Convert changes its operand to the node's numeric type. Fail
    // ends the run with the failure its text names.
    std::vector<IrNode> operands;
    std::vector<IrNode> body;
    std::vector<IrNode> alternative;
    std::vector<IrType> type_arguments;
    // NeuraIR 1.9. A poll counts one language operation toward the running
    // task's quantum: on a Loop it is counted each time the back edge is
    // taken, and on a Call, VirtualCall, or CallClosure when the call is
    // made. insert_polls sets it across a program that contains a Spawn.
    bool poll = false;
    // One plus the index in IrProgram::inline_sites of the call that the
    // optimizer inlined this node from, or 0 for a node that was not inlined.
    std::uint32_t inline_site = 0;
};

inline bool explicitly_owned_closure(const IrNode& node) {
    return node.text == owned_lambda || node.text == owned_bound || node.text == task_closure;
}

// A call the optimizer replaced with a copy of the callee's body. `parent`
// is the site of the call itself (one plus its index), or 0 when the call was
// written in `caller`, so the chain of sites gives the original caller chain.
struct IrInlineSite {
    SymbolId callee;
    SymbolId caller;
    Span call;
    std::uint32_t parent = 0;
};

// NeuraIR 1.10. An Initialize with no operand declares a local without a
// value: its slot exists but holds nothing until the first store, and a read
// before that store traps. The local must carry binding.last with deferred
// set (attributes.hpp); the frontend's definite-assignment analysis, not the
// verifier, guarantees that every read follows a store.
inline bool is_deferred_initialize(const IrNode& node) {
    return node.op == IrOp::Initialize && node.operands.empty();
}

struct IrBody {
    SymbolId owner;
    std::vector<IrNode> instructions;
};

struct IrStaticConstant {
    SymbolId field;
    IrNode value;
};

// The directory of the virtual file names of the modules the C import stage
// generates: <c-import>/<header's path>.<Module>.nra. A name starting with '<'
// is synthetic, so no source map takes a directory from it.
inline constexpr std::string_view c_import_directory = "<c-import>";

// What a C import needs linked into the image (ForeignInterop.md): the
// header, the static libraries and object files given with it, the C source
// of wrappers for its static inline functions, and the symbols its
// generated module calls. The source loader fills these; the tool links them.
struct IrNativeUnit {
    std::string header;
    std::vector<std::string> libraries;
    std::string shim;
    std::vector<std::string> symbols;
};

// A linked shared object for the image's NATV section (NIR 1.8).
struct IrNativeLibrary {
    std::string triple;
    std::vector<std::uint8_t> object;
    std::vector<std::string> symbols;

    bool operator==(const IrNativeLibrary&) const = default;
};

// Source-only derivation facts used by the compiler's expansion view and by
// workspace rename. The emitted ordinary functions carry the execution data.
struct DerivedWireMember {
    SymbolId symbol = no_symbol;
    std::string payload_field;
    std::string path;
    std::string wire;
    bool variant{};
    bool pinned{};
};

struct DerivedCodec {
    SymbolId module = no_symbol;
    Span declaration;
    std::optional<Span> close_brace;
    std::string source;
    std::vector<DerivedWireMember> members;
    std::vector<std::pair<std::string, std::string>> schema_imports{};
};

// A file a build writes beside the image (Html030.md, Lowering and
// artifacts): a stylesheet or an asset, by its path relative to the
// directory that holds index.html.
struct IrBundleFile {
    std::string path;
    std::string sha256;
    std::string contents;
};

// A specialized instance of a generic declaration, or a function-value class
// (generic no_symbol) with its signature's types (IrProgram::instances).
struct IrInstance {
    SymbolId instance = no_symbol;
    SymbolId generic = no_symbol;
    std::vector<IrType> arguments;
};

struct IrProgram {
    std::vector<IrSymbol> symbols;
    std::vector<IrBody> bodies;
    // Prepared constants that a downstream compilation can inline on use.
    std::vector<IrStaticConstant> static_constants{};
    // C imports still to link; not part of a .nir file.
    std::vector<IrNativeUnit> native_units{};
    // The linked native library, when the program has C imports.
    std::optional<IrNativeLibrary> native_library{};
    // Calls inlined by the optimizer; empty before optimization and not part
    // of a .nir file, which holds IR as lowered.
    std::vector<IrInlineSite> inline_sites{};
    // Source spans that name a declaration without evaluating it: argument
    // labels and nameof operands (docs/design/Calls030.md). Editor
    // information from lowering, for navigation and rename; not part of a
    // .nir file, and later stages leave it as lowering wrote it.
    std::vector<std::pair<Span, SymbolId>> name_uses{};
    // Set by erase_value_records (value_record.hpp), after which a record
    // is built by Tuple and read by Project; not part of a .nir file.
    bool records_erased = false;
    std::vector<DerivedCodec> derived_codecs{};
    // Transient description requested by neura contracts.
    std::string contracts{};
    // Stylesheets and assets of the program's stylesheet forms and templates,
    // each once, and the stylesheets index.html links, in cascade order. Not
    // part of a .nir file: a build from source writes them.
    std::vector<IrBundleFile> bundle_files{};
    std::vector<std::string> stylesheet_links{};
    // Checked in lowering and on artifact input, then removed before execution.
    std::vector<IrLawRecord> laws{};
    // Each specialized class of the trusted Std.Core.Pointer module and its
    // type argument, the pointee, which the class's own type no longer
    // carries after specialization. Set by specialization; not part of a
    // .nir file, which holds IR as lowered.
    std::vector<std::pair<SymbolId, IrType>> pointer_pointees{};
    // Compile-time specializations lowering made (Comptime.md): they count
    // against the instance limit of generic specialization (E0808). Not
    // part of a .nir file.
    std::size_t comptime_instances = 0;
    // Set by erase_reference_optionals, never written to .nir: the symbols
    // whose declared type was a C? that the pass made one word (its type is
    // now C), ascending. The converter records them as possibly nil in the
    // image's OPTN section.
    std::vector<SymbolId> one_word_optional_symbols{};
    // The symbol count when that pass ran, or no_symbol if it did not: a
    // later symbol, such as one a later pass adds, was not seen by it, and
    // the converter records no nullability for it.
    SymbolId one_word_optional_seen = no_symbol;
    // Each specialized instance of the library's Optional and its written
    // payload type, set by specialization (never written to .nir). Later
    // stages read optionality from here and do not recognise the library
    // declaration themselves.
    std::map<SymbolId, IrType> optional_instances{};
    // Where the program instantiated each instance of a generic declaration
    // and each body specialization copied, at the start of its chain of
    // instantiations. Set by specialization (never written to .nir), read
    // only to report a diagnostic at the program's code.
    std::map<SymbolId, Span> instantiation_sites{};
    // Each specialized instance of a generic class, interface or enum, with
    // the generic declaration it copies and its type arguments, which the
    // instance's own type no longer carries, and each class that holds a
    // function value of one signature, with no generic declaration and the
    // signature's parameter and result types. Set by specialization;
    // reflection keeps an instance of a library-internal declaration or with
    // a library-internal argument out of its universe. Not part of a .nir
    // file.
    std::vector<IrInstance> instances{};
};

// The source loader can supply this trusted library file and retry lowering.
class MissingPrimitiveWrapper : public Diagnostic {
public:
    // diagnostic-code: none: forwards to Diagnostic; each throw site gives the code.
    MissingPrimitiveWrapper(const Span& span, std::string message, std::string path)
        : Diagnostic(span, std::move(message)), path(std::move(path)) {} // diagnostic-code: none: as above

    std::string path;
};

// True when any body of `program` contains a Spawn.
bool has_spawn(const IrProgram& program);
// True when any body of `program` contains a Spawn, a TaskScope, or a
// SchedulerCall: the program needs the checks of Concurrency.md section 5.
bool uses_tasks(const IrProgram& program);
// Marks a poll on every loop and call of a program that contains a Spawn
// (Concurrency.md section 10.2). Does nothing otherwise, and running it again
// changes nothing. Lowering runs it on the linked program, and the build runs
// it again so that a .nir input is treated alike.
void insert_polls(IrProgram& program);

IrProgram lower(const std::vector<ParsedFile>& files);
IrProgram lower(const std::vector<ParsedFile>& files, LinkedImports linked,
                std::size_t proof_fuel = default_proof_fuel, const BuildInputs& build = {});
// For tests only: `probe` is called with each expression lowering lowers,
// before it is lowered (null, the default, for none). A test uses it to
// report a retired form (report_retired_form) at a chosen expression.
void set_lowering_probe_for_testing(void (*probe)(const Expr& expr));
IrProgram builtin_class_ir();
IrProgram builtin_reference_ir(const std::string& name, const Span& span);
void print_ir(std::ostream& output, const IrProgram& program);
// The text form of an operation in the IR listing.
std::string_view ir_op_spelling(IrOp op);

} // namespace neura
