// Module parameters have nominal bounds. A provider is an argument in
// angle brackets, never an unconstrained value type.
SymbolId Lowering::named_module(const TypeSyntax& syntax, const Context& context) {
    if (!syntax.arguments.empty() || !syntax.suffixes.empty() || syntax.reference ||
        syntax.name.empty() || syntax.name.front() == '[' || syntax.name == "class" || primitive(syntax.name))
        return no_symbol;
    const auto first = find(components(syntax.name).front(), context, syntax.span);
    if (first == no_symbol) return no_symbol;
    if (module_parameter(program_, first) && syntax.name == symbol(first).name) return first;
    auto id = qualified(syntax.name, syntax.span, context, true);
    if (symbol(id).kind == SymbolKind::Import) id = symbol(id).type.symbol;
    return symbol(id).kind == SymbolKind::Module ? id : no_symbol;
}

void Lowering::require_provider(SymbolId id, const Span& span) {
    if (module_parameter(program_, id)) return;
    if (id == no_symbol || symbol(id).kind != SymbolKind::Module)
        throw Diagnostic(span, "a module argument must name a module").with_code("E0418");
    if (!symbol(id).generics.empty())
        throw Diagnostic(span, "a parameterized module requires module arguments").with_code("E0417");
    // A call may precede the provider's declaration. Its associated
    // aliases must already be resolved when the call is typed.
    for (auto base = symbol(id).base; base != no_symbol; base = symbol(base).base) {
        const auto members = entries_[base].names;
        for (const auto& [name, item] : members) {
            if (!has_attribute(symbol(item), AttributeId::ModuleRequirement)) continue;
            resolve(item);
            if (symbol(item).kind != SymbolKind::Alias) continue;
            const auto actual = member(id, name, true);
            if (actual != no_symbol && entries_[actual].resolution == Resolution::Pending) resolve(actual);
        }
    }
    if (!complete_module(id))
        throw Diagnostic(span, "incomplete module '" + symbol(id).name + "' cannot be used as a provider")
            .with_code("E0434");
}

void Lowering::check_module_parameters(SymbolId id, const Declaration& decl) {
    if (decl.generics.empty()) return;
    for (const auto param : symbol(id).generics)
        if (!module_parameter(program_, param))
            throw Diagnostic(symbol(param).span, "a module parameter needs one module bound").with_code("E0421")
                .help("write 'module<R: Rulebook>'");
    if (!decl.startup_blocks.empty())
        throw Diagnostic(decl.startup_blocks.front().span, "a parameterized module cannot have a startup block")
            .with_code("E0218");
    for (const auto& child : decl.members) {
        if (child.kind != DeclKind::Binding || child.import_form != Declaration::ImportForm::None) continue;
        if (!child.constant)
            throw Diagnostic(child.span, "a parameterized module cannot have mutable state").with_code("E0404");
    }
}

// The rest of the rule for a parameterized module's bindings needs their
// lowered initializers and the purity of what they call
// (parameterized_module_state in module_contract.hpp).
void Lowering::check_parameterized_modules() const {
    std::vector<SymbolId> modules;
    for (SymbolId id = 0; id < entries_.size(); ++id)
        if (entries_[id].declaration && symbol(id).kind == SymbolKind::Module && !symbol(id).generics.empty() &&
            std::ranges::any_of(program_.bodies, [&](const IrBody& body) { return body.owner == id; }))
            modules.push_back(id);
    if (modules.empty()) return;
    const PurityAnalysis purity(program_);
    for (const auto id : modules)
        if (auto issue = parameterized_module_state(program_, purity, id))
            throw Diagnostic(issue->span, "a parameterized module cannot hold state or startup work: " + issue->reason)
                .with_code("E0404").label(name_span(id), "'" + symbol(id).name + "' is parameterized here")
                .help("compute the value in a function, or bind a 'comptime' value or a pure constant of an "
                      "immutable type");
}

