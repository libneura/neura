// Optional access `?.`, coalescing `??` and the postfix `?` that returns an
// error (docs/design/Matching030.md). Included by lowering.cpp after the
// class definition; every function here is a member of Lowering.
//
// `Std.Core.Optional`, `Std.Core.Unit` and `Std.Core.Result` are resolved
// from the trusted library by path, so a file needs no import to use the
// operators.

// The message of E0592's `?.` fix, by which the enclosing expressions find it.
constexpr std::string_view optional_access_fix = "read it only when present, giving an optional";
constexpr std::string_view optional_unwrap_fix = "unwrap it, which traps when it is absent";

// The enum `name` of the library module `module` in the file `path`.
SymbolId Lowering::library_enum(std::string_view path, std::string_view module, std::string_view name,
                                const Span& span, const Context& context) {
    const auto found = library_module(path, module, span, context,
                                      "the operator needs Std.Core." + std::string(module));
    const auto result = own_member(found, name);
    if (result == no_symbol || symbol(result).kind != SymbolKind::Enum)
        throw Diagnostic(span, "Std.Core." + std::string(module) + " must export its " + std::string(name) + " enum")
            .with_code("E0899");
    resolve(result);
    return result;
}

SymbolId Lowering::library_variant(SymbolId enumeration, std::string_view name, const Span& span) const {
    const auto result = own_member(enumeration, name);
    if (result == no_symbol || symbol(result).kind != SymbolKind::Variant)
        throw Diagnostic(span, "Std.Core." + symbol(enumeration).name + " must declare the variant " + std::string(name))
            .with_code("E0899");
    return result;
}

// Whether `type` is the library's Optional or Result, or an overlay of it.
bool Lowering::library_enum_type(const IrType& type, std::string_view path, std::string_view module) const {
    if (type.kind != TypeKind::Enum || type.symbol == no_symbol) return false;
    const auto file = library_files_.find(path);
    if (file == library_files_.end()) return false;
    const auto found = own_member(file->second, module);
    return found != no_symbol && own_member(found, module) == type.symbol;
}

IrType Lowering::generic_enum(SymbolId enumeration, const IrType& argument) const {
    const auto& item = symbol(enumeration);
    if (item.generics.size() != 1) return item.type;
    return substitute(item.type, Substitution{{item.generics.front(), argument}});
}

// `T?` (docs/lang/Types.md, Optional types) is the library's Optional<T>,
// so `Optional<C>` and `C?` are one type, and `T??` is Optional<Optional<T>>.
// The payload takes the checks of any type argument.
IrType Lowering::optional_type(IrType payload, const Span& span, const Context& context) {
    if (payload.kind == TypeKind::Void)
        throw Diagnostic(span, "void has no optional type").with_code("E0416");
    if (is_primitive_reference(payload))
        throw Diagnostic(span, "a primitive reference has no optional type").with_code("E0428");
    if (scope_bound(payload))
        throw Diagnostic(span, "a value of type " + describe(payload) +
                               " cannot leave its scope: it has no optional type").with_code("E0605");
    const auto optional = library_enum("std/core/optional.nra", "Optional", "Optional", span, context);
    return generic_enum(optional, payload);
}

// The payload type of an optional type `T?`, or null for any other type.
const IrType* Lowering::optional_payload(const IrType& type) const {
    if (!library_enum_type(type, "std/core/optional.nra", "Optional") || type.arguments.size() != 1) return nullptr;
    return &type.arguments.front();
}

// Whether the lowered `value` of the type `type` is the absent value of the
// library optional: `nil` or that enum's own None, never a user enum's None
// variant nor a variant of a user enum named Optional. field.default's bool
// is false for such a declared value (FieldInfo.default_not_nil).
bool Lowering::absent_default(const IrNode& value, const IrType& type) const {
    if (!optional_payload(type) || !value.operands.empty()) return false;
    if (value.op == IrOp::Nil) return true;
    return (value.op == IrOp::EnumConstruct || value.op == IrOp::Reference) && value.symbol != no_symbol &&
           value.symbol == own_member(type.symbol, "None") && symbol(value.symbol).kind == SymbolKind::Variant;
}

// `nil` where the optional type `optional` is expected: its absent value.
IrNode Lowering::absent_value(const IrType& optional, const Span& span) {
    const auto none = library_variant(optional.symbol, "None", span);
    return variant_value(none, optional, std::nullopt, span);
}

// A value of the payload type where its optional is expected: one layer.
IrNode Lowering::lift(IrNode value, const IrType& optional, const Span& span) {
    const auto some = library_variant(optional.symbol, "Some", span);
    return variant_value(some, optional, std::move(value), span);
}

// Where `T?` is expected (docs/lang/Types.md, Optional types), a `T` is
// lifted into exactly one layer, and a `D?` where `B?` is expected, with `D`
// a subclass of `B`, keeps its absence and upcasts a present value. Any
// other value is returned unchanged for the caller's type check.
IrNode Lowering::fit_optional(IrNode value, const IrType& expected_type, const Span& span, Context& context) {
    // A copy: `expected_type` may name a symbol's type, and the hidden locals
    // made below add symbols, which moves the table.
    const IrType expected = expected_type;
    const auto* payload = optional_payload(expected);
    if (!payload || value.type == expected) return value;
    // Where `any?` is expected (Types.md, Optional types): a value is
    // packed and lifted, and an optional `C?` or `V?` keeps its absence and
    // packs a present payload. `C??` stays as it is for the caller's type
    // check, since its two layers would become one.
    if (payload->kind == TypeKind::Any && value.type.kind != TypeKind::Any) {
        const auto* inner = optional_payload(value.type);
        if (!inner) return lift(pack_any(std::move(value), span), expected, span);
        if (optional_payload(*inner) || inner->kind == TypeKind::Any) return value;
        const auto actual = value.type;
        const auto saved = hidden_local("$optional", actual, span, context);
        auto load = node(IrOp::Load, span, actual);
        load.symbol = saved;
        auto project = node(IrOp::EnumProject, span, *inner);
        project.symbol = library_variant(actual.symbol, "Some", span);
        project.text = "0";
        project.operands.push_back(load);
        auto select = node(IrOp::SelectValue, span, expected);
        select.operands.push_back(presence_test(load, span, true));
        select.body.push_back(absent_value(expected, span));
        select.alternative.push_back(lift(pack_any(std::move(project), span), expected, span));
        auto scoped = node(IrOp::ScopedValue, span, expected);
        auto save = node(IrOp::Initialize, span);
        save.symbol = saved;
        save.operands.push_back(std::move(value));
        scoped.body.push_back(std::move(save));
        scoped.body.push_back(std::move(select));
        return scoped;
    }
    // A `T?` where `T??` is expected gains its one layer.
    if (value.type == *payload) return lift(std::move(value), expected, span);
    if (const auto* inner = optional_payload(value.type)) {
        if (*inner == *payload || !assignable(*inner, *payload) || optional_payload(*payload) ||
            optional_payload(*inner))
            return value;
        // B? from D?: a present value is upcast, an absent one stays absent.
        const auto actual = value.type;
        const auto saved = hidden_local("$optional", actual, span, context);
        auto load = node(IrOp::Load, span, actual);
        load.symbol = saved;
        auto project = node(IrOp::EnumProject, span, *inner);
        project.symbol = library_variant(actual.symbol, "Some", span);
        project.text = "0";
        project.operands.push_back(load);
        auto select = node(IrOp::SelectValue, span, expected);
        select.operands.push_back(presence_test(load, span, true));
        select.body.push_back(absent_value(expected, span));
        select.alternative.push_back(lift(std::move(project), expected, span));
        auto scoped = node(IrOp::ScopedValue, span, expected);
        auto save = node(IrOp::Initialize, span);
        save.symbol = saved;
        save.operands.push_back(std::move(value));
        scoped.body.push_back(std::move(save));
        scoped.body.push_back(std::move(select));
        return scoped;
    }
    if (!assignable(value.type, *payload)) return value;
    return lift(std::move(value), expected, span);
}

