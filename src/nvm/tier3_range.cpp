#include "tier3_bounds.hpp"
#include "tier3_passes.hpp"

#include "lift/evaluate.hpp"
#include "util/int128.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <optional>
#include <set>

// Range analysis and check elimination (docs/runtime/NVM.md, "Execution
// tiers"). Every Int value gets an interval, as an unsigned register value
// and as a signed value of its declared width, computed in 128-bit integers
// so that no bound can overflow. A check is removed only when the intervals
// of its operands, at the width and signedness of the instruction, make
// lift::evaluate report no failure for every value in them: the proof is of
// `failed` as evaluate defines it, not of the language rule it implements.
namespace neura::nvm::tier3::detail {
namespace {

using i128 = neura::Int128;
using u128 = neura::UInt128;

// An op that names the bounds check of its index (V10).
bool bounds_access(const Inst& in) {
    return in.op == Op::LoadElement || in.op == Op::StoreElement || in.op == Op::Widen;
}

// The bounds accesses that name each instruction as their check.
std::vector<std::vector<std::uint32_t>> bounds_accesses(const Function& f) {
    std::vector<std::vector<std::uint32_t>> accesses(f.insts.size());
    for (std::uint32_t id = 0; id < f.insts.size(); ++id) {
        const auto& in = f.insts[id];
        if (bounds_access(in) && in.guard != none && in.guard < accesses.size()) accesses[in.guard].push_back(id);
    }
    return accesses;
}

// The check `check` is the bounds check of every access that names it, so a
// proof about the check's index and length is a proof about each access.
// A check that is not stays (docs/design/MemorySafety031.md, gap 2).
bool covers_its_accesses(const Function& f, const std::vector<std::vector<std::uint32_t>>& accesses,
                         std::uint32_t check) {
    if (check >= accesses.size()) return true;
    return std::all_of(accesses[check].begin(), accesses[check].end(),
                       [&](std::uint32_t access) { return bounds_check_covers(f, f.insts[access], check); });
}

struct Iv {
    i128 lo = 0;
    i128 hi = -1;
    bool empty() const { return lo > hi; }
    bool operator==(const Iv&) const = default;
};

// A set of values of a `width`-bit integer; `bottom` is the empty set (a
// value that never exists).
struct Range {
    bool bottom = true;
    Iv u;
    Iv s;
    bool operator==(const Range&) const = default;
};

i128 pow2(unsigned w) { return i128{1} << w; }
i128 umax(unsigned w) { return pow2(w) - 1; }
i128 smin(unsigned w) { return -pow2(w - 1); }
i128 smax(unsigned w) { return pow2(w - 1) - 1; }

Range top(unsigned w) {
    Range r;
    r.bottom = false;
    r.u = {0, umax(w)};
    r.s = {smin(w), smax(w)};
    return r;
}

Range bottom_range() { return {}; }

// Narrows each view to the type and to what the other says.
void reduce(Range& r, unsigned w) {
    if (r.bottom) return;
    r.u.lo = std::max<i128>(r.u.lo, 0);
    r.u.hi = std::min(r.u.hi, umax(w));
    r.s.lo = std::max(r.s.lo, smin(w));
    r.s.hi = std::min(r.s.hi, smax(w));
    for (int round = 0; round < 2; ++round) {
        if (r.s.lo >= 0) {
            r.u.lo = std::max(r.u.lo, r.s.lo);
            r.u.hi = std::min(r.u.hi, r.s.hi);
        } else if (r.s.hi < 0) {
            r.u.lo = std::max(r.u.lo, r.s.lo + pow2(w));
            r.u.hi = std::min(r.u.hi, r.s.hi + pow2(w));
        }
        if (r.u.hi <= smax(w)) {
            r.s.lo = std::max(r.s.lo, r.u.lo);
            r.s.hi = std::min(r.s.hi, r.u.hi);
        } else if (r.u.lo > smax(w)) {
            r.s.lo = std::max(r.s.lo, r.u.lo - pow2(w));
            r.s.hi = std::min(r.s.hi, r.u.hi - pow2(w));
        }
    }
    if (r.u.empty() || r.s.empty()) r = bottom_range();
}

Range from_u(unsigned w, i128 lo, i128 hi) {
    Range r = top(w);
    r.u = {lo, hi};
    reduce(r, w);
    return r;
}

Range from_s(unsigned w, i128 lo, i128 hi) {
    Range r = top(w);
    r.s = {lo, hi};
    reduce(r, w);
    return r;
}

Range exact(unsigned w, std::uint64_t bits) {
    if (static_cast<i128>(bits) > umax(w)) return top(w);
    return from_u(w, bits, bits);
}

Range meet(const Range& a, const Range& b, unsigned w) {
    if (a.bottom || b.bottom) return bottom_range();
    Range r;
    r.bottom = false;
    r.u = {std::max(a.u.lo, b.u.lo), std::min(a.u.hi, b.u.hi)};
    r.s = {std::max(a.s.lo, b.s.lo), std::min(a.s.hi, b.s.hi)};
    reduce(r, w);
    return r;
}

Range join(const Range& a, const Range& b) {
    if (a.bottom) return b;
    if (b.bottom) return a;
    Range r;
    r.bottom = false;
    r.u = {std::min(a.u.lo, b.u.lo), std::max(a.u.hi, b.u.hi)};
    r.s = {std::min(a.s.lo, b.s.lo), std::max(a.s.hi, b.s.hi)};
    return r;
}

// A bound that moved is taken to the type's end.
Range widen(const Range& old, const Range& next, unsigned w) {
    if (old.bottom) return next;
    Range r = next;
    if (next.u.lo < old.u.lo) r.u.lo = 0;
    if (next.u.hi > old.u.hi) r.u.hi = umax(w);
    if (next.s.lo < old.s.lo) r.s.lo = smin(w);
    if (next.s.hi > old.s.hi) r.s.hi = smax(w);
    return r;
}

// The register values of `r` as an operand of an instruction of width `w`,
// when every one fits in `w` bits.
std::optional<Iv> unsigned_view(const Range& r, unsigned w) {
    if (r.bottom || r.u.hi > umax(w)) return std::nullopt;
    return r.u;
}

// The signed values (sign-extended from `w` bits) of an operand of declared
// width `declared`, when every register value fits in `w` bits.
std::optional<Iv> signed_view(const Range& r, unsigned declared, unsigned w) {
    if (r.bottom || r.u.hi > umax(w)) return std::nullopt;
    if (declared == w) return r.s;
    if (r.u.hi <= smax(w)) return r.u;
    if (r.u.lo > smax(w)) return Iv{r.u.lo - pow2(w), r.u.hi - pow2(w)};
    return Iv{smin(w), smax(w)};
}

bool singleton(const Iv& i) { return i.lo == i.hi; }

// The range of a value declared `from` bits wide as a value declared `to` bits
// wide (a phi joining values of two widths, a mask that drops nothing): the
// register values stay, and the signed view is the signed view of those
// registers at the new width.
Range rewidth(const Range& r, unsigned from, unsigned to) {
    if (r.bottom || from == to) return r;
    if (r.u.hi > umax(to)) return top(to);
    return from_u(to, r.u.lo, r.u.hi);
}

// Which comparison a fact states between its operands.
enum class Rel { Lt, Le, Gt, Ge, Eq, Ne };

Rel negate(Rel r) {
    switch (r) {
    case Rel::Lt: return Rel::Ge;
    case Rel::Le: return Rel::Gt;
    case Rel::Gt: return Rel::Le;
    case Rel::Ge: return Rel::Lt;
    case Rel::Eq: return Rel::Ne;
    case Rel::Ne: return Rel::Eq;
    }
    return r;
}

Rel flip(Rel r) {
    switch (r) {
    case Rel::Lt: return Rel::Gt;
    case Rel::Le: return Rel::Ge;
    case Rel::Gt: return Rel::Lt;
    case Rel::Ge: return Rel::Le;
    default: return r;
    }
}

void constrain(Iv& i, Rel rel, const Iv& o) {
    switch (rel) {
    case Rel::Lt: i.hi = std::min(i.hi, o.hi - 1); break;
    case Rel::Le: i.hi = std::min(i.hi, o.hi); break;
    case Rel::Gt: i.lo = std::max(i.lo, o.lo + 1); break;
    case Rel::Ge: i.lo = std::max(i.lo, o.lo); break;
    case Rel::Eq:
        i.lo = std::max(i.lo, o.lo);
        i.hi = std::min(i.hi, o.hi);
        break;
    case Rel::Ne:
        if (singleton(o)) {
            if (i.lo == o.lo) ++i.lo;
            if (i.hi == o.lo) --i.hi;
        }
        break;
    }
}

bool is_compare(const Function& f, std::uint32_t v) {
    if (v == none || f.insts[v].op != Op::Lift) return false;
    switch (f.insts[v].lifted.op) {
    case lift::Opcode::Equal:
    case lift::Opcode::NotEqual:
    case lift::Opcode::Less:
    case lift::Opcode::LessEqual:
    case lift::Opcode::Greater:
    case lift::Opcode::GreaterEqual: return true;
    default: return false;
    }
}

// The relation the comparison `cmp` states on its operands when its value is
// `sense`, and the order and width it compares in. A NotEqual that exits an
// induction loop and names its guard states a strict order on its true edge
// (see Inst::guard).
bool relation_of(const Function& f, std::uint32_t cmp, bool sense, Rel& rel, bool& is_signed, unsigned& width) {
    if (!is_compare(f, cmp)) return false;
    const auto& c = f.insts[cmp];
    switch (c.lifted.op) {
    case lift::Opcode::Equal: rel = Rel::Eq; break;
    case lift::Opcode::NotEqual: rel = Rel::Ne; break;
    case lift::Opcode::Less: rel = Rel::Lt; break;
    case lift::Opcode::LessEqual: rel = Rel::Le; break;
    case lift::Opcode::Greater: rel = Rel::Gt; break;
    default: rel = Rel::Ge; break;
    }
    is_signed = c.lifted.is_signed;
    width = c.lifted.width;
    if (!sense) rel = negate(rel);
    if (c.lifted.op == lift::Opcode::NotEqual && sense && c.guard != none) {
        const bool second = (c.imm & 1U) != 0;
        const bool down = (c.imm & 2U) != 0;
        is_signed = (c.imm & 4U) != 0;
        rel = down ? (second ? Rel::Lt : Rel::Gt) : (second ? Rel::Gt : Rel::Lt);
    }
    return true;
}

unsigned declared_width(const Function& f, std::uint32_t v) {
    const auto& t = f.insts[v].type;
    return t.type == Type::Int ? t.width : 64;
}

bool tracked(const Inst& in) { return in.type.type == Type::Int; }

// The result of the lifted instruction `l`, whose result is `rw` bits wide,
// on operands in the ranges x and y (declared dx and dy bits wide; y absent
// when `has_y` is false), over the executions where its check passes.
Range transfer_lift(const lift::Instruction& l, unsigned rw, const Range& x, const Range& y, unsigned dx, unsigned dy,
                    bool has_y) {
    using lift::Opcode;
    const unsigned w = l.width;
    const bool sgn = l.is_signed;
    const auto declared = [&](unsigned i) { return i == 0 ? dx : dy; };
    const auto sv = [&](const Range& r, unsigned i) { return signed_view(r, declared(i), w); };
    const auto uv = [&](const Range& r) { return unsigned_view(r, w); };
    const auto signed_result = [&](i128 lo, i128 hi) { return from_s(rw, std::max(lo, smin(w)), std::min(hi, smax(w))); };
    const auto unsigned_result = [&](i128 lo, i128 hi) { return from_u(rw, std::max<i128>(lo, 0), std::min(hi, umax(w))); };
        switch (l.op) {
        case Opcode::Add:
            if (sgn) {
                const auto a = sv(x, 0);
                const auto b = sv(y, 1);
                if (a && b) return signed_result(a->lo + b->lo, a->hi + b->hi);
            } else {
                // Below 64 bits the failure is a 64-bit sum above 2^w: a sum that
                // wraps in 64 bits (registers wider than the width) can pass.
                if (w < 64 && x.u.hi + y.u.hi >= pow2(64)) return top(rw);
                return unsigned_result(x.u.lo + y.u.lo, x.u.hi + y.u.hi);
            }
            return top(rw);
        case Opcode::AddWrapping: {
            const auto a = uv(x);
            const auto b = uv(y);
            if (!a || !b) return top(rw);
            const Iv sum{a->lo + b->lo, a->hi + b->hi};
            if (sum.hi <= umax(w)) return from_u(rw, sum.lo, sum.hi);
            if (sum.lo > umax(w)) return from_u(rw, sum.lo - pow2(w), sum.hi - pow2(w));
            return top(rw);
        }
        case Opcode::Subtract:
            if (sgn) {
                const auto a = sv(x, 0);
                const auto b = sv(y, 1);
                if (a && b) return signed_result(a->lo - b->hi, a->hi - b->lo);
            } else {
                // (a - b) & m: the difference itself only when it is below 2^w.
                const Iv d{std::max<i128>(x.u.lo - y.u.hi, 0), x.u.hi - y.u.lo};
                if (d.empty()) return bottom_range();
                return d.hi <= umax(w) ? from_u(rw, d.lo, d.hi) : top(rw);
            }
            return top(rw);
        case Opcode::SubtractWrapping: {
            const auto a = uv(x);
            const auto b = uv(y);
            if (!a || !b) return top(rw);
            const Iv d{a->lo - b->hi, a->hi - b->lo};
            if (d.lo >= 0) return from_u(rw, d.lo, d.hi);
            if (d.hi < 0) return from_u(rw, d.lo + pow2(w), d.hi + pow2(w));
            return top(rw);
        }
        case Opcode::Negate:
            if (sgn) {
                const auto a = sv(x, 0);
                if (a) return signed_result(-a->hi, -a->lo);
                return top(rw);
            }
            return x.u.lo == 0 ? exact(rw, 0) : top(rw);
        case Opcode::Multiply:
            if (sgn) {
                const auto a = sv(x, 0);
                const auto b = sv(y, 1);
                if (!a || !b) return top(rw);
                const i128 corners[4] = {a->lo * b->lo, a->lo * b->hi, a->hi * b->lo, a->hi * b->hi};
                return signed_result(*std::min_element(corners, corners + 4), *std::max_element(corners, corners + 4));
            } else {
                const u128 lo = static_cast<u128>(x.u.lo) * static_cast<u128>(y.u.lo);
                const u128 hi = static_cast<u128>(x.u.hi) * static_cast<u128>(y.u.hi);
                const u128 limit = static_cast<u128>(umax(w));
                if (hi <= limit) return unsigned_result(static_cast<i128>(lo), static_cast<i128>(hi));
                // The failure is a product above 2^w in 64-bit arithmetic: no
                // wrap for 32 bits and fewer with operands in the width, and
                // none for 64; between, a wrapped product can pass.
                const bool exact_failure = w == 64 || (w <= 32 && x.u.hi <= umax(w) && y.u.hi <= umax(w));
                if (!exact_failure) return top(rw);
                return unsigned_result(lo > limit ? umax(w) + 1 : static_cast<i128>(lo), umax(w));
            }
        case Opcode::Divide:
            if (sgn) {
                const auto a = sv(x, 0);
                const auto b = sv(y, 1);
                if (!a || !b) return top(rw);
                if (a->lo >= 0 && b->lo > 0) return signed_result(a->lo / b->hi, a->hi / b->lo);
                i128 magnitude = std::max(a->hi < 0 ? -a->hi : a->hi, a->lo < 0 ? -a->lo : a->lo);
                return signed_result(-magnitude, magnitude);
            } else {
                if (y.u.hi < 1) return top(rw);
                const auto low = std::max<i128>(y.u.lo, 1);
                return from_u(rw, x.u.lo / y.u.hi, x.u.hi / low);
            }
        case Opcode::Remainder:
            if (sgn) {
                const auto a = sv(x, 0);
                const auto b = sv(y, 1);
                if (!a || !b) return top(rw);
                const i128 bound = std::max(b->hi < 0 ? -b->hi : b->hi, b->lo < 0 ? -b->lo : b->lo);
                if (bound == 0) return top(rw);
                const i128 below = bound - 1;
                const i128 up = std::min(a->hi, below);
                const i128 down = std::min(a->lo < 0 ? -a->lo : a->lo, below);
                if (a->lo >= 0) return signed_result(0, up);
                if (a->hi <= 0) return signed_result(-down, 0);
                return signed_result(-down, up);
            } else {
                if (y.u.hi < 1) return top(rw);
                return from_u(rw, 0, std::min(x.u.hi, y.u.hi - 1));
            }
        case Opcode::Equal:
        case Opcode::NotEqual:
        case Opcode::Less:
        case Opcode::LessEqual:
        case Opcode::Greater:
        case Opcode::GreaterEqual: {
            Iv a = x.u;
            Iv b = y.u;
            const bool ordered = l.op != Opcode::Equal && l.op != Opcode::NotEqual;
            if (ordered && sgn) {
                const auto sa = sv(x, 0);
                const auto sb = sv(y, 1);
                if (!sa || !sb) return top(1);
                a = *sa;
                b = *sb;
            }
            bool always = false;
            bool never = false;
            switch (l.op) {
            case Opcode::Less: always = a.hi < b.lo; never = a.lo >= b.hi; break;
            case Opcode::LessEqual: always = a.hi <= b.lo; never = a.lo > b.hi; break;
            case Opcode::Greater: always = a.lo > b.hi; never = a.hi <= b.lo; break;
            case Opcode::GreaterEqual: always = a.lo >= b.hi; never = a.hi < b.lo; break;
            case Opcode::Equal:
                always = singleton(a) && singleton(b) && a.lo == b.lo;
                never = a.hi < b.lo || a.lo > b.hi;
                break;
            default:
                never = singleton(a) && singleton(b) && a.lo == b.lo;
                always = a.hi < b.lo || a.lo > b.hi;
                break;
            }
            if (always) return exact(1, 1);
            if (never) return exact(1, 0);
            return top(1);
        }
        case Opcode::And:
        case Opcode::Or:
        case Opcode::Not:
            if (singleton(x.u) && (!has_y || singleton(y.u))) {
                const auto a = static_cast<std::uint64_t>(x.u.lo);
                const auto b = static_cast<std::uint64_t>(y.u.lo);
                const auto r = l.op == Opcode::And ? (a & b & 1U) : l.op == Opcode::Or ? ((a | b) & 1U) : ((a ^ 1U) & 1U);
                return exact(1, r);
            }
            return top(1);
        case Opcode::BitAnd:
            return from_u(rw, 0, std::min(x.u.hi, y.u.hi));
        case Opcode::BitOr:
        case Opcode::BitXor: {
            const auto high = std::max(x.u.hi, y.u.hi);
            unsigned bits = 0;
            while (bits < 64 && (high >> bits) != 0) ++bits;
            return from_u(rw, l.op == Opcode::BitOr ? std::max(x.u.lo, y.u.lo) : 0, bits == 0 ? 0 : umax(bits));
        }
        case Opcode::BitNot: {
            const auto a = uv(x);
            if (!a) return from_u(rw, 0, umax(w));
            return from_u(rw, umax(w) - a->hi, umax(w) - a->lo);
        }
        case Opcode::ShiftLeft:
        case Opcode::ShiftRight: {
            // On the executions where the count is below the width.
            const Iv count{y.u.lo, std::min<i128>(y.u.hi, w - 1)};
            if (count.empty()) return top(rw);
            if (l.op == Opcode::ShiftLeft) {
                const auto a = uv(x);
                if (!a) return top(rw);
                const Iv shifted{a->lo << static_cast<int>(count.lo), a->hi << static_cast<int>(count.hi)};
                return shifted.hi <= umax(w) ? from_u(rw, shifted.lo, shifted.hi) : top(rw);
            }
            if (!sgn) {
                const auto a = uv(x);
                if (!a) return top(rw);
                return from_u(rw, a->lo >> static_cast<int>(count.hi), a->hi >> static_cast<int>(count.lo));
            }
            const auto a = sv(x, 0);
            if (!a) return top(rw);
            const i128 corners[4] = {a->lo >> static_cast<int>(count.lo), a->lo >> static_cast<int>(count.hi),
                                     a->hi >> static_cast<int>(count.lo), a->hi >> static_cast<int>(count.hi)};
            return from_s(rw, *std::min_element(corners, corners + 4), *std::max_element(corners, corners + 4));
        }
        case Opcode::ValueHash: return from_u(rw, 0, 0xffffffffLL);
        case Opcode::Index:
            if (!sgn) return rewidth(x, declared(0), rw);
            if (x.u.hi > umax(w)) return top(rw);
            return from_u(rw, x.u.lo, std::min(x.u.hi, smax(w)));
        case Opcode::ConvertInteger: {
            const unsigned to = l.to_width;
            Iv source;
            if (sgn) {
                const auto a = sv(x, 0);
                if (!a) return top(rw);
                source = *a;
            } else {
                source = x.u;
            }
            const Iv target = l.to_signed ? Iv{smin(to), smax(to)} : Iv{0, umax(to)};
            source.lo = std::max(source.lo, target.lo);
            source.hi = std::min(source.hi, target.hi);
            if (source.empty()) return top(rw);
            return l.to_signed ? from_s(rw, source.lo, source.hi) : from_u(rw, source.lo, source.hi);
        }
        default: return top(rw);
        }
}

// Narrows `r` (a value declared `vw` bits wide) by the fact `value rel other`,
// where the comparison orders `w`-bit values as signed or unsigned numbers.
void refine_by(Rel rel, bool is_signed, unsigned w, Range& r, const Range& o, unsigned vw, unsigned ow) {
    if (!is_signed || rel == Rel::Eq || rel == Rel::Ne) {
        constrain(r.u, rel, o.u);
    } else if (vw == w) {
        const auto view = signed_view(o, ow, w);
        if (!view) return;
        constrain(r.s, rel, *view);
    } else if (vw < w) {
        const auto view = signed_view(o, ow, w);
        if (!view) return;
        constrain(r.u, rel, *view);
    } else {
        return;
    }
    reduce(r, vw);
}

// --- The analysis ---------------------------------------------------------------------------------

// What a branch edge or a guard states, as a chain from the block that holds
// it up through its dominators: a fact about the operands of a comparison.
struct Node {
    std::uint32_t parent = none;
    // None: what the `assumed` loop's entry of that number would state.
    std::uint32_t cmp = none;
    bool sense = true;
    std::uint32_t assumed = none;
    // The nearest fact above this one that a guard states, or would.
    std::uint32_t guard_above = none;
    bool guards = false;
    // One bit per value, by its id modulo 64, that this fact or one above it
    // speaks of. A collision only costs a walk up the chain.
    std::uint64_t operands = 0;
};

// Values that would be at most their limit, as unsigned words, wherever the
// loop runs, if its preheader compared them (guard_value_ranges).
struct Assumed {
    const Loop* loop = nullptr;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> at_most;
    // What the preheader is to compare: a value from outside the loop, or a
    // variable of the loop that has a different one on each way into it. The
    // preheader joins those (make_preheader), and each is in at_most.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> inputs;
};

struct UpperBound {
    std::uint32_t value;
    bool inclusive;
};

// Index passes through the full input word on success. A signed Index
// also rejects negative values before the resulting word can be used.
std::uint32_t index_input(const Function& f, std::uint32_t index) {
    const auto& in = f.insts[index];
    const auto input = in.operands[0];
    if (in.op != Op::Lift || in.lifted.op != lift::Opcode::Index || input == none ||
        in.lifted.width != declared_width(f, input) || in.type.width < in.lifted.width) return index;
    return input;
}

class Analysis {
    struct Work {
        std::uint32_t id, node, block;
    };

