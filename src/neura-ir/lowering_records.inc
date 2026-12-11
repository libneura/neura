// Records (docs/lang/Types.md, Records).
//
// Included by lowering.cpp inside its anonymous namespace: these are members
// of Lowering. A record is declared as a class symbol carrying class.record,
// so that its components (the header's fields), its methods, its static
// members and its interfaces are found as a class's are, but its type has
// the kind Record: a value, never a reference (value_record.hpp). Its one
// constructor is the header's; a construction is written without `new`.
// `equals`, `hash_code` and `to_string` are the intrinsic value members, as
// a tuple's are, so a record declares none of them.

namespace record_syntax {

inline Expr make(ExprKind kind, const Span& span, std::string text = {}, std::vector<Expr> operands = {}) {
    Expr result{kind, span, std::move(text), std::move(operands), {}, std::nullopt};
    return result;
}

inline Expr name(const Span& span, std::string text) { return make(ExprKind::Name, span, std::move(text)); }

inline Expr member(Expr receiver, const std::string& text) {
    const auto span = receiver.span;
    return make(ExprKind::Member, span, text, {std::move(receiver)});
}

// `$instance.field` or `$that.field`.
inline Expr field(const Span& span, const std::string& receiver, const std::string& field) {
    return member(name(span, receiver), field);
}

inline Expr call(Expr callee, std::vector<Expr> arguments = {}) {
    const auto span = callee.span;
    std::vector<Expr> operands{std::move(callee)};
    for (auto& argument : arguments) operands.push_back(std::move(argument));
    auto result = make(ExprKind::Call, span, {}, std::move(operands));
    result.open = span;
    return result;
}

inline Expr binary(std::string op, Expr left, Expr right) {
    const auto span = left.span;
    return make(ExprKind::Binary, span, std::move(op), {std::move(left), std::move(right)});
}

inline Expr conditional(Expr condition, Expr yes, Expr no) {
    const auto span = condition.span;
    return make(ExprKind::Conditional, span, {}, {std::move(condition), std::move(yes), std::move(no)});
}

inline TypeSyntax type(const Span& span, std::string text) { return TypeSyntax{span, std::move(text), {}, {}}; }

inline Expr cast(Expr operand, TypeSyntax target, bool test = false) {
    const auto span = operand.span;
    auto result = make(test ? ExprKind::TypeTest : ExprKind::Cast, span, {}, {std::move(operand)});
    result.type = std::move(target);
    return result;
}

inline Expr string(const Span& span, std::string_view text) {
    std::string literal = "\"";
    for (const char c : text) {
        if (c == '\\' || c == '"') literal += '\\';
        literal += c;
    }
    return make(ExprKind::String, span, literal + "\"");
}

inline Expr integer(const Span& span, std::string digits) { return make(ExprKind::Integer, span, std::move(digits)); }

inline Statement expression_statement(StmtKind kind, Expr value) {
    Statement result{};
    result.kind = kind;
    result.span = value.span;
    result.expressions.push_back(std::move(value));
    return result;
}

inline Statement assignment(Expr place, Expr value) {
    Statement result{};
    result.kind = StmtKind::Assignment;
    result.assignment_operator = "=";
    result.span = place.span;
    result.expressions.push_back(std::move(place));
    result.expressions.push_back(std::move(value));
    return result;
}

inline Statement binding(const Span& span, std::string name, std::optional<TypeSyntax> type, Expr value,
                         bool constant) {
    Statement result{};
    result.kind = StmtKind::Binding;
    result.span = span;
    auto declaration = std::make_unique<Declaration>();
    declaration->kind = DeclKind::Binding;
    declaration->span = span;
    declaration->name = std::move(name);
    declaration->name_span = span;
    declaration->constant = constant;
    declaration->type = std::move(type);
    declaration->initializer = std::move(value);
    result.declaration = std::move(declaration);
    return result;
}

inline Declaration method(const Span& span, std::string name, std::string result_type) {
    Declaration result{};
    result.kind = DeclKind::Function;
    result.span = span;
    result.name = std::move(name);
    result.name_span = span;
    result.exported = true;
    result.override_member = true;
    result.has_body = true;
    result.result_written = true;
    result.generated = true;
    result.type = type(span, std::move(result_type));
    return result;
}

} // namespace record_syntax

bool Lowering::record_class(SymbolId cls) const {
    return cls < program_.symbols.size() && program_.symbols[cls].kind == SymbolKind::Class &&
           has_attribute(program_.symbols[cls], AttributeId::ClassRecord);
}

// The checks of a record's syntax (E0570) and its duplicate components,
// made before any member is declared.
void Lowering::check_record_syntax(const Declaration& decl) const {
    const auto& syntax = *decl.record;
    if (!syntax.problems.empty()) {
        const auto& [span, message] = syntax.problems.front();
        throw Diagnostic(span, "invalid record declaration").with_code("E0570")
            .label(message)
            .help(message.find("implements") != std::string::npos
                      ? "write 'implements' and its interfaces after the components"
                  : message.find("at least one component") != std::string::npos
                      ? "give the record a component, or declare a class, which may have none"
                      : "remove it, or declare a class instead of a record");
    }
    static constexpr std::string_view reserved[] = {"init", "deinit", "equals", "hash_code", "to_string", "instance"};
    std::map<std::string, const Declaration*> seen;
    for (const auto& member : decl.members) {
        const auto where = member.name_span.value_or(member.span);
        if (member.kind == DeclKind::Function && !member.generated &&
            std::ranges::find(reserved, member.name) != std::end(reserved))
            throw Diagnostic(where, "invalid record declaration").with_code("E0570")
                .label(member.name == "init" || member.name == "deinit"
                           ? "a record has no '" + member.name + "': its header is its one constructor"
                           : "'" + member.name + "' is a record's own value member")
                .help(member.name == "init" || member.name == "deinit" ? "remove it, or declare a class"
                                                                       : "rename the method");
        if (member.kind == DeclKind::Binding && !member.component && !member.static_member)
            throw Diagnostic(where, "invalid record declaration").with_code("E0570")
                .label("a record's instance fields are its components")
                .help("declare '" + member.name + "' as a component in the header, or make it 'static'");
        if (member.kind != DeclKind::Binding || !member.component) continue;
        const auto at = member.name_span.value_or(member.span);
        if (std::ranges::find(reserved, member.name) != std::end(reserved))
            throw Diagnostic(at, "invalid record declaration").with_code("E0570")
                .label("a record component cannot be named '" + member.name + "'")
                .help("rename the component");
        // A component named like its record would hide the record's name
        // inside the record's own methods.
        if (member.name == decl.name)
            throw Diagnostic(at, "invalid record declaration").with_code("E0570")
                .label("a record component cannot be named like its record")
                .help("rename the component");
        if (const auto [earlier, added] = seen.emplace(member.name, &member); !added)
            throw Diagnostic(at, "duplicate component '" + member.name + "'").with_code("E0303")
                .label("'" + member.name + "' is declared again here")
                .label(earlier->second->name_span.value_or(earlier->second->span),
                       "'" + member.name + "' is first declared here")
                .help("rename one of them");
    }
}

