#pragma once

#include <set>
#include <span>

namespace neura {

struct Expr;
struct Parameter;
struct Statement;

// The reads of a local or a parameter that a test proves present
// (docs/lang/Types.md, Optional types, Narrowing). It runs on one function
// body before lowering, over the syntax, as the definite-assignment analysis
// does, and returns each name expression that reads a binding of the body
// on a path where every way to it passed a test that proves the binding
// present and no assignment to it since: `x != nil`, `x === nil` negated,
// `x` as a condition, `x is T`, through `!`, `&&`, `||`, the arms of an `if`
// and of a conditional, and the code after an `if` whose other branch cannot
// complete. Lowering gives such a read the payload type when the binding is
// optional; the analysis does not know types.
//
// A binding is never narrowed when it is a `&` parameter or when the body
// passes it anywhere as a `&` argument. A loop removes the facts of every
// binding it assigns before its first iteration. A nested lambda or
// generator is a body of its own: its reads of outer bindings are not
// narrowed. A `defer` body runs at its scope's exit, so nothing is narrowed
// in it. The walk visits each statement and expression once.
std::set<const Expr*> proved_present_reads(std::span<const Parameter> parameters,
                                           std::span<const Statement> body);

} // namespace neura
