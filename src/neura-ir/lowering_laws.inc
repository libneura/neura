// Laws031.md: translate ordinary typed NeuraIR expressions and proof syntax
// into a separate certificate. The kernel derives every judgment afresh.

struct Lowering::LawEnvironment {
    Context context;
    SymbolId owner;
    std::map<SymbolId, LawTerm> values;
    std::map<std::string, std::pair<std::uint32_t, LawTerm>, std::less<>> evidence;
    std::uint32_t next = 0;
    // The quantifier binders, in scope for narrowing in each law term.
    std::vector<Parameter> binders;
    std::optional<LawProof> measure{};
};

LawTerm law_truth(LawTerm value, const Span& span) {
    LawTerm yes{LawTermKind::Boolean, bool_type, span};
    yes.index = 1;
    return {LawTermKind::Equal, bool_type, span, no_symbol, no_symbol, 0, {std::move(value), std::move(yes)}};
}

[[noreturn]] void unsupported_law(const Span& span, std::string feature, unsigned phase) {
    throw Diagnostic(span, std::move(feature) + " is deferred to Phase " + std::to_string(phase)).with_code("E1421");
}

[[noreturn]] void bad_law_type(const Span& span, std::string message) {
    throw Diagnostic(span, std::move(message)).with_code("E1409");
}

std::uint32_t Lowering::law_value_binding(LawEnvironment& env, std::string name,
                                          const Span& span, const IrType& type) {
    const auto index = env.next++;
    if (name.empty() || name == "_") bad_law_type(span, "a law binding requires a name");
    auto& scope = env.context.scopes.back();
    if (scope.contains(name) || env.evidence.contains(name))
        bad_law_type(span, "duplicate law binding '" + name + "'");
    const auto id = add(SymbolKind::Parameter, name, span, env.owner);
    symbol(id).type = type;
    symbol(id).constant = true;
    env.context.scopes.back().emplace(std::move(name), id);
    env.values.emplace(id, LawTerm{LawTermKind::Variable, type, span, no_symbol, no_symbol, index});
    return index;
}

// A `for?` binder read as the C? it is in the law's code: the binder itself,
// which the proof checker gives the class and its nil.
std::optional<LawTerm> Lowering::law_nullable_binder(const IrNode& input, const LawEnvironment& env) {
    if (input.op != IrOp::Load && input.op != IrOp::Reference) return std::nullopt;
    const auto binding = env.values.find(input.symbol);
    const auto* payload = optional_payload(input.type);
    if (binding == env.values.end() || !payload || binding->second.type != *payload) return std::nullopt;
    auto result = binding->second;
    result.span = input.span;
    return result;
}

// A C? value where the proof checker takes a class value with its nil: a
// `for?` argument or witness. nil and a present value become the class value.
LawTerm Lowering::law_nullable_value(const IrNode& input, LawEnvironment& env, const IrType& type) {
    if (auto binder = law_nullable_binder(input, env)) return *binder;
    if (input.op == IrOp::EnumConstruct && input.symbol != no_symbol && optional_payload(input.type)) {
        if (input.operands.empty() && symbol(input.symbol).name == "None") return {LawTermKind::Nil, type, input.span};
        if (input.operands.size() == 1 && symbol(input.symbol).name == "Some") return law_term(input.operands.front(), env);
    }
    return law_term(input, env);
}

// A `for?` binder is a C?: a side of an equality typed at C must be a C,
// which an untested binder is not, as where a function takes a C (Laws.md).
// A bare binder has no test of its own.
void Lowering::law_binder_side(const Expr& side, const LawEnvironment& env, const IrType* compared) {
    if (!compared || side.kind != ExprKind::Name) return;
    for (auto scope = env.context.scopes.rbegin(); scope != env.context.scopes.rend(); ++scope) {
        const auto found = scope->find(side.text);
        if (found == scope->end()) continue;
        const auto& type = symbol(found->second).type;
        const auto* payload = optional_payload(type);
        if (payload && *payload == *compared && env.values.contains(found->second))
            throw Diagnostic(side.span, "a for? binder compared as a " + describe(*compared) + " without a test")
                .with_code("E1409")
                .label("'" + side.text + "' is a " + describe(type) + ", which may be nil")
                .help("compare at " + describe(type) + ", or quantify with 'for' over live instances");
        return;
    }
}

LawTerm Lowering::law_term(const Expr& syntax, LawEnvironment& env, const IrType* expected,
                           const IrType* nullable_class) {
    const Nest nest(*this, syntax.span);
    if (syntax.kind == ExprKind::Spawn || syntax.kind == ExprKind::Import ||
        (syntax.kind == ExprKind::Binary && (syntax.text == "===" || syntax.text == "!==")))
        throw Diagnostic(syntax.span, "host, task and identity operations are forbidden in laws").with_code("E1410");
    if (syntax.kind == ExprKind::Cast)
        throw Diagnostic(syntax.operator_span.value_or(syntax.span), "this operation may trap in a total law")
            .with_code("E1411").help("use a total operation, or express the checked precondition");

    try {
        // A test in the term narrows a `for?` binder, a C?, as in code
        // (Types.md, Narrowing).
        if (!env.binders.empty()) merge_present_reads(proved_present_reads(env.binders, syntax, presence_resolver(env.context)));
        // A `for?` binder where its class is expected stands for itself: the
        // proof checker requires it to be non-nil there (Laws.md).
        if (expected && !nullable_class && syntax.kind == ExprKind::Name) {
            for (auto scope = env.context.scopes.rbegin(); scope != env.context.scopes.rend(); ++scope) {
                const auto found = scope->find(syntax.text);
                if (found == scope->end()) continue;
                const auto* payload = optional_payload(symbol(found->second).type);
                if (payload && *payload == *expected && env.values.contains(found->second))
                    nullable_class = expected;
                break;
            }
        }
        if (nullable_class) {
            const auto optional = optional_type(*nullable_class, syntax.span, env.context);
            return law_nullable_value(value(syntax, env.context, &optional), env, *nullable_class);
        }
        auto lowered = value(syntax, env.context, expected);
        return law_term(lowered, env);
    } catch (const MissingPrimitiveWrapper&) {
        throw;
    } catch (Diagnostic& error) {
        if (error.data() && !error.data()->code.starts_with("E14"))
            error.with_code("E1409");
        throw;
    }
}