    struct History {
        std::uint8_t growth = 0;
        bool fixed = false;
    };

public:
    // With `assumed`, the ranges hold only if those facts do: they say what
    // guards would prove, and only `refined` may be asked.
    Analysis(const Function& f, const Cfg& cfg, std::span<const Assumed> assumed = {}) : f_(f), cfg_(cfg), assumed_(assumed) {}

    // False when the intervals did not settle: none of them may be used. With
    // `only`, one byte a block, just the values of those blocks get an
    // interval of their own; any other but a constant may be anything of its
    // type.
    bool run(std::span<const std::uint8_t> only = {}) {
        if (f_.insts.size() > 60000) return false;
        only_ = only;
        std::vector<Work> pending;
        pending.reserve(f_.insts.size());
        build_facts(pending);
        base_.assign(f_.insts.size(), bottom_range());
        if (!only.empty()) {
            for (const auto b : cfg_.rpo) {
                if (only[b] != 0) continue;
                for (const auto id : f_.blocks[b].insts) {
                    const auto& in = f_.insts[id];
                    if (tracked(in)) base_[id] = in.op == Op::Const ? exact(in.type.width, in.imm) : top(in.type.width);
                }
            }
        }
        std::vector<History> history(f_.insts.size());
        for (unsigned round = 0; round < 80; ++round) {
            if (!sweep(pending, history, round == 0)) return true;
        }
        return false;
    }

    Range base(std::uint32_t v) const {
        const auto& in = f_.insts[v];
        if (!tracked(in)) return top(64);
        return base_[v].bottom ? top(in.type.width) : base_[v];
    }

    // The range of `v` where the facts of `node` hold.
    Range refined(std::uint32_t v, std::uint32_t node) const {
        const auto& in = f_.insts[v];
        if (!tracked(in)) return top(64);
        Range r = base_[v];
        if (r.bottom) return top(in.type.width);
        for (auto n = node; !r.bottom && has_fact(v, n); n = nodes_[n].parent) apply(nodes_[n], v, r);
        // A fact that empties the range says the point is never reached; the
        // caller then learns nothing.
        return r.bottom ? base(v) : r;
    }

    std::uint32_t start_node(std::uint32_t block) const { return fin_[block]; }
    std::uint32_t after(std::uint32_t node, std::uint32_t inst) const {
        const auto found = guard_node_.find(inst);
        return found == guard_node_.end() ? node : found->second;
    }

    // Whether the facts of `node` say index < length, for a bounds check of
    // `index` against `length`, a count word: a comparison that holds there
    // of the index (or the value an Index operation checked and passed on)
    // with that count (the same value, or a conversion of it, which passed
    // only if it kept the count), in an
    // order that means the unsigned order of the whole values. Unsigned:
    // both operands fit the compared width. Signed: besides, the index is
    // not negative, so the bound is above it and not negative either.
    bool index_below(std::uint32_t index, std::uint32_t length, std::uint32_t node) const {
        const auto count_of = [&](std::uint32_t v) {
            while (f_.insts[v].op == Op::Lift && f_.insts[v].lifted.op == lift::Opcode::ConvertInteger &&
                   f_.insts[v].operands[0] != none) {
                v = f_.insts[v].operands[0];
            }
            return v;
        };
        // The same count word read once: two reads of it are one value only
        // where value numbering made them one (an append between them, inline
        // or not, keeps them apart).
        const auto same_length = [&](std::uint32_t v) { return count_of(v) == count_of(length); };
        const auto& checked = f_.insts[index];
        const bool via_index = checked.op == Op::Lift && checked.lifted.op == lift::Opcode::Index;
        const auto same_index = [&](std::uint32_t v) { return v == index || (via_index && v == checked.operands[0]); };
        for (auto n = node; n != none; n = nodes_[n].parent) {
            Rel rel{};
            bool is_signed = false;
            unsigned w = 0;
            if (!relation_of(f_, nodes_[n].cmp, nodes_[n].sense, rel, is_signed, w)) continue;
            const auto& c = f_.insts[nodes_[n].cmp];
            std::uint32_t i = none;
            std::uint32_t bound = none;
            if (rel == Rel::Lt && c.operands[0] != none && same_index(c.operands[0])) {
                i = c.operands[0];
                bound = c.operands[1];
            } else if (rel == Rel::Gt && c.operands[1] != none && same_index(c.operands[1])) {
                i = c.operands[1];
                bound = c.operands[0];
            }
            if (i == none || bound == none || !same_length(bound)) continue;
            if (!tracked(f_.insts[i]) || !tracked(f_.insts[bound])) continue;
            if (declared_width(f_, i) > w || declared_width(f_, bound) > w) continue;
            if (is_signed && declared_width(f_, i) == w) {
                const auto r = refined(i, node);
                if (r.bottom || r.s.lo < 0) continue;
            }
            return true;
        }
        return false;
    }

    // Independent intervals lose the order between last and i.
    // With 0 <= i < last or 0 <= i < last + 1, last - i lies in
    // [0, last]. The bound can also be divided by a positive constant.
    // A positive quotient needs a positive dividend at least as big.
    // If last + 1 wraps, it is negative and the edge cannot be taken.
    bool nonnegative_difference(std::uint32_t id, std::uint32_t node) const {
        using lift::Opcode;
        const auto& sub = f_.insts[index_input(f_, id)];
        if (sub.op != Op::Lift || (sub.lifted.op != Opcode::Subtract && sub.lifted.op != Opcode::SubtractWrapping) ||
            !sub.lifted.is_signed) return false;
        const auto last = sub.operands[0], i = sub.operands[1];
        const auto w = sub.lifted.width;
        const auto exact = [&](std::uint32_t value) {
            return value != none && tracked(f_.insts[value]) && declared_width(f_, value) == w;
        };
        if (w < 2 || !tracked(sub) || sub.type.width != w || !exact(last) || !exact(i) || refined(i, node).s.lo < 0)
            return false;
        const auto binary = [&](const Inst& in) {
            return in.op == Op::Lift && in.lifted.is_signed && in.lifted.width == w &&
                   in.operands[0] != none && in.operands[1] != none;
        };
        for (auto n = node; n != none; n = nodes_[n].parent) {
            const auto cmp = nodes_[n].cmp;
            Rel rel{};
            bool sign = false;
            unsigned width = 0;
            if (!relation_of(f_, cmp, nodes_[n].sense, rel, sign, width) || !sign || width != w) continue;
            auto value = f_.insts[cmp].operands[0], bound = f_.insts[cmp].operands[1];
            if (rel == Rel::Gt) std::swap(value, bound);
            else if (rel != Rel::Lt) continue;
            if (value != i || !exact(bound)) continue;
            const auto& div = f_.insts[bound];
            if (binary(div) && div.lifted.op == Opcode::Divide) {
                const auto& by = f_.insts[div.operands[1]];
                if (!exact(div.operands[0]) || by.op != Op::Const || by.imm == 0 || by.imm > smax(w)) continue;
                bound = div.operands[0];
            }
            if (bound == last) return true;
            const auto& add = f_.insts[bound];
            if (!binary(add) || (add.lifted.op != Opcode::Add && add.lifted.op != Opcode::AddWrapping)) continue;
            auto base = add.operands[0], step = add.operands[1];
            if (step == last) std::swap(base, step);
            if (base == last && f_.insts[step].op == Op::Const && f_.insts[step].imm == 1) return true;
        }
        return false;
    }

