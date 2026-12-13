#pragma once

// The parser's count of nesting (docs/lang/CoreLanguage.md, "Limits"; E0809).
//
// A Level marks one level of the syntax tree that a parsing function opens
// by recursion: an expression, a prefix operator, a statement, a declaration,
// a type, a pattern, a template element. A loop that wraps its result in a
// new node, as `a + b + c`, `a.b().c()` or `x as T as U` do, builds depth
// without recursion; each wrap adds one level over the deepest node parsed
// since the enclosing Window opened, so the count is the height of the tree,
// not the depth of the parser's recursion. Both are checked against
// limits::syntax_nesting.
//
// The count is per thread and shared by every parser on it, so a parser
// started for an interpolation hole or a template continues the count of the
// parser that started it. A template read from a file has no parser that
// started it: it is the outermost parser, and the count starts at its first
// element. Past the limit, NestingExceeded is thrown: it is not a Diagnostic,
// so no speculative parse or recovery point takes it, and the outermost
// parser turns it into the error.

#include "util/diagnostic.hpp"

#include <cstddef>

namespace neura::nesting {

struct NestingExceeded {
    Diagnostic diagnostic;
};

// The diagnostic for the construct at `at`, which would be level limit + 1.
[[noreturn]] void exceeded(const Span& at);

// A Level also opens a Window for the loops of the function that holds it.
class Level {
public:
    explicit Level(const Span& at);
    ~Level();
    Level(const Level&) = delete;
    Level& operator=(const Level&) = delete;

private:
    std::size_t outer_;
};

class Window {
public:
    Window();
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

private:
    std::size_t outer_;
};

// One node that a loop puts over the result built so far, at the operator
// `at`.
void wrap(const Span& at);

// The height of the deepest node parsed since the enclosing Window opened.
std::size_t height();

// Counts the parsers running on this thread; the outermost one reports
// NestingExceeded.
class Parsing {
public:
    Parsing();
    ~Parsing();
    bool outermost() const { return outermost_; }

private:
    bool outermost_;
};

} // namespace neura::nesting
