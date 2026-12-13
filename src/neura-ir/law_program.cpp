#include "law_program.hpp"

#include "law_core.hpp"
#include "integer.hpp"
#include "attributes.hpp"
#include "purity.hpp"
#include "tags.hpp"
#include "util/source_map.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <set>
#include <tuple>

namespace neura {
namespace {

using LawKey = std::pair<SymbolId, SymbolId>;

bool same_term(const LawTerm& a, const LawTerm& b) {
    return std::tie(a.kind, a.type, a.symbol, a.receiver, a.index, a.text) ==
               std::tie(b.kind, b.type, b.symbol, b.receiver, b.index, b.text) &&
           std::ranges::equal(a.terms, b.terms, same_term);
}

bool same_proof(const LawProof& a, const LawProof& b) {
    return std::tie(a.kind, a.symbol, a.receiver, a.index, a.bindings) ==
               std::tie(b.kind, b.symbol, b.receiver, b.index, b.bindings) &&
           std::ranges::equal(a.terms, b.terms, same_term) &&
           std::ranges::equal(a.proofs, b.proofs, same_proof);
}

bool same_abbreviation(const IrLawAbbreviation& a, const IrLawAbbreviation& b) {
    return a.name == b.name && a.binders == b.binders && same_term(a.value, b.value);
}

const Span& location(const std::map<SymbolId, Span>& spans, SymbolId id, const IrSymbol& fallback) {
    const auto found = spans.find(id);
    return found == spans.end() ? fallback.span : found->second;
}

[[noreturn]] void invalid_law(const Span& span, std::string text) {
    throw Diagnostic(span, std::move(text)).with_code("E1409");
}

#include "law_tags.inc"
#include "law_invariants.inc"

std::vector<SymbolId> lineage(const IrProgram& program, SymbolId module) {
    std::vector<SymbolId> chain;
    std::set<SymbolId> seen;
    for (auto current = module; current != no_symbol; current = program.symbols[current].base) {
        if (current >= program.symbols.size() || program.symbols[current].kind != SymbolKind::Module ||
            !seen.insert(current).second)
            invalid_law(program.symbols[module].span, "invalid module inheritance in a law record");
        chain.push_back(current);
    }
    return chain;
}

bool has_requirement(const IrProgram& program, const std::vector<SymbolId>& chain,
                         const std::vector<std::vector<SymbolId>>& children) {
    std::set<SymbolId> implemented;
    for (const auto scope : chain) {
        for (const auto id : children[scope]) {
            const auto& member = program.symbols[id];
            if (!member.exported) continue;
            const bool required = member.kind == SymbolKind::Function
                ? !member.has_body && !member.external : has_attribute(member, AttributeId::ModuleRequirement);
            if (required && !implemented.contains(id)) return true;
            if (required) continue;
            for (auto override_of = member.overrides; override_of != no_symbol;
                 override_of = program.symbols[override_of].overrides) {
                if (override_of >= program.symbols.size()) invalid_law(member.span, "invalid requirement target");
                if (!implemented.insert(override_of).second) break;
            }
        }
    }
    return false;
}

std::set<SymbolId> concrete_providers(const IrProgram& program) {
    const auto& symbols = program.symbols;
    std::set<SymbolId> result;
    std::set<SymbolId> bases;
    std::set<SymbolId> entry_requirements;
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        const auto& item = symbols[id];
        if (item.kind == SymbolKind::Module && item.base != no_symbol) bases.insert(item.base);
        if (item.kind != SymbolKind::Function || item.name != "main" || item.owner >= symbols.size()) continue;
        const auto& entry = symbols[item.owner];
        if (entry.kind != SymbolKind::Module || entry.name != "Entry" || entry.owner >= symbols.size()) continue;
        const auto& library = symbols[entry.owner];
        if (library.name == "Program" && library.owner < symbols.size() &&
            symbols[library.owner].library_path == "std/program.nra")
            entry_requirements.insert(id);
    }
    for (const auto& item : symbols) {
        if (item.kind != SymbolKind::Function || item.name != "main" || !item.has_body) continue;
        std::set<SymbolId> visited;
        for (auto related = item.overrides; related < symbols.size() && visited.insert(related).second;
             related = symbols[related].overrides) {
            if (!entry_requirements.contains(related)) continue;
            for (SymbolId module = 0; module < symbols.size(); ++module) {
                if (symbols[module].kind != SymbolKind::Module || bases.contains(module)) continue;
                const auto chain = lineage(program, module);
                if (std::ranges::find(chain, item.owner) != chain.end()) result.insert(module);
            }
            break;
        }
    }
    // A qualified module receiver fixes the provider. An unqualified call
    // through the current receiver can still dispatch in a derived module.
    const auto visit = [&](const auto& self, const IrNode& instruction) -> void {
        if (instruction.op == IrOp::VirtualCall && !instruction.operands.empty()) {
            const auto& receiver = instruction.operands.front();
            if (receiver.op == IrOp::Reference && receiver.type.kind == TypeKind::Module)
                result.insert(receiver.type.symbol);
        }
        for (const auto* region : {&instruction.operands, &instruction.body, &instruction.alternative})
            for (const auto& child : *region) self(self, child);
    };
    for (const auto& body : program.bodies)
        for (const auto& instruction : body.instructions) visit(visit, instruction);
    return result;
}

} // namespace

