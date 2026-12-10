// Stores through a record's components (Types.md, Records): `p.x = v`,
// `h.p.x += v`, `xs[i].inner.x++`. A record is a value held in its words, so
// a store to one component is a store of the whole record into the place that
// holds it, rebuilt from the place's words with the one component replaced.
// The expansion uses only operations that a whole assignment and `with` use:
// a Store of an Allocate of the record's header constructor into the root
// place, whose other components are Field reads of a saved copy.
//
// Order: the root's receivers and indices once, left to right (when the place
// is lowered), then the value, then the root's words are read and the rebuilt
// record is stored, with nothing but reads of that copy in between. So a
// write that the value makes to another component of the same place is kept,
// and an element's bounds are checked at that read, just before the store.

// Whether `place` is a component of a record value: a Field whose receiver
// has a record type.
bool Lowering::record_component_place(const IrNode& place) const {
    return place.op == IrOp::Field && place.symbol != no_symbol && place.operands.size() == 1 &&
           place.operands.front().type.kind == TypeKind::Record;
}

// The node under a chain of record components: the place that holds the
// outermost record.
IrNode& Lowering::record_place_root(IrNode& place) const {
    auto* at = &place;
    while (record_component_place(*at)) at = &at->operands.front();
    return *at;
}

// The record's header constructor, which assigns each component once.
bool Lowering::header_component_store(const IrNode& destination, const Context& context) const {
    return record_component_place(destination) && destination.operands.front().op == IrOp::Receiver &&
           context.function != no_symbol && symbol(context.function).name == "init" &&
           symbol(context.function).owner == symbol(destination.symbol).owner;
}

// A component can be assigned when every component on the path is `let` and
// the place holding the outermost record is writable (E0402).
void Lowering::check_record_place(const IrNode& destination, const Context* context) const {
    const IrNode* at = &destination;
    for (; record_component_place(*at); at = &at->operands.front()) {
        const auto& component = symbol(at->symbol);
        const auto& holder = at->operands.front();
        if (!component.constant) continue;
        auto error = at == &destination
            ? Diagnostic(at->span, "a 'last' component of a record cannot be assigned").with_code("E0402")
            : Diagnostic(destination.span, "'" + component.name + "' is a 'last' component, so the record it "
                                           "holds cannot be changed in place").with_code("E0402")
                  .label(at->span, "'" + component.name + "' is reached here");
        if (!component.span.file.empty()) error.label(name_span(at->symbol), "declared here");
        error.help("build a changed copy with 'with(" + source_text(holder.span).value_or("value") + ") { " +
                   component.name + ": ... }'");
        throw error;
    }
    const auto& root = *at;
    const auto writable_through = [&](std::string what) {
        return Diagnostic(destination.span, "a record's component is assigned through a writable place, and " +
                                                std::move(what)).with_code("E0402");
    };
    switch (root.op) {
    case IrOp::Index:
        // An element of an array or a list, which element assignment writes.
        if (!root.operands.empty() && (root.operands.front().type.kind == TypeKind::Array ||
                                       root.operands.front().type.kind == TypeKind::List))
            return;
        break;
    case IrOp::Receiver:
        if (context && context->function != no_symbol && mut_method(context->function)) return;
        throw writable_through("an ordinary method's receiver is a copy of the record")
            .label(root.span, "a copy taken at the call")
            .help("declare the method 'mut' to change the caller's record");
    case IrOp::Load:
    case IrOp::Field: {
        if (root.symbol == no_symbol) break;
        const auto& target = symbol(root.symbol);
        if (target.name.starts_with("$capture"))
            throw writable_through("a lambda's captured binding is a copy that cannot be assigned")
                .label(root.span, "captured here");
        if (root.op == IrOp::Field && root.text == "$accessor") break;
        if (!target.constant) return;
        const std::string kind = root.op == IrOp::Field ? "field" : "binding";
        auto error = writable_through("'" + target.name + "' is a " +
                                      (last_binding(target) ? "'last' " : "constant ") + kind)
                         .label(root.span, "cannot be assigned");
        if (!target.span.file.empty()) error.label(name_span(root.symbol), "declared here");
        if (const auto keyword = const_spans_.find(root.symbol);
            root.op == IrOp::Load && keyword != const_spans_.end() && user_source(keyword->second.file) &&
            source_text(keyword->second) == "const")
            error.suggest("consider declaring it with 'let'", keyword->second, "let", Applicability::MaybeIncorrect);
        throw error;
    }
    case IrOp::VirtualCall:
        // A field with accessors, read through its getter.
        if (root.symbol != no_symbol && has_attribute(symbol(root.symbol), AttributeId::AccessorOf))
            throw writable_through("a field with accessors yields a value through its getter")
                .label(root.span, "read through its getter here")
                .help("read the record into a 'let' binding, change it there, and assign it back");
        break;
    default:
        break;
    }
    throw writable_through("this is a value, not a place")
        .label(root.span, "a temporary record")
        .help("hold the record in a 'let' binding, change it there, and store it back");
}

