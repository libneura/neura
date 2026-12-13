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
// `use` is what the place undergoes: "assigned", or "borrowed" for an `&R`
// argument or a `mut` call's receiver.
void Lowering::check_record_place(const IrNode& destination, const Context* context, std::string_view use) const {
    const IrNode* at = &destination;
    for (; record_component_place(*at); at = &at->operands.front()) {
        const auto& component = symbol(at->symbol);
        const auto& holder = at->operands.front();
        if (!component.constant) continue;
        auto error = at == &destination
            ? Diagnostic(at->span, "a 'last' component of a record cannot be " + std::string(use)).with_code("E0402")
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
        return Diagnostic(destination.span, "a record's component is " + std::string(use) +
                                                " through a writable place, and " + std::move(what)).with_code("E0402");
    };
    switch (root.op) {
    case IrOp::Index:
        if (!root.operands.empty() && table_type(root.operands.front().type))
            throw writable_through("this record belongs to an immutable table");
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
        // A binding that lowering made, such as the present value of `?.`.
        if (root.op == IrOp::Load && target.name.starts_with("$")) break;
        if (!target.constant) return;
        const std::string kind = root.op == IrOp::Field ? "field" : "binding";
        auto error = writable_through("'" + target.name + "' is a " +
                                      (last_binding(target) ? "'last' " : "constant ") + kind)
                         .label(root.span, use == "assigned" ? "cannot be assigned" : "cannot be changed");
        if (!target.span.file.empty()) error.label(name_span(root.symbol), "declared here");
        if (const auto keyword = const_spans_.find(root.symbol);
            root.op == IrOp::Load && keyword != const_spans_.end() && user_source(keyword->second.file) &&
            source_text(keyword->second) == "const")
            error.suggest("consider declaring it with 'let'", keyword->second, "let", Applicability::MaybeIncorrect);
        throw error;
    }
    case IrOp::EnumProject:
        // A narrowed optional's payload: a test narrows reads, and a read
        // is a copy of the record, not a place in the optional (E0592 for
        // an assignment, Types.md, Narrowing).
        if (!root.operands.empty() && optional_payload(root.operands.front().type)) {
            const auto written = source_text(root.span).value_or("x");
            throw writable_through("a test narrows reads of '" + written + "', and a read of the optional's "
                                   "record is a copy, not a place")
                .label(root.span, "a copy of the payload")
                .help("copy the record into a 'let' binding, as in 'let copy = " + written +
                      ";', " + std::string(use == "assigned" ? "assign" : "borrow") + " the component of the copy, and assign the copy back to '" +
                      written + "'");
        }
        break;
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
        // The other components are read at their types: resolved here,
        // since nothing else in this file may have read them yet (a record
        // declared in another file, or later in this one).
        resolve(field);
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
    return function < program_.symbols.size() && has_attribute(symbol(function), AttributeId::FunctionMut);
}

// `mut` before a member of a record's body: a method, not static, of a
// record that is not generic (E0274).
void Lowering::declare_mut_method(SymbolId id, const Declaration& decl, SymbolId record) {
    const auto at = *decl.mut_word;
    if (decl.kind != DeclKind::Function || decl.static_member || decl.component || decl.name == "init")
        throw Diagnostic(at, "'mut' does not apply to this declaration").with_code("E0274")
            .label("'mut' marks a method of a record");
    // A `mut` method's receiver is the caller's place, which a generator's
    // state would outlive.
    if (decl.generator)
        throw Diagnostic(decl.generator_keyword.value_or(at), "a 'mut' method cannot be a generator")
            .with_code("E0477")
            .label("'yield' would keep the caller's place borrowed past the call")
            .label(at, "'mut' borrows the caller's place for the call")
            .help("collect the values in a list, or make the method not 'mut'");
    (void)id;
    (void)record;
}

// When the `mut` method `id` is resolved: the box through which it borrows
// its record.
void Lowering::resolve_mut_method(SymbolId id, const Declaration& decl) {
    if (!decl.mut_word) return;
    const auto record = symbol(id).owner;
    resolve(record);
    if (implements_requirement(id))
        throw Diagnostic(*decl.mut_word, "a 'mut' method does not implement an interface's requirement")
            .with_code("E0274")
            .label("'" + decl.name + "' is required by an interface that '" + symbol(record).name + "' implements")
            .help("an interface's method is called on a copy of the record; remove 'mut', or rename the method");
    const auto box = primitive_reference(symbol(record).type, *decl.mut_word);
    set_attribute(symbol(id), AttributeId::FunctionMut, attribute_type(box));
}

