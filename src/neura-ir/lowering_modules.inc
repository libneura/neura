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
    // A provider can fulfil only what it sees, so a requirement that is not
    // exported could never be supplied (ModuleInterfaces.md, Requirements).
    for (const auto& [name, id] : entries_[module].names) {
        if (item.constant || symbol(id).owner != module || symbol(id).exported || !module_requirement(id)) continue;
        const auto* member = entries_[id].declaration;
        auto error = Diagnostic(name_span(id), "requirement '" + name + "' must be exported").with_code("E0434")
            .label("a provider cannot see '" + name + "', so it could never fulfil it")
            .help("export the requirement, or give it a body to make it a private helper");
        if (member && user_source(member->span.file))
            error.suggest("export it", Span{member->introducer.file, member->introducer.line,
                                            member->introducer.column, member->introducer.offset, 0},
                          "export ", Applicability::MaybeIncorrect);
        throw error;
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

SymbolId Lowering::hidden_opaque(const IrType& type) const {
    if (opaque_type(type)) return type.symbol;
    for (const auto& part : type.arguments)
        if (const auto found = hidden_opaque(part); found != no_symbol) return found;
    return no_symbol;
}

// Outside its module an opaque value can only be copied, passed, returned
// and stored (ModuleInterfaces.md, Member roles). Erasure gives it its
// representation, so every operation that would read that representation is
// refused first: text, hashing, equality, arithmetic, conversion and boxing
// in an `any`, directly or through a container that holds the value. Generic
// code can do any of these with a type argument, so an opaque type is a type
// argument only of a built-in container (an array, a list, a tuple, an
// optional or a table) or of a generic declared inside its own module; the
// text, hash and equality of such a container read the opaque values too.
void Lowering::check_opaque_uses(const IrNode* only, SymbolId only_scope) const {
    if (!opaque_aliases_) return;
    const auto qualified = [&](SymbolId alias) { return symbol(symbol(alias).owner).name + "." + symbol(alias).name; };
    const auto refuse = [&](const Span& at, SymbolId alias, const std::string& what) {
        if (!has_tag(symbol(alias), TagId::Opaque))
            return Diagnostic(at, "a value of the associated type '" + qualified(alias) + "' cannot be " + what +
                                  " where its provider is not known").with_code("E0403")
                .note("a provider may make '" + symbol(alias).name + "' opaque, and then only its own module "
                      "may read the representation")
                .help("require an operation for it, as in 'export let describe = func(value: " +
                      symbol(alias).name + ") -> string;', and call that");
        return Diagnostic(at, "an opaque value of type '" + qualified(alias) + "' cannot be " + what +
                              " outside its module").with_code("E0403")
            .note("outside '" + symbol(symbol(alias).owner).name +
                  "', the only operations on an opaque value are to copy, pass, return and store it")
            .help("ask the module for what you need, through a function it exports");
    };
    const auto argument = [&](const Span& at, SymbolId alias, SymbolId generic) {
        return Diagnostic(at, "the opaque type '" + qualified(alias) + "' cannot be a type argument of '" +
                              symbol(generic).name + "' outside its module").with_code("E0403")
            .note("generic code can convert, hash, compare or box its type argument, which would reveal the "
                  "representation")
            .help("keep the values in a built-in container, such as a list, or wrap the operation in a function "
                  "that '" + symbol(symbol(alias).owner).name + "' exports");
    };
    // `scope` sees the representation of an alias declared around it.
    const auto check_type = [&](const auto& self, const IrType& type, SymbolId scope, const Span& at) -> void {
        if ((type.kind == TypeKind::Object || type.kind == TypeKind::Record || type.kind == TypeKind::Enum) &&
            type.symbol != no_symbol && !type.arguments.empty() && !optional_payload(type)) {
            for (const auto& part : type.arguments) {
                const auto alias = hidden_opaque(part);
                if (alias != no_symbol && !inside(scope, symbol(alias).owner) &&
                    !inside(type.symbol, symbol(alias).owner))
                    throw argument(at, alias, type.symbol);
            }
        }
        for (const auto& part : type.arguments) self(self, part, scope, at);
    };
    // A record's text, hash and equality read its fields, and an enum's its
    // payloads, so a value type also reveals the opaque values it holds.
    std::map<SymbolId, std::vector<IrType>> parts;
    const auto components = [&](SymbolId id) -> const std::vector<IrType>& {
        if (const auto found = parts.find(id); found != parts.end()) return found->second;
        auto& list = parts[id];
        if (symbol(id).kind == SymbolKind::Enum) {
            for (const auto& item : program_.symbols)
                if (item.kind == SymbolKind::Variant && item.owner == id)
                    list.insert(list.end(), item.payload_types.begin(), item.payload_types.end());
        } else if (record_declaration(program_, id)) {
            for (const auto field : record_fields(program_, id)) list.push_back(symbol(field).type);
        }
        return list;
    };
    const auto revealed = [&](const IrType& type, SymbolId scope) {
        std::set<SymbolId> visiting;
        const auto find = [&](const auto& self, const IrType& item) -> SymbolId {
            if (opaque_type(item)) return inside(scope, symbol(item.symbol).owner) ? no_symbol : item.symbol;
            // An associated type is abstract wherever it is not bound: its
            // provider may make it opaque (ModuleInterfaces.md, Member roles).
            if (family_projection(program_, item)) return item.arguments.front().symbol;
            if (module_alias(program_, item) && has_attribute(symbol(item.symbol), AttributeId::ModuleRequirement))
                return item.symbol;
            for (const auto& part : item.arguments)
                if (const auto found = self(self, part); found != no_symbol) return found;
            if ((item.kind == TypeKind::Record || item.kind == TypeKind::Enum) && item.symbol != no_symbol &&
                item.symbol < program_.symbols.size() && visiting.insert(item.symbol).second)
                for (const auto& part : components(item.symbol))
                    if (const auto found = self(self, part); found != no_symbol) return found;
            return no_symbol;
        };
        return find(find, type);
    };
    const auto reflected = [&](const IrType& type, SymbolId scope) {
        std::set<SymbolId> visiting;
        const auto find = [&](const auto& self, const IrType& item) -> SymbolId {
            if (opaque_type(item)) return inside(scope, symbol(item.symbol).owner) ? no_symbol : item.symbol;
            for (const auto& part : item.arguments)
                if (const auto found = self(self, part); found != no_symbol) return found;
            if ((item.kind == TypeKind::Record || item.kind == TypeKind::Enum || item.kind == TypeKind::Object) &&
                item.symbol != no_symbol && item.symbol < program_.symbols.size() &&
                visiting.insert(item.symbol).second)
                for (const auto& member : program_.symbols) {
                    if (member.owner != item.symbol) continue;
                    if (member.kind == SymbolKind::Field)
                        if (const auto found = self(self, member.type); found != no_symbol) return found;
                    if (member.kind == SymbolKind::Variant)
                        for (const auto& payload : member.payload_types)
                            if (const auto found = self(self, payload); found != no_symbol) return found;
                }
            return no_symbol;
        };
        return find(find, type);
    };
    const auto walk = [&](const auto& self, const IrNode& node, SymbolId scope) -> void {
        const auto hidden = [&](const IrType& type) {
            const auto alias = hidden_opaque(type);
            return alias != no_symbol && !inside(scope, symbol(alias).owner) ? alias : no_symbol;
        };
        const char* what = nullptr;
        switch (node.op) {
        case IrOp::ValueText: case IrOp::ClassText: what = "converted to text"; break;
        case IrOp::ValueHash: case IrOp::ClassHash: what = "hashed"; break;
        case IrOp::ValueEquals: case IrOp::Binary: case IrOp::Unary: case IrOp::ComparisonChain:
        case IrOp::TextEqual: what = "compared or used in arithmetic"; break;
        case IrOp::Convert: what = "converted"; break;
        case IrOp::AnyPack: what = "boxed in an 'any'"; break;
        case IrOp::TypeOf: what = "inspected with typeof"; break;
        default: break;
        }
        if (what)
            for (const auto& operand : node.operands)
                if (const auto alias = revealed(operand.type, scope); alias != no_symbol)
                    throw refuse(node.span, alias, what);
        if (node.symbol != no_symbol && node.symbol < program_.symbols.size())
            for (const auto& type : node.type_arguments)
                if (const auto alias = hidden(type); alias != no_symbol && !inside(node.symbol, symbol(alias).owner))
                    throw argument(node.span, alias, node.symbol);
        // Std.Reflect reads and writes every exported field of a class too
        // (Std.Reflect.Codec encodes and decodes them), so a type argument
        // of a reflection generic must not hold an opaque value outside its
        // module, through a field at any depth.
        if (node.symbol != no_symbol && node.symbol < program_.symbols.size() && !node.type_arguments.empty()) {
            const auto file = source_file(program_, node.symbol);
            if (file != no_symbol && symbol(file).library_path.starts_with("std/reflect/"))
                for (const auto& type : node.type_arguments)
                    if (const auto alias = reflected(type, scope); alias != no_symbol)
                        throw refuse(node.span, alias, "reflected through '" + symbol(node.symbol).name + "'");
        }
        check_type(check_type, node.type, scope, node.span);
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) self(self, child, scope);
    };
    if (only) {
        walk(walk, *only, only_scope);
        return;
    }
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::Field || item.kind == SymbolKind::Global || item.kind == SymbolKind::Local ||
            item.kind == SymbolKind::Parameter || item.kind == SymbolKind::Function)
            check_type(check_type, item.type, id, item.span);
    }
    for (const auto& body : program_.bodies)
        for (const auto& node : body.instructions) walk(walk, node, body.owner);
}

