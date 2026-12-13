#include "syntax.hpp"
#include "util/build_progress.hpp"
#include "util/language_limits.hpp"
#include "util/source_map.hpp"
#include "lexer/modifier_words.hpp"
#include "lexer/reserved_words.hpp"
#include "html_template.hpp"
#include "island_positions.hpp"
#include "lexer/island.hpp"
#include "nesting.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <functional>
#include <map>
#include <set>
#include <cstddef>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace neura {
namespace {

// The comparison chains of the file being parsed (E0292), by offset;
// installed by Parser::file. A speculative parse may note a chain again.
thread_local std::map<std::size_t, Span>* chain_sites = nullptr;

// E0292 without a fix: lowering, which knows whether the subject may be read
// twice, did not run.
Diagnostic untyped_comparison_chain(const Span& span) {
    return retired_comparison_chain(span, nullptr,
                                    "the fix comes from lowering, which knows whether the subject may be read "
                                    "twice; it did not run on this file")
        .arg("fix", "typed");
}

class Parser {
public:
    explicit Parser(const std::vector<Token>& tokens, bool template_neura = false,
                    std::vector<std::size_t>* tag_sigils = nullptr)
        : tokens_(tokens), template_neura_(template_neura), tag_sigils_(tag_sigils) {}

    Expr template_expression(std::vector<Diagnostic>* retired = nullptr) {
        try {
            auto value = expression();
            if (!at_end()) expected("the end of the expression");
            keep_retired(retired);
            raise_recorded();
            return value;
        } catch (const nesting::NestingExceeded& error) {
            if (!parsing_.outermost()) throw;
            deep_stack::finish_unwind();
            throw error.diagnostic;
        } catch (const Diagnostic& error) {
            throw stray_hash(error);
        }
    }

    MatchArm template_pattern(std::vector<Diagnostic>* retired) {
        MatchArm arm{};
        auto pattern = std::make_shared<PatternSyntax>(whole_pattern());
        if (match("if")) arm.guard = expression();
        if (!at_end()) expected("'=>' after the pattern");
        flatten_arm(arm, *pattern);
        arm.pattern = std::move(pattern);
        keep_retired(retired);
        raise_recorded();
        return arm;
    }

    bool outermost() const { return parsing_.outermost(); }

    TemplateForHead template_for_head(std::vector<Diagnostic>* retired = nullptr) {
        try {
            return for_head(retired);
        } catch (const Diagnostic& error) {
            throw stray_hash(error);
        }
    }

private:
    TemplateForHead for_head(std::vector<Diagnostic>* retired) {
        const bool constant = match("const");
        if (!constant) expect("let");
        const auto binding = identifier();
        std::optional<TypeSyntax> annotation;
        if (match(":")) annotation = type();
        expect("in");
        auto input = expression();
        expect(";");
        if (!at_contextual("key")) expected("'key'");
        advance();
        expect(":");
        auto key = template_expression(retired);
        keep_retired(retired);
        raise_recorded();
        return {constant, binding, std::move(annotation), std::move(input), std::move(key)};
    }

public:
    ParsedFile file(std::vector<Diagnostic>* diagnostics = nullptr) {
        ParsedFile result;
        result.file = current().span.file;
        std::map<std::size_t, Span> chains;
        const auto outer_chains = std::exchange(chain_sites, &chains);
        struct RestoreChains {
            decltype(chain_sites) previous;
            ~RestoreChains() { chain_sites = previous; }
        } restore_chains{outer_chains};
        while (!at_end()) {
            const auto start = cursor_;
            try {
                result.statements.push_back(statement());
            } catch (const Diagnostic& error) {
                recover(error, start);
            } catch (const nesting::NestingExceeded& error) {
                // The nesting limit ends the parse: what follows is still
                // inside the construct that passed it (E0809).
                if (!parsing_.outermost()) throw;
                deep_stack::finish_unwind();
                errors_.push_back(error.diagnostic);
                break;
            }
        }
        // Every comparison chain is E0292 (docs/diagnostics/E0292.md).
        // Lowering reports it, with the fix it decides; when the parse fails,
        // or for a caller that does not lower, it is reported here without a
        // fix, beside the file's other errors and in source order.
        for (const auto& [offset, site] : chains) result.comparison_chains.push_back(site);
        if (!errors_.empty() || diagnostics) {
            std::multimap<std::size_t, Diagnostic> untyped;
            for (const auto& [offset, site] : chains) untyped.emplace(offset, untyped_comparison_chain(site));
            // The file's errors keep their order; each chain goes before the
            // first of them that lies after it.
            std::vector<Diagnostic> found;
            auto site = untyped.begin();
            for (const auto& error : errors_) {
                for (; site != untyped.end() && site->first < error.span.offset; ++site) found.push_back(site->second);
                found.push_back(error);
            }
            for (; site != untyped.end(); ++site) found.push_back(site->second);
            if (diagnostics) {
                diagnostics->insert(diagnostics->end(), found.begin(), found.end());
            } else {
                auto first = found.front();
                for (std::size_t i = 1; i < found.size(); ++i) first.also(found[i]);
                throw first;
            }
        }
        result.untyped_variadic = std::move(untyped_variadic_);
        return result;
    }

private:
    // Declared first: the nesting count starts before anything is parsed.
    nesting::Parsing parsing_;
    // A parse that is not a whole file (a template's expression) has no
    // caller that collects what it recorded, so it throws them together.
    // The retired forms of the language revision (docs/lang/Status.md): a
    // template hole or control head that holds one still parses, and the
    // template reports it with its own code and fix.
    static bool retired_form(const Diagnostic& error) {
        constexpr std::string_view codes[] = {"E0276", "E0277", "E0278", "E0279", "E0280",
                                              "E0281", "E0282", "E0283", "E0291"};
        return std::ranges::find(codes, error.code()) != std::end(codes);
    }

    void keep_retired(std::vector<Diagnostic>* retired) {
        if (!retired || errors_.empty() || !std::ranges::all_of(errors_, retired_form)) return;
        retired->insert(retired->end(), errors_.begin(), errors_.end());
        errors_.clear();
    }

    void raise_recorded() const {
        if (errors_.empty()) return;
        auto first = errors_.front();
        for (std::size_t i = 1; i < errors_.size(); ++i) first.also(errors_[i]);
        throw first;
    }

    const std::vector<Token>& tokens_;
    bool template_neura_;
    // Set for the parser of an interpolated string's hole, whose tokens end
    // in an end token that is not the end of the file.
    bool fragment_{};
    std::vector<std::size_t>* tag_sigils_;
    std::size_t cursor_{};
    // Syntax errors found so far (Tooling.md, Diagnostics): the parser
    // records an error, skips to the end of the statement or member that
    // failed, and goes on, up to error_limit() errors.
    std::vector<Diagnostic> errors_;
    // comma_in_parentheses(), by the token of each '(' it has answered for:
    // one scan answers for every bracket it passes, so nested groups do not
    // rescan to their closing parenthesis once per level.
    mutable std::map<std::size_t, bool> comma_in_parentheses_{};
    // Set when skipping after an error reached the end of the file. Later
    // errors there only restate that something was left open.
    bool skipped_to_end_ = false;
    // Set when error_limit() errors have been recorded.
    bool stopped_ = false;
    // Set when a declaration's value reached the end of the file and its
    // error is recorded, so that the declaration is kept without its ';'.
    bool unfinished_at_end_ = false;
    // The retired conversion declarations, `let.as T = func ...` with its
    // `or as U = func ...` alternatives (E0223), each with what its class's
    // fix rewrites. A class body is numbered while it is parsed
    // (class_body_), so that a body reports the declarations among its own
    // members and not those of a class nested in one of them.
    // convertible_import's reading of the file, once per file.
    struct ImportScan {
        std::string file;
        std::optional<std::vector<DiagnosticEdit>> edits;
        std::string reason;
    };
    mutable std::optional<ImportScan> import_scan_;
    struct RetiredCastBranch {
        // The text the fix replaces: '.as T' of the first alternative (by
        // ' convert'), 'as U = ' of each other one (by nothing).
        Span rewritten;
        std::string replacement;
        std::string target;
        // Why the alternative has no conformance member; empty when it has.
        std::string unfit;
    };
    struct RetiredCast {
        std::size_t body = 0;
        Span site;
        // Token indexes: the member's first (its tags included), its 'func',
        // and its ';'.
        std::size_t start = static_cast<std::size_t>(-1);
        std::size_t function = static_cast<std::size_t>(-1);
        std::size_t semicolon = static_cast<std::size_t>(-1);
        bool exported = false;
        bool tagged = false;
        bool documented = false;
        std::vector<RetiredCastBranch> branches;
    };
    std::vector<RetiredCast> retired_casts_;
    std::size_t class_body_ = 0;
    std::size_t class_bodies_ = 0;
    // Set while the next declaration is a member of a record's body, where
    // `mut` marks a method.
    bool record_member_ = false;
    unsigned block_depth_ = 0;
    // The modules whose bodies enclose the current position, innermost last,
    // for the advice of a call of a member named `table` (table_expression).
    std::vector<std::string> enclosing_modules_;
    // Narrowing (docs/design/Expressions030.md): the cursor where the
    // condition of the `if` being parsed starts, and whether the next cast
    // operand may be the subject of a narrowing `x is y: T`. The flag is set
    // at the start of the condition and after each `&&` of its top level.
    std::size_t narrowing_root_ = static_cast<std::size_t>(-1);
    bool narrowing_next_ = false;
    std::optional<Span> untyped_variadic_;
    // The function bodies being parsed, innermost last, and whether each is
    // a generator's (docs/design/Lifetime030.md): `yield` is a statement
    // only directly in a generator's body. `keyword` is the `func` or
    // `iterator` that begins it.
    struct BodyKind {
        bool generator;
        Span keyword;
    };
    std::vector<BodyKind> bodies_;
    // A delimiter selected by a proof production, hidden from the ordinary
    // expression parser until that production consumes it.
    std::optional<std::size_t> proof_term_end_;

    const Token& current() const { return tokens_[cursor_]; }
    bool at_end() const { return current().kind == TokenKind::End; }

    bool at(std::string_view text) const {
        return proof_term_end_ != cursor_ &&
               (current().kind == TokenKind::Keyword || current().kind == TokenKind::Symbol) &&
               current().text == text;
    }

    const Token& advance() { return tokens_[cursor_++]; }

    bool match(std::string_view text) {
        if (!at(text)) {
            return false;
        }
        advance();
        return true;
    }

    void expect(std::string_view text) {
        if (!match(text)) {
            if (text == ";" && cursor_ > 0) missing_semicolon();
            expected("'" + std::string(text) + "'", text);
        }
    }

    // The span just after the previous token, where a missing token belongs.
    Span after_previous() const {
        const auto& token = tokens_[cursor_ - 1];
        const auto& previous = token.span;
        Span after{previous.file, previous.line, previous.column, previous.offset + previous.length, 0};
        const bool island = token.kind == TokenKind::HtmlIsland || token.kind == TokenKind::CssIsland ||
                            token.kind == TokenKind::SqlIsland;
        if (island) ++after.column;
        // Columns count code points, and lines end as the lexer ends them.
        const std::string_view text = tokens_[cursor_ - 1].text;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto c = static_cast<unsigned char>(text[i]);
            if (c == '\r' || c == '\n') {
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
                ++after.line;
                after.column = 1;
            } else if ((c & 0xC0) != 0x80) {
                ++after.column;
            }
        }
        if (island && token.span.length == token.text.size() + 2) ++after.column;
        return after;
    }

    std::string found_text(const Token& token) const {
        if (token.kind == TokenKind::HtmlIsland) return "found an HTML body";
        if (token.kind == TokenKind::CssIsland) return "found a CSS body";
        if (token.kind == TokenKind::SqlIsland) return "found an SQL body";
        return token.kind == TokenKind::End ? "found the end of the file" : "found '" + token.text + "'";
    }

    // The index of the unclosed opening delimiter that `close` would end,
    // searching back from the current token, or none.
    std::optional<std::size_t> unclosed(std::string_view close) const {
        const std::string_view open = close == ")" ? "(" : close == "]" ? "[" : close == "}" ? "{" : "";
        if (open.empty()) return std::nullopt;
        std::size_t depth = 0;
        for (auto i = cursor_; i-- > 0;) {
            if (tokens_[i].kind != TokenKind::Symbol) continue;
            if (tokens_[i].text == close) {
                ++depth;
            } else if (tokens_[i].text == open) {
                if (depth == 0) return i;
                --depth;
            }
        }
        return std::nullopt;
    }

    // Reports that `what` was expected at the current token. When that token
    // starts a later line (or is the end of the file), the error points just
    // after the previous token, where the missing text belongs. A missing
    // closing delimiter is labelled at the delimiter it would close.
    [[noreturn]] void expected(const std::string& what, std::string_view token = {}) const {
        const auto& next = current();
        const bool later_line = cursor_ > 0 &&
            (next.kind == TokenKind::End || next.span.line > tokens_[cursor_ - 1].span.line);
        auto error = Diagnostic(later_line ? after_previous() : next.span, "expected " + what).with_code("E0202");
        const auto open = token.empty() ? std::nullopt : unclosed(token);
        if (open) error.with_code("E0203");
        if (later_line) {
            error.label("expected " + what + " here");
            error.label(next.span, found_text(next));
        } else {
            error.label(next.kind == TokenKind::End ? "expected " + what + " before the end of the file"
                                                    : "expected " + what + ", " + found_text(next));
        }
        if (open) error.label(tokens_[*open].span, "unclosed '" + tokens_[*open].text + "' opened here");
        throw error;
    }

    // Records `error` and skips past the statement or member that began at
    // token `start`: to its terminating ';' at the same depth, to a closing
    // delimiter of the enclosing construct (which is left for the caller), or
    // to a keyword that begins the next statement. A speculative parse
    // never reaches here: it catches errors itself.
    void recover(const Diagnostic& thrown, std::size_t start) {
        // Past the limit, the combined error unwinds through every level.
        if (stopped_) throw;
        const auto error = stray_hash(thrown);
        if (!(skipped_to_end_ && error.span.offset >= tokens_.back().span.offset)) errors_.push_back(error);
        if (errors_.size() >= error_limit()) {
            auto first = errors_.front();
            for (std::size_t i = 1; i < errors_.size(); ++i) first.also(errors_[i]);
            stopped_ = true;
            throw first;
        }
        std::size_t depth = 0;
        for (auto i = start; i < cursor_; ++i) {
            if (tokens_[i].kind != TokenKind::Symbol) continue;
            const auto& text = tokens_[i].text;
            if (text == "(" || text == "[" || text == "{") ++depth;
            else if ((text == ")" || text == "]" || text == "}") && depth > 0) --depth;
        }
        // A keyword that begins a statement cannot continue this one, and a
        // ';' outside a for header ends it, even inside an unclosed
        // delimiter: stop there rather than skip the statements that follow.
        if (cursor_ > start && ((current().kind == TokenKind::Keyword && statement_keyword(current().text)) ||
                               at_last_declaration() || at_import_statement())) return;
        if (cursor_ > start && at(";")) {
            bool header = false;
            for (auto i = start; i < cursor_ && !header; ++i)
                header = tokens_[i].kind == TokenKind::Keyword && tokens_[i].text == "for";
            if (!header) {
                advance();
                return;
            }
        }
        if (cursor_ == start && !at_end()) {
            const auto& text = current().text;
            if (current().kind == TokenKind::Symbol && (text == "(" || text == "[" || text == "{")) ++depth;
            advance();
        }
        while (!at_end()) {
            const auto& token = current();
            if (token.kind == TokenKind::Symbol) {
                const auto& text = token.text;
                if (text == "(" || text == "[" || text == "{") {
                    ++depth;
                } else if (text == ")" || text == "]" || text == "}") {
                    if (depth == 0) return;
                    --depth;
                } else if (text == ";" && depth == 0) {
                    advance();
                    return;
                }
            } else if (depth == 0 && cursor_ > start &&
                       ((token.kind == TokenKind::Keyword && statement_keyword(token.text)) || at_last_declaration() ||
                        at_import_statement())) {
                return;
            }
            advance();
        }
        skipped_to_end_ = true;
    }

    // '#' is a token of the language only as the retired tag sigil. When
    // the parse stops at one that does not begin a tag (a name or '[' after
    // it, as tag_list reads it), that is the error (E0272, without a fix),
    // in place of what the parser expected there. A '#' that begins a tag
    // leaves the error that stopped there, such as a missing ';' before it.
    Diagnostic stray_hash(const Diagnostic& error) const {
        if (current().kind != TokenKind::Symbol || current().text != "#") return error;
        if (next_is(1, "[") || (cursor_ + 1 < tokens_.size() && tokens_[cursor_ + 1].kind == TokenKind::Identifier))
            return error;
        return Diagnostic(current().span, "'#' is not a token of the language").with_code("E0272")
            .label("'#' is the retired tag sigil")
            .help("a tag is written '.Name', before a declaration, a parameter, a variant or a field");
    }

    // What record() has collected, so that a speculative parse that is
    // abandoned leaves nothing behind: the errors it recorded belong to a
    // reading that was not kept (as SpeculativeDiagnostics does for the sink).
    struct RecordedMark {
        std::size_t size;
        bool stopped;
    };

    RecordedMark recorded_mark() const { return {errors_.size(), stopped_}; }

    // Removes and returns what was recorded since `mark`.
    std::vector<Diagnostic> take_recorded(const RecordedMark& mark) {
        std::vector<Diagnostic> taken(errors_.begin() + static_cast<std::ptrdiff_t>(mark.size), errors_.end());
        errors_.erase(errors_.begin() + static_cast<std::ptrdiff_t>(mark.size), errors_.end());
        stopped_ = mark.stopped;
        return taken;
    }

    // Records an error that leaves the parse in a known state, so nothing
    // needs to be skipped, up to error_limit() errors.
    void record(const Diagnostic& error) {
        if (stopped_) return;
        errors_.push_back(error);
        if (errors_.size() >= error_limit()) {
            auto first = errors_.front();
            for (std::size_t i = 1; i < errors_.size(); ++i) first.also(errors_[i]);
            stopped_ = true;
            throw first;
        }
    }

    static bool statement_keyword(std::string_view text) {
        return text == "let" || text == "const" || text == "export" || text == "static" || text == "override" ||
               text == "return" ||
               text == "if" || text == "while" || text == "for" || text == "do" || text == "break" ||
               text == "continue" || text == "destroy";
    }

    // Whether a ';' inserted after the previous token plainly ends what it
    // ends: the next token is on a later line, closes a block, or is the
    // end of the file. Between two things on one line, as in `var n = 0;`,
    // a missing ';' is one guess among others, so the insertion is offered
    // but `neura check --fix` does not apply it.
    Applicability semicolon_applicability(const Span& after) const {
        const auto& next = current();
        const bool ended = next.kind == TokenKind::End || (next.kind == TokenKind::Symbol && next.text == "}") ||
                           next.span.line > after.line;
        return ended ? Applicability::MachineApplicable : Applicability::MaybeIncorrect;
    }

    // A missing ';' is reported where it belongs, immediately after the
    // previous token, with an insertion that `neura check --fix` applies
    // where the statement plainly ended there.
    [[noreturn]] void missing_semicolon(std::string_view note = {}) const {
        const auto after = after_previous();
        const auto& next = current();
        auto error = Diagnostic(after, "expected ';'").with_code("E0201").label("expected ';' here");
        if (next.span.offset != after.offset)
            error.label(next.span, next.kind == TokenKind::End ? "found the end of the file" : "found '" + next.text + "'");
        error.suggest("add the missing ';'", after, ";", semicolon_applicability(after));
        if (!note.empty()) error.note(std::string(note));
        throw error;
    }

    const Token& identifier(bool allow_module = false) {
        if (current().kind != TokenKind::Identifier && !((allow_module || template_neura_) && at("module"))) {
            if (current().kind == TokenKind::Keyword) {
                throw Diagnostic(current().span, "expected an identifier").with_code("E0202")
                    .label("'" + current().text + "' is a keyword");
            }
            expected("an identifier");
        }
        return advance();
    }

    // The name a declaration introduces. `nameof` is an operator from
    // 0.3.0, recognized without name lookup, so nothing is named so.
    const Token& declared_name() {
        if (at_contextual("yield") && in_generator_body())
            throw Diagnostic(current().span, "'yield' is a reserved name in a generator body").with_code("E0311")
                .label("'yield' gives the generator's next value here")
                .help("choose another name");
        if (at_contextual("nameof"))
            throw Diagnostic(current().span, "'nameof' is a reserved name").with_code("E0311")
                .label("'nameof' is an operator, so no declaration takes its name")
                .help("choose another name");
        return identifier();
    }

    Span span_from(std::size_t start) const {
        Span span = tokens_[start].span;
        const Span& end = tokens_[cursor_ - 1].span;
        span.length = end.offset + end.length - span.offset;
        return span;
    }

    std::string qualified_name(bool wildcard = false) {
        std::string name = identifier().text;
        while (match(".")) {
            name += '.';
            if (wildcard && match("*")) {
                name += '*';
                break;
            }
            name += identifier().text;
        }
        return name;
    }

    // The retired square brackets of a tuple (E0276): a tuple type, the
    // names of a destructuring or a tuple pattern, from the token `open`
    // to the ']' just read, with `elements` elements. The fix writes
    // parentheses, with a ',' before ')' for one element (`[A]` is
    // `(A,)`); nothing between the brackets changes, so a comment stays.
    // An empty pattern `[]` has no tuple to write, so no fix.
    void retired_brackets(std::size_t open, std::size_t elements, std::string_view what, std::string_view form) {
        const auto& close = tokens_[cursor_ - 1].span;
        const bool trailing = tokens_[cursor_ - 2].kind == TokenKind::Symbol && tokens_[cursor_ - 2].text == ",";
        auto error = Diagnostic(span_from(open), std::string(what) + " in square brackets is retired; write " +
                                                     std::string(form)).with_code("E0276")
            .label("a tuple is written in parentheses");
        if (elements == 0) {
            error.help("a tuple has at least one element");
        } else {
            error.suggest("write parentheses", {{tokens_[open].span, "("},
                                                {close, elements == 1 && !trailing ? ",)" : ")"}},
                          Applicability::MachineApplicable);
        }
        record(error);
    }

    // The retired `T[list]` (Collections.md, Lists), with `element` the
    // token that begins the element type and `suffixes` the `[` and `]` of
    // each `[list]`. A `>` written before `=` with nothing between would
    // join them into `>=`, so the fix writes a space there, and a space
    // before a `[list]` goes with it.
    void retired_list_suffix(std::size_t element, const std::vector<std::pair<std::size_t, std::size_t>>& suffixes) {
        const auto& first = tokens_[suffixes.front().first].span;
        const auto& last = tokens_[suffixes.back().second].span;
        auto span = first;
        span.length = last.offset + last.length - first.offset;
        auto error = Diagnostic(span, "the list suffix '[list]' is retired; write 'List<T>'").with_code("E0297")
            .label("a list type is written 'List<T>'");
        auto opening = tokens_[element].span;
        opening.length = 0;
        std::string prefix;
        for (std::size_t i = 0; i < suffixes.size(); ++i) prefix += "List<";
        std::vector<DiagnosticEdit> edits{{opening, prefix}};
        for (const auto& [open, close] : suffixes) {
            auto suffix = tokens_[open].span;
            // The fix also removes the whitespace between the token before
            // `[` and the `[`: `class [list]` becomes `List<class>`, and
            // `int` with `[list]` on the next line `List<int>`. A gap that
            // holds a comment is kept. Without the source text, a gap of
            // one or two bytes on one line is taken, since no comment is
            // that short.
            const auto& before = tokens_[open - 1].span;
            const auto gap = suffix.offset - (before.offset + before.length);
            bool blank = false;
            if (gap > 0) {
                const auto between = source_span(suffix.file, before.offset + before.length, gap);
                const auto text = between ? source_text(*between) : std::nullopt;
                blank = text ? text->find_first_not_of(" \t\r\n") == std::string::npos
                             : gap <= 2 && before.line == suffix.line;
            }
            if (blank) {
                suffix.offset -= gap;
                suffix.line = before.line;
                suffix.column = before.column + before.length;
            }
            suffix.length = tokens_[close].span.offset + tokens_[close].span.length - suffix.offset;
            std::string text = ">";
            if (close == suffixes.back().second && close + 1 < tokens_.size()) {
                const auto& next = tokens_[close + 1];
                const bool adjacent = next.span.offset == suffix.offset + suffix.length;
                if (adjacent && !next.text.empty() && next.text.front() == '=')
                    text = "> ";
            }
            edits.push_back({suffix, text});
        }
        error.suggest("write 'List<T>'", std::move(edits), Applicability::MachineApplicable);
        record(error);
    }

    // `()` at the token `open`: neither a type nor a value (Types.md,
    // Tuples), with the parser's current token its ')'.
    Diagnostic empty_parentheses(std::size_t open, std::string_view what) const {
        auto span = tokens_[open].span;
        span.length = current().span.offset + current().span.length - span.offset;
        return Diagnostic(span, std::string("'()' is not ") + std::string(what)).with_code("E0204")
            .label("a tuple has at least one element")
            .help("write a one-element tuple with a comma, as in '(x,)'");
    }

    // After `(`, its first element and the `,` after it (Types.md,
    // Tuples): the rest of a tuple literal, `(a, b)` or `(a,)`, to its `)`.
    Expr tuple_expression(std::size_t start, Expr first) {
        std::vector<Expr> elements;
        elements.push_back(std::move(first));
        while (!at(")")) {
            elements.push_back(expression());
            if (!match(",")) break;
        }
        expect(")");
        auto result = make_expression(Expr::Kind::Collection, span_from(start));
        result.operands = std::move(elements);
        result.parenthesized_tuple = true;
        return result;
    }

