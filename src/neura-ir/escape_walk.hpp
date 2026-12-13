#pragma once

#include "dispatch.hpp"
#include "ir.hpp"
#include "purity.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neura {

// The ways a value can outlive the region of code that may use it.
enum class Escape : std::uint8_t {
    // The initializer of a binding that is not a local.
    StoredOutside,
    Returned,
    OuterBinding,
    Field,
    Element,
    Global,
    // Appended to a list.
    List,
    // Given to `send` or `try_send`.
    Sent,
    // A function value that captured it is retained by the callee.
    CapturedRetained,
    // Retained by the callee.
    Retained,
    // Passed to a function value.
    FunctionValue,
    // Captured by a function value whose body keeps what it captured.
    KeptByClosure,
    // Captured by a task that may outlive the region.
    Task,
    // Captured by a function value that returns it, given to a callee that
    // may keep what the function value returns.
    ReturnedToCallee,
    // An operand of an operation the walk does not list as safe; `callee`
    // is the operation's spelling.
    Unlisted,
};

// How a walk treats what may leave, where its users differ. The defaults are
// the `using` block's.
struct EscapePolicy {
    // A spawn whose function value holds the value is accepted inside a task
    // scope entered in the region, which joins it there.
    bool joined_tasks = true;
    // A value of a deeply immutable type (immutable_type, purity.hpp) may
    // leave, even when it is the value or a part of it.
    bool immutable_leaves = false;
    // A call given the value, whose result the summary does not describe,
    // such as one that returns what a function value returned, may return
    // it.
    bool unknown_results_hold = false;
    // A function value that returns what it captured may be given only to
    // the trusted pointer library, whose borrow methods return what their
    // callback returns: another callee may keep it, which no summary
    // records (a function value's result is unknown to its caller).
    bool closure_results_escape = false;
    // The environment of a closure specialized for this handle binding
    // can hold a value that must stay in its scope.
    SymbolId family_binding = no_symbol;
};

// The escape walk of a value that may be used only inside one region of
// code: a `using` resource (E0475, scoped_resources.cpp) and the target a
// UniquePointer lends to its callback (E0462, ownership.cpp). It follows
// the locals that may hold the value, or a value retaining it, through the
// region's statements, and reports each way the value may leave: a return,
// a store into a field, a global, an element or a binding outside the
// region, a send, a capture by a function value that is retained or whose
// body keeps it, a task, or a call whose retention summary (purity.hpp) for
// the argument is "retained elsewhere" or unknown. A value that a call's
// summary says the result retains is followed in the same way.
//
// The walk is default-deny: the value reaching an operand of an operation
// it does not list is an escape (Unlisted). Each listed operation says why
// it is safe.
class EscapeWalker {
public:
    // Called at each escape, on the walk that reports. It must throw: the
    // walk does not continue after an escape. `callee` names the callee of
    // Retained and CapturedRetained.
    using Report = std::function<void(Escape, const Span&, const std::string& callee)>;

    // Called, on the walk that reports, for each function value made in the
    // region that captures the value or a value holding it, with the
    // function value's `$invoke` (no_symbol when it has none).
    using Captured = std::function<void(const IrNode& literal, SymbolId invoke)>;

    EscapeWalker(const IrProgram& program, const PurityAnalysis& purity, Report report, EscapePolicy policy = {},
                 Captured captured = {});

    // Walks `region` from `first` with `scoped` the bindings that hold the
    // value; they belong to the region, as do the locals it declares. The
    // walk repeats until the set of bindings that hold the value stops
    // growing, so that an alias made late in a loop is seen at its top; only
    // the last walk reports.
    void walk(const std::vector<IrNode>& region, std::size_t first, const std::set<SymbolId>& scoped);

    // Whether `call` may keep its receiver past the call: retention
    // Elsewhere or Unknown, or no summary, over every function it may run,
    // with the dispatch a call in the walk gets.
    bool keeps_receiver(const IrNode& call) const;

private:
    using Retention = PurityAnalysis::Retention;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool local(SymbolId id) const;
    static bool can_hold(const IrType& type);
    // Whether a value of `type` can be or hold the value under the policy.
    bool holds(const IrType& type) const;
    bool result_unknown(const IrNode& call, bool dispatched) const;
    bool kept_by_closure(SymbolId cls) const;
    bool returns_capture(const IrNode& literal) const;
    void capture(const IrNode& literal, SymbolId cls) const;
    void escape(Escape kind, const Span& at, const std::string& callee = {}) const;
    void statements(const std::vector<IrNode>& region);
    void statement(const IrNode& node);
    Retention retention(const IrNode& call, std::size_t slot, bool dispatched) const;
    Retention constructed(SymbolId init, std::size_t slot) const;
    bool call(const IrNode& node, std::size_t first_slot, bool dispatched);
    bool expression(const IrNode& node);

    const IrProgram& program_;
    const PurityAnalysis& purity_;
    DispatchTargets dispatch_;
    Report report_to_;
    EscapePolicy policy_;
    Captured captured_;
    // Each closure layout's `$invoke`.
    std::map<SymbolId, SymbolId> invokes_;
    // The bindings that may hold the value or a value retaining it, the
    // bindings that belong to the region, and the task scopes entered in it.
    std::set<SymbolId> scoped_;
    std::set<SymbolId> inner_;
    unsigned task_scopes_ = 0;
    bool report_ = true;
};

} // namespace neura
