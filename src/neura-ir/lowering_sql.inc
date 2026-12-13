// Each island becomes a closed function of its source, statement, limit
// and typed parameters. The outer call evaluates the user's expressions
// once, in order. In particular, a '?' in the source or a hole propagates
// in the caller, while a failed row conversion returns Err from the island.
IrNode Lowering::sql_island(const Expr& expr, Context& context) {
    const auto& syntax = *expr.sql_island;
    const auto& at = syntax.body.span;
    const auto problem = [](const Span& span, const std::string& reason) {
        return Diagnostic(span, "invalid SQL island: " + reason).with_code("E1045");
    };
    const auto count = expr.operands.size() - syntax.holes.size();
    if (!count || (!expr.labels.empty() && !expr.labels.front().empty()))
        throw problem(expr.span, "the first argument must be a Pool, Connection or Transaction");
    if (expr.type_arguments.size() > 1) throw problem(expr.span, "expected at most one result type");
    const Expr* limit = nullptr;
    std::string pool;
    for (std::size_t i = 1; i < count; ++i) {
        const auto& arg = expr.operands[i];
        const auto label = expr.labels.empty() ? "" : expr.labels[i];
        if (label == "limit" && !limit) limit = &arg;
        else if (label == "pool" && pool.empty()) {
            if (arg.kind != ExprKind::String || (pool = decode_string_literal(arg.text)).empty())
                throw problem(arg.span, "pool: requires a nonempty string literal");
        } else throw problem(arg.span, "expected limit: or pool: once each");
    }
    auto query = sql_catalog_.check(syntax, pool);
    const auto owner = source_file(program_, lexical_owner(context));
    if (owner != no_symbol) {
        const auto schemas = find_attributes(symbol(owner), AttributeId::SqlSchema);
        if (std::ranges::none_of(schemas, [&](auto* attr) { return attr->value.items[0].text == query.pool; }))
            add_attribute(symbol(owner), AttributeId::SqlSchema,
                          attribute_list({attribute_text(query.pool), attribute_text(query.digest)}));
    }
    if (query.writes && context.function != no_symbol && !has_attribute(symbol(context.function), AttributeId::SqlWrite))
        set_attribute(symbol(context.function), AttributeId::SqlWrite, attribute_span(at));

    auto source = value(expr.operands.front(), context);
    const auto sql = library_module("std/data/sql.nra", "Sql", at, context, "a SQL island needs Std.Data.Sql");
    if (source.type.kind != TypeKind::Object || source.type.symbol == no_symbol || symbol(source.type.symbol).owner != sql ||
        (source.type.name != "Pool" && source.type.name != "Connection" && source.type.name != "Transaction"))
        throw problem(expr.operands.front().span, "expected sql.Pool, sql.Connection or sql.Transaction, got " +
                                                   describe(source.type));

    const bool execute = expr.type_arguments.empty();
    if (execute && !query.writes) throw problem(at, "a SELECT requires a result type");
    if (execute && !query.columns.empty()) throw problem(at, "RETURNING requires a result type");
    const auto output = execute ? int64_type : type(expr.type_arguments.front(), context);
    const auto& result_span = execute ? at : expr.type_arguments.front().span;
    const bool optional = optional_payload(output) != nullptr;
    const bool list = output.kind == TypeKind::Object && output.arguments.size() == 1 &&
                      output.name == "FrozenList" && source_file(program_, output.symbol) != no_symbol &&
                      symbol(source_file(program_, output.symbol)).library_path == "std/collections/frozen.nra";
    if (list && !limit) throw problem(result_span, "a FrozenList result requires limit:");
    if (!list && limit) throw problem(limit->span, "limit: is only meaningful for FrozenList results");
    // A FrozenList crosses an endpoint with at most 10,000 items (FullStack.md,
    // Wire schemas). A literal limit above that, on an island whose value is
    // the endpoint's result type, would only fail at run time.
    if (list && limit->kind == ExprKind::Integer && !limit->character && context.function != no_symbol &&
        has_tag(symbol(context.function), TagId::Endpoint) && symbol(context.function).type.arguments.size() == 1 &&
        symbol(context.function).type.arguments.front() == output) {
        const auto value = parse_integer_literal(limit->text);
        if (value && !value->negative && value->magnitude > 10000)
            throw Diagnostic(limit->span, "limit: " + limit->text + " exceeds the 10,000 items a list can carry "
                                          "across an endpoint").with_code("E1041")
                .label("an endpoint result list holds at most 10000 items")
                .help("lower the limit to 10000 or fewer, or page the result");
    }
    const auto& item = list || optional ? output.arguments.front() : output;
    refuse_opaque_crossing(item, result_span, "be read from a SQL row");
    const bool record = item.kind == TypeKind::Record;
    const auto result = library_enum("std/core/result.nra", "Result", "Result", at, context);
    auto invocation = node(IrOp::CallClosure, expr.span, generic_enum(result, output));
    // The generated names bind directly to trusted symbols. No source text
    // from the query, project, or caller is ever spliced into generated code.
    Names bindings{{"QuerySql", sql}, {"QueryResult", result},
                   {"QueryErrors", library_module("std/core/error.nra", "Error", at, context, "SQL needs Std.Core.Error")}};
    if (list) bindings.emplace("QueryFrozen", library_module("std/collections/frozen.nra", "Frozen", at, context,
                                                             "SQL needs Std.Collections.Frozen"));
    const auto spell = [&](const auto& self, const IrType& type) -> std::string {
        if (type.kind == TypeKind::List) return "List<" + self(self, type.arguments.front()) + ">";
        if (type.symbol == no_symbol) return type.name;
        std::string name = "QueryType" + std::to_string(type.symbol);
        bindings.emplace(name, type.symbol);
        if (type.arguments.empty()) return name;
        name += "<";
        for (const auto& argument : type.arguments) {
            if (!name.ends_with('<')) name += ", ";
            name += self(self, argument);
        }
        return name + ">";
    };

    const auto read = [&](std::size_t index, const IrType& written) {
        auto& col = query.columns.at(index);
        // A row would reveal an opaque field's representation (E0403).
        refuse_opaque_crossing(written, col.span, "be read from a SQL row");
        const auto& target = written;
        const auto* payload = optional_payload(target);
        const auto& inner = payload ? *payload : target;
        if (col.nullable && !payload)
            throw problem(col.span, "nullable result column '" + col.name + "' requires an optional field");
        const auto expected = describe(inner);
        if (col.projected_parameter) {
            if (expected != "int32" && expected != "int64" && expected != "string" && expected != "bool" &&
                expected != "float64" && expected != "List<uint8>")
                throw problem(col.span, "unsupported parameter type " + expected);
            col.type = expected;
            col.nullable = payload != nullptr;
            query.parameters.at(col.projected_parameter - 1) = col;
        }
        if (expected != col.type && !(col.type == "int32" && expected == "int64"))
            throw problem(col.span, "result column '" + col.name + "' has type " + col.type + ", expected " + expected);
        const auto method = expected == "string" ? "text" : expected == "List<uint8>" ? "bytes" : expected;
        return std::string("row.") + (payload ? "optional_" : "") + method +
               "(row.column_name(" + std::to_string(index) + "))?";
    };

    std::string reader;
    if (record) {
        const auto args = enum_arguments(item);
        std::map<std::string, std::size_t> columns;
        for (std::size_t i = 0; i < query.columns.size(); ++i) columns.emplace(query.columns[i].name, i);
        reader = spell(spell, item) + "(";
        bool first = true;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (symbol(id).owner != item.symbol || symbol(id).kind != SymbolKind::Field) continue;
            const auto name = symbol(id).name;
            const auto it = columns.find(name);
            if (it == columns.end()) throw problem(result_span, "missing result column '" + name + "'");
            resolve(id);
            if (!first) reader += ", ";
            first = false;
            reader += read(it->second, substitute(symbol(id).type, args));
            columns.erase(it);
        }
        if (!columns.empty()) {
            const auto& extra = query.columns[columns.begin()->second];
            throw problem(extra.span, "unexpected result column '" + extra.name + "'");
        }
        reader += ")";
    } else if (!execute) {
        if (query.columns.size() != 1) throw problem(at, "a scalar result requires exactly one column");
        // For a scalar T?, both no row and a SQL NULL are absent. A
        // record's optionality never widens any of its individual fields.
        reader = read(0, optional ? output : item);
    }

    const std::string handle = source.type.name;
    std::string params = "source: QuerySql." + handle + ", pool: string, statement: string";
    invocation.operands.push_back(std::move(source));
    for (const auto& text : {std::cref(query.pool), std::cref(syntax.statement)}) {
        auto literal = node(IrOp::String, at, string_type);
        literal.text = text.get();
        invocation.operands.push_back(std::move(literal));
    }
    std::string arguments = "statement";
    if (list) {
        params += ", limit: int32";
        invocation.operands.push_back(value(*limit, context, &int32_type));
        arguments += ", limit";
    } else if (optional) arguments += ", 1";

    for (std::size_t i = 0; i < query.parameters.size(); ++i) {
        const auto& parameter = query.parameters[i];
        const auto& hole = expr.operands[count + i];
        const auto& type = parameter.type;
        if (type.empty()) throw problem(syntax.holes[i], "the parameter's type cannot be inferred offline");
        auto expected = type == "List<uint8>" ? collection_type(TypeKind::List, uint8_type) : primitive(type).value();
        const auto name = "p" + std::to_string(i);
        std::string bound = name;
        if (parameter.nullable) {
            expected = optional_type(expected, hole.span, context);
            bindings.emplace("QueryOptional", expected.symbol);
            const auto convert = type == "string" ? "text_value(item)" : type == "bool" ? "bool_value(item)" :
                                 type == "float64" ? "float_value(item)" : type == "List<uint8>" ? "bytes_value(item)" :
                                 "int_value(item as int64)";
            bound = "match (" + name + ") { QueryOptional.None => QuerySql.null_value(), "
                    "QueryOptional.Some(item) => QuerySql." + convert + ", }";
        } else if (type == "List<uint8>") bound = "QuerySql.bytes_value(" + name + ")";
        params += ", " + name + ": " + type + (parameter.nullable ? "?" : "");
        arguments += ", " + bound;
        try {
            invocation.operands.push_back(value(hole, context, &expected));
        } catch (const Diagnostic& error) {
            if (error.code() != "E0403") throw;
            // An opaque value would bind its representation (E0403), as it
            // would cross a wire schema or a route.
            refuse_opaque_crossing(value(hole, context).type, hole.span, "be a SQL parameter");
            throw problem(hole.span, "parameter $" + std::to_string(i + 1) + " requires " + describe(expected) +
                                     " (" + error.what() + ")");
        }
    }

    const auto result_name = "QueryResult<" + spell(spell, output) + ">";
    std::string body = "let read_query = func(" + params + ") -> " + result_name + " { "
        "if (source." + (handle == "Pool" ? "name" : "pool_name") + " != pool) { return " + result_name +
        ".Err(QueryErrors.Error.Custom(new QuerySql.SqlError(QuerySql.ErrorKind.InvalidInput, \"query\", "
        "\"SQL handle belongs to a different pool\"))); } ";
    if (execute) body += "return source.execute(" + arguments + ");";
    else if (!list && !optional) {
        body += "last row = source.query_one(" + arguments + ")?; return " + result_name + ".Ok(" + reader + ");";
    } else {
        body += "last rows = source.query_page(" + arguments + ")?; ";
        if (optional) body += "if (rows.size() == 0) { return " + result_name + ".Ok(nil); } "
            "last row = rows.get(0); return " + result_name + ".Ok(" + reader + ");";
        else {
            const auto element = spell(spell, item);
            body += "last items: List<" + element + "> = new; for (let i = 0; i < rows.size(); i += 1) { "
                "last row = rows.get(i); items.append(" + reader + "); } return " + result_name +
                ".Ok(QueryFrozen.copy_of_list<" + element + ">(items));";
        }
    }
    body += " };";
    auto tokens = lex(body, at.file);
    Context generated = context;
    generated.scopes.emplace_back();
    for (const auto& [name, id] : bindings) generated.scopes.back().emplace("$" + name, id);
    for (auto& token : tokens) {
        if (token.kind == TokenKind::Identifier && bindings.contains(token.text)) token.text = "$" + token.text;
        token.span = at;
    }
    auto parsed = parse(tokens);
    auto& declaration = generated_declarations_.emplace_back(std::move(*parsed.statements.front().declaration));
    auto closure = lambda(declaration, generated);
    // Initializers need a marker too. Their enclosing symbol can be a file
    // or class, so record the effect on the generated callable itself.
    if (query.writes && context.function == no_symbol) {
        const auto invoke = own_member(symbol(closure.symbol).owner, "$invoke");
        set_attribute(symbol(invoke), AttributeId::SqlWrite, attribute_span(at));
    }
    invocation.operands.insert(invocation.operands.begin(), std::move(closure));
    return invocation;
}
