// Multiple declarations and multiple assignment (docs/lang/CoreLanguage.md,
// Multiple declarations and Multiple assignment). Included by lowering.cpp.

// The binding a multiple declaration or a destructuring declares for its
// name `index`: the global the file declared for it, or a new local.
SymbolId Lowering::declared_name(const Statement& stmt, std::size_t index, Context& context,
                                 const std::vector<SymbolId>* globals) {
    const auto& binding = stmt.bindings[index];
    SymbolId id;
    if (globals) {
        id = (*globals)[index];
    } else {
        auto& names = context.scopes.back();
        if (names.contains(binding.text))
            throw duplicate_local(binding.span, "duplicate local binding '" + binding.text + "'",
                                  names.find(binding.text)->second);
        id = add(SymbolKind::Local, binding.text, binding.span, context.owner);
        names.emplace(binding.text, id);
    }
    symbol(id).constant = stmt.constant_bindings;
    return id;
}

// The type each name of a multiple declaration is written with, if any. The
// names of a group share one annotation, which the parser copies to each, so
// it is lowered once per group.
std::vector<std::optional<IrType>> Lowering::listed_types(const Statement& stmt, Context& context) {
    std::vector<std::optional<IrType>> result;
    result.reserve(stmt.binding_types.size());
    const TypeSyntax* group = nullptr;
    for (const auto& written : stmt.binding_types) {
        if (!written) {
            result.emplace_back();
            continue;
        }
        if (group && group->span.offset == written->span.offset && group->span.file == written->span.file) {
            result.push_back(result.back());
            continue;
        }
        group = &*written;
        mark_binding_annotation(*written);
        auto declared = type(*written, context);
        if (declared.kind == TypeKind::Void)
            throw Diagnostic(written->span, "a binding cannot have type void").with_code("E0416");
        if (is_primitive_reference(declared))
            throw Diagnostic(written->span, "a declaration of several names cannot bind a primitive reference")
                .with_code("E0428").label("a reference is bound by a declaration of its own")
                .help("declare the reference in a declaration of its own, as in 'let r: &int = &x;'");
        result.push_back(std::move(declared));
    }
    return result;
}