    // Upper bounds on the entire unsigned index word at this use. A signed
    // relation has the same order when the index is nonnegative. On a path
    // taking that relation, its bound then has to be nonnegative too.
    std::vector<UpperBound> upper_bounds(std::uint32_t index, std::uint32_t node) const {
        const auto input = index_input(f_, index);
        const auto& checked = f_.insts[index];
        std::vector<UpperBound> bounds;
        for (auto n = node; n != none; n = nodes_[n].parent) {
            Rel rel{};
            bool is_signed = false;
            unsigned width = 0;
            if (!relation_of(f_, nodes_[n].cmp, nodes_[n].sense, rel, is_signed, width)) continue;
            const auto& compare = f_.insts[nodes_[n].cmp];
            auto value = compare.operands[0];
            auto bound = compare.operands[1];
            if (rel == Rel::Gt || rel == Rel::Ge) {
                std::swap(value, bound);
                rel = flip(rel);
            }
            if ((rel != Rel::Lt && rel != Rel::Le) || value == none || bound == none ||
                (value != index && value != input) || !tracked(f_.insts[value]) || !tracked(f_.insts[bound])) continue;
            const auto value_width = declared_width(f_, value);
            if (value_width > width || declared_width(f_, bound) > width) continue;
            const bool checked_nonnegative = input != index && value == input && checked.lifted.is_signed &&
                                             (checked.flags & Checked) != 0;
            if (is_signed && value_width == width && !checked_nonnegative && refined(value, node).s.lo < 0) continue;
            bounds.push_back({bound, rel == Rel::Le});
        }
        return bounds;
    }

private:
    static std::uint64_t bit(std::uint32_t v) { return std::uint64_t{1} << (v % 64); }

    std::uint32_t push(std::uint32_t parent, std::uint32_t cmp, bool sense, bool guard = false) {
        Node node{parent, cmp, sense};
        if (parent != none) node.guard_above = nodes_[parent].guards ? parent : nodes_[parent].guard_above;
        node.guards = guard;
        if (parent != none) node.operands = nodes_[parent].operands;
        if (cmp != none) node.operands |= bit(f_.insts[cmp].operands[0]) | bit(f_.insts[cmp].operands[1]);
        nodes_.push_back(node);
        return static_cast<std::uint32_t>(nodes_.size() - 1);
    }

    // A true conjunction or a false disjunction fixes both inputs.
    // Only follow this implication, with a bounded walk even if the input
    // is shared by many tests. Neither input is fixed on the other arm.
    std::uint32_t condition(std::uint32_t parent, std::uint32_t v, bool sense, unsigned depth = 0) {
        if (v == none) return parent;
        const auto& in = f_.insts[v];
        if (is_compare(f_, v)) {
            // An induction exit's strict order belongs to its own true edge.
            if (depth != 0 && in.guard != none) return parent;
            return push(parent, v, sense);
        }
        if (depth == 4 || in.op != Op::Lift) return parent;
        if (in.lifted.op == lift::Opcode::Not) return condition(parent, in.operands[0], !sense, depth + 1);
        if (in.lifted.op != (sense ? lift::Opcode::And : lift::Opcode::Or)) return parent;
        parent = condition(parent, in.operands[0], sense, depth + 1);
        return condition(parent, in.operands[1], sense, depth + 1);
    }

    void build_facts(std::vector<Work>& pending) {
        const auto n = f_.blocks.size();
        fin_.assign(n, none);
        fout_.assign(n, none);
        for (const auto b : cfg_.rpo) {
            const auto& block = f_.blocks[b];
            const auto parent = cfg_.idom[b];
            std::uint32_t node = parent == cfg_.root ? none : fout_[parent];
            for (std::uint32_t i = 0; i < assumed_.size(); ++i) {
                if (assumed_[i].loop->header == b) node = assume(node, i);
            }
            if (block.preds.size() == 1) {
                const auto x = block.preds[0];
                const auto& xb = f_.blocks[x];
                if (cfg_.reachable(x) && xb.succs.size() == 2 && xb.succs[0] != xb.succs[1] && !xb.insts.empty()) {
                    const auto& last = f_.insts[xb.insts.back()];
                    if (last.op == Op::Branch) node = condition(fout_[x], last.operands[0], xb.succs[0] == b);
                }
            }
            fin_[b] = node;
            for (const auto id : block.insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::Guard) {
                    if (!is_compare(f_, in.operands[0])) continue;
                    node = push(node, in.operands[0], true, true);
                    guard_node_[id] = node;
                } else if (tracked(in) && (only_.empty() || only_[b] != 0)) {
                    pending.push_back({id, node, b});
                }
            }
            fout_[b] = node;
        }
        for (std::uint32_t i = 0; i < assumed_.size(); ++i) {
            const auto& loop = *assumed_[i].loop;
            for (const auto p : f_.blocks[loop.header].preds) {
                if (!loop.in_body[p]) entering_[{p, loop.header}] = assume(fout_[p], i);
            }
        }
    }

    std::uint32_t assume(std::uint32_t parent, std::uint32_t assumed) {
        const auto node = push(parent, none, true, true);
        nodes_[node].assumed = assumed;
        for (const auto& [value, limit] : assumed_[assumed].at_most) nodes_[node].operands |= bit(value);
        return node;
    }

    // The facts on the edge from `pred` to `block`.
    std::uint32_t edge_node(std::uint32_t pred, std::uint32_t block) const {
        if (!entering_.empty()) {
            const auto found = entering_.find({pred, block});
            if (found != entering_.end()) return found->second;
        }
        return fout_[pred];
    }

    // Narrows `r`, the range of `v`, by one fact. A comparison with a value
    // that guards above it bound says as much as those bounds let it.
    void apply(const Node& fact, std::uint32_t v, Range& r) const {
        if (fact.assumed == none) {
            const auto& c = f_.insts[fact.cmp];
            if (v == c.operands[0] || v == c.operands[1]) apply_compare(fact, v, r, true);
            return;
        }
        apply_assumed(fact, v, r);
    }

    void apply_assumed(const Node& fact, std::uint32_t v, Range& r) const {
        for (const auto& [value, limit] : assumed_[fact.assumed].at_most) {
            if (value != v) continue;
            const auto w = declared_width(f_, v);
            r = meet(r, from_u(w, 0, limit), w);
        }
    }

    // `v` is one of the compared values.
    void apply_compare(const Node& fact, std::uint32_t v, Range& r, bool with_guards) const {
        Rel rel{};
        bool is_signed = false;
        unsigned w = 0;
        if (!relation_of(f_, fact.cmp, fact.sense, rel, is_signed, w)) return;
        const auto& c = f_.insts[fact.cmp];
        const auto x = c.operands[0];
        const auto y = c.operands[1];
        if (x == y) return;
        const auto other = v == x ? y : x;
        if (!tracked(f_.insts[other]) || !tracked(f_.insts[v])) return;
        if (v == y) rel = flip(rel);
        auto o = base_[other];
        if (o.bottom) return;
        if (with_guards) {
            for (auto n = fact.guard_above; n != none && !o.bottom; n = nodes_[n].guard_above) {
                const auto& above = nodes_[n];
                if (above.assumed != none) {
                    apply_assumed(above, other, o);
                } else if (other == f_.insts[above.cmp].operands[0] || other == f_.insts[above.cmp].operands[1]) {
                    apply_compare(above, other, o, false);
                }
            }
            if (o.bottom) o = base_[other];
        }
        refine_by(rel, is_signed, w, r, o, declared_width(f_, v), declared_width(f_, other));
    }

    // A fact about an operand can change its interval when the other
    // side of the comparison changes. The mask may give a false positive.
    bool has_fact(std::uint32_t v, std::uint32_t node) const {
        return node != none && (nodes_[node].operands & bit(v));
    }

    // Keep the original order and widening schedule. After the first
    // sweep a full interval cannot grow. A non-phi transfer whose input
    // ranges are already fixed cannot add any more values either.
    // Only a phi reads ranges outside the instruction's operand array.
    bool sweep(std::vector<Work>& pending, std::vector<History>& history, bool first) {
        bool changed = false;
        std::size_t keep = 0;
        for (const auto [id, node, block] : pending) {
            const auto& in = f_.insts[id];
            const auto w = in.type.width;
            const auto next = transfer(in, node, block);
            auto& value = history[id];
            if (first) {
                const auto fixed = [&](std::uint32_t v) {
                    return v == none || (history[v].fixed && !has_fact(v, node));
                };
                value.fixed = next == top(w) || (in.op != Op::Phi && std::ranges::all_of(in.operands, fixed));
                if (!value.fixed) pending[keep++] = {id, node, block};
            }
            if (next.bottom || next == base_[id]) continue;
            Range joined = join(base_[id], next);
            if (in.op == Op::Phi && !base_[id].bottom && joined != base_[id]) {
                if (value.growth >= 2) joined = widen(base_[id], joined, w);
                ++value.growth;
            }
            if (joined != base_[id]) {
                base_[id] = joined;
                changed = true;
            }
        }
        if (first) pending.resize(keep);
        return changed;
    }

    Range operand(std::uint32_t v, std::uint32_t node) const {
        const auto& in = f_.insts[v];
        if (!tracked(in)) return top(64);
        Range r = base_[v];
        if (r.bottom) return r;
        for (auto n = node; !r.bottom && has_fact(v, n); n = nodes_[n].parent) {
            apply(nodes_[n], v, r);
        }
        return r;
    }

    Range transfer(const Inst& in, std::uint32_t node, std::uint32_t block) const {
        const auto w = in.type.width;
        switch (in.op) {
        case Op::Const: return exact(w, in.imm);
        case Op::Phi: {
            Range r = bottom_range();
            const auto& preds = f_.blocks[block].preds;
            for (std::uint32_t i = 0; i < in.count; ++i) {
                const auto v = f_.extras[in.extra + i];
                if (!tracked(f_.insts[v])) return top(w);
                auto operand_range = rewidth(operand(v, i < preds.size() ? edge_node(preds[i], block) : none), declared_width(f_, v), w);
                if (operand_range.bottom) continue;
                r = join(r, operand_range);
            }
            if (r.bottom) return r;
            return meet(r, top(w), w);
        }
        case Op::Mask: {
            const auto x = operand(in.operands[0], node);
            if (x.bottom) return x;
            const auto m = static_cast<unsigned>(in.imm);
            if (x.u.hi <= umax(m)) return rewidth(x, declared_width(f_, in.operands[0]), w);
            if ((x.u.lo >> m) == (x.u.hi >> m)) return from_u(w, x.u.lo & umax(m), x.u.hi & umax(m));
            return from_u(w, 0, umax(m));
        }
        case Op::Lift: return lifted(in, node);
        case Op::TextRun: {
            // The index, or one after it up to the end.
            const auto index = operand(in.operands[2], node);
            const auto end = operand(in.operands[3], node);
            if (index.bottom || end.bottom) return index.bottom ? index : end;
            if (declared_width(f_, in.operands[2]) != w || declared_width(f_, in.operands[3]) != w) return top(w);
            return meet(join(index, end), top(w), w);
        }
        default: return top(w);
        }
    }

    // The result of a lifted instruction on operands in these ranges, on
    // the executions where its check passes.
    Range lifted(const Inst& in, std::uint32_t node) const {
        const auto& l = in.lifted;
        const unsigned rw = in.type.width;
        if (l.op == lift::Opcode::Constant) return exact(rw, l.immediate);
        const bool integer_operands = (in.operands[0] == none || tracked(f_.insts[in.operands[0]])) &&
                                      (in.operands[1] == none || tracked(f_.insts[in.operands[1]]));
        if (!integer_operands || lift::float_opcode(l.op)) return top(rw);
        const auto get = [&](unsigned i) { return in.operands[i] == none ? Range{} : operand(in.operands[i], node); };
        const auto declared = [&](unsigned i) { return in.operands[i] == none ? 64U : declared_width(f_, in.operands[i]); };
        const Range x = get(0);
        const Range y = get(1);
        if (x.bottom && in.operands[0] != none) return bottom_range();
        if (y.bottom && in.operands[1] != none) return bottom_range();
        return transfer_lift(l, rw, x, y, declared(0), declared(1), in.operands[1] != none);
    }

