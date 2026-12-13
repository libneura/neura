#pragma once

#include "deep_stack.hpp"

#include "util/work_counts.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neura {

class Diagnostic;

struct Span {
    std::string file;
    std::size_t line{1};
    std::size_t column{1};
    std::size_t offset{};
    std::size_t length{};
};

enum class Severity { Error, Warning, Note, Help };

// How safely a tool may apply a suggestion without a person reading it
// (the same scale as rustc's).
enum class Applicability { MachineApplicable, MaybeIncorrect, HasPlaceholders, Unspecified };

struct DiagnosticLabel {
    Span span;
    std::string text;
    bool primary = false;
};

// Replaces the bytes of `span` (offset and length in its file) with
// `replacement`. A zero-length span is an insertion.
struct DiagnosticEdit {
    Span span;
    std::string replacement;
};

struct DiagnosticSuggestion {
    std::string message;
    std::vector<DiagnosticEdit> edits;
    Applicability applicability = Applicability::Unspecified;
};

inline bool same_suggestion(const DiagnosticSuggestion& a, const DiagnosticSuggestion& b) {
    return a.applicability == b.applicability && a.message == b.message &&
           std::ranges::equal(a.edits, b.edits, [](const DiagnosticEdit& x, const DiagnosticEdit& y) {
               return x.span.file == y.span.file && x.span.offset == y.span.offset &&
                      x.span.length == y.span.length && x.replacement == y.replacement;
           });
}

// Everything a diagnostic carries beyond its primary span and message. A
// diagnostic thrown as Diagnostic(span, message) has none of it, so that
// construction stays as cheap as before for the speculative catches in the
// parser and in overload resolution.
struct DiagnosticData {
    std::string code;
    Severity severity = Severity::Error;
    // A warning's name for -W<name> and -Wno-<name>.
    std::string name;
    // The text under the primary span.
    std::string primary_label;
    // Secondary labels; the primary label is the diagnostic's span.
    std::vector<DiagnosticLabel> labels;
    std::vector<std::string> notes;
    std::vector<std::string> helps;
    std::vector<DiagnosticSuggestion> suggestions;
    // Structured facts for programmatic consumers, such as the kind and name
    // of an unresolved reference. Never rendered.
    std::map<std::string, std::string, std::less<>> args;
    // Further errors found by a stage that recovers (the lexer and the
    // parser), in source order. The diagnostic that carries them is the
    // first error, so a caller that reads only what() and span sees the
    // same first error as before recovery existed.
    std::vector<Diagnostic> more;
    // An error that a stage reported without stopping (report_retired_form):
    // the stage goes on and throws it at its end.
    bool deferred = false;
};

class Diagnostic : public std::runtime_error {
public:
    // diagnostic-code: none: the constructor itself; sites add with_code.
    Diagnostic(Span location, std::string message)
        : std::runtime_error(std::move(message)), span(std::move(location)) {
        // A diagnostic is usually thrown where it is made (deep_stack.hpp).
        deep_stack::prepare_unwind();
    }

    static Diagnostic warning(Span location, std::string name, std::string message) {
        // diagnostic-code: none: a warning has a name instead of a code.
        Diagnostic result(std::move(location), std::move(message));
        result.edit().severity = Severity::Warning;
        result.edit().name = std::move(name);
        return result;
    }

    Span span;

