#include "lexer.hpp"
#include "util/build_progress.hpp"
#include "island.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace neura {
namespace {

constexpr bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

constexpr bool is_name_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

constexpr bool is_name_char(char c) {
    return is_name_start(c) || is_digit(c);
}

constexpr NumericSuffix numeric_suffixes[] = {
    {"s8", "int8", TokenKind::Integer}, {"s16", "int16", TokenKind::Integer},
    {"s32", "int32", TokenKind::Integer}, {"s64", "int64", TokenKind::Integer},
    {"u8", "uint8", TokenKind::Integer}, {"u16", "uint16", TokenKind::Integer},
    {"u32", "uint32", TokenKind::Integer}, {"u64", "uint64", TokenKind::Integer},
    {"f16", "float16", TokenKind::Float}, {"bf16", "bfloat16", TokenKind::Float},
    {"f32", "float32", TokenKind::Float}, {"f64", "float64", TokenKind::Float},
};

constexpr bool is_hex_digit(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

constexpr std::uint32_t hex_value(char c) {
    return is_digit(c) ? static_cast<std::uint32_t>(c - '0')
                       : static_cast<std::uint32_t>((c | 0x20) - 'a' + 10);
}

constexpr std::size_t lead_width(unsigned char lead) {
    return lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
}

// One escape of a string or character literal (docs/lang/CoreLanguage.md,
// Escapes): `text` starts at the backslash and ends where the literal's
// line does. `width` is the escape's length in source bytes, backslash
// included; for an invalid escape it covers what was read, for the span of
// the diagnostic. `value` is the byte of a simple or `\x` escape, or the
// code point of a Unicode escape, backslash u{...}.
struct EscapeRead {
    enum class Status : std::uint8_t {
        Ok, End, Unknown, BadByte, BadUnicode, NotScalar
    };
    Status status = Status::Ok;
    std::size_t width = 1;
    std::uint32_t value = 0;
    bool byte = false;
    bool scalar = false;
};

EscapeRead read_escape(std::string_view text) {
    EscapeRead result;
    const auto at = [&](std::size_t i) { return i < text.size() ? text[i] : '\0'; };
    const char kind = at(1);
    if (text.size() < 2 || kind == '\n' || kind == '\r') {
        result.status = EscapeRead::Status::End;
        return result;
    }
    result.width = 2;
    switch (kind) {
    case 'n': result.value = '\n'; return result;
    case 'r': result.value = '\r'; return result;
    case 't': result.value = '\t'; return result;
    case '0': result.value = 0; return result;
    case '\\': case '\'': case '"': result.value = static_cast<unsigned char>(kind); return result;
    case 'x':
        result.byte = true;
        while (result.width < 4 && is_hex_digit(at(result.width))) {
            result.value = result.value * 16 + hex_value(at(result.width));
            ++result.width;
        }
        if (result.width != 4) result.status = EscapeRead::Status::BadByte;
        return result;
    case 'u': {
        result.scalar = true;
        if (at(2) != '{') {
            result.status = EscapeRead::Status::BadUnicode;
            return result;
        }
        std::size_t i = 3;
        while (i < text.size() && is_hex_digit(text[i]) && i < 3 + 7) {
            result.value = result.value * 16 + hex_value(text[i]);
            ++i;
        }
        const auto digits = i - 3;
        if (at(i) != '}' || digits == 0 || digits > 6) {
            // The span runs through a `}` a few bytes on, so a backslash-u{zz}
            // is one error and its brace closes nothing else.
            auto close = i;
            while (close < text.size() && close < i + 8 && text[close] != '}' && text[close] != '"' &&
                   text[close] != '\'' && text[close] != '\\' && static_cast<unsigned char>(text[close]) < 0x80)
                ++close;
            result.width = at(close) == '}' ? close + 1 : i;
            result.status = EscapeRead::Status::BadUnicode;
            return result;
        }
        result.width = i + 1;
        if (result.value > 0x10FFFF || (result.value >= 0xD800 && result.value <= 0xDFFF))
            result.status = EscapeRead::Status::NotScalar;
        return result;
    }
    default:
        result.width = std::min(text.size(), 1 + lead_width(static_cast<unsigned char>(kind)));
        result.status = EscapeRead::Status::Unknown;
        return result;
    }
}

void append_utf8(std::string& out, std::uint32_t value) {
    if (value < 0x80) {
        out += static_cast<char>(value);
    } else if (value < 0x800) {
        out += static_cast<char>(0xC0 | (value >> 6));
        out += static_cast<char>(0x80 | (value & 0x3F));
    } else if (value < 0x10000) {
        out += static_cast<char>(0xE0 | (value >> 12));
        out += static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (value & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (value >> 18));
        out += static_cast<char>(0x80 | ((value >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (value & 0x3F));
    }
}

// The decoded bytes of a valid escape: one byte, or a code point's UTF-8.
void append_escape(std::string& out, const EscapeRead& escape) {
    if (escape.scalar) append_utf8(out, escape.value);
    else out += static_cast<char>(escape.value);
}

// The offset of the first byte of `text` that does not begin a valid UTF-8
// sequence, or npos.
std::size_t first_invalid_utf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80) {
            ++i;
            continue;
        }
        const auto width = lead_width(lead);
        const auto second = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        bool valid = lead >= 0xC2 && lead <= 0xF4 && i + width <= text.size() &&
                     !(lead == 0xE0 && second < 0xA0) && !(lead == 0xED && second > 0x9F) &&
                     !(lead == 0xF0 && second < 0x90) && !(lead == 0xF4 && second > 0x8F);
        for (std::size_t k = 1; valid && k < width; ++k) {
            const auto continuation = static_cast<unsigned char>(text[i + k]);
            valid = continuation >= 0x80 && continuation <= 0xBF;
        }
        if (!valid) return i;
        i += width;
    }
    return std::string_view::npos;
}

std::string hex_digits(std::uint32_t value, int minimum) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string text;
    for (int shift = 20; shift >= 0; shift -= 4) {
        if (!text.empty() || (value >> shift) != 0 || shift < minimum * 4) text += digits[(value >> shift) & 0xF];
    }
    return text;
}