    const Function& f_;
    const Cfg& cfg_;
    std::span<const Assumed> assumed_;
    std::span<const std::uint8_t> only_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> entering_;
    std::vector<Range> base_;
    std::vector<Node> nodes_;
    std::vector<std::uint32_t> fin_;
    std::vector<std::uint32_t> fout_;
    std::map<std::uint32_t, std::uint32_t> guard_node_;
};

// --- Which checks cannot fail -------------------------------------------------------------------------------

// The checks of the heap operations: a bounds check (CheckIndex) goes in
// `eliminate` when the index's range is below the length's or a comparison
// on every path to it says index < length (Analysis::index_below); the nil,
// lookup, kind and initialized checks go in value numbering when one with
// the same operands dominates them (tier3_passes.cpp, Memory), and leave
// loops in loop-invariant code motion (tier3_licm.cpp).
//
// The kind of the check of `l` (operands in the ranges x and y, declared dx
// and dy bits wide) when lift::evaluate reports no failure for any pair of
// values in them; null when one can fail.
const char* removable_kind(const lift::Instruction& l, unsigned dx, unsigned dy, bool has_y, const Range& x, const Range& y) {
    using lift::Opcode;
    const unsigned w = l.width;
    const bool sgn = l.is_signed;
    const auto declared = [&](unsigned i) { return i == 0 ? dx : dy; };
    const auto sv = [&](const Range& r, unsigned i) { return signed_view(r, declared(i), w); };
    if (x.bottom || (has_y && y.bottom)) return nullptr;
    switch (l.op) {
    case Opcode::Add:
        if (sgn) {
            const auto a = sv(x, 0);
            const auto b = sv(y, 1);
            return a && b && a->lo + b->lo >= smin(w) && a->hi + b->hi <= smax(w) ? "elim.add" : nullptr;
        }
        return x.u.hi + y.u.hi <= umax(w) ? "elim.add" : nullptr;
    case Opcode::Subtract:
        if (sgn) {
            const auto a = sv(x, 0);
            const auto b = sv(y, 1);
            return a && b && a->lo - b->hi >= smin(w) && a->hi - b->lo <= smax(w) ? "elim.subtract" : nullptr;
        }
        return x.u.lo >= y.u.hi ? "elim.subtract" : nullptr;
    case Opcode::Multiply:
        if (sgn) {
            const auto a = sv(x, 0);
            const auto b = sv(y, 1);
            if (!a || !b) return nullptr;
            const i128 corners[4] = {a->lo * b->lo, a->lo * b->hi, a->hi * b->lo, a->hi * b->hi};
            return *std::min_element(corners, corners + 4) >= smin(w) && *std::max_element(corners, corners + 4) <= smax(w)
                       ? "elim.multiply"
                       : nullptr;
        }
        return static_cast<u128>(x.u.hi) * static_cast<u128>(y.u.hi) <= static_cast<u128>(umax(w)) ? "elim.multiply"
                                                                                                   : nullptr;
    case Opcode::Negate:
        if (sgn) return x.u.hi < pow2(w - 1) || x.u.lo > pow2(w - 1) ? "elim.negate" : nullptr;
        return x.u.lo == 0 && x.u.hi == 0 ? "elim.negate" : nullptr;
    case Opcode::Divide:
        if (sgn) {
            const auto a = sv(x, 0);
            const auto b = sv(y, 1);
            if (!a || !b) return nullptr;
            const bool nonzero = b->lo > 0 || b->hi < 0;
            const bool no_overflow = b->lo > -1 || b->hi < -1 || a->lo > smin(w);
            return nonzero && no_overflow ? "elim.divide" : nullptr;
        }
        return y.u.lo >= 1 ? "elim.divide" : nullptr;
    case Opcode::Remainder:
        if (sgn) {
            const auto b = sv(y, 1);
            return b && (b->lo > 0 || b->hi < 0) ? "elim.remainder" : nullptr;
        }
        return y.u.lo >= 1 ? "elim.remainder" : nullptr;
    case Opcode::ShiftLeft:
    case Opcode::ShiftRight: return y.u.hi < w ? "elim.shift" : nullptr;
    case Opcode::Index:
        if (!sgn) return "elim.index";
        return x.u.hi < pow2(w - 1) ? "elim.index" : nullptr;
    case Opcode::ConvertInteger: {
        const unsigned to = l.to_width;
        const Iv target = l.to_signed ? Iv{smin(to), smax(to)} : Iv{0, umax(to)};
        Iv source;
        if (sgn) {
            const auto a = sv(x, 0);
            if (!a) return nullptr;
            source = *a;
        } else {
            source = x.u;
        }
        return source.lo >= target.lo && source.hi <= target.hi ? "elim.convert" : nullptr;
    }
    default: return nullptr;
    }
}

// The wrapping form of a checked Add or Subtract; the others lose their
// Checked flag (their result is the one lift::evaluate computes).
void drop_check(Inst& in) {
    if (in.lifted.op == lift::Opcode::Add) in.lifted.op = lift::Opcode::AddWrapping;
    else if (in.lifted.op == lift::Opcode::Subtract) in.lifted.op = lift::Opcode::SubtractWrapping;
    in.lifted.reason = 0;
    in.lifted.trap_exit = lift::no_exit;
    in.flags = static_cast<std::uint16_t>(in.flags & ~Checked);
    in.state = none;
}

// What an elimination round did to an instruction: the ids it touched.
struct Round {
    bool changed = false;
    std::vector<std::uint32_t> removed;
    std::vector<std::uint32_t> constants;
    // On a trial, the checked operations as they were before.
    std::vector<std::pair<std::uint32_t, Inst>> dropped;
};

// Rewrites `id`, an unchecked 64-bit BitAnd of a 64-bit wrapping sum or
// difference with 2^32 - 1, into the 32-bit wrapping sum or difference of
// the same operands when both are below 2^32: the low 32 bits of a sum or
// difference depend only on the operands' low 32 bits, and a 32-bit result
// is held zero-extended, so every bit of the word is the same. The 64-bit
// operation stays for any other user (dead-code removal drops it if none).
bool narrow_wrapping(Function& f, const Analysis& analysis, std::uint32_t node, std::uint32_t id) {
    const auto& in = f.insts[id];
    if (in.op != Op::Lift || (in.flags & Checked) != 0 || in.lifted.op != lift::Opcode::BitAnd ||
        in.lifted.width != 64 || in.operands[0] == none || in.operands[1] == none)
        return false;
    for (unsigned side = 0; side < 2; ++side) {
        const auto mask = in.operands[side];
        const auto value = in.operands[1 - side];
        if (f.insts[mask].op != Op::Const || f.insts[mask].imm != 0xFFFF'FFFFULL) continue;
        const auto& v = f.insts[value];
        if (v.op != Op::Lift || (v.flags & Checked) != 0 || v.lifted.width != 64 ||
            (v.lifted.op != lift::Opcode::AddWrapping && v.lifted.op != lift::Opcode::SubtractWrapping) ||
            v.operands[0] == none || v.operands[1] == none)
            continue;
        const auto x = v.operands[0];
        const auto y = v.operands[1];
        bool narrow = true;
        for (const auto operand : {x, y}) {
            if (f.insts[operand].type.type != Type::Int) {
                narrow = false;
                break;
            }
            const auto r = analysis.refined(operand, node);
            if (r.bottom || r.u.lo < 0 || r.u.hi > umax(32)) narrow = false;
        }
        if (!narrow) continue;
        const auto op = v.lifted.op;
        auto& out = f.insts[id];
        out.lifted.op = op;
        out.lifted.width = 32;
        out.lifted.is_signed = false;
        out.operands[0] = x;
        out.operands[1] = y;
        return true;
    }
    return false;
}

// Applies what `analysis` proves: removes the checks that cannot fail, the
// masks that do nothing, and folds what has one value. `guards` are the
// guards of this round (instructions that rely on one name it). With `trial`
// some of those guards may still go: only checks of arithmetic are removed,
// which prune_guards proves again. Every other rewrite would rest on a guard
// that nothing records.
Round eliminate(Function& f, const Cfg& cfg, const Analysis& analysis, Counts& counts,
                const std::vector<std::pair<std::uint32_t, std::uint32_t>>& guards, bool prove_bounds, bool trial = false) {
    Round round;
    Replacements repl(f.insts.size());
    std::vector<std::uint8_t> gone(f.insts.size(), 0);
    std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> inserted;
#ifdef NEURA_TEST_FRAME_HOOKS
    std::vector<std::tuple<std::uint32_t, std::uint32_t, Inst>> kept;
#endif
    const auto accesses = bounds_accesses(f);
    const auto guard_for = [&](std::uint32_t block, std::uint32_t local_guard) {
        if (local_guard != none) return local_guard;
        std::uint32_t best = none;
        std::uint32_t best_number = 0;
        for (const auto& [guard, guard_block] : guards) {
            if (guard_block == block || !cfg.dominates(guard_block, block)) continue;
            if (best == none || cfg.number[guard_block] >= best_number) {
                best = guard;
                best_number = cfg.number[guard_block];
            }
        }
        return best;
    };
    for (const auto b : cfg.rpo) {
        auto node = analysis.start_node(b);
        std::uint32_t local_guard = none;
        for (const auto id : f.blocks[b].insts) {
            auto& in = f.insts[id];
            if (in.op == Op::Guard) {
                node = analysis.after(node, id);
                for (const auto& [guard, guard_block] : guards) {
                    if (guard == id) {
                        local_guard = id;
                        break;
                    }
                }
                continue;
            }
            if (in.op == Op::Lift && (in.flags & Checked) != 0 && (in.flags & Kept) == 0) {
                const auto x = in.operands[0] == none ? Range{} : analysis.refined(in.operands[0], node);
                const auto y = in.operands[1] == none ? Range{} : analysis.refined(in.operands[1], node);
                const auto dx = in.operands[0] == none ? 64U : declared_width(f, in.operands[0]);
                const auto dy = in.operands[1] == none ? 64U : declared_width(f, in.operands[1]);
                const auto* kind = removable_kind(in.lifted, dx, dy, in.operands[1] != none, x, y);
                if (!kind && analysis.nonnegative_difference(id, node)) kind = "elim.difference";
#ifdef NEURA_TEST_FRAME_HOOKS
                if (kind == nullptr && !trial && keep_checks() == KeepChecks::Unproved &&
                    (in.lifted.op == lift::Opcode::Add || in.lifted.op == lift::Opcode::Subtract ||
                     in.lifted.op == lift::Opcode::Multiply)) {
                    kind = "elim.unproved";
                }
#endif
                if (kind != nullptr) {
                    if (trial) round.dropped.emplace_back(id, in);
#ifdef NEURA_TEST_FRAME_HOOKS
                    if (keep_checks() != KeepChecks::Off) {
                        kept.emplace_back(b, id, in);
                        std::get<Inst>(kept.back()).flags = static_cast<std::uint16_t>(in.flags | Kept);
                    }
#endif
                    drop_check(in);
                    in.guard = guard_for(b, local_guard);
                    ++counts[kind];
                    round.changed = true;
                    round.removed.push_back(id);
                }
                // Fall through to check strength-reduction of now-unchecked ops.
            }
            if (trial) continue;
            if (in.op == Op::Lift && (in.flags & Checked) == 0 && in.lifted.op == lift::Opcode::Divide &&
                in.lifted.is_signed && in.operands[0] != none && in.operands[1] != none &&
                f.insts[in.operands[1]].op == Op::Const) {
                const auto d = f.insts[in.operands[1]].imm;
                const auto w = in.lifted.width;
                if (d >= 2 && (d & (d - 1)) == 0 && d < (std::uint64_t{1} << (w - 1))) {
                    const auto x = analysis.refined(in.operands[0], node);
                    const auto dx = declared_width(f, in.operands[0]);
                    const auto sx = signed_view(x, dx, w);
                    if (sx && sx->lo >= 0) {
                        const auto shift = static_cast<std::uint64_t>(std::countr_zero(d));
                        Inst k;
                        k.op = Op::Const;
                        k.type = {Type::Int, static_cast<std::uint8_t>(w)};
                        k.imm = shift;
                        k.origin_block = in.origin_block;
                        k.origin_function = in.origin_function;
                        const auto k_id = static_cast<std::uint32_t>(f.insts.size());
                        f.insts.push_back(std::move(k));
                        repl.grow(f.insts.size());
                        gone.push_back(0);
                        inserted.emplace_back(b, id, k_id);
                        // Re-fetch `in` since f.insts may have reallocated.
                        auto& div_inst = f.insts[id];
                        div_inst.lifted.op = lift::Opcode::ShiftRight;
                        div_inst.lifted.is_signed = false;
                        div_inst.operands[1] = k_id;
                        ++counts["strength.sdiv_pow2"];
                        round.changed = true;
                    }
                }
                continue;
            }
            // An unchecked unsigned conversion of a value that already fits
            // its target, or a low-bit mask that keeps every bit the value
            // can have, leaves the word as it was: use the operand. Unsigned
            // values are held zero-extended, so the bits are the same at
            // either width.
            if (in.op == Op::Lift && (in.flags & Checked) == 0 && tracked(in) && in.operands[0] != none &&
                f.insts[in.operands[0]].type.type == Type::Int) {
                std::uint32_t same = none;
                if (in.lifted.op == lift::Opcode::ConvertInteger && !in.lifted.is_signed && !in.lifted.to_signed &&
                    in.lifted.to_width != 0) {
                    const auto x = analysis.refined(in.operands[0], node);
                    if (!x.bottom && x.u.lo >= 0 && x.u.hi <= umax(in.lifted.to_width)) same = in.operands[0];
                } else if (in.lifted.op == lift::Opcode::BitAnd && in.operands[1] != none &&
                           f.insts[in.operands[1]].type.type == Type::Int) {
                    for (unsigned side = 0; side < 2 && same == none; ++side) {
                        const auto mask = in.operands[side];
                        const auto value = in.operands[1 - side];
                        if (f.insts[mask].op != Op::Const) continue;
                        const auto c = f.insts[mask].imm;
                        if ((c & (c + 1)) != 0) continue;
                        const auto x = analysis.refined(value, node);
                        if (!x.bottom && x.u.lo >= 0 && x.u.hi <= static_cast<i128>(c)) same = value;
                    }
                }
                if (same != none) {
                    repl.set(id, same);
                    gone[id] = 1;
                    ++counts[in.lifted.op == lift::Opcode::BitAnd ? "copy.and" : "copy.convert"];
                    round.changed = true;
                    continue;
                }
                // (x + y) & (2^32 - 1), or (x - y), wrapping in 64 bits on
                // operands below 2^32: the same bits as the 32-bit wrapping
                // sum or difference, which is one 32-bit instruction.
                if (in.lifted.op == lift::Opcode::BitAnd && narrow_wrapping(f, analysis, node, id)) {
                    ++counts["narrow.wrapping"];
                    round.changed = true;
                    continue;
                }
            }
            if (in.op == Op::Lift) continue;
            if (in.op == Op::CheckIndex && prove_bounds) {
                const auto x = analysis.refined(in.operands[0], node);
                const auto len = analysis.refined(in.operands[1], node);
                if (((!x.bottom && !len.bottom && x.u.hi < len.u.lo) || analysis.index_below(in.operands[0], in.operands[1], node)) &&
                    covers_its_accesses(f, accesses, id)) {
                    gone[id] = 1;
                    ++counts["elim.bounds"];
                    round.changed = true;
                    round.removed.push_back(id);
                }
                continue;
            }
            if (in.op == Op::SwitchCheck) {
                const auto x = analysis.refined(in.operands[0], node);
                if (!x.bottom && x.u.hi < static_cast<i128>(in.imm)) {
                    gone[id] = 1;
                    ++counts["elim.switch"];
                    round.changed = true;
                    round.removed.push_back(id);
                }
                continue;
            }
            if (in.op == Op::Mask) {
                const auto x = analysis.refined(in.operands[0], node);
                const auto m = static_cast<unsigned>(in.imm);
                if (!x.bottom && x.u.hi <= umax(m) && f.insts[in.operands[0]].type.type == Type::Int) {
                    repl.set(id, in.operands[0]);
                    gone[id] = 1;
                    ++counts["copy.mask"];
                    round.changed = true;
                    continue;
                }
            }
            // A pure value with one possible value is that constant.
            if (tracked(in) && (in.op == Op::Mask || in.op == Op::Gather ||
                                (in.op == Op::Lift && (in.flags & Checked) == 0 && !lift::float_opcode(in.lifted.op) &&
                                 in.lifted.op != lift::Opcode::Constant))) {
                const auto r = analysis.base(id);
                if (!r.bottom && singleton(r.u)) {
                    in.op = Op::Const;
                    in.operands[0] = in.operands[1] = in.operands[2] = none;
                    in.count = 0;
                    in.imm = static_cast<std::uint64_t>(r.u.lo);
                    in.lifted = {};
                    in.state = none;
                    in.guard = none;
                    in.flags = 0;
                    ++counts["fold.range"];
                    round.changed = true;
                    round.constants.push_back(id);
                }
            }
        }
    }
#ifdef NEURA_TEST_FRAME_HOOKS
    for (auto& [b, before_id, copy] : kept) {
        inserted.emplace_back(b, before_id, static_cast<std::uint32_t>(f.insts.size()));
        f.insts.push_back(std::move(copy));
        repl.grow(f.insts.size());
        gone.push_back(0);
        ++counts["test.kept_check"];
    }
#endif
    for (const auto& [b, before_id, k_id] : inserted) {
        auto& insts = f.blocks[b].insts;
        const auto pos = std::find(insts.begin(), insts.end(), before_id);
        insts.insert(pos, k_id);
    }
    if (repl.any() || std::any_of(gone.begin(), gone.end(), [](std::uint8_t g) { return g != 0; })) {
        for (auto& in : f.insts) {
            if (bounds_access(in) && in.guard != none && gone[in.guard]) {
                // The proof is about the length the check compared, which
                // the access names from here on (forget_lengths).
                auto length = f.insts[in.guard].operands[1];
                if (f.insts[length].op == Op::Lift && f.insts[length].lifted.op == lift::Opcode::Divide) length = f.insts[length].operands[0];
                in.guard = f.insts[length].op == Op::LoadLength ? length : none;
                in.flags |= BoundsProven;
            }
        }
        repl.apply(f);
        for (auto& block : f.blocks) {
            std::vector<std::uint32_t> kept;
            for (const auto id : block.insts) {
                if (!gone[id]) kept.push_back(id);
            }
            block.insts = std::move(kept);
        }
    }
    return round;
}

// --- Induction variables and their guards --------------------------------------------------------------------

struct Candidate {
    std::uint32_t phi = none;
    // The value the preheader gives the phi, `init`, must be at least 0
    // (kind 0), or at most / at least the bound `limit` (kind 1 and 2).
    int kind = 0;
    std::uint32_t limit = none;
    std::uint32_t compare = none;
    bool second = false;
    bool down = false;
    bool is_signed = true;
    unsigned width = 0;
};

struct LoopCandidates {
    Loop loop;
    std::vector<Candidate> list;
};

// A value that does not change while the loop runs: defined outside it, a
// constant, or a phi of the head that only ever carries itself (it holds what
// the preheader gives it).
bool invariant_in(const Function& f, const Places& places, const Loop& loop, std::uint32_t v) {
    if (f.insts[v].op == Op::Const) return true;
    const auto b = places.block[v];
    if (b == none) return false;
    if (!(b < loop.in_body.size() && loop.in_body[b])) return true;
    if (f.insts[v].op != Op::Phi || b != loop.header) return false;
    const auto& header = f.blocks[loop.header];
    for (std::uint32_t k = 0; k < header.preds.size(); ++k) {
        if (loop.in_body[header.preds[k]] && f.extras[f.insts[v].extra + k] != v) return false;
    }
    return true;
}

// Whether the loop's preheader already holds the guard that `init` is not
// negative.
bool has_nonnegative_guard(const Function& f, const Loop& loop, std::uint32_t init) {
    const auto& header = f.blocks[loop.header];
    for (const auto p : header.preds) {
        if (!f.blocks[p].preheader || (p < loop.in_body.size() && loop.in_body[p])) continue;
        for (const auto id : f.blocks[p].insts) {
            const auto& g = f.insts[id];
            if (g.op != Op::Guard || !is_compare(f, g.operands[0])) continue;
            const auto& c = f.insts[g.operands[0]];
            if (c.lifted.op == lift::Opcode::GreaterEqual && c.operands[0] == init && c.operands[1] != none &&
                f.insts[c.operands[1]].op == Op::Const && f.insts[c.operands[1]].imm == 0) {
                return true;
            }
        }
    }
    return false;
}

std::vector<Candidate> candidates_of(const Function& f, const Cfg& cfg, const Places& places, const Analysis& analysis,
                                     const Loop& loop) {
    std::vector<Candidate> result;
    const auto& header = f.blocks[loop.header];
    std::vector<std::uint32_t> back;
    std::vector<std::uint32_t> entering;
    for (std::uint32_t k = 0; k < header.preds.size(); ++k) {
        (loop.in_body[header.preds[k]] ? back : entering).push_back(k);
    }
    if (back.empty() || entering.empty()) return result;
    for (const auto id : header.insts) {
        const auto& phi = f.insts[id];
        if (phi.op != Op::Phi) break;
        if (phi.type.type != Type::Int) continue;
        const auto next = f.extras[phi.extra + back[0]];
        bool same = true;
        for (const auto k : back) same = same && f.extras[phi.extra + k] == next;
        if (!same) continue;
        const auto& step = f.insts[next];
        if (step.op != Op::Lift || next >= places.block.size() || places.block[next] == none) continue;
        const auto op = step.lifted.op;
        if (op != lift::Opcode::Add && op != lift::Opcode::AddWrapping && op != lift::Opcode::Subtract &&
            op != lift::Opcode::SubtractWrapping) {
            continue;
        }
        if (step.lifted.width != phi.type.width) continue;
        const bool adds = op == lift::Opcode::Add || op == lift::Opcode::AddWrapping;
        std::uint32_t other = none;
        if (step.operands[0] == id) other = step.operands[1];
        else if (adds && step.operands[1] == id) other = step.operands[0];
        if (other == none || !invariant_in(f, places, loop, other)) continue;
        const auto step_range = analysis.base(other);
        const bool non_negative = !step_range.bottom && step_range.u.hi <= smax(phi.type.width);
        const bool signed_iv = step.lifted.is_signed;
        // The values the preheader gives the phi, from their own ranges.
        Range entry = bottom_range();
        bool starts_below = false;  // by one of the ways in, on which its guard would always fail
        for (const auto k : entering) {
            const auto v = f.extras[phi.extra + k];
            const auto way = rewidth(analysis.base(v), declared_width(f, v), phi.type.width);
            starts_below = starts_below || (!way.bottom && way.s.hi < 0);
            entry = join(entry, way);
        }
        bool counts_up = adds && non_negative;
        bool guarded = false;
        for (const auto k : entering) {
            guarded = guarded || (f.blocks[header.preds[k]].preheader && has_nonnegative_guard(f, loop, f.extras[phi.extra + k]));
        }
        if (counts_up && signed_iv && !guarded && !starts_below && !entry.bottom && entry.s.lo < 0) {
            Candidate c;
            c.phi = id;
            c.kind = 0;
            c.width = phi.type.width;
            result.push_back(c);
        }
        // The exit test i != y of a loop that steps by one.
        const bool unit = step.operands[0] == id ? (f.insts[step.operands[1]].op == Op::Const && f.insts[step.operands[1]].imm == 1)
                                                  : (f.insts[step.operands[0]].op == Op::Const && f.insts[step.operands[0]].imm == 1);
        if ((step.flags & Checked) == 0 || !unit) continue;
        for (const auto b : loop.body) {
            const auto& block = f.blocks[b];
            if (block.insts.empty() || block.succs.size() != 2) continue;
            const auto& last = f.insts[block.insts.back()];
            if (last.op != Op::Branch || !is_compare(f, last.operands[0])) continue;
            const auto& cmp = f.insts[last.operands[0]];
            if (cmp.lifted.op != lift::Opcode::NotEqual || cmp.guard != none) continue;
            const bool first = cmp.operands[0] == id;
            if (!first && cmp.operands[1] != id) continue;
            const auto y = first ? cmp.operands[1] : cmp.operands[0];
            if (!invariant_in(f, places, loop, y)) continue;
            const auto taken = block.succs[0];
            if (!loop.in_body[taken] || f.blocks[taken].preds.size() != 1 || loop.in_body[block.succs[1]]) continue;
            // The update comes after the test on every path: the true edge
            // leads to every latch and to the update.
            bool dominates_all = cfg.dominates(taken, places.block[next]);
            for (const auto latch : loop.latches) dominates_all = dominates_all && cfg.dominates(taken, latch);
            if (!dominates_all) continue;
            Candidate c;
            c.phi = id;
            c.kind = adds ? 1 : 2;
            c.limit = y;
            c.compare = last.operands[0];
            c.second = !first;
            c.down = !adds;
            c.is_signed = signed_iv;
            c.width = phi.type.width;
            result.push_back(c);
            break;
        }
    }
    return result;
}

bool has_checked_op(const Function& f, const Loop& loop) {
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Lift && (in.flags & Checked) != 0 && (in.flags & Kept) == 0) return true;
        }
    }
    return false;
}

