#pragma once

#include "neura-ir/ir.hpp"

#include <cstddef>
#include <functional>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace neura::reference {

// A reference evaluator for NeuraIR, written separately from the optimizer
// and the converter so that each can be compared with it on the same inputs.
// It is also the compiler's compile-time evaluator (Comptime.md): with
// Limits::cells set it charges steps and heap cells, refuses what compile-time
// code may not do, and runs the bodies lowering supplies. It is therefore no
// longer independent of the compiler for compile-time results. The check that
// compile-time results agree with run time is differential instead:
// tests/comptime/differential.py computes each boundary expression once as a
// `comptime` binding and once in the built image, and requires identical text
// and trap messages.
//
// Its value members (value_equals, value_text) follow the backend's aggregate
// members (compile_value_member in src/backend/converter.cpp): a char is a
// 32-bit code point and its text is its UTF-8 encoding; enums with payloads,
// records and optionals compare and print as run time does.
//
// Modeled: bool; integer literals, arithmetic, comparisons, remainders,
// unary minus, and checked conversions on int8..int64 and uint8..uint64;
// enum values with payloads (construction, tags, and projections) and the
// scoped and selected value regions that matches lower to; message traps;
// float16, bfloat16, float32, and float64 arithmetic, comparisons, negation,
// and conversions, through float_reference.hpp (literals go through strtod
// or strtof, so a 16-bit literal is rounded twice);
// string literals and concatenation; enum variants and their ordinals;
// locals, parameters, and module globals; branches, loops with latches,
// break, continue, and return; direct calls, calls on module receivers
// including module-interface dispatch, and virtual calls on objects; object
// construction in the documented order, fields, and destruction; arrays and
// lists with lengths, indexing, append, remove_at, and structural versions;
// and external calls, which are recorded as effects whose response is
// `void`, or for a standard library host binding, the success variant `Ok`
// when it carries no payload. A call of a kernel-bound function
// (docs/runtime/Kernels.md) is not an effect: it runs the runtime's own
// kernel through the generated kernel table, with the arguments, writes to
// writable arguments, result, outcome tuple, and trap message NVM gives it;
// its step charge is not modeled. `neura.process.exit` ends the run with
// Status::Exited.
//
// Scoped tasks (docs/lang/Concurrency.md sections 4 and 10.2): TaskScope,
// Spawn, and the join and is_finished SchedulerCalls run on the reference
// scheduler. The root task is task 0 and spawned tasks are numbered 1, 2, ...
// in spawn order. One FIFO runnable queue, scheduling only at a park (join of
// an unfinished task, scope exit with live children), a task finishing, or a
// poll that finds its quantum spent. A tree-walking interpreter cannot
// suspend its recursion, so each task runs on its own thread under a baton
// that lets exactly one run at a time; every thread is joined before a run
// reports its Outcome. Outcome::schedule lists the task chosen by every
// scheduling decision. A spawn operand must be the allocation of a capture
// layout, which is what specialization leaves.
//
// Stops with Status::Trapped at a program trap, with the NVR reason code the
// backend must use: 1 for arithmetic (overflow, a zero divisor, MIN / -1,
// an out-of-range conversion), 2 for a negative index, and 5 for a list
// modified during for-each. Stops with Status::Faulted at a runtime fault
// that NVM detects: an index at or past the length, a read of an
// uninitialized field or global, or use of a destroyed object. Stops with
// Status::Unsupported at constructs the evaluator does not model. Stops with
// Status::LimitReached when the loop-iteration
// and call budget or the call depth is exhausted. Loop iterations and calls
// are what the budget counts; the passes under test never add or remove an
// executed iteration or call.
struct Value {
    // A Float holds its encoding in `magnitude`.
    enum class Kind { Void, Bool, Integer, Float, String, Variant, Module, Reference };

    Kind kind = Kind::Void;
    IrType type;
    bool boolean = false;
    // Integers are held as sign and magnitude; zero is never negative.
    bool negative = false;
    std::uint64_t magnitude = 0;
    std::string text;
    SymbolId symbol = no_symbol;
    // Heap entry of an object, array, or list.
    std::size_t handle = 0;
    // The payload fields of a Variant of an enum with payloads.
    std::vector<Value> payload{};

    bool operator==(const Value&) const = default;
};

Value bool_value(bool value);
Value integer_value(const IrType& type, bool negative, std::uint64_t magnitude);
std::string describe(const Value& value);

struct Effect {
    std::string callee;
    std::vector<Value> arguments;

    bool operator==(const Effect&) const = default;
};

// Exited is Std.Program.Process.exit reaching the host from any task: the
// whole run ends with Outcome::exit_status.
enum class Status { Returned, Trapped, Faulted, Unsupported, LimitReached, Exited };
std::string describe(Status status);

