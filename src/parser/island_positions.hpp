#pragma once

#include "lexer/lexer.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace neura {

// Translate byte ranges in a source island into the original file's
// absolute offsets and UTF-8 columns, with the lexer's CRLF convention.
class IslandPositions {
public:
    IslandPositions(std::string_view source, Span origin) : origin_(std::move(origin)), lines_{0} {
        for (std::size_t i = 0; i < source.size(); ++i) {
            const auto c = static_cast<unsigned char>(source[i]);
            if (c == '\r' && i + 1 < source.size() && source[i + 1] == '\n') ++i;
            if (source[i] == '\r' || source[i] == '\n') lines_.push_back(i + 1);
            else if ((c & 0xc0) == 0x80) continuations_.push_back(i);
        }
    }

    Span span(std::size_t begin, std::size_t end) const {
        const auto line = std::prev(std::ranges::upper_bound(lines_, begin));
        const auto skipped = std::ranges::lower_bound(continuations_, begin) -
                             std::ranges::lower_bound(continuations_, *line);
        const auto column = line == lines_.begin() ? origin_.column : 1;
        return {origin_.file, origin_.line + static_cast<std::size_t>(line - lines_.begin()),
                column + begin - *line - static_cast<std::size_t>(skipped), origin_.offset + begin, end - begin};
    }

    std::vector<Token> neura_tokens(std::string_view source, std::size_t begin, std::size_t end) const {
        std::vector<Token> tokens;
        try {
            tokens = lex_template_neura(source.substr(begin, end - begin), span(begin, begin).file);
        } catch (const Diagnostic& diagnostic) {
            auto error = diagnostic;
            relocate(error.span, begin);
            throw error;
        }
        for (auto& token : tokens) relocate(token, begin);
        return tokens;
    }

private:
    void relocate(Span& range, std::size_t origin) const {
        const auto start = origin + range.offset;
        range = span(start, start + range.length);
    }

    void relocate(InterpolationPart& part, std::size_t origin) const {
        relocate(part.span, origin);
        if (part.specification_span) relocate(*part.specification_span, origin);
        for (auto& token : part.tokens) relocate(token, origin);
        for (auto& piece : part.specification) relocate(piece, origin);
    }

    void relocate(Token& token, std::size_t origin) const {
        relocate(token.span, origin);
        if (token.parts) {
            auto parts = std::make_shared<std::vector<InterpolationPart>>(*token.parts);
            for (auto& part : *parts) relocate(part, origin);
            token.parts = std::move(parts);
        }
    }

    Span origin_;
    std::vector<std::size_t> lines_;
    std::vector<std::size_t> continuations_;
};

} // namespace neura
