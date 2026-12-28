#include "util/work_counts.hpp"

#include <cstdlib>
#include <fstream>

namespace neura::work {
namespace detail {
namespace {
const char* destination() noexcept {
    const char* path = std::getenv("NEURA_TEST_WORK_COUNTS");
    return path && *path ? path : nullptr;
}
} // namespace

const bool on = destination() != nullptr;
std::atomic<std::uint64_t> counts[static_cast<std::size_t>(Count::Size)]{};
} // namespace detail

const char* name(Count count) noexcept {
    switch (count) {
    case Count::LoweredExpressions: return "lowered-expressions";
    case Count::ImportNamesRead: return "import-names-read";
    case Count::DiagnosticsCompared: return "diagnostics-compared";
    case Count::FixConflictTests: return "fix-conflict-tests";
    case Count::EditCharactersWritten: return "edit-characters-written";
    case Count::LineCharactersMeasured: return "line-characters-measured";
    case Count::TypeKeyCharacters: return "type-key-characters";
    case Count::PurityNodes: return "purity-nodes";
    case Count::SpecializedTypeNodes: return "specialized-type-nodes";
    case Count::AnalysesRun: return "analyses-run";
    case Count::DocumentsParsed: return "documents-parsed";
    case Count::CompletionTokensRead: return "completion-tokens-read";
    case Count::RenameMappingSteps: return "rename-mapping-steps";
    case Count::Size: break;
    }
    return "?";
}

std::string report() {
    std::string text;
    for (std::size_t i = 0; i < static_cast<std::size_t>(Count::Size); ++i) {
        text += name(static_cast<Count>(i));
        text += ' ';
        text += std::to_string(detail::counts[i].load(std::memory_order_relaxed));
        text += '\n';
    }
    return text;
}

namespace {
// Writes the counts when the process exits normally.
struct WriteAtExit {
    ~WriteAtExit() {
        const char* path = std::getenv("NEURA_TEST_WORK_COUNTS");
        if (!detail::on || !path) return;
        // A process that counted nothing, such as one that only started
        // another, leaves the file to the process that did the work.
        bool any = false;
        for (const auto& count : detail::counts) any = any || count.load(std::memory_order_relaxed) != 0;
        if (!any) return;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << report();
    }
} write_at_exit;
} // namespace

} // namespace neura::work
