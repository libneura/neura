// A finite table is an inline aggregate. Its key type fixes the order of
// entries, independently of the order in which the expressions ran.
IrType Lowering::table_type(const std::vector<TypeSyntax>& arguments, const Span& span, const Context& context) {
    if (arguments.size() != 2)
        throw Diagnostic(span, "table takes two type arguments, the key type and the value type").with_code("E0417");
    auto key = type(arguments[0], context);
    if (key.kind != TypeKind::Bool && (key.kind != TypeKind::Enum || !key.arguments.empty()))
        throw Diagnostic(arguments[0].span, "a table key must be bool or a non-generic enum").with_code("E0418");
    auto element = type(arguments[1], context);
    if (element.kind == TypeKind::Void)
        throw Diagnostic(arguments[1].span, "a table value cannot have type void").with_code("E0416");
    if (is_primitive_reference(element))
        throw Diagnostic(arguments[1].span, "a primitive reference cannot be a type argument").with_code("E0428");
    return {TypeKind::Table, "table", no_symbol, {std::move(key), std::move(element)}};
}

IrNode Lowering::table_literal(const Expr& expr, Context& context, const IrType* expected) {
    IrType result_type{TypeKind::Table, "table", no_symbol, {}};
    if (!expr.type_arguments.empty()) result_type = table_type(expr.type_arguments, expr.span, context);
    else if (expected && expected->kind == TypeKind::Table) result_type = *expected;

    // Resolve the written keys, including on payload variants, without ever
    // constructing an enum value or evaluating a key as an expression.
    const auto variant = [&](std::size_t arm) {
        const auto& name = expr.field_names[arm];
        const auto& where = expr.field_spans[arm];
        if (name.find('.') == std::string::npos)
            throw Diagnostic(where, "a table key must name a qualified enum variant").with_code("E0412");
        const auto id = qualified(name, where, context);
        if (symbol(id).kind != SymbolKind::Variant)
            throw Diagnostic(where, "'" + name + "' is not an enum variant").with_code("E0412");
        program_.name_uses.emplace_back(where, id);
        return id;
    };
    SymbolId first_variant = no_symbol;
    if (result_type.arguments.empty()) {
        const auto& first = expr.field_names.front();
        if (first == "_") {
            if (expr.operands.size() != 1)
                throw Diagnostic(expr.field_spans.front(), "a wildcard table arm must be last").with_code("E0412");
            throw Diagnostic(expr.field_spans.front(), "cannot infer a table's key type from '_'").with_code("E0419")
                .help("write 'table<K, V>' or give the binding a table type");
        }
        if (first == "false" || first == "true") result_type.arguments.push_back(bool_type);
        else {
            first_variant = variant(0);
            const auto enumeration = symbol(first_variant).owner;
            if (!symbol(enumeration).generics.empty())
                throw Diagnostic(expr.field_spans.front(), "a table key must be bool or a non-generic enum")
                    .with_code("E0418");
            result_type.arguments.push_back(symbol(enumeration).type);
        }
    }
    const auto key = result_type.arguments.front();
    const auto boolean = key.kind == TypeKind::Bool;
    const auto variants = boolean ? std::vector<SymbolId>{} : enum_variants(key.symbol);
    const auto size = boolean ? 2u : variants.size();
    const auto arms = expr.operands.size();
    std::vector<std::size_t> entries(size, arms);
    std::size_t wildcard = arms;
    for (std::size_t arm = 0; arm < arms; ++arm) {
        const auto& name = expr.field_names[arm];
        const auto& where = expr.field_spans[arm];
        if (name == "_") {
            if (arm + 1 != arms)
                throw Diagnostic(where, "a wildcard table arm must be last").with_code("E0412");
            if (arm == size)
                throw Diagnostic(where, "unreachable table arm").with_code("E0491")
                    .label("the earlier arms cover every key");
            wildcard = arm;
            continue;
        }
        std::size_t index = 0;
        if (boolean) {
            if (name != "true" && name != "false")
                throw Diagnostic(where, "a bool table key must be true or false").with_code("E0412");
            index = name == "true" ? 1 : 0;
        } else {
            const auto id = arm == 0 && first_variant != no_symbol ? first_variant : variant(arm);
            const auto found = std::ranges::lower_bound(variants, id);
            if (found == variants.end() || *found != id)
                throw Diagnostic(where, "table arm must name a variant of " + describe(key)).with_code("E0412");
            index = static_cast<std::size_t>(found - variants.begin());
        }
        if (entries[index] != arms)
            throw Diagnostic(where, "duplicate table key '" + name + "'").with_code("E0412")
                .label("repeated key").label(expr.field_spans[entries[index]], "first supplied here");
        entries[index] = arm;
    }
    std::string missing;
    for (std::size_t i = 0; i < size; ++i) {
        if (entries[i] == arms) entries[i] = wildcard;
        if (entries[i] != arms) continue;
        if (!missing.empty()) missing += ", ";
        missing += boolean ? (i == 0 ? "false" : "true") : describe(key) + "." + symbol(variants[i]).name;
    }
    if (!missing.empty())
        throw Diagnostic(expr.span, "non-exhaustive table, missing " + missing).with_code("E0410");

    // Save each written value once before putting entries in discriminant
    // order. In particular, repeated uses of the default read the same slot.
    auto result = node(IrOp::ScopedValue, expr.span);
    std::vector<IrNode> saved;
    for (const auto& operand : expr.operands) {
        auto element = value(operand, context, result_type.arguments.size() == 2 ? &result_type.arguments[1] : nullptr);
        if (result_type.arguments.size() == 1) result_type.arguments.push_back(element.type);
        saved.push_back(save_temporary(std::move(element), result.body, context, "$entry"));
    }
    result.type = result_type;
    auto aggregate = node(IrOp::Tuple, expr.span, std::move(result_type));
    for (const auto arm : entries) aggregate.operands.push_back(saved[arm]);
    result.body.push_back(std::move(aggregate));
    return result;
}