LawTerm Lowering::law_term(const IrNode& input, LawEnvironment& env) {
    LawTerm out{LawTermKind::Empty, input.type, input.span};
    const auto operands = [&](std::size_t begin = 0) {
        for (std::size_t i = begin; i < input.operands.size(); ++i)
            out.terms.push_back(law_term(input.operands[i], env));
    };
    // A `for?` binder is a C? in the law's code and the class with its nil
    // for the proof checker: a test for None compares it with nil, its
    // narrowed projection is the binder, and any other read is the optional
    // built from it.
    if (input.op == IrOp::Binary && input.text == "==" && input.operands.size() == 2 &&
        input.operands[0].op == IrOp::EnumTag && !input.operands[0].operands.empty()) {
        const auto& tested = input.operands[0].operands.front();
        if (auto binder = law_nullable_binder(tested, env);
            binder && input.operands[1].text ==
                std::to_string(enum_ordinal(program_, library_variant(tested.type.symbol, "None", input.span)))) {
            out.kind = LawTermKind::BooleanEqual;
            out.terms.push_back(*binder);
            out.terms.push_back({LawTermKind::Nil, binder->type, input.span});
            return out;
        }
    }
    if (input.op == IrOp::EnumProject && input.operands.size() == 1 && input.symbol != no_symbol &&
        symbol(input.symbol).name == "Some") {
        if (auto binder = law_nullable_binder(input.operands.front(), env)) return *binder;
    }
    if (auto binder = law_nullable_binder(input, env)) {
        const auto none = library_variant(input.type.symbol, "None", input.span);
        const auto some = library_variant(input.type.symbol, "Some", input.span);
        LawTerm test{LawTermKind::BooleanEqual, bool_type, input.span};
        test.terms.push_back(*binder);
        test.terms.push_back({LawTermKind::Nil, binder->type, input.span});
        LawTerm absent{LawTermKind::Constructor, input.type, input.span};
        absent.symbol = none;
        LawTerm present{LawTermKind::Constructor, input.type, input.span};
        present.symbol = some;
        present.terms.push_back(*binder);
        out.kind = LawTermKind::If;
        out.terms.push_back(std::move(test));
        out.terms.push_back(std::move(absent));
        out.terms.push_back(std::move(present));
        return out;
    }
    switch (input.op) {
    case IrOp::Load:
    case IrOp::Reference:
        if (const auto binding = env.values.find(input.symbol); binding != env.values.end()) {
            auto result = binding->second;
            result.span = input.span;
            return result;
        }
        if (input.symbol < program_.symbols.size() && symbol(input.symbol).kind == SymbolKind::Variant) {
            out.kind = LawTermKind::Constructor;
            out.symbol = input.symbol;
            break;
        }
        if (input.symbol < entries_.size() && symbol(input.symbol).kind == SymbolKind::Global &&
            symbol(input.symbol).constant) {
            out.kind = LawTermKind::Constant;
            out.symbol = input.symbol;
            const auto owner = symbol(input.symbol).owner;
            if (owner != no_symbol && symbol(owner).kind == SymbolKind::Module) {
                if (input.operands.empty()) out.receiver = owner;
                else if (input.operands.front().op != IrOp::Receiver)
                    out.receiver = input.operands.front().type.symbol;
            }
            break;
        }
        throw Diagnostic(input.span, "a law cannot read mutable or non-constant storage").with_code("E1410");
    case IrOp::Boolean:
        out.kind = LawTermKind::Boolean;
        out.index = input.text == "true";
        break;
    case IrOp::Nil:
        out.kind = LawTermKind::Nil;
        break;
    case IrOp::Allocate:
        out.kind = LawTermKind::Construct;
        out.symbol = input.symbol;
        operands();
        break;
    case IrOp::Tuple:
        out.kind = LawTermKind::Constructor;
        out.symbol = input.symbol;
        operands();
        break;
    case IrOp::EnumConstruct: {
        out.kind = LawTermKind::Constructor;
        out.symbol = input.symbol;
        const auto order = enum_field_order(input.text, input.operands.size());
        if (!order) bad_law_type(input.span, "invalid constructor payload order");
        out.terms.resize(input.operands.size());
        for (std::size_t i = 0; i < input.operands.size(); ++i)
            out.terms[(*order)[i]] = law_term(input.operands[i], env);
        break;
    }
    case IrOp::Field:
    case IrOp::Project:
    case IrOp::EnumProject:
        out.kind = LawTermKind::Project;
        out.symbol = input.symbol;
        // A projection without an operand names the current receiver's
        // storage in a class invariant. It cannot appear in a module law.
        if (input.op == IrOp::Field && input.operands.size() == 1 &&
            input.operands.front().op == IrOp::Receiver && symbol(env.context.owner).kind == SymbolKind::Class)
            break;
        if (!input.text.empty()) {
            const auto [end, error] = std::from_chars(input.text.data(), input.text.data() + input.text.size(), out.index);
            if (error != std::errc{} || end != input.text.data() + input.text.size())
                bad_law_type(input.span, "invalid law projection");
        }
        operands();
        break;
    case IrOp::Call:
    case IrOp::VirtualCall:
        out.kind = LawTermKind::Call;
        out.symbol = input.symbol;
        for (const auto& argument : input.type_arguments)
            out.terms.push_back({LawTermKind::TypeArgument, argument, input.span});
        if (input.op == IrOp::VirtualCall) {
            const auto& receiver = input.operands.front();
            if (receiver.type.kind == TypeKind::Object) {
                operands();
                break;
            }
            if (receiver.type.kind != TypeKind::Module)
                bad_law_type(receiver.span, "Phase 1 laws require statically resolved pure calls");
            if (receiver.op != IrOp::Receiver) out.receiver = receiver.type.symbol;
            operands(1);
        } else {
            const auto owner = symbol(input.symbol).owner;
            if (owner != no_symbol && symbol(owner).kind == SymbolKind::Module) out.receiver = owner;
            operands();
        }
        break;
    case IrOp::Unary:
        if (input.type.kind == TypeKind::Float) {
            out.kind = LawTermKind::FloatOp;
            out.text = input.text;
            operands();
            break;
        }
        if (input.operands.front().type.kind == TypeKind::Integer) {
            out.kind = LawTermKind::IntegerOp;
            out.text = input.text;
            operands();
            break;
        }
        if (input.text != "!" || input.operands.front().type != bool_type)
            throw Diagnostic(input.span, "operator may trap or observe class identity in a law").with_code("E1411");
        out.kind = LawTermKind::Not;
        operands();
        break;
    case IrOp::ReinterpretFloat:
        out.kind = LawTermKind::FloatOp;
        out.text = "bits";
        operands();
        break;
    case IrOp::TextLength:
        out.kind = LawTermKind::TextLength;
        operands();
        break;
    case IrOp::TextEqual:
    case IrOp::Binary:
        if (input.operands.front().type.kind == TypeKind::Float) {
            out.kind = input.type == bool_type ? LawTermKind::FloatCompare : LawTermKind::FloatOp;
            out.text = input.text;
            operands();
            break;
        }
        if (input.text == "==" || input.text == "!=") {
            const auto& compared = input.operands.front().type;
            if (compared.kind == TypeKind::Object &&
                std::ranges::none_of(input.operands, [](const IrNode& node) { return node.op == IrOp::Nil; }))
                throw Diagnostic(input.span, "object identity cannot be observed in a law").with_code("E1410");
            out.kind = LawTermKind::BooleanEqual;
            operands();
            if (input.text == "!=") return {LawTermKind::Not, bool_type, input.span, no_symbol, no_symbol, 0, {out}};
            break;
        }
        if (input.operands.front().type.kind == TypeKind::Integer) {
            out.kind = LawTermKind::IntegerOp;
            out.text = input.text;
            operands();
            break;
        }
        throw Diagnostic(input.span, "unchecked potential trap in a total law").with_code("E1411")
            .help("use a total operation in a Phase 1 law");
    case IrOp::ShortCircuit:
        out.kind = input.text == "&&" ? LawTermKind::And : LawTermKind::Or;
        operands();
        out.terms.push_back(law_term(input.body.front(), env));
        break;
    case IrOp::SelectValue:
        if (input.operands.size() != 1 || input.body.size() != 1 || input.alternative.size() != 1)
            bad_law_type(input.span, "unsupported conditional expression in a Phase 1 law");
        out.kind = LawTermKind::If;
        operands();
        out.terms.push_back(law_term(input.body.front(), env));
        out.terms.push_back(law_term(input.alternative.front(), env));
        break;
    case IrOp::ExternalCall:
    case IrOp::SchedulerCall:
    case IrOp::Spawn:
    case IrOp::ClassHash:
    case IrOp::ClassText:
    case IrOp::ValueEquals:
        throw Diagnostic(input.span, "host, task and identity operations are forbidden in laws")
            .with_code("E1410");
    case IrOp::Index:
    case IrOp::ClassCast:
    case IrOp::Convert:
    case IrOp::TrapMessage:
    case IrOp::Fail:
        throw Diagnostic(input.span, "this operation may trap in a total law").with_code("E1411");
    case IrOp::Integer:
        out.kind = LawTermKind::Integer;
        out.text = input.text;
        break;
    case IrOp::Float:
    case IrOp::String:
        out.kind = input.op == IrOp::Float ? LawTermKind::Float : LawTermKind::String;
        out.text = input.text;
        break;
    case IrOp::ScopedValue:
        // Lowering already checked key exhaustiveness and the table's
        // element type. Preserve the lookup itself in the proof record,
        // independently of the size of its executable dispatch tree.
        if (input.body.size() == 3 && input.body[0].op == IrOp::Initialize &&
            input.body[0].operands.size() == 1 && input.body[0].operands[0].type.kind == TypeKind::Table &&
            symbol(input.body[0].symbol).name == "$table" && input.body[1].op == IrOp::Initialize &&
            input.body[1].operands.size() == 1 && symbol(input.body[1].symbol).name == "$key") {
            // These temporaries were created in the enclosing module's
            // lexical scope. They must disappear with the proof.
            symbol(input.body[0].symbol).owner = env.owner;
            symbol(input.body[1].symbol).owner = env.owner;
            out.kind = LawTermKind::TableLookup;
            out.terms.push_back(law_term(input.body[0].operands.front(), env));
            const auto& key = input.body[1].operands.front();
            out.terms.push_back(law_term(key.op == IrOp::EnumTag ? key.operands.front() : key, env));
            break;
        }
        if (input.type.kind == TypeKind::Table && !input.body.empty() && input.body.back().op == IrOp::Tuple) {
            auto local = env;
            for (std::size_t i = 0; i + 1 < input.body.size(); ++i) {
                const auto& entry = input.body[i];
                if (entry.op != IrOp::Initialize || entry.operands.size() != 1)
                    bad_law_type(entry.span, "invalid table entry in law");
                symbol(entry.symbol).owner = env.owner;
                local.values.emplace(entry.symbol, law_term(entry.operands.front(), env));
            }
            return law_term(input.body.back(), local);
        }
        // An interpolated string lowered to its holes and their text
        // (direct_interpolation) is text, as its call of the formatter was.
        if (input.type == string_type && !input.body.empty() && input.body.front().op == IrOp::Initialize &&
            input.body.front().symbol != no_symbol && symbol(input.body.front().symbol).name == "$hole")
            unsupported_law(input.span, "formatting in law statements", 2);
        bad_law_type(input.span, "expression is unavailable in Phase 1 law propositions");
    default:
        bad_law_type(input.span, "expression is unavailable in Phase 1 law propositions");
    }
    return out;
}

