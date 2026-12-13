// Independent symbolic induction for unsigned countdowns. A variable is a
// universally quantified value or arbitrary loop state. The only open
// arithmetic is its predecessor, and only in a branch where it is positive.
// No truth value, normalized term or termination result comes from law_core.
struct IndependentInduction {
    const IrProgram& program;
    const IrLawRecord& law;
    std::size_t fuel;

    using Term = LawTermKind;
    using Step = LawProofKind;

    struct Atom {
        enum Source { Literal, Argument, Local };
        IrType type;
        Source source;
        std::uint32_t index;
        bool negated = false;
        bool predecessor = false;
        bool operator==(const Atom&) const = default;
    };
    using Environment = std::map<std::uint32_t, Atom>;
    using Equation = std::pair<Atom, Atom>;

    void tick(unsigned depth = 0) {
        require(fuel && depth < 80, "independent induction limit exceeded");
        --fuel;
    }

    static bool natural(const IrType& type) {
        return type.kind == TypeKind::Integer && type.symbol == no_symbol && type.arguments.empty() &&
               (type.name == "uint8" || type.name == "uint16" || type.name == "uint32" || type.name == "uint64");
    }

    static bool boolean(const IrType& type) {
        return type == IrType{TypeKind::Bool, "bool", no_symbol, {}};
    }

    static Atom countdown_literal(const IrType& type, std::string_view spelling) {
        const auto value = proof::number(spelling);
        require(value == 0 || value == 1, "expected zero or one in a countdown proof");
        return {type, Atom::Literal, value == 1};
    }

    static Atom negate(Atom input) {
        require(boolean(input.type), "expected a Boolean operand");
        if (input.source == Atom::Literal) input.index ^= 1;
        else input.negated = !input.negated;
        return input;
    }

    static Atom decrement(Atom input, Atom amount, const Atom* positive) {
        require(positive && input == *positive && natural(input.type) && !input.predecessor &&
                amount == Atom{input.type, Atom::Literal, 1}, "expected a guarded unit decrement");
        input.predecessor = true;
        return input;
    }

    // The statement and the body use distinct binding spaces. Translate
    // each side separately and compare typed atoms at the proof boundaries.
    Atom term(const LawTerm& t, const Environment& names, const Atom* positive = nullptr, unsigned depth = 0) {
        tick(depth);
        const auto child = [&](std::size_t i) { return term(t.terms.at(i), names, positive, depth + 1); };
        if (t.kind == Term::Variable && t.terms.empty() && names.at(t.index).type == t.type)
            return names.at(t.index);
        if (t.kind == Term::Boolean && boolean(t.type) && t.terms.empty() && t.index <= 1)
            return {t.type, Atom::Literal, t.index};
        if (t.kind == Term::Integer && natural(t.type) && t.terms.empty())
            return countdown_literal(t.type, t.text);
        if (t.kind == Term::Not && boolean(t.type) && t.terms.size() == 1) return negate(child(0));
        if (t.kind == Term::IntegerOp && t.text == "-" && t.terms.size() == 2 && t.terms[0].type == t.type)
            return decrement(child(0), child(1), positive);
        throw std::runtime_error("unsupported independent induction term");
    }

    Atom ir(const IrNode& node, const Environment& state, const Atom* positive = nullptr, unsigned depth = 0) {
        tick(depth);
        const auto child = [&](std::size_t i) { return ir(node.operands.at(i), state, positive, depth + 1); };
        require(node.body.empty() && node.alternative.empty(), "unexpected region in induction expression");
        if (node.op == IrOp::Load && node.operands.empty() && state.at(node.symbol).type == node.type)
            return state.at(node.symbol);
        if (node.op == IrOp::Boolean && boolean(node.type) && node.operands.empty() &&
            (node.text == "true" || node.text == "false"))
            return {node.type, Atom::Literal, node.text == "true"};
        if (node.op == IrOp::Integer && natural(node.type) && node.operands.empty())
            return countdown_literal(node.type, node.text);
        if (node.op == IrOp::Unary && boolean(node.type) && node.text == "!" && node.operands.size() == 1)
            return negate(child(0));
        if (node.op == IrOp::Binary && node.text == "-" && node.operands.size() == 2 &&
            node.operands[0].type == node.type)
            return decrement(child(0), child(1), positive);
        throw std::runtime_error("unsupported independent induction expression");
    }

