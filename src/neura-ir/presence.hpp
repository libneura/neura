#pragma once

#include <functional>
#include <map>
#include <set>
#include <span>

namespace neura {

struct Expr;
struct Parameter;
struct PatternSyntax;
struct Statement;
struct TypeSyntax;

// What a pattern says about an optional subject, decided by lowering on the
// resolved pattern: whether it matches the absent value, and whether every
// value it matches is present. Lowering, the coverage of a match and this
// analysis use the one decision (Lowering::arm_presence), never a spelling.
struct ArmPresence {
    bool matches_absent = false;
    bool proves_present = false;
};

// How the analysis asks lowering about the names it cannot resolve: the
// facts of a match arm's pattern, given the declared type of the subject
// when it is a binding of the body declared with one (null otherwise: the
// facts that hold whatever the subject's type), and whether a type in
// `x is T` can be the absent value (an optional type, through any alias).
struct PresenceResolver {
    std::function<ArmPresence(const PatternSyntax&, const TypeSyntax*)> arm;
    std::function<bool(const TypeSyntax&)> can_be_absent;
};

// The reads that a test proves present (docs/lang/Types.md, Optional types,
// Narrowing). It runs on one function body before lowering, over the
// syntax, as the definite-assignment analysis does. A read is proved when
// every way to it passed a test that proves the place present and no
// assignment to the place, or to a place it is reached through, since:
// `x != nil`, `x !== nil`, `x === nil` negated, `x` as a condition,
// `x is T` where T cannot be absent, through `!`, `&&`, `||`, the arms of an `if` and of an `if`
// expression, and the code after an `if` whose other branch cannot
// complete. The analysis does not know types; lowering gives such a read
// the payload type when the place is optional.
//
// `bindings` are the name expressions that read a local or a parameter of
// the body. A binding is never narrowed when it is a `&` parameter or when
// the body passes it anywhere as a `&` argument. `paths` are the other
// places: a member chain `a.b.c` and a bare name that is not a binding of
// the body (a field of `instance`, a global, or a binding a nested body
// captures). Each maps to whether its root is a binding of the body.
// Lowering narrows a path only when every step of it is a `last` or
// `const` field or binding, so that no call can change it.
//
// A loop removes, before its first iteration, the facts of every binding
// it assigns and of every path through a member it assigns. A nested lambda
// or generator is a body of its own. A `defer` body runs at its scope's
// exit, so nothing is narrowed in it. The walk visits each statement and
// expression once.
struct PresentReads {
    std::set<const Expr*> bindings;
    std::map<const Expr*, bool> paths;
};

PresentReads proved_present_reads(std::span<const Parameter> parameters, std::span<const Statement> body,
                                  const PresenceResolver& resolver);
// The same for one expression, with the parameters in scope (a law's claim).
PresentReads proved_present_reads(std::span<const Parameter> parameters, const Expr& expr,
                                  const PresenceResolver& resolver);

} // namespace neura
