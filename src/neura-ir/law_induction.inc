// Every bound is a fact about the current path. In particular, declaring a
// measure never authorizes arithmetic on the base case of a recursion.
bool natural_literal(Value input) const {
    const auto& node = normal(input);
    const auto format = specified_integer_format(node.type);
    return node.head == Head::Index && format &&
           (!format->is_signed || node.index <= std::uint64_t{INT64_MAX});
}

std::optional<std::uint64_t> lower_bound(Value input, const Scope& scope) const {
    input = known(input, scope);
    if (natural_literal(input)) return normal(input).index;
    const auto found = scope.minimum.find(input);
    if (found != scope.minimum.end()) return found->second;
    const auto format = specified_integer_format(normal(input).type);
    if (format && !format->is_signed) return 0;
    return std::nullopt;
}

void refine_integer(Scope& scope, const Normal& test, bool result) {
    if (test.parts.size() != 2) return;
    auto left = known(test.parts[0], scope);
    auto right = known(test.parts[1], scope);
    if (normal(left).type != normal(right).type) return;
    if (test.head == Head::Arithmetic) {
        const auto op = integer_operators[test.index];
        if (result ? op == "<" : op == ">=") scope.below.emplace(left, right);
        if (result ? op == ">" : op == "<=") scope.below.emplace(right, left);
    }
    const bool reversed = natural_literal(left);
    if (reversed) std::swap(left, right);
    if (!natural_literal(right) || normal(left).head == Head::Index || normal(left).head == Head::EnumTag)
        return;
    const auto n = normal(right).index;
    const bool natural = lower_bound(left, scope).has_value();
    const auto tighten = [&](std::uint64_t bound) {
        auto& minimum = scope.minimum[left];
        minimum = std::max(minimum, bound);
    };
    if (test.head == Head::Equal) {
        if (result) refine(scope, left, right);
        else if (natural && n == 0) tighten(1);
        return;
    }
    const auto op = integer_operators[test.index];
    // Normalize to an upper or lower bound on the non-literal operand.
    const bool lower = ((op == ">" || op == ">=") != reversed) == result;
    const bool strict = (op == ">" || op == "<") == result;
    if (lower) {
        if (!strict || n < UINT64_MAX) tighten(n + strict);
    } else if (natural && n == static_cast<std::uint64_t>(strict)) {
        const auto zero = make({Head::Index, normal(left).type});
        refine(scope, left, zero);
    }
}

bool successor(Value next, Value previous, const Scope& scope) const {
    const auto& node = normal(known(next, scope));
    if (node.head != Head::Arithmetic || integer_operators[node.index] != "+" ||
        node.parts.size() != 2 || known(node.parts[0], scope) != known(previous, scope)) return false;
    const auto one = known(node.parts[1], scope);
    return natural_literal(one) && normal(one).index == 1;
}

bool safe_distance(Value upper, Value lower, const Scope& scope) const {
    // The distance upper - lower fits the machine width if both values are
    // non-negative and lower <= upper. A unit increment may reach equality.
    if (scope.below.contains({lower, upper}) && lower_bound(lower, scope)) return true;
    const auto& node = normal(lower);
    if (node.head != Head::Arithmetic || node.parts.empty()) return false;
    const auto start = known(node.parts[0], scope);
    return successor(lower, start, scope) && scope.below.contains({start, upper}) && lower_bound(start, scope);
}

// Establish 0 <= next < previous by exact matching of safe operations.
// A positive divisor greater than one and a right shift both shrink a
// positive integer. An unguarded subtraction has already failed totality.
bool integer_decreases(Value next, Value previous, const Scope& scope) const {
    next = known(next, scope);
    previous = known(previous, scope);
    const auto& node = normal(next);
    if (normal(previous).type != node.type || node.type.kind != TypeKind::Integer) return false;
    const auto& prior = normal(previous);
    if (node.head == Head::Arithmetic && prior.head == Head::Arithmetic &&
        node.parts.size() == 2 && prior.parts.size() == 2 &&
        integer_operators[node.index] == "-" && integer_operators[prior.index] == "-" &&
        node.parts[0] == prior.parts[0] && successor(node.parts[1], prior.parts[1], scope) &&
        safe_distance(node.parts[0], node.parts[1], scope)) return true;
    const auto minimum = lower_bound(previous, scope).value_or(0);
    if (!minimum) return false;
    if (natural_literal(next)) return node.index < minimum;
    if (node.head != Head::Arithmetic || node.parts.size() != 2 ||
        known(node.parts[0], scope) != previous) return false;
    const auto amount = known(node.parts[1], scope);
    if (!natural_literal(amount)) return false;
    const auto n = normal(amount).index;
    const auto op = integer_operators[node.index];
    return (op == "-" && n && n <= minimum) || (op == "/" && n > 1) || (op == ">>" && n);
}

enum class Change { Unknown, Same, Smaller };
using Changes = std::vector<Change>;

