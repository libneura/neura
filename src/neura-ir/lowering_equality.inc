// Equality of values (docs/lang/Types.md, Equality; DESIGN-types section 10).
// Included in lowering.cpp after lowering_records.inc.

// The search of a type's inline parts (InlineSearch) and whether `==` and
// `.equals()` differ on it (equality_differs) are lowering_records.inc's,
// which see a record's components as well.

// Why `==` cannot compare values of `type`, or nothing: a part, at any depth
// of tuples, optionals and payload enums, whose type `==` does not compare (a
// list, an array, `any`, a function value, or a type parameter, whose
// argument is not known here); a record's components are searched too.
std::optional<std::string> Lowering::comparison_problem(const IrType& type) {
    InlineSearch search(program_, [&](const IrType& part) -> std::optional<std::optional<std::string>> {
        switch (part.kind) {
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::String:
        case TypeKind::Char:
            return std::nullopt;
        case TypeKind::Object:
            if (class_reference(part)) return std::nullopt;
            break;
        default:
            break;
        }
        return std::optional<std::string>("'==' does not compare a part of type " + describe(part));
    });
    return search.find(type);
}

// `a == b` on two tuples, or two values of one payload enum: their parts
// compared in order, each as `==` compares its type, which is what the value
// member `equals` (ValueEquals) does when no float occurs at any depth. With
// a float there `==` compares it by IEEE 754 and `equals` by its bits; that
// comparison has no NeuraIR operation of its own, so it is refused for now
// (NOTES Q1).
IrNode Lowering::aggregate_equality(IrNode left, IrNode right, const Span& span, bool equal) {
    const std::string op = equal ? "==" : "!=";
    if (const auto problem = comparison_problem(left.type))
        throw Diagnostic(span, "operator '" + op + "' is not defined for " + describe(left.type))
            .with_code("E0413")
            .label(*problem)
            .help("compare with 'a.equals(b)', which compares every part");
    if (equality_differs(program_, left.type))
        throw Diagnostic(span, "operator '" + op + "' is not defined for " + describe(left.type))
            .with_code("E0413")
            .label("it holds a float, which '==' would compare by IEEE 754")
            .help("compare with 'a.equals(b)', which compares a float by its bits");
    auto result = node(IrOp::ValueEquals, span, bool_type);
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    if (equal) return result;
    auto negated = node(IrOp::Unary, span, bool_type);
    negated.text = "!";
    negated.operands.push_back(std::move(result));
    return negated;
}
