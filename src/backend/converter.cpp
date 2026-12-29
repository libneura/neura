#include "converter.hpp"
#include "util/build_progress.hpp"
#include "cleanup_stack.hpp"
#include "temporary_slots.hpp"

#include "circuit/block_synth.hpp"
#include "circuit/circuit.hpp"
#include "circuit/float_circuit.hpp"
#include "ir-optimization/analysis.hpp"
#include "ir-optimization/nil_proof.hpp"
#include "lift/hints.hpp"
#include "lift/lowered_block.hpp"
#include "lift/proof.hpp"
#include "ir-optimization/optimizer.hpp"
#include "neura-ir/aggregate.hpp"
#include "neura-ir/any.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/tags.hpp"
#include "neura-ir/conversion.hpp"
#include "neura-ir/dispatch.hpp"
#include "neura-ir/float.hpp"
#include "neura-ir/host_binding.hpp"
#include "neura-ir/initialization_order.hpp"
#include "neura-ir/inline_limit.hpp"
#include "neura-ir/integer.hpp"
#include "neura-ir/kernel_signature.hpp"
#include "neura-ir/lifetime.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/scheduler_ops.hpp"
#include "neura-ir/specialize.hpp"
#include "neura-ir/storage.hpp"
#include "neura-ir/pointer_safety.hpp"
#include "neura-ir/task_analysis.hpp"
#include "neura-ir/optional_layout.hpp"
#include "neura-ir/value_layout.hpp"
#include "neura-ir/value_record.hpp"
#include "neura-ir/verifier.hpp"
#include "nvr/format.hpp"
#include "nvr/names.hpp"
#include "nvr/records.hpp"

#include <algorithm>
#include <tuple>
#include <unordered_map>
#include <array>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace neura::backend {
namespace {

// The payload of an instance of the library's Optional, as specialization
// recorded it (IrProgram::optional_instances).
std::optional<IrType> optional_instance_payload(const IrProgram& program, SymbolId symbol) {
    const auto found = program.optional_instances.find(symbol);
    if (found == program.optional_instances.end()) return std::nullopt;
    return found->second;
}

} // namespace

namespace {

using nvr::absent;
using Role = FunctionOrigin::Role;

struct OpenBlock {
    explicit OpenBlock(BlockTables& tables) : synth(tables) {}

    std::uint32_t index = 0;
    BlockSynthesizer synth;
    // Candidates for the block's source location, in order of preference:
    // its first check that can fail, the operation that ends it, and its
    // first statement. A runtime fault in a block comes from one of these.
    std::optional<Span> failure_span;
    std::optional<Span> operation_span;
    std::optional<Span> statement_span;
    // The block's lifted form for its LIFT hint (lift/hints.hpp): every
    // operation recorded in the order it was built, and the condition that
    // chooses between two exits.
    std::vector<lift::ExpressionPtr> schedule;
    lift::ExpressionPtr condition;
    std::size_t exit_when_true = 0;
};

// A virtual call or destruction whose targets depend on the classes the
// program instantiates. Its block is built after every reachable function
// has been converted.
// The variants of Std.Program.ExitCode: each payload-free variant with its
// process status, and Status(int), whose payload is the status.
struct ExitVariants {
    std::vector<std::pair<SymbolId, std::int32_t>> fixed;
    SymbolId status = no_symbol;
};

struct Dispatch {
    std::uint32_t function = 0;
    std::uint32_t block = 0;
    SymbolId static_class = no_symbol;
    // The method, or no_symbol for destruction.
    SymbolId method = no_symbol;
    std::uint32_t tag_slot = 0;
    Operand receiver;
    std::vector<Operand> arguments;
    std::uint32_t result_slot = absent;
    std::uint32_t resume = 0;
    // The call exits of the dispatch block poll (NVR 1.5).
    bool poll = false;
};

constexpr std::uint32_t arithmetic_failure = static_cast<std::uint32_t>(nvr::TrapReason::Arithmetic);
constexpr std::uint32_t bounds_failure = static_cast<std::uint32_t>(nvr::TrapReason::Bounds);
constexpr std::uint32_t program_failure = static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure);
constexpr std::uint32_t dispatch_failure = static_cast<std::uint32_t>(nvr::TrapReason::InvalidDispatch);
constexpr std::uint32_t iteration_failure = static_cast<std::uint32_t>(nvr::TrapReason::ModifiedDuringIteration);

std::uint64_t width_mask(unsigned width) {
    return width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
}

bool is_comparison(const std::string& op) {
    return op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
}

// The positions 0 to count - 1: every word of a value of `count` words.
std::vector<std::size_t> every_word(std::size_t count) {
    std::vector<std::size_t> positions(count);
    for (std::size_t i = 0; i < count; ++i) positions[i] = i;
    return positions;
}

class Converter;

// The value words of a value: one operand for a type that is not a tuple, and
// a tuple's elements' operands in order, nested tuples flattened in place.
using Values = std::vector<Operand>;

class FunctionCompiler {
public:
    FunctionCompiler(Converter& converter, const FunctionOrigin& origin, std::uint32_t index);
    void compile();

private:
    // Blocks.
    std::uint32_t new_block();
    void begin(std::uint32_t index, const Span& span);
    bool open() const { return block_.has_value(); }
    // The open block. Every operation that emits into a block requires one.
    OpenBlock& current();
    void close(std::vector<ExitSpec> exits);
    void jump(std::uint32_t target, bool poll = false);
    void branch(const Operand& condition, std::uint32_t when_true, std::uint32_t when_false);
    std::pair<std::uint32_t, std::uint32_t> branch_on(
        const IrNode& test, std::uint32_t when_true = absent, std::uint32_t when_false = absent);
    void finish();

    // Operands.
    std::uint32_t new_slot(std::uint32_t type);
    // Consecutive slots, one for each type; the first slot is returned.
    std::uint32_t new_slots(const std::vector<std::uint32_t>& types);
    Values slot_values(std::uint32_t first, std::size_t count);
    Operand resolve(const Operand& operand) const;
    Operand slot_operand(std::uint32_t slot) const;
    Operand immediate(std::uint32_t type, std::uint64_t bits) const;
    Operand bits(std::uint32_t type, Word word) const;
    Word lanes(const Operand& operand);
    void spill(Operand& operand);
    // A slot operand, waiting in a home of its own from here on.
    void give_home(Operand& operand);
    void assign(std::uint32_t slot, Operand operand);
    void fail_when(const Signal& condition, std::uint32_t reason, const Span& span);
    void operation_at(const Span& span);
    // LIFT hints: the form of an operand whose lanes the open block already
    // uses, and a result described by `form`, recorded in the block's
    // schedule. A null form leaves the result undescribed.
    lift::ExpressionPtr form_of(const Operand& operand);
    Operand described(Operand result, lift::ExpressionPtr form);
    lift::ExpressionPtr unary_form(std::string op, std::uint32_t type, const Operand& operand);
    lift::ExpressionPtr binary_form(std::string op, std::uint32_t type, const Operand& left, const Operand& right);
    lift::ExpressionPtr convert_form(std::uint32_t type, const Operand& operand);
    // The form of an aggregate hash step, (hash << 5) -~ hash +~ value, on uint32 words.
    lift::ExpressionPtr hash_step_form(const Operand& hash, const Operand& value);

    // Effects that end a block.
    Operand state(nvr::StateOp operation, std::uint32_t immediate, std::vector<Operand> arguments,
                  std::uint32_t result_type, const Span& span, bool receiver_non_nil = false);
    Operand invoke(const FunctionOrigin& callee, std::vector<Operand> arguments, std::uint32_t result_type,
                   const Span& span, bool poll = false);
    // A call whose result is the given words: a tuple's words land in
    // consecutive slots (NVR 1.7). A void result is one void operand.
    Values invoke_values(const FunctionOrigin& callee, std::vector<Operand> arguments,
                         const std::vector<std::uint32_t>& result_types, const Span& span, bool poll = false);
    // The result words of a value of `type`: its words, or the type for a
    // type that is not a tuple.
    std::vector<std::uint32_t> result_types(const IrType& type, const Span& span);
    // One state exit for each word at `positions`, reading a field, global
    // or component at `base` plus the word's position; `types` are the
    // types of all the value's words.
    Values read_words(nvr::StateOp operation, std::uint32_t base, std::vector<Operand> arguments,
                      const std::vector<std::uint32_t>& types, const std::vector<std::size_t>& positions,
                      const Span& span, bool receiver_non_nil = false);
    void write_words(nvr::StateOp operation, std::uint32_t base, std::vector<Operand> prefix, Values words,
                     const Span& span, bool receiver_non_nil = false);
    // An inline value at a one-word runtime boundary: allocated into its
    // heap layout, and read back from it.
    Operand box(const IrType& value, Values words, const Span& span);
    Values unbox(const IrType& value, Operand handle, const Span& span);
    Operand box_words(const IrType& value, const Values& words, std::size_t& cursor, const Span& span);
    // A boxed payload of a recursive enum (docs/Backend.md, "Recursive
    // enums"): the object that holds the payload's words, and those words
    // read back. The words must be in slots already.
    Operand box_payload(const IrType& payload, const Values& words, const Span& span);
    Values unbox_payload(const IrType& payload, Operand handle, const std::vector<std::size_t>& positions,
                         const Span& span);
    // A scheduler operation (NVR 1.5). `target` is the function of a spawn.
    Operand scheduler(nvr::SchedulerOp operation, std::uint32_t target, std::vector<Operand> arguments,
                      std::uint32_t result_type, const Span& span);
    // The exit work of the blocks a function is inside (cleanup_stack.hpp,
    // cleanup_stack.inc). A Region entry holds the token of the region its
    // block allocates in, if any.
    struct ExitWork {
        ExitWorkKind kind;
        // The TaskScope or Cleanup node.
        const IrNode* node = nullptr;
        std::optional<Operand> token{};
    };
    // Emits the work of every entry above `depth`, innermost first, for an
    // exit of kind `edge` written at `span`.
    void leave_scopes(std::size_t depth, const Span& span, ExitEdge edge);
    void exit_work(const ExitWork& entry, const Span& span, ExitEdge edge);
    void release_region(const ExitWork& entry, const Span& span);
    bool has_cleanup(std::size_t depth = 0) const;
    void return_statement(const IrNode& node);
    void return_arms(const IrNode& node, const IrNode& select);
    void return_value(Values value, const IrNode& node);
    Values pending_values(const IrNode& node);
    // Generators: the resume chain at the start of a `$resume` method, and
    // a Yield, which stores its index and returns true.
    void resume_chain();
    void yield_statement(const IrNode& node);
    bool needs_region(const IrNode& node);
    // A block's scope: a Region entry, and above it a TaskScope entry when
    // the block joins tasks. Returns the depth below them, which end_scope
    // takes back to after falling off the block's end.
    std::size_t enter_scope(bool allocate_region, const IrNode* task_scope, const Span& span);
    void end_scope(std::size_t depth, const Span& span);
    void lexical_region(const std::vector<IrNode>& statements, const Span& span, std::size_t from = 0);
    Operand region_token();
    bool has_array_word(const std::vector<std::uint32_t>& types) const;
    bool owns_result(const FunctionOrigin& origin, const std::vector<std::uint32_t>& types) const;

    // Statements and expressions.
    void region(const std::vector<IrNode>& statements, std::size_t from = 0);
    void statement(const IrNode& node);
    void store(const IrNode& node);
    void branch_statement(const IrNode& node);
    void loop(const IrNode& node);
    const IrNode* do_while_condition(const IrNode& node) const;
    void debug_do_while(const IrNode& node, const IrNode& condition);
    void batch_list_run(const IrNode& node, std::uint32_t head, std::uint32_t body, std::uint32_t latch);
    void destroy(const IrNode& node);
    Operand expression(const IrNode& node);
    // The words of a node: `expression` for a node that is not inline.
    Values values(const IrNode& node);
    Values pack_any(const IrNode& node);
    Values unpack_any(const IrNode& node);
    Values reference_cast(const IrNode& node);
    Operand choose(const Operand& condition, const Operand& yes, const Operand& no);
    std::set<SymbolId> deferred_;

    // The words of an inline node at `positions`, in that order. Reading a
    // field, element or global reads only those words.
    Values select(const IrNode& node, const std::vector<std::size_t>& positions);
    // The slots `first` plus each position.
    Values slots_at(std::uint32_t first, const std::vector<std::size_t>& positions);
    std::vector<Values> groups_of(const std::vector<const IrNode*>& nodes);
    std::vector<Values> groups(const std::vector<IrNode>& nodes, std::size_t first = 0);
    static Values flatten(const std::vector<Values>& groups);
    // Operands in evaluation order, a tuple's words in place of the tuple.
    std::vector<Operand> sequence(const std::vector<IrNode>& nodes, std::size_t first = 0);
    bool graph_only(const IrNode& node) const;
    static bool may_isolate(const IrNode& node);
    // The locals that evaluating an operand may store to: by `++` or `--`,
    // or in a statement of an inlined body. A name that the operand itself
    // initializes is there as a precaution: nothing held can read it yet.
    // One walk serves the operand and the operands inside it: `below` has
    // the part of `locals` that belongs to each node with children.
    struct StoredLocal {
        SymbolId symbol;
        // The local's slots, filled in once it has them; they never move.
        std::uint32_t slot = absent;
        std::uint32_t words = 0;
    };
    struct StoredLocals {
        std::vector<StoredLocal> locals;
        std::unordered_map<const IrNode*, std::pair<std::size_t, std::size_t>> below;
        void collect(const IrNode& node);
    };
    // The walk of the outermost operand under evaluation that needed one.
    StoredLocals stored_;
    // Adds the slots of the local's words, when it has any yet.
    void add_slots(StoredLocal& local, std::vector<std::uint32_t>& slots) const;
    Operand integer_literal(const IrNode& node);
    Operand load(const IrNode& node);
    Operand unary(const IrNode& node);
    Operand binary(const IrNode& node);
    Operand isolated_arithmetic(const IrNode& node, Operand left, Operand right, IntegerFormat format);
    Operand short_circuit(const IrNode& node);
    Operand scalar_member(IrOp op, const IrType& type, std::vector<Operand> operands, const Span& span);
    Operand convert(const IrNode& node);
    Operand float_binary(const IrNode& node, Operand left, Operand right);
    FloatFormat float_of(const IrType& type) const;
    Values call(const IrNode& node);
    Values virtual_call(const IrNode& node);
    Values dispatch_call(SymbolId cls, SymbolId method, std::vector<Operand> operands,
                         const std::vector<std::uint32_t>& result_types, const Span& span, bool poll = false,
                         bool receiver_non_nil = false);
    Operand spawn(const IrNode& node, bool handle = true);
    Values scheduler_call(const IrNode& node);
    // The operands of a node that carries one word for each value, evaluated
    // left to right, an inline value boxed.
    std::vector<Operand> boxed_operands(const IrNode& node);
    Operand value_member(IrOp op, const IrType& type, std::vector<Operand> operands, const Span& span,
                         bool compare = false);
    Values external_call(const IrNode& node);
    Values bound_host_call(const IrNode& node);
    Values kernel_call(const IrNode& node);
    Operand allocate(const IrNode& node);
    bool local_object(const IrNode& node) const;
    bool closure_object(const IrNode& node) const;
    void check_borrow_owner(const IrNode& field, const Operand& box);
    void set_borrow_owner(SymbolId box, Operand handle, std::optional<Operand> owner, const Span& span);
    // The words of an enum value: the variant's tag, then its payload words at
    // their pooled positions, and zero or nil in every word it does not use.
    Values aggregate_value(const IrType& type, SymbolId variant, std::vector<Values> fields,
                           std::string_view order, const Span& span);
    // The value of a word that a variant does not use: zero, nil, or the
    // empty text (a text word always names a live entry).
    Operand zero_word(std::uint32_t type, const Span& span);
    Values select_values(const IrNode& node);
    // A select_value stored into a frame slot assigns the slot in each arm.
    bool assigns_in_arms(const IrNode& select, const IrType& destination) const;
    void assign_arms(std::uint32_t slot, const IrNode& select);
    void assign_arm_tree(std::uint32_t slot, const IrNode& select,
                         std::uint32_t join);
    Operand to_index(const Operand& index, const IrType& type, const Span& span);
    Operand receiver_value(const IrNode& node);
    SymbolId module_of(const IrNode& receiver) const;
    SymbolId resolve_global(const IrNode& node);
    IntegerFormat integer_format(const IrType& type, const Span& span) const;

    // Function bodies.
    void compile_function();
    void compile_constructor();
    void compile_destructor();
    void compile_concatenate();
    void compile_char_text();
    void compile_value_member(IrOp op, bool compare = false);
    void compile_boundary();
    void compile_unbox_collection();
    void append_text_bytes(const Operand& buffer, const Operand& text, const Span& span);
    void compile_start();
    void return_standard_status(const IrType& type, const Values& value, const ExitVariants& variants,
                                const Span& span);
    void field_initializers(SymbolId cls);
    void self_parameter(SymbolId cls);
    void parameters(SymbolId function);

    Converter& c_;
    FunctionOrigin origin_;
    std::uint32_t index_;
    nvr::Function function_;
    std::vector<std::optional<Span>> spans_;
    std::optional<OpenBlock> block_;
    std::uint64_t generation_ = 0;
    std::map<SymbolId, std::uint32_t> slots_;
    std::uint32_t self_slot_ = absent;
    SymbolId self_class_ = no_symbol;
    SymbolId receiver_module_ = no_symbol;
    struct LoopTargets {
        // Where `continue` goes: the latch, or the head when there is none.
        std::uint32_t next;
        std::uint32_t exit;
        // `continue` takes the back edge itself and the loop polls there.
        bool poll_on_continue;
        // Exit work open where the loop began.
        std::size_t scopes;
    };
    std::vector<LoopTargets> loops_;
    // Exit work open at the statement being converted, outermost first.
    std::vector<ExitWork> exit_stack_;
    // The returned value while a return runs the exit work it leaves.
    std::optional<PendingSlots> pending_;
    // A generator's `$resume`: the field of its resume index, and the block
    // after each Yield, by index minus one.
    SymbolId resume_field_ = no_symbol;
    std::vector<std::uint32_t> resume_blocks_;
    std::uint32_t result_region_slot_ = absent;
    bool static_initializer_ = false;
    std::vector<std::uint32_t> placeholders_;

    friend class Converter;
};

class Converter : public BlockTables {
public:
    Converter(const IrProgram& program, const ConversionOptions& options)
        : program_(program), options_(options), value_layouts_(program),
          retained_arrays_(retained_view_arrays(program)) {
        if (options.elide_nil_checks) nil_proof_.emplace(program);
    }

    Conversion run();

    const IrProgram& program() const { return program_; }
    bool proves_non_nil(const IrNode& value) const { return nil_proof_ && nil_proof_->proves_non_nil(value); }
    bool proves_check_redundant(const IrNode& branch) const {
        return nil_proof_ && nil_proof_->proves_check_redundant(branch);
    }
    bool has_managed_backing(const IrNode& array) const { return retained_arrays_.contains(&array); }
    bool uses_region(const IrNode& array) const {
        return array.type.kind == TypeKind::Array && !has_managed_backing(array);
    }
    const IrSymbol& symbol(SymbolId id) const { return program_.symbols.at(id); }
    std::string qualified(SymbolId id) const;
    std::string function_name(const FunctionOrigin& origin) const;

    std::uint32_t type_index(const nvr::Type& type);
    std::uint32_t type_of(const IrType& type, const Span& where);
    std::uint32_t scalar(nvr::TypeKind kind, unsigned width = 0) {
        return type_index({kind, static_cast<std::uint8_t>(width), 0});
    }
    const nvr::Type& type(std::uint32_t index) const override { return image_.types.at(index); }
    std::uint32_t constant(std::uint32_t type, std::vector<std::uint8_t> payload) override;
    std::uint32_t text_constant(const std::string& text, const Span& where);
    std::uint32_t layout(SymbolId cls, const Span& where);

    // How a value is stored: the one place that decides it
    // (neura-ir/value_layout.hpp). An inline value is a run of value words
    // wherever it is stored and is boxed where the runtime carries one word;
    // every other value is one word. Every load, store, copy, argument,
    // result, box, comparison and name of a value asks these two functions
    // or the helpers below, which ask them, and never tests the type's kind.
    bool inline_value(const IrType& type) const;
    const ValueLayout& value_layout(const IrType& type, const Span& where);
    // True when `type` is, or holds in an inline value, an array or list
    // whose elements are inline. The runtime builds and reads such a
    // collection element by element as objects, so it cannot cross a host
    // call or a callback unconverted.
    bool holds_collection_of_inline(const IrType& type, const Span& where);
    bool holds_collection_of_inline(const IrType& type, const Span& where, std::set<std::string>& visited);
    // The heap layout of an inline value that crosses a one-word runtime
    // boundary: a channel message, a task result, a host call, a kernel
    // result. The value is otherwise a run of value words (word_types),
    // never an object.
    std::uint32_t box_layout(const IrType& type, const Span& where);
    // The object type of a boxed inline value, and the type that a value of
    // `type` has where the runtime carries one word: boxed when inline.
    std::uint32_t boxed_type(const IrType& value, const Span& where);
    std::uint32_t wire_type(const IrType& type, const Span& where);
    // The NVR types of the value words of `type`.
    std::vector<std::uint32_t> word_types(const IrType& type, const Span& where);
    // The element type of an array or list of `element`s: the element's type,
    // or an aggregate of its words for an inline value of two or more.
    std::uint32_t element_type(const IrType& element, const Span& where);
    std::uint32_t aggregate_type(const std::vector<std::uint32_t>& components, bool class_reference);
    // True when payload `position` of `variant` is one box word: its type
    // holds its own enum by value (ValueLayouts::boxed).
    bool boxed(SymbolId variant, std::size_t position) const { return value_layouts_.boxed(variant, position); }
    // The object type of a boxed payload: one field for each of the
    // payload's value words, a box word among them a reference to another
    // payload box. An enum payload uses the enum's own box layout.
    std::uint32_t payload_box_type(const IrType& payload, const Span& where);
    // The positions among an enum's words of payload `position` of `variant`.
    const std::vector<std::size_t>& payload_words(const IrType& enumeration, SymbolId variant, std::size_t position,
                                                  const Span& where);
    // The fields of an inline value's box: a tuple's elements, an element
    // that is inline being a box of its own, or an enum's words.
    std::vector<IrType> box_fields(const IrType& type, const Span& where);
    std::uint32_t field_index(SymbolId field, const Span& where);
    // Names a function that moves collections of boxed tuples into aggregates.
    FunctionOrigin collection_function(const IrType& collection, const Span& span);
    std::pair<IrType, Span> collection_type(SymbolId id) const { return value_types_.at(id); }
    std::uint32_t global(SymbolId global, const Span& where);
    std::uint32_t graph(nvr::Graph graph) override;
    // The import that an external function is bound to, or nothing when the
    // function has no runtime binding.
    std::optional<std::uint32_t> external_import(SymbolId function, const Span& where);
    // The KERN entry of a kernel-bound function (NVR 1.6).
    std::uint32_t kernel_entry(SymbolId function, const Span& where);
    std::uint32_t kernel_entry(nvr::KernelEntry entry, const Span& where);
    std::uint32_t function(const FunctionOrigin& origin);
    FunctionOrigin constructor(SymbolId cls, SymbolId selected = no_symbol) const;
    FunctionOrigin value_function(IrOp op, const IrType& type, const Span& span, bool compare = false);
    // The function that a one-word boundary calls for `origin`: itself, or a
    // boundary function when it takes or returns an inline value.
    FunctionOrigin boundary_origin(const FunctionOrigin& origin);
    // The names of the value words of a binding named `name`: the name, or for
    // a tuple `name.0`, `name.1.0`, and so on.
    std::vector<std::string> word_names(const std::string& name, const IrType& type);
    std::pair<IrType, Span> value_type(SymbolId id) const { return value_types_.at(id); }

    SymbolId member(SymbolId owner, const std::string& name) const;
    // The member of `scope` named as `declared` is that stands for it. A
    // generic function's specializations are named by the simple names of
    // their type arguments, so one scope can hold several of one name, such
    // as copy<Row> for two classes named Row in different modules.
    SymbolId member_for(SymbolId scope, SymbolId declared) const;
    SymbolId resolve_member(SymbolId concrete, SymbolId declared) const;
    SymbolId implementation(SymbolId cls, SymbolId method) const;
    bool derives(SymbolId cls, SymbolId base) const;
    std::optional<ExitVariants> standard_exit_variants(SymbolId enumeration) const;
    std::uint32_t session_import() {
        const auto index = static_cast<std::uint32_t>(image_.imports.size());
        image_.imports.push_back({"neura.modules.ready", 1, {}, scalar(nvr::TypeKind::Void),
                                  scalar(nvr::TypeKind::Unsigned, 32)});
        return index;
    }
    const nvr::Import& import_at(std::uint32_t index) const { return image_.imports.at(index); }
    const std::vector<IrNode>& body(SymbolId owner) const;
    const std::vector<const IrNode*>& field_initializers(SymbolId cls) const;
    const std::vector<const IrNode*>& reference_fields(SymbolId cls) const;
    bool has_reference_fields() const { return !reference_fields_.empty(); }
    std::optional<std::uint64_t> literal(const IrNode& node, std::uint32_t type);
    // True for a global initializer that becomes an image constant.
    bool constant_initializer(const IrNode& node) const;
    // True for the absent value of a static of an optional type without an
    // initializer, which the static scope keeps: the image holds it, one
    // constant for each word, so no read finds the static pending.
    bool absent_static(SymbolId global, const IrNode& value) const;
    struct Startup {
        const IrNode* node;
        // The module whose members the node refers to through receivers.
        SymbolId module;
    };
    const std::vector<Startup>& startup() const { return startup_; }
    // Position of a variant among its enum's variants. ExitCode.Ok is 0.
    std::uint64_t ordinal(SymbolId variant) const;

    void instantiate(SymbolId cls) { instantiated_.insert(cls); }
    // The image uses tasks or polls, so it carries the TRNS table (NVR 1.5).
    void mark_concurrent() { concurrent_ = true; }
    void add_dispatch(Dispatch dispatch) { dispatches_.push_back(std::move(dispatch)); }
    void set_function(std::uint32_t index, nvr::Function function, std::vector<std::optional<Span>> spans,
                      std::vector<std::uint32_t> placeholders);
    void name_slots(std::uint32_t index, std::vector<std::string> names) { slot_names_[index] = std::move(names); }
    // A record or a `T?` of a record stored at `first` of a place: a
    // placement of the RECD section. Any other type is not recorded.
    void note_record_place(nvr::RecordPlace place, std::uint32_t owner, std::uint32_t first, const IrType& type,
                           const Span& where);
    // Whether the declaration `id` of type `type` may be nil, for the OPTN
    // section: only for a class, interface or `any` type or an optional of
    // one; nothing for any other type.
    std::optional<bool> declared_nullability(SymbolId id, const IrType& type) const;
    void note_receiver(std::uint32_t function, std::uint32_t slot) {
        nullability_.push_back({nvr::NullableKind::Parameter, function, slot, false});
    }
    void note_parameter(std::uint32_t function, std::uint32_t slot, SymbolId parameter) {
        if (const auto nil = declared_nullability(parameter, symbol(parameter).type))
            nullability_.push_back({nvr::NullableKind::Parameter, function, slot, *nil});
    }
    bool lift_hints() const { return options_.lift_hints; }
    bool debug_statements() const { return options_.debug_statements; }
    void add_hint(std::uint32_t function, std::uint32_t block, lift::LiftedForm form) {
        hints_[{function, block}] = std::move(form);
    }
    // A block of the debugger's build that holds only a `break` or
    // `continue`: it does no work, but it is where that statement stops, so
    // jump threading keeps it.
    void keep_stop(std::uint32_t function, std::uint32_t block) { kept_stops_.insert({function, block}); }
    const nvr::Function& converted(std::uint32_t index) const { return image_.functions.at(index); }
    const nvr::Type& type_at(std::uint32_t index) const { return image_.types.at(index); }
    const nvr::Global& global_at(std::uint32_t index) const { return image_.globals.at(index); }
    bool constant_graph(const nvr::Block& block) const {
        return block.inputs.empty() && image_.graphs[block.graph].nodes.empty();
    }
    bool jump_only(const nvr::Block& block) const {
        // Polling changes scheduler state, so keep a block that polls.
        return constant_graph(block) && block.exits.size() == 1 &&
               block.exits.front().kind == nvr::ExitKind::Continue && block.exits.front().assignments.empty() &&
               !block.exits.front().poll;
    }

private:
    void index_program();
    void order_initialization();
    SymbolId file_of(SymbolId id) const;
    FunctionOrigin entry_point() const;
    FunctionOrigin target(const Dispatch& dispatch, SymbolId cls) const;
    void build_dispatch(const Dispatch& dispatch);
    void thread_jumps();
    void remove_unreachable_blocks();
    void lift_hint_section();
    void source_map();
    static bool value_member(Role role);
    void names();
    std::string label(const std::string& file) const;

    const IrProgram& program_;
    ConversionOptions options_;
    ValueLayouts value_layouts_;
    std::set<const IrNode*> retained_arrays_;
    std::optional<optimization::NilProof> nil_proof_;
    std::vector<std::pair<IrType, Span>> value_types_;
    nvr::Image image_;
    std::map<nvr::Type, std::uint32_t, decltype([](const nvr::Type& a, const nvr::Type& b) {
                 return std::tie(a.kind, a.width, a.reference) < std::tie(b.kind, b.width, b.reference);
             })> types_;
    // Byte strings rather than byte vectors as keys: GCC 14 reports a false
    // -Wstringop-overread for ordered comparisons of std::vector<uint8_t>.
    std::map<std::pair<std::uint32_t, std::string>, std::uint32_t> constants_;
    std::map<SymbolId, std::uint32_t> layouts_;
    std::optional<std::uint32_t> empty_root_layout_;
    std::vector<std::pair<IrType, std::uint32_t>> box_layouts_;
    // The flat boxes of tuple payloads of recursive enums: one field per
    // value word, unlike the boundary box of the same tuple (box_layouts_).
    std::vector<std::pair<IrType, std::uint32_t>> payload_boxes_;
    std::map<std::vector<std::uint32_t>, std::uint32_t> aggregates_;
    std::map<std::vector<std::uint32_t>, std::uint32_t> reference_aggregates_;
    // The aggregate element type of each inline element type, and those whose
    // components are being computed or were named before them.
    std::map<std::string, std::uint32_t> element_types_;
    std::set<std::string> building_elements_;
    std::map<std::string, std::uint32_t> reserved_elements_;
    std::map<SymbolId, std::uint32_t> fields_;
    std::map<SymbolId, std::uint32_t> globals_;
    // The RECD section (nvr/records.hpp): each record once, by type
    // identity, after the records it holds, and the places holding one.
    std::map<std::string, std::uint32_t> record_indexes_;
    nvr::RecordDescriptors record_descriptors_;
    std::set<nvr::RecordPlacement> record_placements_;
    std::uint32_t record_descriptor(const IrType& record, const Span& where);
    // A record or a `T?` of one: the record, whether it is the `T?`, and the
    // positions among the value's words of the tag word (for a `T?`) and
    // then of each of the record's words in its order. The pooling of
    // payload words can put a `T?`'s record words out of component order.
    struct RecordShape {
        IrType record;
        bool optional = false;
        std::vector<std::uint32_t> words;
    };
    // The shape of `type`, or nothing for any other type.
    std::optional<RecordShape> record_shape(const IrType& type, const Span& where);
    void record_descriptor_section();
    std::map<std::string, std::uint32_t> graphs_;
    std::map<std::pair<std::string, std::uint32_t>, std::uint32_t> imports_;
    std::map<std::pair<std::string, std::uint32_t>, std::uint32_t> kernels_;
    std::map<FunctionOrigin, std::uint32_t> functions_;
    std::vector<FunctionOrigin> origins_;
    std::size_t next_function_ = 0;
    std::vector<std::vector<std::optional<Span>>> spans_;
    std::vector<std::vector<std::uint32_t>> placeholders_;
    std::map<std::uint32_t, std::vector<std::string>> slot_names_;
    std::vector<nvr::Nullability> nullability_;
    // Lifted forms by (function, block) for the LIFT section.
    std::map<std::pair<std::uint32_t, std::uint32_t>, lift::LiftedForm> hints_;
    std::set<std::pair<std::uint32_t, std::uint32_t>> kept_stops_;

    // Members by owner and name, in symbol order; a name can repeat (member_for).
    std::multimap<std::pair<SymbolId, std::string>, SymbolId> members_;
    // The functions of each class that implement a Convertible<T>
    // conformance, one for each T (member_for).
    std::map<SymbolId, std::vector<SymbolId>> conversions_;
    std::map<SymbolId, std::vector<SymbolId>> constructors_;
    std::map<SymbolId, const std::vector<IrNode>*> bodies_;
    std::map<SymbolId, std::vector<const IrNode*>> field_initializers_;
    std::map<SymbolId, std::vector<const IrNode*>> reference_fields_;
    std::map<SymbolId, const IrNode*> global_initializers_;
    std::vector<Startup> startup_;
    std::set<SymbolId> instantiated_;
    std::vector<Dispatch> dispatches_;
    std::set<SymbolId> callback_symbols_;
    std::vector<nvr::Callback> callbacks_;
    void add_reached_callbacks();
    bool concurrent_ = false;
    void mark_transferable_layouts();
};

