// Included inside ModuleInstances, after ordinary monomorphization. Only a
// specialization of Std.Modules.inject can produce a direct provider token.
// Keep Injection<module<C>> nominal through type checking, then use the
// regular host ABI with its Ok payload erased to the uint64 handle selector.
const IrType string_{TypeKind::String, "string", no_symbol, {}};
const IrType ordinal_{TypeKind::Integer, "uint32", no_symbol, {}};
std::set<SymbolId> injected_;
SymbolId lookup_ = no_symbol;

IrNode read(SymbolId id, const Span& span) const {
    auto value = node_at(IrOp::Load, symbol(id).type, span);
    value.symbol = id;
    return value;
}

IrNode number(std::uint64_t value, const IrType& type, const Span& span) const {
    auto literal = node_at(IrOp::Integer, type, span);
    literal.text = std::to_string(value);
    return literal;
}

void inject(SymbolId function, SymbolId contract) {
    const auto declaration = symbol(function);
    const auto& span = declaration.span;
    const auto* digest = find_attribute(symbol(contract), AttributeId::ContractDigest);
    auto profiles = no_symbol;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        if (symbol(id).owner != declaration.owner) continue;
        if (module_intrinsic(program_, id, "contract_profiles")) profiles = id;
        if (module_intrinsic(program_, id, "checked_lookup")) lookup_ = id;
    }
    if (!digest || profiles == no_symbol || lookup_ == no_symbol || declaration.parameters.size() != 2 ||
        !symbol(profiles).parameters.empty() || symbol(lookup_).parameters.size() != 3)
        throw Diagnostic(span, "incomplete Std.Modules injection interface").with_code("E0710");
    auto identity = node_at(IrOp::String, string_, span);
    identity.text = digest->value.text;
    auto contracts = node_at(IrOp::Call, string_, span);
    contracts.symbol = profiles;
    auto call = node_at(IrOp::ExternalCall, declaration.type, span);
    call.operands = {read(declaration.parameters[0], span), read(declaration.parameters[1], span),
                     std::move(identity), std::move(contracts)};

    IrSymbol binding{};
    binding.kind = SymbolKind::Function;
    binding.owner = declaration.owner;
    binding.name = "$certify_" + std::to_string(contract);
    binding.span = span;
    binding.external = true;
    binding.host_binding = IrHostBinding{"neura.modules.certify", 1};
    binding.type = declaration.type;
    call.symbol = add(std::move(binding));
    for (const auto& operand : call.operands) {
        IrSymbol parameter{};
        parameter.kind = SymbolKind::Parameter;
        parameter.owner = call.symbol;
        parameter.name = "$arg" + std::to_string(symbol(call.symbol).parameters.size());
        parameter.span = span;
        parameter.type = operand.type;
        const auto id = add(std::move(parameter));
        program_.symbols[call.symbol].parameters.push_back(id);
    }
    auto result = node_at(IrOp::Return, {}, span);
    result.operands.push_back(std::move(call));
    program_.symbols[function].has_body = true;
    program_.bodies.push_back({function, {std::move(result)}});
    // A handle can widen to any ancestor of the injected contract.
    for (auto scope = contract; scope != no_symbol; scope = symbol(scope).base)
        injected_.insert(scope);
}

bool finite(const IrType& type) const {
    return type == boolean_ || (type.kind == TypeKind::Enum && !has_enum_payload(program_, type.symbol));
}

IrNode encode_argument(SymbolId argument, const Span& span) const {
    if (symbol(argument).type == boolean_) {
        auto choice = node_at(IrOp::SelectValue, ordinal_, span);
        choice.operands.push_back(read(argument, span));
        choice.body.push_back(number(1, ordinal_, span));
        choice.alternative.push_back(number(0, ordinal_, span));
        return choice;
    }
    auto converted = node_at(IrOp::Convert, ordinal_, span);
    converted.operands.push_back(read(argument, span));
    return converted;
}

// The host returns a discriminant. Validate it and construct a value of the
// declared type. Never reinterpret an arbitrary integer as a bool or enum.
IrNode decode_result(SymbolId ordinal, const IrType& type, const Span& span) const {
    std::vector<SymbolId> variants;
    if (type == boolean_) variants.resize(2, no_symbol);
    else for (SymbolId id = 0; id < program_.symbols.size(); ++id)
        if (symbol(id).kind == SymbolKind::Variant && symbol(id).owner == type.symbol) variants.push_back(id);
    const auto select = [&](auto&& self, std::size_t begin, std::size_t end) -> IrNode {
        if (begin == end) return trap(span);
        if (end - begin == 1) {
            auto value = node_at(type == boolean_ ? IrOp::Boolean : IrOp::Reference, type, span);
            if (type == boolean_) value.text = begin ? "true" : "false";
            else value.symbol = variants[begin];
            auto result = node_at(IrOp::Return, {}, span);
            result.operands.push_back(std::move(value));
            return result;
        }
        const auto middle = begin + (end - begin) / 2;
        auto less = node_at(IrOp::Binary, boolean_, span);
        less.text = "<";
        less.operands = {read(ordinal, span), number(middle, ordinal_, span)};
        auto branch = node_at(IrOp::Branch, {}, span);
        branch.operands.push_back(std::move(less));
        branch.body.push_back(self(self, begin, middle));
        branch.alternative.push_back(self(self, middle, end));
        return branch;
    };
    auto valid = node_at(IrOp::Binary, boolean_, span);
    valid.text = "<";
    valid.operands = {read(ordinal, span), number(variants.size(), ordinal_, span)};
    auto checked = node_at(IrOp::Branch, {}, span);
    checked.operands.push_back(std::move(valid));
    checked.body.push_back(select(select, 0, variants.size()));
    checked.alternative.push_back(trap(span));
    return checked;
}

IrNode certified_call(SymbolId helper, SymbolId base, const IrNode& call) {
    if (!injected_.contains(base) || call.op != IrOp::VirtualCall || !finite(call.type))
        return trap(call.span);
    const auto parameters = symbol(helper).parameters;
    const auto& span = call.span;
    auto arguments = node_at(IrOp::Collection, symbol(symbol(lookup_).parameters.at(2)).type, span);
    for (std::size_t i = 1; i < parameters.size(); ++i) {
        if (!finite(symbol(parameters[i]).type)) return trap(span);
        arguments.operands.push_back(encode_argument(parameters[i], span));
    }
    auto name = node_at(IrOp::String, string_, span);
    name.text = symbol(call.symbol).name;
    auto lookup = node_at(IrOp::Call, ordinal_, span);
    lookup.symbol = lookup_;
    lookup.operands = {read(parameters.front(), span), std::move(name), std::move(arguments)};
    IrSymbol temporary{};
    temporary.kind = SymbolKind::Local;
    temporary.name = "$ordinal";
    temporary.span = span;
    temporary.owner = helper;
    temporary.type = ordinal_;
    temporary.constant = true;
    const auto local = add(std::move(temporary));
    auto save = node_at(IrOp::Initialize, {}, span);
    save.symbol = local;
    save.operands.push_back(std::move(lookup));

    auto direct = node_at(IrOp::Binary, boolean_, span);
    direct.text = ">=";
    direct.operands = {read(parameters.front(), span), number(std::uint64_t{1} << 48, selector_, span)};
    auto branch = node_at(IrOp::Branch, {}, span);
    branch.operands.push_back(std::move(direct));
    branch.body.push_back(std::move(save));
    branch.body.push_back(decode_result(local, call.type, span));
    branch.alternative.push_back(trap(span));
    return branch;
}
