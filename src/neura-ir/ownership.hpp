#pragma once

#include "instantiation_origin.hpp"
#include "ir.hpp"

namespace neura {

// docs/lang/Neura0.3.1.md, UniquePointer: the compile-time ownership rules
// for `UniquePointer<T>` over the specialized, linked program, before any
// optimization.
//
// - A local or parameter of a UniquePointer type is an owner place. Every
//   use of it as a value moves it: an argument, a return, an initializer,
//   an assignment, a field store, a capture, and the receiver of `move()`.
//   The receiver of any other method (`with_read`, `with_mut`, `to_string`),
//   `==`, `!=` and a nil test do not move it. A use of a place that has
//   moved, or that has moved on some path into the use (a branch, or an
//   earlier iteration of a loop), is E0460. An initialization or an
//   assignment gives the place an owner again.
// - A UniquePointer read from a field, a global or a closure's capture is a
//   place the compiler cannot follow. A value use of it is E0461; `move()`
//   and the other methods on it are allowed, and the owner object checks
//   them when they run.
//
// - with_read and with_mut take a callback written at the call (E0464): a
//   lambda or a named function. It borrows the other owners it names
//   (E0463), and the target it is lent may not escape it (E0462, the escape
//   walk of escape_walk.hpp); a with_read callback may not write the target
//   (E0467, by the write facts of purity.hpp).
// - An owner is not placed where it could be copied (E0466).
//
// The trusted pointer implementation is not checked. Throws E0460-E0464,
// E0466 or E0467.
// Whether a value of `type` is a UniquePointer, which has one owner and is
// never copied out of a field, a global or a capture (E0461).
bool unique_owner_type(const IrProgram& program, const IrType& type);

// Whether `type` is or holds a UniquePointer: in itself, through an optional
// at any depth (an instance of Optional names its payload only in its
// instance record), or through a type argument. A function type that takes
// or returns one holds none.
bool holds_unique_owner(const IrProgram& program, const IrType& type);

void check_ownership(const IrProgram& program, const InstantiationOrigins* origins = nullptr);

} // namespace neura