bool has_law_contracts(const IrProgram& program) {
    if (!program.laws.empty()) return true;
    for (const auto& item : program.symbols) {
        if (item.kind == SymbolKind::Law) return true;
        if (item.kind != SymbolKind::Function || item.attributes.empty()) continue;
        const auto tagged = [&](TagId id) { return has_tag(item, id); };
        if (std::ranges::any_of(algebraic_tags, tagged) || std::ranges::any_of(effect_tags, tagged)) return true;
    }
    return false;
}

void lower_law_tags(IrProgram& program, SymbolId first) {
    auto& symbols = program.symbols;
    const auto end = symbols.size();
    for (auto id = first; id < end; ++id) {
        if (symbols[id].kind != SymbolKind::Function || symbols[id].attributes.empty()) continue;
        for (const auto tag : algebraic_tags) {
            if (!has_tag(symbols[id], tag) || repeats_law_tag(program, id, tag)) continue;
            const auto spec = tag_law(program, id, tag);
            IrLawRecord record;
            record.law_symbol = symbols.size();
            record.owner = symbols[id].owner;
            record.introductions = spec.count;
            if (symbols[id].has_body) {
                record.status = LawStatus::Proven;
                record.certificate = LawProof{LawProofKind::Decide, spec.span};
            }
            IrSymbol law{};
            law.kind = SymbolKind::Law;
            law.name = spec.name;
            law.span = spec.span;
            law.owner = record.owner;
            law.type = {TypeKind::Void, "void", no_symbol, {}};
            law.constant = true;
            law.exported = symbols[id].exported;
            symbols.push_back(std::move(law));
            for (std::uint32_t index = 0; index < spec.count; ++index) {
                IrSymbol binder{};
                binder.kind = SymbolKind::Parameter;
                binder.name = index == 0 ? "x" : index == 1 ? "y" : "z";
                binder.owner = record.law_symbol;
                binder.span = spec.span;
                binder.constant = true;
                binder.type = spec.input;
                symbols[record.law_symbol].parameters.push_back(symbols.size());
                symbols.push_back(std::move(binder));
            }
            record.statement = tagged_statement(program, id, tag, spec, symbols[record.law_symbol].parameters);
            program.laws.push_back(std::move(record));
        }
    }
}

std::size_t tested_cases(const IrSymbol& law) {
    const auto text = tag_text(law, TagId::Tested, "cases").value_or("");
    std::size_t count = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), count);
    if (error != std::errc{} || end != text.data() + text.size() || !count || count > 1000000)
        invalid_law(tag_span(law, TagId::Tested).value_or(law.span),
                    ".Tested requires a case count from 1 to 1000000");
    return count;
}

std::vector<std::size_t> tested_laws(const IrProgram& program) {
    std::vector<std::size_t> result;
    if (program.laws.empty()) return result;
    std::vector<std::vector<SymbolId>> children(program.symbols.size());
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        if (const auto owner = program.symbols[id].owner; owner < children.size()) children[owner].push_back(id);
    }
    for (std::size_t i = 0; i < program.laws.size(); ++i) {
        const auto& law = program.laws[i];
        if (law.status == LawStatus::Tested && !has_requirement(program, lineage(program, law.owner), children))
            result.push_back(i);
    }
    return result;
}

