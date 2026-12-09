// The character type `char` (docs/lang/Types.md, Characters): one Unicode
// scalar value, a code point in 0..0x10FFFF that is not a surrogate. Included
// by lowering.cpp after the class definition; every function here is a
// member of Lowering.
//
// A `char` is no integer: it has no arithmetic, and `as` converts it only to
// and from uint32. `c as uint32` is total. `u as char` checks the value and
// traps with the reason of Std.Core.Character, so no expression yields a
// surrogate or a value above 0x10FFFF. The converter gives a `char` one
// uint32 word, so no tier knows the type.

namespace {

// The trap reason of a value that is not a Unicode scalar value, the one
// Std.Core.Character has always used.
constexpr std::string_view not_a_scalar = "invalid argument: not a Unicode scalar value";

} // namespace

IrNode Lowering::character_cast(IrNode source, const IrType& target, const Expr& expr, Context& context) {
    const auto& span = expr.span;
    if (source.type == target) return source;
    if (source.type.kind == TypeKind::Char && target == uint32_type) {
        auto result = node(IrOp::Convert, span, target);
        result.operands.push_back(std::move(source));
        return result;
    }
    if (target.kind == TypeKind::Char && source.type == uint32_type) {
        // The value once, then a trap unless it is below U+D800 or from
        // U+E000 through U+10FFFF, then the same word as a `char`.
        auto result = node(IrOp::ScopedValue, span, target);
        const auto value = save_temporary(std::move(source), result.body, context, "$code_point");
        const auto compare = [&](std::string op, std::uint32_t bound) {
            auto constant = node(IrOp::Integer, span, uint32_type);
            constant.text = std::to_string(bound);
            auto test = node(IrOp::Binary, span, bool_type);
            test.text = std::move(op);
            test.operands = {value, std::move(constant)};
            return test;
        };
        const auto either = [&](std::string op, IrNode left, IrNode right) {
            auto test = node(IrOp::ShortCircuit, span, bool_type);
            test.text = std::move(op);
            test.operands.push_back(std::move(left));
            test.body.push_back(std::move(right));
            return test;
        };
        // Not a scalar: above U+10FFFF, or from U+D800 through U+DFFF.
        auto invalid = either("||", compare(">", 0x10FFFF),
                              either("&&", compare(">=", 0xD800), compare("<=", 0xDFFF)));
        auto trap = node(IrOp::TrapMessage, span);
        auto reason = node(IrOp::String, span, string_type);
        reason.text = std::string(not_a_scalar);
        trap.operands.push_back(std::move(reason));
        auto check = node(IrOp::Branch, span);
        check.operands.push_back(std::move(invalid));
        check.body.push_back(std::move(trap));
        result.body.push_back(std::move(check));
        auto converted = node(IrOp::Convert, span, target);
        converted.operands.push_back(value);
        result.body.push_back(std::move(converted));
        return result;
    }
    // Every other conversion names the one that exists.
    const bool from_char = source.type.kind == TypeKind::Char;
    auto error = Diagnostic(span, "cannot convert " + describe(source.type) + " to " + describe(target))
        .with_code("E0415")
        .note("a char converts to and from uint32 only: 'c as uint32' gives its code point, and 'u as char' "
              "checks that a uint32 is a Unicode scalar value");
    if (from_char && target.kind == TypeKind::String)
        error.help("write 'c.to_string()' for the text of one character");
    else if (from_char && target.kind == TypeKind::Integer)
        error.help("convert the code point: '(c as uint32) as " + describe(target) + "'");
    else if (!from_char && source.type.kind == TypeKind::Integer)
        error.help("convert to uint32 first: '(value as uint32) as char'");
    throw error;
}

// The retired class Std.Core.Character.Character (E0587). A character is a
// `char`: the class's name is `char`, `new Character(v)` is `v as char`, and
// its field `c.code_point` is `c as uint32`. Each site is reported as a
// retired form (report_retired_form) with that fix, and lowers as the fix
// does, so that one run reports every site.