SymbolId Lowering::law_name(const Expr& syntax, LawEnvironment& env, SymbolId* explicit_receiver) {
    if (syntax.kind == ExprKind::Name)
        return find(syntax.text, env.context, syntax.span, explicit_receiver);
    if (syntax.kind != ExprKind::Member) return no_symbol;
    auto module = law_name(syntax.operands.front(), env);
    if (module == no_symbol) return module;
    resolve(module);
    if (symbol(module).kind == SymbolKind::Import) module = symbol(module).type.symbol;
    if (symbol(module).kind != SymbolKind::Module) return no_symbol;
    const auto id = member(module, syntax.text, !inside(env.context.owner, module));
    if (explicit_receiver) *explicit_receiver = module;
    return id;
}

// Keep the contract's abstract statement intact in NeuraIR. Only the
// expressions being type-checked in this provider use its bound aliases.
void Lowering::specialize_law_term(LawTerm& term, SymbolId provider, SymbolId scope) {
    term.type = visible_type(module_type(std::move(term.type), provider), scope);
    for (auto& child : term.terms) specialize_law_term(child, provider, scope);
}

// Expand the types in a named proposition, including its calls' type operands.
// A nested quantifier in this copy is no longer bound by the original symbol.
void Lowering::instantiate_law_term(LawTerm& term, const Substitution& arguments) {
    if (arguments.empty()) return;
    term.type = substitute(std::move(term.type), arguments);
    if (term.kind == LawTermKind::Forall || term.kind == LawTermKind::NullableForall ||
        term.kind == LawTermKind::Exists)
        term.symbol = no_symbol;
    for (auto& child : term.terms) instantiate_law_term(child, arguments);
}

