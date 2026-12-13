// Evaluation runs on typed operations. Keep the machine's private handles
// behind this boundary: only literal trees or fresh constructions escape.
IrNode Lowering::constant_node(const reference::Value& v, const IrType& type,
                               const reference::Heap& heap, const Span& at) {
    if (++materialized_ > build_.cells)
        throw Diagnostic(at, "compile-time result exceeds the heap cell budget").with_code("E1503");
    using Kind = reference::Value::Kind;
    const Nest nest(*this, at);
    auto result = node(IrOp::Integer, at, type);
    if (type.kind == TypeKind::Any) {
        if (!any_holdable(v.type)) throw Diagnostic(at, "invalid compile-time any").with_code("E1504");
        result.op = IrOp::AnyPack;
        result.operands.push_back(constant_node(v, v.type, heap, at));
        return result;
    }
    switch (v.kind) {
    case Kind::Bool:
        result.op = IrOp::Boolean;
        result.text = v.boolean ? "true" : "false";
        break;
    case Kind::Integer:
        result.text = (v.negative ? "-" : "") + std::to_string(v.magnitude);
        break;
    case Kind::Float: {
        // Preserve negative zero, infinities and NaN payloads exactly.
        result.op = IrOp::ReinterpretFloat;
        const auto encoding = float_bits_type(type);
        if (!encoding) throw Diagnostic(at, "expected a concrete floating-point type").with_code("E1504");
        auto bits = node(IrOp::Integer, at, *encoding);
        bits.text = std::to_string(v.magnitude);
        result.operands.push_back(std::move(bits));
        break;
    }
    case Kind::String:
        result.op = IrOp::String;
        result.text = v.text;
        break;
    case Kind::Variant: {
        result.op = has_enum_payload(program_, type.symbol) ? IrOp::EnumConstruct : IrOp::Reference;
        result.symbol = v.symbol;
        const auto fields = symbol(v.symbol).payload_types;
        for (std::size_t i = 0; i < v.payload.size(); ++i)
            result.operands.push_back(constant_node(v.payload[i], substitute(fields.at(i), enum_arguments(type)), heap, at));
        break;
    }
    case Kind::Reference: {
        if (v.handle >= heap.entries.size())
            throw Diagnostic(at, "invalid compile-time reference").with_code("E1504");
        if (!active_values_.insert(v.handle).second)
            throw Diagnostic(at, "a cyclic compile-time object cannot be materialized").with_code("E1504");
        struct Leave {
            std::set<std::size_t>& active;
            std::size_t handle;
            ~Leave() { active.erase(handle); }
        } leave{active_values_, v.handle};
        const auto& item = heap.entries[v.handle];
        if (collection(type) || type.kind == TypeKind::Tuple) {
            result.op = collection(type) ? IrOp::Collection : IrOp::Tuple;
            for (std::size_t i = 0; i < item.elements.size(); ++i)
                result.operands.push_back(constant_node(item.elements[i], type.arguments.at(collection(type) ? 0 : i), heap, at));
        } else if (type.kind == TypeKind::Record || (type.kind == TypeKind::Object &&
                   has_tag(symbol(type.symbol), TagId::Frozen))) {
            result.op = IrOp::Allocate;
            result.symbol = own_member(type.symbol, "init");
            const auto fields = record_fields(program_, type.symbol);
            const auto types = record_component_types(program_, type);
            for (std::size_t i = 0; i < fields.size(); ++i)
                result.operands.push_back(constant_node(item.fields.at(fields[i]), types[i], heap, at));
            if (type.kind == TypeKind::Object) return frozen_literal(type, std::move(result.operands.at(0)), at);
        } else if (type.kind == TypeKind::Object) {
            // This snapshot belongs only to the evaluator. It may be read
            // by another evaluation, but cannot be emitted as an allocation.
            result.op = IrOp::Reflect;
            result.text = "object";
            result.symbol = item.cls;
            const auto file = source_file(program_, item.cls);
            if (file != no_symbol && symbol(file).library_path == "std/reflect/internal/model.nra") {
                const auto& cls = symbol(item.cls).name;
                const auto index = own_member(item.cls, cls == "TypeDescriptor" ? "ordinal" : "owner");
                if (const auto owner = item.fields.find(index); owner != item.fields.end() &&
                    !owner->second.negative && owner->second.magnitude < descriptor_table_.types.size())
                    result.type_arguments.push_back(descriptor_table_.types[owner->second.magnitude]);
            }
            for (const auto& [field, value] : item.fields) {
                auto slot = node(IrOp::Initialize, at);
                slot.symbol = field;
                slot.operands.push_back(constant_node(value, symbol(field).type, heap, at));
                result.body.push_back(std::move(slot));
            }
        } else {
            throw Diagnostic(at, "a value of type " + describe(type) + " cannot cross to run time").with_code("E1504");
        }
        break;
    }
    default:
        throw Diagnostic(at, "this compile-time value cannot cross to run time").with_code("E1504");
    }
    return result;
}

// A forward call may reach a body not yet visited in file order. Finish
// lowering the reachable bodies before the evaluator indexes the program.
void Lowering::prepare_evaluation(const IrNode& op, std::set<SymbolId>& seen, bool direct) {
    if (op.op == IrOp::Call || op.op == IrOp::VirtualCall || op.op == IrOp::ExternalCall ||
        op.op == IrOp::Allocate || op.op == IrOp::BaseInitialize) {
        const auto id = op.symbol;
        if (id != no_symbol) {
            const auto file = source_file(program_, id);
            if (file != no_symbol && symbol(file).library_path == "std/comptime.nra") {
                for (const auto& child : op.operands) prepare_evaluation(child, seen, direct);
                return;
            }
            if (file != no_symbol && symbol(file).library_path == "std/reflect/type/type-descriptor.nra") {
                // of_info returns an optional descriptor. Its payload
                // uses the same constructor and ordinal universe as of.
                auto descriptor = symbol(id).type;
                if (const auto* payload = optional_payload(descriptor)) descriptor = *payload;
                if (descriptor.kind == TypeKind::Object) {
                    const auto init = own_member(descriptor.symbol, "init");
                    descriptor_table_.constructor = init;
                    auto build = node(IrOp::Allocate, op.span, descriptor);
                    build.symbol = init;
                    if (!seen.contains(init)) prepare_evaluation(build, seen, false);
                }
            }
            if (direct && op.op != IrOp::Allocate && !has_tag(symbol(id), TagId::Pure) &&
                !descriptor_operation(program_, id) && !compile_only_.contains(id))
                throw Diagnostic(op.span, "compile-time call to '" + symbol(id).name + "' requires .Pure or comptime")
                    .with_code("E1501");
            if (seen.insert(id).second) {
                if (entries_[id].declaration) lower_declaration(id);
                const auto body = std::ranges::find(program_.bodies, id, &IrBody::owner);
                if (body != program_.bodies.end()) {
                    // Recursive lowering can reallocate program_.bodies.
                    const auto instructions = body->instructions;
                    const bool check_calls = compile_only_.contains(id) && file != no_symbol &&
                                             symbol(file).library_path.empty();
                    for (const auto& child : instructions) prepare_evaluation(child, seen, check_calls);
                }
            }
        }
    }
    for (const auto* region : {&op.operands, &op.body, &op.alternative})
        for (const auto& child : *region) prepare_evaluation(child, seen, direct);
}

namespace {

// The lowered size of unrolled `comptime for` copies in one build, counted
// in statements and expressions of the copied bodies (E1503). It bounds the
// compiler's memory whatever the host has.
constexpr std::size_t max_unrolled_size = 100'000;

std::size_t syntax_size(const Expr& e);
std::size_t syntax_size(const std::vector<Statement>& list);

std::size_t syntax_size(const MatchArm& arm) {
    return (arm.guard ? syntax_size(*arm.guard) : 0) + (arm.value ? syntax_size(*arm.value) : 0) +
           syntax_size(arm.body);
}

std::size_t syntax_size(const Expr& e) {
    std::size_t size = 1;
    for (const auto& child : e.operands) size += syntax_size(child);
    if (e.projection) size += syntax_size(*e.projection);
    if (e.match) {
        for (const auto& subject : e.match->expressions) size += syntax_size(subject);
        for (const auto& arm : e.match->arms) size += syntax_size(arm);
    }
    if (e.lambda) size += syntax_size(e.lambda->body);
    return size;
}

std::size_t syntax_size(const std::vector<Statement>& list) {
    std::size_t size = 0;
    for (const auto& stmt : list) {
        size += 1 + syntax_size(stmt.initializer) + syntax_size(stmt.body) + syntax_size(stmt.step) +
                syntax_size(stmt.alternative);
        for (const auto& expr : stmt.expressions) size += syntax_size(expr);
        for (const auto& arm : stmt.arms) size += syntax_size(arm);
        if (stmt.declaration) {
            if (stmt.declaration->initializer) size += syntax_size(*stmt.declaration->initializer);
            size += syntax_size(stmt.declaration->body);
        }
    }
    return size;
}

// The text NVM gives a program trap (src/nvm/machine.cpp, reason_text), so
// a compile-time trap carries the message the run-time trap does.
std::string trap_text(std::uint32_t reason) {
    switch (reason) {
    case 1: return "source arithmetic failure (trap reason 1)";
    case 2: return "source bounds failure (trap reason 2)";
    case 3: return "explicit program failure (trap reason 3)";
    case 4: return "invalid dispatch (trap reason 4)";
    case 5: return "collection modified during iteration (trap reason 5)";
    case 8: return "absent optional value (trap reason 8)";
    default: return {};
    }
}

} // namespace

// Embedding is evaluated only outside generic code and functions with
// comptime parameters (Comptime.md, Std.Comptime), at any depth of calls.
bool Lowering::in_specialization(const Context& ctx) const {
    if (ctx.dependent) return true;
    for (auto id = ctx.function != no_symbol ? ctx.function : ctx.owner; id != no_symbol; id = symbol(id).owner) {
        const auto& item = symbol(id);
        if (instances_.contains(id) || abstract_.contains(id)) return true;
        if (item.kind == SymbolKind::Function && !item.generics.empty()) return true;
        if (item.kind == SymbolKind::File) break;
    }
    return false;
}

std::optional<Span> Lowering::const_keyword(SymbolId id) const {
    if (const auto found = const_spans_.find(id); found != const_spans_.end()) return found->second;
    // An exported or static binding: the first `const` word of its
    // declaration, after `export` and `static`.
    const auto& at = symbol(id).span;
    const auto source = SourceMap::global().find(at.file);
    if (!source || at.file.empty()) return std::nullopt;
    const auto text = source->text().substr(at.offset, at.length);
    for (std::size_t i = text.find("const"); i != std::string_view::npos; i = text.find("const", i + 1)) {
        const bool start = i == 0 || !(std::isalnum(static_cast<unsigned char>(text[i - 1])) || text[i - 1] == '_');
        const bool end = i + 5 >= text.size() ||
                         !(std::isalnum(static_cast<unsigned char>(text[i + 5])) || text[i + 5] == '_');
        if (!start || !end) continue;
        // `static` may not modify comptime (E0274), and a comptime member
        // is the class's own: the fix replaces `static const` as one word.
        auto first = i;
        if (const auto before = text.substr(0, i); before.ends_with(' ')) {
            const auto word = before.find_last_not_of(" \t");
            if (word != std::string_view::npos && word + 1 >= 6 && before.substr(word - 5, 6) == "static" &&
                (word < 6 || !(std::isalnum(static_cast<unsigned char>(before[word - 6])) || before[word - 6] == '_')) &&
                before.substr(word + 1).find('\n') == std::string_view::npos)
                first = word - 5;
        }
        const auto length = i + 5 - first;
        i = first;
        Span keyword = at;
        keyword.offset = at.offset + static_cast<unsigned>(i);
        keyword.length = static_cast<unsigned>(length);
        keyword.column = at.column;
        // Columns count bytes on the line of the keyword.
        const auto before = text.substr(0, i);
        const auto newline = before.rfind('\n');
        if (newline == std::string_view::npos) keyword.column = at.column + static_cast<unsigned>(i);
        else {
            keyword.line = at.line + static_cast<unsigned>(std::count(before.begin(), before.end(), '\n'));
            keyword.column = static_cast<unsigned>(i - newline);
        }
        return keyword;
    }
    return std::nullopt;
}

// E1500's fix applies when the binding's initializer is itself a
// compile-time expression: it evaluates with only compile-time inputs.
bool Lowering::compile_time_initializer(SymbolId id) {
    if (id >= entries_.size() || !entries_[id].declaration || !trial_bindings_.insert(id).second) return false;
    struct Leave {
        std::set<SymbolId>& trial;
        SymbolId id;
        ~Leave() { trial.erase(id); }
    } leave{trial_bindings_, id};
    const auto& decl = *entries_[id].declaration;
    if (!decl.constant || decl.comptime || decl.last || !decl.initializer || decl.kind != DeclKind::Binding)
        return false;
    SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
    try {
        auto ctx = context(symbol(id).owner);
        const auto expected = decl.type ? std::optional{type(*decl.type, ctx)} : std::nullopt;
        evaluate(*decl.initializer, ctx, expected ? &*expected : nullptr);
        return true;
    } catch (const Diagnostic&) {
        return false;
    }
}

IrNode Lowering::fold(IrNode input, const Span& at, bool discard, const std::vector<Names>* arms, bool specializing) {
    std::set<SymbolId> seen;
    prepare_evaluation(input, seen, true);
    reference::Limits limits;
    limits.budget = build_.steps;
    limits.cells = build_.cells;
    limits.constants = &constants_;
    limits.context = at;
    limits.descriptor = [&](const IrType* subject, int ordinal, const Span& site) {
        return descriptor_node(subject, ordinal, site);
    };
    limits.type_info = [&](const IrType& t, const IrNode& operation) {
        if (descriptor_table_.constructor != no_symbol && t.kind != TypeKind::Any &&
            t.kind != TypeKind::Void && t.kind != TypeKind::Callable && !is_primitive_reference(t))
            describe_static_type(program_, descriptor_table_, t, operation.span);
        const auto info = static_descriptor(program_, t);
        auto parts = node(IrOp::Tuple, operation.span, operation.type);
        auto kind = node(IrOp::Integer, operation.span, int32_type);
        kind.text = std::to_string(info.kind);
        auto name = node(IrOp::String, operation.span, string_type);
        name.text = info.name;
        auto qualified = node(IrOp::String, operation.span, string_type);
        qualified.text = info.qualified;
        parts.operands = {std::move(kind), std::move(name), std::move(qualified)};
        return parts;
    };
    limits.embed = [&, specializing](SymbolId id, const std::string& argument, const Span& site) {
        // Through any chain of compile-time helpers: a specialization
        // reads the importer's build, so it never embeds a file.
        if (specializing)
            throw Diagnostic(at, "embedding is not allowed inside a specialization").with_code("E1507")
                .label(site, "embedding requested here")
                .note("embed the file in a comptime binding outside generic code and pass its value in");
        return embedded_file(id, argument, site);
    };
    limits.depth = 1024;
    std::map<SymbolId, reference::Value> bindings;
    if (arms) limits.bindings = &bindings;
    reference::Evaluator evaluator(program_, limits);
    auto outcome = evaluator.evaluate(input);
    if (outcome.status != reference::Status::Returned || !outcome.result) {
        const bool binding = outcome.binding != no_symbol;
        if (binding && abstract_inputs_.contains(outcome.binding)) ++dependent_failures_;
        auto reason = outcome.reason;
        // A trap reads as the run-time trap does, then the evaluator's
        // detail when it adds one.
        if (outcome.status == reference::Status::Trapped && !trap_text(outcome.trap_reason).empty())
            reason = trap_text(outcome.trap_reason) + (reason.empty() ? "" : ": " + reason);
        auto error = Diagnostic(binding ? outcome.location : at, "compile-time evaluation failed: " + reason)
            .with_code("E1502");
        if (outcome.status == reference::Status::Unsupported && !binding) {
            error = Diagnostic(at, "invalid compile-time operation: " + reason).with_code("E1501");
        }
        if (binding) error.with_code("E1500");
        if (outcome.status == reference::Status::LimitReached) error.with_code("E1503");
        if (binding && trial_bindings_.empty()) {
            if (constant_candidates_.contains(outcome.binding) || compile_time_initializer(outcome.binding)) {
                if (const auto keyword = const_keyword(outcome.binding))
                    error.suggest("declare this binding comptime", *keyword, "comptime",
                                  Applicability::MachineApplicable);
            }
        }
        if (!outcome.location.file.empty()) error.label(outcome.location, "evaluation stopped here");
        // A deep stack keeps its outermost and innermost frames.
        constexpr std::size_t kept = 4;
        const auto& stack = outcome.stack;
        for (std::size_t i = 0; i < stack.size(); ++i) {
            if (stack.size() > 2 * kept + 1 && i == kept) {
                error.note(std::to_string(stack.size() - 2 * kept) + " more frames of the evaluation stack are "
                           "not shown");
                i = stack.size() - kept - 1;
                continue;
            }
            error.label(stack[i].second, "while evaluating " + symbol(stack[i].first).name);
        }
        error.note("evaluation started here at " + at.file + ":" + std::to_string(at.line));
        throw error;
    }
    if (discard) return node(IrOp::Block, at);
    if (outcome.result->kind == reference::Value::Kind::Integer && type_functions_.contains(outcome.result->symbol)) {
        const auto& table = find_attribute(symbol(outcome.result->symbol), AttributeId::ComptimeTypes)->value.items;
        const auto index = outcome.result->magnitude;
        if (index >= table.size()) throw Diagnostic(at, "expected a type value").with_code("E1504");
        auto result = node(IrOp::Reflect, at);
        result.text = "type-result";
        result.type_arguments.push_back(table[index].type);
        return result;
    }
    materialized_ = 0;
    if (arms) {
        const auto selected = outcome.result->magnitude;
        for (const auto& [name, local] : arms->at(selected)) {
            const auto found = bindings.find(local);
            if (found == bindings.end())
                throw Diagnostic(at, "missing comptime match binding '" + name + "'").with_code("E1501");
            constants_[local] = constant_node(found->second, symbol(local).type, evaluator.heap(), at);
        }
    }
    return constant_node(*outcome.result, input.type, evaluator.heap(), at);
}