    // `operand` is set for the type of `as`, `is` and `!is`, where a '?'
    // after the type may also begin the retired conditional operator
    // (E0278) or a coalescing `??`: there a '?' or '??' is the type's
    // optional suffix only when the token after it cannot begin an
    // expression, or is `[]`. Everywhere else a type is followed by no
    // expression, so the suffix is always read (`-> C? { ... }`).
    TypeSyntax type(bool operand = false) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        const bool reference = match("&");
        TypeSyntax result{};
        if (at("[")) {
            // The retired `[A, B]` (E0276), read as `(A, B)`.
            const auto open = cursor_;
            advance();
            result.name = "[tuple]";
            do {
                result.arguments.push_back(type());
            } while (match(",") && !at("]"));
            expect("]");
            retired_brackets(open, result.arguments.size(), "a tuple type", "'(A, B)'");
        } else if (match("(")) {
            // `(T)` groups a type; `(A, B)` and `(A,)` are tuple types
            // (Types.md, Tuples).
            if (at(")")) throw empty_parentheses(start + (reference ? 1 : 0), "a type");
            auto first = type();
            if (match(",")) {
                result.name = "[tuple]";
                result.arguments.push_back(std::move(first));
                while (!at(")")) {
                    result.arguments.push_back(type());
                    if (!match(",")) break;
                }
            } else {
                result = std::move(first);
            }
            expect(")");
        } else if (match("func")) {
            result.name = "[function]";
            expect("(");
            if (!at(")")) {
                do {
                    result.arguments.push_back(type());
                } while (match(","));
            }
            expect(")");
            expect("->");
            result.arguments.push_back(type());
        } else if (at_anonymous_record_type()) {
            result = anonymous_record_type();
        } else if (at_anonymous_class()) {
            result = anonymous_class();
        } else if (match("class")) {
            result.name = "class";
        } else if (match("module")) {
            result.name = "module";
            expect("<");
            const auto base = cursor_;
            TypeSyntax contract{};
            contract.name = qualified_name();
            contract.span = span_from(base);
            result.arguments.push_back(std::move(contract));
            expect(">");
        } else {
            result.name = qualified_name();
            if (!at_shift() && match("<")) {
                result.arguments = type_arguments();
            }
            // `List<T>` names the built-in growable list (Collections.md),
            // as `string` names the built-in string: it is the element type
            // with a list suffix. A qualified `List` is an ordinary name,
            // and `List` with another number of arguments or with a
            // reference argument stays a name, which lowering refuses.
            if (result.name == "List" && result.arguments.size() == 1 && !result.arguments.front().reference) {
                auto element = std::move(result.arguments.front());
                result = std::move(element);
                result.suffixes.push_back(TypeSuffix::List);
                result.suffix_spans.push_back(through_previous(tokens_[start + (reference ? 1 : 0)].span));
            }
        }
        // The retired list suffix `T[list]` (E0297) is still read as
        // `List<T>`, so the rest of the file is checked. One error covers
        // every `[list]` of the type: the fix writes `List<` once for each
        // before the element and `>` for each suffix, so `T[list][]` becomes
        // `List<T>[]`, `T[][list]` becomes `List<T[]>` and `T[list]?[list]`
        // becomes `List<List<T>?>`.
        const auto element = start + (reference ? 1 : 0);
        std::vector<std::pair<std::size_t, std::size_t>> retired_lists;
        while (true) {
            if (at("[")) {
                const auto open = current().span;
                const auto open_token = cursor_;
                advance();
                const bool list = current().kind == TokenKind::Identifier && current().text == "list";
                if (list) {
                    advance();
                } else if (!at("]")) {
                    result.lengths.resize(result.suffixes.size() + 1);
                    result.lengths.back() = std::make_shared<Expr>(expression());
                    nesting::wrap(open);
                }
                expect("]");
                result.suffixes.push_back(list ? TypeSuffix::List : TypeSuffix::Array);
                result.suffix_spans.push_back(through_previous(open));
                if (list) retired_lists.emplace_back(open_token, cursor_ - 1);
            } else if ((at("?") || at("??")) && optional_suffix(operand)) {
                // Each layer is a node of the type: `T????...` nests as
                // deeply as it is written (E0809).
                const auto& mark = advance();
                const auto layers = mark.text.size();
                for (std::size_t layer = 0; layer < layers; ++layer) {
                    nesting::wrap(mark.span);
                    result.suffixes.push_back(TypeSuffix::Optional);
                    result.suffix_spans.push_back(mark.span);
                }
            } else {
                break;
            }
        }
        if (!retired_lists.empty()) retired_list_suffix(element, retired_lists);
        result.span = span_from(start);
        if (reference && result.reference)
            throw Diagnostic(result.span, "a type can have only one reference prefix").with_code("E0206");
        result.reference |= reference;
        return result;
    }

    // Whether the '?' or '??' at the cursor is the optional suffix of the
    // type before it (see type()). After a cast or a type test it is unless
    // the next token can begin an expression; `[]` and `[list]` are suffixes.
    // A '{' counts as not beginning an expression here, so that a block or
    // an arm that follows a test, `x is C? { ... }`, stays a suffix position
    // whatever a brace may begin in an expression: a later brace literal
    // must not change what this text means.
    bool optional_suffix(bool operand) const {
        if (!operand) return true;
        const auto& next = tokens_[cursor_ + 1];
        if (next.kind != TokenKind::Symbol) return !begins_expression(next);
        if (next.text == "[") return next_is(2, "]") || (next_is_word(2, "list") && next_is(3, "]"));
        if (next.text == "{") return true;
        return !begins_expression(next);
    }

    // The span from the token that `open` begins through the token before
    // the cursor.
    Span through_previous(const Span& open) const {
        auto span = open;
        const auto& last = tokens_[cursor_ - 1].span;
        span.length = last.offset + last.length - open.offset;
        return span;
    }

    // Anonymous classes (Types.md, Anonymous classes). In a type
    // position, `class` begins a class body only when what follows cannot
    // continue the umbrella type `class`:
    //   class ( )            class ( <member> ...
    //   class implements I, J ( ...
    //   class : Base ( <member> ...      class : Base implements I ( ...
    // Bare `class` stays the umbrella type. `class : Base ( )` with an empty
    // body is not recognized, because `c ? x as class : f()` already means
    // a conditional expression.
    // A class member declaration starts at `offset`: the same words that
    // begin a declaration anywhere, including a contextual `last` binding,
    // or the sigil of its tags, which no expression starts with.
    // A '|' there begins a removed class hook clause (E0295), and no
    // expression begins with '|' either.
    bool at_class_member(std::size_t offset) const {
        return at_declaration(offset) || at_tag_sigil(offset) || next_is(offset, "|");
    }

    bool next_keyword(std::size_t offset, std::string_view text) const {
        if (cursor_ + offset >= tokens_.size()) return false;
        const auto& token = tokens_[cursor_ + offset];
        return token.kind == TokenKind::Keyword && token.text == text;
    }

    bool at_anonymous_class() const {
        if (!at("class")) return false;
        if (next_is(1, "(")) return next_is(2, ")") || at_class_member(2);
        if (next_keyword(1, "implements")) return true;
        if (!next_is(1, ":")) return false;
        // A qualified base name, then a body with a member or an
        // implements clause.
        std::size_t offset = 2;
        while (true) {
            if (cursor_ + offset >= tokens_.size() || tokens_[cursor_ + offset].kind != TokenKind::Identifier)
                return false;
            ++offset;
            if (!next_is(offset, ".")) break;
            ++offset;
        }
        return next_keyword(offset, "implements") || (next_is(offset, "(") && at_class_member(offset + 1));
    }

    // `class [: Base] [implements I, ...] ( members )` in a type position.
    // The members use the grammar of a class declaration's body.
    TypeSyntax anonymous_class() {
        const auto start = cursor_;
        expect("class");
        auto body = std::make_shared<Declaration>();
        body->kind = Declaration::Kind::Class;
        if (match(":")) body->base = type();
        if (match("implements")) {
            do {
                body->interfaces.push_back(type());
            } while (match(","));
        }
        expect("(");
        // A method of the body is a named function wherever the type is
        // written, as it is in a class declaration at file level.
        // An error in a member ends the type: the statement that contains
        // it recovers, and a speculative parse of type arguments sees it.
        const auto depth = std::exchange(block_depth_, 0u);
        struct Restore {
            unsigned& depth;
            unsigned saved;
            ~Restore() { depth = saved; }
        } restore{block_depth_, depth};
        const auto open = cursor_ - 1;
        const ClassBody class_body(*this);
        removed_hook_clauses("an anonymous class");
        std::size_t convert_members = 0;
        while (!at_end() && !at(")")) {
            if (startup_member(*body)) continue;
            const auto member_start = cursor_;
            auto member = tagged_declaration(Declaration::Kind::Class);
            if (!took_retired_cast(member, member_start) && member.name == "convert") ++convert_members;
            body->members.push_back(std::move(member));
        }
        report_retired_casts(*body, open, convert_members, false);
        const auto close = cursor_;
        expect(")");
        retired_anonymous_class(*body, start, close);
        retired_set_shorthands(*body, ShorthandPlace{start, std::nullopt, std::nullopt, std::nullopt});
        expand_constructor_shorthands(*body);
        body->span = span_from(start);
        body->name_span = tokens_[start].span;
        TypeSyntax result{};
        result.name = "[anonymous class]";
        result.anonymous = std::move(body);
        return result;
    }

    // The opening angle bracket has already been consumed.
    std::vector<TypeSyntax> type_arguments() {
        std::vector<TypeSyntax> arguments;
        do {
            if (literal_start()) {
                TypeSyntax argument{};
                argument.value_argument = std::make_shared<Expr>(unary({}));
                argument.span = argument.value_argument->span;
                arguments.push_back(std::move(argument));
            } else if (at("(")) {
                const auto mark = cursor_;
                const auto reported = recorded_mark();
                try {
                    arguments.push_back(type());
                } catch (const Diagnostic&) {
                    cursor_ = mark;
                    take_recorded(reported);
                    TypeSyntax argument{};
                    argument.value_argument = std::make_shared<Expr>(primary({}));
                    argument.span = argument.value_argument->span;
                    arguments.push_back(std::move(argument));
                }
            } else {
                arguments.push_back(type());
            }
        } while (match(","));
        expect(">");
        return arguments;
    }

    std::vector<GenericParameter> generic_parameters(bool module = false) {
        std::vector<GenericParameter> result;
        if (match("<")) {
            do {
                const auto start = cursor_;
                GenericParameter parameter{};
                if (at_contextual("comptime")) parameter.comptime = advance().span;
                parameter.name = declared_name().text;
                if (match(":")) {
                    if (match("[")) {
                        do {
                            parameter.bounds.push_back(type());
                        } while (match(","));
                        expect("]");
                    } else {
                        parameter.bounds.push_back(type());
                    }
                }
                parameter.span = span_from(start);
                result.push_back(std::move(parameter));
            } while (match(",") && !(module && at(">")));
            expect(">");
        }
        return result;
    }

    // A parameter list is a sequence of groups: one or more names, then ':'
    // and one type that every name of the group takes. The type is parsed
    // once and copied into each parameter, so copies share an anonymous
    // class declaration (docs/lang/CoreLanguage.md, Grouped parameters).
    // With `untyped_list`, a list of names without any type, as a lambda
    // may write it, gives parameters of type "[untyped]". A factory's
    // parameters may be named `module` (Html030.md).
    std::vector<Parameter> parameters(bool* untyped_list = nullptr, bool factory = false) {
        std::vector<Parameter> result;
        if (!match("(")) return result;
        if (!at(")")) {
            // Names read since the last type, still waiting for one.
            std::vector<Parameter> group;
            const auto untyped = [&](const Parameter& name) {
                return Diagnostic(name.span, "parameter '" + name.name + "' has no type").with_code("E0214")
                    .label("a parameter takes the type that follows its group of names")
                    .help("write ': <type>' after the last name of the group, as in 'func(a, b: int)'");
            };
            while (true) {
                auto parameter_tags = tag_list();
                std::optional<Span> comptime;
                if (at_contextual("comptime") && !next_is(1, ":")) comptime = advance().span;
                const auto& name = factory ? identifier(true) : declared_name();
                group.push_back({name.span, name.text, {}, false, std::move(parameter_tags)});
                group.back().comptime = comptime;
                if (match(",")) {
                    if (at(")")) throw untyped(group.front());
                    continue;
                }
                if (at(")") && untyped_list && result.empty()) {
                    for (auto& member : group) {
                        member.type = TypeSyntax{member.span, "[untyped]", {}, {}};
                        result.push_back(std::move(member));
                    }
                    *untyped_list = true;
                    break;
                }
                if (at(")")) throw untyped(group.front());
                expect(":");
                const bool variadic = match("...");
                const auto type_start = cursor_;
                TypeSyntax parameter_type;
                if (variadic && (at(")") || at(","))) {
                    parameter_type = {tokens_[cursor_ - 1].span, "[variadic argument]", {}, {}};
                    if (!untyped_variadic_) untyped_variadic_ = parameter_type.span;
                } else {
                    parameter_type = type();
                }
                if (variadic && group.size() > 1)
                    throw Diagnostic(group.front().span, "a variadic parameter is a group of one name")
                        .with_code("E0207")
                        .label("'" + group.front().name + "' would take the variadic type")
                        .help("give '" + group.front().name + "' its own type, as in 'func(" +
                              group.front().name + ": <type>, " + group.back().name + ": ...<type>)'");
                if (variadic && at(",") && !(factory && next_is(1, ")")))
                    throw Diagnostic(current().span, "a variadic parameter must be last").with_code("E0207");
                // `= value` after the type is a default, checked in lowering.
                std::shared_ptr<Expr> default_value;
                std::optional<Span> default_span;
                if (at("=")) {
                    const auto equals = cursor_;
                    advance();
                    default_value = std::make_shared<Expr>(expression());
                    default_span = span_from(equals);
                    if (group.size() > 1) {
                        std::string written;
                        for (auto i = type_start; i < equals; ++i)
                            written += tokens_[i].text + (tokens_[i].text == "," ? " " : "");
                        throw Diagnostic(*default_span, "a group of several names takes no default")
                            .with_code("E0226")
                            .label("this default would belong to " + std::to_string(group.size()) + " parameters")
                            .help("split the group so that the default belongs to one parameter, as in '" +
                                  group[group.size() - 2].name + ": " + written + ", " + group.back().name + ": " +
                                  written + " = ...'");
                    }
                    if (variadic)
                        throw Diagnostic(*default_span, "a variadic parameter takes no default").with_code("E0226")
                            .label("an omitted variadic argument is an empty array");
                }
                for (auto& member : group) {
                    member.type = parameter_type;
                    member.variadic = variadic;
                    member.default_value = default_value;
                    member.default_span = default_span;
                    result.push_back(std::move(member));
                }
                group.clear();
                if (!match(",") || (factory && at(")"))) break;
            }
        }
        expect(")");
        return result;
    }

    // A constructor written `init = func(x, y: int) => set;` is the
    // constructor that stores each parameter in the field of its name. The
    // expansion happens here, so every later stage sees the written-out
    // form. `set` is contextual: only the whole expression body of an
    // instance `init` is the shorthand.
    static void expand_constructor_shorthand(Declaration& constructor, const Declaration& owner) {
        if (owner.kind != Declaration::Kind::Class || constructor.kind != Declaration::Kind::Function ||
            constructor.name != "init" || constructor.static_member ||
            !constructor.expression_body || constructor.body.size() != 1)
            return;
        const auto& only = constructor.body.front();
        if (only.kind != Statement::Kind::Expression || only.expressions.size() != 1 ||
            only.expressions.front().kind != Expr::Kind::Name || only.expressions.front().text != "set")
            return;
        const auto keyword = only.expressions.front().span;
        constructor.set_shorthand = keyword;
        std::vector<Statement> body;
        if (owner.base) {
            Statement call{};
            call.kind = Statement::Kind::Expression;
            call.span = keyword;
            auto super_name = make_expression(Expr::Kind::Name, keyword, "super");
            auto member = make_expression(Expr::Kind::Member, keyword, "init");
            member.operands.push_back(std::move(super_name));
            auto invocation = make_expression(Expr::Kind::Call, keyword);
            invocation.open = keyword;
            invocation.operands.push_back(std::move(member));
            call.expressions.push_back(std::move(invocation));
            body.push_back(std::move(call));
        }
        for (const auto& parameter : constructor.parameters) {
            Statement store{};
            store.kind = Statement::Kind::Assignment;
            store.assignment_operator = "=";
            store.span = parameter.span;
            auto member = make_expression(Expr::Kind::Member, parameter.span, parameter.name);
            member.operands.push_back(make_expression(Expr::Kind::Name, parameter.span, "$instance"));
            store.expressions.push_back(std::move(member));
            store.expressions.push_back(make_expression(Expr::Kind::Name, parameter.span, parameter.name));
            body.push_back(std::move(store));
        }
        constructor.body = std::move(body);
    }

    static void expand_constructor_shorthands(Declaration& owner) {
        for (auto& member : owner.members) {
            expand_constructor_shorthand(member, owner);
            for (auto& branch : member.overloads) expand_constructor_shorthand(branch, owner);
        }
    }

    // Return true when an expression body still needs its terminating semicolon.
    bool function_body(Declaration& result, std::string_view branch_keyword = {}, bool lambda = false) {
        const BodyScope scope(*this, false);
        result.parameters = parameters(lambda ? &result.untyped_parameters : nullptr);
        result.result_written = at("->");
        result.type = match("->") ? type() : TypeSyntax{current().span, "void", {}, {}};
        result.has_body = at("{") || at("=>");
        if (!result.has_body) return false;
        if (!match("=>")) {
            result.body = block();
            return false;
        }
        result.expression_body = true;
        Statement statement{};
        statement.kind = result.type->name == "void" && result.type->suffixes.empty()
            ? Statement::Kind::Expression : Statement::Kind::Return;
        statement.expressions.push_back(marked_expression(1, true, branch_keyword));
        statement.span = statement.expressions.front().span;
        result.body.push_back(std::move(statement));
        return true;
    }

    // The module generated for a C header: its file name without the
    // extension, in PascalCase, so "include/math-ops.h" is MathOps.
    static std::string c_module_name(std::string_view header) {
        const auto slash = header.find_last_of("/\\");
        auto stem = slash == std::string_view::npos ? header : header.substr(slash + 1);
        if (const auto dot = stem.find('.'); dot != std::string_view::npos) stem = stem.substr(0, dot);
        std::string name;
        bool upper = true;
        for (const char c : stem) {
            const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            const bool digit = c >= '0' && c <= '9';
            if (!letter && !digit) {
                upper = true;
                continue;
            }
            if (name.empty() && digit) name += 'H';
            name += upper && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
            upper = false;
        }
        return name.empty() ? std::string("Header") : name;
    }

    bool named_function(Declaration& result, std::string_view branch_keyword) {
        progress::report(progress::Stage::Parse, "Function", result.name, &tokens_[cursor_ - 1].span);
        result.kind = Declaration::Kind::Function;
        result.generics = generic_parameters();
        const bool expression_body = function_body(result, branch_keyword);
        const bool host = !result.has_body && current().kind == TokenKind::Identifier && current().text == "host";
        const bool kernel = !result.has_body && current().kind == TokenKind::Identifier &&
                            current().text == "kernel" && tokens_[cursor_ + 1].kind == TokenKind::Symbol &&
                            tokens_[cursor_ + 1].text == "(";
        if (!result.has_body && current().kind == TokenKind::Identifier && current().text == "scheduler" &&
            tokens_[cursor_ + 1].kind == TokenKind::Symbol && tokens_[cursor_ + 1].text == "(") {
            advance();
            expect("(");
            const auto& operation = current();
            if (operation.kind != TokenKind::String)
                throw Diagnostic(operation.span, "expected a scheduler operation name").with_code("E0213");
            advance();
            expect(")");
            result.scheduler_binding = operation.text.substr(1, operation.text.size() - 2);
            return expression_body;
        }
        const bool callback = result.has_body && !expression_body && current().kind == TokenKind::Identifier &&
                              current().text == "callback";
        if (host || callback || kernel) {
            advance();
            expect("(");
            const auto& service = current();
            if (service.kind != TokenKind::String) {
                if (kernel) throw Diagnostic(service.span, "expected a kernel name").with_code("E0783");
                throw Diagnostic(service.span, "expected a host service name").with_code("E0213");
            }
            advance();
            expect(",");
            const auto& version = current();
            const auto digits = numeric_literal_text(version);
            std::uint32_t number = 0;
            const auto end = digits.data() + digits.size();
            const auto [next, error] = std::from_chars(digits.data(), end, number);
            if (version.kind != TokenKind::Integer || is_character_literal(version) || is_byte_literal(version) ||
                (version.numeric_suffix && version.numeric_suffix->type != "uint32") ||
                error != std::errc{} || next != end || number == 0) {
                if (kernel)
                    throw Diagnostic(version.span, "kernel ABI version must be a positive uint32").with_code("E0783");
                throw Diagnostic(version.span, "host service version must be a positive uint32").with_code("E0213");
            }
            advance();
            expect(")");
            auto& binding = kernel ? result.kernel_binding : host ? result.host_binding : result.host_callback;
            binding.emplace(service.text.substr(1, service.text.size() - 2), number);
        }
        return expression_body;
    }

    bool at_branch(std::string_view branch_keyword) const {
        return !branch_keyword.empty() && at("or") &&
            tokens_[cursor_ + 1].kind == TokenKind::Keyword && tokens_[cursor_ + 1].text == branch_keyword;
    }

    bool comptime_binding(std::size_t offset = 0) const {
        return contextual_at(offset, "comptime") && kind_at(offset + 1, TokenKind::Identifier) &&
               (next_is(offset + 2, "=") || next_is(offset + 2, ":"));
    }

    bool at_declaration(std::size_t offset = 0) const {
        if (comptime_binding(offset)) return true;
        return next_keyword(offset, "export") || next_keyword(offset, "static") || next_keyword(offset, "let") ||
               next_keyword(offset, "const") || at_last_declaration(offset) || at_modified_declaration(offset) ||
               at_import_statement(offset);
    }

    // An import statement begins with `import`; `import:` is the expression
    // form (Modules.md, Imports).
    bool at_import_statement(std::size_t offset = 0) const {
        return next_keyword(offset, "import") && !next_is(offset + 1, ":");
    }

    // A declaration's prefix modifier (lexer/modifier_words.hpp): `export`,
    // `static` and `override` are keywords; `sealed`, `synchronized`,
    // `extension` and `mut` are reserved words, and `proof` is a word only
    // before a declaration's introducer.
    static bool modifier_token(const Token& token) {
        if (token.kind == TokenKind::Keyword)
            return token.text == "export" || token.text == "static" || token.text == "override";
        return token.kind == TokenKind::Identifier && neura::modifier_word(token.text);
    }

    bool modifier_word(std::size_t offset) const {
        return cursor_ + offset < tokens_.size() && modifier_token(tokens_[cursor_ + offset]);
    }

    // Modifiers, at least one, then `let`, `const` or a `last` declaration.
    // No expression statement begins so: every modifier word but `proof` is
    // a keyword or a reserved word, and `proof` before `let` is not an
    // expression either.
    bool at_modified_declaration(std::size_t offset = 0) const {
        auto i = offset;
        while (modifier_word(i)) ++i;
        return i > offset && (next_keyword(i, "let") || next_keyword(i, "const") || comptime_binding(i) || at_last_declaration(i));
    }

    // A pair of modifiers that do not combine (CoreLanguage.md, Modifiers).
    static bool modifiers_conflict(std::string_view a, std::string_view b) {
        const auto pair = [&](std::string_view x, std::string_view y) {
            return (a == x && b == y) || (a == y && b == x);
        };
        if ((a == "proof" && b != "export") || (b == "proof" && a != "export")) return true;
        return pair("static", "override") || pair("static", "extension") || pair("static", "synchronized") ||
               pair("override", "extension") || pair("override", "sealed");
    }

    // A modifier written before a declaration's introducer.
    struct WrittenModifier {
        std::string word;
        Span span;
    };

    // From the start of `first` to the end of `last`.
    static Span span_between(const Span& first, const Span& last) {
        return Span{first.file, first.line, first.column, first.offset, last.offset + last.length - first.offset};
    }

    // A retired dot form, `head.word` (E0273): the fix deletes the tokens
    // `deleted` (each '.' and word, so that a comment between them stays)
    // and writes `inserted` and a space at `at`.
    static Diagnostic retired_dot_form(const Span& head, const std::vector<Span>& deleted, const std::string& form,
                                       const std::string& written, const std::string& inserted, const Span& at,
                                       const std::string& note) {
        const Span insert{at.file, at.line, at.column, at.offset, 0};
        const auto& last = deleted.back();
        const Span whole{head.file, head.line, head.column, head.offset, last.offset + last.length - head.offset};
        std::vector<DiagnosticEdit> edits;
        for (const auto& span : deleted) edits.push_back({span, ""});
        edits.push_back({insert, inserted + " "});
        return Diagnostic(whole, "the dot modifier '" + form + "' is retired; write '" + written + "'")
            .with_code("E0273")
            .label("retired modifier form")
            .note(note)
            .suggest("write '" + inserted + "' before '" + written.substr(written.rfind(' ') + 1) + "'",
                     std::move(edits), Applicability::MachineApplicable);
    }

    // The keyword-dot modifier `let.override` (and its siblings), retired
    // for the word before the introducer (E0273). The fix deletes '.word'
    // and writes the word at its canonical place among the modifiers
    // already written, without reordering them.
    static Diagnostic retired_dot_modifier(const std::vector<WrittenModifier>& modifiers, const Token& introducer,
                                           const Span& dot, const Token& word) {
        auto at = introducer.span;
        for (const auto& modifier : modifiers)
            if (modifier_rank(modifier.word) > modifier_rank(word.text)) {
                at = modifier.span;
                break;
            }
        return retired_dot_form(introducer.span, {dot, word.span}, introducer.text + "." + word.text,
                                word.text + " " + introducer.text, word.text, at,
                                "a modifier is a word before 'let', 'const' or 'last', in any order");
    }

    // The word at `word` with the blanks after it, up to the next token:
    // what a fix that deletes the word removes, so that a comment after the
    // word stays.
    Span word_and_blanks(const Span& word) const {
        auto end = current().span.offset;
        if (const auto file = SourceMap::global().find(word.file)) {
            const auto& text = file->text();
            end = std::min(end, std::min(text.find_first_not_of(" \t\r\n", word.offset + word.length), text.size()));
        }
        return Span{word.file, word.line, word.column, word.offset, std::max(end, word.offset + word.length) - word.offset};
    }

    // A tag that is now a modifier word, `.Sealed` or `.Synchronized`
    // (E0294). The fix removes the tag, or its item of a tag group, and
    // writes the word at its canonical place among the declaration's
    // modifiers, which start at token `first`.
    // What removing a retired tag deletes: the tag, or its item of a tag
    // group, or the group when the tag is its only item, with the blanks
    // after it up to the next character, so that a tag alone on its line
    // leaves no blank line. `comment` is set when a comment follows the tag
    // or group, and `last` when that comment comes right before the
    // declaration (no more tags follow it): removing the tag would then put
    // the comment between a documentation comment and the declaration,
    // which ends the documentation (CoreLanguage.md, Comments).
    struct TagRemoval {
        Span span;
        bool comment{};
        bool last{};
    };

    TagRemoval tag_removal(const TagSyntax& tag, const Token& sigil, const std::optional<Span>& group,
                           const std::optional<Span>& removed_item, std::size_t first) const {
        TagRemoval result{removed_item.value_or(group.value_or(Span{sigil.span.file, sigil.span.line,
                                                                    sigil.span.column, sigil.span.offset,
                                                                    tag.span.offset + tag.span.length -
                                                                        sigil.span.offset}))};
        if (removed_item) return result;
        if (const auto file = SourceMap::global().find(result.span.file)) {
            const auto& text = file->text();
            const auto end = std::min(text.find_first_not_of(" \t\r\n", result.span.offset + result.span.length),
                                      text.size());
            if (text.compare(end, 2, "//") != 0 && text.compare(end, 2, "/*") != 0) {
                // Up to the next line's indentation, or the next word on the
                // same line.
                result.span.length = end - result.span.offset;
            } else {
                result.comment = true;
                result.last = first == 0 || tokens_[first - 1].span.offset < end;
            }
        }
        return result;
    }

    // For a removed tag that begins its line and is followed by `//`
    // comments before the next token: the removal of the tag, the comments
    // and the space up to that token, which takes the tag's place, and the
    // comments written again on their own lines above `documentation`.
    // Nothing when other text shares the tag's line or a block or
    // documentation comment follows it.
    std::optional<std::vector<DiagnosticEdit>> moved_tag_comments(const Span& removed,
                                                                   const DocComment& documentation) const {
        const auto file = SourceMap::global().find(removed.file);
        if (!file) return std::nullopt;
        const auto& text = file->text();
        const auto start = removed.offset;
        const auto line = file->line_of(start);
        const auto line_start = file->line_start(line);
        if (text.find_first_not_of(" \t", line_start) != start) return std::nullopt;
        const auto after = start + removed.length;
        const auto next = std::ranges::find_if(tokens_, [&](const Token& token) { return token.span.offset >= after; });
        if (next == tokens_.end() || documentation.span.offset >= start) return std::nullopt;
        std::string comments;
        const auto doc_line = file->line_of(documentation.span.offset);
        const auto doc_start = file->line_start(doc_line);
        if (text.find_first_not_of(" \t", doc_start) != documentation.span.offset) return std::nullopt;
        const auto indent = text.substr(doc_start, documentation.span.offset - doc_start);
        for (auto at = after; at < next->span.offset;) {
            if (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n') {
                ++at;
                continue;
            }
            if (text.compare(at, 2, "//") != 0 || text.compare(at, 3, "///") == 0) return std::nullopt;
            const auto end = std::min(text.find_first_of("\r\n", at), static_cast<std::size_t>(next->span.offset));
            comments += std::string(text.substr(at, end - at)) + "\n" + std::string(indent);
            at = end;
        }
        if (comments.empty()) return std::nullopt;
        const Span gone{removed.file, removed.line, removed.column, start, next->span.offset - start};
        const Span above{documentation.span.file, documentation.span.line, documentation.span.column,
                         documentation.span.offset, 0};
        return std::vector<DiagnosticEdit>{{above, comments}, {gone, ""}};
    }

    void retired_modifier_tag(const TagSyntax& tag, const Token& sigil, const std::optional<Span>& group,
                              const std::optional<Span>& removed_item, std::size_t first) {
        const auto word = tag.name == "Sealed" ? std::string("sealed") : std::string("synchronized");
        auto at = first;
        while (at < tokens_.size()) {
            const auto& token = tokens_[at];
            if (!modifier_token(token) || modifier_rank(token.text) > modifier_rank(word)) break;
            ++at;
        }
        const auto removal = tag_removal(tag, sigil, group, removed_item, first);
        const auto& place = tokens_[std::min(at, tokens_.size() - 1)].span;
        const Span insert{place.file, place.line, place.column, place.offset, 0};
        std::vector<DiagnosticEdit> edits{{removal.span, ""}, {insert, word + " "}};
        auto applicability = Applicability::MachineApplicable;
        std::optional<std::string> kept;
        if (removal.comment && removal.last) {
            // The word takes the tag's place instead; `neura fmt` orders the
            // modifiers.
            edits = {{removal.span, word}};
        } else if (removal.comment) {
            // A comment and then more tags follow: neither the tag's place
            // (before tags) nor the removal keeps both.
            applicability = Applicability::MaybeIncorrect;
            kept = "a comment follows the tag; check that the declaration keeps its documentation";
        }
        auto error = Diagnostic(tag.name_span, "the tag '." + tag.name + "' is retired; write the word '" + word + "'")
                         .with_code("E0294")
                         .label("retired tag")
                         .note("'sealed' and 'synchronized' are modifiers, written before 'let', 'const' or 'last'");
        if (kept) error.note(*kept);
        record(error.suggest("write '" + word + "' before the declaration", std::move(edits), applicability));
    }

    // The tag `.Final`, retired for the introducer `const` (E0234): a
    // class or a method declared `const` is closed, as `.Final` made it.
    // The fix removes the tag, or its item of a tag group, and writes
    // `const` for the introducer `let`. It is offered only where `.Final`
    // applied, a class or a function member of a class or an interface,
    // and only for the sigil '.' (the fix of '#', E0272, comes first).
    void retired_final_tag(const TagSyntax& tag, const Token& sigil, const std::optional<Span>& group,
                           const std::optional<Span>& removed_item, std::size_t first, const Declaration& declaration,
                           std::optional<Declaration::Kind> owner, bool shared) {
        const bool method = declaration.kind == Declaration::Kind::Function &&
                            (owner == Declaration::Kind::Class || owner == Declaration::Kind::Interface);
        auto error = Diagnostic(tag.name_span, "the tag '.Final' is retired; " +
                                                   std::string(declaration.kind == Declaration::Kind::Class
                                                                   ? "declare the class 'const'"
                                                                   : method ? "declare the method 'const'"
                                                                            : "a class or method is declared 'const'"))
                         .with_code("E0234")
                         .label("retired tag")
                         .note("a class or method declared 'const' is closed: no class extends the class and no "
                               "method overrides the method");
        std::optional<std::string> declined;
        if (declaration.kind != Declaration::Kind::Class && !method)
            declined = "'.Final' applied to a class or a method only";
        else if (!tag.arguments.empty())
            declined = "the tag has arguments, which '.Final' never took";
        else if (sigil.text != ".")
            declined = "write '.' for '#' first";
        else if (declaration.last)
            declined = "a class or method is declared with 'let' or 'const', not 'last'";
        else if (shared)
            declined = "another retired tag is written beside it, or '.Final' is written twice; fix the other first";
        if (declined) {
            error.note("no fix: " + *declined);
            record(error);
            return;
        }
        const auto removal = tag_removal(tag, sigil, group, removed_item, first);
        std::vector<DiagnosticEdit> edits{{removal.span, ""}};
        auto applicability = Applicability::MachineApplicable;
        if (removal.comment && declaration.documentation) {
            // The comment after the tag, left where it is, would stand
            // between the documentation and the declaration and part them:
            // it goes above the documentation instead.
            if (auto moved = moved_tag_comments(removal.span, *declaration.documentation)) {
                edits = std::move(*moved);
            } else {
                applicability = Applicability::MaybeIncorrect;
                error.note("a comment follows the tag; check that the declaration keeps its documentation");
            }
        } else if (removal.comment) {
            // Without documentation the comment stays where it is, at the
            // start of the tag's place when it follows on the tag's line.
            if (const auto file = SourceMap::global().find(removal.span.file)) {
                const auto& text = file->text();
                auto end = removal.span.offset + removal.span.length;
                while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
                if (text.compare(end, 2, "//") == 0 || text.compare(end, 2, "/*") == 0)
                    edits.front().span.length = end - removal.span.offset;
            }
        }
        if (!declaration.constant) edits.push_back({declaration.introducer, "const"});
        record(error.suggest(declaration.constant ? "remove the tag: the declaration is 'const' already"
                                                  : "remove the tag and write 'const' for 'let'",
                             std::move(edits), applicability));
    }


    // `last` is contextual: it starts a declaration only when an identifier
    // follows, which no expression statement can begin with, so `last = v;`,
    // `last(x);`, `last.next`, and `last[i] = v;` keep their meaning.
    bool at_last_declaration(std::size_t offset = 0) const {
        if (cursor_ + offset + 1 >= tokens_.size()) return false;
        const auto& word = tokens_[cursor_ + offset];
        return word.kind == TokenKind::Identifier && word.text == "last" &&
               tokens_[cursor_ + offset + 1].kind == TokenKind::Identifier;
    }

    // A declaration of several names (CoreLanguage.md, Multiple
    // declarations): `let`, `const` or `last`, a name, then ',' or ':' and a
    // type that a ',' follows. The type is skipped by its brackets, without
    // being parsed: no type holds a ',' , '=' or ';' outside a bracket, and
    // angle brackets are single tokens, so the scan ends at the first of
    // them at depth 0. It reads each token of the type once.
    bool at_multiple_declaration() const {
        if (!next_keyword(0, "let") && !next_keyword(0, "const") && !at_last_declaration(0)) return false;
        if (cursor_ + 2 >= tokens_.size() || tokens_[cursor_ + 1].kind != TokenKind::Identifier) return false;
        if (next_is(2, ",")) return true;
        if (!next_is(2, ":")) return false;
        std::size_t depth = 0;
        for (auto i = cursor_ + 3; i < tokens_.size(); ++i) {
            const auto& token = tokens_[i];
            if (token.kind == TokenKind::End) return false;
            if (token.kind != TokenKind::Symbol) continue;
            const auto& text = token.text;
            if (text == "(" || text == "[" || text == "{" || text == "<") {
                ++depth;
            } else if (text == ")" || text == "]" || text == "}" || text == ">") {
                if (depth == 0) return false;
                --depth;
            } else if (depth == 0 && (text == "=" || text == ";")) {
                return false;
            } else if (depth == 0 && text == ",") {
                return true;
            }
        }
        return false;
    }

    // `let a, b = x, y;`, `const a, b: int = f();` and the deferred
    // `last a, b: T;` (CoreLanguage.md, Multiple declarations). The names
    // form groups as parameters do: a type written after a name belongs to
    // the names read since the previous type, and the names after the last
    // type have none. The values follow '=', one per name or a single
    // tuple; lowering checks the count.
    void multiple_declaration(Statement& result) {
        result.kind = Statement::Kind::Destructure;
        result.listed_names = true;
        result.documentation = current().documentation;
        if (match("const")) {
            result.constant_bindings = true;
        } else if (at_last_declaration()) {
            advance();
            result.constant_bindings = result.last_bindings = true;
        } else {
            expect("let");
        }
        std::size_t group = 0;
        do {
            result.bindings.push_back(declared_name());
            result.binding_types.emplace_back();
            if (match(":")) {
                const auto annotation = type();
                for (auto i = group; i < result.bindings.size(); ++i) result.binding_types[i] = annotation;
                group = result.bindings.size();
            }
        } while (match(","));
        if (match("=")) {
            // A value may be marked '&', so that binding it to a name of a
            // '&T' type is reported by lowering (E0428).
            do {
                multiple_declaration_value(result, result.expressions.size());
                result.expressions.push_back(marked_expression());
            } while (match(","));
        } else if (result.last_bindings && !result.binding_types.back()) {
            const auto& name = result.bindings[group];
            throw Diagnostic(name.span, "a deferred 'last' binding needs a type").with_code("E0444")
                .label("'" + name.text + "' has neither a type nor a value")
                .help("write the type after the names it belongs to, as in 'last a, b: int;', or give the names "
                      "their values now");
        }
        expect(";");
    }

    // A multiple declaration declares values, never definitions
    // (CoreLanguage.md, Multiple declarations): a value that its name's
    // single declaration would make a definition is E0204, whatever the
    // declaring word. A type form (class, enum, interface, module,
    // singleton, record, derive, law, stylesheet) is one anywhere, and is no
    // expression, except `record { x: 1 }`, an anonymous record's value; a function literal is one at file level for a name without
    // a written type, as `const f = func ...;` declares a function there. In
    // a block, and with a written function type, a function literal is a
    // value, as for one name; so is a call that returns functions.
    void multiple_declaration_value(const Statement& result, std::size_t index) {
        const bool type_form = at("class") || at("enum") || at("interface") || at("module") ||
                               at("singleton") || (at_contextual("record") && !next_is(1, "{")) ||
                               (next_is_word(0, "derive") && kind_at(1, TokenKind::Identifier)) ||
                               at_law_initializer();
        const bool typed = index < result.binding_types.size() && result.binding_types[index];
        const bool function = block_depth_ == 0 && !typed && at("func");
        if (!type_form && !function) return;
        auto error = Diagnostic(current().span, "a multiple declaration declares values, not definitions")
                         .with_code("E0204")
                         .label(function ? "a function literal here would declare a function"
                                         : "this declares a type");
        if (index < result.bindings.size())
            error.label(result.bindings[index].span, "'" + result.bindings[index].text + "' is given it");
        error.help("declare each definition in its own declaration");
        if (type_form) throw error;
        record(error);
    }

    // A tag begins with '.'. The retired sigil '#' is still recognised
    // here, so that tag_list can report it (E0272) and go on.
    bool at_tag_sigil(std::size_t offset = 0) const {
        return next_is(offset, "#") || next_is(offset, ".");
    }

    // The retired '#' before a tag or a tag group (E0272), with the one-byte
    // fix to '.'. The tags parse as with '.'. The fix is offered only when a
    // tag name or '[' follows (the current token), so that it never turns
    // one malformed tag into another with a different error.
    void retired_tag_sigil(const Token& sigil) {
        auto error = Diagnostic(sigil.span, "the '#' tag sigil is retired; write '.'").with_code("E0272")
                         .label("write '.' here");
        if (at("[") || current().kind == TokenKind::Identifier)
            error.suggest("replace '#' with '.'", sigil.span, ".", Applicability::MachineApplicable);
        record(error);
    }

    // Tag attachment (docs/lang/Tags.md):
    //   tags := ( '.' tag | '.' '[' tag (',' tag)* [','] ']' )+
    //   tag  := Name [ '(' [ arg (',' arg)* [','] ] ')' ]
    //   arg  := [ident ':'] literal
    // where a literal is a string, a number, true or false, a qualified
    // name, or a bracketed list of those. Empty when no sigil is next.
    // Where a tag was written, for a fix that removes it: its sigil and,
    // in a group, the group when the tag is its only item, or else the
    // item with one ', ' beside it.
    struct TagPlace {
        std::size_t sigil{};
        std::optional<Span> group;
        std::optional<Span> item;
    };

    std::vector<TagSyntax> tag_list(std::vector<TagPlace>* places = nullptr) {
        std::vector<TagSyntax> result;
        while (at_tag_sigil()) {
            const auto start = cursor_;
            const auto& sigil = advance();
            if (tag_sigils_) tag_sigils_->push_back(sigil.span.offset);
            if (sigil.text == "#") retired_tag_sigil(sigil);
            if (match("[")) {
                const auto first = result.size();
                do {
                    result.push_back(tag(cursor_));
                } while (match(",") && !at("]"));
                expect("]");
                if (places) {
                    const auto count = result.size() - first;
                    for (auto i = first; i < result.size(); ++i) {
                        TagPlace place{start, std::nullopt, std::nullopt};
                        const auto& item = result[i].span;
                        if (count == 1) {
                            place.group = span_from(start);
                        } else if (i + 1 < result.size()) {
                            const auto& next = result[i + 1].span;
                            place.item = Span{item.file, item.line, item.column, item.offset, next.offset - item.offset};
                        } else {
                            const auto& previous = result[i - 1].span;
                            const auto from = previous.offset + previous.length;
                            place.item = Span{previous.file, previous.line, previous.column + previous.length, from,
                                              item.offset + item.length - from};
                        }
                        places->push_back(place);
                    }
                }
            } else {
                if (sigil.text == "." && current().kind != TokenKind::Identifier)
                    throw Diagnostic(sigil.span, "expected a tag name or '[' after '.'").with_code("E0271");
                result.push_back(tag(start));
                if (places) places->push_back({start, std::nullopt, std::nullopt});
            }
        }
        // Tags of a parameter, an enum variant or a header component: the
        // retired '.Final' has no declaration here to write 'const' on.
        if (!places)
            for (const auto& written : result)
                if (written.name == "Final")
                    record(Diagnostic(written.name_span, "the tag '.Final' is retired; a class or method is "
                                                         "declared 'const'")
                               .with_code("E0234")
                               .label("retired tag")
                               .note("no fix: '.Final' applied to a class or a method only"));
        return result;
    }

    TagSyntax tag(std::size_t start) {
        if (current().kind != TokenKind::Identifier) {
            throw Diagnostic(current().span, "expected a tag name").with_code("E0910")
                .label(current().kind == TokenKind::End ? "expected a tag name before the end of the file"
                                                        : "expected a tag name, " + found_text(current()))
                .help("a tag is '.Name' or '.Name(arguments)', such as '.Deprecated(use_instead: \"next\")'");
        }
        TagSyntax result{};
        const auto& name = advance();
        result.name = name.text;
        result.name_span = name.span;
        if (match("(")) {
            while (!at(")")) {
                result.arguments.push_back(tag_argument(false));
                if (!match(",")) break;
            }
            expect(")");
        }
        result.span = span_from(start);
        return result;
    }

    TagArgumentSyntax tag_argument(bool in_list) {
        const nesting::Level level(current().span);
        TagArgumentSyntax result{};
        if (!in_list && current().kind == TokenKind::Identifier && next_is(1, ":")) {
            result.name = current().text;
            result.name_span = advance().span;
            advance();
        }
        const auto value = cursor_;
        const bool negative = match("-");
        const auto& token = current();
        if (!negative && token.kind == TokenKind::String) {
            result.kind = TagArgumentSyntax::Kind::String;
            result.text = decode_string_literal(advance().text);
        } else if (token.kind == TokenKind::Integer || token.kind == TokenKind::Float) {
            if (token.numeric_suffix)
                throw Diagnostic(token.span, "a tag number takes no type suffix").with_code("E0910")
                    .label("write this tag argument without a suffix");
            result.kind = token.kind == TokenKind::Integer ? TagArgumentSyntax::Kind::Integer
                                                           : TagArgumentSyntax::Kind::Float;
            // A character literal is a `char`, its text the code point
            // (decoded as a scalar value); a byte literal is its byte.
            result.character = is_character_literal(token);
            result.text = result.character        ? std::to_string(decode_scalar_literal(token.text))
                          : is_byte_literal(token) ? std::to_string(decode_character_literal(token.text))
                                                   : numeric_literal_text(token);
            advance();
            if (negative) result.text = "-" + result.text;
        } else if (!negative && (at("true") || at("false"))) {
            result.kind = TagArgumentSyntax::Kind::Boolean;
            result.text = advance().text;
        } else if (!negative && token.kind == TokenKind::Identifier) {
            result.kind = TagArgumentSyntax::Kind::Name;
            result.text = qualified_name();
        } else if (!negative && !in_list && match("[")) {
            result.kind = TagArgumentSyntax::Kind::List;
            while (!at("]")) {
                result.items.push_back(tag_argument(true));
                if (!match(",")) break;
            }
            expect("]");
        } else {
            cursor_ = value;
            throw Diagnostic(current().span, "expected a tag argument").with_code("E0910")
                .label("expected a string, a number, true or false, a name" +
                       std::string(in_list ? "" : ", or a list") + ", " + found_text(current()))
                .note("a tag argument is a literal, optionally written 'name: literal'");
        }
        // The value's span; a named argument's name has its own.
        result.span = span_from(value);
        return result;
    }

    // The documentation comment written among the tags that start at token
    // `first` and end before the current token: the last one, which is the
    // closest to the declaration.
    std::shared_ptr<const DocComment> tag_documentation(std::size_t first) const {
        std::shared_ptr<const DocComment> result;
        for (auto i = first; i < cursor_; ++i)
            if (tokens_[i].documentation) result = tokens_[i].documentation;
        return result;
    }

    // A declaration with the tags written before it. The documentation
    // comment may come before the tags, among them, or between them and the
    // declaration; the one closest to the declaration documents it.
    Declaration tagged_declaration(std::optional<Declaration::Kind> owner = std::nullopt,
                                   bool let_initializer = false) {
        if (!at_tag_sigil()) return declaration(owner);
        const auto first = cursor_;
        std::vector<TagPlace> places;
        auto tags = tag_list(&places);
        const auto declaration_start = cursor_;
        const auto documentation = tag_documentation(first);
        const auto tags_span = span_from(first);
        if (at_startup_block())
            throw Diagnostic(tags_span, "a startup block takes no tags (no 'export')").with_code("E0217")
                .label("a startup block takes no tags")
                .help("remove the tags; a startup block is 'static scope { ... }'");
        if (!at_declaration() || ((at("let") || at("const")) && (next_is(1, "[") || next_is(1, "("))) ||
            at_multiple_declaration()) {
            const bool destructure = at_declaration();
            const bool several = at_multiple_declaration();
            auto error = Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                                    several ? "tags cannot apply to a declaration of several names"
                                    : destructure ? "tags cannot apply to a destructuring declaration"
                                                  : "expected a declaration after tags")
                .with_code("E0909")
                .label(several ? "a declaration of several names takes no tags"
                       : destructure ? "a destructuring declaration takes no tags"
                       : current().kind == TokenKind::End ? "expected 'let' or 'const' before the end of the file"
                                                          : "expected 'let' or 'const', " + found_text(current()))
                .label(tags_span, "these tags need a declaration to apply to");
            if (!destructure) error.note("tags apply to declarations only, not to statements or expressions");
            throw error;
        }
        if (let_initializer && !at("let") && !at("const")) expected("'let' or 'const' in an 'if' initializer");
        auto result = declaration(owner, std::ranges::any_of(tags, [](const TagSyntax& tag) {
            return tag.name == "Scoped";
        }));
        if (result.name == "_") {
            throw Diagnostic(tags_span, "tags cannot apply to '_'").with_code("E0909")
                .label("these tags apply to nothing")
                .label(result.name_span.value_or(result.span), "'_' declares no name");
        }
        if (!result.documentation) result.documentation = documentation;
        // A group that holds two retired tags has no fix for '.Final': the
        // two removals would share the ', ' between them. Nor has a second
        // '.Final' (E0906 names it once the first is fixed).
        const auto retired = [&](std::size_t i) {
            return ((tags[i].name == "Sealed" || tags[i].name == "Synchronized") && tags[i].arguments.empty()) ||
                   tags[i].name == "Final";
        };
        std::unordered_map<std::size_t, std::size_t> retired_in_group;
        for (std::size_t i = 0; i < tags.size() && i < places.size(); ++i)
            if (retired(i)) ++retired_in_group[places[i].sigil];
        bool final_seen = false;
        for (std::size_t i = 0; i < tags.size() && i < places.size(); ++i) {
            if (tags[i].name == "Final") {
                const bool shared = final_seen || retired_in_group[places[i].sigil] > 1;
                final_seen = true;
                retired_final_tag(tags[i], tokens_[places[i].sigil], places[i].group, places[i].item,
                                  declaration_start, result, owner, shared);
            } else if (retired(i)) {
                retired_modifier_tag(tags[i], tokens_[places[i].sigil], places[i].group, places[i].item,
                                     declaration_start);
            }
        }
        // The tags written before the modifiers come first, in source order.
        tags.insert(tags.end(), std::make_move_iterator(result.tags.begin()),
                    std::make_move_iterator(result.tags.end()));
        result.tags = std::move(tags);
        return result;
    }

    void derive_initializer(Declaration& declaration, std::optional<Declaration::Kind> owner) {
        const auto word = advance().span;
        if (block_depth_ || (owner && owner != Declaration::Kind::Module))
            throw Diagnostic(word, "a derivation is a member of a file or module").with_code("E0579");
        definition_has_no_annotation(declaration);
        auto syntax = std::make_shared<DeriveSyntax>();
        const auto generator = cursor_;
        syntax->generator.name = qualified_name();
        syntax->generator.span = span_from(generator);
        if (!match("<")) expected("'<' and the type to derive");
        syntax->arguments = type_arguments();
        if (match("{")) {
            while (!at_end() && !at("}")) {
                DeriveMapping mapping;
                if (!next_is_word(0, "field") && !next_is_word(0, "variant"))
                    expected("'field' or 'variant' in a derivation mapping");
                mapping.variant = advance().text == "variant";
                const auto path = cursor_;
                do {
                    const auto& name = identifier();
                    mapping.parts.push_back(name.text);
                    mapping.part_spans.push_back(name.span);
                } while (match("."));
                mapping.path = span_from(path);
                expect(":");
                if (current().kind != TokenKind::String || current().parts) expected("a wire name as one string literal");
                mapping.wire_span = current().span;
                mapping.wire = decode_string_literal(advance().text);
                if (!match(";")) expected("';' after the mapping");
                syntax->mappings.push_back(std::move(mapping));
            }
            syntax->close_brace = current().span;
            expect("}");
        }
        declaration.kind = Declaration::Kind::Module;
        declaration.derive = std::move(syntax);
    }

    // A segment of an import's module path is never a reserved word
    // (E0284): a path names modules. No module has such a name, so the
    // import could not resolve and lowering would report nothing else of
    // the file. The names an import binds, its alias and its listed names,
    // are lowering's to report with the file's other reserved names
    // (lowering_reserved.inc).
    void import_segment_not_reserved(const Token& name) {
        if (!reserved_name(name.text)) return;
        record(Diagnostic(name.span, "'" + name.text + "' is a reserved word").with_code("E0284")
                   .label("a module path names modules").help("a module is never named with a reserved word"));
    }

    // A name in the list of `import { ... } from M;`, or its alias: `_`
    // binds nothing, so it is not one.
    const Token& listed_import_name() {
        const auto& name = identifier();
        if (name.text == "_")
            throw Diagnostic(name.span, "expected a name, found '_'").with_code("E0202")
                .label("a listed import binds a name, and '_' binds nothing")
                .help("leave the name out of the list");
        return name;
    }

    // `Name(.Name)*` of an import statement, optionally ending in `.*`, as
    // an Import expression whose span is the path. `last` is the final
    // segment's token.
    Expr import_module_path(bool wildcard, const Token** last = nullptr) {
        const auto start = cursor_;
        const Token* segment = &identifier();
        import_segment_not_reserved(*segment);
        std::string name = segment->text;
        while (match(".")) {
            if (wildcard && at("*")) {
                advance();
                name += ".*";
                segment = nullptr;
                break;
            }
            segment = &identifier();
            import_segment_not_reserved(*segment);
            name += "." + segment->text;
        }
        if (last) *last = segment;
        return make_expression(Expr::Kind::Import, span_from(start), std::move(name));
    }

    // `"path.nir"` and an optional `.Name` selector, as an Import expression.
    Expr import_artifact_path(const Token** selector = nullptr) {
        const auto start = cursor_;
        const auto path = decode_string_literal(advance().text);
        std::string name;
        if (match(".")) {
            const auto& selected = identifier();
            name = selected.text;
            if (selector) *selector = &selected;
        }
        auto result = make_expression(Expr::Kind::Import, span_from(start), std::move(name));
        result.import_path = path;
        return result;
    }

    // What `import * from` and `import { ... } from` import: a module path,
    // with `.*` for every module under a prefix, or an artifact path.
    Expr import_source() {
        if (!at_contextual("from")) expected("'from'");
        advance();
        if (current().kind == TokenKind::String) return import_artifact_path();
        return import_module_path(true);
    }

    // `as alias` after a module, an artifact or a C header; `_` binds nothing.
    bool import_alias(Declaration& result) {
        if (!match("as")) return false;
        const auto& alias = identifier();
        result.name = alias.text;
        result.name_span = alias.span;
        return true;
    }

    // An import that binds nothing unless it says what: a C header, or an
    // artifact without a selector (E0712, at the ';').
    [[noreturn]] void import_needs_alias(const std::string& what) {
        if (!at(";")) expected("'as' and the name the import binds");
        throw Diagnostic(current().span, "this import needs 'as' to name what it binds").with_code("E0712")
            .label("expected 'as' and a name before ';'")
            .note(what + " has no name of its own to bind")
            .help("write 'as' and a name, or 'as _' to bind nothing");
    }

    // An import statement (Modules.md, Imports):
    //   import Std.Io.Console;              import Std.Io.Console as console;
    //   import "lib/stats.nir" as stats;    import "lib/stats.nir".Helpers;
    //   import c("m.h", "libm.a") as m;     import * from Std.Time.*;
    //   import { Duration, Zero as Nothing } from Std.Time.Duration;
    //   import extensions from App.Words;
    // `c`, `from` and `extensions` are words only in these places, with one
    // token of lookahead. The statement is the declaration that the
    // expression form makes, so it lowers as that form does.
    Declaration import_statement() {
        const auto start = cursor_;
        Declaration result{};
        result.kind = Declaration::Kind::Binding;
        result.documentation = current().documentation;
        const auto& keyword = advance();
        // A statement that binds no name is named `_`; its keyword stands
        // for it where a tool shows the name.
        result.name = "_";
        result.name_span = keyword.span;
        if (at("*")) {
            advance();
            result.import_form = Declaration::ImportForm::All;
            result.promote_import = true;
            result.initializer = import_source();
        } else if (at("{")) {
            advance();
            result.import_form = Declaration::ImportForm::Items;
            do {
                if (at("}")) break;
                Declaration::ImportItem item;
                const auto& name = listed_import_name();
                item.name = item.alias = name.text;
                item.name_span = item.alias_span = name.span;
                if (match("as")) {
                    const auto& alias = listed_import_name();
                    item.alias = alias.text;
                    item.alias_span = alias.span;
                }
                result.import_items.push_back(std::move(item));
            } while (match(","));
            if (result.import_items.empty()) expected("a name to import");
            expect("}");
            result.initializer = import_source();
        } else if (at_contextual("extensions") && next_is_word(1, "from")) {
            advance();
            advance();
            result.import_form = Declaration::ImportForm::Extensions;
            result.extension_set = true;
            result.initializer = import_module_path(false);
        } else if (at_contextual("c") && next_is(1, "(")) {
            // A C header and any number of static libraries or object
            // files, all string literals.
            const auto header = cursor_;
            advance();
            expect("(");
            std::vector<std::string> paths;
            do {
                if (at(")") && !paths.empty()) break;
                if (current().kind != TokenKind::String)
                    throw Diagnostic(current().span, "expected a header or library path string").with_code("E0202");
                paths.push_back(decode_string_literal(advance().text));
            } while (match(","));
            expect(")");
            result.import_form = Declaration::ImportForm::Header;
            auto value = make_expression(Expr::Kind::Import, span_from(header), "C." + c_module_name(paths[0]));
            value.c_import = std::move(paths);
            result.initializer = std::move(value);
            if (!import_alias(result)) import_needs_alias("a C header");
        } else if (current().kind == TokenKind::String) {
            result.import_form = Declaration::ImportForm::Path;
            const Token* selector = nullptr;
            result.initializer = import_artifact_path(&selector);
            if (!import_alias(result)) {
                if (!selector) import_needs_alias("an artifact without a module selector");
                result.name = selector->text;
                result.name_span = selector->span;
            }
        } else {
            result.import_form = Declaration::ImportForm::Module;
            const Token* last = nullptr;
            result.initializer = import_module_path(false, &last);
            if (!import_alias(result)) {
                result.name = last->text;
                result.name_span = last->span;
            }
        }
        expect(";");
        result.span = span_from(start);
        return result;
    }

    // The retired expression form `import:Path` (E0275), read as before so
    // that the fix can name what it imports.
    Expr retired_import_expression(std::size_t start) {
        const auto& keyword = advance();
        if (!at(":"))
            throw Diagnostic(keyword.span, "an import is a statement, not a value").with_code("E0704")
                .label("'import' begins a statement")
                .help("write the import at the top of the file or in a module body, as in "
                      "'import Std.Io.Console as console;', and use the name it binds here");
        expect(":");
        if (current().kind == TokenKind::Identifier && current().text == "c" &&
            tokens_[cursor_ + 1].kind == TokenKind::Symbol && tokens_[cursor_ + 1].text == "(") {
            // A C header import: a header path and any number of static
            // libraries or object files, all string literals.
            advance();
            expect("(");
            std::vector<std::string> paths;
            do {
                if (current().kind != TokenKind::String)
                    throw Diagnostic(current().span, "expected a header or library path string").with_code("E0202");
                paths.push_back(decode_string_literal(advance().text));
            } while (match(","));
            expect(")");
            auto result = make_expression(Expr::Kind::Import, span_from(start), "C." + c_module_name(paths[0]));
            result.c_import = std::move(paths);
            return result;
        }
        if (current().kind == TokenKind::String) {
            const auto path = decode_string_literal(advance().text);
            const auto name = match(".") ? identifier().text : std::string{};
            auto result = make_expression(Expr::Kind::Import, span_from(start), name);
            result.import_path = path;
            return result;
        }
        auto name = qualified_name(true);
        return make_expression(Expr::Kind::Import, span_from(start), std::move(name));
    }

    // `let.promote` and `let.extensions` are retired with `import:` (E0275);
    // where no import follows, or the form could not be read as one, they
    // are E0273, with no fix.
    static Diagnostic retired_import_modifier(const Span& at, const std::string& form) {
        return Diagnostic(at, "the dot modifier '" + form + "' is retired; write an import statement")
            .with_code("E0273")
            .label("retired modifier form")
            .note("'import * from M;' promotes the exports of a module, and 'import extensions from M;' "
                  "enables its extension functions");
    }

    // `import:` is retired for the import statement (Modules.md, Imports).
    static Diagnostic retired_import(const Expr& value) {
        return Diagnostic(value.span, "'import:' expressions are retired; write an import statement")
            .with_code("E0275")
            .label("retired import form")
            .note("an import is a statement at the top of a file or in a module body, as in "
                  "'import Std.Io.Console;', which binds 'Console'");
    }

    // The fix of E0275 for a declaration whose whole value is `import:`, at
    // the top of a file or in a module body (Modules.md, the rewrite table):
    //   let console = import:Std.Io.Console;   import Std.Io.Console as console;
    //   let Console = import:Std.Io.Console;   import Std.Io.Console;
    //   let.promote _ = import:M;              import * from M;
    //   let.promote errors = import:M;         import M as errors;  import * from M;
    //   let.extensions words = import:M;       import M as words;   import extensions from M;
    // A second statement goes on the next line, with the same indentation.
    // The statement is written from the declaration's tokens, so the fix is
    // offered only where nothing but blank space stands between them: a
    // comment inside the declaration would be lost.
    void fix_retired_import(const Declaration& declaration, std::size_t start, std::size_t semicolon) {
        const auto& value = *declaration.initializer;
        if (errors_.empty() || errors_.back().code() != "E0275" || errors_.back().span.offset != value.span.offset)
            return;
        const auto& first = tokens_[start];
        const auto& end = tokens_[semicolon].span;
        const auto file = SourceMap::global().find(first.span.file);
        if (!file || cursor_ < 2 || tokens_[semicolon].text != ";") return;
        const auto& text = file->text();
        // The value is the whole initializer: '=' before it, ';' after it.
        std::size_t equals = start;
        while (equals < semicolon && tokens_[equals].span.offset + tokens_[equals].span.length <= value.span.offset)
            ++equals;
        if (equals == start || tokens_[equals - 1].text != "=" ||
            value.span.offset + value.span.length > end.offset)
            return;
        // `let`, `const`, `let.promote` or `let.extensions` and the name,
        // with nothing else: no tags, modifiers, type or documentation
        // that the statement could not carry.
        const bool plain = first.text == "let" || first.text == "const";
        if (!plain || declaration.type || declaration.exported || declaration.static_member || !declaration.tags.empty() ||
            declaration.last)
            return;
        const auto prefix_tokens = equals - start;  // let [. word] name =
        if (prefix_tokens != (declaration.promote_import || declaration.extension_set ? 5u : 3u)) return;
        const bool header = !value.c_import.empty();
        const bool artifact = value.import_path.has_value();
        const bool wildcard = value.text.ends_with(".*");
        const auto colon = tokens_[equals + 1].span;
        if (tokens_[equals].text != "import" || colon.length != 1 || text[colon.offset] != ':') return;
        for (auto at = start; at < semicolon; ++at) {
            const auto from = tokens_[at].span.offset + tokens_[at].span.length;
            const auto to = tokens_[at + 1].span.offset;
            if (to < from || to > text.size()) return;
            for (auto i = from; i < to; ++i)
                if (text[i] != ' ' && text[i] != '\t' && text[i] != '\r' && text[i] != '\n') return;
        }
        // What follows 'import:', as its tokens spell it.
        std::string path;
        for (auto at = equals + 2; at < semicolon; ++at) {
            path += tokens_[at].text;
            if (tokens_[at].text == ",") path += ' ';
        }
        const auto& name = declaration.name;
        std::string implicit;
        if (artifact) implicit = value.text;
        else if (!header && !wildcard) implicit = value.text.substr(value.text.rfind('.') + 1);
        const Span whole{first.span.file, first.span.line, first.span.column, first.span.offset,
                         end.offset - first.span.offset};
        const Span after_end{end.file, end.line, end.column + 1, end.offset + 1, 0};
        std::string indentation;
        for (auto at = first.span.offset; at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t'); --at)
            indentation.insert(indentation.begin(), text[at - 1]);
        const auto line_start = first.span.offset - indentation.size();
        if (line_start != 0 && text[line_start - 1] != '\n') indentation.clear();
        const auto alias = [&]() -> std::string { return name == implicit ? "" : " as " + name; };
        std::vector<DiagnosticEdit> edits;
        std::string written;
        if (declaration.promote_import && name == "_") {
            if (header) return;
            edits = {{whole, "import * from " + path}};
            written = "import * from " + path + ";";
        } else if (declaration.promote_import || declaration.extension_set) {
            if (header || artifact || wildcard || name == "_") return;
            const auto second = std::string(declaration.promote_import ? "import * from " : "import extensions from ") +
                                path + ";";
            edits = {{whole, "import " + path + alias()}, {after_end, "\n" + indentation + second}};
            written = "import " + path + alias() + "; " + second;
        } else {
            if (wildcard) return;
            edits = {{whole, "import " + path + alias()}};
            written = "import " + path + alias() + ";";
        }
        auto error = retired_import(value);
        errors_.back() = std::move(error.suggest("write '" + written + "'", std::move(edits),
                                                 Applicability::MachineApplicable));
    }

    // The source text of `span`, or its tokens' text where the file is not
    // in the source map.
    std::string written_text(const Span& span) const {
        if (const auto file = SourceMap::global().find(span.file);
            file && span.offset + span.length <= file->text().size())
            return file->text().substr(span.offset, span.length);
        std::string text;
        for (const auto& token : tokens_)
            if (token.span.file == span.file && token.span.offset >= span.offset &&
                token.span.offset + token.span.length <= span.offset + span.length)
                text += token.text;
        return text;
    }

    // A retired conversion declaration, `let.as T = func ...` or an
    // `or as U = func ...` alternative (E0223).
    static Diagnostic retired_cast(const Span& site, const std::string& reason = {}) {
        auto error = Diagnostic(site, "the conversion declaration 'let.as' is retired; a class conforms to "
                                      "'Convertible<T>' and declares 'convert'")
                         .with_code("E0223")
                         .label("retired conversion declaration")
                         .note("'value as T' calls the 'convert' of the class's 'Convertible<T>' conformance "
                               "(Std.Core.Convertible), and an argument is never converted implicitly");
        if (!reason.empty()) error.note("no fix: " + reason).arg("no-fix", reason);
        return error;
    }

    // Whether the alternative `function` of a retired conversion to
    // `branch.target` becomes a conformance's `convert`: an instance method
    // with a body, no parameters, and the target as its written result.
    void check_retired_cast_branch(RetiredCastBranch& branch, const Declaration& function) const {
        if (!branch.unfit.empty()) return;
        if (!function.parameters.empty()) branch.unfit = "the conversion to " + branch.target + " takes parameters";
        else if (!function.has_body) branch.unfit = "the conversion to " + branch.target + " has no body";
        else if (!function.generics.empty()) branch.unfit = "the conversion to " + branch.target + " is generic";
        else if (!function.type || written_text(function.type->span) != branch.target)
            branch.unfit = "the conversion to " + branch.target + " does not return " + branch.target;
    }

    // Numbers the class body being parsed (class_body_).
    struct ClassBody {
        Parser& parser;
        std::size_t outer;
        explicit ClassBody(Parser& owner) : parser(owner), outer(std::exchange(owner.class_body_, ++owner.class_bodies_)) {}
        ~ClassBody() { parser.class_body_ = outer; }
        ClassBody(const ClassBody&) = delete;
        ClassBody& operator=(const ClassBody&) = delete;
    };

    // Whether `member`, read from the token `start` on, is a retired
    // conversion of the class body being parsed; it records where the
    // member starts and what it carries that an alternative cannot.
    bool took_retired_cast(const Declaration& member, std::size_t start) {
        // The member's cast, if it has one, is the last recorded: the casts
        // of the bodies inside it were dropped when they were reported.
        if (retired_casts_.empty()) return false;
        auto& cast = retired_casts_.back();
        if (cast.body != class_body_ || cast.start != static_cast<std::size_t>(-1)) return false;
        if (cast.function == static_cast<std::size_t>(-1) || cast.function < start) return false;
        cast.start = start;
        cast.tagged = !member.tags.empty();
        cast.documented = member.documentation != nullptr;
        return true;
    }

    // The import statement that makes `Convertible` visible in the file of
    // `site`: no edit when the file has it; nullopt with `reason` set when
    // the file uses the name otherwise.
    std::optional<std::vector<DiagnosticEdit>> convertible_import(const Span& site, const std::string& text,
                                                                 std::string& reason) const {
        static constexpr std::string_view statement = "import { Convertible } from Std.Core.Convertible;";
        // The file's tokens are read once, whatever the number of classes.
        if (import_scan_ && import_scan_->file == site.file) {
            reason = import_scan_->reason;
            if (!import_scan_->edits) return std::nullopt;
            return import_scan_->edits;
        }
        import_scan_ = ImportScan{site.file, std::nullopt, {}};
        auto& scan = *import_scan_;
        const auto result = convertible_import_scan(site, text, statement, scan.reason);
        scan.edits = result;
        reason = scan.reason;
        return result;
    }

    std::optional<std::vector<DiagnosticEdit>> convertible_import_scan(const Span& site, const std::string& text,
                                                                      std::string_view statement,
                                                                      std::string& reason) const {
        bool imported = false;
        // The import statements that lead the file, each with its first
        // token, its ';' and its module's path.
        struct Leading {
            std::size_t first;
            std::size_t semicolon;
            std::string path;
        };
        std::vector<Leading> leading;
        std::size_t at = 0;
        while (at < tokens_.size() && tokens_[at].span.file == site.file && tokens_[at].text == "import") {
            const auto first = at;
            std::string path;
            bool after_from = false;
            bool braces = false;
            for (++at; at < tokens_.size() && tokens_[at].text != ";" && tokens_[at].kind != TokenKind::End; ++at) {
                const auto& word = tokens_[at].text;
                if (word == "{") braces = true;
                else if (word == "}") braces = false;
                else if (word == "from") { after_from = true; path.clear(); }
                else if (word == "as") after_from = false;
                else if (!braces && (after_from || (path.empty() && word != "*" && word != "extensions") ||
                                     (!path.empty() && (path.back() == '.' || word == "."))))
                    path += word;
            }
            if (at >= tokens_.size() || tokens_[at].text != ";") break;
            if (written_text(span_between(tokens_[first].span, tokens_[at].span)) == statement) imported = true;
            leading.push_back({first, at, path});
            ++at;
        }
        // With the import, every 'Convertible' names it; without, any use
        // would be another declaration's.
        if (imported) return std::vector<DiagnosticEdit>{};
        for (const auto& token : tokens_) {
            if (token.kind != TokenKind::Identifier || token.text != "Convertible") continue;
            reason = "the file already uses the name 'Convertible'";
            return std::nullopt;
        }
        const auto line_start = [&](std::size_t offset) {
            while (offset > 0 && text[offset - 1] != '\n') --offset;
            return offset;
        };
        const auto insertion = [&](std::size_t offset) {
            return source_span(site.file, offset, 0).value_or(Span{site.file, 1, 1, offset, 0});
        };
        for (const auto& item : leading) {
            if (item.path > "Std.Core.Convertible")
                return std::vector<DiagnosticEdit>{
                    {insertion(line_start(tokens_[item.first].span.offset)), std::string(statement) + "\n"}};
        }
        if (!leading.empty()) {
            const auto& end = tokens_[leading.back().semicolon].span;
            return std::vector<DiagnosticEdit>{{insertion(end.offset + end.length), "\n" + std::string(statement)}};
        }
        if (tokens_.empty() || tokens_.front().span.file != site.file) {
            reason = "the start of the file is not known here";
            return std::nullopt;
        }
        return std::vector<DiagnosticEdit>{
            {insertion(line_start(tokens_.front().span.offset)), std::string(statement) + "\n\n"}};
    }

    // Reports the retired conversions among the members of the class body
    // `owner` that ends here (E0223), once for the class: its fix lists a
    // `Convertible<T>` for each target after `implements` (before the '('
    // at the token `open`), makes the first conversion the class's
    // `convert`, moves every other one into it as an `or func` alternative,
    // and imports the interface. Each step keeps the text it does not
    // rewrite, so a body or a comment inside one moves with it.
    void report_retired_casts(const Declaration& owner, std::size_t open, std::size_t convert_members, bool failed) {
        // The body's casts were recorded last, after those of the bodies
        // around it: they are dropped once reported, so the list holds
        // only the casts of the bodies still open.
        const auto first = std::ranges::find(retired_casts_, class_body_, &RetiredCast::body);
        struct Drop {
            std::vector<RetiredCast>& casts;
            std::size_t from;
            ~Drop() { casts.erase(casts.begin() + static_cast<std::ptrdiff_t>(from), casts.end()); }
        } drop{retired_casts_, static_cast<std::size_t>(first - retired_casts_.begin())};
        std::vector<const RetiredCast*> casts;
        for (auto it = first; it != retired_casts_.end(); ++it)
            if (it->body == class_body_) casts.push_back(&*it);
        if (casts.empty()) return;
        auto error = retired_cast(casts.front()->site);
        for (const auto* cast : casts) {
            for (std::size_t i = cast == casts.front() ? 1 : 0; i < cast->branches.size(); ++i)
                error.label(cast->branches[i].rewritten.length ? cast->branches[i].rewritten : cast->site,
                            "a conversion to " + cast->branches[i].target + " is retired too");
        }
        const auto file = SourceMap::global().find(casts.front()->site.file);
        std::string reason;
        std::vector<std::string> targets;
        for (const auto* cast : casts) {
            for (const auto& branch : cast->branches) {
                if (reason.empty() && !branch.unfit.empty()) reason = branch.unfit;
                if (std::ranges::find(targets, branch.target) != targets.end() && reason.empty())
                    reason = "the class declares two conversions to " + branch.target;
                targets.push_back(branch.target);
            }
            if (!reason.empty()) continue;
            if (!cast->exported)
                reason = "the conversion to " + cast->branches.front().target +
                         " is not exported, and a conformance's 'convert' is";
            else if (cast->semicolon == static_cast<std::size_t>(-1) || cast->start == static_cast<std::size_t>(-1))
                reason = "the conversion to " + cast->branches.front().target + " is not complete";
            else if (cast != casts.front() && (cast->tagged || cast->documented))
                reason = "the conversion to " + cast->branches.front().target +
                         " has tags or documentation, which an 'or func' alternative cannot carry";
        }
        if (reason.empty() && failed) reason = "another member of the class has an error";
        if (reason.empty() && convert_members > 0) reason = "the class already declares a member named 'convert'";
        if (reason.empty() && !file) reason = "the file's text is not known here";
        if (reason.empty()) {
            for (const auto& interface : owner.interfaces)
                if (interface.name == "Convertible" || interface.name.ends_with(".Convertible"))
                    reason = "the class already lists a 'Convertible' conformance";
        }
        std::vector<DiagnosticEdit> edits;
        if (reason.empty()) {
            const auto& text = file->text();
            const auto place = [&](std::size_t offset, std::size_t length) {
                return source_span(file->name(), offset, length).value_or(Span{file->name(), 1, 1, offset, length});
            };
            if (auto imported = convertible_import(casts.front()->site, text, reason))
                edits = std::move(*imported);
            const auto comment = [&](std::size_t from, std::size_t to) {
                const auto part = std::string_view(text).substr(from, to - from);
                return part.find("//") != std::string_view::npos || part.find("/*") != std::string_view::npos;
            };
            // The conformances, after the listed interfaces or before '('.
            std::string listed;
            for (const auto& target : targets) listed += (listed.empty() ? "" : ", ") + ("Convertible<" + target + ">");
            if (!owner.interfaces.empty()) {
                const auto& last = owner.interfaces.back().span;
                edits.push_back({place(last.offset + last.length, 0), ", " + listed});
            } else {
                const auto& paren = tokens_[open].span;
                edits.push_back({place(paren.offset, 0), "implements " + listed + " "});
            }
            const auto& head = *casts.front();
            for (const auto& branch : head.branches) {
                if (comment(branch.rewritten.offset, branch.rewritten.offset + branch.rewritten.length))
                    reason = "a comment stands inside the conversion to " + branch.target;
                edits.push_back({branch.rewritten, branch.replacement});
            }
            // Each later declaration becomes alternatives of the first: its
            // text from 'func' to its ';', with its own 'as U = ' removed,
            // goes before the first one's ';', and its lines go.
            const auto& head_start = tokens_[head.start].span;
            std::string indentation;
            for (auto at = head_start.offset; at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t'); --at)
                indentation.insert(indentation.begin(), text[at - 1]);
            std::string moved;
            for (std::size_t i = 1; i < casts.size() && reason.empty(); ++i) {
                const auto& cast = *casts[i];
                const auto from = tokens_[cast.function].span.offset;
                const auto to = tokens_[cast.semicolon].span.offset;
                const auto start = tokens_[cast.start].span.offset;
                if (comment(start, from)) reason = "a comment stands inside the conversion to " + cast.branches.front().target;
                std::string alternative;
                auto at = from;
                for (std::size_t b = 1; b < cast.branches.size(); ++b) {
                    const auto& removed = cast.branches[b].rewritten;
                    if (comment(removed.offset, removed.offset + removed.length))
                        reason = "a comment stands inside the conversion to " + cast.branches[b].target;
                    alternative += text.substr(at, removed.offset - at);
                    at = removed.offset + removed.length;
                }
                alternative += text.substr(at, to - at);
                while (!alternative.empty() && (alternative.back() == ' ' || alternative.back() == '\t' ||
                                                alternative.back() == '\n' || alternative.back() == '\r'))
                    alternative.pop_back();
                // The declaration's own lines, where nothing else stands on them.
                auto remove_from = start;
                while (remove_from > 0 && (text[remove_from - 1] == ' ' || text[remove_from - 1] == '\t')) --remove_from;
                auto remove_to = to + 1;
                while (remove_to < text.size() && (text[remove_to] == ' ' || text[remove_to] == '\t')) ++remove_to;
                std::string comments;
                if ((remove_from == 0 || text[remove_from - 1] == '\n') && remove_to < text.size() &&
                    text[remove_to] == '\n') {
                    ++remove_to;
                    // The plain '//' lines directly above it move with it.
                    while (remove_from > 0) {
                        auto line = remove_from - 1;
                        while (line > 0 && text[line - 1] != '\n') --line;
                        auto content = std::string_view(text).substr(line, remove_from - 1 - line);
                        while (!content.empty() && (content.front() == ' ' || content.front() == '\t'))
                            content.remove_prefix(1);
                        while (!content.empty() && (content.back() == ' ' || content.back() == '\t' ||
                                                    content.back() == '\r'))
                            content.remove_suffix(1);
                        if (!content.starts_with("//") || content.starts_with("///")) break;
                        comments.insert(0, "\n" + indentation + "    " + std::string(content));
                        remove_from = line;
                    }
                    // A blank line above and below, or above the body's
                    // ')': one of them goes too.
                    if (remove_from >= 2 && text[remove_from - 2] == '\n') {
                        auto next = remove_to;
                        while (next < text.size() && (text[next] == ' ' || text[next] == '\t')) ++next;
                        if (remove_to < text.size() && text[remove_to] == '\n') ++remove_to;
                        else if (next < text.size() && text[next] == ')') --remove_from;
                    }
                } else {
                    remove_from = start;
                    remove_to = to + 1;
                }
                edits.push_back({place(remove_from, remove_to - remove_from), ""});
                moved += comments + "\n" + indentation + "    or " + alternative;
            }
            if (!moved.empty() && reason.empty()) {
                edits.push_back({place(tokens_[head.semicolon].span.offset, 0), moved});
            }
        }
        if (!reason.empty()) {
            error.note("no fix: " + reason).arg("no-fix", reason)
                .help("list 'Convertible<T>' after 'implements' for each target T, import it with "
                      "'import { Convertible } from Std.Core.Convertible;', and declare the conversions as one "
                      "'export let convert = func() -> T => ...' with an 'or func() -> U => ...' alternative for each "
                      "further target");
        } else {
            error.suggest("conform to Convertible and declare 'convert'", std::move(edits),
                          Applicability::MachineApplicable);
        }
        record(error);
    }

    Declaration declaration(std::optional<Declaration::Kind> owner = std::nullopt, bool scoped = false) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        if (at_import_statement()) return import_statement();
        bool expression_body = false;
        Declaration result{};
        const bool record_member = std::exchange(record_member_, false);
        std::optional<Span> override_word;
        result.kind = Declaration::Kind::Binding;
        result.documentation = current().documentation;
        std::vector<WrittenModifier> modifiers;
        std::optional<Span> proof_word;
        // The '.promote' or '.extensions' of a retired import declaration.
        std::optional<Span> import_dot;
        // The target of a retired conversion declaration (E0223), and its
        // entry among retired_casts_ when it is a class member.
        std::optional<TypeSyntax> cast_target;
        std::optional<std::size_t> retired_cast_index;
        const auto malformed_extension = [&](const Span& word, const std::string& reason) {
            return Diagnostic(word, "malformed extension declaration").with_code("E0228").label(reason);
        };
        while (modifier_word(0) && !at_startup_block()) {
            const auto& word = advance();
            // A repeated word is reported once, against its first copy, and
            // otherwise ignored: its pairs and its meaning were taken from
            // the first.
            if (const auto first = std::ranges::find(modifiers, word.text, &WrittenModifier::word);
                first != modifiers.end()) {
                record(Diagnostic(word.span, "the modifier '" + word.text + "' is written twice").with_code("E0274")
                           .label("written again here").label(first->span, "first written here"));
                continue;
            }
            for (const auto& earlier : modifiers) {
                if (modifiers_conflict(earlier.word, word.text))
                    record(Diagnostic(word.span, "'" + word.text + "' does not combine with '" + earlier.word + "'")
                               .with_code("E0274").label("not with '" + earlier.word + "'")
                               .label(earlier.span, "'" + earlier.word + "' written here"));
            }
            modifiers.push_back({word.text, word.span});
            if (word.text == "export") {
                result.exported = true;
                if (at_startup_block())
                    throw Diagnostic(word.span, "a startup block takes no tags (no 'export')")
                        .with_code("E0217").label("a startup block is not exported")
                        .suggest("remove 'export'", Span{word.span.file, word.span.line, word.span.column,
                                 word.span.offset, current().span.offset - word.span.offset}, "",
                                 Applicability::MachineApplicable);
            } else if (word.text == "static") {
                result.static_member = true;
            } else if (word.text == "override") {
                result.override_member = true;
                override_word = word.span;
                result.override_removal = word_and_blanks(word.span);
                result.override_word = word.span;
            } else if (word.text == "extension") {
                result.extension = true;
                result.extension_word = word.span;
                // As for 'let.extension', the declaration is not read on.
                if (block_depth_ > 0)
                    throw malformed_extension(word.span, "'extension' belongs to a file or a module, not a block");
                if (owner == Declaration::Kind::Class || owner == Declaration::Kind::Interface)
                    throw malformed_extension(word.span, "'extension' belongs to a file or a module, not a class");
            } else if (word.text == "sealed" || word.text == "synchronized") {
                // The word sets the attribute that the tag of the same name
                // set (Tags.md): it is read as that tag, with the word's span.
                result.tags.push_back(TagSyntax{word.span, word.span, word.text == "sealed" ? "Sealed" : "Synchronized",
                                                {}, true});
            } else if (word.text == "mut") {
                if (record_member) result.mut_word = word.span;
                else
                    record(Diagnostic(word.span, "'mut' does not apply to this declaration").with_code("E0274")
                               .label("'mut' marks a method of a record"));
            } else {
                proof_word = word.span;
            }
        }
        const auto introducer = cursor_;
        result.introducer = current().span;
        result.comptime = at_contextual("comptime");
        if (result.comptime) {
            advance();
            for (const auto& modifier : modifiers)
                if (modifier.word != "export")
                    throw Diagnostic(modifier.span, "only export may modify comptime").with_code("E0274");
            result.static_member = owner == Declaration::Kind::Class;
        }
        result.constant = result.comptime || match("const");
        if (!result.constant && at_last_declaration()) {
            advance();
            result.constant = result.last = true;
        } else if (!result.constant) {
            expect("let");
        }
        if (!result.override_member && !result.last &&
            std::ranges::none_of(modifiers, [](const WrittenModifier& modifier) {
                return modifiers_conflict(modifier.word, "override");
            })) {
            auto place = tokens_[introducer].span;
            for (const auto& modifier : modifiers)
                if (modifier_rank(modifier.word) > modifier_rank("override")) {
                    place = modifier.span;
                    break;
                }
            result.override_place = Span{place.file, place.line, place.column, place.offset, 0};
        }
        for (const auto& modifier : modifiers) {
            if (modifier.word == "extension" && result.last)
                record(Diagnostic(modifier.span, "'extension' does not combine with 'last'")
                           .with_code("E0274").label("an extension function is declared with 'const'"));
            else if (modifier.word == "override" && result.last)
                record(Diagnostic(modifier.span, "'override' does not combine with 'last'").with_code("E0274")
                           .label("an override is declared with 'let' or 'const'"));
            else if (modifier.word == "proof" && result.constant)
                record(Diagnostic(modifier.span, "'proof' does not combine with '" + tokens_[introducer].text + "'")
                           .with_code("E0274").label("a proof is declared with 'let'"));
        }
        if (at(".") && (next_keyword(1, "override") || next_is_word(1, "extension") ||
                        (!result.constant && !result.static_member && next_is_word(1, "proof")))) {
            const auto& word = tokens_[cursor_ + 1];
            const auto earlier = std::ranges::find(modifiers, word.text, &WrittenModifier::word);
            if (earlier != modifiers.end()) {
                // Written before the introducer and again after its dot: as
                // for an accessor clause, E0274, and the declaration reads as
                // if '.word' were not written.
                record(Diagnostic(word.span, "the modifier '" + word.text + "' is written twice").with_code("E0274")
                           .label("written again here").label(earlier->span, "first written here"));
                advance();
                advance();
            } else {
                record(retired_dot_modifier(modifiers, tokens_[introducer], current().span, word));
            }
        }
        if (proof_word && !result.constant) {
            law_fulfillment(result, *proof_word);
            result.span = span_from(start);
            return result;
        }
        if (match(".")) {
            if (!result.constant && !result.static_member && at_contextual("proof")) {
                law_fulfillment(result, advance().span);
                result.span = span_from(start);
                return result;
            }
            if (current().kind == TokenKind::Identifier &&
                (current().text == "extension" || current().text == "extensions")) {
                // `extension` and `extensions` are words only directly after
                // `let.` (Calls030.md, Grammar).
                const auto& word = advance();
                if (word.text == "extensions") import_dot = span_between(tokens_[cursor_ - 2].span, word.span);
                result.extension = word.text == "extension";
                result.extension_set = !result.extension;
                result.extension_word = word.span;
                const auto form = "'let." + word.text + "'";
                // `let.extensions` is retired wherever it stands; only the
                // live form `let.extension` has a place to be wrong in.
                if (result.extension_set) {
                    if (at(".")) throw retired_import_modifier(*import_dot, "let.extensions");
                } else {
                    if (result.constant)
                        throw malformed_extension(word.span, form + " is written with 'let', not 'const'");
                    if (result.static_member)
                        throw malformed_extension(word.span, form + " takes no 'static'");
                    if (block_depth_ > 0)
                        throw malformed_extension(word.span, form + " belongs to a file or a module, not a block");
                    if (owner == Declaration::Kind::Class || owner == Declaration::Kind::Interface)
                        throw malformed_extension(word.span, form + " belongs to a file or a module, not a class");
                    if (at(".")) throw malformed_extension(word.span, form + " combines with no other form");
                }
            } else if (!result.constant && at_contextual("promote")) {
                // `let.promote` is retired for `import * from` (E0275, or
                // E0273 without an import).
                import_dot = span_between(tokens_[cursor_ - 1].span, current().span);
                advance();
                result.promote_import = true;
                if (at(".")) throw retired_import_modifier(*import_dot, "let.promote");
            } else if (!result.constant && at("as")) {
                // The retired conversion declaration (E0223), read as the
                // `convert` member its fix writes.
                const auto& dot = tokens_[cursor_ - 1].span;
                const auto& name = advance();
                cast_target = type();
                const auto site = span_between(dot, cast_target->span);
                if (owner != Declaration::Kind::Class)
                    throw retired_cast(site, "a conversion belongs to a class: declare it as the class's 'convert' "
                                             "and list 'Convertible<" + written_text(cast_target->span) +
                                             ">' after 'implements'");
                result.name = "convert";
                result.name_span = name.span;
                RetiredCast cast;
                cast.body = class_body_;
                cast.site = site;
                cast.exported = result.exported;
                cast.branches.push_back({site, " convert", written_text(cast_target->span), {}});
                if (result.static_member || result.override_member)
                    cast.branches.back().unfit = "it is declared 'static' or 'override'";
                retired_cast_index = retired_casts_.size();
                retired_casts_.push_back(std::move(cast));
            } else {
                override_word = current().span;
                expect("override");
                result.override_member = true;
                const auto& dot = tokens_[cursor_ - 2].span;
                result.override_removal = Span{dot.file, dot.line, dot.column, dot.offset,
                                               override_word->offset + override_word->length - dot.offset};
                result.override_word = override_word;
            }
        }
        if (!cast_target) {
            const auto& name = declared_name();
            result.name = name.text;
            result.name_span = name.span;
            if (match(":")) {
                result.type = type();
                check_record_type(result);
            }
            // A declaration of several names is a statement of a block, a
            // file, a `for` initializer or an `if` initializer, without
            // modifiers or tags (CoreLanguage.md, Multiple declarations);
            // those reach multiple_declaration before this. A member and a
            // modified declaration declare one name.
            if (at(",")) {
                const auto why = owner ? std::string("a member declares one name")
                                 : !modifiers.empty() ? "a declaration with '" + modifiers.front().word +
                                                            "' declares one name"
                                                      : std::string("this declaration declares one name");
                throw Diagnostic(current().span, "a declaration of several names is not allowed here")
                    .with_code("E0202").label(why)
                    .help(owner ? "declare each member in a declaration of its own"
                                : "declare each name on its own, or write 'let a, b = x, y;' without "
                                  "modifiers");
            }
        }

        if (cast_target) expect("=");
        if (cast_target || match("=")) {
            if (cast_target || (!result.type && (result.comptime || block_depth_ == 0) && at("func"))) {
                expect("func");
                const auto function_start = cursor_ - 1;
                const std::string_view branch_keyword = cast_target ? "as" : "func";
                expression_body = named_function(result, branch_keyword);
                result.span = span_from(start);
                if (retired_cast_index) {
                    retired_casts_[*retired_cast_index].function = function_start;
                    check_retired_cast_branch(retired_casts_[*retired_cast_index].branches.back(), result);
                }
                while (at_branch(branch_keyword)) {
                    const auto& connector = advance(); // or
                    const auto branch_start = cursor_;
                    Declaration branch{};
                    branch.name = result.name;
                    branch.documentation = connector.documentation;
                    branch.name_span = current().span;
                    branch.constant = result.constant;
                    branch.exported = result.exported;
                    branch.override_member = result.override_member;
                    branch.override_word = result.override_word;
                    branch.override_removal = result.override_removal;
                    branch.override_place = result.override_place;
                    branch.extension = result.extension;
                    branch.static_member = result.static_member;
                    if (cast_target) {
                        const auto& word = current().span;
                        expect("as");
                        const auto target = type();
                        expect("=");
                        const auto& keyword = current().span;
                        RetiredCastBranch rewritten{
                            Span{word.file, word.line, word.column, word.offset, keyword.offset - word.offset}, "",
                            written_text(target.span), {}};
                        expect("func");
                        expression_body = named_function(branch, branch_keyword);
                        check_retired_cast_branch(rewritten, branch);
                        if (retired_cast_index)
                            retired_casts_[*retired_cast_index].branches.push_back(std::move(rewritten));
                    } else {
                        expect("func");
                        expression_body = named_function(branch, branch_keyword);
                    }
                    branch.span = span_from(branch_start);
                    result.overloads.push_back(std::move(branch));
                }
                if (!cast_target && result.overloads.empty() && result.has_body && !expression_body &&
                    result.generics.empty() && !result.override_member &&
                    (at("(") || at("[") || at(".") || at("as") || precedence() != 0)) {
                    auto lambda = std::make_shared<Declaration>();
                    lambda->kind = Declaration::Kind::Function;
                    lambda->parameters = std::move(result.parameters);
                    lambda->type = std::move(result.type);
                    lambda->body = std::move(result.body);
                    lambda->has_body = true;
                    lambda->span = span_from(function_start);
                    auto value = make_expression(Expr::Kind::Lambda, lambda->span);
                    value.lambda = std::move(lambda);
                    result.kind = Declaration::Kind::Binding;
                    result.type.reset();
                    result.has_body = false;
                    auto postfix = postfix_tail(function_start, std::move(value));
                    auto cast = cast_tail(function_start, std::move(postfix));
                    result.initializer = expression_tail(function_start, std::move(cast), 1);
                }
            } else if (!cast_target && !result.type && block_depth_ == 0 && at_generator()) {
                named_generator(result);
                result.span = span_from(start);
            } else if (match("enum")) {
                definition_has_no_annotation(result);
                result.kind = Declaration::Kind::Enum;
                progress::report(progress::Stage::Parse, "Enum", result.name, &tokens_[start].span,
                                 progress::Kind::Declaration);
                result.generics = generic_parameters();
                expect("(");
                removed_hook_clauses("an enum");
                while (!at(")")) {
                    if (startup_member(result)) continue;
                    const auto tags_start = cursor_;
                    auto variant_tags = tag_list();
                    const auto variant_documentation = tag_documentation(tags_start);
                    const auto variant_start = cursor_;
                    const auto& variant = identifier();
                    Declaration member{};
                    member.kind = Declaration::Kind::Binding;
                    member.name = variant.text;
                    member.documentation = variant.documentation ? variant.documentation : variant_documentation;
                    member.tags = std::move(variant_tags);
                    member.name_span = variant.span;
                    const bool positional = match("(");
                    member.named_payload = !positional && match("{");
                    if (positional || member.named_payload) {
                        const auto close = positional ? ")" : "}";
                        do {
                            const auto field_start = cursor_;
                            std::string name;
                            if (member.named_payload) {
                                name = identifier().text;
                                expect(":");
                            }
                            auto payload = type();
                            if (at("=")) {
                                const auto equals = cursor_;
                                advance();
                                expression();
                                throw Diagnostic(span_from(equals), "an enum payload field takes no default")
                                    .with_code("E0226")
                                    .label("a variant is constructed with every payload field");
                            }
                            member.parameters.push_back({span_from(field_start), std::move(name), std::move(payload)});
                        } while (match(",") && !at(close));
                        expect(close);
                    }
                    member.span = span_from(variant_start);
                    result.members.push_back(std::move(member));
                    if (!match(",")) {
                        break;
                    }
                }
                if (result.members.empty()) {
                    throw Diagnostic(current().span, "an enum needs at least one variant").with_code("E0209");
                }
                expect(")");
            } else if (at("module") || at("class") || at("interface") || at("singleton")) {
                definition_has_no_annotation(result);
                const auto class_token = cursor_;
                const auto kind = advance().text;
                progress::report(progress::Stage::Parse, kind, result.name, &tokens_[start].span,
                                 progress::Kind::Declaration);
                result.singleton = kind == "singleton";
                result.kind = kind == "class" || result.singleton ? Declaration::Kind::Class
                            : kind == "interface" ? Declaration::Kind::Interface : Declaration::Kind::Module;
                if (!result.singleton)
                    result.generics = generic_parameters(result.kind == Declaration::Kind::Module);
                const auto header_place = cursor_;
                // A class header (Types.md, Class headers): the first group
                // after `class` and its generics, when it is not empty and
                // has no ';' at its top level.
                const bool header = result.kind == Declaration::Kind::Class && !result.singleton && at("(") &&
                                    header_group();
                if (header) {
                    class_header(result);
                    if (at(":"))
                        throw Diagnostic(current().span, "a class with a header has no base").with_code("E0202")
                            .label("a base after the header")
                            .help("declare the fields in the body and write an explicit 'init' that calls "
                                  "'super.init(...)' first");
                }
                if (result.kind == Declaration::Kind::Interface) {
                    if (match(":")) {
                        do {
                            result.interfaces.push_back(type());
                        } while (match(","));
                    }
                } else if (!result.singleton && match(":")) {
                    result.base = type();
                }
                if (result.kind == Declaration::Kind::Module)
                    result.module_header = span_from(class_token);
                if ((result.kind == Declaration::Kind::Class || result.kind == Declaration::Kind::Module) &&
                    at("implements")) {
                    // A module's list is a primitive companion's conformance
                    // (docs/design/Records030.md), which lowering checks.
                    result.implements_span = advance().span;
                    do {
                        result.interfaces.push_back(type());
                    } while (match(","));
                }
                if (!header && result.base && at("(") && header_group())
                    throw Diagnostic(current().span, "a class with a base has no header").with_code("E0202")
                        .label("a header after the base: a body's members each end with ';'")
                        .help("declare the fields in the body and write an explicit 'init' that calls "
                              "'super.init(...)' first");
                // The body is optional after a header.
                if (!header || at("(")) {
                    const auto body_open = cursor_;
                    const bool module = result.kind == Declaration::Kind::Module;
                    if (module) enclosing_modules_.push_back(result.name);
                    struct Leave {
                        std::vector<std::string>& names;
                        bool active;
                        ~Leave() { if (active) names.pop_back(); }
                    } leave{enclosing_modules_, module};
                    declaration_body(result, result.kind == Declaration::Kind::Class       ? "a class"
                                             : result.kind == Declaration::Kind::Interface ? "an interface"
                                                                                           : "a module");
                    if (!header && result.kind == Declaration::Kind::Class && !unfinished_at_end_)
                        retired_set_shorthands(result, ShorthandPlace{class_token, header_place, body_open, cursor_ - 1});
                }
                expand_constructor_shorthands(result);
            } else if (next_is_word(0, "derive") && cursor_ + 1 < tokens_.size() &&
                       tokens_[cursor_ + 1].kind == TokenKind::Identifier) {
                derive_initializer(result, owner);
            } else if (next_is_word(0, "derive") && tokens_[cursor_ + 1].kind == TokenKind::End) {
                advance();
                expected("a generator or ';' after 'derive'");
            } else if (result.constant && !result.last && block_depth_ == 0 &&
                       (!owner || *owner == Declaration::Kind::Module) && at_stylesheet()) {
                const auto initializer = cursor_;
                if (next_is(1, ".") && next_keyword(2, "module")) {
                    auto where = tokens_[start].span;
                    where.length = 0;
                    std::vector<DiagnosticEdit> edits{{tokens_[cursor_ + 1].span, ""}, {tokens_[cursor_ + 2].span, ""}};
                    if (!scoped) edits.push_back({where, ".Scoped "});
                    record(Diagnostic(through(initializer, tokens_[cursor_ + 2]), "'css.module' is retired")
                        .with_code("E1019").label("tag the stylesheet declaration with '.Scoped'")
                        .suggest("write '.Scoped' before the declaration and 'css' here",
                                 std::move(edits), Applicability::MachineApplicable));
                }
                result.initializer = stylesheet(initializer, true, scoped);
                if (at("(") || at("[") || at(".") || at("as") || at("is") || at("?") || precedence() != 0)
                    throw misplaced_stylesheet(span_from(initializer));
            } else if (at_law_initializer()) {
                definition_has_no_annotation(result);
                law_initializer(result, override_word);
            } else if (!result.type && record_initializer(result)) {
                // A record (parser_records.inc).
            } else {
                result.initializer = marked_expression();
                if (result.initializer->kind == Expr::Kind::HtmlFactory) {
                    auto& alternatives = result.initializer->html_factory->overloads;
                    while (at("or") && contextual_at(1, "html")) {
                        advance();
                        const auto factory = cursor_;
                        alternatives.push_back(html_factory(factory, false));
                    }
                }
                check_record_expression(result);
            }
        } else if (!result.type && result.last) {
            throw deferred_last_without_type(result);
        } else if (import_dot) {
            throw retired_import_modifier(*import_dot, result.promote_import ? "let.promote" : "let.extensions");
        } else if (!result.type) {
            throw Diagnostic(current().span, "expected a type annotation or an initializer").with_code("E0205")
                .label("'" + result.name + "' needs a type, a value, or both")
                .help("write ': T' after the name for its type, and '= value' for its value");
        }

        // `let.promote` and `let.extensions` are retired with `import:`
        // (E0275); without an import they are E0273, with no fix.
        if (import_dot && (!result.initializer || result.initializer->kind != Expr::Kind::Import))
            throw retired_import_modifier(*import_dot, result.promote_import ? "let.promote" : "let.extensions");
        if (result.extension) check_extension_form(result);

        // Every declaration ends with ';', including one whose value is a body.
        const auto& final_branch = result.overloads.empty() ? result : result.overloads.back();
        const bool body_value = (final_branch.has_body && !expression_body) ||
                                result.kind == Declaration::Kind::Class ||
                                result.kind == Declaration::Kind::Interface ||
                                result.kind == Declaration::Kind::Module;
        // A declaration whose value ran to the end of the file has recorded
        // its error already (parser_records.inc, edge case 141).
        if (!(unfinished_at_end_ && at_end())) {
            if (body_value && !at(";"))
                missing_semicolon("every declaration ends with ';', including one whose value is a function, "
                                  "class or module body");
            if (result.initializer && result.initializer->kind == Expr::Kind::Import && block_depth_ == 0 &&
                (!owner || *owner == Declaration::Kind::Module))
                fix_retired_import(result, start, cursor_);
            if (retired_cast_index && at(";")) retired_casts_[*retired_cast_index].semicolon = cursor_;
            expect(";");
        }
        if (result.overloads.empty()) result.span = span_from(start);
        if (result.kind == Declaration::Kind::Binding)
            progress::report(progress::Stage::Parse, owner == Declaration::Kind::Class ? "Field" : "Binding",
                             result.name, &result.span);
        if (result.kind == Declaration::Kind::Law) {
            law_attachment(result);
            result.span = span_from(start);
        } else if (owner) {
            accessor_clauses(result, *owner);
        } else if (at_law_attachment()) {
            misplaced_law_attachment();
        }
        return result;
    }

    // `extension const` declares a function with a receiver parameter
    // (Calls030.md, E0228).
    static void check_extension_form(const Declaration& declaration) {
        const auto& word = *declaration.extension_word;
        const auto malformed = [&](const std::string& reason) {
            return Diagnostic(word, "malformed extension declaration").with_code("E0228").label(reason);
        };
        if (declaration.extension) {
            if (declaration.kind != Declaration::Kind::Function)
                throw malformed("'extension const' declares a function, as in 'extension const name = func(receiver: T)'");
            const auto no_receiver = [](const Declaration& branch) { return branch.parameters.empty(); };
            if (no_receiver(declaration) || std::ranges::any_of(declaration.overloads, no_receiver))
                throw malformed("an extension function takes its receiver as its first parameter");
            return;
        }
    }

    // `last x;`: a deferred `last` binding is assigned later, so only its
    // type can say what it holds.
    static Diagnostic deferred_last_without_type(const Declaration& declaration) {
        const auto name = *declaration.name_span;
        const Span after{name.file, name.line, name.column + name.length, name.offset + name.length, 0};
        return Diagnostic(name, "a deferred 'last' binding needs a type").with_code("E0444")
            .label("'" + declaration.name + "' has neither a type nor a value")
            .suggest("give it a type and assign it exactly once later", after, ": <type>",
                     Applicability::HasPlaceholders)
            .suggest("or give it its value now", after, " = <value>", Applicability::HasPlaceholders);
    }

    // `last [a, b] ...`: `last` declares one name, and an index into a
    // binding named `last` can hold neither a ',' nor a ':' after its ']',
    // so this can only be meant as a destructuring declaration.
    // `last (a, b) = ...` or `last (a, b): ...`: a call of a binding named
    // `last` is followed by neither, so this too is meant as one.
    bool at_last_destructuring() const {
        if (!at_contextual("last")) return false;
        if (next_is(1, "(")) {
            std::size_t index = 2;
            bool comma = false;
            while (kind_at(index, TokenKind::Identifier)) {
                ++index;
                if (!next_is(index, ",")) break;
                comma = true;
                ++index;
            }
            return comma && next_is(index, ")") && (next_is(index + 1, "=") || next_is(index + 1, ":"));
        }
        return next_is(1, "[") && cursor_ + 3 < tokens_.size() &&
               tokens_[cursor_ + 2].kind == TokenKind::Identifier &&
               (next_is(3, ",") || (next_is(3, "]") && next_is(4, ":")));
    }

    Diagnostic last_destructuring() const {
        const auto& word = current().span;
        const auto closing = next_is(1, "(") ? ")" : "]";
        auto close = cursor_ + 1;
        while (close + 1 < tokens_.size() && !next_is(close - cursor_, closing)) ++close;
        const auto& end = tokens_[close].span;
        Span names = word;
        names.length = end.offset + end.length - word.offset;
        auto error = Diagnostic(word, "a destructuring declaration cannot use 'last'").with_code("E0536")
            .label("'last' does not take a tuple apart")
            .label(names, "these names are destructured")
            .note(std::string(closing) == ")"
                      ? "'last' is a contextual word: followed by '(' it is a call of a binding named 'last'"
                      : "'last' is a contextual word: followed by '[' it is a binding named 'last' being indexed");
        // With one value per name, `const (a, b) = x, y;` would be the
        // retired listed form (E0224): the names are written as a multiple
        // declaration instead, as last_listed_destructuring does.
        if (listed_values(close + 1)) return error;
        return error.suggest("declare the names with 'const', which binds each of them once", word, "const",
                             Applicability::MachineApplicable);
    }

    // The token after the type arguments that open with the '<' at `open`,
    // when they read as type arguments as postfix_type_arguments reads them
    // (a '(', '.' or ';' follows the closing '>'), or else `open` itself.
    std::size_t after_type_arguments(std::size_t open) const {
        if (open == 0 || tokens_[open - 1].kind != TokenKind::Identifier) return open;
        std::size_t angles = 0;
        for (auto i = open; i < tokens_.size() && tokens_[i].kind != TokenKind::End; ++i) {
            const auto& token = tokens_[i];
            if (token.kind != TokenKind::Symbol) continue;
            const auto& text = token.text;
            if (text == "<") {
                ++angles;
            } else if (text == ">" || text == ">>") {
                const std::size_t closed = text == ">" ? 1 : 2;
                if (closed > angles) return open;
                angles -= closed;
                if (angles > 0) continue;
                const auto next = i + 1;
                const bool call = next < tokens_.size() && tokens_[next].kind == TokenKind::Symbol &&
                                  (tokens_[next].text == "(" || tokens_[next].text == "." ||
                                   tokens_[next].text == ";");
                return call ? next : open;
            } else if (text == ";" || text == "=" || text == "{" || text == "}") {
                return open;
            }
        }
        return open;
    }

    // Whether the declaration whose names end at the token `from` has more
    // than one value: a ',' at depth 0 after its '=' and before its ';'. A
    // ',' between a call's type arguments is at a greater depth.
    bool listed_values(std::size_t from) const {
        std::size_t depth = 0;
        bool value = false;
        for (auto i = from; i < tokens_.size() && tokens_[i].kind != TokenKind::End; ++i) {
            const auto& token = tokens_[i];
            if (token.kind != TokenKind::Symbol) continue;
            const auto& text = token.text;
            if (text == "<" && value) {
                if (const auto next = after_type_arguments(i); next != i) {
                    i = next - 1;
                    continue;
                }
            }
            if (text == "(" || text == "[" || text == "{") {
                ++depth;
            } else if (text == ")" || text == "]" || text == "}") {
                if (depth == 0) return false;
                --depth;
            } else if (depth == 0 && text == ";") {
                return false;
            } else if (depth == 0 && text == "=") {
                value = true;
            } else if (depth == 0 && value && text == ",") {
                return true;
            }
        }
        return false;
    }

    // `static scope { ... }` (Modules.md, Startup blocks). `scope` after
    // `static` is a contextual word; `static let` and every other use of
    // either word keep their meaning.
    bool at_startup_block() const {
        return at("static") && cursor_ + 1 < tokens_.size() &&
               tokens_[cursor_ + 1].kind == TokenKind::Identifier && tokens_[cursor_ + 1].text == "scope";
    }

    static Diagnostic misplaced_startup_block(const Span& keyword) {
        return Diagnostic(keyword, "a startup block is written at file or module level").with_code("E0218")
            .label("not at file or module level")
            .help("move it to the top level of the file or into a module, or call a function from a file-level "
                  "block");
    }

    // Skips one balanced group that starts at the current '(' or '{'.
    void skip_group() {
        std::size_t depth = 0;
        while (!at_end()) {
            const auto& text = current().text;
            if (current().kind == TokenKind::Symbol && (text == "(" || text == "[" || text == "{")) ++depth;
            else if (current().kind == TokenKind::Symbol && (text == ")" || text == "]" || text == "}")) --depth;
            advance();
            if (depth == 0) return;
        }
    }

    // A Block with `startup` set. A malformed block is recorded as E0217,
    // and the parse goes on after the group the block would have been:
    // a parenthesized group and a braced body, or a ';'.
    Statement startup_block() {
        const auto start = cursor_;
        Statement result{};
        result.kind = Statement::Kind::Block;
        result.startup = true;
        advance();
        advance();
        result.keyword = span_from(start);
        if (!at("{")) {
            const auto& next = current();
            const bool later_line = next.kind == TokenKind::End || next.span.line > tokens_[cursor_ - 1].span.line;
            auto error = Diagnostic(later_line && !next_is(0, ";") ? after_previous() : next.span,
                                    "expected '{' after 'static scope'").with_code("E0217")
                .label(next.kind == TokenKind::End ? "expected '{' before the end of the file"
                                                   : "expected '{', " + found_text(next))
                .help("a startup block is 'static scope { ... }'");
            if (at("(")) error.note("a startup block names no scope handle");
            record(error);
            if (at("(")) skip_group();
            if (at("{")) skip_group();
            else match(";");
            result.span = span_from(start);
            return result;
        }
        result.body = block();
        result.span = span_from(start);
        if (at(";")) {
            const auto semicolon = current().span;
            record(Diagnostic(semicolon, "a startup block has no ';' after its '}'").with_code("E0217")
                       .label("remove this ';'")
                       .suggest("remove the ';'", semicolon, "", Applicability::MachineApplicable));
            advance();
        }
        return result;
    }

    // A startup block among the members of `owner`: kept for a module, and
    // E0218 in a class, an interface or an enum. False when none is next.
    bool startup_member(Declaration& owner) {
        if (!at_startup_block()) return false;
        auto block = startup_block();
        if (owner.kind == Declaration::Kind::Module && block_depth_ == 0) owner.startup_blocks.push_back(std::move(block));
        else record(misplaced_startup_block(block.keyword));
        return true;
    }

    // A '|' clause at the head of a body: the class hook clause that was
    // removed in 0.3.1, `| get: ...;` or `| set: ...;`, possibly after tags
    // or `export`. Each is E0295 with no fix and is skipped through its ';'.
    // `kind` names what the body belongs to, such as "a class".
    bool at_hook_clause() const {
        if (at("|")) return true;
        if (at("export")) return next_is(1, "|");
        if (!at_tag_sigil()) return false;
        auto i = cursor_;
        const auto skip = [&](std::string_view open, std::string_view close) {
            std::size_t depth = 0;
            for (; i < tokens_.size() && tokens_[i].kind != TokenKind::End; ++i) {
                if (tokens_[i].kind != TokenKind::Symbol) continue;
                if (tokens_[i].text == open) ++depth;
                else if (tokens_[i].text == close && --depth == 0) {
                    ++i;
                    return;
                }
            }
        };
        while (at_tag_sigil(i - cursor_)) {
            ++i;
            if (i < tokens_.size() && tokens_[i].kind == TokenKind::Symbol && tokens_[i].text == "[") {
                skip("[", "]");
                continue;
            }
            if (i >= tokens_.size() || tokens_[i].kind != TokenKind::Identifier) return false;
            ++i;
            if (i < tokens_.size() && tokens_[i].kind == TokenKind::Symbol && tokens_[i].text == "(") skip("(", ")");
        }
        return i < tokens_.size() && tokens_[i].kind == TokenKind::Symbol && tokens_[i].text == "|";
    }

    // The body of a class, interface, module or record, `( member* )`,
    // from its '(' (Types.md, Classes). `kind` names the declaration in
    // the removed hook clauses' error, such as "a record".
    void declaration_body(Declaration& result, const char* kind) {
        expect("(");
        const auto open = cursor_ - 1;
        const ClassBody class_body(*this);
        removed_hook_clauses(kind);
        // Set when a member's error reached the end of the file.
        bool member_failed_at_end = false;
        bool member_failed = false;
        std::size_t convert_members = 0;
        while (!at_end() && !at(")")) {
            const auto member_start = cursor_;
            if (startup_member(result)) continue;
            Declaration member;
            try {
                record_member_ = kind && std::string_view(kind) == "a record";
                if (at_contextual("comptime") && !comptime_binding()) {
                    member.kind = Declaration::Kind::Binding;
                    member.comptime_statement = member.comptime = member.constant = true;
                    member.introducer = advance().span;
                    member.name = "$check" + std::to_string(member_start);
                    member.static_member = result.kind == Declaration::Kind::Class;
                    member.initializer = expression();
                    expect(";");
                    member.span = span_from(member_start);
                } else {
                    member = tagged_declaration(result.kind);
                }
            } catch (const Diagnostic& error) {
                record_member_ = false;
                recover(error, member_start);
                skip_accessor_clauses();
                member_failed_at_end = at_end();
                member_failed = true;
                continue;
            }
            if (!took_retired_cast(member, member_start) && member.name == "convert") ++convert_members;
            result.members.push_back(std::move(member));
        }
        report_retired_casts(result, open, convert_members, member_failed);
        // Edge case 143 (docs/design/Records030.md): a member whose
        // error ran to the end of the file has reported it; the body
        // keeps its other members, as a record does (edge case 141).
        // A body around such a member, or around such a record,
        // stops in the same way.
        if ((member_failed_at_end || unfinished_at_end_) && at_end())
            unfinished_at_end_ = true;
        else
            expect(")");
    }

    void removed_hook_clauses(const char* kind) {
        while (at_hook_clause()) {
            const auto start = cursor_;
            advance();
            skip_bar_clause();
            record(Diagnostic(span_from(start), "class hook clauses were removed").with_code("E0295")
                       .label(std::string("a class hook clause at the head of ") + kind)
                       .note("a class has no hook clauses; accessor clauses after a member are unchanged")
                       .help("for a hook that rejected nil, declare the reference with a non-optional type; "
                             "call a transforming hook's code where the value is read or stored"));
        }
    }

    // After an error in a clause: skips to its ';', or to the ')' or '}'
    // that closes the enclosing body, which is left for the caller.
    void skip_bar_clause() {
        std::size_t depth = 0;
        while (!at_end()) {
            const auto& token = current();
            if (token.kind == TokenKind::Symbol) {
                const auto& text = token.text;
                if (text == "(" || text == "[" || text == "{") {
                    ++depth;
                } else if (text == ")" || text == "]" || text == "}") {
                    if (depth == 0) return;
                    --depth;
                } else if (text == ";" && depth == 0) {
                    advance();
                    return;
                }
            }
            advance();
        }
    }

    // Accessor clauses after a member's ';' (Types.md, Accessors). No member
    // begins with '|', so the position is unambiguous, and `get`, `set`, and
    // `value` stay ordinary identifiers everywhere else. Lowering checks
    // which members may have them.
    void accessor_clauses(Declaration& member, Declaration::Kind owner = Declaration::Kind::Class) {
        while (at("|")) {
            if (at_law_attachment()) {
                misplaced_law_attachment();
                continue;
            }
            const auto start = cursor_;
            advance();
            AccessorClause clause;
            // The dispatch words before the clause's word, `override` and
            // `virtual`, in any order (Polymorphism.md, Virtual accessors).
            while (at("override") || at_contextual("virtual")) {
                const auto& word = advance();
                clause.dispatch_words.emplace_back(word.text, word.span);
                if (clause.dispatch == AccessorClause::Dispatch::None)
                    clause.dispatch = word.text == "virtual" ? AccessorClause::Dispatch::Virtual
                                                             : AccessorClause::Dispatch::Override;
            }
            const auto& keyword = current();
            if (keyword.kind != TokenKind::Identifier || (keyword.text != "get" && keyword.text != "set"))
                throw Diagnostic(keyword.span, "expected 'get' or 'set' after '|'").with_code("E0202")
                    .label(keyword.kind == TokenKind::End ? "expected 'get' or 'set' before the end of the file"
                                                          : "expected 'get' or 'set', " + found_text(keyword))
                    .help("an accessor clause is '| get: <expression>;' or '| set: <statement>;'");
            advance();
            clause.setter = keyword.text == "set";
            clause.keyword = keyword.span;
            // `.virtual` and `.override` (parser_records.inc), and the
            // bodyless clause of an interface property.
            if (accessor_clause_form(clause, owner)) {
                clause.span = span_from(start);
                member.accessors.push_back(std::move(clause));
                continue;
            }
            expect(":");
            if (at("{")) {
                clause.block = true;
                clause.body = block();
                if (!at(";")) missing_semicolon("an accessor clause ends with ';', including one whose body is a block");
                expect(";");
            } else if (clause.setter) {
                const auto statement_start = cursor_;
                auto body = simple_statement();
                body.span = span_from(statement_start);
                clause.body.push_back(std::move(body));
                expect(";");
            } else {
                clause.expression = expression();
                expect(";");
            }
            clause.span = span_from(start);
            member.accessors.push_back(std::move(clause));
        }
    }

    // After an error in a member, skips the accessor clauses that follow it,
    // each through its ';', so that they are not read as members of their own.
    void skip_accessor_clauses() {
        while (at("|")) {
            advance();
            std::size_t depth = 0;
            while (!at_end()) {
                const auto& token = current();
                if (token.kind == TokenKind::Symbol) {
                    const auto& text = token.text;
                    if (text == "(" || text == "[" || text == "{") {
                        ++depth;
                    } else if (text == ")" || text == "]" || text == "}") {
                        if (depth == 0) return;
                        --depth;
                    } else if (text == ";" && depth == 0) {
                        advance();
                        break;
                    }
                }
                advance();
            }
        }
    }

#include "parser_records.inc"
#include "parser_laws.inc"

    static void definition_has_no_annotation(const Declaration& declaration) {
        if (declaration.type) {
            throw Diagnostic(declaration.type->span, "a definition cannot have a binding type annotation")
                .with_code("E0208");
        }
    }

    // A branch of an `if` statement. `if` at the start of a statement begins
    // the statement, never an `if` expression, so `if (c) f() else g();`
    // is the expected-'{' error with a help that names both forms.
    std::vector<Statement> if_statement_block() {
        if (!at("{")) {
            try {
                expect("{");
            } catch (Diagnostic& error) {
                error.help("an 'if' that begins a statement takes blocks, as in 'if (c) { f(); } else { g(); }'; "
                           "the 'if' expression 'if (c) a else b' stands where a value is expected");
                throw;
            }
        }
        return block();
    }

    std::vector<Statement> block() {
        expect("{");
        ++block_depth_;
        std::vector<Statement> result;
        while (!at_end() && !at("}")) {
            const auto start = cursor_;
            try {
                result.push_back(statement());
                result.back().in_block = true;
            } catch (const Diagnostic& error) {
                recover(error, start);
            }
        }
        expect("}");
        --block_depth_;
        return result;
    }

    Expr condition(std::string_view keyword = {}) {
        expect("(");
        try {
            auto result = expression();
            expect(")");
            return result;
        } catch (const Diagnostic&) {
            misplaced_narrowing(keyword);
        }
    }

    // The condition of an `if`, where narrowings may stand
    // (docs/design/Expressions030.md, Narrowing).
    Expr if_condition(Statement& result_statement) {
        expect("(");
        // An initializer is declared 'let' or 'const', as a 'for' loop's is
        // (CoreLanguage.md, Control flow); a 'last' name would be assigned
        // later, which an initializer has no room for.
        const bool last = at_last_declaration() || at_last_destructuring();
        if (last)
            record(Diagnostic(current().span, "an 'if' initializer cannot be declared 'last'").with_code("E0202")
                       .label("'last' declares a name that is assigned later")
                       .help("declare it 'let', or 'const' if it is not assigned again"));
        if (last || at("let") || at("const") || at_tag_sigil()) {
            struct RestoreDepth {
                unsigned& depth;
                ~RestoreDepth() { --depth; }
            } restore{block_depth_};
            ++block_depth_;
            result_statement.initializer.push_back(statement(true));
        }
        const auto saved_root = std::exchange(narrowing_root_, cursor_);
        const auto saved_next = std::exchange(narrowing_next_, true);
        std::optional<Expr> result;
        try {
            result = expression();
        } catch (const Diagnostic&) {
            narrowing_root_ = saved_root;
            narrowing_next_ = saved_next;
            misplaced_narrowing("if");
        }
        narrowing_root_ = saved_root;
        narrowing_next_ = saved_next;
        check_narrowings(*result, result_statement);
        try {
            expect(")");
        } catch (const Diagnostic&) {
            misplaced_narrowing("if");
        }
        return std::move(*result);
    }

    // Called while a condition's parse error propagates: when it failed at a
    // ':' directly after `is name` or `is not name`, the source meant a
    // narrowing where none may stand, and the error is E0265. Otherwise the
    // error propagates unchanged.
    [[noreturn]] void misplaced_narrowing(std::string_view keyword) const {
        if (!keyword.empty() && at(":") && cursor_ >= 2 && tokens_[cursor_ - 1].kind == TokenKind::Identifier) {
            const auto& before = tokens_[cursor_ - 2];
            const bool test = before.kind == TokenKind::Keyword &&
                (before.text == "is" || (before.text == "not" && cursor_ >= 3 &&
                                         tokens_[cursor_ - 3].kind == TokenKind::Keyword &&
                                         tokens_[cursor_ - 3].text == "is"));
            if (test) throw misplaced_narrowing(tokens_[cursor_ - 1].span, tokens_[cursor_ - 1].text, keyword);
        }
        throw;
    }

    static Diagnostic misplaced_narrowing(const Span& name, const std::string& binding, std::string_view keyword) {
        auto error = Diagnostic(name, "a narrowing binding is allowed only in the condition of an 'if'")
            .with_code("E0265").label("'" + binding + "' cannot be bound here");
        if (keyword == "if") {
            error.note("a narrowing 'x is " + binding + ": T' must be the whole condition, or an operand of the "
                       "'&&' chain that is the whole condition, outside parentheses");
            error.help("move the narrowing to the top level of the condition, or test with 'is' here and "
                       "narrow in an 'if' inside");
        } else if (keyword == "unless") {
            error.note("the condition of 'unless' takes no narrowing binding");
            error.help("write the guard as an 'if' that leaves, which binds the name after it, as in "
                       "'if (x !is " + binding + ": T) { return v; }'");
        } else {
            error.note("the condition of '" + std::string(keyword) + "' takes no narrowing binding");
            error.help("test with 'is' in the condition and narrow with an 'if' inside the loop, as in "
                       "'if (x is " + binding + ": T) { ... }'");
        }
        return error;
    }

    // Each narrowing must be a conjunct root of the condition; `!is` only
    // the whole condition. Records the bound names on the statement.
    void check_narrowings(const Expr& condition, Statement& statement) const {
        std::vector<const Expr*> conjuncts;
        const Expr* chain = &condition;
        while (chain->kind == Expr::Kind::Binary && chain->text == "&&") {
            conjuncts.push_back(&chain->operands[1]);
            chain = &chain->operands[0];
        }
        conjuncts.push_back(chain);
        std::reverse(conjuncts.begin(), conjuncts.end());
        std::vector<const Expr*> allowed;
        for (const auto* conjunct : conjuncts) {
            if (conjunct->kind == Expr::Kind::TypeTest && conjunct->narrowing) {
                allowed.push_back(conjunct);
            } else if (conjunct->kind == Expr::Kind::Unary && conjunct->is_not &&
                       conjunct->operands.front().narrowing) {
                const auto& test = conjunct->operands.front();
                if (conjuncts.size() > 1)
                    throw Diagnostic(*conjunct->operator_span, "a '!is' narrowing inside an '&&' chain")
                        .with_code("E0266").label("'" + test.binding + "' would be bound when the chain is false")
                        .note("when the chain is false, any of its conjuncts may be the false one, so nothing "
                              "proves that the type test failed")
                        .help("make 'x !is " + test.binding + ": T' the whole condition, or test with 'is' and "
                              "bind in the true branch");
                allowed.push_back(&test);
                statement.negated_narrowing = true;
            }
        }
        const std::function<void(const Expr&)> visit = [&](const Expr& expr) {
            if (expr.narrowing && std::ranges::find(allowed, &expr) == allowed.end())
                throw misplaced_narrowing(*expr.narrowing, expr.binding, "if");
            for (const auto& operand : expr.operands) visit(operand);
        };
        visit(condition);
        for (const auto* test : allowed)
            statement.bindings.push_back({TokenKind::Identifier, test->binding, *test->narrowing});
        statement.constant_bindings = !allowed.empty();
    }

    Statement statement(bool let_initializer = false) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        Statement result{};
        if (at_startup_block()) {
            result = startup_block();
            if (block_depth_ > 0) record(misplaced_startup_block(result.keyword));
            return result;
        }
        if (at_tag_sigil()) {
            result.kind = Statement::Kind::Binding;
            result.declaration = std::make_unique<Declaration>(tagged_declaration(std::nullopt, let_initializer));
            result.span = result.declaration->span;
            return result;
        }

        if (at_contextual("comptime") && !comptime_binding()) {
            const auto word = advance().span;
            if (at("if") || at("for") || at("match")) {
                result = statement();
            } else {
                result.kind = Statement::Kind::Expression;
                result.expressions.push_back(expression());
                expect(";");
            }
            result.comptime = word;
            result.span = span_from(start);
            return result;
        }
        if (at_multiple_declaration()) {
            multiple_declaration(result);
        } else if ((at("let") || at("const")) && (next_is(1, "[") || next_is(1, "("))) {
            result.kind = Statement::Kind::Destructure;
            result.documentation = current().documentation;
            result.constant_bindings = match("const");
            if (!result.constant_bindings) expect("let");
            // `let (a, b) = ...` (Types.md, Tuples), and the retired `let [a, b]`
            // (E0276).
            const auto close = at("(") ? ")" : "]";
            const auto open = cursor_;
            advance();
            do {
                result.bindings.push_back(declared_name());
            } while (match(",") && !at(close));
            expect(close);
            const auto names_end = cursor_;
            const bool brackets = std::string_view(close) == "]";
            if (brackets)
                retired_brackets(open, result.bindings.size(), "a destructuring",
                                 result.constant_bindings ? "'const (a, b)'" : "'let (a, b)'");
            destructure_tail(result);
            if (result.expressions.size() > 1) retired_listed_destructuring(result, open, names_end, brackets);
        } else if (at_last_destructuring()) {
            last_listed_destructuring(result);
        } else if (at_declaration()) {
            result.kind = Statement::Kind::Binding;
            result.declaration = std::make_unique<Declaration>(declaration());
        } else if (at("{")) {
            result.kind = Statement::Kind::Block;
            result.body = block();
        } else if (match("if")) {
            result.kind = Statement::Kind::If;
            result.expressions.push_back(if_condition(result));
            result.body = if_statement_block();
            if (match("else")) {
                if (at("if") || (at_contextual("comptime") && next_keyword(1, "if"))) {
                    result.alternative.push_back(statement());
                } else {
                    result.alternative = if_statement_block();
                }
            }
        } else if (match("match")) {
            result = parse_match(false, start);
        } else if (match("while")) {
            result.kind = Statement::Kind::While;
            result.expressions.push_back(condition("while"));
            result.body = block();
        } else if (at_contextual("loop") && next_is(1, "{")) {
            // `loop { ... }` repeats its block until a `break`, a `return`
            // or a trap: the node a bare `do { ... }` builds, with the word
            // as its keyword. A `while` after its block begins a statement.
            result.kind = Statement::Kind::Do;
            result.keyword = advance().span;
            result.body = block();
        } else if (at("do")) {
            const auto word = advance().span;
            result.kind = Statement::Kind::Do;
            result.body = block();
            if (match("while")) {
                result.expressions.push_back(condition("do"));
                expect(";");
            } else {
                retired_bare_do(word);
            }
        } else if (match("for")) {
            result = for_statement();
        } else if (at_scope_statement()) {
            result.kind = Statement::Kind::Scope;
            result.keyword = advance().span;
            if (match("(")) {
                result.bindings.push_back(declared_name());
                expect(")");
            }
            result.body = block();
        } else if (at_defer_statement()) {
            result = defer_statement();
        } else if (at_using_statement()) {
            result = using_statement();
        } else if (at_contextual("yield") && in_generator_body()) {
            result = yield_statement();
        } else if (at_yield_outside_generator()) {
            throw yield_outside_generator();
        } else if (at_contextual("select") && next_is(1, "{")) {
            result.kind = Statement::Kind::Select;
            result.keyword = advance().span;
            expect("{");
            while (!at_end() && !at("}")) {
                result.select_arms.push_back(select_arm());
                if (!match(",")) break;
            }
            expect("}");
        } else {
            // `scope (a, b) {` and `scope () {` are not scope statements, so
            // they read as a call followed by a block. Say what a scope
            // takes instead of asking for a semicolon.
            const bool scope_call = at_contextual("scope") && next_is(1, "(");
            const auto parenthesis = scope_call ? tokens_[cursor_ + 1].span : Span{};
            result = simple_statement();
            if (scope_call && at("{") && result.kind == Statement::Kind::Expression &&
                result.expressions.front().kind == Expr::Kind::Call) {
                throw Diagnostic(parenthesis, "a scope statement names one scope or none: scope (name) { } or scope { }")
                    .with_code("E0211");
            }
            expect(";");
        }
        result.span = span_from(start);
        return result;
    }

    // After the names of a destructuring declaration (Types.md, Tuples):
    //   let (a, b) = tuple;
    //   let (a, b): (A, B) = tuple;
    // and the retired listed form, one value per name (E0224):
    //   let (a, b) = x, y;            let (a, b): (A, B) = x, y;
    void destructure_tail(Statement& result) {
        if (match(":")) {
            result.binding_type = type();
            if (result.binding_type->name != "[tuple]" || !result.binding_type->suffixes.empty() ||
                result.binding_type->reference) {
                const auto names = result.bindings.size();
                throw Diagnostic(result.binding_type->span, "a destructuring annotation must be a tuple type")
                    .with_code("E0437")
                    .label("expected a tuple type with " + std::to_string(names) + " element" +
                           (names == 1 ? "" : "s"))
                    .help("write one type per name in parentheses, as in 'let (a, b): (int, string) = ...'");
            }
        }
        expect("=");
        do {
            result.expressions.push_back(expression());
        } while (match(","));
        expect(";");
    }

    // The retired listed destructuring `let (a, b) = x, y;` (E0224), whose
    // names in parentheses run from the token `open` to the one before
    // `names_end`. It recovers to the multiple declaration `let a, b = x,
    // y;`, the node that form builds, with the annotation's elements as the
    // names' types. The fix removes the parentheses and writes each element
    // after its name, one type for a run of names whose elements are written
    // alike (`let (a, b): (int, int)` is `let a, b: int`; never an anonymous
    // class, each of which is a type of its own). It declines where
    // that would drop a comment, where the annotation's count differs from
    // the names' (E0436), and after square brackets, whose own fix (E0276)
    // writes those same tokens.
    void retired_listed_destructuring(Statement& result, std::size_t open, std::size_t names_end, bool brackets) {
        const auto& close = tokens_[names_end - 1].span;
        const auto introducer = result.constant_bindings ? std::string("const") : std::string("let");
        auto error = Diagnostic(span_between(tokens_[open].span, close),
                                "a destructuring with one value per name is retired; write '" + introducer +
                                    " a, b = x, y;'")
            .with_code("E0224")
            .label("names in parentheses take a single tuple")
            .note("a multiple declaration lists its names without parentheses and gives them one value each");
        std::vector<DiagnosticEdit> edits;
        if (const auto declined = listed_fix(result, open, names_end, brackets, edits)) {
            error.help("write the names without parentheses, as in '" + introducer + " a, b = x, y;' (" + *declined +
                       ")");
        } else {
            error.suggest("write the names without parentheses", std::move(edits), Applicability::MachineApplicable);
        }
        record(error);
        listed_recovery(result);
    }

    // `last (a, b) = x, y;` (E0536): with one value per name, the fix
    // writes the multiple declaration `last a, b = x, y;`, as E0224's does
    // for `let`, and the statement recovers to it. With a single value
    // there is nothing to recover to.
    void last_listed_destructuring(Statement& result) {
        auto error = last_destructuring();
        const auto open = cursor_ + 1;
        const bool brackets = tokens_[open].text == "[";
        const auto closing = brackets ? "]" : ")";
        auto close = open;
        while (close + 1 < tokens_.size() && tokens_[close].text != closing) ++close;
        if (!listed_values(close + 1)) throw error;
        result.kind = Statement::Kind::Destructure;
        result.documentation = current().documentation;
        result.constant_bindings = result.last_bindings = true;
        advance();
        advance();
        do {
            result.bindings.push_back(declared_name());
        } while (match(",") && !at(closing));
        expect(closing);
        const auto names_end = cursor_;
        destructure_tail(result);
        std::vector<DiagnosticEdit> edits;
        if (const auto declined = listed_fix(result, open, names_end, brackets, edits)) {
            error.help("declare the names without parentheses, as in 'last a, b = x, y;' (" + *declined + ")");
        } else {
            error.suggest("declare the names without parentheses", std::move(edits), Applicability::MachineApplicable);
        }
        record(error);
        listed_recovery(result);
    }

    // The edits that write the names of a destructuring with one value per
    // name, whose names in parentheses run from the token `open` to the one
    // before `names_end`, as a multiple declaration; or why there are none.
    std::optional<std::string> listed_fix(const Statement& result, std::size_t open, std::size_t names_end,
                                          bool brackets, std::vector<DiagnosticEdit>& edits) const {
        const auto& names = result.bindings;
        const auto& close = tokens_[names_end - 1].span;
        const auto* annotation = result.binding_type ? &*result.binding_type : nullptr;
        const bool counted = !annotation || annotation->arguments.size() == names.size();
        const auto end = [](const Span& span) { return span.offset + span.length; };
        const auto between = [&](const Span& from, std::size_t to) {
            return Span{from.file, from.line, from.column + from.length, end(from), to - end(from)};
        };
        const auto commented = [](const std::string& text) { return text.find("//") != std::string::npos; };
        // Blanks and the tokens `allowed` only: no comment is lost.
        const auto plain = [&](const std::optional<std::string>& text, std::string_view allowed) {
            return text && !commented(*text) &&
                   text->find_first_not_of(" \t\r\n" + std::string(allowed)) == std::string::npos;
        };
        // Each anonymous class written is a type of its own, so a run of
        // elements that hold one is not written as one type.
        const auto anonymous = [](const std::string& text) {
            for (auto at = text.find("class"); at != std::string::npos; at = text.find("class", at + 1)) {
                const auto word = [&](std::size_t i) {
                    return std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_';
                };
                if ((at == 0 || !word(at - 1)) && (at + 5 == text.size() || !word(at + 5))) return true;
            }
            return false;
        };
        if (brackets) return "the square brackets are E0276; apply its fix first";
        if (!counted) return "the annotation's count differs from the names'";
        // With another number of values the declaration would still be
        // wrong, with another error (E0201 or E0436).
        if (result.expressions.size() != names.size()) return "the number of values differs from the number of names";
        const auto& first = names.front().span;
        const Span opening{tokens_[open].span.file, tokens_[open].span.line, tokens_[open].span.column,
                           tokens_[open].span.offset, first.offset - tokens_[open].span.offset};
        const auto& last = names.back().span;
        const auto tail_end = annotation ? end(annotation->span) : end(close);
        const auto tail = between(last, tail_end);
        std::vector<std::string> written;
        if (annotation)
            for (const auto& element : annotation->arguments) {
                auto text = source_text(element.span);
                if (!text || commented(*text)) break;
                written.push_back(std::move(*text));
            }
        const auto tail_text = source_text(tail);
        const bool tail_plain = annotation ? tail_text && !commented(*tail_text) : plain(tail_text, ",)");
        if (!plain(source_text(opening), "(") || !tail_plain || (annotation && written.size() != names.size()))
            return "a comment stands where the fix would write";
        edits.push_back({opening, ""});
        for (std::size_t i = 0; i + 1 < names.size(); ++i)
            if (annotation && (written[i] != written[i + 1] || anonymous(written[i])))
                edits.push_back({Span{names[i].span.file, names[i].span.line,
                                      names[i].span.column + names[i].span.length, end(names[i].span), 0},
                                 ": " + written[i]});
        edits.push_back({tail, annotation ? ": " + written.back() : ""});
        return std::nullopt;
    }

    // A destructuring with one value per name recovers to the multiple
    // declaration its fix writes, with the annotation's elements as the
    // names' types.
    static void listed_recovery(Statement& result) {
        result.listed_names = true;
        const auto* annotation = result.binding_type ? &*result.binding_type : nullptr;
        if (annotation && annotation->arguments.size() != result.bindings.size()) return;
        if (annotation)
            for (const auto& element : annotation->arguments) result.binding_types.emplace_back(element);
        else
            result.binding_types.resize(result.bindings.size());
        result.binding_type.reset();
    }

    // The contextual words of Concurrency.md section 4.4 stay identifiers.
    // Each form is recognized only where no expression can begin that way.
    bool at_contextual(std::string_view word) const {
        return current().kind == TokenKind::Identifier && current().text == word;
    }

    bool next_is_word(std::size_t offset, std::string_view word) const {
        if (cursor_ + offset >= tokens_.size()) return false;
        const auto& token = tokens_[cursor_ + offset];
        return token.kind == TokenKind::Identifier && token.text == word;
    }

    bool next_is(std::size_t offset, std::string_view symbol) const {
        if (cursor_ + offset >= tokens_.size()) return false;
        const auto& token = tokens_[cursor_ + offset];
        return token.kind == TokenKind::Symbol && token.text == symbol;
    }