// Projecting through a handle is generative: the binding, not the value of
// the handle, fixes the family, even if another binding holds that value.
std::optional<IrType> Lowering::associated_projection(const TypeSyntax& syntax, const Context& context) {
    const auto dot = syntax.name.find('.');
    if (dot == std::string::npos) return std::nullopt;
    const auto binding = find(syntax.name.substr(0, dot), context, syntax.span);
    if (binding == no_symbol) return std::nullopt;
    const auto parameter = module_parameter(program_, binding);
    if (!parameter && symbol(binding).type.kind != TypeKind::ModuleHandle) return std::nullopt;
    const auto owner = parameter ? symbol(binding).bound->symbol : symbol(binding).type.symbol;
    const auto alias = member(owner, syntax.name.substr(dot + 1), true);
    if (alias != no_symbol) resolve(alias);
    if (alias == no_symbol || symbol(alias).kind != SymbolKind::Alias || !syntax.arguments.empty())
        throw Diagnostic(syntax.span, "'" + syntax.name + "' is not an associated type").with_code("E0421");
    if (!module_alias(program_, symbol(alias).type)) return alias_type(alias);
    if (!parameter) require_family_binding(binding, syntax.span);
    return project_family(program_, binding, symbol(alias).type);
}

void Lowering::require_family_binding(SymbolId id, const Span& span) const {
    if (captured_handles_.contains(id)) id = captured_handles_.at(id);
    if (id == no_symbol || symbol(id).kind != SymbolKind::Local || !symbol(id).constant)
        throw Diagnostic(span, "an associated type needs a 'const' or 'last' binding of the module handle")
            .with_code("E0421").help("bind the handle first, as in 'last rules = selected;'");
}

IrType Lowering::substitute(IrType type, const Substitution& replacements) const {
    if (type.kind == TypeKind::TypeParameter) {
        if (auto it = replacements.find(type.symbol); it != replacements.end()) {
            if (!family_projection(program_, type)) return it->second;
            const auto provider = it->second.symbol;
            if (module_parameter(program_, provider))
                return project_family(program_, provider, type.arguments.front());
            if (it->second.kind == TypeKind::Module) {
                const auto alias = member(provider, type.arguments.front().name, true);
                if (alias != no_symbol && symbol(alias).kind == SymbolKind::Alias) return alias_type(alias);
            }
        }
    }
    for (auto& arg : type.arguments) arg = substitute(std::move(arg), replacements);
    return type;
}

Substitution Lowering::module_arguments(const IrType& receiver, SymbolId owner, SymbolId binding) const {
    Substitution result;
    if (captured_handles_.contains(binding)) binding = captured_handles_.at(binding);
    const bool parameter = receiver.kind == TypeKind::TypeParameter && module_parameter(program_, receiver.symbol);
    const auto module = parameter ? symbol(receiver.symbol).bound->symbol : receiver.symbol;
    if (owner == no_symbol || owner == module) {
        const auto& parameters = symbol(module).generics;
        for (std::size_t i = 0; i < std::min(parameters.size(), receiver.arguments.size()); ++i)
            result.emplace(parameters[i], receiver.arguments[i]);
    }
    if (receiver.kind == TypeKind::Module && module == owner) return result;
    for (auto base = module; base != no_symbol; base = symbol(base).base) {
        for (const auto& [name, alias] : entries_[base].names) {
            if (symbol(alias).kind != SymbolKind::Alias || !module_alias(program_, symbol(alias).type) ||
                symbol(alias).type.symbol != alias) continue;
            const auto selected = member(module, name, true);
            if (selected == no_symbol || symbol(selected).kind != SymbolKind::Alias) continue;
            if (selected != alias) {
                result.emplace(alias, alias_type(selected));
            } else if (parameter || (receiver.kind == TypeKind::ModuleHandle && binding != no_symbol)) {
                result.emplace(alias, project_family(program_, parameter ? receiver.symbol : binding, symbol(alias).type));
            }
        }
    }
    return result;
}

void Lowering::check_family_access(SymbolId target, const IrNode& receiver, const Span& span) const {
    if (receiver.type.kind != TypeKind::ModuleHandle) return;
    const auto dependent = [&](const auto& self, const IrType& type) -> bool {
        if (module_alias(program_, type)) return true;
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return self(self, part); });
    };
    if (dependent(dependent, symbol(target).type) ||
        std::ranges::any_of(symbol(target).parameters, [&](SymbolId param) {
            return dependent(dependent, symbol(param).type);
        })) require_family_binding(receiver.symbol, span);
}