std::string provider_law_name(const IrProgram& program, const IrLawRecord& record) {
    return qualified_law_name(program, record.owner) + "." + program.symbols[record.law_symbol].name;
}

std::string qualified_law_name(const IrProgram& program, SymbolId id) {
    std::string result = program.symbols[id].name;
    for (auto owner = program.symbols[id].owner;
         owner < program.symbols.size() && program.symbols[owner].kind == SymbolKind::Module;
         owner = program.symbols[owner].owner)
        result = program.symbols[owner].name + "." + result;
    return result;
}

std::set<SymbolId> law_purity_requirements(const IrProgram& program) {
    std::set<SymbolId> requirements;
    for (const auto& law : program.laws) {
        if (law.status != LawStatus::Abstract && law.status != LawStatus::Tested) continue;
        const auto walk = [&](const auto& self, const LawTerm& term) -> void {
            if (term.kind == LawTermKind::Call && term.symbol < program.symbols.size()) {
                const auto& function = program.symbols[term.symbol];
                if (function.kind == SymbolKind::Function && function.owner == law.owner &&
                    !function.has_body && !function.external)
                    requirements.insert(term.symbol);
            }
            for (const auto& child : term.terms) self(self, child);
        };
        walk(walk, law.statement);
        for (const auto& abbreviation : law.abbreviations) walk(walk, abbreviation.value);
    }
    return requirements;
}

bool same_law_record(const IrLawRecord& a, const IrLawRecord& b) {
    return a.law_symbol == b.law_symbol && a.owner == b.owner && a.status == b.status &&
           a.introductions == b.introductions && same_term(a.statement, b.statement) &&
           std::ranges::equal(a.abbreviations, b.abbreviations, same_abbreviation) &&
           a.footprint == b.footprint && a.certificate.has_value() == b.certificate.has_value() &&
           (!a.certificate || same_proof(*a.certificate, *b.certificate));
}