namespace {

// The text at `span`, or nothing when it is not the source as written.
std::optional<std::string> written_text(const Span& span) {
    if (span.file.empty() || span.length == 0) return std::nullopt;
    return source_text(span);
}

// The first byte after `span` that is not a space, or 0.
char next_byte(const Span& span) {
    for (std::size_t width = 16; width > 0; width /= 2) {
        Span after = span;
        after.offset = span.offset + span.length;
        after.length = width;
        if (const auto text = source_text(after)) {
            for (const char c : *text)
                if (c != ' ' && c != '\t') return c;
            return 0;
        }
    }
    return 0;
}

// Whether `expr` may stand before `as` without parentheses.
bool simple_operand(const Expr& expr) {
    return expr.grouped || expr.kind == ExprKind::Name || expr.kind == ExprKind::Integer ||
           expr.kind == ExprKind::Member || expr.kind == ExprKind::Call || expr.kind == ExprKind::Index;
}

Diagnostic retired_character_error(const Span& span, const std::string& message) {
    return Diagnostic(span, message).with_code("E0587")
        .note("Std.Core.Character's class is retired: a character is the built-in type 'char', whose companion "
              "is Std.Core.Character");
}

} // namespace

SymbolId Lowering::retired_character(SymbolId companion, const Span& span, const std::string& written) {
    if (retired_character_ == no_symbol) {
        retired_character_ = add(SymbolKind::Alias, "Character", symbol(companion).span, companion);
        symbol(retired_character_).type = char_type;
    }
    if (quiet_retired_character_) return retired_character_;
    auto error = retired_character_error(span, "the class Character is retired; write 'char'");
    // The written name, `Character.Character` or `character.Character`, is
    // replaced; a span that holds more (type arguments, a suffix) gets the
    // part that is the name.
    const auto text = written_text(span);
    Span name = span;
    if (!written.empty()) name.length = written.size();
    if (text && text->starts_with(written.empty() ? *text : written) && name.length <= span.length) {
        error.label("write char").suggest("write char", name, "char", Applicability::MachineApplicable);
    } else {
        error.label("a character is a char").help("write 'char' for the type");
    }
    report_retired_form(std::move(error));
    return retired_character_;
}

bool Lowering::names_retired_character(const TypeSyntax& syntax, const Context& context) {
    if (syntax.anonymous || !syntax.arguments.empty() || !syntax.collections.empty() || syntax.reference ||
        syntax.name.starts_with('[') || primitive(syntax.name))
        return false;
    const auto quiet = std::exchange(quiet_retired_character_, true);
    SymbolId id = no_symbol;
    try {
        const SpeculativeDiagnostics speculative;
        id = qualified(syntax.name, syntax.span, context, true);
    } catch (const Diagnostic&) {
    }
    quiet_retired_character_ = quiet;
    return id != no_symbol && (id == retired_character_ || retired_character_aliases_.contains(id));
}

IrNode Lowering::retired_character_new(const Expr& expr, Context& context) {
    auto error = retired_character_error(expr.span, "the class Character is retired; convert with 'as char'");
    const bool one = expr.operands.size() == 1 && expr.labels.empty();
    const auto argument = one ? written_text(expr.operands.front().span) : std::nullopt;
    if (argument) {
        auto fix = simple_operand(expr.operands.front()) ? *argument : "(" + *argument + ")";
        fix += " as char";
        // `as` binds looser than what may follow the expression.
        const auto after = next_byte(expr.span);
        if (after == '.' || after == '[' || after == '(' || after == '?') fix = "(" + fix + ")";
        error.label("write " + fix).suggest("convert the code point", expr.span, fix,
                                           Applicability::MachineApplicable);
    } else {
        error.label("a character is a char").help("write 'v as char' for the character of a uint32 'v'");
    }
    report_retired_form(std::move(error));
    if (!one) {
        auto zero = node(IrOp::Integer, expr.span, char_type);
        zero.text = "0";
        return zero;
    }
    return character_cast(value(expr.operands.front(), context, &uint32_type), char_type, expr, context);
}

IrNode Lowering::retired_code_point(const Expr& expr, IrNode receiver) {
    auto error = retired_character_error(expr.span, "a char has no field 'code_point'; convert with 'as uint32'");
    const auto& operand = expr.operands.front();
    if (const auto text = written_text(operand.span)) {
        const auto fix = "(" + (simple_operand(operand) ? *text : "(" + *text + ")") + " as uint32)";
        error.label("write " + fix).suggest("convert to the code point", expr.span, fix,
                                           Applicability::MachineApplicable);
    } else {
        error.label("a char is its code point").help("write '(c as uint32)'");
    }
    report_retired_form(std::move(error));
    auto result = node(IrOp::Convert, expr.span, uint32_type);
    result.operands.push_back(std::move(receiver));
    return result;
}