// After the record's class symbol and its written members are declared:
// the record's attribute, which names its header constructor.
void Lowering::declare_record(SymbolId id, const Declaration& decl) {
    const auto& at = decl.record->keyword;
    const auto init = own_member(id, "init");
    set_attribute(symbol(id), AttributeId::ClassRecord, attribute_symbol(init));
    set_attribute(symbol(init), AttributeId::Generated, attribute_list({attribute_text("record"), attribute_span(at)}));
}

void Lowering::lower_record_members(SymbolId id) {
    const auto found = record_members_.find(id);
    if (found == record_members_.end()) return;
    for (const auto* member : found->second) lower_declaration(own_member(id, member->name));
}

// The written tags of a record and the #Final it implies: no class
// extends a record.
std::vector<TagSyntax> Lowering::record_tags(const Declaration& decl) const {
    auto tags = decl.tags;
    for (const auto* implied : {"Final"}) {
        if (std::ranges::any_of(tags, [&](const TagSyntax& tag) { return tag.name == implied; })) continue;
        TagSyntax tag{};
        tag.span = decl.record->keyword;
        tag.name_span = decl.record->keyword;
        tag.name = implied;
        tags.push_back(std::move(tag));
    }
    return tags;
}

// The tags of a declaration, and the final tag that `const` stands for
// (CoreLanguage.md, Closed and open declarations): a class declared `const`
// is final, and so is a function member declared `const` of an interface
// (one with a body: an abstract requirement declared `const` is E0583), of a
// class that is not final itself, or of a module that is not `const`.
// In a final class, a singleton or a `const` module the member is closed by
// its owner, so `const` adds nothing there; a constructor, a destructor, a
// static function and an extension function are never overridden, so
// `const` adds nothing to them either. The tag comes first, where `.Final`
// was written before the tags it replaces.
std::vector<TagSyntax> Lowering::declared_tags(const Declaration& decl, SymbolId lexical) const {
    if (decl.record) return record_tags(decl);
    if (!decl.constant || decl.last) return decl.tags;
    const auto owner = symbol(lexical).kind;
    const bool closes = decl.kind == DeclKind::Class ? !decl.singleton
        : decl.kind == DeclKind::Function && !decl.static_member && !decl.extension && decl.name != "init" &&
              decl.name != "deinit" &&
              ((owner == SymbolKind::Interface && decl.has_body) || (owner == SymbolKind::Class && !has_tag(symbol(lexical), TagId::Final) &&
                symbol(lexical).singleton_instance == no_symbol) ||
               (owner == SymbolKind::Module && !symbol(lexical).constant));
    if (!closes) return decl.tags;
    std::vector<TagSyntax> tags;
    tags.reserve(decl.tags.size() + 1);
    TagSyntax closed{};
    closed.span = decl.introducer;
    closed.name_span = decl.introducer;
    closed.name = "Final";
    closed.word = true;
    tags.push_back(std::move(closed));
    tags.insert(tags.end(), decl.tags.begin(), decl.tags.end());
    return tags;
}