// ---------------------------------------------------------------------------
// Converter tables

std::uint32_t Converter::type_index(const nvr::Type& type) {
    auto [it, inserted] = types_.emplace(type, static_cast<std::uint32_t>(image_.types.size()));
    if (inserted) {
        image_.types.push_back(type);
    }
    return it->second;
}

std::optional<ExitVariants> Converter::standard_exit_variants(SymbolId enumeration) const {
    if (enumeration == no_symbol) return std::nullopt;
    const auto& item = symbol(enumeration);
    if (item.kind != SymbolKind::Enum || item.name != "ExitCode" || item.owner == no_symbol) return std::nullopt;
    const auto& program = symbol(item.owner);
    if (program.kind != SymbolKind::Module || program.name != "Program" || program.owner == no_symbol ||
        symbol(program.owner).library_path != "std/program.nra") return std::nullopt;
    // The variants Std.Program.ExitCode may declare, with their fixed process
    // statuses. Status(int) carries its own status and has no entry here.
    struct Named {
        std::string_view name;
        std::int32_t status;
    };
    static constexpr std::array<Named, 13> fixed{{
        {"Ok", 0}, {"Failure", 1}, {"SeriousFailure", 2}, {"CommandNotFound", 127},
        {"IllegalInstruction", 132}, {"Breakpoint", 133}, {"Abort", 134}, {"ArithmeticError", 136},
        {"OutOfMemory", 137}, {"BusError", 138}, {"SegmentationFault", 139}, {"CpuTimeExceeded", 152},
        {"FileSizeExceeded", 153},
    }};
    std::array<SymbolId, fixed.size()> found{};
    found.fill(no_symbol);
    ExitVariants variants;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& value = symbol(id);
        if (value.kind != SymbolKind::Variant || value.owner != enumeration) continue;
        if (value.name == "Status") {
            if (variants.status != no_symbol ||
                value.payload_types != std::vector{IrType{TypeKind::Integer, "int32", no_symbol, {}}})
                return std::nullopt;
            variants.status = id;
            continue;
        }
        const auto position = std::ranges::find(fixed, value.name, &Named::name);
        if (position == fixed.end() || !value.payload_types.empty()) return std::nullopt;
        auto& variant = found[static_cast<std::size_t>(position - fixed.begin())];
        if (variant != no_symbol) return std::nullopt;
        variant = id;
    }
    // Ok, Failure, and Status are required. The named statuses are optional,
    // so a library tree or prebuilt module that predates them still builds.
    if (variants.status == no_symbol || found[0] == no_symbol || found[1] == no_symbol) return std::nullopt;
    for (std::size_t i = 0; i < fixed.size(); ++i)
        if (found[i] != no_symbol) variants.fixed.emplace_back(found[i], fixed[i].status);
    return variants;
}

std::uint32_t Converter::type_of(const IrType& type, const Span& where) {
    // An inline value is a run of value words, never one value.
    if (type.kind != TypeKind::Object && inline_value(type)) throw std::logic_error(describe_shape(program_, type) + " has no single type");
    switch (type.kind) {
    case TypeKind::Void:
        return scalar(nvr::TypeKind::Void);
    case TypeKind::Bool:
        return scalar(nvr::TypeKind::Bool);
    case TypeKind::Char:
        // A character is its code point, one uint32 word (docs/lang/Types.md,
        // Characters): no tier knows the type.
        return scalar(nvr::TypeKind::Unsigned, 32);
    case TypeKind::Integer: {
        const auto format = specified_integer_format(type);
        if (!format) {
            throw Diagnostic(where, type.name == "byte"
                ? "the signedness of 'byte' is not specified; use uint8 or int8"
                : "the width of '" + type.name + "' is not specified; use a sized integer type such as int32")
                .with_code("E0802");
        }
        return scalar(format->is_signed ? nvr::TypeKind::Signed : nvr::TypeKind::Unsigned, format->bits);
    }
    case TypeKind::String:
        return scalar(nvr::TypeKind::Text);
    case TypeKind::Float: {
        const auto format = float_format(type);
        if (!format) {
            throw Diagnostic(where, "'" + type.name + "' is not a floating-point format").with_code("E0802");
        }
        return scalar(*format == bfloat16 ? nvr::TypeKind::BFloat : nvr::TypeKind::Float, format->width());
    }
    case TypeKind::Array:
    case TypeKind::List: {
        const auto element = element_type(type.arguments.front(), where);
        return type_index({type.kind == TypeKind::Array ? nvr::TypeKind::Array : nvr::TypeKind::List, 0, element});
    }
    case TypeKind::Object:
        // A scalar-only module can have an any without declaring a class.
        // Its inactive reference still has an object type in the image.
        if (type.symbol == no_symbol && type.name == "class") {
            if (!empty_root_layout_) {
                empty_root_layout_ = static_cast<std::uint32_t>(image_.layouts.size());
                image_.layouts.push_back({absent, {}, {}});
            }
            return type_index({nvr::TypeKind::Object, 0, *empty_root_layout_});
        }
        // A boxed payload's word refers to the object that holds its words.
        if (const auto* payload = boxed_payload(type)) return payload_box_type(*payload, where);
        if (!type.arguments.empty() || !symbol(type.symbol).generics.empty()) {
            throw Diagnostic(where, "generic class '" + symbol(type.symbol).name +
                                        "' is not supported: IRtoNeuronConversion does not specialize generics")
                .with_code("E0801");
        }
        return type_index({nvr::TypeKind::Object, 0, layout(type.symbol, where)});
    case TypeKind::Enum:
        // A fieldless enum is its variant ordinal (Types.md, Enums); one
        // with payloads is inline.
        return scalar(nvr::TypeKind::Unsigned, 32);
    case TypeKind::TypeParameter:
        throw Diagnostic(where, "type parameter '" + type.name +
                                    "' is not supported: IRtoNeuronConversion does not specialize generics")
            .with_code("E0801");
    case TypeKind::Any:
    case TypeKind::Tuple:
    case TypeKind::Table:
    case TypeKind::Record:
    case TypeKind::Module:
    case TypeKind::ModuleHandle:
    case TypeKind::Callable:
        break;
    }
    throw Diagnostic(where, "'" + type.name + "' is not a value type").with_code("E0802");
}

std::uint32_t Converter::constant(std::uint32_t type, std::vector<std::uint8_t> payload) {
    auto key = std::make_pair(type, std::string(payload.begin(), payload.end()));
    auto [it, inserted] = constants_.emplace(std::move(key), static_cast<std::uint32_t>(image_.constants.size()));
    if (inserted) {
        image_.constants.push_back({type, std::move(payload)});
    }
    return it->second;
}

std::uint32_t Converter::text_constant(const std::string& text, const Span& where) {
    if (!nvr::valid_utf8(text)) {
        throw Diagnostic(where, "string literal is not valid UTF-8").with_code("E0807");
    }
    return constant(scalar(nvr::TypeKind::Text), std::vector<std::uint8_t>(text.begin(), text.end()));
}

std::uint32_t Converter::layout(SymbolId cls, const Span& where) {
    if (const auto it = layouts_.find(cls); it != layouts_.end()) {
        return it->second;
    }
    const auto& item = symbol(cls);
    if (!item.generics.empty()) {
        throw Diagnostic(where, "generic class '" + item.name +
                                    "' is not supported: IRtoNeuronConversion does not specialize generics")
            .with_code("E0801");
    }
    // Reserve the index first: a field may refer to its own class.
    const auto index = static_cast<std::uint32_t>(image_.layouts.size());
    layouts_.emplace(cls, index);
    image_.layouts.emplace_back();
    nvr::Layout result;
    // A payload enum is its words, boxed by box_layout; a fieldless one is
    // its ordinal.
    if (item.kind == SymbolKind::Enum) throw std::logic_error("an enum has no object layout: " + item.name);
    if (item.base != no_symbol) {
        result.parent = layout(item.base, where);
        result.fields = image_.layouts[result.parent].fields;
    }
    for (const auto& interface : item.interfaces)
        result.interfaces.push_back(layout(interface.symbol, where));
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& field = program_.symbols[id];
        // An interface's fields are property requirements, without storage
        // (docs/design/Records030.md).
        if (field.owner == cls && field.kind == SymbolKind::Field && item.kind != SymbolKind::Interface) {
            fields_[id] = static_cast<std::uint32_t>(result.fields.size());
            // A field that is a tuple is several consecutive fields.
            for (const auto word : word_types(field.type, field.span)) result.fields.push_back(word);
        }
    }
    image_.layouts[index] = std::move(result);
    return index;
}

bool Converter::inline_value(const IrType& type) const {
    return value_layouts_.inline_value(type);
}

const ValueLayout& Converter::value_layout(const IrType& type, const Span& where) {
    // A conversion route that does not run check_inline_limit still never
    // builds a layout over the limit.
    if (inline_value(type) && value_layouts_.value_words(type) > max_inline_words)
        throw inline_limit_diagnostic(program_, type, where);
    return value_layouts_.layout(type, where);
}

std::vector<IrType> Converter::box_fields(const IrType& type, const Span& where) {
    const auto& layout = value_layout(type, where);
    return layout.form == ValueLayout::Form::Tuple ? layout.parts : layout.words;
}

const std::vector<std::size_t>& Converter::payload_words(const IrType& enumeration, SymbolId variant,
                                                         std::size_t position, const Span& where) {
    const auto& layout = value_layout(enumeration, where);
    const auto found = std::ranges::find(layout.variants, variant);
    if (layout.form != ValueLayout::Form::Enum || found == layout.variants.end())
        throw std::logic_error("a payload of a variant that is not the enum's");
    return layout.payloads.at(static_cast<std::size_t>(found - layout.variants.begin())).at(position);
}

bool Converter::holds_collection_of_inline(const IrType& type, const Span& where) {
    std::set<std::string> visited;
    return holds_collection_of_inline(type, where, visited);
}

bool Converter::holds_collection_of_inline(const IrType& type, const Span& where, std::set<std::string>& visited) {
    if (inline_value(type)) {
        // A recursive enum holds itself through a boxed payload; what the
        // payload holds is already being asked about.
        if (!visited.insert(type_identity(type)).second) return false;
        const auto parts = value_layout(type, where).parts;
        return std::ranges::any_of(parts, [&](const IrType& part) {
            return holds_collection_of_inline(part, where, visited);
        });
    }
    if (type.kind != TypeKind::Array && type.kind != TypeKind::List) return false;
    const auto& element = type.arguments.front();
    return inline_value(element) || holds_collection_of_inline(element, where, visited);
}

std::uint32_t Converter::box_layout(const IrType& type, const Span& where) {
    const auto existing = std::ranges::find(box_layouts_, type, &std::pair<IrType, std::uint32_t>::first);
    if (existing != box_layouts_.end()) return existing->second;
    const auto parts = box_fields(type, where);
    const auto index = static_cast<std::uint32_t>(image_.layouts.size());
    box_layouts_.emplace_back(type, index);
    image_.layouts.emplace_back();
    nvr::Layout result;
    // One field for each element, an element that is inline being a box of
    // its own, or for each word of an enum.
    for (const auto& field : parts)
        result.fields.push_back(is_aggregate(type) && inline_value(field) ? boxed_type(field, where) : type_of(field, where));
    image_.layouts[index] = std::move(result);
    return index;
}

std::uint32_t Converter::boxed_type(const IrType& value, const Span& where) {
    return type_index({nvr::TypeKind::Object, 0, box_layout(value, where)});
}

std::uint32_t Converter::payload_box_type(const IrType& payload, const Span& where) {
    // An enum's box layout is already one field per value word.
    if (!is_aggregate(payload)) return boxed_type(payload, where);
    const auto existing = std::ranges::find(payload_boxes_, payload, &std::pair<IrType, std::uint32_t>::first);
    if (existing != payload_boxes_.end()) return type_index({nvr::TypeKind::Object, 0, existing->second});
    // Reserve the index first: a field may be a box word of this payload.
    const auto words = value_layout(payload, where).words;
    const auto index = static_cast<std::uint32_t>(image_.layouts.size());
    payload_boxes_.emplace_back(payload, index);
    image_.layouts.emplace_back();
    nvr::Layout result;
    for (const auto& word : words) result.fields.push_back(type_of(word, where));
    image_.layouts[index] = std::move(result);
    return type_index({nvr::TypeKind::Object, 0, index});
}

std::uint32_t Converter::wire_type(const IrType& type, const Span& where) {
    if (inline_value(type)) return boxed_type(type, where);
    // The runtime builds a collection of inline values with each element boxed.
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && inline_value(type.arguments.front()))
        return type_index({type.kind == TypeKind::Array ? nvr::TypeKind::Array : nvr::TypeKind::List, 0,
                           boxed_type(type.arguments.front(), where)});
    return type_of(type, where);
}

FunctionOrigin Converter::collection_function(const IrType& collection, const Span& span) {
    using Entry = std::pair<IrType, Span>;
    const auto found = std::ranges::find(value_types_, collection, &Entry::first);
    const auto id = static_cast<SymbolId>(found - value_types_.begin());
    if (found == value_types_.end()) value_types_.emplace_back(collection, span);
    return {Role::UnboxCollection, id, no_symbol};
}

std::vector<std::uint32_t> Converter::word_types(const IrType& type, const Span& where) {
    std::vector<std::uint32_t> result;
    for (const auto& word : value_layout(type, where).words) result.push_back(type_of(word, where));
    return result;
}

std::optional<Converter::RecordShape> Converter::record_shape(const IrType& type, const Span& where) {
    if (type.kind == TypeKind::Record) {
        RecordShape shape{type, false, {}};
        for (std::size_t i = 0; i < value_layout(type, where).size(); ++i)
            shape.words.push_back(static_cast<std::uint32_t>(i));
        return shape;
    }
    if (type.kind != TypeKind::Enum || type.symbol >= program_.symbols.size()) return std::nullopt;
    const auto payload = library_optional_payload(program_, type.symbol);
    if (!payload || payload->kind != TypeKind::Record) return std::nullopt;
    const auto& layout = value_layout(type, where);
    const auto& record = value_layout(*payload, where);
    if (layout.form != ValueLayout::Form::Enum || layout.size() != record.size() + 1) return std::nullopt;
    // The tag is word 0; the one variant with a payload holds the record,
    // whose words are pooled by type (value_layout.hpp), so a record whose
    // components repeat a word type apart is not in component order.
    RecordShape shape{*payload, true, {0}};
    for (std::size_t v = 0; v < layout.variants.size(); ++v) {
        if (layout.payloads[v].empty()) continue;
        if (shape.words.size() != 1 || layout.payloads[v].size() != 1) return std::nullopt;
        for (const auto at : layout.payloads[v].front()) shape.words.push_back(static_cast<std::uint32_t>(at));
    }
    if (shape.words.size() != record.size() + 1) return std::nullopt;
    // A boxed payload is one reference word, not the record's words.
    for (std::size_t k = 0; k < record.size(); ++k)
        if (type_of(layout.words[shape.words[k + 1]], where) != type_of(record.words[k], where)) return std::nullopt;
    return shape;
}

std::uint32_t Converter::record_descriptor(const IrType& record, const Span& where) {
    auto key = type_identity(record);
    if (const auto found = record_indexes_.find(key); found != record_indexes_.end()) return found->second;
    nvr::RecordDescriptor descriptor;
    descriptor.name = describe_shape(program_, record);
    const auto fields = record_fields(program_, record.symbol);
    const auto types = record_component_types(program_, record);
    for (std::size_t i = 0; i < fields.size() && i < types.size(); ++i) {
        nvr::RecordComponent component;
        component.name = symbol(fields[i]).name;
        if (const auto shape = record_shape(types[i], where)) {
            component.record = record_descriptor(shape->record, where);
            if (shape->optional) {
                component.kind = nvr::RecordComponentKind::OptionalRecord;
                component.types.push_back(scalar(nvr::TypeKind::Unsigned, 32));
                component.words = shape->words;
            } else {
                component.kind = nvr::RecordComponentKind::Record;
            }
        } else {
            component.types = word_types(types[i], where);
        }
        descriptor.components.push_back(std::move(component));
    }
    const auto index = static_cast<std::uint32_t>(record_descriptors_.records.size());
    record_descriptors_.records.push_back(std::move(descriptor));
    record_indexes_.emplace(std::move(key), index);
    if (nvr::record_word_types(record_descriptors_, index) != word_types(record, where))
        throw std::logic_error("the descriptor of record " + describe_shape(program_, record) +
                               " does not match its words");
    return index;
}

void Converter::note_record_place(nvr::RecordPlace place, std::uint32_t owner, std::uint32_t first,
                                  const IrType& type, const Span& where) {
    const auto shape = record_shape(type, where);
    if (!shape || shape->words.empty()) return;
    std::vector<std::uint32_t> words;
    for (const auto at : shape->words) words.push_back(first + at);
    record_placements_.insert({place, owner, std::move(words), record_descriptor(shape->record, where), shape->optional});
}

// The RECD section, when the image holds a record anywhere: the fields of
// every class layout and the globals; the slots and elements were noted as
// their functions and element types were built.
void Converter::record_descriptor_section() {
    for (const auto& [cls, layout] : layouts_) {
        for (auto scope = cls; scope != no_symbol; scope = symbol(scope).base) {
            for (const auto& [field, index] : fields_) {
                if (symbol(field).owner != scope) continue;
                note_record_place(nvr::RecordPlace::Field, layout, index, symbol(field).type, symbol(field).span);
            }
        }
    }
    for (const auto& [global, index] : globals_)
        note_record_place(nvr::RecordPlace::Global, 0, index, symbol(global).type, symbol(global).span);
    if (record_placements_.empty()) return;
    // Two bindings of one slot run describe it once: the first placement
    // that names a word of a place keeps it.
    std::map<std::pair<nvr::RecordPlace, std::uint32_t>, std::set<std::uint32_t>> taken;
    for (const auto& placement : record_placements_) {
        auto& words = taken[{placement.place, placement.owner}];
        if (std::ranges::any_of(placement.words, [&](std::uint32_t at) { return words.contains(at); })) continue;
        words.insert(placement.words.begin(), placement.words.end());
        record_descriptors_.placements.push_back(placement);
    }
    image_.other_sections.push_back(nvr::encode_record_descriptors(record_descriptors_));
}

std::uint32_t Converter::aggregate_type(const std::vector<std::uint32_t>& components, bool class_reference) {
    // Keep the debugger name of a stored reference separate from a tuple of
    // the same physical shape. Both use the same inline operations.
    auto& aggregates = class_reference ? reference_aggregates_ : aggregates_;
    const auto found = aggregates.find(components);
    std::uint32_t layout_index = 0;
    if (found == aggregates.end()) {
        layout_index = static_cast<std::uint32_t>(image_.layouts.size());
        image_.layouts.push_back({absent, components, {}});
        aggregates.emplace(components, layout_index);
    } else {
        layout_index = found->second;
    }
    return type_index({nvr::TypeKind::Aggregate, 0, layout_index});
}

std::uint32_t Converter::element_type(const IrType& element, const Span& where) {
    if (!inline_value(element)) return type_of(element, where);
    // An inline value of one word is that word; two or more are an aggregate.
    if (value_layout(element, where).size() == 1) return type_of(value_layout(element, where).words.front(), where);
    auto key = type_identity(element);
    if (const auto found = element_types_.find(key); found != element_types_.end()) return found->second;
    if (!building_elements_.insert(key).second) {
        // A component is a collection of this element, as in an enum with a
        // payload List<Node>: the aggregate is named before its components
        // are known, and they are filled in below.
        const auto layout_index = static_cast<std::uint32_t>(image_.layouts.size());
        image_.layouts.push_back({absent, {}, {}});
        const auto type = type_index({nvr::TypeKind::Aggregate, 0, layout_index});
        reserved_elements_.emplace(key, layout_index);
        element_types_.emplace(std::move(key), type);
        return type;
    }
    const auto components = word_types(element, where);
    building_elements_.erase(key);
    // A record's elements have an aggregate of their own, which its
    // descriptor names; a tuple of the same words shares another.
    if (record_shape(element, where) && !reserved_elements_.contains(key)) {
        const auto layout_index = static_cast<std::uint32_t>(image_.layouts.size());
        image_.layouts.push_back({absent, components, {}});
        const auto type = type_index({nvr::TypeKind::Aggregate, 0, layout_index});
        element_types_.emplace(std::move(key), type);
        note_record_place(nvr::RecordPlace::Element, type, 0, element, where);
        return type;
    }
    if (const auto reserved = reserved_elements_.find(key); reserved != reserved_elements_.end()) {
        image_.layouts[reserved->second].fields = components;
        const auto type = element_types_.at(key);
        // A record's aggregate stays its own, as above.
        if (record_shape(element, where)) {
            note_record_place(nvr::RecordPlace::Element, type, 0, element, where);
        } else {
            aggregates_.emplace(components, reserved->second);
        }
        return type;
    }
    const auto type = aggregate_type(components, element.kind == TypeKind::Object);
    element_types_.emplace(std::move(key), type);
    return type;
}

std::uint32_t Converter::field_index(SymbolId field, const Span& where) {
    layout(symbol(field).owner, where);
    return fields_.at(field);
}

std::uint64_t Converter::ordinal(SymbolId variant) const {
    return enum_ordinal(program_, variant);
}

std::optional<std::uint64_t> Converter::literal(const IrNode& node, std::uint32_t type) {
    const auto& t = image_.types[type];
    switch (node.op) {
    case IrOp::Nil:
        return 0;
    case IrOp::Boolean:
        return node.text == "true" ? 1 : 0;
    case IrOp::Integer: {
        const auto value = parse_integer_literal(node.text);
        if (!value) {
            throw Diagnostic(node.span, "malformed integer literal '" + node.text + "'").with_code("E0807");
        }
        const auto bits = value->negative ? std::uint64_t{0} - value->magnitude : value->magnitude;
        return bits & width_mask(t.width);
    }
    case IrOp::Reference:
        if (node.symbol != no_symbol && symbol(node.symbol).kind == SymbolKind::Variant) {
            return ordinal(node.symbol);
        }
        return std::nullopt;
    case IrOp::Float: {
        const auto parsed = parse_float_literal(node.text, float_format(node.type).value());
        if (parsed.error) {
            throw Diagnostic(node.span, "float literal '" + node.text + "' does not fit " + node.type.name)
                .with_code("E0807");
        }
        return parsed.bits;
    }
    default:
        return std::nullopt;
    }
}

std::uint32_t Converter::global(SymbolId id, const Span& where) {
    if (const auto it = globals_.find(id); it != globals_.end()) {
        return it->second;
    }
    const auto& item = symbol(id);
    // A tuple global is one global for each value word, consecutively.
    const auto words = word_types(item.type, item.span);
    nvr::Global result;
    result.type = words.front();
    const auto init = global_initializers_.find(id);
    // The words aggregate_value gives a variant without a payload: its
    // ordinal, then the zero of each other word.
    std::vector<std::uint32_t> absent_words;
    if (init != global_initializers_.end() && absent_static(id, *init->second)) {
        const auto& absent_value = *init->second;
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto t = image_.types[words[i]];
            if (i == 0) absent_words.push_back(constant(words[i], immediate_payload(t, ordinal(absent_value.symbol))));
            else if (t.kind == nvr::TypeKind::Text) absent_words.push_back(text_constant("", absent_value.span));
            else if (t.kind == nvr::TypeKind::Array || t.kind == nvr::TypeKind::List)
                absent_words.push_back(constant(words[i], {}));
            else absent_words.push_back(constant(words[i], immediate_payload(t, 0)));
        }
    }
    if (init == global_initializers_.end()) {
        if (item.owner == no_symbol || !is_static_scope(symbol(item.owner)))
            throw Diagnostic(where, "global '" + item.name + "' has no initializer").with_code("E0899");
    } else if (!absent_words.empty()) {
        result.initializer = absent_words.front();
    } else if (words.size() == 1) {
        const auto& node = *init->second;
        if (node.op == IrOp::String) {
            result.initializer = text_constant(node.text, node.span);
        } else if (constant_initializer(node)) {
            const auto bits = literal(node, result.type);
            const auto& t = image_.types[result.type];
            result.initializer = constant(result.type, immediate_payload(t, bits.value()));
        }
    }
    // The IR assigns other globals during startup or through a class guard.
    const auto index = static_cast<std::uint32_t>(image_.globals.size());
    image_.globals.push_back(result);
    for (std::size_t i = 1; i < words.size(); ++i)
        image_.globals.push_back({words[i], absent_words.empty() ? absent : absent_words[i]});
    globals_.emplace(id, index);
    return index;
}

std::uint32_t Converter::graph(nvr::Graph graph) {
    // Deduplicate by encoding, so that blocks with identical circuits share
    // one graph record.
    std::string key;
    const auto push = [&](std::uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            key.push_back(static_cast<char>(static_cast<std::uint8_t>(value >> (8 * i))));
        }
    };
    push(graph.input_lanes);
    push(graph.nodes.size());
    for (const auto& node : graph.nodes) {
        push(static_cast<std::uint64_t>(node.activation));
        push(static_cast<std::uint64_t>(node.bias));
        push(node.edges.size());
        for (const auto& edge : node.edges) {
            push(edge.source);
            push(static_cast<std::uint64_t>(edge.weight));
        }
    }
    push(graph.outputs.size());
    for (auto output : graph.outputs) {
        push(output);
    }
    auto [it, inserted] = graphs_.emplace(std::move(key), static_cast<std::uint32_t>(image_.graphs.size()));
    if (inserted) {
        image_.graphs.push_back(std::move(graph));
    }
    return it->second;
}

std::optional<std::uint32_t> Converter::external_import(SymbolId function, const Span& where) {
    // A standard library host binding and the service it names. It takes its
    // declared parameters, succeeds with the Ok payload or no value, and fails
    // with a uint32 code (docs/runtime/NVM.md, Host calls).
    const auto& item = symbol(function);
    if (!host_import(item)) return std::nullopt;
    // A starting binding's service answers with the T of its Started<T>
    // (NeuraIR 1.20); any other binding's with its Ok payload.
    const bool started = started_binding(item);
    const auto started_value = started ? std::optional(started_success(program_, item)) : std::nullopt;
    const auto success_payloads = started
        ? (started_value->kind == TypeKind::Void ? std::vector<IrType>{} : std::vector<IrType>{*started_value})
        : symbol(host_variants(program_, item.type).value().success).payload_types;
    // The runtime builds and reads a host collection element by element, as
    // objects; a collection of tuples would need its elements converted.
    if (std::ranges::any_of(item.parameters, [&](SymbolId parameter) {
            return holds_collection_of_inline(symbol(parameter).type, where);
        }) || std::ranges::any_of(success_payloads,
                                  [&](const IrType& type) { return holds_collection_of_inline(type, where); }))
        throw Diagnostic(where, "a collection of tuples cannot cross the host call '" + item.host_binding->name +
                                    "': IRtoNeuronConversion does not convert its elements")
            .with_code("E0801");
    nvr::Import import;
    import.name = item.host_binding->name;
    import.interface_version = item.host_binding->version;
    for (const auto parameter : item.parameters) {
        import.parameter_types.push_back(wire_type(symbol(parameter).type, where));
    }
    const auto& payload = success_payloads;
    // The host sees one word for each parameter and for the result: a tuple is boxed.
    import.success_type = payload.empty() ? scalar(nvr::TypeKind::Void) : wire_type(payload.front(), where);
    import.error_type = scalar(nvr::TypeKind::Unsigned, 32);
    const auto key = std::pair{import.name, import.interface_version};
    if (const auto found = imports_.find(key); found != imports_.end()) {
        if (image_.imports[found->second] != import)
            throw Diagnostic(where, "conflicting signatures for host service '" + import.name + "'").with_code("E0806");
        return found->second;
    }
    const auto index = static_cast<std::uint32_t>(image_.imports.size());
    image_.imports.push_back(std::move(import));
    imports_.emplace(key, index);
    return index;
}

std::uint32_t Converter::kernel_entry(SymbolId function, const Span& where) {
    // A kernel call is a state operation on its KERN entry: the kernel's
    // name and ABI version with the Neura signature, which lowering checked
    // against the kernel table (docs/runtime/Kernels.md).
    const auto& item = symbol(function);
    const auto binding = kernel_binding(item).value();
    nvr::KernelEntry entry;
    entry.name = binding.first;
    entry.abi_version = binding.second;
    for (const auto parameter : item.parameters) {
        entry.parameter_types.push_back(wire_type(symbol(parameter).type, where));
    }
    entry.result_type = wire_type(item.type, where);
    return kernel_entry(std::move(entry), where);
}

std::uint32_t Converter::kernel_entry(nvr::KernelEntry entry, const Span& where) {
    const auto key = std::pair{entry.name, entry.abi_version};
    if (const auto found = kernels_.find(key); found != kernels_.end()) {
        if (image_.kernels[found->second] != entry)
            throw Diagnostic(where, "conflicting signatures for kernel '" + entry.name + "'").with_code("E0899");
        return found->second;
    }
    const auto index = static_cast<std::uint32_t>(image_.kernels.size());
    image_.kernels.push_back(std::move(entry));
    kernels_.emplace(key, index);
    return index;
}

FunctionOrigin Converter::value_function(IrOp op, const IrType& type, const Span& span, bool compare) {
    using Entry = std::pair<IrType, Span>;
    const auto found = std::ranges::find(value_types_, type, &Entry::first);
    const auto id = static_cast<SymbolId>(found - value_types_.begin());
    if (found == value_types_.end()) value_types_.emplace_back(type, span);
    const auto role = op == IrOp::ValueEquals ? (compare ? Role::ValueCompare : Role::ValueEquals) :
        op == IrOp::ValueHash ? Role::ValueHash : Role::ValueText;
    return {role, id, no_symbol};
}

FunctionOrigin Converter::boundary_origin(const FunctionOrigin& origin) {
    if (origin.role != Role::Function || origin.symbol >= program_.symbols.size()) return origin;
    const auto& item = symbol(origin.symbol);
    const bool boxed = inline_value(item.type) ||
        std::ranges::any_of(item.parameters, [&](SymbolId parameter) { return inline_value(symbol(parameter).type); });
    return boxed ? FunctionOrigin{Role::Boundary, origin.symbol, origin.receiver} : origin;
}

std::vector<std::string> Converter::word_names(const std::string& name, const IrType& type) {
    std::vector<std::string> names;
    const auto& layout = value_layout(type, Span{});
    for (std::size_t i = 0; i < layout.suffixes.size(); ++i) {
        names.push_back(name + layout.suffixes[i]);
        // A `char` word is a uint32 in the image; the marker lets the
        // debugger show it as a character (docs/runtime/NVR.md, Names).
        if (i >= layout.words.size()) continue;
        if (layout.characters[i]) names.back() += nvr::char_name_marker;
        // An array or list of characters, nested or not.
        // A single word may be stored as its handle: the binding's type says
        // what it holds.
        const auto* element = layout.suffixes.size() == 1 ? &type : &layout.words[i];
        const auto* const word = element;
        while ((element->kind == TypeKind::Array || element->kind == TypeKind::List) && !element->arguments.empty())
            element = &element->arguments.front();
        if (element == word) continue;
        if (element->kind == TypeKind::Char) {
            names.back() += nvr::char_elements_marker;
        } else if (inline_value(*element)) {
            // A tuple element: the positions of its char words.
            std::string positions;
            const auto& characters = value_layout(*element, Span{}).characters;
            for (std::size_t w = 0; w < characters.size(); ++w)
                if (characters[w]) positions += (positions.empty() ? "" : ",") + std::to_string(w);
            if (!positions.empty()) names.back() += std::string(nvr::char_elements_marker) + "@" + positions;
        }
    }
    return names;
}

std::uint32_t Converter::function(const FunctionOrigin& origin) {
    auto [it, inserted] = functions_.emplace(origin, static_cast<std::uint32_t>(origins_.size()));
    if (inserted) {
        origins_.push_back(origin);
        image_.functions.emplace_back();
        spans_.emplace_back();
        placeholders_.emplace_back();
    }
    return it->second;
}

void Converter::set_function(std::uint32_t index, nvr::Function function, std::vector<std::optional<Span>> spans,
                             std::vector<std::uint32_t> placeholders) {
    image_.functions[index] = std::move(function);
    spans_[index] = std::move(spans);
    placeholders_[index] = std::move(placeholders);
}

SymbolId Converter::member(SymbolId owner, const std::string& name) const {
    const auto it = members_.find({owner, name});
    return it == members_.end() ? no_symbol : it->second;
}

