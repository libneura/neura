// Included in LawCheckSession::Checker::Run. A checked declaration keeps its
// type parameters opaque. Only the statement of an application and the
// instructions of a pure function use a substitution, never the certificate.
struct TypeInstance {
    SymbolId owner;
    std::vector<IrType> arguments;
};
std::vector<TypeInstance> type_instances{{no_symbol, {}}};
std::map<std::string, std::size_t> instance_ids;
std::set<SymbolId> law_parameters;

IrType substituted(const IrType& type, std::size_t instance) const {
    if (!instance) return type;
    const auto& view = type_instances[instance];
    return substitute_type(type, session.program.symbols[view.owner].generics, view.arguments);
}

IrType law_type(const IrType& type, const Scope& scope) const {
    return provider_type(session.program, substituted(type, scope.instance), scope.module);
}

bool law_parameter(const IrType& type, const Span& at) const {
    return type.kind == TypeKind::TypeParameter && law_parameters.contains(type.symbol) &&
           session.symbol(type.symbol, at).type == type;
}

void check_law_parameters(const IrSymbol& law, LawStatus status) {
    if (law.generics.empty()) return;
    if (status == LawStatus::Tested) ill_typed(law.span, "a .Tested law needs concrete argument types");
    std::set<std::string_view> names;
    for (const auto id : law.generics) {
        const auto& parameter = session.symbol(id, law.span);
        if (parameter.kind != SymbolKind::TypeParameter || parameter.owner != frame.law ||
            parameter.type != IrType{TypeKind::TypeParameter, parameter.name, id, {}} ||
            parameter.name.empty() || !names.insert(parameter.name).second)
            ill_typed(law.span, "invalid or repeated law type parameter");
        law_parameters.insert(id);
    }
    for (const auto id : law.generics) {
        const auto& parameter = session.symbol(id, law.span);
        const auto check_bound = [&](const IrType& bound) {
            const auto& nominal = session.symbol(bound.symbol, parameter.span);
            if (bound.kind != TypeKind::Object || !class_or_interface(nominal.kind) ||
                nominal.generics.size() != bound.arguments.size() || nominal.type.name != bound.name)
                ill_typed(parameter.span, "a law type parameter requires a class or interface bound");
            const auto check_variables = [&](const auto& self, const IrType& part) -> void {
                if (part.kind == TypeKind::TypeParameter && !law_parameter(part, parameter.span) &&
                    !module_alias(session.program, part))
                    ill_typed(parameter.span, "unbound type variable in a law type parameter bound");
                for (const auto& argument : part.arguments) self(self, argument);
            };
            check_variables(check_variables, bound);
        };
        if (parameter.bound) check_bound(*parameter.bound);
        for (const auto& bound : parameter.additional_bounds) check_bound(bound);
    }
}

void check_type_bounds(SymbolId id, const std::vector<IrType>& arguments, const Span& at) {
    const auto& declaration = session.symbol(id, at);
    const auto& parameters = declaration.generics;
    if (arguments.size() != parameters.size())
        ill_typed(at, "wrong number of type arguments to '" + declaration.name + "'");
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        const auto& parameter = session.symbol(parameters[i], at);
        if (parameter.kind != SymbolKind::TypeParameter || parameter.owner != id)
            ill_typed(at, "invalid generic parameter of '" + declaration.name + "'");
        const auto check = [&](const IrType& declared) {
            const auto bound = substitute_type(declared, parameters, arguments);
            if (bound.kind != TypeKind::Object ||
                (!satisfies_bound(session.program, arguments[i], bound) &&
                 !primitive_conforms(session.program, arguments[i], bound)))
                ill_typed(at, "type argument " + show_type(arguments[i]) + " does not satisfy the bound " +
                              show_type(bound) + " of '" + parameter.name + "'");
        };
        if (parameter.bound) check(*parameter.bound);
        for (const auto& bound : parameter.additional_bounds) check(bound);
    }
}

// A type argument list participates in normal form identity, termination
// checking and validation. The same function can occur at several types in
// one proof. A type application in a .nir file is checked here from scratch.
std::size_t type_instance(SymbolId id, std::vector<IrType> arguments, const Span& at) {
    for (const auto& argument : arguments) require_type(argument, at);
    check_type_bounds(id, arguments, at);
    if (arguments.empty()) return 0;
    std::string key = std::to_string(id) + ":";
    for (const auto& argument : arguments) type_key(key, argument);
    const auto [found, fresh] = instance_ids.try_emplace(std::move(key), type_instances.size());
    if (fresh) type_instances.push_back({id, std::move(arguments)});
    return found->second;
}

std::size_t application_instance(SymbolId id, const std::vector<LawTerm>& terms, const Scope& scope, const Span& at) {
    std::vector<IrType> arguments;
    for (const auto& term : terms) {
        if (term.kind != Term::TypeArgument) break;
        shape(term, 0);
        if (term.symbol != no_symbol || term.receiver != no_symbol || term.index || !term.text.empty())
            ill_typed(term.span, "malformed type argument in law");
        arguments.push_back(law_type(term.type, scope));
    }
    return type_instance(id, std::move(arguments), at);
}
