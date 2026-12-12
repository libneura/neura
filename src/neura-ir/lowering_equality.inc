// Equality of values (docs/lang/Types.md, Equality; DESIGN-types section 10).
// Included in lowering.cpp after lowering_records.inc.

namespace {

// The search of a type's inline parts (InlineSearch) and whether `==` and
// `.equals()` differ on it (equality_differs) are lowering_records.inc's,
// which see a record's components as well.

// Whether `text`, an operand as written, can be the receiver of
// `.equals(...)` without parentheses: names, member reads, calls and
// indexes, with nothing else outside brackets.
bool plain_receiver(std::string_view text) {
    if (text.size() >= 2 && text.front() == '(' && text.back() == ')') {
        // Parenthesized as a whole: its first '(' closes at its end.
        int depth = 0;
        for (std::size_t at = 0; at < text.size(); ++at) {
            depth += text[at] == '(' ? 1 : text[at] == ')' ? -1 : 0;
            if (depth == 0) return at + 1 == text.size();
        }
        return false;
    }
    if (text.empty() || !(std::isalpha(static_cast<unsigned char>(text.front())) || text.front() == '_'))
        return false;
    int depth = 0;
    char quote = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at];
        if (quote) {
            if (c == '\\') ++at;
            else if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            if (depth == 0) return false;
            quote = c;
        } else if (c == '(' || c == '[') {
            ++depth;
        } else if (c == ')' || c == ']') {
            if (--depth < 0) return false;
        } else if (depth == 0 && !(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.')) {
            return false;
        }
    }
    return depth == 0;
}

// Whether the brackets and quotes of `text` close within it.
bool balanced(std::string_view text) {
    int depth = 0;
    char quote = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at];
        if (quote) {
            if (c == '\\') ++at;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if ((c == ')' || c == ']' || c == '}') && --depth < 0) {
            return false;
        }
    }
    return depth == 0 && !quote;
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    return text;
}

}  // namespace

// Why `==` cannot compare values of `type`, or nothing: a part, at any depth
// of records, tuples, optionals and payload enums, whose type `==` does not
// compare (a list, an array, `any` or a function value), by the one rule of
// uncompared_part (comparison.hpp), which the verifier and specialization
// share. The predicate for a record's `==` (record_equality), a tuple's and a
// payload enum's (aggregate_equality) and E0597's fix. A type parameter part
// compares as its argument does, and specialization refuses an argument that
// `==` does not compare.
std::optional<std::string> Lowering::comparison_problem(const IrType& type) {
    std::set<std::string> seen;
    resolve_records(type, seen);
    if (const auto part = uncompared_part(program_, type))
        return "'==' does not compare a part of type " + describe(*part);
    return std::nullopt;
}

// What to write where `==` does not compare `type` (E0413 at `span`): a
// call of `equals`, which compares every part, where the type has one,
// written on the present values when the operands are optionals (a member
// is not read through an optional, E0592); otherwise the parts that `==`
// compares, since a function value or `any` has no `equals` either.
std::string Lowering::uncompared_help(const IrType& type, const Span& span) const {
    const std::string parts = type.kind == TypeKind::Record ? "component" : "part";
    if (!supports_value_members(program_, type))
        return "compare the " + parts + "s '==' compares: " + describe(type) + " has no 'equals' either";
    const bool optional = present_comparison_ && present_comparison_->file == span.file &&
                          present_comparison_->offset == span.offset && present_comparison_->length == span.length;
    const std::string how = type.kind == TypeKind::List || type.kind == TypeKind::Array
                                ? "which compares element by element with each element's 'equals'"
                                : "which compares every " + parts;
    if (optional)
        return "test both for absence ('a == nil', 'b == nil'), then compare the present values with "
               "'a.equals(b)', " + how + "; a member is not read through an optional";
    return "compare with 'a.equals(b)', " + how;
}

// `a == b` on two tuples, or two values of one payload enum: their parts
// compared in order, each as `==` compares its type. That is what the value
// member `equals` (ValueEquals) does when no float and no type parameter
// occurs at any depth; otherwise the structural form (ValueEquals "==",
// NeuraIR 1.23) compares a float by IEEE 754 where `equals` compares its
// bits, so a tuple of integers stays readable by an older reader.
IrNode Lowering::aggregate_equality(IrNode left, IrNode right, const Span& span, bool equal) {
    const std::string op = equal ? "==" : "!=";
    if (const auto problem = comparison_problem(left.type))
        throw Diagnostic(span, "operator '" + op + "' is not defined for " + describe(left.type))
            .with_code("E0413")
            .label(*problem)
            .help(uncompared_help(left.type, span));
    const bool structural = has_type_parameter(left.type) || equality_differs(program_, left.type);
    return value_comparison(std::move(left), std::move(right), span, equal, structural);
}