std::uint32_t add_inst(Function& f, std::uint32_t block, Inst in) {
    in.origin_block = f.blocks[block].origin_block;
    in.origin_function = f.blocks[block].origin_function;
    const auto id = static_cast<std::uint32_t>(f.insts.size());
    f.insts.push_back(std::move(in));
    auto& insts = f.blocks[block].insts;
    insts.insert(insts.end() - 1, id);
    return id;
}

struct HeapBound {
    std::uint32_t bound;
    std::uint32_t length;
    // An affine index is bounded by bound squared. This limit on the
    // factor certifies that the square and the source index fit.
    std::uint64_t square_limit = 0;
    bool inclusive = false;
    auto operator<=>(const HeapBound&) const = default;
};

bool full_width_arithmetic(const Function& f, const Inst& in) {
    return in.op == Op::Lift && tracked(in) && in.lifted.width != 0 && in.lifted.width <= in.type.width &&
           std::all_of(in.operands, in.operands + 2, [&](std::uint32_t value) {
               return value != none && tracked(f.insts[value]) && declared_width(f, value) <= in.lifted.width;
           });
}

std::uint64_t floor_sqrt(std::uint64_t value) {
    std::uint64_t low = 0;
    std::uint64_t high = std::uint64_t{1} << 32;
    while (high - low > 1) {
        const auto middle = (low + high) / 2;
        if (middle * middle <= value) low = middle;
        else high = middle;
    }
    return low;
}

// Estimate when one guard on a loop limit can protect sums of indices
// and their product. A strict index contributes n - 1, an inclusive one
// n. Keep each estimated factor within the square root of the maximum.
// This only chooses a preflight. Range analysis must independently prove
// the arithmetic at each instruction before it can drop a check.
std::uint64_t factor_limit(const Function& f, const Analysis& analysis, const Loop& loop, std::uint32_t bound) {
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op != Op::Lift || !(in.flags & Checked) || in.lifted.op != lift::Opcode::Multiply ||
                !full_width_arithmetic(f, in)) continue;
            const auto maximum = in.lifted.is_signed ? smax(in.lifted.width) : umax(in.lifted.width);
            const auto factor = floor_sqrt(static_cast<std::uint64_t>(maximum));
            bool checked_sum = false;
            const auto limit_for = [&](std::uint32_t value) -> std::uint64_t {
                unsigned indices = 0;
                i128 offset = 0;
                // At most four terms, with room for four 64-bit literals.
                const auto sum = [&](auto&& self, std::uint32_t v, unsigned depth) -> bool {
                    const auto& term = f.insts[v];
                    if (term.op == Op::Const) {
                        offset += term.imm;
                        return true;
                    }
                    if (depth && full_width_arithmetic(f, term) && term.lifted.op == lift::Opcode::Add) {
                        if (term.flags & Checked) checked_sum = true;
                        return self(self, term.operands[0], depth - 1) && self(self, term.operands[1], depth - 1);
                    }
                    for (const auto upper : analysis.upper_bounds(v, analysis.start_node(b))) {
                        if (upper.value != bound) continue;
                        ++indices;
                        if (!upper.inclusive) --offset;
                        return true;
                    }
                    return false;
                };
                if (!sum(sum, value, 2) || !indices || offset >= factor) return 0;
                return static_cast<std::uint64_t>((factor - offset) / indices);
            };
            const auto left = limit_for(in.operands[0]);
            if (!left) continue;
            const auto limit = std::min(left, limit_for(in.operands[1]));
            const auto range = analysis.base(bound).u;
            if (checked_sum && limit && range.lo <= limit && range.hi > limit) return limit;
        }
    }
    return 0;
}

// For row*side+column, a shared strict bound on both subscripts gives
// row*side+column < side*side. The guard also proves the intermediate
// product and sum fit their original widths and the square fits uint64.
std::optional<HeapBound> affine_bound(const Function& f, const Analysis& analysis, std::uint32_t index,
                                      std::uint32_t length, std::uint32_t node) {
    const auto& add = f.insts[index_input(f, index)];
    if (!full_width_arithmetic(f, add) ||
        (add.lifted.op != lift::Opcode::Add && add.lifted.op != lift::Opcode::AddWrapping)) return std::nullopt;
    const auto maximum = [](const Inst& in) {
        return in.lifted.is_signed ? smax(in.lifted.width) : umax(in.lifted.width);
    };
    for (unsigned side = 0; side != 2; ++side) {
        const auto& mul = f.insts[add.operands[side]];
        if (!full_width_arithmetic(f, mul) || mul.lifted.op != lift::Opcode::Multiply) continue;
        const auto column = analysis.upper_bounds(add.operands[1 - side], node);
        for (unsigned factor = 0; factor != 2; ++factor) {
            const auto bound = mul.operands[factor];
            const auto row = analysis.upper_bounds(mul.operands[1 - factor], node);
            const auto below = [bound](const UpperBound& upper) { return !upper.inclusive && upper.value == bound; };
            if (!std::any_of(column.begin(), column.end(), below) || !std::any_of(row.begin(), row.end(), below)) continue;
            const auto largest = std::min(umax(64), std::min(maximum(add), maximum(mul)) + 1);
            return HeapBound{bound, length, floor_sqrt(static_cast<std::uint64_t>(largest))};
        }
    }
    return std::nullopt;
}

bool stable_length(const Function& f, const Loop& loop) {
    for (const auto block : loop.body) {
        for (const auto id : f.blocks[block].insts) {
            const auto& in = f.insts[id];
            // A fixed-width element replacement preserves the heap entry
            // and its length even if the write uses an alias of this list.
            if (in.op != Op::StoreElement && is_effect(in)) return false;
        }
    }
    return true;
}

bool available_at_header(const Function& f, const Cfg& cfg, const Places& places, const Loop& loop,
                         std::uint32_t value) {
    const auto block = places.block[value];
    return f.insts[value].op == Op::Const ||
           (block != none && block != loop.header && !loop.in_body[block] && cfg.dominates(block, loop.header));
}

// A 32-bit subscript as a sum: `constant` and each term's value times its
// factor, a value being a variable of the loop's head or one from outside the
// loop. The sum is over the integers; the subscript is its low 32 bits, since
// it is made of sums, differences and products with constants of that width.
struct LinearIndex {
    std::map<std::uint32_t, std::int64_t> terms;
    std::int64_t constant = 0;
};

// Factors and constants stay small, and the terms few, so that a sum of them
// over 32-bit values is far from 64 bits.
constexpr std::int64_t most_factor = std::int64_t{1} << 20;
constexpr std::size_t most_terms = 6;

bool add_linear(const Function& f, const Cfg& cfg, const Places& places, const Loop& loop, std::uint32_t value,
                std::int64_t factor, LinearIndex& sum, unsigned depth = 0) {
    if (value == none || depth > 12 || factor > most_factor || factor < -most_factor) return false;
    const auto& in = f.insts[value];
    const auto word = [](std::uint64_t bits) { return static_cast<std::int64_t>(lift::sign_extend(bits, 32)); };
    // One constant stands for all of its value, whatever their widths.
    if (in.op == Op::Const) {
        const auto constant = word(in.imm);
        if (constant > most_factor || constant < -most_factor) return false;
        sum.constant += factor * constant;
        return true;
    }
    if (in.type.type != Type::Int || in.type.width != 32) return false;
    if (available_at_header(f, cfg, places, loop, value) || (in.op == Op::Phi && places.block[value] == loop.header)) {
        sum.terms[value] += factor;
        return true;
    }
    if (in.op != Op::Lift || in.lifted.width != 32) return false;
    const auto add = [&](std::uint32_t v, std::int64_t k) {
        return add_linear(f, cfg, places, loop, v, k, sum, depth + 1);
    };
    switch (in.lifted.op) {
    case lift::Opcode::Add:
    case lift::Opcode::AddWrapping: return add(in.operands[0], factor) && add(in.operands[1], factor);
    case lift::Opcode::Subtract:
    case lift::Opcode::SubtractWrapping: return add(in.operands[0], factor) && add(in.operands[1], -factor);
    case lift::Opcode::Multiply:
        for (unsigned side = 0; side < 2; ++side) {
            const auto& scale = f.insts[in.operands[side]];
            if (scale.op != Op::Const) continue;
            const auto by = word(scale.imm);
            return by <= most_factor && by >= -most_factor && add(in.operands[1 - side], factor * by);
        }
        return false;
    default: return false;
    }
}

