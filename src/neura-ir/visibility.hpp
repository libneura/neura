#pragma once

#include "ir.hpp"
#include "verifier.hpp"

#include <map>
#include <string_view>
#include <vector>

namespace neura {

// Whether `path`, a library identity such as "std/net/internal/handoff.nra",
// names a module that a program cannot import (E0702): one with an `Internal`
// component, that is a directory named `internal` or the file internal.nra.
bool internal_library_path(std::string_view path);

// Whether `id` is declared in a file of the standard library, as the file's
// library identity says. The source loader checks that identity against the
// installed library before lowering's output or a .nir input reaches the
// lowered-IR boundary (E0706, E0707).
bool library_declaration(const IrProgram& program, SymbolId id);

// Which declarations of the standard library a program can name from its
// source (program-visible) and which it cannot (library-internal).
//
// A library declaration is program-visible when every declaration on its
// owner chain, itself included, is exported, up to a module of a file a
// program can import, or up to a declaration that an exported alias names,
// when that alias is itself program-visible and is declared in a library
// file (`export let Variant = model.Variant;` makes model.Variant and its
// exported members visible). Only aliases the linked program contains count,
// so a declaration reached only through values is library-internal in a
// program that links no public name for it; an alias in a program file never
// counts. A variant follows its enum; a parameter, local or type parameter
// follows its owner; the `$static` scope of a class is transparent. A
// specialized instance follows the generic declaration it copies, and is
// library-internal as well when one of its type arguments is; a function that
// lowering specialized at compile time (Comptime.md) follows its template, the
// declaration that the source names; the class of a
// function value is library-internal when a parameter or result type is. Program
// declarations, and compiler-made symbols that belong to no file, are never
// library-internal. A declaration tagged `.Internal`, or one inside a tagged
// declaration, is library-internal as an unexported one is, unless a visible
// exported library alias names it.
class LibraryVisibility {
public:
    explicit LibraryVisibility(const IrProgram& program);

    bool internal(SymbolId id) const;
    // Whether `type` names a library-internal class, interface or enum, in
    // itself or in a type argument.
    bool internal(const IrType& type) const;
    // The declaration that source names to reach `id`: the template of a
    // library function specialized at compile time, and `id` for any other.
    SymbolId declaration(SymbolId id) const;

private:
    enum class State : unsigned char { Unknown, Visiting, Visible, Internal };

    const IrProgram& program_;
    std::vector<bool> aliased_;
    std::map<SymbolId, const IrInstance*> instances_;
    std::map<SymbolId, SymbolId> templates_;
    mutable std::vector<State> states_;

    bool compute(SymbolId id) const;
    bool declared_internal(SymbolId id) const;
};

// The visibility rule of lowered NeuraIR (docs/Project.md, NeuraIR and optimization): code in
// a file that is not one of the standard library's reaches the library only
// as its source could.
// - A declaration it names (an allocation and its constructor, a call of a
//   module-level or static function, a function value, a global, a module,
//   a variant, a type test or cast, an unpack from any, a base, an overridden
//   method or an implemented interface) is program-visible.
// - A member it reaches through a value (a field, or a method called or
//   bound on a receiver) is exported and not itself tagged `.Internal`; its
//   class need not be visible.
// - A constructor is named, not reached: the one an allocation or a base
//   initialization names is program-visible, and so is the direct base's own
//   constructor that a base initialization naming none, or a class without a
//   constructor, runs.
// - A value of a library-internal type is never made from nothing: no
//   literal, nil or conversion has such a type, no type argument mentions
//   one unless an argument of the same call holds a value whose type does,
//   and no field or global of a program declaration holds a library-internal
//   enum or tuple, whose default would be such a value.
// Lowering generates four references that this would refuse, and they are
// admitted in exactly the shapes it generates: Std.Concurrent.Task's
// constructor around a Spawn, Std.Concurrent.Scope's around the identity a
// scope block binds, Std.Io.Internal.CloseOutcome.close_outcome for `using`,
// and the members of Std.Ui.Internal.Build for HTML factories and
// stylesheets. Checked on lowering's output and on a .nir input, before
// specialization; later stages are not checked, because specialization and
// inlining move library code into program functions.
std::vector<VerificationIssue> verify_library_visibility(const IrProgram& program);

// What a constructor-less allocation runs. An Allocate that names no
// constructor is what source's `new D()` gives when D declares no `init`.
// IRtoNeuronConversion then runs, for D and up its base chain, the class's
// `init` without parameters, or the field initializers alone for a class
// that declares no `init` (converter.cpp, Converter::constructor and
// compile_constructor). So such an allocation is valid only if the first
// class up the chain that declares an `init` declares one without
// parameters: that one runs, and its own body initializes its base. The
// verifier holds this for every allocation, a program class with no
// constructor of its own may extend a library class only under it, and
// reflection offers the allocation only under it.
class ConstructorChains {
public:
    explicit ConstructorChains(const IrProgram& program);
    // The first class up `cls`'s chain whose every `init` takes arguments,
    // or no_symbol when a constructor-less allocation of `cls` is valid.
    SymbolId blocking(SymbolId cls) const;

private:
    const IrProgram& program_;
    // A class that declares an `init`, and whether one has no parameters.
    std::map<SymbolId, bool> declared_;
};

} // namespace neura
