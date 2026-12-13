// Class invariants are checked over the lowered bodies, both at declaration
// and when linking a prebuilt class. Only the declaring class can write its
// private storage. A subclass can call its verified setter, but it cannot
// replace the invariant or write through an alias to the backing field.
class InvariantCheck {
    using Term = LawTermKind;
    using Word = std::uint64_t;
    struct Range { Word lo, hi; };
    using Bounds = std::map<SymbolId, Range>;

    const IrProgram& program;
    const IrLawRecord& law;
    std::size_t fuel;
    Bounds required;

    // For a signed integer, flip the sign bit of its sign-extended value
    // so unsigned comparison orders the entire domain, including INT64_MIN.
    static constexpr Word bias = Word{1} << 63;
    static Word zero(const IrType& type) {
        const auto format = specified_integer_format(type);
        return format && format->is_signed ? bias : 0;
    }
    static Range domain(const IrType& type) {
        if (type.kind == TypeKind::Bool) return {0, 1};
        const auto format = specified_integer_format(type);
        if (!format) return {0, ~Word{}};
        const auto half = Word{1} << (format->bits - 1);
        if (format->is_signed) return {bias - half, bias + (half - 1)};
        return {0, half + (half - 1)};
    }
    static Range literal(const IrType& type, std::string_view text, const Span& at) {
        const auto value = parse_integer_literal(text);
        const auto format = specified_integer_format(type);
        if (!value || !format || !representable(*value, *format))
            invalid_law(at, "integer outside its invariant type");
        const auto x = value->negative ? zero(type) - value->magnitude : zero(type) + value->magnitude;
        return {x, x};
    }
    static Range intersect(Range a, Range b) { return {std::max(a.lo, b.lo), std::min(a.hi, b.hi)}; }
    static Range hull(Range a, Range b) { return {std::min(a.lo, b.lo), std::max(a.hi, b.hi)}; }
    static bool scalar(const IrType& type) {
        return type.kind == TypeKind::Bool || specified_integer_format(type).has_value();
    }
    const IrSymbol& symbol(SymbolId id) const { return program.symbols.at(id); }
    void tick(const Span& at) {
        if (!fuel) throw Diagnostic(at, "proof fuel exhausted checking a class invariant").with_code("E1415");
        --fuel;
    }
    // The recursive walks below follow the nesting of the bodies. Bound
    // them here too, not only by the reader's nesting limit, so that a
    // deeper body is a diagnostic rather than a native stack overflow.
    static constexpr std::size_t max_nesting = 2048;
    mutable std::size_t nesting = 0;
    struct Nested {
        const InvariantCheck& check;
        Nested(const InvariantCheck& check, const Span& at) : check(check) {
            if (check.nesting >= max_nesting)
                throw Diagnostic(at, "class invariant check nested deeper than " + std::to_string(max_nesting) +
                                     " levels").with_code("E1415");
            ++check.nesting;
        }
        ~Nested() { --check.nesting; }
    };
    [[noreturn]] void unproven(const Span& at, const std::string& reason) const {
        throw Diagnostic(at, "cannot establish invariant '" + provider_law_name(program, law) + "'")
            .with_code("E1401").label(reason).label(law.statement.span, "invariant declared here");
    }

    static std::string_view reverse(std::string_view op) {
        if (op == "<") return ">";
        if (op == ">") return "<";
        if (op == "<=") return ">=";
        if (op == ">=") return "<=";
        return op;
    }
    static std::string_view negate(std::string_view op) {
        if (op == "<") return ">=";
        if (op == "<=") return ">";
        if (op == ">") return "<=";
        if (op == ">=") return "<";
        return op == "==" ? "!=" : "==";
    }
    // Refine a on a path where a op b is true. Keep a conservative
    // interval when the exact result would require splitting the path.
    static Range constrain(Range a, std::string_view op, Range b) {
        if (op == "==") return intersect(a, b);
        if (op == "!=" && b.lo == b.hi) {
            if (a.lo == b.lo) op = ">";
            else if (a.hi == b.hi) op = "<";
        }
        if (op == "<" && !b.hi) return {1, 0};
        if (op == ">" && b.lo == ~Word{}) return {1, 0};
        if (op == "<" || op == "<=") a.hi = std::min(a.hi, b.hi - (op == "<"));
        if (op == ">" || op == ">=") a.lo = std::max(a.lo, b.lo + (op == ">"));
        return a;
    }