// 1 when the head's variable `phi` grows by one on every turn, -1 when it
// falls by one, 0 when it is no such variable. A larger step is left out: its
// last value can lie well before the limit, and in a list that ends with the
// last record a guard on the limit fails. The sum may wrap: the bound sees to
// that.
std::int64_t step_of(const Function& f, const Loop& loop, std::uint32_t phi) {
    std::int64_t step = 0;
    const auto& preds = f.blocks[loop.header].preds;
    for (std::uint32_t k = 0; k < preds.size(); ++k) {
        if (!loop.in_body[preds[k]]) continue;
        const auto& in = f.insts[f.extras[f.insts[phi].extra + k]];
        if (in.op != Op::Lift || in.lifted.width != 32 || in.operands[0] != phi) return 0;
        const bool minus = in.lifted.op == lift::Opcode::Subtract || in.lifted.op == lift::Opcode::SubtractWrapping;
        if (!minus && in.lifted.op != lift::Opcode::Add && in.lifted.op != lift::Opcode::AddWrapping) return 0;
        const auto& constant = f.insts[in.operands[1]];
        if (constant.op != Op::Const) return 0;
        const auto by = static_cast<std::int64_t>(lift::sign_extend(constant.imm, 32)) * (minus ? -1 : 1);
        if ((by != 1 && by != -1) || (step != 0 && by != step)) return 0;
        step = by;
    }
    return step;
}

// The value a test on every way to the edge `from` -> `to` keeps `value` from
// passing on its way `up` or down: a signed comparison with a value from
// outside the loop.
struct Reach {
    std::uint32_t value = none;
    bool inclusive = false;
    auto operator<=>(const Reach&) const = default;
};

Reach reach_of(const Function& f, const Cfg& cfg, const Places& places, const Loop& loop, std::uint32_t value, bool up,
               std::uint32_t from, std::uint32_t to) {
    using enum lift::Opcode;
    for (;;) {
        const auto& block = f.blocks[from];
        const auto& last = f.insts[block.insts.back()];
        if (last.op == Op::Branch && block.succs.size() == 2 && block.succs[0] != block.succs[1]) {
            const auto& test = f.insts[last.operands[0]];
            const bool sense = block.succs[0] == to;
            for (unsigned side = 0; side < 2 && test.op == Op::Lift && test.lifted.width == 32 && test.lifted.is_signed; ++side) {
                const auto op = test.lifted.op;
                if (op != Less && op != LessEqual && op != Greater && op != GreaterEqual) break;
                const auto limit = test.operands[1 - side];
                if (test.operands[side] != value || !available_at_header(f, cfg, places, loop, limit) ||
                    (f.insts[limit].op != Op::Const && f.insts[limit].type != ValueType{Type::Int, 32})) continue;
                const bool below = ((op == Less || op == LessEqual) == (side == 0)) == sense;
                if (below != up) continue;
                return {limit, (op == LessEqual || op == GreaterEqual) == sense};
            }
        }
        // Up to the next block on every way here that has one way in.
        for (;;) {
            if (from == loop.header || !loop.in_body[from]) return {};
            to = from;
            from = cfg.idom[from];
            if (from == none) return {};
            if (f.blocks[to].preds.size() == 1 && f.blocks[to].preds[0] == from) break;
        }
    }
}

// How a variable of the loop's head moves, and how far. Its test stands on
// every way round the loop, so a value it moves on from has passed it.
struct Course {
    std::int64_t step = 0;
    Reach reach;
    auto operator<=>(const Course&) const = default;
};

// The accesses of a loop whose subscripts differ in their constant alone.
struct LinearBound {
    std::map<std::uint32_t, std::int64_t> terms;
    std::map<std::uint32_t, Course> courses;  // the variables among them
    auto operator<=>(const LinearBound&) const = default;
};

// Their guards: those on the sum itself once, and one for each list.
struct LinearPlan {
    struct List {
        std::vector<std::uint32_t> checks;
        std::int64_t most = std::numeric_limits<std::int64_t>::min();
        std::uint32_t guard = none;
    };
    std::map<std::uint32_t, List> lists;  // by their length
    std::int64_t least = std::numeric_limits<std::int64_t>::max();
    std::int64_t most() const {
        auto most = std::numeric_limits<std::int64_t>::min();
        for (const auto& [length, list] : lists) most = std::max(most, list.most);
        return most;
    }
};

// The bound that a check of `index` in `block` needs before `loop`, and the
// constant of its sum; none when a turn may go without it.
std::optional<std::pair<LinearBound, std::int64_t>> linear_bound(const Function& f, const Cfg& cfg, const Places& places,
                                                                 const Loop& loop, std::uint32_t index,
                                                                 std::uint32_t block) {
    for (const auto p : f.blocks[loop.header].preds) {
        if (loop.in_body[p] && !cfg.dominates(block, p)) return std::nullopt;
    }
    LinearIndex sum;
    if (!add_linear(f, cfg, places, loop, index_input(f, index), 1, sum)) return std::nullopt;
    std::erase_if(sum.terms, [](const auto& term) { return term.second == 0; });
    if (sum.terms.size() > most_terms) return std::nullopt;
    LinearBound bound{std::move(sum.terms), {}};
    for (const auto& [value, factor] : bound.terms) {
        if (factor > most_factor || factor < -most_factor) return std::nullopt;
        if (places.block[value] != loop.header) continue;
        const auto step = step_of(f, loop, value);
        if (step == 0 || block == loop.header || f.blocks[block].preds.size() != 1) return std::nullopt;
        const auto reach = reach_of(f, cfg, places, loop, value, step > 0, f.blocks[block].preds[0], block);
        if (reach.value == none) return std::nullopt;
        bound.courses[value] = {step, reach};
    }
    if (bound.courses.empty()) return std::nullopt;
    return std::pair{std::move(bound), sum.constant};
}

// The guards of a plan: the sum at the end where it is greatest is below the
// length, and at the other end it is not below 0. Between them it is in the
// list on every turn, and so are the low 32 bits of it, which the loop takes.
void insert_linear_bound(Function& f, const Loop& loop, const LinearBound& bound, LinearPlan& plan,
                         std::uint32_t preheader, std::uint32_t state) {
    const auto literal = [&](std::int64_t v) {
        Inst in;
        in.op = Op::Const;
        in.type = {Type::Int, 64};
        in.imm = static_cast<std::uint64_t>(v);
        return add_inst(f, preheader, in);
    };
    const auto lifted = [&](lift::Opcode op, std::uint32_t a, std::uint32_t b) {
        Inst in;
        in.op = Op::Lift;
        in.type = {Type::Int, 64};
        in.lifted.op = op;
        in.lifted.width = 64;
        in.operands[0] = a;
        in.operands[1] = b;
        return add_inst(f, preheader, in);
    };
    const auto wide = [&](std::uint32_t v) {
        if (f.insts[v].op == Op::Const) {
            return literal(static_cast<std::int64_t>(lift::sign_extend(f.insts[v].imm, 32)));
        }
        Inst in;
        in.op = Op::Lift;
        in.type = {Type::Int, 64};
        in.lifted.op = lift::Opcode::ConvertInteger;
        in.lifted.width = 32;
        in.lifted.is_signed = true;
        in.lifted.to_width = 64;
        in.lifted.to_signed = true;
        in.operands[0] = v;
        return add_inst(f, preheader, in);
    };
    const auto guard = [&](lift::Opcode op, std::uint32_t a, std::uint32_t b) {
        Inst compare;
        compare.op = Op::Lift;
        compare.type = {Type::Int, 1};
        compare.lifted.op = op;
        compare.lifted.width = 64;
        compare.lifted.is_signed = true;
        compare.operands[0] = a;
        compare.operands[1] = b;
        Inst check;
        check.op = Op::Guard;
        check.operands[0] = add_inst(f, preheader, compare);
        check.state = state;
        check.flags = Checked | SumBound;
        return add_inst(f, preheader, check);
    };
    struct Ends {
        std::uint32_t first = none, last = none;
    };
    std::map<std::uint32_t, Ends> ends;
    for (const auto& [value, factor] : bound.terms) {
        const auto found = bound.courses.find(value);
        if (found == bound.courses.end()) {
            const auto v = wide(value);
            ends[value] = {v, v};
            continue;
        }
        const auto& course = found->second;
        Ends e;
        e.first = wide(entry_operand(f, loop, value));
        const auto limit = wide(course.reach.value);
        const bool up = course.step > 0;
        e.last = course.reach.inclusive ? limit
                                        : lifted(up ? lift::Opcode::SubtractWrapping : lift::Opcode::AddWrapping, limit, literal(1));
        // One step on from the last value fits in 32 bits, as it does from
        // the last before a limit: the loop's sum does not wrap.
        if (course.reach.inclusive) {
            guard(up ? lift::Opcode::LessEqual : lift::Opcode::GreaterEqual, e.last, literal((up ? smax(32) : smin(32)) - course.step));
        }
        ends[value] = e;
    }
    const auto sum = [&](bool most, std::int64_t constant) {
        auto total = none;
        for (const auto& [value, factor] : bound.terms) {
            const auto found = bound.courses.find(value);
            const bool last = found != bound.courses.end() && ((found->second.step > 0) == (factor > 0)) == most;
            auto term = last ? ends[value].last : ends[value].first;
            const auto size = factor < 0 ? -factor : factor;
            if (size != 1) term = lifted(lift::Opcode::Multiply, term, literal(size));
            if (total == none) total = factor > 0 ? term : lifted(lift::Opcode::SubtractWrapping, literal(0), term);
            else total = lifted(factor > 0 ? lift::Opcode::AddWrapping : lift::Opcode::SubtractWrapping, total, term);
        }
        return constant == 0 ? total : lifted(lift::Opcode::AddWrapping, total, literal(constant));
    };
    guard(lift::Opcode::GreaterEqual, sum(false, plan.least), literal(0));
    const auto most = plan.most();
    const auto top = sum(true, most);
    // The loop's subscript is a 32-bit number, whatever the length. Without
    // a turn the sum may be below 0 here.
    guard(lift::Opcode::LessEqual, top, literal(smax(32)));
    for (auto& [length, list] : plan.lists) {
        const auto end = list.most == most ? top : lifted(lift::Opcode::AddWrapping, top, literal(list.most - most));
        list.guard = guard(lift::Opcode::Less, end, length);
    }
}

// Whether the guards of a plan can hold, as far as constants tell. One that
// cannot would cost every sum of the loop.
bool can_hold(const Function& f, const Loop& loop, const LinearBound& bound, std::int64_t least, std::int64_t most) {
    struct End {
        std::int64_t constant = 0;
        std::map<std::uint32_t, std::int64_t> terms;
    };
    const auto add = [&](End& end, std::uint32_t v, std::int64_t factor, std::int64_t beside = 0) {
        end.constant += factor * beside;
        if (f.insts[v].op == Op::Const) end.constant += factor * static_cast<std::int64_t>(lift::sign_extend(f.insts[v].imm, 32));
        else if ((end.terms[v] += factor) == 0) end.terms.erase(v);
    };
    End low{least, {}}, high{most, {}};
    for (const auto& [value, factor] : bound.terms) {
        const auto found = bound.courses.find(value);
        if (found == bound.courses.end()) {
            add(low, value, factor);
            add(high, value, factor);
            continue;
        }
        const auto& course = found->second;
        const bool up = course.step > 0;
        const auto beside = course.reach.inclusive ? 0 : up ? -1 : 1;
        End last;
        add(last, course.reach.value, 1, beside);
        if (last.terms.empty() && (up ? last.constant > smax(32) - course.step : last.constant < smin(32) - course.step)) return false;
        const bool rising = up == (factor > 0);
        add(rising ? low : high, entry_operand(f, loop, value), factor);
        add(rising ? high : low, course.reach.value, factor, beside);
    }
    return !(low.terms.empty() && low.constant < 0) && !(high.terms.empty() && high.constant > smax(32));
}

// `limit_state` is the state of the guard on `factor_limit`, and none without
// one: the access rests on the other guards alone.
std::uint32_t insert_heap_bound(Function& f, const HeapBound& proof, std::uint32_t preheader, std::uint32_t state,
                                std::uint64_t factor_limit, std::uint32_t limit_state) {
    const auto guard = [&](lift::Opcode op, std::uint32_t lhs, std::uint32_t rhs, std::uint32_t replay) {
        Inst compare;
        compare.op = Op::Lift;
        compare.type = {Type::Int, 1};
        compare.lifted.op = op;
        compare.lifted.width = 64;
        compare.operands[0] = lhs;
        compare.operands[1] = rhs;
        const auto condition = add_inst(f, preheader, compare);
        Inst check;
        check.op = Op::Guard;
        check.operands[0] = condition;
        check.state = replay;
        check.flags = Checked;
        return add_inst(f, preheader, check);
    };
    auto bound = proof.bound;
    auto fits = none;
    if (f.insts[bound].op == Op::Const) bound = add_inst(f, preheader, f.insts[bound]);
    if (proof.square_limit || factor_limit) {
        Inst limit;
        limit.op = Op::Const;
        limit.type = {Type::Int, 64};
        limit.imm = proof.square_limit ? proof.square_limit : factor_limit;
        const auto max_factor = add_inst(f, preheader, limit);
        fits = guard(lift::Opcode::LessEqual, bound, max_factor, proof.square_limit ? state : limit_state);
    }
    if (proof.square_limit) {
        Inst square;
        square.op = Op::Lift;
        square.type = {Type::Int, 64};
        square.lifted.op = lift::Opcode::Multiply;
        square.lifted.width = 64;
        square.operands[0] = bound;
        square.operands[1] = bound;
        square.guard = fits;
        bound = add_inst(f, preheader, square);
    }
    return guard(proof.inclusive ? lift::Opcode::Less : lift::Opcode::LessEqual, bound, proof.length, state);
}

// Guards in the preheader for the candidates of `loop_header`'s loop; the
// ids of the guards made, and the preheader.
using Made = std::vector<std::pair<std::uint32_t, const char*>>;