LawTerm Lowering::law_proposition(const PropositionSyntax& syntax, LawEnvironment& env) {
    const Nest nest(*this, syntax.span);
    using Kind = PropositionSyntax::Kind;
    switch (syntax.kind) {
    case Kind::Equality: {
        // A law's equation, for the equality migration's site list
        // (equality_sites.hpp): not an operator, so never rewritten.
        if (syntax.operator_span && recording_equality_sites())
            add_equality_site({*syntax.operator_span, syntax.span, "law", "law", "law", false});
        auto expected = syntax.type ? std::optional{type(*syntax.type, env.context)} : std::nullopt;
        law_binder_side(syntax.expressions[0], env, expected ? &*expected : nullptr);
        auto left = law_term(syntax.expressions[0], env, expected ? &*expected : nullptr);
        law_binder_side(syntax.expressions[1], env, &left.type);
        auto right = law_term(syntax.expressions[1], env, &left.type);
        auto result_type = expected.value_or(left.type);
        return {LawTermKind::Equal, std::move(result_type), syntax.span, no_symbol, no_symbol, 0,
                {std::move(left), std::move(right)}};
    }
    case Kind::Boolean: {
        const auto& expression = syntax.expressions.front();
        const bool call = expression.kind == ExprKind::Call;
        const auto& callee = call ? expression.operands.front() : expression;
        SymbolId receiver = no_symbol;
        const auto target = law_name(callee, env, &receiver);
        if (target == no_symbol || symbol(target).kind != SymbolKind::Law)
            return law_truth(law_term(expression, env, &bool_type), syntax.span);

        program_.name_uses.emplace_back(callee.span, target);
        const auto& record = resolve_law_statement(target, callee.span);
        auto statement = record.statement;
        const auto generics = symbol(target).generics;
        instantiate_law_term(statement, type_arguments(generics, expression.type_arguments, callee.span, env.context));
        specialize_law_term(statement, receiver == no_symbol ? env.context.owner : receiver, env.context.owner);
        const auto introductions = record.introductions;
        std::map<std::uint32_t, LawTerm> inputs;
        std::size_t argument = 1;
        auto* claim = &statement;
        std::vector<LawTerm> hypotheses;
        for (std::uint32_t i = 0; i < introductions; ++i) {
            if (claim->kind == LawTermKind::Implies) {
                hypotheses.push_back(claim->terms.front());
            } else {
                if (argument >= expression.operands.size())
                    bad_law_type(callee.span, "missing quantified argument to law '" + symbol(target).name + "'");
                // A for? law takes a C? argument, nil included (Laws.md).
                const auto& operand = expression.operands[argument++];
                inputs.emplace(claim->index, law_term(operand, env, &claim->type,
                    claim->kind == LawTermKind::NullableForall ? &claim->type : nullptr));
            }
            claim = &claim->terms.back();
        }
        if (call && argument != expression.operands.size())
            bad_law_type(expression.operands[argument].span, "too many arguments to law '" + symbol(target).name + "'");
        const auto instantiate = [&](const auto& self, const LawTerm& source) -> LawTerm {
            if (source.kind == LawTermKind::Variable) {
                if (const auto input = inputs.find(source.index); input != inputs.end()) return input->second;
            }
            auto term = source;
            if (source.kind == LawTermKind::Forall || source.kind == LawTermKind::NullableForall ||
                source.kind == LawTermKind::Exists) {
                term.index = env.next++;
                inputs.emplace(source.index, LawTerm{LawTermKind::Variable, source.type, source.span,
                                                      no_symbol, no_symbol, term.index});
            }
            if (receiver != no_symbol && term.receiver == no_symbol &&
                (term.kind == LawTermKind::Call || term.kind == LawTermKind::Constant)) {
                const auto owner = symbol(term.symbol).owner;
                for (auto module = receiver; module != no_symbol; module = symbol(module).base) {
                    if (module != owner) continue;
                    term.receiver = receiver;
                    break;
                }
            }
            term.terms.clear();
            for (const auto& subterm : source.terms) term.terms.push_back(self(self, subterm));
            return term;
        };
        auto result = instantiate(instantiate, *claim);
        for (auto it = hypotheses.rbegin(); it != hypotheses.rend(); ++it)
            result = {LawTermKind::Implies, {}, syntax.span, no_symbol, no_symbol, law_no_binding,
                      {instantiate(instantiate, *it), std::move(result)}};
        return result;
    }
    case Kind::All:
    case Kind::Either: {
        LawTerm result{syntax.kind == Kind::All ? LawTermKind::All : LawTermKind::Either, {}, syntax.span};
        for (const auto& part : syntax.propositions) result.terms.push_back(law_proposition(part, env));
        return result;
    }
    case Kind::Not:
        return {LawTermKind::Implies, {}, syntax.span, no_symbol, no_symbol, law_no_binding,
                {law_proposition(syntax.propositions.front(), env), LawTerm{LawTermKind::Empty, {}, syntax.span}}};
    case Kind::Given:
        return {LawTermKind::Implies, {}, syntax.span, no_symbol, no_symbol, law_no_binding,
                {law_proposition(syntax.propositions[0], env), law_proposition(syntax.propositions[1], env)}};
    case Kind::For: {
        const auto saved = env.context.scopes.size();
        env.context.scopes.emplace_back();
        std::vector<LawTerm> quantifiers;
        for (const auto& param : syntax.parameters) {
            auto domain = type(param.type, env.context);
            const auto index = law_value_binding(env, param.name, param.span, domain);
            quantifiers.push_back({LawTermKind::Forall, std::move(domain), param.span, no_symbol, no_symbol, index});
        }
        auto body = law_proposition(syntax.propositions.front(), env);
        env.context.scopes.resize(saved);
        for (auto it = quantifiers.rbegin(); it != quantifiers.rend(); ++it) {
            it->terms.push_back(std::move(body));
            body = std::move(*it);
        }
        return body;
    }
    case Kind::NoTrap:
    case Kind::Traps: {
        auto operand = law_term(syntax.expressions.front(), env);
        LawTerm claim{syntax.kind == Kind::NoTrap ? LawTermKind::NoTrap : LawTermKind::Traps,
                      operand.type, syntax.span};
        if (syntax.trap_class) claim.text = syntax.trap_class->text;
        claim.terms.push_back(std::move(operand));
        return claim;
    }
    case Kind::Outcome: {
        auto claim = law_proposition(syntax.propositions.front(), env);
        claim.kind = LawTermKind::Outcome;
        return claim;
    }
    }
    bad_law_type(syntax.span, "unknown law proposition");
}

Lowering::LawEnvironment Lowering::law_statement(IrLawRecord& record, const Declaration& decl) {
    using Kind = LawItemSyntax::Kind;
    LawEnvironment env{context(record.owner), record.law_symbol, {}, {}, 0, {}};
    env.context.scopes.emplace_back();
    if (!decl.generics.empty()) {
        auto scope = context(record.law_symbol);
        resolve_generics(record.law_symbol, decl, scope);
        for (const auto id : symbol(record.law_symbol).generics)
            env.context.scopes.back().emplace(symbol(id).name, id);
    }
    std::vector<LawTerm> binders;
    std::vector<LawTerm> claims;
    for (const auto& item : decl.law->items) {
        if (decl.law->invariant && item.kind != Kind::Holds && item.kind != Kind::Claim)
            bad_law_type(item.span, "an invariant requires 'holds' or 'claim' clauses about instance fields");
        switch (item.kind) {
        case Kind::For:
        case Kind::Exists:
            for (const auto& parameter : item.parameters) {
                auto domain = type(parameter.type, env.context);
                if (item.nullable && domain.kind != TypeKind::Object)
                    bad_law_type(parameter.type.span, "'for?' requires an immutable class type");
                if (parameter.default_value || parameter.variadic)
                    bad_law_type(parameter.span, "a law quantifier cannot be variadic or have a default");
                const auto index = law_value_binding(env, parameter.name, parameter.span, domain);
                const auto id = env.context.scopes.back().at(parameter.name);
                // `for?` includes nil, so its binder is a C? in the law's
                // code; the proof checker keeps the class and its nil.
                if (item.nullable) symbol(id).type = optional_type(domain, parameter.span, env.context);
                env.binders.push_back(parameter);
                symbol(record.law_symbol).parameters.push_back(id);
                const auto kind = item.kind == Kind::Exists ? LawTermKind::Exists
                    : item.nullable ? LawTermKind::NullableForall : LawTermKind::Forall;
                binders.push_back({kind, std::move(domain), parameter.span, id, no_symbol, index});
            }
            break;
        case Kind::Given: {
            auto statement = law_proposition(*item.proposition, env);
            const auto index = item.binding ? env.next++ : law_no_binding;
            SymbolId id = no_symbol;
            if (item.binding) {
                const auto& name = item.binding->text;
                if (env.context.scopes.back().contains(name) ||
                    !env.evidence.emplace(name, std::pair{index, statement}).second)
                    bad_law_type(item.binding->span, "duplicate hypothesis '" + name + "'");
                id = add(SymbolKind::Parameter, name, item.binding->span, record.law_symbol);
                symbol(id).constant = true;
                symbol(id).type = void_type;
                symbol(record.law_symbol).parameters.push_back(id);
            }
            binders.push_back({LawTermKind::Implies, {}, item.span, id, no_symbol, index,
                               {std::move(statement)}});
            break;
        }
        case Kind::Last: {
            const auto expected = item.type ? std::optional{type(*item.type, env.context)} : std::nullopt;
            auto value = law_term(item.expressions.front(), env, expected ? &*expected : nullptr);
            const auto& name = item.binding->text;
            law_value_binding(env, name, item.binding->span, value.type);
            env.values[env.context.scopes.back().at(name)] = value;
            record.abbreviations.push_back({name, std::move(value), static_cast<std::uint32_t>(binders.size())});
            break;
        }
        case Kind::Claim:
            claims.push_back(law_proposition(*item.proposition, env));
            break;
        case Kind::Holds:
            claims.push_back(law_truth(law_term(item.expressions.front(), env, &bool_type), item.span));
            break;
        case Kind::Refutes:
            claims.push_back({LawTermKind::Empty, {}, item.span});
            break;
        case Kind::Measure:
            if (env.measure) bad_law_type(item.keyword, "a law has at most one measure");
            if (!decl.law->proof || decl.law->invariant)
                bad_law_type(item.keyword, "a measure requires an explicit proof on this declaration");
            env.measure = LawProof{LawProofKind::Measure, item.keyword};
            for (const auto& expression : item.expressions) {
                auto rank = law_term(expression, env);
                if (rank.type.kind == TypeKind::Tuple && rank.kind == LawTermKind::Constructor) {
                    for (auto& part : rank.terms) env.measure->terms.push_back(std::move(part));
                } else {
                    env.measure->terms.push_back(std::move(rank));
                }
            }
            break;
        case Kind::NoTrap:
        case Kind::Traps: {
            PropositionSyntax syntax{};
            syntax.kind = item.kind == Kind::NoTrap ? PropositionSyntax::Kind::NoTrap : PropositionSyntax::Kind::Traps;
            syntax.expressions = item.expressions;
            syntax.trap_class = item.trap_class;
            syntax.span = item.span;
            claims.push_back(law_proposition(syntax, env));
            break;
        }
        case Kind::Outcome: {
            auto claim = law_proposition(*item.proposition, env);
            claim.kind = LawTermKind::Outcome;
            claims.push_back(std::move(claim));
            break;
        }
        }
    }
    if (claims.empty())
        throw Diagnostic(decl.law->close, "a law must declare a claim").with_code("E1403");
    auto body = claims.size() == 1 ? std::move(claims.front())
        : LawTerm{LawTermKind::All, {}, decl.law->keyword, no_symbol, no_symbol, 0, std::move(claims)};
    const auto first_exists = std::ranges::find(binders, LawTermKind::Exists, &LawTerm::kind);
    record.introductions = static_cast<std::uint32_t>(first_exists - binders.begin());
    for (auto binder = binders.rbegin(); binder != binders.rend(); ++binder) {
        binder->terms.push_back(std::move(body));
        body = std::move(*binder);
    }
    record.statement = std::move(body);
    return env;
}