// Why a test does not narrow `operand`, the receiver of an E0592 that
// `receiver` reads (Types.md, Narrowing).
std::string Lowering::unnarrowed_reason(const Expr& operand, const IrNode& receiver) const {
    const auto text = source_text(operand.span).value_or(std::string("it"));
    if (operand.kind == ExprKind::OptionalMember)
        return "a test does not narrow the result of '?.', which is read again where it is written";
    if (operand.kind == ExprKind::Call)
        return "a test does not narrow the result of a call, since each call can return a different value";
    if (operand.kind == ExprKind::Index)
        return "a test does not narrow an element, which another reference to the collection can change";
    if (receiver.op == IrOp::Field && receiver.symbol != no_symbol) {
        if (!symbol(receiver.symbol).constant)
            return "a test does not narrow a 'let' field, which any call can change";
        if (operand.kind == ExprKind::Member && !operand.operands.empty())
            if (const auto path = source_text(operand.operands.front().span))
                return "a test does not narrow " + text + ", since it is read through " + *path +
                       ", which a test does not narrow";
    }
    if (operand.kind == ExprKind::Member && (receiver.op == IrOp::VirtualCall || receiver.op == IrOp::Call))
        return "a test does not narrow a property with a getter, which runs again at each read";
    if (receiver.op == IrOp::Load && receiver.symbol != no_symbol && symbol(receiver.symbol).kind == SymbolKind::Global &&
        !symbol(receiver.symbol).constant)
        return "a test does not narrow a 'let' global, which any call can change";
    return "a test does not narrow " + text + " here";
}

// Whether `type`, written as describe() writes it, names `type` where
// `context` stands: a primitive, or a class or interface whose name and
// type arguments each find themselves there.
bool Lowering::nameable_type(const IrType& type, const Context& context, const Span& span) {
    switch (type.kind) {
    case TypeKind::Bool:
    case TypeKind::String:
    case TypeKind::Integer:
    case TypeKind::Float:
        return type.arguments.empty();
    case TypeKind::Object:
        if (type.symbol == no_symbol) return false;
        try {
            if (find_unrecorded(type.name, context, span) != type.symbol) return false;
        } catch (const Diagnostic&) {
            return false;
        }
        return std::ranges::all_of(type.arguments, [&](const IrType& argument) {
            return nameable_type(argument, context, span);
        });
    default:
        return false;
    }
}

// `x.m` and `x.m()` on `x: T?` (E0592): a member of an optional is read
// through `?.`, after a test that proves it present, or after `as T`, which
// traps when it is absent. Each is offered; none is applied by `--fix`,
// since which one keeps the program's meaning is the author's choice. The
// help chooses from what `receiver`, the read of `x`, is: a test is offered
// for a place a test narrows (stable_place); any other receiver is bound to
// a local first, or in a field initializer to an earlier `last` field, and
// the reason a test does not narrow it is given, unless its payload is an
// owner, which cannot be copied out of a place (E0461). `target`: whether
// the member is assigned to, where `?.` cannot stand (E0233). The enclosing
// expressions extend or withdraw the `?.` fix as the error passes them
// (extend_optional_chain); where it is withdrawn because the result would
// be optional, a help says so.
Diagnostic Lowering::member_through_optional(const Expr& member, const IrType& optional, const IrNode& receiver,
                                            bool target, const Context& context) {
    const auto& operand = member.operands.front();
    const auto& payload = optional.arguments.front();
    auto error = Diagnostic(member.span, "a member read or call through an optional").with_code("E0592")
        .label(operand.span, "this has type " + describe(optional) + ", which may be absent");
    const auto written = source_text(operand.span);
    const auto named = describe(payload);
    // Whether `x`, the receiver, is a binding that the enclosing lambda or
    // generator captured: a test outside it does not narrow the copy.
    const auto captured = [&] {
        for (const auto* at = &receiver; at; at = at->operands.empty() ? nullptr : &at->operands.front()) {
            if (at->op == IrOp::Field && at->symbol != no_symbol && symbol(at->symbol).kind == SymbolKind::Field &&
                symbol(at->symbol).name.starts_with("$capture"))
                return true;
            if (at->op != IrOp::Field && at->op != IrOp::EnumProject) return false;
        }
        return false;
    }();
    // Whether the `&` of an argument or initializer marks this member's
    // path (`&p.x`), which is a place in the optional's record (E0402).
    const bool borrowed = [&] {
        for (const auto* at = lowering_mark_; at; at = at->operands.empty() ? nullptr : &at->operands.front()) {
            if (at == &member) return true;
            if (at->kind != ExprKind::Member && at->kind != ExprKind::Index) return false;
        }
        return false;
    }();
    // How a replacement of the whole optional reaches its place: a local or
    // a parameter is assigned by name; a `let` field, a `let` global and an
    // element are read into a local first, since a test does not narrow them.
    const bool assigned_by_name = !captured && receiver.op == IrOp::Load && receiver.symbol != no_symbol &&
                                  receiver.operands.empty() && !symbol(receiver.symbol).constant &&
                                  (symbol(receiver.symbol).kind == SymbolKind::Local ||
                                   symbol(receiver.symbol).kind == SymbolKind::Parameter);
    const bool assigned_by_copy = !captured && !assigned_by_name &&
                                  ((receiver.op == IrOp::Field && receiver.symbol != no_symbol &&
                                    !symbol(receiver.symbol).constant) ||
                                   (receiver.op == IrOp::Load && receiver.symbol != no_symbol &&
                                    receiver.operands.empty() && symbol(receiver.symbol).kind == SymbolKind::Global &&
                                    !symbol(receiver.symbol).constant) ||
                                   receiver.op == IrOp::Index);
    const auto shown = written.value_or("x");
    // A `mut` method of the record changes it in place, as a component
    // assigned or borrowed does.
    const bool mutating = !target && !borrowed && payload.kind == TypeKind::Record && payload.symbol != no_symbol &&
                          [&] {
                              const auto method = own_member(payload.symbol, member.text);
                              return method != no_symbol && mut_method(method);
                          }();
    if ((target || borrowed || mutating) && payload.kind == TypeKind::Record) {
        // A test narrows a read, which is a copy of the record: an assignment
        // to a component, a borrow of one or a `mut` call reaches the
        // optional itself, which has no place for the payload.
        const auto what = target ? "assignable" : borrowed ? "borrowable" : "callable";
        const auto reason = target ? "an assignment to a component writes into the optional itself"
                            : borrowed ? "a borrow of a component reaches the optional itself"
                                       : "a 'mut' method changes the optional itself";
        if (target && assigned_by_name)
            error.help("a test does not make this " + std::string(what) + ": it narrows reads of " + shown + ", and " + reason +
                       "; replace the record instead, as in 'if (" + shown + " != nil) { " + shown + " = with(" +
                       shown + ") { " + member.text + ": ... }; }'");
        else if (target && assigned_by_copy)
            error.help("a test does not make this " + std::string(what) + ": it does not narrow " + shown + ", and " + reason +
                       "; read it into a local and replace the record from that, as in 'const value = " + shown +
                       "; if (value != nil) { " + shown + " = with(value) { " + member.text + ": ... }; }'");
        else if (assigned_by_name)
            error.help("a test does not make this " + std::string(what) + ": it narrows reads of " + shown + ", and " + reason +
                       "; " + (mutating ? "call it on a copy" : "borrow a copy") + " and assign it back, as in 'if (" + shown + " != nil) { let copy = " + shown +
                       "; ...; " + shown + " = copy; }'");
        else if (assigned_by_copy)
            error.help("a test does not make this " + std::string(what) + ": it does not narrow " + shown + ", and " + reason +
                       "; read it into a local, " + (mutating ? "call it on a copy" : "borrow a copy") + " and assign it back, as in 'const value = " + shown +
                       "; if (value != nil) { let copy = value; ...; " + shown + " = copy; }'");
    } else if (captured && !target) {
        // Inside a lambda a captured binding is narrowed by a test inside it
        // only (Types.md, Narrowing); a copy of the tested payload made
        // before the lambda is captured as a value that is never absent.
        if (unique_owner(payload))
            error.help("a test outside a lambda or generator does not narrow what it captures: test it inside, as in 'if (" +
                       shown + " != nil) { ... }'");
        else
            error.help("a test outside a lambda or generator does not narrow what it captures: test it inside, as in "
                       "'if (" + shown + " != nil) { ... }', or capture a copy made under the test, as in 'const "
                       "kept = " + shown + ";'");
    } else if (stable_place(receiver, true)) {
        const bool vowel = !named.empty() &&
                           std::string_view("aeio").find(static_cast<char>(std::tolower(static_cast<unsigned char>(
                               named.front())))) != std::string_view::npos;
        error.help("test it first: inside 'if (" + written.value_or("x") + " != nil) { ... }' it is " +
                   (vowel ? "an " : "a ") + named);
    } else if (!unique_owner(payload) || operand.kind == ExprKind::Call) {
        // An owner read from a place cannot be copied out of it (E0461); a
        // call's result is the caller's to move.
        const auto reason = unnarrowed_reason(operand, receiver);
        if (context.initializer != no_symbol && !context.closure && symbol(context.initializer).kind == SymbolKind::Field)
            // A field initializer has no locals; an earlier `last` field is
            // narrowed there as a local is in a body.
            error.help("give it to a 'last' field before this one and test that: " + reason + " ('last value = " +
                       written.value_or("x") + ";')");
        else
            error.help("bind it to a local and test that: " + reason + " ('const value = " + written.value_or("x") +
                       ";')");
    }
    optional_chain_ = nullptr;
    optional_chain_fits_ = false;
    optional_chain_note_ = false;
    if (const auto dot = member_dot(member)) {
        optional_chain_ = &member;
        if (!target && !borrowed && !mutating) {
            error.suggest(std::string(optional_access_fix), *dot, "?.", Applicability::MaybeIncorrect);
            optional_chain_note_ = operand.kind == ExprKind::Member || operand.kind == ExprKind::OptionalMember;
        }
        // A postfix operand is wrapped as it stands; any other one could
        // bind differently around `as`.
        const bool postfix = operand.kind == ExprKind::Name || operand.kind == ExprKind::Member ||
                             operand.kind == ExprKind::Index || operand.kind == ExprKind::Call ||
                             operand.kind == ExprKind::OptionalMember;
        const auto open = source_span(member.span.file, operand.span.offset, 0);
        const auto close = source_span(member.span.file, operand.span.offset + operand.span.length, 0);
        // `as` names the payload as written here.
        if (postfix && written && open && close && nameable_type(payload, context, member.span))
            error.suggest(std::string(optional_unwrap_fix), {{*open, "("}, {*close, " as " + named + ")"}},
                          Applicability::MaybeIncorrect);
    }
    return error;
}