SymbolId Converter::member_for(SymbolId scope, SymbolId declared) const {
    // A conversion (neura-ir/conversion.hpp): the alternative of the
    // scope's `convert` with the declared result type, or none, so that the
    // walk goes on to the base class.
    if (const auto group = conversions_.find(scope);
        group != conversions_.end() && conversion_member(program_, declared)) {
        for (const auto id : group->second)
            if (symbol(id).type == symbol(declared).type) return id;
        return no_symbol;
    }
    const auto [first, last] = members_.equal_range({scope, symbol(declared).name});
    // Only the members the call may run (neura-ir/dispatch.hpp): a private
    // declared member runs itself, and no call selects a private namesake.
    std::vector<SymbolId> candidates;
    for (auto it = first; it != last; ++it)
        if (may_select(program_, declared, it->second)) candidates.push_back(it->second);
    if (candidates.empty()) return no_symbol;
    if (candidates.size() == 1) return candidates.front();
    // Several members share the name: the declared one itself, then the one
    // that overrides it, then the one with its signature.
    for (const auto candidate : candidates)
        if (candidate == declared) return declared;
    for (const auto candidate : candidates)
        for (auto base = symbol(candidate).overrides; base != no_symbol; base = symbol(base).overrides)
            if (base == declared) return candidate;
    const auto signature = [&](SymbolId id) {
        std::vector<IrType> types{symbol(id).type};
        for (const auto parameter : symbol(id).parameters) types.push_back(symbol(parameter).type);
        return types;
    };
    const auto wanted = signature(declared);
    for (const auto candidate : candidates)
        if (signature(candidate) == wanted) return candidate;
    return candidates.front();
}

FunctionOrigin Converter::constructor(SymbolId cls, SymbolId selected) const {
    if (selected == no_symbol) {
        if (const auto group = constructors_.find(cls); group != constructors_.end()) {
            const auto& candidates = group->second;
            const auto zero_argument = std::ranges::find_if(candidates, [&](SymbolId candidate) {
                return symbol(candidate).parameters.empty();
            });
            if (zero_argument != candidates.end()) selected = *zero_argument;
        }
    }
    return {Role::Constructor, cls, selected};
}

SymbolId Converter::resolve_member(SymbolId concrete, SymbolId declared) const {
    for (auto scope = concrete; scope != no_symbol; scope = symbol(scope).base) {
        if (const auto found = member_for(scope, declared); found != no_symbol) {
            return found;
        }
    }
    return declared;
}

SymbolId Converter::implementation(SymbolId cls, SymbolId method) const {
    const auto& name = symbol(method).name;
    for (auto scope = cls; scope != no_symbol; scope = symbol(scope).base) {
        const auto found = member_for(scope, method);
        if (found != no_symbol && symbol(found).kind == SymbolKind::Function && symbol(found).has_body) {
            return found;
        }
    }
    std::vector<SymbolId> pending{cls};
    std::set<SymbolId> seen;
    std::vector<SymbolId> candidates;
    while (!pending.empty()) {
        const auto scope = pending.back();
        pending.pop_back();
        if (!seen.insert(scope).second) continue;
        const auto& type = symbol(scope);
        if (type.kind == SymbolKind::Interface) {
            if (const auto found = member(scope, name); found != no_symbol && may_select(program_, method, found))
                candidates.push_back(found);
        }
        if (type.base != no_symbol) pending.push_back(type.base);
        for (const auto& interface : type.interfaces) pending.push_back(interface.symbol);
    }
    for (const auto candidate : candidates) {
        const auto& function = symbol(candidate);
        if (function.has_body && std::ranges::none_of(candidates, [&](SymbolId other) {
                return other != candidate && derives(symbol(other).owner, function.owner);
            })) {
            return candidate;
        }
    }
    throw std::logic_error("instantiated class " + symbol(cls).name + " lacks an implementation of " + name);
}

bool Converter::derives(SymbolId cls, SymbolId base) const {
    std::vector<SymbolId> pending{cls};
    std::set<SymbolId> seen;
    while (!pending.empty()) {
        const auto scope = pending.back();
        pending.pop_back();
        if (scope == base) {
            return true;
        }
        if (!seen.insert(scope).second) continue;
        const auto& item = symbol(scope);
        if (item.base != no_symbol) pending.push_back(item.base);
        for (const auto& interface : item.interfaces) pending.push_back(interface.symbol);
    }
    return false;
}

const std::vector<IrNode>& Converter::body(SymbolId owner) const {
    const auto it = bodies_.find(owner);
    if (it == bodies_.end()) {
        throw std::logic_error("no body for " + symbol(owner).name);
    }
    return *it->second;
}

const std::vector<const IrNode*>& Converter::field_initializers(SymbolId cls) const {
    static const std::vector<const IrNode*> none;
    const auto it = field_initializers_.find(cls);
    return it == field_initializers_.end() ? none : it->second;
}

const std::vector<const IrNode*>& Converter::reference_fields(SymbolId cls) const {
    static const std::vector<const IrNode*> none;
    const auto it = reference_fields_.find(cls);
    return it == reference_fields_.end() ? none : it->second;
}

// ---------------------------------------------------------------------------
// Program-level checks and the conversion driver

void Converter::index_program() {
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = program_.symbols[id];
        if (item.owner != no_symbol &&
            (item.kind == SymbolKind::Function || item.kind == SymbolKind::Global || item.kind == SymbolKind::Field)) {
            members_.emplace(std::make_pair(item.owner, item.name), id);
        }
        if (item.kind == SymbolKind::Function && item.owner != no_symbol &&
            symbol(item.owner).kind == SymbolKind::Class && conversion_member(program_, id))
            conversions_[item.owner].push_back(id);
        if (item.kind == SymbolKind::Function && item.name == "init" && item.has_body &&
            item.owner != no_symbol && symbol(item.owner).kind == SymbolKind::Class) {
            constructors_[item.owner].push_back(id);
        }
    }
    for (const auto& body : program_.bodies) {
        const auto kind = symbol(body.owner).kind;
        if (kind == SymbolKind::Function) {
            bodies_[body.owner] = &body.instructions;
            continue;
        }
        for (const auto& instruction : body.instructions) {
            if (kind == SymbolKind::Class) {
                auto& fields = reference_preparation(instruction) == ReferencePreparation::Field
                    ? reference_fields_ : field_initializers_;
                fields[body.owner].push_back(&instruction);
                continue;
            }
            if (instruction.op != IrOp::Initialize) {
                continue;
            }
            const auto target = symbol(instruction.symbol).kind;
            if (target == SymbolKind::Global) {
                global_initializers_[instruction.symbol] = &instruction.operands.front();
            }
        }
    }
}

bool Converter::absent_static(SymbolId global, const IrNode& value) const {
    const auto& target = symbol(global);
    return target.kind == SymbolKind::Global && target.owner != no_symbol && is_static_scope(symbol(target.owner)) &&
           value.op == IrOp::EnumConstruct && value.operands.empty();
}

bool Converter::constant_initializer(const IrNode& node) const {
    return node.op == IrOp::Integer || node.op == IrOp::Boolean || node.op == IrOp::String || node.op == IrOp::Float ||
           (node.op == IrOp::Nil && !inline_value(node.type)) ||
           (node.op == IrOp::Reference && node.symbol != no_symbol && symbol(node.symbol).kind == SymbolKind::Variant);
}

SymbolId Converter::file_of(SymbolId id) const {
    for (auto scope = id; scope != no_symbol; scope = symbol(scope).owner) {
        if (symbol(scope).kind == SymbolKind::File) {
            return scope;
        }
    }
    return no_symbol;
}

void Converter::order_initialization() {
    // Program initialization (Modules.md, Initialization): globals with
    // literal initializers hold their values when the image is loaded. Every
    // other module or file initializer and every top-level statement runs
    // before the entry function: files that a file imports run first, ties in
    // the order the files were given, and each file runs in source order.
    const auto order = file_initialization_order(program_);
    std::vector<Startup> reference_boxes;
    std::vector<Startup> reference_values;
    for (const auto file : order) {
        std::vector<Startup> items;
        for (const auto& body : program_.bodies) {
            const auto kind = symbol(body.owner).kind;
            if ((kind != SymbolKind::File && kind != SymbolKind::Module) || file_of(body.owner) != file) {
                continue;
            }
            for (const auto& instruction : body.instructions) {
                // A temporary of a file-level statement is a local: it has
                // no image-loaded value, so it is initialized in order.
                if (instruction.op == IrOp::Initialize && !instruction.operands.empty() &&
                    symbol(instruction.symbol).kind != SymbolKind::Local &&
                    (constant_initializer(instruction.operands.front()) ||
                     absent_static(instruction.symbol, instruction.operands.front()))) {
                    continue;
                }
                Startup item{&instruction, kind == SymbolKind::Module ? body.owner : no_symbol};
                switch (reference_preparation(instruction)) {
                case ReferencePreparation::GlobalBox: reference_boxes.push_back(item); break;
                case ReferencePreparation::GlobalValue: reference_values.push_back(item); break;
                default: items.push_back(item); break;
                }
            }
        }
        std::stable_sort(items.begin(), items.end(), [](const Startup& a, const Startup& b) {
            return a.node->span.offset < b.node->span.offset;
        });
        startup_.insert(startup_.end(), items.begin(), items.end());
    }
    // Addressable globals still need a box when first used, and their
    // image-prepared primitive values are available before source startup.
    startup_.insert(startup_.begin(), reference_values.begin(), reference_values.end());
    startup_.insert(startup_.begin(), reference_boxes.begin(), reference_boxes.end());
}

FunctionOrigin Converter::entry_point() const {
    std::set<SymbolId> requirements;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = program_.symbols[id];
        if (item.kind != SymbolKind::Function || item.name != "main" || item.owner == no_symbol) continue;
        const auto& entry = symbol(item.owner);
        if (entry.kind != SymbolKind::Module || entry.name != "Entry" || entry.owner == no_symbol) continue;
        const auto& program = symbol(entry.owner);
        if (program.owner != no_symbol && program.name == "Program" &&
                   symbol(program.owner).library_path == "std/program.nra") {
            const IrType text{TypeKind::String, "string", no_symbol, {}};
            const IrType arguments{TypeKind::Array, {}, no_symbol, {text}};
            if (!item.exported || !entry.exported || item.has_body || item.external ||
                !item.generics.empty() || item.parameters.size() != 1 ||
                symbol(item.parameters.front()).type != arguments ||
                item.type.kind != TypeKind::Enum || !standard_exit_variants(item.type.symbol))
                throw Diagnostic(item.span, "Std.Program.Entry.main must declare main(string[]) -> ExitCode")
                    .with_code("E0805");
            requirements.insert(id);
        }
    }
    std::vector<SymbolId> candidates;
    if (!requirements.empty()) {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = program_.symbols[id];
            if (item.kind != SymbolKind::Function || !item.has_body) {
                continue;
            }
            for (auto base = item.overrides; base != no_symbol; base = symbol(base).overrides) {
                if (requirements.contains(base)) {
                    candidates.push_back(id);
                    break;
                }
            }
        }
    }
    Span where;
    for (const auto& item : program_.symbols) {
        if (item.kind == SymbolKind::File) {
            where = item.span;
            break;
        }
    }
    if (candidates.empty()) {
        throw Diagnostic(where, "the program has no entry point: no module implements Std.Program.Entry.main")
            .with_code("E0803");
    }
    if (candidates.size() > 1) {
        // A server or desktop build adds the endpoint dispatcher as its entry
        // point (FullStack.md); its span is the first .Endpoint tag.
        const auto generated = std::ranges::find_if(candidates, [&](SymbolId id) {
            return symbol(symbol(id).owner).name == "$endpoint_adapter";
        });
        if (generated != candidates.end()) {
            const auto own = *std::ranges::find_if(candidates, [&](SymbolId id) { return id != *generated; });
            throw Diagnostic(symbol(own).span, "the program has more than one entry point")
                .with_code("E0804")
                .label("this main is a second entry point")
                .label(symbol(*generated).span, "the build generates the endpoint dispatcher as the entry point here")
                .note("a server or desktop build with endpoints runs the generated dispatcher's main")
                .help("remove ':Program.Entry' and main from '" + symbol(symbol(own).owner).name +
                      "', or build it as a separate target");
        }
        throw Diagnostic(symbol(candidates[1]).span, "the program has more than one entry point").with_code("E0804");
    }
    const auto main = candidates.front();
    // The entry module inherits Std.Program.Entry and implements main, or
    // inherits that implementation from another module, such as a library's
    // application module that calls a requirement the program implements
    // (Modules.md, Interfaces and inheritance). The image runs main for the
    // one module of that line that no other module inherits.
    const auto owner = symbol(main).owner;
    const auto inherits = [&](SymbolId module) {
        for (auto scope = module; scope != no_symbol; scope = symbol(scope).base)
            if (scope == owner) return true;
        return false;
    };
    std::vector<SymbolId> line;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = program_.symbols[id];
        if (item.kind == SymbolKind::Module && !is_static_scope(item) && inherits(id)) line.push_back(id);
    }
    std::vector<SymbolId> leaves;
    for (const auto module : line) {
        if (std::ranges::none_of(line, [&](SymbolId other) { return symbol(other).base == module; }))
            leaves.push_back(module);
    }
    if (leaves.size() > 1) {
        throw Diagnostic(symbol(leaves[1]).span, "the program has more than one entry point")
            .with_code("E0804")
            .label("'" + symbol(leaves[1]).name + "' and '" + symbol(leaves[0]).name + "' both inherit main from '" +
                   symbol(owner).name + "'")
            .help("let only one module inherit '" + symbol(owner).name + "'");
    }
    return {Role::Function, main, leaves.empty() ? owner : leaves.front()};
}

FunctionOrigin Converter::target(const Dispatch& dispatch, SymbolId cls) const {
    if (dispatch.method == no_symbol) {
        return {Role::Destructor, cls, no_symbol};
    }
    const auto method = implementation(cls, dispatch.method);
    const auto& item = symbol(method);
    const auto concrete = item.name == "to_string" && symbol(item.owner).name == "$class" ? cls : no_symbol;
    return {Role::Function, method, concrete};
}

Conversion Converter::run() {
    progress::report(progress::Stage::Circuit, "Index program and order initialization");
    if (!retained_arrays_.empty()) image_.minor_version = nvr::pointer_minor_version;
    index_program();
    order_initialization();
    if (options_.session_receiver != no_symbol) {
        const auto module = options_.session_receiver;
        function({Role::Start, module, module});
        for (const auto id : options_.session_operations) {
            const auto index = function(boundary_origin({Role::Function, id, module}));
            callbacks_.push_back({"neura.module." + symbol(id).name, 1, index});
        }
    } else if (!options_.entries.empty()) {
        for (const auto entry : options_.entries) {
            const auto owner = symbol(entry).owner;
            function({Role::Start, entry, symbol(owner).kind == SymbolKind::Module ? owner : no_symbol});
        }
    } else {
        // The start function runs initialization, calls Std.Program's main,
        // and maps its ExitCode to the process status.
        const auto entry = entry_point();
        function({Role::Start, entry.symbol, entry.receiver});
    }
    for (const auto extra : options_.extra_functions) {
        const auto owner = symbol(extra).owner;
        function({Role::Function, extra, symbol(owner).kind == SymbolKind::Module ? owner : no_symbol});
    }
    // Convert until no function or dispatch target is left. Dispatch
    // targets depend on the classes the converted code instantiates.
    for (;;) {
        while (next_function_ < origins_.size()) {
            const auto index = static_cast<std::uint32_t>(next_function_++);
            if (progress::listener) {
                const auto& origin = origins_[index];
                const bool named = origin.role == Role::Function || origin.role == Role::Constructor ||
                                   origin.role == Role::Destructor || origin.role == Role::Start || origin.role == Role::Boundary;
                const auto* site = named ? &symbol(origin.symbol).span : nullptr;
                if (origin.role == Role::Start)
                    progress::report(progress::Stage::Circuit, "Entry point", qualified(origin.symbol), site,
                                     progress::Kind::Entry);
                else
                    progress::report(progress::Stage::Circuit, "Build", function_name(origin), site,
                                     site ? progress::Kind::Action : progress::Kind::Internal);
            }
            FunctionCompiler(*this, origins_[index], index).compile();
        }
        for (const auto& dispatch : dispatches_) {
            for (const auto cls : instantiated_) {
                if (derives(cls, dispatch.static_class)) {
                    function(target(dispatch, cls));
                }
            }
        }
        add_reached_callbacks();
        if (next_function_ == origins_.size()) {
            break;
        }
    }
    // The CALB table, ordered by name and version for a stable image.
    std::sort(callbacks_.begin(), callbacks_.end(), [](const nvr::Callback& a, const nvr::Callback& b) {
        return std::tie(a.name, a.interface_version) < std::tie(b.name, b.interface_version);
    });
    image_.callbacks = callbacks_;
    if (program_.native_library) {
        const auto& library = *program_.native_library;
        image_.native_library = nvr::NativeLibrary{library.triple, library.object, library.symbols};
    }
    for (const auto& dispatch : dispatches_) {
        build_dispatch(dispatch);
    }
    thread_jumps();
    remove_unreachable_blocks();
    if (options_.reuse_temporary_slots && !options_.debug_statements) {
        std::set<std::uint32_t> records;
        for (const auto& placement : record_placements_)
            if (placement.place == nvr::RecordPlace::Slot) records.insert(placement.owner);
        for (auto& [index, names] : slot_names_)
            if (!records.contains(index)) detail::share_temporary_slots(image_, image_.functions.at(index), names);
    }
    if (options_.lift_hints) lift_hint_section();
    if (concurrent_) {
        mark_transferable_layouts();
    }
    record_descriptor_section();
    if (options_.source_map) {
        source_map();
        names();
    }
    image_.entry = 0;
    return {std::move(image_), std::move(origins_)};
}

// The TRNS table of a concurrent image: the layouts of transferable classes,
// payload enums, and tuples (Concurrency.md section 5.1), closed under
// parents as the format requires. The scheduler checks the actual layout of
// every object a spawn transfers against this table.
void Converter::mark_transferable_layouts() {
    const TaskAnalysis analysis(program_);
    std::set<std::uint32_t> marked;
    for (const auto& [id, index] : layouts_) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::Enum ? analysis.transferable(item.type) : analysis.transferable_class(id))
            marked.insert(index);
    }
    for (const auto& [type, index] : box_layouts_) {
        if (analysis.transferable(type)) marked.insert(index);
    }
    // A payload box is transferable when its payload is (Concurrency.md 5.1).
    for (const auto& [type, index] : payload_boxes_) {
        if (analysis.transferable(type)) marked.insert(index);
    }
    std::vector<std::uint32_t> pending(marked.begin(), marked.end());
    while (!pending.empty()) {
        const auto parent = image_.layouts[pending.back()].parent;
        pending.pop_back();
        if (parent != absent && marked.insert(parent).second) pending.push_back(parent);
    }
    image_.transferable_layouts = std::vector<std::uint32_t>(marked.begin(), marked.end());
    // No transferable class retains Cell storage since ConstPointer stopped
    // crossing tasks, so new images list no TRNS cell layouts. The loader
    // and the scheduler still accept them in an image that lists them.
}

void Converter::add_reached_callbacks() {
    // A host callback (NVR CALB) is part of the image when converted code
    // reaches the module that declares it: the module's other functions are
    // what register work for the host to call back.
    std::set<SymbolId> reached;
    for (const auto& origin : origins_) {
        if (origin.symbol < program_.symbols.size()) reached.insert(symbol(origin.symbol).owner);
    }
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (!host_callback(item) || callback_symbols_.contains(id) || !reached.contains(item.owner)) continue;
        callback_symbols_.insert(id);
        // The host passes and takes one word for each value: a tuple is boxed.
        const auto index = function(boundary_origin({Role::Function, id, item.owner}));
        callbacks_.push_back({item.host_binding->name, item.host_binding->version, index});
    }
}

void Converter::build_dispatch(const Dispatch& dispatch) {
    // Compare the receiver's type tag with each instantiated class that can
    // reach this site and call that class's implementation. The receiver
    // crosses the graph as 64 opaque lanes so that each exit can pass it at
    // the parameter type of its target; NVM checks the handle against that
    // type when it decodes the lanes.
    std::vector<std::pair<std::uint32_t, SymbolId>> classes;
    for (const auto cls : instantiated_) {
        if (derives(cls, dispatch.static_class)) {
            classes.emplace_back(layouts_.at(cls), cls);
        }
    }
    std::sort(classes.begin(), classes.end());

    Circuit circuit;
    nvr::Block block;
    std::vector<nvr::Exit> exits;
    std::vector<Signal> indicators;
    if (!classes.empty()) {
        Word tag;
        Word receiver;
        const auto u32 = scalar(nvr::TypeKind::Unsigned, 32);
        block.inputs.push_back({nvr::ValueKind::Slot, u32, dispatch.tag_slot});
        for (int i = 0; i < 32; ++i) {
            tag.push_back(circuit.input());
        }
        block.inputs.push_back({nvr::ValueKind::Slot, dispatch.receiver.type, dispatch.receiver.index});
        for (int i = 0; i < 64; ++i) {
            receiver.push_back(circuit.input());
        }
        std::map<std::uint32_t, std::size_t> exit_of;
        for (const auto& [layout_index, cls] : classes) {
            const auto callee = functions_.at(target(dispatch, cls));
            const auto matches = equal(circuit, tag, constant_word(layout_index, 32));
            auto [it, inserted] = exit_of.emplace(callee, exits.size());
            if (inserted) {
                nvr::Exit exit;
                exit.kind = nvr::ExitKind::Call;
                exit.target = callee;
                exit.result_slot = dispatch.result_slot;
                exit.resume = dispatch.resume;
                exit.poll = dispatch.poll;
                exits.push_back(exit);
                indicators.push_back(matches);
            } else {
                indicators[it->second] = indicators[it->second] + matches;
            }
        }
        Signal none = Signal::of(1);
        for (const auto& indicator : indicators) {
            none = none - indicator;
        }
        nvr::Exit trap;
        trap.kind = nvr::ExitKind::Trap;
        trap.reason = dispatch_failure;
        exits.push_back(trap);
        indicators.push_back(none);

        const auto lanes = nvr::selector_lanes(exits.size());
        block.selector_start = circuit.output_count();
        for (unsigned j = 0; j < lanes; ++j) {
            Signal bit;
            for (std::size_t e = 0; e < exits.size(); ++e) {
                if ((e >> j) & 1U) {
                    bit = bit + indicators[e];
                }
            }
            circuit.output(bit);
        }
        const auto receiver_start = circuit.output_count();
        for (const auto& lane : receiver) {
            circuit.output(lane);
        }
        for (auto& exit : exits) {
            if (exit.kind != nvr::ExitKind::Call) {
                continue;
            }
            const auto& callee = converted(exit.target);
            exit.arguments.push_back({nvr::ValueKind::Lanes, callee.frame_types[0], receiver_start});
            for (const auto& argument : dispatch.arguments) {
                if (argument.kind == Operand::Kind::Immediate) {
                    const auto& t = image_.types[argument.type];
                    exit.arguments.push_back({nvr::ValueKind::Constant, argument.type,
                                              constant(argument.type, immediate_payload(t, argument.bits))});
                } else {
                    const auto kind = argument.kind == Operand::Kind::Slot ? nvr::ValueKind::Slot
                                                                           : nvr::ValueKind::Constant;
                    exit.arguments.push_back({kind, argument.type, argument.index});
                }
            }
        }
    } else {
        nvr::Exit trap;
        trap.kind = nvr::ExitKind::Trap;
        trap.reason = dispatch_failure;
        exits.push_back(trap);
    }
    if (exits.size() == 1) {
        block.selector_start = 0;
    }
    if (exits.size() > 1) {
        // The layouts each call exit is taken for.
        lift::LiftedForm form;
        for (const auto& [layout_index, cls] : classes) {
            const auto callee = functions_.at(target(dispatch, cls));
            for (std::size_t e = 0; e + 1 < exits.size(); ++e) {
                if (exits[e].target == callee) form.dispatch[e].push_back(layout_index);
            }
        }
        hints_[{dispatch.function, dispatch.block}] = std::move(form);
    }
    block.exits = std::move(exits);
    block.graph = graph(circuit.finish());
    image_.functions[dispatch.function].blocks[dispatch.block] = std::move(block);
}

// A block that evaluates nothing and only continues to another block, such
// as the header of `while (true)` or the join after an `if`, costs a step and
// does no work. Every exit that resumes at such a block resumes at its final
// target instead, and the bypassed blocks become unreachable. A chain that
// loops back on itself is left alone, so an empty endless loop still runs.
void Converter::thread_jumps() {
    for (std::uint32_t f = 0; f < image_.functions.size(); ++f) {
        auto& function = image_.functions[f];
        const auto count = static_cast<std::uint32_t>(function.blocks.size());
        const auto bypassed = [&](std::uint32_t b) {
            return jump_only(function.blocks[b]) && !kept_stops_.contains({f, b});
        };
        std::vector<std::uint32_t> forward(count);
        for (std::uint32_t b = 0; b < count; ++b) {
            auto target = b;
            for (std::uint32_t hops = 0; hops <= count && bypassed(target); ++hops) {
                target = function.blocks[target].exits.front().resume;
            }
            // A chain that does not reach a block with work cycles; keep it.
            forward[b] = bypassed(target) ? b : target;
        }
        for (auto& block : function.blocks) {
            for (auto& exit : block.exits) {
                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                case nvr::ExitKind::Call:
                case nvr::ExitKind::State:
                case nvr::ExitKind::Scheduler:
                    exit.resume = forward[exit.resume];
                    break;
                case nvr::ExitKind::Host:
                    exit.resume = forward[exit.resume];
                    exit.error_resume = forward[exit.error_resume];
                    break;
                default:
                    break;
                }
            }
        }
    }
}

void Converter::remove_unreachable_blocks() {
    for (std::size_t f = 0; f < image_.functions.size(); ++f) {
        auto& function = image_.functions[f];
        std::vector<std::uint32_t> position(function.blocks.size(), absent);
        std::vector<std::uint32_t> order;
        std::deque<std::uint32_t> queue{0};
        position[0] = 0;
        order.push_back(0);
        while (!queue.empty()) {
            const auto current = queue.front();
            queue.pop_front();
            for (const auto& exit : function.blocks[current].exits) {
                std::vector<std::uint32_t> targets;
                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                case nvr::ExitKind::Call:
                case nvr::ExitKind::State:
                case nvr::ExitKind::Scheduler:
                    targets = {exit.resume};
                    break;
                case nvr::ExitKind::Host:
                    targets = {exit.resume, exit.error_resume};
                    break;
                default:
                    break;
                }
                for (const auto next : targets) {
                    if (position[next] == absent) {
                        position[next] = static_cast<std::uint32_t>(order.size());
                        order.push_back(next);
                        queue.push_back(next);
                    }
                }
            }
        }
        // Keep the original relative order of the reachable blocks.
        std::sort(order.begin(), order.end());
        for (std::uint32_t i = 0; i < order.size(); ++i) {
            position[order[i]] = i;
        }
        for (const auto placeholder : placeholders_[f]) {
            if (position[placeholder] != absent && std::binary_search(order.begin(), order.end(), placeholder)) {
                throw std::logic_error("a nonvoid function can finish without returning");
            }
        }
        std::vector<nvr::Block> blocks;
        std::vector<std::optional<Span>> spans;
        for (const auto old : order) {
            auto block = std::move(function.blocks[old]);
            for (auto& exit : block.exits) {
                exit.resume = exit.kind == nvr::ExitKind::Continue || exit.kind == nvr::ExitKind::Call ||
                                      exit.kind == nvr::ExitKind::State || exit.kind == nvr::ExitKind::Host ||
                                      exit.kind == nvr::ExitKind::Scheduler
                                  ? position[exit.resume]
                                  : exit.resume;
                if (exit.kind == nvr::ExitKind::Host) {
                    exit.error_resume = position[exit.error_resume];
                }
            }
            blocks.push_back(std::move(block));
            spans.push_back(spans_[f][old]);
        }
        function.blocks = std::move(blocks);
        spans_[f] = std::move(spans);
        // Hints follow their blocks; those of removed blocks are dropped.
        const auto first = hints_.lower_bound({static_cast<std::uint32_t>(f), 0});
        const auto last = hints_.lower_bound({static_cast<std::uint32_t>(f) + 1, 0});
        std::vector<std::pair<std::uint32_t, lift::LiftedForm>> kept;
        for (auto it = first; it != last; ++it) {
            const auto old = it->first.second;
            if (std::binary_search(order.begin(), order.end(), old)) kept.emplace_back(position[old], std::move(it->second));
        }
        hints_.erase(first, last);
        for (auto& [block, form] : kept) hints_.emplace(std::pair{static_cast<std::uint32_t>(f), block}, std::move(form));
    }
}

// The LIFT section (docs/runtime/NVR.md, "Lift hints"): the form recorded
// for each block with neurons whose regeneration from that form reproduces
// the block and its graph. The runtime proves every hint again before it
// uses one; checking the structural proof here only keeps forms the
// runtime would reject (a block built with an operation the converter does
// not record) out of the image.
void Converter::lift_hint_section() {
    std::vector<lift::BlockHint> hints;
    for (auto& [key, form] : hints_) {
        const auto& block = image_.functions[key.first].blocks[key.second];
        const auto& graph = image_.graphs[block.graph];
        if (graph.nodes.empty() || !lift::prove_structure(image_, block, graph, form) ||
            !lift::lower(image_, block, form).block) {
            continue;
        }
        hints.push_back({key.first, key.second, std::move(form)});
    }
    hints_.clear();
    if (!hints.empty()) image_.other_sections.push_back(lift::encode_hints(std::move(hints)));
}

} // namespace

std::string source_label(const IrProgram& program, const std::string& file) {
    namespace fs = std::filesystem;
    // A trusted standard library file is labeled by its path below the
    // library root, such as std/core/optional.nra, so an image never records
    // where the library was installed. Program files are labeled relative to
    // the common directory of the program's own files.
    for (const auto& item : program.symbols) {
        if (item.kind == SymbolKind::File && item.name == file && !item.library_path.empty()) {
            return item.library_path;
        }
    }
    std::optional<fs::path> root;
    for (const auto& item : program.symbols) {
        // A generated file, such as the one of an anonymous class, is no
        // source file and has no directory.
        if (item.kind != SymbolKind::File || !item.library_path.empty() || item.name.starts_with('<')) {
            continue;
        }
        const auto directory = fs::path(item.name).parent_path();
        if (!root) {
            root = directory;
            continue;
        }
        fs::path common;
        auto a = root->begin();
        auto b = directory.begin();
        for (; a != root->end() && b != directory.end() && *a == *b; ++a, ++b) {
            common /= *a;
        }
        root = common;
    }
    // A module generated for a C import is named <c-import>/<header path>.<Module>.nra
    // (the source loader): its label keeps the file name and not the header's
    // directories, which belong to the machine that built the image.
    if (file.starts_with(c_import_directory) && file.size() > c_import_directory.size() &&
        file[c_import_directory.size()] == '/') {
        return std::string(c_import_directory) + "/" + fs::path(file).filename().generic_string();
    }
    const auto path = fs::path(file);
    // The paths a module archive records are already labels (a relative
    // path is never a build-machine directory), so labeling is idempotent.
    if (!root || root->empty()) {
        return path.is_relative() ? path.generic_string() : path.filename().generic_string();
    }
    return path.lexically_relative(*root).generic_string();
}