const LawTerm* law_goal(const IrLawRecord& record) {
    const auto* goal = &record.statement;
    for (std::uint32_t i = 0; i < record.introductions; ++i) goal = &goal->terms.back();
    return goal;
}

std::uint32_t next_law_binder(const LawTerm& term) {
    auto next = term.index < law_wildcard_arm ? term.index + 1 : 0;
    for (const auto& nested : term.terms) next = std::max(next, next_law_binder(nested));
    return next;
}

Lowering::LawEnvironment Lowering::inherited_law_environment(const IrLawRecord& law, SymbolId module) {
    LawEnvironment env{context(module), law.law_symbol, {}, {}, 0, {}};
    env.context.scopes.emplace_back();
    for (const auto id : symbol(law.law_symbol).generics)
        env.context.scopes.back().emplace(symbol(id).name, id);
    env.next = next_law_binder(law.statement);
    for (const auto* item = &law.statement; !item->terms.empty(); item = &item->terms.back()) {
        const bool implication = item->kind == LawTermKind::Implies;
        if (!implication && item->kind != LawTermKind::Forall && item->kind != LawTermKind::NullableForall &&
            item->kind != LawTermKind::Exists)
            break;
        auto id = item->symbol;
        if (id == no_symbol) {
            if (implication) continue;
            break;
        }
        const auto& parameter = symbol(id);
        if (parameter.kind != SymbolKind::Parameter || parameter.owner != law.law_symbol) break;
        if (implication) {
            env.evidence.emplace(parameter.name, std::pair{item->index, item->terms.front()});
        } else {
            const auto name = parameter.name;
            if (parameter.type != item->type && item->kind != LawTermKind::NullableForall) {
                id = add(SymbolKind::Parameter, name, item->span, law.law_symbol);
                symbol(id).type = item->type;
                symbol(id).constant = true;
            }
            env.context.scopes.back().emplace(name, id);
            env.values.emplace(id, LawTerm{LawTermKind::Variable, item->type, item->span,
                                          no_symbol, no_symbol, item->index});
        }
    }
    for (const auto& abbreviation : law.abbreviations) {
        const auto& value = abbreviation.value;
        law_value_binding(env, abbreviation.name, value.span, value.type);
        env.values[env.context.scopes.back().at(abbreviation.name)] = value;
    }
    return env;
}

LawProof Lowering::law_evidence(const Expr& syntax, LawEnvironment& env) {
    const Nest nest(*this, syntax.span);
    if (syntax.kind == ExprKind::Name) {
        if (const auto given = env.evidence.find(syntax.text); given != env.evidence.end())
            return {LawProofKind::Assumption, syntax.span, no_symbol, no_symbol, given->second.first};
    }
    const bool call = syntax.kind == ExprKind::Call;
    const auto& name = call ? syntax.operands.front() : syntax;
    if (call && name.kind == ExprKind::Name && (name.text == "sym" || name.text == "trans")) {
        if (!syntax.type_arguments.empty())
            bad_law_type(name.span, name.text + " does not take type arguments");
        LawProof result{name.text == "sym" ? LawProofKind::Sym : LawProofKind::Trans, syntax.span};
        for (std::size_t i = 1; i < syntax.operands.size(); ++i)
            result.proofs.push_back(law_evidence(syntax.operands[i], env));
        return result;
    }
    if (call && name.kind == ExprKind::Name && name.text == "cong") {
        if (syntax.operands.size() != 3)
            bad_law_type(syntax.span, "cong requires a function and an equality witness");
        auto fact = law_evidence(syntax.operands[2], env);
        const auto equation = law_evidence_type(fact, env);
        if (!equation || equation->kind != LawTermKind::Equal)
            bad_law_type(syntax.operands[2].span, "cong requires equality evidence");
        const auto& callee = syntax.operands[1];
        SymbolId receiver = no_symbol;
        const auto function = law_name(callee, env, &receiver);
        if (function == no_symbol || symbol(function).kind != SymbolKind::Function)
            bad_law_type(callee.span, "cong requires a named pure function");
        resolve(function);
        const auto generics = symbol(function).generics;
        const auto arguments = type_arguments(generics, syntax.type_arguments, name.span, env.context);
        const auto result = substitute(symbol(function).type, arguments);
        LawTerm applied{LawTermKind::Call, result, callee.span, function, receiver};
        for (std::size_t i = 0; i < generics.size(); ++i)
            applied.terms.push_back({LawTermKind::TypeArgument, arguments.at(generics[i]), syntax.type_arguments[i].span});
        applied.terms.push_back({LawTermKind::Hole, equation->type, callee.span});
        LawProof proof{LawProofKind::Cong, syntax.span};
        proof.terms.push_back(std::move(applied));
        proof.proofs.push_back(std::move(fact));
        return proof;
    }
    SymbolId receiver = no_symbol;
    const auto target = law_name(name, env, &receiver);
    if (target == no_symbol || symbol(target).kind != SymbolKind::Law)
        bad_law_type(name.span, "expected a hypothesis or a law proof");
    program_.name_uses.emplace_back(name.span, target);
    LawProof result{LawProofKind::Apply, syntax.span, target, receiver};
    const auto declaration = std::ranges::find_if(program_.laws, [&](const IrLawRecord& record) {
        return record.law_symbol == target && record.owner == symbol(target).owner;
    });
    if (declaration == program_.laws.end()) bad_law_type(name.span, "law has no typed statement");
    const auto generics = symbol(target).generics;
    const auto arguments = type_arguments(generics, syntax.type_arguments, name.span, env.context);
    for (std::size_t i = 0; i < generics.size(); ++i)
        result.terms.push_back({LawTermKind::TypeArgument, arguments.at(generics[i]), syntax.type_arguments[i].span});
    auto term = &declaration->statement;
    for (std::size_t i = 1; i < syntax.operands.size(); ++i) {
        if (term->kind == LawTermKind::Forall || term->kind == LawTermKind::NullableForall) {
            // A for? law takes a C? argument, nil included (Laws.md).
            const auto provider = receiver == no_symbol ? env.context.owner : receiver;
            const auto domain = substitute(term->type, arguments);
            const auto expected = visible_type(module_type(domain, provider), env.context.owner);
            result.terms.push_back(law_term(syntax.operands[i], env, &expected,
                term->kind == LawTermKind::NullableForall ? &expected : nullptr));
        } else if (term->kind == LawTermKind::Implies) {
            result.proofs.push_back(law_evidence(syntax.operands[i], env));
        } else {
            bad_law_type(syntax.operands[i].span, "too many arguments to law '" + symbol(target).name + "'");
        }
        term = &term->terms.back();
    }
    return result;
}