// Declarations that must be closed, and interfaces, which are open
// (CoreLanguage.md, Closed and open declarations). A function at file
// level, a static function, an extension function, a function member of a
// final class or of a `const` module (its constructor and destructor
// included), and an enum, a record or a singleton are written `const`:
// `let` there is E0582, whose fix writes `const`. An interface and an
// interface's abstract requirement are written `let`: `const` there is
// E0583, whose fix writes `let`. A `let` function of an open class or module
// stays open, and nothing here closes it. Both are retired forms, read from
// the syntax alone before any declaration (check_closed_declarations): an
// error in one declaration does not hide them in another, so one run
// reports every site. `owner` is the declaration that holds `decl` as a
// member, or nullptr at file level.
void Lowering::check_closed_declaration(const Declaration& decl, const Declaration* owner) {
    if (decl.generated || decl.introducer.length == 0) return;
    // 'last' assigns a value once; it never introduces a function or a type.
    // A local function value (`last f = func ...` in a block) is a value and
    // never reaches here. There is no fix: whether 'const' or 'let' was
    // meant is the author's choice for a method, and the hint names both.
    const bool definition = decl.kind == DeclKind::Function || decl.kind == DeclKind::Class ||
                            decl.kind == DeclKind::Module || decl.kind == DeclKind::Enum ||
                            decl.kind == DeclKind::Interface;
    if (decl.last && definition) {
        report_retired_form(Diagnostic(decl.introducer, "'last' does not introduce a definition").with_code("E0582")
                                .label("'last' declares a value assigned once")
                                .note("a function, method or type is declared 'const' (closed) or 'let' (open)")
                                .help("write 'const', or 'let' for a method that may be overridden or a type "
                                      "that may be extended"));
        return;
    }
    if (decl.kind == DeclKind::Interface) {
        if (!decl.constant || decl.last) return;
        // The fix rewrites the introducer the declaration was lowered with:
        // one edit at its own position, decided here and nowhere else.
        report_retired_form(Diagnostic(decl.introducer, "an interface must be declared 'let'").with_code("E0583")
                                .label("'const' would close the interface")
                                .note("an interface is open: classes implement it and interfaces extend it")
                                .suggest("declare the interface 'let'", decl.introducer, "let",
                                         Applicability::MachineApplicable));
        return;
    }
    const bool interface_member = owner && owner->kind == DeclKind::Interface;
    if (interface_member && decl.kind == DeclKind::Function && decl.constant && !decl.has_body &&
        !decl.static_member) {
        report_retired_form(Diagnostic(decl.introducer, "an interface's requirement must be declared 'let'")
                                .with_code("E0583")
                                .label("'const' would close it, so no class could implement it")
                                .note("a requirement without a body is open: each class that implements the "
                                      "interface gives it one")
                                .suggest("declare the requirement 'let'", decl.introducer, "let",
                                         Applicability::MachineApplicable));
        return;
    }
    if (decl.constant) return;
    const bool owner_class = owner && owner->kind == DeclKind::Class;
    const bool final_owner = owner_class && !owner->singleton &&
        ((owner->constant && !owner->last) || owner->record ||
         std::ranges::any_of(owner->tags, [](const TagSyntax& tag) { return tag.name == "Final"; }));
    std::string what;
    std::string reason;
    if (decl.kind == DeclKind::Enum) {
        what = "an enum";
    } else if (decl.kind == DeclKind::Class && decl.record) {
        what = "a record";
    } else if (decl.kind == DeclKind::Class && decl.singleton) {
        what = "a singleton";
    } else if (decl.kind == DeclKind::Function) {
        if (decl.extension) {
            what = "an extension function";
            reason = "it is called by its receiver's type, never overridden";
        } else if (decl.static_member) {
            what = "a static function";
            reason = "a static function is never overridden";
        } else if (!owner) {
            what = "a function at file level";
            reason = "a function at file level is never overridden";
        } else if (owner->kind == DeclKind::Module && owner->constant && !owner->last) {
            what = "a function of a 'const' module";
            reason = "no module extends a 'const' module";
        } else if (final_owner) {
            what = decl.name == "init" || decl.name == "deinit" ? "a constructor or destructor of a 'const' class"
                                                                : "a method of a 'const' class";
            reason = "no class extends a 'const' class";
        } else if (owner_class && owner->singleton) {
            what = decl.name == "init" || decl.name == "deinit" ? "a constructor or destructor of a singleton"
                                                                : "a method of a singleton";
            reason = "a singleton is never extended, so nothing overrides its methods";
        }
    }
    if (what.empty()) return;
    auto error = Diagnostic(decl.introducer, what + " must be declared 'const'").with_code("E0582")
                     .label("'let' would leave it open");
    error.note(reason.empty() ? what + " is closed: nothing extends or overrides it" : reason);
    error.suggest("declare it 'const'", decl.introducer, "const", Applicability::MachineApplicable);
    report_retired_form(std::move(error));
}

// Every declaration of the files and their members, before any is declared.
void Lowering::check_closed_declarations(const Declaration& decl, const Declaration* owner) {
    check_closed_declaration(decl, owner);
    if (decl.kind != DeclKind::Class && decl.kind != DeclKind::Module && decl.kind != DeclKind::Interface) return;
    for (const auto& member : decl.members) check_closed_declarations(member, &decl);
}

// Resolves the components of a record and checks their types (E0571): a
// component holds any value but a primitive reference, which is not a
// value of its own.
void Lowering::check_record(SymbolId id) {
    const auto& decl = *entries_[id].declaration;
    for (const auto& member : decl.members) {
        if (member.kind != DeclKind::Binding || !member.component) continue;
        const auto field = own_member(id, member.name);
        resolve(field);
        const auto& type = symbol(field).type;
        if (!is_primitive_reference(type)) continue;
        const auto at = member.type ? member.type->span : member.name_span.value_or(member.span);
        throw Diagnostic(at, "component '" + member.name + "' has type '" + describe(type) +
                                 "', which a record cannot hold").with_code("E0571")
            .label("'" + describe(type) + "' is a reference to storage, not a value")
            .help("hold the value itself; a method that changes a record's component is declared 'mut'");
    }
}

// `destroy` of a record (E0514): a record is a value, stored in its words
// wherever it is held, and owns no allocation of its own.
void Lowering::reject_record_destroy(const IrNode& object) const {
    if (object.type.kind != TypeKind::Record) return;
    throw Diagnostic(object.span, "a record cannot be destroyed").with_code("E0514")
        .label("'" + describe(object.type) + "' is a record, a value")
        .note("a record is stored in its words wherever it is held; nothing is allocated for it")
        .help("remove the 'destroy'");
}

// `let P = record ();` and `let P = record (x, y: T);` are calls by the
// record lookahead. When no `record` is in scope, the unknown name gains the
// help for the record that was probably meant.
void Lowering::record_call_help(const Expr& initializer, Diagnostic& error) {
    if (error.code() != "E0304" || initializer.kind != ExprKind::Call || initializer.operands.empty()) return;
    const auto& callee = initializer.operands.front();
    if (callee.kind != ExprKind::Name || callee.text != "record" || error.span.offset != callee.span.offset) return;
    if (initializer.operands.size() == 1)
        error.help("a record needs at least one component, written 'name: Type'");
    else if (std::ranges::any_of(initializer.labels, [](const std::string& label) { return !label.empty(); }))
        error.help("a record's components are not grouped: write 'a: T, b: T'");
}