#include "parser_lifetime.inc"

    bool at_scope_statement() const {
        if (!at_contextual("scope")) return false;
        if (next_is(1, "{")) return true;
        return next_is(1, "(") && cursor_ + 2 < tokens_.size() &&
               tokens_[cursor_ + 2].kind == TokenKind::Identifier && next_is(3, ")") && next_is(4, "{");
    }

    SelectArm select_arm() {
        const auto start = cursor_;
        SelectArm arm;
        if (current().kind == TokenKind::Identifier && current().text == "_" && next_is(1, "=>")) {
            advance();
        } else {
            if (at("let") || at("const")) {
                arm.constant_binding = advance().text == "const";
                arm.binding = declared_name();
                expect("=");
            }
            arm.operation = expression();
        }
        expect("=>");
        arm.body = block();
        arm.span = span_from(start);
        return arm;
    }

    Statement parse_match(bool produces_value, std::size_t start) {
        Statement result{};
        result.kind = Statement::Kind::Match;
        // The retired `match.is (subject)` (E0299): `match` directly
        // followed by `.` and `is`, read as `match (subject)`, whose arms
        // take every pattern `match.is` took, with the same meaning.
        if (at(".") && next_is_keyword(1, "is")) retired_match_is(start);
        // `match (a, b) { ... }`: a comma directly inside the subject's
        // parentheses makes the subject a tuple (Types.md, Tuples).
        const auto open = cursor_;
        expect("(");
        if (at(")")) throw empty_parentheses(open, "a value");
        try {
            auto subject = expression();
            if (match(",")) {
                subject = tuple_expression(open, std::move(subject));
            } else {
                expect(")");
            }
            result.expressions.push_back(std::move(subject));
        } catch (const Diagnostic&) {
            misplaced_narrowing({});
        }
        expect("{");
        while (!at("}")) {
            result.arms.push_back(match_arm(produces_value));
            if (!match(",")) break;
        }
        expect("}");
        result.span = span_from(start);
        return result;
    }

    // `match.is` after the `match` at token `start`, with the parser at its
    // `.` (E0299): reported, and both tokens skipped. The fix removes them.
    void retired_match_is(std::size_t start) {
        const auto keyword = tokens_[start].span;
        auto removed = current().span;
        if (removed.line == keyword.line && removed.offset >= keyword.offset + keyword.length) {
            removed.column = keyword.column + keyword.length;
            removed.offset = keyword.offset + keyword.length;
        }
        advance();
        const auto is = advance().span;
        removed.length = is.offset + is.length - removed.offset;
        auto error = Diagnostic(Span{keyword.file, keyword.line, keyword.column, keyword.offset,
                                     is.offset + is.length - keyword.offset},
                                "'match.is' is retired; write 'match'").with_code("E0299")
            .label("'match' takes type patterns, 'nil' and guards")
            .help("every arm of a 'match.is' keeps its meaning in a 'match'");
        error.suggest("write 'match'", removed, "", Applicability::MachineApplicable);
        record(error);
    }

    MatchArm match_arm(bool produces_value) {
        const auto start = cursor_;
        MatchArm result{};
        auto pattern = std::make_shared<PatternSyntax>(whole_pattern());
        if (match("if")) result.guard = expression();
        flatten_arm(result, *pattern);
        result.pattern = std::move(pattern);
        expect("=>");
        if (produces_value) {
            result.value = expression();
        } else {
            result.body = block();
        }
        result.span = span_from(start);
        return result;
    }

    bool next_is_keyword(std::size_t offset, std::string_view word) const {
        if (cursor_ + offset >= tokens_.size()) return false;
        const auto& token = tokens_[cursor_ + offset];
        return token.kind == TokenKind::Keyword && token.text == word;
    }

    // The whole pattern of a `match` arm (docs/lang/CoreLanguage.md, Match):
    // `_`, `nil`, a literal, a tuple pattern, `name: Type`, `_: Type`, a
    // type, or a name read as a variant, with or without a payload. A single
    // name stays a variant here, as in 0.2; lowering reads it as a type when
    // it names no variant of the matched enum.
    PatternSyntax whole_pattern(bool proof = false) {
        if (proof && (at("true") || at("false"))) return proof_boolean_pattern();
        if (at("[")) return tuple_pattern(proof);
        if (at("(")) return parenthesized_pattern(proof, true);
        if (!proof) {
            if (at("nil")) return nil_pattern();
            if (at_contextual("record") && next_is(1, "{")) return anonymous_record_pattern(proof);
            if (literal_start()) return literal_pattern();
            if (type_start()) return type_pattern();
            if (current().kind == TokenKind::Identifier && next_is(1, ":")) return typed_binding();
        }
        if (current().kind == TokenKind::Identifier && current().text == "_") {
            PatternSyntax result{};
            result.span = advance().span;
            return result;
        }
        if (current().kind != TokenKind::Identifier) unsupported_pattern();
        if (!proof && named_type_start()) return type_pattern();
        return variant_pattern(proof);
    }

    // A payload or element position: `_`, a binding, `name: Type`,
    // `_: Type`, `nil`, a literal, a variant or record pattern (a dotted
    // name, or a name with a payload), a type that cannot be a name, or a
    // tuple pattern. A single unqualified name is a binding; lowering
    // rejects one that names a type (E0499).
    PatternSyntax sub_pattern(bool positional, bool proof) {
        const nesting::Level level(current().span);
        if (proof && (at("true") || at("false"))) return proof_boolean_pattern();
        if (at("[")) return tuple_pattern(proof);
        if (at("(")) return parenthesized_pattern(proof, false);
        if (!proof) {
            if (at("nil")) return nil_pattern();
            if (at_contextual("record") && next_is(1, "{")) return anonymous_record_pattern(proof);
            if (literal_start()) return literal_pattern();
            if (type_start()) return type_pattern();
            if (current().kind == TokenKind::Identifier && next_is(1, ":")) return typed_binding();
        } else if (positional && current().kind == TokenKind::Identifier && next_is(1, ":")) {
            const auto start = cursor_;
            advance();
            advance();
            type();
            throw Diagnostic(span_from(start), "a type pattern is not a proof pattern").with_code("E0231")
                .label("a proof's match names variants and bindings");
        }
        if (current().kind != TokenKind::Identifier) unsupported_pattern();
        if (current().text == "_") {
            PatternSyntax result{};
            result.span = advance().span;
            return result;
        }
        if (!proof && named_type_start()) return type_pattern();
        if (next_is(1, ".") || next_is(1, "(") || next_is(1, "{")) return variant_pattern(proof);
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Binding;
        const auto& name = declared_name();
        result.span = name.span;
        result.name_span = name.span;
        result.name = name.text;
        return result;
    }

    // The first token of a literal pattern: a number, a string, `true`,
    // `false`, or `-` before a number. A new literal kind (a character) is
    // a line here and one in literal_pattern.
    bool literal_start() const {
        const auto& token = current();
        if (token.kind == TokenKind::Integer || token.kind == TokenKind::Float || token.kind == TokenKind::String)
            return true;
        if (at("true") || at("false")) return true;
        if (!at("-") || cursor_ + 1 >= tokens_.size()) return false;
        const auto kind = tokens_[cursor_ + 1].kind;
        return kind == TokenKind::Integer || kind == TokenKind::Float;
    }

    // A type that no pattern name can begin: `class`, `func`, `&`.
    bool type_start() const {
        return at("class") || at("func") || at("&");
    }

    // A name that continues as a type and not as a pattern: `Box<int>`,
    // `int[]`, `Shape?`, or a dotted name followed by one of those.
    bool named_type_start() const {
        auto index = cursor_ + 1;
        while (index + 1 < tokens_.size() && tokens_[index].kind == TokenKind::Symbol && tokens_[index].text == "." &&
               tokens_[index + 1].kind == TokenKind::Identifier)
            index += 2;
        if (index >= tokens_.size() || tokens_[index].kind != TokenKind::Symbol) return false;
        const auto& text = tokens_[index].text;
        if (text == "<" || text == "?") return true;
        return text == "[";
    }

    // A type written as a pattern: it matches a value of that type.
    PatternSyntax type_pattern() {
        const auto start = cursor_;
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Type;
        result.type = type();
        result.span = span_from(start);
        variant_after_type();
        return result;
    }

    // `name: Type` binds the value as a `Type` where it has that type;
    // `_: Type` tests the type and binds nothing.
    PatternSyntax typed_binding() {
        const auto start = cursor_;
        PatternSyntax result{};
        const auto name = declared_name();
        advance();
        if (name.text == "_") {
            result.kind = PatternSyntax::Kind::Type;
        } else {
            result.kind = PatternSyntax::Kind::Binding;
            result.name = name.text;
            result.name_span = name.span;
        }
        result.type = type();
        result.span = span_from(start);
        variant_after_type();
        return result;
    }

    // A payload after a type pattern: a variant pattern is not a type.
    void variant_after_type() const {
        if (at("(") || at("{"))
            throw Diagnostic(current().span, "a type pattern takes no payload").with_code("E0412")
                .label("a type pattern tests the type of the value")
                .help("write a variant with its enum, as in 'Shape.Circle(r)'");
    }

    // A literal: an integer, a character, a string or a Boolean, or an
    // integer negated with `-`. A floating-point literal and a range are E0231.
    PatternSyntax literal_pattern() {
        const auto start = cursor_;
        auto value = unary({});
        if (at("..") || at("..=")) {
            advance();
            if (!at("=>") && !at("if") && !at(",") && !at(")")) unary({});
            throw Diagnostic(span_from(start), "a range pattern is not supported").with_code("E0231")
                .label("range patterns are not part of 0.3.1")
                .help("bind the value and test it in a guard");
        }
        const auto* number = &value;
        if (value.kind == Expr::Kind::Unary && value.text == "-" && value.operands.size() == 1)
            number = &value.operands.front();
        const bool negated = number != &value;
        if (number->kind == Expr::Kind::Float)
            throw Diagnostic(value.span, "a floating-point literal pattern is not supported").with_code("E0231")
                .label("a pattern does not compare floating-point values")
                .help("bind the value and test it in a guard");
        // A character literal is a `char` (Types.md, Characters), never
        // negated.
        const bool literal = !number->grouped &&
            ((number->kind == Expr::Kind::Integer && !(negated && number->character)) ||
             (!negated && (number->kind == Expr::Kind::String || number->kind == Expr::Kind::Boolean)));
        if (!literal)
            throw Diagnostic(value.span, "a literal pattern is an integer, a character, a string or a Boolean")
                .with_code("E0231")
                .label("not a literal pattern")
                .help("bind the value and test it in a guard");
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Literal;
        result.span = span_from(start);
        result.literal = std::make_shared<const Expr>(std::move(value));
        return result;
    }

    // `nil`: the absent value of an optional's outermost layer (Types.md,
    // Optional types).
    PatternSyntax nil_pattern() {
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Nil;
        result.span = advance().span;
        return result;
    }

    PatternSyntax variant_pattern(bool proof) {
        const auto start = cursor_;
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Variant;
        result.name = qualified_name();
        payload_pattern(result, proof);
        result.span = span_from(start);
        return result;
    }

    // `record { name: p, label }`: an anonymous record's destructuring by
    // its fields' names (Types.md, Anonymous records); the braced form only,
    // since an anonymous record's fields have no order.
    PatternSyntax anonymous_record_pattern(bool proof) {
        const auto start = cursor_;
        advance();
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Variant;
        result.anonymous_record = true;
        payload_pattern(result, proof);
        result.span = span_from(start);
        return result;
    }

    // A variant's or record's payload, `(p, q)` or `{ name: p, label }`,
    // when one follows.
    void payload_pattern(PatternSyntax& result, bool proof) {
        const bool positional = match("(");
        result.named = !positional && match("{");
        result.payload = positional || result.named;
        if (result.payload) {
            const auto close = positional ? ")" : "}";
            while (!at(close)) {
                if (result.named) {
                    const auto& field = identifier();
                    result.fields.push_back(field.text);
                    result.field_spans.push_back(field.span);
                    if (match(":")) {
                        result.elements.push_back(sub_pattern(false, proof));
                    } else {
                        // `{ label }` binds the field to its own name.
                        PatternSyntax binding{};
                        binding.kind = PatternSyntax::Kind::Binding;
                        binding.span = field.span;
                        binding.name_span = field.span;
                        binding.name = field.text;
                        binding.shorthand = true;
                        if (field.text == "_") binding.kind = PatternSyntax::Kind::Wildcard;
                        result.elements.push_back(std::move(binding));
                    }
                } else {
                    result.elements.push_back(sub_pattern(true, proof));
                }
                if (!match(",")) break;
            }
            expect(close);
        }
    }

    // The retired `[p, q]` (E0276), read as `(p, q)`.
    PatternSyntax tuple_pattern(bool proof) {
        const auto start = cursor_;
        expect("[");
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Tuple;
        while (!at("]")) {
            result.elements.push_back(sub_pattern(true, proof));
            if (!match(",")) break;
        }
        expect("]");
        result.span = span_from(start);
        retired_brackets(start, result.elements.size(), "a tuple pattern", "'(p, q)'");
        return result;
    }

    // After a '(': whether a ',' stands directly inside it, before the ')'
    // that closes it.
    bool comma_in_parentheses() const {
        if (const auto found = comma_in_parentheses_.find(cursor_); found != comma_in_parentheses_.end())
            return found->second;
        // The brackets open at each point of the scan, innermost last, with
        // whether a ',' stands directly inside each; the '(' before the
        // cursor is the first.
        std::vector<std::pair<std::size_t, bool>> open{{cursor_, false}};
        for (auto index = cursor_; index < tokens_.size() && tokens_[index].kind != TokenKind::End; ++index) {
            const auto& token = tokens_[index];
            if (token.kind != TokenKind::Symbol) continue;
            if (token.text == "(" || token.text == "[" || token.text == "{") {
                open.emplace_back(index + 1, false);
            } else if (token.text == ")" || token.text == "]" || token.text == "}") {
                comma_in_parentheses_[open.back().first] = open.back().second;
                open.pop_back();
                if (open.empty()) break;
            } else if (token.text == ",") {
                open.back().second = true;
            }
        }
        // A bracket left open at the end of the input answers with the ','
        // it has seen, as an unterminated `(a, b` is still a tuple.
        for (const auto& [after, comma] : open) comma_in_parentheses_.try_emplace(after, comma);
        return comma_in_parentheses_.at(cursor_);
    }

    // `(p)` groups a pattern; `(p, q)` and `(p,)` are tuple patterns
    // (Types.md, Tuples). A group reads its pattern as it would be read
    // without the parentheses: a whole pattern in a whole position, where a
    // single name is a variant, and a sub-pattern elsewhere. A tuple's
    // elements are sub-patterns.
    PatternSyntax parenthesized_pattern(bool proof, bool whole) {
        const auto start = cursor_;
        expect("(");
        if (at(")")) throw empty_parentheses(start, "a pattern");
        if (whole && !comma_in_parentheses()) {
            // A group is a level of the pattern, as a sub-pattern is.
            const nesting::Level level(current().span);
            auto group = whole_pattern(proof);
            expect(")");
            return group;
        }
        auto first = sub_pattern(true, proof);
        if (!match(",")) {
            expect(")");
            return first;
        }
        PatternSyntax result{};
        result.kind = PatternSyntax::Kind::Tuple;
        result.elements.push_back(std::move(first));
        while (!at(")")) {
            result.elements.push_back(sub_pattern(true, proof));
            if (!match(",")) break;
        }
        expect(")");
        result.span = span_from(start);
        return result;
    }

    // A rest element or another form that is not a pattern (E0231 for a
    // rest element). The form `...name` is read so that the error covers
    // all of it.
    [[noreturn]] void unsupported_pattern() {
        const auto start = cursor_;
        if (match("...")) {
            if (current().kind == TokenKind::Identifier) advance();
            throw Diagnostic(span_from(start), "a rest pattern is not supported").with_code("E0231")
                .label("rest and list patterns are not part of 0.3.1")
                .help("match a tuple with one sub-pattern per element");
        }
        expected("a pattern");
    }

    // Keeps an arm in the form of 0.2 in that form as well (syntax.hpp,
    // MatchArm), and lists every name a general arm binds.
    static void flatten_arm(MatchArm& arm, const PatternSyntax& pattern) {
        using Kind = PatternSyntax::Kind;
        const auto simple_element = [](const PatternSyntax& element) {
            return element.kind == Kind::Wildcard || (element.kind == Kind::Binding && !element.type);
        };
        arm.general = arm.guard.has_value() || (pattern.kind != Kind::Variant && pattern.kind != Kind::Wildcard) ||
                      !std::ranges::all_of(pattern.elements, simple_element);
        arm.variant = pattern.kind == Kind::Variant ? pattern.name : pattern.kind == Kind::Wildcard ? "_" : "";
        if (!arm.general) {
            arm.named = pattern.named;
            arm.fields = pattern.fields;
            for (const auto& element : pattern.elements)
                arm.bindings.push_back(Token{TokenKind::Identifier, element.kind == Kind::Wildcard ? "_" : element.name,
                                             element.span});
            return;
        }
        const std::function<void(const PatternSyntax&)> collect = [&](const PatternSyntax& item) {
            if (item.kind == Kind::Binding)
                arm.bindings.push_back(Token{TokenKind::Identifier, item.name, item.name_span});
            for (const auto& element : item.elements) collect(element);
        };
        collect(pattern);
    }

    // After `for`. A header of the form `(let name [: Type] in collection)`
    // is a for-each loop; anything else is a three-part loop.
    Statement for_statement() {
        Statement result{};
        expect("(");
        if (at("let") || at("const")) {
            const auto start = cursor_;
            // A header that is not a for-each is read again from `start`,
            // so what this reading recorded (a retired tuple type, E0276)
            // is recorded once, by the reading that is kept.
            const auto recorded = recorded_mark();
            const bool constant = at("const");
            advance();
            if (current().kind == TokenKind::Identifier) {
                auto declaration = std::make_unique<Declaration>();
                declaration->kind = Declaration::Kind::Binding;
                declaration->constant = constant;
                declaration->documentation = tokens_[start].documentation;
                const auto& name = declared_name();
                declaration->name = name.text;
                declaration->name_span = name.span;
                if (match(":")) {
                    declaration->type = type();
                }
                if (match("in")) {
                    declaration->span = span_from(start);
                    result.kind = Statement::Kind::ForEach;
                    result.declaration = std::move(declaration);
                    result.expressions.push_back(expression());
                    expect(")");
                    result.body = block();
                    return result;
                }
            }
            take_recorded(recorded);
            cursor_ = start;
        }
        result.kind = Statement::Kind::For;
        if (at_multiple_declaration()) {
            const auto start = cursor_;
            Statement binding{};
            multiple_declaration(binding);
            binding.span = span_from(start);
            result.initializer.push_back(std::move(binding));
        } else if (at_declaration()) {
            const auto start = cursor_;
            Statement binding{};
            binding.kind = Statement::Kind::Binding;
            binding.declaration = std::make_unique<Declaration>(declaration());
            binding.span = span_from(start);
            result.initializer.push_back(std::move(binding));
        } else if (!match(";")) {
            const auto start = cursor_;
            auto init = simple_statement();
            init.span = span_from(start);
            expect(";");
            result.initializer.push_back(std::move(init));
        }
        if (!at(";")) {
            try {
                result.expressions.push_back(expression());
                expect(";");
            } catch (const Diagnostic&) {
                misplaced_narrowing("for");
            }
        } else {
            expect(";");
        }
        if (!at(")")) {
            const auto start = cursor_;
            auto step = simple_statement();
            step.span = span_from(start);
            result.step.push_back(std::move(step));
        }
        expect(")");
        result.body = block();
        return result;
    }

    // docs/design/Expressions030.md, `..=` as a statement: a statement whose
    // whole expression is `place ..= right` stores `place .. right` into the
    // place. An unparenthesized chain on the right, `s ..= a .. b;`, stays
    // one chain whose operands follow the old value. The operator is kept in
    // `keyword`; lowering checks the destination.
    bool concatenation_statement(Statement& result) {
        auto& top = result.expressions.front();
        if (top.kind != Expr::Kind::Range || top.grouped || top.braced || top.range_inclusive.empty() ||
            !top.range_inclusive.front())
            return false;
        const auto operator_span = top.range_operators.front();
        if (top.step_colon)
            throw Diagnostic(operator_span, "a '..=' statement takes no step").with_code("E0262")
                .label("'..=' as a statement").label(*top.step_colon, "a step is written here")
                .note("'..=' makes an inclusive range, 'start ..= stop : step'; text is appended with "
                      "'place += text;'")
                .help("to make a stepped range, use it as a value: 'let r = start ..= stop : step;'");
        if (const auto* access = optional_access(top.operands.front()))
            throw Diagnostic(*access->operator_span, "malformed optional access: '?.' is not an assignment target")
                .with_code("E0233").label("an optional access gives a value, not a place")
                .help("test the receiver for nil and assign through '.'");
        auto place = std::move(top.operands.front());
        Expr right = std::move(top.operands[1]);
        if (top.operands.size() > 2) {
            auto chain = make_expression(Expr::Kind::Range, right.span);
            chain.chain_fits = top.chain_fits;
            chain.range_operators.assign(top.range_operators.begin() + 1, top.range_operators.end());
            chain.range_inclusive.assign(top.range_inclusive.begin() + 1, top.range_inclusive.end());
            const auto& last = top.operands.back().span;
            chain.span.length = last.offset + last.length - chain.span.offset;
            chain.operands.push_back(std::move(right));
            for (std::size_t i = 2; i < top.operands.size(); ++i) chain.operands.push_back(std::move(top.operands[i]));
            right = std::move(chain);
        }
        result.kind = Statement::Kind::Assignment;
        result.assignment_operator = "..=";
        result.keyword = operator_span;
        result.expressions.clear();
        result.expressions.push_back(std::move(place));
        result.expressions.push_back(std::move(right));
        return true;
    }

    // `x as int? - 1`: after a cast or a type test, a '?' that a token
    // beginning an expression follows is read as the conditional operator's
    // (see optional_suffix()), so a cast to an optional type that an
    // operator, a call or an index continues needs parentheses. When the
    // cast is the whole left operand the help shows them; the edit is not
    // applied by `check --fix`, since an optional is not an operand of
    // arithmetic, a call or an index either.
    bool optional_cast_operand(Diagnostic& error, const Expr& left, const Span& question) const {
        const Expr* cast = &left;
        if (cast->kind == Expr::Kind::Unary && cast->is_not && !cast->operands.empty()) cast = &cast->operands.front();
        if (cast->kind != Expr::Kind::Cast && cast->kind != Expr::Kind::TypeTest) return false;
        if (left.span.offset + left.span.length != question.offset) return false;
        const auto operand = source_text(left.span);
        const std::string word = cast->kind == Expr::Kind::Cast ? "as" : "is";
        error.help("for an optional type after '" + word + "', put the operand in parentheses: '(" +
                   operand.value_or("x " + word + " T") + "?)'");
        if (!operand) return true;
        if (left.grouped) return true;
        const auto end = question.offset + question.length;
        const auto open = source_span(question.file, left.span.offset, 0);
        const auto close = source_span(question.file, end, 0);
        if (open && close)
            error.suggest("put the cast in parentheses", {{*open, "("}, {*close, ")"}}, Applicability::MaybeIncorrect);
        return true;
    }

    // The retired conditional operator `c ? a : b` (E0278). The fix writes
    // `if (` before the condition (`if ` when the condition is already in
    // parentheses), `)` for the '?' and `else` for the ':', and puts an arm
    // that begins with '{' (a braced range) in parentheses, so that it is not
    // a block arm. The ternary and the `if` expression are both the loosest
    // form, so no operand's extent changes. A comment stays where it is.
    void retired_conditional(const Expr& test, const Span& question, const Expr& when_true, const Span& colon,
                             const Expr& when_false) {
        auto error = Diagnostic(question, "the conditional operator is retired; write 'if (c) a else b'")
                         .with_code("E0278").label("retired conditional operator");
        const auto file = SourceMap::global().find(question.file);
        if (!file) {
            record(error);
            return;
        }
        const auto& text = file->text();
        const auto range = [&](std::size_t from, std::size_t to) {
            return source_span(question.file, from, to - from).value_or(question);
        };
        const auto point = [&](std::size_t offset) { return range(offset, offset); };
        const auto blank = [](char c) { return c == ' ' || c == '\t'; };
        std::vector<DiagnosticEdit> edits;
        const bool grouped = test.grouped && text.compare(test.span.offset, 1, "(") == 0;
        edits.push_back({point(test.span.offset), grouped ? "if " : "if ("});
        const auto close = grouped ? std::string() : std::string(")");
        const auto test_end = test.span.offset + test.span.length;
        bool same_line = true;
        for (auto i = test_end; i < question.offset; ++i)
            if (!blank(text[i])) same_line = false;
        if (same_line) {
            const auto after = question.offset + question.length;
            const bool spaced = after >= text.size() || blank(text[after]) || text[after] == '\n' || text[after] == '\r';
            edits.push_back({range(test_end, after), close + (spaced ? "" : " ")});
        } else {
            if (!close.empty()) edits.push_back({point(test_end), close});
            auto end = question.offset + question.length;
            while (end < text.size() && blank(text[end])) ++end;
            if (text.compare(end, 2, "//") == 0 || text.compare(end, 1, "\n") == 0 || text.compare(end, 2, "\r\n") == 0)
                end = question.offset + question.length;
            edits.push_back({range(question.offset, end), ""});
        }
        const bool space_before = colon.offset > 0 && !blank(text[colon.offset - 1]) && text[colon.offset - 1] != '\n';
        const bool space_after = colon.offset + 1 < text.size() && !blank(text[colon.offset + 1]) &&
                                 text[colon.offset + 1] != '\n' && text[colon.offset + 1] != '\r';
        edits.push_back({colon, std::string(space_before ? " " : "") + "else" + (space_after ? " " : "")});
        for (const auto* arm : {&when_true, &when_false}) {
            if (text.compare(arm->span.offset, 1, "{") != 0) continue;
            edits.push_back({point(arm->span.offset), "("});
            edits.push_back({point(arm->span.offset + arm->span.length), ")"});
        }
        std::ranges::sort(edits, {}, [](const DiagnosticEdit& edit) { return edit.span.offset; });
        record(error.suggest("write an 'if' expression", std::move(edits), Applicability::MachineApplicable));
    }

    // A conditional used as a whole statement, `c ? f() : g();`, cannot
    // become an `if` expression, since `if` at the start of a statement
    // begins a statement: E0278's fix writes `if (c) { f(); } else { g(); }`
    // instead, and none when a comment or another conditional lies in the
    // statement.
    void retired_conditional_statement(const Expr& expr) {
        if (expr.kind != Expr::Kind::Conditional || !at(";") || errors_.empty() || stopped_) return;
        auto& last = errors_.back();
        const auto& test = expr.operands[0];
        if (last.code() != "E0278" || last.span.offset < test.span.offset + test.span.length ||
            last.span.offset >= expr.operands[1].span.offset)
            return;
        const auto semicolon = current().span;
        const auto whole = source_span(expr.span.file, expr.span.offset,
                                       semicolon.offset + semicolon.length - expr.span.offset);
        const auto written = whole ? source_text(*whole) : std::nullopt;
        auto condition = source_text(test.span);
        const auto first = source_text(expr.operands[1].span);
        const auto second = source_text(expr.operands[2].span);
        auto error = Diagnostic(last.span, last.what()).with_code("E0278").label("retired conditional operator")
                         .note("a conditional used as a statement becomes an 'if' statement");
        // A conditional nested in this one would leave, once fixed, an arm
        // that begins with 'if' and so a statement in its block: the
        // statement gets no fix, and neither do the conditionals inside it.
        const auto inside = [&](const Diagnostic& other) {
            return &other != &last && other.code() == "E0278" && other.span.file == expr.span.file &&
                   other.span.offset >= expr.span.offset && other.span.offset < semicolon.offset;
        };
        const auto arm_if = [](const Expr& arm) { return arm.kind == Expr::Kind::Conditional && !arm.grouped; };
        const bool nested = arm_if(expr.operands[1]) || arm_if(expr.operands[2]) ||
                            std::ranges::any_of(errors_, inside);
        if (nested)
            for (auto& other : errors_)
                if (inside(other))
                    other = Diagnostic(other.span, other.what()).with_code("E0278").label("retired conditional operator")
                                .note("it is inside a conditional used as a statement, which is written by hand");
        if (!written || !condition || !first || !second || nested || written->find("//") != std::string::npos) {
            last = error.help("write an 'if' statement, as in 'if (c) { f(); } else { g(); }'");
            return;
        }
        if (test.grouped && condition->size() >= 2) condition = condition->substr(1, condition->size() - 2);
        last = error.suggest("write an 'if' statement", *whole,
                             "if (" + *condition + ") { " + *first + "; } else { " + *second + "; }",
                             Applicability::MachineApplicable);
    }

    // `if (c) a else b` (CoreLanguage.md, Conditional values): the
    // Conditional the ternary builds. It stands wherever an expression does
    // but at the start of a statement, where `if` begins an `if` statement.
    // An arm extends as far right as it can, and `else if` nests to the
    // right. The current token is `if`.
    Expr if_expression(std::string_view branch_keyword) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        advance();
        auto test = condition("if");
        return if_expression_arms(start, std::move(test), branch_keyword);
    }

    // The arms of an `if` expression, after its condition.
    Expr if_expression_arms(std::size_t start, Expr test, std::string_view branch_keyword) {
        auto when_true = if_expression_arm(branch_keyword);
        if (!at("else"))
            throw Diagnostic(current().span, "expected 'else' and a second value in an 'if' expression")
                .with_code("E0204").label("expected 'else'")
                .help("an 'if' expression has both arms, as in 'if (c) a else b'; an 'if' without 'else' is a "
                      "statement and stands only at the start of one");
        advance();
        auto when_false = if_expression_arm(branch_keyword);
        auto conditional = make_expression(Expr::Kind::Conditional, span_from(start));
        conditional.operands.push_back(std::move(test));
        conditional.operands.push_back(std::move(when_true));
        conditional.operands.push_back(std::move(when_false));
        return conditional;
    }

    // An arm of an `if` expression. One that begins with '{' would be a
    // block, which needs the lifetime milestone's `yield` (E0289); a braced
    // range is written in parentheses.
    Expr if_expression_arm(std::string_view branch_keyword) {
        if (at("{"))
            throw Diagnostic(current().span, "a block arm of an 'if' expression is not available yet")
                .with_code("E0289").label("an arm is an expression")
                .note("arms written as blocks that yield a value need the lifetime milestone's 'yield'; they are "
                      "specified and pending")
                .help("write the value, or a braced range in parentheses: 'if (c) ({0 .. n}) else ...'");
        return expression(1, true, branch_keyword);
    }

    // docs/lang/CoreLanguage.md, Return forms. `return if (c) a else b;`
    // returns the value of an `if` expression. The retired `return if (c1)
    // -> v1; else if (c2) -> v2; else -> v3;` (E0279) is read to the same
    // Conditional, nested for `else if`, each spanning from its `if`; the
    // `;` after a non-final arm is optional. The current token is `if`.
    // The old form's arrows and the ';' between its arms, for E0279.
    struct RetiredReturnIf {
        std::vector<Span> arrows;
        std::vector<Span> semicolons;
        std::vector<Span> arms;
    };

    Expr return_if(RetiredReturnIf* retired = nullptr) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        RetiredReturnIf own;
        const bool outermost = retired == nullptr;
        if (outermost) retired = &own;
        // An old form that no 'if' expression holds as written (no final
        // 'else', a block arm, an arm without '->') is E0279 without a fix.
        const auto malformed = [&](const std::string& message, const std::string& label) {
            return Diagnostic(current().span, "'return if' with '->' arms is retired; write 'return if (c) a else b;'")
                .with_code("E0279").label(label).note(message)
                .help("an 'if' expression has two arms, as in 'return if (c) a else b;'");
        };
        const auto arm_value = [&] {
            if (at("{"))
                throw malformed("a block arm of an 'if' expression is not available yet: arms written as blocks "
                                "that yield a value need the lifetime milestone's 'yield'", "expected a value");
            if (!at("->"))
                throw malformed("an arm of the retired form begins with '->', and this one does not", "expected '->'");
            retired->arrows.push_back(advance().span);
            auto value = expression();
            retired->arms.push_back(value.span);
            return value;
        };
        advance();
        auto test = condition("if");
        // `return if (c) a else b;` returns the value of an `if` expression.
        if (!at("->")) {
            auto value = if_expression_arms(start, std::move(test), {});
            if (outermost) retired_return_if(own);
            return value;
        }
        auto when_true = arm_value();
        if (at(";")) retired->semicolons.push_back(advance().span);
        if (!at("else"))
            throw malformed("an 'if' expression needs a final 'else'", "expected 'else'");
        advance();
        auto when_false = at("if") && next_is(1, "(") ? return_if(retired) : arm_value();
        auto conditional = make_expression(Expr::Kind::Conditional, span_from(start));
        conditional.operands.push_back(std::move(test));
        conditional.operands.push_back(std::move(when_true));
        conditional.operands.push_back(std::move(when_false));
        if (outermost) retired_return_if(own);
        return conditional;
    }

    // `return if (c) -> a; else -> b;` is E0279: the fix removes each `->`
    // and each `;` between arms, `return if (c) a else b;`, and puts an arm
    // that begins with '{' (a braced range) in parentheses, as E0278's fix
    // does, so that it is not a block arm. A comment stays where it is: an
    // arrow followed by one goes with the blanks before it.
    void retired_return_if(const RetiredReturnIf& retired) {
        if (retired.arrows.empty()) return;
        const auto& first = retired.arrows.front();
        auto error = Diagnostic(first, "'return if' with '->' arms is retired; write 'return if (c) a else b;'")
                         .with_code("E0279").label("retired '->' arm");
        const auto file = SourceMap::global().find(first.file);
        if (!file) {
            record(error);
            return;
        }
        const auto& text = file->text();
        const auto range = [&](std::size_t from, std::size_t to) {
            return source_span(first.file, from, to - from).value_or(first);
        };
        const auto blank = [](char c) { return c == ' ' || c == '\t'; };
        const auto line_end = [&](std::size_t at) {
            return at >= text.size() || text[at] == '\n' || text[at] == '\r' || text.compare(at, 2, "//") == 0;
        };
        std::vector<DiagnosticEdit> edits;
        for (const auto& arrow : retired.arrows) {
            auto from = arrow.offset;
            auto to = arrow.offset + arrow.length;
            auto after = to;
            while (after < text.size() && blank(text[after])) ++after;
            if (line_end(after)) {
                // `(c) -> // why` keeps the comment one blank after `(c)`.
                while (from > 0 && blank(text[from - 1])) --from;
                const bool comment = after < text.size() && text.compare(after, 2, "//") == 0;
                edits.push_back({range(from, after), comment ? " " : ""});
                continue;
            }
            const bool blank_before = arrow.offset > 0 && (blank(text[arrow.offset - 1]) || text[arrow.offset - 1] == '\n');
            edits.push_back({range(from, after), blank_before ? "" : " "});
        }
        for (const auto& semicolon : retired.semicolons) {
            const auto after = semicolon.offset + semicolon.length;
            const bool spaced = after < text.size() && (blank(text[after]) || text[after] == '\n' || text[after] == '\r');
            edits.push_back({semicolon, spaced ? "" : " "});
        }
        for (const auto& arm : retired.arms) {
            if (text.compare(arm.offset, 1, "{") != 0) continue;
            edits.push_back({range(arm.offset, arm.offset), "("});
            const auto end = arm.offset + arm.length;
            // A ';' that touches the arm is replaced; ')' goes before its
            // replacement, so that no two edits begin at one offset.
            const auto touching = std::ranges::find_if(edits, [&](const DiagnosticEdit& edit) {
                return edit.span.offset == end && edit.span.length > 0;
            });
            if (touching != edits.end()) touching->replacement = ")" + touching->replacement;
            else edits.push_back({range(end, end), ")"});
        }
        std::ranges::sort(edits, {}, [](const DiagnosticEdit& edit) { return edit.span.offset; });
        record(error.suggest("write an 'if' expression", std::move(edits), Applicability::MachineApplicable));
    }

    // The retired `return v unless g;` (E0280). The fix writes `return
    // unless (g) v;`, with no added parentheses when `g` is one
    // parenthesised expression. The value and the guard move as they are
    // written, line breaks and comments inside them included; a comment
    // between them, or after the guard, would lose its place, so then the
    // fix declines.
    void retired_return_unless(const Span& word, const Expr& value, const Expr& guard) {
        auto error = Diagnostic(word, "'return v unless g;' is retired; write 'return unless (g) v;'")
                         .with_code("E0280").label("retired guard after the value");
        const auto file = SourceMap::global().find(word.file);
        const auto written_value = source_text(value.span);
        auto written_guard = source_text(guard.span);
        const auto value_end = value.span.offset + value.span.length;
        const auto guard_end = guard.span.offset + guard.span.length;
        const auto whole = source_span(word.file, value.span.offset, guard_end - value.span.offset);
        const bool comment = file && guard.span.offset > value_end &&
                             file->text().substr(value_end, guard.span.offset - value_end).find("//") != std::string::npos;
        if (!file || !whole || !written_value || !written_guard || comment) {
            record(error.help("write the guard first, as in 'return unless (ready) value;'"));
            return;
        }
        const auto guard_text = guard.grouped ? *written_guard : "(" + *written_guard + ")";
        record(error.suggest("write the guard first", *whole, "unless " + guard_text + " " + *written_value,
                             Applicability::MachineApplicable));
    }

    // The `if` a guarded return stands for: `if (!(guard)) { returned }`,
    // whose keyword is the word `unless` and whose negation has no token.
    Statement guarded_return(Statement returned, const Span& guard_word, Expr guard) {
        auto negated = make_expression(Expr::Kind::Unary, guard.span, "!");
        negated.implicit = true;
        negated.operands.push_back(std::move(guard));
        Statement guarded{};
        guarded.kind = Statement::Kind::If;
        guarded.keyword = guard_word;
        guarded.expressions.push_back(std::move(negated));
        guarded.body.push_back(std::move(returned));
        return guarded;
    }

    Statement simple_statement() {
        Statement result{};
        if (match("return")) {
            const auto start = cursor_ - 1;
            result.kind = Statement::Kind::Return;
            // `return unless (c) v;` (CoreLanguage.md, Return forms) is
            // `if (!(c)) { return v; }`: the guard is written and evaluated
            // first. The value, which a `void` function omits, is read after
            // the condition's ')', so `return unless (c) (v);` returns `(v)`.
            // `unless` is reserved: after `return` it begins the guard,
            // except in `return unless;`, where it is the name it may not be
            // and lowering reports E0284 with its rename. The returned
            // statement keeps the word, so that E0406 can show the form.
            if (at_contextual("unless") && !next_is(1, ";")) {
                const auto guard_word = advance().span;
                auto guard = condition("unless");
                if (!at(";")) result.expressions.push_back(expression());
                result.span = span_from(start);
                result.keyword = guard_word;
                return guarded_return(std::move(result), guard_word, std::move(guard));
            }
            if (at("if") && next_is(1, "(")) {
                result.expressions.push_back(return_if());
            } else if (!at(";")) {
                result.expressions.push_back(marked_expression());
            }
            // docs/design/Expressions030.md, Return forms: `unless` directly
            // after `return` begins `return unless (g) v;` (read above).
            // After a complete value it begins the retired
            // `return v unless g;`, recovered as that form (E0280).
            if (!result.expressions.empty() && at_contextual("unless")) {
                result.span = span_from(start);
                const auto guard_word = advance().span;
                auto guard = expression();
                retired_return_unless(guard_word, result.expressions.front(), guard);
                result = guarded_return(std::move(result), guard_word, std::move(guard));
            }
        } else if (match("break")) {
            result.kind = Statement::Kind::Break;
        } else if (match("continue")) {
            result.kind = Statement::Kind::Continue;
        } else if (match("destroy")) {
            result.kind = Statement::Kind::Destroy;
            result.expressions.push_back(expression());
        } else {
            result.kind = Statement::Kind::Expression;
            result.expressions.push_back(expression());
            retired_conditional_statement(result.expressions.front());
            if (concatenation_statement(result)) return result;
            if (at(",")) {
                multiple_assignment(result);
                return result;
            }
            if (at("=") || at("+=") || at("-=") || at("*=") || at("/=") || at("%=") ||
                at("&=") || at("^=") || at("|=") || at("<<=") || at(">>=")) {
                if (const auto* access = optional_access(result.expressions.front()))
                    throw Diagnostic(*access->operator_span, "malformed optional access: '?.' is not an assignment target")
                        .with_code("E0233").label("an optional access gives a value, not a place")
                        .help("test the receiver for nil and assign through '.'");
                result.kind = Statement::Kind::Assignment;
                result.assignment_operator = advance().text;
                // The right side of '=' may begin with '&': the constructor's
                // assignment that binds a reference field takes one.
                result.expressions.push_back(result.assignment_operator == "=" ? marked_expression() : expression());
            }
        }
        return result;
    }

    // After the first place of `a, b = x, y;` (CoreLanguage.md, Multiple
    // assignment): the other places, '=', and the values, one per place or a
    // single tuple, which lowering counts. Only '=' assigns several places.
    void multiple_assignment(Statement& result) {
        result.kind = Statement::Kind::MultipleAssignment;
        while (match(",")) result.expressions.push_back(expression());
        result.targets = result.expressions.size();
        for (const auto& target : result.expressions)
            if (const auto* access = optional_access(target))
                throw Diagnostic(*access->operator_span, "malformed optional access: '?.' is not an assignment target")
                    .with_code("E0233").label("an optional access gives a value, not a place")
                    .help("test the receiver for nil and assign through '.'");
        if (!at("=")) {
            const bool compound = at("+=") || at("-=") || at("*=") || at("/=") || at("%=") || at("&=") ||
                                  at("^=") || at("|=") || at("<<=") || at(">>=") || at("..=");
            auto error = Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                                    compound ? "a multiple assignment takes '=' only"
                                             : "expected '=' after the places of a multiple assignment")
                .with_code("E0202")
                .label(compound ? "'" + current().text + "' updates one place" : "expected '=', " + found_text(current()))
                .label(span_between(result.expressions.front().span, result.expressions.back().span),
                       "these " + std::to_string(result.targets) + " places are assigned together");
            if (compound) error.help("update each place in a statement of its own");
            throw error;
        }
        advance();
        do {
            result.expressions.push_back(marked_expression());
        } while (match(","));
    }

    // Angle brackets remain individual tokens for nested type arguments.
    bool at_shift() const {
        if (!at("<") && !at(">")) {
            return false;
        }
        const auto& next = tokens_[cursor_ + 1];
        return next.text == current().text &&
               next.span.offset == current().span.offset + current().span.length;
    }

    static constexpr int equality_precedence = 3;
    static constexpr int ordering_precedence = 4;

    int precedence() const {
        if (at("||")) return 1;
        if (at("&&")) return 2;
        if (at("==") || at("!=") || at("===") || at("!==")) return equality_precedence;
        if (at_shift()) return 8;
        if (at("<") || at("<=") || at(">") || at(">=")) return ordering_precedence;
        if (at("|")) return 5;
        if (at("^")) return 6;
        if (at("&")) return 7;
        if (at("+") || at("-")) return 9;
        if (at("*") || at("/") || at("%")) return 10;
        return 0;
    }

    // An argument, an initializer, a returned value or the right side of an
    // assignment, which may begin with '&': it marks the place bound as a
    // reference (E0286, E0293). A '&' anywhere else is E0285.
    Expr marked_expression(int minimum_precedence = 1, bool range_step = true, std::string_view branch_keyword = {}) {
        std::optional<Span> mark;
        if (at("&")) mark = advance().span;
        auto result = expression(minimum_precedence, range_step, branch_keyword);
        result.reference_mark = mark;
        result.reference_position = true;
        return result;
    }

    Expr expression(int minimum_precedence = 1, bool range_step = true, std::string_view branch_keyword = {}) {
        const nesting::Level level(current().span);
        const auto start = cursor_;
        return expression_tail(start, cast(branch_keyword), minimum_precedence, range_step, branch_keyword);
    }

    Expr expression_tail(std::size_t start, Expr left, int minimum_precedence, bool range_step = true,
                         std::string_view branch_keyword = {}, bool binary_only = false) {
        while (precedence() >= minimum_precedence) {
            const auto priority = precedence();
            const bool shift = at_shift();
            const auto op_span = current().span;
            auto op = advance().text;
            if (shift) {
                op += advance().text;
            }
            // Each top-level conjunct of an `if` condition may narrow.
            if (op == "&&" && start == narrowing_root_ && minimum_precedence == 1) narrowing_next_ = true;
            auto right = expression(priority + 1, true, branch_keyword);
            // `===` and `!==` form no comparison chain (docs/design/Expressions030.md).
            if (op != "===" && op != "!==" && (priority == equality_precedence || priority == ordering_precedence) &&
                at_comparison_connector(branch_keyword)) {
                left = comparison_chain(start, std::move(op), std::move(left), std::move(right), branch_keyword);
                continue;
            }
            nesting::wrap(op_span);
            auto binary = make_expression(Expr::Kind::Binary, span_from(start), op);
            // The operator of an equality, which its fixes rewrite (E0597) and
            // the equality migration lists.
            if (op == "===" || op == "!==" || op == "==" || op == "!=") binary.operator_span = op_span;
            binary.operands.push_back(std::move(left));
            binary.operands.push_back(std::move(right));
            left = std::move(binary);
        }
        if (binary_only) return left;
        if (minimum_precedence == 1 && at("??")) left = coalesce(start, std::move(left), branch_keyword);
        if (minimum_precedence == 1 && (at("..") || at("..="))) {
            // One node for `a .. b`, `a ..= b` and the chain `a .. b .. c`
            // (docs/design/Expressions030.md); lowering checks the shape.
            nesting::wrap(current().span);
            auto range = make_expression(Expr::Kind::Range, left.span);
            range.operands.push_back(std::move(left));
            while (at("..") || at("..=")) {
                range.range_inclusive.push_back(current().text == "..=");
                range.range_operators.push_back(advance().span);
                range.operands.push_back(range_bound(branch_keyword));
            }
            if (range_step && at(":")) {
                range.step_colon = advance().span;
                range.operands.push_back(range_bound(branch_keyword));
            }
            range.span = span_from(start);
            // Written with '+', a string chain nests one level for each
            // operator, and parentheses around a '??' operand one more; past
            // the limit its fix is declined (E0287, E0809).
            range.chain_fits = nesting::height() + range.range_operators.size() + 8 <= limits::syntax_nesting;
            left = std::move(range);
        }
        if (minimum_precedence == 1 && at("?")) {
            const auto after = tokens_[cursor_ + 1];
            const auto question = current().span;
            nesting::wrap(current().span);
            advance();
            auto when_true = expression(1, false);
            if (!at(":")) {
                try {
                    expect(":");
                } catch (Diagnostic& error) {
                    // `r? - 1` is a conditional (docs/design/Matching030.md).
                    if ((after.kind == TokenKind::Symbol &&
                         (after.text == "-" || after.text == "(" || after.text == "[" || after.text == "{" ||
                          after.text == "++" || after.text == "--" || after.text == "!" || after.text == "~")) ||
                        (after.kind == TokenKind::Keyword && after.text == "not")) {
                        if (!optional_cast_operand(error, left, question)) {
                            const auto operand = source_text(left.span);
                            const auto rest = source_text(when_true.span);
                            error.help("to return an error here, write '(" + operand.value_or("r") + "?) " +
                                       rest.value_or("") + "'");
                        }
                    }
                    throw;
                }
            }
            const auto colon = current().span;
            expect(":");
            auto when_false = expression(1, range_step, branch_keyword);
            retired_conditional(left, question, when_true, colon, when_false);
            auto conditional = make_expression(Expr::Kind::Conditional, span_from(start));
            conditional.operands.push_back(std::move(left));
            conditional.operands.push_back(std::move(when_true));
            conditional.operands.push_back(std::move(when_false));
            return conditional;
        }
        return left;
    }

    // A range's end or step: `??` is tighter than `..`, so `a .. b ?? c`
    // ends at `b ?? c`.
    Expr range_bound(std::string_view branch_keyword) {
        const auto start = cursor_;
        auto bound = expression(2, true, branch_keyword);
        if (at("??")) bound = coalesce(start, std::move(bound), branch_keyword);
        return bound;
    }

    // `left ?? right` (docs/design/Matching030.md): looser than '||',
    // tighter than '..' and '? :', and right-associative.
    Expr coalesce(std::size_t start, Expr left, std::string_view branch_keyword) {
        const nesting::Level level(current().span);
        nesting::wrap(current().span);
        const auto token = advance().span;
        const auto right_start = cursor_;
        auto right = expression_tail(right_start, cast(branch_keyword), 1, true, branch_keyword, true);
        if (at("??")) right = coalesce(right_start, std::move(right), branch_keyword);
        auto result = make_expression(Expr::Kind::Coalesce, span_from(start), "??");
        result.operator_span = token;
        result.operands.push_back(std::move(left));
        result.operands.push_back(std::move(right));
        return result;
    }

    bool at_comparison_connector(std::string_view branch_keyword) const {
        return at("and") || (at("or") && !at_branch(branch_keyword));
    }

    Expr comparison_chain(std::size_t start, std::string op, Expr left, Expr first,
                          std::string_view branch_keyword) {
        const auto connector = current().text;
        nesting::wrap(current().span);
        // The height of the first comparison: written out, each further
        // connector puts one more level over it.
        const auto height = nesting::height();
        auto result = make_expression(Expr::Kind::ComparisonChain, left.span, std::move(op));
        result.chain_conjunction = connector == "and";
        result.operands.push_back(std::move(left));
        result.operands.push_back(std::move(first));
        do {
            result.chain_connectors.push_back(current().span);
            advance();
            result.operands.push_back(expression(ordering_precedence + 1, true, branch_keyword));
            if (precedence() == equality_precedence || precedence() == ordering_precedence) {
                throw retired_comparison_chain(span_from(start), nullptr,
                                               "it goes on with another comparison, so it is not one subject compared "
                                               "with several values");
            }
        } while (at(connector) && at_comparison_connector(branch_keyword));
        if (at_comparison_connector(branch_keyword)) {
            throw retired_comparison_chain(span_from(start), nullptr, "it joins its values with both 'and' and 'or'");
        }
        result.span = span_from(start);
        // The fix may add parentheses or a block for the kept subject, a few
        // levels more than the connectors; the margin keeps its text under
        // the limit (E0809).
        constexpr std::size_t fix_margin = 8;
        result.chain_fits = height + result.chain_connectors.size() + fix_margin <= limits::syntax_nesting;
        // Its fix, the comparisons joined by '||' or '&&', needs no
        // parentheses between these tokens (E0292).
        const auto joined = result.chain_conjunction ? "&&" : "||";
        const auto opens = [&](const Token& token) {
            static constexpr std::string_view words[]{"(", "[", ",", "=", "return", "=>", ":", ";", "{"};
            return token.text == joined || std::ranges::find(words, token.text) != std::end(words);
        };
        const auto& after = current();
        // A template's hole or `@if` head is parsed alone: the chain that is
        // all of it is the whole condition or value.
        const bool alone = template_neura_ && start == 0 && after.kind == TokenKind::End;
        result.chain_bare = alone || (start > 0 && opens(tokens_[start - 1]) &&
                                      (after.text == joined || after.text == ")" || after.text == "]" ||
                                       after.text == "," || after.text == ";" ||
                                       (after.text == "}" && tokens_[start - 1].text == "=>")));
        result.chain_span = result.span;
        if (chain_sites) chain_sites->try_emplace(result.span.offset, result.span);
        return result;
    }

    // `as` binds tighter than the binary operators and looser than unary
    // operators: `-x as int64` converts `-x`, and `a * b as int64` converts
    // only `b`.
    Expr cast(std::string_view branch_keyword) {
        const nesting::Window window;
        const auto start = cursor_;
        const bool narrowing = std::exchange(narrowing_next_, false);
        return cast_tail(start, unary(branch_keyword), narrowing);
    }

    // `!is`: the token '!' directly followed by the keyword 'is', with no
    // space between, in the position of a binary operator (Expressions.md,
    // Type tests). `!` stands in that position nowhere else, since `!=` is
    // one token.
    // `! is`, with a space, is read as `!is` after an error (E0201).
    bool at_negated_is(std::size_t offset = 0) const {
        return next_is(offset, "!") && next_is_keyword(offset + 1, "is");
    }

    // Reads `!is` and gives the span of both tokens. A blank or a comment
    // between them is E0201, with a fix that removes a blank.
    Span negated_is() {
        nesting::wrap(current().span);
        const auto bang = advance().span;
        const auto word = advance().span;
        if (word.offset != bang.offset + bang.length) {
            auto error = Diagnostic(bang, "'!is' is one operator: '!' must touch 'is'").with_code("E0201")
                             .label("a space follows '!'");
            const Span gap{bang.file, bang.line, bang.column + bang.length, bang.offset + bang.length,
                           word.offset - bang.offset - bang.length};
            const auto text = source_text(gap);
            if (word.line == bang.line && text && text->find_first_not_of(" \t") == std::string::npos)
                error.suggest("remove the space", gap, "", Applicability::MachineApplicable);
            record(error);
        }
        return span_between(bang, word);
    }

    // `is name :`, `!is name :` or `is not name :` after a narrowing subject.
    bool at_narrowing() const {
        if (at_negated_is())
            return cursor_ + 3 < tokens_.size() && tokens_[cursor_ + 2].kind == TokenKind::Identifier &&
                   next_is(3, ":");
        if (!at("is") || cursor_ + 3 >= tokens_.size()) return false;
        if (tokens_[cursor_ + 1].kind == TokenKind::Identifier) return next_is(2, ":");
        return next_is_keyword(1, "not") && tokens_[cursor_ + 2].kind == TokenKind::Identifier && next_is(3, ":");
    }

    // The retired `new with(source) { ... }` (E0283). The fix removes `new`
    // and the blanks after it, so a comment after the word stays; before a
    // line break the blanks before the word go instead.
    void retired_new_with(const Span& word) {
        auto error = Diagnostic(word, "'new with' is retired; write 'with(source) { ... }'").with_code("E0283")
                         .label("remove 'new'");
        auto removed = word;
        if (const auto file = SourceMap::global().find(word.file)) {
            const auto& text = file->text();
            auto from = word.offset;
            auto to = word.offset + word.length;
            while (to < text.size() && (text[to] == ' ' || text[to] == '\t')) ++to;
            if (to >= text.size() || text[to] == '\n' || text[to] == '\r') {
                to = word.offset + word.length;
                while (from > 0 && (text[from - 1] == ' ' || text[from - 1] == '\t')) --from;
            }
            if (const auto span = source_span(word.file, from, to - from)) removed = *span;
        }
        record(error.suggest("remove 'new'", removed, "", Applicability::MachineApplicable));
    }

    // The retired bare `do { ... }` loop (E0281): a `do` block that no
    // `while` follows. The fix writes `loop` in place of the word alone, so a
    // comment after it stays.
    void retired_bare_do(const Span& word) {
        record(Diagnostic(word, "a 'do' block without 'while' is retired; write 'loop { ... }'").with_code("E0281")
                   .label("write 'loop' here")
                   .note("'do' begins only the loop 'do { ... } while (c);', which tests its condition after the block")
                   .suggest("replace 'do' with 'loop'", word, "loop", Applicability::MachineApplicable));
    }

    // The retired prefix word `not` (E0277). The fix writes '!' in place of
    // the word and the blanks after it, so that a comment after the word
    // stays.
    void retired_not(const Span& word) {
        auto replaced = word_and_blanks(word);
        // Before a comment the blank stays: `! // why`.
        if (const auto file = SourceMap::global().find(word.file);
            file && file->text().compare(replaced.offset + replaced.length, 2, "//") == 0)
            replaced = word;
        record(Diagnostic(word, "the operator 'not' is retired; write '!'").with_code("E0277")
                   .label("write '!' here")
                   .suggest("replace 'not' with '!'", replaced, "!", Applicability::MachineApplicable));
    }

    // The retired `is not` of a type test (E0291). The fix writes '!is' in
    // place of 'is' and removes 'not' with the blanks after it, so that a
    // comment between the words stays.
    void retired_is_not(const Span& is, const Span& word) {
        record(Diagnostic(span_between(is, word), "'is not' is retired; write '!is'").with_code("E0291")
                   .label("write '!is' here")
                   .suggest("replace 'is not' with '!is'",
                            std::vector<DiagnosticEdit>{{is, "!is"}, {word_and_blanks(word), ""}},
                            Applicability::MachineApplicable));
    }

    // The negation of a type test: `!is` (spelled as one operator) or the
    // retired `is not`, read to the same node.
    Expr negated_test(std::size_t start, Expr test, const Span& negation, bool spelled_not) {
        nesting::wrap(negation);
        auto negated = make_expression(Expr::Kind::Unary, span_from(start), "!");
        negated.is_not = true;
        negated.spelled_not = spelled_not;
        negated.operator_span = negation;
        negated.operands.push_back(std::move(test));
        return negated;
    }

    Expr cast_tail(std::size_t start, Expr result, bool narrowing = false) {
        if (narrowing && at_narrowing()) {
            // `x is y: T` (docs/design/Expressions030.md, Narrowing).
            std::optional<Span> negation;
            std::optional<Span> is_word;
            bool spelled_not = false;
            if (at_negated_is()) {
                negation = negated_is();
            } else {
                nesting::wrap(current().span);
                const auto word = advance().span;
                if (at("not")) {
                    negation = advance().span;
                    spelled_not = true;
                    is_word = word;
                }
            }
            const auto name = advance();
            advance();
            auto target = type(true);
            // E0291 is reported once the type is read, so that a missing
            // type keeps its own error and the fix never leaves one.
            if (is_word) retired_is_not(*is_word, *negation);
            auto test = make_expression(Expr::Kind::TypeTest, span_from(start));
            test.type = std::move(target);
            test.binding = name.text;
            test.narrowing = name.span;
            test.operands.push_back(std::move(result));
            result = std::move(test);
            if (negation) result = negated_test(start, std::move(result), *negation, spelled_not);
        }
        while (at("as") || at("is") || at_negated_is()) {
            // `x !is T` is `!(x is T)`, and so is the retired `x is not T`.
            std::optional<Span> negation;
            std::optional<Span> is_word;
            bool spelled_not = false;
            bool test = true;
            if (at_negated_is()) {
                negation = negated_is();
            } else {
                nesting::wrap(current().span);
                const auto& word = advance();
                test = word.text == "is";
                if (test && at("not")) {
                    negation = advance().span;
                    spelled_not = true;
                    is_word = word.span;
                }
            }
            auto target = type(true);
            if (is_word) retired_is_not(*is_word, *negation);
            auto conversion = make_expression(test ? Expr::Kind::TypeTest : Expr::Kind::Cast, span_from(start));
            conversion.type = std::move(target);
            conversion.operands.push_back(std::move(result));
            result = std::move(conversion);
            if (negation) result = negated_test(start, std::move(result), *negation, spelled_not);
        }
        return result;
    }

    Expr unary(std::string_view branch_keyword) {
        const auto start = cursor_;
        if (at_contextual("comptime")) {
            const nesting::Level level(current().span);
            const auto word = advance().span;
            const bool control = at("if") || at("match");
            auto operand = unary(branch_keyword);
            if (!control) {
                auto wrapper = make_expression(Expr::Kind::Unary, span_from(start), "comptime");
                wrapper.operands.push_back(std::move(operand));
                operand = std::move(wrapper);
            }
            operand.span = span_from(start);
            operand.comptime = word;
            return operand;
        }
        if (at("++") || at("--")) {
            const nesting::Level level(current().span);
            const auto op = advance().text;
            auto operand = unary(branch_keyword);
            if (const auto* access = optional_access(operand))
                throw Diagnostic(*access->operator_span, "malformed optional access: '?.' takes no '" + op + "'")
                    .with_code("E0233").label("an optional access gives a value, not a place");
            auto result = make_expression(Expr::Kind::PrefixUpdate, span_from(start), op);
            result.operands.push_back(std::move(operand));
            return result;
        }
        if (at("!") || at("not") || at("-") || at("~")) {
            // The word `not` is retired for `!` (E0277), and read as `!`.
            const nesting::Level level(current().span);
            const auto& token = advance();
            const bool word = token.text == "not";
            const auto operator_span = token.span;
            if (word) retired_not(operator_span);
            auto operand = unary(branch_keyword);
            auto result = make_expression(Expr::Kind::Unary, span_from(start), word ? std::string("!") : token.text);
            if (word) {
                result.spelled_not = true;
                result.operator_span = operator_span;
            }
            result.operands.push_back(std::move(operand));
            return result;
        }
        auto operand = postfix(branch_keyword);
        if (at("++") || at("--")) {
            if (const auto* access = optional_access(operand))
                throw Diagnostic(*access->operator_span, "malformed optional access: '?.' takes no '" + current().text + "'")
                    .with_code("E0233").label("an optional access gives a value, not a place");
            nesting::wrap(current().span);
            const auto op = advance().text;
            auto result = make_expression(Expr::Kind::PostfixUpdate, span_from(start), op);
            result.operands.push_back(std::move(operand));
            return result;
        }
        return operand;
    }

    // The optional access that `expr` ends in, `a?.b`, if any.
    static const Expr* optional_access(const Expr& expr) {
        return expr.kind == Expr::Kind::OptionalMember ? &expr : nullptr;
    }

    std::vector<Expr> expression_list(std::string_view close) {
        std::vector<Expr> result;
        if (!at(close)) {
            do {
                result.push_back(expression());
            } while (match(","));
        }
        expect(close);
        return result;
    }

    // The arguments of a call, a `new` or a `super.init`, after the '(':
    // each one is an expression, or a label and an expression when an
    // identifier is directly followed by ':' (docs/design/Calls030.md). No
    // expression starts that way, so an unlabelled call reads as before.
    // `labels` and `label_spans` are left empty when no argument is named.
    std::vector<Expr> argument_list(std::vector<std::string>& labels, std::vector<Span>& label_spans) {
        std::vector<Expr> result;
        std::vector<std::string> names;
        std::vector<Span> spans;
        if (!at(")")) {
            do {
                std::string name;
                Span span{};
                if (current().kind == TokenKind::Identifier && next_is(1, ":")) {
                    span = current().span;
                    name = advance().text;
                    advance();
                }
                names.push_back(std::move(name));
                spans.push_back(span);
                result.push_back(marked_expression());
            } while (match(","));
        }
        expect(")");
        if (std::ranges::any_of(names, [](const std::string& name) { return !name.empty(); })) {
            labels = std::move(names);
            label_spans = std::move(spans);
        }
        return result;
    }

    // Only unambiguous postfix or terminating tokens commit a type argument list.
    std::vector<TypeSyntax> postfix_type_arguments() {
        const auto start = cursor_;
        advance();
        const auto recorded = recorded_mark();
        SpeculativeDiagnostics speculative;
        try {
            auto result = type_arguments();
            if (at("(") || at(".") || at(";")) {
                speculative.commit();
                return result;
            }
        } catch (const Diagnostic&) {
            // The angle bracket can instead be an ordering operator.
        }
        take_recorded(recorded);
        cursor_ = start;
        return {};
    }

    Expr postfix(std::string_view branch_keyword) {
        const nesting::Window window;
        const auto start = cursor_;
        auto operand = primary(branch_keyword);
        // `(v as char)` or `(c as uint32)` in parentheses nests two levels
        // deeper than the expression; the margin keeps it under the limit.
        constexpr std::size_t conversion_margin = 8;
        operand.conversion_fits = nesting::height() + conversion_margin <= limits::syntax_nesting;
        return propagation(start, postfix_tail(start, std::move(operand)));
    }

    // A postfix `?` (docs/design/Matching030.md) is decided by the next
    // token alone: one that can begin an expression makes the `?` the
    // conditional operator's, `.` is an error, and anything else makes it
    // propagation. `!` followed by `is` begins the negated type test (or,
    // spaced, its E0201 form), so `x? !is T` tests the propagated value.
    Expr propagation(std::size_t start, Expr result) {
        while (at("?")) {
            const auto& next = tokens_[cursor_ + 1];
            if (begins_expression(next) && !at_negated_is(1)) break;
            if (next.kind == TokenKind::Symbol && next.text == ".")
                throw Diagnostic(current().span, "'?' is followed by '.'").with_code("E0232")
                    .label("a postfix '?' cannot take a member")
                    .help("to read a member of the success value, write '(r?).name'; for optional access, write 'r?.name'");
            nesting::wrap(current().span);
            const auto token = advance().span;
            auto propagate = make_expression(Expr::Kind::Propagate, span_from(start), "?");
            propagate.operator_span = token;
            propagate.operands.push_back(std::move(result));
            result = std::move(propagate);
        }
        return result;
    }

    static bool begins_expression(const Token& token) {
        switch (token.kind) {
        case TokenKind::Identifier:
        case TokenKind::Integer:
        case TokenKind::Float:
        case TokenKind::String:
            return true;
        case TokenKind::Keyword:
            return token.text == "new" || token.text == "func" || token.text == "match" || token.text == "import" ||
                   token.text == "true" || token.text == "false" || token.text == "nil" || token.text == "not";
        case TokenKind::Symbol:
            return token.text == "(" || token.text == "[" || token.text == "{" || token.text == "-" ||
                   token.text == "!" || token.text == "~" || token.text == "++" || token.text == "--";
        default:
            return false;
        }
    }

    Expr postfix_tail(std::size_t start, Expr result) {
        while (true) {
            if (at("?.")) {
                // `receiver?.member` (docs/design/Matching030.md).
                nesting::wrap(current().span);
                const auto token = advance().span;
                if (current().kind != TokenKind::Identifier)
                    throw Diagnostic(token, "malformed optional access: '?.' must be followed by a member name")
                        .with_code("E0233").label(current().kind == TokenKind::End
                                                      ? std::string("expected a member name before the end of the file")
                                                      : "expected a member name, " + found_text(current()));
                const auto name = advance().text;
                auto member = make_expression(Expr::Kind::OptionalMember, span_from(start), name);
                member.operator_span = token;
                member.operands.push_back(std::move(result));
                result = std::move(member);
                continue;
            }
            if (at(".")) {
                nesting::wrap(advance().span);
                if (match("(")) {
                    auto position = std::make_shared<Expr>(expression());
                    expect(")");
                    auto member = make_expression(Expr::Kind::Member, span_from(start), "$projection");
                    member.projection = std::move(position);
                    member.operands.push_back(std::move(result));
                    result = std::move(member);
                    continue;
                }
                const auto name = identifier().text;
                auto member = make_expression(Expr::Kind::Member, span_from(start), name);
                member.operands.push_back(std::move(result));
                result = std::move(member);
                continue;
            }
            if (at("[")) {
                nesting::wrap(advance().span);
                auto index = expression();
                expect("]");
                auto access = make_expression(Expr::Kind::Index, span_from(start));
                access.operands.push_back(std::move(result));
                access.operands.push_back(std::move(index));
                result = std::move(access);
                continue;
            }
            if (result.kind == Expr::Kind::Member && at("{")) {
                nesting::wrap(advance().span);
                auto construct = make_expression(Expr::Kind::NamedVariant, result.span);
                construct.operands.push_back(std::move(result));
                while (!at("}")) {
                    const auto& field = identifier();
                    construct.field_names.push_back(field.text);
                    construct.field_spans.push_back(field.span);
                    expect(":");
                    construct.operands.push_back(expression());
                    if (!match(",")) break;
                }
                expect("}");
                construct.span = span_from(start);
                result = std::move(construct);
                continue;
            }
            std::vector<TypeSyntax> arguments;
            if (at("<") && !at_shift() && (result.kind == Expr::Kind::Name || result.kind == Expr::Kind::Member)) {
                arguments = postfix_type_arguments();
                if (!arguments.empty() && !at("(")) {
                    nesting::wrap(result.span);
                    auto application = make_expression(Expr::Kind::TypeApplication, span_from(start));
                    application.operands.push_back(std::move(result));
                    application.type_arguments = std::move(arguments);
                    result = std::move(application);
                    continue;
                }
            }
            if (!at("(")) {
                return result;
            }
            const auto open = advance().span;
            nesting::wrap(open);
            std::vector<std::string> labels;
            std::vector<Span> label_spans;
            auto operands = argument_list(labels, label_spans);
            if (current().kind == TokenKind::SqlIsland && result.kind == Expr::Kind::Name && result.text == "sql") {
                const auto& token = advance();
                auto query = make_expression(Expr::Kind::SqlIsland, span_from(start));
                query.open = open;
                query.type_arguments = std::move(arguments);
                query.labels = std::move(labels);
                query.label_spans = std::move(label_spans);
                query.operands = std::move(operands);
                sql_body(token, query);
                if (!query.labels.empty()) {
                    query.labels.resize(query.operands.size());
                    query.label_spans.resize(query.operands.size());
                }
                result = std::move(query);
                continue;
            }
            auto call = make_expression(Expr::Kind::Call, span_from(start));
            call.open = open;
            call.type_arguments = std::move(arguments);
            if (!labels.empty()) {
                // The callee is operand 0 and carries no label.
                call.labels.push_back({});
                call.label_spans.push_back({});
                call.labels.insert(call.labels.end(), labels.begin(), labels.end());
                call.label_spans.insert(call.label_spans.end(), label_spans.begin(), label_spans.end());
            }
            call.operands.reserve(1 + operands.size());
            call.operands.push_back(std::move(result));
            for (auto& operand : operands) {
                call.operands.push_back(std::move(operand));
            }
            result = std::move(call);
        }
    }

    void sql_body(const Token& token, Expr& query) {
        auto syntax = std::make_shared<SqlSyntax>();
        syntax->body = token;
        auto origin = token.span;
        ++origin.offset;
        ++origin.column;
        const auto& body = token.text;
        const IslandPositions positions(body, origin);
        std::size_t copied = 0;
        for (std::size_t i = 0; i < body.size();) {
            const auto next = island::skip_sql(body, i);
            if (next != i) {
                i = next;
                continue;
            }
            if (body[i] != '{') {
                ++i;
                continue;
            }
            const auto end = island::close_neura(body, i, '}');
            if (!end) throw Diagnostic(positions.span(i, i + 1), "unterminated SQL hole").with_code("E1045");
            auto tokens = positions.neura_tokens(body, i + 1, *end);
            Parser nested(tokens, false, tag_sigils_);
            nested.fragment_ = true;
            query.operands.push_back(nested.template_expression());
            syntax->holes.push_back(positions.span(i, *end + 1));
            syntax->statement.append(body, copied, i - copied);
            syntax->statement += "$" + std::to_string(syntax->holes.size());
            copied = i = *end + 1;
        }
        syntax->statement.append(body, copied);
        query.sql_island = std::move(syntax);
    }

    bool contextual_at(std::size_t offset, std::string_view word) const {
        return cursor_ + offset < tokens_.size() && tokens_[cursor_ + offset].kind == TokenKind::Identifier &&
               tokens_[cursor_ + offset].text == word;
    }

    bool kind_at(std::size_t offset, TokenKind kind) const {
        return cursor_ + offset < tokens_.size() && tokens_[cursor_ + offset].kind == kind;
    }

    // `html(x)` remains a call. A top-level parameter annotation cannot
    // begin an argument in the ordinary call grammar on this compiler line.
    bool at_html_factory() const {
        if (!at_contextual("html")) return false;
        if (kind_at(1, TokenKind::HtmlIsland)) return true;
        auto index = std::size_t{1};
        if (next_is(index, "<")) {
            std::size_t angles = 1;
            for (++index; cursor_ + index < tokens_.size() && angles > 0; ++index) {
                if (next_is(index, "<")) ++angles;
                else if (next_is(index, ">")) --angles;
                else if (next_is(index, ";")) return false;
            }
        }
        if (!next_is(index, "(")) return false;
        bool annotated = false;
        bool conditional = false;
        std::size_t depth = 1;
        for (++index; cursor_ + index < tokens_.size(); ++index) {
            if (next_is(index, "(") || next_is(index, "[") || next_is(index, "{")) ++depth;
            else if (next_is(index, ")") || next_is(index, "]") || next_is(index, "}")) {
                if (depth == 1 && !next_is(index, ")")) return false;
                if (--depth == 0) {
                    return annotated || kind_at(index + 1, TokenKind::HtmlIsland) ||
                           contextual_at(index + 1, "from") || next_is(index + 1, "->");
                }
            } else if (depth == 1 && next_is(index, "?")) conditional = true;
            else if (depth == 1 && next_is(index, ",")) conditional = false;
            else if (depth == 1 && next_is(index, ":") && !conditional && index > 1 &&
                     kind_at(index - 1, TokenKind::Identifier)) annotated = true;
            else if (depth == 1 && next_is(index, ";")) return false;
        }
        return false;
    }

    bool at_stylesheet() const {
        if (!at_contextual("css")) return false;
        if (kind_at(1, TokenKind::CssIsland) || contextual_at(1, "from")) return true;
        if (!next_is(1, ".")) return false;
        return next_keyword(2, "module") || kind_at(3, TokenKind::CssIsland) || contextual_at(3, "from");
    }

    Span through(std::size_t first, const Token& last) const {
        auto span = tokens_[first].span;
        span.length = last.span.offset + last.span.length - span.offset;
        return span;
    }

    Diagnostic malformed_factory(std::size_t first, std::string reason) const {
        return Diagnostic(through(first, current()), "malformed html factory").with_code("E0240")
            .label(std::move(reason)).help("write 'html(parameters) { ... }' or 'html(parameters) from \"path.html\"'");
    }

    Token form_path() {
        advance(); // from
        if (current().kind != TokenKind::String || current().text.find('\\') != std::string::npos)
            throw Diagnostic(current().span, "malformed from clause").with_code("E0254")
                .label("expected a literal path without escapes");
        auto path = advance();
        if (precedence() != 0)
            throw Diagnostic(through(cursor_ - 1, current()), "malformed from clause").with_code("E0254")
                .label("write the path as one string literal");
        return path;
    }

    Expr html_factory(std::size_t start, bool retained) {
        const auto word = cursor_;
        advance(); // html
        if (at("<")) throw malformed_factory(word, "an HTML factory has no type parameters");
        if (!at("(")) throw malformed_factory(word, "the parameter list is required");
        auto params = parameters(nullptr, true);
        if (at("->")) throw malformed_factory(word, "an HTML factory has no result annotation");
        std::variant<TemplateSyntax, Token> source;
        if (at_contextual("from")) {
            source = form_path();
        } else if (current().kind == TokenKind::HtmlIsland) {
            const auto& body = advance();
            auto contents = body.span;
            ++contents.column;
            ++contents.offset;
            contents.length = body.text.size();
            source = parse_template(body.text, std::move(contents), tag_sigils_);
        } else {
            throw malformed_factory(word, "expected a body or 'from' after the parameter list");
        }
        auto result = make_expression(Expr::Kind::HtmlFactory, span_from(start));
        result.html_factory = std::make_shared<HtmlFactorySyntax>(HtmlFactorySyntax{
            retained, std::move(params), std::move(source)});
        return result;
    }

    Diagnostic malformed_stylesheet(std::size_t start, std::string reason) const {
        return Diagnostic(through(start, current()), "malformed css declaration").with_code("E0252")
            .label(std::move(reason)).help("write 'css { ... }' and tag a scoped stylesheet with '.Scoped'");
    }

    Expr stylesheet(std::size_t start, bool validate_body = true, bool scoped = false) {
        advance(); // css
        const bool legacy = match(".");
        if (legacy && !match("module")) throw malformed_stylesheet(start, "expected a stylesheet after 'css'");
        const bool module = scoped || legacy;
        if (current().kind != TokenKind::CssIsland && !at_contextual("from"))
            throw malformed_stylesheet(start, "expected a body or 'from'");
        auto source = at_contextual("from") ? form_path() : advance();
        std::optional<StylesheetBody> body;
        if (validate_body && source.kind == TokenKind::CssIsland) {
            auto contents = source.span;
            ++contents.column;
            ++contents.offset;
            contents.length = source.text.size();
            body = parse_stylesheet(source.text, std::move(contents), module);
        }
        auto result = make_expression(Expr::Kind::Stylesheet, span_from(start));
        result.stylesheet = std::make_shared<StylesheetSyntax>(StylesheetSyntax{module, std::move(source), std::move(body)});
        return result;
    }

    static Diagnostic misplaced_stylesheet(const Span& span) {
        return Diagnostic(span, "html or css form not allowed here").with_code("E0255")
            .label("a stylesheet must be the whole initializer of a module-level 'const'");
    }

    Expr table_expression(std::size_t start) {
        auto result = make_expression(Expr::Kind::Table, advance().span);
        if (match("<")) result.type_arguments = type_arguments();
        result.open = current().span;
        expect("(");
        // `table` begins a table literal wherever an expression may start, so
        // a member named `table` is called through its module there.
        if (at(")") || (!at("true") && !at("false") && current().kind != TokenKind::Identifier) ||
            (!next_is(1, "=>") && !next_is(1, "."))) {
            const auto owner = enclosing_modules_.empty() ? std::string("Module") : enclosing_modules_.back();
            throw Diagnostic(through(start, current()), "'table' begins a table literal here").with_code("E0284")
                .label("expected 'key => value' entries")
                .note("'table' is a reserved word: it names a member only after a '.'")
                .help("to call a member named 'table', qualify it, as in '" + owner + ".table()'");
        }
        do {
            const auto key = cursor_;
            if (at("true") || at("false")) result.field_names.push_back(advance().text);
            else result.field_names.push_back(qualified_name());
            result.field_spans.push_back(span_from(key));
            expect("=>");
            result.operands.push_back(expression());
        } while (match(",") && !at(")"));
        expect(")");
        result.span = span_from(start);
        return result;
    }

    Expr primary(std::string_view branch_keyword) {
        if (next_is_word(0, "derive") && tokens_[cursor_ + 1].kind == TokenKind::Identifier)
            throw Diagnostic(current().span, "a derivation is a declaration, not an expression").with_code("E0202");
        const auto start = cursor_;
        if (at_contextual("table") && (next_is(1, "(") || next_is(1, "<"))) return table_expression(start);
        if (match("match")) {
            auto statement = parse_match(true, start);
            auto result = make_expression(Expr::Kind::Match, statement.span);
            result.match = std::make_shared<Statement>(std::move(statement));
            return result;
        }
        if (at_generator()) return generator_expression(start);
        if (at_contextual("yield") && in_generator_body())
            throw Diagnostic(current().span, "'yield' is a statement").with_code("E0221")
                .label("'yield' gives the generator's next value; it is not an expression")
                .help("write 'yield value;' on its own line");
        if (match("func")) return lambda_expression(start, branch_keyword);
        if (at("if") && next_is(1, "(")) return if_expression(branch_keyword);
        if (match("(")) {
            // `(x)` groups; `(x, y)` and `(x,)` are tuples (Types.md, Tuples).
            if (at(")")) throw empty_parentheses(start, "a value");
            auto result = expression();
            if (match(",")) return tuple_expression(start, std::move(result));
            expect(")");
            // A literal in square brackets keeps its own span, which the
            // group's replaces (E0288).
            if (result.kind == Expr::Kind::Collection && !result.parenthesized_tuple && !result.grouped)
                result.brackets = result.span;
            result.span = span_from(start);
            result.grouped = true;
            return result;
        }
        if (match("[")) {
            auto elements = expression_list("]");
            auto result = make_expression(Expr::Kind::Collection, span_from(start));
            result.operands = std::move(elements);
            return result;
        }
        if (match("{")) {
            auto result = expression();
            if (result.kind != Expr::Kind::Range)
                throw Diagnostic(result.span, "braces in an expression must enclose a range").with_code("E0212");
            expect("}");
            result.span = span_from(start);
            result.braced = true;
            return result;
        }
        // `with(source) { name: value, ... }` (Types.md, Records): `with` is
        // reserved. `with (` begins a copy when the token after the matching
        // `)` is `{`; `with` before a name begins a copy whose source lacks
        // its parentheses, which is the copy's error. Elsewhere, as in the
        // call `with(3)`, it is read as the name it may not be, and lowering
        // reports E0284 with its rename.
        if (at_record_value()) return record_value(start);
        if (at_contextual("with") && (copy_follows() ||
                                      (cursor_ + 1 < tokens_.size() &&
                                       tokens_[cursor_ + 1].kind == TokenKind::Identifier)))
            return copy_expression(start);
        if (match("new")) {
            if (at_html_factory()) return html_factory(start, true);
            if (at_stylesheet()) {
                (void)stylesheet(cursor_, false);
                throw misplaced_stylesheet(span_from(start));
            }
            return new_expression(start, branch_keyword);
        }
        if (at_html_factory()) return html_factory(start, false);
        if (at_stylesheet()) throw misplaced_stylesheet(stylesheet(start, false).span);
        if (at("import")) {
            auto result = retired_import_expression(start);
            record(retired_import(result));
            return result;
        }

        const auto& token = current();
        if (at("typeof")) return type_of(start);
        // `nameof(path)` (docs/design/Calls030.md): recognized where an
        // expression starts and '(' follows; lowering checks the operand.
        if (at_contextual("nameof") && next_is(1, "(")) {
            advance();
            advance();
            auto result = make_expression(Expr::Kind::NameOf, token.span, "nameof");
            if (!at(")")) result.operands.push_back(expression());
            expect(")");
            result.span = span_from(start);
            return result;
        }
        // `spawn name...`: two adjacent identifiers begin no other expression,
        // and `spawn(x)` stays a call of a function named spawn.
        if (at_contextual("spawn") && tokens_[cursor_ + 1].kind == TokenKind::Identifier) {
            advance();
            auto operand = postfix(branch_keyword);
            if (operand.kind != Expr::Kind::Call)
                throw Diagnostic(operand.span, "spawn requires a call, such as 'spawn work(item)'").with_code("E0603");
            auto result = make_expression(Expr::Kind::Spawn, span_from(start), "spawn");
            result.operands.push_back(std::move(operand));
            return result;
        }
        if (at("true") || at("false")) return token_expression(Expr::Kind::Boolean);
        if (at("nil")) return token_expression(Expr::Kind::Nil);
        if (token.kind == TokenKind::Identifier || (template_neura_ && at("module")))
            return token_expression(Expr::Kind::Name);
        if (is_character_literal(token)) {
            // A character literal is a `char`, its text the code point in
            // decimal (docs/lang/Types.md, Characters).
            auto result = token_expression(Expr::Kind::Integer);
            result.text = std::to_string(decode_scalar_literal(result.text));
            result.character = true;
            return result;
        }
        if (is_byte_literal(token)) {
            // A byte literal is a `byte` whatever the context, as `65u8` is
            // (docs/lang/CoreLanguage.md, Byte literals).
            auto result = token_expression(Expr::Kind::Integer);
            result.text = std::to_string(decode_character_literal(result.text));
            result.literal_type = "byte";
            result.byte_literal = true;
            return result;
        }
        if (token.kind == TokenKind::Integer || token.kind == TokenKind::Float) {
            auto result = token_expression(token.kind == TokenKind::Integer ? Expr::Kind::Integer : Expr::Kind::Float);
            result.text = numeric_literal_text(token);
            if (token.numeric_suffix) result.literal_type = token.numeric_suffix->type;
            return result;
        }
        if (token.kind == TokenKind::String && token.parts) return interpolated_string();
        if (token.kind == TokenKind::String) return token_expression(Expr::Kind::String);
        if (token.text == "&")
            throw Diagnostic(token.span, "a '&' stands only before an argument, an initializer, a returned value or "
                                         "an assigned value")
                .with_code("E0285").label("'&' is not an operator here")
                .help("write '&' at the start of the argument, as in 'increment(&count)', or of a '&T' "
                      "initializer, returned value or assigned value");
        throw Diagnostic(token.span, "expected an expression").with_code("E0204")
            .label(token.kind == TokenKind::End ? std::string("expected an expression before the end of the file")
                                                : "expected an expression, found '" + token.text + "'");
    }

    // `typeof(operand)` (docs/design/Expressions030.md, typeof). The operand
    // is read as a type and as an expression, each where it parses up to the
    // closing parenthesis; lowering decides which it names. When neither
    // parses, the expression's error is reported.
    Expr type_of(std::size_t start) {
        const auto keyword = advance();
        if (!at("("))
            throw Diagnostic(keyword.span, "typeof takes its operand in parentheses").with_code("E0267")
                .label("expected '(' after typeof")
                .help("write 'typeof(value)' for the type of a value, or 'typeof(Type)' for a type");
        advance();
        auto result = make_expression(Expr::Kind::TypeOf, keyword.span, "typeof");
        if (at(")"))
            throw Diagnostic(current().span, "typeof needs an operand").with_code("E0267")
                .label("expected a value or a type before ')'")
                .help("write 'typeof(value)' for the type of a value, or 'typeof(Type)' for a type");
        const auto operand = cursor_;
        std::optional<std::size_t> type_end;
        // What each reading recorded is kept only if that reading is.
        std::vector<Diagnostic> type_recorded;
        {
            const auto recorded = recorded_mark();
            SpeculativeDiagnostics speculative;
            try {
                auto written = type();
                if (at(")")) {
                    result.type = std::move(written);
                    type_end = cursor_;
                }
            } catch (const Diagnostic&) {
            }
            type_recorded = take_recorded(recorded);
        }
        cursor_ = operand;
        if (!type_end) {
            result.operands.push_back(expression());
        } else {
            const auto recorded = recorded_mark();
            SpeculativeDiagnostics speculative;
            try {
                auto value = expression();
                if (at(")")) {
                    speculative.commit();
                    result.operands.push_back(std::move(value));
                }
            } catch (const Diagnostic&) {
            }
            if (result.operands.empty()) {
                take_recorded(recorded);
                cursor_ = *type_end;
                for (const auto& error : type_recorded) record(error);
            } else {
                result.type_reading_retired = std::move(type_recorded);
            }
        }
        expect(")");
        result.span = span_from(start);
        return result;
    }

    Expr lambda_expression(std::size_t start, std::string_view branch_keyword, bool owned = false) {
        auto lambda = std::make_shared<Declaration>();
        lambda->kind = Declaration::Kind::Function;
        function_body(*lambda, branch_keyword, true);
        if (!lambda->has_body)
            throw Diagnostic(current().span, "expected a function body").with_code("E0202");
        lambda->span = span_from(start);
        auto result = make_expression(Expr::Kind::Lambda, lambda->span, owned ? "new" : "");
        result.lambda = std::move(lambda);
        return result;
    }

    // At `with`: a `(` follows, and the token after its matching `)` is `{`
    // or the end of the file, where a copy that lacks its braces reports
    // them, as no call could be completed there either. The end of a
    // template hole or head, or of an interpolated string's hole, is not
    // the end of the file: `{with(3)}` there is a call.
    bool copy_follows() const {
        if (!next_is(1, "(")) return false;
        std::size_t depth = 0;
        for (std::size_t index = 1; cursor_ + index < tokens_.size(); ++index) {
            if (next_is(index, "(") || next_is(index, "[") || next_is(index, "{")) ++depth;
            else if (next_is(index, ")") || next_is(index, "]") || next_is(index, "}")) {
                if (depth == 0) return false;
                if (--depth == 0)
                    return next_is(index + 1, "{") ||
                           (kind_at(index + 1, TokenKind::End) && !template_neura_ && !fragment_);
            } else if (tokens_[cursor_ + index].kind == TokenKind::End) return false;
        }
        return false;
    }

    // After `new` (ObjectLifecycle.md, Construction):
    //   new T(arguments)     the class T
    //   new(arguments)       target-typed: `(` always begins arguments
    //   new                  target-typed, no arguments: `new` followed by
    //                        anything that cannot begin a type, such as
    //                        `;`, `,`, `)`, `]`, or `}`
    // A target-typed `new` has no type; lowering takes the expected type.
    Expr new_expression(std::size_t start, std::string_view branch_keyword) {
        if (at_contextual("with")) {
            // A malformed copy reports its own error and no E0283, so that
            // the fix never leaves a file that still fails.
            auto copy = copy_expression(cursor_);
            retired_new_with(tokens_[start].span);
            return copy;
        }
        if (match("func")) return lambda_expression(start, branch_keyword, true);
        if (at_generator()) {
            // `new iterator(...) -> T { ... }`: an owned capturing generator
            // (docs/design/Lifetime030.md, Generators).
            auto result = generator_expression(start);
            result.text = "new";
            return result;
        }
        if (at_contextual("bound") && next_is(1, "(")) {
            advance();
            expect("(");
            auto target = expression();
            expect(")");
            auto result = make_expression(Expr::Kind::New, span_from(start), "bound");
            result.operands.push_back(std::move(target));
            return result;
        }
        const bool type_start = current().kind == TokenKind::Identifier || at("&") || at("[") ||
                                at("class");
        if (!at("(") && !type_start) return make_expression(Expr::Kind::New, span_from(start));
        std::optional<TypeSyntax> object_type;
        if (at("class") && next_is(1, "(") && next_is(2, ")") && !next_is(3, "(")) {
            // `new class()` names the umbrella type and passes no arguments;
            // the empty anonymous class is constructed with `new class()()`.
            object_type = TypeSyntax{advance().span, "class", {}, {}};
        } else if (!at("(")) {
            object_type = type();
        }
        const auto open = current().span;
        const auto open_index = cursor_;
        expect("(");
        std::vector<std::string> labels;
        std::vector<Span> label_spans;
        auto arguments = argument_list(labels, label_spans);
        if (!object_type && at("(")) {
            // `new (T)(x)` once parenthesized the type. The first list is
            // now the arguments of a target-typed `new`.
            auto error = Diagnostic(span_from(start), "a type after 'new' is not parenthesized").with_code("E0435")
                .label("the class cannot be written in parentheses here")
                .label(open, "this '(' begins the arguments of a target-typed 'new'")
                .label(current().span, "a second argument list follows");
            if (arguments.size() == 1 && (arguments.front().kind == Expr::Kind::Name ||
                                          arguments.front().kind == Expr::Kind::Member)) {
                std::string name;
                for (auto i = open_index + 1; i + 1 < cursor_; ++i) name += tokens_[i].text;
                const auto& close = tokens_[cursor_ - 1].span;
                error.suggest("write the class without parentheses",
                              Span{open.file, open.line, open.column, open.offset,
                                   close.offset + close.length - open.offset},
                              name, Applicability::MaybeIncorrect);
                error.help("where the type is expected, the class can be left out: 'new(x)'");
            } else {
                error.help("write 'new T(arguments)', or 'new(arguments)' where the type is expected");
            }
            throw error;
        }
        auto result = make_expression(Expr::Kind::New, span_from(start));
        result.type = std::move(object_type);
        result.operands = std::move(arguments);
        result.open = open;
        result.labels = std::move(labels);
        result.label_spans = std::move(label_spans);
        return result;
    }

    // `$"..."`: each hole's tokens are parsed as one expression. Without a
    // hole the literal is the string literal of its text.
    Expr interpolated_string() {
        const auto& token = advance();
        auto syntax = std::make_shared<InterpolationSyntax>();
        auto result = make_expression(Expr::Kind::Interpolation, token.span, token.text);
        const auto escape_braces = [](const std::string& text) {
            std::string escaped;
            for (const char c : text) {
                escaped += c;
                if (c == '{' || c == '}') escaped += c;
            }
            return escaped;
        };
        const auto hole_expression = [&](const InterpolationPart& part) {
            Parser nested(part.tokens, false, tag_sigils_);
            nested.fragment_ = true;
            try {
                auto value = nested.expression();
                if (!nested.at_end())
                    throw Diagnostic(nested.current().span, "expected the end of the hole").with_code("E0202")
                        .label("the hole's expression ends before this");
                for (const auto& error : nested.errors_) record(error);
                return value;
            } catch (const Diagnostic& error) {
                throw nested.stray_hash(error);
            }
        };
        std::string text;
        for (const auto& part : *token.parts) {
            if (part.kind == InterpolationPart::Kind::Text) {
                syntax->pattern += escape_braces(part.text);
                text += part.text;
                continue;
            }
            InterpolationHole hole{result.operands.size(), {}, {}, part.specification_span, true};
            result.operands.push_back(hole_expression(part));
            syntax->pattern += "{" + std::to_string(hole.operand);
            if (part.specification_span) {
                for (const auto& piece : part.specification) {
                    if (piece.kind == InterpolationPart::Kind::Text) {
                        hole.specification += piece.text;
                        continue;
                    }
                    hole.plain_specification = false;
                    hole.nested.push_back(result.operands.size());
                    hole.specification += "{" + std::to_string(result.operands.size()) + "}";
                    result.operands.push_back(hole_expression(piece));
                }
                syntax->pattern += ":" + hole.specification;
            }
            syntax->pattern += "}";
            syntax->holes.push_back(std::move(hole));
        }
        if (syntax->holes.empty()) {
            std::string literal = "\"";
            for (const char c : text) {
                if (c == '\n') literal += "\\n";
                else if (c == '\r') literal += "\\r";
                else if (c == '\t') literal += "\\t";
                else if (c == '\\') literal += "\\\\";
                else if (c == '"') literal += "\\\"";
                else literal += c;
            }
            return make_expression(Expr::Kind::String, token.span, literal + "\"");
        }
        result.interpolation = std::move(syntax);
        return result;
    }

    Expr token_expression(Expr::Kind kind) {
        const auto& token = advance();
        return make_expression(kind, token.span, token.text);
    }

    static Expr make_expression(Expr::Kind kind, Span span, std::string text = {}) {
        return {kind, std::move(span), std::move(text), {}, {}, std::nullopt};
    }
};

} // namespace