IrNode Lowering::evaluate(const Expr& expr, Context ctx, const IrType* expected, bool discard) {
    const Nest nest(*this, expr.span);
    ctx.evaluating = true;
    if (discard && expr.kind == ExprKind::Call && expr.operands.front().kind == ExprKind::Name &&
        expr.operands.front().text == "trap_with_message" && find("trap_with_message", ctx, expr.span) == no_symbol) {
        if (expr.operands.size() != 2 || !expr.type_arguments.empty())
            throw Diagnostic(expr.span, "trap_with_message requires one string argument").with_code("E0407");
        auto trap = node(IrOp::TrapMessage, expr.span);
        trap.operands.push_back(value(expr.operands[1], ctx, &string_type));
        if (ctx.untaken) return node(IrOp::Block, expr.span);
        return fold(std::move(trap), expr.span, true, nullptr, in_specialization(ctx));
    }
    if (ctx.abstract && depends(expr, ctx))
        dependent_use(expr.span, "this compile-time expression depends on a template parameter");
    auto input = discard ? expression(expr, ctx) : value(expr, ctx, expected);
    if (ctx.untaken || input.op == IrOp::Reflect) return input;
    return fold(std::move(input), expr.span, discard, nullptr, in_specialization(ctx));
}

// Local bindings and prefixed expressions have no storage declaration.
// Hoist their frozen results before the declaring file's first initializer.
IrNode Lowering::share_constant(IrNode value, const Context& ctx, const Span& at, SymbolId binding) {
    auto result = node(IrOp::Load, at, value.type);
    if (binding != no_symbol && symbol(binding).kind == SymbolKind::Global) {
        result.symbol = binding;
        return result;
    }
    if (binding != no_symbol && shared_constants_.contains(binding)) {
        result.symbol = shared_constants_.at(binding);
        return result;
    }
    const auto file = source_file(program_, ctx.owner);
    if (file == no_symbol || ctx.untaken) return value;
    auto id = add(SymbolKind::Global, "$constant_" + std::to_string(entries_.size()), at, file);
    symbol(id).type = value.type;
    symbol(id).constant = true;
    if (binding != no_symbol) shared_constants_[binding] = id;
    constants_[id] = value;
    auto init = node(IrOp::Initialize, at);
    init.symbol = id;
    init.operands.push_back(std::move(value));
    template_constants_[file].push_back(std::move(init));
    result.symbol = id;
    return result;
}

void Lowering::constant_binding(SymbolId id, const Declaration& decl, Context ctx) {
    if (!decl.initializer)
        throw Diagnostic(decl.span, "a comptime binding requires an initializer").with_code("E1500");
    if (decl.comptime_statement) {
        evaluate(*decl.initializer, ctx, nullptr, true);
        symbol(id).type = bool_type;
        return;
    }
    ctx.evaluating = true;
    if (!decl.type || decl.type->name == "type") {
        if (auto alias = meta_type(*decl.initializer, ctx)) {
            symbol(id).kind = SymbolKind::Alias;
            symbol(id).type = *alias;
            return;
        }
    }
    const auto expected = decl.type ? std::optional{type(*decl.type, ctx)} : std::nullopt;
    auto constant = evaluate(*decl.initializer, ctx, expected ? &*expected : nullptr);
    symbol(id).type = constant.type;
    if (constant.op == IrOp::Reflect || contains_snapshot(constant)) {
        if (symbol(id).kind == SymbolKind::Global) save_snapshot(id, constant);
        constants_[id] = std::move(constant);
        return;
    }
    if ((constant.type.kind == TypeKind::Object || table_type(constant.type)) && symbol(id).kind == SymbolKind::Global)
        entries_[id].initializer = constant;
    if (symbol(id).kind == SymbolKind::Global) {
        const auto fn = add(SymbolKind::Function, "$comptime_" + decl.name, decl.span, symbol(id).owner);
        symbol(fn).type = constant.type;
        symbol(fn).constant = symbol(fn).has_body = true;
        auto ret = node(IrOp::Return, decl.span);
        ret.operands.push_back(constant);
        program_.bodies.push_back({fn, {std::move(ret)}});
        set_attribute(symbol(id), AttributeId::ComptimeValue, attribute_symbol(fn));
    }
    constants_[id] = std::move(constant);
}

// Resolve bare names even when parameter-dependent code cannot be typed
// yet. Bindings in a skipped branch never become program symbols.
void Lowering::check_names(const TypeSyntax& t, Context& ctx, const BoundNames& bound) {
    const Nest nest(*this, t.span);
    const auto root = t.name.substr(0, t.name.find('.'));
    if (!root.empty() && !root.starts_with('[') && !t.value_argument && root != "type" && root != "table" &&
        root != "class" && root != "List" && !primitive(root) && !bound.contains(root) &&
        find(root, ctx, t.span) == no_symbol)
        throw Diagnostic(t.span, "unknown name '" + root + "'").with_code("E0304");
    if (t.value_argument) check_names(*t.value_argument, ctx, bound);
    for (const auto& arg : t.arguments) check_names(arg, ctx, bound);
    for (const auto& length : t.lengths) if (length) check_names(*length, ctx, bound);
}

void Lowering::check_names(const Expr& e, Context& ctx, const BoundNames& bound) {
    const Nest nest(*this, e.span);
    if (e.kind == ExprKind::Name && e.text != "_" && e.text != "instance" && e.text != "super" &&
        e.text != "trap_with_message" &&
        !bound.contains(e.text) && !primitive(e.text) && find(e.text, ctx, e.span) == no_symbol)
        throw Diagnostic(e.span, "unknown name '" + e.text + "'").with_code("E0304");
    if (e.type) check_names(*e.type, ctx, bound);
    for (const auto& arg : e.type_arguments) check_names(arg, ctx, bound);
    for (const auto& child : e.operands) check_names(child, ctx, bound);
    if (e.projection) check_names(*e.projection, ctx, bound);
    if (e.match) {
        for (const auto& subject : e.match->expressions) check_names(subject, ctx, bound);
        for (const auto& arm : e.match->arms) check_arm_names(arm, ctx, bound);
    }
    if (e.lambda) {
        auto scope = bound;
        for (const auto& p : e.lambda->parameters) scope.insert(p.name);
        check_names(e.lambda->body, ctx, std::move(scope));
    }
}

void Lowering::check_arm_names(const MatchArm& arm, Context& ctx, BoundNames names) {
    for (const auto& b : arm.bindings) names.insert(b.text);
    if (arm.guard) check_names(*arm.guard, ctx, names);
    if (arm.value) check_names(*arm.value, ctx, names);
    check_names(arm.body, ctx, std::move(names));
}

void Lowering::check_names(const std::vector<Statement>& list, Context& ctx, BoundNames names) {
    for (const auto& stmt : list) check_statement_names(stmt, ctx, names);
}

void Lowering::check_statement_names(const Statement& stmt, Context& ctx, BoundNames& names) {
    {
        const Nest nest(*this, stmt.span);
        auto inner = names;
        check_names(stmt.initializer, ctx, inner);
        for (const auto& init : stmt.initializer) if (init.declaration) inner.insert(init.declaration->name);
        for (const auto& expr : stmt.expressions) check_names(expr, ctx, inner);
        if (stmt.declaration) {
            const auto& d = *stmt.declaration;
            auto local = inner;
            for (const auto& p : d.generics) local.insert(p.name);
            for (const auto& p : d.parameters) local.insert(p.name);
            if (d.type) check_names(*d.type, ctx, local);
            if (d.kind == DeclKind::Function) {
                local.insert(d.name);
                check_names(d.body, ctx, std::move(local));
            }
            if (d.initializer) check_names(*d.initializer, ctx, inner);
            inner.insert(d.name);
            if (stmt.kind == StmtKind::Binding) names.insert(d.name);
        }
        for (const auto& b : stmt.bindings) {
            inner.insert(b.text);
            if (stmt.kind == StmtKind::Destructure) names.insert(b.text);
        }
        check_names(stmt.body, ctx, inner);
        check_names(stmt.step, ctx, inner);
        check_names(stmt.alternative, ctx, inner);
        for (const auto& arm : stmt.arms) check_arm_names(arm, ctx, inner);
    }
}

void Lowering::check_type_result(const Expr& expr, Context& ctx) {
    if (expr.kind == ExprKind::Conditional) {
        check_type_result(expr.operands[1], ctx);
        check_type_result(expr.operands[2], ctx);
        return;
    }
    if (expr.kind == ExprKind::Match && expr.match) {
        for (const auto& arm : expr.match->arms) check_type_result(*arm.value, ctx);
        return;
    }
    if (expr.kind != ExprKind::Call && meta_type(expr, ctx)) return;
    if (expr.kind == ExprKind::Call) {
        const auto& name = expr.operands.front();
        auto fn = no_symbol;
        if (name.kind == ExprKind::Name) fn = find(name.text, ctx, expr.span);
        else if (name.kind == ExprKind::Member && !name.projection) fn = select(name, ctx, true).symbol;
        if (fn != no_symbol) {
            resolve(fn);
            if (type_functions_.contains(fn)) return;
        }
    }
    throw Diagnostic(expr.span, "expected a type value").with_code("E1504");
}

bool Lowering::depends(const Expr& expr, Context& ctx) {
    if (!ctx.dependent) return false;
    const auto parameter = [&](const std::string& name) {
        const auto id = find(name, ctx, expr.span);
        if (id == no_symbol) return false;
        if (abstract_inputs_.contains(id) || (ctx.abstract && abstract_names_.contains(name))) return true;
        return instances_.contains(symbol(id).owner) &&
               (constants_.contains(id) || symbol(id).kind == SymbolKind::Alias ||
                (symbol(id).kind == SymbolKind::TypeParameter && abstract_.contains(symbol(id).owner)));
    };
    const auto nested = [&](auto&& self, const TypeSyntax& t) -> bool {
        if (parameter(t.name) || (t.value_argument && depends(*t.value_argument, ctx))) return true;
        for (const auto& l : t.lengths) if (l && depends(*l, ctx)) return true;
        for (const auto& arg : t.arguments) if (self(self, arg)) return true;
        return false;
    };
    if (expr.kind == ExprKind::Name && parameter(expr.text)) return true;
    if (expr.type && nested(nested, *expr.type)) return true;
    if (expr.projection && depends(*expr.projection, ctx)) return true;
    for (const auto& arg : expr.type_arguments) if (nested(nested, arg)) return true;
    if (expr.match) {
        if (depends(expr.match->expressions.front(), ctx)) return true;
        for (const auto& arm : expr.match->arms)
            if ((arm.guard && depends(*arm.guard, ctx)) || (arm.value && depends(*arm.value, ctx))) return true;
    }
    return std::ranges::any_of(expr.operands, [&](const Expr& child) { return depends(child, ctx); });
}

IrNode Lowering::compile_statement(const Statement& stmt, Context& ctx) {
    auto result = node(IrOp::Block, stmt.span);
    if (ctx.abstract && !stmt.expressions.empty() && depends(stmt.expressions.front(), ctx))
        dependent_use(stmt.span, "this comptime statement depends on a template parameter");
    if (stmt.kind == StmtKind::Expression) {
        evaluate(stmt.expressions.at(0), ctx, nullptr, true);
    } else if (stmt.kind == StmtKind::If) {
        if (!stmt.initializer.empty() || !stmt.bindings.empty())
            throw Diagnostic(stmt.span, "comptime if requires a bool expression").with_code("E1501");
        const auto test = evaluate(stmt.expressions.front(), ctx, &bool_type);
        const bool yes = test.text == "true";
        if (!ctx.untaken) decisions_[ctx.function][&stmt].push_back(yes);
        if (depends(stmt.expressions.front(), ctx)) {
            check_names(yes ? stmt.alternative : stmt.body, ctx, {});
        } else {
            auto check = ctx;
            check.untaken = true;
            body(yes ? stmt.alternative : stmt.body, check);
        }
        result.body = body(yes ? stmt.body : stmt.alternative, ctx);
    } else if (stmt.kind == StmtKind::Match) {
        return compile_match(stmt, ctx, false, nullptr);
    } else if (stmt.kind == StmtKind::ForEach) {
        const auto items = evaluate(stmt.expressions.front(), ctx);
        if (!collection(items.type) || table_type(items.type))
            throw Diagnostic(items.span, "comptime for requires a range, array or list").with_code("E1501");
        const auto& decl = *stmt.declaration;
        if (ctx.untaken) {
            check_names(stmt.body, ctx, {decl.name});
            return result;
        }
        if (decl.type) require_type(items.type.arguments.front(), type(*decl.type, ctx), decl.span);
        if (!ctx.untaken) decisions_[ctx.function][&stmt].push_back(items.operands.size());
        if (items.operands.empty()) {
            check_names(stmt.body, ctx, {decl.name});
            const auto check_control = [](auto&& self, const std::vector<Statement>& list) -> void {
                for (const auto& s : list) {
                    if (s.kind == StmtKind::Break || s.kind == StmtKind::Continue)
                        throw Diagnostic(s.span, "break and continue cannot target a comptime for").with_code("E1501");
                    if (s.kind == StmtKind::For || s.kind == StmtKind::ForEach || s.kind == StmtKind::While ||
                        s.kind == StmtKind::Do) continue;
                    self(self, s.body);
                    self(self, s.alternative);
                    for (const auto& arm : s.arms) self(self, arm.body);
                }
            };
            check_control(check_control, stmt.body);
        }
        // Each copy is lowered code, so the copies are charged by their
        // size against a fixed budget, whatever the host's memory.
        const auto size = syntax_size(stmt.body);
        for (const auto& item : items.operands) {
            if (++copies_ > build_.steps)
                throw Diagnostic(stmt.span, "comptime for step budget exhausted").with_code("E1503");
            unrolled_ += size;
            if (unrolled_ > max_unrolled_size)
                throw Diagnostic(stmt.span, "comptime for unrolls more than " + std::to_string(max_unrolled_size) +
                                            " statements and expressions in this build").with_code("E1503")
                    .note("each copy of the body counts its statements and expressions");
            auto iteration = ctx;
            iteration.unroll_depth = ctx.loops;
            const auto id = add(SymbolKind::Local, decl.name, decl.span, ctx.owner);
            symbol(id).type = item.type;
            symbol(id).constant = true;
            constants_[id] = item;
            iteration.scopes.push_back({{decl.name, id}});
            auto block = node(IrOp::Block, stmt.span);
            block.body = body(stmt.body, iteration);
            result.body.push_back(std::move(block));
        }
    } else {
        throw Diagnostic(stmt.span, "comptime for requires 'let name in collection'").with_code("E1501");
    }
    return result;
}