    // The predicate must denote exactly a conjunction of field intervals.
    // Over-approximation is permitted for evaluating code, never for the
    // postcondition itself. In particular, x != 0 is not a signed interval.
    void bound(const LawTerm& field, std::string_view op, Range value) {
        if (field.kind != Term::Project || !field.terms.empty() || field.symbol >= program.symbols.size() ||
            field.receiver != no_symbol || field.index || !scalar(field.type))
            invalid_law(field.span, "an invariant compares a Boolean or integer instance field with a literal");
        const auto& item = symbol(field.symbol);
        if (item.kind != SymbolKind::Field || item.owner != law.owner || item.type != field.type)
            invalid_law(field.span, "an invariant must guard storage declared by this class");
        if (item.exported && !item.constant && !has_attribute(item, AttributeId::AccessorGet) &&
            !has_attribute(item, AttributeId::AccessorSet))
            throw Diagnostic(item.span, "invariant field '" + item.name + "' is publicly writable")
                .with_code("E1417").label(field.span, "guarded by this invariant")
                .help("keep the field private or expose it through a getter or checked setter");
        auto& limit = required.try_emplace(field.symbol, domain(item.type)).first->second;
        if (op == "!=" && limit.lo < value.lo && value.lo < limit.hi)
            invalid_law(field.span, "a class invariant requires a single interval per field");
        limit = constrain(limit, op, value);
        if (limit.lo > limit.hi) unproven(field.span, "the required range is empty");
    }

    void predicate(const LawTerm& term, bool yes = true) {
        tick(term.span);
        if (term.kind == Term::All && yes && !term.terms.empty()) {
            for (const auto& child : term.terms) predicate(child);
            return;
        }
        if (term.kind == Term::And && yes && term.terms.size() == 2 && term.type.kind == TypeKind::Bool) {
            predicate(term.terms[0]);
            predicate(term.terms[1]);
            return;
        }
        if (term.kind == Term::Not && term.type.kind == TypeKind::Bool && term.terms.size() == 1) {
            predicate(term.terms.front(), !yes);
            return;
        }
        if (term.kind == Term::Project && term.type.kind == TypeKind::Bool)
            return bound(term, "==", {yes, yes});
        if (term.kind == Term::Boolean && term.type.kind == TypeKind::Bool && term.terms.empty() && term.index <= 1) {
            if (term.index != yes) unproven(term.span, "the predicate is false");
            return;
        }
        if (term.terms.size() != 2) invalid_law(term.span, "expected an invariant field comparison");
        const auto* field = &term.terms[0];
        const auto* value = &term.terms[1];
        const bool equality = term.kind == Term::Equal || term.kind == Term::BooleanEqual;
        if (field->type != value->type ||
            (term.kind == Term::Equal ? term.type != field->type : term.type.kind != TypeKind::Bool) ||
            (!equality && (term.kind != Term::IntegerOp ||
                (term.text != "<" && term.text != "<=" && term.text != ">" && term.text != ">="))))
            invalid_law(term.span, "unsupported class invariant predicate");
        std::string_view op = equality ? "==" : std::string_view(term.text);
        if (value->kind == Term::Project || field->kind == Term::Boolean) {
            std::swap(field, value);
            op = reverse(op);
        }
        if (equality && value->kind == Term::Boolean && value->type.kind == TypeKind::Bool &&
            value->terms.empty() && value->index <= 1)
            return predicate(*field, yes == value->index);
        std::string text;
        if (value->kind == Term::Integer && value->terms.empty()) text = value->text;
        else if (value->kind == Term::IntegerOp && value->text == "-" && value->terms.size() == 1 &&
                 value->terms.front().kind == Term::Integer && value->terms.front().type == value->type &&
                 value->terms.front().terms.empty() && !value->terms.front().text.starts_with('-')) {
            (void)literal(value->type, value->terms.front().text, value->span);
            text = "-" + value->terms.front().text;
        } else invalid_law(value->span, "an invariant field requires a literal bound");
        bound(*field, yes ? op : negate(op), literal(value->type, text, value->span));
    }

    struct State {
        Bounds values;
        // A <= B comparisons are useful for guarded subtraction. Kill
        // every relation involving a binding whenever it is assigned.
        std::set<std::pair<SymbolId, SymbolId>> ordered{};
        std::set<SymbolId> receivers{};
        bool live = true;
    };

