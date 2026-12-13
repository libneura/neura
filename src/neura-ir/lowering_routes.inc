// Page routes lower into ordinary checked functions. The generated names
// start with '$', so no source identifier can capture one. Their owner and
// names also identify the functions in an imported NeuraIR module.
namespace {

std::string route_source(const std::vector<route_patterns::Pattern>& patterns, const Span& at) {
    const auto literal = [&](const std::string& text) { return record_syntax::string(at, text).text; };
    std::string encode = "const route_path = func(page: PageType) -> string { match (page) {";
    std::string readers;
    std::string parse = "const route_parse = func(raw: string) -> PageType? {"
                        "if (raw.byte_length == 0 || raw.byte_at(0) != 47) { return nil; }"
                        "last parts = Codec.segments(raw);";
    for (std::size_t index = 0; index < patterns.size(); ++index) {
        const auto& pattern = patterns[index];
        const auto name = "PageType." + pattern.variant;
        auto pattern_head = name;
        auto constructor = name;
        const auto variable = [](std::size_t field) { return "item" + std::to_string(field); };
        for (std::size_t i = 0; i < pattern.fields.size(); ++i) {
            const auto part = (i ? ", " : " { ") + pattern.fields[i].name + ": " + variable(i);
            pattern_head += part;
            constructor += part;
        }
        if (!pattern.fields.empty()) {
            pattern_head += " }";
            constructor += " }";
        }

        encode += pattern_head + " => { let path = \"/\";";
        const auto reader = "route_read" + std::to_string(index);
        readers += "const " + reader + " = func(raw: string, parts: List<string>) -> PageType? {"
                   "if (parts.length != " + std::to_string(pattern.path.size()) + ") { return nil; }";
        const auto format = [&](std::size_t i, bool query) {
            const auto& field = pattern.fields[i];
            const auto item = variable(i);
            if (field.type.kind == TypeKind::String)
                return "Codec.encode(" + item + (query ? ", true)" : ", false)");
            return item + ".to_string()";
        };
        for (std::size_t i = 0; i < pattern.path.size(); ++i) {
            const auto& segment = pattern.path[i];
            const auto part = "parts[" + std::to_string(i) + "]";
            if (i) encode += "path += \"/\";";
            if (segment.field == no_symbol) {
                const auto text = literal(segment.text);
                encode += "path += " + text + ";";
                readers += "if (" + part + " != " + text + ") { return nil; }";
            } else {
                const auto field = segment.field;
                encode += "path += " + format(field, false) + ";";
                readers += "last " + variable(field) + " = Codec.read_" + pattern.fields[field].type.name +
                           "(" + part + ")?;";
            }
        }
        if (!pattern.query.empty()) encode += "let separator = \"?\";";
        for (const auto i : pattern.query) {
            const auto& field = pattern.fields[i];
            const auto item = variable(i);
            encode += "if (" + item + " != nil) { path += separator + " + literal(field.name + "=") + " + " +
                      format(i, true) + "; separator = \"&\"; }";
            readers += "let " + item + ": " + field.type.name + "? = nil;"
                       "if (let text = Codec.query(raw, " + literal(field.name) + "); text != nil) { " +
                       item + " = Codec.read_" + field.type.name + "(text)?; }";
        }
        encode += "return path; },";
        readers += "return " + constructor + "; };";
        // An alternate decimal spelling, extra query key, or malformed
        // percent escape is never a second URL for the same page.
        parse += "if (let found = " + reader + "(raw, parts); found != nil) {"
                 "if (route_path(found) == raw) { return found; } }";
    }
    return encode + "} };" + readers + parse + "return nil; };";
}

} // namespace