Made make_guards(Function& f, const Loop& loop, const std::vector<Candidate>& list, std::uint32_t& preheader_out,
                 Counts& counts) {
    const auto preheader = make_preheader(f, loop);
    preheader_out = preheader;
    const auto state = preheader_state(f, loop, preheader);
    f.states[state].start_guard = true;
    Made made;
    for (const auto& c : list) {
        const auto init = entry_operand(f, loop, c.phi);
        Inst compare;
        compare.op = Op::Lift;
        compare.type = {Type::Int, 1};
        compare.operands[0] = init;
        if (c.kind == 0) {
            Inst zero;
            zero.op = Op::Const;
            zero.type = {Type::Int, static_cast<std::uint8_t>(c.width)};
            zero.imm = 0;
            const auto zero_id = add_inst(f, preheader, zero);
            compare.operands[1] = zero_id;
            compare.lifted.op = lift::Opcode::GreaterEqual;
            compare.lifted.is_signed = true;
        } else {
            // A bound the head's phi carries unchanged is what the preheader
            // gives it; a constant of the loop body is made again in the
            // preheader, where the one in the body is not defined.
            const bool head_phi = f.insts[c.limit].op == Op::Phi &&
                                  std::find(f.blocks[loop.header].insts.begin(), f.blocks[loop.header].insts.end(), c.limit) !=
                                      f.blocks[loop.header].insts.end();
            if (head_phi) {
                compare.operands[1] = entry_operand(f, loop, c.limit);
            } else if (f.insts[c.limit].op == Op::Const) {
                Inst bound = f.insts[c.limit];
                bound.guard = none;
                compare.operands[1] = add_inst(f, preheader, bound);
            } else {
                compare.operands[1] = c.limit;
            }
            compare.lifted.op = c.kind == 1 ? lift::Opcode::LessEqual : lift::Opcode::GreaterEqual;
            compare.lifted.is_signed = c.is_signed;
        }
        compare.lifted.width = static_cast<std::uint8_t>(c.width);
        const auto compare_id = add_inst(f, preheader, compare);
        Inst guard;
        guard.op = Op::Guard;
        guard.operands[0] = compare_id;
        guard.state = state;
        guard.flags = Checked;
        const auto guard_id = add_inst(f, preheader, guard);
        const char* kind = c.kind == 0 ? "guard.init_nonnegative" : "guard.init_bounded";
        made.emplace_back(guard_id, kind);
        if (c.kind != 0) {
            auto& ne = f.insts[c.compare];
            ne.guard = guard_id;
            ne.imm = (c.second ? 1U : 0U) | (c.down ? 2U : 0U) | (c.is_signed ? 4U : 0U);
        }
        ++counts[kind];
    }
    return made;
}

// Whether `analysis`, of a graph without the checks in `dropped`, proves that
// each of them passes.
bool proves(const Function& f, const Cfg& cfg, const Analysis& analysis,
            const std::vector<std::pair<std::uint32_t, Inst>>& dropped) {
    std::map<std::uint32_t, const Inst*> before;
    for (const auto& [id, in] : dropped) before.emplace(id, &in);
    for (const auto b : cfg.rpo) {
        auto node = analysis.start_node(b);
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op == Op::Guard) node = analysis.after(node, id);
            const auto found = before.find(id);
            if (found == before.end()) continue;
            const auto& in = *found->second;
            const auto range = [&](std::uint32_t v) { return v == none ? Range{} : analysis.refined(v, node); };
            const auto width = [&](std::uint32_t v) { return v == none ? 64U : declared_width(f, v); };
            if (removable_kind(in.lifted, width(in.operands[0]), width(in.operands[1]), in.operands[1] != none,
                               range(in.operands[0]), range(in.operands[1])) == nullptr &&
                !analysis.nonnegative_difference(id, node)) {
                return false;
            }
        }
    }
    return true;
}

// Takes out the guards nothing relies on, with the comparison and the
// constant they read. An instruction names one guard, the nearest, but its
// proof may rest on others, also on one that does not dominate it (through a
// phi): the checks that went have to be proved again without the guards that
// go, or all guards stay.
void prune_guards(Function& f, const Made& made, const Round& round, Counts& counts, std::span<const std::uint8_t> only = {}) {
    std::vector<std::uint8_t> named(f.insts.size(), 0);
    for (const auto& in : f.insts) {
        if (in.guard != none && in.guard < named.size()) named[in.guard] = 1;
    }
    std::vector<std::uint8_t> goes(f.insts.size(), 0);
    std::vector<const char*> kinds;
    for (const auto& [g, kind] : made) {
        if (named[g]) continue;
        goes[g] = goes[f.insts[g].operands[0]] = 1;
        kinds.push_back(kind);
    }
    if (kinds.empty()) return;
    std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> before;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        auto& insts = f.blocks[b].insts;
        if (std::none_of(insts.begin(), insts.end(), [&](std::uint32_t id) { return goes[id] != 0; })) continue;
        before.emplace_back(b, insts);
        std::erase_if(insts, [&](std::uint32_t id) { return goes[id] != 0; });
    }
    if (!round.dropped.empty()) {
        const Cfg cfg(f);
        Analysis analysis(f, cfg);
        if (!analysis.run(only) || !proves(f, cfg, analysis, round.dropped)) {
            for (auto& [b, insts] : before) f.blocks[b].insts = std::move(insts);
            ++counts["guard.kept"];
            return;
        }
    }
    for (const auto* kind : kinds) {
        --counts[kind];
        ++counts["guard.pruned"];
    }
}

// Every guard with its block.
std::vector<std::pair<std::uint32_t, std::uint32_t>> guards_of(const Function& f, const Cfg& cfg) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> guards;
    for (const auto b : cfg.rpo) {
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op == Op::Guard) guards.emplace_back(id, b);
        }
    }
    return guards;
}

} // namespace

std::string audit_lift(const lift::Instruction& l, unsigned result_width, unsigned dx, unsigned dy, bool has_y, std::uint64_t x_lo,
                       std::uint64_t x_hi, std::uint64_t y_lo, std::uint64_t y_hi, std::uint64_t samples) {
    const auto x = from_u(dx, x_lo, x_hi);
    const auto y = has_y ? from_u(dy, y_lo, y_hi) : Range{};
    const auto result = transfer_lift(l, result_width, x, y, dx, dy, has_y);
    const auto* removable = removable_kind(l, dx, dy, has_y, x, y);
    const auto describe_pair = [&](std::uint64_t a, std::uint64_t b) {
        return "op " + std::to_string(static_cast<int>(l.op)) + " w" + std::to_string(l.width) + (l.is_signed ? "s" : "u") +
               " operands " + std::to_string(a) + "," + std::to_string(b) + " in [" + std::to_string(x_lo) + "," +
               std::to_string(x_hi) + "]x[" + std::to_string(y_lo) + "," + std::to_string(y_hi) + "]";
    };
    // Every pair when the intervals are small, else the ends and `samples`
    // others of each.
    const auto points = [&](std::uint64_t lo, std::uint64_t hi) {
        std::vector<std::uint64_t> list;
        if (hi - lo < 64) {
            for (std::uint64_t i = 0; i <= hi - lo; ++i) list.push_back(lo + i);
            return list;
        }
        list = {lo, lo + 1, hi - 1, hi};
        std::uint64_t seed = lo * 0x9e3779b97f4a7c15ULL + hi;
        for (std::uint64_t i = 0; i < samples; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            list.push_back(hi - lo == ~std::uint64_t{0} ? seed : lo + (seed >> 11) % (hi - lo + 1));
        }
        return list;
    };
    for (const auto a : points(x_lo, x_hi)) {
        for (const auto b : has_y ? points(y_lo, y_hi) : std::vector<std::uint64_t>{0}) {
            bool failed = false;
            const auto r = lift::evaluate(l, a, b, failed);
            if (failed) {
                if (removable) return "a check that can fail is removable: " + describe_pair(a, b);
                continue;
            }
            if (x.bottom || (has_y && y.bottom)) continue;
            if (result.bottom) return "an execution that passes has a result the range excludes (bottom): " + describe_pair(a, b);
            if (static_cast<i128>(r) < result.u.lo || static_cast<i128>(r) > result.u.hi) {
                return "the result " + std::to_string(r) + " is outside the unsigned range: " + describe_pair(a, b);
            }
            const auto sr = static_cast<i128>(lift::sign_extend(r, result_width));
            if (sr < result.s.lo || sr > result.s.hi) {
                return "the result " + std::to_string(r) + " is outside the signed range: " + describe_pair(a, b);
            }
        }
    }
    return "";
}

std::string audit_refine(lift::Opcode op, bool sense, bool is_signed, unsigned w, unsigned dx, unsigned dy, std::uint64_t x_lo,
                         std::uint64_t x_hi, std::uint64_t y_lo, std::uint64_t y_hi, std::uint64_t samples) {
    Rel rel{};
    switch (op) {
    case lift::Opcode::Equal: rel = Rel::Eq; break;
    case lift::Opcode::NotEqual: rel = Rel::Ne; break;
    case lift::Opcode::Less: rel = Rel::Lt; break;
    case lift::Opcode::LessEqual: rel = Rel::Le; break;
    case lift::Opcode::Greater: rel = Rel::Gt; break;
    default: rel = Rel::Ge; break;
    }
    if (!sense) rel = negate(rel);
    const auto x = from_u(dx, x_lo, x_hi);
    const auto y = from_u(dy, y_lo, y_hi);
    auto xr = x;
    auto yr = y;
    refine_by(rel, is_signed, w, xr, y, dx, dy);
    refine_by(flip(rel), is_signed, w, yr, x, dy, dx);
    lift::Instruction l;
    l.op = op;
    l.width = static_cast<std::uint8_t>(w);
    l.is_signed = is_signed;
    const auto points = [&](std::uint64_t lo, std::uint64_t hi) {
        std::vector<std::uint64_t> list;
        if (hi - lo < 64) {
            for (std::uint64_t i = 0; i <= hi - lo; ++i) list.push_back(lo + i);
            return list;
        }
        list = {lo, lo + 1, hi - 1, hi};
        std::uint64_t seed = lo * 0x9e3779b97f4a7c15ULL + hi;
        for (std::uint64_t i = 0; i < samples; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            list.push_back(hi - lo == ~std::uint64_t{0} ? seed : lo + (seed >> 11) % (hi - lo + 1));
        }
        return list;
    };
    const auto inside = [](const Range& r, std::uint64_t v, unsigned declared) {
        return !r.bottom && static_cast<i128>(v) >= r.u.lo && static_cast<i128>(v) <= r.u.hi &&
               static_cast<i128>(lift::sign_extend(v, declared)) >= r.s.lo &&
               static_cast<i128>(lift::sign_extend(v, declared)) <= r.s.hi;
    };
    for (const auto a : points(x_lo, x_hi)) {
        for (const auto b : points(y_lo, y_hi)) {
            bool failed = false;
            const bool holds = (lift::evaluate(l, a, b, failed) == 1) == sense;
            if (!holds) continue;
            if (!inside(xr, a, dx) || !inside(yr, b, dy)) {
                return "a pair that satisfies " + std::string(sense ? "" : "not ") + "op " + std::to_string(static_cast<int>(op)) + " w" +
                       std::to_string(w) + (is_signed ? "s" : "u") + " is outside the refined ranges: " + std::to_string(a) + "," +
                       std::to_string(b) + " in [" + std::to_string(x_lo) + "," + std::to_string(x_hi) + "]x[" +
                       std::to_string(y_lo) + "," + std::to_string(y_hi) + "]";
            }
        }
    }
    return "";
}

bool eliminate_checks(const nvr::Image&, Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    bool any = false;
    {
        Cfg cfg(f);
        Analysis analysis(f, cfg);
        if (!analysis.run()) return false;
        any = eliminate(f, cfg, analysis, counts, guards_of(f, cfg), true).changed;
    }
    // Guards of induction variables: facts about the value a loop starts
    // with, which an entry from the interpreter gives from the frame.
    for (unsigned round = 0; round < 4; ++round) {
        Cfg cfg(f);
        Places places(f);
        Analysis analysis(f, cfg);
        if (!analysis.run()) return any;
        const auto loops = find_loops(f, cfg);
        std::vector<std::pair<std::uint32_t, std::vector<Candidate>>> chosen;
        for (const auto& loop : loops) {
            if (head_state(f, loop) == none || !has_checked_op(f, loop)) continue;
            if (loop_preflight_disabled(f, loop, checked_loops, false, true)) continue;
            auto list = candidates_of(f, cfg, places, analysis, loop);
            if (!list.empty()) chosen.emplace_back(loop.header, std::move(list));
        }
        if (chosen.empty()) return any;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> guards;
        Made made_all;
        for (const auto& [header, list] : chosen) {
            Cfg now(f);
            const auto current = find_loops(f, now);
            const auto found = std::find_if(current.begin(), current.end(), [&](const Loop& l) { return l.header == header; });
            if (found == current.end()) continue;
            std::uint32_t preheader = none;
            const auto made = make_guards(f, *found, list, preheader, counts);
            for (const auto& m : made) {
                guards.emplace_back(m.first, preheader);
                made_all.push_back(m);
            }
        }
        Cfg cfg2(f);
        Analysis with_guards(f, cfg2);
        if (!with_guards.run()) {
            // The guards stay (they are sound), the analysis just does not
            // use them.
            return any;
        }
        // The heap-preheader pass records the exact guard covering an
        // access. Bounds proved here can depend on several induction guards.
        const auto result = eliminate(f, cfg2, with_guards, counts, guards, false, true);
        prune_guards(f, made_all, result, counts);
        if (!result.changed) return any;
        any = true;
        // The guards that are left stay, so every rewrite may use them.
        const Cfg cfg3(f);
        Analysis settled(f, cfg3);
        if (!settled.run()) return any;
        eliminate(f, cfg3, settled, counts, guards_of(f, cfg3), false);
    }
    return any;
}