// `with(source) { f: e, ... }` (Types.md, Records). The copy is a scoped
// value: the source in a temporary; the replacements in written order; the
// components that have no replacement, read from the source in declaration
// order; and the record's construction with the values in declaration
// order. A record is a value, so nothing is allocated, and a component that
// holds a reference holds the same object as the source's.
IrNode Lowering::copy(const Expr& expr, Context& context) {
    const auto& source_expr = expr.operands.front();
    auto source = value(source_expr, context);
    const auto type = source.type;
    if (type.kind != TypeKind::Record) {
        std::string what = describe(type);
        if (source.op == IrOp::Nil || source_expr.kind == ExprKind::Nil) what = "nil";
        else if (type.kind == TypeKind::TypeParameter) what = "the type parameter '" + describe(type) + "'";
        else if (type.kind == TypeKind::Object && type.symbol == root_class_) what = "'class'";
        else if (type.kind == TypeKind::Object && symbol(type.symbol).kind == SymbolKind::Interface)
            what = "the interface '" + describe(type) + "'";
        else what = "'" + describe(type) + "'";
        auto error = Diagnostic(source_expr.span, "'with' copies a record, and this is " + what)
            .with_code("E0572")
            .label("not a value of a record type");
        if (type.kind == TypeKind::Object && type.symbol < program_.symbols.size() &&
            symbol(type.symbol).kind == SymbolKind::Class && type.symbol != root_class_)
            error.help("construct the class with 'new', or declare a record");
        else
            error.help("copy a value whose static type is a record");
        throw error;
    }
    const auto record = type.symbol;
    // The copy is a new record: its class is held to what `new` holds it to.
    check_constructed(record, expr.span, context, nullptr);
    const auto fields = record_fields(program_, record);
    for (const auto field : fields) resolve(field);
    const auto arguments = receiver_arguments(type, record);
    // Replacements: each names a field, once.
    std::map<std::string, std::size_t> replaced;
    for (std::size_t i = 1; i < expr.operands.size(); ++i) {
        const auto& name = expr.labels[i];
        const auto& at = expr.label_spans[i];
        const auto field = std::ranges::find_if(fields, [&](SymbolId id) { return symbol(id).name == name; });
        if (field == fields.end()) {
            auto error = Diagnostic(at, "unknown or inaccessible member '" + name + "' of " + describe(type))
                .with_code("E0305")
                .label("'" + describe(type) + "' has no field '" + name + "'");
            std::vector<std::string> names;
            for (const auto id : fields) names.push_back(symbol(id).name);
            suggest_name(error, at, name, names, "a field");
            std::string listed;
            for (const auto& item : names) listed += (listed.empty() ? "'" : ", '") + item + "'";
            error.note("the fields of '" + describe(type) + "' are " + listed);
            throw error;
        }
        if (const auto [earlier, added] = replaced.emplace(name, i); !added)
            throw Diagnostic(at, "duplicate replacement of '" + name + "'").with_code("E0303")
                .label("'" + name + "' is replaced again here")
                .label(expr.label_spans[earlier->second], "'" + name + "' is first replaced here")
                .help("replace each field once");
        // Editor navigation and rename reach the field from its replacement.
        program_.name_uses.emplace_back(at, *field);
    }
    const auto constructor = own_member(record, "init");
    resolve(constructor);
    auto result = node(IrOp::ScopedValue, expr.span, type);
    auto& body = result.body;
    auto held = save_temporary(std::move(source), body, context, "$copy.source", true);
    const auto read = [&](SymbolId field) {
        auto place = node(IrOp::Field, expr.span, substitute(symbol(field).type, arguments));
        place.symbol = field;
        place.operands.push_back(held);
        return place;
    };
    std::vector<std::optional<IrNode>> values(fields.size());
    for (std::size_t i = 1; i < expr.operands.size(); ++i) {
        const auto index = static_cast<std::size_t>(
            std::ranges::find_if(fields, [&](SymbolId id) { return symbol(id).name == expr.labels[i]; }) -
            fields.begin());
        // A copy: lowering the value can add symbols and move the table.
        const auto field_type = substitute(symbol(fields[index]).type, arguments);
        expected_origin_ = ExpectedOrigin{name_span(fields[index]), "field '" + symbol(fields[index]).name +
                                                                        "' is declared here"};
        auto replacement = value(expr.operands[i], context, &field_type, true);
        require_type(replacement.type, field_type, expr.operands[i].span);
        values[index] = save_temporary(std::move(replacement), body, context, "$copy." + expr.labels[i], true);
    }
    auto allocation = node(IrOp::Allocate, expr.span, type);
    allocation.symbol = constructor;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        allocation.operands.push_back(values[i] ? std::move(*values[i]) : read(fields[i]));
    }
    body.push_back(std::move(allocation));
    return result;
}

// The constructor of a class header (Types.md, Class headers): exported,
// `const` in a `const` class, with one parameter per component, whose body
// stores each parameter in its field, in order. It is declared after the
// header's fields; an `init` of the body is a second constructor (E0302).
void Lowering::declare_header_constructor(SymbolId id, const Declaration& decl) {
    const auto& open = *decl.header_open;
    for (const auto& member : decl.members) {
        if (member.kind != DeclKind::Function || member.name != "init" || member.static_member)
            continue;
        throw Diagnostic(member.name_span.value_or(member.span), "'init' is declared again").with_code("E0302")
            .label("a second constructor")
            .label(open, "the header declares the class's one constructor")
            .help("a class with a header has no other 'init': give the class an explicit 'init' instead of a "
                  "header to construct it in other ways");
    }
    auto& constructor = generated_declarations_.emplace_back();
    constructor.kind = DeclKind::Function;
    constructor.name = "init";
    constructor.name_span = open;
    constructor.span = open;
    constructor.introducer = open;
    constructor.exported = true;
    constructor.constant = decl.constant && !decl.last;
    constructor.has_body = true;
    constructor.expression_body = true;
    constructor.generated = true;
    constructor.header = true;
    constructor.type = record_syntax::type(open, "void");
    constructor.parameters = decl.components;
    for (const auto& parameter : decl.components) {
        Statement store{};
        store.kind = StmtKind::Assignment;
        store.assignment_operator = "=";
        store.span = parameter.span;
        store.expressions.push_back(record_syntax::field(parameter.span, "$instance", parameter.name));
        store.expressions.push_back(record_syntax::name(parameter.span, parameter.name));
        constructor.body.push_back(std::move(store));
    }
    // A component's default is its field's value at its declaration (reflection's FieldInfo.has_default);
    // record_defaults decides the attribute's bool once the default is lowered.
    for (const auto& parameter : decl.components)
        if (parameter.default_value)
            if (const auto field = own_member(id, parameter.name);
                field != no_symbol && symbol(field).kind == SymbolKind::Field)
                set_attribute(symbol(field), AttributeId::FieldDefault, attribute_bool(true));
    header_constructors_.emplace(id, declare(constructor, id, SymbolKind::Field));
}

