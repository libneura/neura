// Independent invariant replay. Keep symbolic affine expressions in terms
// of entry values along each control-flow path. To prove a postcondition,
// add its negation to the path and eliminate variables by Fourier–Motzkin.
// A contradiction even over the rationals suffices for integer safety.
// Checked +/- agree with mathematical +/- on every normal return. Keeping
// overflow paths can only make the proof harder.
class InvariantReplay {
    using Row = std::map<SymbolId, std::int64_t>; // sum >= 0, no_symbol is the constant
    using System = std::vector<Row>;
    using K = LawTermKind;
    struct Path {
        std::map<SymbolId, Row> values{};
        std::set<SymbolId> receivers{};
        System facts{};
    };

    const IrProgram& p;
    const IrLawRecord& law;
    std::size_t fuel;
    std::set<SymbolId> guarded;
    System goals;

    void spend(unsigned depth = 0) {
        require(fuel && depth < 96, "independent invariant verification limit exceeded");
        --fuel;
    }

    // Keeping *coefficients* in this range lets us combine rows in int64
    // without signed overflow. There is no bound on the variables' values.
    static std::int64_t small(std::int64_t x) {
        require(x >= -INT32_MAX && x <= INT32_MAX, "independent invariant coefficient limit exceeded");
        return x;
    }
    static Row constant(std::int64_t n) { return {{no_symbol, small(n)}}; }
    static Row variable(SymbolId id) { return {{id, 1}}; }
    static Row plus(Row a, const Row& b, std::int64_t scale = 1) {
        for (const auto& [i, n] : b) {
            auto& x = a[i];
            x = small(x + n * scale);
            if (!x) a.erase(i);
        }
        require(a.size() <= 64, "independent invariant expression too large");
        return a;
    }

    void exclude(System rows) {
        for (;;) {
            SymbolId id = no_symbol;
            for (const auto& row : rows) {
                spend();
                if (row.empty()) continue;
                const auto [first, n] = *row.begin();
                if (first == no_symbol && n < 0) return;
                if (first < id) id = first;
            }
            require(id != no_symbol, "independent verifier cannot establish invariant on this path");
            // Preserve the rows that omit id, and pair every lower bound
            // with every upper bound. All multipliers are positive.
            System next;
            for (const auto& a : rows) {
                if (!a.contains(id)) {
                    next.push_back(a);
                    continue;
                }
                if (a.at(id) < 0) continue;
                for (const auto& b : rows) {
                    spend();
                    if (!b.contains(id) || b.at(id) >= 0) continue;
                    require(next.size() < 512, "independent invariant elimination limit exceeded");
                    next.push_back(plus(plus({}, a, -b.at(id)), b, a.at(id)));
                }
            }
            rows = std::move(next);
        }
    }

    void finish(const Path& path) {
        for (const auto& goal : goals) {
            auto denied = constant(-1);
            for (const auto& [id, n] : goal) {
                if (id == no_symbol) denied = plus(std::move(denied), constant(-n));
                else {
                    require(path.values.contains(id), "uninitialized invariant field");
                    denied = plus(std::move(denied), path.values.at(id), -n);
                }
            }
            auto rows = path.facts;
            rows.push_back(std::move(denied));
            exclude(std::move(rows));
        }
    }

    static void constrain(System& facts, std::string_view op, Row a, const Row& b, bool yes) {
        auto delta = plus(std::move(a), b, -1);
        if (op == "==" || op == "!=") {
            // Ignoring a disequality over-approximates this path.
            if ((op == "==") == yes) {
                facts.push_back(plus({}, delta, -1));
                facts.push_back(std::move(delta));
            }
            return;
        }
        require(op == "<" || op == "<=" || op == ">" || op == ">=", "unsupported invariant comparison");
        if ((op == "<" || op == "<=") == yes) delta = plus({}, delta, -1);
        if ((op == "<" || op == ">") == yes) delta = plus(std::move(delta), constant(-1));
        facts.push_back(std::move(delta));
    }