namespace {

std::string Converter::label(const std::string& file) const {
    return source_label(program_, file);
}

std::string Converter::qualified(SymbolId id) const {
    std::string name = symbol(id).name;
    for (auto owner = symbol(id).owner; owner != no_symbol && symbol(owner).kind != SymbolKind::File;
         owner = symbol(owner).owner) {
        if (!is_static_scope(symbol(owner))) name = symbol(owner).name + "." + name;
    }
    return name;
}

std::string Converter::function_name(const FunctionOrigin& origin) const {
    switch (origin.role) {
    case Role::Function: return qualified(origin.symbol);
    case Role::Constructor: {
        auto name = qualified(origin.symbol) + ".init";
        if (const auto group = constructors_.find(origin.symbol); group != constructors_.end() &&
            group->second.size() > 1 && origin.receiver != no_symbol) {
            const auto& candidates = group->second;
            const auto position = std::ranges::find(candidates, origin.receiver) - candidates.begin();
            name += "#" + std::to_string(position + 1);
        }
        return name;
    }
    case Role::Destructor: return qualified(origin.symbol) + ".deinit";
    case Role::Concatenate: return "string +";
    case Role::CharText: return "char to_string";
    case Role::ValueEquals: return "aggregate equals";
    case Role::ValueCompare: return "record ==";
    case Role::ValueHash: return "aggregate hash_code";
    case Role::ValueText: return "aggregate to_string";
    case Role::Start: return "start " + qualified(origin.symbol);
    case Role::Boundary: return "boundary " + qualified(origin.symbol);
    case Role::UnboxCollection: return "collection unbox";
    }
    throw std::logic_error("unknown function origin");
}

void Converter::names() {
    // Provenance for tools: the NAME section, emitted with the source map.
    nvr::Names names;
    for (const auto& origin : origins_) names.functions.push_back(function_name(origin));
    names.layouts.resize(image_.layouts.size());
    names.fields.resize(image_.layouts.size());
    // The fields read through a getter, own or inherited, for the debugger,
    // which shows a field's storage and so refuses one whose getter it
    // would have to call, even when the image no longer has the getter.
    std::vector<nvr::FieldWord> getter_reads;
    for (const auto& [cls, layout] : layouts_) {
        names.layouts[layout] = qualified(cls);
        names.fields[layout].resize(image_.layouts[layout].fields.size());
        for (auto scope = cls; scope != no_symbol; scope = symbol(scope).base) {
            for (const auto& [field, index] : fields_) {
                if (symbol(field).owner != scope) continue;
                if (find_attribute(symbol(field), AttributeId::AccessorGet))
                    getter_reads.push_back({layout, static_cast<std::uint32_t>(index)});
                const auto words = word_names(symbol(field).name, symbol(field).type);
                for (std::size_t i = 0; i < words.size(); ++i) {
                    if (index + i < names.fields[layout].size()) names.fields[layout][index + i] = words[i];
                }
            }
        }
    }
    for (const auto& [components, layout] : reference_aggregates_) names.layouts[layout] = "$reference";
    // A boxed enum's fields are its words, named as the words of a binding.
    for (const auto& [type, layout] : box_layouts_) {
        if (type.kind != TypeKind::Enum) continue;
        names.layouts[layout] = qualified(type.symbol);
        names.fields[layout] = word_names("", type);
        for (auto& field : names.fields[layout]) field.erase(0, 1);
    }
    // A tuple payload's box is named by the tuple, its fields as words.
    for (const auto& [type, layout] : payload_boxes_) {
        names.layouts[layout] = describe_shape(program_, type);
        names.fields[layout] = word_names("", type);
        for (auto& field : names.fields[layout]) field.erase(0, 1);
    }
    names.globals.resize(image_.globals.size());
    for (const auto& [global, index] : globals_) {
        const auto words = word_names(qualified(global), symbol(global).type);
        for (std::size_t i = 0; i < words.size(); ++i) names.globals[index + i] = words[i];
    }
    names.slots.resize(image_.functions.size());
    for (auto& [function, slots] : slot_names_) {
        names.slots[function] = std::move(slots);
    }
    // A NAME section that marks a char word declares NVR 1.18, so a tool
    // from before the marker does not read it as part of the name.
    const auto marked = [](const std::vector<std::string>& list) {
        return std::ranges::any_of(list, [](const std::string& name) {
            return name.ends_with(nvr::char_name_marker) || name.find(nvr::char_elements_marker) != std::string::npos;
        });
    };
    if (marked(names.globals) || std::ranges::any_of(names.fields, marked) || std::ranges::any_of(names.slots, marked))
        image_.minor_version = std::max(image_.minor_version, nvr::char_names_minor_version);
    image_.other_sections.push_back(nvr::encode_names(names));
    // Whether each declaration of a class, interface or any type may be nil,
    // for tools (the OPTN section); execution never reads it.
    for (std::uint32_t f = 0; f < origins_.size(); ++f) {
        if (origins_[f].role != Role::Function) continue;
        const auto id = origins_[f].symbol;
        if (const auto nil = declared_nullability(id, symbol(id).type))
            nullability_.push_back({nvr::NullableKind::Result, f, 0, *nil});
    }
    for (const auto& [cls, layout] : layouts_) {
        for (auto scope = cls; scope != no_symbol; scope = symbol(scope).base) {
            for (const auto& [field, index] : fields_) {
                if (symbol(field).owner != scope) continue;
                if (const auto nil = declared_nullability(field, symbol(field).type))
                    nullability_.push_back({nvr::NullableKind::Field, layout, index, *nil});
            }
        }
    }
    for (const auto& [global, index] : globals_) {
        if (const auto nil = declared_nullability(global, symbol(global).type))
            nullability_.push_back({nvr::NullableKind::Global, index, 0, *nil});
    }
    std::ranges::sort(nullability_);
    nullability_.erase(std::ranges::unique(nullability_, [](const nvr::Nullability& a, const nvr::Nullability& b) {
        return a.kind == b.kind && a.index == b.index && a.sub == b.sub;
    }).begin(), nullability_.end());
    if (!nullability_.empty()) image_.other_sections.push_back(nvr::encode_nullability(nullability_));
    std::ranges::sort(getter_reads);
    const auto [repeated, end] = std::ranges::unique(getter_reads);
    getter_reads.erase(repeated, end);
    if (!getter_reads.empty()) image_.other_sections.push_back(nvr::encode_getter_reads(getter_reads));
}

std::optional<bool> Converter::declared_nullability(SymbolId id, const IrType& type) const {
    if (program_.one_word_optional_seen != no_symbol && id >= program_.one_word_optional_seen) return std::nullopt;
    if (std::ranges::binary_search(program_.one_word_optional_symbols, id)) return true;
    const std::function<bool(const IrType&)> referenced = [&](const IrType& candidate) {
        if (candidate.kind == TypeKind::Any || (candidate.kind == TypeKind::Object && !candidate.name.starts_with('&')))
            return true;
        if (candidate.kind != TypeKind::Enum) return false;
        const auto payload = optional_instance_payload(program_, candidate.symbol);
        return payload && referenced(*payload);
    };
    if (!referenced(type)) return std::nullopt;
    return type.kind == TypeKind::Enum;
}

bool Converter::value_member(Role role) {
    return role == Role::ValueEquals || role == Role::ValueCompare || role == Role::ValueHash ||
           role == Role::ValueText;
}

void Converter::source_map() {
    std::vector<nvr::SourceLocation> entries;
    std::map<std::string, std::string> labels;
    const auto clamp = [](std::size_t value) {
        return static_cast<std::uint32_t>(std::min<std::size_t>(value, std::numeric_limits<std::uint32_t>::max()));
    };
    for (std::uint32_t f = 0; f < spans_.size(); ++f) {
        // A generated value member (aggregate ===, hash_code, to_string) has
        // no source line of its own: its blocks carry the span of the type's
        // first use, which can be another line than the call. Mapping them
        // would make a debugger see a new visit of that line each time the
        // member runs, so its blocks get no entry.
        if (f < origins_.size() && value_member(origins_[f].role)) continue;
        // In the debugger's build the constructor of a generated function
        // value class (`$closure…`, `$signature…`) has no entry either: its
        // blocks carry the line that makes the value, which the frame
        // making it is already visiting, so each would be a second visit
        // of that line (a `spawn` line stopped three times).
        if (debug_statements() && f < origins_.size() && origins_[f].role == Role::Constructor &&
            (symbol(origins_[f].symbol).name.starts_with("$closure") ||
             symbol(origins_[f].symbol).name.starts_with("$signature")))
            continue;
        for (std::uint32_t b = 0; b < spans_[f].size(); ++b) {
            const auto& span = spans_[f][b];
            if (!span || span->file.empty()) {
                continue;
            }
            auto [it, inserted] = labels.emplace(span->file, std::string());
            if (inserted) {
                it->second = label(span->file);
            }
            entries.push_back({f, b, it->second, std::max<std::uint32_t>(1, clamp(span->line)),
                               std::max<std::uint32_t>(1, clamp(span->column))});
        }
    }
    image_.source_map = std::move(entries);
}

// ---------------------------------------------------------------------------
// Function compilation: blocks and operands

FunctionCompiler::FunctionCompiler(Converter& converter, const FunctionOrigin& origin, std::uint32_t index)
    : c_(converter), origin_(origin), index_(index) {}

std::uint32_t FunctionCompiler::new_block() {
    function_.blocks.emplace_back();
    spans_.emplace_back();
    return static_cast<std::uint32_t>(function_.blocks.size() - 1);
}

void FunctionCompiler::begin(std::uint32_t index, const Span& span) {
    if (block_) {
        throw std::logic_error("a block is already open");
    }
    block_.emplace(c_);
    current().index = index;
    ++generation_;
    if (!span.file.empty()) {
        spans_[index] = span;
    }
}

OpenBlock& FunctionCompiler::current() {
    if (!block_) {
        throw std::logic_error("no block is open");
    }
    return *block_;
}

std::uint32_t FunctionCompiler::new_slot(std::uint32_t type) {
    function_.frame_types.push_back(type);
    return static_cast<std::uint32_t>(function_.frame_types.size() - 1);
}

std::uint32_t FunctionCompiler::new_slots(const std::vector<std::uint32_t>& types) {
    const auto first = static_cast<std::uint32_t>(function_.frame_types.size());
    for (const auto type : types) function_.frame_types.push_back(type);
    return first;
}

Values FunctionCompiler::slot_values(std::uint32_t first, std::size_t count) {
    Values result;
    for (std::size_t i = 0; i < count; ++i) result.push_back(slot_operand(first + static_cast<std::uint32_t>(i)));
    return result;
}

Operand FunctionCompiler::resolve(const Operand& operand) const {
    // A Bits operand, or a slot operand that spill gave a home, names its
    // home once the block that computed it has closed.
    const bool homed_slot = operand.kind == Operand::Kind::Slot && operand.home != absent;
    if ((operand.kind == Operand::Kind::Bits || homed_slot) && operand.generation != generation_) {
        if (operand.home == absent) {
            throw std::logic_error("a graph value was used after its block closed");
        }
        Operand slot;
        slot.kind = Operand::Kind::Slot;
        slot.type = operand.type;
        slot.index = operand.home;
        return slot;
    }
    return operand;
}

Operand FunctionCompiler::slot_operand(std::uint32_t slot) const {
    if (!block_) {
        throw std::logic_error("no block is open");
    }
    if (const auto it = block_->synth.pending().find(slot); it != block_->synth.pending().end()) {
        return it->second;
    }
    Operand result;
    result.kind = Operand::Kind::Slot;
    result.type = function_.frame_types[slot];
    result.index = slot;
    return result;
}

Operand FunctionCompiler::immediate(std::uint32_t type, std::uint64_t value) const {
    Operand result;
    result.kind = Operand::Kind::Immediate;
    result.type = type;
    result.bits = value;
    return result;
}

Operand FunctionCompiler::bits(std::uint32_t type, Word word) const {
    std::uint64_t value = 0;
    if (constant_value(word, value)) {
        return immediate(type, value);
    }
    Operand result;
    result.kind = Operand::Kind::Bits;
    result.type = type;
    result.word = std::move(word);
    result.generation = generation_;
    return result;
}

Word FunctionCompiler::lanes(const Operand& original) {
    return current().synth.lanes(resolve(original));
}

void FunctionCompiler::spill(Operand& operand) {
    if (operand.kind == Operand::Kind::Slot) {
        // A slot operand reads its slot's value at block entry. `let copy =
        // source;` leaves `copy` pending as that operand, so after a store to
        // `source` in the same block, a read of `copy` still yields it. Once
        // the block closes, the store is committed and the operand would read
        // the new value of `source`, so a held operand is copied to a home
        // first. A slot this block has not assigned needs no copy here:
        // what the caller emits before it uses the operand stores to no
        // named slot, and groups_of, which evaluates written operands in
        // between, asks StoredLocals about them.
        if (operand.home != absent || !block_) return;
        const auto& pending = current().synth.pending();
        const auto written = pending.find(operand.index);
        if (written == pending.end() ||
            (written->second.kind == Operand::Kind::Slot && written->second.index == operand.index)) {
            return;
        }
        give_home(operand);
        return;
    }
    if (operand.kind != Operand::Kind::Bits || operand.generation != generation_ || operand.home != absent) {
        return;
    }
    operand.home = new_slot(operand.type);
    current().synth.pending()[operand.home] = operand;
}

void FunctionCompiler::give_home(Operand& operand) {
    auto copy = operand;
    operand.generation = generation_;
    operand.home = new_slot(operand.type);
    current().synth.pending()[operand.home] = std::move(copy);
}

void FunctionCompiler::assign(std::uint32_t slot, Operand operand) {
    operand = resolve(operand);
    if (operand.kind == Operand::Kind::Void) {
        throw std::logic_error("cannot assign a void value");
    }
    current().synth.pending()[slot] = std::move(operand);
}

void FunctionCompiler::operation_at(const Span& span) {
    // In the debugger's build an operation without a position (a
    // fall-through region release) leaves the block's position to its other
    // operations. An ordinary image keeps the rule it had: the block's last
    // operation decides, and one without a position defers to the statement.
    if (!span.file.empty() || !c_.debug_statements()) current().operation_span = span;
}

lift::ExpressionPtr FunctionCompiler::form_of(const Operand& original) {
    if (!c_.lift_hints()) return nullptr;
    const auto operand = resolve(original);
    switch (operand.kind) {
    case Operand::Kind::Immediate:
        return lift::immediate(operand.type,
                               operand.bits & width_mask(nvr::lane_count(c_.type_at(operand.type))));
    case Operand::Kind::Slot:
    case Operand::Kind::Constant: {
        const auto kind = operand.kind == Operand::Kind::Slot ? nvr::ValueKind::Slot : nvr::ValueKind::Constant;
        const auto& inputs = current().synth.inputs();
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].kind == kind && inputs[i].index == operand.index) return lift::input(inputs[i].type, i);
        }
        return nullptr;
    }
    case Operand::Kind::Bits:
        return operand.form;
    case Operand::Kind::Void:
        break;
    }
    return nullptr;
}

Operand FunctionCompiler::described(Operand result, lift::ExpressionPtr form) {
    if (!form) return result;
    // Every operation is recorded, even one folded to a constant: its
    // regeneration builds the same gadgets and registers the same checks.
    current().schedule.push_back(form);
    if (result.kind == Operand::Kind::Bits) result.form = std::move(form);
    return result;
}

lift::ExpressionPtr FunctionCompiler::unary_form(std::string op, std::uint32_t type, const Operand& operand) {
    auto a = form_of(operand);
    return a ? lift::unary(std::move(op), type, std::move(a)) : nullptr;
}

lift::ExpressionPtr FunctionCompiler::binary_form(std::string op, std::uint32_t type, const Operand& left,
                                                  const Operand& right) {
    auto a = form_of(left);
    auto b = form_of(right);
    return a && b ? lift::binary(std::move(op), type, std::move(a), std::move(b)) : nullptr;
}

lift::ExpressionPtr FunctionCompiler::convert_form(std::uint32_t type, const Operand& operand) {
    auto a = form_of(operand);
    return a ? lift::convert(type, std::move(a)) : nullptr;
}

lift::ExpressionPtr FunctionCompiler::hash_step_form(const Operand& hash, const Operand& value) {
    auto h = form_of(hash);
    auto v = form_of(value);
    if (!h || !v) return nullptr;
    const auto u32 = c_.scalar(nvr::TypeKind::Unsigned, 32);
    // The shift by a constant count only moves lanes; the subtraction and
    // the addition keep the low word.
    auto shifted = lift::binary("<<", u32, h, lift::immediate(u32, 5));
    return lift::binary("+~", u32, lift::binary("-~", u32, std::move(shifted), h), std::move(v));
}

void FunctionCompiler::fail_when(const Signal& condition, std::uint32_t reason, const Span& span) {
    if (current().synth.fail_when(condition, reason) && !current().failure_span) {
        current().failure_span = span;
    }
}

void FunctionCompiler::close(std::vector<ExitSpec> exits) {
    auto& open_block = current();
    for (auto& exit : exits) {
        for (auto& [slot, operand] : exit.assignments) {
            operand = resolve(operand);
        }
        for (auto& argument : exit.arguments) {
            argument = resolve(argument);
        }
    }
    auto block = open_block.synth.close(std::move(exits));
    if (c_.lift_hints()) {
        // The block's lifted form: each value an exit reads and, between two
        // exits, the condition. The schedule fixes the order of the checks.
        lift::LiftedForm form;
        form.shared = true;
        form.schedule = std::move(open_block.schedule);
        bool complete = true;
        for (const auto& [lane, value] : open_block.synth.value_forms()) {
            complete = complete && value;
            form.values[lane] = value;
        }
        std::size_t normal = 0;
        for (const auto& exit : block.exits) normal += exit.kind != nvr::ExitKind::Trap || normal == 0 ? 1 : 0;
        if (normal == 2) {
            form.condition = open_block.condition;
            form.exit_when_true = open_block.exit_when_true;
            complete = complete && form.condition;
        }
        if (complete && normal <= 2) c_.add_hint(index_, open_block.index, std::move(form));
    }
    for (const auto* candidate : {&open_block.failure_span, &open_block.operation_span, &open_block.statement_span}) {
        if (*candidate && !(*candidate)->file.empty()) {
            spans_[open_block.index] = **candidate;
            break;
        }
    }
    function_.blocks[open_block.index] = std::move(block);
    block_.reset();
    ++generation_;
}

void FunctionCompiler::jump(std::uint32_t target, bool poll) {
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Continue;
    exit.resume = target;
    exit.poll = poll;
    if (poll) c_.mark_concurrent();
    close({exit});
}

void FunctionCompiler::branch(const Operand& condition, std::uint32_t when_true, std::uint32_t when_false) {
    const auto bit = lanes(condition).front();
    current().condition = form_of(condition);
    current().exit_when_true = 0;
    ExitSpec yes;
    yes.kind = nvr::ExitKind::Continue;
    yes.when = bit;
    yes.resume = when_true;
    ExitSpec no;
    no.kind = nvr::ExitKind::Continue;
    no.when = Circuit::logical_not(bit);
    no.resume = when_false;
    close({yes, no});
}

// A condition used only to branch needs no temporary boolean or join.
// Allocate each missing destination at its first use. The deciding edge
// goes straight there, and only the other edge evaluates the right operand.
std::pair<std::uint32_t, std::uint32_t> FunctionCompiler::branch_on(
    const IrNode& test, std::uint32_t when_true, std::uint32_t when_false) {
    if (test.op == IrOp::ShortCircuit && !c_.debug_statements() && !graph_only(test)) {
        const bool conjunction = test.text == "&&";
        const auto [yes, no] = branch_on(test.operands.front(), conjunction ? absent : when_true,
                                        conjunction ? when_false : absent);
        const auto& right = test.body.front();
        begin(conjunction ? yes : no, right.span);
        return branch_on(right, conjunction ? when_true : yes, conjunction ? no : when_false);
    }
    const auto value = expression(test);
    if (when_true == absent) when_true = new_block();
    if (when_false == absent) when_false = new_block();
    branch(value, when_true, when_false);
    return {when_true, when_false};
}

void FunctionCompiler::finish() {
    if (open()) {
        ExitSpec exit;
        if (c_.type_at(function_.result_type).kind == nvr::TypeKind::Void) {
            exit.kind = nvr::ExitKind::Return;
        } else {
            // Verified IR returns on every path of a nonvoid function, so
            // this block must be unreachable; removal checks that.
            placeholders_.push_back(current().index);
            exit.kind = nvr::ExitKind::Trap;
            exit.reason = program_failure;
        }
        close({exit});
    }
    // A slot run holding a record is described when its words are the
    // record's (a counter slot of the same symbol is not).
    for (const auto& [symbol, slot] : slots_) {
        const auto& item = c_.symbol(symbol);
        if (item.type.kind != TypeKind::Record && item.type.kind != TypeKind::Enum) continue;
        const auto words = c_.word_types(item.type, item.span);
        if (slot <= function_.frame_types.size() && words.size() <= function_.frame_types.size() - slot &&
            std::equal(words.begin(), words.end(), function_.frame_types.begin() + slot))
            c_.note_record_place(nvr::RecordPlace::Slot, index_, slot, item.type, item.span);
    }
    std::vector<std::string> slot_names(function_.frame_types.size());
    for (const auto& [symbol, slot] : slots_) {
        if (c_.symbol(symbol).name.starts_with("$")) continue;
        // A tuple's words are named `name.0`, `name.1`, and so on.
        const auto words = c_.word_names(c_.symbol(symbol).name, c_.symbol(symbol).type);
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (slot + i < slot_names.size()) slot_names[slot + i] = words[i];
        }
    }
    if (self_slot_ != absent && self_slot_ < slot_names.size()) {
        slot_names[self_slot_] = "this";
    }
    for (const auto& [symbol, slot] : slots_) {
        const auto& item = c_.symbol(symbol);
        if (item.kind == SymbolKind::Parameter && !item.name.starts_with("$") && slot < function_.parameter_count)
            c_.note_parameter(index_, slot, symbol);
    }
    // The receiver of a method or constructor is never nil.
    if (self_slot_ != absent && self_slot_ < function_.parameter_count &&
        c_.type_at(function_.frame_types[self_slot_]).kind == nvr::TypeKind::Object)
        c_.note_receiver(index_, self_slot_);
    c_.name_slots(index_, std::move(slot_names));
    c_.set_function(index_, std::move(function_), std::move(spans_), std::move(placeholders_));
}

Operand FunctionCompiler::state(nvr::StateOp operation, std::uint32_t immediate, std::vector<Operand> arguments,
                                std::uint32_t result_type, const Span& span, bool receiver_non_nil) {
    const auto result_slot = c_.type_at(result_type).kind == nvr::TypeKind::Void ? absent : new_slot(result_type);
    const auto resume = new_block();
    ExitSpec exit;
    exit.kind = nvr::ExitKind::State;
    exit.operation = operation;
    exit.receiver_non_nil = receiver_non_nil;
    exit.immediate = immediate;
    exit.arguments = std::move(arguments);
    exit.result_slot = result_slot;
    exit.resume = resume;
    operation_at(span);
    close({exit});
    begin(resume, span);
    return result_slot == absent ? Operand{} : slot_operand(result_slot);
}

Operand FunctionCompiler::invoke(const FunctionOrigin& callee, std::vector<Operand> arguments,
                                 std::uint32_t result_type, const Span& span, bool poll) {
    return invoke_values(callee, std::move(arguments), {result_type}, span, poll).front();
}

std::vector<std::uint32_t> FunctionCompiler::result_types(const IrType& type, const Span& span) {
    return c_.word_types(type, span);
}

Values FunctionCompiler::invoke_values(const FunctionOrigin& callee, std::vector<Operand> arguments,
                                       const std::vector<std::uint32_t>& result_types, const Span& span,
                                       bool poll) {
    const auto target = c_.function(callee);
    if (owns_result(callee, result_types)) arguments.push_back(region_token());
    const bool nothing = c_.type_at(result_types.front()).kind == nvr::TypeKind::Void;
    // The words of a tuple result land in consecutive slots.
    const auto result_slot = nothing ? absent : new_slots(result_types);
    const auto resume = new_block();
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Call;
    exit.target = target;
    exit.arguments = std::move(arguments);
    exit.result_slot = result_slot;
    exit.resume = resume;
    exit.poll = poll;
    if (poll) c_.mark_concurrent();
    operation_at(span);
    close({exit});
    begin(resume, span);
    return nothing ? Values{Operand{}} : slot_values(result_slot, result_types.size());
}

Values FunctionCompiler::read_words(nvr::StateOp operation, std::uint32_t base, std::vector<Operand> arguments,
                                    const std::vector<std::uint32_t>& types, const std::vector<std::size_t>& positions,
                                    const Span& span, bool receiver_non_nil) {
    // Each read closes the block, so what several reads share is committed first.
    if (positions.size() > 1) {
        for (auto& argument : arguments) spill(argument);
    }
    Values result;
    for (const auto i : positions) {
        std::vector<Operand> each;
        for (const auto& argument : arguments) each.push_back(resolve(argument));
        result.push_back(state(operation, base + static_cast<std::uint32_t>(i), std::move(each), types[i], span,
                               receiver_non_nil));
    }
    return result;
}

Values FunctionCompiler::slots_at(std::uint32_t first, const std::vector<std::size_t>& positions) {
    Values result;
    for (const auto i : positions) result.push_back(slot_operand(first + static_cast<std::uint32_t>(i)));
    return result;
}

void FunctionCompiler::write_words(nvr::StateOp operation, std::uint32_t base, std::vector<Operand> prefix,
                                   Values words, const Span& span, bool receiver_non_nil) {
    if (words.size() > 1) {
        for (auto& operand : prefix) spill(operand);
        for (auto& word : words) spill(word);
    }
    const auto nothing = c_.scalar(nvr::TypeKind::Void);
    for (std::size_t i = 0; i < words.size(); ++i) {
        std::vector<Operand> arguments;
        for (const auto& operand : prefix) arguments.push_back(resolve(operand));
        arguments.push_back(resolve(words[i]));
        state(operation, base + static_cast<std::uint32_t>(i), std::move(arguments), nothing, span, receiver_non_nil);
    }
}

Operand FunctionCompiler::box_words(const IrType& value, const Values& words, std::size_t& cursor, const Span& span) {
    std::vector<Operand> fields;
    const auto parts = c_.box_fields(value, span);
    for (const auto& part : parts) {
        if (is_aggregate(value) && c_.inline_value(part)) fields.push_back(box_words(part, words, cursor, span));
        else fields.push_back(words[cursor++]);
    }
    const auto type = c_.boxed_type(value, span);
    const auto handle = state(nvr::StateOp::AllocateObject, c_.type_at(type).reference, {}, type, span);
    const auto nothing = c_.scalar(nvr::TypeKind::Void);
    for (std::size_t i = 0; i < fields.size(); ++i)
        state(nvr::StateOp::WriteField, static_cast<std::uint32_t>(i), {handle, resolve(fields[i])}, nothing, span);
    return handle;
}

Operand FunctionCompiler::box(const IrType& value, Values words, const Span& span) {
    for (auto& word : words) spill(word);
    std::size_t cursor = 0;
    return box_words(value, words, cursor, span);
}

Values FunctionCompiler::unbox(const IrType& value, Operand handle, const Span& span) {
    spill(handle);
    Values result;
    const auto parts = c_.box_fields(value, span);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        const bool nested = is_aggregate(value) && c_.inline_value(part);
        const auto type = nested ? c_.boxed_type(part, span) : c_.type_of(part, span);
        const auto field = state(nvr::StateOp::ReadField, static_cast<std::uint32_t>(i), {resolve(handle)}, type, span);
        if (nested) {
            const auto inner = unbox(part, field, span);
            result.insert(result.end(), inner.begin(), inner.end());
        } else {
            result.push_back(field);
        }
    }
    return result;
}

Operand FunctionCompiler::box_payload(const IrType& payload, const Values& words, const Span& span) {
    const auto type = c_.payload_box_type(payload, span);
    const auto handle = state(nvr::StateOp::AllocateObject, c_.type_at(type).reference, {}, type, span);
    const auto nothing = c_.scalar(nvr::TypeKind::Void);
    for (std::size_t i = 0; i < words.size(); ++i)
        state(nvr::StateOp::WriteField, static_cast<std::uint32_t>(i), {handle, resolve(words[i])}, nothing, span);
    return handle;
}

Values FunctionCompiler::unbox_payload(const IrType& payload, Operand handle, const std::vector<std::size_t>& positions,
                                       const Span& span) {
    return read_words(nvr::StateOp::ReadField, 0, {std::move(handle)}, c_.word_types(payload, span), positions, span);
}

Operand FunctionCompiler::scheduler(nvr::SchedulerOp operation, std::uint32_t target, std::vector<Operand> arguments,
                                    std::uint32_t result_type, const Span& span) {
    const auto result_slot = c_.type_at(result_type).kind == nvr::TypeKind::Void ? absent : new_slot(result_type);
    const auto resume = new_block();
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Scheduler;
    exit.scheduler = operation;
    exit.target = target;
    exit.arguments = std::move(arguments);
    exit.result_slot = result_slot;
    exit.resume = resume;
    c_.mark_concurrent();
    operation_at(span);
    close({exit});
    begin(resume, span);
    return result_slot == absent ? Operand{} : slot_operand(result_slot);
}

#include "cleanup_stack.inc"

std::size_t FunctionCompiler::enter_scope(bool allocate_region, const IrNode* task_scope, const Span& span) {
    const auto depth = exit_stack_.size();
    ExitWork scope{ExitWorkKind::Region};
    if (allocate_region && !static_initializer_) {
        scope.token = state(nvr::StateOp::EnterRegion, 0, {}, c_.scalar(nvr::TypeKind::Unsigned, 64), span);
    }
    exit_stack_.push_back(scope);
    // The region lies below the task scope, so that leaving the block joins
    // its tasks before releasing it.
    if (task_scope) exit_stack_.push_back({ExitWorkKind::TaskScope, task_scope});
    return depth;
}

void FunctionCompiler::end_scope(std::size_t depth, const Span& span) {
    if (open()) leave_scopes(depth, span, ExitEdge::Fall);
    exit_stack_.resize(depth);
}

Operand FunctionCompiler::region_token() {
    if (static_initializer_) return immediate(c_.scalar(nvr::TypeKind::Unsigned, 64), nvr::static_region_token);
    for (auto scope = exit_stack_.rbegin(); scope != exit_stack_.rend(); ++scope) {
        if (scope->token) return *scope->token;
    }
    throw std::logic_error("an activation allocation has no region");
}

bool FunctionCompiler::has_array_word(const std::vector<std::uint32_t>& types) const {
    return std::ranges::any_of(types, [&](std::uint32_t type) { return c_.type_at(type).kind == nvr::TypeKind::Array; });
}

bool FunctionCompiler::owns_result(const FunctionOrigin& origin, const std::vector<std::uint32_t>& types) const {
    return (origin.role == Role::Function || origin.role == Role::UnboxCollection) && has_array_word(types);
}

bool FunctionCompiler::needs_region(const IrNode& node) {
    if (node.op == IrOp::Allocate && local_object(node)) return true;
    if (node.op == IrOp::Block || node.op == IrOp::TaskScope || node.op == IrOp::Loop) return false;
    if (!c_.has_managed_backing(node) &&
        (node.type.kind == TypeKind::Array || is_aggregate(node.type) || node.type.kind == TypeKind::Enum) &&
        (node.op == IrOp::Collection || node.op == IrOp::RepeatCollection || node.op == IrOp::Call ||
         node.op == IrOp::VirtualCall || node.op == IrOp::SchedulerCall) &&
        has_array_word(result_types(node.type, node.span))) return true;
    if (std::ranges::any_of(node.operands, [&](const auto& operand) { return needs_region(operand); })) return true;
    if (node.op == IrOp::Branch) return false;
    const auto needs = [&](const auto& child) { return needs_region(child); };
    return std::ranges::any_of(node.body, needs) || std::ranges::any_of(node.alternative, needs);
}

void FunctionCompiler::lexical_region(const std::vector<IrNode>& statements, const Span& span, std::size_t from) {
    const auto rest = std::ranges::subrange(statements.begin() + static_cast<std::ptrdiff_t>(from), statements.end());
    const auto depth =
        enter_scope(std::ranges::any_of(rest, [&](const auto& item) { return needs_region(item); }), nullptr, span);
    region(statements, from);
    end_scope(depth, span);
}

// ---------------------------------------------------------------------------
// Statements

void FunctionCompiler::region(const std::vector<IrNode>& statements, std::size_t from) {
    const auto depth = exit_stack_.size();
    for (std::size_t index = from; index < statements.size(); ++index) {
        const auto& item = statements[index];
        if (!open()) {
            // Control cannot reach the rest of the region.
            break;
        }
        statement(item);
        if (c_.debug_statements() && open()) {
            // Commit this statement's assignments before exposing the next
            // source stop. A state operation can leave an open resume block
            // whose graph still holds the assignment of its result. The new
            // block takes its position from what it runs: the next
            // statement, or none when the region ends, since after a block
            // statement (a select, an if, a scope) the header's position
            // would be a second visit of the header's line. Only the
            // debugger's build has this block.
            const auto next = new_block();
            jump(next);
            begin(next, Span{});
        }
    }
    // The Cleanup statements of the block run when it falls off its end.
    if (exit_stack_.size() > depth) {
        if (open()) leave_scopes(depth, statements.back().span, ExitEdge::Fall);
        exit_stack_.resize(depth);
    }
}

