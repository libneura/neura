#pragma once

#include "ir.hpp"

#include <iosfwd>
#include <map>
#include <string>

namespace neura {

// The per-declaration nil-state table that `neura emit-ir --nil-table`
// prints after the listing (docs/lang/Tooling.md, emit-ir). It is a report
// for the nullability migration and changes nothing the compiler does: it
// reads the program and writes text.
//
// For every reference-typed declaration (parameter, function result, field,
// local, global, static) and for the element of every array or list of
// references held by one, it gives a state:
//   present   no `nil` and no value of unknown origin can reach it
//   unknown   a value the analysis cannot follow can reach it (a host
//             function, a function value, an `any`, an enum payload)
//   nil       `nil` can reach it, or the program compares it with `nil`
// For a state other than present it gives the reason and, when the state
// came through another declaration, the declaration and the edge it came by.
// `Optional<C>` declarations are listed with the state `optional`.
//
// The table is computed by one flow analysis over the bodies of the
// program it is given, in body and operand order, to a fixed point. The
// output depends only on the program: two runs give the same bytes.
//
// It approximates in these ways. A read counts as narrowed exactly when the
// nil analysis lists it in `non_nil_uses`. The analysis is context-
// insensitive within a specialization. A pattern's binding is present in the
// then-arm of a branch that tests the same load or field with `is`. Generated
// bodies' comparisons with nil are not seeds. Templates are skipped, so a
// generic body no instance uses is not seen. In the constructor table, no
// callee is proved init-safe: an r3 use is an upper bound.
void print_nil_table(std::ostream& output, const IrProgram& program);

// The same analysis as a graph, for `neura emit-ir --nil-graph`, which the
// nullability migrator (scripts/nil-migrate.py) reads instead of the solved
// table: every slot with its written place, every edge a value can take
// between two slots with the span of the read it starts at, the seeds, and
// every other use of a slot's value (a receiver, a cast, a host argument, a
// pack into `any`, ...) with the extent of the expression that holds it.
// The migrator merges the graphs of many programs, solves them, and writes
// source text, so every row carries byte offsets as well as lines. The
// written-type rows come from lowering (IrProgram::written_types); the rest
// is read after specialization. The format is documented in
// scripts/nil-migrate.py, its only reader.
void print_nil_graph(std::ostream& output, const IrProgram& program);

// Whether lowering records IrProgram::written_types. Off by default, so an
// ordinary compile spends nothing on it; emit-ir --nil-graph turns it on for
// the process before it loads the program.
void record_written_types(bool wanted);
bool written_types_recorded();

// A spelling of `type` that is the same in every program that names the
// same declarations: each nominal type as its name and the place it is
// declared, `Name@file#offset`, with its type arguments; a specialized
// instance as its generic declaration with the instance's arguments, so a
// type written in a template and the instance specialization makes of it
// compare equal. `instances` maps an instance to its record, or is null
// before specialization.
std::string canonical_type(const IrProgram& program, const IrType& type,
                           const std::map<SymbolId, const IrInstance*>* instances = nullptr);

} // namespace neura