// After the class's members are lowered: the constructor of a header runs
// the class's instance initializers after it stores the components, so a
// field initializer of the body reads the components (Types.md, Class
// headers). Its body takes them, in order, each field initializer as a
// store to the field, and the class keeps only the absent values that
// optional `let` fields start with. A constant field so stored
// is a deferred `last` field, which receives its value by the
// constructor's store: the class is the one whose `init` assigns the
// components and then those fields.
void Lowering::lower_header_constructor(SymbolId id, std::vector<IrNode>& initializers) {
    if (initializers.empty()) return;
    const auto constructor = header_constructors_.at(id);
    // The class's members were lowered last, the constructor among them.
    const auto found = std::find_if(program_.bodies.rbegin(), program_.bodies.rend(),
                                    [&](const IrBody& item) { return item.owner == constructor; });
    if (found == program_.bodies.rend()) return;
    const auto body = std::prev(found.base());
    header_constructor_lengths_[constructor] = body->instructions.size();
    // An initializer's temporaries (of `??`, an interpolated string, ...)
    // were declared for the class's initializer body; the constructor's body
    // now holds them.
    const std::function<void(IrNode&)> adopt = [&](IrNode& node) {
        if (node.op == IrOp::Initialize && node.symbol < program_.symbols.size() &&
            symbol(node.symbol).kind == SymbolKind::Local && symbol(node.symbol).owner == id)
            symbol(node.symbol).owner = constructor;
        for (auto* nodes : {&node.operands, &node.body, &node.alternative})
            for (auto& child : *nodes) adopt(child);
    };
    // An optional `let` field without an initializer, a component among
    // them, starts absent before any constructor runs, as in a class whose
    // `init` is written out: that store stays with the class's initializers,
    // so it never follows, and replaces, the component's store.
    std::vector<IrNode> absent;
    for (auto& initializer : initializers) {
        if (initializer.op == IrOp::Initialize && initializer.symbol < entries_.size() &&
            entries_[initializer.symbol].starts_absent) {
            absent.push_back(std::move(initializer));
            continue;
        }
        adopt(initializer);
        if (initializer.op != IrOp::Initialize || symbol(initializer.symbol).kind != SymbolKind::Field) {
            body->instructions.push_back(std::move(initializer));
            continue;
        }
        const auto span = initializer.span;
        if (symbol(initializer.symbol).constant)
            set_attribute(symbol(initializer.symbol), AttributeId::BindingLast, attribute_bool(true));
        auto receiver = node(IrOp::Receiver, span, symbol(id).type);
        receiver.symbol = id;
        auto field = node(IrOp::Field, span, symbol(initializer.symbol).type);
        field.symbol = initializer.symbol;
        field.operands.push_back(std::move(receiver));
        auto store = node(IrOp::Store, span);
        store.operands.push_back(std::move(field));
        store.operands.push_back(std::move(initializer.operands.front()));
        body->instructions.push_back(std::move(store));
    }
    initializers = std::move(absent);
}

// A construction of record `type` (Types.md, Records): the header's
// constructor with the arguments from `expr.operands[first]` on, named
// arguments and defaults as for any call, evaluated in written order.
IrNode Lowering::construct_record(const Expr& expr, Context& context, const IrType& type, std::size_t first) {
    const auto id = type.symbol;
    check_constructed(id, expr.span, context, nullptr);
    const auto target = own_member(id, "init");
    resolve(target);
    auto result = node(IrOp::Allocate, expr.span, type);
    result.symbol = select_overload(target, expr, first, receiver_arguments(type), context, result);
    return finish_call(std::move(result));
}

// `new R(...)` and a `new` whose place expects a record (E0585): a record is
// a value and is constructed without `new`. The construction is lowered on
// as `R(...)`. The fix removes `new` and the blanks after it where the
// record is written; a target-typed `new` names no record to write, so it
// has no fix.
void Lowering::retired_record_new(const Expr& expr, const IrType* expected) {
    // A parenthesized `(new R(2))` has the parenthesis' offset: `new` is the
    // first word after the parentheses and blanks. Where it is not found
    // there, the fix is not offered.
    auto new_span = Span{expr.span.file, expr.span.line, expr.span.column, expr.span.offset, 3};
    const auto& type_span = expr.type ? expr.type->span : expr.span;
    bool found = true;
    if (const auto head = source_span(expr.span.file, expr.span.offset, expr.span.length)) {
        const auto text = source_text(*head);
        const auto at = text ? text->find_first_not_of("( \t\r\n") : std::string::npos;
        if (at != std::string::npos && text->compare(at, 3, "new") == 0) {
            new_span.offset += at;
            new_span.column += at;
        } else {
            found = false;
        }
    }
    auto error = Diagnostic(new_span, "a record is constructed without 'new'").with_code("E0585");
    if (expected) {
        error.label("this 'new' would construct the record " + describe(*expected))
            .help("write the record's name in place of 'new', as in 'Point(1, 2)'");
        report_retired_form(std::move(error));
        return;
    }
    error.label("remove 'new'").note("a record is a value: it is stored in its words wherever it is held");
    if (found && type_span.file == expr.span.file && type_span.offset > new_span.offset) {
        if (const auto removed = source_span(expr.span.file, new_span.offset, type_span.offset - new_span.offset))
            error.suggest("remove 'new'", *removed, "", Applicability::MachineApplicable);
    }
    report_retired_form(std::move(error));
}

// `a == b` of two records of one type (Types.md, Records): their components
// compared in declaration order, each as `==` compares its type, at any
// depth of records, tuples, payload enums and optionals (an optional by
// absence first), a float by IEEE 754 (`-0.0 == 0.0`, NaN unequal to
// itself), and a class or interface reference as class `==` compares it.
// A ValueEquals whose text is "==" carries that comparison; without the
// text it is the value member `equals`, which compares floats by bit
// pattern and class references with `equals`.
IrNode Lowering::record_equality(IrNode left, IrNode right, const Span& span, bool equal) {
    if (const auto problem = record_comparison_problem(left.type))
        throw Diagnostic(span, std::string("operator '") + (equal ? "==" : "!=") + "' is not defined for " +
                                   describe(left.type))
            .with_code("E0413")
            .label(*problem)
            .help("compare with 'a.equals(b)', which compares every component");
    auto result = node(IrOp::ValueEquals, span, bool_type);
    result.text = "==";
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    if (equal) return result;
    auto negated = node(IrOp::Unary, span, bool_type);
    negated.text = "!";
    negated.operands.push_back(std::move(result));
    return negated;
}

