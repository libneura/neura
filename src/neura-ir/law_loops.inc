// A loop call stays opaque under ordinary normalization. Validation checks
// totality for *arbitrary* loop state, before any invariant is assumed.
// A loop_induct certificate then establishes a postcondition for one call
// using its actual arguments, initialization, transition and return value.
std::set<SymbolId> loop_functions;

struct LoopProof {
    const LawProof& proof;
    const Proposition& goal;
    const Scope& outer;
};

[[noreturn]] void invalid_loop(const Span& at, const std::string& message) const {
    throw Diagnostic(at, message).with_code("E1413");
}

// Do not mistake a transfer out of the body for a successful inductive
// step. In particular, neither a return nor a break runs the latch.
void loop_nodes(const std::vector<IrNode>& nodes, std::set<SymbolId>& assigned, bool expressions = false) {
    for (const auto& node : nodes) {
        Guard guard(*this, node.span);
        switch (node.op) {
        case IrOp::Store:
        case IrOp::Initialize:
            if (expressions)
                invalid_loop(node.span, "a loop expression cannot update the surrounding state");
            if (node.op == IrOp::Initialize) {
                assigned.insert(node.symbol);
            } else {
                if (node.operands.size() != 2 || node.operands.front().op != IrOp::Load)
                    invalid_loop(node.span, "loop induction requires local state");
                assigned.insert(node.operands.front().symbol);
            }
            break;
        case IrOp::Return:
        case IrOp::Loop:
        case IrOp::Break:
        case IrOp::Continue:
            invalid_loop(node.span, "loop induction requires a single loop without early exits");
        default:
            break;
        }
        loop_nodes(node.operands, assigned, true);
        const bool region = !expressions && (node.op == IrOp::Block || node.op == IrOp::Branch);
        loop_nodes(node.body, assigned, !region);
        loop_nodes(node.alternative, assigned, !region);
    }
}

Scope loop_scope(const LoopProof& certificate, const Execution& state) {
    const auto& proof = certificate.proof;
    auto scope = state.scope;
    scope.module = certificate.outer.module;
    scope.instance = certificate.outer.instance;
    for (std::size_t i = 0; i + 2 < proof.terms.size(); ++i) {
        const auto& variable = proof.terms[i];
        const auto found = state.locals.find(variable.symbol);
        if (variable.kind != Term::Variable || !variable.terms.empty() ||
            session.symbol(variable.symbol, variable.span).owner != proof.symbol ||
            found == state.locals.end() || found->second == no_value)
            ill_typed(variable.span, "a loop state binding must name an initialized local or parameter");
        expect(found->second, variable.type, variable.span);
        bind(scope, variable.index, found->second, variable.span);
    }
    return scope;
}

