// Module members keep their declaration identity, even when the provider
// supplies their type or value. A function body uses its selected receiver.
bool Lowering::module_requirement(SymbolId id) const {
    const auto& item = symbol(id);
    if (item.kind != SymbolKind::Function) return has_attribute(item, AttributeId::ModuleRequirement);
    if (item.has_body || item.external || item.host_binding || has_attribute(item, AttributeId::KernelBinding))
        return false;
    if (module_intrinsic(program_, id, "inject") || module_intrinsic(program_, id, "contract_profiles"))
        return false;
    // prepare_reflection consumes these compiler intrinsics before specialization.
    if (symbol(item.owner).name == "Intrinsics") {
        const auto file = source_file(program_, id);
        if (file != no_symbol && symbol(file).library_path == "std/reflect/internal/intrinsics.nra") return false;
    }
    const auto* decl = entries_[id].declaration;
    return !decl || (!decl->host_binding && !decl->kernel_binding && !decl->scheduler_binding);
}

std::vector<SymbolId> Lowering::missing_members(SymbolId module) const {
    std::vector<SymbolId> missing;
    for (auto scope = module; scope != no_symbol; scope = symbol(scope).base) {
        for (const auto& [name, id] : entries_[scope].names) {
            if (!module_requirement(id)) continue;
            if (scope == module || !symbol(id).exported || member(module, name, true) == id)
                missing.push_back(id);
        }
    }
    std::ranges::sort(missing);
    return missing;
}

bool Lowering::complete_module(SymbolId module) {
    if (entries_[module].resolution == Resolution::Pending) resolve(module);
    return missing_members(module).empty();
}

void Lowering::check_module_contract(SymbolId module) {
    const auto& item = symbol(module);
    const auto& decl = *entries_[module].declaration;
    if (has_tag(item, TagId::Injectable)) {
        const auto id = tag_text(item, TagId::Injectable, "id").value_or("");
        if (item.constant || !item.generics.empty())
            throw Diagnostic(*tag_span(item, TagId::Injectable), ".Injectable requires an open, non-generic module")
                .with_code("E0901");
        if (id.empty() || id.find_first_of("\n\r\t") != std::string::npos)
            throw Diagnostic(*tag_span(item, TagId::Injectable), "expected a nonempty module contract id")
                .with_code("E0905");
    }
    for (auto base = item.base; base != no_symbol; base = symbol(base).base) {
        if (has_tag(symbol(base), TagId::Injectable)) {
            module_capabilities(program_, module, base);
            break;
        }
    }
    if (!item.constant) return;
    auto missing = missing_members(module);
    if (missing.empty()) return;
    // A proof may be inferred only after the operations it invokes have
    // implementations. List pending inherited laws alongside those operations.
    std::set<std::string> supplied;
    for (auto scope = module; scope != no_symbol; scope = symbol(scope).base) {
        for (const auto& [owner, proof] : law_fulfillments_)
            if (owner == scope && !proof->law->target.empty()) supplied.insert(proof->law->target.back().text);
        for (const auto& law : program_.laws)
            if (law.owner == scope && law.status != LawStatus::Abstract)
                supplied.insert(symbol(law.law_symbol).name);
        for (const auto& [name, id] : entries_[scope].names) {
            if (symbol(id).kind != SymbolKind::Law || !symbol(id).exported || supplied.contains(name) ||
                has_tag(symbol(id), TagId::Tested)) continue;
            const auto* statement = entries_[id].declaration;
            if (!statement || !statement->law->proof) missing.push_back(id);
        }
    }
    std::string names;
    for (const auto id : missing) {
        if (!names.empty()) names += ", ";
        names += "'" + symbol(id).name + "'";
    }
    const auto at = decl.module_header.value_or(name_span(module));
    auto error = Diagnostic(at, "incomplete const module '" + item.name + "' is missing " + names).with_code("E0434");
    for (const auto id : missing) error.label(name_span(id), "required here");
    throw error;
}

// A module can expose a usable subset while still open. Check explicit
// selections, following only the calls and reads that share their receiver.
// A cycle in the call graph does not create another obligation.
void Lowering::check_module_uses() {
    std::set<SymbolId> incomplete;
    for (SymbolId id = 0; id < entries_.size(); ++id)
        if (symbol(id).kind == SymbolKind::Module && !is_static_scope(symbol(id)) &&
            !missing_members(id).empty()) incomplete.insert(id);
    if (incomplete.empty()) return;
    std::map<SymbolId, const IrBody*> bodies;
    for (const auto& body : program_.bodies) bodies.emplace(body.owner, &body);
    std::set<std::pair<SymbolId, SymbolId>> checked;
    const auto walk = [&](auto&& visit, const std::vector<IrNode>& nodes, SymbolId receiver, const Span* at) -> void {
        for (const auto& node : nodes) {
            if ((node.op == IrOp::VirtualCall || node.op == IrOp::Load || node.op == IrOp::Call ||
                 node.op == IrOp::Reference) && node.symbol != no_symbol) {
                const auto& target = symbol(node.symbol);
                auto module = no_symbol;
                if (!node.operands.empty() && node.operands.front().type.kind == TypeKind::Module) {
                    const auto& qualifier = node.operands.front();
                    if (qualifier.op == IrOp::Receiver) module = receiver;
                    else if (receiver == no_symbol) module = qualifier.type.symbol;
                } else if (receiver == no_symbol && (node.op == IrOp::Call || (node.op == IrOp::Load && node.operands.empty()))) {
                    module = target.owner;
                }
                if (incomplete.contains(module) && target.owner != no_symbol &&
                    symbol(target.owner).kind == SymbolKind::Module) {
                    auto chosen = target.exported ? member(module, target.name, true) : node.symbol;
                    if (chosen == no_symbol) chosen = node.symbol;
                    const auto& use = at ? *at : node.span;
                    if (module_requirement(chosen))
                        throw Diagnostic(use, "module '" + symbol(module).name + "' does not implement '" +
                                              target.name + "'").with_code("E0434")
                            .label(name_span(chosen), "required here");
                    if (const auto found = bodies.find(chosen); found != bodies.end() &&
                        checked.emplace(module, chosen).second) {
                        const Nest nest(*this, use);
                        visit(visit, found->second->instructions, module, &use);
                    }
                }
            }
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                if (!region->empty()) visit(visit, *region, receiver, at);
        }
    };
    for (const auto& body : program_.bodies) walk(walk, body.instructions, no_symbol, nullptr);
}