// A search of the inline parts of a type, a record's components, a tuple's
// elements and an enum's payloads at any depth, for the first part that
// `leaf` reports; `leaf` answers every type but a tuple, a record and an
// enum, and nothing for a type it does not report. Whether a record or an
// enum instance has such a part depends on its type arguments only through
// whether each has one, so the declaration with those answers is the key:
// a key met again on the way to itself adds nothing, which ends
// polymorphic recursion, as `R<T>` holding `R<(T, T)>?`, when the answers
// repeat; the specializer refuses its unbounded instances (E0808). A part
// found is final; a key that found none is final unless it met a key on
// the way, which may yet find one.
class InlineSearch {
public:
    using Leaf = std::function<std::optional<std::optional<std::string>>(const IrType&)>;

    InlineSearch(const IrProgram& program, Leaf leaf) : program_(program), leaf_(std::move(leaf)) {}

    std::optional<std::string> find(const IrType& type) { return visit(type).found; }

private:
    struct Result {
        std::optional<std::string> found;
        bool assumed = false;
    };

    Result parts(const std::vector<IrType>& types) {
        Result result;
        for (const auto& part : types) {
            auto item = visit(part);
            result.assumed = result.assumed || item.assumed;
            if (item.found) return {std::move(item.found), result.assumed};
        }
        return result;
    }

    Result visit(const IrType& type) {
        if (type.kind == TypeKind::Tuple) return parts(type.arguments);
        if ((type.kind != TypeKind::Record && type.kind != TypeKind::Enum) || type.symbol >= program_.symbols.size()) {
            auto found = leaf_(type);
            return {found ? std::move(*found) : std::nullopt, false};
        }
        bool assumed = false;
        auto key = std::to_string(type.symbol) + ":";
        for (const auto& argument : type.arguments) {
            const auto answer = visit(argument);
            assumed = assumed || answer.assumed;
            key += answer.found ? '1' : '0';
        }
        if (const auto done = done_.find(key); done != done_.end()) return {done->second, assumed};
        if (!on_way_.insert(key).second) return {std::nullopt, true};
        Result result;
        if (type.kind == TypeKind::Record) {
            result = parts(record_component_types(program_, type));
        } else {
            const auto& generics = program_.symbols[type.symbol].generics;
            std::vector<IrType> payloads;
            for (const auto& item : program_.symbols)
                if (item.kind == SymbolKind::Variant && item.owner == type.symbol)
                    for (const auto& payload : item.payload_types)
                        payloads.push_back(substitute_type(payload, generics, type.arguments));
            result = parts(payloads);
        }
        on_way_.erase(key);
        if (result.found || !result.assumed) done_.emplace(key, result.found);
        result.assumed = result.assumed || assumed;
        return result;
    }

    const IrProgram& program_;
    Leaf leaf_;
    std::set<std::string> on_way_;
    std::map<std::string, std::optional<std::string>> done_;
};

// Whether `==` and `.equals()` can differ on values of `type`: a float
// (IEEE 754 against bit patterns) or a class or interface reference
// (identity against `equals`) at any depth of its inline parts, a record's
// components, a tuple's elements, an optional's payload and an enum's
// payloads.
static bool equality_differs(const IrProgram& program, const IrType& type) {
    InlineSearch search(program, [](const IrType& part) -> std::optional<std::optional<std::string>> {
        if (part.kind == TypeKind::Float || (part.kind == TypeKind::Object && !is_primitive_reference(part)))
            return std::optional<std::string>("differs");
        return std::nullopt;
    });
    return search.find(type).has_value();
}

// `===` or `!==` with a record operand, or an optional of one (E0597): a
// record has no identity. The fix writes `==` (`!=`), which compares the
// same components the same way, when no float and no class or interface
// reference occurs at any depth of the type; otherwise `==` and `.equals()`
// differ there, so the help names both and nothing is rewritten. A component
// that `==` cannot compare (a list, an array, `any`, a function) leaves no
// `==` to write: the help names it and recommends `equals`.
void Lowering::reject_record_identity(const Expr& expr, const IrType& type) {
    const auto* payload = optional_payload(type);
    const auto& value = payload ? *payload : type;
    if (value.kind != TypeKind::Record) return;
    const bool negated = expr.operator_span && source_text(*expr.operator_span) == std::optional<std::string>("!==");
    const std::string written = negated ? "!==" : "===";
    auto error = Diagnostic(expr.operator_span.value_or(expr.span), "'" + written + "' is not defined for a record")
                     .with_code("E0597")
                     .label(describe(type) + " is a value and has no identity");
    std::set<std::string> seen;
    resolve_records(value, seen);
    if (const auto problem = record_comparison_problem(value)) {
        error.note(*problem + ", so '" + (negated ? "!=" : "==") + "' is not defined for this record either")
            .help(std::string("compare with '") + (negated ? "!" : "") + "a.equals(b)', which compares every component");
        throw error;
    }
    if (equality_differs(program_, value)) {
        error.note("'==' compares a float component by IEEE 754 and a class component by identity; "
                   "'.equals()' compares a float by its bits and a class component with its 'equals'")
            .help(std::string("compare with '") + (negated ? "!" : "") + "a.equals(b)' to keep this comparison, or "
                  "with '" + (negated ? "!=" : "==") + "'");
    } else if (expr.operator_span) {
        error.suggest(std::string("compare the components with '") + (negated ? "!=" : "==") + "'",
                      *expr.operator_span, negated ? "!=" : "==", Applicability::MachineApplicable);
    }
    throw error;
}

// Why `==` cannot compare records of `type`, or nothing: a component, at any
// depth of records, tuples, optionals and payload enums, whose type `==`
// does not compare (a list, an array, `any`, a function value, or a type
// parameter, whose argument is not known here).
std::optional<std::string> Lowering::record_comparison_problem(const IrType& type) {
    std::set<std::string> seen;
    resolve_records(type, seen);
    InlineSearch search(program_, [&](const IrType& part) -> std::optional<std::optional<std::string>> {
        switch (part.kind) {
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::String:
            return std::nullopt;
        case TypeKind::Object:
            if (class_reference(part)) return std::nullopt;
            break;
        default:
            break;
        }
        return std::optional<std::string>("'==' does not compare a component of type " + describe(part));
    });
    return search.find(type);
}