Changes changes(const std::vector<Value>& arguments, const std::vector<Value>& roots,
                const Scope& scope, bool integers) const {
    if (arguments.size() != roots.size()) return {};
    Changes result;
    for (std::size_t i = 0; i < roots.size(); ++i) {
        if (known(arguments[i], scope) == known(roots[i], scope))
            result.push_back(Change::Same);
        else if (smaller(arguments[i], roots[i], scope) ||
                 (integers && integer_decreases(arguments[i], roots[i], scope)))
            result.push_back(Change::Smaller);
        else
            result.push_back(Change::Unknown);
    }
    return result;
}

// Find ONE lexicographic order for every recursive site. A usable first
// coordinate shrinks on some edges and is unchanged on all others. Remove
// those shrinking edges and repeat. Selecting any such coordinate is safe
// because it never grows, so there is no factorial permutation search.
bool common_order(std::vector<const Changes*> edges, const Span& at) {
    while (!edges.empty()) {
        const auto width = edges.front()->size();
        bool progress = false;
        for (std::size_t i = 0; i < width; ++i) {
            bool usable = true;
            for (const auto* edge : edges) {
                tick(at);
                if (edge->size() != width || (*edge)[i] == Change::Unknown) {
                    usable = false;
                    break;
                }
            }
            if (usable && std::erase_if(edges, [&](const auto* edge) { return (*edge)[i] == Change::Smaller; })) {
                progress = true;
                break;
            }
        }
        if (!progress) return false;
    }
    return true;
}

std::vector<Changes> structural_calls;
std::vector<Value> current_measure;

void prepare_measure(const LawProof& proof, const Scope& scope) {
    if (proof.terms.empty() || proof.proofs.size() != 1)
        ill_typed(proof.span, "a measure requires at least one rank and exactly one proof");
    for (const auto& term : proof.terms) {
        const auto rank = value(term, scope);
        if (normal(rank).type.kind != TypeKind::Integer)
            ill_typed(term.span, "each component of a measure must be an integer");
        current_measure.push_back(rank);
    }
}

bool measure_falls(const LawProof& certificate, const Scope& recursive, const Scope& scope, const Span& at) {
    if (certificate.kind != Step::Measure || certificate.terms.size() != current_measure.size()) return false;
    for (std::size_t i = 0; i < current_measure.size(); ++i) {
        const auto previous = whnf(current_measure[i], scope, at);
        const auto next = whnf(value(certificate.terms[i], recursive), scope, at);
        if (next != previous) return integer_decreases(next, previous, scope);
    }
    return false;
}

void check_induction(const LawProof& certificate, const std::vector<Value>& arguments,
                     const Scope& recursive, const Scope& scope, const Span& at) {
    if (certificate.kind != Step::Measure) {
        structural_calls.push_back(changes(arguments, frame.arguments, scope, false));
        std::vector<const Changes*> sites;
        for (const auto& call : structural_calls) sites.push_back(&call);
        if (!common_order(std::move(sites), at))
            throw Diagnostic(at, "recursive law application does not decrease to a structural subterm")
                .with_code("E1413").label("a quantified enum argument must be a matched payload subterm");
        return;
    }
    if (measure_falls(certificate, recursive, scope, at)) return;
    throw Diagnostic(at, "recursive law application does not decrease its measure")
        .with_code("E1413").label("prove a non-negative, strictly smaller rank on this path")
        .label(certificate.span, "measure declared here");
}

// All edges of a mutual cycle must decrease the shared lexicographic
// measure. Record even cached calls: a later site can invalidate a cycle
// previously reached only through decreasing edges.
bool inductive_edge(Instance target, bool strict, const Span& at) {
    const auto source = Instance{frame.law, frame.module};
    auto& outgoing = session.law_edges[source];
    auto [edge, inserted] = outgoing.emplace(target, strict);
    if (!inserted) edge->second &= strict;
    const bool active = std::ranges::find(session.active, target) != session.active.end();
    if (!active && !session.results.contains(target)) return false;
    std::vector<std::pair<Instance, bool>> pending{{target, edge->second}};
    std::set<std::pair<Instance, bool>> seen;
    bool closes = false;
    while (!pending.empty()) {
        tick(at);
        const auto [current, decreasing] = pending.back();
        pending.pop_back();
        if (current == source) {
            if (!decreasing) {
                if (active) return false; // The ordinary cycle diagnostic shows the full call chain.
                throw Diagnostic(at, "cyclic law dependency through '" + session.name(target.first) +
                                     "' does not decrease a shared measure").with_code("E1414");
            }
            closes = true;
            continue;
        }
        if (!seen.emplace(current, decreasing).second) continue;
        for (const auto& [next, smaller] : session.law_edges[current])
            pending.emplace_back(next, decreasing && smaller);
    }
    if (closes) session.mutual = true;
    return closes && active;
}