    Row atom(const LawTerm& term) {
        require(term.terms.empty());
        if (term.kind == K::Boolean && term.index <= 1) return constant(term.index);
        if (term.kind == K::Integer) return constant(proof::number(term.text));
        require(term.kind == K::Project, "expected an invariant field or literal");
        const auto& field = p.symbols.at(term.symbol);
        require(field.kind == SymbolKind::Field && field.owner == law.owner && term.type == field.type &&
                (field.type.kind == TypeKind::Bool || field.type.kind == TypeKind::Integer));
        require(!field.exported || field.constant || has_attribute(field, AttributeId::AccessorGet) ||
                has_attribute(field, AttributeId::AccessorSet), "unprotected invariant storage");
        guarded.insert(term.symbol);
        return variable(term.symbol);
    }
    void predicate(const LawTerm& term, bool truth = true, unsigned depth = 0) {
        spend(depth);
        const auto& parts = term.terms;
        if ((term.kind == K::All || term.kind == K::And) && truth && !parts.empty()) {
            for (const auto& part : parts) predicate(part, true, depth + 1);
        } else if (term.kind == K::Not && parts.size() == 1) {
            predicate(parts.front(), !truth, depth + 1);
        } else if (term.kind == K::Boolean || term.kind == K::Project) {
            require(term.type.kind == TypeKind::Bool);
            constrain(goals, "==", atom(term), constant(truth), true);
        } else {
            require(parts.size() == 2 && parts[0].type == parts[1].type, "unsupported invariant expression");
            if (term.kind == K::Equal || term.kind == K::BooleanEqual) {
                if (parts[1].kind == K::Boolean && parts[1].index <= 1 && parts[1].terms.empty())
                    return predicate(parts[0], truth == parts[1].index, depth + 1);
                require(truth, "independent invariants require a conjunction of equalities and bounds");
                constrain(goals, "==", atom(parts[0]), atom(parts[1]), true);
            } else {
                require(term.kind == K::IntegerOp && parts[0].type.kind == TypeKind::Integer &&
                        (term.text == "<" || term.text == "<=" || term.text == ">" || term.text == ">="));
                constrain(goals, term.text, atom(parts[0]), atom(parts[1]), truth);
            }
        }
    }

    bool receiver(const Path& path, const IrNode& n) const {
        return (n.op == IrOp::Receiver && n.symbol == law.owner) ||
               (n.op == IrOp::Load && path.receivers.contains(n.symbol));
    }
    Row value(const Path& path, const IrNode& n, unsigned depth = 0) {
        spend(depth);
        const auto part = [&](std::size_t i) { return value(path, n.operands.at(i), depth + 1); };
        switch (n.op) {
        case IrOp::Boolean: return constant(n.text == "true");
        case IrOp::Integer: return constant(proof::number(n.text));
        case IrOp::Field:
            require(receiver(path, n.operands.at(0)) && guarded.contains(n.symbol));
            return path.values.at(n.symbol);
        case IrOp::Load:
            if (path.values.contains(n.symbol)) return path.values.at(n.symbol);
            require(p.symbols.at(n.symbol).kind == SymbolKind::Parameter);
            return variable(n.symbol);
        case IrOp::Unary:
            require(n.text == "-" || n.text == "!");
            return plus(constant(n.text == "!"), part(0), -1);
        case IrOp::Binary:
            require(n.type.kind == TypeKind::Integer && (n.text == "+" || n.text == "-"));
            return plus(part(0), part(1), n.text == "+" ? 1 : -1);
        default: throw std::runtime_error("non-affine invariant transition");
        }
    }
    void assume(Path& path, const IrNode& n, bool yes, unsigned depth = 0) {
        spend(depth);
        if (n.op == IrOp::ShortCircuit) {
            require(n.operands.size() == 1 && n.body.size() == 1 && (n.text == "&&" || n.text == "||"));
            // Validate both sides even when no single conjunct is known.
            const auto before = path.facts.size();
            assume(path, n.operands.front(), yes, depth + 1);
            assume(path, n.body.front(), yes, depth + 1);
            if ((n.text == "&&") != yes) path.facts.resize(before);
        } else if (n.op == IrOp::Unary && n.text == "!") {
            assume(path, n.operands.at(0), !yes, depth + 1);
        } else if (n.op == IrOp::Binary) {
            constrain(path.facts, n.text, value(path, n.operands.at(0)), value(path, n.operands.at(1)), yes);
        } else {
            constrain(path.facts, "==", value(path, n), constant(yes), true);
        }
    }

