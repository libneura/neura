// A fresh seed per law keeps the same stream under filtering, linking and
// unrelated declaration reordering. SplitMix64 uses unsigned arithmetic.
static constexpr std::uint64_t initial_seed = 0x6e657572612d6c77ULL;
std::uint64_t seed = initial_seed;
std::size_t first_trial = 0;
std::uint64_t draw() {
    auto word = (seed += 0x9e3779b97f4a7c15ULL);
    word = (word ^ (word >> 30)) * 0xbf58476d1ce4e5b9ULL;
    word = (word ^ (word >> 27)) * 0x94d049bb133111ebULL;
    return word ^ (word >> 31);
}

Value sample(const IrType& type, std::size_t trial, const Span& at, unsigned level = 0) {
    Guard guard(*this, at);
    if (level > 32) ill_typed(at, ".Tested could not construct a finite value of " + show_type(type));
    const auto random = draw();
    if (type == bool_type) return boolean((random & 1) != 0);
    if (const auto format = float_format(type)) {
        const auto sign = std::uint64_t{1} << (format->width() - 1);
        const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64 - format->width());
        const auto bits = trial == 0 ? 0 : trial == 1 ? sign : trial == 2 ? format->canonical_nan()
                                                                       : random & mask;
        return make({Head::Float, type, no_symbol, no_symbol, bits});
    }
    if (type.kind == TypeKind::String)
        return text_value(type, trial == 0 ? "" : trial == 1 ? "é" : std::to_string(random), at);
    if (const auto format = specified_integer_format(type)) {
        const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64 - format->bits);
        const auto sign = std::uint64_t{1} << (format->bits - 1);
        const auto upper = format->is_signed ? sign - 1 : mask;
        auto bits = trial == 0 ? 0 : trial == 1 ? upper : trial == 2 ? (format->is_signed ? sign : 1)
                                                                  : random & mask;
        if (format->is_signed && (bits & sign)) bits |= ~mask;
        return make({Head::Index, type, no_symbol, no_symbol, bits});
    }
    std::vector<Value> parts;
    SymbolId constructor = no_symbol;
    if (type.kind == TypeKind::Enum) {
        auto choices = variants(type);
        if (level >= 8 && std::ranges::any_of(choices, [&](SymbolId id) {
                return session.symbol(id, at).payload_types.empty(); }))
            std::erase_if(choices, [&](SymbolId id) { return !session.symbol(id, at).payload_types.empty(); });
        if (choices.empty()) ill_typed(at, ".Tested cannot sample an empty enum");
        constructor = choices[random % choices.size()];
        for (const auto& field : payload(type, constructor, at))
            parts.push_back(sample(field, trial, at, level + 1));
    } else if (type.kind == TypeKind::Tuple) {
        for (const auto& field : type.arguments) parts.push_back(sample(field, trial, at, level + 1));
    } else if (type.kind == TypeKind::Table) {
        for (const auto& field : constructor_types(type, no_symbol, at))
            parts.push_back(sample(field, trial, at, level + 1));
    } else if (type.kind == TypeKind::Object) {
        // Construct a live value through a real constructor, so a test
        // cannot accidentally fabricate fields outside its invariant.
        auto init = default_constructor(type.symbol);
        if (init == no_symbol) {
            for (SymbolId id = 0; id < session.program.symbols.size(); ++id) {
                const auto& member = session.program.symbols[id];
                if (member.owner == type.symbol && member.kind == SymbolKind::Function && member.name == "init") {
                    init = id;
                    break;
                }
            }
        }
        if (init != no_symbol)
            for (const auto argument : session.symbol(init, at).parameters)
                parts.push_back(sample(session.symbol(argument, at).type, trial, at, level + 1));
        return construct(type, init, parts, Scope{frame.module}, Mode::Unfold, at);
    } else {
        ill_typed(at, ".Tested cannot sample " + show_type(type));
    }
    return make({Head::Constructor, type, constructor, no_symbol, 0, std::move(parts)});
}

void run_samples(const Proposition& goal, const Scope& scope, std::size_t cases, const Span& at) {
    for (std::size_t trial = first_trial; trial < first_trial + cases; ++trial) {
        fuel = session.budget;
        auto branch = scope;
        for (const auto argument : frame.arguments) {
            const auto type = normal(argument).type;
            const auto candidate = type.kind == TypeKind::Object && !normal(argument).non_nil && (draw() & 1)
                ? make({Head::Nil, type}) : sample(type, trial, at);
            refine(branch, argument, candidate);
        }
        check_case(goal, branch, at, trial + 1);
    }
}

void check_case(const Proposition& goal, const Scope& scope, const Span& at, std::size_t trial = 0) {
    bool unknown = false;
    const auto valid = [&](const Proposition& hypothesis) {
        const auto result = closed_truth(hypothesis, scope, at);
        if (!result) unknown = true;
        return result != false;
    };
    for (const auto& [_, hypothesis] : scope.assumptions)
        if (!valid(hypothesis)) return;
    for (const auto& hypothesis : scope.unnamed)
        if (!valid(hypothesis)) return;
    const auto result = closed_truth(goal, scope, at);
    if (result == true) return;
    if (!result || unknown)
        ill_typed(at, std::string(trial ? ".Tested" : "decide") + " could not reduce the claim on this case");
    const auto name = qualified_law_name(session.program, frame.module) + "." + session.name(frame.law);
    const auto mode = trial ? ".Tested case " + std::to_string(trial) : "decide";
    auto error = Diagnostic(at, mode + " found a counterexample to '" + name + "'").with_code("E1401")
        .arg("law", name);
    for (std::size_t i = 0; i < frame.arguments.size(); ++i) {
        const auto argument = frame.arguments[i];
        const auto binder = normal(argument).symbol;
        const auto label = binder == no_symbol ? std::to_string(i + 1) : session.name(binder);
        error.note("argument " + label + " = " + show(argument, scope, at));
    }
    const auto trace = [&](const auto& self, const Proposition& claim) -> void {
        if (claim.kind == Term::Equal) {
            const auto side = [&](std::string label, Value item) {
                const auto before = show(item, scope, at, 0, false);
                const auto after = show(item, scope, at);
                error.note(label + ": " + before + " -> " + after);
            };
            side("left", claim.left);
            side("right", claim.right);
        } else {
            for (const auto& part : claim.parts) self(self, part);
        }
    };
    trace(trace, goal);
    error.note("remaining claim: " + show(goal, scope, at));
    throw error;
}