    // Fluent helpers. Each returns the diagnostic so that a site reads
    // throw Diagnostic(span, "...").with_code("E0201").label("...");
    Diagnostic& with_code(std::string code) & { edit().code = std::move(code); return *this; }
    Diagnostic&& with_code(std::string code) && { return std::move(with_code(std::move(code))); }
    // The text under the primary span.
    Diagnostic& label(std::string text) & { edit().primary_label = std::move(text); return *this; }
    Diagnostic&& label(std::string text) && { return std::move(label(std::move(text))); }
    // A secondary label, which may be in another file. The generated file
    // of an anonymous record has no text to show (Types.md, Anonymous
    // records), so a label there is dropped.
    Diagnostic& label(Span at, std::string text) & {
        if (at.file.starts_with("<anonymous record ")) return *this;
        edit().labels.push_back({std::move(at), std::move(text), false});
        return *this;
    }
    Diagnostic&& label(Span at, std::string text) && { return std::move(label(std::move(at), std::move(text))); }
    Diagnostic& note(std::string text) & { edit().notes.push_back(std::move(text)); return *this; }
    Diagnostic&& note(std::string text) && { return std::move(note(std::move(text))); }
    Diagnostic& help(std::string text) & { edit().helps.push_back(std::move(text)); return *this; }
    Diagnostic&& help(std::string text) && { return std::move(help(std::move(text))); }
    Diagnostic& suggest(std::string message, std::vector<DiagnosticEdit> edits, Applicability applicability) & {
        edit().suggestions.push_back({std::move(message), std::move(edits), applicability});
        return *this;
    }
    Diagnostic&& suggest(std::string message, std::vector<DiagnosticEdit> edits, Applicability applicability) && {
        return std::move(suggest(std::move(message), std::move(edits), applicability));
    }
    Diagnostic& suggest(std::string message, Span at, std::string replacement, Applicability applicability) & {
        return suggest(std::move(message), {{std::move(at), std::move(replacement)}}, applicability);
    }
    Diagnostic&& suggest(std::string message, Span at, std::string replacement, Applicability applicability) && {
        return std::move(suggest(std::move(message), std::move(at), std::move(replacement), applicability));
    }
    Diagnostic& arg(std::string key, std::string value) & {
        edit().args.insert_or_assign(std::move(key), std::move(value));
        return *this;
    }
    Diagnostic&& arg(std::string key, std::string value) && {
        return std::move(arg(std::move(key), std::move(value)));
    }

    // Appends a further error reported after this one (see DiagnosticData::more).
    Diagnostic& also(Diagnostic next) & { edit().more.push_back(std::move(next)); return *this; }
    // The further errors, empty for a diagnostic that carries none.
    const std::vector<Diagnostic>& following() const {
        static const std::vector<Diagnostic> none;
        return data_ ? data_->more : none;
    }

    // The extra data, or null for a plain diagnostic.
    const DiagnosticData* data() const { return data_.get(); }
    std::string_view code() const { return data_ ? std::string_view(data_->code) : std::string_view{}; }
    Severity severity() const { return data_ ? data_->severity : Severity::Error; }
    // Whether the error was reported by a stage that went on (report_retired_form).
    bool deferred() const { return data_ && data_->deferred; }
    std::string_view name() const { return data_ ? std::string_view(data_->name) : std::string_view{}; }
    // A structured argument, or null.
    const std::string* argument(std::string_view key) const {
        if (!data_) return nullptr;
        const auto found = data_->args.find(key);
        return found == data_->args.end() ? nullptr : &found->second;
    }
    // The primary label first, then the secondary labels in order.
    std::vector<DiagnosticLabel> labels() const {
        std::vector<DiagnosticLabel> result{{span, data_ ? data_->primary_label : std::string{}, true}};
        if (data_) result.insert(result.end(), data_->labels.begin(), data_->labels.end());
        return result;
    }

    // A copy with `message` in place of this one's, keeping span and data.
    Diagnostic with_message(std::string message) const {
        // diagnostic-code: none: the copy keeps this diagnostic's code.
        Diagnostic result(span, std::move(message));
        result.data_ = data_;
        return result;
    }

    // Mutable data, created on first use. Copies share the data until one of
    // them is edited (copy on write), so that adding a note to a copy of a
    // caught diagnostic leaves the original unchanged.
    DiagnosticData& edit() {
        if (!data_) data_ = std::make_shared<DiagnosticData>();
        else if (data_.use_count() > 1) data_ = std::make_shared<DiagnosticData>(*data_);
        return *data_;
    }

private:
    std::shared_ptr<DiagnosticData> data_;
};

// The most errors a recovering stage (the lexer, the parser) reports before it
// stops, set by the command line's --max-errors. At least 1.
inline std::size_t& error_limit() {
    static std::size_t limit = 20;
    return limit;
}

