#pragma once

#include "dispatch.hpp"
#include "ir.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neura {

// The isolation rules of docs/lang/Concurrency.md section 5, applied to a
// specialized program: every type is concrete, a function value is an object
// of its signature layout, and a closure is an allocation of a capture layout
// that derives from one.
class TaskAnalysis {
public:
    explicit TaskAnalysis(const IrProgram& program);

    // Section 5.1. A recursive type is transferable when its parts are.
    bool transferable(const IrType& type) const { return transferable_in(type, false); }
    // Whether objects of exactly this class may be given to another task:
    // a Std.Concurrent handle, a closure with transferable captures, an
    // #Immutable class, or a shareable monitor. The converter marks the
    // layouts of these classes in the image.
    bool transferable_class(SymbolId cls) const { return class_transferable(cls, false); }

    // A rule that keeps a class's instances from being shared between tasks
    // (section 8.1), with the member or tag that breaks it.
    struct Problem {
        std::string text;
        Span span;
        // What to write instead, when the rule has a usual rewrite.
        std::string help = {};
    };
    // Why instances of `cls` may not be shared between tasks, or nothing for
    // a shareable monitor: a class whose declaration is a monitor's
    // (class.shareable), neither marked #NotThreadSafe nor extending such a
    // class, whose fields are all
    // transferable, whose state no code reaches except through the
    // receiver, and whose subclasses are all shareable.
    std::optional<Problem> shareable_problem(SymbolId cls) const;
    bool shareable(SymbolId cls) const { return !shareable_problem(cls); }

    // Section 5.2. The operation that makes `function` unsafe off the root
    // task, with the calls that reach it, or nothing when it is task-safe.
    struct Unsafe {
        // Functions called on the way, outermost first, each with the span
        // of the call that leaves it.
        std::vector<std::pair<SymbolId, Span>> calls;
        std::string operation;
        Span span;
    };
    std::optional<Unsafe> unsafe(SymbolId function) const;
    // Why `function` cannot be the worker of a parallel map beyond being
    // task-safe: it reads an uncopyable global, issues a host request, uses
    // the scheduler, or uses an object's identity (section 12).
    std::optional<Unsafe> not_isolated(SymbolId function) const;

    // Checks every spawn of the program and decision C15. Throws a
    // Diagnostic at the first violation: at the argument for a value that is
    // not transferable, and at the spawn for a call that is not task-safe.
    void check() const;
    // Checks #ThreadSafe on functions, methods, and classes (E0608, E0609).
    void check_tags() const;

private:
    struct Reason {
        // Set for a direct operation; otherwise `callee` continues the chain.
        std::string operation;
        Span span;
        SymbolId callee = no_symbol;
    };

    const IrProgram& program_;
    DispatchTargets dispatch_;
    std::map<SymbolId, const IrBody*> bodies_;
    std::map<SymbolId, std::vector<SymbolId>> overriders_;
    std::map<SymbolId, std::vector<SymbolId>> fields_;
    std::map<SymbolId, std::vector<SymbolId>> derived_;
    std::map<SymbolId, std::vector<SymbolId>> variants_;
    // The $invoke method of each closure layout.
    std::map<SymbolId, SymbolId> invokes_;
    std::map<SymbolId, std::vector<SymbolId>> destructors_;
    std::map<SymbolId, Reason> unsafe_;
    // Why a function cannot run as an isolated item of a parallel map
    // (section 12): it reads an uncopyable global, issues a host request,
    // uses the scheduler, or performs an identity operation.
    std::map<SymbolId, Reason> impure_;
    std::optional<Reason> isolated_reason(const IrNode& node) const;
    std::optional<Unsafe> chain(const std::map<SymbolId, Reason>& reasons, SymbolId function) const;
    // For each body owner, the owners whose bodies can run it and where.
    std::map<SymbolId, std::vector<std::pair<SymbolId, Span>>> callers_;
    bool library_code(SymbolId owner) const;
    // The class marked #NotThreadSafe that `cls` is or extends, or no_symbol.
    SymbolId not_thread_safe_class(SymbolId cls) const;
    Span user_site(SymbolId owner, const Span& fallback) const;
    // The closure layouts that code which can run allocates. A function value
    // exists only where one of these is created, so the union rules of
    // sections 5.1 and 5.2 range over them and not over closures in library
    // functions the program never reaches.
    std::set<SymbolId> created_;
    void find_created_closures();
    // The closure layout whose body `function` is, or no_symbol.
    SymbolId closure_of(SymbolId function) const;
    // Two caches each: for a value given to a task, and for a value that
    // enters or leaves an isolated parallel item, which is copied into
    // another heap and so cannot be a monitor, whose guard is scheduler state.
    mutable std::map<SymbolId, bool> class_cache_[2];
    mutable std::map<SymbolId, bool> enum_cache_[2];
    // The answers settled as true, in order, for settle().
    mutable std::vector<std::pair<std::map<SymbolId, bool>*, SymbolId>> settled_;
    void settle(std::map<SymbolId, bool>& cache, SymbolId id, bool result, std::size_t settled) const;
    // Per class, the first access to its state that does not go through the
    // receiver of one of its own methods (section 8.1).
    std::map<SymbolId, Problem> stray_access_;
    // Per field, the first '&' that borrows it. Reference materialization
    // keeps such a field in a primitive reference box, the program's one box
    // layout for its type, which the image cannot mark transferable for one
    // class alone; so a class with a borrowed field is not transferable.
    std::map<SymbolId, Span> borrowed_fields_;
    void find_borrowed_fields();
    bool field_transferable(SymbolId field, bool item) const;
    bool transferable_in(const IrType& type, bool item) const;
    bool class_transferable(SymbolId cls, bool item) const;
    void find_stray_accesses();
    // A diagnostic for a value that is not transferable: when its class was
    // meant to be shared, why it is not.
    void explain_class(Diagnostic& error, const IrType& type) const;
    void explain_part(Diagnostic& error, const IrType& type, std::set<std::string>& seen) const;
    void item_note(Diagnostic& error, const IrType& type) const;
    void item_cause(Diagnostic& error, const IrType& type) const;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id < program_.symbols.size(); }
    bool signature_layout(SymbolId cls) const;
    bool capture_layout(SymbolId cls) const;
    bool concurrent_handle(SymbolId cls) const;
    bool guarded_class(SymbolId cls) const;
    bool in_guarded_library(SymbolId owner) const;
    bool fields_transferable(SymbolId cls) const;
    std::vector<SymbolId> all_fields(SymbolId cls) const;
    void callees(const IrNode& node, std::vector<std::pair<SymbolId, Span>>& out) const;
    std::optional<Reason> direct(const IrNode& node) const;
    void summarize();
};

// Check task operations and #ThreadSafe once all implicit callees are present.
void check_task_safety(const IrProgram& program);

} // namespace neura
