#pragma once

#include <string_view>

namespace neura {
struct Span;

// The compiler reports work synchronously on the compilation thread. Other
// clients (editor, tests, IR tools) install no listener and do no formatting.
namespace progress {

enum class Stage { Lex, Parse, NeuraIR, Optimize, Circuit, Emit };

// File events carry the source path as their name. Symbols and passes
// can be summarized without interpreting the wording of an action.
enum class Kind { Action, File, Declaration, Variable, Entry, Pass, Internal };

struct Listener {
    virtual void event(Stage stage, std::string_view action, std::string_view name, const Span* site, Kind kind) = 0;
    virtual void flush() = 0;
protected:
    ~Listener() = default;
};

inline thread_local Listener* listener = nullptr;

inline void report(Stage stage, std::string_view action, std::string_view name = {}, const Span* site = nullptr,
                   Kind kind = Kind::Action) {
    if (listener) listener->event(stage, action, name, site, kind);
}

} // namespace progress
} // namespace neura