void FunctionCompiler::statement(const IrNode& node) {
    if (!current().statement_span) {
        current().statement_span = node.span;
    }
    switch (node.op) {
    case IrOp::Initialize: {
        if (c_.symbol(node.symbol).kind == SymbolKind::Global && origin_.role == Role::Start) {
            auto value = values(node.operands.front());
            write_words(nvr::StateOp::WriteGlobal, c_.global(node.symbol, node.span), {}, std::move(value), node.span);
            return;
        }
        if (c_.symbol(node.symbol).kind != SymbolKind::Local) {
            throw std::logic_error("function bodies initialize only locals");
        }
        auto it = slots_.find(node.symbol);
        if (it == slots_.end()) {
            // A tuple local is one slot for each of its words, consecutively.
            const auto& type = c_.symbol(node.symbol).type;
            it = slots_.emplace(node.symbol, new_slots(c_.word_types(type, node.span))).first;
        }
        // A deferred declaration (NIR 1.10) only creates the slots. They stay
        // uninitialized, so a read before the first store traps.
        if (is_deferred_initialize(node)) {
            deferred_.insert(node.symbol);
            return;
        }
        const auto slot = it->second;
        if (assigns_in_arms(node.operands.front(), c_.symbol(node.symbol).type)) {
            assign_arms(slot, node.operands.front());
            return;
        }
        auto value = values(node.operands.front());
        for (std::size_t i = 0; i < value.size(); ++i) assign(slot + static_cast<std::uint32_t>(i), value[i]);
        return;
    }
    case IrOp::Store:
        store(node);
        return;
    case IrOp::Discard:
        if (node.operands.front().op == IrOp::Spawn) {
            // A discarded spawn has no handle and so no result slot.
            spawn(node.operands.front(), false);
            return;
        }
        values(node.operands.front());
        return;
    case IrOp::Block:
        lexical_region(node.body, node.span);
        return;
    case IrOp::Branch:
        branch_statement(node);
        return;
    case IrOp::Loop:
        loop(node);
        return;
    case IrOp::TaskScope: {
        const auto depth = enter_scope(
            std::ranges::any_of(node.body, [&](const auto& item) { return needs_region(item); }), &node, node.span);
        const auto nothing = c_.scalar(nvr::TypeKind::Void);
        std::vector<Operand> budget;
        if (!node.operands.empty()) budget.push_back(expression(node.operands.front()));
        if (node.symbol != no_symbol) {
            // The scope's identity, for its handle.
            const auto identity = scheduler(nvr::SchedulerOp::ScopeEnter, 0, std::move(budget),
                                            c_.scalar(nvr::TypeKind::Unsigned, 64), node.span);
            auto it = slots_.find(node.symbol);
            if (it == slots_.end()) {
                it = slots_.emplace(node.symbol, new_slot(c_.scalar(nvr::TypeKind::Unsigned, 64))).first;
            }
            assign(it->second, identity);
        } else {
            scheduler(nvr::SchedulerOp::ScopeEnter, 0, std::move(budget), nothing, node.span);
        }
        region(node.body);
        end_scope(depth, node.span);
        return;
    }
    case IrOp::Return:
        return_statement(node);
        return;
    case IrOp::Break:
        leave_scopes(loops_.back().scopes, node.span, ExitEdge::Jump);
        if (open()) {
            if (c_.debug_statements()) c_.keep_stop(index_, current().index);
            jump(loops_.back().exit);
        }
        return;
    case IrOp::Continue:
        leave_scopes(loops_.back().scopes, node.span, ExitEdge::Jump);
        if (open()) {
            if (c_.debug_statements()) c_.keep_stop(index_, current().index);
            jump(loops_.back().next, loops_.back().poll_on_continue);
        }
        return;
    case IrOp::Cleanup:
        // Registered from here to every exit of the enclosing block.
        exit_stack_.push_back({ExitWorkKind::Cleanup, &node});
        return;
    case IrOp::Yield:
        yield_statement(node);
        return;
    case IrOp::Fail: {
        ExitSpec trap;
        trap.kind = nvr::ExitKind::Trap;
        if (node.text == "stale-list-view")
            trap.reason = static_cast<std::uint32_t>(nvr::TrapReason::StaleCollectionView);
        else if (node.text == "view-bounds")
            trap.reason = static_cast<std::uint32_t>(nvr::TrapReason::Bounds);
        else if (node.text == "absent-reference")
            // The unwrap of a one-word optional (optional_layout.hpp).
            trap.reason = static_cast<std::uint32_t>(nvr::TrapReason::NilReference);
        else if (node.text == "absent-optional")
            trap.reason = static_cast<std::uint32_t>(nvr::TrapReason::AbsentOptional);
        else
            trap.reason = iteration_failure;
        operation_at(node.span);
        close({trap});
        return;
    }
    case IrOp::TrapMessage: {
        auto message = expression(node.operands.front());
        ExitSpec trap;
        trap.kind = nvr::ExitKind::MessageTrap;
        trap.arguments.push_back(std::move(message));
        operation_at(node.span);
        close({trap});
        return;
    }
    case IrOp::Destroy:
        destroy(node);
        return;
    default:
        throw Diagnostic(node.span, "unsupported statement").with_code("E0801");
    }
}

void FunctionCompiler::store(const IrNode& node) {
    const auto& destination = node.operands[0];
    const auto& source = node.operands[1];
    if (destination.op == IrOp::Pending) {
        auto value = values(source);
        pending_values(destination);
        for (std::size_t i = 0; i < value.size(); ++i)
            assign(pending_->first + static_cast<std::uint32_t>(i), value[i]);
        return;
    }
    switch (destination.op) {
    case IrOp::Load: {
        const auto kind = c_.symbol(destination.symbol).kind;
        if (kind == SymbolKind::Local || kind == SymbolKind::Parameter) {
            const auto slot = slots_.at(destination.symbol);
            if (assigns_in_arms(source, destination.type)) {
                assign_arms(slot, source);
                return;
            }
            auto value = values(source);
            for (std::size_t i = 0; i < value.size(); ++i) assign(slot + static_cast<std::uint32_t>(i), value[i]);
            return;
        }
        const auto global = c_.global(resolve_global(destination), destination.span);
        write_words(nvr::StateOp::WriteGlobal, global, {}, values(source), node.span);
        return;
    }
    case IrOp::Field: {
        auto parts = groups_of({&destination.operands.front(), &source});
        auto& object = parts[0].front();
        if (is_primitive_reference(destination.operands.front().type) && c_.symbol(destination.symbol).name == "$value") {
            spill(object);
            for (auto& word : parts[1]) spill(word);
            check_borrow_owner(destination, object);
        }
        write_words(nvr::StateOp::WriteField, c_.field_index(destination.symbol, destination.span),
                    {resolve(object)}, std::move(parts[1]), node.span,
                    c_.proves_non_nil(destination.operands.front()));
        return;
    }
    case IrOp::Index: {
        auto parts = groups_of({&destination.operands[0], &destination.operands[1], &source});
        auto index = to_index(parts[1].front(), destination.operands[1].type, destination.span);
        // A tuple of several words is one aggregate element: each word is a component.
        if (parts[2].size() > 1) {
            write_words(nvr::StateOp::WriteComponent, 0, {parts[0].front(), index}, std::move(parts[2]), node.span);
        } else {
            state(nvr::StateOp::WriteElement, 0, {parts[0].front(), index, parts[2].front()},
                  c_.scalar(nvr::TypeKind::Void), node.span);
        }
        return;
    }
    default:
        throw Diagnostic(destination.span, "unsupported assignment destination").with_code("E0801");
    }
}

void FunctionCompiler::branch_statement(const IrNode& node) {
    // A trap test `if (L == nil) fail` that the nil proof decides: the
    // test reads only the slot, and its trap cannot run.
    if (c_.proves_check_redundant(node)) return;
    const auto [then_block, else_block] = branch_on(node.operands.front());
    const auto join = node.alternative.empty() ? else_block : new_block();
    begin(then_block, node.body.empty() ? node.span : node.body.front().span);
    lexical_region(node.body, node.span);
    if (open()) {
        jump(join);
    }
    if (else_block != join) {
        begin(else_block, node.alternative.front().span);
        lexical_region(node.alternative, node.span);
        if (open()) {
            jump(join);
        }
    }
    // In the debugger's build the join runs nothing of the statement's own:
    // a following statement gives it a position, and at the end of a
    // region it has none, so that the header's line is not visited again
    // after the body. An ordinary image keeps the header's position.
    begin(join, c_.debug_statements() ? Span{} : node.span);
}

// The condition C of a do-while loop as NeuraIR lowers it: a loop whose
// head tests `$do_first || C` and whose body begins by storing false in
// `$do_first`, a flag initialized to true before the loop. In a generator
// the flag has moved into the generator's state, as a field `$temp<N>`.
// Source cannot spell the `$`, and the flag's loads and the store that
// clears it carry the loop statement's own span, which no statement inside
// the loop has.
const IrNode* FunctionCompiler::do_while_condition(const IrNode& node) const {
    if (node.operands.size() != 1 || node.body.empty() || !node.alternative.empty()) return nullptr;
    const auto at_loop = [&](const Span& span) {
        return span.file == node.span.file && span.line == node.span.line && span.column == node.span.column &&
               span.offset == node.span.offset && span.length == node.span.length;
    };
    const auto flag = [&](const IrNode& value) {
        if (!at_loop(value.span) || value.symbol == no_symbol) return false;
        const auto& name = c_.symbol(value.symbol).name;
        if (value.op == IrOp::Load) return value.operands.empty() && name == "$do_first";
        return value.op == IrOp::Field && value.operands.size() == 1 && value.operands.front().op == IrOp::Receiver &&
               name.starts_with("$temp");
    };
    const auto& test = node.operands.front();
    if (test.op != IrOp::ShortCircuit || test.text != "||" || test.operands.size() != 1 || test.body.size() != 1 ||
        !flag(test.operands.front()))
        return nullptr;
    const auto& clear = node.body.front();
    if (clear.op != IrOp::Store || !at_loop(clear.span) || clear.operands.size() != 2 ||
        !flag(clear.operands.front()) || clear.operands.front().symbol != test.operands.front().symbol ||
        clear.operands.back().op != IrOp::Boolean || clear.operands.back().text != "false")
        return nullptr;
    return &test.body.front();
}

// A do-while loop in the debugger's build. The ordinary form tests the flag
// and the condition at the head, on the `do` line, and clears the flag at
// the start of the body, also on the `do` line, so the `do` line was
// visited once more than the body and the `while` line never. Here the
// first pass enters the body directly, and the body's end and `continue`
// go to a block on the condition's own position that tests it: the `do`
// line is visited once, where the flag is initialized before the loop, and
// the `while` line once per test. The flag is neither cleared nor read.
void FunctionCompiler::debug_do_while(const IrNode& node, const IrNode& condition) {
    const auto test = new_block();
    const auto body = new_block();
    const auto exit = new_block();
    jump(body);
    loops_.push_back({test, exit, node.poll, exit_stack_.size()});
    begin(body, node.body.size() > 1 ? node.body[1].span : Span{});
    lexical_region(node.body, node.span, 1);
    if (open()) {
        jump(test, node.poll);
    }
    loops_.pop_back();
    begin(test, condition.span);
    const auto depth = enter_scope(needs_region(condition), nullptr, condition.span);
    auto value = expression(condition);
    if (exit_stack_.back().token) spill(value);
    end_scope(depth, condition.span);
    value = resolve(value);
    branch(value, body, exit);
    begin(exit, node.span);
}

void FunctionCompiler::loop(const IrNode& node) {
    if (c_.debug_statements()) {
        if (const auto* condition = do_while_condition(node)) {
            debug_do_while(node, *condition);
            return;
        }
    }
    const auto head = new_block();
    jump(head);
    begin(head, node.span);
    const auto depth = enter_scope(needs_region(node.operands.front()), nullptr, node.span);
    std::uint32_t body;
    std::uint32_t exit;
    if (exit_stack_.back().token) {
        // Both edges must release the condition's storage first.
        auto condition = expression(node.operands.front());
        spill(condition);
        end_scope(depth, node.span);
        body = new_block();
        exit = new_block();
        branch(resolve(condition), body, exit);
    } else {
        std::tie(body, exit) = branch_on(node.operands.front());
        end_scope(depth, node.span);
    }
    // A latch runs after the body and on continue, then the condition is
    // tested again. A loop without one continues straight at its head.
    const auto latch = node.alternative.empty() ? head : new_block();
    // The poll of a loop rides on the exit that takes the back edge: the
    // jump from the latch, or without a latch every jump back to the head.
    const bool poll_at_head = node.poll && latch == head;
    loops_.push_back({latch, exit, poll_at_head, exit_stack_.size()});
    begin(body, node.body.empty() ? node.span : node.body.front().span);
    lexical_region(node.body, node.span);
    if (open()) {
        jump(latch, poll_at_head);
    }
    loops_.pop_back();
    if (latch != head) {
        begin(latch, node.alternative.front().span);
        lexical_region(node.alternative, node.span);
        if (open()) {
            jump(head, node.poll);
        }
    }
    batch_list_run(node, head, body, latch);
    begin(exit, node.span);
}

void FunctionCompiler::batch_list_run(const IrNode& node, std::uint32_t head, std::uint32_t body,
                                      std::uint32_t latch) {
    if (origin_.role != Role::Function || c_.debug_statements() || node.poll) return;
    const auto& function = c_.symbol(origin_.symbol);
    auto file = function.owner;
    while (file != no_symbol && c_.symbol(file).kind != SymbolKind::File) file = c_.symbol(file).owner;
    if (file == no_symbol) return;
    const auto& library = c_.symbol(file).library_path;
    const bool repeat = library == "std/collections/lists.nra" && function.name.starts_with("filled<");
    const bool copy = library == "std/io/internal/bytes.nra" && function.name == "append_range";
    const bool builder = library == "std/core/string-builder.nra" && function.name == "append";
    const bool join = library == "std/text/strings.nra" && function.name == "append_bytes";
    if (!repeat && !copy && !builder && !join) return;

    // Match the typed loop even for the standard-library helpers. Its
    // only effects must be the appends and updates to its integer index.
    const auto local = [&](const IrNode& value) {
        return value.op == IrOp::Load && slots_.contains(value.symbol);
    };
    const auto offset = [&](const IrNode& value, std::string_view op, std::string_view number) {
        return value.op == IrOp::Binary && value.text == op && local(value.operands[0]) &&
            value.operands[1].op == IrOp::Integer && value.operands[1].text == number;
    };
    const auto plus = [&](const IrNode& value, std::string_view number) { return offset(value, "+", number); };
    const auto& test = node.operands.front();
    if (test.op != IrOp::Binary) return;
    const bool quad_test = join && test.text == "<=";
    const bool advanced_index = quad_test && plus(test.operands[0], "4");
    const bool reduced_end = quad_test && offset(test.operands[1], "-", "4");
    const bool quad = advanced_index || reduced_end;
    if (!quad && test.text != "<") return;
    const auto& cursor = advanced_index ? test.operands[0].operands[0] : test.operands[0];
    const auto& limit_operand = reduced_end ? test.operands[1].operands[0] : test.operands[1];
    if (!local(cursor) || !local(limit_operand)) return;
    const auto cursor_slot = slots_.at(cursor.symbol);
    const auto end_slot = slots_.at(limit_operand.symbol);
    const auto i32 = c_.scalar(nvr::TypeKind::Signed, 32);
    if (cursor_slot == end_slot || function_.frame_types[cursor_slot] != i32 ||
        function_.frame_types[end_slot] != i32) return;

    const auto group = quad ? 4U : 1U;
    const auto stride = (quad ? "4" : "1");
    auto previous_index = cursor.symbol;
    const IrNode* increment;
    if (builder) {
        // The for-loop latch's postfix increment saves its old value in
        // one hidden local that the loop never observes after the latch.
        if (node.body.size() != 1 || node.alternative.size() != 1 || latch == head) return;
        const auto& discarded = node.alternative.front();
        if (discarded.op != IrOp::Discard || discarded.operands.front().op != IrOp::ScopedValue) return;
        const auto& scope = discarded.operands.front().body;
        if (scope.size() != 3 || scope[0].op != IrOp::Initialize || scope[0].operands.size() != 1 ||
            !local(scope[0].operands.front()) || scope[0].operands.front().symbol != cursor.symbol ||
            !local(scope[2]) || scope[2].symbol != scope[0].symbol) return;
        previous_index = scope[0].symbol;
        increment = &scope[1];
    } else {
        if (node.body.size() != group + 1 || !node.alternative.empty()) return;
        const auto& block = node.body.back();
        if (block.op != IrOp::Block || block.body.size() != 1) return;
        increment = &block.body.front();
    }
    if (increment->op != IrOp::Store || !local(increment->operands[0]) ||
        increment->operands[0].symbol != cursor.symbol || !plus(increment->operands[1], stride) ||
        increment->operands[1].operands[0].symbol != previous_index) return;

    SymbolId destination = no_symbol;
    SymbolId source = no_symbol;
    for (std::size_t i = 0; i < group; ++i) {
        const auto& discarded = node.body[i];
        if (discarded.op != IrOp::Discard || discarded.operands.front().op != IrOp::Append) return;
        const auto& operands = discarded.operands.front().operands;
        const auto& list = operands[0];
        if (builder) {
            if (list.op != IrOp::Field || list.operands.front().op != IrOp::Receiver) return;
        } else if (!local(list)) {
            return;
        }
        if (i != 0 && list.symbol != destination) return;
        destination = list.symbol;
        const auto& value = operands[1];
        if (repeat) {
            if (!local(value) || cursor.symbol == value.symbol) return;
            continue;
        }
        if (value.op != (copy ? IrOp::Index : IrOp::TextByteAt) || !local(value.operands[0]) ||
            value.type.kind != TypeKind::Integer || value.type.name != "uint8") return;
        if (i != 0 && source != value.operands[0].symbol) return;
        source = value.operands[0].symbol;
        const auto& access = value.operands[1];
        if (i == 0) {
            if (!local(access) || access.symbol != cursor.symbol) return;
        } else if (!plus(access, std::to_string(i)) || access.operands[0].symbol != cursor.symbol) {
            return;
        }
    }

    // Keep the first checked access and the original continuation. Check
    // the emitted topology as well: a different lowering may split any of
    // these expressions into more blocks and need a different step charge.
    const auto& test_exits = function_.blocks[head].exits;
    if (test_exits.size() != (quad ? 3U : 2U) || test_exits[0].kind != nvr::ExitKind::Continue ||
        test_exits[0].resume != body) return;
    const auto state_exit = [&](std::uint32_t block, nvr::StateOp op) -> nvr::Exit* {
        auto& exits = function_.blocks[block].exits;
        if (exits.empty() || exits.front().kind != nvr::ExitKind::State || exits.front().operation != op ||
            !exits.front().assignments.empty()) return nullptr;
        return &exits.front();
    };
    if (builder) {
        const auto* field = state_exit(body, nvr::StateOp::ReadField);
        if (!field) return;
        body = field->resume;
    }
    nvr::Exit* run = nullptr;
    std::uint32_t append_block = nvr::absent;
    for (std::size_t i = 0; i < group; ++i) {
        if (!repeat) {
            const auto* read = state_exit(body, nvr::StateOp::ReadElement);
            if (!read) return;
            body = read->resume;
        }
        if (function_.blocks[body].exits.size() != 1) return;
        append_block = body;
        run = state_exit(body, nvr::StateOp::AppendElement);
        if (!run) return;
        body = run->resume;
    }
    if (builder && body != latch) {
        // Normal conversion removes the empty jump from the append to
        // the for-loop latch. It contributes no step to the final image.
        const auto& jump = function_.blocks[body];
        if (!c_.jump_only(jump) || jump.exits.front().resume != latch) return;
        body = latch;
    }
    const auto& back = function_.blocks[body].exits;
    if (back.empty() || back.front().kind != nvr::ExitKind::Continue || back.front().resume != head ||
        back.front().assignments.size() != (builder ? 2U : 1U) ||
        !std::ranges::any_of(back.front().assignments, [&](const auto& a) { return a.slot == cursor_slot; })) return;

    const nvr::Value index{nvr::ValueKind::Slot, i32, cursor_slot};
    const nvr::Value limit{nvr::ValueKind::Slot, i32, end_slot};
    const auto original = *run;
    run->arguments.insert(run->arguments.begin() + 1, {index, limit});
    if (!repeat) {
        const auto source_slot = slots_.at(source);
        run->arguments.push_back({nvr::ValueKind::Slot, function_.frame_types[source_slot], source_slot});
    }
    const auto kind = repeat ? nvr::AppendRunKind::Repeat : copy ? nvr::AppendRunKind::ByteRange :
        builder ? nvr::AppendRunKind::TextFieldRange : quad ? nvr::AppendRunKind::TextQuadRange :
        nvr::AppendRunKind::TextRange;
    run->operation = nvr::StateOp::AppendRun;
    run->immediate = static_cast<std::uint32_t>(kind);
    run->result_slot = cursor_slot;

    // For common short byte appends, keep the existing inline native
    // operation. Select it in the append block, without charging an extra
    // block or moving the original checked read after the selection.
    auto& block = function_.blocks[append_block];
    if (repeat || !c_.constant_graph(block) ||
        std::ranges::any_of(original.arguments, [](const auto& v) { return v.kind != nvr::ValueKind::Slot; })) return;

    const auto frame_operand = [](const nvr::Value& value) {
        Operand operand;
        operand.kind = Operand::Kind::Slot;
        operand.type = value.type;
        operand.index = value.index;
        return operand;
    };
    BlockSynthesizer synth(c_);
    const auto end = synth.lanes(frame_operand(limit));
    const auto start = synth.lanes(frame_operand(index));
    constexpr std::uint32_t minimum_run = 16;
    const auto remaining = subtract(synth.circuit(), end, start, true).value;
    const auto small = less(synth.circuit(), remaining, constant_word(minimum_run, 32), true);
    const auto exit_for = [&](const nvr::Exit& exit, Signal selected) {
        ExitSpec spec;
        spec.kind = exit.kind;
        spec.operation = exit.operation;
        spec.immediate = exit.immediate;
        spec.result_slot = exit.result_slot;
        spec.resume = exit.resume;
        spec.when = selected;
        for (const auto& argument : exit.arguments) spec.arguments.push_back(frame_operand(argument));
        return spec;
    };
    block = synth.close({exit_for(*run, Circuit::logical_not(small)), exit_for(original, small)});
    if (c_.lift_hints()) {
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        auto difference = lift::binary("-~", i32, lift::input(i32, 0), lift::input(i32, 1));
        lift::LiftedForm form;
        form.shared = true;
        form.exit_when_true = 0;
        form.condition = lift::binary(">=", boolean, std::move(difference), lift::immediate(i32, minimum_run));
        form.schedule.push_back(form.condition);
        c_.add_hint(index_, append_block, std::move(form));
    }
}

void FunctionCompiler::destroy(const IrNode& node) {
    // Run the cleanup chain of the object's runtime class, then free it.
    auto object = expression(node.operands.front());
    c_.type_of(node.operands.front().type, node.span);
    spill(object);
    const auto tag_slot = new_slot(c_.scalar(nvr::TypeKind::Unsigned, 32));
    const auto dispatch_block = new_block();
    const auto resume = new_block();
    ExitSpec read_tag;
    read_tag.kind = nvr::ExitKind::State;
    read_tag.operation = nvr::StateOp::ReadTag;
    read_tag.arguments = {object};
    read_tag.result_slot = tag_slot;
    read_tag.resume = dispatch_block;
    operation_at(node.span);
    close({read_tag});
    object = resolve(object);
    spans_[dispatch_block] = node.span;
    c_.add_dispatch({index_, dispatch_block, node.symbol, no_symbol, tag_slot, object, {}, absent, resume});
    begin(resume, node.span);
    state(nvr::StateOp::FreeObject, 0, {object}, c_.scalar(nvr::TypeKind::Void), node.span);
}

// ---------------------------------------------------------------------------
// Expressions

bool FunctionCompiler::graph_only(const IrNode& node) const {
    switch (node.op) {
    case IrOp::Boolean:
    case IrOp::Integer:
    case IrOp::Float:
    case IrOp::String:
    case IrOp::Receiver:
    case IrOp::Reference:
        return true;
    case IrOp::Load: {
        const auto kind = c_.symbol(node.symbol).kind;
        return kind == SymbolKind::Local || kind == SymbolKind::Parameter;
    }
    case IrOp::Unary:
        return graph_only(node.operands.front());
    case IrOp::EnumConstruct:
    case IrOp::EnumProject:
        // A boxed payload is built with an allocation and read from its box.
        if (node.op == IrOp::EnumProject) {
            if (c_.boxed(node.symbol, aggregate_index(node.text).value())) return false;
        } else {
            for (std::size_t p = 0; p < c_.symbol(node.symbol).payload_types.size(); ++p)
                if (c_.boxed(node.symbol, p)) return false;
        }
        [[fallthrough]];
    case IrOp::Tuple:
    case IrOp::Project:
    case IrOp::EnumTag:
        // Words of a tuple or an enum are operands; selecting and gathering
        // them touches no state.
        return std::all_of(node.operands.begin(), node.operands.end(),
                           [this](const IrNode& operand) { return graph_only(operand); });
    case IrOp::Binary:
        return node.operands.front().type.kind != TypeKind::String &&
               std::all_of(node.operands.begin(), node.operands.end(),
                           [this](const IrNode& operand) { return graph_only(operand); });
    case IrOp::ShortCircuit:
        return graph_only(node.operands.front()) && graph_only(node.body.front()) &&
               optimization::pure_and_total(c_.program(), node.body.front());
    default:
        return false;
    }
}

// True when evaluating `node` can move arithmetic into a block of its own:
// an integer multiplication, division, or remainder, or floating-point
// arithmetic, whose operands are not both known to be immediates. Such an
// evaluation closes the current block.
bool FunctionCompiler::may_isolate(const IrNode& node) {
    const auto literal = [](const IrNode& operand) {
        return operand.op == IrOp::Integer || operand.op == IrOp::Float;
    };
    if (node.op == IrOp::Binary && node.operands.size() == 2 && !literal(node.operands[0]) &&
        !literal(node.operands[1])) {
        const bool floating = node.operands[0].type.kind == TypeKind::Float && !is_comparison(node.text);
        if (floating || node.text == "*" || node.text == "/" || node.text == "%") {
            return true;
        }
    }
    for (const auto* region : {&node.operands, &node.body}) {
        for (const auto& child : *region) {
            if (may_isolate(child)) {
                return true;
            }
        }
    }
    return false;
}

void FunctionCompiler::StoredLocals::collect(const IrNode& node) {
    const auto first = locals.size();
    if (node.op == IrOp::Store && node.operands.front().op == IrOp::Load)
        locals.push_back({node.operands.front().symbol});
    else if ((node.op == IrOp::Initialize || node.op == IrOp::TaskScope) && node.symbol != no_symbol)
        locals.push_back({node.symbol});
    bool children = false;
    for (const auto* region : {&node.operands, &node.body, &node.alternative}) {
        children = children || !region->empty();
        for (const auto& child : *region) collect(child);
    }
    if (children) below.emplace(&node, std::pair{first, locals.size()});
}

void FunctionCompiler::add_slots(StoredLocal& local, std::vector<std::uint32_t>& slots) const {
    if (local.slot == absent) {
        const auto it = slots_.find(local.symbol);
        if (it == slots_.end()) return;
        const auto& symbol = c_.symbol(local.symbol);
        local.slot = it->second;
        local.words = static_cast<std::uint32_t>(c_.value_layout(symbol.type, symbol.span).size());
    }
    if (!slots.empty() && slots.back() == local.slot + local.words - 1) return;
    for (std::uint32_t word = 0; word < local.words; ++word) slots.push_back(local.slot + word);
}

std::vector<Values> FunctionCompiler::groups_of(const std::vector<const IrNode*>& nodes) {
    // Operands are evaluated left to right. A graph value that must outlive
    // a later operand's block is spilled to a temporary slot first. So is a
    // held operand that names a slot a later operand stores to: `f(v, g(v++))`
    // passes the old value of `v`, but the call closes the block in which `v`
    // still had it. The copy is made before the operand is evaluated, so that
    // every branch inside it finds one.
    std::vector<Values> result;
    result.reserve(nodes.size());
    // The held words that may still need a home, each with the slot it reads
    // or `absent`. A word that has a home keeps it, and a word that reads no
    // slot gets one at the next operand here or never.
    struct Held {
        std::uint32_t slot;
        Operand* word;
    };
    std::vector<Held> unsettled;
    for (const auto* node : nodes) {
        std::optional<StoredLocals> outer;
        if (!graph_only(*node) || may_isolate(*node)) {
            std::vector<std::uint32_t> stored;
            if (std::ranges::any_of(unsettled, [](const Held& held) { return held.slot != absent; })) {
                auto part = stored_.below.find(node);
                if (part == stored_.below.end()) {
                    outer = std::exchange(stored_, {});
                    stored_.collect(*node);
                    part = stored_.below.find(node);
                }
                if (part != stored_.below.end()) {
                    const auto [first, last] = part->second;
                    for (auto& local : std::span(stored_.locals).subspan(first, last - first))
                        add_slots(local, stored);
                    std::ranges::sort(stored);
                }
            }
            const auto least = stored.empty() ? absent : stored.front();
            const auto settle = [&](const Held& held) {
                if (held.slot == absent) {
                    spill(*held.word);
                    return true;
                }
                if (!block_) return false;
                if (held.slot >= least && std::ranges::binary_search(stored, held.slot)) {
                    give_home(*held.word);
                    return true;
                }
                if (!current().synth.pending().contains(held.slot)) return false;
                spill(*held.word);
                return held.word->home != absent;
            };
            // In the order the operands were written, which numbers the homes.
            std::size_t kept = 0;
            for (const auto held : unsettled) {
                if (!settle(held)) unsettled[kept++] = held;
            }
            unsettled.resize(kept);
        }
        result.push_back(values(*node));
        if (outer) stored_ = std::move(*outer);
        for (auto& word : result.back())
            unsettled.push_back({word.kind == Operand::Kind::Slot && word.home == absent ? word.index : absent, &word});
    }
    for (auto& group : result) {
        for (auto& word : group) word = resolve(word);
    }
    return result;
}

std::vector<Values> FunctionCompiler::groups(const std::vector<IrNode>& nodes, std::size_t first) {
    std::vector<const IrNode*> pointers;
    for (std::size_t i = first; i < nodes.size(); ++i) {
        pointers.push_back(&nodes[i]);
    }
    return groups_of(pointers);
}

Values FunctionCompiler::flatten(const std::vector<Values>& groups) {
    Values result;
    for (const auto& group : groups) result.insert(result.end(), group.begin(), group.end());
    return result;
}

std::vector<Operand> FunctionCompiler::sequence(const std::vector<IrNode>& nodes, std::size_t first) {
    return flatten(groups(nodes, first));
}

IntegerFormat FunctionCompiler::integer_format(const IrType& type, const Span& span) const {
    const auto& t = c_.type_at(c_.type_of(type, span));
    if (t.kind != nvr::TypeKind::Signed && t.kind != nvr::TypeKind::Unsigned) {
        throw Diagnostic(span, "arithmetic requires an integer type").with_code("E0899");
    }
    return {t.width, t.kind == nvr::TypeKind::Signed};
}

Operand FunctionCompiler::integer_literal(const IrNode& node) {
    const auto type = c_.type_of(node.type, node.span);
    return immediate(type, c_.literal(node, type).value());
}

Operand FunctionCompiler::choose(const Operand& condition, const Operand& yes, const Operand& no) {
    const auto test = lanes(condition).front();
    auto word = lanes(yes);
    const auto other = lanes(no);
    for (std::size_t i = 0; i < word.size(); ++i)
        word[i] = current().synth.circuit().choose(test, word[i], other[i]);
    return bits(yes.type, std::move(word));
}

Values FunctionCompiler::reference_cast(const IrNode& node) {
    auto inputs = values(node.operands.front());
    const auto type = c_.type_of(node.type, node.span);
    return {state(nvr::StateOp::ClassCast, c_.layout(node.type.symbol, node.span), inputs, type, node.span)};
}

// Every inactive handle is overwritten. The collector sees precisely the
// text and object words of this layout, never scalar bits as a handle.
Values FunctionCompiler::pack_any(const IrNode& node) {
    const auto& operand = node.operands.front();
    const auto tag = any_tag(operand.type).value();
    auto source = values(operand);
    const auto types = c_.word_types(node.type, node.span);
    Values packed;
    for (auto type : types) packed.push_back(zero_word(type, node.span));
    packed[0] = immediate(types[0], tag);
    if (operand.type.kind == TypeKind::Object) {
        packed[3] = source.front();
    } else if (operand.type.kind == TypeKind::String) {
        packed[2] = source.front();
    } else {
        auto word = lanes(source.front());
        word.resize(64, Signal::of(0));
        packed[1] = bits(types[1], std::move(word));
    }
    return packed;
}

Values FunctionCompiler::unpack_any(const IrNode& node) {
    auto packed = values(node.operands.front());
    if (node.type.kind == TypeKind::Object) return {packed.begin() + 3, packed.end()};
    if (node.type.kind == TypeKind::String) return {packed[2]};
    auto word = lanes(packed[1]);
    const auto type = c_.type_of(node.type, node.span);
    const auto& scalar = c_.type_at(type);
    word.resize(scalar.kind == nvr::TypeKind::Bool ? 1 : scalar.width);
    return {bits(type, std::move(word))};
}