// `left == right` (`!=` when not `equal`) as a ValueEquals: with the text
// "==" when `structural`, which compares a float by IEEE 754 and a class
// reference with its `equals` at any depth (Types.md, Equality); without it
// the value member `equals`, which compares a float by its bits.
IrNode Lowering::value_comparison(IrNode left, IrNode right, const Span& span, bool equal, bool structural) {
    auto result = node(IrOp::ValueEquals, span, bool_type);
    if (structural) result.text = "==";
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    if (equal) return result;
    auto negated = node(IrOp::Unary, span, bool_type);
    negated.text = "!";
    negated.operands.push_back(std::move(result));
    return negated;
}

// Whether a type parameter is bounded by a class, so that every argument is
// a class reference (and `==` calls `equals`); an interface bound admits a
// value argument.
bool Lowering::class_bounded(const IrType& type) const {
    if (type.kind != TypeKind::TypeParameter || type.symbol >= program_.symbols.size()) return false;
    const auto& parameter = program_.symbols[type.symbol];
    const auto is_class = [&](const IrType& bound) {
        return bound.kind == TypeKind::Object && bound.symbol < program_.symbols.size() &&
               program_.symbols[bound.symbol].kind == SymbolKind::Class;
    };
    return (parameter.bound && is_class(*parameter.bound)) ||
           std::ranges::any_of(parameter.additional_bounds, is_class);
}