// Dispatch through ordinary match lowering. Its pattern checks, guards,
// exhaustiveness and order are shared with run-time matches.
IrNode Lowering::compile_match(const Statement& stmt, Context& ctx, bool produces, const IrType* expected,
                               bool selecting_type) {
    const auto arm_value = [&](const Expr& expr, Context& scope, const IrType* wanted) {
        if (!selecting_type) return value(expr, scope, wanted);
        auto result = node(IrOp::Reflect, expr.span);
        result.text = "type-result";
        if (scope.untaken) check_type_result(expr, scope);
        else if (auto type = meta_type(expr, scope)) result.type_arguments.push_back(*type);
        else throw Diagnostic(expr.span, "expected a type value").with_code("E1504");
        return result;
    };
    const bool dependent = depends(stmt.expressions.front(), ctx) ||
        std::ranges::any_of(stmt.arms, [&](const auto& arm) { return arm.guard && depends(*arm.guard, ctx); });
    if (auto subject = meta_type(stmt.expressions.front(), ctx)) {
        std::map<const MatchArm*, Names> scopes;
        const MatchArm* chosen = nullptr;
        bool fallback = false;
        std::set<std::string> covered;
        for (const auto& arm : stmt.arms) {
            if (fallback || !arm.pattern)
                throw Diagnostic(arm.span, "invalid or unreachable type pattern").with_code("E0412");
            bool matches = true;
            if (arm.pattern->kind == PatternSyntax::Kind::Wildcard) {
                fallback = !arm.guard;
            } else {
                const auto pattern_type = [&](auto&& self, const PatternSyntax& pattern) -> IrType {
                    if (pattern.kind == PatternSyntax::Kind::Tuple) {
                        IrType tuple{TypeKind::Tuple, {}, no_symbol, {}};
                        for (const auto& part : pattern.elements) tuple.arguments.push_back(self(self, part));
                        return tuple;
                    }
                    TypeSyntax syntax{};
                    syntax.span = pattern.span;
                    syntax.name = pattern.name;
                    if (pattern.type) syntax = *pattern.type;
                    if (syntax.name.empty() || pattern.payload)
                        throw Diagnostic(pattern.span, "expected a type pattern").with_code("E0412");
                    return type(syntax, ctx);
                };
                const auto candidate = pattern_type(pattern_type, *arm.pattern);
                if (arm.pattern->kind == PatternSyntax::Kind::Binding && arm.pattern->type) {
                    const auto alias = add(SymbolKind::Alias, arm.pattern->name, arm.pattern->span, ctx.owner);
                    symbol(alias).type = candidate;
                    scopes[&arm].emplace(arm.pattern->name, alias);
                }
                const auto key = type_identity(candidate);
                if (covered.contains(key))
                    throw Diagnostic(arm.span, "duplicate type pattern").with_code("E0412");
                if (!arm.guard) covered.insert(key);
                matches = *subject == candidate;
            }
            if (chosen || !matches) continue;
            auto guard = ctx;
            guard.scopes.push_back(scopes[&arm]);
            if (!arm.guard || evaluate(*arm.guard, guard, &bool_type).text == "true" || ctx.untaken) chosen = &arm;
        }
        if (!chosen) throw Diagnostic(stmt.span, "no matching arm for " + describe(*subject)).with_code("E0412");
        for (const auto& arm : stmt.arms) {
            if (&arm == chosen) continue;
            if (dependent) {
                check_arm_names(arm, ctx, {});
            } else {
                auto other = ctx;
                other.untaken = true;
                other.scopes.push_back(scopes[&arm]);
                if (arm.guard) evaluate(*arm.guard, other, &bool_type);
                if (produces) arm_value(*arm.value, other, expected);
                else body(arm.body, other);
            }
        }
        auto selected = ctx;
        selected.scopes.push_back(std::move(scopes[chosen]));
        if (produces) return arm_value(*chosen->value, selected, expected);
        if (!ctx.untaken) decisions_[ctx.function][&stmt].push_back(chosen - stmt.arms.data());
        auto result = node(IrOp::Block, stmt.span);
        result.body = body(chosen->body, selected);
        return result;
    }
    Statement dispatch{};
    dispatch.kind = StmtKind::Match;
    dispatch.span = stmt.span;
    dispatch.expressions = stmt.expressions;
    for (const auto& arm : stmt.arms) {
        MatchArm a{};
        a.span = arm.span;
        a.pattern = arm.pattern;
        a.variant = arm.variant;
        a.general = arm.general;
        a.named = arm.named;
        a.fields = arm.fields;
        a.guard = arm.guard;
        a.bindings = arm.bindings;
        a.value.emplace();
        a.value->kind = ExprKind::Integer;
        a.value->span = arm.span;
        a.value->text = std::to_string(dispatch.arms.size());
        dispatch.arms.push_back(std::move(a));
    }
    auto test = ctx;
    test.evaluating = true;
    std::vector<Names> scopes;
    auto selector = general_match(dispatch, test, true, &int32_type, false, ValueUse::Ordinary, {}, &scopes);
    if (ctx.untaken) {
        // Check pattern scopes and arm types without executing even the
        // selector. Its subject and guards may trap or emit diagnostics.
        auto result = node(IrOp::Block, stmt.span);
        for (std::size_t i = 0; i < stmt.arms.size(); ++i) {
            auto other = ctx;
            other.scopes.push_back(std::move(scopes[i]));
            const auto& arm = stmt.arms[i];
            if (produces) {
                auto checked = arm_value(*arm.value, other, i ? &result.type : expected);
                if (!i) result = std::move(checked);
            } else {
                body(arm.body, other);
            }
        }
        return result;
    }
    // Reuse the actual pattern locals, including a nested or reordered
    // payload. This also evaluates a subject and its guards exactly once.
    const auto choice = fold(std::move(selector), stmt.span, false, &scopes, in_specialization(ctx));
    const auto index = std::stoull(choice.text);
    if (!produces && !ctx.untaken) decisions_[ctx.function][&stmt].push_back(index);
    const auto& arm = stmt.arms.at(index);
    for (std::size_t i = 0; i < stmt.arms.size(); ++i) {
        if (i == index) continue;
        const auto& skipped = stmt.arms[i];
        if (dependent) {
            check_arm_names(skipped, ctx, {});
        } else {
            auto other = ctx;
            other.untaken = true;
            other.scopes.push_back(std::move(scopes[i]));
            if (produces) arm_value(*skipped.value, other, expected);
            else body(skipped.body, other);
        }
    }
    auto selected = ctx;
    selected.scopes.push_back(std::move(scopes[index]));
    if (produces) return arm_value(*arm.value, selected, expected);
    auto result = node(IrOp::Block, stmt.span);
    result.body = body(arm.body, selected);
    return result;
}

IrNode Lowering::project(const Expr& expr, Context& ctx) {
    auto position = evaluate(*expr.projection, ctx);
    if (position.op == IrOp::Reflect && position.text == "object" && !position.type_arguments.empty() &&
        symbol(position.symbol).name == "FieldInfo") {
        const auto& subject = position.type_arguments.front();
        const auto fields = static_descriptor(program_, subject).fields;
        auto index = fields.size();
        std::string name;
        for (const auto& slot : position.body) {
            const auto& value = slot.operands.front().text;
            if (symbol(slot.symbol).name == "index" && !value.starts_with('-')) index = std::stoull(value);
            if (symbol(slot.symbol).name == "name") name = value;
        }
        if (index >= fields.size() || symbol(fields[index]).name != name)
            throw Diagnostic(expr.span, "invalid field descriptor").with_code("E1505");
        Expr access = expr;
        access.projection.reset();
        access.text = name;
        if (value(expr.operands.front(), ctx).type != subject)
            throw Diagnostic(expr.span, "field descriptor belongs to another type").with_code("E1505");
        return select(access, ctx);
    }
    if (position.type.kind != TypeKind::Integer || position.text.starts_with('-'))
        throw Diagnostic(expr.span, "expected a compile-time tuple index or field descriptor").with_code("E1505");
    const auto subject = value(expr.operands.front(), ctx).type;
    if (subject.kind != TypeKind::Tuple)
        throw Diagnostic(expr.span, "integer projection requires a tuple").with_code("E1505");
    if (std::stoull(position.text) >= subject.arguments.size())
        throw Diagnostic(expr.span, "tuple index " + position.text + " is out of range for a tuple of " +
                                    std::to_string(subject.arguments.size()) + " elements").with_code("E1505");
    Expr access = expr;
    access.projection.reset();
    access.kind = ExprKind::Index;
    auto& index = access.operands.emplace_back();
    index.kind = ExprKind::Integer;
    index.span = position.span;
    index.text = position.text;
    return expression(access, ctx);
}

namespace {

// Template selection has to inspect nested expressions too, for example
// a compile-time length inside an initializer in a match arm.
struct TemplateUse {
    bool dependent = false;
    std::vector<const Expr*> embeddings;
    // Every array length written in the declaration (F9: their types).
    std::vector<const Expr*> lengths;

    void inspect(const TypeSyntax& t) {
        if (t.value_argument) {
            dependent = true;
            inspect(*t.value_argument);
        }
        for (const auto& length : t.lengths) if (length) {
            dependent = true;
            lengths.push_back(length.get());
            inspect(*length);
        }
        for (const auto& nested : t.arguments) inspect(nested);
    }

    void inspect(const Expr& expr) {
        if (expr.type) inspect(*expr.type);
        for (const auto& t : expr.type_arguments) inspect(t);
        dependent |= expr.comptime.has_value() || bool(expr.projection);
        if (expr.projection) inspect(*expr.projection);
        if (expr.kind == ExprKind::Call) {
            const auto& callee = expr.operands.front();
            if (callee.text == "embed_bytes" || callee.text == "embed_text") embeddings.push_back(&callee);
        }
        for (const auto& operand : expr.operands) inspect(operand);
        if (expr.match) inspect(*expr.match);
        if (expr.lambda) inspect(*expr.lambda);
    }

    void inspect(const Statement& stmt) {
        dependent |= stmt.comptime.has_value();
        if (stmt.declaration) {
            dependent |= stmt.declaration->comptime;
            inspect(*stmt.declaration);
        }
        for (const auto& expr : stmt.expressions) inspect(expr);
        for (const auto* list : {&stmt.body, &stmt.alternative, &stmt.initializer, &stmt.step})
            for (const auto& child : *list) inspect(child);
        for (const auto& arm : stmt.arms) {
            if (arm.guard) inspect(*arm.guard);
            if (arm.value) inspect(*arm.value);
            for (const auto& child : arm.body) inspect(child);
        }
    }

    void inspect(const Declaration& decl) {
        if (decl.type) inspect(*decl.type);
        for (const auto& p : decl.parameters) {
            inspect(p.type);
            if (p.default_value) inspect(*p.default_value);
        }
        if (decl.initializer) inspect(*decl.initializer);
        for (const auto& stmt : decl.body) inspect(stmt);
        for (const auto& member : decl.members) inspect(member);
    }
};

// Whether syntax names one of `names`: a name, the root of a type's name
// or of a member access, anywhere inside.
struct Mentions {
    const std::set<std::string>& names;

    bool type(const TypeSyntax& t) const {
        if (names.contains(t.name.substr(0, t.name.find('.')))) return true;
        if (t.value_argument && expr(*t.value_argument)) return true;
        for (const auto& length : t.lengths) if (length && expr(*length)) return true;
        for (const auto& argument : t.arguments) if (type(argument)) return true;
        return false;
    }

    bool expr(const Expr& e) const {
        if (e.kind == ExprKind::Name && names.contains(e.text)) return true;
        if (e.type && type(*e.type)) return true;
        for (const auto& t : e.type_arguments) if (type(t)) return true;
        if (e.projection && expr(*e.projection)) return true;
        for (const auto& child : e.operands) if (expr(child)) return true;
        if (e.match && statement(*e.match)) return true;
        if (e.lambda && declaration(*e.lambda)) return true;
        return false;
    }

    bool arm(const MatchArm& a) const {
        if (a.guard && expr(*a.guard)) return true;
        if (a.value && expr(*a.value)) return true;
        if (a.pattern && pattern(*a.pattern)) return true;
        return statements(a.body);
    }

    bool pattern(const PatternSyntax& p) const {
        if (p.type && type(*p.type)) return true;
        for (const auto& part : p.elements) if (pattern(part)) return true;
        return false;
    }

    bool statement(const Statement& stmt) const {
        for (const auto& e : stmt.expressions) if (expr(e)) return true;
        if (stmt.declaration && declaration(*stmt.declaration)) return true;
        for (const auto* list : {&stmt.body, &stmt.alternative, &stmt.initializer, &stmt.step})
            if (statements(*list)) return true;
        for (const auto& a : stmt.arms) if (arm(a)) return true;
        return false;
    }

    bool statements(const std::vector<Statement>& list) const {
        return std::ranges::any_of(list, [&](const Statement& stmt) { return statement(stmt); });
    }

    bool declaration(const Declaration& decl) const {
        if (decl.type && type(*decl.type)) return true;
        for (const auto& p : decl.parameters) {
            if (type(p.type) || (p.default_value && expr(*p.default_value))) return true;
        }
        for (const auto& g : decl.generics)
            for (const auto& bound : g.bounds) if (type(bound)) return true;
        if (decl.initializer && expr(*decl.initializer)) return true;
        return statements(decl.body);
    }
};

// The names a statement binds in its enclosing block.
void declared_names(const Statement& stmt, std::set<std::string>& names) {
    if (stmt.declaration) names.insert(stmt.declaration->name);
    for (const auto& binding : stmt.bindings) names.insert(binding.text);
}

// Length-prefixed parts distinguish arbitrary string bytes and nested
// aggregate shapes. Source locations do not affect identity.
void key_part(std::string& key, const std::string& s) {
    key += std::to_string(s.size()) + ":" + s;
}

void key_value(std::string& key, const IrNode& value) {
    key_part(key, type_identity(value.type));
    key_part(key, std::to_string(static_cast<int>(value.op)));
    key_part(key, std::to_string(value.symbol));
    key_part(key, value.text);
    for (const auto& type : value.type_arguments) key_part(key, type_identity(type));
    for (const auto* region : {&value.operands, &value.body, &value.alternative}) {
        key_part(key, std::to_string(region->size()));
        for (const auto& child : *region) key_value(key, child);
    }
}

} // namespace

// A declaration becomes a template only for a reason in its own code:
// a comptime or value parameter, or (Comptime.md, Untaken branches) a
// compile-time construct that depends on one of its type parameters. A
// function decides it from resolved symbols when its signature resolves,
// including a call of another template with arguments that depend on its
// type parameters and, in a `.Pure` function, a reflection of one of them.
bool Lowering::needs_specialization(const Declaration& decl, SymbolId id) {
    for (const auto& p : decl.parameters) if (p.comptime) return true;
    for (const auto& p : decl.generics) if (p.comptime) return true;
    if (decl.generics.empty()) return false;
    if (decl.comptime) return true;
    if (decl.kind == DeclKind::Function) return depends_on_generics(decl, id);
    TemplateUse use;
    use.inspect(decl);
    if (use.dependent) return true;
    // A class whose `.Pure` method reflects on a type: its type
    // parameters are known only in each instance. The reflection is the
    // `of` member of the module that an import of the class's file names.
    if (decl.kind != DeclKind::Class) return false;
    for (const auto& method : decl.members) {
        if (method.kind != DeclKind::Function || !method.has_body ||
            std::ranges::none_of(method.tags, [](const auto& tag) { return tag.name == "Pure"; }))
            continue;
        bool reflects = false;
        const auto visit = [&](auto&& self, const Expr& e) -> void {
            if (e.kind == ExprKind::Call && !e.type_arguments.empty()) {
                const auto& callee = e.operands.front();
                if (callee.kind == ExprKind::Member && !callee.projection && callee.text == "of" &&
                    callee.operands.front().kind == ExprKind::Name &&
                    reflection_import(callee.operands.front().text, decl.span.file))
                    reflects = true;
            }
            for (const auto& child : e.operands) self(self, child);
            if (e.match) {
                for (const auto& subject : e.match->expressions) self(self, subject);
                for (const auto& arm : e.match->arms) {
                    if (arm.value) self(self, *arm.value);
                    if (arm.guard) self(self, *arm.guard);
                }
            }
        };
        const auto walk = [&](auto&& self, const std::vector<Statement>& list) -> void {
            for (const auto& stmt : list) {
                for (const auto& e : stmt.expressions) visit(visit, e);
                if (stmt.declaration && stmt.declaration->initializer) visit(visit, *stmt.declaration->initializer);
                for (const auto* nested : {&stmt.body, &stmt.alternative, &stmt.initializer, &stmt.step})
                    self(self, *nested);
                for (const auto& arm : stmt.arms) self(self, arm.body);
            }
        };
        walk(walk, method.body);
        if (method.initializer) visit(visit, *method.initializer);
        if (reflects) return true;
    }
    return false;
}

