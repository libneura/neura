#pragma once

#include "ir.hpp"

#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace neura {

// The equality sites of a program, for the one-shot migration that swaps
// class `==` and `===` (scripts/equality-swap.py). Editor information, never
// part of a .nir file or an image: lowering records a site only while
// recording is on (emit-ir --equality-sites), and recording changes nothing
// it lowers.
//
// A site is one written `==`, `!=`, `===` or `!==`: its operator's span, the
// span of the whole expression, the path lowering took (`nil`: a comparison
// with `nil`; `optional`: an optional operand, tested for absence first;
// `identity`: a class reference compared as a reference; `equals`: a call of
// `equals`, or the value member it resolves to; `value`: a comparison of
// values), and both operand types as lowered.
struct EqualitySite {
    Span op;
    Span expr;
    std::string path;
    std::string left;
    std::string right;
    // Whether an operand's type mentions a type parameter: the site is then
    // seen again in each instance that specialization makes.
    bool generic = false;
};

void record_equality_sites(bool on);
bool recording_equality_sites();
void add_equality_site(EqualitySite site);
// The sites recorded so far, in the order lowering reached them.
std::vector<EqualitySite> recorded_equality_sites();

// The line that `neura check --swap-equality` puts first in each file it
// rewrites: a file whose first line it is is written in the meaning of 0.3.1.
inline constexpr std::string_view equality_marker = "// neura: equality 0.3.1";

// Whether a file's text carries the marker (docs/lang/Neura0.3.1.md,
// Equality): `Marked` when its first line, after a UTF-8 byte order mark,
// is exactly the marker, with nothing after it but spaces and tabs before
// the line's end (LF or CR LF). `Malformed` when a line of the file's
// leading comments, the lines before its first line of code, looks like the
// marker (a `//` comment that starts with `neura` and mentions `equality`)
// and is not one: indented, not the first line, or other text (such as
// `0.3.10`); `line` (from 1) and `reason` say which and why. `None`
// otherwise. Reads the leading comments only, so its cost is theirs.
struct EqualityMarker {
    enum class Kind { None, Marked, Malformed };
    Kind kind = Kind::None;
    std::size_t line = 0;
    std::string reason;
};
EqualityMarker equality_marker_of(std::string_view text);

// The typing `neura check --swap-equality` classifies by: while it is on, a
// user file without the marker line has the equality of 0.3.0, so that a
// program written for it checks as it did (class `==` and `!=` compare
// identity, an owner included, `===` and `!==` call `equals` on any operand,
// a value or a type parameter included, and `x === nil` tests absence on any
// optional), and an error that the swap itself removes does not stop the
// classification. Library, generated and marked files keep the meaning of
// 0.3.1. Only for classifying: a program lowered so is never emitted.
void type_equality_as_030(bool on);
// Whether `file` has the equality of 0.3.0 now.
bool equality_as_030(const std::string& file);

// A type as the migration reads it: its kind, then what the kind needs, as
// `class:'Name'`, `interface:'Name'`, `opt(class:'Name')`,
// `tuple(int:'int32',float:'float64')`, `record:'Name'` (a value record), `penum:'Name'` (an enum with a
// payload), `enum:'Name'`, `tparam:'T'` with its bound after `<:`. Names are
// quoted. A kind this function does not know is `unknown:N`, so that
// a reader that meets one stops instead of guessing.
std::string describe_equality_type(const IrProgram& program, const IrType& type);

// One JSON object per line: each file's equality operators as the lexer
// finds them, every site lowering recorded, then, for a
// specialized `program`, one `instance` line for each comparison an instance
// of a generic makes at a generic site, with its operation and operand type.
// `status` is "ok", or "failed" when lowering stopped at an error (the sites
// it recorded before are still printed, and no instance is). Sites and
// operators of the standard library and of generated files are printed only
// with `library`; instances are printed for every generic site.
void print_equality_sites(std::ostream& out, const IrProgram* program, const std::string& status, bool library);

} // namespace neura