// A record is borrowed by a parameter, `&R`, and by a `mut` method's
// receiver, for one call (Types.md, Records); a stored record borrow, of a
// field, a binding or a result, is not in this release (E0428).
void Lowering::reject_stored_record_borrow(const IrType& type, const Span& span, const char* what) const {
    if (!is_primitive_reference(type) || type.symbol == no_symbol) return;
    const auto value = own_member(type.symbol, "$value");
    if (value == no_symbol) return;
    // `&T` of a type parameter is the type of a parameter or a binding: at
    // an instance it may borrow a record, which only those may.
    if (std::string_view(what) != "a binding" && mentions_type_parameter(symbol(value).type)) {
        const auto written = "'&" + describe(symbol(value).type) + "'";
        throw Diagnostic(span, written + " borrows a type parameter, and it is the type of " + what)
            .with_code("E0428")
            .label("an instance may borrow a record here")
            .help("take " + written + " as a parameter");
    }
    if (symbol(value).type.kind != TypeKind::Record) return;
    throw Diagnostic(span, "a record is borrowed only by a parameter, and '" + describe(type) + "' is the type of " +
                               what).with_code("E0428")
        .label("a stored record borrow")
        .help("take '" + describe(type) + "' as a parameter, or hold a copy of the record");
}

// A lambda, a `new func` or a bound method that captures a record borrow
// (E0428): the capture is a field of the closure, which may outlive the call
// that the borrow lasts for. Whether it does is not looked at: a closure that
// is only called within that call is refused too. `&T` of a type parameter is
// refused at an instance whose `T` is a record (specialize.cpp).
bool Lowering::record_borrow(const IrType& type) const {
    if (!is_primitive_reference(type) || type.symbol == no_symbol) return false;
    const auto value = own_member(type.symbol, "$value");
    return value != no_symbol && symbol(value).type.kind == TypeKind::Record;
}

void Lowering::reject_captured_record_borrow(const IrType& type, const Span& span) const {
    if (!record_borrow(type)) return;
    throw Diagnostic(span, "a record is borrowed only by a parameter, and '" + describe(type) +
                               "' is the type of a lambda's capture").with_code("E0428")
        .label("the borrow is captured here")
        .note("a lambda may outlive the call that the borrow lasts for")
        .help("copy the record into a local before the lambda, or give the lambda an '" + describe(type) +
              "' parameter");
}