IrType Lowering::alias_type(SymbolId id) const {
    const auto& alias = symbol(id);
    if (has_tag(alias, TagId::Opaque)) return {TypeKind::TypeParameter, alias.name, id, {}};
    return alias.type;
}

IrType Lowering::module_type(IrType type, SymbolId provider) {
    if (type.kind == TypeKind::TypeParameter && type.symbol != no_symbol &&
        has_attribute(symbol(type.symbol), AttributeId::ModuleRequirement)) {
        const auto alias = member(provider, symbol(type.symbol).name, true);
        if (alias != no_symbol && alias != type.symbol) {
            resolve(alias);
            if (symbol(alias).kind == SymbolKind::Alias) return alias_type(alias);
        }
    }
    for (auto& arg : type.arguments) arg = module_type(std::move(arg), provider);
    return type;
}

bool Lowering::opaque_type(const IrType& type) const {
    return type.kind == TypeKind::TypeParameter && type.symbol != no_symbol &&
           symbol(type.symbol).kind == SymbolKind::Alias && has_tag(symbol(type.symbol), TagId::Opaque);
}

// no_symbol requests the representation for the executable IR. While
// checking source, only a lexical descendant may see the representation.
IrType Lowering::visible_type(IrType type, SymbolId scope) const {
    if (!opaque_aliases_) return type;
    if (opaque_type(type) && (scope == no_symbol || inside(scope, symbol(type.symbol).owner)))
        return visible_type(symbol(type.symbol).type, scope);
    for (auto& arg : type.arguments) arg = visible_type(std::move(arg), scope);
    return type;
}

void Lowering::erase_opaque_types() {
    if (!opaque_aliases_) return;
    for (auto& item : program_.symbols) {
        auto representation = visible_type(item.type, no_symbol);
        if (representation != item.type) {
            set_attribute(item, AttributeId::PublicType, attribute_type(item.type));
            item.type = std::move(representation);
        }
        if (item.payload_types.empty()) continue;
        auto erased = item.payload_types;
        for (auto& payload : erased) payload = visible_type(std::move(payload), no_symbol);
        if (erased != item.payload_types) {
            std::vector<IrAttributeValue> signature;
            for (auto& payload : item.payload_types) signature.push_back(attribute_type(std::move(payload)));
            set_attribute(item, AttributeId::PublicPayload, attribute_list(std::move(signature)));
            item.payload_types = std::move(erased);
        }
    }
    const auto erase = [&](auto&& visit, std::vector<IrNode>& nodes) -> void {
        for (auto& node : nodes) {
            node.type = visible_type(std::move(node.type), no_symbol);
            for (auto& type : node.type_arguments) type = visible_type(std::move(type), no_symbol);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                if (!region->empty()) visit(visit, *region);
        }
    };
    for (auto& body : program_.bodies) erase(erase, body.instructions);
}

void Lowering::fold_comptime(IrNode& value) {
    switch (value.op) {
    case IrOp::Integer: case IrOp::Float: case IrOp::Boolean: case IrOp::String: return;
    case IrOp::Load:
        if (const auto found = comptime_values_.find(value.symbol); found != comptime_values_.end()) {
            const auto at = value.span;
            value = found->second;
            value.span = at;
            return;
        }
        break;
    case IrOp::Unary: case IrOp::Binary: case IrOp::Convert:
        for (auto& operand : value.operands) fold_comptime(operand);
        if (optimization::fold_scalar_literals(value)) return;
        break;
    default: break;
    }
    throw Diagnostic(value.span, "a comptime module value must be computable at compile time").with_code("E0404");
}

void Lowering::finalize_contracts() {
    for (const auto& [module, field] : digest_fields_) {
        const auto digest = module_contract_digest(program_, module);
        set_attribute(symbol(module), AttributeId::ContractDigest, attribute_text(digest));
        auto init = node(IrOp::Initialize, symbol(module).span);
        init.symbol = field;
        auto literal = node(IrOp::String, symbol(module).span, string_type);
        literal.text = digest;
        init.operands.push_back(std::move(literal));
        auto body = std::ranges::find(program_.bodies, module, &IrBody::owner);
        if (body == program_.bodies.end()) program_.bodies.push_back({module, {std::move(init)}});
        else body->instructions.insert(body->instructions.begin(), std::move(init));
    }
}
