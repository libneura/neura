// Total tables (ModuleInterfaces.md). Table values have a tuple layout and
// carry their key's nominal identity. No user-written tuple can produce one.
IrType Lowering::table(const IrType& key, const IrType& entry, const Span& at) {
    if (key != bool_type && (key.kind != TypeKind::Enum || !key.arguments.empty()))
        throw Diagnostic(at, "a table key must be bool or a non-generic enum").with_code("E1050");
    if (entry.kind == TypeKind::Void || entry.kind == TypeKind::Module || is_primitive_reference(entry))
        throw Diagnostic(at, "a table entry requires a value type").with_code("E1050");
    const auto size = key == bool_type ? 2 : enum_variants(key.symbol).size();
    if (!size) throw Diagnostic(at, "a table needs at least one key").with_code("E1050");
    return {TypeKind::Tuple, "table", key.symbol, std::vector<IrType>(size, entry)};
}

IrNode Lowering::table_literal(const Expr& expr, Context& ctx, const IrType* expected) {
    std::optional<IrType> key;
    std::optional<IrType> entry;
    if (!expr.type_arguments.empty()) {
        if (expr.type_arguments.size() != 2)
            throw Diagnostic(expr.span, "a table has two type arguments, its key and value types").with_code("E1050");
        key = type(expr.type_arguments.front(), ctx);
        entry = type(expr.type_arguments.back(), ctx);
    } else if (expected && table_type(*expected)) {
        key = expected->symbol == no_symbol ? bool_type : symbol(expected->symbol).type;
        entry = expected->arguments.front();
    } else {
        const auto& name = expr.field_names.front();
        if (name == "true" || name == "false") key = bool_type;
        else if (const auto dot = name.rfind('.'); dot != std::string::npos) {
            const auto owner = qualified(name.substr(0, dot), expr.field_spans.front(), ctx);
            if (symbol(owner).kind == SymbolKind::Enum || symbol(owner).kind == SymbolKind::Alias)
                key = symbol(owner).type;
        }
        if (!key) throw Diagnostic(expr.field_spans.front(), "cannot infer this table's key type").with_code("E1050")
            .help("write table<K, V> or a qualified variant as the first key");
    }
    auto result_type = table(*key, entry.value_or(bool_type), expr.span);
    std::vector<std::string> names;
    if (*key == bool_type) names = {"false", "true"};
    else for (const auto variant : enum_variants(key->symbol)) names.push_back(symbol(variant).name);

    std::vector<std::size_t> arms(names.size(), no_symbol);
    for (std::size_t i = 0; i < expr.field_names.size(); ++i) {
        const auto& name = expr.field_names[i];
        const auto& at = expr.field_spans[i];
        if (name == "_") {
            if (i + 1 != expr.field_names.size())
                throw Diagnostic(at, "a wildcard must be the last table arm").with_code("E1050");
            if (std::ranges::find(arms, no_symbol) == arms.end())
                throw Diagnostic(at, "unreachable wildcard: every table key already has an arm").with_code("E1050");
            std::ranges::replace(arms, no_symbol, i);
            continue;
        }
        std::size_t index = no_symbol;
        if (*key == bool_type && (name == "true" || name == "false")) index = name == "true";
        else if (name.find('.') != std::string::npos) {
            const auto variant = variant_of(name, at, ctx, *key);
            if (variant != no_symbol) index = enum_ordinal(program_, variant);
        }
        if (index >= names.size())
            throw Diagnostic(at, "'" + name + "' is not a table key of " + describe(*key)).with_code("E1050");
        if (arms[index] != no_symbol)
            throw Diagnostic(at, "duplicate table key '" + name + "'").with_code("E1050")
                .label(expr.field_spans[arms[index]], "first arm for this key");
        arms[index] = i;
    }
    std::string missing;
    for (std::size_t i = 0; i < names.size(); ++i)
        if (arms[i] == no_symbol) missing += (missing.empty() ? "" : ", ") + names[i];
    if (!missing.empty())
        throw Diagnostic(expr.span, "non-exhaustive table, missing " + missing).with_code("E1050");

    // The physical order may differ from source order. Save only when
    // reordering or sharing the wildcard value would change evaluation.
    bool ordered = arms.size() == expr.operands.size();
    for (std::size_t i = 0; i < arms.size(); ++i) ordered &= arms[i] == i;
    auto region = node(IrOp::ScopedValue, expr.span);
    std::vector<IrNode> values;
    for (const auto& source : expr.operands) {
        auto lowered = value(source, ctx, entry ? &*entry : nullptr);
        if (!entry) {
            entry = lowered.type;
            result_type = table(*key, *entry, source.span);
        }
        if (!ordered) lowered = save_temporary(std::move(lowered), region.body, ctx, "$table_entry");
        values.push_back(std::move(lowered));
    }
    auto result = node(IrOp::Tuple, expr.span, result_type);
    if (ordered) {
        result.operands = std::move(values);
        return result;
    }
    for (const auto arm : arms) result.operands.push_back(values[arm]);
    region.type = result_type;
    region.body.push_back(std::move(result));
    return region;
}

IrNode Lowering::table_lookup(IrNode receiver, const Expr& expr, Context& ctx) {
    const auto key_type = receiver.type.symbol == no_symbol ? bool_type : symbol(receiver.type.symbol).type;
    auto result = node(IrOp::ScopedValue, expr.span, receiver.type.arguments.front());
    auto subject = save_temporary(std::move(receiver), result.body, ctx, "$table");
    auto key = save_temporary(value(expr.operands[1], ctx, &key_type), result.body, ctx, "$key");
    const auto project = [&](std::size_t index) {
        auto part = node(IrOp::Project, expr.span, result.type);
        part.text = std::to_string(index);
        part.operands.push_back(subject);
        return part;
    };
    if (key_type == bool_type) {
        auto choice = node(IrOp::SelectValue, expr.span, result.type);
        choice.operands.push_back(std::move(key));
        choice.body.push_back(project(1));
        choice.alternative.push_back(project(0));
        result.body.push_back(std::move(choice));
    } else {
        // Testing discriminants never inspects a payload. A balanced tree
        // bounds the depth even for a very large finite key type.
        const auto& variants = enum_variants(key_type.symbol);
        auto ordinal = node(has_enum_payload(program_, key_type.symbol) ? IrOp::EnumTag : IrOp::Convert,
                            expr.span, uint32_type);
        ordinal.operands.push_back(std::move(key));
        auto index = save_temporary(std::move(ordinal), result.body, ctx, "$ordinal");
        const auto read = [&](const auto& self, std::size_t lo, std::size_t hi) -> IrNode {
            if (hi - lo == 1) return project(lo);
            const auto middle = lo + (hi - lo) / 2;
            auto compare = node(IrOp::Binary, expr.span, bool_type);
            compare.text = "<";
            auto limit = node(IrOp::Integer, expr.span, uint32_type);
            limit.text = std::to_string(middle);
            compare.operands = {index, std::move(limit)};
            auto choice = node(IrOp::SelectValue, expr.span, result.type);
            choice.operands.push_back(std::move(compare));
            choice.body.push_back(self(self, lo, middle));
            choice.alternative.push_back(self(self, middle, hi));
            return choice;
        };
        result.body.push_back(read(read, 0, variants.size()));
    }
    return result;
}