// The receiver of a call of the `mut` method `method`: a writable place,
// which the call borrows (Types.md, Records): a `let` local, parameter,
// global or static, a `let` field of a class instance, a record that an `&R`
// parameter borrows, or the receiver of the `mut` method being lowered
// (E0402). An element and a record's component are places that a borrow
// does not reach yet.
void Lowering::check_mut_receiver(const IrNode& receiver, SymbolId method, const Context& context) {
    const auto called = [&](std::string what) {
        return Diagnostic(receiver.span, "the 'mut' method '" + symbol(method).name +
                                             "' is called on a writable place, and " + std::move(what))
            .with_code("E0402");
    };
    switch (receiver.op) {
    case IrOp::Receiver:
        if (context.function != no_symbol && mut_method(context.function)) return;
        throw called("an ordinary method's receiver is a copy of the record")
            .label("a copy taken at the call")
            .help("declare the calling method 'mut' as well");
    case IrOp::Index:
        if (!receiver.operands.empty() && table_type(receiver.operands.front().type))
            throw called("this record belongs to an immutable table");
        // An element of an array or a list, borrowed in place for the call.
        if (receiver.operands.size() == 2 && (receiver.operands.front().type.kind == TypeKind::Array ||
                                              receiver.operands.front().type.kind == TypeKind::List))
            return;
        break;
    case IrOp::Load:
    case IrOp::Field: {
        // A record's component: a place when its components are `let` and
        // the place holding the outermost record is writable.
        if (record_component_place(receiver)) {
            check_record_place(receiver, &context, "borrowed");
            const auto* root = &receiver;
            while (record_component_place(*root)) root = &root->operands.front();
            if (root->type.kind == TypeKind::Record) primitive_reference(root->type, receiver.span);
            return;
        }
        if (receiver.symbol == no_symbol) break;
        const auto& target = symbol(receiver.symbol);
        if (target.name.starts_with("$capture"))
            throw called("a lambda's captured binding is a copy that cannot be changed").label("captured here");
        // The record an `&R` parameter borrows.
        if (receiver.op == IrOp::Field && is_primitive_reference(receiver.operands.front().type) &&
            receiver.symbol == reference_field(receiver.operands.front().type))
            return;
        // A binding that lowering made, such as the present value of `?.`.
        if (target.name.starts_with("$")) break;
        if (receiver.op == IrOp::Field && receiver.text == "$accessor") break;
        if (!target.constant) return;
        const std::string kind = receiver.op == IrOp::Field ? "field" : "binding";
        auto error = called("'" + target.name + "' is a " + (last_binding(target) ? "'last' " : "constant ") + kind)
                         .label("cannot be changed");
        if (!target.span.file.empty()) error.label(name_span(receiver.symbol), "declared here");
        if (const auto keyword = const_spans_.find(receiver.symbol);
            receiver.op == IrOp::Load && keyword != const_spans_.end() && user_source(keyword->second.file) &&
            source_text(keyword->second) == "const")
            error.suggest("consider declaring it with 'let'", keyword->second, "let", Applicability::MaybeIncorrect);
        throw error;
    }
    default:
        break;
    }
    throw called("this is a value, not a place")
        .label("a temporary record")
        .help("hold the record in a 'let' binding and call the method there");
}

// The storage that `place` names, as a path from its root binding, when a
// borrow of it can be compared (Types.md, Exclusivity): a binding, the
// storage an `&` binding borrows, the receiver, and fields and components
// below them, separated by '.'. Any other place names nothing comparable.
std::optional<std::string> Lowering::borrowed_place(const IrNode& place) const {
    switch (place.op) {
    case IrOp::ScopedValue:
        if (place.body.empty()) return std::nullopt;
        return borrowed_place(place.body.back());
    case IrOp::ReferencePlace:
        if (place.operands.size() != 1) return std::nullopt;
        return borrowed_place(place.operands.front());
    case IrOp::Receiver:
        return std::string("instance");
    case IrOp::Index: {
        // Every element of one array or list is one place: two indices
        // cannot be shown distinct.
        if (place.operands.size() != 2) return std::nullopt;
        auto container = borrowed_place(place.operands.front());
        if (!container) return std::nullopt;
        // An array or a list is a reference: its elements are not inline in
        // what holds it ("->", place_contains).
        return *container + "->[]";
    }
    case IrOp::Load:
        // A static or a global is one storage whatever qualifies it: a
        // module, or an object whose value is discarded.
        if (place.symbol == no_symbol) return std::nullopt;
        return (is_primitive_reference(place.type) ? "&" : "") + std::to_string(place.symbol);
    case IrOp::Field: {
        if (place.symbol == no_symbol || place.operands.size() != 1) return std::nullopt;
        const auto& holder = place.operands.front();
        // A read through an `&` binding names the storage it borrows.
        if (is_primitive_reference(holder.type) && place.symbol == reference_field(holder.type))
            return borrowed_place(holder);
        auto root = borrowed_place(holder);
        if (!root) return std::nullopt;
        // A field of a class or interface reference lies behind it, not
        // inline in what holds the reference.
        const bool inline_holder = holder.type.kind == TypeKind::Record || holder.type.kind == TypeKind::Tuple;
        return *root + (inline_holder ? "." : "->") + std::to_string(place.symbol);
    }
    default:
        return std::nullopt;
    }
}