// Keep declaration order within each initial byte: longer symbols like
// "===" must still be tried before their shorter prefixes.
template <std::size_t N>
struct Spellings {
    std::array<std::string_view, N> entries{};
    std::array<std::size_t, 257> offsets{};

    constexpr explicit Spellings(std::array<std::string_view, N> words) {
        for (auto word : words) ++offsets[static_cast<unsigned char>(word.front()) + 1];
        for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
        auto next = offsets;
        for (auto word : words) entries[next[static_cast<unsigned char>(word.front())]++] = word;
    }

    std::span<const std::string_view> starting_with(char initial) const {
        const auto c = static_cast<unsigned char>(initial);
        return {entries.data() + offsets[c], offsets[c + 1] - offsets[c]};
    }
};

constexpr Spellings keywords{std::to_array<std::string_view>({
    "let", "const", "export", "override", "func", "module", "class", "import", "new",
    "destroy", "if", "else", "while", "do", "for", "in", "break", "continue", "return", "true", "false",
    "as", "is", "nil", "enum", "match", "and", "or", "interface", "implements",
    "static", "singleton",
    // docs/design/Expressions030.md: the negation word and the type query.
    "not", "typeof",
})};

constexpr Spellings compound_symbols{std::to_array<std::string_view>({
    "===", "<<=", ">>=",
    // docs/design/Expressions030.md, Value inequality: before "!=".
    "!==",
    "->", "=>", "==", "!=", "<=", ">=", "&&", "||",
    // docs/design/Matching030.md: optional access and coalescing.
    "?.", "??",
    "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|=",
})};

bool is_keyword(std::string_view name) {
    const auto candidates = keywords.starting_with(name.front());
    return std::ranges::find(candidates, name) != candidates.end();
}

// Thrown inside the lexer after an error is recorded, to abandon the token
// being scanned; the lexer goes on with the next one.
struct Skipped {};

class Lexer {
public:
    Lexer(std::string_view source, const std::string& file, bool template_neura = false)
        : source_(source), file_(file), template_neura_(template_neura) {}

    std::vector<Token> run(std::vector<Diagnostic>* diagnostics = nullptr) {
        if (source_.starts_with("\xEF\xBB\xBF")) {
            offset_ = line_start_ = 3;
        }
        std::vector<Token> tokens;
        while (offset_ < source_.size()) {
            const char c = peek();
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                advance();
                continue;
            }
            if (c == '/' && peek(1) == '/') {
                comment();
                continue;
            }
            if (template_neura_ && c == '/' && peek(1) == '*') {
                const auto close = source_.find("*/", offset_ + 2);
                const auto end = close == std::string_view::npos ? source_.size() : close + 2;
                while (offset_ < end) advance_text();
                documentation_.reset();
                continue;
            }
            Span start = location();
            if (c == '{') {
                if (const auto body = island::start(tokens)) {
                    tokens.push_back(scan_island(std::move(start), *body, diagnostics != nullptr));
                    documentation_.reset();
                    continue;
                }
            }
            TokenKind kind;
            const NumericSuffix* suffix = nullptr;
            try {
                kind = scan(start, suffix);
            } catch (const Skipped&) {
                documentation_.reset();
                parts_.reset();
                continue;
            }
            start.length = offset_ - start.offset;
            std::shared_ptr<const DocComment> documentation;
            if (documentation_ && start.line == documentation_end_line_ + 1) {
                documentation = std::make_shared<DocComment>(std::move(*documentation_));
            }
            documentation_.reset();
            tokens.push_back({kind, std::string(source_.substr(start.offset, start.length)),
                              std::move(start), std::move(documentation),
                              std::exchange(parts_, nullptr), suffix});
            // Estimate one token per six bytes after a short prefix. Delay
            // and cap the reserve for files dominated by comments or islands.
            if (tokens.size() == 64) {
                const auto remaining = source_.size() - offset_;
                tokens.reserve(tokens.size() + std::min<std::size_t>(8192, remaining / 6 + 1));
            }
        }
        if (!errors_.empty()) {
            if (!diagnostics) throw combined();
            diagnostics->insert(diagnostics->end(), errors_.begin(), errors_.end());
        }
        tokens.push_back({TokenKind::End, {}, location()});
        return tokens;
    }