std::optional<LawTerm> Lowering::law_evidence_type(const LawProof& proof, const LawEnvironment& env) {
    if (proof.kind == LawProofKind::Assumption) {
        for (const auto& item : env.evidence)
            if (item.second.first == proof.index) return item.second.second;
    }
    if (proof.kind == LawProofKind::Apply) {
        const auto record = std::ranges::find(program_.laws, proof.symbol, &IrLawRecord::law_symbol);
        if (record != program_.laws.end()) {
            auto goal = *law_goal(*record);
            const auto& generics = symbol(proof.symbol).generics;
            Substitution arguments;
            for (std::size_t i = 0; i < generics.size(); ++i)
                arguments.emplace(generics[i], proof.terms.at(i).type);
            instantiate_law_term(goal, arguments);
            const auto provider = proof.receiver == no_symbol ? env.context.owner : proof.receiver;
            specialize_law_term(goal, provider, env.context.owner);
            return goal;
        }
    }
    if (proof.kind == LawProofKind::Cong && !proof.terms.empty())
        return LawTerm{LawTermKind::Equal, proof.terms.front().type, proof.span};
    if ((proof.kind == LawProofKind::Sym || proof.kind == LawProofKind::Trans) && !proof.proofs.empty())
        return law_evidence_type(proof.proofs.front(), env);
    return std::nullopt;
}