    const LawProof& single(const LawProof& proof) {
        const auto* current = &proof;
        while (current->kind == Step::Block) {
            tick();
            require(current->proofs.size() == 1 && current->terms.empty(), "expected a single induction step");
            current = &current->proofs.front();
        }
        return *current;
    }

    void justify(const LawProof& proof, const Equation& goal, const Equation* hypothesis = nullptr,
                 std::uint32_t binder = law_no_binding) {
        const auto& step = single(proof);
        require(step.proofs.empty() && step.terms.empty() &&
                ((step.kind == Step::Refl && goal.first == goal.second) ||
                 (step.kind == Step::Assumption && hypothesis && step.index == binder && *hypothesis == goal)),
                "independent induction equation failed");
    }

    bool positive_test(const IrNode& condition, const Environment& state, const Atom& rank) {
        require(natural(rank.type) && boolean(condition.type) && condition.op == IrOp::Binary &&
                condition.body.empty() && condition.alternative.empty() &&
                condition.operands.size() == 2 && ir(condition.operands[0], state) == rank &&
                ir(condition.operands[1], state) == Atom{rank.type, Atom::Literal, 0} &&
                (condition.text == "==" || condition.text == "!=" || condition.text == ">"),
                "expected a zero test of the induction variable");
        return condition.text != "==";
    }