private:
    char peek(std::size_t ahead = 0) const {
        return offset_ + ahead < source_.size() ? source_[offset_ + ahead] : '\0';
    }

    char advance() {
        const char c = source_[offset_++];
        if (c == '\r' || c == '\n') line_start_ = offset_;
        if (c == '\r' || (c == '\n' && (offset_ < 2 || source_[offset_ - 2] != '\r'))) {
            ++line_;
            column_ = 1;
        } else if (c != '\n') {
            ++column_;
        }
        return c;
    }

    Span location() const { return {file_, line_, column_, offset_, 0}; }

    Token scan_island(Span span, island::Start body, bool recovering) {
        const auto begin = span.offset + 1;
        const auto close = island::close(source_, begin, body.kind);
        auto end = close.value_or(source_.size());
        if (!close) {
            auto opening = span;
            opening.length = 1;
            if (body.kind == TokenKind::SqlIsland) {
                auto problem = Diagnostic(opening, "unterminated SQL island").with_code("E1045");
                if (const auto open = island::unclosed_sql(source_, begin)) {
                    // Point at the construct that swallowed the closing '}'.
                    Span at = opening;
                    for (auto i = span.offset; i < open->first; ++i) {
                        const char c = source_[i];
                        if (c == '\n' || (c == '\r' && (i + 1 >= source_.size() || source_[i + 1] != '\n'))) {
                            ++at.line;
                            at.column = 1;
                        } else if (c != '\r') ++at.column;
                    }
                    at.offset = open->first;
                    at.length = 1;
                    problem.label(at, open->second);
                } else problem.label("this SQL island has no closing '}'");
                report(std::move(problem));
            }
            else
                report(Diagnostic(opening, "unterminated template or stylesheet").with_code("E0241")
                    .label("this body has no closing '}'"));
            if (!recovering) throw combined();
            end = island::recover(source_, span.offset, body.declaration);
        }
        const auto limit = end + (close ? 1 : 0);
        while (offset_ < limit) advance_text();
        span.length = limit - span.offset;
        return {body.kind, std::string(source_.substr(begin, end - begin)), std::move(span)};
    }

    // The first error, carrying the others (Tooling.md, Diagnostics).
    Diagnostic combined() const {
        auto first = errors_.front();
        for (std::size_t i = 1; i < errors_.size(); ++i) first.also(errors_[i]);
        return first;
    }

    // Records a lexical error and goes on, up to error_limit() errors.
    void report(Diagnostic error) {
        errors_.push_back(std::move(error));
        if (errors_.size() >= error_limit()) throw combined();
    }

    // Skips the code point at the current offset, which is not a line end.
    void skip_code_point() {
        ++offset_;
        while (offset_ < source_.size() && (static_cast<unsigned char>(source_[offset_]) & 0xC0) == 0x80) ++offset_;
        ++column_;
    }

    // The code point at the current offset as U+XXXX, for a label.
    std::string code_point() const {
        const auto lead = static_cast<unsigned char>(peek());
        std::uint32_t value = lead;
        std::size_t width = 1;
        if (lead >= 0xF0) { value = lead & 0x07; width = 4; }
        else if (lead >= 0xE0) { value = lead & 0x0F; width = 3; }
        else if (lead >= 0xC0) { value = lead & 0x1F; width = 2; }
        for (std::size_t i = 1; i < width; ++i) value = (value << 6) | (static_cast<unsigned char>(peek(i)) & 0x3F);
        constexpr char digits[] = "0123456789ABCDEF";
        std::string hex;
        for (int shift = value > 0xFFFF ? 20 : 12; shift >= 0; shift -= 4) hex += digits[(value >> shift) & 0xF];
        return "U+" + hex;
    }

    void comment() {
        const auto start = location();
        const auto indent = source_.substr(line_start_, offset_ - line_start_);
        const bool standalone_doc = peek(2) == '/' && indent.find_first_not_of(" \t") == std::string_view::npos;
        while (offset_ < source_.size() && peek() != '\n' && peek() != '\r') {
            advance_text();
        }
        if (!standalone_doc) {
            documentation_.reset();
            return;
        }
        auto text = source_.substr(start.offset + 3, offset_ - start.offset - 3);
        if (text.starts_with(' ')) text.remove_prefix(1);
        if (documentation_ && start.line == documentation_end_line_ + 1) {
            documentation_->text += '\n';
        } else {
            documentation_ = DocComment{start, {}};
        }
        documentation_->text += text;
        documentation_->span.length = offset_ - documentation_->span.offset;
        documentation_end_line_ = start.line;
    }

    void advance_text() {
        const auto lead = static_cast<unsigned char>(peek());
        if (lead < 0x80) {
            advance();
            return;
        }

        const std::size_t width = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        const auto second = static_cast<unsigned char>(peek(1));
        bool valid = lead >= 0xC2 && lead <= 0xF4
            && !(lead == 0xE0 && second < 0xA0)
            && !(lead == 0xED && second > 0x9F)
            && !(lead == 0xF0 && second < 0x90)
            && !(lead == 0xF4 && second > 0x8F);
        for (std::size_t i = 1; valid && i < width; ++i) {
            const auto continuation = static_cast<unsigned char>(peek(i));
            valid = continuation >= 0x80 && continuation <= 0xBF;
        }
        if (!valid) {
            auto invalid = location();
            invalid.length = 1;
            report(Diagnostic(std::move(invalid), "invalid UTF-8").with_code("E0102")
                .label("this byte does not begin a valid UTF-8 sequence")
                .note("Neura source files are UTF-8 text"));
            ++offset_;
            ++column_;
            return;
        }
        offset_ += width;
        ++column_;
    }

    TokenKind scan(const Span& start, const NumericSuffix*& suffix) {
        // A byte literal, b'A' (Expressions.md, Byte literals): a `b` that
        // begins a token and touches a quote. `ab'A'` is the name `ab` and
        // `b 'A'` the name `b`, each followed by a character literal.
        if (peek() == 'b' && peek(1) == '\'') {
            return character(start, true);
        }
        if (is_name_start(peek())) {
            do {
                advance();
            } while (is_name_char(peek()));
            const auto name = source_.substr(start.offset, offset_ - start.offset);
            return is_keyword(name) ? TokenKind::Keyword : TokenKind::Identifier;
        }
        if (is_digit(peek())) {
            return number(suffix);
        }
        if (peek() == '"') {
            return string(start);
        }
        if (peek() == '$' && peek(1) == '"') {
            return interpolated(start);
        }
        if (peek() == '\'') {
            return character(start);
        }
        if (peek() == '.' && peek(1) == '.') {
            advance();
            advance();
            // `...`, and `..=` (docs/design/Expressions030.md, Ranges with `..=`).
            if (peek() == '.' || peek() == '=') advance();
            return TokenKind::Symbol;
        }
        const auto remaining = source_.substr(offset_);
        for (const auto op : compound_symbols.starting_with(peek())) {
            if (remaining.starts_with(op)) {
                for (std::size_t i = 0; i < op.size(); ++i) advance();
                return TokenKind::Symbol;
            }
        }
        // '#' is the retired tag sigil: the parser reports it (E0272).
        constexpr std::string_view symbols = "(){}[]:;,.?=+-*/%!<>&|^~#";
        if (symbols.find(peek()) != std::string_view::npos) {
            advance();
            return TokenKind::Symbol;
        }
        auto invalid = start;
        if (peek() >= '!' && peek() <= '~') {
            invalid.length = 1;
            report(Diagnostic(std::move(invalid), "invalid character '" + std::string(1, peek()) + "'")
                .with_code("E0101").label("not a token of the language"));
            advance();
            throw Skipped{};
        }
        const auto lead = static_cast<unsigned char>(peek());
        if (lead < 0x80) {
            invalid.length = 1;
            report(Diagnostic(std::move(invalid), "invalid source character").with_code("E0101")
                .label("a control character is not valid here"));
            advance();
            throw Skipped{};
        }
        const auto before = offset_;
        advance_text();
        if (offset_ == before + 1 && errors_.size() && errors_.back().code() == "E0102") throw Skipped{};
        invalid.length = offset_ - before;
        offset_ = before;
        --column_;
        const auto name = code_point();
        const std::string text(source_.substr(before, invalid.length));
        auto error = Diagnostic(invalid, "invalid source character").with_code("E0101")
            .label(name + " is not valid here");
        // Typographic quotes, as a word processor writes them. The characters
        // are spelled as their UTF-8 bytes, so that the comparisons do not
        // depend on the compiler's execution character set.
        if (text == "\xE2\x80\x9C" || text == "\xE2\x80\x9D") // U+201C, U+201D
            error.suggest("use an ASCII double quote", invalid, "\"", Applicability::MaybeIncorrect);
        else if (text == "\xE2\x80\x98" || text == "\xE2\x80\x99") // U+2018, U+2019
            error.note("a byte literal uses the ASCII quote ', as in b'a', and a string uses '\"'");
        else if (text == "\xE2\x88\x92" || text == "\xE2\x80\x93") // U+2212, U+2013
            error.suggest("use an ASCII minus sign", invalid, "-", Applicability::MaybeIncorrect);
        else if (text == "\xC2\xA0") // U+00A0
            error.suggest("use an ordinary space", invalid, " ", Applicability::MachineApplicable);
        report(std::move(error));
        skip_code_point();
        throw Skipped{};
    }

    [[noreturn]] void misplaced_digit_separator() {
        auto invalid = location();
        invalid.length = 1;
        report(Diagnostic(std::move(invalid), "misplaced digit separator").with_code("E0106")
            .label("a digit separator must be between two digits of one digit group"));
        do {
            advance();
        } while (is_name_char(peek()) || peek() == '\'');
        throw Skipped{};
    }

    void number_digits() {
        const auto start = offset_;
        while (is_digit(peek()) || peek() == '\'') {
            if (peek() == '\'' && (offset_ == start || !is_digit(peek(1)))) misplaced_digit_separator();
            advance();
        }
    }

    TokenKind number(const NumericSuffix*& suffix) {
        number_digits();
        auto kind = TokenKind::Integer;
        if (peek() == '.' && (is_digit(peek(1)) || peek(1) == '\'')) {
            kind = TokenKind::Float;
            advance();
            number_digits();
        }
        if (peek() == 'e' || peek() == 'E') {
            auto exponent = location();
            kind = TokenKind::Float;
            advance();
            if (peek() == '+' || peek() == '-') {
                advance();
            }
            if (!is_digit(peek()) && peek() != '\'') {
                exponent.length = offset_ - exponent.offset;
                report(Diagnostic(std::move(exponent), "expected digits in numeric exponent").with_code("E0105")
                    .label("an exponent needs at least one digit"));
                while (is_name_char(peek())) advance();
                throw Skipped{};
            }
            number_digits();
        }
        if (is_name_start(peek())) {
            auto spelling = location();
            while (is_name_char(peek())) advance();
            spelling.length = offset_ - spelling.offset;
            const auto name = source_.substr(spelling.offset, spelling.length);
            const auto found = std::ranges::find(numeric_suffixes, name, &NumericSuffix::spelling);
            if (peek() == '\'') misplaced_digit_separator();
            if (found == std::end(numeric_suffixes)) {
                report(Diagnostic(std::move(spelling), "unknown numeric suffix '" + std::string(name) + "'")
                    .with_code("E0105").label("not a supported literal type suffix")
                    .help("separate the number from a following name with a space or an operator"));
                throw Skipped{};
            }
            if (kind == TokenKind::Float && found->kind == TokenKind::Integer) {
                report(Diagnostic(std::move(spelling), "integer suffix on a floating-point literal").with_code("E0107")
                    .label("an integer suffix requires a number without a fraction or exponent"));
                throw Skipped{};
            }
            suffix = found;
            kind = found->kind;
        }
        return kind;
    }

    // Character literals (docs/lang/Types.md, Characters): one Unicode
    // scalar value between single quotes, written as itself or as one
    // escape. The token is an Integer whose text is the literal as written,
    // so the formatter writes it back; decode_scalar_literal gives its
    // value.
    static constexpr std::string_view character_escapes =
        "the escapes are \\n, \\r, \\t, \\0, \\\\, \\', \\\", \\xHH with two hexadecimal digits up to 7F, "
        "and \\u{H} with one to six hexadecimal digits";
    static constexpr std::string_view byte_escapes =
        "the escapes are \\n, \\r, \\t, \\0, \\\\, \\', \\\", and \\xHH with two hexadecimal digits";
    static constexpr std::string_view string_escapes =
        "the escapes are \\n, \\r, \\t, \\0, \\\\, \\', \\\", \\xHH with two hexadecimal digits, and "
        "\\u{H} with one to six hexadecimal digits";

    // A malformed Unicode escape (E0268), at the escape.
    static Diagnostic unicode_escape_error(Span escape) {
        return Diagnostic(std::move(escape), "invalid Unicode escape").with_code("E0268")
            .label("a Unicode escape is \\u{...} with one to six hexadecimal digits")
            .help("write a code point in braces, such as \\u{E9} or \\u{1F600}");
    }

    // A Unicode escape whose value is a surrogate or above U+10FFFF (E0269).
    static Diagnostic scalar_escape_error(Span escape, std::uint32_t value) {
        const bool surrogate = value >= 0xD800 && value <= 0xDFFF;
        return Diagnostic(std::move(escape), "Unicode escape is not a Unicode scalar value").with_code("E0269")
            .label(surrogate ? "U+" + hex_digits(value, 4) + " is a surrogate code point"
                             : "this value is above U+10FFFF")
            .note("a Unicode escape names a scalar value: U+0000 to U+D7FF or U+E000 to U+10FFFF");
    }

    static constexpr std::size_t utf8_width(unsigned char lead) {
        return lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
    }

    // A character literal 'A', or with `byte` a byte literal b'A': the
    // same body after the `b`, without \u{...} escapes and limited to one
    // byte (CoreLanguage.md, Byte literals). The token is an Integer whose
    // text is the literal as written.
    TokenKind character(Span start, bool byte = false) {
        const std::string noun = byte ? "byte literal" : "character literal";
        const std::string prefix = byte ? "b" : "";
        const auto escapes = byte ? byte_escapes : character_escapes;
        if (byte) advance();
        // Find the closing quote on this line; a backslash takes the byte
        // after it, so '\'' closes at its third quote.
        std::size_t end = offset_ + 1;
        while (end < source_.size() && source_[end] != '\n' && source_[end] != '\r' && source_[end] != '\'') {
            if (source_[end] == '\\' && end + 1 < source_.size() && source_[end + 1] != '\n' &&
                source_[end + 1] != '\r')
                ++end;
            ++end;
        }
        const bool closed = end < source_.size() && source_[end] == '\'';
        const auto content = source_.substr(offset_ + 1, end - offset_ - 1);
        // Consumes the literal through its closing quote, or to the line end.
        const auto finish = [&] {
            advance();
            while (offset_ < end) advance_text();
            if (closed) advance();
        };
        const auto malformed = [&](Diagnostic error) {
            finish();
            report(std::move(error));
            throw Skipped{};
        };
        auto literal = start;
        literal.length = (closed ? end + 1 : end) - start.offset;
        // The opening quote, after the `b` of a byte literal.
        auto quote = location();
        quote.length = 1;
        if (!closed) {
            finish();
            report(Diagnostic(quote, "unterminated " + noun).with_code("E0261")
                .label("this " + noun + " is not closed")
                .label(location(), offset_ >= source_.size() ? "the file ends here" : "the line ends here")
                .note("a " + noun + " is one character or one escape between single quotes, such as " + prefix +
                      "'a' or " + prefix + "'\\n'"));
            throw Skipped{};
        }
        // Invalid UTF-8 inside the literal is one E0102 at its first bad
        // byte, and the literal is skipped whole: no error per byte, and none
        // for the literal's length.
        if (const auto bad = first_invalid_utf8(content); bad != std::string_view::npos) {
            auto invalid = quote;
            invalid.offset += 1 + bad;
            invalid.column += 1 + bad;
            invalid.length = 1;
            advance();
            while (offset_ < end) {
                ++offset_;
                ++column_;
            }
            advance();
            report(Diagnostic(std::move(invalid), "invalid UTF-8").with_code("E0102")
                .label("this byte does not begin a valid UTF-8 sequence")
                .note("Neura source files are UTF-8 text"));
            throw Skipped{};
        }
        if (content.empty()) {
            // Three quotes in a row most likely mean a quote character.
            if (peek(2) == '\'') {
                literal.length = prefix.size() + 3;
                end = offset_ + 2;
                malformed(Diagnostic(literal, "empty " + noun).with_code("E0261")
                    .label("the first two quotes enclose nothing")
                    .suggest("escape the quote character", literal, prefix + "'\\''", Applicability::MaybeIncorrect));
            }
            malformed(Diagnostic(literal, "empty " + noun).with_code("E0261")
                .label("a " + noun + " holds one character")
                .help("write one character or one escape, such as " + prefix + "'a' or " + prefix + "'\\0'"));
        }
        const auto first = static_cast<unsigned char>(content.front());
        if (first == '\\') {
            const auto read = read_escape(content);
            auto escape = quote;
            escape.offset += 1;
            escape.column += 1;
            // A short \\x escape is shown with the two bytes after `x`.
            escape.length = std::min(read.status == EscapeRead::Status::BadByte ? std::size_t{4} : read.width,
                                     content.size());
            // A byte literal has no Unicode escape: \xHH writes its byte.
            if (byte && read.scalar) {
                auto error = Diagnostic(escape, "unknown escape in byte literal").with_code("E0261")
                    .label("a byte literal has no \\u escape");
                if (read.status == EscapeRead::Status::Ok && read.value <= 0xFF)
                    error.help("write the byte as \\x" + hex_digits(read.value, 2) + ", as in b'\\x" +
                               hex_digits(read.value, 2) + "'");
                else
                    error.help("a byte literal writes a byte as \\xHH, with two hexadecimal digits up to FF");
                malformed(std::move(error.note(std::string(escapes))));
            }
            switch (read.status) {
            case EscapeRead::Status::Ok: break;
            case EscapeRead::Status::BadUnicode: malformed(unicode_escape_error(escape)); break;
            case EscapeRead::Status::NotScalar: malformed(scalar_escape_error(escape, read.value)); break;
            default:
                malformed(Diagnostic(escape, read.byte ? "invalid \\x escape in " + noun
                                                       : "unknown escape in " + noun)
                    .with_code("E0261")
                    .label(read.byte ? "\\x takes exactly two hexadecimal digits" : "unknown escape")
                    .note(std::string(escapes)));
                break;
            }
            // A character's \x escape is an ASCII character: a byte above 7F
            // is no scalar value on its own.
            if (!byte && read.byte && read.value > 0x7F) {
                malformed(Diagnostic(escape, "\\x escape above 7F in a character literal").with_code("E0261")
                    .label("a character literal's \\x escape names an ASCII character")
                    .help("write the code point as a Unicode escape, \\u{" + hex_digits(read.value, 2) +
                          "}, or use a byte literal, b'\\x" + hex_digits(read.value, 2) + "', for the byte")
                    .note(std::string(escapes)));
            }
            if (content.size() == read.width) {
                finish();
                return TokenKind::Integer;
            }
        } else if (first >= 0x80) {
            if (content.size() == utf8_width(first)) {
                const auto before = errors_.size();
                finish();
                // Invalid UTF-8 is E0102, which advance_text reported.
                if (errors_.size() != before) throw Skipped{};
                // One character outside ASCII is a character literal.
                if (!byte) return TokenKind::Integer;
                report(Diagnostic(literal, noun + " is not one byte").with_code("E0260")
                    .label("this character is not ASCII")
                    .help("use a character literal, without the b, for a Unicode character, or a string literal "
                          "for text")
                    .note("a byte literal names one byte; \\xHH writes any byte"));
                throw Skipped{};
            }
        } else if (first < 0x20 || first == 0x7F) {
            auto error = Diagnostic(literal, "control character in " + noun).with_code("E0261")
                .label(first == '\t' ? "a tab is written \\t" : "a control character is written as an escape")
                .note(std::string(escapes));
            if (first == '\t' && content.size() == 1)
                error.suggest("write the escape", literal, prefix + "'\\t'", Applicability::MachineApplicable);
            malformed(std::move(error));
        } else if (content.size() == 1) {
            finish();
            return TokenKind::Integer;
        }
        auto error = Diagnostic(literal, noun + " holds more than one character").with_code("E0261")
            .label("a " + noun + " holds one character");
        if (content.find_first_of("\\\"") == std::string_view::npos)
            error.suggest("use double quotes for a string", literal, "\"" + std::string(content) + "\"",
                          Applicability::MaybeIncorrect);
        else
            error.help("use a string literal, in double quotes, for text");
        malformed(std::move(error));
        throw Skipped{}; // not reached: malformed throws, which the compiler cannot see through the lambda
    }

    // The `\\x` escapes of a literal's text: where each one's byte is in
    // the decoded text, and its span (docs/lang/CoreLanguage.md, Escapes).
    struct ByteEscape {
        std::size_t at = 0;
        Span span;
        std::uint32_t value = 0;
    };

    // E0270 when `\\x` escapes leave `decoded` invalid UTF-8; `literal` is
    // the literal's span. The label names the escape where the first
    // invalid sequence starts.
    void check_byte_escapes(const std::string& decoded, const std::vector<ByteEscape>& escapes, Span literal) {
        if (escapes.empty()) return;
        const auto invalid = first_invalid_utf8(decoded);
        if (invalid == std::string_view::npos) return;
        const ByteEscape* culprit = &escapes.front();
        for (const auto& escape : escapes)
            if (escape.at <= invalid) culprit = &escape;
        auto error = Diagnostic(std::move(literal), "string literal escapes do not form valid UTF-8").with_code("E0270")
            .label(culprit->span, "this byte does not form a valid UTF-8 sequence here")
            .note("a string holds UTF-8 text: \\xHH escapes must together form UTF-8 sequences, as "
                  "\\xC3\\xA9 does for U+00E9");
        if (culprit->value >= 0x80)
            error.suggest("to write the code point U+" + hex_digits(culprit->value, 4) + ", use a Unicode escape",
                          culprit->span, "\\u{" + hex_digits(culprit->value, 2) + "}", Applicability::MaybeIncorrect);
        report(std::move(error));
    }

    // One escape of a string literal at the current offset: its decoded
    // bytes are appended to `decoded`, or an error is reported. Leaves the
    // offset after the escape.
    void string_escape(std::string& decoded, std::vector<ByteEscape>& bytes) {
        auto escape = location();
        const auto read = read_escape(source_.substr(offset_));
        escape.length = read.width;
        if (read.status == EscapeRead::Status::Ok) {
            if (read.byte) bytes.push_back({decoded.size(), escape, read.value});
            append_escape(decoded, read);
            for (std::size_t i = 0; i < read.width; ++i) advance();
            return;
        }
        if (read.status == EscapeRead::Status::BadUnicode) {
            report(unicode_escape_error(escape));
        } else if (read.status == EscapeRead::Status::NotScalar) {
            report(scalar_escape_error(escape, read.value));
        } else {
            const bool more = read.status != EscapeRead::Status::End;
            escape.length = more && !read.byte ? 2 : read.width;
            auto error = Diagnostic(escape, "invalid string escape").with_code("E0104")
                .label(read.byte ? "\\x takes exactly two hexadecimal digits" : "unknown escape")
                .note(std::string(string_escapes));
            if (more && !read.byte) {
                escape.length = 1;
                error.suggest("to write a backslash, escape it", escape, "\\\\", Applicability::MaybeIncorrect);
            }
            report(std::move(error));
            if (!more) {
                advance();
                return;
            }
            if (!read.byte) {
                advance();
                advance_text();
                return;
            }
        }
        for (std::size_t i = 0; i < read.width; ++i) advance();
    }

    TokenKind string(Span start) {
        advance();
        std::string decoded;
        std::vector<ByteEscape> bytes;
        while (offset_ < source_.size() && peek() != '\n' && peek() != '\r') {
            if (peek() == '"') {
                advance();
                auto literal = start;
                literal.length = offset_ - start.offset;
                check_byte_escapes(decoded, bytes, literal);
                return TokenKind::String;
            }
            if (peek() == '\0') {
                auto invalid = location();
                invalid.length = 1;
                report(Diagnostic(std::move(invalid), "null byte in string literal").with_code("E0104")
                    .label("a string cannot contain a null byte"));
                advance();
                continue;
            }
            if (peek() == '\\') {
                string_escape(decoded, bytes);
                continue;
            }
            const auto before = offset_;
            advance_text();
            decoded.append(source_.substr(before, offset_ - before));
        }
        // The string runs to the end of its line: label the opening quote,
        // and offer the closing one where the line ends, before a final ';'
        // that more likely ends the statement than the text.
        Span end = location();
        auto close = end;
        auto last = close.offset;
        while (last > start.offset + 1 && (source_[last - 1] == ' ' || source_[last - 1] == '\t')) --last;
        if (last > start.offset + 1 && source_[last - 1] == ';') {
            close.column -= close.offset - (last - 1);
            close.offset = last - 1;
        }
        start.length = 1;
        report(Diagnostic(start, "unterminated string literal").with_code("E0103")
            .label("this string is not closed")
            .label(end, "the line ends here")
            .note("a string literal ends on the line where it starts")
            .suggest("close the string", close, "\"", Applicability::MaybeIncorrect));
        throw Skipped{};
    }

    // Interpolated strings (docs/design/Calls030.md, Interpolated strings).
    // The literal is one line. Outside holes it has the escapes of a string
    // literal, and `{{` and `}}` are braces. A hole is lexed with this
    // lexer, token by token, so a nested literal is one token of it; the
    // first ':' outside brackets begins the specification.
    static constexpr std::size_t interpolation_limit = 8;

    bool line_end() const { return offset_ >= source_.size() || peek() == '\n' || peek() == '\r'; }

    [[noreturn]] void unterminated(Span start) {
        Span end = location();
        start.length = 2;
        report(Diagnostic(start, "unterminated string literal").with_code("E0103")
            .label("this interpolated string is not closed")
            .label(end, "the line ends here")
            .note("an interpolated string, its holes included, ends on the line where it starts"));
        throw Skipped{};
    }

    void malformed(Span at, const std::string& message, const std::string& label) {
        report(Diagnostic(std::move(at), message).with_code("E0227").label(label));
    }

    [[noreturn]] void malformed_and_skip(Span at, const std::string& message, const std::string& label) {
        malformed(std::move(at), message, label);
        while (!line_end()) advance_text();
        throw Skipped{};
    }

    TokenKind interpolated(Span start) {
        if (++interpolation_depth_ > interpolation_limit) {
            auto at = start;
            at.length = 2;
            --interpolation_depth_;
            malformed_and_skip(at, "interpolated strings nest deeper than eight",
                               "this literal is the ninth level of nesting");
        }
        struct Depth {
            std::size_t& depth;
            ~Depth() { --depth; }
        } depth{interpolation_depth_};
        advance();
        advance();
        auto parts = std::make_shared<std::vector<InterpolationPart>>();
        std::string text;
        std::vector<ByteEscape> bytes;
        Span text_start = location();
        const auto flush = [&] {
            if (offset_ == text_start.offset) return;
            auto span = text_start;
            span.length = offset_ - text_start.offset;
            check_byte_escapes(text, bytes, span);
            bytes.clear();
            parts->push_back({InterpolationPart::Kind::Text, span, std::exchange(text, {}), {}, {}, std::nullopt});
        };
        while (!line_end()) {
            const char c = peek();
            if (c == '"') {
                flush();
                advance();
                parts_ = std::move(parts);
                return TokenKind::String;
            }
            if (c == '\\') {
                string_escape(text, bytes);
                continue;
            }
            if (c == '{' && peek(1) == '{') {
                text += '{';
                advance();
                advance();
                continue;
            }
            if (c == '}' && peek(1) == '}') {
                text += '}';
                advance();
                advance();
                continue;
            }
            if (c == '{') {
                flush();
                parts->push_back(hole(start, false));
                text_start = location();
                continue;
            }
            if (c == '}') {
                auto at = location();
                at.length = 1;
                report(Diagnostic(at, "malformed interpolated string").with_code("E0227")
                    .label("a single '}' closes no hole")
                    .suggest("double it to write a brace", at, "}}", Applicability::MaybeIncorrect));
                text += '}';
                advance();
                continue;
            }
            if (c == '\0') {
                auto invalid = location();
                invalid.length = 1;
                report(Diagnostic(std::move(invalid), "null byte in string literal").with_code("E0104")
                    .label("a string cannot contain a null byte"));
                advance();
                continue;
            }
            const auto before = offset_;
            advance_text();
            text += source_.substr(before, offset_ - before);
        }
        unterminated(start);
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
                   token.text == "true" || token.text == "false" || token.text == "nil";
        case TokenKind::Symbol:
            return token.text == "(" || token.text == "[" || token.text == "{" || token.text == "-" ||
                   token.text == "!" || token.text == "~" || token.text == "++" || token.text == "--";
        default:
            return false;
        }
    }

    // A hole from its '{' through its '}'. A nested hole, in a
    // specification, has no specification of its own.
    InterpolationPart hole(Span literal, bool nested) {
        InterpolationPart part{InterpolationPart::Kind::Hole, location(), {}, {}, {}, std::nullopt};
        advance();
        std::vector<char> brackets;
        std::optional<Span> conditional;
        std::optional<Span> question;
        // A '?' followed by '!': the conditional's unless 'is' follows, which
        // makes `x? !is T` the negated type test of a propagated value.
        std::optional<Span> bang;
        while (true) {
            while (peek() == ' ' || peek() == '\t') advance();
            if (line_end()) unterminated(literal);
            if (peek() == '/' && (peek(1) == '/' || peek(1) == '*')) {
                auto at = location();
                at.length = 2;
                malformed_and_skip(at, "malformed interpolated string", "a hole contains no comment");
            }
            if (brackets.empty() && (peek() == '}' || peek() == ':')) break;
            auto start = location();
            const NumericSuffix* suffix = nullptr;
            const auto kind = scan(start, suffix);
            start.length = offset_ - start.offset;
            Token token{kind, std::string(source_.substr(start.offset, start.length)),
                        std::move(start), nullptr, std::exchange(parts_, nullptr), suffix};
            // A top-level '?' is a conditional's when the next token can
            // begin an expression, and otherwise a postfix propagation,
            // which ends no hole (docs/design/Matching030.md).
            if (bang) {
                if (!conditional && !(kind == TokenKind::Keyword && token.text == "is")) conditional = bang;
                bang.reset();
            }
            if (question && !conditional && begins_expression(token)) {
                if (kind == TokenKind::Symbol && token.text == "!") bang = question;
                else conditional = question;
            }
            question.reset();
            if (kind == TokenKind::Symbol && token.text == "?" && brackets.empty()) {
                question = token.span;
            } else if (kind == TokenKind::Symbol && token.text.size() == 1) {
                const char c = token.text.front();
                if (c == '(' || c == '[' || c == '{') {
                    brackets.push_back(c);
                } else if (c == ')' || c == ']' || c == '}') {
                    const char open = c == ')' ? '(' : c == ']' ? '[' : '{';
                    if (brackets.empty() || brackets.back() != open)
                        malformed_and_skip(token.span, "malformed interpolated string",
                                           brackets.empty() ? "this bracket closes nothing in the hole"
                                                            : "this bracket does not close the '" +
                                                                  std::string(1, brackets.back()) + "' before it");
                    brackets.pop_back();
                }
            }
            part.tokens.push_back(std::move(token));
        }
        const auto close = location();
        if (part.tokens.empty()) {
            auto at = part.span;
            at.length = offset_ - at.offset + 1;
            malformed_and_skip(at, "malformed interpolated string", "an empty hole");
        }
        if (bang && !conditional) conditional = bang;
        if (conditional) {
            // The conditional runs to the hole's '}', past the ':' that ended
            // its expression.
            const auto& first = part.tokens.front().span;
            auto end = source_.find('}', offset_);
            const auto line = source_.find_first_of("\r\n", offset_);
            if (end == std::string_view::npos || (line != std::string_view::npos && line < end)) end = offset_;
            while (end > first.offset && (source_[end - 1] == ' ' || source_[end - 1] == '\t')) --end;
            Span expression{first.file, first.line, first.column, first.offset, end - first.offset};
            auto error = Diagnostic(*conditional, "malformed interpolated string").with_code("E0227")
                .label("the retired conditional operator at the top of a hole")
                .note("the first ':' outside brackets begins the hole's specification");
            // The suggestion writes the `if` expression, which has no ':'
            // (E0278): `{c ? a : b}` becomes `{if (c) a else b}`, an arm
            // that begins with '{' in parentheses.
            const auto trimmed = [&](std::size_t from, std::size_t to) {
                while (from < to && (source_[from] == ' ' || source_[from] == '\t')) ++from;
                while (to > from && (source_[to - 1] == ' ' || source_[to - 1] == '\t')) --to;
                return std::string(source_.substr(from, to - from));
            };
            const auto arm = [](std::string text) { return text.starts_with("{") ? "(" + text + ")" : text; };
            if (offset_ < end && source_[offset_] == ':') {
                const auto question = conditional->offset;
                error.suggest("write an 'if' expression", expression,
                              "if (" + trimmed(first.offset, question) + ") " +
                                  arm(trimmed(question + conditional->length, offset_)) + " else " +
                                  arm(trimmed(offset_ + 1, end)),
                              Applicability::MaybeIncorrect);
            }
            report(std::move(error));
            while (!line_end()) advance_text();
            throw Skipped{};
        }
        part.tokens.push_back({TokenKind::End, {}, close});
        if (peek() == ':') {
            if (nested) {
                auto at = location();
                at.length = 1;
                malformed_and_skip(at, "malformed interpolated string",
                                   "a nested width or precision hole has no specification");
            }
            advance();
            const auto specification = location();
            std::string text;
            Span text_start = specification;
            const auto flush = [&] {
                if (offset_ == text_start.offset) return;
                auto span = text_start;
                span.length = offset_ - text_start.offset;
                part.specification.push_back(
                    {InterpolationPart::Kind::Text, span, std::exchange(text, {}), {}, {}, std::nullopt});
            };
            while (true) {
                if (line_end()) unterminated(literal);
                const char c = peek();
                if (c == '}') break;
                if (c == '"') {
                    auto at = location();
                    at.length = 1;
                    malformed_and_skip(at, "malformed interpolated string", "a specification holds no string");
                }
                if (c == '{') {
                    flush();
                    part.specification.push_back(hole(literal, true));
                    text_start = location();
                    continue;
                }
                const auto before = offset_;
                advance_text();
                text += source_.substr(before, offset_ - before);
            }
            flush();
            auto span = specification;
            span.length = offset_ - specification.offset;
            part.specification_span = span;
        }
        advance();
        part.span.length = offset_ - part.span.offset;
        return part;
    }

    std::shared_ptr<const std::vector<InterpolationPart>> parts_;
    std::size_t interpolation_depth_{};

    std::string_view source_;
    const std::string& file_;
    bool template_neura_;
    std::size_t offset_{};
    std::size_t line_{1};
    std::size_t column_{1};
    std::size_t line_start_{};
    std::optional<DocComment> documentation_;
    std::size_t documentation_end_line_{};
    std::vector<Diagnostic> errors_;
};

} // namespace

