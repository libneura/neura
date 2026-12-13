    // A .nir input enters specialization without resolving its declarations
    // again. Verify the same nominal links that lowering follows, before
    // walking any untrusted chain of owners or module bases.
    bool acyclic_links() {
        for (auto link : {&IrSymbol::owner, &IrSymbol::base, &IrSymbol::overrides}) {
            std::vector<unsigned char> state(program_.symbols.size());
            for (SymbolId id = 0; id < state.size(); ++id) {
                auto scope = id;
                while (valid(scope) && state[scope] == 0) {
                    state[scope] = 1;
                    scope = symbol(scope).*link;
                }
                if (valid(scope) && state[scope] == 1) {
                    const auto* reason = link == &IrSymbol::owner ? "cyclic declaration ownership"
                                       : link == &IrSymbol::base ? "cyclic inheritance" : "cyclic override chain";
                    report(symbol(scope).span, reason);
                    return false;
                }
                for (scope = id; valid(scope) && state[scope] == 1; scope = symbol(scope).*link) state[scope] = 2;
            }
        }
        return true;
    }

    std::set<SymbolId> incomplete_modules_;

    bool module_scope(SymbolId id) const {
        return valid(id) && symbol(id).kind == SymbolKind::Module && !is_static_scope(symbol(id));
    }

    void check_projection(const IrType& type, const Span& span, bool source_type, bool closure_argument) {
        if (!valid(type.symbol)) {
            report(span, "a type parameter must name its declaration");
            return;
        }
        const auto& target = symbol(type.symbol);
        if (target.kind == SymbolKind::Alias) {
            if ((!has_attribute(target, AttributeId::ModuleRequirement) &&
                 !(source_type && has_tag(target, TagId::Opaque))) ||
                type.name != target.name || !type.arguments.empty())
                report(span, "an associated type must name its declaring alias");
            return;
        }
        const auto local = target.kind == SymbolKind::Local && target.constant &&
                           target.type.kind == TypeKind::ModuleHandle;
        if (type.arguments.empty()) {
            if (target.kind != SymbolKind::TypeParameter && !(closure_argument && local && visible(type.symbol)))
                report(span, "a type parameter must name its declaration");
            return;
        }
        const auto base = local ? target.type.symbol : module_parameter(program_, type.symbol) ?
                                                      target.bound->symbol : no_symbol;
        if (!family_projection(program_, type) || !module_scope(base)) {
            report(span, "an associated type requires a module parameter or immutable handle");
            return;
        }
        const auto& alias = type.arguments.front();
        if (!has_attribute(symbol(alias.symbol), AttributeId::ModuleRequirement) ||
            !module_derives(program_, base, symbol(alias.symbol).owner) ||
            provider_alias(program_, base, alias) != alias.symbol ||
            type != project_family(program_, type.symbol, alias))
            report(span, "an associated type must belong to the binding's module contract");
    }

    bool required_member(SymbolId id) const {
        const auto& item = symbol(id);
        if (item.kind != SymbolKind::Function) return has_attribute(item, AttributeId::ModuleRequirement);
        if (item.has_body || item.external || item.host_binding || has_attribute(item, AttributeId::KernelBinding))
            return false;
        if (module_intrinsic(program_, id, "inject") || module_intrinsic(program_, id, "contract_profiles"))
            return false;
        // Private scheduler bindings and the reflection intrinsics are
        // implemented by the compiler. Their library identity is checked
        // separately when the artifact is linked.
        const auto file = source_file(program_, id);
        if (valid(file) && !symbol(file).library_path.empty() &&
            (!item.exported || symbol(file).library_path == "std/reflect/internal/intrinsics.nra")) return false;
        return true;
    }

    // PublicType preserves nominal opaque identities across files. Verify
    // against the already-erased declaration, never by recursively expanding
    // its aliases. An artifact must not introduce a cycle when lowering
    // restores those names on import.
    void check_public_types() {
        std::map<SymbolId, std::vector<SymbolId>> aliases;
        std::map<SymbolId, std::size_t> depends;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            const auto* source = find_attribute(item, AttributeId::PublicType);
            const auto* payload = find_attribute(item, AttributeId::PublicPayload);
            if (!source && !payload) continue;
            const auto matches = [&](const auto& self, const IrType& view, const IrType& actual) -> bool {
                if (module_alias(program_, view) && has_tag(symbol(view.symbol), TagId::Opaque)) {
                    if (item.kind == SymbolKind::Alias) {
                        aliases[view.symbol].push_back(id);
                        ++depends[id];
                        depends.try_emplace(view.symbol, 0);
                    }
                    return actual == symbol(view.symbol).type;
                }
                if (view.kind != actual.kind || view.symbol != actual.symbol || view.name != actual.name ||
                    view.arguments.size() != actual.arguments.size()) return false;
                for (std::size_t i = 0; i < view.arguments.size(); ++i)
                    if (!self(self, view.arguments[i], actual.arguments[i])) return false;
                return true;
            };
            if (source && (source->value.type == item.type || !matches(matches, source->value.type, item.type)))
                report(item.span, "the public type of " + name(id) + " disagrees with its representation");
            if (payload) {
                bool changed = false;
                const auto corresponding = [&](const IrAttributeValue& part, const IrType& type) {
                    changed |= part.type != type;
                    return matches(matches, part.type, type);
                };
                if (!std::ranges::equal(payload->value.items, item.payload_types, corresponding) || !changed)
                    report(item.span, "the public payload of " + name(id) + " disagrees with its representation");
            }
        }
        std::vector<SymbolId> ready;
        for (const auto& [id, degree] : depends) if (!degree) ready.push_back(id);
        while (!ready.empty()) {
            const auto id = ready.back();
            ready.pop_back();
            for (const auto dependent : aliases[id]) if (!--depends.at(dependent)) ready.push_back(dependent);
            depends.erase(id);
        }
        if (!depends.empty()) report(symbol(depends.begin()->first).span, "cyclic opaque type aliases");
    }

    void check_module_override(SymbolId implementation, SymbolId inherited) {
        const auto& item = symbol(implementation);
        const auto& base = symbol(inherited);
        const bool required = required_member(inherited);
        const auto public_type = [&](SymbolId member) {
            const auto* source = find_attribute(symbol(member), AttributeId::PublicType);
            return source ? source->value.type : symbol(member).type;
        };
        const auto project = [&](const auto& self, IrType& type) -> void {
            if (module_alias(program_, type) && has_attribute(symbol(type.symbol), AttributeId::ModuleRequirement)) {
                const auto alias = provider_alias(program_, item.owner, type);
                if (alias != no_symbol)
                    type = has_tag(symbol(alias), TagId::Opaque)
                        ? IrType{TypeKind::TypeParameter, symbol(alias).name, alias, {}} : public_type(alias);
                return;
            }
            for (auto& arg : type.arguments) self(self, arg);
        };
        const auto matches = [&](SymbolId a, SymbolId b) {
            auto expected = public_type(b);
            project(project, expected);
            return public_type(a) == expected;
        };
        // A concrete provider must end each projection in a representation.
        // In particular, a forged provider binding R.Item back to R.Item
        // would otherwise recurse during substitution in specialization.
        if (base.kind == SymbolKind::Alias && symbol(item.owner).generics.empty() &&
            dependent_declaration(program_, item.type))
            report(item.span, "a supplied associated type must have a concrete representation");
        if (item.overrides != inherited || !item.exported || item.kind != base.kind ||
            (required && required_member(implementation)) || (!required && base.constant) ||
            (required && base.kind != SymbolKind::Function && !item.constant) ||
            (has_tag(base, TagId::Pure) && !has_tag(item, TagId::Pure)) ||
            (required && fulfilment_tag_mismatch(base, item)) ||
            comptime_member(item) != comptime_member(base) ||
            (base.kind != SymbolKind::Alias && !matches(implementation, inherited)) ||
            !std::ranges::equal(item.parameters, base.parameters, matches))
            report(item.span, "module member " + name(implementation) + " does not match " + name(inherited));
    }

    // A .nir file must keep the rule that lowering enforces on source: no
    // state and no startup work in a parameterized module. The purity it
    // needs reads bodies, so it runs once they are verified.
    void check_parameterized_state() {
        std::vector<SymbolId> parameterized;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (module_scope(id) && !symbol(id).generics.empty() &&
                std::ranges::any_of(program_.bodies, [&](const IrBody& body) { return body.owner == id; }))
                parameterized.push_back(id);
        if (parameterized.empty()) return;
        const PurityAnalysis purity(program_);
        for (const auto id : parameterized)
            if (auto issue = parameterized_module_state(program_, purity, id))
                report(issue->span, "parameterized module " + name(id) + " holds state or startup work: " +
                                    issue->reason);
    }

    void check_modules() {
        check_public_types();
        std::map<SymbolId, std::map<std::string, SymbolId>> members;
        std::vector<SymbolId> modules;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (module_scope(id)) {
                modules.push_back(id);
                if (item.type.kind != TypeKind::Module || item.type.symbol != id ||
                    (item.constant && has_tag(item, TagId::Sealed)))
                    report(item.span, "invalid module declaration " + name(id));
                if (valid(item.base)) {
                    const auto& base = symbol(item.base);
                    if (!module_scope(item.base) || base.constant || !base.generics.empty())
                        report(item.span, "a module must extend an open module");
                    if (has_tag(base, TagId::Sealed)) {
                        auto outer = item.owner;
                        while (valid(outer) && outer != base.owner) outer = symbol(outer).owner;
                        if (!valid(outer)) report(item.span, "a sealed module is extended outside its declaring scope");
                    }
                }
                for (std::size_t i = 0; i < item.generics.size(); ++i) {
                    const auto parameter = item.generics[i];
                    if (i >= item.type.arguments.size() || !module_parameter(program_, parameter) ||
                        symbol(parameter).owner != id ||
                        item.type.arguments[i] != symbol(parameter).type)
                        report(item.span, "a module must declare its own module parameters");
                }
            }
            if (item.bound && item.bound->kind == TypeKind::Module &&
                (!module_parameter(program_, id) || !module_scope(item.bound->symbol) ||
                 !item.bound->arguments.empty() || !item.additional_bounds.empty() ||
                 item.type != IrType{TypeKind::TypeParameter, item.name, id, {}}))
                report(item.span, "a module parameter needs one module bound");
            if (has_tag(item, TagId::Opaque) && (item.kind != SymbolKind::Alias || !item.constant ||
                !module_scope(item.owner) || has_attribute(item, AttributeId::ModuleRequirement)))
                report(item.span, "an opaque alias must bind a constant module type");
            if (const auto* requirement = find_attribute(item, AttributeId::ModuleRequirement)) {
                if (!requirement->value.integer || !module_scope(item.owner) || symbol(item.owner).constant ||
                    !item.constant || (item.kind == SymbolKind::Alias &&
                        item.type != IrType{TypeKind::TypeParameter, item.name, id, {}}))
                    report(item.span, "invalid module requirement " + name(id));
            }
            if (const auto* comptime = find_attribute(item, AttributeId::Comptime)) {
                if (!comptime->value.integer || !module_scope(item.owner) || !item.constant ||
                    !has_attribute(item, AttributeId::ModuleRequirement))
                    report(item.span, "module.comptime must mark a module requirement");
            }
            const auto* digest = find_attribute(item, AttributeId::ContractDigest);
            if (has_tag(item, TagId::Injectable) || digest) {
                if (!module_scope(id) || item.constant || !item.generics.empty() ||
                    !has_tag(item, TagId::Injectable) || !digest || digest->value.text.size() != 64 ||
                    digest->value.text.find_first_not_of("0123456789abcdef") != std::string::npos)
                    report(item.span, "invalid injectable module contract digest");
            }
            if (!module_scope(item.owner)) continue;
            if (item.kind == SymbolKind::Global && !item.constant && !symbol(item.owner).generics.empty())
                report(item.span, "a parameterized module cannot have mutable state");
            if ((item.kind == SymbolKind::Global || item.kind == SymbolKind::Alias ||
                 item.kind == SymbolKind::Function) && item.overload_group == no_symbol)
                members[item.owner].emplace(item.name, id);
        }
        for (const auto id : modules) {
            std::map<std::string, SymbolId> selected;
            for (auto scope = id; valid(scope); scope = symbol(scope).base) {
                for (const auto& [key, member] : members[scope]) {
                    if (!symbol(member).exported && scope != id) {
                        if (required_member(member)) incomplete_modules_.insert(id);
                        continue;
                    }
                    auto [found, first] = selected.emplace(key, member);
                    if (!first && symbol(found->second).owner == id) {
                        check_module_override(found->second, member);
                        found->second = member;
                    }
                    if (first && required_member(member)) incomplete_modules_.insert(id);
                }
            }
            if (symbol(id).constant && incomplete_modules_.contains(id))
                report(symbol(id).span, "closed module " + name(id) + " has unfulfilled requirements");
        }
    }
