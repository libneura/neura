#include "fix.hpp"

#include "tooling/json.hpp"
#include "util/work_counts.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>

namespace fs = std::filesystem;

namespace neura::cli::fix {

namespace {

std::string_view applicability_name(Applicability applicability) {
    switch (applicability) {
    case Applicability::MachineApplicable: return "MachineApplicable";
    case Applicability::MaybeIncorrect: return "MaybeIncorrect";
    case Applicability::HasPlaceholders: return "HasPlaceholders";
    case Applicability::Unspecified: break;
    }
    return "Unspecified";
}

// The edits of a suggestion in file and offset order, for comparing two.
std::vector<std::tuple<std::string, std::size_t, std::size_t, std::string>> key(const DiagnosticSuggestion& suggestion) {
    std::vector<std::tuple<std::string, std::size_t, std::size_t, std::string>> result;
    for (const auto& edit : suggestion.edits)
        result.emplace_back(edit.span.file, edit.span.offset, edit.span.length, edit.replacement);
    std::ranges::sort(result);
    return result;
}

bool below(const fs::path& path, const fs::path& root) {
    const auto relative = path.lexically_relative(root);
    return !relative.empty() && *relative.begin() != "..";
}

} // namespace

bool conflicts(const DiagnosticEdit& a, const DiagnosticEdit& b) {
    work::add(work::Count::FixConflictTests);
    if (a.span.file != b.span.file) return false;
    if (a.span.offset == b.span.offset && a.span.length == b.span.length && a.replacement == b.replacement) return false;
    const auto a_end = a.span.offset + a.span.length;
    const auto b_end = b.span.offset + b.span.length;
    if (a.span.length == 0 && b.span.length == 0) return a.span.offset == b.span.offset;
    // An insertion at the edge of a replaced range is applied at a different
    // point of the result, so only an insertion strictly inside conflicts.
    if (a.span.length == 0) return a.span.offset > b.span.offset && a.span.offset < b_end;
    if (b.span.length == 0) return b.span.offset > a.span.offset && b.span.offset < a_end;
    return a.span.offset < b_end && b.span.offset < a_end;
}

Choice choose(std::vector<Candidate> candidates) {
    const auto first = [](const Candidate& candidate) {
        const auto& edit = *std::ranges::min_element(candidate.suggestion.edits, [](const auto& a, const auto& b) {
            return std::tie(a.span.file, a.span.offset) < std::tie(b.span.file, b.span.offset);
        });
        return std::tie(edit.span.file, edit.span.offset);
    };
    std::erase_if(candidates, [](const Candidate& candidate) { return candidate.suggestion.edits.empty(); });
    if (candidates.empty()) return {};
    std::ranges::stable_sort(candidates, [&](const Candidate& a, const Candidate& b) {
        const auto [a_file, a_offset] = first(a);
        const auto [b_file, b_offset] = first(b);
        return std::tie(a_file, a_offset, a.code) < std::tie(b_file, b_offset, b.code);
    });
    // The spans a suggestion covers, without its text.
    const auto spans = [](const Candidate& candidate) {
        std::vector<std::tuple<std::string, std::size_t, std::size_t>> result;
        for (const auto& [file, offset, length, _] : key(candidate.suggestion)) result.emplace_back(file, offset, length);
        return std::pair{candidate.code, result};
    };
    std::map<decltype(spans(candidates.front())), std::set<decltype(key(DiagnosticSuggestion{}))>> texts;
    for (const auto& candidate : candidates) texts[spans(candidate)].insert(key(candidate.suggestion));
    Choice choice;
    // The edits taken, by file: replacements and insertions apart, each by
    // offset. Replacements taken do not overlap (but for repeats of one
    // edit), so the one before an edit and those that start inside it are
    // all that can conflict with it, and an insertion conflicts only with
    // one at its offset or inside a replacement; each test looks at a few
    // neighbours instead of every edit taken.
    struct Taken {
        std::multimap<std::size_t, DiagnosticEdit> replaced;
        std::multimap<std::size_t, DiagnosticEdit> inserted;
    };
    std::map<std::string, Taken, std::less<>> taken;
    const auto clashes = [&](const DiagnosticEdit& edit) {
        const auto found = taken.find(edit.span.file);
        if (found == taken.end()) return false;
        const auto& [replaced, inserted] = found->second;
        const auto start = edit.span.offset;
        const auto end = start + edit.span.length;
        auto next = replaced.lower_bound(start);
        if (next != replaced.begin() && conflicts(edit, std::prev(next)->second)) return true;
        for (; next != replaced.end() && next->first < std::max(end, start + 1); ++next)
            if (conflicts(edit, next->second)) return true;
        if (edit.span.length == 0) {
            const auto [from, to] = inserted.equal_range(start);
            return std::any_of(from, to, [&](const auto& other) { return conflicts(edit, other.second); });
        }
        const auto inside = inserted.upper_bound(start);
        return inside != inserted.end() && inside->first < end;
    };
    std::set<decltype(key(DiagnosticSuggestion{}))> seen;
    for (auto& candidate : candidates) {
        if (!seen.insert(key(candidate.suggestion)).second) continue;
        if (texts.at(spans(candidate)).size() > 1) {
            choice.conflicting.push_back(std::move(candidate));
            continue;
        }
        if (std::ranges::any_of(candidate.suggestion.edits, clashes)) continue;
        for (const auto& edit : candidate.suggestion.edits) {
            // Edits taken at one offset are repeats of one edit (anything
            // else clashes), so one is kept: an edit that many suggestions
            // share, such as one import statement, is tested once.
            auto& file = taken[edit.span.file];
            auto& edits = edit.span.length == 0 ? file.inserted : file.replaced;
            if (!edits.contains(edit.span.offset)) edits.emplace(edit.span.offset, edit);
        }
        choice.chosen.push_back(std::move(candidate));
    }
    return choice;
}

std::optional<std::string> library_refusal(const fs::path& executable, const fs::path& library,
                                           const fs::path& current) {
    if (library.empty()) return "this neura has no standard library beside it";
    std::error_code error;
    const auto prefix = executable.parent_path().parent_path();
    const auto own = fs::weakly_canonical(prefix / "stdlib", error);
    if (error || fs::weakly_canonical(library, error) != own || error)
        return "the standard library " + library.generic_string() +
               " is an installed one, not the stdlib/ of the source tree that holds this neura's build directory";
    const auto tree = own.parent_path();
    if (!fs::exists(tree / ".git", error))
        return tree.generic_string() + " is not a source checkout (it holds no .git)";
    const auto here = fs::weakly_canonical(current, error);
    if (error || (here != tree && !below(here, tree)))
        return "the current directory is not inside " + tree.generic_string() +
               ", the source tree whose stdlib/ this neura uses";
    return std::nullopt;
}

std::string reason_without_fix(const Diagnostic& diagnostic, bool syntax_only) {
    if (const auto* fix = diagnostic.argument("fix"); fix && *fix == "typed" && syntax_only)
        return "needs a typed fix, which --syntax-only cannot make";
    if (const auto* judgement = diagnostic.argument("no-fix")) return "needs a hand: " + *judgement;
    if (const auto* data = diagnostic.data()) {
        for (const auto& suggestion : data->suggestions) {
            if (suggestion.applicability != Applicability::MachineApplicable)
                return "its suggestion is " + std::string(applicability_name(suggestion.applicability)) + ": " +
                       suggestion.message;
        }
    }
    return std::string("no machine-applicable fix: ") + diagnostic.what();
}

std::string report(std::vector<Record> records, std::size_t rounds, const fs::path& current) {
    const auto display = [&](const std::string& file) {
        const fs::path path(file);
        if (path.is_absolute() && below(path, current)) return path.lexically_relative(current).generic_string();
        return path.generic_string();
    };
    std::ranges::stable_sort(records, [](const Record& a, const Record& b) {
        return std::tie(a.file, a.kind, a.round, a.offset, a.code, a.text) <
               std::tie(b.file, b.kind, b.round, b.offset, b.code, b.text);
    });
    records.erase(std::ranges::unique(records, [](const Record& a, const Record& b) {
        return a.kind == b.kind && a.file == b.file && a.round == b.round && a.offset == b.offset &&
               a.length == b.length && a.code == b.code && a.text == b.text;
    }).begin(), records.end());
    std::ostringstream out;
    std::set<std::string> edited;
    std::size_t edits = 0;
    std::size_t without = 0;
    std::size_t refused = 0;
    std::size_t errors = 0;
    // A site whose fixes differ is one conflict, listed with each fix.
    std::set<std::tuple<std::string, std::size_t, std::string>> conflicts;
    for (const auto& record : records) {
        const auto code = record.code.empty() ? std::string("-") : record.code;
        const auto place = display(record.file) + ":" + std::to_string(record.line) + ":" + std::to_string(record.column);
        switch (record.kind) {
        case Record::Kind::Edit:
            ++edits;
            edited.insert(record.file);
            out << "edit " << code << ' ' << place << ' ' << record.offset << '+' << record.length << ' '
                << tooling::Json(record.text).dump();
            if (record.round != 1) out << " round=" << record.round;
            out << '\n';
            break;
        case Record::Kind::NoFix:
            ++without;
            out << "nofix " << code << ' ' << place << ' ' << record.text << '\n';
            break;
        case Record::Kind::Conflict:
            conflicts.emplace(record.file, record.offset, record.code);
            out << "conflict " << code << ' ' << place << ' ' << record.text << '\n';
            break;
        case Record::Kind::Error:
            ++errors;
            out << "error " << code << ' ' << place << ' ' << record.text << '\n';
            break;
        case Record::Kind::Refused:
            ++refused;
            out << "refused " << display(record.file) << ' ' << record.text << '\n';
            break;
        }
    }
    const auto count = [](std::size_t n, std::string_view one, std::string_view many) {
        return std::to_string(n) + " " + std::string(n == 1 ? one : many);
    };
    out << "summary: " << count(edits, "edit", "edits") << " in " << count(edited.size(), "file", "files") << ", "
        << count(without, "site", "sites") << " without a fix, " << count(conflicts.size(), "conflict", "conflicts")
        << ", " << count(errors, "other error", "other errors")
        << ", " << count(refused, "file", "files") << " refused, "
        << count(rounds, "round", "rounds") << '\n';
    return std::move(out).str();
}

} // namespace neura::cli::fix