// Whether `name`, bound in `file`, imports Std.Reflect.Type.TypeDescriptor.
bool Lowering::reflection_import(const std::string& name, const std::string& file) const {
    const auto source = std::ranges::find(*files_, file, &ParsedFile::file);
    if (source == files_->end()) return false;
    for (const auto& stmt : source->statements) {
        if (!stmt.declaration || stmt.declaration->name != name || !stmt.declaration->initializer ||
            stmt.declaration->initializer->kind != ExprKind::Import)
            continue;
        const auto& init = *stmt.declaration->initializer;
        for (const auto& import : source->imports) {
            if (import.name != init.text || import.artifact_path != init.import_path.value_or("") || import.artifact)
                continue;
            const auto target = std::ranges::find(*files_, import.file, &ParsedFile::file);
            return target != files_->end() && target->library_path == "std/reflect/type/type-descriptor.nra";
        }
    }
    return false;
}

// Whether `id`, a function, is or will be a template. Mutually recursive
// generic functions without another reason are not.
bool Lowering::template_callee(SymbolId id) {
    if (templates_.contains(id)) return true;
    if (id >= entries_.size() || !entries_[id].declaration || symbol(id).kind != SymbolKind::Function ||
        instances_.contains(id) || entries_[id].resolution == Resolution::Resolved)
        return false;
    const auto& decl = *entries_[id].declaration;
    if (decl.kind != DeclKind::Function) return false;
    if (const auto known = template_decisions_.find(&decl); known != template_decisions_.end()) return known->second;
    if (deciding_.contains(&decl)) {
        // Assumed not a template while it is being decided: a function
        // decided meanwhile keeps no answer unless it has its own reason.
        provisional_ = true;
        return false;
    }
    return needs_specialization(decl, id);
}

bool Lowering::depends_on_generics(const Declaration& decl, SymbolId id) {
    if (const auto known = template_decisions_.find(&decl); known != template_decisions_.end()) return known->second;
    if (!deciding_.insert(&decl).second) {
        provisional_ = true;
        return false;
    }
    const bool outer_provisional = std::exchange(provisional_, false);
    struct Leave {
        std::set<const Declaration*>& deciding;
        const Declaration* decl;
        ~Leave() { deciding.erase(decl); }
    } leave{deciding_, &decl};
    // The type parameters, and the parameters and comptime locals whose
    // types or values are written with them.
    std::set<std::string> names;
    for (const auto& p : decl.generics) names.insert(p.name);
    const Mentions mentions{names};
    for (const auto& p : decl.parameters) if (mentions.type(p.type)) names.insert(p.name);
    const bool pure = std::ranges::any_of(decl.tags, [](const auto& tag) { return tag.name == "Pure"; });
    auto scope = context(symbol(id).owner);
    // Names the function binds itself, which hide outer declarations.
    std::set<std::string> own;
    for (const auto& p : decl.parameters) own.insert(p.name);
    for (const auto& p : decl.generics) own.insert(p.name);
    const auto lookup = [&](const Expr& callee) -> SymbolId {
        SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
        const auto& base_name = callee.kind == ExprKind::Member && !callee.operands.empty() &&
                                        callee.operands.front().kind == ExprKind::Name
                                    ? callee.operands.front().text
                                    : callee.text;
        if (own.contains(base_name)) return no_symbol;
        try {
            if (callee.kind == ExprKind::Name) return find(callee.text, scope, callee.span);
            if (callee.kind != ExprKind::Member || callee.projection || callee.operands.front().kind != ExprKind::Name)
                return no_symbol;
            const auto base = find(callee.operands.front().text, scope, callee.span);
            if (base == no_symbol) return no_symbol;
            resolve(base);
            if (symbol(base).type.kind != TypeKind::Module) return no_symbol;
            return member(symbol(base).type.symbol, callee.text, true);
        } catch (const Diagnostic&) {
            return no_symbol;
        }
    };
    bool dependent = false;
    std::function<void(const std::vector<Statement>&)> nested_body;
    const auto type_use = [&](auto&& self, const TypeSyntax& t) -> void {
        for (const auto& length : t.lengths) if (length && mentions.expr(*length)) dependent = true;
        if (t.value_argument && mentions.expr(*t.value_argument)) dependent = true;
        for (const auto& argument : t.arguments) self(self, argument);
        if (dependent || t.arguments.empty() || !mentions.type(t)) return;
        // A type template applied to this function's type parameters.
        SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
        try {
            const auto target = find(t.name.substr(0, t.name.find('.')), scope, t.span);
            if (target != no_symbol && t.name.find('.') == std::string::npos && templates_.contains(target))
                dependent = true;
        } catch (const Diagnostic&) {
        }
    };
    const auto visit = [&](auto&& self, const Expr& e) -> void {
        if (dependent) return;
        if ((e.comptime || e.projection) && mentions.expr(e)) dependent = true;
        if (e.type) type_use(type_use, *e.type);
        for (const auto& t : e.type_arguments) type_use(type_use, t);
        if (e.kind == ExprKind::Call && mentions.expr(e)) {
            const auto callee = lookup(e.operands.front());
            if (callee != no_symbol) {
                const auto file = source_file(program_, callee);
                const bool reflection = file != no_symbol &&
                    symbol(file).library_path == "std/reflect/type/type-descriptor.nra" && symbol(callee).name == "of";
                if ((reflection && pure) || template_callee(callee)) dependent = true;
            }
        }
        for (const auto& child : e.operands) self(self, child);
        if (e.projection) self(self, *e.projection);
        if (e.lambda) {
            for (const auto& p : e.lambda->parameters) own.insert(p.name);
            nested_body(e.lambda->body);
        }
        if (e.match) {
            if (e.match->comptime && mentions.statement(*e.match)) dependent = true;
            for (const auto& subject : e.match->expressions) self(self, subject);
            for (const auto& arm : e.match->arms) {
                if (arm.guard) self(self, *arm.guard);
                if (arm.value) self(self, *arm.value);
            }
        }
    };
    const auto walk = [&](auto&& self, const std::vector<Statement>& list) -> void {
        for (const auto& stmt : list) {
            if (dependent) return;
            if (stmt.comptime) {
                // The condition, subject or collection, and match guards.
                for (const auto& e : stmt.expressions) if (mentions.expr(e)) dependent = true;
                for (const auto& arm : stmt.arms) if (arm.guard && mentions.expr(*arm.guard)) dependent = true;
                if (stmt.kind == StmtKind::Match && std::ranges::any_of(stmt.arms, [&](const MatchArm& arm) {
                        return arm.pattern && mentions.pattern(*arm.pattern);
                    }))
                    dependent = true;
            }
            for (const auto& e : stmt.expressions) visit(visit, e);
            if (stmt.declaration) {
                const auto& d = *stmt.declaration;
                if (d.type) type_use(type_use, *d.type);
                const bool mentioned = (d.type && mentions.type(*d.type)) ||
                                       (d.initializer && mentions.expr(*d.initializer));
                if (d.comptime && mentioned) dependent = true;
                if (mentioned) names.insert(d.name);
                own.insert(d.name);
                if (d.initializer) visit(visit, *d.initializer);
                for (const auto& p : d.parameters) type_use(type_use, p.type);
                self(self, d.body);
            }
            for (const auto* nested : {&stmt.initializer, &stmt.body, &stmt.alternative, &stmt.step})
                self(self, *nested);
            for (const auto& arm : stmt.arms) {
                if (arm.guard) visit(visit, *arm.guard);
                if (arm.value) visit(visit, *arm.value);
                self(self, arm.body);
            }
        }
    };
    nested_body = [&](const std::vector<Statement>& list) { walk(walk, list); };
    if (decl.type) type_use(type_use, *decl.type);
    for (const auto& p : decl.parameters) {
        type_use(type_use, p.type);
        if (p.default_value) visit(visit, *p.default_value);
    }
    walk(walk, decl.body);
    if (decl.initializer) visit(visit, *decl.initializer);
    // A negative answer that assumed a function still being decided is
    // final only for the outermost decision.
    if (dependent || !provisional_ || deciding_.size() == 1) template_decisions_[&decl] = dependent;
    provisional_ = outer_provisional || (provisional_ && deciding_.size() > 1);
    return dependent;
}

// A later parameter's type or default can refer to earlier inputs.
// Resolve those expressions in the declaration's scope, even when the
// caller has a different binding of the same name.
void Lowering::bind_inputs(Context& scope, SymbolId owner, const Span& at,
                           const std::map<std::string, IrType>& types,
                           const std::map<std::string, IrNode>& values) {
    auto& names = scope.scopes.back();
    for (const auto& [name, t] : types) {
        if (names.contains(name)) continue;
        auto id = add(SymbolKind::Alias, name, at, owner);
        symbol(id).type = t;
        names[name] = id;
    }
    for (const auto& [name, v] : values) {
        if (names.contains(name)) continue;
        auto id = add(SymbolKind::Local, name, at, owner);
        symbol(id).type = v.type;
        symbol(id).constant = true;
        constants_[id] = v;
        names[name] = id;
    }
}

Expr Lowering::value_argument(const TypeSyntax& arg) {
    if (arg.value_argument) return *arg.value_argument;
    if (!arg.arguments.empty() || !arg.suffixes.empty() || arg.reference || arg.name.empty())
        throw Diagnostic(arg.span, "expected a compile-time value argument").with_code("E0417");
    Expr name{};
    name.span = arg.span;
    name.kind = ExprKind::Name;
    for (std::size_t i = 0; i < arg.name.size();) {
        auto end = arg.name.find('.', i);
        name.text = arg.name.substr(i, end - i);
        if (end == std::string::npos) break;
        Expr access{};
        access.span = arg.span;
        access.kind = ExprKind::Member;
        access.operands.push_back(std::move(name));
        name = std::move(access);
        i = end + 1;
    }
    return name;
}

void Lowering::check_inputs(const Declaration& decl, const std::map<std::string, IrType>& types,
                            Context& scope, const Span& at) {
    const SpecializationLimits limits;
    std::size_t size = 0;
    const auto check_size = [&](auto&& self, const IrType& t, std::size_t depth) -> void {
        if (depth > limits.max_depth || ++size > limits.max_type_size)
            throw Diagnostic(at, "the type arguments of '" + decl.name + "' exceed the limits of generic "
                                 "specialization: deeper than " + std::to_string(limits.max_depth) + " levels or more than " +
                                 std::to_string(limits.max_type_size) + " parts").with_code("E0808");
        for (const auto& a : t.arguments) self(self, a, depth + 1);
        if (const auto instance = instance_inputs_.find(t.symbol); instance != instance_inputs_.end())
            for (const auto& a : instance->second) self(self, a.type, depth + 1);
    };
    for (const auto& p : decl.generics) {
        if (p.comptime) continue;
        const auto& actual = types.at(p.name);
        check_size(check_size, actual, 1);
        if (actual.kind == TypeKind::Void || is_primitive_reference(actual) || scope_bound(actual))
            throw Diagnostic(at, "invalid type argument " + describe(actual)).with_code("E0417");
        std::set<std::string> checked;
        for (const auto& syntax : p.bounds) {
            const auto bound = type(syntax, scope);
            if (bound.kind != TypeKind::Object)
                throw Diagnostic(syntax.span, "a type parameter bound must be a class or interface").with_code("E0421");
            if (!checked.insert(type_identity(bound)).second)
                throw Diagnostic(syntax.span, "duplicate type parameter bound").with_code("E0303");
            if (!satisfies_bound(program_, actual, bound) && !satisfies_by_conformance(actual, bound, at, scope))
                throw Diagnostic(at, "type argument " + describe(actual) + " does not satisfy the bound " +
                                 describe(bound) + " of type parameter '" + p.name + "'").with_code("E0418");
        }
    }
}