void check_program_laws(IrProgram& program, std::size_t fuel, LawCheckOrigin origin,
                        const LawCheckSites& sites) {
    if (!has_law_contracts(program)) return;
    const auto& symbols = program.symbols;
    std::map<LawKey, IrLawRecord*> records;
    std::vector<std::vector<SymbolId>> children(symbols.size());
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        const auto owner = symbols[id].owner;
        if (owner < symbols.size()) children[owner].push_back(id);
    }
    // Install every implicit proof before checking the first explicit
    // one. A forward reference to an inherited lemma must see its proof,
    // and an importer must recheck the recorded proof, never fill a gap.
    std::set<LawKey> implicit;
    if (origin == LawCheckOrigin::Source) {
        std::map<LawKey, std::size_t> existing;
        for (std::size_t i = 0; i < program.laws.size(); ++i)
            existing.emplace(LawKey{program.laws[i].law_symbol, program.laws[i].owner}, i);
        for (SymbolId module = 0; module < symbols.size(); ++module) {
            if (symbols[module].kind != SymbolKind::Module || symbols[module].base == no_symbol) continue;
            const auto chain = lineage(program, module);
            if (!symbols[module].constant && has_requirement(program, chain, children)) continue;
            for (const auto base : chain) {
                if (base == module) continue;
                for (const auto id : children[base]) {
                    if (symbols[id].kind != SymbolKind::Law || !symbols[id].exported ||
                        existing.contains({id, module})) continue;
                    for (const auto parent : chain) {
                        const auto found = existing.find({id, parent});
                        if (found == existing.end()) continue;
                        auto record = program.laws[found->second];
                        if (record.status == LawStatus::Proven) break;
                        record.owner = module;
                        record.footprint.clear();
                        if (record.status == LawStatus::Abstract) {
                            record.status = LawStatus::Proven;
                            record.certificate = LawProof{LawProofKind::Decide,
                                location(sites.bases, module, symbols[module])};
                            implicit.emplace(id, module);
                        }
                        program.laws.push_back(std::move(record));
                        break;
                    }
                }
            }
        }
    }
    for (auto& law : program.laws) {
        const auto& span = law.statement.span;
        if (law.law_symbol >= symbols.size() || symbols[law.law_symbol].kind != SymbolKind::Law ||
            law.owner >= symbols.size() ||
            (symbols[law.owner].kind != SymbolKind::Module && symbols[law.owner].kind != SymbolKind::Class) ||
            !records.emplace(LawKey{law.law_symbol, law.owner}, &law).second)
            invalid_law(span, "invalid or repeated law record");
        if (law.status == LawStatus::TrustedAxiom)
            throw Diagnostic(span, "trusted law axioms are deferred to Phase 2").with_code("E1421");
        if (law.certificate.has_value() != (law.status == LawStatus::Proven))
            invalid_law(span, "law status and proof certificate disagree");
        if ((law.status == LawStatus::Tested) != has_tag(symbols[law.law_symbol], TagId::Tested))
            invalid_law(span, "law status and .Tested tag disagree");
        if (law.status == LawStatus::Tested) (void)tested_cases(symbols[law.law_symbol]);
        std::set<std::string_view> names;
        for (const auto& abbreviation : law.abbreviations)
            if (!names.insert(abbreviation.name).second)
                invalid_law(abbreviation.value.span, "duplicate law abbreviation");
    }
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        const auto& item = symbols[id];
        if (item.kind != SymbolKind::Law) continue;
        if (!item.constant || !records.contains({id, item.owner}))
            invalid_law(item.span, "law symbol is missing its declaration record");
    }
    verify_tag_contracts(program, records, fuel);
    if (program.laws.empty()) return;
    const auto concrete = concrete_providers(program);
    for (const auto& [key, record] : records) {
        const auto& item = symbols[key.first];
        if (item.owner == key.second) {
            if (record->status == LawStatus::Abstract && symbols[key.second].constant)
                throw Diagnostic(item.span, "closed module cannot declare abstract law '" +
                                            qualified_law_name(program, key.first) + "'").with_code("E1416");
            if (record->status == LawStatus::Abstract && concrete.contains(key.second) &&
                !has_requirement(program, lineage(program, key.second), children))
                throw Diagnostic(item.span, "concrete module has no proof for '" +
                                            qualified_law_name(program, key.first) + "'").with_code("E1403")
                    .help("add a checked '| proof:' to the declaration");
            continue;
        }
        const auto chain = lineage(program, key.second);
        const auto original = records.find({key.first, item.owner});
        if (!item.exported || original == records.end() ||
            std::ranges::find(chain, item.owner) == chain.end() || record->status == LawStatus::Abstract ||
            record->introductions != original->second->introductions ||
            !std::ranges::equal(record->abbreviations, original->second->abbreviations, same_abbreviation) ||
            !same_term(record->statement, original->second->statement))
            invalid_law(record->statement.span, "a fulfillment must prove the inherited law's unchanged statement");
    }

    const auto inherited_failure = [&](const IrLawRecord& law, SymbolId module,
                                       const std::vector<SymbolId>& footprint, const Diagnostic& failure) {
        if (failure.code() == "E1406" || failure.code() == "E1414" || failure.code() == "E1415") return;
        SymbolId nearest_override = no_symbol;
        SymbolId changed_dependency = no_symbol;
        const auto depends_on = [&](SymbolId member) {
            std::set<SymbolId> seen;
            for (auto original = symbols[member].overrides;
                 original < symbols.size() && seen.insert(original).second; original = symbols[original].overrides)
                if (std::ranges::find(footprint, original) != footprint.end()) return true;
            return false;
        };
        for (const auto scope : lineage(program, module)) {
            if (scope == law.owner || changed_dependency != no_symbol) break;
            for (const auto member : children[scope]) {
                if (symbols[member].overrides == no_symbol) continue;
                if (nearest_override == no_symbol) nearest_override = member;
                if (!depends_on(member)) continue;
                changed_dependency = member;
                break;
            }
        }
        const auto changed = changed_dependency != no_symbol ? changed_dependency : nearest_override;
        if (changed == no_symbol) return;
        const auto& replacement = symbols[changed];
        const auto name = qualified_law_name(program, law.law_symbol);
        throw Diagnostic(location(sites.declarations, changed, replacement),
                         "override of '" + replacement.name + "' invalidated the proof of '" + name + "'")
            .with_code("E1406").arg("law", name)
            .label(failure.span, failure.what()).label(symbols[law.law_symbol].span, "inherited law declared here")
            .help("prove the unchanged statement with 'proof let'");
    };
    LawCheckSession checker(program, fuel, inherited_failure);
    const auto verify = [&](IrLawRecord& law, SymbolId module) {
        try {
            if (symbols[law.owner].kind == SymbolKind::Class)
                return InvariantCheck(program, law, fuel).verify();
            return checker.check(law, module);
        } catch (Diagnostic& error) {
            const auto name = provider_law_name(program, law);
            if (!error.argument("law")) error.arg("law", name);
            if (implicit.contains({law.law_symbol, module}) &&
                (error.code() == "E1415" || (error.code() == "E1409" &&
                 std::string_view(error.what()).starts_with("decide")))) {
                const auto& member = symbols[law.law_symbol];
                const auto& declaration = symbols[module].span;
                auto failure = Diagnostic(location(sites.bases, module, symbols[module]),
                                          "cannot prove '" + name + "' automatically: " + error.what())
                    .with_code("E1404").arg("law", name).label(member.span, "abstract law declared here")
                    .help("supply an explicit 'proof let " + member.name + ": ...;' in the provider");
                if (declaration.length >= 2) {
                    const auto insertion = source_span(declaration.file, declaration.offset + declaration.length - 2, 0);
                    if (insertion) {
                        const auto proof = "proof let " + member.name + ": { /* proof */ };";
                        failure.suggest("insert a proof skeleton", *insertion,
                                        insertion->column == 1 ? "    " + proof + "\n" : proof + " ",
                                        Applicability::HasPlaceholders);
                    }
                }
                throw failure;
            }
            throw;
        }
    };
    for (auto& law : program.laws) {
        auto verified = verify(law, law.owner);
        std::ranges::sort(verified);
        if (origin == LawCheckOrigin::Artifact && verified != law.footprint)
            invalid_law(law.statement.span, "law unfolding footprint disagrees with verified certificate");
        law.footprint = std::move(verified);
    }

    for (SymbolId module = 0; module < symbols.size(); ++module) {
        if (symbols[module].kind != SymbolKind::Module || symbols[module].base == no_symbol) continue;
        const auto chain = lineage(program, module);
        const bool abstract = !symbols[module].constant && has_requirement(program, chain, children);
        std::set<SymbolId> seen;
        for (const auto base : chain) {
            if (base == module) continue;
            for (const auto law_id : children[base]) {
                const auto& law = symbols[law_id];
                if (law.kind != SymbolKind::Law || !law.exported || !seen.insert(law_id).second) continue;
                const auto explicit_proof = records.find({law_id, module});
                auto inherited = records.find({law_id, base});
                for (const auto ancestor : chain) {
                    if (ancestor == module) continue;
                    const auto candidate = records.find({law_id, ancestor});
                    if (candidate != records.end()) {
                        inherited = candidate;
                        break;
                    }
                }
                for (const auto child : children[module]) {
                    if (symbols[child].name != law.name) continue;
                    throw Diagnostic(location(sites.declarations, child, symbols[child]),
                                     "inherited law '" + qualified_law_name(program, law_id) +
                                     "' cannot be overridden or shadowed").with_code("E1405")
                        .label(law.span, "inherited law declaration").help("supply a proof with 'proof let'");
                }
                if (explicit_proof != records.end()) continue;
                auto& record = *inherited->second;
                if (record.status == LawStatus::Abstract || record.status == LawStatus::Tested) {
                    if (abstract) continue;
                    invalid_law(location(sites.bases, module, symbols[module]),
                                "missing inherited law record for '" + qualified_law_name(program, law_id) + "'");
                }
                // A proof that unfolds no definitions can still depend on the
                // totality of a call whose implementation was overridden.
                (void)verify(record, module);
            }
        }
    }
}

} // namespace neura