bool guard_value_ranges(Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    // Fewer checks than this in a turn are not worth two more analyses of the
    // function.
    constexpr std::size_t least_checks = 3;
    // An overflow check of a sum, a difference or a product.
    const auto overflows = [&](std::uint32_t id) {
        const auto& in = f.insts[id];
        return in.op == Op::Lift && (in.flags & Checked) != 0 && (in.flags & Kept) == 0 &&
               (in.lifted.op == lift::Opcode::Add || in.lifted.op == lift::Opcode::Subtract ||
                in.lifted.op == lift::Opcode::Multiply);
    };
    const auto checks_of = [&](const Loop& loop) {
        std::size_t count = 0;
        for (const auto b : loop.body) count += static_cast<std::size_t>(std::ranges::count_if(f.blocks[b].insts, overflows));
        return count;
    };
    const Cfg cfg(f);
    const Places places(f);
    auto loops = find_loops(f, cfg);
    std::vector<std::uint8_t> heads(f.blocks.size(), 0);
    for (const auto& loop : loops) heads[loop.header] = 1;
    std::erase_if(loops, [&](const Loop& loop) {
        const bool innermost = std::ranges::none_of(loop.body, [&](std::uint32_t b) { return b != loop.header && heads[b] != 0; });
        return !innermost || head_state(f, loop) == none || checks_of(loop) < least_checks ||
               loop_preflight_disabled(f, loop, checked_loops, true);
    });
    if (loops.empty()) return false;

    // What each loop's checked operations rest on and the loop does not
    // change: their operands from outside it, the start of a variable they
    // read, and what the loop compares such a variable with. An operation that
    // rests on anything else (what the loop loads, a sum it keeps) stays
    // checked whatever the preheader compares, so it does not count.
    constexpr std::size_t most_values = 4;
    std::vector<std::vector<std::uint32_t>> inputs(loops.size());
    std::vector<std::uint8_t> multiplies(loops.size(), 0);
    for (std::size_t i = 0; i < loops.size(); ++i) {
        const auto& loop = loops[i];
        std::vector<std::uint32_t> compares;
        for (const auto b : loop.body) {
            for (const auto id : f.blocks[b].insts) {
                if (is_compare(f, id)) compares.push_back(id);
            }
        }
        // Whether `v` can have a bound, and what from outside the loop that
        // takes. A value met again on the way says nothing new.
        std::map<std::uint32_t, bool> known;
        std::set<std::uint32_t> rests_on;
        const auto bounded = [&](const auto& self, std::uint32_t v, unsigned depth) -> bool {
            if (v == none || depth > 16 || !tracked(f.insts[v])) return false;
            const auto& in = f.insts[v];
            if (in.op == Op::Const || in.type.width < 32) return true;
            const auto b = places.block[v];
            if (b == none) return false;
            if (!loop.in_body[b]) {
                rests_on.insert(v);
                return true;
            }
            const auto [found, fresh] = known.try_emplace(v, true);
            if (!fresh) return found->second;
            bool result = in.op == Op::Lift || in.op == Op::Mask || in.op == Op::Phi;
            if (in.op == Op::Phi && b == loop.header) {
                bool compared = false;
                for (const auto c : compares) {
                    const auto& compare = f.insts[c];
                    for (unsigned side = 0; side < 2; ++side) {
                        const auto x = compare.operands[side];
                        if (x != v && std::find(f.extras.begin() + in.extra, f.extras.begin() + in.extra + in.count, x) ==
                                          f.extras.begin() + in.extra + in.count) {
                            continue;
                        }
                        compared = self(self, compare.operands[1 - side], depth + 1) || compared;
                    }
                }
                result = compared;
            }
            if (result && in.op == Op::Phi && b == loop.header) {
                const auto& preds = f.blocks[b].preds;
                std::set<std::uint32_t> entering;
                for (std::uint32_t k = 0; k < in.count; ++k) {
                    const auto operand = f.extras[in.extra + k];
                    if (!loop.in_body[preds[k]]) entering.insert(operand);
                    else result = result && self(self, operand, depth + 1);
                }
                if (entering.size() == 1) {
                    result = result && self(self, *entering.begin(), depth + 1);
                } else if (std::ranges::any_of(entering, [&](std::uint32_t x) { return f.insts[x].op != Op::Const; })) {
                    // None of them has to be there on every way in.
                    rests_on.insert(v);
                }
            } else if (result) {
                for_each_operand(f, in, [&](std::uint32_t operand) { result = result && self(self, operand, depth + 1); });
            }
            return known[v] = result;
        };
        std::size_t count = 0;
        std::set<std::uint32_t> all;
        for (const auto b : loop.body) {
            for (const auto id : f.blocks[b].insts) {
                if (!overflows(id)) continue;
                rests_on.clear();
                known.clear();
                if (!bounded(bounded, id, 0)) continue;
                all.merge(rests_on);
                ++count;
                const auto& in = f.insts[id];
                if (in.lifted.op == lift::Opcode::Multiply && f.insts[in.operands[0]].op != Op::Const &&
                    f.insts[in.operands[1]].op != Op::Const) {
                    multiplies[i] = 1;
                }
            }
        }
        if (count >= least_checks && count > all.size()) inputs[i].assign(all.begin(), all.end());
    }

    // The limit leaves room for sums of a few terms, and where the loop
    // multiplies two of its values, for products of such sums.
    std::vector<Assumed> assumed;
    for (std::size_t i = 0; i < loops.size(); ++i) {
        if (inputs[i].empty() || inputs[i].size() > most_values) continue;
        Assumed facts;
        facts.loop = &loops[i];
        for (const auto v : inputs[i]) {
            const auto w = f.insts[v].type.width;
            const auto limit = (std::uint64_t{1} << (multiplies[i] != 0 ? w / 2 - 2 : w - 4)) - 1;
            facts.inputs.emplace_back(v, limit);
            if (!loops[i].in_body[places.block[v]]) {
                facts.at_most.emplace_back(v, limit);
                continue;
            }
            const auto& preds = f.blocks[loops[i].header].preds;
            for (std::uint32_t k = 0; k < preds.size(); ++k) {
                const auto operand = f.extras[f.insts[v].extra + k];
                if (!loops[i].in_body[preds[k]] && f.insts[operand].op != Op::Const) facts.at_most.emplace_back(operand, limit);
            }
        }
        assumed.push_back(std::move(facts));
    }
    if (assumed.empty()) return false;
    // Both analyses look at these loops alone, whose operations rest on the
    // compared values and nothing else outside.
    std::vector<std::uint8_t> only(f.blocks.size(), 0);
    for (const auto& facts : assumed) {
        for (const auto b : facts.loop->body) only[b] = 1;
    }
    std::vector<Assumed> chosen;
    {
        Analysis analysis(f, cfg, assumed);
        if (!analysis.run(only)) return false;
        for (const auto& facts : assumed) {
            std::size_t proven = 0;
            for (const auto b : facts.loop->body) {
                auto node = analysis.start_node(b);
                for (const auto id : f.blocks[b].insts) {
                    node = analysis.after(node, id);
                    if (!overflows(id)) continue;
                    const auto& in = f.insts[id];
                    proven += removable_kind(in.lifted, declared_width(f, in.operands[0]), declared_width(f, in.operands[1]), true,
                                             analysis.refined(in.operands[0], node), analysis.refined(in.operands[1], node)) != nullptr;
                }
            }
            if (proven >= least_checks && proven > facts.inputs.size()) chosen.push_back(facts);
        }
    }

    std::vector<std::pair<std::uint32_t, std::uint32_t>> guards;
    Made made;
    for (const auto& facts : chosen) {
        // The preheaders of other loops are new blocks.
        const auto current = find_loops(f, Cfg(f));
        const auto loop = std::ranges::find(current, facts.loop->header, &Loop::header);
        if (loop == current.end()) continue;
        const auto preheader = make_preheader(f, *loop);
        const auto state = preheader_state(f, *loop, preheader);
        f.states[state].loop_preflight = true;
        f.states[state].input_preflight = true;
        for (const auto& [input, limit] : facts.inputs) {
            const auto value = facts.loop->in_body[places.block[input]] ? entry_operand(f, *loop, input) : input;
            const auto width = f.insts[value].type.width;
            Inst most_word;
            most_word.op = Op::Const;
            most_word.type = {Type::Int, width};
            most_word.imm = limit;
            Inst compare;
            compare.op = Op::Lift;
            compare.type = {Type::Int, 1};
            compare.lifted.op = lift::Opcode::LessEqual;
            compare.lifted.width = width;
            compare.operands[0] = value;
            compare.operands[1] = add_inst(f, preheader, most_word);
            Inst guard;
            guard.op = Op::Guard;
            guard.operands[0] = add_inst(f, preheader, compare);
            guard.state = state;
            guard.flags = Checked;
            const auto id = add_inst(f, preheader, guard);
            guards.emplace_back(id, preheader);
            made.emplace_back(id, "guard.value_range");
            ++counts["guard.value_range"];
        }
    }
    if (made.empty()) return false;
    const Cfg with(f);
    Analysis analysis(f, with);
    // Without ranges the guards stay, which is sound.
    only.resize(f.blocks.size(), 0);
    if (!analysis.run(only)) return true;
    const auto round = eliminate(f, with, analysis, counts, guards, false, true);
    prune_guards(f, made, round, counts, only);
    return true;
}

// Whether a guard on a sum of `loop` has failed, which says nothing about its
// other preflights.
bool sums_backed_off(const Function& f, const Loop& loop, std::span<const LoopSite> checked_loops) {
    const auto& header = f.states[head_state(f, loop)];
    return std::ranges::find(checked_loops, LoopSite{header.function, header.block, false, false, true}) != checked_loops.end();
}

bool guard_heap_bounds(const nvr::Image& image, Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    if (std::none_of(f.insts.begin(), f.insts.end(), [](const Inst& in) { return in.op == Op::CheckIndex; })) return false;
    const Cfg cfg(f);
    auto loops = find_loops(f, cfg);
    std::erase_if(loops, [&](const Loop& loop) {
        return head_state(f, loop) == none || loop_preflight_disabled(f, loop, checked_loops) || !stable_length(f, loop);
    });
    if (loops.empty()) return false;
    // Prefer the furthest enclosing stable loop so the bounds need not be
    // checked again at every entry into a nested loop.
    std::reverse(loops.begin(), loops.end());
    Analysis analysis(f, cfg);
    if (!analysis.run()) return false;
    const Places places(f);
    const auto accesses = bounds_accesses(f);

    struct Plan {
        std::vector<std::uint32_t> checks;
        std::uint64_t factor_limit = 0;
    };
    std::map<std::uint32_t, std::map<HeapBound, Plan>> plans;
    std::map<std::uint32_t, std::map<LinearBound, LinearPlan>> linear_plans;
    for (const auto block : cfg.rpo) {
        auto node = analysis.start_node(block);
        for (const auto id : f.blocks[block].insts) {
            const auto& in = f.insts[id];
            node = analysis.after(node, id);
            if (in.op != Op::CheckIndex || in.guard != none) continue;
            const auto index = in.operands[0];
            const auto length = in.operands[1];
            if (f.insts[length].op != Op::LoadLength) continue;
            if (!covers_its_accesses(f, accesses, id)) continue;
            const auto bounds = analysis.upper_bounds(index, node);
            const auto affine = affine_bound(f, analysis, index, length, node);
            for (const auto& loop : loops) {
                if (!loop.in_body[block] || !available_at_header(f, cfg, places, loop, length)) continue;
                const auto direct = std::find_if(bounds.begin(), bounds.end(), [&](const UpperBound& upper) {
                    return available_at_header(f, cfg, places, loop, upper.value);
                });
                if (direct != bounds.end()) {
                    plans[loop.header][{direct->value, length, 0, direct->inclusive}].checks.push_back(id);
                    break;
                }
                if (affine && available_at_header(f, cfg, places, loop, affine->bound)) {
                    plans[loop.header][*affine].checks.push_back(id);
                    break;
                }
                if (sums_backed_off(f, loop, checked_loops)) continue;
                const auto linear = linear_bound(f, cfg, places, loop, index, block);
                if (!linear) continue;
                const auto& [bound, constant] = *linear;
                auto& plan = linear_plans[loop.header][bound];
                auto& list = plan.lists[length];
                plan.least = std::min(plan.least, constant);
                list.most = std::max(list.most, constant);
                list.checks.push_back(id);
                break;
            }
        }
    }

    for (auto& [header, group] : linear_plans) {
        const auto loop = std::ranges::find(loops, header, &Loop::header);
        std::erase_if(group, [&](const auto& plan) {
            return !can_hold(f, *loop, plan.first, plan.second.least, plan.second.most());
        });
    }
    // The guards cost about as much as the checks of two turns, and many
    // loops make only a few. A loop that writes no element keeps its checks
    // too: the emitter makes several turns of such a sum at once, by them.
    std::erase_if(linear_plans, [&](const auto& plan) {
        const auto loop = std::ranges::find(loops, plan.first, &Loop::header);
        std::size_t checks = 0, guards = 0;
        for (const auto& [bound, accesses] : plan.second) {
            guards += accesses.lists.size();
            for (const auto& [length, list] : accesses.lists) checks += list.checks.size();
        }
        const bool innermost = std::ranges::none_of(loops, [&](const Loop& other) {
            return other.header != loop->header && loop->in_body[other.header];
        });
        const bool writes = std::ranges::any_of(loop->body, [&](std::uint32_t b) {
            return std::ranges::any_of(f.blocks[b].insts, [&](std::uint32_t id) { return f.insts[id].op == Op::StoreElement; });
        });
        return !innermost || !writes || checks < 3 || checks <= guards;
    });
    if (plans.empty() && linear_plans.empty()) return false;
    // Try a single dynamic bound per loop before modifying its graph.
    for (const auto& loop : loops) {
        const auto found = plans.find(loop.header);
        if (found == plans.end()) continue;
        for (auto& [proof, plan] : found->second) {
            if (proof.square_limit || f.insts[proof.bound].op == Op::Const) continue;
            if (loop_preflight_disabled(f, loop, checked_loops, true)) continue;
            plan.factor_limit = factor_limit(f, analysis, loop, proof.bound);
            break;
        }
    }
    std::vector<std::uint32_t> guard_of(f.insts.size(), none);
    for (const auto& [header, group] : plans) {
        // Other preheaders can have inserted blocks inside this loop.
        const auto current = find_loops(f, Cfg(f));
        const auto loop = std::find_if(current.begin(), current.end(), [&](const Loop& item) { return item.header == header; });
        if (loop == current.end()) continue;
        const auto preheader = make_preheader(f, *loop);
        const auto state = preheader_state(f, *loop, preheader);
        f.states[state].loop_preflight = true;
        for (const auto& [proof, plan] : group) {
            // A product can lie behind a test that no turn passes, or behind
            // a way out, and then a limit above its range says nothing about
            // the run. The guard on it is backed off as one of the loop's
            // inputs, together with those of guard_value_ranges, and the
            // guards on lengths stay.
            auto limit_state = none;
            if (plan.factor_limit) {
                limit_state = preheader_state(f, *loop, preheader);
                f.states[limit_state].loop_preflight = true;
                f.states[limit_state].input_preflight = true;
            }
            const auto guard = insert_heap_bound(f, proof, preheader, state, plan.factor_limit, limit_state);
            if (plan.factor_limit) ++counts["guard.factor_limit"];
            ++counts[proof.square_limit == 0 ? "guard.heap_bounds" : "guard.heap_affine"];
            for (const auto check : plan.checks) {
                guard_of[check] = guard;
                ++counts["elim.bounds"];
            }
        }
    }
    // A sum's ends are worked out again by the verifier's own rule, in every
    // run: what it does not find proved goes back to the checks of the loop.
    struct Before {
        Function f;
        Counts counts;
        std::vector<std::uint32_t> guard_of;
    };
    std::optional<Before> before;
    if (!linear_plans.empty()) before.emplace(f, counts, guard_of);
    for (auto& [header, group] : linear_plans) {
        const auto current = find_loops(f, Cfg(f));
        const auto loop = std::ranges::find(current, header, &Loop::header);
        if (loop == current.end()) continue;
        const auto preheader = make_preheader(f, *loop);
        const auto state = preheader_state(f, *loop, preheader);
        // Like a limit on a product, a subscript's sum can lie behind a way
        // out: these guards are backed off without any of the others.
        f.states[state].loop_preflight = true;
        f.states[state].sum_preflight = true;
        for (auto& [bound, plan] : group) {
            insert_linear_bound(f, *loop, bound, plan, preheader, state);
            for (const auto& [length, list] : plan.lists) {
                ++counts["guard.heap_linear"];
                for (const auto check : list.checks) {
                    guard_of[check] = list.guard;
                    ++counts["elim.bounds"];
                    auto& index = f.insts[f.insts[check].operands[0]];
                    if (index.op != Op::Lift || index.lifted.op != lift::Opcode::Index || (index.flags & Checked) == 0 ||
                        places.block[f.insts[check].operands[0]] != places.block[check]) continue;
                    index.flags = static_cast<std::uint16_t>((index.flags & ~Checked) | SumBound);
                    index.lifted.reason = 0;
                    index.lifted.trap_exit = lift::no_exit;
                    index.state = none;
                    index.guard = list.guard;
                }
            }
        }
    }
    const auto remove_checks = [&] {
        // Value numbering can share the removed check with accesses in other blocks.
        for (auto& in : f.insts) {
            if (bounds_access(in) && in.guard < guard_of.size() &&
                guard_of[in.guard] != none) {
                in.guard = guard_of[in.guard];
            }
        }
        for (auto& block : f.blocks) {
            std::erase_if(block.insts, [&](std::uint32_t id) { return id < guard_of.size() && guard_of[id] != none; });
        }
    };
    remove_checks();
    if (before && !guards_hold(image, f)) {
        f = std::move(before->f);
        counts = std::move(before->counts);
        guard_of = std::move(before->guard_of);
        remove_checks();
        ++counts["guard.heap_refused"];
    }
    return true;
}

} // namespace neura::nvm::tier3::detail