void Lowering::prepare_routes() {
    using namespace route_patterns;
    const auto count = program_.symbols.size();
    for (SymbolId binding = 0; binding < count; ++binding) {
        const auto tag = tag_span(symbol(binding), TagId::Route);
        if (!tag) continue;
        const auto* decl = entries_[binding].declaration;
        const auto owner = symbol(binding).owner;
        if (!symbol(binding).constant || (decl && (!decl->initializer ||
            decl->initializer->kind != ExprKind::Table)))
            throw invalid(*tag, ".Route requires a constant table<E, string> literal");
        resolve(binding);
        // The table type of Collections.md, "Finite tables": its key is
        // arguments[0], its value arguments[1].
        const auto& table = symbol(binding).type;
        if (table.kind != TypeKind::Table || table.arguments.size() != 2 ||
            table.arguments[0].kind != TypeKind::Enum || !table.arguments[0].arguments.empty() ||
            table.arguments[1] != string_type)
            throw invalid(*tag, ".Route requires a table<E, string> with enum keys");
        const auto& type = table.arguments[0];
        auto [where, added] = page_routes_.try_emplace(type.symbol, PageRoutes{binding});
        if (!added)
            throw invalid(*tag, "a second .Route table for " + symbol(type.symbol).name)
                .label(symbol(where->second.binding).span, "first table for this enum");
        auto& route = where->second;
        const auto prefix = "$routes_" + symbol(binding).name + "$";
        if (!decl) {
            for (SymbolId id = 0; id < count; ++id) {
                if (symbol(id).owner != owner || symbol(id).kind != SymbolKind::Function) continue;
                if (symbol(id).name == prefix + "route_path") route.path = id;
                if (symbol(id).name == prefix + "route_parse") route.parse = id;
            }
            if (route.path == no_symbol || route.parse == no_symbol)
                throw invalid(*tag, "imported table is missing its page codecs");
            continue;
        }

        auto ctx = context(owner);
        const auto& init = *decl->initializer;
        std::vector<Pattern> patterns;
        for (std::size_t i = 0; i < init.operands.size(); ++i) {
            if (init.field_names[i] == "_")
                throw invalid(init.field_spans[i], "a .Route table names every variant explicitly");
            const auto& expr = init.operands[i];
            if (expr.kind != ExprKind::String)
                throw invalid(expr.span, "a route pattern must be a string literal");
            const auto variant = variant_of(init.field_names[i], init.field_spans[i], ctx, symbol(type.symbol).type);
            if (variant == no_symbol) throw invalid(init.field_spans[i], "unknown page variant");
            const auto& item = symbol(variant);
            if (item.payload_names.size() != item.payload_types.size())
                throw invalid(expr.span, "a page variant must name its payload fields");
            Pattern pattern{expr.span, item.name, {}, {}, {}};
            for (std::size_t j = 0; j < item.payload_types.size(); ++j) {
                // A URL would spell the representation (E0403).
                refuse_opaque_crossing(item.payload_types[j], expr.span, "be a route parameter");
                const auto& written = item.payload_types[j];
                const auto* inner = optional_payload(written);
                const auto& field = inner ? *inner : written;
                if (field != string_type && field != bool_type && !specified_integer_format(field))
                    throw invalid(expr.span, "field '" + item.payload_names[j] +
                        "' requires bool, a fixed-width integer or string");
                pattern.fields.push_back({item.payload_names[j], field, inner != nullptr});
            }
            check(pattern, decode_string_literal(expr.text));
            for (const auto& other : patterns) {
                if (overlap(pattern, other))
                    throw invalid(expr.span, "patterns for " + other.variant + " and " + pattern.variant + " overlap")
                        .label(other.at, "this pattern accepts the same URL");
            }
            patterns.push_back(std::move(pattern));
        }

        const auto codec = library_module("std/ui/route-codec.nra", "RouteCodec", *tag, ctx,
                                          "page routes require Std.Ui.RouteCodec");
        entries_[owner].names.emplace(prefix + "Codec", codec);
        entries_[owner].names.emplace(prefix + "PageType", type.symbol);
        auto tokens = lex(route_source(patterns, *tag), tag->file);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            auto& token = tokens[i];
            if (token.kind == TokenKind::Identifier && (i == 0 || tokens[i - 1].text != ".") &&
                i + 1 < tokens.size() && tokens[i + 1].text != ":" &&
                (token.text == "PageType" || token.text == "Codec" || token.text.starts_with("route_")))
                token.text = prefix + token.text;
            token.span = *tag;
        }
        auto generated = parse(tokens);
        for (auto& statement : generated.statements) {
            auto& function = generated_declarations_.emplace_back(std::move(*statement.declaration));
            const auto id = declare(function, owner, SymbolKind::Global);
            set_attribute(symbol(id), AttributeId::Generated, attribute_list({attribute_text("route"), attribute_span(*tag)}));
            if (function.name == prefix + "route_path") route.path = id;
            if (function.name == prefix + "route_parse") route.parse = id;
            generated_routes_.push_back(id);
        }
    }
    for (const auto id : generated_routes_) resolve(id);
}

const Lowering::PageRoutes& Lowering::page_routes(const IrType& page, const Span& at) const {
    if (page.kind == TypeKind::Enum && page.arguments.empty())
        if (const auto it = page_routes_.find(page.symbol); it != page_routes_.end()) return it->second;
    throw route_patterns::invalid(at, "no .Route table for " + describe(page));
}

IrNode Lowering::route_path(IrNode page, const Span& at) {
    const auto& routes = page_routes(page.type, at);
    auto result = node(IrOp::Call, at, string_type);
    result.symbol = routes.path;
    result.operands.push_back(std::move(page));
    return result;
}

std::optional<IrNode> Lowering::route_call(const Expr& expr, Context& ctx) {
    const auto& callee = expr.operands.front();
    if (callee.kind != ExprKind::Member || (callee.text != "path" && callee.text != "parse") ||
        callee.operands.front().kind != ExprKind::Name) return std::nullopt;
    const auto file = library_files_.find("std/ui/routing.nra");
    if (file == library_files_.end()) return std::nullopt;
    const auto name = find(callee.operands.front().text, ctx, callee.span);
    if (name == no_symbol || (symbol(name).kind != SymbolKind::Import &&
        symbol(name).kind != SymbolKind::Module && symbol(name).kind != SymbolKind::Global)) return std::nullopt;
    resolve(name);
    if (symbol(name).type.kind != TypeKind::Module || symbol(name).type.symbol != own_member(file->second, "Routing"))
        return std::nullopt;
    reject_labels(expr, 1, "a page route call");
    const bool parse = callee.text == "parse";
    if (expr.operands.size() != 2 || expr.type_arguments.size() != (parse ? 1u : 0u))
        throw route_patterns::invalid(expr.span, parse ? "write routing.parse<Page>(path)" : "write routing.path(page)");
    if (!parse) return route_path(value(expr.operands[1], ctx), expr.span);
    const auto page = type(expr.type_arguments.front(), ctx);
    const auto& routes = page_routes(page, expr.span);
    auto result = node(IrOp::Call, expr.span, symbol(routes.parse).type);
    result.symbol = routes.parse;
    result.operands.push_back(value(expr.operands[1], ctx, &string_type));
    return result;
}