// Bind compile-time inputs in the instance's lexical scope. A recursive
// call can reuse an instance as soon as its signature is available.
IrNode Lowering::specialize_call(const Expr& expr, Context& ctx, IrNode callee, const IrType* wanted) {
    const Nest nest(*this, expr.span);
    const auto target = callee.symbol;
    const auto& decl = *entries_[target].declaration;
    check_label_order(expr, 1, target);
    std::vector<const Expr*> args(decl.parameters.size());
    std::vector<std::size_t> written;
    for (std::size_t i = 1; i < expr.operands.size(); ++i) {
        auto slot = i - 1;
        if (i < expr.labels.size() && !expr.labels[i].empty()) {
            const auto p = std::ranges::find(decl.parameters, expr.labels[i], &Parameter::name);
            slot = p - decl.parameters.begin();
        }
        if (slot >= args.size() || args[slot])
            throw Diagnostic(expr.operands[i].span, "unknown or repeated argument").with_code("E0407");
        args[slot] = &expr.operands[i];
        written.push_back(slot);
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i]) args[i] = decl.parameters[i].default_value.get();
        if (!args[i]) throw Diagnostic(expr.span, "missing argument '" + decl.parameters[i].name + "'").with_code("E0407");
    }
    if (!expr.type_arguments.empty() && expr.type_arguments.size() != decl.generics.size())
        throw Diagnostic(expr.span, "wrong number of generic arguments").with_code("E0417");
    std::map<std::string, IrNode> values;
    std::map<std::string, IrType> types;
    auto scope = context(symbol(target).owner);
    scope.scopes.emplace_back();
    for (std::size_t i = 0; i < decl.generics.size(); ++i) {
        const auto& p = decl.generics[i];
        if (p.comptime && (p.bounds.size() != 1 || p.bounds[0].name == "type"))
            throw Diagnostic(p.span, "a comptime generic parameter needs a value type").with_code("E1501");
        if (i < expr.type_arguments.size()) {
            const auto& arg = expr.type_arguments[i];
            if (!p.comptime) {
                types[p.name] = type(arg, ctx);
            } else {
                bind_inputs(scope, target, expr.span, types, values);
                const auto expected = type(p.bounds[0], scope);
                values[p.name] = evaluate(value_argument(arg), ctx, &expected);
            }
            continue;
        }
        const auto mentions = [&](auto&& self, const TypeSyntax& t) -> bool {
            if (t.name == p.name) return true;
            for (const auto& l : t.lengths)
                if (p.comptime && l && l->kind == ExprKind::Name && l->text == p.name) return true;
            for (const auto& arg : t.arguments) if (self(self, arg)) return true;
            return false;
        };
        const auto infer = [&](auto&& self, const TypeSyntax& t, const IrType& actual, std::size_t depth) -> void {
            if (depth) {
                const auto k = depth - 1;
                if (actual.arguments.empty()) return;
                if (p.comptime && k < t.lengths.size() && t.lengths[k] &&
                    t.lengths[k]->kind == ExprKind::Name && t.lengths[k]->text == p.name &&
                    actual.kind == TypeKind::Array && !actual.name.empty()) {
                    auto length = node(IrOp::Integer, expr.span, int32_type);
                    length.text = actual.name;
                    values.try_emplace(p.name, std::move(length));
                }
                self(self, t, actual.arguments.front(), k);
                return;
            }
            if (!p.comptime && t.name == p.name) types.try_emplace(p.name, actual);
            if (const auto found = instance_inputs_.find(actual.symbol); found != instance_inputs_.end()) {
                if (found->second.size() != t.arguments.size()) return;
                for (std::size_t k = 0; k < t.arguments.size(); ++k) {
                    const auto& arg = t.arguments[k];
                    const auto& input = found->second[k];
                    if (!input.value) self(self, arg, input.type, arg.suffixes.size());
                    else if (p.comptime && arg.name == p.name) values.try_emplace(p.name, *input.value);
                }
            } else if (t.arguments.size() == actual.arguments.size()) {
                for (std::size_t k = 0; k < t.arguments.size(); ++k)
                    self(self, t.arguments[k], actual.arguments[k], t.arguments[k].suffixes.size());
            }
        };
        // Descend literal syntax before contextual typing. Unsized arrays
        // would otherwise lose every nested length, including zero.
        const auto infer_expr = [&](auto&& self, const TypeSyntax& t, std::size_t depth, const Expr& arg) -> void {
            if (depth && arg.kind == ExprKind::Collection && !arg.parenthesized_tuple &&
                t.suffixes[depth - 1] == TypeSuffix::Array) {
                if (p.comptime && depth <= t.lengths.size() && t.lengths[depth - 1] &&
                    t.lengths[depth - 1]->kind == ExprKind::Name && t.lengths[depth - 1]->text == p.name) {
                    auto size = node(IrOp::Integer, arg.span, int32_type);
                    size.text = std::to_string(arg.operands.size());
                    values.try_emplace(p.name, std::move(size));
                } else if (!arg.operands.empty()) self(self, t, depth - 1, arg.operands.front());
                return;
            }
            if (!depth && arg.kind == ExprKind::Collection && t.name == "[tuple]" &&
                arg.operands.size() == t.arguments.size()) {
                for (std::size_t k = 0; k < arg.operands.size(); ++k)
                    if (mentions(mentions, t.arguments[k]))
                        self(self, t.arguments[k], t.arguments[k].suffixes.size(), arg.operands[k]);
                return;
            }
            if (ctx.untaken && arg.kind == ExprKind::Range) return;
            if (arg.kind == ExprKind::Range && p.comptime && depth) {
                auto range = evaluate(arg, ctx);
                range.type.name = std::to_string(range.operands.size());
                infer(infer, t, range.type, depth);
                return;
            }
            if (arg.kind == ExprKind::Collection && arg.operands.empty()) return;
            infer(infer, t, value(arg, ctx).type, depth);
        };
        for (std::size_t j = 0; j < args.size(); ++j) {
            const auto& formal = decl.parameters[j].type;
            if (args[j] == decl.parameters[j].default_value.get() || !mentions(mentions, formal)) continue;
            infer_expr(infer_expr, formal, formal.suffixes.size(), *args[j]);
            if (values.contains(p.name) || types.contains(p.name)) break;
        }
        if (wanted && decl.type && mentions(mentions, *decl.type))
            infer(infer, *decl.type, *wanted, decl.type->suffixes.size());
        if (p.comptime && values.contains(p.name)) {
            bind_inputs(scope, target, expr.span, types, values);
            require_type(values.at(p.name).type, type(p.bounds.front(), scope), expr.span);
        }
        if (!values.contains(p.name) && !types.contains(p.name))
            throw Diagnostic(expr.span, "cannot infer '" + p.name + "'").with_code("E0419");
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& p = decl.parameters[i];
        if (!p.comptime) continue;
        if (p.variadic || p.type.name == "type")
            throw Diagnostic(p.span, "invalid comptime parameter type").with_code("E1501");
        bind_inputs(scope, target, expr.span, types, values);
        const auto expected = type(p.type, scope);
        values[p.name] = evaluate(*args[i], args[i] == p.default_value.get() ? scope : ctx, &expected);
    }
    bind_inputs(scope, target, expr.span, types, values);
    check_inputs(decl, types, scope, expr.span);
    if (ctx.untaken) {
        // Only a signature is needed. In particular do not enter a
        // recursively specializing body or consume an instance slot.
        bind_inputs(scope, target, expr.span, types, values);
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (decl.parameters[i].comptime) continue;
            auto expected = type(decl.parameters[i].type, scope);
            value(*args[i], args[i] == decl.parameters[i].default_value.get() ? scope : ctx, &expected);
        }
        return node(IrOp::Call, expr.span, type_functions_.contains(target) ? int32_type : type(*decl.type, scope));
    }
    std::string key;
    for (const auto& [name, t] : types) key_part(key, type_identity(t));
    for (const auto& [name, v] : values) key_value(key, v);
    auto [slot, fresh] = specializations_.try_emplace({target, key}, no_symbol);
    if (fresh) {
        if (specializations_.size() > SpecializationLimits{}.max_instances)
            throw Diagnostic(expr.span, "generic specialization creates more than " +
                                        std::to_string(SpecializationLimits{}.max_instances) + " instances")
                .with_code("E0808").label("instantiates '" + decl.name + "'");
        auto id = add(SymbolKind::Function, decl.name + "$" + std::to_string(specializations_.size()),
                      decl.span, symbol(target).owner);
        slot->second = id;
        instances_.insert(id);
        symbol(id).constant = true;
        symbol(id).has_body = true;
        symbol(id).attributes = symbol(target).attributes;
        std::erase_if(symbol(id).attributes, [](const auto& attr) { return attr.id == AttributeId::ComptimeTemplate; });
        entries_[id].declaration = &decl;
        entries_[id].resolution = Resolution::Pending;
        for (const auto& [name, t] : types) {
            auto alias = add(SymbolKind::Alias, name, decl.span, id);
            symbol(alias).type = t;
            entries_[id].names.emplace(name, alias);
        }
        for (const auto& [name, v] : values) {
            auto local = add(SymbolKind::Local, name, decl.span, id);
            symbol(local).constant = true;
            symbol(local).type = v.type;
            constants_[local] = v;
            entries_[id].names.emplace(name, local);
        }
        resolve(id);
        lower_declaration(id);
    }
    const auto id = slot->second;
    auto call = node(callee.operands.empty() ? IrOp::Call : IrOp::VirtualCall, expr.span, symbol(id).type);
    call.symbol = id;
    call.operands = std::move(callee.operands);
    const auto params = symbol(id).parameters;
    std::vector<IrType> signature(args.size());
    std::size_t next = 0;
    for (std::size_t i = 0; i < args.size(); ++i)
        if (!decl.parameters[i].comptime) signature[i] = symbol(params.at(next++)).type;
    const auto reorder = !std::ranges::is_sorted(written);
    std::vector<IrNode> prelude;
    if (reorder) {
        for (auto& operand : call.operands)
            if (operand.type.kind != TypeKind::Module && operand.op != IrOp::Receiver)
                operand = save_temporary(std::move(operand), prelude, ctx, "$receiver");
    }
    std::vector<std::optional<IrNode>> slots(args.size());
    for (auto i : written) {
        if (decl.parameters[i].comptime) continue;
        auto argument = value(*args[i], ctx, &signature[i], true);
        if (reorder) {
            if (is_primitive_reference(signature[i]) || mut_method(id))
                throw Diagnostic(args[i]->span, "cannot reorder borrowed arguments").with_code("E0484");
            argument = save_temporary(std::move(argument), prelude, ctx, "$argument");
        }
        slots[i] = std::move(argument);
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (decl.parameters[i].comptime) continue;
        if (!slots[i]) slots[i] = value(*args[i], scope, &signature[i], true);
        call.operands.push_back(std::move(*slots[i]));
    }
    named_prelude_ = std::move(prelude);
    return finish_call(std::move(call));
}

std::optional<IrType> Lowering::meta_type(const Expr& expr, Context& ctx) {
    if (expr.kind == ExprKind::Conditional || (expr.kind == ExprKind::Match && expr.match)) {
        // Only evaluate the condition here if an arm actually names a
        // type. Ordinary value conditionals are folded exactly once below.
        const auto type_arm = [&](auto&& self, const Expr& arm) -> bool {
            if (arm.kind == ExprKind::Conditional)
                return self(self, arm.operands[1]) || self(self, arm.operands[2]);
            if (arm.kind == ExprKind::Match && arm.match)
                return std::ranges::any_of(arm.match->arms, [&](const auto& a) { return self(self, *a.value); });
            if (arm.kind == ExprKind::TypeApplication) return true;
            const auto& name = arm.kind == ExprKind::Call ? arm.operands.front() : arm;
            SymbolId id = no_symbol;
            if (name.kind == ExprKind::Name) {
                if (primitive(name.text)) return arm.kind != ExprKind::Call;
                id = find(name.text, ctx, name.span);
            } else if (name.kind == ExprKind::Member && !name.projection &&
                       name.operands.front().kind == ExprKind::Name) {
                const auto base = find(name.operands.front().text, ctx, name.span);
                if (base == no_symbol) return false;
                resolve(base);
                if (symbol(base).type.kind == TypeKind::Module)
                    id = member(symbol(base).type.symbol, name.text, true);
            }
            if (id == no_symbol) return false;
            resolve(id);
            if (arm.kind == ExprKind::Call) return type_functions_.contains(id);
            const auto kind = symbol(id).kind;
            return kind == SymbolKind::Alias || kind == SymbolKind::Enum || class_or_interface(kind);
        };
        if (expr.kind == ExprKind::Match) {
            if (!type_arm(type_arm, expr) || ctx.untaken) return {};
            auto result = compile_match(*expr.match, ctx, true, nullptr, true);
            return result.type_arguments.front();
        }
        if (type_arm(type_arm, expr.operands[1]) || type_arm(type_arm, expr.operands[2])) {
            const bool yes = evaluate(expr.operands[0], ctx, &bool_type).text == "true";
            const auto& other = expr.operands[yes ? 2 : 1];
            if (expr.comptime && depends(expr.operands.front(), ctx)) check_names(other, ctx, {});
            else check_type_result(other, ctx);
            auto chosen = meta_type(expr.operands[yes ? 1 : 2], ctx);
            if (!chosen) throw Diagnostic(expr.span, "expected a type value").with_code("E1504");
            return chosen;
        }
    }
    if (expr.kind == ExprKind::TypeApplication && expr.operands.front().kind == ExprKind::Name) {
        TypeSyntax application{};
        application.span = expr.span;
        application.name = expr.operands.front().text;
        application.arguments = expr.type_arguments;
        return type(application, ctx);
    }
    if (expr.kind == ExprKind::Member && !expr.projection && expr.operands.front().kind == ExprKind::Name) {
        const auto& base = expr.operands.front();
        const auto owner = find(base.text, ctx, base.span);
        if (owner != no_symbol) {
            resolve(owner);
            if (symbol(owner).type.kind == TypeKind::Module) {
                const auto id = member(symbol(owner).type.symbol, expr.text, true);
                if (id != no_symbol) {
                    resolve(id);
                    const auto kind = symbol(id).kind;
                    if (kind == SymbolKind::Alias || kind == SymbolKind::Enum || class_or_interface(kind))
                        return symbol(qualified(base.text + "." + expr.text, expr.span, ctx, true)).type;
                }
            }
        }
    }
    if (expr.kind == ExprKind::Name) {
        if (auto t = primitive(expr.text)) return t;
        const auto id = find(expr.text, ctx, expr.span);
        if (id != no_symbol) {
            resolve(id);
            const auto kind = symbol(id).kind;
            if ((kind == SymbolKind::Alias && templates_.contains(id)) ||
                ((class_or_interface(kind) || kind == SymbolKind::Enum) && !symbol(id).generics.empty()))
                throw Diagnostic(expr.span, "generic type requires arguments").with_code("E0417");
            if (kind == SymbolKind::Alias || class_or_interface(kind) || kind == SymbolKind::Enum ||
                kind == SymbolKind::TypeParameter)
                return symbol(id).type;
        }
    }
    if (expr.kind == ExprKind::Call) {
        const auto& name = expr.operands.front();
        auto id = no_symbol;
        if (name.kind == ExprKind::Name) id = find(name.text, ctx, name.span);
        if (name.kind == ExprKind::Member && !name.projection && name.operands.front().kind == ExprKind::Name) {
            const auto base = find(name.operands.front().text, ctx, name.span);
            if (base != no_symbol) {
                resolve(base);
                if (symbol(base).type.kind == TypeKind::Module) id = select(name, ctx, true).symbol;
            }
        }
        if (id != no_symbol) {
            resolve(id);
            if (type_functions_.contains(id)) {
                auto returning = ctx;
                returning.type_value = true;
                const auto result = evaluate(expr, returning, &int32_type);
                if (result.op != IrOp::Reflect || result.text != "type-result")
                    throw Diagnostic(expr.span, "expected a type value").with_code("E1504");
                return result.type_arguments.front();
            }
        }
    }
    return {};
}

std::optional<IrNode> Lowering::build_call(const Expr& expr, Context& ctx, SymbolId id) {
    const auto file = source_file(program_, id);
    if (file == no_symbol) return {};
    const auto& path = symbol(file).library_path;
    // A pure function can inspect a concrete type without reading the
    // run-time descriptor cache. Materialize its immutable view here.
    if (path == "std/reflect/type/type-descriptor.nra" && symbol(id).name == "of" &&
        !ctx.evaluating && ctx.function != no_symbol && has_tag(symbol(ctx.function), TagId::Pure) &&
        !compile_only_.contains(ctx.function) && !ctx.untaken) {
        auto compile = ctx;
        compile.evaluating = true;
        return evaluate(expr, compile);
    }
    if (path != "std/build.nra" && path != "std/comptime.nra") return {};
    const auto name = symbol(id).name;
    const auto at = expr.span;
    if (!ctx.evaluating && !compile_only_.contains(ctx.function))
        throw Diagnostic(at, "'" + name + "' is only available at compile time").with_code("E1501");
    const bool target = name == "target";
    const bool option = name == "option";
    if (expr.operands.size() != (target ? 1u : 2u) || expr.type_arguments.size() != (option ? 1u : 0u))
        throw Diagnostic(at, "incorrect arguments to " + name).with_code("E0407");
    auto text = [&](std::string s) {
        auto result = node(IrOp::String, at, string_type);
        result.text = std::move(s);
        return result;
    };
    if (target) {
        auto record = node(IrOp::Allocate, at, symbol(id).type);
        record.symbol = own_member(record.type.symbol, "init");
        record.operands = {text(build_.name), text(build_.kind)};
        return record;
    }
    if (name == "error" || name == "warning" || name == "note") {
        auto result = node(IrOp::Call, at);
        result.symbol = id;
        result.operands.push_back(value(expr.operands[1], ctx, &string_type));
        return result;
    }
    if (option) {
        const auto t = type(expr.type_arguments.front(), ctx);
        if (t != bool_type && t != int64_type && t != string_type)
            throw Diagnostic(at, "a build option must be bool, int64 or string").with_code("E1507");
        const auto literal = [&](const std::string& contents) {
            auto result = node(t == bool_type ? IrOp::Boolean : t == int64_type ? IrOp::Integer : IrOp::String, at, t);
            result.text = contents;
            return result;
        };
        if (compile_only_.contains(ctx.function) && !ctx.evaluating && expr.operands[1].kind != ExprKind::String) {
            // The name can depend on a function parameter. Capture this
            // build's options in typed IR, so even a prebuilt helper uses
            // its declaring build and evaluates the name exactly once.
            auto result = node(IrOp::ScopedValue, at, t);
            auto key = save_temporary(value(expr.operands[1], ctx, &string_type), result.body, ctx, "$name");
            auto initial = literal(t == bool_type ? "false" : t == int64_type ? "0" : "");
            auto answer = save_temporary(std::move(initial), result.body, ctx, "$option", false);
            auto no = node(IrOp::Boolean, at, bool_type);
            no.text = "false";
            auto matched = save_temporary(std::move(no), result.body, ctx, "$matched", false);
            auto store = [&](const IrNode& destination, IrNode source) {
                auto write = node(IrOp::Store, at);
                write.operands = {destination, std::move(source)};
                return write;
            };
            for (const auto& [option_name, entry] : build_.options) {
                if (entry.first != t.name) continue;
                auto equal = node(IrOp::ValueEquals, at, bool_type);
                equal.operands = {key, text(option_name)};
                auto test = node(IrOp::Branch, at);
                test.operands.push_back(std::move(equal));
                test.body.push_back(store(answer, literal(entry.second)));
                auto yes = node(IrOp::Boolean, at, bool_type);
                yes.text = "true";
                test.body.push_back(store(matched, std::move(yes)));
                result.body.push_back(std::move(test));
            }
            auto check = node(IrOp::Branch, at);
            check.operands.push_back(std::move(matched));
            auto trap = node(IrOp::TrapMessage, at);
            trap.operands.push_back(text("undeclared build option or wrong option type"));
            check.alternative.push_back(std::move(trap));
            result.body.push_back(std::move(check));
            result.body.push_back(std::move(answer));
            return result;
        }
        const auto argument = evaluate(expr.operands[1], ctx, &string_type).text;
        if (ctx.untaken) return literal(t == bool_type ? "false" : t == int64_type ? "0" : "");
        const auto found = build_.options.find(argument);
        if (found == build_.options.end())
            throw Diagnostic(at, "undeclared build option '" + argument + "'").with_code("E1507");
        if (t.name != found->second.first)
            throw Diagnostic(at, "wrong type for build option '" + argument + "'").with_code("E1507");
        return literal(found->second.second);
    }
    if (name != "embed_text" && name != "embed_bytes") return {};
    if (in_specialization(ctx))
        throw Diagnostic(at, "embedding is not allowed inside a specialization").with_code("E1507");
    if (ctx.untaken || (compile_only_.contains(ctx.function) && !ctx.evaluating &&
                        expr.operands[1].kind != ExprKind::String)) {
        auto call = node(IrOp::Call, at, symbol(id).type);
        call.symbol = id;
        call.operands.push_back(value(expr.operands[1], ctx, &string_type));
        return call;
    }
    return embedded_file(id, evaluate(expr.operands[1], ctx, &string_type).text, at);
}

