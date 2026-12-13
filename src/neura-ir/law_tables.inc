std::vector<IrType> constructor_types(const IrType& type, SymbolId variant, const Span& at) {
    if (variant == no_symbol && type.kind == TypeKind::Tuple) return type.arguments;
    if (variant == no_symbol && type.kind == TypeKind::Table) {
        const auto& key = type.arguments.front();
        return std::vector<IrType>(key == bool_type ? 2 : variants(key).size(), type.arguments.back());
    }
    return payload(type, variant, at);
}

// A literal stores the written arms in temporaries, then reads them
// once per key, in discriminant order. Only literal initializers qualify
// as proof constants. No arbitrary module initializer runs in the kernel.
Value literal_table(const IrNode& node) {
    if (node.body.empty() || node.body.back().op != IrOp::Tuple || node.body.back().type != node.type)
        ill_typed(node.span, "malformed table literal in law");
    std::map<SymbolId, Value> saved;
    for (std::size_t i = 0; i + 1 < node.body.size(); ++i) {
        const auto& entry = node.body[i];
        if (entry.op != IrOp::Initialize || entry.operands.size() != 1 ||
            session.symbol(entry.symbol, entry.span).kind != SymbolKind::Local ||
            !saved.emplace(entry.symbol, literal(entry.operands.front())).second)
            ill_typed(entry.span, "malformed table entry in law");
        expect(saved.at(entry.symbol), node.type.arguments.back(), entry.span);
    }
    const auto& entries = node.body.back().operands;
    if (entries.size() != constructor_types(node.type, no_symbol, node.span).size())
        ill_typed(node.span, "incorrect table entry count in law");
    std::vector<Value> parts;
    for (const auto& load : entries) {
        if (load.op != IrOp::Load || !saved.contains(load.symbol) || !load.operands.empty())
            ill_typed(load.span, "invalid table entry reference in law");
        parts.push_back(saved.at(load.symbol));
    }
    return make({Head::Constructor, node.type, no_symbol, no_symbol, 0, std::move(parts)});
}

Value table_lookup(const IrType& result, Value table, Value key, const Scope& scope, const Span& at) {
    table = known(table, scope);
    key = known(key, scope);
    const auto& aggregate = normal(table);
    const auto& index = normal(key);
    if (aggregate.type.kind != TypeKind::Table || aggregate.type.arguments.size() != 2 ||
        aggregate.type.arguments.front() != index.type || aggregate.type.arguments.back() != result)
        ill_typed(at, "incompatible table, key or result type in law");
    if (aggregate.head != Head::Constructor || (index.head != Head::Constructor && index.head != Head::Boolean))
        return make({Head::TableLookup, result, no_symbol, no_symbol, 0, {table, key}});
    if (index.head == Head::Constructor) {
        const auto& variant = session.symbol(index.symbol, at);
        if (variant.kind != SymbolKind::Variant || variant.owner != index.type.symbol)
            ill_typed(at, "invalid table key in law");
    }
    const auto position = index.head == Head::Boolean ? index.index : enum_ordinal(session.program, index.symbol);
    if (position >= aggregate.parts.size()) ill_typed(at, "invalid table position in law");
    return aggregate.parts[position];
}