struct Outcome {
    Status status = Status::Returned;
    std::optional<Value> result;
    std::string reason;
    // NVR trap reason of a Trapped outcome.
    std::uint32_t trap_reason = 0;
    Span location;
    std::vector<Effect> effects;
    std::map<SymbolId, Value> globals;
    // Status of an Exited outcome.
    std::uint64_t exit_status = 0;
    // The task chosen by each scheduling decision, in order (see Limits).
    std::vector<std::uint64_t> schedule;
    std::vector<std::pair<SymbolId, Span>> stack{};
    std::size_t steps{};
    SymbolId binding = no_symbol;
    // The function without a body, or the unfinished class, that an
    // Unsupported outcome stopped at (Limits::unfinished).
    SymbolId missing = no_symbol;
    // The field whose initializer a failed evaluation stopped in.
    SymbolId field = no_symbol;
};

// Empty when `left` and `right` agree on status, result, stop reason and
// location, effects, exit status, schedule, and final global state; otherwise a description of the
// first difference.
std::string difference(const Outcome& left, const Outcome& right);
std::string describe(const Outcome& outcome);

// The instance field initializers of a class that lowering has not completed,
// in the order they run. Those of a class header's body read the components,
// so they follow the constructor's stores of them.
struct ClassInitializers {
    std::vector<IrNode> before;
    std::vector<IrNode> after;
};

struct Limits {
    std::size_t budget = 100'000;
    std::size_t depth = 64;
    // Polls a task counts before it yields (Concurrency.md section 10.2).
    std::size_t quantum = 1'024;
    // Live tasks, counting the root. A spawn past it stops the run with
    // Status::LimitReached and the reason "task limit".
    std::size_t max_tasks = 65'536;
    // Compile-time evaluation counts each operation and bounds heap growth.
    std::optional<std::size_t> cells{};
    const std::map<SymbolId, IrNode>* constants = nullptr;
    Span context{};
    // Supplied by lowering only. A descriptor is a regular constructor
    // call over the same wire text used by the run-time reflection model.
    std::function<IrNode(const IrType*, int, const Span&)> descriptor{};
    std::function<IrNode(const IrType&, const IrNode&)> type_info{};
    std::function<IrNode(SymbolId, const std::string&, const Span&)> embed{};
    // Optional outputs from a closed expression, used by match lowering.
    std::map<SymbolId, Value>* bindings = nullptr;
    // Supplied by lowering only: the classes that have no body yet, and
    // whether a class is neither complete nor among them.
    const std::map<SymbolId, ClassInitializers>* classes = nullptr;
    std::function<bool(SymbolId)> unfinished{};
    // Compile-time evaluation refuses a call of a function under .MaxSteps
    // (Comptime.md, What runs at compile time): its per-call limit counts
    // machine steps of the optimized image, which this evaluator does not.
    bool refuse_step_limited = false;
};

struct HeapEntry {
    enum class Kind { Object, Array, List, Tuple };
    Kind kind = Kind::Object;
    // Runtime class of an object.
    SymbolId cls = no_symbol;
    std::map<SymbolId, Value> fields;
    // Elements of an array, a list, or a tuple.
    std::vector<Value> elements;
    std::uint64_t version = 0;
    bool freed = false;
    // Class identity number, assigned at the first default hash or text
    // request (Types.md, Umbrella class and nil); zero until then.
    std::uint64_t identity = 0;
};

struct Heap {
    std::vector<HeapEntry> entries;
};

class Evaluator {
public:
    explicit Evaluator(const IrProgram& program, Limits limits = {});
    ~Evaluator();
    Evaluator(const Evaluator&) = delete;
    Evaluator& operator=(const Evaluator&) = delete;

    // Runs file and module initializer bodies in program order and keeps the
    // resulting globals and heap as the starting state for later calls.
    std::vector<Outcome> initialize();

    // Calls `function` from the state left by initialize(). Calls do not
    // affect one another.
    Outcome call(SymbolId function, const std::vector<Value>& arguments);

    // Calls the program entry `function`, which takes one string[] parameter,
    // with an empty argument list, from the state left by initialize().
    Outcome call_entry(SymbolId function);

    // Evaluates an expression that refers to no locals or parameters.
    Outcome evaluate(const IrNode& expression);
    const Heap& heap() const;

private:
    class Machine;

    std::unique_ptr<IrProgram> materialized_;
    const IrProgram& program_;
    Limits limits_;
    std::map<SymbolId, Value> initial_globals_;
    std::shared_ptr<const Heap> initial_heap_;
    std::unique_ptr<Machine> closed_;
};

} // namespace neura::reference
