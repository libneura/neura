// Records (docs/design/Records030.md, Records).
//
// Included by lowering.cpp inside its anonymous namespace: these are members
// of Lowering. The parser built a record's fields and its expanded
// constructor. Here a record becomes a class: it is declared from a copy of
// its declaration that has three more members, the value members `equals`,
// `hash_code` and `to_string`, whose bodies are written as source would write
// them once the field types are known (fill_record_members). A hand-written
// class with the same members builds the same image apart from names. The
// record implies #Final and #Immutable, carries class.record, and its
// generated members carry `generated`.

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
            .help("remove it, or declare a class instead of a record");
    }
    static constexpr std::string_view reserved[] = {"init", "deinit", "equals", "hash_code", "to_string", "instance"};
    std::map<std::string, const Declaration*> seen;
    for (const auto& member : decl.members) {
        if (member.kind != DeclKind::Binding) continue;
        const auto at = member.name_span.value_or(member.span);
        if (std::ranges::find(reserved, member.name) != std::end(reserved))
            throw Diagnostic(at, "invalid record declaration").with_code("E0570")
                .label("a record component cannot be named '" + member.name + "'")
                .help("rename the component");
        // The generated `equals` names the record's type, which a field of
        // the same name would hide.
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
// declares the value members, whose bodies check_record writes, and the
// record's attributes.
void Lowering::declare_record(SymbolId id, const Declaration& decl) {
    const auto& at = decl.record->keyword;
    auto& members = record_members_[id];
    auto& equals = generated_declarations_.emplace_back(record_syntax::method(at, "equals", "bool"));
    Parameter other{};
    other.span = at;
    other.name = "other";
    other.type = record_syntax::type(at, "class");
    equals.parameters.push_back(std::move(other));
    members.push_back(&equals);
    members.push_back(&generated_declarations_.emplace_back(record_syntax::method(at, "hash_code", "uint32")));
    members.push_back(&generated_declarations_.emplace_back(record_syntax::method(at, "to_string", "string")));
    for (const auto* member : members) declare(*member, id, SymbolKind::Field);
    const auto init = own_member(id, "init");
    set_attribute(symbol(id), AttributeId::ClassRecord, attribute_symbol(init));
    const auto generated = attribute_list({attribute_text("record"), attribute_span(at)});
    set_attribute(symbol(init), AttributeId::Generated, generated);
    for (const auto* member : members) set_attribute(symbol(own_member(id, member->name)), AttributeId::Generated, generated);
}

void Lowering::lower_record_members(SymbolId id) {
    const auto found = record_members_.find(id);
    if (found == record_members_.end()) return;
    for (const auto* member : found->second) lower_declaration(own_member(id, member->name));
}

// The written tags of a record and the #Final and #Immutable it implies.
std::vector<TagSyntax> Lowering::record_tags(const Declaration& decl) const {
    auto tags = decl.tags;
    for (const auto* implied : {"Final", "Immutable"}) {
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
    if (decl.last && definition && !decl.cast_target) {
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
        !decl.static_member && !decl.cast_target) {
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
    } else if (decl.kind == DeclKind::Function && !decl.cast_target) {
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

// Why a field of type `type` cannot be held by a record, or nothing when it
// can (Records030.md, the record-eligible types). `inner` names the part of
// the type that fails, when it is not the type itself.
std::optional<std::string> Lowering::record_ineligible(const IrType& type, IrType& inner,
                                                       std::vector<IrType> path) const {
    switch (type.kind) {
    case TypeKind::Bool:
    case TypeKind::Integer:
    case TypeKind::Float:
    case TypeKind::String:
        return std::nullopt;
    case TypeKind::Tuple:
        for (const auto& element : type.arguments) {
            if (auto reason = record_ineligible(element, inner, path)) return reason;
        }
        return std::nullopt;
    case TypeKind::Enum: {
        if (!has_enum_payload(program_, type.symbol)) return std::nullopt;
        // A finite nested application (Box<Box<T>>) descends into a
        // written argument. Other revisits are inline cycles, checked by
        // containment once the program is specialized.
        const auto contains = [&](const auto& self, const IrType& parent) -> bool {
            return std::ranges::any_of(parent.arguments, [&](const IrType& part) {
                return part == type || self(self, part);
            });
        };
        for (const auto& parent : path)
            if (parent.symbol == type.symbol && !contains(contains, parent)) return std::nullopt;
        path.push_back(type);
        const auto arguments = enum_arguments(type);
        for (const auto& item : program_.symbols) {
            if (item.kind != SymbolKind::Variant || item.owner != type.symbol) continue;
            for (const auto& payload : item.payload_types) {
                const auto concrete = substitute(payload, arguments);
                if (concrete == type) continue;
                if (auto reason = record_ineligible(concrete, inner, path)) return reason;
            }
        }
        return std::nullopt;
    }
    case TypeKind::Object:
        if (record_class(type.symbol)) return std::nullopt;
        inner = type;
        if (type.name.starts_with('&')) return "a reference, which is not a value";
        if (type.symbol < program_.symbols.size() && program_.symbols[type.symbol].kind == SymbolKind::Interface)
            return "an interface, whose implementations need not be records";
        if (type.symbol == root_class_) return "the umbrella type 'class', which holds any class";
        if (is_function_value(type)) return "a function, which has no value equality";
        return "a class that is not a record, whose fields need not be immutable values";
    case TypeKind::Array:
    case TypeKind::List:
        inner = type;
        return "mutable";
    default:
        inner = type;
        if (is_function_value(type) || type.kind == TypeKind::Callable) return "a function, which has no value equality";
        return "not a value a record can hold";
    }
}

// Checks the field types of a record (E0571) and writes the bodies of its
// value members, which depend on them.
void Lowering::check_record(SymbolId id) {
    const auto found = record_members_.find(id);
    if (found == record_members_.end()) return;
    const auto& decl = *entries_[id].declaration;
    struct Field {
        std::string name;
        bool reference;
    };
    std::vector<Field> fields;
    for (const auto& member : decl.members) {
        if (member.kind != DeclKind::Binding) continue;
        const auto field = own_member(id, member.name);
        try {
            resolve(field);
        } catch (Diagnostic& error) {
            // `let x = record(count: limit);` is a record: `record` is reserved.
            if (error.code() == "E0421" && member.type && error.span.offset == member.type->span.offset)
                error.help("a record component is 'name: Type'; 'record' is a reserved word, so 'record(...)' "
                           "always begins a record");
            throw;
        }
        const auto& type = symbol(field).type;
        IrType inner = type;
        if (const auto reason = record_ineligible(type, inner)) {
            const auto at = member.type ? member.type->span : member.name_span.value_or(member.span);
            auto error = Diagnostic(at, "field '" + member.name + "' has type '" + describe(type) +
                                            "', which a record cannot hold").with_code("E0571");
            if (inner != type) error.label("it holds '" + describe(inner) + "', " + *reason);
            else error.label(*reason == "mutable" ? "a collection is mutable" : "'" + describe(type) + "' is " + *reason);
            const bool immutable_class = inner.kind == TypeKind::Object && inner.symbol < program_.symbols.size() &&
                program_.symbols[inner.symbol].kind == SymbolKind::Class &&
                has_tag(program_.symbols[inner.symbol], TagId::Immutable);
            if (immutable_class)
                error.help("declare '" + describe(inner) + "' as a record, so that a record can hold it");
            else
                error.help("hold a record, a tuple or an enum of eligible types, or declare '" + decl.name +
                           "' as an .Immutable class and not as a record");
            throw error;
        }
        fields.push_back({member.name, type.kind == TypeKind::Object});
    }
    // The qualified name, as the runtime writes a class's name.
    std::string qualified = symbol(id).name;
    for (auto owner = symbol(id).owner; owner != no_symbol && symbol(owner).kind != SymbolKind::File;
         owner = symbol(owner).owner) {
        if (!is_static_scope(symbol(owner))) qualified = symbol(owner).name + "." + qualified;
    }
    namespace rs = record_syntax;
    const auto& at = decl.record->keyword;
    const auto self = [&](const std::string& field) { return rs::field(at, "$instance", field); };
    // A class field is never absent, and an optional field is compared,
    // hashed and printed as one value, absence included.
    const auto value_member = [](Expr receiver, const std::string& name) {
        auto result = rs::member(std::move(receiver), name);
        result.implicit = true;
        return result;
    };
    for (auto* generated : found->second) {
        auto& member = *generated;
        member.body.clear();
        if (member.name == "equals") {
            // if (!(other is R)) { return false; }
            Statement guard{};
            guard.kind = StmtKind::If;
            guard.span = at;
            guard.expressions.push_back(rs::make(ExprKind::Unary, at, "!", {rs::cast(rs::name(at, "other"), rs::type(at, decl.name), true)}));
            guard.body.push_back(rs::expression_statement(StmtKind::Return, rs::make(ExprKind::Boolean, at, "false")));
            member.body.push_back(std::move(guard));
            // const $that = other as R;
            member.body.push_back(rs::binding(at, "$that", std::nullopt, rs::cast(rs::name(at, "other"), rs::type(at, decl.name)), true));
            std::optional<Expr> result;
            for (const auto& item : fields) {
                auto mine = self(item.name);
                auto theirs = rs::field(at, "$that", item.name);
                auto equal = rs::call(value_member(std::move(mine), "equals"), {std::move(theirs)});
                result = result ? rs::binary("&&", std::move(*result), std::move(equal)) : std::move(equal);
            }
            member.body.push_back(rs::expression_statement(StmtKind::Return, std::move(*result)));
        } else if (member.name == "hash_code") {
            // Start with 1; for each field, 31 times the hash plus the field's
            // hash, wrapping at 32 bits, computed in uint64 where nothing
            // overflows.
            member.body.push_back(rs::binding(at, "$hash", rs::type(at, "uint32"), rs::integer(at, "1"), false));
            for (const auto& item : fields) {
                auto hash = rs::call(value_member(self(item.name), "hash_code"));
                auto wide = rs::cast(std::move(hash), rs::type(at, "uint64"));
                auto product = rs::binary("*", rs::cast(rs::name(at, "$hash"), rs::type(at, "uint64")), rs::integer(at, "31"));
                auto sum = rs::binary("+", std::move(product), std::move(wide));
                auto masked = rs::binary("&", std::move(sum), rs::integer(at, "4294967295"));
                member.body.push_back(rs::assignment(rs::name(at, "$hash"), rs::cast(std::move(masked), rs::type(at, "uint32"))));
            }
            member.body.push_back(rs::expression_statement(StmtKind::Return, rs::name(at, "$hash")));
        } else {
            // "R(a: text, b: text)"
            std::optional<Expr> text;
            const auto append = [&](Expr piece) {
                text = text ? rs::binary("+", std::move(*text), std::move(piece)) : std::move(piece);
            };
            bool first = true;
            for (const auto& item : fields) {
                append(rs::string(at, (first ? qualified + "(" : std::string(", ")) + item.name + ": "));
                first = false;
                auto piece = rs::call(value_member(self(item.name), "to_string"));
                append(std::move(piece));
            }
            append(rs::string(at, ")"));
            member.body.push_back(rs::expression_statement(StmtKind::Return, std::move(*text)));
        }
    }
}

// `destroy` of a record (E0514): copies share their children, so the
// collector owns every record.
void Lowering::reject_record_destroy(const IrNode& object) const {
    if (object.type.kind != TypeKind::Object || !record_class(object.type.symbol)) return;
    throw Diagnostic(object.span, "a record cannot be destroyed").with_code("E0514")
        .label("'" + symbol(object.type.symbol).name + "' is a record")
        .note("a copy shares the values of its source, so the collector owns every record")
        .help("remove the 'destroy'; the record is collected when nothing refers to it");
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

// `with(source) { f: e, ... }` (Types.md, Records). The
// copy is a scoped value: the source in a temporary; the read of its first
// field, which traps as a field read through nil does before any
// replacement runs and is the first field's value when it is not replaced;
// the replacements in written order; the other fields that have no
// replacement, read from the source in declaration order; and the generated
// constructor with the values in declaration order. Nothing else allocates,
// so the copy is one allocation, and it shares every child with its source.
IrNode Lowering::copy(const Expr& expr, Context& context) {
    const auto& source_expr = expr.operands.front();
    auto source = value(source_expr, context);
    const auto type = source.type;
    if (type.kind != TypeKind::Object || !record_class(type.symbol)) {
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
            error.help("construct the class with 'new', or declare it as a record");
        else
            error.help("copy a value whose static type is a record");
        throw error;
    }
    const auto record = type.symbol;
    // The copy is a new record: its class is held to what `new` holds it to.
    check_constructed(record, expr.span, context, nullptr);
    std::vector<SymbolId> fields;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        if (symbol(id).kind == SymbolKind::Field && symbol(id).owner == record) fields.push_back(id);
    }
    for (const auto field : fields) resolve(field);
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
        auto place = node(IrOp::Field, expr.span, symbol(field).type);
        place.symbol = field;
        place.operands.push_back(held);
        return place;
    };
    std::vector<std::optional<IrNode>> values(fields.size());
    // The read of the first field is the nil check.
    auto first = save_temporary(read(fields.front()), body, context, "$copy.check", true);
    if (!replaced.contains(symbol(fields.front()).name)) values.front() = std::move(first);
    for (std::size_t i = 1; i < expr.operands.size(); ++i) {
        const auto index = static_cast<std::size_t>(
            std::ranges::find_if(fields, [&](SymbolId id) { return symbol(id).name == expr.labels[i]; }) -
            fields.begin());
        // A copy: lowering the value can add symbols and move the table.
        const auto field_type = symbol(fields[index]).type;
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
        if (member.kind != DeclKind::Function || member.name != "init" || member.static_member || member.cast_target)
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
    // A component's default is its field's value at its declaration (reflection's FieldInfo.has_default).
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
