#pragma once

// The parts of `neura check --fix` that do not run the compiler
// (docs/lang/Tooling.md, "Fixes"): which suggestions a round applies, when
// --fix-library may edit the standard library, why a site has no fix, and
// the report of --dry-run.

#include "util/diagnostic.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neura::cli::fix {

// A machine-applicable suggestion of a diagnostic with `code`.
struct Candidate {
    std::string code;
    DiagnosticSuggestion suggestion;
};

// Whether two edits of one file cannot both apply: their byte ranges
// intersect, or both insert at one offset different text. The same edit
// twice does not conflict.
bool conflicts(const DiagnosticEdit& a, const DiagnosticEdit& b);

// What one round applies, and what it never will.
struct Choice {
    std::vector<Candidate> chosen;
    // Suggestions of one code that cover the same spans with different
    // text, such as a typed fix from a generic body whose instances
    // disagree: none of them applies, and the site needs a hand.
    std::vector<Candidate> conflicting;
};

// The suggestions one round applies, each whole: in the order of the file
// and offset of their first edit, then code, a suggestion is taken when none
// of its edits conflicts with an edit already taken. A suggestion repeated
// with the same edits is taken once. The rest wait for the next round, which
// sees the text these produce.
Choice choose(std::vector<Candidate> candidates);

// Why `check --fix-library` may not edit the standard library `library` that
// the executable `executable` uses when run in `current`, or nothing when it
// may. It may only when the library is the working tree's own: found as
// `<prefix>/stdlib` beside the build directory that holds the executable
// (not an installed `share/neura/stdlib`), `<prefix>` is a source checkout
// (it holds a `.git` directory or file), and `current` is at or below
// `<prefix>`.
std::optional<std::string> library_refusal(const std::filesystem::path& executable,
                                           const std::filesystem::path& library,
                                           const std::filesystem::path& current);

// Why `diagnostic` has no machine-applicable fix, in one line.
// `syntax_only`: the site was found without lowering, which a fix marked
// `fix: typed` needs.
std::string reason_without_fix(const Diagnostic& diagnostic, bool syntax_only);

// One line of the --dry-run report.
struct Record {
    // Error: an error of a code outside --fix-only, which can hide sites
    // after it (a stage that stops at an error reports nothing beyond it).
    // Conflict: two fixes of one code for the same span (Choice::conflicting).
    enum class Kind { Edit, NoFix, Conflict, Error, Refused };
    Kind kind = Kind::Edit;
    std::string code;
    std::string file;
    std::size_t line = 0;
    std::size_t column = 0;
    std::size_t offset = 0;
    std::size_t length = 0;
    // The replacement of an edit, or the reason of the other kinds.
    std::string text;
    std::size_t round = 1;
};

// The report: one line per record, sorted by file, kind (edits, sites
// without a fix, conflicts, other errors, refusals), round, offset and code, then a
// summary line.
// Paths below `current` are written relative to it.
std::string report(std::vector<Record> records, std::size_t rounds, const std::filesystem::path& current);

} // namespace neura::cli::fix