namespace nesting {

namespace {

// The count of the parsers running on this thread (nesting.hpp).
struct State {
    std::size_t depth = 0;
    std::size_t peak = 0;
    std::size_t parsers = 0;
};
thread_local State state;

} // namespace

void exceeded(const Span& at) {
    static_assert(limits::syntax_nesting == 4096, "the messages below name the limit");
    throw NestingExceeded{
        Diagnostic(at, "the syntax here nests more than 4,096 levels deep").with_code("E0809")
            .label("this would be level 4,097")
            .note("each expression, statement, declaration, type and pattern inside another counts one level, and so "
                  "does each operator of a chain such as 'a + b + c' or 'a.b().c()'")
            .help("give part of it a name with 'let', or move it into a function")};
}

Level::Level(const Span& at) : outer_(state.peak) {
    if (state.depth >= limits::syntax_nesting) {
        deep_stack::prepare_unwind();
        exceeded(at);
    }
    ++state.depth;
    state.peak = state.depth;
}

Level::~Level() {
    deep_stack::leave();
    --state.depth;
    if (outer_ > state.peak) state.peak = outer_;
}

Window::Window() : outer_(state.peak) { state.peak = state.depth; }

Window::~Window() {
    deep_stack::leave();
    if (outer_ > state.peak) state.peak = outer_;
}

std::size_t height() { return state.peak; }

void wrap(const Span& at) {
    if (state.peak >= limits::syntax_nesting) {
        deep_stack::prepare_unwind();
        exceeded(at);
    }
    ++state.peak;
}

Parsing::Parsing() : outermost_(state.parsers == 0) {
    if (outermost_) state = {};
    ++state.parsers;
}

Parsing::~Parsing() { --state.parsers; }

} // namespace nesting

