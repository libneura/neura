#pragma once

#include "neura-ir/ir.hpp"
#include "nvr/image.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace neura::backend {

struct ConversionOptions {
    // Emit the optional SMAP section. Paths are relative to the deepest
    // directory that contains every program source file, and standard
    // library files are labeled by their path below the library root (see
    // source_label), so the image carries no build-machine directories.
    bool source_map = true;
    // Emit the optional LIFT section: the typed operations behind each block
    // that the runtime may prove and run natively (docs/runtime/NVR.md,
    // "Lift hints"). The runtime never trusts it.
    bool lift_hints = true;
    // Functions to convert in addition to those reachable from the entry
    // point, for embedders and tests that call them directly. A module
    // function is specialized for the module that declares it.
    std::vector<SymbolId> extra_functions;
    // When not empty, the image has one start function per listed function
    // instead of one for the program's entry point: each runs the program's
    // initialization, calls its function, and returns 0. `neura test` uses
    // this with the test functions, which take no arguments and return void.
    // The first start function is the image's entry.
    std::vector<SymbolId> entries;
    // A separate session starts by running initializers, then waits for
    // calls of these explicitly selected operations on this receiver.
    SymbolId session_receiver = no_symbol;
    std::vector<SymbolId> session_operations;
    // Preserve an executable stop boundary after every source statement.
    // Debuggers opt in; ordinary builds retain their existing graphs, step
    // counts and image bytes. SMAP then names the statement whose effects
    // have not yet happened, rather than a later failure in a merged block.
    bool debug_statements = false;
    // Re-prove non-nil receiver uses on this exact executable IR.
    bool elide_nil_checks = false;
    // Share frame words between anonymous scalars with disjoint lifetimes
    // and clear dead temporary words on branches out of loops.
    // Statement debugging always keeps the original layout.
    bool reuse_temporary_slots = false;
    // In a closed Std.Web program, let the browser omit click positions
    // when the emitted code cannot observe them.
    bool specialize_ui_root = false;
};

// What an image function implements.
struct FunctionOrigin {
    enum class Role {
        // An IR function. Module functions are specialized per concrete
        // module receiver; class methods take the receiver as parameter 0.
        Function,
        // Allocation-time initialization of the class `symbol`. `receiver`
        // identifies the declared constructor, or no_symbol for an implicit one.
        Constructor,
        // Cleanup of a class and its bases, most derived first.
        Destructor,
        // Text concatenation for string `+`.
        Concatenate,
        // The UTF-8 text of one character, a Unicode scalar value.
        CharText,
        ValueEquals, ValueHash, ValueText,
        // `==` of a record (value_record.hpp): its components compared as
        // `==` compares them, floats by IEEE 754 and class references by
        // identity, at any depth of inline values.
        ValueCompare,
        // Program start: runs top-level statements and module initializers
        // that are not literals, then calls the entry function `symbol`.
        Start,
        // A function whose parameters and result cross a one-word runtime
        // boundary (a spawned task, a parallel item, a host callback) when
        // the function `symbol` takes or returns a tuple. The tuple is boxed
        // into its heap layout on the way out and unboxed on the way in;
        // `receiver` is the module the target is specialized for.
        Boundary,
        // Copies a collection that the runtime built from boxed tuples into
        // the inline aggregate elements the program uses: `symbol` indexes
        // the collection type that Converter records.
        UnboxCollection,
    };

    Role role = Role::Function;
    SymbolId symbol = no_symbol;
    SymbolId receiver = no_symbol;

    auto operator<=>(const FunctionOrigin&) const = default;
};

struct Conversion {
    nvr::Image image;
    // One entry per image function, in function table order.
    std::vector<FunctionOrigin> functions;
};

// The source map label of `file`: its path below the standard library root
// for a trusted library file, and otherwise its path relative to the deepest
// directory that contains every program (non-library) file. A module generated
// for a C import is labeled <c-import>/<file name> (see c_import_directory).
std::string source_label(const IrProgram& program, const std::string& file);

// IRtoNeuronConversion. Converts verified, optimized NeuraIR into an NVR
// image whose neuron graphs compute the program's arithmetic, comparisons,
// and branch decisions. Throws a Diagnostic at the first operation whose
// semantics are not defined or not supported; see docs/Backend.md.
Conversion convert(const IrProgram& program, const ConversionOptions& options = {});

struct BuildOptions {
    bool optimize = true;
    bool source_map = true;
    bool lift_hints = true;
    bool debug_statements = false;
    bool elide_nil_checks = true;
};

// The pipeline shared by `neura build` from source and from .nir: verify the
// IR, optimize it unless disabled, and convert it.
void prepare_for_conversion(IrProgram& program, const BuildOptions& options);
Conversion build(IrProgram program, const BuildOptions& options = {});

} // namespace neura::backend