// The record type that `R<A>(...)` constructs: the record with the call's
// type arguments, or, for a generic record written without them, the
// expected type when it is an instance of that record. A generic record
// with neither is refused (E0417): its type arguments are not inferred
// from the components here.
IrType Lowering::written_record_type(const Expr& expr, Context& context, IrType record, const IrType* expected) {
    const auto& generics = symbol(record.symbol).generics;
    if (!expr.type_arguments.empty()) {
        if (expr.type_arguments.size() != generics.size())
            throw Diagnostic(expr.span, "the record " + record.name + " takes " + std::to_string(generics.size()) +
                                            " type argument(s)").with_code("E0417");
        record.arguments.clear();
        for (const auto& argument : expr.type_arguments) record.arguments.push_back(type(argument, context));
        return record;
    }
    // A reference to the generic record itself carries its own parameters as
    // arguments; an instance, as through an alias, carries others. Inside
    // the record's own declaration its parameters are in scope, so there
    // `Box(item)` is `Box<T>(item)`.
    bool inside = false;
    for (auto owner = lexical_owner(context); owner != no_symbol && !inside; owner = symbol(owner).owner)
        inside = owner == record.symbol;
    const auto own_parameters = !inside && record.arguments.size() == generics.size() &&
        std::ranges::equal(record.arguments, generics,
                           [](const IrType& argument, SymbolId generic) {
                               return argument.kind == TypeKind::TypeParameter && argument.symbol == generic;
                           });
    if (generics.empty() || (!record.arguments.empty() && !own_parameters)) return record;
    if (expected && expected->kind == TypeKind::Record && expected->symbol == record.symbol) return *expected;
    throw Diagnostic(expr.span, "the generic record " + record.name + " needs its type arguments here")
        .with_code("E0417")
        .help("write them after the name, as in '" + record.name + "<int>(...)'");
}

// Resolves the components of every record reached inline from `type`. A
// declaration is resolved once, whatever its type arguments: its
// components as declared, and the records its arguments reach.
void Lowering::resolve_records(const IrType& type, std::set<std::string>& seen) {
    for (const auto& argument : type.arguments) resolve_records(argument, seen);
    if (type.symbol >= program_.symbols.size() || !seen.insert(std::to_string(type.symbol)).second) return;
    if (type.kind == TypeKind::Record) {
        for (const auto field : record_fields(program_, type.symbol)) {
            resolve(field);
            resolve_records(symbol(field).type, seen);
        }
    }
    if (type.kind == TypeKind::Enum)
        for (const auto& item : program_.symbols)
            if (item.kind == SymbolKind::Variant && item.owner == type.symbol)
                for (const auto& payload : item.payload_types) resolve_records(payload, seen);
}

// supports_value_members, with the components of every record it reaches
// resolved first.
bool Lowering::value_members_supported(const IrType& type) {
    std::set<std::string> seen;
    resolve_records(type, seen);
    return supports_value_members(program_, type);
}

// Anonymous records (Types.md, Anonymous records; value_record.hpp).

// The field names of an anonymous record type or value, each with where it
// is written: at least one, each once, none a record's own value member.
void Lowering::check_anonymous_fields(const std::vector<std::pair<std::string, Span>>& fields,
                                      const Span& at) const {
    if (fields.empty())
        throw Diagnostic(at, "invalid record declaration").with_code("E0570")
            .label("an anonymous record needs at least one field")
            .help("write its fields, as in 'record (x: int)' for the type or 'record { x: 1 }' for a value");
    static constexpr std::string_view reserved[] = {"init", "deinit", "equals", "hash_code", "to_string", "instance"};
    std::map<std::string, Span> seen;
    for (const auto& [name, span] : fields) {
        if (std::ranges::find(reserved, name) != std::end(reserved))
            throw Diagnostic(span, "invalid record declaration").with_code("E0570")
                .label("a record field cannot be named '" + name + "'")
                .help("rename the field");
        if (const auto [earlier, added] = seen.emplace(name, span); !added)
            throw Diagnostic(span, "duplicate field '" + name + "'").with_code("E0303")
                .label("'" + name + "' is written again here")
                .label(earlier->second, "'" + name + "' is first written here")
                .help("write each field once");
    }
}

// A field's type, as a record component's is checked (check_record).
void Lowering::check_anonymous_field_type(const IrType& type, const std::string& name, const Span& at) const {
    if (type.kind == TypeKind::Void)
        throw Diagnostic(at, "a field cannot have type void").with_code("E0416");
    if (is_primitive_reference(type))
        throw Diagnostic(at, "field '" + name + "' has type '" + describe(type) + "', which a record cannot hold")
            .with_code("E0571")
            .label("'" + describe(type) + "' is a reference to storage, not a value")
            .help("hold the value itself");
}

// The anonymous record type of `fields`: the instance of the generic record
// of their names at their types, both in canonical order. The generic
// record is declared once per compilation, or taken from a linked module,
// as `const record (x, y) = record<$x, $y> (x: $x, y: $y);` in the file
// `<anonymous record x, y>`, every span at the start of that file.
IrType Lowering::anonymous_record(std::vector<std::pair<std::string, IrType>> fields) {
    std::ranges::sort(fields, {}, &std::pair<std::string, IrType>::first);
    std::string names;
    for (const auto& field : fields) names += (names.empty() ? "" : ", ") + field.first;
    const auto name = std::string(anonymous_record_prefix) + names + ")";
    auto found = anonymous_records_.find(name);
    if (found == anonymous_records_.end()) {
        const auto file_name = std::string(anonymous_record_file_prefix) + names + ">";
        const Span at{file_name, 1, 1, 0, 0};
        const auto file = add(SymbolKind::File, file_name, at);
        auto& decl = generated_declarations_.emplace_back();
        decl.kind = DeclKind::Class;
        decl.name = name;
        decl.span = at;
        decl.name_span = at;
        decl.introducer = at;
        decl.constant = true;
        decl.exported = true;
        decl.generated = true;
        decl.header_open = at;
        decl.header_close = at;
        decl.record = std::make_shared<RecordSyntax>(RecordSyntax{at, at});
        for (const auto& field : fields) {
            GenericParameter generic{};
            generic.span = at;
            generic.name = "$" + field.first;
            decl.generics.push_back(std::move(generic));
            Declaration member{};
            member.kind = DeclKind::Binding;
            member.component = true;
            member.constant = member.last = true;
            member.exported = true;
            member.name = field.first;
            member.name_span = at;
            member.introducer = at;
            member.span = at;
            member.type = record_syntax::type(at, "$" + field.first);
            decl.members.push_back(std::move(member));
            Parameter parameter{};
            parameter.span = at;
            parameter.name = field.first;
            parameter.type = record_syntax::type(at, "$" + field.first);
            decl.components.push_back(std::move(parameter));
        }
        const auto id = declare(decl, file, SymbolKind::Class);
        resolve(id);
        pending_anonymous_.push_back(id);
        found = anonymous_records_.emplace(name, id).first;
    }
    auto result = symbol(found->second).type;
    result.arguments.clear();
    for (auto& field : fields) result.arguments.push_back(std::move(field.second));
    return result;
}