    void require(const State& state, const Span& at) const {
        if (!state.live) return;
        for (const auto& [id, range] : required) {
            const auto found = state.values.find(id);
            if (found == state.values.end() || found->second.lo < range.lo || found->second.hi > range.hi)
                unproven(at, "'" + symbol(id).name + "' might be outside its required range here");
        }
    }
    static State join(State a, const State& b) {
        if (!a.live) return b;
        if (!b.live) return a;
        for (auto it = a.values.begin(); it != a.values.end();) {
            if (const auto other = b.values.find(it->first); other != b.values.end()) {
                it->second = hull(it->second, other->second);
                ++it;
            } else it = a.values.erase(it);
        }
        std::erase_if(a.ordered, [&](const auto& x) { return !b.ordered.contains(x); });
        std::erase_if(a.receivers, [&](auto x) { return !b.receivers.contains(x); });
        return a;
    }
    static bool self(const IrNode& node, const State& state) {
        return node.op == IrOp::Receiver || (node.op == IrOp::Load && state.receivers.contains(node.symbol));
    }
    SymbolId variable(const IrNode& node, const State& state) const {
        if (node.op == IrOp::Load && node.symbol < program.symbols.size() &&
            (symbol(node.symbol).kind == SymbolKind::Parameter || symbol(node.symbol).kind == SymbolKind::Local))
            return node.symbol;
        if (node.op == IrOp::Field && required.contains(node.symbol) && node.operands.size() == 1 &&
            self(node.operands.front(), state))
            return node.symbol;
        return no_symbol;
    }

    // Checked arithmetic has no normal result on overflow. Saturating
    // each endpoint therefore encloses all normally returning values.
    static Word shift(Word a, Word b, const IrType& type, bool subtract) {
        const auto z = zero(type);
        const auto range = domain(type);
        const auto distance = b >= z ? b - z : z - b;
        if ((b >= z) != subtract) return a + std::min(distance, range.hi - a);
        return a - std::min(distance, a - range.lo);
    }
    Range evaluate(const IrNode& node, const State& state) {
        tick(node.span);
        Nested nested(*this, node.span);
        const auto id = variable(node, state);
        if (const auto it = state.values.find(id); it != state.values.end()) return it->second;
        if (node.op == IrOp::Integer) return literal(node.type, node.text, node.span);
        if (node.op == IrOp::Boolean) return {node.text == "true", node.text == "true"};
        if (node.op == IrOp::Unary && node.operands.size() == 1 && (node.text == "-" || node.text == "!")) {
            const auto x = evaluate(node.operands.front(), state);
            if (node.text == "!") return {!x.hi, !x.lo};
            return {shift(zero(node.type), x.hi, node.type, true), shift(zero(node.type), x.lo, node.type, true)};
        }
        if (node.op == IrOp::Binary && node.operands.size() == 2 && (node.text == "+" || node.text == "-") &&
            specified_integer_format(node.type)) {
            const auto& left = node.operands[0];
            const auto& right = node.operands[1];
            const auto a = evaluate(left, state);
            const auto b = evaluate(right, state);
            if (node.text == "+") return {shift(a.lo, b.lo, node.type, false), shift(a.hi, b.hi, node.type, false)};
            auto result = Range{shift(a.lo, b.hi, node.type, true), shift(a.hi, b.lo, node.type, true)};
            if (state.ordered.contains({variable(right, state), variable(left, state)}))
                result.lo = std::max(result.lo, zero(node.type));
            return result;
        }
        if (node.op == IrOp::SelectValue && node.operands.size() == 1 &&
            node.body.size() == 1 && node.alternative.size() == 1) {
            auto a = state, b = state;
            assume(node.operands.front(), true, a);
            assume(node.operands.front(), false, b);
            if (!a.live) return evaluate(node.alternative.front(), b);
            if (!b.live) return evaluate(node.body.front(), a);
            return hull(evaluate(node.body.front(), a), evaluate(node.alternative.front(), b));
        }
        return domain(node.type);
    }
    void assume(const IrNode& condition, bool yes, State& state) {
        if (!state.live) return;
        tick(condition.span);
        if (condition.op == IrOp::Unary && condition.text == "!" && condition.operands.size() == 1)
            return assume(condition.operands.front(), !yes, state);
        if (condition.op == IrOp::ShortCircuit && condition.operands.size() == 1 &&
            condition.body.size() == 1 && (condition.text == "&&") == yes) {
            assume(condition.operands.front(), yes, state);
            assume(condition.body.front(), yes, state);
            return;
        }
        if (condition.op != IrOp::Binary || condition.operands.size() != 2) {
            if (condition.type.kind != TypeKind::Bool) return;
            const auto possible = evaluate(condition, state);
            if (possible.lo > yes || possible.hi < yes) state.live = false;
            if (const auto id = variable(condition, state); id != no_symbol) state.values[id] = {yes, yes};
            return;
        }
        const auto& left = condition.operands[0];
        const auto& right = condition.operands[1];
        if (!scalar(left.type) || left.type != right.type) return;
        std::string_view op = condition.text;
        if (op != "==" && op != "!=" && op != "<" && op != "<=" && op != ">" && op != ">=") return;
        if (!yes) op = negate(op);
        const auto a = evaluate(left, state);
        const auto b = evaluate(right, state);
        const auto x = variable(left, state);
        const auto y = variable(right, state);
        const auto ax = constrain(a, op, b);
        const auto by = constrain(b, reverse(op), a);
        if (ax.lo > ax.hi || by.lo > by.hi) state.live = false;
        if (x != no_symbol) state.values[x] = ax;
        if (y != no_symbol) state.values[y] = by;
        if (x != no_symbol && y != no_symbol) {
            if (op == "<=" || op == "<" || op == "==") state.ordered.emplace(x, y);
            if (op == ">=" || op == ">" || op == "==") state.ordered.emplace(y, x);
        }
    }