void attach_comparison_chains(Diagnostic& error, const std::vector<ParsedFile>& files) {
    std::vector<Span> chains;
    for (const auto& file : files)
        chains.insert(chains.end(), file.comparison_chains.begin(), file.comparison_chains.end());
    attach_comparison_chains(error, chains);
}

void attach_comparison_chains(Diagnostic& error, const std::vector<Span>& sites) {
    std::set<std::pair<std::string, std::size_t>> seen;
    for (const auto& site : sites)
        if (seen.emplace(site.file, site.offset).second) error.also(untyped_comparison_chain(site));
}

Diagnostic retired_comparison_chain(const Span& span, const std::vector<DiagnosticEdit>* edits,
                                    const std::string& reason, const std::string& binding) {
    auto error = Diagnostic(span, "a comparison chain is retired; write each comparison").with_code("E0292");
    if (edits) {
        error.label("write each comparison, joined by '||' or '&&'")
            .suggest("write each comparison", *edits, Applicability::MachineApplicable);
        return error;
    }
    error.label("write each comparison, joined by '||' or '&&'");
    if (!reason.empty()) error.note(reason).arg("no-fix", reason);
    if (!binding.empty()) error.help("read the subject once: write '" + binding + "'");
    else error.help("write 'x == a || x == b' for 'x == a or b', and 'x != a && x != b' for 'x != a and b'");
    return error;
}