// Collects warnings while the pipeline runs. Errors still throw; a warning is
// appended here and printed by the command line before an error or at a
// successful end. Stages report through the sink installed on this thread,
// so a library that installs none (the C++ tests) discards warnings.
class DiagnosticSink {
public:
    void report(Diagnostic diagnostic) {
        entries_.push_back(std::move(diagnostic));
        pinned_.push_back(false);
    }
    const std::vector<Diagnostic>& entries() const { return entries_; }
    std::size_t size() const { return entries_.size(); }
    // Calls `change` on every entry: a stage that learns later that a fix
    // it reported cannot be applied withdraws it.
    template <typename Change>
    void amend(Change change) {
        for (auto& entry : entries_) change(entry);
    }
    // Pins the entries at or after `from`: what lowering reported while it
    // resolved a declaration that it then keeps (lowering.cpp, resolve).
    // The declaration is not lowered again, so its reports must outlive the
    // speculative reading that happened to ask for it.
    void pin(std::size_t from) {
        for (auto i = std::min(from, pinned_.size()); i < pinned_.size(); ++i) pinned_[i] = true;
    }
    // Removes the entries at or after `size` that are not pinned, keeping
    // the order of the others: a speculative path within a stage abandoned.
    void truncate(std::size_t size) {
        std::size_t kept = std::min(size, entries_.size());
        for (std::size_t i = kept; i < entries_.size(); ++i) {
            if (!pinned_[i]) continue;
            if (i != kept) entries_[kept] = std::move(entries_[i]);
            pinned_[kept++] = true;
        }
        drop(kept);
    }
    // Removes every entry at or after `size`, pinned or not: a stage that
    // is run again from the start, which reports everything again.
    void drop(std::size_t size) {
        if (size >= entries_.size()) return;
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(size), entries_.end());
        pinned_.resize(size);
    }
    void clear() {
        entries_.clear();
        pinned_.clear();
    }
    // Removes and returns the entries at or after `from` whose severity is
    // Error (warnings that a #Deny tag made errors), in order. Deferred
    // errors stay: only the end of the stage that reported them takes them.
    std::vector<Diagnostic> take_errors(std::size_t from) {
        return take(from, [](const Diagnostic& entry) {
            return entry.severity() == Severity::Error && !entry.deferred();
        });
    }
    // Removes and returns the notes with `code` at or after `from`, in
    // order: what a stage noted for its own end, such as lowering's typing
    // of a retired string chain.
    std::vector<Diagnostic> take_notes(std::size_t from, std::string_view code) {
        return take(from, [&](const Diagnostic& entry) {
            return entry.severity() == Severity::Note && entry.code() == code;
        });
    }
    // Removes and returns the deferred errors at or after `from`, in order.
    std::vector<Diagnostic> take_deferred(std::size_t from) {
        return take(from, [](const Diagnostic& entry) { return entry.deferred(); });
    }
    // Removes the entries at or after `from` that repeat an earlier entry at
    // or after `from`: the same severity, code, location, and message. A
    // construct that a stage lowers twice reports its warnings once. The
    // entry kept gains the fixes of a repeat that differ from its own.
    // An index of the entries kept, keyed by what makes two the same, keeps
    // the pass linear in the number of entries.
    void deduplicate(std::size_t from) {
        std::vector<Diagnostic> kept;
        std::vector<bool> kept_pinned;
        std::unordered_map<std::string, std::size_t> index;
        for (std::size_t i = from; i < entries_.size(); ++i) {
            const auto& entry = entries_[i];
            std::string key;
            key += std::to_string(static_cast<int>(entry.severity()));
            key += '\x1f';
            key += entry.code();
            key += '\x1f';
            key += entry.span.file;
            key += '\x1f';
            key += std::to_string(entry.span.offset);
            key += '\x1f';
            key += std::to_string(entry.span.length);
            key += '\x1f';
            key += entry.what();
            const auto [found, added] = index.try_emplace(std::move(key), kept.size());
            const bool repeated = !added;
            if (repeated) {
                work::add(work::Count::DiagnosticsCompared);
                const auto k = found->second;
                auto& earlier = kept[k];
                if (pinned_[i]) kept_pinned[k] = true;
                // A site reported again with a different fix, such as a
                // generic body lowered for two instances, keeps both fixes,
                // so that check --fix sees that they differ.
                if (entry.data())
                    for (const auto& suggestion : entry.data()->suggestions)
                        if (!earlier.data() || std::ranges::none_of(earlier.data()->suggestions, [&](const auto& other) {
                                return same_suggestion(other, suggestion);
                            }))
                            earlier.edit().suggestions.push_back(suggestion);
            }
            if (!repeated) {
                kept.push_back(entry);
                kept_pinned.push_back(pinned_[i]);
            }
        }
        drop(from);
        for (std::size_t k = 0; k < kept.size(); ++k) {
            entries_.push_back(std::move(kept[k]));
            pinned_.push_back(kept_pinned[k]);
        }
    }

    // The sink installed on this thread, or null.
    static DiagnosticSink* current() { return current_; }

    // Installs `sink` (or none, for null) on this thread and returns the one
    // it replaces.
    static DiagnosticSink* install(DiagnosticSink* sink) {
        auto* const previous = current_;
        current_ = sink;
        return previous;
    }