// `record (x: int, y: string)` in a type position. Its fields are `last`;
// a `let` field, a default value, and a tag that reflection or a codec reads
// are refused (E0570): the generic record is shared by every type with these
// names, so a field keeps nothing of one occurrence. A documentation tag is
// checked and kept nowhere.
IrType Lowering::anonymous_record_type(const TypeSyntax& syntax, const Context& context) {
    const auto& written = *syntax.record_fields;
    std::vector<std::pair<std::string, Span>> names;
    for (const auto& field : written) names.emplace_back(field.name, field.name_span);
    check_anonymous_fields(names, syntax.span);
    std::vector<std::pair<std::string, IrType>> fields;
    for (std::size_t i = 0; i < written.size(); ++i) {
        const auto& field = written[i];
        if (field.let_word)
            throw Diagnostic(*field.let_word, "invalid record declaration").with_code("E0570")
                .label("an anonymous record's fields are 'last'")
                .note("a field written 'let' could be assigned; an anonymous record has no such field")
                .suggest("remove 'let'",
                         Span{field.let_word->file, field.let_word->line, field.let_word->column,
                              field.let_word->offset, field.name_span.offset - field.let_word->offset},
                         "", Applicability::MachineApplicable);
        if (field.default_value)
            throw Diagnostic(*field.default_value, "invalid record declaration").with_code("E0570")
                .label("an anonymous record's field has no default value")
                .help("write the value where the record is constructed: 'record { " + field.name + ": ... }'");
        for (const auto& tag : field.tags) {
            const auto* info = find_tag(tag.name);
            if (info && info->group == TagGroup::Documentation && (info->targets & tag_targets::Field)) continue;
            throw Diagnostic(tag.span, "invalid record declaration").with_code("E0570")
                .label(info ? "reflection and codecs read the tag '" + tag.name + "' of a field"
                            : "'" + tag.name + "' is not a tag")
                .note("every anonymous record with these field names is one type, whose fields keep no tags; "
                      "only documentation tags may be written on them")
                .help("declare a named record, as in 'const Reading = record (.Unit(\"ms\") elapsed: int);'");
        }
        auto field_type = type(syntax.arguments[i], context);
        check_anonymous_field_type(field_type, field.name, syntax.arguments[i].span);
        fields.emplace_back(field.name, std::move(field_type));
    }
    return anonymous_record(std::move(fields));
}

// `record { x: 1, y: f() }`: the values evaluated in written order, the
// record built from them in canonical order. Its type is the anonymous
// record type of the values' types; where the expected type is an anonymous
// record with the same field names, each value takes that field's type as
// its expected type.
IrNode Lowering::record_value(const Expr& expr, Context& context, const IrType* expected) {
    std::vector<std::pair<std::string, Span>> names;
    for (std::size_t i = 0; i < expr.field_names.size(); ++i)
        names.emplace_back(expr.field_names[i], expr.field_spans[i]);
    check_anonymous_fields(names, expr.span);
    std::map<std::string, IrType> expected_fields;
    if (expected) {
        const auto* payload = optional_payload(*expected);
        const auto& wanted = payload ? *payload : *expected;
        if (wanted.kind == TypeKind::Record && anonymous_record_name(wanted.name)) {
            const auto fields = anonymous_record_fields(wanted.name);
            auto sorted = expr.field_names;
            std::ranges::sort(sorted);
            if (fields == sorted && wanted.arguments.size() == fields.size())
                for (std::size_t i = 0; i < fields.size(); ++i) expected_fields.emplace(fields[i], wanted.arguments[i]);
        }
    }
    std::vector<IrNode> values;
    std::vector<std::pair<std::string, IrType>> fields;
    for (std::size_t i = 0; i < expr.operands.size(); ++i) {
        const auto& name = expr.field_names[i];
        const auto found = expected_fields.find(name);
        // A copy: lowering the value can add symbols and move the table.
        std::optional<IrType> field_type;
        if (found != expected_fields.end()) field_type = found->second;
        auto value = this->value(expr.operands[i], context, field_type ? &*field_type : nullptr);
        if (field_type) require_type(value.type, *field_type, expr.operands[i].span);
        check_anonymous_field_type(value.type, name, expr.operands[i].span);
        fields.emplace_back(name, field_type ? *field_type : value.type);
        values.push_back(std::move(value));
    }
    const auto type = anonymous_record(fields);
    const auto record = type.symbol;
    const auto constructor = own_member(record, "init");
    resolve(constructor);
    std::vector<std::size_t> order(fields.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::ranges::sort(order, {}, [&](std::size_t i) -> const std::string& { return fields[i].first; });
    auto allocation = node(IrOp::Allocate, expr.span, type);
    allocation.symbol = constructor;
    if (std::ranges::is_sorted(order)) {
        for (auto& value : values) allocation.operands.push_back(std::move(value));
        return allocation;
    }
    // Written out of canonical order: each value is held in written order.
    auto result = node(IrOp::ScopedValue, expr.span, type);
    std::vector<IrNode> held;
    for (std::size_t i = 0; i < values.size(); ++i)
        held.push_back(save_temporary(std::move(values[i]), result.body, context, "$record." + fields[i].first, true));
    for (const auto i : order) allocation.operands.push_back(std::move(held[i]));
    result.body.push_back(std::move(allocation));
    return result;
}
