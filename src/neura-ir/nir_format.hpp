#pragma once

#include "ir.hpp"

#include <functional>
#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace neura {

// The versioned .nir file: NeuraIR before optimization. docs/NirFormat.md
// specifies the encoding. Reading what write_nir produced yields a program
// equal to the original in every symbol, type, region, operand, and span.
inline constexpr std::uint16_t nir_major_version = 1;
// ConformanceCall (docs/design/Records030.md) is written under this minor
// version, assigned to static interface requirements.
inline constexpr std::uint16_t nir_records_minor = 13;
// NeuraIR 1.12, the matching milestone (docs/design/Matching030.md): a
// return inside a scoped value, which the postfix `?` lowers to, and the
// type `any` with its operations. A file uses it only when its program
// does.
inline constexpr std::uint16_t nir_any_minor = 12;
// NeuraIR 1.14, the lifetime milestone (docs/design/Lifetime030.md): the
// operations Cleanup, Pending and Yield and the attribute generator.resume.
// A file uses it only when its program does.
inline constexpr std::uint16_t nir_lifetime_minor = 14;
// NeuraIR 1.15, the 0.3.0 expressions (docs/design/Expressions030.md): the
// operations ConcatText (tag 73) and TypeOf (tag 74). A file uses it only
// when its program does.
inline constexpr std::uint16_t nir_expressions_minor = 15;
// NeuraIR 1.16 adds proof-only law records and no executable operations.
inline constexpr std::uint16_t nir_laws_minor = 16;
// NeuraIR 1.16 to 1.21 could also end with nil summaries and nil-narrowing
// facts; 1.22 refuses them.
inline constexpr std::uint16_t nir_narrowing_minor = 16;
// NeuraIR 1.17 adds the private Cell-storage operation and view failures.
inline constexpr std::uint16_t nir_pointer_minor = 17;
// NeuraIR 1.18 adds the private object-storage operation of shared pointers.
inline constexpr std::uint16_t nir_object_storage_minor = 18;
// NeuraIR 1.19 adds the soft-pointer cell registration.
inline constexpr std::uint16_t nir_soft_minor = 19;
// NeuraIR 1.20 adds started host requests: a starting host binding (the top
// bit of its interface version word), the scheduler operations
// request.wait, request.take, request.cancel and request.drop, and the select
// arm kind 4. No new node operation.
inline constexpr std::uint16_t nir_started_minor = 20;
// NeuraIR 1.21 (Types.md, Optional types): a class, interface or `any` type
// is never absent, and `T?` is the optional. A file that names such a type
// needs 1.21; in an older one such a type may be nil, and linking reads it
// as its optional (legacy_optional.hpp).
inline constexpr std::uint16_t nir_non_null_minor = 21;
// The minor version in which class hooks are gone (0.3.1). The hook
// attributes, which 1.11 to 1.21 carried, are malformed in it and before
// 1.11; in a file of 1.11 to 1.15 they are refused as removed.
inline constexpr std::uint16_t nir_no_hooks_minor = 22;
// NeuraIR 1.23 (Types.md, Records): the type kind Record, a value record
// named by its declaration, a class symbol with class.record. Before it a
// class.record class was a reference class; a reader of an older file
// reads it as the ordinary final class it was (no class.record). It also
// gives ValueEquals the text "==", a structural `==` that compares a float
// by IEEE 754 and a class reference with its `equals`, written for a
// record, and for a tuple, payload enum or type parameter whose `==`
// differs from `equals`; an older file with that text is refused.
inline constexpr std::uint16_t nir_value_records_minor = 23;
// This minor adds the primitive type kind `char`, a Unicode scalar value
// (docs/lang/Types.md, Characters). No new node operation.
inline constexpr std::uint16_t nir_char_minor = 24;
// This minor adds module interfaces (docs/lang/ModuleInterfaces.md): the
// module.* attributes, module handles, opaque aliases and tables.
inline constexpr std::uint16_t nir_modules_minor = 25;
// This minor adds compile-time evaluation (docs/lang/Comptime.md): the
// comptime.* attributes. No new node operation.
inline constexpr std::uint16_t nir_comptime_minor = 26;
// This minor adds full-stack applications (docs/lang/FullStack.md): the
// sql.write and sql.schema attributes, the application tags (.Server through
// .Bridge), the endpoint and route generators, and a task scope's budget
// operand. A file that uses none of them keeps its lower minor.
inline constexpr std::uint16_t nir_fullstack_minor = 27;
// The highest minor version this code reads and writes.
inline constexpr std::uint16_t nir_minor_version = nir_fullstack_minor;
// The last minor version Neura 0.3.0 released. Neura 0.3.1 added 1.16 to
// 1.24 one feature at a time and released only 1.24: the definitions of
// 1.16 to 1.23 changed while 0.3.1 was developed, and only its development
// builds wrote them (docs/NirFormat.md, Released versions).
inline constexpr std::uint16_t nir_released_minor = nir_expressions_minor;

// Whether a reader accepts a file of `minor`: a minor that 0.3.0 released,
// 1.24, or one of the development revisions 1.25, 1.26 and 1.27. A file of 1.16
// to 1.23 is refused before anything else in it is read.
constexpr bool nir_minor_readable(std::uint16_t minor) {
    return minor <= nir_released_minor || minor == nir_char_minor || minor == nir_modules_minor ||
           minor == nir_comptime_minor || minor == nir_fullstack_minor;
}

// The minor version the writer emits for a program whose features need
// `minor`: the same minor when 0.3.0 released it, so a program that uses no
// newer feature is written as 1.0. Later features use 1.24, 1.25 or 1.26.
constexpr std::uint16_t nir_written_minor(std::uint16_t minor) {
    return minor <= nir_released_minor ? minor : std::max(minor, nir_char_minor);
}
// The minor version that added the class hook attributes hook.get, hook.set
// and hook.of; a file before it cannot carry them.
inline constexpr std::uint16_t nir_retired_hooks_minor = 11;

std::vector<std::uint8_t> write_nir(const IrProgram& program);
// As above, writing `label(path)` in place of each source path: in the span
// path table and as the name of each File symbol. A module archive uses it
// to record paths relative to its sources (docs/lang/ModuleInterfaces.md).
std::vector<std::uint8_t> write_nir(const IrProgram& program,
                                    const std::function<std::string(const std::string&)>& label);

class NirError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Decodes a .nir file and checks its structure: magic, version, enum tags,
// symbol and file references, nesting depth, the attribute registry's rules
// (attributes.def), and that every byte is read.
// Semantic checks belong to the NeuraIR verifier, which the build runs on
// the result. Throws NirError naming `origin`.
IrProgram read_nir(std::span<const std::uint8_t> bytes, const std::string& origin,
                   std::uint16_t* minor_version = nullptr, std::size_t proof_fuel = default_proof_fuel);

// True when `bytes` starts with the .nir magic.
bool is_nir(std::span<const std::uint8_t> bytes);

} // namespace neura