// The borrows that one call makes (Types.md, Exclusivity): each argument to
// a `&T` or `&R` parameter, each argument of a variadic tail of `&T`
// elements, and the receiver of a `mut` method. A call through a function
// value takes its parameters' types from the value's type.
std::vector<Lowering::CallBorrow> Lowering::call_borrows(const IrNode& call) const {
    std::vector<CallBorrow> result;
    const auto add = [&](const IrNode& place, bool receiver) {
        if (auto path = borrowed_place(place)) result.push_back({std::move(*path), &place, receiver});
    };
    // A variadic tail of borrows is one Collection of places.
    const auto add_tail = [&](const IrNode& pack, const IrType& type) {
        if (pack.op != IrOp::Collection || type.arguments.empty() || !is_primitive_reference(type.arguments.front()))
            return;
        for (const auto& element : pack.operands) add(element, false);
    };
    if (call.op == IrOp::CallClosure) {
        if (call.operands.empty()) return result;
        const auto& signature = call.operands.front().type.arguments;
        for (std::size_t i = 1; i < call.operands.size() && i <= signature.size(); ++i)
            if (is_primitive_reference(signature[i - 1])) add(call.operands[i], false);
        return result;
    }
    if ((call.op != IrOp::Call && call.op != IrOp::VirtualCall && call.op != IrOp::ExternalCall &&
         call.op != IrOp::BaseInitialize && call.op != IrOp::Allocate && call.op != IrOp::ConformanceCall) ||
        call.symbol == no_symbol || call.symbol >= program_.symbols.size())
        return result;
    const auto& target = symbol(call.symbol);
    const auto& parameters = target.parameters;
    if (call.operands.size() < parameters.size()) return result;
    const auto leading = call.operands.size() - parameters.size();
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
        if (i < leading) {
            if (i == 0 && mut_method(call.symbol)) add(call.operands[i], true);
            continue;
        }
        const auto& type = symbol(parameters[i - leading]).type;
        if (is_primitive_reference(type))
            add(call.operands[i], false);
        else if (target.variadic != VariadicKind::None && i + 1 == call.operands.size())
            add_tail(call.operands[i], type);
    }
    return result;
}

namespace {

// Whether the path `inner` is `outer` or lies inside it: a component below
// it through inline storage only. A place does not contain what lies behind
// a class or list reference ("->") below it (Types.md,
// Exclusivity: a reference is not the storage), though two places behind
// one reference are compared.
bool place_contains(const std::string& outer, const std::string& inner) {
    if (inner == outer) return true;
    if (inner.size() <= outer.size() || !inner.starts_with(outer)) return false;
    const auto rest = std::string_view(inner).substr(outer.size());
    if (rest.front() != '.' && rest.front() != '-') return false;
    return rest.find("->") == std::string_view::npos;
}

// Whether two paths reach elements of one array or list, whatever follows
// the element: `&xs[i].a` and `&xs[j].b` may be one element's components.
bool same_elements(const std::string& first, const std::string& second) {
    for (auto at = first.find("[]"); at != std::string::npos; at = first.find("[]", at + 2))
        if (second.starts_with(first.substr(0, at + 2))) return true;
    return false;
}

}  // namespace

// The source text of a borrowed place, as written, for a message.
std::string Lowering::borrowed_text(const IrNode& place) const {
    if (place.op == IrOp::Receiver) return "instance";
    if (place.op == IrOp::ReferencePlace && place.operands.size() == 1) return borrowed_text(place.operands.front());
    if (place.op == IrOp::ScopedValue && !place.body.empty()) return borrowed_text(place.body.back());
    if (auto text = source_text(place.span); text && !text->empty()) return *text;
    return "this place";
}

// The array or list whose element `place` reaches, nearest to the root
// binding, or null.
const IrNode* Lowering::borrowed_container(const IrNode& place) const {
    const IrNode* found = nullptr;
    for (const auto* at = &place;;) {
        if (at->op == IrOp::ScopedValue && !at->body.empty()) {
            at = &at->body.back();
            continue;
        }
        if (at->operands.empty()) return found;
        if (at->op == IrOp::Index) found = &at->operands.front();
        else if (at->op != IrOp::Field && at->op != IrOp::ReferencePlace) return found;
        at = &at->operands.front();
    }
}