// The `.` of `receiver.member` as written, or nothing when the source does
// not show it there.
std::optional<Span> Lowering::member_dot(const Expr& member) const {
    const auto end = member.span.offset + member.span.length;
    const auto dot = end >= member.text.size() + 1 ? end - member.text.size() - 1 : member.span.offset;
    const auto text = source_text(member.span);
    if (!text || dot < member.span.offset || dot - member.span.offset >= text->size() ||
        (*text)[dot - member.span.offset] != '.')
        return std::nullopt;
    return source_span(member.span.file, dot, 1);
}

// The fixes of E0592 depend on what encloses `x.m`. As the error leaves
// each enclosing expression of the postfix chain that begins with `x.m`,
// that expression adjusts them. The `?.` fix gives an optional, so a further
// `.n` or `.n(...)` becomes `?.n` too (`x.m.n()` is offered as `x?.m?.n()`);
// an index (`x.m[0]`, which has no optional form) or an assignment to the
// chain withdraws it, and so does any other expression that has the chain
// as an operand, such as an argument, a cast or an operator other than an
// equality or `??`, unless the type expected of the chain is optional. The
// unwrap fix gives a value that is never absent, so the left operand of `??`
// withdraws it. `optional_chain_` is the outermost expression of the chain
// so far, and `optional_chain_fits_` whether an optional was expected there.
void Lowering::extend_optional_chain(const Expr& expr, const IrType* expected, Diagnostic& error) {
    const auto drop = [&](std::string_view message) {
        if (!error.data()) return;
        std::erase_if(error.edit().suggestions, [&](const auto& item) { return item.message == message; });
    };

    const auto access = [&]() -> DiagnosticSuggestion* {
        if (!error.data()) return nullptr;
        auto& suggestions = error.edit().suggestions;
        const auto found = std::ranges::find_if(suggestions, [](const auto& item) { return item.message == optional_access_fix; });
        return found == suggestions.end() ? nullptr : &*found;
    };
    // `member`, whose receiver is the chain, continues it as `expr`.
    const auto extend = [&](const Expr& member) {
        optional_chain_ = &expr;
        if (!access()) return;
        const auto dot = member_dot(member);
        if (!dot || &member == place_expr_) return drop(optional_access_fix);
        access()->edits.push_back({*dot, "?."});
    };
    const auto* first = expr.operands.empty() ? nullptr : &expr.operands.front();
    if (first && first == optional_chain_ &&
        (expr.kind == ExprKind::Member || expr.kind == ExprKind::Call || expr.kind == ExprKind::Index)) {
        if (expr.kind == ExprKind::Member) extend(expr);
        else optional_chain_ = &expr;
        if (expr.kind == ExprKind::Index) drop(optional_access_fix);
    } else if (first && expr.kind == ExprKind::Call && first->kind == ExprKind::Member && !first->operands.empty() &&
               &first->operands.front() == optional_chain_) {
        extend(*first);
    } else if (expr.kind == ExprKind::Coalesce && first == optional_chain_) {
        drop(optional_unwrap_fix);
        optional_chain_ = nullptr;
        return;
    } else if (expr.kind == ExprKind::Binary && optional_chain_ != &expr &&
               (expr.text == "==" || expr.text == "!=" || expr.text == "===" || expr.text == "!==")) {
        optional_chain_ = nullptr;
        return;
    } else if (optional_chain_ != &expr) {
        for (const auto& operand : expr.operands) optional_chain_operand(operand, error);
        optional_chain_ = nullptr;
        return;
    }
    // `expr` is now the chain: what is expected of it decides.
    optional_chain_fits_ = expected && optional_payload(*expected);
    if (expected && !optional_chain_fits_) withdraw_optional_access(error);
}

