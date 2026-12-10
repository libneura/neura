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

// Whether a fix that writes `expr` with `as` stays under the syntax's
// nesting limit (E0809): the parser notes it on the primary expression that
// begins a chain of members, indexes and calls.
bool conversion_fits(const Expr& expr) {
    const Expr* primary = &expr;
    while ((primary->kind == ExprKind::Member || primary->kind == ExprKind::Index || primary->kind == ExprKind::Call) &&
           !primary->operands.empty())
        primary = &primary->operands.front();
    return primary->conversion_fits;
}

// The levels that a fix written with `as` may lower deeper than the code it
// replaces, kept free below lowering's nesting limit (E0810).
constexpr std::size_t conversion_margin = 8;

constexpr const char* syntax_depth_reason =
    "written with 'as', it would nest deeper than the syntax allows (E0809); give part of the expression a name "
    "with 'let' first";
constexpr const char* lowering_depth_reason =
    "written with 'as', it would lower deeper than the compiler allows (E0810); give part of the code a name with "
    "'let' or move it into a function first";

// Whether `?.` follows `span`.
bool optional_access_after(const Span& span) {
    Span after = span;
    after.offset = span.offset + span.length;
    for (std::size_t width = 16; width > 0; width /= 2) {
        after.length = width;
        if (auto text = source_text(after)) {
            const auto start = text->find_first_not_of(" \t");
            return start != std::string::npos && text->compare(start, 2, "?.") == 0;
        }
    }
    return false;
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

namespace {

std::string site_key(const Span& span) {
    return span.file + '\x1f' + std::to_string(span.offset);
}

// The site reported without its fix: the rewrite would not compile.
void without_fix(Diagnostic& error, const std::string& reason) {
    error.edit().suggestions.clear();
    error.edit().helps.clear();
    error.label("no fix: the rewrite would not compile").help(reason);
}

} // namespace

void Lowering::decline_retired_character(const Span& site, const std::string& reason) {
    const auto [found, added] = retired_character_declined_.try_emplace(site_key(site), reason);
    if (!added) return;
    if (auto* sink = DiagnosticSink::current()) {
        sink->amend([&](Diagnostic& entry) {
            if (entry.code() == "E0587" && site_key(entry.span) == found->first) without_fix(entry, reason);
        });
    }
}

void Lowering::decline_retired_binding(const IrNode& value, const std::string& reason) {
    if ((value.op != IrOp::Load && value.op != IrOp::Field && value.op != IrOp::Reference) ||
        value.symbol == no_symbol)
        return;
    if (const auto found = retired_character_bindings_.find(value.symbol); found != retired_character_bindings_.end())
        decline_retired_character(found->second, reason);
}

std::optional<Span> Lowering::retired_character_since(std::size_t sites) const {
    if (retired_character_sites_.size() <= sites) return std::nullopt;
    return retired_character_sites_.back();
}

SymbolId Lowering::retired_character(SymbolId companion, const Span& span, const std::string& written) {
    if (retired_character_ == no_symbol) {
        retired_character_ = add(SymbolKind::Alias, "Character", symbol(companion).span, companion);
        symbol(retired_character_).type = char_type;
    }
    if (quiet_retired_character_) return retired_character_;
    retired_character_sites_.push_back(span);
    if (!retired_character_reason_.empty()) retired_character_declined_.try_emplace(site_key(span), retired_character_reason_);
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
    if (const auto declined = retired_character_declined_.find(site_key(span));
        declined != retired_character_declined_.end())
        without_fix(error, declined->second);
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
    // One argument, named or not (the class's constructor took `value`).
    // Its fix depends on its type, so it is reported once the argument is
    // lowered (report_retired_form): an argument that fails reports no fix.
    const bool one = expr.operands.size() == 1;
    if (!one) {
        error.label("a character is a char").help("write 'v as char' for the character of a uint32 'v'");
        report_retired_form(std::move(error));
        auto zero = node(IrOp::Integer, expr.span, char_type);
        zero.text = "0";
        return zero;
    }
    const auto& operand = expr.operands.front();
    const bool literal = integer_literal_expression(operand);
    auto source = value(operand, context, literal ? &uint32_type : nullptr);
    const auto argument = written_text(operand.span);
    if (argument && source.type == uint32_type) {
        auto fix = simple_operand(operand) ? *argument : "(" + *argument + ")";
        fix += " as char";
        // `as` binds looser than what may follow the expression.
        const auto after = next_byte(expr.span);
        if (after == '.' || after == '[' || after == '(' || after == '?') fix = "(" + fix + ")";
        error.label("write " + fix).suggest("convert the code point", expr.span, fix,
                                           Applicability::MachineApplicable);
        if (after == '?' && optional_access_after(expr.span))
            without_fix(error, "a char is never absent; read the member with '.'");
        else if (const auto rejected = literal ? literal_conversion_error(operand, source, char_type) : std::nullopt)
            without_fix(error, std::string(rejected->what()) + ", so '" + fix + "' would not build (E0424)");
        else if (!conversion_fits(expr))
            without_fix(error, syntax_depth_reason);
        else if (nesting_ + conversion_margin > limits::lowering_nesting)
            without_fix(error, lowering_depth_reason);
    } else if (argument) {
        without_fix(error, "the argument is " + describe(source.type) + ", and a char converts from uint32 only; "
                           "the class took a uint32 too");
    } else {
        error.label("a character is a char").help("write 'v as char' for the character of a uint32 'v'");
    }
    report_retired_form(std::move(error));
    return character_cast(std::move(source), char_type, expr, context);
}

IrNode Lowering::retired_code_point(const Expr& expr, IrNode receiver) {
    auto error = retired_character_error(expr.span, "a char has no field 'code_point'; convert with 'as uint32'");
    const auto& operand = expr.operands.front();
    if (assigning_code_point_) {
        without_fix(error, "a char does not change: assign the binding a new char, as 'c = v as char'");
    } else if (!conversion_fits(expr)) {
        without_fix(error, syntax_depth_reason);
    } else if (nesting_ + conversion_margin > limits::lowering_nesting) {
        without_fix(error, lowering_depth_reason);
    } else if (const auto text = written_text(operand.span)) {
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

void Lowering::decline_deep_conversions(std::size_t first_body) {
    auto* sink = DiagnosticSink::current();
    if (!sink || retired_character_ == no_symbol) return;
    std::map<std::pair<std::string, std::size_t>, std::size_t> deep;
    for (std::size_t i = first_body; i < program_.bodies.size(); ++i) {
        const auto& code = program_.bodies[i].instructions;
        if (!deeper_than(code, limits::lowering_nesting - conversion_margin)) continue;
        for (const auto* node : all_deeper_than(code, limits::lowering_nesting - conversion_margin))
            deep.emplace(std::pair{node->span.file, node->span.offset}, node->span.offset + node->span.length);
    }
    if (deep.empty()) return;
    sink->amend([&](Diagnostic& entry) {
        if (entry.code() != "E0587" || !entry.data() || entry.data()->suggestions.empty()) return;
        auto holder = deep.upper_bound({entry.span.file, entry.span.offset});
        if (holder == deep.begin()) return;
        --holder;
        if (holder->first.first == entry.span.file && entry.span.offset < holder->second)
            without_fix(entry, lowering_depth_reason);
    });
}

void Lowering::retired_character_import(const Declaration& decl, const Declaration::ImportItem& item) {
    auto error = retired_character_error(item.name_span, "the class Character is retired; Std.Core.Character "
                                                         "exports no 'Character'");
    const auto end = [](const Declaration::ImportItem& listed) {
        const auto& last = listed.alias.empty() || listed.alias_span.length == 0 ? listed.name_span : listed.alias_span;
        return last.offset + last.length;
    };
    const auto& items = decl.import_items;
    const auto index = static_cast<std::size_t>(&item - items.data());
    Span removed = item.name_span;
    std::string what = "remove it from the list";
    if (index + 1 < items.size()) {
        removed.length = items[index + 1].name_span.offset - item.name_span.offset;
    } else if (index > 0) {
        removed.offset = end(items[index - 1]);
        removed.length = end(item) - removed.offset;
    } else {
        // The only name: the whole import goes, with its line's end.
        removed = decl.span;
        Span after = decl.span;
        after.offset += after.length;
        after.length = 1;
        if (source_text(after) == "\n") removed.length += 1;
        what = "remove the import";
    }
    if (removed.file == item.name_span.file && written_text(removed))
        error.label("write char where the name is used").suggest(what, removed, "", Applicability::MachineApplicable);
    else
        error.label("a character is a char").help("remove the name, and write 'char' where it is used");
    report_retired_form(std::move(error));
}