bool is_identifier(std::string_view spelling) {
    return !spelling.empty() && is_name_start(spelling.front()) &&
           std::ranges::all_of(spelling, is_name_char) && !is_keyword(spelling);
}

std::vector<Token> lex(std::string_view source, const std::string& file) {
    progress::report(progress::Stage::Lex, "Tokenize", file, nullptr, progress::Kind::File);
    return Lexer(source, file).run();
}

std::vector<Token> lex_template_neura(std::string_view source, const std::string& file) {
    return Lexer(source, file, true).run();
}

std::vector<Token> lex_recovering(std::string_view source, const std::string& file,
                                  std::vector<Diagnostic>& diagnostics) {
    return Lexer(source, file).run(&diagnostics);
}

std::uint8_t decode_character_literal(std::string_view literal) {
    if (literal.starts_with('b')) literal.remove_prefix(1);
    const auto text = literal.substr(1, literal.size() - 2);
    if (text.front() != '\\') return static_cast<std::uint8_t>(text.front());
    // The lexer accepted the literal, so its escape is a valid byte escape.
    return static_cast<std::uint8_t>(read_escape(text).value);
}

std::uint32_t decode_scalar_literal(std::string_view literal) {
    const auto text = literal.substr(1, literal.size() - 2);
    const auto lead = static_cast<unsigned char>(text.front());
    if (lead == '\\') return read_escape(text).value;
    if (lead < 0x80) return lead;
    // The lexer accepted one well-formed UTF-8 sequence.
    const auto width = lead >= 0xF0 ? 4U : lead >= 0xE0 ? 3U : 2U;
    std::uint32_t value = lead & (0x7FU >> width);
    for (std::size_t i = 1; i < width; ++i) value = (value << 6) | (static_cast<unsigned char>(text[i]) & 0x3FU);
    return value;
}

std::string numeric_literal_text(const Token& token) {
    auto text = std::string_view(token.text);
    if (token.numeric_suffix) text.remove_suffix(token.numeric_suffix->spelling.size());
    std::string result(text);
    std::erase(result, '\'');
    if (token.kind == TokenKind::Float && result.find_first_of(".eE") == std::string::npos)
        result += ".0";
    return result;
}

std::string decode_string_literal(std::string_view literal) {
    auto text = literal.substr(1, literal.size() - 2);
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] != '\\') {
            result += text[i++];
            continue;
        }
        const auto escape = read_escape(text.substr(i));
        if (escape.status == EscapeRead::Status::Ok) append_escape(result, escape);
        i += std::max<std::size_t>(escape.width, 1);
    }
    return result;
}

} // namespace neura