LawProof Lowering::law_proof(const ProofSyntax& syntax, LawEnvironment& env, const LawTerm* goal) {
    const Nest nest(*this, syntax.span);
    using Kind = ProofSyntax::Kind;
    LawProof proof{LawProofKind::Block, syntax.keyword};
    if (proof.span.length == 0) proof.span = syntax.span;
    const auto child = [&](std::size_t i, const LawTerm* expected = nullptr) {
        return law_proof(syntax.children.at(i), env, expected);
    };
    const auto evidence = [&] {
        return child(0);
    };
    const auto bind_evidence = [&](const Token& name, LawTerm type) {
        const auto index = env.next++;
        if (!env.evidence.emplace(name.text, std::pair{index, std::move(type)}).second)
            bad_law_type(name.span, "duplicate hypothesis '" + name.text + "'");
        return index;
    };
    const auto branch = [&](const ProofSyntax& body, LawEnvironment local, const LawTerm* expected) {
        local.context.scopes.emplace_back();
        return law_proof(body, local, expected);
    };
    switch (syntax.kind) {
    case Kind::Reflexivity:
        proof.kind = LawProofKind::Refl;
        proof.span = syntax.span;
        break;
    case Kind::Decide:
        proof.kind = LawProofKind::Decide;
        break;
    case Kind::Term:
        return law_evidence(*syntax.expression, env);
    case Kind::Block: {
        auto local = env;
        local.context.scopes.emplace_back();
        const auto* remaining = goal;
        for (const auto& step : syntax.children) {
            if (step.kind == Kind::Last) {
                const auto expected = step.type ? std::optional{type(*step.type, local.context)} : std::nullopt;
                auto value = law_term(*step.expression, local, expected ? &*expected : nullptr);
                const auto& name = step.bindings.front();
                law_value_binding(local, name.text, name.span, value.type);
                local.values[local.context.scopes.back().at(name.text)] = value;
                LawProof definition{LawProofKind::Local, step.span};
                definition.terms.push_back(std::move(value));
                proof.proofs.push_back(std::move(definition));
                continue;
            }
            proof.proofs.push_back(law_proof(step, local, remaining));
            if (remaining && ((step.kind == Kind::Witness && remaining->kind == LawTermKind::Exists) ||
                (step.kind == Kind::Intro && (remaining->kind == LawTermKind::Implies ||
                                             remaining->kind == LawTermKind::Forall ||
                                             remaining->kind == LawTermKind::NullableForall))))
                remaining = &remaining->terms.back();
        }
        break;
    }
    case Kind::Rewrite: {
        if (!syntax.proposition)
            throw Diagnostic(syntax.keyword, "rewrite without an explicit motive is deferred to a later phase")
                .with_code("E1421");
        proof.kind = syntax.reverse ? LawProofKind::RewriteReverse : LawProofKind::Rewrite;
        proof.proofs.push_back(evidence());
        const auto equation = law_evidence_type(proof.proofs.front(), env);
        if (!equation || equation->kind != LawTermKind::Equal)
            bad_law_type(syntax.span, "rewrite requires equality evidence");
        auto local = env;
        local.context.scopes.emplace_back();
        const auto id = add(SymbolKind::Parameter, "_", syntax.span, env.owner);
        symbol(id).type = equation->type;
        symbol(id).constant = true;
        local.context.scopes.back().emplace("_", id);
        local.values.emplace(id, LawTerm{LawTermKind::Hole, equation->type, syntax.span});
        proof.terms.push_back(law_proposition(*syntax.proposition, local));
        break;
    }
    case Kind::Have: {
        proof.kind = LawProofKind::Have;
        auto proposition = law_proposition(*syntax.proposition, env);
        proof.proofs.push_back(child(0, &proposition));
        proof.index = bind_evidence(syntax.bindings.front(), proposition);
        proof.terms.push_back(std::move(proposition));
        break;
    }
    case Kind::Witness:
        proof.kind = LawProofKind::Witness;
        proof.terms.push_back(law_term(*syntax.expression, env,
            goal && goal->kind == LawTermKind::Exists ? &goal->type : nullptr));
        break;
    case Kind::Intro: {
        proof.kind = LawProofKind::Intro;
        const auto& name = syntax.bindings.front();
        if (goal && goal->kind == LawTermKind::Implies) {
            const auto existing = env.evidence.find(name.text);
            proof.index = existing != env.evidence.end() && existing->second.first == goal->index
                ? goal->index : bind_evidence(name, goal->terms.front());
        } else if (goal && (goal->kind == LawTermKind::Forall || goal->kind == LawTermKind::NullableForall)) {
            proof.index = law_value_binding(env, name.text, name.span, goal->type);
            // A name introduced for a for? goal is a C? as the binder is.
            if (goal->kind == LawTermKind::NullableForall) {
                const auto id = env.context.scopes.back().at(name.text);
                symbol(id).type = optional_type(goal->type, name.span, env.context);
                Parameter introduced;
                introduced.span = name.span;
                introduced.name = name.text;
                env.binders.push_back(std::move(introduced));
            }
        } else {
            bad_law_type(syntax.span, "intro requires an implication or universal goal");
        }
        break;
    }
    case Kind::Absurd:
    case Kind::Contradiction:
    case Kind::Inject: {
        proof.kind = syntax.kind == Kind::Absurd ? LawProofKind::Absurd :
            syntax.kind == Kind::Contradiction ? LawProofKind::Contradiction : LawProofKind::Inject;
        proof.proofs.push_back(evidence());
        if (syntax.kind == Kind::Inject) {
            const auto equation = law_evidence_type(proof.proofs.front(), env);
            std::size_t index = 0;
            for (const auto& name : syntax.bindings) {
                LawTerm extracted{LawTermKind::Equal, {}, name.span};
                if (equation && equation->kind == LawTermKind::Equal && equation->terms[0].terms.size() > index)
                    extracted.type = equation->terms[0].terms[index].type;
                proof.bindings.push_back(bind_evidence(name, std::move(extracted)));
                ++index;
            }
        }
        break;
    }
    case Kind::Split:
        proof.kind = LawProofKind::Split;
        for (std::size_t i = 0; i < syntax.children.size(); ++i) {
            const auto* part = goal && goal->kind == LawTermKind::All && i < goal->terms.size() ? &goal->terms[i] : nullptr;
            proof.proofs.push_back(branch(syntax.children[i], env, part));
        }
        break;
    case Kind::ChooseLeft:
    case Kind::ChooseRight: {
        const auto side = syntax.kind == Kind::ChooseRight ? 1 : 0;
        proof.kind = side ? LawProofKind::ChooseRight : LawProofKind::ChooseLeft;
        const auto* choice = goal && goal->kind == LawTermKind::Either ? &goal->terms[side] : nullptr;
        proof.proofs.push_back(branch(syntax.children.front(), env, choice));
        break;
    }
    case Kind::If: {
        proof.kind = LawProofKind::If;
        proof.terms.push_back(law_term(*syntax.expression, env, &bool_type));
        proof.index = syntax.bindings.empty() ? law_no_binding : env.next++;
        for (std::size_t i = 0; i < 2; ++i) {
            auto local = env;
            if (!syntax.bindings.empty()) {
                auto claim = law_truth(proof.terms.front(), syntax.bindings.front().span);
                claim.terms[1].index = i == 0;
                if (!local.evidence.try_emplace(syntax.bindings.front().text, proof.index, std::move(claim)).second)
                    bad_law_type(syntax.bindings.front().span, "duplicate hypothesis in proof branch");
            }
            proof.proofs.push_back(branch(syntax.children[i], std::move(local), goal));
        }
        break;
    }
    case Kind::Match: {
        proof.kind = LawProofKind::Match;
        const auto& scrutinee = *syntax.expression;
        const auto hypothesis = scrutinee.kind == ExprKind::Name ? env.evidence.find(scrutinee.text) : env.evidence.end();
        if (hypothesis == env.evidence.end())
            proof.terms.push_back(law_term(scrutinee, env));
        else {
            if (hypothesis->second.second.kind != LawTermKind::Either)
                bad_law_type(scrutinee.span, "proof match requires a bool, enum, or disjunction");
            proof.proofs.push_back(law_evidence(scrutinee, env));
        }
        for (const auto& arm : syntax.arms) {
            const auto& pattern = arm.pattern;
            LawProof entry{LawProofKind::Arm, pattern.span};
            auto local = env;
            local.context.scopes.emplace_back();
            if (hypothesis != env.evidence.end()) {
                if ((pattern.name != "Left" && pattern.name != "Right") || pattern.elements.size() != 1)
                    bad_law_type(pattern.span, "disjunction arms must be Left(witness) or Right(witness)");
                entry.index = pattern.name == "Right";
                const auto& element = pattern.elements.front();
                const auto index = local.next++;
                if (element.kind == PatternSyntax::Kind::Binding)
                    local.evidence.emplace(element.name, std::pair{index, hypothesis->second.second.terms[entry.index]});
                entry.bindings.push_back(index);
            } else if (pattern.kind == PatternSyntax::Kind::Wildcard) {
                entry.index = law_wildcard_arm;
            } else if (proof.terms.front().type == bool_type) {
                if (pattern.name != "true" && pattern.name != "false")
                    bad_law_type(pattern.span, "boolean proof pattern must be true or false");
                entry.index = pattern.name == "true";
            } else if (proof.terms.front().type.kind == TypeKind::Enum) {
                const auto& domain = proof.terms.front().type;
                const auto name = pattern.name.substr(pattern.name.find_last_of('.') + 1);
                entry.symbol = own_member(domain.symbol, name);
                if (entry.symbol == no_symbol || symbol(entry.symbol).kind != SymbolKind::Variant)
                    bad_law_type(pattern.name_span, "unknown proof pattern variant '" + pattern.name + "'");
                const auto types = enum_arguments(domain);
                const auto payloads = symbol(entry.symbol).payload_types;
                if (pattern.elements.size() != payloads.size())
                    bad_law_type(pattern.span, "proof pattern has the wrong number of payload bindings");
                for (std::size_t i = 0; i < pattern.elements.size(); ++i) {
                    const auto& binding = pattern.elements[i];
                    if (binding.kind == PatternSyntax::Kind::Wildcard) entry.bindings.push_back(law_no_binding);
                    else if (binding.kind == PatternSyntax::Kind::Binding)
                        entry.bindings.push_back(law_value_binding(local, binding.name, binding.name_span,
                                                                   substitute(payloads[i], types)));
                    else
                        bad_law_type(binding.span, "use a name or '_' to match a proof payload");
                }
            } else {
                bad_law_type(pattern.span, "proof match requires a bool, enum, or disjunction");
            }
            entry.proofs.push_back(law_proof(arm.body.front(), local, goal));
            proof.proofs.push_back(std::move(entry));
        }
        break;
    }
    case Kind::Calc:
        proof.kind = LawProofKind::Calc;
        law_binder_side(*syntax.expression, env, goal && goal->kind == LawTermKind::Equal ? &goal->type : nullptr);
        proof.terms.push_back(law_term(*syntax.expression, env, goal && goal->kind == LawTermKind::Equal ? &goal->type : nullptr));
        for (const auto& step : syntax.children) {
            law_binder_side(*step.expression, env, &proof.terms.back().type);
            auto next = law_term(*step.expression, env, &proof.terms.back().type);
            LawTerm equality{LawTermKind::Equal, next.type, step.span, no_symbol, no_symbol, 0,
                             {proof.terms.back(), next}};
            proof.proofs.push_back(branch(step.children.front(), env, &equality));
            proof.terms.push_back(std::move(next));
        }
        break;
    case Kind::LoopInduct: {
        if (!goal || goal->kind != LawTermKind::Equal || goal->terms.front().kind != LawTermKind::Call)
            bad_law_type(syntax.keyword, "loop_induct requires a function call on the left of an equality");
        proof.kind = LawProofKind::LoopInduct;
        const auto& call = goal->terms.front();
        proof.symbol = call.symbol;
        const auto name = symbol(call.symbol).name;
        if (syntax.loop_target && syntax.loop_target->text != name)
            bad_law_type(syntax.loop_target->span, "the induction goal calls '" + name + "'");
        if (call.receiver == no_symbol && symbol(call.symbol).owner != env.context.owner) {
            const auto target = member(env.context.owner, name, true);
            if (target != no_symbol && symbol(target).kind == SymbolKind::Function) proof.symbol = target;
        }
        auto local = env;
        local.context.scopes.emplace_back();
        // Keep explicit references to the executable locals. Linking remaps
        // these along with the function and every other proof reference.
        for (const auto& binding : syntax.bindings) {
            SymbolId state = no_symbol;
            for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                const auto& item = symbol(id);
                if (item.owner != proof.symbol || item.name != binding.text ||
                    (item.kind != SymbolKind::Local && item.kind != SymbolKind::Parameter)) continue;
                if (state != no_symbol) bad_law_type(binding.span, "ambiguous loop state '" + binding.text + "'");
                state = id;
            }
            if (state == no_symbol) bad_law_type(binding.span, "unknown loop state '" + binding.text + "'");
            const auto type = symbol(state).type;
            const auto index = law_value_binding(local, binding.text, binding.span, type);
            proof.terms.push_back({LawTermKind::Variable, type, binding.span, state, no_symbol, index});
        }
        const auto invariant = law_proposition(*syntax.proposition, local);
        proof.terms.push_back(invariant);
        proof.terms.push_back(law_term(*syntax.expression, local));
        proof.proofs.push_back(branch(syntax.children[0], local, &invariant));
        proof.index = local.next++;
        if (!local.evidence.emplace("invariant", std::pair{proof.index, invariant}).second)
            bad_law_type(syntax.keyword, "'invariant' already names a hypothesis");
        proof.proofs.push_back(branch(syntax.children[1], local, &invariant));
        proof.proofs.push_back(branch(syntax.children[2], local, goal));
        break;
    }
    case Kind::Last:
    case Kind::CalcStep:
        bad_law_type(syntax.span, "proof step must appear inside its enclosing block");
    }
    return proof;
}