// `let a, b = x, y;` and the deferred `last a, b: T;`. With values, each is
// evaluated in order, against its name's type, into a temporary; then each
// name is bound, in order, to its value, so no name is in scope in the
// values and every value is computed before any name is bound. Each value
// is a statement of its own, not an element of one tuple, so the count of
// names has no limit but the file's. At file level each global is
// initialized by its value directly, as a single declaration's is.
void Lowering::listed_declaration(std::vector<IrNode>& instructions, const Statement& stmt, Context& context,
                                  const std::vector<SymbolId>* globals) {
    const auto names = stmt.bindings.size();
    const auto names_span = join_spans(stmt.bindings.front().span, stmt.bindings.back().span);
    const auto names_text = plural(names, "name");
    if (stmt.binding_type) {
        // Names in parentheses with one value each and an annotation of
        // another count.
        const auto& annotation = *stmt.binding_type;
        throw Diagnostic(annotation.span, "the annotation has " + plural(annotation.arguments.size(), "type") +
                                          " for " + names_text)
            .with_code("E0436")
            .label(plural(annotation.arguments.size(), "type"))
            .label(names_span, names_text)
            .help("write one type for each name");
    }
    if (stmt.expressions.empty()) {
        if (!stmt.last_bindings) {
            throw Diagnostic(stmt.span, std::string(globals ? "binding" : "a local binding") + " requires an initializer")
                .with_code("E0404")
                .label(names_text + " declared without a value")
                .help("give the names their values, as in '" +
                      std::string(stmt.constant_bindings ? "const" : "let") + " a, b = x, y;'" +
                      (globals ? "" : ", or declare them with 'last' to assign each exactly once later"));
        }
        if (globals) {
            throw Diagnostic(stmt.bindings.front().span, "a deferred 'last' binding must be a local or an instance field")
                .with_code("E0447")
                .label("'" + stmt.bindings.front().text + "' is declared without a value")
                .help("give the names their values where they are declared, or declare them inside a function body");
        }
        const auto types = listed_types(stmt, context);
        for (std::size_t index = 0; index < names; ++index) {
            const auto& binding = stmt.bindings[index];
            if (binding.text == "_")
                throw Diagnostic(binding.span, "'_' requires a value initializer").with_code("E0310");
            const auto id = declared_name(stmt, index, context, nullptr);
            symbol(id).type = *types[index];
            set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(true));
            auto declaration = node(IrOp::Initialize, binding.span);
            declaration.symbol = id;
            instructions.push_back(std::move(declaration));
        }
        return;
    }
    if (stmt.expressions.size() != names) {
        const auto values_span = join_spans(stmt.expressions.front().span, stmt.expressions.back().span);
        throw Diagnostic(values_span, plural(stmt.expressions.size(), "value") + " for " + names_text)
            .with_code("E0436")
            .label(plural(stmt.expressions.size(), "value"))
            .label(names_span, names_text)
            .note("a list of values after '=' gives one value to each name, in order")
            .help("write one value for each name, or a single tuple value");
    }
    const auto types = listed_types(stmt, context);
    std::vector<std::optional<IrNode>> values(names);
    std::vector<IrType> value_types(names);
    for (std::size_t index = 0; index < names; ++index) {
        const auto& written = stmt.binding_types[index];
        if (types[index])
            expected_origin_ = ExpectedOrigin{written->span, "expected because of this type", &*written, true};
        auto element = value(stmt.expressions[index], context, types[index] ? &*types[index] : nullptr);
        if (stmt.bindings[index].text == "_") {
            auto discard = node(IrOp::Discard, element.span);
            discard.operands.push_back(std::move(element));
            instructions.push_back(std::move(discard));
            continue;
        }
        value_types[index] = types[index].value_or(element.type);
        // At file level, each global is initialized by its own value, as
        // the single declarations `let a = x; let b = y;` would be, in the
        // order of their positions (initialization_order): a value that is a
        // constant is set before any initializer runs, as for `let a = 5;`.
        if (globals) {
            values[index] = std::move(element);
            continue;
        }
        values[index] = save_temporary(std::move(element), instructions, context, "$value");
    }
    for (std::size_t index = 0; index < names; ++index) {
        if (!values[index]) continue;
        const auto& binding = stmt.bindings[index];
        const auto id = declared_name(stmt, index, context, globals);
        symbol(id).type = value_types[index];
        if (stmt.last_bindings && !globals) set_attribute(symbol(id), AttributeId::BindingLast, attribute_bool(false));
        auto init = node(IrOp::Initialize, binding.span);
        init.symbol = id;
        init.operands.push_back(std::move(*values[index]));
        instructions.push_back(std::move(init));
    }
}

// A multiple declaration at file level that gives a name the value of a
// function literal, without a written type, is judged as the name's own
// declaration `let f = func ...;` would be: a function at file level is
// closed (CoreLanguage.md, Closed and open declarations), so `let` there is
// E0582 and `last` is E0582's "'last' does not introduce a definition".
// With `const` the names are constant globals holding lambda values. A written function type
// makes the name a variable holding a function value, as it does for one
// name. The fix writes `const` only when every name is such a function,
// since the introducer is shared and `const` would close the others too.
void Lowering::check_closed_listed(const Statement& stmt) {
    if (stmt.constant_bindings && !stmt.last_bindings) return;
    std::optional<std::size_t> found;
    bool every = stmt.expressions.size() == stmt.bindings.size();
    for (std::size_t index = 0; index < stmt.bindings.size(); ++index) {
        const bool function = index < stmt.expressions.size() &&
                              !(index < stmt.binding_types.size() && stmt.binding_types[index]) &&
                              (stmt.expressions[index].kind == ExprKind::Lambda ||
                               stmt.expressions[index].kind == ExprKind::Generator);
        if (function && !found) found = index;
        every = every && function;
    }
    if (!found) return;
    auto introducer = stmt.span;
    introducer.length = stmt.last_bindings ? 4 : 3;
    const auto& name = stmt.bindings[*found];
    const auto given = "'" + name.text + "' is given a function, which this makes a function at file level";
    if (stmt.last_bindings) {
        report_retired_form(Diagnostic(introducer, "'last' does not introduce a definition").with_code("E0582")
                                .label("'last' declares a value assigned once")
                                .label(name.span, given)
                                .note("a function, method or type is declared 'const' (closed) or 'let' (open)")
                                .help("write 'const', or write the function's type after its name to keep a "
                                      "value assigned once"));
        return;
    }
    auto error = Diagnostic(introducer, "a function at file level must be declared 'const'").with_code("E0582")
                     .label("'let' would leave it open")
                     .label(name.span, given)
                     .note("a function at file level is never overridden");
    if (every)
        error.suggest("declare it 'const'", introducer, "const", Applicability::MachineApplicable);
    else
        error.help("declare the function in a declaration of its own with 'const', or write its type after its "
                   "name to keep a variable that holds a function");
    report_retired_form(std::move(error));
}