void Lowering::refuse_opaque_crossing(const IrType& type, const Span& at, const std::string& what) const {
    // The value types it holds count too: a record's fields and an enum's
    // payloads are encoded with it.
    std::set<SymbolId> visiting;
    const auto find = [&](const auto& self, const IrType& item) -> SymbolId {
        if (opaque_type(item)) return item.symbol;
        for (const auto& part : item.arguments)
            if (const auto found = self(self, part); found != no_symbol) return found;
        if ((item.kind == TypeKind::Record || item.kind == TypeKind::Enum || item.kind == TypeKind::Object) &&
            item.symbol < program_.symbols.size() && visiting.insert(item.symbol).second) {
            for (const auto& member : program_.symbols) {
                if (member.owner != item.symbol) continue;
                if (member.kind == SymbolKind::Field)
                    if (const auto found = self(self, member.type); found != no_symbol) return found;
                if (member.kind == SymbolKind::Variant)
                    for (const auto& payload : member.payload_types)
                        if (const auto found = self(self, payload); found != no_symbol) return found;
            }
        }
        return no_symbol;
    };
    const auto alias = find(find, type);
    if (alias == no_symbol) return;
    const auto module = symbol(symbol(alias).owner).name;
    throw Diagnostic(at, "an opaque value of type '" + module + "." + symbol(alias).name + "' cannot " + what)
        .with_code("E0403")
        .note("the generated encoding would read and write the representation that '" + module +
              "' hides, and publish it beyond the program; this holds inside '" + module + "' too")
        .help("convert the value to a transferable type with a function that '" + module + "' exports");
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
