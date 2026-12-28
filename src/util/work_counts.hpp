#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

// Exact counts of the units of work that the scaling tests bound
// (tests/diagnostics/fix_scale.py and tests/tooling/lsp_scaling.py). A test
// compares the counts at three sizes, so a pass that became quadratic fails
// whatever the load on the machine; wall time cannot tell that reliably.
//
// For the tests only, and not a supported interface: counting is on when
// the environment variable NEURA_TEST_WORK_COUNTS names a file, which the
// process writes the counts to when it exits, and the language server then
// also answers the request `neura/test/workCounts`. Off, each count is one
// test of a flag.
namespace neura::work {

enum class Count : std::size_t {
    LoweredExpressions,     // Lowering::expression entered.
    ImportNamesRead,        // Entries of `import { ... }` names read to resolve a name or check an item.
    DiagnosticsCompared,    // Kept diagnostics compared with a new one to drop a repeat.
    FixConflictTests,       // Pairs of edits tested for a conflict by check --fix.
    EditCharactersWritten,  // Characters of a file written or moved to apply edits.
    LineCharactersMeasured, // Characters of a line measured into display cells to print a diagnostic.
    TypeKeyCharacters,      // Characters of type keys the purity analysis built.
    PurityNodes,            // Nodes of the bodies the purity analysis walked, again for each walk.
    SpecializedTypeNodes,   // Type nodes specialization built or copied while substituting.
    AnalysesRun,            // Programs the language server lowered for a file's analysis.
    DocumentsParsed,        // Documents the language server read the syntax of.
    CompletionTokensRead,   // Tokens a completion request read to place the word.
    RenameMappingSteps,     // Places a rename's check mapped between texts, and their search steps.
    Size
};

namespace detail {
extern const bool on;
extern std::atomic<std::uint64_t> counts[static_cast<std::size_t>(Count::Size)];
} // namespace detail

inline void add(Count count, std::uint64_t amount = 1) noexcept {
    if (detail::on) detail::counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

// Whether counting is on.
inline bool enabled() noexcept { return detail::on; }

// A count so far.
inline std::uint64_t value(Count count) noexcept {
    return detail::counts[static_cast<std::size_t>(count)].load(std::memory_order_relaxed);
}

// The name of a count, as reported.
const char* name(Count count) noexcept;

// The counts so far, one `name value` line each.
std::string report();

} // namespace neura::work