namespace {

// A key that names the storage of `place` when it is a binding or a chain of
// fields from one, `a` or `a.b.c`: two places with the same key are the same
// place. An element, or a field of a computed value, has none, since which
// element or object it names is known only when it runs.
std::optional<std::string> place_key(const IrNode& place) {
    std::vector<SymbolId> path;
    const IrNode* at = &place;
    while (at->op == IrOp::Field && at->symbol != no_symbol && at->operands.size() == 1) {
        path.push_back(at->symbol);
        at = &at->operands.front();
    }
    // `x` and `instance.x` in a method are both the field of the receiver.
    if ((at->op != IrOp::Load && at->op != IrOp::Receiver) || at->symbol == no_symbol) return std::nullopt;
    path.push_back(at->symbol);
    std::string key = at->op == IrOp::Receiver ? "receiver." : "";
    for (auto symbol = path.rbegin(); symbol != path.rend(); ++symbol) key += std::to_string(*symbol) + ".";
    return key;
}

} // namespace

// An operand of a place, or a value, that has the same value and no effect
// whenever it is evaluated: the receiver of a method, a literal, a module, or
// a `const` local. It is not saved in phase (1) or (2) but evaluated at the
// store, so that a field of the receiver stays a field access on the
// receiver, which the analyses of shared classes (task_analysis, monitors)
// and of constructors (law_core, nil_table) look for.
bool Lowering::fixed_operand(const IrNode& operand) const {
    switch (operand.op) {
    case IrOp::Receiver:
    case IrOp::Integer:
    case IrOp::Float:
    case IrOp::String:
    case IrOp::Boolean:
        return true;
    case IrOp::Load:
        return operand.operands.empty() && operand.symbol != no_symbol &&
               symbol(operand.symbol).kind == SymbolKind::Local && symbol(operand.symbol).constant;
    default:
        return operand.type.kind == TypeKind::Module;
    }
}

