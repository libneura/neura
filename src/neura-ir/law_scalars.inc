// Strings are interned by byte contents. Keep the index separate from
// integer constants so no conversion through a host-sized integer occurs.
std::map<std::string, std::size_t, std::less<>> texts;
std::vector<std::string> text_values;

Value text_value(const IrType& type, const std::string& text, const Span& at) {
    if (type.kind != TypeKind::String || text.size() > std::numeric_limits<std::int32_t>::max())
        ill_typed(at, "invalid string literal in law");
    const auto [entry, fresh] = texts.try_emplace(text, text_values.size());
    if (fresh) text_values.push_back(text);
    return make({Head::Text, type, no_symbol, no_symbol, entry->second});
}

Value text_length(const IrType& type, Value input, const Span& at) {
    if (normal(input).type.kind != TypeKind::String || type.kind != TypeKind::Integer || type.name != "int32")
        ill_typed(at, "string length has type int32");
    if (normal(input).head == Head::Text)
        return machine_integer(type, std::to_string(text_values[normal(input).index].size()), at);
    return make({Head::TextLength, type, no_symbol, no_symbol, 0, {input}});
}

Value floating(const IrType& type, const std::string& text, const Span& at) {
    const auto format = float_format(type);
    if (!format) ill_typed(at, "unknown float type in law");
    const auto literal = parse_float_literal(text, *format);
    if (literal.error) ill_typed(at, "invalid float literal in law");
    return make({Head::Float, type, no_symbol, no_symbol, literal.bits});
}

static constexpr std::array<std::string_view, 6> comparisons{"==", "!=", "<", "<=", ">", ">="};
static constexpr std::array<std::string_view, 5> float_operators{"+", "-", "*", "/", "bits"};

// Use the same constant-lane gadgets as conversion. A host float would
// depend on the current rounding mode and could lose NaN payloads, round
// twice in a narrow format, or flush a subnormal to zero.
Value float_operation(std::string_view op, const IrType& type, std::vector<Value> inputs,
                      const Scope& scope, const Span& at) {
    const auto format = float_format(type);
    const auto found = std::ranges::find(float_operators, op);
    if (op == "bits") {
        if (inputs.size() != 1) ill_typed(at, "a float bit conversion takes one argument");
        const auto input = known(inputs.front(), scope);
        const auto& source = normal(input);
        if (format ? float_bits_type(type) != source.type : float_bits_type(source.type) != type)
            ill_typed(at, "wrong type or width in a float bit conversion");
        if (source.head == Head::Float || source.head == Head::Index)
            return make({format ? Head::Float : Head::Index, type, no_symbol, no_symbol, source.index});
        const auto operation = static_cast<std::uint64_t>(found - float_operators.begin());
        if (source.head == Head::FloatOp && source.index == operation && normal(source.parts.front()).type == type)
            return source.parts.front();
        return make({Head::FloatOp, type, no_symbol, no_symbol, operation, {input}});
    }
    if (!format || found == float_operators.end() ||
        (inputs.size() != 2 && !(inputs.size() == 1 && op == "-")))
        ill_typed(at, "invalid float operator or arity in law");
    bool closed = true;
    for (auto& input : inputs) {
        input = known(input, scope);
        expect(input, type, at);
        if (normal(input).head != Head::Float) closed = false;
    }
    if (!closed)
        return make({Head::FloatOp, type, no_symbol, no_symbol,
                     static_cast<std::uint64_t>(found - float_operators.begin()), std::move(inputs)});
    backend::Circuit circuit;
    const auto a = backend::constant_word(normal(inputs.front()).index, format->width());
    const auto b = backend::constant_word(normal(inputs.back()).index, format->width());
    const auto result = inputs.size() == 1 ? backend::float_negate(a)
        : op == "+" ? backend::float_add(circuit, a, b, *format)
        : op == "-" ? backend::float_subtract(circuit, a, b, *format)
        : op == "*" ? backend::float_multiply(circuit, a, b, *format)
                    : backend::float_divide(circuit, a, b, *format);
    std::uint64_t bits = 0;
    if (!backend::constant_value(result, bits)) ill_typed(at, "float operation did not reduce to a value");
    return make({Head::Float, type, no_symbol, no_symbol, bits});
}

// Propositional equality compares encodings. An executable comparison
// instead treats both zeroes as equal, and every NaN as unordered.
Value float_compare(std::string_view op, Value left, Value right, const Span& at) {
    const auto found = std::ranges::find(comparisons, op);
    const auto& a = normal(left);
    const auto& b = normal(right);
    const auto format = float_format(a.type);
    if (found == comparisons.end() || !format || a.type != b.type)
        ill_typed(at, "invalid float comparison in law");
    if (a.head != Head::Float || b.head != Head::Float)
        return make({Head::FloatCompare, bool_type, no_symbol, no_symbol,
                     static_cast<std::uint64_t>(found - comparisons.begin()), {left, right}});
    const auto sign = std::uint64_t{1} << (format->width() - 1);
    const auto infinity = sign - (std::uint64_t{1} << format->fraction_bits);
    const auto x = a.index & (sign - 1);
    const auto y = b.index & (sign - 1);
    if (x > infinity || y > infinity) return boolean(op == "!=");
    const bool equal = a.index == b.index || (!x && !y);
    if (op == "==" || op == "!=") return boolean(equal == (op == "=="));
    if (equal) return boolean(op == "<=" || op == ">=");
    const bool less = ((a.index ^ b.index) & sign) ? (a.index & sign) != 0 : (a.index & sign) ? x > y : x < y;
    return boolean((op == "<" || op == "<=") == less);
}