IrNode Lowering::embedded_file(SymbolId id, const std::string& argument, const Span& at) {
    if (!source_files_.contains(at.file))
        throw Diagnostic(at, "embedding requires a declaring source file in this build").with_code("E1507");
    const auto name = symbol(id).name;
    namespace fs = std::filesystem;
    const fs::path relative(argument);
    std::error_code ec;
    if (relative.has_root_path() || argument.find('\0') != std::string::npos || argument.empty())
        throw Diagnostic(at, "embedding requires a relative file path").with_code("E1507");
    const auto source = fs::canonical(at.file, ec);
    if (ec) throw Diagnostic(at, "cannot resolve the declaring source file").with_code("E1507");
    const auto input = fs::canonical(source.parent_path() / relative, ec);
    const auto inside = [&](const fs::path& root) {
        const auto within = [&](const fs::path& p) {
            const auto rest = p.lexically_relative(root);
            return !rest.empty() && *rest.begin() != "..";
        };
        return within(input) && within(source);
    };
    bool allowed = false;
    if (!ec && fs::is_regular_file(input, ec)) {
        if (build_.roots.empty()) allowed = inside(source.parent_path());
        for (const auto& root : build_.roots) {
            const auto real = fs::canonical(root, ec);
            if (!ec && inside(real)) allowed = true;
        }
    }
    if (!allowed)
        throw Diagnostic(at, "embedded file is missing or outside its source root").with_code("E1507");
    auto [slot, fresh] = embedded_.try_emplace(input.string());
    if (fresh) {
        const auto size = fs::file_size(input, ec);
        if (ec || size > build_.cells)
            throw Diagnostic(at, "embedded input exceeds the heap cell budget").with_code("E1503");
        slot->second.resize(size);
        std::ifstream stream(input, std::ios::binary);
        if (!stream.read(slot->second.data(), size))
            throw Diagnostic(at, "cannot read embedded file").with_code("E1507");
    }
    if (name == "embed_text") {
        if (!nvr::valid_utf8(slot->second))
            throw Diagnostic(at, "embedded text is not valid UTF-8").with_code("E1507");
        auto result = node(IrOp::String, at, string_type);
        result.text = slot->second;
        return result;
    }
    auto result = node(IrOp::Allocate, at, symbol(id).type);
    result.symbol = own_member(result.type.symbol, "init");
    auto bytes = node(IrOp::Collection, at, collection_type(TypeKind::List, uint8_type));
    for (const unsigned char b : slot->second) {
        auto byte = node(IrOp::Integer, at, uint8_type);
        byte.text = std::to_string(b);
        bytes.operands.push_back(std::move(byte));
    }
    return frozen_literal(result.type, std::move(bytes), at);
}

IrNode Lowering::frozen_literal(const IrType& type, IrNode elements, const Span& at) {
    const auto module = symbol(type.symbol).owner;
    const auto factory = own_member(module, "copy_of_list");
    if (factory == no_symbol || type.arguments.size() != 1)
        throw Diagnostic(at, "cannot materialize this frozen value").with_code("E1504");
    resolve(factory);
    auto call = node(IrOp::VirtualCall, at, type);
    call.symbol = factory;
    call.type_arguments = type.arguments;
    auto receiver = node(IrOp::Reference, at, symbol(module).type);
    receiver.symbol = module;
    call.operands.push_back(std::move(receiver));
    call.operands.push_back(std::move(elements));
    return call;
}

// NIR stores the unselected template, never an entire source file. Its
// imports and other names resolve against the linked declaration's scope.
void Lowering::save_template(SymbolId id, const Declaration& decl) {
    std::set<std::string> names;
    for (const auto& p : decl.generics) {
        if (p.comptime && (p.bounds.size() != 1 || p.bounds.front().name == "type"))
            throw Diagnostic(p.span, "expected a comptime value type").with_code("E1501");
        if (!names.insert(p.name).second) throw Diagnostic(p.span, "duplicate generic parameter").with_code("E0303");
    }
    for (const auto& p : decl.parameters) {
        if (p.comptime && (p.variadic || p.type.name == "type"))
            throw Diagnostic(p.span, "invalid comptime parameter type").with_code("E1501");
        if (!names.insert(p.name).second) throw Diagnostic(p.span, "duplicate parameter").with_code("E0303");
    }
    if (decl.kind == DeclKind::Function && !decl.has_body)
        throw Diagnostic(decl.span, "a comptime specialization requires a body").with_code("E1501");
    TemplateUse use;
    use.inspect(decl);
    auto scope = context(symbol(id).owner);
    // A template with no callers still has lexical scope. Resolve its
    // independent names before storing unselected code in the artifact.
    if (decl.kind == DeclKind::Function) {
        for (const auto& p : decl.generics)
            for (const auto& bound : p.bounds) check_names(bound, scope, names);
        for (const auto& p : decl.parameters) {
            check_names(p.type, scope, names);
            if (p.default_value) check_names(*p.default_value, scope, names);
        }
        if (decl.type) check_names(*decl.type, scope, names);
        check_names(decl.body, scope, names);
    }
    // An array length is a compile-time int32 (Comptime.md, Fixed-size
    // arrays): a value parameter of another type cannot be one.
    std::map<std::string, const TypeSyntax*> inputs;
    for (const auto& p : decl.generics) if (p.comptime && p.bounds.size() == 1) inputs[p.name] = &p.bounds.front();
    for (const auto& p : decl.parameters) if (p.comptime) inputs[p.name] = &p.type;
    for (const auto* length : use.lengths) {
        if (length->kind != ExprKind::Name || !inputs.contains(length->text)) continue;
        const auto& declared = *inputs.at(length->text);
        if (!declared.suffixes.empty() || !declared.arguments.empty()) continue;
        const auto written = primitive(declared.name);
        if (written && *written != int32_type)
            throw Diagnostic(length->span, "array length '" + length->text + "' is declared " + describe(*written) +
                                           ", but an array length is a compile-time int32").with_code("E1506")
                .label(declared.span, "declared " + describe(*written) + " here")
                .help("declare '" + length->text + "' as int32");
    }
    for (const auto* callee : use.embeddings) {
        const auto& base = callee->kind == ExprKind::Member ? callee->operands.front() : *callee;
        if (base.kind != ExprKind::Name || names.contains(base.text)) continue;
        auto target = find(base.text, scope, base.span);
        if (target == no_symbol) continue;
        resolve(target);
        if (symbol(target).type.kind == TypeKind::Module) target = symbol(target).type.symbol;
        auto file = source_file(program_, target);
        if (file != no_symbol && symbol(file).library_path == "std/comptime.nra")
            throw Diagnostic(callee->span, "embedding is not allowed inside a specialization").with_code("E1507");
    }
    templates_.insert(id);
    if (auto source = SourceMap::global().find(decl.span.file)) {
        const auto text = source->text().substr(decl.span.offset, decl.span.length);
        set_attribute(symbol(id), AttributeId::ComptimeTemplate, attribute_text(std::string(text)));
    }
}

// Imported constants may contain literal constructors but never arbitrary
// loads, branches, or calls supplied by an artifact.
bool Lowering::constant_tree(const IrNode& value) const {
    if (!value.body.empty() || !value.alternative.empty()) return false;
    switch (value.op) {
    case IrOp::Integer: case IrOp::Boolean: case IrOp::String: case IrOp::ReinterpretFloat:
    case IrOp::Collection: case IrOp::Tuple: case IrOp::EnumConstruct: case IrOp::AnyPack:
        break;
    case IrOp::Reference:
        if (value.symbol >= program_.symbols.size() ||
            (symbol(value.symbol).kind != SymbolKind::Variant && symbol(value.symbol).kind != SymbolKind::Module))
            return false;
        break;
    case IrOp::Allocate:
        if (value.type.kind != TypeKind::Record) return false;
        break;
    case IrOp::VirtualCall: {
        if (value.symbol >= program_.symbols.size()) return false;
        const auto file = source_file(program_, value.symbol);
        if (file == no_symbol || symbol(file).library_path != "std/collections/frozen.nra" ||
            symbol(value.symbol).name != "copy_of_list") return false;
        break;
    }
    default: return false;
    }
    return std::ranges::all_of(value.operands, [&](const auto& part) { return constant_tree(part); });
}

// A snapshot is a preorder sequence of data, never an executable Reflect
// operation. Keep ordinary literal subtrees in typed helpers so that the
// normal verifier and linker check their representations. Descriptors use
// the subject type and position, since ordinals belong to one build.
void Lowering::save_snapshot(SymbolId id, const IrNode& value) {
    std::vector<IrAttributeValue> rows;
    const auto owner = symbol(id).owner;
    const auto save = [&](auto&& self, const IrNode& v, bool inferred) -> void {
        std::vector<IrAttributeValue> symbols, types;
        std::string kind;
        auto count = v.operands.size();
        if (!contains_object(v)) {
            const auto fn = add(SymbolKind::Function, "$snapshot_" + std::to_string(id) + "_" +
                                std::to_string(rows.size()), v.span, owner);
            symbol(fn).type = v.type;
            symbol(fn).constant = symbol(fn).has_body = true;
            set_attribute(symbol(fn), AttributeId::ComptimeOnly, attribute_bool(true));
            auto ret = node(IrOp::Return, v.span);
            ret.operands.push_back(v);
            program_.bodies.push_back({fn, {std::move(ret)}});
            symbols.push_back(attribute_symbol(fn));
            kind = "literal";
            count = 0;
        } else if (v.op == IrOp::Reflect && !v.type_arguments.empty()) {
            kind = "descriptor";
            types.push_back(attribute_type(v.type_arguments.front()));
            count = 0;
            for (const auto& slot : v.body)
                if (symbol(slot.symbol).name == "index")
                    count = std::stoull(slot.operands.front().text);
        } else if (v.op == IrOp::Reflect) {
            const auto file = source_file(program_, v.symbol);
            if (file != no_symbol && symbol(file).library_path == "std/reflect/internal/model.nra") {
                // Use the fields of the inferred library type, without
                // referring to any internal declaration from an attribute.
                kind = "metadata";
                for (const auto& slot : v.body) {
                    if (symbol(slot.symbol).name != "type_ordinal") continue;
                    const auto& text = slot.operands.front().text;
                    if (!text.starts_with('-') && std::stoull(text) < descriptor_table_.types.size())
                        types.push_back(attribute_type(descriptor_table_.types.at(std::stoull(text))));
                }
            } else {
                kind = "object";
                symbols.push_back(attribute_symbol(v.symbol));
                for (const auto& slot : v.body) symbols.push_back(attribute_symbol(slot.symbol));
            }
            count = v.body.size();
        } else {
            if (v.op == IrOp::Collection) kind = "collection";
            else if (v.op == IrOp::Tuple) kind = "tuple";
            else if (v.op == IrOp::Allocate) kind = "record";
            else if (v.op == IrOp::EnumConstruct) kind = "variant";
            else if (v.op == IrOp::AnyPack) kind = "any";
            else if (v.op == IrOp::VirtualCall) kind = "frozen";
            else throw Diagnostic(v.span, "invalid compile-time aggregate").with_code("E1504");
            if (v.symbol != no_symbol) symbols.push_back(attribute_symbol(v.symbol));
        }
        // A void cell inherits the binding or component type. In
        // particular an inferred member can have a library-private type.
        rows.push_back(attribute_list({attribute_text(kind), attribute_type(inferred ? void_type : v.type),
                        attribute_list(std::move(symbols)), attribute_list(std::move(types)), attribute_unsigned(count)}));
        if (kind == "object" || kind == "metadata") {
            for (const auto& slot : v.body) self(self, slot.operands.front(), kind == "metadata");
        } else if (kind != "literal" && kind != "descriptor") {
            for (const auto& part : v.operands) self(self, part, kind == "tuple" || kind == "collection");
        }
    };
    save(save, value, true);
    set_attribute(symbol(id), AttributeId::ComptimeSnapshot, attribute_list(std::move(rows)));
}