    // Only these scalar expressions can contribute facts. A call can
    // re-enter the receiver, so the invariant must already hold. Forget
    // the path facts on return, even for an indirect or unrelated call.
    bool read_only(const IrNode& node) {
        tick(node.span);
        Nested nested(*this, node.span);
        bool pure = false;
        switch (node.op) {
        case IrOp::Integer: case IrOp::Boolean: case IrOp::String: case IrOp::Float: case IrOp::Nil:
        case IrOp::Load: case IrOp::Receiver: case IrOp::Field: case IrOp::Reference:
        case IrOp::Unary: case IrOp::Binary: case IrOp::ShortCircuit: case IrOp::SelectValue:
        case IrOp::Convert: case IrOp::EnumConstruct: case IrOp::Tuple:
            pure = true;
            break;
        case IrOp::ScopedValue: case IrOp::Initialize: case IrOp::Store: case IrOp::Return:
        case IrOp::ReferencePlace:
            invalid_law(node.span, "stateful subexpressions and mutable aliases in an invariant transition are unsupported");
        default: break;
        }
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) pure &= read_only(child);
        return pure;
    }
    bool expression(const IrNode& node, State& state) {
        if (read_only(node)) return true;
        require(state, node.span);
        state = State{required};
        return false;
    }

    void assign(SymbolId id, const IrNode& value, State& state) {
        const auto pure = expression(value, state);
        if (id == no_symbol) return;
        const auto range = pure && scalar(value.type) ? evaluate(value, state) : domain(value.type);
        const bool receiver = self(value, state);
        std::erase_if(state.ordered, [&](const auto& pair) { return pair.first == id || pair.second == id; });
        state.receivers.erase(id);
        if (receiver && symbol(id).kind == SymbolKind::Local) state.receivers.insert(id);
        if (scalar(value.type)) state.values[id] = range;
    }

    void statements(const std::vector<IrNode>& nodes, State& state) {
        for (const auto& node : nodes) {
            if (!state.live) break;
            tick(node.span);
            Nested nested(*this, node.span);
            const auto& operands = node.operands;
            switch (node.op) {
            case IrOp::Initialize:
                if (!operands.empty()) assign(node.symbol, operands.front(), state);
                break;
            case IrOp::Store: {
                const auto& place = operands.at(0);
                const auto id = variable(place, state);
                if (required.contains(place.symbol) && id == no_symbol)
                    invalid_law(place.span, "write the invariant field through the current instance");
                if (id == no_symbol) {
                    // Writing another field of this instance does not
                    // publish it while the constructor is still running.
                    if (place.op != IrOp::Field || place.operands.size() != 1 || !self(place.operands.front(), state))
                        require(state, place.span);
                    expression(place, state);
                }
                assign(id, operands.at(1), state);
                break;
            }
            case IrOp::Block:
                statements(node.body, state);
                break;
            case IrOp::Branch: {
                const auto& test = operands.at(0);
                const auto pure = expression(test, state);
                auto other = state;
                if (pure) {
                    assume(test, true, state);
                    assume(test, false, other);
                }
                statements(node.body, state);
                statements(node.alternative, other);
                state = join(std::move(state), other);
                break;
            }
            case IrOp::Loop: {
                // Induct at every loop head. No facts about locals are
                // assumed to survive an iteration.
                require(state, node.span);
                state = State{required};
                const auto& test = operands.at(0);
                const auto pure = expression(test, state);
                auto body = state;
                if (pure) assume(test, true, body);
                statements(node.body, body);
                statements(node.alternative, body);
                require(body, node.span);
                if (pure) assume(test, false, state);
                break;
            }
            case IrOp::Return:
                for (const auto& value : operands) expression(value, state);
                require(state, node.span);
                state.live = false;
                break;
            case IrOp::TrapMessage: case IrOp::Fail:
                for (const auto& value : operands) expression(value, state);
                state.live = false;
                break;
            case IrOp::Discard:
                for (const auto& value : operands) {
                    if (value.op != IrOp::BaseInitialize) expression(value, state);
                    else {
                        // The base constructor runs before this class's
                        // initializers. Check its argument expressions only.
                        for (const auto& arg : value.operands)
                            if (!read_only(arg)) invalid_law(arg.span, "unsupported base constructor argument");
                    }
                }
                break;
            default:
                invalid_law(node.span, "unsupported control flow in a class invariant transition");
            }
        }
    }

    // A closure, a nested class, or another compilation unit may also
    // have a way to name the field. Examine every body for bypasses,
    // including bodies that do not contribute to the proof footprint.
    bool writes(const IrNode& node) const {
        Nested nested(*this, node.span);
        if (node.op == IrOp::ReferencePlace && required.contains(node.symbol))
            throw Diagnostic(node.span, "mutable reference to invariant field '" + symbol(node.symbol).name + "'")
                .with_code("E1418").label(law.statement.span, "guarded by this invariant")
                .help("return or pass a copy of the field");
        bool found = (node.op == IrOp::Store && !node.operands.empty() && required.contains(node.operands[0].symbol)) ||
                     (node.op == IrOp::Initialize && required.contains(node.symbol));
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) found |= writes(child);
        return found;
    }