private:
    // Read and written by name, never through a reference or a pointer to
    // it: a build with -fsanitize=null tests such an address against null,
    // GCC takes that test's flags from the `add` that forms the address of
    // a thread-local variable, and the linker may rewrite that `add` to a
    // `lea`, which sets no flags, when it links the variable into an
    // executable. The test then reads stale flags and reports a null store
    // that did not happen.
    static inline thread_local DiagnosticSink* current_ = nullptr;

    template <class Predicate>
    std::vector<Diagnostic> take(std::size_t from, Predicate taken) {
        std::vector<Diagnostic> result;
        std::vector<Diagnostic> kept;
        std::vector<bool> kept_pinned;
        for (std::size_t i = from; i < entries_.size(); ++i) {
            if (taken(entries_[i])) {
                result.push_back(std::move(entries_[i]));
            } else {
                kept.push_back(std::move(entries_[i]));
                kept_pinned.push_back(pinned_[i]);
            }
        }
        drop(from);
        for (std::size_t k = 0; k < kept.size(); ++k) {
            entries_.push_back(std::move(kept[k]));
            pinned_.push_back(kept_pinned[k]);
        }
        return result;
    }

    std::vector<Diagnostic> entries_;
    // Parallel to entries_: whether the entry is pinned (pin()).
    std::vector<bool> pinned_;
};

// Reports a warning to the installed sink, if any.
inline void report_warning(Diagnostic diagnostic) {
    if (auto* sink = DiagnosticSink::current()) sink->report(std::move(diagnostic));
}

// Reports the use of a retired form: an error that does not stop the stage,
// so that one run reports every site (and `check --fix` fixes them in one
// round). The caller goes on and lowers the form with its old meaning; it
// never substitutes a placeholder. The stage that installed the sink throws
// every deferred error at its end, so a program with one is never
// returned: lowering throws instead of producing a program, and no later
// stage sees it. With no sink installed, the error is thrown at once, as
// any other error.
//
// A path that lowering abandons discards what it reported only when it
// runs under SpeculativeDiagnostics; every place in lowering that catches
// an error and goes on does (the others rethrow, which ends lowering). So
// a form that is retired whatever its types are may be reported wherever
// lowering meets it, but a typed report (one whose diagnosis or fix
// depends on a type that lowering computes) may be made only where the
// types are final for the path that is kept.
inline void report_retired_form(Diagnostic diagnostic) {
    diagnostic.edit().severity = Severity::Error;
    diagnostic.edit().deferred = true;
    auto* sink = DiagnosticSink::current();
    if (!sink) throw diagnostic;
    sink->report(std::move(diagnostic));
}

// Installs `sink` for this thread for the guard's lifetime.
class DiagnosticSinkScope {
public:
    explicit DiagnosticSinkScope(DiagnosticSink& sink) : previous_(DiagnosticSink::install(&sink)) {}
    ~DiagnosticSinkScope() { DiagnosticSink::install(previous_); }
    DiagnosticSinkScope(const DiagnosticSinkScope&) = delete;
    DiagnosticSinkScope& operator=(const DiagnosticSinkScope&) = delete;

private:
    DiagnosticSink* previous_;
};

// Discards every warning reported while the guard is alive, unless commit()
// is called. Speculative work (trying a parse, or lowering an argument to
// rank an overload) holds one, so that warnings from a path that is
// abandoned or lowered again are not reported twice or at all. A pinned
// report (DiagnosticSink::pin) belongs to a declaration that lowering
// resolved and keeps, so it survives every such guard; only a guard for
// a stage that is run again from the start (Discard::All, the source
// loader's attempt) discards it too.
class SpeculativeDiagnostics {
public:
    enum class Discard { Unpinned, All };
    explicit SpeculativeDiagnostics(Discard discard = Discard::Unpinned)
        : sink_(DiagnosticSink::current()), mark_(sink_ ? sink_->size() : 0), discard_(discard) {}
    ~SpeculativeDiagnostics() {
        if (!sink_ || committed_) return;
        if (discard_ == Discard::All) sink_->drop(mark_);
        else sink_->truncate(mark_);
    }
    void commit() { committed_ = true; }
    SpeculativeDiagnostics(const SpeculativeDiagnostics&) = delete;
    SpeculativeDiagnostics& operator=(const SpeculativeDiagnostics&) = delete;

private:
    DiagnosticSink* sink_;
    std::size_t mark_;
    Discard discard_;
    bool committed_ = false;
};

} // namespace neura