IrNode Lowering::load_snapshot(const IrSymbol& item, const IrAttributeValue& data) {
    const auto invalid = [&] {
        return Diagnostic(item.span, "invalid compile-time snapshot in imported NeuraIR").with_code("E0706");
    };
    std::size_t cursor = 0;
    const auto read = [&](auto&& self, const IrType* expected) -> IrNode {
        const Nest nest(*this, item.span);
        if (cursor >= data.items.size() || cursor >= build_.cells) throw invalid();
        const auto& row = data.items[cursor++].items;
        const auto& kind = row[0].text;
        if ((row[1].type == void_type) != (expected != nullptr)) throw invalid();
        const auto& type = expected ? *expected : row[1].type;
        const auto& ids = row[2].items;
        const auto& types = row[3].items;
        const auto count = row[4].integer;
        for (const auto& s : ids) if (s.symbol >= program_.symbols.size()) throw invalid();
        if (kind == "descriptor") {
            if (!ids.empty() || types.size() != 1 || type.kind != TypeKind::Object ||
                type.symbol >= program_.symbols.size()) throw invalid();
            const auto& cls = symbol(type.symbol);
            const auto descriptor = own_member(cls.owner, "TypeDescriptor");
            if (descriptor == no_symbol || !descriptor_operation(program_, own_member(descriptor, "init")))
                throw invalid();
            descriptor_table_.constructor = own_member(descriptor, "init");
            auto value = fold(descriptor_node(&types.front().type, 0, item.span), item.span);
            if (cls.name != "TypeDescriptor") {
                const auto list = cls.name == "FieldInfo" ? "fields" : cls.name == "VariantInfo" ? "variants" :
                                  cls.name == "MethodInfo" ? "methods" : cls.name == "ConstructorInfo" ? "constructors" : "";
                const auto slot = std::ranges::find(value.body, own_member(descriptor, list), &IrNode::symbol);
                if (slot == value.body.end() || count >= slot->operands.front().operands.size()) throw invalid();
                auto selected = slot->operands.front().operands[count];
                value = std::move(selected);
            } else if (count) throw invalid();
            if (value.type != type) throw invalid();
            return value;
        }
        if (count > data.items.size() - cursor) throw invalid();
        if (kind == "metadata") {
            if (!expected || type.kind != TypeKind::Object || type.symbol >= program_.symbols.size() ||
                !ids.empty() || types.size() > 1) throw invalid();
            const auto file = source_file(program_, type.symbol);
            if (file == no_symbol || symbol(file).library_path != "std/reflect/internal/model.nra") throw invalid();
            const auto fields = record_fields(program_, type.symbol);
            if (fields.size() != count) throw invalid();
            auto result = node(IrOp::Reflect, item.span, type);
            result.symbol = type.symbol;
            result.text = "object";
            for (auto field : fields) {
                auto slot = node(IrOp::Initialize, item.span);
                slot.symbol = field;
                auto part = self(self, &symbol(field).type);
                if (symbol(field).name == "type_ordinal" && !types.empty())
                    part.text = std::to_string(describe_static_type(program_, descriptor_table_, types[0].type, item.span));
                slot.operands.push_back(std::move(part));
                result.body.push_back(std::move(slot));
            }
            return result;
        }
        if (!types.empty()) throw invalid();
        if (kind == "literal") {
            if (ids.size() != 1 || count) throw invalid();
            const auto fn = ids.front().symbol;
            const auto body = std::ranges::find(program_.bodies, fn, &IrBody::owner);
            if (symbol(fn).owner != item.owner || !symbol(fn).name.starts_with("$snapshot_") ||
                !has_attribute(symbol(fn), AttributeId::ComptimeOnly) || body == program_.bodies.end() ||
                body->instructions.size() != 1 || body->instructions.front().op != IrOp::Return ||
                body->instructions.front().operands.size() != 1) throw invalid();
            const auto& literal = body->instructions.front().operands.front();
            if (literal.type != type || !constant_tree(literal)) throw invalid();
            return literal;
        }
        auto result = node(IrOp::Reflect, item.span, type);
        if (kind == "object") {
            if (type.kind != TypeKind::Object || ids.size() != count + 1 ||
                symbol(ids.front().symbol).kind != SymbolKind::Class) throw invalid();
            result.text = "object";
            result.symbol = ids.front().symbol;
            for (std::size_t i = 1; i < ids.size(); ++i) {
                auto slot = node(IrOp::Initialize, item.span);
                slot.symbol = ids[i].symbol;
                if (symbol(slot.symbol).kind != SymbolKind::Field) throw invalid();
                slot.operands.push_back(self(self, nullptr));
                result.body.push_back(std::move(slot));
            }
            return result;
        }
        if (kind == "tuple" && type.kind == TypeKind::Tuple && count == type.arguments.size())
            result.op = IrOp::Tuple;
        else if (kind == "collection" && collection(type)) result.op = IrOp::Collection;
        else if (kind == "any" && type.kind == TypeKind::Any && count == 1) result.op = IrOp::AnyPack;
        else if (kind == "variant" && type.kind == TypeKind::Enum && ids.size() == 1 &&
                 symbol(ids.front().symbol).kind == SymbolKind::Variant && symbol(ids.front().symbol).owner == type.symbol)
            result.op = IrOp::EnumConstruct;
        else if (kind == "record" && type.kind == TypeKind::Record && ids.size() == 1 &&
                 ids.front().symbol == own_member(type.symbol, "init")) result.op = IrOp::Allocate;
        else if (kind == "frozen" && type.kind == TypeKind::Object && count == 2 && ids.size() == 1 &&
                 type.symbol < program_.symbols.size() && has_tag(symbol(type.symbol), TagId::Frozen)) {
            self(self, nullptr);
            return frozen_literal(type, self(self, nullptr), item.span);
        } else throw invalid();
        if (result.op == IrOp::EnumConstruct || result.op == IrOp::Allocate) result.symbol = ids.front().symbol;
        else if (!ids.empty()) throw invalid();
        for (std::size_t i = 0; i < count; ++i) {
            const auto* part = kind == "tuple" ? &type.arguments[i] :
                               kind == "collection" ? &type.arguments.front() : nullptr;
            result.operands.push_back(self(self, part));
        }
        return result;
    };
    auto value = read(read, &item.type);
    if (cursor != data.items.size() || value.type != item.type || !contains_snapshot(value)) throw invalid();
    return value;
}

void Lowering::load_comptime(SymbolId id) {
    const auto& item = symbol(id);
    if (has_attribute(item, AttributeId::ComptimeOnly)) compile_only_.insert(id);
    if (has_attribute(item, AttributeId::ComptimeTypes)) {
        if (!compile_only_.contains(id))
            throw Diagnostic(item.span, "invalid type result in imported NeuraIR").with_code("E0706");
        type_functions_.insert(id);
    }
    if (const auto* attr = find_attribute(item, AttributeId::ComptimeSnapshot))
        constants_[id] = load_snapshot(item, attr->value);
    if (const auto* attr = find_attribute(item, AttributeId::ComptimeValue)) {
        const auto fn = attr->value.symbol;
        const auto body = std::ranges::find(program_.bodies, fn, &IrBody::owner);
        if (fn >= program_.symbols.size() || symbol(fn).kind != SymbolKind::Function ||
            symbol(fn).name != "$comptime_" + item.name || !symbol(fn).parameters.empty() ||
            body == program_.bodies.end() || body->instructions.size() != 1 ||
            body->instructions.front().op != IrOp::Return || body->instructions.front().operands.size() != 1 ||
            item.type != body->instructions.front().operands.front().type || symbol(fn).owner != item.owner ||
            !constant_tree(body->instructions.front().operands.front()))
            throw Diagnostic(item.span, "invalid comptime value in imported NeuraIR").with_code("E0706");
        constants_[id] = body->instructions.front().operands.front();
    }
    if (const auto* attr = find_attribute(item, AttributeId::ComptimeTemplate)) {
        auto parsed = parse(lex(attr->value.text, "<comptime " + item.name + ">"));
        if (item.kind == SymbolKind::Module) {
            if (parsed.statements.size() != 1 || !parsed.statements.front().declaration ||
                parsed.statements.front().declaration->kind != DeclKind::Module ||
                parsed.statements.front().declaration->name != item.name || item.constant)
                throw Diagnostic(item.span, "invalid module contract in imported NeuraIR").with_code("E0706");
            template_files_storage_.push_back(std::move(parsed));
            const auto& declaration = *template_files_storage_.back().statements.front().declaration;
            declare_contract(id, declaration);
            if (!contracts_.contains(id))
                throw Diagnostic(item.span, "missing requirements in imported NeuraIR").with_code("E0706");
            return;
        }
        if (parsed.statements.size() != 1 || !parsed.statements.front().declaration ||
            parsed.statements.front().declaration->name != item.name ||
            (item.kind == SymbolKind::Function && (parsed.statements.front().declaration->kind != DeclKind::Function ||
             !parsed.statements.front().declaration->has_body)) ||
            (item.kind != SymbolKind::Function && item.kind != SymbolKind::Alias))
            throw Diagnostic(item.span, "invalid comptime template in imported NeuraIR").with_code("E0706");
        const auto& decl = *parsed.statements.front().declaration;
        if (decl.host_binding || (decl.generics.empty() && !decl.comptime && std::ranges::none_of(decl.parameters, [](const Parameter& p) {
                                      return p.comptime.has_value();
                                  })) ||
            (item.kind == SymbolKind::Alias && decl.kind != DeclKind::Class && decl.kind != DeclKind::Enum &&
             decl.kind != DeclKind::Interface))
            throw Diagnostic(item.span, "invalid comptime declaration in imported NeuraIR").with_code("E0706");
        template_files_storage_.push_back(std::move(parsed));
        if (decl.comptime && decl.type && decl.type->name == "type") type_functions_.insert(id);
        entries_[id].declaration = template_files_storage_.back().statements.front().declaration.get();
        templates_.insert(id);
    }
}

void Lowering::load_instance(SymbolId id) {
    const auto* attr = find_attribute(symbol(id), AttributeId::ComptimeInstance);
    if (!attr) return;
    const auto target = attr->value.items[0].symbol;
    const auto& args = attr->value.items[1].items;
    const auto invalid = [&] {
        return Diagnostic(symbol(id).span, "invalid compile-time instance in imported NeuraIR").with_code("E0706");
    };
    if (!templates_.contains(target) || !entries_[target].declaration ||
        entries_[target].declaration->generics.size() != args.size()) throw invalid();
    std::string key;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& type = args[i].items[0].type;
        const auto& data = args[i].items[1].items;
        if (data.size() != (entries_[target].declaration->generics[i].comptime ? 1u : 0u)) throw invalid();
        if (data.empty()) {
            instance_inputs_[id].push_back({type, {}});
            key_part(key, type_identity(type));
            continue;
        }
        const auto helper = data.front().symbol;
        const auto body = std::ranges::find(program_.bodies, helper, &IrBody::owner);
        if (!compile_only_.contains(helper) || symbol(helper).owner != symbol(target).owner ||
            !symbol(helper).name.starts_with("$input_") || body == program_.bodies.end() ||
            body->instructions.size() != 1 || body->instructions.front().op != IrOp::Return ||
            body->instructions.front().operands.size() != 1) throw invalid();
        const auto& value = body->instructions.front().operands.front();
        if (value.type != type || !constant_tree(value)) throw invalid();
        instance_inputs_[id].push_back({type, value});
        key_value(key, value);
    }
    specializations_.emplace(std::pair{target, key}, id);
    instances_.insert(id);
}

SymbolId Lowering::specialize_type(SymbolId target, const std::vector<TypeSyntax>& args, const Span& at, Context ctx) {
    const auto& decl = *entries_[target].declaration;
    if (args.size() != decl.generics.size())
        throw Diagnostic(at, "wrong number of generic arguments for " + decl.name).with_code("E0417");
    const auto owner = symbol(target).owner;
    auto scope = context(owner);
    scope.scopes.emplace_back();
    std::map<std::string, IrNode> values;
    std::map<std::string, IrType> types;
    std::string key;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& p = decl.generics[i];
        const auto& arg = args[i];
        if (p.comptime) {
            if (p.bounds.size() != 1 || p.bounds[0].name == "type")
                throw Diagnostic(p.span, "expected a comptime value type").with_code("E1501");
            bind_inputs(scope, target, at, types, values);
            auto expected = type(p.bounds[0], scope);
            const auto v = evaluate(value_argument(arg), ctx, &expected);
            if (ctx.abstract && !constant_tree(v))
                dependent_use(arg.span, "a value argument here depends on a template parameter");
            values.emplace(p.name, v);
            key_value(key, v);
        } else {
            auto t = type(arg, ctx);
            if (ctx.abstract && has_type_parameter(t))
                dependent_use(arg.span, "a type argument here depends on a template parameter");
            key_part(key, type_identity(t));
            types.emplace(p.name, std::move(t));
        }
    }
    bind_inputs(scope, target, at, types, values);
    check_inputs(decl, types, scope, at);
    auto [slot, fresh] = specializations_.try_emplace({target, key}, no_symbol);
    if (!fresh) return slot->second;
    if (specializations_.size() > SpecializationLimits{}.max_instances)
        throw Diagnostic(at, "generic specialization creates more than " +
                             std::to_string(SpecializationLimits{}.max_instances) + " instances")
            .with_code("E0808").label("instantiates '" + decl.name + "'");
    std::string display = decl.name + "<";
    for (const auto& p : decl.generics) {
        if (display.back() != '<') display += ", ";
        if (!p.comptime) display += describe(types.at(p.name));
        else {
            const auto& input = values.at(p.name);
            if (input.op == IrOp::Integer || input.op == IrOp::Boolean) display += input.text;
            else if (input.op == IrOp::String) display += "\"" + input.text + "\"";
            else display += "$" + std::to_string(specializations_.size());
        }
    }
    display += ">";
    if (own_member(owner, display) != no_symbol) display += "$" + std::to_string(specializations_.size());
    const auto id = declare(decl, owner, SymbolKind::Global, std::move(display));
    slot->second = id;
    instances_.insert(id);
    // Retain the abstract argument list in the artifact. The linker can
    // remap both nominal types and values (including enum constructors).
    std::vector<IrAttributeValue> arguments;
    for (const auto& p : decl.generics) {
        std::vector<IrAttributeValue> data;
        if (p.comptime) {
            const auto& input = values.at(p.name);
            if (contains_snapshot(input))
                throw Diagnostic(at, "a nominal value argument must be serializable").with_code("E1504");
            instance_inputs_[id].push_back({input.type, input});
            const auto helper = add(SymbolKind::Function, "$input_" + std::to_string(id) + "_" + p.name, at, owner);
            symbol(helper).type = input.type;
            symbol(helper).constant = symbol(helper).has_body = true;
            set_attribute(symbol(helper), AttributeId::ComptimeOnly, attribute_bool(true));
            auto ret = node(IrOp::Return, at);
            ret.operands.push_back(input);
            program_.bodies.push_back({helper, {std::move(ret)}});
            data.push_back(attribute_symbol(helper));
        } else instance_inputs_[id].push_back({types.at(p.name), {}});
        arguments.push_back(attribute_list({attribute_type(instance_inputs_[id].back().type),
                                            attribute_list(std::move(data))}));
    }
    if (has_attribute(symbol(target), AttributeId::ComptimeTemplate))
        set_attribute(symbol(id), AttributeId::ComptimeInstance,
                      attribute_list({attribute_symbol(target), attribute_list(std::move(arguments))}));
    for (const auto& [name, t] : types) {
        auto alias = add(SymbolKind::Alias, name, at, id);
        symbol(alias).type = t;
        entries_[id].names.emplace(name, alias);
    }
    for (const auto& [name, v] : values) {
        auto local = add(SymbolKind::Local, name, at, id);
        symbol(local).constant = true;
        symbol(local).type = v.type;
        constants_[local] = v;
        entries_[id].names.emplace(name, local);
    }
    resolve(id);
    lower_declaration(id);
    return id;
}

IrNode Lowering::descriptor_node(const IrType* type, int ordinal, const Span& at) {
    if (type) ordinal = describe_static_type(program_, descriptor_table_, *type, at);
    else if (descriptor_table_.types.empty()) describe_static_type(program_, descriptor_table_, int32_type, at);
    auto index = node(IrOp::Integer, at, int32_type);
    if (ordinal < 0) {
        index.text = std::to_string(descriptor_table_.types.size());
        return index;
    }
    const auto init = descriptor_table_.constructor;
    if (init == no_symbol || !descriptor_table_.descriptions.contains(ordinal))
        throw Diagnostic(at, "invalid compile-time descriptor ordinal").with_code("E1505");
    auto result = node(IrOp::Allocate, at, symbol(symbol(init).owner).type);
    result.symbol = init;
    index.text = std::to_string(ordinal);
    auto data = node(IrOp::String, at, string_type);
    data.text = descriptor_table_.descriptions.at(ordinal);
    result.operands = {std::move(index), std::move(data)};
    return result;
}

// Defer just the first-store decision until selection is known. Ordinary
// const bindings and other places still go through place() immediately.
bool Lowering::selected_assignment(const Expr& expr, const IrNode& destination, const Context& ctx) {
    if (!decisions_.contains(ctx.function)) return deferred_assignments_.contains(&expr);
    if (destination.op != IrOp::Load && destination.op != IrOp::Field) return false;
    if (destination.symbol == no_symbol || !deferred_binding(symbol(destination.symbol))) return false;
    if (!ctx.untaken) pending_assignments_[ctx.function].insert(&expr);
    return true;
}

IrType Lowering::table(const IrType& key, const IrType& value, const Span& at) {
    if (key != bool_type && (key.kind != TypeKind::Enum || !key.arguments.empty() ||
                             instances_.contains(key.symbol) || enum_variants(key.symbol).empty()))
        throw Diagnostic(at, "a table key must be bool or a non-generic enum").with_code("E0414");
    if (value.kind == TypeKind::Void || is_primitive_reference(value) || scope_bound(value))
        throw Diagnostic(at, "invalid table value type").with_code("E0416");
    return {TypeKind::List, "$table", key.symbol, {value}};
}