public:
    InvariantCheck(const IrProgram& p, const IrLawRecord& l, std::size_t budget) : program(p), law(l), fuel(budget) {}

    std::vector<SymbolId> verify() {
        const auto& declaration = symbol(law.law_symbol);
        if (law.owner != declaration.owner || has_attribute(symbol(law.owner), AttributeId::ClassRecord) ||
            !declaration.generics.empty() || !declaration.parameters.empty() || law.introductions ||
            law.status != LawStatus::Proven || !law.abbreviations.empty() || !law.certificate ||
            !same_proof(*law.certificate, LawProof{LawProofKind::Decide, law.statement.span}))
            invalid_law(law.statement.span, "invalid class invariant certificate");
        if (law.statement.kind != Term::Equal && law.statement.kind != Term::All)
            invalid_law(law.statement.span, "invalid class invariant statement");
        predicate(law.statement);
        if (required.empty()) return {};
        State initial{};
        std::vector<SymbolId> footprint;
        std::vector<const IrBody*> transitions;
        for (const auto& body : program.bodies) {
            const auto& owner = symbol(body.owner);
            bool writer = false;
            for (const auto& node : body.instructions) writer |= writes(node);
            if (body.owner == law.owner) {
                statements(body.instructions, initial);
                footprint.push_back(body.owner);
            } else if (owner.kind == SymbolKind::Function && owner.owner == law.owner) {
                if (writer || owner.name == "init") transitions.push_back(&body);
            } else if (writer) {
                throw Diagnostic(owner.span, "a write bypasses the declaring class's invariant")
                    .with_code("E1417").label(law.statement.span, "guarded by this invariant")
                    .help("use a checked method or setter");
            }
        }
        bool constructed = false;
        for (const auto* body : transitions) {
            const auto& member = symbol(body->owner);
            const bool constructor = member.name == "init";
            constructed |= constructor;
            auto state = constructor ? initial : State{required};
            statements(body->instructions, state);
            require(state, member.span);
            footprint.push_back(body->owner);
        }
        if (!constructed) require(initial, symbol(law.owner).span);
        return footprint;
    }
};
