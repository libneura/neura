// A machine integer is its exact (sign-extended for signed types) 64-bit
// value and its Neura type. Reuse the checked arithmetic used for source
// constants. In particular the proof core never performs signed overflow.
static constexpr std::array<std::string_view, 15> integer_operators{
    "+", "-", "*", "/", "%", "<", "<=", ">", ">=", "&", "|", "^", "<<", ">>", "~"};

Value machine_integer(const IrType& type, const std::string& text, const Span& at) {
    const auto value = optimization::integer_constant({IrOp::Integer, type, at, no_symbol, text, {}, {}, {}, {}});
    if (!value) ill_typed(at, "integer literal outside its law type");
    const auto bits = value->format.is_signed ? static_cast<std::uint64_t>(value->signed_value)
                                              : value->unsigned_value;
    return make({Head::Index, type, no_symbol, no_symbol, bits});
}

std::string integer_text(const Normal& value) const {
    return specified_integer_format(value.type)->is_signed
        ? std::to_string(static_cast<std::int64_t>(value.index)) : std::to_string(value.index);
}

Value integer_operation(const std::string& op, const IrType& type, std::vector<Value> inputs,
                        const Scope& scope, const Span& at, bool* arithmetic_trap = nullptr) {
    const auto found = std::ranges::find(integer_operators, op);
    const bool unary = inputs.size() == 1;
    if (found == integer_operators.end() || (unary ? op != "-" && op != "~" : inputs.size() != 2 || op == "~"))
        ill_typed(at, "invalid integer operator or arity in law");
    const auto format = specified_integer_format(normal(inputs.front()).type);
    if (!format) ill_typed(at, "an integer operation needs an integer operand");
    const auto operand_type = normal(inputs.front()).type;
    const bool comparison = op == "<" || op == "<=" || op == ">" || op == ">=";
    if (type != (comparison ? bool_type : operand_type))
        ill_typed(at, "incorrect result type of integer operation in law");
    IrNode operation{unary ? IrOp::Unary : IrOp::Binary, type, at, no_symbol, op, {}, {}, {}, {}};
    for (auto& input : inputs) {
        input = known(input, scope);
        const auto& operand = normal(input);
        if (!specified_integer_format(operand.type) || (!is_shift(op) && operand.type != operand_type))
            ill_typed(at, "integer operand types disagree in law");
        if (operand.head == Head::Index)
            operation.operands.push_back({IrOp::Integer, operand.type, at, no_symbol, integer_text(operand),
                                          {}, {}, {}, {}});
    }
    if (operation.operands.size() == inputs.size()) {
        if (!optimization::fold_scalar_literals(operation)) {
            if (!arithmetic_trap) partial(at, "integer operation '" + op + "'");
            *arithmetic_trap = true;
            return no_value;
        }
        if (comparison) return boolean(operation.text == "true");
        return machine_integer(type, operation.text, at);
    }
    // Only form a symbolic arithmetic operation after establishing that
    // every value of these open arguments is safe. Keep the check here,
    // before reflexivity or a rewrite could discard a trapping subterm.
    const auto a = inputs.front();
    const auto b = inputs.back();
    const auto is = [&](Value id, std::uint64_t n) {
        return normal(id).head == Head::Index && normal(id).index == n;
    };
    if (!unary) {
        if (arithmetic_trap && (((op == "/" || op == "%") && is(b, 0)) ||
            (is_shift(op) && normal(b).head == Head::Index && normal(b).index >= format->bits))) {
            *arithmetic_trap = true;
            return no_value;
        }
        if (a == b && comparison) return boolean(op == "<=" || op == ">=");
        if (a == b && (op == "-" || op == "^")) return machine_integer(type, "0", at);
        if (a == b && (op == "&" || op == "|")) return a;
        if (is(b, 0) && (op == "+" || op == "-" || op == "|" || op == "^" || is_shift(op))) return a;
        if (is(a, 0) && (op == "+" || op == "|" || op == "^")) return b;
        if (is(b, 1) && (op == "*" || op == "/")) return a;
        if (is(a, 1) && op == "*") return b;
        if ((is(a, 0) || is(b, 0)) && (op == "*" || op == "&")) return machine_integer(type, "0", at);
    }
    const bool safe_divisor = (op == "/" || op == "%") && normal(b).head == Head::Index && !is(b, 0) &&
        (op == "%" || !format->is_signed || !is(b, std::numeric_limits<std::uint64_t>::max()));
    const bool safe_shift = is_shift(op) && normal(b).head == Head::Index && normal(b).index < format->bits;
    const bool safe_countdown = !unary && op == "-" && natural_literal(b) &&
        lower_bound(a, scope).value_or(0) >= normal(b).index;
    const auto bound = scope.below.lower_bound({a, 0});
    const bool safe_increment = op == "+" && is(b, 1) && bound != scope.below.end() && bound->first == a;
    const bool distance = !unary && op == "-" && safe_distance(a, b, scope);
    if (!comparison && !safe_divisor && !safe_shift && !safe_countdown && !safe_increment && !distance &&
        op != "~" && op != "&" && op != "|" && op != "^")
        partial(at, "integer operation '" + op + "'");
    return make({Head::Arithmetic, type, no_symbol, no_symbol,
                 static_cast<std::uint64_t>(found - integer_operators.begin()), std::move(inputs)});
}

// A missing value denotes exactly ArithmeticError. An unsupported
// expression or an unresolved possible trap is still a diagnostic.
std::optional<Value> outcome(const LawTerm& term, const Scope& scope, Value hole) {
    Guard guard(*this, term.span);
    if (term.kind != Term::IntegerOp) return value(term, scope, hole);
    bool trapped = false;
    std::vector<Value> inputs;
    for (const auto& operand : term.terms) {
        const auto part = outcome(operand, scope, hole);
        if (!part) trapped = true;
        // Validate all operands and the parent operator, including in
        // imported statements whose left operand always traps.
        inputs.push_back(part ? *part : machine_integer(operand.type, "0", operand.span));
    }
    const auto result = integer_operation(term.text, term.type, std::move(inputs), scope, term.span, &trapped);
    if (trapped) return std::nullopt;
    return result;
}