// Withdraws the `?.` fix of an E0592 where the chain, which `?.` would make
// optional, stands where a value that is not optional is expected, and
// says so when the receiver is itself a member read, which `?.` continues.
void Lowering::withdraw_optional_access(Diagnostic& error) {
    if (!error.data()) return;
    const auto removed = std::erase_if(error.edit().suggestions,
                                       [](const auto& item) { return item.message == optional_access_fix; });
    if (removed && optional_chain_note_)
        error.help("'?.' in place of '.' would read it only when present, but the result becomes optional, which "
                   "is not what is expected here: give a value for absence after it with '?" "?'");
    optional_chain_note_ = false;
}

// `operand`, when it is the chain, stands where its parent takes it as a
// value: `?.` stays only if an optional was expected of it.
void Lowering::optional_chain_operand(const Expr& operand, Diagnostic& error) {
    if (&operand != optional_chain_) return;
    if (!optional_chain_fits_) withdraw_optional_access(error);
    optional_chain_ = nullptr;
}

// Whether an optional value is absent (or, with `absent` false, present).
IrNode Lowering::presence_test(IrNode optional, const Span& span, bool absent) {
    const auto none = library_variant(optional.type.symbol, "None", span);
    auto test = tag_is(optional, none, span);
    if (absent) return test;
    auto negated = node(IrOp::Unary, span, bool_type);
    negated.text = "!";
    negated.operands.push_back(std::move(test));
    return negated;
}

// An equality operator with an optional operand tests absence first: two
// absent operands are equal, one absent and one present are not, and two
// present operands are compared with the operator itself, so `x === nil`
// never calls `equals` (docs/lang/Types.md, Optional types).
IrNode Lowering::optional_equality(const Expr& expr, IrNode left, IrNode right, Context& context) {
    const auto& op = expr.text;
    const bool negated = op == "!=" || op == "!==";
    // Both operands are optional of one type after fitting the other side;
    // an optional one layer shallower than the other gains that layer.
    if (!optional_payload(left.type) || (optional_payload(right.type) && *optional_payload(right.type) == left.type))
        left = fit_optional(std::move(left), right.type, expr.operands[0].span, context);
    if (!optional_payload(right.type) || (optional_payload(left.type) && *optional_payload(left.type) == right.type))
        right = fit_optional(std::move(right), left.type, expr.operands[1].span, context);
    const auto* left_payload = optional_payload(left.type);
    const auto* right_payload = optional_payload(right.type);
    if (!left_payload || !right_payload)
        throw Diagnostic(expr.span, "operator '" + op + "' compares " + describe(left.type) + " with " +
                                    describe(right.type)).with_code("E0403")
            .label("an optional is compared with an optional of a related type, or with nil");
    const auto left_type = left.type;
    const auto right_type = right.type;
    if ((equality_as_030(expr.span.file) ? op == "==" || op == "!=" : op == "===") && unique_owner(*left_payload) && unique_owner(*right_payload) &&
        plain_owner_path(left) && plain_owner_path(right))
        return owner_optional_equality(expr, std::move(left), std::move(right), negated);
    const auto saved_left = hidden_local("$left", left_type, expr.operands[0].span, context);
    const auto saved_right = hidden_local("$right", right_type, expr.operands[1].span, context);
    const auto load = [&](SymbolId local, const IrType& type) {
        auto item = node(IrOp::Load, expr.span, type);
        item.symbol = local;
        return item;
    };
    // The present values, compared by the operator as written.
    const auto present_left = hidden_local("$present_left", *left_payload, expr.operands[0].span, context);
    const auto present_right = hidden_local("$present_right", *right_payload, expr.operands[1].span, context);
    context.scopes.emplace_back();
    context.scopes.back().emplace("$present_left", present_left);
    context.scopes.back().emplace("$present_right", present_right);
    Expr compared{ExprKind::Binary, expr.span, op, {}, {}, {}};
    compared.operands.push_back(Expr{ExprKind::Name, expr.operands[0].span, "$present_left", {}, {}, {}});
    compared.operands.push_back(Expr{ExprKind::Name, expr.operands[1].span, "$present_right", {}, {}, {}});
    IrNode both;
    const auto outer = std::exchange(present_comparison_, expr.span);
    try {
        both = binary(compared, context, nullptr);
    } catch (...) {
        present_comparison_ = outer;
        context.scopes.pop_back();
        throw;
    }
    present_comparison_ = outer;
    context.scopes.pop_back();
    const auto project = [&](SymbolId local, const IrType& type, const IrType& payload, SymbolId into) {
        auto item = node(IrOp::EnumProject, expr.span, payload);
        item.symbol = library_variant(type.symbol, "Some", expr.span);
        item.text = "0";
        item.operands.push_back(load(local, type));
        auto bind = node(IrOp::Initialize, expr.span);
        bind.symbol = into;
        bind.operands.push_back(std::move(item));
        return bind;
    };
    auto present = node(IrOp::ScopedValue, expr.span, bool_type);
    present.body.push_back(project(saved_left, left_type, *left_payload, present_left));
    present.body.push_back(project(saved_right, right_type, *right_payload, present_right));
    present.body.push_back(std::move(both));
    const auto constant = [&](bool value) {
        auto item = node(IrOp::Boolean, expr.span, bool_type);
        item.text = value ? "true" : "false";
        return item;
    };
    // Right absent: equal only when the left is absent too.
    auto right_absent = node(IrOp::SelectValue, expr.span, bool_type);
    right_absent.operands.push_back(presence_test(load(saved_right, right_type), expr.span, true));
    right_absent.body.push_back(constant(negated));
    right_absent.alternative.push_back(std::move(present));
    auto left_absent = node(IrOp::SelectValue, expr.span, bool_type);
    left_absent.operands.push_back(presence_test(load(saved_left, left_type), expr.span, true));
    auto both_absent = presence_test(load(saved_right, right_type), expr.span, !negated);
    left_absent.body.push_back(std::move(both_absent));
    left_absent.alternative.push_back(std::move(right_absent));
    auto scoped = node(IrOp::ScopedValue, expr.span, bool_type);
    for (auto [local, value] : {std::pair{saved_left, &left}, std::pair{saved_right, &right}}) {
        auto save = node(IrOp::Initialize, expr.span);
        save.symbol = local;
        save.operands.push_back(std::move(*value));
        scoped.body.push_back(std::move(save));
    }
    scoped.body.push_back(std::move(left_absent));
    return scoped;
}