Values FunctionCompiler::values(const IrNode& node) {
    if (node.op == IrOp::Pending) return pending_values(node);
    if (!c_.inline_value(node.type)) return {expression(node)};
    switch (node.op) {
    case IrOp::AnyPack: return pack_any(node);
    case IrOp::AnyUnpack: return unpack_any(node);
    case IrOp::Tuple: {
        return flatten(groups(node.operands));
    }
    case IrOp::EnumConstruct:
        return aggregate_value(node.type, node.symbol, groups(node.operands), node.text, node.span);
    case IrOp::Load:
    case IrOp::Field:
    case IrOp::Index:
    case IrOp::Project:
    case IrOp::EnumProject:
        return select(node, every_word(c_.value_layout(node.type, node.span).size()));
    case IrOp::Call:
    case IrOp::VirtualCall:
    case IrOp::ExternalCall:
        return call(node);
    case IrOp::ScopedValue:
        for (std::size_t i = 0; i + 1 < node.body.size(); ++i) {
            statement(node.body[i]);
            if (!open()) begin(new_block(), node.span);
        }
        return values(node.body.back());
    case IrOp::SelectValue:
        return select_values(node);
    case IrOp::SchedulerCall:
        return scheduler_call(node);
    case IrOp::TextFromUtf8: {
        // The runtime builds the pair of validity and text as a heap object.
        auto input = expression(node.operands.front());
        const auto boxed = c_.boxed_type(node.type, node.span);
        const auto handle = state(nvr::StateOp::TextFromUtf8, c_.type_at(boxed).reference, {input}, boxed, node.span);
        return unbox(node.type, handle, node.span);
    }
    default:
        break;
    }
    throw Diagnostic(node.span, "this operation is not supported by IRtoNeuronConversion").with_code("E0801");
}

Values FunctionCompiler::select(const IrNode& node, const std::vector<std::size_t>& positions) {
    const auto types = c_.word_types(node.type, node.span);
    switch (node.op) {
    case IrOp::Project: {
        // The element's words are at the element's positions in the base.
        const auto& base = node.operands.front();
        const auto& element = c_.value_layout(base.type, node.span).elements.at(aggregate_index(node.text).value());
        std::vector<std::size_t> inner;
        for (const auto position : positions) inner.push_back(element.at(position));
        return select(base, inner);
    }
    case IrOp::Load: {
        const auto kind = c_.symbol(node.symbol).kind;
        if (kind == SymbolKind::Local || kind == SymbolKind::Parameter)
            return slots_at(slots_.at(node.symbol), positions);
        if (kind == SymbolKind::Global) {
            const auto global = c_.global(resolve_global(node), node.span);
            return read_words(nvr::StateOp::ReadGlobal, global, {}, types, positions, node.span);
        }
        throw Diagnostic(node.span, "unsupported load").with_code("E0801");
    }
    case IrOp::Field: {
        auto object = expression(node.operands.front());
        return read_words(nvr::StateOp::ReadField, c_.field_index(node.symbol, node.span), {object}, types, positions,
                          node.span, c_.proves_non_nil(node.operands.front()));
    }
    case IrOp::EnumProject: {
        // The payload's words are at their pooled positions in the enum.
        const auto& base = node.operands.front();
        const auto position = aggregate_index(node.text).value();
        const auto& payload = c_.payload_words(base.type, node.symbol, position, node.span);
        // A boxed payload is one word, and its words are the box's fields.
        // A projection of a variant that is not active reads a nil box and
        // traps; lowering projects only after testing the variant.
        if (c_.boxed(node.symbol, position))
            return unbox_payload(node.type, select(base, {payload.front()}).front(), positions, node.span);
        std::vector<std::size_t> inner;
        for (const auto position : positions) inner.push_back(payload.at(position));
        return select(base, inner);
    }
    case IrOp::Index: {
        auto operands = sequence(node.operands);
        auto index = to_index(operands[1], node.operands[1].type, node.span);
        // An inline value of several words is one aggregate element, and
        // each word is a component of it; one of one word is a plain element.
        if (types.size() == 1)
            return {state(nvr::StateOp::ReadElement, 0, {operands[0], index}, types.front(), node.span)};
        return read_words(nvr::StateOp::ReadComponent, 0, {operands[0], index}, types, positions, node.span);
    }
    default: {
        const auto all = values(node);
        Values result;
        for (const auto position : positions) result.push_back(all.at(position));
        return result;
    }
    }
}

Operand FunctionCompiler::expression(const IrNode& node) {
    if (c_.inline_value(node.type))
        throw std::logic_error("an inline value reached the one-word path at " + node.span.file + ":" +
                               std::to_string(node.span.line));
    switch (node.op) {
    case IrOp::Pending: return pending_values(node).front();
    case IrOp::AnyTag: return values(node.operands.front())[0];
    case IrOp::AnyUnpack: return unpack_any(node).front();
    case IrOp::ValueEquals:
    case IrOp::ValueHash:
    case IrOp::ValueText:
        // A ValueEquals whose text is "==" is a structural `==` (a record's).
        return value_member(node.op, node.operands.front().type, sequence(node.operands), node.span,
                            node.op == IrOp::ValueEquals && node.text == "==");
    case IrOp::Nil:
        return immediate(c_.type_of(node.type, node.span), 0);
    case IrOp::ClassHash:
        return state(nvr::StateOp::ClassHash, 0, {expression(node.operands.front())},
                     c_.type_of(node.type, node.span), node.span);
    case IrOp::ClassText: {
        const auto object = expression(node.operands.front());
        Operand name;
        name.kind = Operand::Kind::Constant;
        name.type = c_.scalar(nvr::TypeKind::Text);
        const auto cls = origin_.receiver == no_symbol ? node.operands.front().type.symbol : origin_.receiver;
        name.index = c_.text_constant(c_.qualified(cls), node.span);
        return state(nvr::StateOp::ClassText, 0, {object, name}, name.type, node.span);
    }
    case IrOp::ClassCast:
        return reference_cast(node).front();
    case IrOp::ClassIs: {
        const auto object = expression(node.operands.front());
        const bool test = node.op == IrOp::ClassIs;
        const auto& target = test ? node.type_arguments.front() : node.type;
        return state(test ? nvr::StateOp::ClassIs : nvr::StateOp::ClassCast,
                     c_.layout(target.symbol, node.span), {object},
                     c_.type_of(node.type, node.span), node.span);
    }
    case IrOp::Boolean:
        return immediate(c_.scalar(nvr::TypeKind::Bool), node.text == "true" ? 1 : 0);
    case IrOp::Integer:
        return integer_literal(node);
    case IrOp::String: {
        Operand result;
        result.kind = Operand::Kind::Constant;
        result.type = c_.scalar(nvr::TypeKind::Text);
        result.index = c_.text_constant(node.text, node.span);
        return result;
    }
    case IrOp::Float: {
        const auto type = c_.type_of(node.type, node.span);
        return immediate(type, c_.literal(node, type).value());
    }
    case IrOp::Load:
        return load(node);
    case IrOp::Field: {
        auto object = expression(node.operands.front());
        if (is_primitive_reference(node.operands.front().type) && c_.symbol(node.symbol).name == "$value") {
            spill(object);
            check_borrow_owner(node, object);
        }
        return state(nvr::StateOp::ReadField, c_.field_index(node.symbol, node.span), {resolve(object)},
                     c_.type_of(node.type, node.span), node.span, c_.proves_non_nil(node.operands.front()));
    }
    case IrOp::Reference: {
        const auto type = c_.type_of(node.type, node.span);
        if (const auto value = c_.literal(node, type)) {
            return immediate(type, *value);
        }
        break;
    }
    case IrOp::Receiver:
        return receiver_value(node);
    case IrOp::Unary:
        return unary(node);
    case IrOp::Binary:
        return binary(node);
    case IrOp::ShortCircuit:
        return short_circuit(node);
    case IrOp::ComparisonChain:
        statement(node.body.front());
        return expression(node.body.back());
    case IrOp::ScopedValue:
        for (std::size_t i = 0; i + 1 < node.body.size(); ++i) {
            statement(node.body[i]);
            // An unconditional trap can make the remaining expression
            // unreachable. Its disconnected blocks are removed at the end.
            if (!open()) begin(new_block(), node.span);
        }
        return expression(node.body.back());
    case IrOp::SelectValue:
        return select_values(node).front();
    case IrOp::Call:
    case IrOp::VirtualCall:
    case IrOp::ExternalCall:
        return call(node).front();
    case IrOp::MakeClosure:
    case IrOp::CallClosure:
        throw Diagnostic(node.span, "function values must be specialized before conversion").with_code("E0801");
    case IrOp::Spawn:
        return spawn(node);
    case IrOp::SchedulerCall:
        return scheduler_call(node).front();
    case IrOp::Allocate:
        return allocate(node);
    case IrOp::Project:
    case IrOp::EnumProject:
        // One element of a tuple or one payload of an enum: its word, read
        // without the others.
        return select(node, {0}).front();
    case IrOp::EnumTag:
        // The tag is an enum's first word.
        return select(node.operands.front(), {0}).front();
    case IrOp::Collection: {
        auto elements = sequence(node.operands);
        const auto type = c_.type_of(node.type, node.span);
        if (c_.uses_region(node)) {
            elements.insert(elements.begin(), region_token());
            return state(nvr::StateOp::RegionCollection, type, std::move(elements), type, node.span);
        }
        return state(nvr::StateOp::AllocateCollection, type, std::move(elements), type, node.span);
    }
    case IrOp::RepeatCollection: {
        auto arguments = sequence(node.operands);
        const auto type = c_.type_of(node.type, node.span);
        if (c_.uses_region(node)) {
            arguments.insert(arguments.begin(), region_token());
            return state(nvr::StateOp::RegionRepeat, type, std::move(arguments), type, node.span);
        }
        return state(nvr::StateOp::RepeatCollection, type, std::move(arguments), type, node.span);
    }
    case IrOp::Index: {
        auto operands = sequence(node.operands);
        auto index = to_index(operands[1], node.operands[1].type, node.span);
        return state(nvr::StateOp::ReadElement, 0, {operands[0], index}, c_.type_of(node.type, node.span), node.span);
    }
    case IrOp::TextLength:
    case IrOp::Length: {
        // ReadLength yields uint64; `length` is int32. Lengths beyond int32
        // cannot occur within NVM's heap limits, but the narrowing is still
        // checked.
        auto collection = expression(node.operands.front());
        const auto u64 = c_.scalar(nvr::TypeKind::Unsigned, 64);
        const auto length = state(nvr::StateOp::ReadLength, 0, {collection}, u64, node.span);
        auto narrowed = convert_integer(current().synth.circuit(), lanes(length), false, 32, true);
        fail_when(narrowed.failure, arithmetic_failure, node.span);
        const auto type = c_.type_of(node.type, node.span);
        return described(bits(type, std::move(narrowed.value)), convert_form(type, length));
    }
    case IrOp::TextByteAt:
    case IrOp::TextSlice: {
        auto arguments = sequence(node.operands);
        for (std::size_t i = 1; i < arguments.size(); ++i)
            arguments[i] = to_index(arguments[i], node.operands[i].type, node.span);
        const auto operation = node.op == IrOp::TextSlice ? nvr::StateOp::TextSlice : nvr::StateOp::ReadElement;
        return state(operation, 0, std::move(arguments), c_.type_of(node.type, node.span), node.span);
    }
    case IrOp::TextFromUtf8: {
        auto input = expression(node.operands.front());
        const auto result = c_.type_of(node.type, node.span);
        return state(nvr::StateOp::TextFromUtf8, c_.type_at(result).reference, {input}, result, node.span);
    }
    case IrOp::TypeOf:
        // specialize() expands every typeof of a concrete type.
        throw Diagnostic(node.span, "typeof was not expanded before conversion").with_code("E0899");
    case IrOp::Reflect:
        // specialize() expands every reflection intrinsic (reflect.cpp).
        throw Diagnostic(node.span, "a reflection intrinsic was not expanded before conversion").with_code("E0899");
    case IrOp::ConcatText: {
        // A string chain (docs/design/Expressions030.md): the operands in
        // written order, then one NVR 1.9 concat-text.
        auto arguments = sequence(node.operands);
        return state(nvr::StateOp::ConcatText, 0, std::move(arguments), c_.type_of(node.type, node.span), node.span);
    }
    case IrOp::TextEqual: {
        auto arguments = sequence(node.operands);
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        auto equal = state(nvr::StateOp::TextEqual, 0, std::move(arguments), boolean, node.span);
        if (node.text == "==") return equal;
        auto different = bits(boolean, {Circuit::logical_not(lanes(equal).front())});
        return described(std::move(different), unary_form("!", boolean, equal));
    }
    case IrOp::ReinterpretFloat: {
        auto input = expression(node.operands.front());
        return bits(c_.type_of(node.type, node.span), lanes(input));
    }
    case IrOp::RetainCellStorage: {
        auto cell = expression(node.operands.front());
        return state(nvr::StateOp::RetainCellStorage, 0, {cell}, cell.type, node.span);
    }
    case IrOp::RetainObjectStorage: {
        auto target = expression(node.operands.front());
        return state(nvr::StateOp::RetainObjectStorage, 0, {target}, target.type, node.span);
    }
    case IrOp::RegisterSoftCell: {
        auto soft = expression(node.operands.front());
        return state(nvr::StateOp::RegisterSoftCell, 0, {soft}, soft.type, node.span);
    }
    case IrOp::CollectionVersion: {
        auto list = expression(node.operands.front());
        return state(nvr::StateOp::ReadVersion, 0, {list}, c_.scalar(nvr::TypeKind::Unsigned, 64), node.span);
    }
    case IrOp::Convert:
        return convert(node);
    case IrOp::Append: {
        auto operands = sequence(node.operands);
        return state(nvr::StateOp::AppendElement, 0, std::move(operands), c_.scalar(nvr::TypeKind::Void), node.span);
    }
    case IrOp::RemoveAt: {
        auto operands = sequence(node.operands);
        auto index = to_index(operands[1], node.operands[1].type, node.span);
        return state(nvr::StateOp::RemoveElement, 0, {operands[0], index}, c_.scalar(nvr::TypeKind::Void), node.span);
    }
    case IrOp::BaseInitialize: {
        auto parts = groups(node.operands);
        parts.front().resize(1);
        auto operands = flatten(parts);
        return invoke(c_.constructor(c_.symbol(self_class_).base, node.symbol), std::move(operands),
                      c_.scalar(nvr::TypeKind::Void), node.span);
    }
    default:
        break;
    }
    throw Diagnostic(node.span, "this operation is not supported by IRtoNeuronConversion").with_code("E0801");
}

Operand FunctionCompiler::load(const IrNode& node) {
    const auto kind = c_.symbol(node.symbol).kind;
    if (kind == SymbolKind::Local || kind == SymbolKind::Parameter) {
        return slot_operand(slots_.at(node.symbol));
    }
    if (kind == SymbolKind::Global) {
        const auto global = c_.global(resolve_global(node), node.span);
        return state(nvr::StateOp::ReadGlobal, global, {}, c_.global_at(global).type, node.span);
    }
    throw Diagnostic(node.span, "unsupported load").with_code("E0801");
}

Operand FunctionCompiler::receiver_value(const IrNode& node) {
    if (self_slot_ == absent) {
        throw Diagnostic(node.span, "a module is not a value").with_code("E0899");
    }
    return slot_operand(self_slot_);
}

SymbolId FunctionCompiler::module_of(const IrNode& receiver) const {
    if (receiver.op == IrOp::Reference && receiver.symbol != no_symbol) {
        const auto& item = c_.symbol(receiver.symbol);
        if (item.kind == SymbolKind::Module) {
            return receiver.symbol;
        }
        if (item.kind == SymbolKind::Import) {
            return item.type.symbol;
        }
    }
    if (receiver.op == IrOp::Receiver && c_.symbol(receiver.symbol).kind == SymbolKind::Module &&
        receiver_module_ != no_symbol) {
        return receiver_module_;
    }
    throw Diagnostic(receiver.span, "unsupported module receiver").with_code("E0801");
}

SymbolId FunctionCompiler::resolve_global(const IrNode& node) {
    if (node.operands.empty()) {
        return node.symbol;
    }
    const auto& qualifier = node.operands.front();
    if (qualifier.type.kind == TypeKind::Module)
        return c_.resolve_member(module_of(qualifier), node.symbol);
    expression(qualifier);
    return node.symbol;
}

Operand FunctionCompiler::unary(const IrNode& node) {
    const auto operand = expression(node.operands.front());
    if (node.text == "!") {
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        auto result = bits(boolean, {Circuit::logical_not(lanes(operand).front())});
        return described(std::move(result), unary_form("!", boolean, operand));
    }
    if (node.text == "~") {
        auto word = lanes(operand);
        std::ranges::transform(word, word.begin(), Circuit::logical_not);
        const auto type = c_.type_of(node.type, node.span);
        return described(bits(type, std::move(word)), unary_form("~", type, operand));
    }
    if (node.type.kind == TypeKind::Float) {
        const auto type = c_.type_of(node.type, node.span);
        auto negated = bits(type, float_negate(lanes(operand)));
        return described(std::move(negated), unary_form("neg", type, operand));
    }
    const auto format = integer_format(node.type, node.span);
    const auto input = lanes(operand);
    auto result = negate(current().synth.circuit(), input, format.is_signed);
    fail_when(result.failure, arithmetic_failure, node.span);
    const auto type = c_.type_of(node.type, node.span);
    return described(bits(type, std::move(result.value)), unary_form("neg", type, operand));
}

Operand FunctionCompiler::binary(const IrNode& node) {
    const auto& op = node.text;
    const auto& operand_type = node.operands.front().type;
    if (operand_type.kind == TypeKind::Object) {
        const auto parts = groups(node.operands);
        const Values operands{parts[0].front(), parts[1].front()};
        const auto left = lanes(operands[0]);
        const auto right = lanes(operands[1]);
        const auto same = equal(current().synth.circuit(), left, right);
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        return described(bits(boolean, {op == "==" ? same : Circuit::logical_not(same)}),
                         binary_form(op, boolean, operands[0], operands[1]));
    }
    if (operand_type.kind == TypeKind::String) {
        auto operands = sequence(node.operands);
        return invoke({Role::Concatenate, no_symbol, no_symbol}, std::move(operands),
                      c_.scalar(nvr::TypeKind::Text), node.span);
    }
    auto operands = sequence(node.operands);
    if (operand_type.kind == TypeKind::Float) {
        return float_binary(node, operands[0], operands[1]);
    }
    if ((op == "*" || op == "/" || op == "%") && operands[0].kind != Operand::Kind::Immediate &&
        operands[1].kind != Operand::Kind::Immediate) {
        return isolated_arithmetic(node, operands[0], operands[1], integer_format(operand_type, node.span));
    }
    const auto a = lanes(operands[0]);
    const auto b = lanes(operands[1]);
    auto& circuit = current().synth.circuit();
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    // What the operation computes, for the block's LIFT hint.
    const auto form = [&](std::uint32_t type) { return binary_form(op, type, operands[0], operands[1]); };
    if (operand_type.kind == TypeKind::Bool) {
        const auto same = Circuit::logical_not(circuit.logical_xor(a.front(), b.front()));
        return described(bits(boolean, {op == "==" ? same : Circuit::logical_not(same)}), form(boolean));
    }
    const auto format = integer_format(operand_type, node.span);
    const auto result_type = c_.type_of(node.type, node.span);
    if (is_shift(op)) {
        auto result = shift(circuit, a, b, op == ">>", format.is_signed);
        fail_when(result.failure, arithmetic_failure, node.span);
        return described(bits(result_type, std::move(result.value)), form(result_type));
    }
    if (is_bitwise_binary(op)) {
        Word result;
        result.reserve(a.size());
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (op == "&") {
                result.push_back(circuit.logical_and(a[i], b[i]));
            } else if (op == "|") {
                result.push_back(circuit.logical_or(a[i], b[i]));
            } else {
                result.push_back(circuit.logical_xor(a[i], b[i]));
            }
        }
        return described(bits(result_type, std::move(result)), form(result_type));
    }
    if (is_comparison(op)) {
        Signal result;
        if (op == "==") {
            result = equal(circuit, a, b);
        } else if (op == "!=") {
            result = Circuit::logical_not(equal(circuit, a, b));
        } else if (op == "<") {
            result = less(circuit, a, b, format.is_signed);
        } else if (op == ">") {
            result = less(circuit, b, a, format.is_signed);
        } else if (op == "<=") {
            result = Circuit::logical_not(less(circuit, b, a, format.is_signed));
        } else {
            result = Circuit::logical_not(less(circuit, a, b, format.is_signed));
        }
        return described(bits(boolean, {result}), form(boolean));
    }
    Checked result;
    if (op == "+") {
        result = add(circuit, a, b, format.is_signed);
    } else if (op == "-") {
        result = subtract(circuit, a, b, format.is_signed);
    } else if (op == "*") {
        result = multiply(circuit, a, b, format.is_signed);
    } else if (op == "/") {
        result = divide(circuit, a, b, format.is_signed);
    } else if (op == "%") {
        result = remainder(circuit, a, b, format.is_signed);
    } else {
        throw Diagnostic(node.span, "operator '" + op + "' is not supported").with_code("E0801");
    }
    fail_when(result.failure, arithmetic_failure, node.span);
    return described(bits(result_type, std::move(result.value)), form(result_type));
}

Operand FunctionCompiler::isolated_arithmetic(const IrNode& node, Operand left, Operand right,
                                              IntegerFormat format) {
    // A multiplier or divider between two variable operands is the largest
    // circuit the converter emits. It gets a block of its own whose graph
    // reads only the two operands, so every site with the same type and
    // operation shares one graph record.
    spill(left);
    spill(right);
    const auto own = new_block();
    jump(own);
    begin(own, node.span);
    const auto a = lanes(left);
    const auto b = lanes(right);
    auto& circuit = current().synth.circuit();
    auto result = node.text == "*"   ? multiply(circuit, a, b, format.is_signed)
                  : node.text == "/" ? divide(circuit, a, b, format.is_signed)
                                     : remainder(circuit, a, b, format.is_signed);
    fail_when(result.failure, arithmetic_failure, node.span);
    const auto type = c_.type_of(node.type, node.span);
    auto value = described(bits(type, std::move(result.value)), binary_form(node.text, type, left, right));
    spill(value);
    const auto next = new_block();
    jump(next);
    begin(next, node.span);
    return resolve(value);
}

FloatFormat FunctionCompiler::float_of(const IrType& type) const {
    return float_format(type).value();
}

Operand FunctionCompiler::float_binary(const IrNode& node, Operand left, Operand right) {
    // Arithmetic between two variables gets a block of its own, like integer
    // multiplication: the circuits are large and every site with the same
    // operation and format shares one graph. Comparisons stay inline.
    const auto& op = node.text;
    const auto format = float_of(node.operands.front().type);
    const auto compute = [&](Circuit& circuit, const Word& a, const Word& b) {
        if (op == "+") return float_add(circuit, a, b, format);
        if (op == "-") return float_subtract(circuit, a, b, format);
        if (op == "*") return float_multiply(circuit, a, b, format);
        return float_divide(circuit, a, b, format);
    };
    if (is_comparison(op)) {
        const auto comparison = op == "==" ? FloatComparison::Equal
                              : op == "!=" ? FloatComparison::NotEqual
                              : op == "<"  ? FloatComparison::Less
                              : op == "<=" ? FloatComparison::LessEqual
                              : op == ">"  ? FloatComparison::Greater
                                           : FloatComparison::GreaterEqual;
        const auto a = lanes(left);
        const auto b = lanes(right);
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        return described(bits(boolean, {float_compare(current().synth.circuit(), a, b, format, comparison)}),
                         binary_form(op, boolean, left, right));
    }
    const auto type = c_.type_of(node.type, node.span);
    if (left.kind == Operand::Kind::Immediate || right.kind == Operand::Kind::Immediate) {
        const auto a = lanes(left);
        const auto b = lanes(right);
        return described(bits(type, compute(current().synth.circuit(), a, b)), binary_form(op, type, left, right));
    }
    spill(left);
    spill(right);
    const auto own = new_block();
    jump(own);
    begin(own, node.span);
    const auto a = lanes(left);
    const auto b = lanes(right);
    auto value = described(bits(type, compute(current().synth.circuit(), a, b)), binary_form(op, type, left, right));
    spill(value);
    const auto next = new_block();
    jump(next);
    begin(next, node.span);
    return resolve(value);
}

Operand FunctionCompiler::convert(const IrNode& node) {
    const auto& source = node.operands.front();
    const auto operand = expression(source);
    auto& circuit = current().synth.circuit();
    const auto type = c_.type_of(node.type, node.span);
    if (source.type.kind == TypeKind::Float && node.type.kind == TypeKind::Float) {
        auto result = bits(type, float_convert(circuit, lanes(operand), float_of(source.type), float_of(node.type)));
        return described(std::move(result), convert_form(type, operand));
    }
    if (node.type.kind == TypeKind::Float) {
        const auto from = integer_format(source.type, source.span);
        auto result = bits(type, float_from_integer(circuit, lanes(operand), from.is_signed, float_of(node.type)));
        return described(std::move(result), convert_form(type, operand));
    }
    const auto to = integer_format(node.type, node.span);
    Checked result;
    if (source.type.kind == TypeKind::Float) {
        result = float_to_integer(circuit, lanes(operand), float_of(source.type), to.bits, to.is_signed);
    } else {
        const auto from = integer_format(source.type, source.span);
        result = convert_integer(circuit, lanes(operand), from.is_signed, to.bits, to.is_signed);
    }
    fail_when(result.failure, arithmetic_failure, node.span);
    return described(bits(type, std::move(result.value)), convert_form(type, operand));
}

Operand FunctionCompiler::scalar_member(IrOp op, const IrType& type, std::vector<Operand> operands,
                                        const Span& span) {
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    const auto hash_type = c_.scalar(nvr::TypeKind::Unsigned, 32);
    if (type.kind == TypeKind::String) {
        if (op == IrOp::ValueText) return operands.front();
        if (op == IrOp::ValueEquals)
            return state(nvr::StateOp::TextEqual, 0, std::move(operands), boolean, span);
        // String.hash_code and Std.Text.Strings.hash share the wrapping
        // polynomial over UTF-8 bytes and the same KERN entry.
        const auto entry = c_.kernel_entry({"neura.hash.string", 1, {operands.front().type}, hash_type}, span);
        return state(nvr::StateOp::Kernel, entry, std::move(operands), hash_type, span);
    }
    if (op == IrOp::ValueText) {
        const auto text = c_.scalar(nvr::TypeKind::Text);
        if (type.kind == TypeKind::Char)
            return invoke({Role::CharText, no_symbol, no_symbol}, std::move(operands), text, span);
        if (type.kind == TypeKind::Enum) {
            for (const auto& variant : c_.program().symbols) {
                if (variant.kind != SymbolKind::Variant || variant.owner != type.symbol) continue;
                Operand name;
                name.kind = Operand::Kind::Constant;
                name.type = text;
                name.index = c_.text_constant(variant.name, span);
                operands.push_back(std::move(name));
            }
        }
        return state(nvr::StateOp::ScalarText, 0, std::move(operands), text, span);
    }

    auto& circuit = current().synth.circuit();
    const auto normalized = [&](const Operand& operand) {
        if (type.kind == TypeKind::Float) return float_canonical_bits(circuit, lanes(operand), float_of(type));
        return lanes(operand);
    };
    auto first = normalized(operands.front());
    if (op == IrOp::ValueEquals) {
        auto result = bits(boolean, {equal(circuit, first, normalized(operands[1]))});
        const auto name = type.kind == TypeKind::Float ? "equals" : "==";
        return described(std::move(result), binary_form(name, boolean, operands[0], operands[1]));
    }

    if (type.kind == TypeKind::Bool) {
        const auto true_hash = constant_word(1231, 32);
        const auto false_hash = constant_word(1237, 32);
        Word hash;
        for (std::size_t bit = 0; bit < 32; ++bit)
            hash.push_back(circuit.choose(first.front(), true_hash[bit], false_hash[bit]));
        auto result = bits(hash_type, std::move(hash));
        return described(std::move(result), unary_form("hash", hash_type, operands.front()));
    }
    if (first.size() == 64) {
        for (std::size_t bit = 0; bit < 32; ++bit)
            first[bit] = circuit.logical_xor(first[bit], first[bit + 32]);
        first.resize(32);
    } else if (first.size() < 32) {
        const bool signed_integer = type.kind == TypeKind::Integer && integer_format(type, span).is_signed;
        const auto extension = signed_integer ? first.back() : Signal::of(0);
        first.resize(32, extension);
    }
    auto result = bits(hash_type, std::move(first));
    return described(std::move(result), unary_form("hash", hash_type, operands.front()));
}

Operand FunctionCompiler::short_circuit(const IrNode& node) {
    const bool conjunction = node.text == "&&";
    const auto& right = node.body.front();
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    if (graph_only(node)) {
        // Evaluating the right operand cannot fail or have an effect, so the
        // graph may compute both operands.
        const auto left = expression(node.operands.front());
        const auto a = lanes(left).front();
        const auto right_value = expression(right);
        const auto b = lanes(right_value).front();
        auto& circuit = current().synth.circuit();
        return described(bits(boolean, {conjunction ? circuit.logical_and(a, b) : circuit.logical_or(a, b)}),
                         binary_form(node.text, boolean, left, right_value));
    }
    const auto left = expression(node.operands.front());
    const auto result = new_slot(boolean);
    const auto evaluate_right = new_block();
    const auto join = new_block();
    const auto bit = lanes(left).front();
    // The left operand alone decides the result when it is false for &&
    // or true for ||.
    ExitSpec decided;
    decided.kind = nvr::ExitKind::Continue;
    decided.when = conjunction ? Circuit::logical_not(bit) : bit;
    decided.resume = join;
    decided.assignments.emplace_back(result, immediate(boolean, conjunction ? 0 : 1));
    ExitSpec undecided;
    undecided.kind = nvr::ExitKind::Continue;
    undecided.when = Circuit::logical_not(decided.when);
    undecided.resume = evaluate_right;
    // Exit 0 continues to the right operand when the left one is true for
    // && and false for ||.
    current().condition = form_of(left);
    current().exit_when_true = conjunction ? 0 : 1;
    close({undecided, decided});
    begin(evaluate_right, right.span);
    auto value = expression(right);
    ExitSpec done;
    done.kind = nvr::ExitKind::Continue;
    done.resume = join;
    done.assignments.emplace_back(result, value);
    close({done});
    begin(join, node.span);
    return slot_operand(result);
}

Values FunctionCompiler::call(const IrNode& node) {
    if (node.op == IrOp::ExternalCall) {
        return external_call(node);
    }
    const auto& target = c_.symbol(node.symbol);
    if (!node.type_arguments.empty() || !target.generics.empty()) {
        throw Diagnostic(node.span, "generic function '" + target.name +
                                        "' is not supported: IRtoNeuronConversion does not specialize generics")
            .with_code("E0801");
    }
    if (node.op == IrOp::VirtualCall) {
        return virtual_call(node);
    }
    const auto owner = target.owner;
    if (owner != no_symbol && (c_.symbol(owner).kind == SymbolKind::Class ||
                               c_.symbol(owner).kind == SymbolKind::Interface)) {
        throw Diagnostic(node.span, "a method call requires a receiver").with_code("E0899");
    }
    const auto receiver = owner != no_symbol && c_.symbol(owner).kind == SymbolKind::Module ? owner : no_symbol;
    auto arguments = sequence(node.operands);
    return invoke_values({Role::Function, node.symbol, receiver}, std::move(arguments),
                         result_types(node.type, node.span), node.span, node.poll);
}

// The task starts in the invoke method of the function value's own capture
// layout, with that object as its only argument. The spawn names the method
// directly: which closure starts is known where the spawn is written.
Operand FunctionCompiler::spawn(const IrNode& node, bool handle) {
    const auto& body = node.operands.front();
    if (body.op != IrOp::Allocate || body.symbol == no_symbol) {
        throw Diagnostic(node.span, "function values must be specialized before conversion").with_code("E0801");
    }
    const auto layout = c_.symbol(body.symbol).owner;
    const auto method = c_.member(layout, "$invoke");
    if (method == no_symbol || !c_.symbol(method).has_body) {
        throw Diagnostic(node.span, "a spawned function value has no body").with_code("E0899");
    }
    auto object = expression(body);
    spill(object);
    // A task's result is one word: a tuple result is boxed by a boundary function.
    const auto target = c_.function(c_.boundary_origin({Role::Function, method, no_symbol}));
    const auto result = handle ? c_.type_of(node.type, node.span) : c_.scalar(nvr::TypeKind::Void);
    return scheduler(nvr::SchedulerOp::Spawn, target, {resolve(object)}, result, node.span);
}

std::vector<Operand> FunctionCompiler::boxed_operands(const IrNode& node) {
    auto parts = groups(node.operands);
    // Boxing closes blocks, so the other operands are committed first.
    if (std::ranges::any_of(node.operands, [&](const IrNode& operand) { return c_.inline_value(operand.type); }))
        for (auto& part : parts)
            for (auto& word : part) spill(word);
    std::vector<Operand> arguments;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (c_.inline_value(node.operands[i].type)) {
            arguments.push_back(box(node.operands[i].type, parts[i], node.span));
        } else {
            arguments.push_back(parts[i].front());
        }
    }
    return arguments;
}