Value loop_transition(const IrNode& loop, const IrNode& result, Execution state,
                      Mode mode, const LoopProof* certificate, SymbolId cleared = no_symbol) {
    Guard guard(*this, loop.span);
    std::set<SymbolId> assigned;
    loop_nodes(loop.operands, assigned, true);
    loop_nodes(result.operands, assigned, true);
    loop_nodes(loop.body, assigned);
    loop_nodes(loop.alternative, assigned);
    // A post-test loop lowers to first || condition. Peel the unconditional
    // iteration and prove the flag is false at every subsequent loop head.
    const auto& test = loop.operands.front();
    if (cleared == no_symbol && test.op == IrOp::ShortCircuit && test.text == "||" &&
        test.operands.size() == 1 && test.operands.front().op == IrOp::Load) {
        const auto first = test.operands.front().symbol;
        const auto found = state.locals.find(first);
        if (assigned.contains(first) && found != state.locals.end() && found->second == boolean(true)) {
            const auto again = [&](Execution after) {
                if (after.locals.at(first) != boolean(false))
                    invalid_loop(loop.span, "a post-test loop must clear its first-iteration flag");
                std::erase_if(after.locals, [&](const auto& entry) { return !state.locals.contains(entry.first); });
                return loop_transition(loop, result, std::move(after), mode, certificate, first);
            };
            const auto latch = [&](Execution changed) {
                return statements(loop.alternative, 0, loop.alternative.size(), std::move(changed), mode, again);
            };
            return statements(loop.body, 0, loop.body.size(), state, mode, latch);
        }
    }
    assigned.erase(cleared);
    const LawTerm* invariant = nullptr;
    const LawTerm* variant = nullptr;
    if (certificate) {
        const auto& proof = certificate->proof;
        invariant = &proof.terms[proof.terms.size() - 2];
        variant = &proof.terms.back();
        const auto entry = loop_scope(*certificate, state);
        prove(proof.proofs[0], form(*invariant, entry), entry);
    }

    // Freshen every overwritten input, including parameters. State internal
    // to an iteration is initialized by its body and cannot be bound here.
    std::vector<SymbolId> variables;
    std::vector<Value> before;
    for (auto& [id, input] : state.locals) {
        if (!assigned.contains(id)) continue;
        if (input == no_value) invalid_loop(loop.span, "loop state must be initialized before the loop");
        const auto type = normal(input).type;
        require_type(type, loop.span);
        input = open(type);
        variables.push_back(id);
        before.push_back(input);
    }
    const auto condition = pure_value(loop.operands.front(), state, mode);
    expect(condition, bool_type, loop.span);
    if (certificate) {
        const auto arbitrary = loop_scope(*certificate, state);
        assume(state.scope, certificate->proof.index, form(*invariant, arbitrary), invariant->span);
    }
    auto entered = state;
    specialize_condition(entered.scope, condition, true);
    std::vector<Changes> paths;
    const auto step = [&](Execution after) {
        if (cleared != no_symbol && after.locals.at(cleared) != boolean(false))
            invalid_loop(loop.span, "a post-test loop must keep its first-iteration flag clear");
        std::vector<Value> next;
        for (std::size_t i = 0; i < variables.size(); ++i) {
            const auto value = after.locals.at(variables[i]);
            if (value == no_value) invalid_loop(loop.span, "a loop step leaves a local uninitialized");
            expect(value, normal(before[i]).type, loop.span);
            next.push_back(value);
        }
        if (certificate) {
            const auto pre = loop_scope(*certificate, Execution{after.scope, state.locals});
            const auto post = loop_scope(*certificate, after);
            const auto previous = whnf(value(*variant, pre), pre, variant->span);
            const auto current = whnf(value(*variant, post), post, variant->span);
            if (!integer_decreases(current, previous, post))
                invalid_loop(variant->span, "loop variant does not decrease to a non-negative integer on every step");
            prove(certificate->proof.proofs[1], form(*invariant, post), pre);
        } else {
            auto path = changes(next, before, after.scope, true);
            // A checked increment also decreases the distance from the
            // machine maximum. Keep this as a separate rank so one path
            // cannot count up and another down in the same coordinate.
            for (std::size_t i = 0; i < next.size(); ++i)
                path.push_back(path[i] == Change::Same ? Change::Same :
                    successor(next[i], before[i], after.scope) ? Change::Smaller : Change::Unknown);
            paths.push_back(std::move(path));
        }
        return boolean(true);
    };
    const auto latch = [&](Execution changed) {
        return statements(loop.alternative, 0, loop.alternative.size(), std::move(changed), mode, step);
    };
    statements(loop.body, 0, loop.body.size(), std::move(entered), mode, latch);
    if (!certificate) {
        std::vector<const Changes*> sites;
        for (const auto& path : paths) sites.push_back(&path);
        if (sites.empty() || !common_order(std::move(sites), loop.span))
            invalid_loop(loop.span, "loop state does not decrease on every path through the body and latch");
    }
    specialize_condition(state.scope, condition, false);
    const auto output = pure_value(result.operands.front(), state, mode);
    if (certificate) {
        expect(output, certificate->goal.type, result.span);
        const auto exit = loop_scope(*certificate, state);
        prove(certificate->proof.proofs[2], equality(output, certificate->goal.right), exit);
    }
    return output;
}

Value execute_loop(const std::vector<IrNode>& nodes, std::size_t index, Execution state,
                   Mode mode, const LoopProof* certificate) {
    const auto& wrapper = nodes[index];
    const bool scoped = wrapper.op == IrOp::Block;
    const auto& loop = scoped ? wrapper.body.back() : wrapper;
    if (loop.operands.size() != 1 || index + 2 != nodes.size() ||
        nodes.back().op != IrOp::Return || nodes.back().operands.size() != 1)
        invalid_loop(loop.span, "loop induction requires one top-level loop followed by a return expression");
    const auto initialization = [&](const IrNode& node) {
        if (node.op != IrOp::Initialize && node.op != IrOp::Store)
            invalid_loop(node.span, "loop induction requires a straight-line initialization");
        std::set<SymbolId> assigned;
        loop_nodes(node.operands, assigned, true);
    };
    for (std::size_t i = 0; i < index; ++i) initialization(nodes[i]);
    if (scoped)
        for (std::size_t i = 0; i + 1 < wrapper.body.size(); ++i) initialization(wrapper.body[i]);
    const auto start = [&](Execution initialized) {
        return loop_transition(loop, nodes.back(), std::move(initialized), mode, certificate);
    };
    const auto enter = [&](Execution outer) {
        if (!scoped) return start(std::move(outer));
        return statements(wrapper.body, 0, wrapper.body.size() - 1, std::move(outer), mode, start);
    };
    return statements(nodes, 0, index, std::move(state), mode, enter);
}

void proof_loop(const LawProof& proof, const Proposition& goal, const Scope& scope) {
    if (goal.kind != Term::Equal || proof.terms.size() < 2 || proof.proofs.size() != 3 ||
        normal(goal.left).head != Head::Call || proof.symbol != normal(goal.left).symbol ||
        !loop_functions.contains(proof.symbol))
        ill_typed(proof.span, "loop_induct requires a checked loop call with entry, step and exit proofs");
    const auto call = normal(goal.left);
    const auto target = function_key(call.symbol, call.receiver, call.parts, scope, call.index);
    const LoopProof certificate{proof, goal, scope};
    record_unfold(call.symbol);
    (void)execute(target, call.parts, scope, Mode::Unfold, proof.span, &certificate);
}
