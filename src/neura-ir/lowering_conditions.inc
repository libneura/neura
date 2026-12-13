// Runtime conditions are ordinary checked IR. Read the full declaration
// chain, including tags from a separately compiled contract. Bind names by
// parameter position so a provider cannot change their meaning.
void Lowering::lower_conditions(SymbolId id, std::vector<IrNode>* instructions) {
    if (symbol(id).attributes.empty() && symbol(id).overrides == no_symbol) return;
    struct Condition {
        Span at;
        SymbolId origin;
        std::string text;
        Expr expression;
    };
    std::vector<Condition> before, after;
    std::vector<SymbolId> chain;
    for (auto current = id; current != no_symbol; current = symbol(current).overrides) {
        if (current >= program_.symbols.size() || chain.size() >= program_.symbols.size())
            bad_law_type(symbol(id).span, "invalid condition inheritance chain");
        chain.push_back(current);
    }
    for (auto ancestor = chain.rbegin(); ancestor != chain.rend(); ++ancestor) {
        const auto& declaration = symbol(*ancestor);
        for (const auto* tag : find_attributes(declaration, AttributeId::Tag)) {
            const auto& items = tag->value.items;
            if (items.size() != 4) continue;
            const auto kind = static_cast<TagId>(items[0].integer);
            if (kind != TagId::Requires && kind != TagId::Ensures) continue;
            const auto at = items[3].span;
            if (items[2].items.size() != 1 || items[2].items[0].items.size() != 2)
                bad_law_type(at, "expected a contract condition");
            if (declaration.external || declaration.host_binding ||
                has_attribute(declaration, AttributeId::KernelBinding) || entries_[id].declaration->generator)
                bad_law_type(at, "a contract condition requires an ordinary Neura function");
            const auto& text = items[2].items[0].items[1].text;
            try {
                auto tokens = lex(text, at.file);
                // Escapes in a string literal need not have the length of the
                // decoded expression. Point diagnostics at the entire tag.
                for (auto& token : tokens) token.span = at;
                auto expression = parse_template_expression(tokens);
                (kind == TagId::Requires ? before : after).push_back({at, *ancestor, text, std::move(expression)});
            } catch (const Diagnostic& error) {
                bad_law_type(at, "invalid contract condition: " + std::string(error.what()));
            }
        }
    }
    if (before.empty() && after.empty()) return;
    const auto result_type = symbol(id).type;
    const auto guards = [&](const std::vector<Condition>& conditions, SymbolId output, std::vector<IrNode>& into) {
        for (const auto& condition : conditions) {
            auto ctx = context(id);
            ctx.function = id;
            auto& arguments = ctx.scopes.emplace_back();
            const auto& parameters = symbol(condition.origin).parameters;
            if (parameters.size() != symbol(id).parameters.size())
                bad_law_type(condition.at, "inherited condition has an incompatible signature");
            for (std::size_t i = 0; i < parameters.size(); ++i)
                arguments.emplace(symbol(parameters[i]).name, symbol(id).parameters[i]);
            if (output != no_symbol && !arguments.emplace("result", output).second)
                bad_law_type(condition.at, "a parameter named 'result' would shadow the .Ensures return value");
            const auto check_operand = [&](const auto& self, const Expr& expr) -> void {
                switch (expr.kind) {
                case ExprKind::Name:
                    if (!arguments.contains(expr.text))
                        bad_law_type(condition.at, "unknown contract input '" + expr.text + "'");
                    break;
                case ExprKind::Integer: case ExprKind::Boolean: case ExprKind::Float: case ExprKind::String:
                case ExprKind::Nil: case ExprKind::Unary: case ExprKind::Binary: case ExprKind::Conditional:
                case ExprKind::Cast: case ExprKind::Member: case ExprKind::Index:
                    break;
                default:
                    bad_law_type(condition.at, "a contract condition must be a read-only expression over its inputs");
                }
                for (const auto& operand : expr.operands) self(self, operand);
            };
            check_operand(check_operand, condition.expression);
            const auto& span = condition.at;
            auto guard = node(IrOp::Branch, span);
            auto test = value(condition.expression, ctx, &bool_type);
            const auto read_only = [&](const auto& self, const IrNode& input) -> void {
                if (input.op == IrOp::Call || input.op == IrOp::VirtualCall || input.op == IrOp::ExternalCall ||
                    input.op == IrOp::ValueEquals || input.op == IrOp::CallClosure || input.op == IrOp::ConformanceCall)
                    bad_law_type(span, "a contract condition cannot invoke user code");
                for (const auto* region : {&input.operands, &input.body, &input.alternative})
                    for (const auto& child : *region) self(self, child);
            };
            read_only(read_only, test);
            guard.operands.push_back(std::move(test));
            auto trap = node(IrOp::TrapMessage, span);
            auto message = node(IrOp::String, span, string_type);
            message.text = std::string(&conditions == &before ? ".Requires" : ".Ensures") + " failed in " +
                           qualified_law_name(program_, id) + ": " + condition.text;
            trap.operands.push_back(std::move(message));
            guard.alternative.push_back(std::move(trap));
            into.push_back(std::move(guard));
        }
    };
    std::vector<IrNode> entry;
    guards(before, no_symbol, entry);
    if (!after.empty()) {
        const auto result_slot = [&](const Span& span) {
            if (result_type.kind == TypeKind::Void) return no_symbol;
            const auto output = add(SymbolKind::Local, "$contract_result", span, id);
            symbol(output).type = result_type;
            symbol(output).constant = true;
            return output;
        };
        if (!instructions) {
            // Type-check the requirement even when no provider is present.
            guards(after, result_slot(after.front().at), entry);
            return;
        }
        const auto wrap_returns = [&](const auto& self, IrNode& instruction) -> void {
            for (auto* region : {&instruction.operands, &instruction.body, &instruction.alternative})
                for (auto& child : *region) self(self, child);
            if (instruction.op != IrOp::Return) return;
            auto block = node(IrOp::Block, instruction.span);
            const auto output = result_slot(instruction.span);
            if (output != no_symbol) {
                auto save = node(IrOp::Initialize, instruction.span);
                save.symbol = output;
                save.operands = std::move(instruction.operands);
                block.body.push_back(std::move(save));
                auto load = node(IrOp::Load, instruction.span, result_type);
                load.symbol = output;
                instruction.operands = {std::move(load)};
            }
            guards(after, output, block.body);
            block.body.push_back(std::move(instruction));
            instruction = std::move(block);
        };
        for (auto& instruction : *instructions) wrap_returns(wrap_returns, instruction);
        if (result_type.kind == TypeKind::Void && !always_returns(*instructions)) guards(after, no_symbol, *instructions);
    }
    if (instructions)
        instructions->insert(instructions->begin(), std::make_move_iterator(entry.begin()),
                             std::make_move_iterator(entry.end()));
}