Values FunctionCompiler::scheduler_call(const IrNode& node) {
    const bool is_select = node.text == select_operation || node.text == select_with_default;
    const auto operation = scheduler_operation(node.text);
    if (!is_select && !operation) {
        throw Diagnostic(node.span, "unknown scheduler operation '" + node.text + "'").with_code("E0899");
    }
    if (!is_select && operation->code == compile_time_operation) {
        // Checked when the program was analyzed; the value passes through.
        return values(node.operands.front());
    }
    // A select's arm kinds are uint32 literals and stay constants in the
    // image; every other operand is evaluated left to right. The scheduler
    // carries one word for each value, so an inline value is boxed.
    auto arguments = boxed_operands(node);
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (is_select && node.operands[i].op == IrOp::Integer && arguments[i].kind == Operand::Kind::Immediate) {
            const auto type = arguments[i].type;
            Operand constant;
            constant.kind = Operand::Kind::Constant;
            constant.type = type;
            constant.index = c_.constant(type, immediate_payload(c_.type_at(type), arguments[i].bits));
            arguments[i] = constant;
            continue;
        }
        spill(arguments[i]);
        arguments[i] = resolve(arguments[i]);
    }
    std::uint32_t target = 0;
    if (is_select) {
        target = node.text == select_with_default ? 1 : 0;
    } else if (operation->typed) {
        // A channel's element type crosses to the scheduler as a type index.
        target = c_.wire_type(node.type_arguments.front(), node.span);
    } else if (operation->arguments.starts_with('f')) {
        // The item runs the invoke method of the function value's own
        // capture layout, as a spawn does, with that object as its argument.
        const auto& body = node.operands.front();
        if (body.op != IrOp::Allocate || body.symbol == no_symbol) {
            throw Diagnostic(node.span, "function values must be specialized before conversion").with_code("E0801");
        }
        const auto method = c_.member(c_.symbol(body.symbol).owner, "$invoke");
        if (method == no_symbol || !c_.symbol(method).has_body) {
            throw Diagnostic(node.span, "an isolated function value has no body").with_code("E0899");
        }
        target = c_.function(c_.boundary_origin({Role::Function, method, no_symbol}));
    }
    const auto code = static_cast<nvr::SchedulerOp>(is_select ? select_code : operation->code);
    if (code == nvr::SchedulerOp::ParallelFinish && node.type.kind == TypeKind::Array) {
        arguments.push_back(region_token());
    }
    if ((node.type.kind == TypeKind::Array || node.type.kind == TypeKind::List) &&
        c_.inline_value(node.type.arguments.front())) {
        // The runtime builds the array of results from boxed values; the
        // program's array holds the words inline.
        const auto built = scheduler(code, target, std::move(arguments),
                                     c_.wire_type(node.type, node.span), node.span);
        return {invoke(c_.collection_function(node.type, node.span), {built}, c_.type_of(node.type, node.span),
                       node.span)};
    }
    if (!c_.inline_value(node.type))
        return {scheduler(code, target, std::move(arguments),
                          c_.type_of(node.type, node.span), node.span)};
    // The scheduler yields the boxed value.
    const auto handle = scheduler(code, target, std::move(arguments),
                                  c_.boxed_type(node.type, node.span), node.span);
    return unbox(node.type, handle, node.span);
}

Values FunctionCompiler::virtual_call(const IrNode& node) {
    const auto& receiver = node.operands.front();
    const auto results = result_types(node.type, node.span);
    if (receiver.type.kind == TypeKind::Module) {
        // Module receivers are known statically: specialize the most derived
        // implementation for the concrete module.
        const auto module = module_of(receiver);
        const auto implementation = c_.resolve_member(module, node.symbol);
        if (!c_.symbol(implementation).has_body) {
            // A call through a module of a requirement that it, and every
            // module it inherits, leaves without a body.
            const auto& name = c_.symbol(node.symbol).name;
            throw Diagnostic(node.span, "module '" + c_.symbol(module).name + "' does not implement '" + name + "'")
                .with_code("E0434")
                .label("this call runs in module '" + c_.symbol(module).name + "', where '" + name + "' has no body")
                .help("implement '" + name + "' with `override let` in '" + c_.symbol(module).name +
                      "', or in a module that inherits it and that the call goes through");
        }
        auto arguments = sequence(node.operands, 1);
        return invoke_values({Role::Function, implementation, module}, std::move(arguments), results, node.span,
                             node.poll);
    }
    c_.type_of(receiver.type, receiver.span);
    if (receiver.type.kind != TypeKind::Object) {
        throw Diagnostic(receiver.span, "unsupported method receiver").with_code("E0801");
    }
    auto parts = groups(node.operands);
    return dispatch_call(receiver.type.symbol, node.symbol, flatten(parts), results, node.span,
                         node.poll, c_.proves_non_nil(receiver));
}

Values FunctionCompiler::dispatch_call(SymbolId cls, SymbolId method, std::vector<Operand> operands,
                                       const std::vector<std::uint32_t>& results, const Span& span, bool poll,
                                       bool receiver_non_nil) {
    if (has_array_word(results)) operands.push_back(region_token());
    for (auto& operand : operands) {
        spill(operand);
    }
    if (operands.front().kind != Operand::Kind::Slot && operands.front().home == absent) {
        const auto slot = new_slot(operands.front().type);
        assign(slot, operands.front());
        Operand saved;
        saved.kind = Operand::Kind::Slot;
        saved.type = operands.front().type;
        saved.index = slot;
        operands.front() = saved;
        const auto read = new_block();
        jump(read);
        begin(read, span);
    }
    const auto tag_slot = new_slot(c_.scalar(nvr::TypeKind::Unsigned, 32));
    const auto dispatch_block = new_block();
    const auto resume = new_block();
    const bool nothing = c_.type_at(results.front()).kind == nvr::TypeKind::Void;
    // The words of a tuple result land in consecutive slots.
    const auto result_slot = nothing ? absent : new_slots(results);
    ExitSpec read_tag;
    read_tag.kind = nvr::ExitKind::State;
    read_tag.operation = nvr::StateOp::ReadTag;
    read_tag.receiver_non_nil = receiver_non_nil;
    read_tag.arguments = {operands.front()};
    read_tag.result_slot = tag_slot;
    read_tag.resume = dispatch_block;
    operation_at(span);
    close({read_tag});
    for (auto& operand : operands) {
        operand = resolve(operand);
    }
    spans_[dispatch_block] = span;
    Dispatch dispatch{index_, dispatch_block, cls, method, tag_slot, operands.front(),
                      std::vector<Operand>(operands.begin() + 1, operands.end()), result_slot, resume, poll};
    if (poll) c_.mark_concurrent();
    c_.add_dispatch(std::move(dispatch));
    begin(resume, span);
    return nothing ? Values{Operand{}} : slot_values(result_slot, results.size());
}

// The source spelling of a value member's operand type, for diagnostics.
std::string describe_value_type(const IrType& type) {
    if ((type.kind == TypeKind::Array || type.kind == TypeKind::List) && type.arguments.size() == 1) {
        return type.kind == TypeKind::Array ? describe_value_type(type.arguments.front()) + "[]"
                                            : "List<" + describe_value_type(type.arguments.front()) + ">";
    }
    if (type.kind == TypeKind::Tuple) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            text += (i == 0 ? "" : ", ") + describe_value_type(type.arguments[i]);
        }
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    return type.name;
}

Operand FunctionCompiler::value_member(IrOp op, const IrType& type, std::vector<Operand> operands, const Span& span,
                                       bool compare) {
    const bool equality = op == IrOp::ValueEquals;
    // A class or interface reference in a structural `==` (`compare`) calls
    // its `equals`, as class `==` does (Types.md, Equality): the path below.
    if (compare && type.kind == TypeKind::Float) {
        const auto boolean = c_.scalar(nvr::TypeKind::Bool);
        return described(bits(boolean, {float_compare(current().synth.circuit(), lanes(operands[0]), lanes(operands[1]),
                                                      float_of(type), FloatComparison::Equal)}),
                         binary_form("==", boolean, operands[0], operands[1]));
    }
    // A generic value member reaches conversion with its specialized operand
    // type. Only reachable code is converted, so an unused generic member,
    // such as an interface method copied for dispatch, is not rejected.
    if (!supports_value_members(c_.program(), type)) {
        const std::string member = equality ? "equals" : op == IrOp::ValueHash ? "hash_code" : "to_string";
        throw Diagnostic(span, "type " + describe_value_type(type) + " has no member '" + member +
                                   "' in this specialization").with_code("E0899");
    }
    const auto result_type = equality ? c_.scalar(nvr::TypeKind::Bool) :
        op == IrOp::ValueHash ? c_.scalar(nvr::TypeKind::Unsigned, 32) : c_.scalar(nvr::TypeKind::Text);
    // An inline value or a collection is compared, hashed and printed by a
    // function over its words or elements.
    if ((type.kind != TypeKind::Object && c_.inline_value(type)) || type.kind == TypeKind::Array || type.kind == TypeKind::List)
        return invoke(c_.value_function(op, type, span, compare), std::move(operands), result_type, span);
    if (type.kind != TypeKind::Object) return scalar_member(op, type, std::move(operands), span);

    if (c_.inline_value(type)) operands.erase(operands.begin() + 1);
    const auto cls = type.symbol;
    if (c_.symbol(cls).name.starts_with("$signature"))
        throw Diagnostic(span, "function values do not support equality, hashing, or text members").with_code("E0801");
    auto root = cls;
    while (c_.symbol(root).base != no_symbol) root = c_.symbol(root).base;
    const auto method = c_.member(root, equality ? "equals" : op == IrOp::ValueHash ? "hash_code" : "to_string");
    if (method == no_symbol) throw Diagnostic(span, "this class reference has no value member contract")
        .with_code("E0899");
    if (equality && operands.size() == 2 && c_.inline_value(c_.symbol(root).type))
        operands.push_back(immediate(c_.scalar(nvr::TypeKind::Unsigned, 32), 0));
    for (auto& operand : operands) spill(operand);
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    // No lane of a nil handle is set: the test is a comparison with nil.
    const auto is_nil = [&](const Operand& operand) {
        const auto word = lanes(operand);
        auto result = bits(boolean, {Circuit::logical_not(current().synth.circuit().any(word))});
        return described(std::move(result), binary_form("==", boolean, operand, immediate(operand.type, 0)));
    };
    const auto left_nil_value = is_nil(operands[0]);
    const auto left_nil = lanes(left_nil_value).front();
    std::optional<Operand> right_nil_value;
    if (equality) right_nil_value = is_nil(operands[1]);
    const auto right_nil = right_nil_value ? lanes(*right_nil_value).front() : Signal::of(0);
    const auto nil = current().synth.circuit().logical_or(left_nil, right_nil);
    auto nil_value = equality ? described(bits(boolean, {nil}), binary_form("||", boolean, left_nil_value, *right_nil_value))
                              : left_nil_value;
    auto fallback = immediate(result_type, 0);
    if (equality) {
        auto both = bits(result_type, {current().synth.circuit().logical_and(left_nil, right_nil)});
        fallback = described(std::move(both), binary_form("&&", boolean, left_nil_value, *right_nil_value));
        spill(fallback);
    } else if (op == IrOp::ValueText) {
        fallback.kind = Operand::Kind::Constant;
        fallback.index = c_.text_constant("nil", span);
    }
    const auto handle_nil = new_block();
    const auto invoke_method = new_block();
    const auto done = new_block();
    const auto slot = new_slot(result_type);
    branch(nil_value, handle_nil, invoke_method);
    begin(handle_nil, span);
    assign(slot, fallback);
    jump(done);
    begin(invoke_method, span);
    auto result = dispatch_call(cls, method, std::move(operands), {result_type}, span).front();
    assign(slot, result);
    jump(done);
    begin(done, span);
    return slot_operand(slot);
}

Values FunctionCompiler::external_call(const IrNode& node) {
    if (c_.symbol(node.symbol).host_binding) return bound_host_call(node);
    if (kernel_bound(c_.symbol(node.symbol))) return kernel_call(node);
    const auto& target = c_.symbol(node.symbol);
    throw Diagnostic(node.span, "external function '" + c_.symbol(target.owner).name + "." + target.name +
                                    "' has no runtime binding").with_code("E0806");
}

// A kernel call stays a state operation: its arguments and result cross the
// circuit boundary like those of a heap operation, and the runtime computes
// the result with the kernel instead of a graph. A tuple result is the
// outcome object the runtime allocates, unboxed after the call.
Values FunctionCompiler::kernel_call(const IrNode& node) {
    auto arguments = sequence(node.operands);
    const auto entry = c_.kernel_entry(node.symbol, node.span);
    const auto result = c_.wire_type(node.type, node.span);
    const auto value = state(nvr::StateOp::Kernel, entry, std::move(arguments), result, node.span);
    if (!c_.inline_value(node.type)) return {value};
    return unbox(node.type, value, node.span);
}

// A host call takes one word for each parameter and completes with one word:
// a tuple argument is boxed first, and a tuple result is unboxed into the
// words of the result enum's payload.
Values FunctionCompiler::bound_host_call(const IrNode& node) {
    auto arguments = boxed_operands(node);
    for (auto& argument : arguments) argument = resolve(argument);
    const auto import_index = c_.external_import(node.symbol, node.span).value();
    if (started_binding(c_.symbol(node.symbol))) {
        // NVR 1.14 request-start: the request is issued without waiting and
        // the call yields its uint64 handle (lowering made the Started<T>).
        return {scheduler(nvr::SchedulerOp::RequestStart, import_index, std::move(arguments),
                          c_.type_of(node.type, node.span), node.span)};
    }
    const auto& import = c_.import_at(import_index);
    const auto variants = host_variants(c_.program(), node.type).value();
    const auto success_type = import.success_type;
    const auto error_type = import.error_type;
    const auto success = new_block();
    const auto failure = new_block();
    const auto join = new_block();
    const auto result = new_slots(c_.word_types(node.type, node.span));
    const auto value = c_.type_at(success_type).kind == nvr::TypeKind::Void ? absent : new_slot(success_type);
    const auto error = new_slot(error_type);

    ExitSpec host;
    host.kind = nvr::ExitKind::Host;
    host.target = import_index;
    host.arguments = std::move(arguments);
    host.resume = success;
    host.result_slot = value;
    host.error_slot = error;
    host.error_resume = failure;
    operation_at(node.span);
    close({host});

    const auto emit_result = [&](std::uint32_t block, SymbolId variant, std::uint32_t slot) {
        begin(block, node.span);
        std::vector<Values> fields;
        if (slot != absent) {
            const auto& payload = c_.symbol(variant).payload_types.front();
            if (c_.inline_value(payload)) fields.push_back(unbox(payload, slot_operand(slot), node.span));
            else fields.push_back({slot_operand(slot)});
        }
        const auto words = aggregate_value(node.type, variant, std::move(fields), {}, node.span);
        for (std::size_t i = 0; i < words.size(); ++i) assign(result + static_cast<std::uint32_t>(i), words[i]);
        jump(join);
    };
    emit_result(success, variants.success, value);
    emit_result(failure, variants.error, error);
    begin(join, node.span);
    return slot_values(result, c_.value_layout(node.type, node.span).size());
}

// The tag of a one-word optional (optional_layout.hpp) is a select of two
// integer constants on a nil test of the reference. It is a choice in the
// current graph, not a branch to two blocks, so a match on `C?` costs the
// steps of a match on an enum. Other selects keep their blocks, which the
// tiers above 0 lift on their own.
bool constant_arms(const IrNode& select) {
    const auto constant = [](const std::vector<IrNode>& arms) {
        return arms.size() == 1 && arms.front().op == IrOp::Integer;
    };
    if (select.op != IrOp::SelectValue || select.operands.size() != 1 || !constant(select.body) ||
        !constant(select.alternative) || select.type.kind != TypeKind::Integer)
        return false;
    const auto& test = select.operands.front();
    return test.op == IrOp::Binary && (test.text == "==" || test.text == "!=") && test.operands.size() == 2 &&
           (test.operands[0].op == IrOp::Nil || test.operands[1].op == IrOp::Nil);
}

Values FunctionCompiler::select_values(const IrNode& node) {
    if (constant_arms(node)) {
        const auto condition = expression(node.operands.front());
        const auto yes = expression(node.body.front());
        const auto no = expression(node.alternative.front());
        return {choose(condition, yes, no)};
    }
    const auto [when_true, when_false] = branch_on(node.operands.front());
    const auto join = new_block();
    const auto types = c_.word_types(node.type, node.span);
    const auto result = new_slots(types);
    const auto emit_arm = [&](std::uint32_t block, const IrNode& arm) {
        begin(block, arm.span);
        auto value = values(arm);
        for (std::size_t i = 0; i < value.size(); ++i) assign(result + static_cast<std::uint32_t>(i), value[i]);
        jump(join);
    };
    emit_arm(when_true, node.body.front());
    emit_arm(when_false, node.alternative.front());
    begin(join, node.span);
    return slot_values(result, types.size());
}

// A select_value that initializes or is stored into a local's (or a
// parameter's) frame slots assigns those slots in each arm, as the same
// body written as an `if` with an assignment in each arm does: the
// condition, then the chosen arm, then the assignment, and one join after
// the whole select, nested selects included. There is no result slot and no
// copy. An arm reads the slot before the assignment, as before. Taken only
// when each select's type is the destination's, so that no fit beyond each
// arm's to its select is needed; every other store keeps select_values.
bool FunctionCompiler::assigns_in_arms(const IrNode& select, const IrType& destination) const {
    if (select.op != IrOp::SelectValue || constant_arms(select)) return false;
    if (select.type != destination) return false;
    for (const auto* arms : {&select.body, &select.alternative}) {
        if (arms->size() != 1) return false;
        const auto& arm = arms->front();
        if (arm.op == IrOp::SelectValue && !assigns_in_arms(arm, destination)) return false;
    }
    return true;
}

void FunctionCompiler::assign_arms(std::uint32_t slot, const IrNode& select) {
    const auto join = new_block();
    assign_arm_tree(slot, select, join);
    begin(join, select.span);
}

void FunctionCompiler::assign_arm_tree(std::uint32_t slot, const IrNode& select, std::uint32_t join) {
    const auto [when_true, when_false] = branch_on(select.operands.front());
    for (const auto& [block, arm] : {std::pair{when_true, &select.body.front()}, {when_false, &select.alternative.front()}}) {
        begin(block, arm->span);
        if (arm->op == IrOp::SelectValue) {
            assign_arm_tree(slot, *arm, join);
            continue;
        }
        auto value = values(*arm);
        for (std::size_t i = 0; i < value.size(); ++i) assign(slot + static_cast<std::uint32_t>(i), value[i]);
        // An arm that left (a `?` that returned) has closed its block.
        if (open()) jump(join);
    }
}

// An enum value is its words: the variant's tag, then the words of each
// payload at their pooled positions. `fields` holds the words of each payload
// in the order the operands were written; `order` names each one's position
// among the variant's payloads.
Values FunctionCompiler::aggregate_value(const IrType& value_type, SymbolId variant, std::vector<Values> fields,
                                         std::string_view field_order, const Span& span) {
    const auto types = c_.word_types(value_type, span);
    std::vector<std::optional<Operand>> words(types.size());
    words[0] = immediate(c_.scalar(nvr::TypeKind::Unsigned, 32), c_.ordinal(variant));
    const auto order = enum_field_order(field_order, fields.size()).value();
    // The payloads were evaluated in written order. Each boxed payload is
    // then boxed, in declaration order; every word waits in a slot, so an
    // allocation that collects loses none of them.
    const bool boxing = std::ranges::any_of(order, [&](std::size_t position) { return c_.boxed(variant, position); });
    if (boxing) {
        for (auto& field : fields)
            for (auto& word : field) spill(word);
    }
    for (std::size_t position = 0; boxing && position < order.size(); ++position) {
        if (!c_.boxed(variant, position)) continue;
        const auto i = static_cast<std::size_t>(std::ranges::find(order, position) - order.begin());
        auto handle = box_payload(c_.symbol(variant).payload_types.at(position), fields[i], span);
        spill(handle);
        fields[i] = {handle};
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto& positions = c_.payload_words(value_type, variant, order[i], span);
        for (std::size_t word = 0; word < fields[i].size(); ++word) words[positions.at(word)] = fields[i][word];
    }
    Values result;
    for (std::size_t i = 0; i < words.size(); ++i) result.push_back(words[i] ? *words[i] : zero_word(types[i], span));
    return result;
}

Operand FunctionCompiler::zero_word(std::uint32_t type, const Span& span) {
    const auto kind = c_.type_at(type).kind;
    if (kind == nvr::TypeKind::Text) {
        Operand empty;
        empty.kind = Operand::Kind::Constant;
        empty.type = type;
        empty.index = c_.text_constant("", span);
        return empty;
    }
    if (kind == nvr::TypeKind::Array || kind == nvr::TypeKind::List) {
        // The nil collection constant (NVR 1.7).
        Operand nil;
        nil.kind = Operand::Kind::Constant;
        nil.type = type;
        nil.index = c_.constant(type, {});
        return nil;
    }
    // Zero for a number or a Boolean, and the nil constant for an object.
    return immediate(type, 0);
}

bool FunctionCompiler::closure_object(const IrNode& node) const {
    return node.symbol != no_symbol && c_.symbol(c_.symbol(node.symbol).owner).name.starts_with("$closure");
}

bool FunctionCompiler::local_object(const IrNode& node) const {
    return (node.text == region_reference && is_primitive_reference(node.type)) ||
           (closure_object(node) && !node.operands.empty() && !explicitly_owned_closure(node));
}

void FunctionCompiler::set_borrow_owner(SymbolId box, Operand handle, std::optional<Operand> owner, const Span& span) {
    const auto field = c_.member(box, "$owner");
    if (field == no_symbol) return;
    const auto type = c_.type_of(c_.symbol(field).type, span);
    Values words{owner ? *owner : zero_word(type, span)};
    write_words(nvr::StateOp::WriteField, c_.field_index(field, span), {handle}, std::move(words), span);
}

void FunctionCompiler::check_borrow_owner(const IrNode& field, const Operand& box) {
    if (field.text == retained_cell_field) return;
    const auto owner_field = c_.member(field.operands.front().type.symbol, "$owner");
    if (owner_field == no_symbol) return;
    const auto type = c_.type_of(c_.symbol(owner_field).type, field.span);
    const auto owner = state(nvr::StateOp::ReadField, c_.field_index(owner_field, field.span),
                             {resolve(box)}, type, field.span);
    // ClassIs accepts a nil owner and checks the liveness of any real
    // owner. The result is immaterial since the field's owner derives from class.
    state(nvr::StateOp::ClassIs, c_.type_at(type).reference, {owner}, c_.scalar(nvr::TypeKind::Bool), field.span);
}

Operand FunctionCompiler::allocate(const IrNode& node) {
    const auto cls = node.symbol == no_symbol ? node.type.symbol : c_.symbol(node.symbol).owner;
    const auto type = c_.type_of(c_.symbol(cls).type, node.span);
    c_.instantiate(cls);
    const auto layout = c_.layout(cls, node.span);
    if (closure_object(node) && node.operands.empty() && !explicitly_owned_closure(node)) {
        Operand descriptor;
        descriptor.kind = Operand::Kind::Constant;
        descriptor.type = type;
        descriptor.index = c_.constant(type, {1});
        return descriptor;
    }
    auto arguments = sequence(node.operands);
    for (auto& argument : arguments) spill(argument);
    const bool static_box = node.text == static_reference && is_primitive_reference(node.type);
    const bool region = local_object(node) || static_box;
    Values destination;
    if (static_box)
        destination.push_back(immediate(c_.scalar(nvr::TypeKind::Unsigned, 64), nvr::static_region_token));
    else if (region)
        destination.push_back(region_token());
    auto handle = state(region ? nvr::StateOp::RegionObject : nvr::StateOp::AllocateObject,
                        layout, std::move(destination), type, node.span);
    if (is_primitive_reference(node.type)) set_borrow_owner(cls, handle, std::nullopt, node.span);
    const auto nothing = c_.scalar(nvr::TypeKind::Void);
    if (c_.has_reference_fields()) {
        std::vector<SymbolId> lineage;
        for (auto scope = cls; scope != no_symbol; scope = c_.symbol(scope).base)
            lineage.push_back(scope);
        for (auto scope = lineage.rbegin(); scope != lineage.rend(); ++scope) {
            for (const auto* preparation : c_.reference_fields(*scope)) {
                const auto& box = preparation->operands.front();
                auto value = expression(box);
                set_borrow_owner(box.type.symbol, value, resolve(handle), preparation->span);
                state(nvr::StateOp::WriteField, c_.field_index(preparation->symbol, preparation->span),
                      {resolve(handle), value}, nothing, preparation->span);
            }
        }
    }
    std::vector<Operand> constructor{handle};
    for (const auto& argument : arguments) {
        constructor.push_back(resolve(argument));
    }
    invoke(c_.constructor(cls, node.symbol), std::move(constructor), nothing, node.span);
    return handle;
}

Operand FunctionCompiler::to_index(const Operand& index, const IrType& type, const Span& span) {
    // State operations take unsigned 64-bit indices. A negative signed index
    // is a source bounds failure and is checked before the conversion.
    const auto format = integer_format(type, span);
    auto word = lanes(index);
    if (format.is_signed) {
        fail_when(word.back(), bounds_failure, span);
    }
    word.resize(64, Signal::of(0));
    const auto u64 = c_.scalar(nvr::TypeKind::Unsigned, 64);
    return described(bits(u64, std::move(word)), unary_form("index", u64, index));
}

// ---------------------------------------------------------------------------
// Function bodies

void FunctionCompiler::self_parameter(SymbolId cls) {
    self_class_ = cls;
    self_slot_ = new_slot(c_.type_of(c_.symbol(cls).type, c_.symbol(cls).span));
}

void FunctionCompiler::parameters(SymbolId function) {
    for (const auto parameter : c_.symbol(function).parameters) {
        // A tuple parameter is one parameter for each of its words.
        slots_[parameter] = new_slots(c_.word_types(c_.symbol(parameter).type, c_.symbol(parameter).span));
    }
}

void FunctionCompiler::field_initializers(SymbolId cls) {
    for (const auto* initializer : c_.field_initializers(cls)) {
        if (initializer->op != IrOp::Initialize || c_.symbol(initializer->symbol).kind != SymbolKind::Field) {
            statement(*initializer);
            continue;
        }
        auto value = values(initializer->operands.front());
        write_words(nvr::StateOp::WriteField, c_.field_index(initializer->symbol, initializer->span),
                    {slot_operand(self_slot_)}, std::move(value), initializer->span);
    }
}

void FunctionCompiler::compile_function() {
    const auto& function = c_.symbol(origin_.symbol);
    if (!function.generics.empty()) {
        throw Diagnostic(function.span, "generic function '" + function.name +
                                            "' is not supported: IRtoNeuronConversion does not specialize generics")
            .with_code("E0801");
    }
    // An endpoint's .MaxSteps is enforced by the budgeted task scope that
    // lowering put around its application call (docs/lang/FullStack.md), not
    // per call: its tasks are charged too, and the image keeps its tiers.
    // Only that exact wrapper, with the function's own steps, replaces the
    // per-call limit; any other shape keeps it.
    const auto budgeted_endpoint = std::ranges::any_of(c_.program().bodies, [&](const IrBody& body) {
        return body.owner == origin_.symbol && endpoint_budget_wrapper(c_.program(), body);
    });
    function_.max_steps = budgeted_endpoint ? 0 : call_step_limit(c_.program(), origin_.symbol);
    const auto owner = function.owner;
    if (owner != no_symbol && (c_.symbol(owner).kind == SymbolKind::Class ||
                               c_.symbol(owner).kind == SymbolKind::Interface)) {
        self_parameter(owner);
    } else if (owner != no_symbol && c_.symbol(owner).kind == SymbolKind::Module) {
        receiver_module_ = origin_.receiver;
    }
    parameters(origin_.symbol);
    // A tuple result is several words (NVR 1.7): the first is the result type.
    const auto results = c_.word_types(function.type, function.span);
    if (owns_result(origin_, results)) result_region_slot_ = new_slot(c_.scalar(nvr::TypeKind::Unsigned, 64));
    function_.parameter_count = static_cast<std::uint32_t>(function_.frame_types.size());
    function_.result_type = results.front();
    function_.more_results.assign(results.begin() + 1, results.end());
    // The locked copy of a synchronized method runs the method's body for
    // the method, which has taken the guard on the declaration's line in
    // its caller's frame below. In the debugger's build its entry, such as
    // entering the body's storage region, has no position, so the line is
    // not visited twice in one call: the copy's first position is its
    // body's. Source cannot spell the `$` of the copy's name.
    const auto entry = c_.debug_statements() && function.name.starts_with("$locked.") ? Span{} : function.span;
    begin(new_block(), entry);
    static_initializer_ = is_static_initializer(function);
    resume_chain();
    lexical_region(c_.body(origin_.symbol), entry);
    finish();
}

void FunctionCompiler::compile_constructor() {
    // Base initialization, then this class's field initializers, then the
    // rest of its declared constructor (Object lifecycle, Construction).
    const auto cls = origin_.symbol;
    const auto& item = c_.symbol(cls);
    self_parameter(cls);
    const auto init = origin_.receiver;
    const bool has_base_initializer = item.base != no_symbol && c_.symbol(item.base).name != "$class";
    if (init != no_symbol) {
        parameters(init);
    }
    function_.parameter_count = static_cast<std::uint32_t>(function_.frame_types.size());
    function_.result_type = c_.scalar(nvr::TypeKind::Void);
    begin(new_block(), item.span);
    const bool has_field_region = std::ranges::any_of(c_.field_initializers(cls),
        [&](const auto* node) { return needs_region(*node); });
    const bool has_body_region = init != no_symbol && std::ranges::any_of(c_.body(init),
        [&](const auto& node) { return needs_region(node); });
    const auto depth = enter_scope(has_field_region || has_body_region, nullptr, item.span);
    if (init != no_symbol) {
        const auto& body = c_.body(init);
        std::size_t start = 0;
        while (start < body.size() && reference_preparation(body[start]) == ReferencePreparation::Parameter) {
            statement(body[start]);
            ++start;
        }
        if (has_base_initializer && start < body.size()) {
            // A derived constructor starts with super.init.
            statement(body[start]);
            ++start;
        }
        if (open()) {
            field_initializers(cls);
        }
        for (std::size_t i = start; i < body.size() && open(); ++i) {
            statement(body[i]);
        }
    } else {
        if (has_base_initializer) {
            invoke(c_.constructor(item.base), {slot_operand(self_slot_)},
                   c_.scalar(nvr::TypeKind::Void), item.span);
        }
        field_initializers(cls);
    }
    end_scope(depth, item.span);
    finish();
}

void FunctionCompiler::compile_destructor() {
    // Cleanup runs from the most derived class toward its bases.
    const auto cls = origin_.symbol;
    const auto& item = c_.symbol(cls);
    self_parameter(cls);
    function_.parameter_count = 1;
    function_.result_type = c_.scalar(nvr::TypeKind::Void);
    begin(new_block(), item.span);
    const auto void_type = c_.scalar(nvr::TypeKind::Void);
    const auto cleanup = c_.member(cls, "deinit");
    if (cleanup != no_symbol && c_.symbol(cleanup).kind == SymbolKind::Function && c_.symbol(cleanup).has_body) {
        invoke({Role::Function, cleanup, no_symbol}, {slot_operand(self_slot_)}, void_type, item.span);
    }
    if (item.base != no_symbol && c_.symbol(item.base).name != "$class") {
        invoke({Role::Destructor, item.base, no_symbol}, {slot_operand(self_slot_)}, void_type, item.span);
    }
    finish();
}

void FunctionCompiler::compile_concatenate() {
    // Copies the UTF-8 bytes of both operands into a uint8 list and builds
    // text from it. Concatenating valid UTF-8 yields valid UTF-8.
    const auto text = c_.scalar(nvr::TypeKind::Text);
    const auto u8 = c_.scalar(nvr::TypeKind::Unsigned, 8);
    const auto list = c_.type_index({nvr::TypeKind::List, 0, u8});
    const std::uint32_t sources[] = {new_slot(text), new_slot(text)};
    function_.parameter_count = 2;
    function_.result_type = text;
    const Span none;
    begin(new_block(), none);
    const auto buffer = state(nvr::StateOp::AllocateCollection, list, {}, list, none);
    for (const auto source : sources) append_text_bytes(buffer, slot_operand(source), none);
    const auto result = state(nvr::StateOp::ConstructText, text, {buffer}, text, none);
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Return;
    exit.arguments = {result};
    close({exit});
    finish();
}