// Two borrows in one call conflict when they name the same storage or one
// contains the other (E0599): the `&` arguments and a `mut` method's
// receiver. Any two places under elements of one array or list conflict.
// Different paths below one binding otherwise do not conflict, and places
// whose storage cannot be named, such as fields of two objects, are not
// compared.
void Lowering::check_exclusive_borrows(const IrNode& call) const {
    const auto borrows = call_borrows(call);
    for (std::size_t i = 0; i < borrows.size(); ++i)
        for (std::size_t j = i + 1; j < borrows.size(); ++j) {
            // A receiver comes first among the operands, so it is `first`.
            const auto& first = borrows[i];
            const auto& second = borrows[j];
            const bool elements = same_elements(first.path, second.path);
            if (!elements && !place_contains(first.path, second.path) && !place_contains(second.path, first.path))
                continue;
            const auto first_text = borrowed_text(*first.place);
            const auto second_text = borrowed_text(*second.place);
            // One storage written twice, or written two ways (`c.s` and `C.s`
            // for a static); two elements of one list are not known to be one.
            const bool same = first.path == second.path && (first_text == second_text || !elements);
            const std::string role = first.receiver ? "the 'mut' receiver " : "";
            auto error = Diagnostic(second.place->span, "two borrows of one call overlap").with_code("E0599");
            if (same) {
                error.label(first.place->span, role + "'" + first_text + "' is borrowed here")
                    .label(first_text == second_text ? "'" + second_text + "' is borrowed again here"
                                                     : "'" + second_text + "' is the same place, borrowed again here")
                    .note("each borrow is the place itself for the call, so a write through one changes what "
                          "the other holds");
            } else if (elements) {
                const auto* container = borrowed_container(*second.place);
                const auto container_text = container ? borrowed_text(*container) : std::string("one array or list");
                error.label(first.place->span, role + "'" + first_text + "' is borrowed here")
                    .label("'" + second_text + "' is borrowed here")
                    .note("both are under elements of '" + container_text + "', and places under elements of one "
                          "array or list always conflict in this revision, whatever their indices");
            } else {
                const bool outer_first = place_contains(first.path, second.path);
                error.label(first.place->span, role + "'" + first_text + "' is borrowed here")
                    .label("'" + second_text + "' is borrowed here")
                    .note("'" + (outer_first ? first_text : second_text) + "' contains '" +
                          (outer_first ? second_text : first_text) + "', and each borrow is the place itself for "
                          "the call, so a write through one changes what the other holds");
            }
            if (first.receiver) {
                error.help("copy the argument into a 'let' binding first, as in 'let copy = " + second_text +
                           ";', and pass '&copy'");
            } else if (elements && !same && first.path.ends_with("[]") && second.path.ends_with("[]")) {
                // Two whole elements: the exchange that needs no borrow.
                error.help("to exchange the two elements, assign them together, which borrows nothing: '" +
                           first_text + ", " + second_text + " = " + second_text + ", " + first_text + ";'");
                error.help("otherwise copy one element into a 'let' binding, pass that, and assign it back");
            } else if (same) {
                error.help("pass a copy where the callee only reads the value; otherwise copy one of them into a "
                           "'let' binding, pass that, and assign it back");
            } else {
                error.help("copy one of them into a 'let' binding, pass that, and assign it back");
            }
            throw error;
        }
}

// A deferred or spawned call saves its receiver and arguments, so a `mut`
// method's receiver would be a saved copy, not the caller's place (E0402).
void Lowering::reject_saved_mut_call(const IrNode& call, const Span& span, const char* how) const {
    const auto* target = &call;
    while (target->op == IrOp::ScopedValue && !target->body.empty()) target = &target->body.back();
    if ((target->op != IrOp::Call && target->op != IrOp::VirtualCall) || !mut_method(target->symbol)) return;
    throw Diagnostic(span, std::string("a call of the 'mut' method '") + symbol(target->symbol).name + "' is not " +
                               how).with_code("E0402")
        .label("its receiver would be saved as a copy of the record")
        .help("call it directly, or call a function that takes the record as an '&' parameter");
}

// Whether the `mut` method `method` has the name of a member of an
// interface that its record implements: a requirement is called on a value,
// never on a borrowed place (E0274).
bool Lowering::implements_requirement(SymbolId method) const {
    const auto record = symbol(method).owner;
    std::vector<SymbolId> pending;
    for (const auto& interface : symbol(record).interfaces) pending.push_back(interface.symbol);
    std::set<SymbolId> seen;
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        if (current == no_symbol || !seen.insert(current).second) continue;
        if (own_member(current, symbol(method).name) != no_symbol) return true;
        for (const auto& base : symbol(current).interfaces) pending.push_back(base.symbol);
    }
    return false;
}