// `a === b` on optional owners: identity, both absent equal, with each
// operand read where it is used so that no comparison moves an owner.
IrNode Lowering::owner_optional_equality(const Expr& expr, IrNode left, IrNode right, bool negated) {
    const auto constant = [&](bool value) {
        auto item = node(IrOp::Boolean, expr.span, bool_type);
        item.text = value ? "true" : "false";
        return item;
    };
    const auto project = [&](const IrNode& value) {
        auto item = node(IrOp::EnumProject, expr.span, *optional_payload(value.type));
        item.symbol = library_variant(value.type.symbol, "Some", expr.span);
        item.text = "0";
        item.operands.push_back(value);
        return item;
    };
    auto same = node(IrOp::Binary, expr.span, bool_type);
    same.text = negated ? "!=" : "==";
    same.operands.push_back(project(left));
    same.operands.push_back(project(right));
    auto right_absent = node(IrOp::SelectValue, expr.span, bool_type);
    right_absent.operands.push_back(presence_test(right, expr.span, true));
    right_absent.body.push_back(constant(negated));
    right_absent.alternative.push_back(std::move(same));
    auto left_absent = node(IrOp::SelectValue, expr.span, bool_type);
    left_absent.operands.push_back(presence_test(left, expr.span, true));
    left_absent.body.push_back(presence_test(right, expr.span, !negated));
    left_absent.alternative.push_back(std::move(right_absent));
    return left_absent;
}

IrNode Lowering::variant_value(SymbolId variant, const IrType& type, std::optional<IrNode> payload, const Span& span) {
    auto result = node(IrOp::EnumConstruct, span, type);
    result.symbol = variant;
    if (payload) result.operands.push_back(std::move(*payload));
    return result;
}

IrNode Lowering::tag_is(const IrNode& value, SymbolId variant, const Span& span) {
    auto tag = node(IrOp::EnumTag, span, IrType{TypeKind::Integer, "uint32", no_symbol, {}});
    tag.operands.push_back(value);
    auto ordinal = node(IrOp::Integer, span, tag.type);
    ordinal.text = std::to_string(enum_ordinal(program_, variant));
    auto result = node(IrOp::Binary, span, bool_type);
    result.text = "==";
    result.operands.push_back(std::move(tag));
    result.operands.push_back(std::move(ordinal));
    return result;
}

SymbolId Lowering::hidden_local(const std::string& name, const IrType& type, const Span& span, const Context& context) {
    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field)
        owner = symbol(owner).owner;
    // `type` may be another symbol's type, which add() can move when the
    // table grows: copy it first.
    auto copied = type;
    const auto id = add(SymbolKind::Local, name, span, owner);
    symbol(id).type = std::move(copied);
    symbol(id).constant = true;
    return id;
}

// The receiver of `?.`: an optional, `T?`. Anything else is E0494.
IrNode Lowering::optional_receiver(const Expr& access, Context& context) {
    const auto& written = access.operands.front();
    IrNode receiver;
    try {
        receiver = value(written, context);
    } catch (const Diagnostic& error) {
        if (error.code() != "E0422" || (written.kind != ExprKind::Name && written.kind != ExprKind::Member)) throw;
        throw Diagnostic(written.span, "optional access on a receiver that is never absent").with_code("E0494")
            .label("this names a module, not a value").help("use '.' to read a member of a module");
    }
    const auto& type = receiver.type;
    if (optional_payload(type)) return receiver;
    if (type.kind == TypeKind::Char) decline_retired_binding(receiver, "a char is never absent; read the member with '.'");
    auto error = Diagnostic(written.span, "optional access on a receiver that is never absent").with_code("E0494")
        .label(describe(type) + " is not an optional type");
    if (library_enum_type(type, "std/core/result.nra", "Result"))
        error.help("to read a member of the success value, propagate the error first: '(" + source_text(written.span).value_or("r") +
                   "?)." + access.text + "'");
    else
        error.help("use '.' to read the member");
    throw error;
}

// `receiver?.member` and `receiver?.method(arguments)` on `receiver: T?`:
// the receiver is evaluated once; when it is absent the result is absent
// and nothing else is evaluated; otherwise the member or the call's result,
// lifted into one optional layer unless its type, as written where the
// expression stands, is already optional, and Some(Unit.Value) after a call
// that returns nothing.
IrNode Lowering::optional_access(const Expr& access, const Expr* call, Context& context) {
    auto receiver = optional_receiver(access, context);
    const auto receiver_type = receiver.type;
    const auto payload_type = *optional_payload(receiver_type);
    const auto none = library_variant(receiver_type.symbol, "None", access.span);
    const auto some = library_variant(receiver_type.symbol, "Some", access.span);

    const auto saved = hidden_local("$optional", receiver_type, receiver.span, context);
    const auto present = hidden_local("$present", payload_type, receiver.span, context);
    // The member or call, on the present value, as written.
    context.scopes.emplace_back();
    context.scopes.back().emplace("$receiver", present);
    auto name = Expr{ExprKind::Name, access.operands.front().span, "$receiver", {}, {}, {}};
    auto member = Expr{ExprKind::Member, access.span, access.text, {std::move(name)}, {}, {}};
    IrNode result;
    try {
        if (call) {
            auto invocation = *call;
            invocation.operands.front() = std::move(member);
            // The arguments are copies: their proved reads carry over.
            PresentMirror mirror(*this);
            for (std::size_t i = 1; i < call->operands.size(); ++i)
                mirror_present_reads(call->operands[i], invocation.operands[i], mirror);
            result = expression(invocation, context);
        } else {
            result = value(member, context);
        }
    } catch (...) {
        context.scopes.pop_back();
        throw;
    }
    context.scopes.pop_back();
    const auto span = call ? call->span : access.span;
    if (result.type.kind == TypeKind::Void) {
        const auto unit = library_enum("std/core/unit.nra", "Unit", "Unit", span, context);
        auto unit_value = node(IrOp::Reference, span, symbol(unit).type);
        unit_value.symbol = library_variant(unit, "Value", span);
        auto then = node(IrOp::ScopedValue, span, symbol(unit).type);
        auto discard = node(IrOp::Discard, span);
        discard.operands.push_back(std::move(result));
        then.body.push_back(std::move(discard));
        then.body.push_back(std::move(unit_value));
        result = std::move(then);
    }
    const bool flattened = optional_payload(result.type) != nullptr;
    const auto type = flattened ? result.type : optional_type(result.type, span, context);
    auto load = [&](SymbolId local, const IrType& local_type) {
        auto item = node(IrOp::Load, receiver.span, local_type);
        item.symbol = local;
        return item;
    };
    auto project = node(IrOp::EnumProject, receiver.span, payload_type);
    project.symbol = some;
    project.text = "0";
    project.operands.push_back(load(saved, receiver_type));
    auto inner = node(IrOp::ScopedValue, span, type);
    auto bind = node(IrOp::Initialize, receiver.span);
    bind.symbol = present;
    bind.operands.push_back(std::move(project));
    inner.body.push_back(std::move(bind));
    inner.body.push_back(flattened ? std::move(result) : lift(std::move(result), type, span));
    auto select = node(IrOp::SelectValue, span, type);
    select.operands.push_back(tag_is(load(saved, receiver_type), none, access.span));
    select.body.push_back(absent_value(type, span));
    select.alternative.push_back(std::move(inner));
    auto scoped = node(IrOp::ScopedValue, span, type);
    auto save = node(IrOp::Initialize, receiver.span);
    save.symbol = saved;
    save.operands.push_back(std::move(receiver));
    scoped.body.push_back(std::move(save));
    scoped.body.push_back(std::move(select));
    return scoped;
}