void FunctionCompiler::append_text_bytes(const Operand& buffer, const Operand& source, const Span& span) {
    const auto u8 = c_.scalar(nvr::TypeKind::Unsigned, 8);
    const auto u64 = c_.scalar(nvr::TypeKind::Unsigned, 64);
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    const auto void_type = c_.scalar(nvr::TypeKind::Void);
    const auto length = state(nvr::StateOp::ReadLength, 0, {source}, u64, span);
    const auto position = new_slot(u64);
    assign(position, immediate(u64, 0));
    const auto head = new_block();
    jump(head);
    begin(head, span);
    // The length lanes first: lanes() may add input lanes, and arguments of
    // one call are unsequenced, so each is taken in a fixed order.
    const auto limit = lanes(length);
    const auto more = less(current().synth.circuit(), lanes(slot_operand(position)), limit, false);
    const auto body = new_block();
    const auto next = new_block();
    branch(described(bits(boolean, {more}), binary_form("<", boolean, slot_operand(position), length)), body, next);
    begin(body, span);
    const auto byte = state(nvr::StateOp::ReadElement, 0, {source, slot_operand(position)}, u8, span);
    auto incremented = add(current().synth.circuit(), lanes(slot_operand(position)), constant_word(1, 64), false);
    // The index stays below the length, so the addition is not checked.
    assign(position, described(bits(u64, std::move(incremented.value)),
                               binary_form("+~", u64, slot_operand(position), immediate(u64, 1))));
    state(nvr::StateOp::AppendElement, 0, {buffer, byte}, void_type, span);
    jump(head);
    begin(next, span);
}

void FunctionCompiler::compile_value_member(IrOp op, bool compare) {
    const auto [type, span] = c_.value_type(origin_.symbol);
    const bool equality = op == IrOp::ValueEquals;
    const bool hashing = op == IrOp::ValueHash;
    const bool inline_value = c_.inline_value(type);
    const bool enumeration = type.kind == TypeKind::Enum;
    const bool tuple = is_aggregate(type);
    // A record (value_record.hpp) prints as `Name(x: 1, y: 2)`, with its
    // qualified name, as its type's text does.
    const bool record = type.kind == TypeKind::Record;
    std::vector<std::string> component_names;
    if (record)
        for (const auto field : record_fields(c_.program(), type.symbol))
            component_names.push_back(c_.symbol(field).name);
    // An inline value arrives as its words, and an equality takes the words
    // of both operands; a collection arrives as one handle.
    const auto input = inline_value ? c_.word_types(type, span) : std::vector<std::uint32_t>{c_.type_of(type, span)};
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    const auto hash_type = c_.scalar(nvr::TypeKind::Unsigned, 32);
    const auto text = c_.scalar(nvr::TypeKind::Text);
    const auto byte = c_.scalar(nvr::TypeKind::Unsigned, 8);
    const auto count = c_.scalar(nvr::TypeKind::Unsigned, 64);
    const auto none = c_.scalar(nvr::TypeKind::Void);
    const auto left = new_slots(input);
    const auto right = equality ? new_slots(input) : absent;
    function_.parameter_count = static_cast<std::uint32_t>(input.size() * (equality ? 2 : 1));
    function_.result_type = equality ? boolean : hashing ? hash_type : text;
    begin(new_block(), span);

    const auto negative = equality ? new_block() : absent;
    const auto hash = hashing ? new_slot(hash_type) : absent;
    Operand buffer;
    if (hashing) assign(hash, immediate(hash_type, 1));
    if (!equality && !hashing) {
        const auto list = c_.type_index({nvr::TypeKind::List, 0, byte});
        Values contents;
        // A tuple is written as the source spells it, `(1, "a")` and `(7,)`;
        // an array or a list in brackets.
        if (record)
            for (const char ch : record_qualified_name(c_.program(), type.symbol))
                contents.push_back(immediate(byte, static_cast<unsigned char>(ch)));
        if (!enumeration) contents.push_back(immediate(byte, tuple ? '(' : '['));
        buffer = state(nvr::StateOp::AllocateCollection, list, std::move(contents), list, span);
    }
    const auto append = [&](unsigned char value) {
        state(nvr::StateOp::AppendElement, 0, {buffer, immediate(byte, value)}, none, span);
    };
    const auto require_equal = [&](const Operand& value) {
        const auto next = new_block();
        branch(value, next, negative);
        begin(next, span);
    };
    // One element or component of the operand(s): its words, left then right.
    const auto process = [&](const IrType& field, Values operands) {
        const auto value = value_member(op, field, std::move(operands), span, compare);
        if (equality) {
            require_equal(value);
        } else if (hashing) {
            auto word = lanes(slot_operand(hash));
            Word times_32(5, Signal::of(0));
            times_32.insert(times_32.end(), word.begin(), word.end() - 5);
            auto& circuit = current().synth.circuit();
            const auto product = subtract(circuit, times_32, word, false).value;
            auto next = bits(hash_type, add(circuit, product, lanes(value), false).value);
            assign(hash, described(std::move(next), hash_step_form(slot_operand(hash), value)));
        } else {
            append_text_bytes(buffer, value, span);
        }
    };
    const auto component = [&](const IrType& field, const std::vector<std::size_t>& positions, bool boxed = false) {
        // A boxed payload is one word; the member reads the payload's words
        // from the box, of each operand, as if they were inline.
        const auto words = [&](std::uint32_t first) {
            if (!boxed) return slots_at(first, positions);
            return unbox_payload(field, slots_at(first, positions).front(),
                                 every_word(c_.value_layout(field, span).size()), span);
        };
        auto operands = words(left);
        if (equality) {
            const auto other = words(right);
            operands.insert(operands.end(), other.begin(), other.end());
        }
        process(field, std::move(operands));
    };
    if (enumeration) {
        const auto layout = c_.value_layout(type, span);
        const bool printing = !equality && !hashing;
        // The spine of a recursive enum: a variant's last payload, boxed and
        // of the enum's own type, as the tail of a list. The member walks it
        // with a loop instead of calling itself once for each node, so its
        // depth costs no frames; any other payload of the enum's type is
        // still a call. The result is the recursive one: equality compares
        // node by node; hash_code, whose node is h * 31 + hash(tail), adds
        // each node's h * 31 to an accumulator and the last node's hash; and
        // to_string writes each node's prefix and pushes its closing
        // bracket, written in reverse after the last node.
        std::vector<std::optional<std::size_t>> spine(layout.variants.size());
        for (std::size_t i = 0; i < layout.variants.size(); ++i) {
            const auto& variant = c_.symbol(layout.variants[i]);
            if (variant.payload_types.empty()) continue;
            const auto field = variant.payload_types.size() - 1;
            if (variant.payload_types[field] == type && c_.boxed(layout.variants[i], field)) spine[i] = field;
        }
        const bool walks = std::ranges::any_of(spine, [](const auto& field) { return field.has_value(); });
        const auto times_31 = [&](const Operand& value) {
            auto word = lanes(value);
            Word times_32(5, Signal::of(0));
            times_32.insert(times_32.end(), word.begin(), word.end() - 5);
            return subtract(current().synth.circuit(), times_32, word, false).value;
        };
        const auto bytes = c_.type_index({nvr::TypeKind::List, 0, byte});
        const auto accumulated = walks && hashing ? new_slot(hash_type) : absent;
        const auto optional_payload = optional_instance_payload(c_.program(), type.symbol);
        // The payload of a present optional. Its own text, unless the payload
        // is an optional that is absent at its innermost layer (absent, or
        // present with such a payload): then the payload's text in Some(...),
        // so that C??, int??? and deeper keep every value apart (Some(nil),
        // Some(Some(nil)), ...).
        const auto print_optional_payload = [&](const IrType& field, const IrType& written,
                                                const std::vector<std::size_t>& positions, bool boxed) {
            const auto words = boxed ? unbox_payload(field, slots_at(left, positions).front(),
                                                     every_word(c_.value_layout(field, span).size()), span)
                                     : slots_at(left, positions);
            const auto wrap = new_block();
            const auto plain = new_block();
            const auto printed = new_block();
            IrType layer = field;
            IrType layer_written = written;
            Values layer_words = words;
            while (true) {
                const auto inner = layer_written.kind == TypeKind::Enum
                    ? optional_instance_payload(c_.program(), layer_written.symbol) : std::nullopt;
                if (!inner) {
                    jump(plain);
                    break;
                }
                const auto& word = layer_words.front();
                if (layer.kind != TypeKind::Enum) {
                    // A one-word optional: absent is nil, and its payload is
                    // not an optional.
                    auto absent_layer = described(
                        bits(boolean, {Circuit::logical_not(current().synth.circuit().any(lanes(word)))}),
                        binary_form("==", boolean, word, immediate(word.type, 0)));
                    branch(absent_layer, wrap, plain);
                    break;
                }
                const auto inner_layout = c_.value_layout(layer, span);
                std::size_t none = 0, some = 0;
                for (std::size_t v = 0; v < inner_layout.variants.size(); ++v) {
                    if (c_.symbol(inner_layout.variants[v]).name == "None") none = v;
                    if (c_.symbol(inner_layout.variants[v]).name == "Some") some = v;
                }
                auto absent_layer = described(
                    bits(boolean, {equal(current().synth.circuit(), lanes(word), lanes(immediate(word.type, none)))}),
                    binary_form("==", boolean, word, immediate(word.type, none)));
                const auto deeper = new_block();
                branch(absent_layer, wrap, deeper);
                begin(deeper, span);
                const auto& payload_type = c_.symbol(inner_layout.variants[some]).payload_types.front();
                const auto& payload_positions = inner_layout.payloads[some].front();
                Values next;
                for (const auto position : payload_positions) next.push_back(layer_words.at(position));
                if (c_.boxed(inner_layout.variants[some], 0))
                    next = unbox_payload(payload_type, next.front(),
                                         every_word(c_.value_layout(payload_type, span).size()), span);
                layer_words = std::move(next);
                layer = payload_type;
                layer_written = *inner;
            }
            begin(wrap, span);
            for (const char ch : std::string_view("Some(")) append(ch);
            process(field, words);
            append(')');
            jump(printed);
            begin(plain, span);
            process(field, words);
            jump(printed);
            begin(printed, span);
        };
        Operand closers;
        auto head_of_walk = absent;
        if (walks) {
            if (hashing) assign(accumulated, immediate(hash_type, 0));
            if (printing) closers = state(nvr::StateOp::AllocateCollection, bytes, {}, bytes, span);
            head_of_walk = new_block();
            jump(head_of_walk);
            begin(head_of_walk, span);
        }
        const auto tag = slot_operand(left);
        const auto same_tag = [&](const Operand& other) {
            auto same = bits(boolean, {equal(current().synth.circuit(), lanes(tag), lanes(other))});
            return described(std::move(same), binary_form("==", boolean, tag, other));
        };
        if (equality) require_equal(same_tag(slot_operand(right)));
        const auto done = new_block();
        for (std::size_t i = 0; i < layout.variants.size(); ++i) {
            const bool last = i + 1 == layout.variants.size();
            auto next = absent;
            if (!last) {
                const auto selected = new_block();
                next = new_block();
                branch(same_tag(immediate(tag.type, i)), selected, next);
                begin(selected, span);
            }
            const auto& variant = c_.symbol(layout.variants[i]);
            const bool named = !variant.payload_names.empty();
            // An optional hashes as its payload when present and to 0 when
            // absent (Types.md, Optional types); another enum starts from
            // its variant's ordinal plus one.
            if (hashing) assign(hash, immediate(hash_type, optional_payload ? 0 : i + 1));
            if (printing && optional_payload) {
                // An optional prints the shortest text that denotes it: nil
                // when absent, its payload's text when present, and Some(nil)
                // when present with an absent payload, so C?? keeps its three
                // values apart.
                if (variant.payload_types.empty()) {
                    for (const char ch : std::string_view("nil")) append(ch);
                } else {
                    print_optional_payload(variant.payload_types.front(), *optional_payload,
                                           layout.payloads[i].front(), c_.boxed(layout.variants[i], 0));
                }
                jump(done);
                if (!last) begin(next, span);
                continue;
            }
            if (printing) {
                for (const char ch : variant.name) append(ch);
                if (!variant.payload_types.empty()) append(named ? '{' : '(');
            }
            for (std::size_t field = 0; field < variant.payload_types.size(); ++field) {
                if (printing) {
                    if (field != 0) { append(','); append(' '); }
                    if (named) {
                        for (const char ch : variant.payload_names[field]) append(ch);
                        append(':');
                        append(' ');
                    }
                }
                if (spine[i] == field) break;
                component(variant.payload_types[field], layout.payloads[i][field],
                          c_.boxed(layout.variants[i], field));
            }
            if (spine[i]) {
                // Down the spine: the tail's words replace the node's, of
                // each operand, and the loop runs again.
                const auto words = every_word(c_.value_layout(type, span).size());
                const auto& positions = layout.payloads[i][*spine[i]];
                const auto tail = unbox_payload(type, slots_at(left, positions).front(), words, span);
                const auto other = equality ? unbox_payload(type, slots_at(right, positions).front(), words, span) : Values{};
                if (hashing) {
                    auto sum = add(current().synth.circuit(), lanes(slot_operand(accumulated)),
                                   times_31(slot_operand(hash)), false).value;
                    assign(accumulated, bits(hash_type, std::move(sum)));
                }
                if (printing) state(nvr::StateOp::AppendElement, 0, {closers, immediate(byte, named ? '}' : ')')}, none, span);
                for (std::size_t word = 0; word < tail.size(); ++word) {
                    assign(left + static_cast<std::uint32_t>(word), tail[word]);
                    if (equality) assign(right + static_cast<std::uint32_t>(word), other[word]);
                }
                jump(head_of_walk);
                if (!last) begin(next, span);
                continue;
            }
            if (printing && !variant.payload_types.empty()) append(named ? '}' : ')');
            jump(done);
            if (!last) begin(next, span);
        }
        begin(done, span);
        if (walks && hashing) {
            auto sum = add(current().synth.circuit(), lanes(slot_operand(accumulated)), lanes(slot_operand(hash)), false).value;
            assign(hash, bits(hash_type, std::move(sum)));
        }
        if (walks && printing) {
            // The closing brackets, last pushed first.
            const auto remaining = new_slot(count);
            assign(remaining, state(nvr::StateOp::ReadLength, 0, {closers}, count, span));
            const auto check = new_block();
            const auto write = new_block();
            const auto written = new_block();
            jump(check);
            begin(check, span);
            const auto left_over = current().synth.circuit().any(lanes(slot_operand(remaining)));
            branch(described(bits(boolean, {left_over}),
                             binary_form("!=", boolean, slot_operand(remaining), immediate(count, 0))),
                   write, written);
            begin(write, span);
            const auto lowered = [&] {
                auto lower = subtract(current().synth.circuit(), lanes(slot_operand(remaining)), constant_word(1, 64), false);
                return described(bits(count, lower.value),
                                 binary_form("-~", count, slot_operand(remaining), immediate(count, 1)));
            };
            const auto bracket = state(nvr::StateOp::ReadElement, 0, {closers, lowered()}, byte, span);
            state(nvr::StateOp::AppendElement, 0, {buffer, bracket}, none, span);
            assign(remaining, lowered());
            jump(check);
            begin(written, span);
        }
    } else if (inline_value) {
        const auto layout = c_.value_layout(type, span);
        for (std::size_t i = 0; i < layout.parts.size(); ++i) {
            if (!equality && !hashing && i != 0) {
                append(',');
                append(' ');
            }
            if (!equality && !hashing && record && i < component_names.size()) {
                for (const char ch : component_names[i]) append(static_cast<unsigned char>(ch));
                append(':');
                append(' ');
            }
            component(layout.parts[i], layout.elements[i]);
        }
    } else {
        const auto length = state(nvr::StateOp::ReadLength, 0, {slot_operand(left)}, count, span);
        if (equality) {
            const auto other = state(nvr::StateOp::ReadLength, 0, {slot_operand(right)}, count, span);
            const auto other_lanes = lanes(other);
            auto same = bits(boolean, {equal(current().synth.circuit(), lanes(length), other_lanes)});
            require_equal(described(std::move(same), binary_form("==", boolean, length, other)));
        }
        const auto position = new_slot(count);
        assign(position, immediate(count, 0));
        const auto head = new_block();
        const auto next = new_block();
        const auto done = new_block();
        jump(head);
        begin(head, span);
        const auto limit = lanes(length);
        auto more = bits(boolean, {less(current().synth.circuit(), lanes(slot_operand(position)), limit, false)});
        branch(described(std::move(more), binary_form("<", boolean, slot_operand(position), length)), next, done);
        begin(next, span);
        if (!equality && !hashing) {
            const auto nonzero = current().synth.circuit().any(lanes(slot_operand(position)));
            const auto separator = new_block();
            const auto element = new_block();
            branch(described(bits(boolean, {nonzero}),
                             binary_form("!=", boolean, slot_operand(position), immediate(count, 0))),
                   separator, element);
            begin(separator, span);
            append(',');
            append(' ');
            jump(element);
            begin(element, span);
        }
        const auto& element = type.arguments.front();
        const auto element_words = c_.word_types(element, span);
        // An element of several words is an aggregate: one read for each component.
        const auto read = [&](std::uint32_t slot) -> Values {
            if (element_words.size() > 1)
                return read_words(nvr::StateOp::ReadComponent, 0, {slot_operand(slot), slot_operand(position)},
                                  element_words, every_word(element_words.size()), span);
            return {state(nvr::StateOp::ReadElement, 0, {slot_operand(slot), slot_operand(position)},
                          element_words.front(), span)};
        };
        auto operands = read(left);
        if (equality) {
            const auto other = read(right);
            operands.insert(operands.end(), other.begin(), other.end());
        }
        process(element, std::move(operands));
        const auto incremented = add(current().synth.circuit(), lanes(slot_operand(position)),
                                     constant_word(1, 64), false);
        assign(position, described(bits(count, incremented.value),
                                   binary_form("+~", count, slot_operand(position), immediate(count, 1))));
        jump(head);
        begin(done, span);
    }
    const auto return_value = [&](Operand value) {
        ExitSpec exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments.push_back(std::move(value));
        close({exit});
    };
    if (equality) {
        return_value(immediate(boolean, 1));
        begin(negative, span);
        return_value(immediate(boolean, 0));
    } else if (hashing) {
        return_value(slot_operand(hash));
    } else {
        if (type.kind == TypeKind::Tuple && type.arguments.size() == 1) append(',');
        if (!enumeration) append(tuple ? ')' : ']');
        return_value(state(nvr::StateOp::ConstructText, text, {buffer}, text, span));
    }
    finish();
}

// A function that a one-word runtime boundary calls (a spawned task, a
// parallel item, a host callback) when the function takes or returns a tuple.
// The boundary passes each tuple boxed in its heap layout; the function itself
// takes and returns the words.
void FunctionCompiler::compile_boundary() {
    const auto& function = c_.symbol(origin_.symbol);
    const auto& span = function.span;
    const auto owner = function.owner;
    if (c_.holds_collection_of_inline(function.type, span) ||
        std::ranges::any_of(function.parameters, [&](SymbolId parameter) {
            return c_.holds_collection_of_inline(c_.symbol(parameter).type, span);
        }))
        throw Diagnostic(span, "a collection of tuples cannot cross the boundary of '" + function.name +
                                   "': IRtoNeuronConversion does not convert its elements")
            .with_code("E0801");
    Values arguments;
    if (owner != no_symbol && (c_.symbol(owner).kind == SymbolKind::Class ||
                               c_.symbol(owner).kind == SymbolKind::Interface)) {
        self_parameter(owner);
    }
    std::vector<std::pair<IrType, std::uint32_t>> parameters;
    for (const auto parameter : function.parameters) {
        const auto& type = c_.symbol(parameter).type;
        parameters.emplace_back(type, new_slot(c_.wire_type(type, span)));
    }
    function_.parameter_count = static_cast<std::uint32_t>(function_.frame_types.size());
    function_.result_type = c_.wire_type(function.type, span);
    begin(new_block(), span);
    if (self_slot_ != absent) arguments.push_back(slot_operand(self_slot_));
    for (const auto& [type, slot] : parameters) {
        if (c_.inline_value(type)) {
            const auto words = unbox(type, slot_operand(slot), span);
            arguments.insert(arguments.end(), words.begin(), words.end());
        } else {
            arguments.push_back(slot_operand(slot));
        }
    }
    auto results = invoke_values({Role::Function, origin_.symbol, origin_.receiver}, std::move(arguments),
                                 result_types(function.type, span), span);
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Return;
    if (c_.inline_value(function.type)) exit.arguments = {box(function.type, std::move(results), span)};
    else if (function.type.kind != TypeKind::Void) exit.arguments = std::move(results);
    close({exit});
    finish();
}

// Copies a collection of boxed tuples, as the runtime builds one, into the
// aggregate elements the program uses. The first element's words seed the
// repeated allocation; the loop then writes every later element's words.
void FunctionCompiler::compile_unbox_collection() {
    const auto [collection, span] = c_.collection_type(origin_.symbol);
    const auto& element = collection.arguments.front();
    const auto source_type = c_.wire_type(collection, span);
    const auto target_type = c_.type_of(collection, span);
    const auto u64 = c_.scalar(nvr::TypeKind::Unsigned, 64);
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    const auto none = c_.scalar(nvr::TypeKind::Void);
    const auto boxed = c_.boxed_type(element, span);
    const auto input = new_slot(source_type);
    const bool array = c_.type_at(target_type).kind == nvr::TypeKind::Array;
    const auto destination = array ? new_slot(u64) : absent;
    function_.parameter_count = array ? 2 : 1;
    function_.result_type = target_type;
    begin(new_block(), span);
    const auto length = state(nvr::StateOp::ReadLength, 0, {slot_operand(input)}, u64, span);
    const auto empty = new_block();
    const auto filled = new_block();
    const auto nonzero = current().synth.circuit().any(lanes(length));
    branch(described(bits(boolean, {Circuit::logical_not(nonzero)}), binary_form("==", boolean, length, immediate(u64, 0))),
           empty, filled);
    begin(empty, span);
    {
        ExitSpec exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {array ? state(nvr::StateOp::RegionCollection, target_type, {slot_operand(destination)},
                                        target_type, span)
                                : state(nvr::StateOp::AllocateCollection, target_type, {}, target_type, span)};
        close({exit});
    }
    begin(filled, span);
    const auto first = state(nvr::StateOp::ReadElement, 0, {slot_operand(input), immediate(u64, 0)}, boxed, span);
    auto seed = unbox(element, first, span);
    std::vector<Operand> repeated{length};
    repeated.insert(repeated.end(), seed.begin(), seed.end());
    if (array) repeated.insert(repeated.begin(), slot_operand(destination));
    const auto out = state(array ? nvr::StateOp::RegionRepeat : nvr::StateOp::RepeatCollection,
                           target_type, std::move(repeated), target_type, span);
    const auto position = new_slot(u64);
    assign(position, immediate(u64, 1));
    const auto head = new_block();
    const auto body = new_block();
    const auto done = new_block();
    jump(head);
    begin(head, span);
    const auto limit = lanes(length);
    auto more = bits(boolean, {less(current().synth.circuit(), lanes(slot_operand(position)), limit, false)});
    branch(described(std::move(more), binary_form("<", boolean, slot_operand(position), length)), body, done);
    begin(body, span);
    const auto handle = state(nvr::StateOp::ReadElement, 0, {slot_operand(input), slot_operand(position)}, boxed, span);
    auto words = unbox(element, handle, span);
    if (words.size() > 1) {
        write_words(nvr::StateOp::WriteComponent, 0, {out, slot_operand(position)}, std::move(words), span);
    } else {
        state(nvr::StateOp::WriteElement, 0, {out, slot_operand(position), words.front()}, none, span);
    }
    auto incremented = add(current().synth.circuit(), lanes(slot_operand(position)), constant_word(1, 64), false);
    assign(position, described(bits(u64, std::move(incremented.value)),
                               binary_form("+~", u64, slot_operand(position), immediate(u64, 1))));
    jump(head);
    begin(done, span);
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Return;
    exit.arguments = {out};
    close({exit});
    finish();
}

// The UTF-8 text of a character: one to four bytes by its code point, which
// is a Unicode scalar value (lowering lets no other value be a `char`).
void FunctionCompiler::compile_char_text() {
    const auto text = c_.scalar(nvr::TypeKind::Text);
    const auto u8 = c_.scalar(nvr::TypeKind::Unsigned, 8);
    const auto u32 = c_.scalar(nvr::TypeKind::Unsigned, 32);
    const auto bytes = c_.type_index({nvr::TypeKind::Array, 0, u8});
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    const auto source = new_slot(u32);
    function_.parameter_count = 1;
    function_.result_type = text;
    const Span none;
    // A byte whose high bits are `prefix`, `prefix_bits` of them, and whose
    // low bits are the code point's bits from `low` on.
    const auto byte = [&](unsigned prefix, unsigned prefix_bits, unsigned low) {
        const auto code = lanes(slot_operand(source));
        Word word;
        const auto payload = 8 - prefix_bits;
        for (unsigned bit = 0; bit < payload; ++bit) word.push_back(code[low + bit]);
        // Lanes run from the least significant bit, so the prefix's own
        // low bit comes first.
        for (unsigned bit = 0; bit < prefix_bits; ++bit) word.push_back(Signal::of((prefix >> bit) & 1U));
        return bits(u8, std::move(word));
    };
    const auto text_of = [&](Values contents) {
        const auto buffer = state(nvr::StateOp::AllocateCollection, bytes, std::move(contents), bytes, none);
        ExitSpec exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {state(nvr::StateOp::ConstructText, text, {buffer}, text, none)};
        close({exit});
    };
    const auto below = [&](std::uint32_t bound, std::uint32_t yes, std::uint32_t no) {
        const auto code = lanes(slot_operand(source));
        const auto test = less(current().synth.circuit(), code, constant_word(bound, 32), false);
        branch(described(bits(boolean, {test}), binary_form("<", boolean, slot_operand(source), immediate(u32, bound))),
               yes, no);
    };
    begin(new_block(), none);
    const auto one = new_block();
    const auto more = new_block();
    below(0x80, one, more);
    begin(one, none);
    text_of({byte(0, 1, 0)});
    begin(more, none);
    const auto two = new_block();
    const auto wider = new_block();
    below(0x800, two, wider);
    begin(two, none);
    text_of({byte(0b110, 3, 6), byte(0b10, 2, 0)});
    begin(wider, none);
    const auto three = new_block();
    const auto four = new_block();
    below(0x10000, three, four);
    begin(three, none);
    text_of({byte(0b1110, 4, 12), byte(0b10, 2, 6), byte(0b10, 2, 0)});
    begin(four, none);
    text_of({byte(0b11110, 5, 18), byte(0b10, 2, 12), byte(0b10, 2, 6), byte(0b10, 2, 0)});
    finish();
}

void FunctionCompiler::compile_start() {
    // start(args): the initialization sequence, then `return main(args)`,
    // or for a test, the test's call and `return 0`.
    const auto& main = c_.symbol(origin_.symbol);
    const bool test = main.parameters.empty();
    const auto standard = c_.standard_exit_variants(main.type.symbol);
    const auto text_array = c_.type_index({nvr::TypeKind::Array, 0, c_.scalar(nvr::TypeKind::Text)});
    const auto arguments =
        new_slot(test ? text_array : c_.type_of(c_.symbol(main.parameters.front()).type, main.span));
    function_.parameter_count = 1;
    function_.result_type = test || standard ? c_.scalar(nvr::TypeKind::Signed, 32) : c_.type_of(main.type, main.span);
    const auto& items = c_.startup();
    const auto& start = items.empty() ? main.span : items.front().node->span;
    begin(new_block(), start);
    enter_scope(std::ranges::any_of(items, [&](const auto& item) { return needs_region(*item.node); }), nullptr, start);
    for (const auto& item : items) {
        if (!open()) {
            break;
        }
        receiver_module_ = item.module;
        statement(*item.node);
    }
    if (open() && main.kind == SymbolKind::Module) {
        // Keep the initialized globals live for NVM callbacks. A host
        // completion releases the session just like a normal program exit.
        ExitSpec ready;
        ready.kind = nvr::ExitKind::Host;
        ready.target = c_.session_import();
        ready.error_slot = new_slot(c_.scalar(nvr::TypeKind::Unsigned, 32));
        ready.resume = ready.error_resume = new_block();
        close({ready});
        begin(ready.resume, main.span);
        ExitSpec done;
        done.kind = nvr::ExitKind::Return;
        done.arguments = {immediate(function_.result_type, 0)};
        close({done});
    } else if (open()) {
        receiver_module_ = no_symbol;
        std::vector<Operand> passed;
        if (!test) {
            passed.push_back(slot_operand(arguments));
        }
        const auto status = invoke_values({Role::Function, origin_.symbol, origin_.receiver}, std::move(passed),
                                          result_types(main.type, main.span), main.span);
        if (standard) {
            return_standard_status(main.type, status, *standard, main.span);
        } else {
            ExitSpec exit;
            exit.kind = nvr::ExitKind::Return;
            exit.arguments = {test ? immediate(function_.result_type, 0) : status.front()};
            close({exit});
        }
    }
    finish();
}

void FunctionCompiler::return_standard_status(const IrType& type, const Values& value, const ExitVariants& variants,
                                               const Span& span) {
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    // The tag is the ExitCode's first word.
    const auto tag = value.front();
    const auto matches = [&](SymbolId variant) {
        const auto input = lanes(tag);
        return bits(boolean, {equal(current().synth.circuit(), input, constant_word(c_.ordinal(variant), 32))});
    };
    const auto complete = [&](Operand status) {
        ExitSpec exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {std::move(status)};
        close({exit});
    };
    // One comparison per fixed variant, in table order, then Status(n).
    for (const auto& [variant, fixed_status] : variants.fixed) {
        const auto matched = new_block();
        const auto other = new_block();
        branch(matches(variant), matched, other);
        begin(matched, span);
        complete(immediate(function_.result_type, static_cast<std::uint64_t>(fixed_status)));
        begin(other, span);
    }
    const auto status = value.at(c_.payload_words(type, variants.status, 0, span).front());
    // status < 0, then status > 255: each block compares the status with one
    // constant, as a source comparison does, so the decompiler lifts both.
    const auto invalid = new_block();
    const auto upper = new_block();
    const auto valid = new_block();
    const auto below = less(current().synth.circuit(), lanes(status), constant_word(0, 32), true);
    branch(bits(boolean, {below}), invalid, upper);
    begin(upper, span);
    const auto above = less(current().synth.circuit(), constant_word(255, 32), lanes(status), true);
    branch(bits(boolean, {above}), invalid, valid);
    begin(valid, span);
    complete(status);
    begin(invalid, span);
    ExitSpec trap;
    trap.kind = nvr::ExitKind::MessageTrap;
    const auto text = c_.scalar(nvr::TypeKind::Text);
    trap.arguments = {{Operand::Kind::Constant, text, c_.text_constant("invalid argument: exit status", span), 0, {}}};
    operation_at(span);
    close({trap});
}

void FunctionCompiler::compile() {
    switch (origin_.role) {
    case Role::Function: compile_function(); break;
    case Role::Constructor: compile_constructor(); break;
    case Role::Destructor: compile_destructor(); break;
    case Role::Concatenate: compile_concatenate(); break;
    case Role::CharText: compile_char_text(); break;
    case Role::ValueEquals: compile_value_member(IrOp::ValueEquals); break;
    case Role::ValueCompare: compile_value_member(IrOp::ValueEquals, true); break;
    case Role::ValueHash: compile_value_member(IrOp::ValueHash); break;
    case Role::ValueText: compile_value_member(IrOp::ValueText); break;
    case Role::Start: compile_start(); break;
    case Role::Boundary: compile_boundary(); break;
    case Role::UnboxCollection: compile_unbox_collection(); break;
    }
}

} // namespace

Conversion convert(const IrProgram& program, const ConversionOptions& options) {
    return Converter(program, options).run();
}

void prepare_for_conversion(IrProgram& program, const BuildOptions& options) {
    // Specialization needs verified IR, and the result is verified again:
    // by the optimizer, or directly when optimization is off.
    progress::report(progress::Stage::NeuraIR, "Verify lowered program");
    require_valid_lowered_ir(program, "before specialization");
    progress::report(progress::Stage::NeuraIR, "Specialize generic types and functions");
    specialize(program);
    // A generic `using` whose Result carries an array once specialized
    // (docs/design/Lifetime030.md): E0473 at the `using`, before the storage
    // check would report the array inside the library.
    progress::report(progress::Stage::NeuraIR, "Check resource lifetimes and storage");
    check_using_results(program);
    check_storage(program, StorageStage::Specialized);
    progress::report(progress::Stage::NeuraIR, "Materialize reference storage");
    materialize_reference_storage(program);
    // Tuples and payload enums are stored inline, a recursive payload boxed,
    // and an inline shape has a limit (E0449), reported in generic code at
    // the program's site that instantiated it.
    check_inline_limit(program, program.instantiation_sites);
    if (options.optimize) {
        progress::report(progress::Stage::Optimize, "Verify input and analyze program");
        optimize(program);
    } else {
        progress::report(progress::Stage::NeuraIR, "Verify unoptimized program");
        require_valid_ir(program, "before conversion");
    }
}

Conversion build(IrProgram program, const BuildOptions& options) {
    prepare_for_conversion(program, options);
    ConversionOptions conversion;
    conversion.source_map = options.source_map;
    conversion.lift_hints = options.lift_hints;
    conversion.debug_statements = options.debug_statements;
    conversion.elide_nil_checks = options.optimize && options.elide_nil_checks;
    conversion.reuse_temporary_slots = options.optimize;
    return convert(program, conversion);
}

} // namespace neura::backend