    // Check the two branches on zero and arbitrary positive n. The
    // induction hypothesis may be used only on the actual recursive
    // arguments from the function, with n replaced by n - 1.
    void recursion(const LawProof& measure, const LawTerm& call, const LawTerm& result,
                   const std::vector<IrNode>& body, const Environment& names, const Environment& state) {
        require(measure.terms.size() == 1 && measure.proofs.size() == 1 && body.size() == 1 &&
                body[0].op == IrOp::Return && body[0].operands.size() == 1 &&
                body[0].body.empty() && body[0].alternative.empty(),
                "expected one countdown measure and a conditional return");
        const auto rank = term(measure.terms[0], names);
        const auto& choice = body[0].operands[0];
        require(rank.source == Atom::Argument && choice.op == IrOp::SelectValue && choice.type == call.type &&
                choice.operands.size() == 1 && choice.body.size() == 1 && choice.alternative.size() == 1,
                "expected a conditional countdown");
        const bool first_positive = positive_test(choice.operands.front(), state, rank);
        const auto& base = first_positive ? choice.alternative[0] : choice.body[0];
        const auto& next = first_positive ? choice.body[0] : choice.alternative[0];
        const auto& split = single(measure.proofs[0]);
        require(split.kind == Step::If && split.terms.size() == 1 && split.proofs.size() == 2,
                "expected a proof by cases on zero");
        const auto& test = split.terms[0];
        const bool inverted = test.kind == Term::Not;
        const auto& comparison = inverted ? test.terms.at(0) : test;
        require(boolean(test.type) && boolean(comparison.type) &&
                (!inverted || test.terms.size() == 1) && comparison.terms.size() == 2 &&
                (comparison.kind == Term::BooleanEqual ||
                 (comparison.kind == Term::IntegerOp && comparison.text == ">")) &&
                term(comparison.terms[0], names) == rank &&
                term(comparison.terms[1], names) == Atom{rank.type, Atom::Literal, 0},
                "proof split must test the measured argument against zero");
        const bool positive = inverted != (comparison.kind == Term::IntegerOp);
        auto zeros = names;
        zeros.at(rank.index) = {rank.type, Atom::Literal, 0};
        auto zero_state = state;
        for (auto& [id, input] : zero_state)
            if (input == rank) input = zeros.at(rank.index);
        justify(split.proofs[positive ? 1 : 0], {ir(base, zero_state), term(result, zeros)});

        const auto& hypothesis = single(split.proofs[positive ? 0 : 1]);
        const auto& params = program.symbols.at(call.symbol).parameters;
        require(next.op == IrOp::VirtualCall && next.symbol == call.symbol && next.operands.size() == params.size() + 1 &&
                next.type == call.type && next.body.empty() && next.alternative.empty() &&
                next.operands[0].op == IrOp::Receiver && next.operands[0].symbol == law.owner &&
                next.operands[0].type.kind == TypeKind::Module && next.operands[0].operands.empty() &&
                next.type_arguments.empty() && hypothesis.kind == Step::Apply && hypothesis.symbol == law.law_symbol &&
                (hypothesis.receiver == no_symbol || hypothesis.receiver == law.owner) &&
                hypothesis.proofs.empty() && hypothesis.terms.size() == params.size(),
                "expected a recursive call and its induction hypothesis");
        auto smaller = names;
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto input = ir(next.operands[i + 1], state, &rank);
            require(input.type == program.symbols.at(params[i]).type &&
                    input == term(hypothesis.terms[i], names, &rank), "recursive arguments disagree");
            smaller.at(call.terms[i].index) = input;
        }
        require(smaller.at(rank.index) == decrement(rank, {rank.type, Atom::Literal, 1}, &rank) &&
                term(result, smaller) == term(result, names),
                "recursive argument must decrease and preserve the claim");
    }

    void stores(const std::vector<IrNode>& region, Environment& state, const Atom& rank, unsigned depth = 0) {
        for (const auto& node : region) {
            tick(depth);
            if (node.op == IrOp::Block) {
                require(node.operands.empty() && node.alternative.empty(), "invalid assignment block");
                stores(node.body, state, rank, depth + 1);
                continue;
            }
            require(node.op == IrOp::Store && node.operands.size() == 2 && node.operands[0].op == IrOp::Load &&
                    node.body.empty() && node.alternative.empty() && node.operands[0].operands.empty(),
                    "independent loop induction requires local assignments");
            const auto id = node.operands[0].symbol;
            auto& place = state.at(id);
            const auto input = ir(node.operands[1], state, &rank);
            require(program.symbols.at(id).kind == SymbolKind::Local && !program.symbols.at(id).constant &&
                    node.operands[0].type == place.type && place.type == input.type,
                    "invalid loop assignment");
            place = input;
        }
    }

    void loop(const LawProof& proof, const LawTerm& call, const LawTerm& result,
              const std::vector<IrNode>& body, const Environment& names, Environment state) {
        require(proof.kind == Step::LoopInduct && proof.symbol == call.symbol &&
                proof.terms.size() >= 2 && proof.proofs.size() == 3 && body.size() >= 2 &&
                proof.index < law_wildcard_arm && !names.contains(proof.index) &&
                body.back().body.empty() && body.back().alternative.empty() &&
                body.back().op == IrOp::Return && body.back().operands.size() == 1,
                "expected a loop induction and final return");
        const auto& loop = body[body.size() - 2];
        require(loop.op == IrOp::Loop && loop.operands.size() == 1, "expected one top-level while loop");
        for (std::size_t i = 0; i + 2 < body.size(); ++i) {
            tick();
            const auto& init = body[i];
            require(init.op == IrOp::Initialize && init.operands.size() == 1 &&
                    init.body.empty() && init.alternative.empty(), "expected local initialization");
            const auto& local = program.symbols.at(init.symbol);
            const auto input = ir(init.operands.front(), state);
            require(local.owner == call.symbol && local.kind == SymbolKind::Local && input.type == local.type &&
                    state.emplace(init.symbol, input).second, "invalid loop initialization");
        }
        const auto locals = [&](const Environment& frame) {
            Environment bindings = names;
            for (std::size_t i = 0; i + 2 < proof.terms.size(); ++i) {
                tick();
                const auto& t = proof.terms[i];
                const auto& input = frame.at(t.symbol);
                require(t.kind == Term::Variable && t.terms.empty() && t.type == input.type &&
                        t.index != proof.index && t.index < law_wildcard_arm &&
                        bindings.emplace(t.index, input).second, "invalid loop binding");
            }
            return bindings;
        };
        const auto& invariant = proof.terms[proof.terms.size() - 2];
        const auto& variant = proof.terms.back();
        const auto claim = [&](const Environment& frame) -> Equation {
            const auto bindings = locals(frame);
            require(invariant.kind == Term::Equal && invariant.terms.size() == 2 &&
                    invariant.terms[0].type == invariant.type && invariant.terms[1].type == invariant.type,
                    "expected an equality invariant");
            return {term(invariant.terms[0], bindings), term(invariant.terms[1], bindings)};
        };
        justify(proof.proofs[0], claim(state));

        // Replace the initialized values with independent variables. The
        // loop head can be any such state satisfying the invariant.
        for (auto& [id, input] : state)
            if (program.symbols.at(id).kind == SymbolKind::Local) input = {input.type, Atom::Local, id};
        const auto rank = term(variant, locals(state));
        require(rank.source == Atom::Local && positive_test(loop.operands.front(), state, rank),
                "expected an unsigned countdown loop");
        const auto head = claim(state);
        auto after = state;
        stores(loop.body, after, rank);
        stores(loop.alternative, after, rank);
        require(term(variant, locals(after)) == decrement(rank, {rank.type, Atom::Literal, 1}, &rank),
                "loop must decrease its variant by one");
        justify(proof.proofs[1], claim(after), &head, proof.index);

        state.at(rank.index) = {rank.type, Atom::Literal, 0};
        const auto exit = claim(state);
        justify(proof.proofs[2], {ir(body.back().operands[0], state), term(result, names)}, &exit, proof.index);
    }

    void check() {
        const auto& declaration = program.symbols.at(law.law_symbol);
        require(law.status == LawStatus::Proven && declaration.kind == SymbolKind::Law &&
                declaration.owner == law.owner && declaration.generics.empty() && law.certificate &&
                program.symbols.at(law.owner).kind == SymbolKind::Module, "expected a local induction proof");
        Environment names, state;
        const auto* goal = &law.statement;
        for (std::uint32_t i = 0; i < law.introductions; ++i) {
            tick();
            require(goal->kind == Term::Forall && goal->terms.size() == 1 && goal->index < law_wildcard_arm &&
                    (boolean(goal->type) || natural(goal->type)) &&
                    names.emplace(goal->index, Atom{goal->type, Atom::Argument, goal->index}).second,
                    "expected universally quantified Boolean or unsigned arguments");
            goal = &goal->terms[0];
        }
        require(goal->kind == Term::Equal && goal->terms.size() == 2 && goal->terms[0].kind == Term::Call,
                "expected an equality with a call on the left");
        const auto& call = goal->terms[0];
        const auto& result = goal->terms[1];
        const auto& function = program.symbols.at(call.symbol);
        require(function.owner == law.owner && (call.receiver == no_symbol || call.receiver == law.owner) &&
                function.variadic == VariadicKind::None &&
                function.kind == SymbolKind::Function && function.generics.empty() && function.has_body &&
                !function.external && !function.host_binding && function.type == goal->type && result.type == goal->type &&
                call.type == goal->type && function.parameters.size() == names.size() && call.terms.size() == names.size(),
                "expected a local function over all the law arguments");
        const auto* binder = &law.statement;
        for (std::size_t i = 0; i < call.terms.size(); ++i) {
            const auto& param = program.symbols.at(function.parameters[i]);
            const auto input = term(call.terms[i], names);
            require(call.terms[i].kind == Term::Variable && param.kind == SymbolKind::Parameter &&
                    param.owner == call.symbol && param.type == input.type &&
                    input == names.at(binder->index) && state.emplace(function.parameters[i], input).second,
                    "call arguments must follow the quantified parameters");
            binder = &binder->terms[0];
        }
        const IrBody* body = nullptr;
        for (const auto& candidate : program.bodies)
            if (candidate.owner == call.symbol) {
                require(!body, "ambiguous induction body");
                body = &candidate;
            }
        require(body, "missing induction body");
        const auto& proof = single(*law.certificate);
        if (proof.kind == Step::Measure) recursion(proof, call, result, body->instructions, names, state);
        else loop(proof, call, result, body->instructions, names, state);
    }
};

void independent_induction(const IrProgram& program, const IrLawRecord& law, std::size_t fuel) {
    try {
        IndependentInduction{program, law, fuel}.check();
    } catch (const std::out_of_range&) {
        throw std::runtime_error("invalid reference in independent induction proof");
    }
}