// `a, b = x, y;` and `a, b = pair;`, in three phases. (1) Each place, left to
// right: its receivers and indices are evaluated and kept, so that an
// element place keeps its collection and its index, never an element's
// address. An object that holds a field place is of a class type, which never
// holds nil (Types.md, Optional types): a place through an optional is E0592,
// as in a single assignment, so no object is checked here. (2) Each value, left to right, into a temporary. (3) Each store or setter
// call, left to right; an element's index is checked against its
// collection's length at its store. A trap in (1) or (2) leaves every place
// as it was; a trap at store k leaves the stores before it done. `_` takes
// no place: its value is evaluated in (2) and dropped.
IrNode Lowering::multiple_assignment(const Statement& stmt, Context& context) {
    const auto places = stmt.targets;
    const auto values = stmt.expressions.size() - places;
    const auto places_span = join_spans(stmt.expressions.front().span, stmt.expressions[places - 1].span);
    const auto values_span = join_spans(stmt.expressions[places].span, stmt.expressions.back().span);
    if (values != places && values != 1) {
        throw Diagnostic(values_span, plural(values, "value") + " for " + plural(places, "place"))
            .with_code("E0436")
            .label(plural(values, "value"))
            .label(places_span, plural(places, "place"))
            .note("a list of values after '=' gives one value to each place, in order")
            .help("write one value for each place, or a single tuple value");
    }
    auto result = node(IrOp::Block, stmt.span);
    std::vector<std::optional<IrNode>> destinations(places);
    std::unordered_map<std::string, std::size_t> written;
    // The temporaries of bindings read in (1) since an operand that may run
    // code was evaluated.
    std::map<SymbolId, IrNode> loaded;
    for (std::size_t index = 0; index < places; ++index) {
        const auto& target = stmt.expressions[index];
        if (target.kind == ExprKind::Name && target.text == "_") continue;
        auto destination = place_expression(target, context);
        if (const auto key = place_key(destination)) {
            if (const auto [first, added] = written.emplace(*key, index); !added) {
                const auto text = source_text(target.span).value_or("this place");
                throw Diagnostic(target.span, "'" + text + "' is assigned twice in one multiple assignment")
                    .with_code("E0598")
                    .label("assigned again here")
                    .label(stmt.expressions[first->second].span, "first assigned here")
                    .note("the stores run from left to right, so the later store would replace the earlier one")
                    .help("assign each place once, or write the assignments as statements of their own");
            }
        }
        if (!deferred_assignments_.contains(&target)) place(destination);
        if (destination.op == IrOp::Load && !destination.operands.empty() &&
            destination.operands.front().type.kind != TypeKind::Module) {
            auto discard = node(IrOp::Discard, destination.operands.front().span);
            discard.operands.push_back(std::move(destination.operands.front()));
            result.body.push_back(std::move(discard));
            destination.operands.clear();
            loaded.clear();
        } else if (destination.op == IrOp::Index || destination.op == IrOp::Field) {
            for (auto& operand : destination.operands) {
                if (fixed_operand(operand)) continue;
                // A binding read again before anything else ran has the
                // value it had: its temporary serves again, so `r.a, r.b,
                // r.c` keeps `r` once.
                const bool plain = operand.op == IrOp::Load && operand.operands.empty() && operand.symbol != no_symbol;
                if (plain) {
                    if (const auto found = loaded.find(operand.symbol); found != loaded.end()) {
                        operand = found->second;
                        continue;
                    }
                } else {
                    loaded.clear();
                }
                const auto read = operand.symbol;
                operand = save_temporary(std::move(operand), result.body, context, "$place");
                if (plain) loaded.emplace(read, operand);
            }
        }
        destinations[index] = std::move(destination);
    }
    std::vector<std::optional<IrNode>> sources(places);
    if (values == places) {
        for (std::size_t index = 0; index < places; ++index) {
            const auto& expr = stmt.expressions[places + index];
            if (!destinations[index]) {
                auto discard = node(IrOp::Discard, expr.span);
                discard.operands.push_back(value(expr, context));
                result.body.push_back(std::move(discard));
                continue;
            }
            const auto& destination = *destinations[index];
            if ((destination.op == IrOp::Load || destination.op == IrOp::Field) && destination.symbol != no_symbol)
                expected_origin_ = ExpectedOrigin{name_span(destination.symbol),
                                                  "'" + symbol(destination.symbol).name +
                                                      "' is declared here with type " + describe(destination.type)};
            auto source = value(expr, context, &destination.type);
            require_scope_local(destination, source.type, source.span, context);
            // A value that is the same whenever it is evaluated, such as
            // `instance` in a constructor, is evaluated at its store, where
            // the analyses see it stored (nil_table's instance-stored).
            sources[index] = fixed_operand(source) ? std::move(source)
                                                   : save_temporary(std::move(source), result.body, context, "$value");
        }
    } else {
        const auto& expr = stmt.expressions[places];
        const bool every = std::ranges::all_of(destinations, [](const auto& place) { return place.has_value(); });
        if (expr.kind == ExprKind::Collection) note_bracket_literal(expr);
        // A tuple written in place is typed against the places; any other
        // value has its own type, and each element is checked against its
        // place's type below, so an element may be a subtype of it.
        IrNode source;
        if (every && expr.kind == ExprKind::Collection) {
            IrType expected{TypeKind::Tuple, {}, no_symbol, {}};
            for (const auto& destination : destinations) expected.arguments.push_back(destination->type);
            source = tuple(expr, context, &expected);
        } else {
            source = expr.kind == ExprKind::Collection ? tuple(expr, context, nullptr) : value(expr, context);
        }
        if (source.type.kind != TypeKind::Tuple || source.type.arguments.size() != places)
            throw Diagnostic(expr.span, "a multiple assignment of " + plural(places, "place") +
                                        " requires " + std::to_string(places) + " values or a tuple of " +
                                        std::to_string(places) + " elements")
                .with_code("E0426")
                .label("this is " + describe(source.type))
                .label(places_span, plural(places, "place"));
        const auto tuple_type = source.type;
        const auto saved = save_temporary(std::move(source), result.body, context, "$tuple");
        for (std::size_t index = 0; index < places; ++index) {
            if (!destinations[index]) continue;
            auto element = node(IrOp::Project, expr.span, tuple_type.arguments[index]);
            element.text = std::to_string(index);
            element.operands.push_back(saved);
            require_type(element.type, destinations[index]->type, expr.span);
            require_scope_local(*destinations[index], element.type, expr.span, context);
            sources[index] = std::move(element);
        }
    }
    for (std::size_t index = 0; index < places; ++index) {
        if (!destinations[index]) continue;
        result.body.push_back(
            store_place(std::move(*destinations[index]), std::move(*sources[index]), stmt.expressions[index].span));
    }
    return result;
}