TemplateSyntax parse_template_file(std::string_view body, Span origin, std::vector<Span>& comparison_chains) {
    std::map<std::size_t, Span> chains;
    const auto outer_chains = std::exchange(chain_sites, &chains);
    struct RestoreChains {
        decltype(chain_sites) previous;
        ~RestoreChains() { chain_sites = previous; }
    } restore_chains{outer_chains};
    try {
        auto result = parse_template(body, std::move(origin));
        for (const auto& [offset, site] : chains) comparison_chains.push_back(site);
        return result;
    } catch (Diagnostic& error) {
        for (const auto& [offset, site] : chains) error.also(untyped_comparison_chain(site));
        throw;
    }
}

ParsedFile parse(const std::vector<Token>& tokens, std::vector<std::size_t>* tag_sigils) {
    if (!tokens.empty())
        progress::report(progress::Stage::Parse, "File", tokens.front().span.file, nullptr, progress::Kind::File);
    if (tokens.empty() || tokens.back().kind != TokenKind::End) {
        throw std::invalid_argument("parser requires an end-of-file token");
    }
    return Parser(tokens, false, tag_sigils).file();
}

ParsedFile parse_recovering(const std::vector<Token>& tokens, std::vector<Diagnostic>& diagnostics,
                            std::vector<std::size_t>* tag_sigils) {
    if (tokens.empty() || tokens.back().kind != TokenKind::End)
        throw std::invalid_argument("parser requires an end-of-file token");
    return Parser(tokens, false, tag_sigils).file(&diagnostics);
}

Expr parse_template_expression(const std::vector<Token>& tokens, std::vector<std::size_t>* tag_sigils,
                               std::vector<Diagnostic>* retired) {
    return Parser(tokens, true, tag_sigils).template_expression(retired);
}

MatchArm parse_template_pattern(const std::vector<Token>& tokens, std::vector<std::size_t>* tag_sigils,
                                std::vector<Diagnostic>* retired) {
    return Parser(tokens, true, tag_sigils).template_pattern(retired);
}

TemplateForHead parse_template_for_head(const std::vector<Token>& tokens, std::vector<std::size_t>* tag_sigils,
                                       std::vector<Diagnostic>* retired) {
    Parser parser(tokens, true, tag_sigils);
    try {
        return parser.template_for_head(retired);
    } catch (const nesting::NestingExceeded& error) {
        if (!parser.outermost()) throw;
        deep_stack::finish_unwind();
        throw error.diagnostic;
    }
}

} // namespace neura