// A lambda in a `mut` method that reads or writes `instance`, a component or
// a method of it (E0452). The receiver is the caller's place, and a lambda
// would hold it beyond the borrow or see a copy that the method changes
// afterwards; a local copy written before the lambda is what it captures.
void Lowering::reject_captured_mut_receiver(SymbolId record, const Span& span, const Context& context) const {
    if (symbol(record).type.kind != TypeKind::Record) return;
    const auto* outer = &context;
    while (outer->closure) outer = &outer->closure->enclosing;
    if (outer->function == no_symbol || !mut_method(outer->function)) return;
    auto written = source_text(span).value_or("instance");
    if (written != "instance" && own_member(record, written) == no_symbol) written = "instance";
    if (written != "instance" && symbol(own_member(record, written)).kind != SymbolKind::Field) written = "instance";
    throw Diagnostic(span, "a lambda in the 'mut' method '" + symbol(outer->function).name +
                               "' uses its receiver, which is the caller's borrowed place").with_code("E0452")
        .label("'" + written + "' is used through the borrowed receiver here")
        .note("a lambda in a 'mut' method cannot capture 'instance' or its components in this release")
        .help("copy it into a local before the lambda, as in 'const s = " + written +
              ";', and use the local in the lambda");
}

// Whether `place` is an element of an array or a list that the record
// borrow `type` takes, or a record's component of any type that the borrow
// `type` takes, in place (Types.md, Records and Exclusivity): the borrow is a
// view of the container or of the box of the record holding the component.
bool Lowering::record_view_place(const IrNode& place, const IrType& type) const {
    if (!is_primitive_reference(type) || type.symbol == no_symbol) return false;
    if (reference_field(type) == no_symbol) return false;
    const auto held = borrowed_type(type);
    if (place.type != held) return false;
    // A component of any type: `&p.x` borrows through the record's box.
    if (record_component_place(place)) return true;
    if (held.kind != TypeKind::Record) return false;
    return place.op == IrOp::Index && place.operands.size() == 2 &&
           (place.operands.front().type.kind == TypeKind::Array || place.operands.front().type.kind == TypeKind::List);
}

// The borrow of an element or a record's component (E0402 when a component
// on the path is `last` or the outermost record's place is not writable).
// A component borrows through the box of the record that holds it.
IrNode Lowering::bind_record_view(IrNode place, const IrType& type, const Context* context) {
    if (place.op == IrOp::Index && table_type(place.operands.front().type))
        throw Diagnostic(place.span, "cannot borrow an element of an immutable table").with_code("E0402");
    if (record_component_place(place)) {
        check_record_place(place, context, "borrowed");
        if (const auto& root = record_place_root(place); root.type.kind == TypeKind::Record)
            primitive_reference(root.type, place.span);
    }
    auto result = node(IrOp::ReferencePlace, place.span, type);
    result.operands.push_back(std::move(place));
    return result;
}

// A local '&T' binding takes a record's component only under a place that
// is not an array's or a list's element (Types.md, Primitive references):
// such an element is borrowed by a call's argument (E0428). A returned
// borrow of one is E0452, and an enum payload's is used in its frame.
void Lowering::refuse_element_binding(const IrNode& bound) const {
    if (bound.op != IrOp::ReferencePlace || bound.symbol != no_symbol || bound.operands.size() != 1) return;
    const auto* at = &bound.operands.front();
    while (at->op == IrOp::ScopedValue && !at->body.empty()) at = &at->body.back();
    if (!record_component_place(*at) || borrowed_type(bound.type).kind == TypeKind::Record) return;
    const auto* root = at;
    while (record_component_place(*root)) {
        root = &root->operands.front();
        while (root->op == IrOp::ScopedValue && !root->body.empty()) root = &root->body.back();
    }
    if (root->op != IrOp::Index) return;
    const auto written = source_text(at->span).value_or("xs[i].x");
    throw Diagnostic(at->span, "a local '&T' binding does not take a component under an array or list element")
        .with_code("E0428")
        .label("a component of an element")
        .help("pass '&" + written + "' as a call's argument, which borrows it for the call, or copy it into a "
              "'let' binding and assign it back");
}