// `left ?? right` on `left: T?`: `left` is evaluated once; absent gives
// `right`, evaluated only then and typed by `T`; present gives its value.
// Exactly one layer is unwrapped: with `left: T??` holding Some(nil) the
// result is the absent `T?`, and `right` is not evaluated.
IrNode Lowering::coalesce(const Expr& expr, Context& context) {
    const auto& written = expr.operands[0];
    const auto invalid = [&](const Span& at, const std::string& message, const std::string& label) {
        return Diagnostic(at, message).with_code("E0495").label(label);
    };
    if (written.kind == ExprKind::Nil)
        throw invalid(written.span, "invalid left operand of '?\?'", "nil has no type of its own here")
            .help("write the fallback alone");
    auto left = value(written, context);
    const auto left_type = left.type;
    const auto* payload = optional_payload(left_type);
    if (!payload) {
        auto error = invalid(written.span, "invalid left operand of '?\?'",
                             describe(left_type) + " is not an optional type");
        error.note("'?\?' gives its right operand when the left one is absent");
        throw error;
    }
    const auto type = *payload;
    IrNode right;
    try {
        right = value(expr.operands[1], context, &type);
    } catch (const Diagnostic& error) {
        if (error.code() != "E0403" && error.code() != "E0425" && error.code() != "E0586") throw;
        throw invalid(expr.operands[1].span, "invalid fallback of '?\?'",
                      "expected " + describe(type) + ", the type of the left operand's value")
            .note("the fallback is not converted; it must be assignable to " + describe(type));
    }
    const auto saved = hidden_local("$coalesce", left_type, left.span, context);
    auto load = node(IrOp::Load, left.span, left_type);
    load.symbol = saved;
    auto select = node(IrOp::SelectValue, expr.span, type);
    const auto some = library_variant(left_type.symbol, "Some", expr.span);
    select.operands.push_back(presence_test(load, expr.span, true));
    auto project = node(IrOp::EnumProject, left.span, type);
    project.symbol = some;
    project.text = "0";
    project.operands.push_back(load);
    select.body.push_back(std::move(right));
    select.alternative.push_back(std::move(project));
    auto scoped = node(IrOp::ScopedValue, expr.span, type);
    auto save = node(IrOp::Initialize, left.span);
    save.symbol = saved;
    save.operands.push_back(std::move(left));
    scoped.body.push_back(std::move(save));
    scoped.body.push_back(std::move(select));
    return scoped;
}

// `a?.b.c` applies `.c` to an Optional: the unknown member keeps its error
// (E0305), with the help to continue the chain with `?.`.
IrNode Lowering::member_of_optional(const Expr& member, Context& context, bool for_call) {
    try {
        return select(member, context, for_call);
    } catch (const Diagnostic& error) {
        if (error.code() != "E0305" && error.code() != "E0427") throw;
        const auto receiver = optional_access(member.operands.front(), nullptr, context);
        throw Diagnostic(member.span, "type " + describe(receiver.type) + " has no member '" + member.text + "'")
            .with_code("E0305").label("an optional access gives an Optional")
            .help("continue the chain with '?." + member.text + "', which skips when the value is absent");
    }
}

// `operand?` with `operand: T?`, in a function whose result is optional:
// absent returns the result's absent value from the innermost function or
// lambda, present gives the value, as `?` propagates `Err` for a Result.
IrNode Lowering::propagate_absence(const Expr& expr, const IrType& result_type, Context& context) {
    const auto& at = expr.operator_span ? *expr.operator_span : expr.span;
    auto operand = value(expr.operands.front(), context);
    const auto operand_type = operand.type;
    const auto* payload = optional_payload(operand_type);
    if (!payload) {
        auto error = Diagnostic(expr.operands.front().span, "'?' on a value that is not optional").with_code("E0496")
            .label("this has type " + describe(operand_type));
        error.note("in a function that returns an optional, '?' returns nil when its operand is absent");
        throw error;
    }
    const auto payload_type = *payload;
    const auto saved = hidden_local("$propagate", operand_type, operand.span, context);
    auto load = node(IrOp::Load, operand.span, operand_type);
    load.symbol = saved;
    auto exit = node(IrOp::Return, at);
    exit.operands.push_back(absent_value(result_type, at));
    auto absent = node(IrOp::Branch, at);
    absent.operands.push_back(presence_test(load, at, true));
    absent.body.push_back(std::move(exit));
    auto present = node(IrOp::EnumProject, expr.span, payload_type);
    present.symbol = library_variant(operand_type.symbol, "Some", at);
    present.text = "0";
    present.operands.push_back(load);
    auto result = node(IrOp::ScopedValue, expr.span, payload_type);
    auto save = node(IrOp::Initialize, operand.span);
    save.symbol = saved;
    save.operands.push_back(std::move(operand));
    result.body.push_back(std::move(save));
    result.body.push_back(std::move(absent));
    result.body.push_back(std::move(present));
    return result;
}

// `operand?`: the operand is a Std.Core.Result<T>, evaluated once. Ok(v)
// gives v; Err(e) returns Result<U>.Err(e) from the innermost function or
// lambda, whose written or expected result is Result<U>. The return is an
// ordinary Return node. On an optional the `?` returns nil from a function
// whose result is optional (propagate_absence); elsewhere it is E0497.
IrNode Lowering::propagate(const Expr& expr, Context& context) {
    const auto& at = expr.operator_span ? *expr.operator_span : expr.span;
    // The help names the remedy for what the operand is: an optional is
    // given a value for absence, a Result is matched. The operand is
    // lowered only to read its type, as the error stops lowering anyway.
    const auto outside = [&](const std::string&) {
        bool optional = false;
        try {
            optional = optional_payload(value(expr.operands.front(), context).type) != nullptr;
        } catch (const Diagnostic&) {
        }
        auto error = Diagnostic(at, "'?' outside a function that returns a Result or an optional").with_code("E0497");
        error.help(optional ? "give a value for absence with '?" "?', or return an optional from the function"
                            : "handle the result with 'match'");
        return error;
    };
    const auto function = context.function;
    if (function == no_symbol) {
        auto error = outside("");
        error.label("this context has no result to return an error or nil through");
        throw error;
    }
    const auto& enclosing = symbol(function);
    if (enclosing.kind == SymbolKind::Function && (enclosing.name == "init" || enclosing.name == "deinit") &&
        owner_kind(enclosing.owner, SymbolKind::Class) != no_symbol) {
        auto error = outside("");
        error.label(std::string("a ") + (enclosing.name == "init" ? "constructor" : "destructor") + " returns no result");
        throw error;
    }
    const auto result_type = enclosing.type;
    if (optional_payload(result_type)) return propagate_absence(expr, result_type, context);
    if (!library_enum_type(result_type, "std/core/result.nra", "Result")) {
        auto error = outside("");
        error.label(result_type.kind == TypeKind::Void ? std::string("the enclosing function returns no result")
                                                       : "the enclosing function returns " + describe(result_type));
        if (const auto written = result_spans_.find(function); written != result_spans_.end())
            error.label(written->second, "declared here");
        throw error;
    }
    auto operand = value(expr.operands.front(), context);
    const auto operand_type = operand.type;
    if (!library_enum_type(operand_type, "std/core/result.nra", "Result")) {
        auto error = Diagnostic(expr.operands.front().span, "'?' on a value that is not a Result").with_code("E0496")
            .label("this has type " + describe(operand_type));
        if (library_enum_type(operand_type, "std/core/optional.nra", "Optional"))
            error.help("convert it to a Result first, as in 'to_result(error)?'");
        else
            error.note("'?' returns the error of a Std.Core.Result from the enclosing function");
        throw error;
    }
    const auto payload = operand_type.arguments.front();
    const auto ok = library_variant(operand_type.symbol, "Ok", at);
    const auto err = library_variant(operand_type.symbol, "Err", at);
    const auto saved = hidden_local("$propagate", operand_type, operand.span, context);
    auto load = node(IrOp::Load, operand.span, operand_type);
    load.symbol = saved;
    auto error_value = node(IrOp::EnumProject, at, symbol(err).payload_types.front());
    error_value.symbol = err;
    error_value.text = "0";
    error_value.operands.push_back(load);
    auto exit = node(IrOp::Return, at);
    exit.operands.push_back(variant_value(library_variant(result_type.symbol, "Err", at), result_type,
                                          std::move(error_value), at));
    auto failed = node(IrOp::Branch, at);
    failed.operands.push_back(tag_is(load, err, at));
    failed.body.push_back(std::move(exit));
    auto success = node(IrOp::EnumProject, expr.span, payload);
    success.symbol = ok;
    success.text = "0";
    success.operands.push_back(load);
    auto result = node(IrOp::ScopedValue, expr.span, payload);
    auto save = node(IrOp::Initialize, operand.span);
    save.symbol = saved;
    save.operands.push_back(std::move(operand));
    result.body.push_back(std::move(save));
    result.body.push_back(std::move(failed));
    result.body.push_back(std::move(success));
    return result;
}

