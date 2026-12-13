#pragma once

#include "ir.hpp"
#include "util/diagnostic.hpp"

#include <map>
#include <string>
#include <utility>

namespace neura {

// The program's call that instantiated a generic, and the instance's name with
// its type arguments, as `of_value<any?>`.
struct InstantiationOrigin {
    Span call;
    std::string name;
};

// The label an error raised in the body of a generic's instance gets at the
// program's call that instantiated it, and, for a standard library generic,
// a note that names the instance with its type arguments, which the call may
// not write. Every check of specialization and of the passes after it names
// the instantiation this way (E0403, E0418, E0466, E0492, E0580, E1301,
// E0461). Nothing is added when the error is already at that call.
inline void label_instantiation(Diagnostic& error, const InstantiationOrigin& origin) {
    if (origin.call.file.empty()) return;
    if (origin.call.file == error.span.file && origin.call.offset == error.span.offset) return;
    for (const auto& label : error.labels())
        if (!label.primary && label.text.starts_with("instantiated here")) return;
    error.label(origin.call, "instantiated here");
    if (!origin.name.empty()) error.note("instantiated as '" + origin.name + "'");
}

// The instantiation of each function and class instance that specialization
// made from a generic, for the passes after it.
struct InstantiationOrigins {
    std::map<SymbolId, InstantiationOrigin> origins;

    // Labels an error raised in the body of `owner`: a function instance, or
    // a member of a class instance, or a function inside either.
    void label(Diagnostic& error, const IrProgram& program, SymbolId owner) const {
        for (std::size_t depth = 0; owner < program.symbols.size() && depth < 256; ++depth) {
            if (const auto found = origins.find(owner); found != origins.end()) {
                label_instantiation(error, found->second);
                return;
            }
            const auto next = program.symbols[owner].owner;
            if (next == owner) return;
            owner = next;
        }
    }
};

} // namespace neura