    using Paths = std::vector<Path>;
    Paths run(const std::vector<IrNode>& body, Paths paths, unsigned depth = 0) {
        for (const auto& n : body) {
            Paths next;
            const auto append = [&](Paths group) {
                require(next.size() + group.size() <= 128, "too many independent invariant paths");
                for (auto& path : group) next.push_back(std::move(path));
            };
            for (auto& path : paths) {
                spend(depth);
                switch (n.op) {
                case IrOp::Initialize:
                    if (receiver(path, n.operands.at(0))) {
                        const auto& local = p.symbols.at(n.symbol);
                        require(local.kind == SymbolKind::Local && local.constant);
                        path.receivers.insert(n.symbol);
                    } else path.values[n.symbol] = value(path, n.operands.at(0));
                    break;
                case IrOp::Store: {
                    const auto& dest = n.operands.at(0);
                    require((dest.op == IrOp::Field && receiver(path, dest.operands.at(0))) ||
                            (dest.op == IrOp::Load && p.symbols.at(dest.symbol).kind == SymbolKind::Local &&
                             !path.receivers.contains(dest.symbol)));
                    path.values[dest.symbol] = value(path, n.operands.at(1));
                    break;
                }
                case IrOp::Block:
                    append(run(n.body, {std::move(path)}, depth + 1));
                    continue;
                case IrOp::Branch: {
                    auto other = path;
                    assume(path, n.operands.at(0), true);
                    assume(other, n.operands.at(0), false);
                    append(run(n.body, {std::move(path)}, depth + 1));
                    append(run(n.alternative, {std::move(other)}, depth + 1));
                    continue;
                }
                case IrOp::Return:
                    for (const auto& operand : n.operands) (void)value(path, operand);
                    finish(path);
                    continue;
                case IrOp::Fail: continue;
                default: throw std::runtime_error("unsupported control flow in independent invariant proof");
                }
                require(path.facts.size() <= 256 && path.values.size() <= 256,
                        "independent invariant path limit exceeded");
                next.push_back(std::move(path));
            }
            paths = std::move(next);
        }
        return paths;
    }

    bool mutates(const IrNode& n, unsigned depth = 0) {
        spend(depth);
        require(n.op != IrOp::ReferencePlace || !guarded.contains(n.symbol), "aliased invariant field");
        bool result = (n.op == IrOp::Initialize && guarded.contains(n.symbol)) ||
                      (n.op == IrOp::Store && guarded.contains(n.operands.at(0).symbol));
        for (const auto* region : {&n.body, &n.alternative, &n.operands})
            for (const auto& child : *region) result |= mutates(child, depth + 1);
        return result;
    }

public:
    InvariantReplay(const IrProgram& program, const IrLawRecord& record, std::size_t limit)
        : p(program), law(record), fuel(limit) {}

    void verify() {
        require(law.owner == p.symbols.at(law.law_symbol).owner && law.certificate &&
                law.certificate->kind == LawProofKind::Decide && !law.introductions);
        predicate(law.statement);
        require(goals.size() <= 64 && !goals.empty(), "invalid independent invariant goal count");
        Path entry;
        for (auto id : guarded) entry.values[id] = variable(id);
        entry.facts = goals;

        // Derive obligations from actual writes, never the recorded
        // footprint. Analyze every constructor from field initialization.
        const IrBody* fields = nullptr;
        std::vector<const IrBody*> constructors;
        for (const auto& body : p.bodies) {
            bool writes = false;
            for (const auto& n : body.instructions) writes |= mutates(n);
            const auto& member = p.symbols.at(body.owner);
            if (body.owner == law.owner) {
                require(!fields);
                fields = &body;
            } else if (member.kind == SymbolKind::Function && member.owner == law.owner && member.name == "init") {
                constructors.push_back(&body);
            } else if (writes) {
                require(member.kind == SymbolKind::Function && member.owner == law.owner,
                        "write outside invariant class");
                for (const auto& path : run(body.instructions, {entry})) finish(path);
            }
        }
        Paths initial(1);
        if (fields) initial = run(fields->instructions, std::move(initial));
        if (constructors.empty()) {
            for (const auto& path : initial) finish(path);
        } else {
            for (const auto* ctor : constructors)
                for (const auto& path : run(ctor->instructions, initial)) finish(path);
        }
    }
};

void independent_invariant(const IrProgram& program, const IrLawRecord& law, std::size_t fuel) {
    try {
        InvariantReplay(program, law, fuel).verify();
    } catch (const std::out_of_range&) {
        throw std::runtime_error("missing operand or unbound storage in independent invariant proof");
    }
}