// `optional` evaluated once: `when_absent` when it is absent, otherwise
// `when_present` of its payload; the result has type `type`.
IrNode Lowering::on_present(IrNode optional, const Span& span, Context& context, const IrType& type,
                            IrNode when_absent, const std::function<IrNode(IrNode)>& when_present) {
    const auto optional_type = optional.type;
    const auto payload = *optional_payload(optional_type);
    const auto saved = hidden_local("$optional", optional_type, optional.span, context);
    auto load = node(IrOp::Load, optional.span, optional_type);
    load.symbol = saved;
    auto project = node(IrOp::EnumProject, optional.span, payload);
    project.symbol = library_variant(optional_type.symbol, "Some", span);
    project.text = "0";
    project.operands.push_back(load);
    auto select = node(IrOp::SelectValue, span, type);
    select.operands.push_back(presence_test(load, span, true));
    select.body.push_back(std::move(when_absent));
    select.alternative.push_back(when_present(std::move(project)));
    auto scoped = node(IrOp::ScopedValue, span, type);
    auto save = node(IrOp::Initialize, optional.span);
    save.symbol = saved;
    save.operands.push_back(std::move(optional));
    scoped.body.push_back(std::move(save));
    scoped.body.push_back(std::move(select));
    return scoped;
}

// One optional layer removed. An absent value traps: "nil class reference"
// where the optional is a one-word reference and "absent optional value"
// otherwise. The representation, and so the reason, is fixed per instance
// by specialization (docs/lang/Types.md, Casts and optionals).
// A read of a local, a parameter, a global or a field path, which reading
// twice with nothing between gives the same value without effects; or an
// absent constant. An optional owner read this way needs no hidden copy, so
// that the ownership check sees the owner itself (Neura0.3.1.md,
// UniquePointer).
bool Lowering::plain_owner_path(const IrNode& read) const {
    if (read.op == IrOp::Receiver || read.op == IrOp::Nil) return true;
    if (read.op == IrOp::EnumConstruct && read.operands.empty()) return true;
    if (read.op == IrOp::Load && read.operands.empty() && read.symbol != no_symbol) {
        const auto kind = symbol(read.symbol).kind;
        return kind == SymbolKind::Local || kind == SymbolKind::Parameter || kind == SymbolKind::Global;
    }
    return read.op == IrOp::Field && read.symbol != no_symbol && symbol(read.symbol).kind == SymbolKind::Field &&
           read.operands.size() == 1 && plain_owner_path(read.operands.front());
}

IrNode Lowering::unwrap_optional(IrNode optional, const Span& span, Context& context) {
    const auto type = optional.type;
    const auto payload = *optional_payload(type);
    // An optional owner unwrapped from a local, a parameter or a field is
    // that owner (Neura0.3.1.md, UniquePointer): the path is read twice,
    // with nothing between, so that the use of the result, a receiver, an
    // argument or move(), is the use of the owner itself.
    if (unique_owner(payload) && plain_owner_path(optional)) {
        auto fail = node(IrOp::Fail, span);
        fail.text = "absent-optional";
        fail.type_arguments.push_back(type);
        auto absent = node(IrOp::Branch, span);
        absent.operands.push_back(presence_test(optional, span, true));
        absent.body.push_back(std::move(fail));
        auto present = node(IrOp::EnumProject, span, payload);
        present.symbol = library_variant(type.symbol, "Some", span);
        present.text = "0";
        present.operands.push_back(std::move(optional));
        auto result = node(IrOp::ScopedValue, span, payload);
        result.body.push_back(std::move(absent));
        result.body.push_back(std::move(present));
        return result;
    }
    const auto saved = hidden_local("$unwrap", type, optional.span, context);
    auto load = node(IrOp::Load, optional.span, type);
    load.symbol = saved;
    auto fail = node(IrOp::Fail, span);
    fail.text = "absent-optional";
    fail.type_arguments.push_back(type);
    auto absent = node(IrOp::Branch, span);
    absent.operands.push_back(presence_test(load, span, true));
    absent.body.push_back(std::move(fail));
    auto present = node(IrOp::EnumProject, span, payload);
    present.symbol = library_variant(type.symbol, "Some", span);
    present.text = "0";
    present.operands.push_back(load);
    auto result = node(IrOp::ScopedValue, span, payload);
    auto save = node(IrOp::Initialize, optional.span);
    save.symbol = saved;
    save.operands.push_back(std::move(optional));
    result.body.push_back(std::move(save));
    result.body.push_back(std::move(absent));
    result.body.push_back(std::move(present));
    return result;
}

// `nil as T?` is the absent value of T?; `nil` has no type to cast to
// anything else, or to test.
IrNode Lowering::nil_cast(const Expr& expr, const IrType& target) {
    const auto& operand = expr.operands.front();
    if (expr.kind == ExprKind::Cast && optional_payload(target)) return absent_value(target, operand.span);
    auto error = Diagnostic(operand.span, "nil requires an optional type").with_code("E0425");
    if (expr.kind == ExprKind::TypeTest)
        error.label("nil has no type to test").help("test an optional for absence with '== nil'");
    else
        error.label("cast to " + describe(target) + ", which is never absent");
    throw error;
}

// `e as T` and `e is T` where either type is optional (docs/lang/Types.md,
// Casts and optionals). A layer is removed or added only as one row of the
// table says, never two at once, and never collapsed. `e is T` is true
// exactly when `e as T` would not trap (on an `any?`, where `as` is E0493,
// as the test of an `any` on a present value), and a row that converts or lifts is
// not a test.
// Whether `as` from `from` to `to` would run a Convertible conformance:
// one to exactly `to` (or to its payload, as exact_conversion looks), unless
// `to` is a class that `from` extends, which the upcast reaches.
bool Lowering::converted_under_optional(const IrType& from, const IrType& to) {
    if (upcast_target(from, to)) return false;
    return argument_conversion(from, to).first != no_symbol;
}