// Saves the receivers and indices of the place under `place`'s components,
// each once, so that the place is read and stored without evaluating them
// again.
void Lowering::capture_record_root(IrNode& place, std::vector<IrNode>& instructions, Context& context) {
    auto& root = record_place_root(place);
    if (root.op == IrOp::Load && !root.operands.empty() && root.operands.front().type.kind != TypeKind::Module) {
        auto discard = node(IrOp::Discard, root.operands.front().span);
        discard.operands.push_back(std::move(root.operands.front()));
        instructions.push_back(std::move(discard));
        root.operands.clear();
    } else if (root.op == IrOp::Index || root.op == IrOp::Field) {
        for (auto& operand : root.operands)
            operand = save_temporary(std::move(operand), instructions, context, "$update_place");
    }
}

// `place` read from the saved copy `old` of its root.
IrNode Lowering::record_place_from(const IrNode& place, const IrNode& old) const {
    if (!record_component_place(place)) return old;
    auto result = place;
    result.operands.front() = record_place_from(place.operands.front(), old);
    return result;
}

// The record under `place`'s component, rebuilt with that component
// replaced by `replacement`, then the records around it, up to the root.
IrNode Lowering::rebuilt_record(const IrNode& place, IrNode replacement, const IrNode& old) {
    const auto& holder = place.operands.front();
    const auto type = holder.type;
    const auto record = type.symbol;
    const auto arguments = receiver_arguments(type, record);
    const auto constructor = own_member(record, "init");
    resolve(constructor);
    auto allocation = node(IrOp::Allocate, place.span, type);
    allocation.symbol = constructor;
    const auto held = record_place_from(holder, old);
    for (const auto field : record_fields(program_, record)) {
        if (field == place.symbol) {
            allocation.operands.push_back(std::move(replacement));
            continue;
        }
        auto read = node(IrOp::Field, place.span, substitute(symbol(field).type, arguments));
        read.symbol = field;
        read.operands.push_back(held);
        allocation.operands.push_back(std::move(read));
    }
    if (!record_component_place(holder)) return allocation;
    return rebuilt_record(holder, std::move(allocation), old);
}

// The store of `value` into the component `place`, whose root's receivers
// and indices capture_record_root saved: the value, then the root's words,
// then the rebuilt record into the root.
void Lowering::store_record_component(IrNode place, IrNode value, const Span& span,
                                      std::vector<IrNode>& instructions, Context& context) {
    auto replacement = save_temporary(std::move(value), instructions, context, "$component.value");
    const auto root = record_place_root(place);
    auto old = save_temporary(root, instructions, context, "$component.old");
    auto rebuilt = rebuilt_record(place, std::move(replacement), old);
    instructions.push_back(store_place(root, std::move(rebuilt), span));
}

// `place = value` where `place` is a record's component.
IrNode Lowering::assign_record_component(IrNode destination, const Statement& stmt, Context& context) {
    check_record_place(destination, &context);
    auto result = node(IrOp::Block, stmt.span);
    capture_record_root(destination, result.body, context);
    expected_origin_ = ExpectedOrigin{name_span(destination.symbol), "'" + symbol(destination.symbol).name +
                                                                         "' is declared here with type " +
                                                                         describe(destination.type)};
    auto source = value(stmt.expressions[1], context, &destination.type);
    require_scope_local(record_place_root(destination), source.type, source.span, context);
    store_record_component(std::move(destination), std::move(source), stmt.span, result.body, context);
    return result;
}

// A store into a place that capture_place returned: a record's component is
// rebuilt, any other place is stored as store_place stores it.
void Lowering::store_captured(IrNode place, IrNode value, const Span& span, std::vector<IrNode>& instructions,
                              Context& context) {
    if (record_component_place(place)) {
        store_record_component(std::move(place), std::move(value), span, instructions, context);
        return;
    }
    instructions.push_back(store_place(std::move(place), std::move(value), span));
}

// Whether `function` is a `mut` method of a record, whose receiver is the
// caller's place.
bool Lowering::mut_method(SymbolId function) const {
    (void)function;
    return false;
}