// `===` or `!==` with an operand that is not a class or interface reference
// (E0597): a value has no identity. `type` is the left operand's. The fix
// writes `==` (`!=`) where that compares what `===` compared, `.equals()`
// where only it does (a float at any depth, a type parameter, or a part
// `==` does not compare), and nothing for an optional of such a type, whose
// `.equals()` cannot be written (E0592): the help says what to write.
void Lowering::reject_value_identity(const Expr& expr, const IrType& type, bool against_nil) {
    const auto written_op = expr.operator_span ? source_text(*expr.operator_span) : std::nullopt;
    const bool negated = written_op == std::optional<std::string>("!==");
    const std::string written = negated ? "!==" : "===";
    const std::string plain = negated ? "!=" : "==";
    const auto* payload = optional_payload(type);
    const auto& value = payload ? *payload : type;
    const bool parameter = has_type_parameter(value);
    // An array or a list is aliased by assignment (Collections.md), so it is
    // not "a value without identity": `===` compares class and interface
    // values only, and an array or a list is compared through `equals`.
    const bool collection = value.kind == TypeKind::List || value.kind == TypeKind::Array;
    const std::string kind = value.kind == TypeKind::List ? "a list" : "an array";
    auto error = Diagnostic(expr.operator_span.value_or(expr.span), "'" + written + "' is not defined for " +
                                                                        describe(type))
                     .with_code("E0597")
                     .label(collection ? "'" + written + "' compares class and interface values; " + kind +
                                             " is compared through 'equals', element by element"
                            : describe(type) + " is " + (parameter && value.kind == TypeKind::TypeParameter
                                                             ? "a type parameter, compared as its argument is"
                                                             : "a value and has no identity"));
    const auto replace_operator = [&](const std::string& message) {
        if (expr.operator_span)
            error.suggest(message, *expr.operator_span, plain, Applicability::MachineApplicable);
    };
    if (against_nil) {
        replace_operator("test absence with '" + plain + "'");
        throw error;
    }
    // A type parameter part is compared as its argument is; another part
    // can still be one that `==` does not compare.
    auto problem = comparison_problem(value);
    const bool exact = !parameter && !problem && !equality_differs(program_, value);
    if (exact) {
        replace_operator("compare the values with '" + plain + "'");
        throw error;
    }
    // A function value or `any` at any depth: no `equals` either (E0305 on
    // `.equals()`), so there is no comparison to offer.
    if (!parameter && !supports_value_members(program_, value)) {
        error.note((problem ? *problem + ", and " : std::string()) + describe(value) +
                   " has no 'equals', so neither '" + plain + "' nor '.equals()' compares it")
            .help("compare the parts that have '=='");
        throw error;
    }
    if (payload) {
        // `==` is no answer where it does not compare the payload (E0413).
        if (problem)
            error.note(*problem + ", so '" + plain + "' does not compare " + describe(type) + " either")
                .help("test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                      "'a.equals(b)'; a member is not read through an optional");
        else
            error.note("'" + plain + "' tests absence first and compares two present values as '==' compares " +
                       describe(value) + ", which differs from '.equals()'" +
                       (parameter ? " for some type arguments" : " for a float"))
                .help("write '" + plain + "', or test both for absence and compare the present values with "
                      "'.equals()'");
        throw error;
    }
    // `a.equals(b)`, with the operands as written: from the start of the
    // left operand to the end of the right one, taking in the parentheses
    // of an operand whose span leaves them out.
    std::optional<Span> written_span;
    std::optional<std::string> left_text;
    std::optional<std::string> right_text;
    const auto& first = expr.operands[0].span;
    const auto& second = expr.operands[1].span;
    if (expr.operator_span && first.file == expr.operator_span->file && second.file == first.file &&
        first.offset <= expr.operator_span->offset &&
        expr.operator_span->offset + expr.operator_span->length <= second.offset) {
        const auto& file = first.file;
        const auto text_of = [&](std::size_t from, std::size_t to) -> std::optional<std::string> {
            if (to < from) return std::nullopt;
            const auto span = source_span(file, from, to - from);
            return span ? source_text(*span) : std::nullopt;
        };
        const auto excess = [](std::string_view text, char open, char close) {
            int count = 0;
            for (const char c : text) count += c == open ? 1 : c == close ? -1 : 0;
            return count;
        };
        auto from = first.offset;
        auto to = second.offset + second.length;
        const auto op_end = expr.operator_span->offset + expr.operator_span->length;
        for (int guard = 0; guard < 16; ++guard) {
            const auto left = text_of(from, expr.operator_span->offset);
            if (!left || excess(*left, '(', ')') >= 0 || from == 0) break;
            const auto before = text_of(from - 1, from);
            if (!before || (*before != "(" && !std::isspace(static_cast<unsigned char>((*before)[0])))) break;
            --from;
        }
        for (int guard = 0; guard < 16; ++guard) {
            const auto right = text_of(op_end, to);
            if (!right || excess(*right, '(', ')') <= 0) break;
            const auto after = text_of(to, to + 1);
            if (!after || (*after != ")" && !std::isspace(static_cast<unsigned char>((*after)[0])))) break;
            ++to;
        }
        left_text = text_of(from, expr.operator_span->offset);
        right_text = text_of(op_end, to);
        written_span = source_span(file, from, to - from);
    }
    const bool aggregate =
        value.kind == TypeKind::Tuple || value.kind == TypeKind::Enum || value.kind == TypeKind::Record;
    error.note(parameter && class_reference(value)
                   ? "'==' and '.equals()' both call the type argument's 'equals'"
               : parameter && value.kind == TypeKind::TypeParameter
                   ? "'==' compares as '==' on the type argument does, a float by IEEE 754; '.equals()' as its "
                     "'equals' does, a float by its bits"
               : parameter ? "'==' on " + describe(value) + " depends on the type argument; '.equals()' compares as "
                             "its 'equals' does"
               : problem && aggregate ? *problem + ", so '" + plain + "' is not defined here"
               : problem ? "'" + plain + "' is not defined for " + describe(value)
                         : "'==' compares a float by IEEE 754 and '.equals()' by its bits");
    if (written_span && left_text && right_text && balanced(*left_text) && balanced(*right_text)) {
        const auto left = std::string(trimmed(*left_text));
        const auto right = std::string(trimmed(*right_text));
        const auto receiver = plain_receiver(left) ? left : "(" + left + ")";
        error.suggest(std::string("compare with '") + (negated ? "!" : "") + "a.equals(b)', as '" + written +
                          "' did",
                      *written_span, (negated ? "!" : "") + receiver + ".equals(" + right + ")",
                      Applicability::MachineApplicable);
    } else {
        error.help(std::string("compare with '") + (negated ? "!" : "") + "a.equals(b)'");
    }
    throw error;
}

// E0466 at `a == b` (`a != b`) where an operand is an owner, which `equals`
// would take a copy of: `===` (`!==`) compares the two references as
// themselves, which is what `==` meant before 0.3.1 (Types.md, Equality).
// Offered only when the error is the operand's own conversion and both
// operands are class or interface references, owners included, after their
// optional layers, so that the fixed comparison checks.
void Lowering::owner_identity_fix(const Expr& expr, Context& context, Diagnostic& error) {
    if (!expr.operator_span || (error.data() && !error.data()->suggestions.empty())) return;
    const auto same = [](const Span& a, const Span& b) {
        return a.file == b.file && a.offset == b.offset && a.length == b.length;
    };
    if (!same(error.span, expr.operands[0].span) && !same(error.span, expr.operands[1].span)) return;
    bool owner = false;
    for (const auto& operand : expr.operands) {
        if (operand.kind == ExprKind::Nil) return;
        std::optional<IrNode> lowered;
        try {
            lowered = value(operand, context);
        } catch (const Diagnostic&) {
            return;
        }
        const auto* type = &lowered->type;
        while (const auto* payload = optional_payload(*type)) type = payload;
        if (type->kind == TypeKind::TypeParameter || !class_reference(*type)) return;
        owner = owner || unique_owner(*type);
    }
    if (!owner) return;
    const bool negated = expr.text == "!=";
    const std::string identity = negated ? "!==" : "===";
    error.note("'" + expr.text + "' calls 'equals', which would take a copy of the owner as its argument; '" +
               identity + "' compares the two references as themselves, as '" + expr.text +
               "' did before 0.3.1")
        .suggest("compare identity with '" + identity + "'", *expr.operator_span, identity,
                 Applicability::MachineApplicable);
}