// Whether `target`, with its optional layers removed, is a class or interface
// that `source` is assignable to: the built-in upcast, not a conversion.
bool Lowering::upcast_target(const IrType& source, const IrType& target) {
    const IrType* inner = &target;
    while (const auto* payload = optional_payload(*inner)) inner = payload;
    return class_reference(source) && class_reference(*inner) && assignable(source, *inner);
}

// `tested`, when given, is the two-layer type whose present outer layer
// `source` is: the type a refusal names.
IrNode Lowering::optional_cast(const Expr& expr, IrNode source, const IrType& target, Context& context,
                               const IrType* tested) {
    const bool test = expr.kind == ExprKind::TypeTest;
    const auto source_type = tested ? *tested : source.type;
    const auto* from = optional_payload(source.type);
    const auto* to = optional_payload(target);
    const auto refuse = [&](const std::string& label) {
        if (test)
            return Diagnostic(expr.span, "cannot test " + describe(source_type) + " for " + describe(target))
                .with_code("E0415").label(label);
        return Diagnostic(expr.span, "cannot convert " + describe(source_type) + " to " + describe(target))
            .with_code("E0403").label(label);
    };
    const auto constant = [&](bool value) {
        auto item = node(IrOp::Boolean, expr.span, bool_type);
        item.text = value ? "true" : "false";
        return item;
    };
    const auto shown = [&](const Expr& operand) { return source_text(operand.span).value_or("e"); };
    const auto& operand = expr.operands.front();
    if (from && !to) {
        if (target.kind == TypeKind::Any && from->kind != TypeKind::Any) {
            auto error = refuse("an optional is not packed into any");
            error.help("give a value for absence with '?\?', test it first, or expect 'any?'");
            throw error;
        }
        // `v is T` on an `any?` is false when `v` is absent and the test of
        // an `any` on its payload otherwise.
        if (from->kind == TypeKind::Any && target.kind != TypeKind::Any && test)
            return on_present(std::move(source), expr.span, context, bool_type, constant(false), [&](IrNode present) {
                return any_type_test(std::move(present), target, expr.span, context);
            });
        if (from->kind == TypeKind::Any && target.kind != TypeKind::Any)
            throw Diagnostic(expr.span, "operation is not defined for any").with_code("E0493")
                .label(std::string("'") + (test ? "is" : "as") + "' is not defined for any?")
                .help("match the value instead: a 'match' arm 'name: " + describe(target) + "'");
        // `o is T` on a two-layer `P??` is the outer layer present and the
        // `P?` it holds passing `is T`, as the pattern `c: T` matches (Types.md,
        // Casts and optionals), though `o as T` is E0403.
        if (optional_payload(*from) && test)
            return on_present(std::move(source), expr.span, context, bool_type, constant(false), [&](IrNode present) {
                return optional_cast(expr, std::move(present), target, context, &source_type);
            });
        if (optional_payload(*from)) {
            auto error = refuse("a cast removes one optional layer");
            if (!test) error.help("remove them one at a time: '(" + shown(operand) + " as " + describe(*from) + ") as " +
                                  describe(target) + "'");
            throw error;
        }
        if (*from == target) {
            if (test) {
                if (target.kind == TypeKind::Any)
                    throw Diagnostic(expr.span, "is requires a type that a value can have, not any").with_code("E0490")
                        .label("test an optional for absence with '!= nil'");
                return presence_test(std::move(source), expr.span, false);
            }
            return unwrap_optional(std::move(source), expr.span, context);
        }
        // No conversion runs under an optional layer: a class reached only
        // through a Convertible conformance is refused here, as any other
        // target is below; a class related by inheritance takes the class
        // row (a built-in upcast wins over a conformance to the base).
        if (!test && converted_under_optional(*from, target)) {
            auto error = refuse("an optional is not converted");
            error.help("unwrap it first: '(" + shown(operand) + " as " + describe(*from) + ") as " +
                       describe(target) + "'");
            throw error;
        }
        if (class_reference(*from) && class_reference(target)) {
            if (test)
                return on_present(std::move(source), expr.span, context, bool_type, constant(false),
                                  [&](IrNode present) { return plain_cast(expr, std::move(present), target, context); });
            return plain_cast(expr, unwrap_optional(std::move(source), expr.span, context), target, context);
        }
        auto error = refuse(test ? "an optional is tested only for its own payload or a class"
                                 : "an optional is not converted");
        if (!test) error.help("unwrap it first: '(" + shown(operand) + " as " + describe(*from) + ") as " +
                              describe(target) + "'");
        throw error;
    }
    if (!from && to) {
        if (test) {
            auto error = Diagnostic(expr.span, "an optional type tested on a value that is never absent").with_code("E0415")
                .label(describe(source_type) + " is never absent");
            const auto& written = expr.type->span;
            if (const auto mark = source_span(written.file, written.offset + written.length - 1, 1);
                mark && source_text(*mark) == "?")
                error.suggest("test for the type itself", *mark, "", Applicability::MachineApplicable);
            throw error;
        }
        // The conformance to exactly the target, optional layers included;
        // else to its payload, by the same rule, lifted (Types.md,
        // Conversions). A class that the source extends takes the upcast.
        if (!upcast_target(source_type, target))
            if (auto converted = exact_conversion(source, target, expr.span)) return std::move(*converted);
        if (optional_payload(*to)) {
            auto error = refuse("a lift adds exactly one optional layer");
            error.help("cast to " + describe(*to) + " first");
            throw error;
        }
        if (source_type.kind == TypeKind::Any)
            throw Diagnostic(expr.span, "operation is not defined for any").with_code("E0493")
                .label("'as' is not defined for any")
                .help("match the value instead: a 'match' arm 'name: " + describe(*to) + "'");
        auto converted = source_type == *to ? std::move(source) : plain_cast(expr, std::move(source), *to, context);
        return lift(std::move(converted), target, expr.span);
    }
    // Both optional.
    if (source_type == target) {
        if (!test) return source;
        auto scoped = node(IrOp::ScopedValue, expr.span, bool_type);
        auto discard = node(IrOp::Discard, expr.span);
        discard.operands.push_back(std::move(source));
        scoped.body.push_back(std::move(discard));
        scoped.body.push_back(constant(true));
        return scoped;
    }
    if (optional_payload(*from) && *from == target) {
        if (test) return presence_test(std::move(source), expr.span, false);
        return unwrap_optional(std::move(source), expr.span, context);
    }
    if (*to == source_type) {
        if (test) throw refuse("a lift is not a test");
        return lift(std::move(source), target, expr.span);
    }
    if (!test && converted_under_optional(*from, *to)) {
        auto error = refuse("an optional is not converted");
        error.help("unwrap it first: '(" + shown(operand) + " as " + describe(*from) + ") as " + describe(target) +
                   "'");
        throw error;
    }
    if (class_reference(*from) && class_reference(*to) && !optional_payload(*from) && !optional_payload(*to)) {
        const auto payload = *to;
        if (test)
            return on_present(std::move(source), expr.span, context, bool_type, constant(true),
                              [&](IrNode present) { return plain_cast(expr, std::move(present), payload, context); });
        return on_present(std::move(source), expr.span, context, target, absent_value(target, expr.span),
                          [&](IrNode present) {
                              return lift(plain_cast(expr, std::move(present), payload, context), target, expr.span);
                          });
    }
    throw refuse(test ? "an optional is tested only for its own payload or a class" : "an optional is not converted");
}