IrNode Lowering::table_literal(const Expr& expr, Context& ctx, const IrType* expected) {
    const auto& at = expr.span;
    std::optional<IrType> key, element;
    if (!expr.type_arguments.empty()) {
        if (expr.type_arguments.size() != 2)
            throw Diagnostic(at, "table expects key and value types").with_code("E0417");
        key = type(expr.type_arguments[0], ctx);
        element = type(expr.type_arguments[1], ctx);
    } else if (expected && table_type(*expected)) {
        key = expected->symbol == no_symbol ? bool_type : symbol(expected->symbol).type;
        element = expected->arguments.front();
    }
    if (expr.operands.empty()) throw Diagnostic(at, "empty table has no keys").with_code("E0412");
    std::vector<std::string> keys;
    std::map<std::string, std::size_t> positions;
    std::optional<std::size_t> fallback;
    auto result = node(IrOp::ScopedValue, at);
    std::vector<IrNode> entries;
    for (std::size_t i = 0; i < expr.operands.size(); ++i) {
        const auto& label = expr.labels.at(i);
        const auto& site = expr.label_spans.at(i);
        const bool wildcard = label == "_";
        std::string name = label;
        if (wildcard) {
            if (i + 1 != expr.operands.size())
                throw Diagnostic(site, "the default table arm must be last").with_code("E0412");
            fallback = i;
        } else {
            IrType actual = bool_type;
            if (name != "true" && name != "false") {
                const auto dot = name.rfind('.');
                if (dot == std::string::npos)
                    throw Diagnostic(site, "a table key requires a qualified variant").with_code("E0412");
                TypeSyntax syntax{};
                syntax.span = site;
                syntax.name = name.substr(0, dot);
                actual = type(syntax, ctx);
                name.erase(0, dot + 1);
            }
            if (key) require_type(actual, *key, site);
            else key = actual;
            if (const auto [earlier, added] = positions.emplace(name, i); !added)
                throw Diagnostic(site, "duplicate table key '" + name + "'").with_code("E0412")
                    .label(expr.label_spans[earlier->second], "first given here");
        }
        if (!key) throw Diagnostic(site, "cannot infer the table key type").with_code("E0419");
        auto entry = value(expr.operands[i], ctx, element ? &*element : nullptr);
        if (!element) element = entry.type;
        if (!i) {
            result.type = table(*key, *element, at);
            if (*key == bool_type) keys = {"false", "true"};
            else for (auto variant : enum_variants(key->symbol)) keys.push_back(symbol(variant).name);
        }
        if (!wildcard && std::ranges::find(keys, name) == keys.end())
            throw Diagnostic(site, "unknown table key '" + name + "'").with_code("E0412");
        // Save every value in source order before arranging by tag. The
        // default is evaluated once even when many keys use it.
        entries.push_back(save_temporary(std::move(entry), result.body, ctx, "$entry"));
    }
    if (fallback && positions.size() == keys.size())
        throw Diagnostic(expr.label_spans.back(), "unreachable default table arm").with_code("E0412");
    auto data = node(IrOp::Collection, at, result.type);
    std::string missing;
    for (const auto& name : keys) {
        if (positions.contains(name)) data.operands.push_back(entries[positions.at(name)]);
        else if (fallback) data.operands.push_back(entries[*fallback]);
        else missing += (missing.empty() ? "" : ", ") + name;
    }
    if (!missing.empty()) throw Diagnostic(at, "missing table keys: " + missing).with_code("E0412");
    result.body.push_back(std::move(data));
    return result;
}

IrNode Lowering::table_lookup(const Expr& expr, Context& ctx, IrNode receiver) {
    const auto& at = expr.span;
    const auto key = receiver.type.symbol == no_symbol ? bool_type : symbol(receiver.type.symbol).type;
    auto input = value(expr.operands[1], ctx, &key);
    auto index = node(IrOp::ScopedValue, at, uint32_type);
    const auto number = [&](std::size_t n) {
        auto item = node(IrOp::Integer, at, uint32_type);
        item.text = std::to_string(n);
        return item;
    };
    if (key == bool_type) {
        index.op = IrOp::SelectValue;
        index.operands.push_back(std::move(input));
        index.body.push_back(number(1));
        index.alternative.push_back(number(0));
    } else if (has_enum_payload(program_, key.symbol)) {
        index.op = IrOp::EnumTag;
        index.operands.push_back(std::move(input));
    } else {
        auto saved = save_temporary(std::move(input), index.body, ctx, "$key");
        auto result = save_temporary(number(0), index.body, ctx, "$ordinal", false);
        auto variants = enum_variants(key.symbol);
        for (std::size_t i = 1; i < variants.size(); ++i) {
            auto variant = node(IrOp::Reference, at, key);
            variant.symbol = variants[i];
            auto equal = node(IrOp::Binary, at, bool_type);
            equal.text = "==";
            equal.operands = {saved, std::move(variant)};
            auto test = node(IrOp::Branch, at);
            test.operands.push_back(std::move(equal));
            auto store = node(IrOp::Store, at);
            store.operands = {result, number(i)};
            test.body.push_back(std::move(store));
            index.body.push_back(std::move(test));
        }
        index.body.push_back(std::move(result));
    }
    auto result = node(IrOp::Index, at, receiver.type.arguments.front());
    result.operands = {std::move(receiver), std::move(index)};
    return result;
}

void Lowering::declare_contract(SymbolId id, const Declaration& decl) {
    const auto requirement = [](const Declaration& d) {
        return d.kind == DeclKind::Binding && d.constant && !d.last && d.type && !d.initializer;
    };
    if (decl.constant || !std::ranges::any_of(decl.members, requirement)) return;
    std::set<std::string> names;
    std::string source = "let " + decl.name + " = module (\n";
    const auto file = SourceMap::global().find(decl.span.file);
    for (const auto& member : decl.members) {
        if (!names.insert(member.name).second)
            throw Diagnostic(member.span, "duplicate declaration of '" + member.name + "'").with_code("E0302");
        if (!requirement(member) && member.kind != DeclKind::Function) continue;
        if (member.host_binding || (requirement(member) && !member.exported))
            throw Diagnostic(member.span, "a module requirement must be an exported declaration").with_code("E0502");
        if (member.comptime && member.type && member.type->name == "type" && requirement(member))
            throw Diagnostic(member.span, "an associated type is declared with const").with_code("E1501");
        deferred_members_.insert(&member);
        contracts_[id].push_back(&member);
        if (file) {
            source += file->text().substr(member.span.offset, member.span.length);
            source += "\n";
        }
    }
    if (file && !has_attribute(symbol(id), AttributeId::ComptimeTemplate))
        set_attribute(symbol(id), AttributeId::ComptimeTemplate, attribute_text(source + ");"));
}

void Lowering::provide_contract(SymbolId id, const Declaration& decl) {
    const auto base = symbol(id).base;
    const auto& contract = contracts_.at(base);
    const auto at = decl.base->span;
    std::string missing;
    std::vector<std::pair<const Declaration*, SymbolId>> implementations;
    for (const auto* requirement : contract) {
        auto implementation = member(id, requirement->name, false);
        if (implementation == no_symbol) {
            if (requirement->kind == DeclKind::Function && requirement->has_body) continue;
            missing += (missing.empty() ? "" : ", ") + requirement->name;
            continue;
        }
        if (!symbol(implementation).exported && requirement->exported)
            throw Diagnostic(symbol(implementation).span, "a provider must export '" + requirement->name + "'")
                .with_code("E0502");
        implementations.emplace_back(requirement, implementation);
    }
    if (!missing.empty()) {
        if (decl.constant)
            throw Diagnostic(at, "incomplete module, missing " + missing).with_code("E0502");
        if (contracts_.contains(id))
            throw Diagnostic(at, "cannot add requirements before supplying " + missing).with_code("E0502");
        contracts_[id] = contract;
        return;
    }
    for (const auto* member : contract) {
        if (member->kind != DeclKind::Function || !member->has_body || own_member(id, member->name) != no_symbol)
            continue;
        auto method = declare(*member, id, SymbolKind::Function);
        supplied_functions_[id].push_back(method);
        contract_scopes_[method] = base;
    }
    auto scope = context(id);
    for (const auto& [requirement, target] : implementations) {
        resolve(target);
        const auto mismatch = [&] {
            return Diagnostic(symbol(target).span, "declaration does not satisfy module requirement '" +
                              requirement->name + "'").with_code("E0502").label(requirement->span, "required here");
        };
        if (requirement->kind == DeclKind::Binding && requirement->type->name == "type") {
            const auto kind = symbol(target).kind;
            if (kind != SymbolKind::Alias && !class_or_interface(kind) && kind != SymbolKind::Enum) throw mismatch();
            continue;
        }
        if (requirement->kind == DeclKind::Function) {
            if (symbol(target).kind != SymbolKind::Function || !symbol(target).has_body ||
                symbol(target).parameters.size() != requirement->parameters.size() ||
                compile_only_.contains(target) != requirement->comptime) throw mismatch();
            for (std::size_t i = 0; i < requirement->parameters.size(); ++i) {
                const auto t = type(requirement->parameters[i].type, scope);
                if (t != symbol(symbol(target).parameters[i]).type) throw mismatch();
            }
            for (const auto& tag : requirement->tags)
                if (tag.name == "Pure" && !has_tag(symbol(target), TagId::Pure)) throw mismatch();
        } else if (symbol(target).kind != SymbolKind::Global || !symbol(target).constant ||
                   (requirement->comptime && !constants_.contains(target))) throw mismatch();
        const auto expected = type(*requirement->type, scope);
        if (expected != symbol(target).type) throw mismatch();
    }
}

// A function template is type-checked at its declaration (Comptime.md,
// Untaken branches): its body is lowered once into a discarded copy whose
// type parameters are opaque, as an ordinary generic's are, and whose
// comptime and value parameters are typed locals with no value. Nothing is
// evaluated. A statement that needs one of those values, or a type made
// from them, and that names one of them (or a local computed from them) is
// only name-checked here; it is type-checked in each specialization.
// Return and definite-assignment analysis see only selected code, so they
// run per specialization too.
void Lowering::check_template(SymbolId id, const Declaration& decl) {
    if (decl.kind != DeclKind::Function || !decl.has_body || decl.generator) return;
    if (decl.initializer && decl.initializer->html_factory) return;
    const auto file = source_file(program_, id);
    if (file == no_symbol || !symbol(file).library_path.empty()) return;
    const auto symbol_mark = program_.symbols.size();
    SpeculativeDiagnostics warnings;
    struct Restore {
        Lowering& self;
        BoundNames names, typed;
        bool result;
        SymbolId opaque;
        ~Restore() {
            self.abstract_names_ = std::move(names);
            self.abstract_typed_ = std::move(typed);
            self.abstract_result_ = result;
            self.abstract_opaque_ = opaque;
        }
    } restore{*this, abstract_names_, abstract_typed_, abstract_result_, abstract_opaque_};
    // A template checked while another one is (lowering its declaration on
    // demand) starts with no names of its own.
    abstract_names_.clear();
    abstract_typed_.clear();
    abstract_result_ = false;
    const auto check = add(SymbolKind::Function, "$check$" + decl.name, decl.span, symbol(id).owner);
    abstract_.insert(check);
    instances_.insert(check);
    symbol(check).constant = true;
    symbol(check).has_body = true;
    symbol(check).attributes = symbol(id).attributes;
    std::erase_if(symbol(check).attributes, [](const auto& attr) { return attr.id == AttributeId::ComptimeTemplate; });
    entries_[check].declaration = &decl;
    entries_[check].resolution = Resolution::Pending;
    abstract_opaque_ = add(SymbolKind::TypeParameter, "$dependent", decl.span, check);
    symbol(abstract_opaque_).type = {TypeKind::TypeParameter, "$dependent", abstract_opaque_, {}};
    auto scope = context(check);
    scope.scopes.emplace_back();
    const auto bind = [&](const std::string& name, SymbolId input, bool typed) {
        entries_[check].names.emplace(name, input);
        scope.scopes.back()[name] = input;
        abstract_names_.insert(name);
        if (typed) abstract_typed_.insert(name);
    };
    const auto input = [&](const std::string& name, const TypeSyntax& syntax, const Span& at) {
        const auto local = add(SymbolKind::Local, name, at, check);
        symbol(local).constant = true;
        symbol(local).type = abstract_type(syntax, scope, name);
        abstract_inputs_.insert(local);
        bind(name, local, false);
    };
    for (const auto& p : decl.generics) {
        if (p.comptime) {
            if (p.bounds.size() == 1) input(p.name, p.bounds.front(), p.span);
            continue;
        }
        const auto generic = add(SymbolKind::TypeParameter, p.name, p.span, check);
        symbol(generic).type = {TypeKind::TypeParameter, p.name, generic, {}};
        bind(p.name, generic, true);
    }
    for (const auto& p : decl.generics) {
        if (p.comptime) continue;
        const auto generic = entries_[check].names.at(p.name);
        for (const auto& syntax : p.bounds) {
            SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
            try {
                auto bound = type(syntax, scope);
                if (bound.kind != TypeKind::Object) continue;
                if (!symbol(generic).bound) symbol(generic).bound = std::move(bound);
                else symbol(generic).additional_bounds.push_back(std::move(bound));
            } catch (const Diagnostic&) {
            }
        }
    }
    for (const auto& p : decl.parameters) if (p.comptime) input(p.name, p.type, p.span);
    // Its opaque types stay inside a generic declaration, as an unused
    // generic function's do, and so do those of the closures it makes.
    symbol(check).generics.push_back(abstract_opaque_);
    for (const auto& p : decl.generics)
        if (!p.comptime) symbol(check).generics.push_back(entries_[check].names.at(p.name));
    // A parameter written with a template parameter depends on it.
    const Mentions mentions{abstract_names_};
    std::vector<std::string> typed;
    for (const auto& p : decl.parameters) if (!p.comptime && mentions.type(p.type)) typed.push_back(p.name);
    abstract_names_.insert(typed.begin(), typed.end());
    abstract_typed_.insert(typed.begin(), typed.end());
    resolve(check);
    auto ctx = context(check);
    ctx.function = check;
    body(decl.body, ctx);
    // The copy is discarded: a function it created keeps an empty body, as
    // the template itself does, and nothing reaches the image.
    // A declaration elsewhere that the copy resolved is the program's own.
    const auto closures = std::string(stable_closure_prefix) + closure_owner_name(check);
    const auto inside = [&](SymbolId item) {
        for (std::set<SymbolId> seen; item != no_symbol && seen.insert(item).second; item = symbol(item).owner) {
            if (item == check) return true;
            if (item >= symbol_mark && symbol(item).kind == SymbolKind::Class && symbol(item).name.starts_with(closures))
                return true;
        }
        return false;
    };
    std::erase_if(program_.bodies, [&](const IrBody& item) { return item.owner >= symbol_mark && inside(item.owner); });
    const auto opaque = [&](auto&& self, const IrType& t) -> bool {
        if (t.kind == TypeKind::TypeParameter && t.symbol != no_symbol && inside(t.symbol)) return true;
        return std::ranges::any_of(t.arguments, [&](const IrType& part) { return self(self, part); });
    };
    for (auto created = symbol_mark; created < program_.symbols.size(); ++created) {
        if (!inside(created)) {
            // An input bound for a callee's signature check.
            if (opaque(opaque, symbol(created).type)) symbol(created).type = void_type;
            continue;
        }
        compile_only_.erase(created);
        type_functions_.erase(created);
        auto& item = symbol(created);
        if (item.kind != SymbolKind::Function) continue;
        item.type = void_type;
        item.parameters.clear();
        if (item.has_body) program_.bodies.push_back({created, {}});
    }
}

// A type of the template check, or an opaque type parameter when it needs
// a template input's value. A parameter of that type depends on it.
IrType Lowering::abstract_type(const TypeSyntax& syntax, const Context& ctx, const std::string& name) {
    SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
    try {
        return type(syntax, ctx);
    } catch (const Diagnostic&) {
        if (name.empty()) {
            abstract_result_ = true;
        } else {
            abstract_names_.insert(name);
            abstract_typed_.insert(name);
        }
        return symbol(abstract_opaque_).type;
    }
}

// A statement that fails needs a template input when it used one's value
// (dependent_use), or when it names a type parameter, a parameter written
// with a template parameter, or a local computed from those: the error is
// then left to each specialization. Any other error is the template's own.
void Lowering::abstract_statement(std::vector<IrNode>& instructions, const Statement& stmt, Context& context) {
    const bool typed = Mentions{abstract_typed_}.statement(stmt) ||
                       (abstract_result_ && stmt.kind == StmtKind::Return);
    const auto depth = context.scopes.size();
    const auto size = instructions.size();
    const auto failures = dependent_failures_;
    SpeculativeDiagnostics speculative(SpeculativeDiagnostics::Discard::All);
    try {
        append_statement(instructions, stmt, context);
    } catch (const Diagnostic&) {
        if (!typed && dependent_failures_ == failures) {
            speculative.commit();
            throw;
        }
        while (context.scopes.size() > depth) context.scopes.pop_back();
        instructions.resize(size);
        check_statement_names(stmt, context, abstract_names_);
        declared_names(stmt, abstract_names_);
        declared_names(stmt, abstract_typed_);
        return;
    }
    speculative.commit();
    if (typed) {
        declared_names(stmt, abstract_names_);
        declared_names(stmt, abstract_typed_);
    }
}

void Lowering::dependent_use(const Span& at, const std::string& message) {
    ++dependent_failures_;
    throw Diagnostic(at, message).with_code("E1501");
}