// A closure may capture a member of a handle family as long as the
// closure stays in the region that fixed the family. Give the environment
// one hidden module argument per such binding. At the construction site
// the argument is the binding; each provider arm replaces it with the
// concrete module, so ordinary generic specialization gives captured fields
// the right representation, even for providers of different widths.
void Lowering::closure_families(IrNode& closure, const ClosureEnvironment& environment) {
    if (environment.inputs.empty()) return;
    const auto layout = environment.layout;
    std::set<SymbolId> bindings;
    const auto collect = [&](const auto& self, const IrType& type) -> void {
        if (family_projection(program_, type) && symbol(type.symbol).type.kind == TypeKind::ModuleHandle)
            bindings.insert(type.symbol);
        for (const auto& part : type.arguments) self(self, part);
    };
    for (const auto& operand : closure.operands) collect(collect, operand.type);
    collect(collect, closure.type);
    // The closure might capture only the handle and obtain the associated
    // value inside its body.
    if (std::ranges::any_of(closure.operands, [](const IrNode& n) { return n.type.kind == TypeKind::ModuleHandle; })) {
        const auto scan = [&](const auto& self, const std::vector<IrNode>& region) -> void {
            for (const auto& n : region) {
                collect(collect, n.type);
                for (const auto* child : {&n.operands, &n.body, &n.alternative}) self(self, *child);
            }
        };
        for (const auto& body : program_.bodies)
            if (symbol(body.owner).owner == layout) scan(scan, body.instructions);
    }
    if (bindings.empty()) return;
    std::map<SymbolId, SymbolId> parameters;
    for (const auto binding : bindings) {
        if (symbol(binding).owner == own_member(layout, "$invoke")) continue;
        const auto generic = add(SymbolKind::TypeParameter, symbol(binding).name, closure.span, layout);
        symbol(generic).type = {TypeKind::TypeParameter, symbol(binding).name, generic, {}};
        symbol(generic).bound = symbol(symbol(binding).type.symbol).type;
        symbol(layout).generics.push_back(generic);
        symbol(layout).type.arguments.push_back(symbol(generic).type);
        closure.type_arguments.push_back({TypeKind::TypeParameter, symbol(binding).name, binding, {}});
        parameters.emplace(binding, generic);
        if (std::ranges::any_of(closure.operands, [&](const IrNode& operand) {
                return handle_family(program_, operand.type);
            }) || handle_family(program_, closure.type)) family_closure_bindings_.insert(binding);
    }
    if (parameters.empty()) return;
    const auto replace = [&](const auto& self, IrType& type) -> void {
        if (type.kind == TypeKind::Object && type.symbol == layout) {
            type = symbol(layout).type;
            return;
        }
        if (type.kind == TypeKind::TypeParameter && parameters.contains(type.symbol))
            type.symbol = parameters.at(type.symbol);
        for (auto& part : type.arguments) self(self, part);
    };
    for (auto& item : program_.symbols)
        if (item.owner == layout || (item.owner != no_symbol && symbol(item.owner).owner == layout))
            replace(replace, item.type);
    const auto rewrite = [&](const auto& self, std::vector<IrNode>& region) -> void {
        for (auto& n : region) {
            if ((n.op == IrOp::VirtualCall || n.op == IrOp::Load) && !n.operands.empty()) {
                auto& receiver = n.operands.front();
                if (receiver.op == IrOp::Field && captured_handles_.contains(receiver.symbol)) {
                    const auto binding = captured_handles_.at(receiver.symbol);
                    if (parameters.contains(binding)) {
                        const auto generic = parameters.at(binding);
                        receiver = node(IrOp::Reference, receiver.span, symbol(generic).type);
                        receiver.symbol = generic;
                    }
                }
            }
            replace(replace, n.type);
            for (auto& type : n.type_arguments) replace(replace, type);
            for (auto* child : {&n.operands, &n.body, &n.alternative}) self(self, *child);
        }
    };
    for (auto& body : program_.bodies)
        if (symbol(body.owner).owner == layout) rewrite(rewrite, body.instructions);
}

void Lowering::check_family_closures() const {
    if (family_closure_bindings_.empty()) return;
    const PurityAnalysis purity(program_);
    const auto inspect = [&](const auto& self, const std::vector<IrNode>& region) -> void {
        for (std::size_t i = 0; i < region.size(); ++i) {
            const auto& n = region[i];
            if (n.op == IrOp::Initialize && family_closure_bindings_.contains(n.symbol)) {
                EscapePolicy policy;
                policy.family_binding = n.symbol;
                EscapeWalker walker(program_, purity, [&](Escape, const Span& at, const std::string&) {
                    throw Diagnostic(at, "a closure capturing a value of '" + symbol(n.symbol).name +
                                         "' cannot leave the module handle's scope").with_code("E0605")
                        .label(n.span, "this binding fixes the family");
                }, policy);
                walker.walk(region, i + 1, {});
            }
            for (const auto* child : {&n.operands, &n.body, &n.alternative}) self(self, *child);
        }
    };
    for (const auto& body : program_.bodies) inspect(inspect, body.instructions);
}