const IrLawRecord& Lowering::resolve_law_statement(SymbolId id, const Span& use) {
    const auto existing = std::ranges::find_if(program_.laws, [&](const IrLawRecord& record) {
        return record.law_symbol == id && record.owner == symbol(id).owner;
    });
    if (existing != program_.laws.end()) return *existing;
    const auto source = law_declarations_.find(id);
    if (source == law_declarations_.end()) bad_law_type(use, "law has no typed statement");
    if (!resolving_law_statements_.insert(id).second)
        throw Diagnostic(use, "cyclic law statement reference to '" + qualified_law_name(program_, id) + "'")
            .with_code("E1414");
    const auto& syntax = *source->second->law;
    if (syntax.axiom) {
        const auto file = source_file(program_, id);
        if (file == no_symbol || symbol(file).library_path.empty())
            throw Diagnostic(*syntax.axiom, "'| axiom;' is reserved for trusted Std source").with_code("E1420");
        unsupported_law(*syntax.axiom, "trusted law axioms", 2);
    }
    if (syntax.todo)
        throw Diagnostic(*syntax.todo, "incomplete law proofs are deferred to a later phase").with_code("E1421");
    IrLawRecord record;
    record.law_symbol = id;
    record.owner = symbol(id).owner;
    record.status = syntax.proof ? LawStatus::Proven : LawStatus::Abstract;
    if (has_tag(symbol(id), TagId::Tested)) {
        if (syntax.proof) bad_law_type(syntax.proof->span, "a .Tested law cannot carry a proof");
        record.status = LawStatus::Tested;
    }
    law_environments_[id] = std::make_shared<LawEnvironment>(law_statement(record, *source->second));
    resolving_law_statements_.erase(id);
    program_.laws.push_back(std::move(record));
    return program_.laws.back();
}

void Lowering::lower_laws(std::size_t proof_fuel, SymbolId first_symbol) {
    if (law_declarations_.empty() && law_fulfillments_.empty() && !has_law_contracts(program_)) return;
    lower_law_tags(program_, first_symbol);
    // Static initialization can append resolved symbols directly to the IR.
    entries_.resize(program_.symbols.size());
    const auto first = program_.laws.size();
    for (const auto& [id, declaration] : law_declarations_)
        (void)resolve_law_statement(id, declaration->span);

    for (std::size_t i = first; i < program_.laws.size(); ++i) {
        auto& law = program_.laws[i];
        const auto& syntax = *law_declarations_.at(law.law_symbol)->law;
        if (syntax.invariant) {
            if (syntax.proof && syntax.proof->kind != ProofSyntax::Kind::Decide &&
                syntax.proof->kind != ProofSyntax::Kind::Reflexivity)
                bad_law_type(syntax.proof->span, "use 'decide' to check every invariant obligation");
            law.status = LawStatus::Proven;
            law.certificate = LawProof{LawProofKind::Decide, syntax.proof ? syntax.proof->span : *syntax.invariant};
        } else if (syntax.proof) {
            auto& env = *law_environments_.at(law.law_symbol);
            auto proof = law_proof(*syntax.proof, env, law_goal(law));
            if (env.measure) {
                env.measure->proofs.push_back(std::move(proof));
                law.certificate = std::move(env.measure);
            } else {
                law.certificate = std::move(proof);
            }
        }
    }

    for (const auto& [owner, declaration] : law_fulfillments_) {
        const auto& syntax = *declaration->law;
        const auto& target = syntax.target;
        const auto base = symbol(owner).base;
        if (base == no_symbol)
            bad_law_type(syntax.keyword, "'proof let' requires an inherited module law");
        auto base_name = std::string{};
        for (std::size_t i = 0; i + 1 < target.size(); ++i) {
            if (i) base_name += ".";
            base_name += target[i].text;
        }
        auto selected = base;
        auto id = no_symbol;
        // A generated obligation has a dotted name (combine.Commutative).
        // It belongs to the module, just like an explicit abstract law.
        if (target.size() == 2) {
            const auto name = base_name + "." + target.back().text;
            for (auto parent = base; parent != no_symbol && id == no_symbol; parent = symbol(parent).base) {
                for (const auto& record : program_.laws) {
                    const auto& item = symbol(record.law_symbol);
                    if (item.owner == parent && item.exported && item.name == name) {
                        id = record.law_symbol;
                        break;
                    }
                }
            }
        }
        if (id == no_symbol && !base_name.empty()) {
            selected = qualified(base_name, target.front().span, context(owner));
            if (symbol(selected).kind == SymbolKind::Import) selected = symbol(selected).type.symbol;
        }
        bool ancestor = false;
        for (auto parent = base; parent != no_symbol; parent = symbol(parent).base)
            ancestor |= parent == selected;
        if (!ancestor)
            bad_law_type(target.front().span, "proof target must belong to an ancestor module");
        if (id == no_symbol) id = member(selected, target.back().text, true);
        if (id == no_symbol || symbol(id).kind != SymbolKind::Law)
            bad_law_type(target.back().span, "unknown inherited law '" + target.back().text + "'");
        if (std::ranges::any_of(program_.laws, [&](const IrLawRecord& law) {
                return law.law_symbol == id && law.owner == owner;
            }))
            bad_law_type(target.back().span, "duplicate fulfillment of law '" + target.back().text + "'");
        program_.name_uses.emplace_back(target.back().span, id);
        const auto inherited = std::ranges::find_if(program_.laws, [&](const IrLawRecord& candidate) {
            return candidate.law_symbol == id && candidate.owner == symbol(id).owner;
        });
        IrLawRecord record = *inherited;
        if (record.status == LawStatus::Tested)
            bad_law_type(syntax.keyword, "a .Tested law cannot be certified by 'proof let'");
        record.owner = owner;
        record.footprint.clear();
        record.status = LawStatus::Proven;
        auto statement = *inherited;
        specialize_law_term(statement.statement, owner, owner);
        for (auto& abbreviation : statement.abbreviations)
            specialize_law_term(abbreviation.value, owner, owner);
        auto env = inherited_law_environment(statement, owner);
        record.certificate = law_proof(*syntax.proof, env, law_goal(statement));
        program_.laws.push_back(std::move(record));
    }

    LawCheckSites sites;
    for (SymbolId id = 0; id < entries_.size(); ++id) {
        const auto* declaration = entries_[id].declaration;
        if (!declaration) continue;
        if (declaration->base) sites.bases.emplace(id, declaration->base->span);
        if (declaration->override_member || declaration->kind == DeclKind::Law)
            sites.declarations.emplace(id, name_span(id));
    }
    check_program_laws(program_, proof_fuel, LawCheckOrigin::Source, sites);
}
