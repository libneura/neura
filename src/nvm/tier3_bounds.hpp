#pragma once

#include "tier3.hpp"

// Which check covers a heap access of tier 3 (docs/design/MemorySafety031.md,
// gaps 2 to 4). The verifier's rules V10 and V12 read these, and so does the
// range pass, which removes a bounds check only when every access that names
// it is the access the check is about. The rules are structural: they say
// that a check compares this access's index with this entry's length, not
// that the passes proved anything correctly.
namespace neura::nvm::tier3::detail {

// Two values are the same word: one value, or two constants of one word.
inline bool same_value(const Function& f, std::uint32_t a, std::uint32_t b) {
    if (a == none || b == none) return false;
    if (a == b) return true;
    const auto& x = f.insts[a];
    const auto& y = f.insts[b];
    return x.op == Op::Const && y.op == Op::Const && x.imm == y.imm;
}

// The constant word `v` holds, if it is a constant.
inline bool constant_of(const Function& f, std::uint32_t v, std::uint64_t& out) {
    if (v == none || f.insts[v].op != Op::Const) return false;
    out = f.insts[v].imm;
    return true;
}

// The one word `v` can hold: a constant, or a phi whose inputs (other than
// itself) all hold that one word. The range pass folds a single-valued
// arithmetic op into a constant in place but leaves phis, so an element
// index that is a phi of equal constants can meet a word that was folded.
inline bool single_word(const Function& f, std::uint32_t v, std::uint64_t& out, unsigned depth = 0) {
    if (v == none || depth > 8) return false;
    const auto& in = f.insts[v];
    if (in.op == Op::Const) {
        out = in.imm;
        return true;
    }
    if (in.op != Op::Phi || in.count == 0) return false;
    bool any = false;
    std::uint64_t word = 0;
    for (std::uint32_t i = 0; i < in.count; ++i) {
        const auto input = f.extras[in.extra + i];
        if (input == v) continue;
        std::uint64_t w = 0;
        if (!single_word(f, input, w, depth + 1) || (any && w != word)) return false;
        word = w;
        any = true;
    }
    out = word;
    return any;
}

// Two entries are the same heap entry: one value. Two lookups of one handle
// are not: value numbering keeps them apart when an op between them may
// free the entry (tier3_passes.cpp, Memory: a Lookup depends on the
// `identity` class). One lookup may span an inline allocation, append or
// fast op, which can change the entry's length, so the same entry is not the
// same length: a check is about the LoadLength value it compared, which value
// numbering reads again after such an op (the `entries` class), and V10
// rejects an access that a path reaches from its check through an op
// that may change this length. A guarded append to a different list
// preserves it (docs/design/MemorySafety031.md, gap 31).
inline bool same_entry(const Function&, std::uint32_t a, std::uint32_t b) {
    return a != none && a == b;
}

// An op that may change an entry's length or move its element data between
// a bounds check and the access it covers: what value numbering treats as
// writing every alias class of the heap's words (tier3_passes.cpp,
// Memory::writes `all` and `heap`). A
// Widen moves element data too, but leaves the length; V6 keeps a data
// pointer from living across one.
inline bool changes_lengths(const Inst& in) {
    switch (in.op) {
    case Op::Helper:
    case Op::Call:
    case Op::AllocObject:
    case Op::Append:
    case Op::TextRun:
    case Op::FastOp: return true;
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    default: return false;
    }
}

// The entry whose length the value `length` reads: a LoadLength, or for a
// collection of aggregates a LoadLength divided by its words per element
// (`per`, else 1). none when it is neither.
inline std::uint32_t length_entry(const Function& f, std::uint32_t length, std::uint64_t& per) {
    per = 1;
    if (length == none) return none;
    const auto& in = f.insts[length];
    if (in.op == Op::LoadLength) return in.operands[0];
    if (in.op == Op::Lift && in.lifted.op == lift::Opcode::Divide && in.operands[1] != none &&
        constant_of(f, in.operands[1], per) && per != 0 && in.operands[0] != none &&
        f.insts[in.operands[0]].op == Op::LoadLength) {
        return f.insts[in.operands[0]].operands[0];
    }
    per = 1;
    return none;
}

// `word` is the word `component` of element `index` of a collection with
// `per` words per element: index * per + component, in the forms the builder
// writes and constant folding leaves.
inline bool component_word(const Function& f, std::uint32_t word, std::uint32_t index, std::uint64_t per,
                           std::uint64_t component) {
    if (component >= per) return false;
    std::uint64_t w = 0;
    std::uint64_t i = 0;
    if (constant_of(f, word, w) && single_word(f, index, i)) {
        return i <= (UINT64_MAX - component) / per && w == i * per + component;
    }
    const auto product = [&](std::uint32_t v) {
        if (v == none) return false;
        const auto& m = f.insts[v];
        if (m.op != Op::Lift || m.lifted.op != lift::Opcode::Multiply) return false;
        std::uint64_t k = 0;
        return (same_value(f, m.operands[0], index) && constant_of(f, m.operands[1], k) && k == per) ||
               (same_value(f, m.operands[1], index) && constant_of(f, m.operands[0], k) && k == per);
    };
    if (product(word)) return component == 0;
    // The range pass makes an addition it proves cannot overflow wrapping.
    const auto& add = f.insts[word];
    if (add.op != Op::Lift || (add.lifted.op != lift::Opcode::Add && add.lifted.op != lift::Opcode::AddWrapping)) return false;
    std::uint64_t c = 0;
    return (product(add.operands[0]) && constant_of(f, add.operands[1], c) && c == component) ||
           (product(add.operands[1]) && constant_of(f, add.operands[0], c) && c == component);
}

// The entry a LoadElement or StoreElement accesses (its data pointer's), or
// none.
inline std::uint32_t element_entry(const Function& f, const Inst& access) {
    const auto data = access.operands[0];
    if (data == none || f.insts[data].op != Op::LoadData) return none;
    return f.insts[data].operands[0];
}

// The bounds check `check` (a CheckIndex) is the check of `access`: a
// LoadElement or StoreElement, whose index it compares with the length of the
// entry the access reads, or a Widen, whose index it compares with the length
// of the entry of the handle the Widen stores through.
inline bool bounds_check_covers(const Function& f, const Inst& access, std::uint32_t check) {
    if (check == none || check >= f.insts.size()) return false;
    const auto& c = f.insts[check];
    if (c.op != Op::CheckIndex) return false;
    std::uint64_t per = 1;
    const auto checked = length_entry(f, c.operands[1], per);
    if (checked == none) return false;
    if (access.op == Op::Widen) {
        return per == 1 && same_value(f, c.operands[0], access.operands[1]) && f.insts[checked].op == Op::Lookup &&
               same_value(f, f.insts[checked].operands[0], access.operands[0]);
    }
    if (access.op != Op::LoadElement && access.op != Op::StoreElement) return false;
    if (!same_entry(f, element_entry(f, access), checked)) return false;
    if (access.aux == none) return per == 1 && same_value(f, c.operands[0], access.operands[1]);
    // An element of a collection of aggregates: the component's word.
    return per > 1 && component_word(f, access.operands[1], c.operands[0], per, access.aux);
}

// The preheader guard `guard` bounds an index by the length of the entry
// `access` reads (a heap bound of tier3_range.cpp: a comparison whose right
// operand is that length). Whether its left side bounds the access's index
// is the range analysis' proof, which this does not repeat.
inline bool guard_bounds_entry(const Function& f, const Inst& access, std::uint32_t guard) {
    if (guard == none || guard >= f.insts.size() || f.insts[guard].op != Op::Guard) return false;
    const auto condition = f.insts[guard].operands[0];
    if (condition == none) return false;
    const auto& compare = f.insts[condition];
    if (compare.op != Op::Lift || (compare.lifted.op != lift::Opcode::Less && compare.lifted.op != lift::Opcode::LessEqual)) {
        return false;
    }
    std::uint64_t per = 1;
    const auto bounded = length_entry(f, compare.operands[1], per);
    if (bounded == none || per != 1) return false;
    if (access.op == Op::Widen) {
        return f.insts[bounded].op == Op::Lookup && same_value(f, f.insts[bounded].operands[0], access.operands[0]);
    }
    return same_entry(f, element_entry(f, access), bounded);
}

} // namespace neura::nvm::tier3::detail