IrNode Lowering::table_lookup(const Expr& expr, Context& context, IrNode receiver) {
    const auto key = receiver.type.arguments[0];
    const auto element = receiver.type.arguments[1];
    auto result = node(IrOp::ScopedValue, expr.span, element);
    auto source = save_temporary(std::move(receiver), result.body, context, "$table");
    auto index = value(expr.operands[1], context, &key);
    const auto boolean = key.kind == TypeKind::Bool;
    // An enum key is read once, as its ordinal: the tag of an enum with
    // payloads, the value itself of a fieldless one (NirFormat.md, enum_tag).
    if (!boolean) {
        auto tag = node(IrOp::EnumTag, index.span, uint32_type);
        tag.operands.push_back(std::move(index));
        index = std::move(tag);
    }
    auto read = save_temporary(std::move(index), result.body, context, "$key");
    const auto project = [&](std::size_t position) {
        auto entry = node(IrOp::Project, expr.span, element);
        entry.text = std::to_string(position);
        entry.operands.push_back(source);
        return entry;
    };
    if (boolean) {
        auto select = node(IrOp::SelectValue, expr.span, element);
        select.operands.push_back(std::move(read));
        select.body.push_back(project(1));
        select.alternative.push_back(project(0));
        result.body.push_back(std::move(select));
    } else {
        const auto& variants = enum_variants(key.symbol);
        if (variants.empty())
            throw Diagnostic(expr.span, "the key enum of a table has no variants").with_code("E0414");
        // The entries are inline value words, so the table's width is
        // bounded by the inline limit (E0449, Collections.md, Tables).
        if (variants.size() > max_inline_words)
            throw inline_limit_diagnostic(program_, source.type, expr.span);
        // Select the entry by the key's ordinal. The selection halves the
        // ordinals at each level, so a lookup takes at most ceil(log2 n)
        // comparisons, never one per variant.
        const auto& ordinal = read;
        std::vector<std::pair<std::size_t, std::size_t>> order;
        for (std::size_t i = 0; i < variants.size(); ++i) order.emplace_back(enum_ordinal(program_, variants[i]), i);
        std::ranges::sort(order);
        const auto select = [&](const auto& self, std::size_t low, std::size_t high) -> IrNode {
            if (high - low == 1) return project(order[low].second);
            const auto middle = low + (high - low) / 2;
            auto bound = node(IrOp::Integer, expr.span, uint32_type);
            bound.text = std::to_string(order[middle].first);
            auto test = node(IrOp::Binary, expr.span, bool_type);
            test.text = "<";
            test.operands.push_back(ordinal);
            test.operands.push_back(std::move(bound));
            auto choice = node(IrOp::SelectValue, expr.span, element);
            choice.operands.push_back(std::move(test));
            choice.body.push_back(self(self, low, middle));
            choice.alternative.push_back(self(self, middle, high));
            return choice;
        };
        auto selected = select(select, 0, order.size());
        result.body.push_back(std::move(selected));
    }
    return result;
}
