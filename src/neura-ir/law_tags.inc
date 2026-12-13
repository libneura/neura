// An algebraic tag has just one interpretation. Use it both to produce
// ordinary law statements and to check that a serialized statement has not
// weakened or dropped a tagged requirement.
constexpr std::array algebraic_tags{TagId::Commutative, TagId::Associative, TagId::Idempotent};
constexpr std::array effect_tags{TagId::NoAlloc, TagId::NoTrap, TagId::Total};

std::string law_tag_name(TagId tag) {
    return std::string(find_tag(static_cast<std::uint16_t>(tag))->name);
}

bool repeats_law_tag(const IrProgram& program, SymbolId id, TagId tag) {
    std::set<SymbolId> seen;
    for (auto previous = program.symbols[id].overrides; previous < program.symbols.size();
         previous = program.symbols[previous].overrides) {
        if (!seen.insert(previous).second) invalid_law(program.symbols[id].span, "cyclic law tag inheritance");
        if (has_tag(program.symbols[previous], tag)) return true;
    }
    return false;
}

struct TagLaw {
    std::string name;
    Span span;
    IrType input;
    std::uint32_t count;
};

TagLaw tag_law(const IrProgram& program, SymbolId id, TagId tag) {
    const auto& item = program.symbols[id];
    const auto name = law_tag_name(tag);
    const auto span = tag_span(item, tag).value_or(item.span);
    if (item.owner >= program.symbols.size() || program.symbols[item.owner].kind != SymbolKind::Module)
        invalid_law(span, "." + name + " requires a module function");
    const bool unary = tag == TagId::Idempotent && item.parameters.size() == 1;
    if ((!unary && item.parameters.size() != 2) || item.variadic != VariadicKind::None ||
        !item.generics.empty() || item.type.kind == TypeKind::Void)
        invalid_law(span, "." + name + " requires a non-generic " +
                          (tag == TagId::Idempotent ? "unary or binary" : "binary") + " function with a result");
    const auto type = program.symbols.at(item.parameters.front()).type;
    if ((!unary && type != program.symbols.at(item.parameters.back()).type) ||
        (tag != TagId::Commutative && type != item.type))
        invalid_law(span, "." + name + " requires matching operand types" +
                          (tag == TagId::Commutative ? "" : " and result type"));
    const auto arity = tag == TagId::Associative ? 3u : tag == TagId::Commutative ? 2u : 1u;
    return {item.name + "." + name, span, type, arity};
}

LawTerm tagged_statement(const IrProgram& program, SymbolId function, TagId tag,
                         const TagLaw& spec, const std::vector<SymbolId>& parameters) {
    using Kind = LawTermKind;
    const auto& item = program.symbols[function];
    const auto at = spec.span;
    const auto variable = [&](std::uint32_t index) {
        return LawTerm{Kind::Variable, spec.input, at, no_symbol, no_symbol, index};
    };
    const auto call = [&](std::vector<LawTerm> terms) {
        return LawTerm{Kind::Call, item.type, at, function, no_symbol, 0, std::move(terms)};
    };
    const auto x = variable(0);
    const auto y = variable(1);
    const auto z = variable(2);
    LawTerm body{Kind::Equal, item.type, at};
    if (tag == TagId::Commutative)
        body.terms = {call({x, y}), call({y, x})};
    else if (tag == TagId::Associative)
        body.terms = {call({call({x, y}), z}), call({x, call({y, z})})};
    else if (item.parameters.size() == 1)
        body.terms = {call({call({x})}), call({x})};
    else
        body.terms = {call({x, x}), x};
    for (auto index = spec.count; index-- > 0;) {
        LawTerm binder{Kind::Forall, spec.input, at, parameters[index], no_symbol, index};
        binder.terms.push_back(std::move(body));
        body = std::move(binder);
    }
    return body;
}

void verify_tag_contracts(const IrProgram& program, const std::map<LawKey, IrLawRecord*>& records, std::size_t fuel) {
    const auto& symbols = program.symbols;
    std::map<std::pair<SymbolId, std::string>, SymbolId> declarations;
    for (const auto& [key, _] : records) {
        const auto& law = symbols[key.first];
        if (law.owner == key.second && !declarations.emplace(std::pair{law.owner, law.name}, key.first).second)
            invalid_law(law.span, "duplicate law declaration '" + law.name + "'");
    }
    std::unique_ptr<PurityAnalysis> effects;
    std::unique_ptr<LawCheckSession> totality;
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        const auto& item = symbols[id];
        if (item.kind != SymbolKind::Function) continue;
        for (const auto tag : algebraic_tags) {
            if (!has_tag(item, tag) || repeats_law_tag(program, id, tag)) continue;
            const auto spec = tag_law(program, id, tag);
            const auto found = declarations.find({item.owner, spec.name});
            if (found == declarations.end()) invalid_law(spec.span, "missing law for ." + law_tag_name(tag));
            const auto& law = symbols[found->second];
            const auto& record = *records.at({found->second, item.owner});
            if (law.exported != item.exported || law.parameters.size() != spec.count ||
                record.introductions != spec.count ||
                record.status != (item.has_body ? LawStatus::Proven : LawStatus::Abstract) ||
                !same_term(record.statement, tagged_statement(program, id, tag, spec, law.parameters)))
                invalid_law(spec.span, "incorrect law for ." + law_tag_name(tag));
        }
        if (!item.has_body && !item.external) continue;
        // Recompute from executable bodies even on import. Neither an
        // inherited tag nor a prebuilt module's own tag is evidence.
        std::set<SymbolId> seen;
        std::optional<bool> checked_total;
        std::string total_failure;
        for (auto target = id; target < symbols.size() && seen.insert(target).second; target = symbols[target].overrides) {
            const auto& contract = symbols[target];
            for (const auto tag : effect_tags) {
                if (!has_tag(contract, tag)) continue;
                if (!effects) effects = std::make_unique<PurityAnalysis>(program);
                const auto* facts = effects->summary(id);
                const bool proven = tag == TagId::NoAlloc ? facts && facts->allocation() == PurityAnalysis::Allocation::Free
                    : tag == TagId::NoTrap ? facts && !facts->traps : effects->total(id);
                if (proven) continue;
                // The effect summary conservatively marks even division by
                // two as a possible trap. Try the same symbolic checker as a
                // law, without assuming the tag currently being checked.
                if (tag != TagId::NoAlloc && facts && facts->allocation() == PurityAnalysis::Allocation::Free &&
                    effects->pure(id)) {
                    if (!totality) totality = std::make_unique<LawCheckSession>(program, fuel);
                    if (!checked_total) checked_total = totality->total_operation(id, &total_failure);
                    if (*checked_total) continue;
                }
                const auto at = tag_span(contract, tag).value_or(contract.span);
                auto error = Diagnostic(item.span, "cannot establish ." + law_tag_name(tag) + " for '" +
                                         qualified_law_name(program, id) + "'")
                    .with_code("E1411")
                    .label(at, "obligation declared here");
                if (tag == TagId::NoAlloc) error.with_code("E1410");
                if (tag == TagId::Total) error.with_code("E1413");
                if (facts) {
                    const auto& reason = tag == TagId::NoAlloc ? facts->allocates : facts->traps;
                    if (reason) error.label(reason->span, reason->operation);
                }
                if (tag != TagId::NoAlloc && !total_failure.empty())
                    error.note("checked as a law of every call: " + total_failure);
                throw error;
            }
        }
    }
}
