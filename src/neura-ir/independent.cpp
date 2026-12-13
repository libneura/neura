#include "independent.hpp"

#include "aggregate.hpp"
#include "attributes.hpp"
#include "host_binding.hpp"
#include "law_program.hpp"
#include "module_contract.hpp"
#include "module_parameters.hpp"
#include "proof/finite.hpp"
#include "tags.hpp"

#include <map>
#include <set>

namespace neura {
namespace {

using proof::Json;
using proof::Values;
using proof::require;
using Formula = Json::Array;

#include "independent_invariants.inc"
#include "independent_induction.inc"

// Translate verified IR to the checker's small value calculus. The archive
// never supplies the goal. A host compiles it from its own contract.
struct Translation {
    const IrProgram& p;
    SymbolId receiver;
    bool boundary;
    std::map<std::string, std::pair<SymbolId, SymbolId>> definitions{};
    std::map<SymbolId, std::size_t> locals{};
    std::size_t next_slot = 0;

    const IrSymbol& sym(SymbolId id) const { return p.symbols.at(id); }

    Json domain(const IrType& type) const {
        if (type.kind == TypeKind::Void) return "void";
        if (type.kind == TypeKind::Bool) return -1;
        if (type.kind == TypeKind::Enum && type.arguments.empty() && !has_enum_payload(p, type.symbol))
            return std::ranges::count_if(p.symbols, [&](const IrSymbol& s) {
                return s.owner == type.symbol && s.kind == SymbolKind::Variant;
            });
        if (type.kind == TypeKind::Integer || type.kind == TypeKind::String) return type.name;
        return {};
    }

    std::string target(SymbolId id, SymbolId fixed) {
        const auto& item = sym(id);
        const auto scope = fixed == no_symbol ? receiver : fixed;
        if (boundary) {
            require(fixed == no_symbol && item.exported && module_derives(p, receiver, item.owner),
                    "expected a receiver-relative exported operation");
            return item.name;
        }
        auto selected = id;
        if (item.exported && module_derives(p, scope, item.owner)) {
            for (auto base = scope; base != item.owner && selected == id; base = sym(base).base) {
                for (SymbolId i = 0; i < p.symbols.size(); ++i) {
                    if (sym(i).owner != base || !sym(i).exported || sym(i).name != item.name) continue;
                    auto ancestor = i;
                    while (ancestor != no_symbol && ancestor != id) ancestor = sym(ancestor).overrides;
                    if (ancestor == id) {
                        selected = i;
                        break;
                    }
                }
            }
        }
        const auto key = std::to_string(selected) + "@" + std::to_string(scope);
        definitions.emplace(key, std::pair{selected, scope});
        return key;
    }

    Json literal(SymbolId id) const {
        require(sym(id).kind == SymbolKind::Variant && !has_enum_payload(p, sym(id).owner));
        return Formula{"literal", std::to_string(enum_ordinal(p, id))};
    }

    // Equality in the portable evaluator compares encoded values. Give an
    // integer the same decimal encoding as an arithmetic result or callback,
    // even if its source spelling contains leading zeroes or a minus on zero.
    static Json integer_literal(const IrType& type, std::string_view text) {
        const proof::Checker::Integer format(type.kind == TypeKind::Char ? "uint32" : type.name);
        const auto value = text.starts_with('-') ? Int128{proof::number(text)} : format.read(text);
        return Formula{"literal", format.text(value)};
    }

    Json term(const LawTerm& t, unsigned depth = 0) {
        require(depth < 80, "independent statement depth exceeded");
        using K = LawTermKind;
        Formula op;
        switch (t.kind) {
        case K::Variable: return Formula{"var", t.index};
        case K::Boolean: return Formula{"literal", t.index ? "true" : "false"};
        case K::Integer: return integer_literal(t.type, t.text);
        case K::String: return Formula{"literal", t.text};
        case K::Constructor:
            if (t.type.kind == TypeKind::Tuple && !boundary) { op = {"tuple"}; break; }
            require(t.terms.empty());
            return literal(t.symbol);
        case K::Call: op = {"call", target(t.symbol, t.receiver)}; break;
        case K::Not: op = {"!"}; break;
        case K::If: op = {"if"}; break;
        case K::Equal: case K::BooleanEqual: op = {"=="}; break;
        case K::And: case K::All: op = {"&&"}; break;
        case K::Or: case K::Either: op = {"||"}; break;
        case K::Empty: return Formula{"literal", "false"};
        case K::Implies: op = {"implies"}; break;
        case K::IntegerOp:
            require(t.terms.at(0).type.kind == TypeKind::Integer);
            op = {"integer", t.terms.front().type.name, t.text};
            if (t.terms.size() == 1 && t.text == "-") op.emplace_back(Formula{"literal", "0"});
            else require(t.terms.size() == 2);
            break;
        case K::Forall: case K::Exists: {
            const auto type = domain(provider_type(p, t.type, receiver));
            if (!type.is_number() && !boundary && t.kind == K::Forall) {
                op = {"arbitrary", t.index};
                break;
            }
            proof::cardinality(type);
            op = {t.kind == K::Forall ? "forall" : "exists", type, t.index};
            break;
        }
        default: throw std::runtime_error("statement outside the independent proof fragment");
        }
        for (const auto& arg : t.terms)
            if (arg.kind != K::TypeArgument) op.push_back(term(arg, depth + 1));
        return op;
    }

    // A scalar match saves the subject and a local arm index. Each arm's
    // tests conditionally assign that index, then a select reads it. Keep
    // the tests lazy and the old value on every path without an assignment.
    Json arm_index(const IrNode& n, SymbolId local, unsigned depth) {
        require(depth < 80, "independent match depth exceeded");
        if (n.op == IrOp::Branch) {
            require(n.operands.size() == 1 && n.body.size() == 1 && n.alternative.empty());
            return Formula{"if", expression(n.operands.front(), depth + 1),
                           arm_index(n.body.front(), local, depth + 1), Formula{"var", locals.at(local)}};
        }
        require(n.op == IrOp::Store && n.operands.size() == 2 && n.operands[0].op == IrOp::Load &&
                n.operands[0].symbol == local && n.operands[1].op == IrOp::Integer,
                "expected a local match arm assignment");
        return expression(n.operands[1], depth + 1);
    }

    Json sequence(const std::vector<IrNode>& nodes, unsigned depth, std::size_t pos = 0,
                  SymbolId local = no_symbol) {
        require(depth < 80 && pos < nodes.size(), "independent body depth exceeded");
        const auto& n = nodes[pos];
        if (pos + 1 == nodes.size()) return expression(n, depth + 1);
        if (n.op == IrOp::Discard)
            return Formula{"then", expression(n, depth + 1), sequence(nodes, depth + 1, pos + 1)};
        if (n.op == IrOp::Initialize && sym(n.symbol).kind == SymbolKind::Local) {
            const auto init = expression(n.operands.at(0), depth + 1);
            require(locals.emplace(n.symbol, next_slot++).second);
            auto body = sequence(nodes, depth + 1, pos + 1, n.symbol);
            --next_slot;
            locals.erase(n.symbol);
            return Formula{"let", init, std::move(body)};
        }
        if (n.op == IrOp::Branch && n.body.size() == 1 && n.body.front().op == IrOp::TrapMessage &&
            n.body.front().operands.size() == 1 && n.body.front().operands[0].op == IrOp::String &&
            n.alternative.empty())
            return Formula{"guard", expression(n.operands.at(0), depth + 1), sequence(nodes, depth + 1, pos + 1)};
        if ((n.op == IrOp::Branch || n.op == IrOp::Store) && local != no_symbol &&
            !sym(local).constant && sym(local).type.kind == TypeKind::Integer) {
            // Rebind only a local initialized in this sequence. No write
            // through an alias or to an enclosing scope can escape the let.
            auto index = arm_index(n, local, depth + 1);
            const auto prior = locals.at(local);
            locals.at(local) = next_slot++;
            auto body = sequence(nodes, depth + 1, pos + 1, local);
            --next_slot;
            locals.at(local) = prior;
            return Formula{"let", std::move(index), std::move(body)};
        }
        throw std::runtime_error("unsupported statement in independent definition");
    }

    Json expression(const IrNode& n, unsigned depth) {
        require(depth < 80, "independent expression depth exceeded");
        const auto sub = [&](std::size_t i) { return expression(n.operands.at(i), depth + 1); };
        using enum IrOp;
        switch (n.op) {
        case Return:
            if (n.operands.empty()) return Formula{"literal", ""};
            return sub(0);
        case Discard: return Formula{"then", sub(0), Formula{"literal", ""}};
        case Branch:
            require(!n.body.empty() && !n.alternative.empty() &&
                    n.body.back().op == Return && n.alternative.back().op == Return);
            return Formula{"if", sub(0), sequence(n.body, depth + 1), sequence(n.alternative, depth + 1)};
        case Tuple: {
            require(!boundary && n.type.kind == TypeKind::Tuple);
            Formula tuple{"tuple"};
            for (std::size_t i = 0; i < n.operands.size(); ++i) tuple.push_back(sub(i));
            return tuple;
        }
        case Load: return Formula{"var", locals.at(n.symbol)};
        case Reference: return literal(n.symbol);
        case Integer: return integer_literal(n.type, n.text);
        case Boolean: case String: return Formula{"literal", n.text};
        case Unary:
            if (n.text == "!") return Formula{"!", sub(0)};
            require(n.text == "-" && n.type.kind == TypeKind::Integer);
            return Formula{"integer", n.type.name, "-", Formula{"literal", "0"}, sub(0)};
        case Binary: case TextEqual:
            if (n.text == "==" || n.text == "!=") return Formula{n.text, sub(0), sub(1)};
            require(n.operands.at(0).type.kind == TypeKind::Integer && n.text != "<<" && n.text != ">>",
                    "binary operation outside the independent proof fragment");
            return Formula{"integer", n.operands.front().type.name, n.text, sub(0), sub(1)};
        case ShortCircuit: return Formula{n.text, sub(0), sequence(n.body, depth + 1)};
        case ScopedValue: return sequence(n.body, depth + 1);
        case SelectValue: return Formula{"if", sub(0), sequence(n.body, depth + 1), sequence(n.alternative, depth + 1)};
        case Call: case VirtualCall: {
            const auto first = n.op == VirtualCall ? 1u : 0u;
            SymbolId fixed = sym(n.symbol).owner;
            if (first) {
                const auto& r = n.operands.at(0);
                require(r.type.kind == TypeKind::Module && (r.op == Receiver || r.op == Reference));
                fixed = r.op == Receiver ? no_symbol : r.type.symbol;
            }
            Formula call{"call", target(n.symbol, fixed)};
            for (auto i = first; i < n.operands.size(); ++i) call.push_back(sub(i));
            return call;
        }
        default: throw std::runtime_error("operation outside the independent proof fragment");
        }
    }

    Json body(SymbolId id) {
        const auto found = std::ranges::find(p.bodies, id, &IrBody::owner);
        require(found != p.bodies.end(), "no body for independent verification");
        locals.clear();
        for (auto param : sym(id).parameters) locals.emplace(param, locals.size());
        next_slot = locals.size();
        if (found->instructions.empty() && sym(id).type.kind == TypeKind::Void) return Formula{"literal", ""};
        return sequence(found->instructions, 0);
    }

    Json profile() {
        Json methods = Json::Object{};
        Formula goals;
        bool direct = module_capabilities(p, receiver, receiver).empty();
        for (auto base = receiver; base != no_symbol; base = sym(base).base) {
            for (SymbolId i = 0; i < p.symbols.size(); ++i) {
                const auto& f = sym(i);
                if (f.owner != base || !f.exported || f.name == "ContractDigest") continue;
                if (f.kind == SymbolKind::Global || f.kind == SymbolKind::Alias) direct = false;
                if (f.kind != SymbolKind::Function || methods.contains(f.name)) continue;
                Formula args;
                for (auto param : f.parameters) args.push_back(domain(sym(param).type));
                Json spec{{"in", args}, {"out", domain(f.type)}, {"limit", call_step_limit(p, i)}};
                if (has_tag(f, TagId::Requires) || has_tag(f, TagId::Ensures)) direct = false;
                if (!f.generics.empty() || f.variadic != VariadicKind::None || f.overload_group != no_symbol)
                    direct = false;
                try {
                    proof::rows(spec["in"]);
                    proof::cardinality(spec["out"]);
                } catch (const std::exception&) { direct = false; }
                if (f.has_body && !f.constant) {
                    try { spec["default"] = body(i); }
                    catch (const std::exception&) { /* Only the archive's own callback can supply this body. */ }
                }
                methods[f.name] = std::move(spec);
            }
            for (const auto& law : p.laws) {
                const auto& s = sym(law.law_symbol);
                if (law.owner != base || s.owner != base || !s.exported) continue;
                if (law.status == LawStatus::Tested || !s.generics.empty()) direct = false;
                try { goals.push_back(term(law.statement)); }
                catch (const std::exception&) { direct = false; }
            }
        }
        return Json{{"id", tag_text(sym(receiver), TagId::Injectable, "id").value()},
                    {"methods", std::move(methods)}, {"goals", goals}, {"direct", direct && !goals.empty()}};
    }
};

struct Definitions {
    Translation translation;
    proof::Checker check{};
    std::map<std::string, Json> bodies;

    Definitions(const IrProgram& program, SymbolId owner) : translation{program, owner, false} {
        check.apply = [this](const std::string& key, Values args) {
            if (!bodies.contains(key)) {
                const auto [id, receiver] = translation.definitions.at(key);
                translation.receiver = receiver;
                bodies.emplace(key, translation.body(id));
            }
            return check.evaluate(bodies.at(key), args);
        };
    }
};

} // namespace

void independent_verdict(const IrProgram& program, std::size_t fuel) {
    const auto& symbols = program.symbols;
    const auto verify = [&](const IrLawRecord& law, SymbolId receiver) {
        if (law.status == LawStatus::Abstract || law.status == LawStatus::Tested) return;
        const auto name = qualified_law_name(program, receiver) + "." + symbols.at(law.law_symbol).name;
        try {
            require(law.status == LawStatus::Proven && law.certificate.has_value(), "missing proof");
            if (program.symbols.at(law.owner).kind == SymbolKind::Class) {
                independent_invariant(program, law, fuel);
                return;
            }
            const auto* step = &*law.certificate;
            while (step->kind == LawProofKind::Block && step->proofs.size() == 1) step = &step->proofs.front();
            if (step->kind == LawProofKind::Measure || step->kind == LawProofKind::LoopInduct) {
                require(receiver == law.owner, "inherited induction requires a receiver-specific proof");
                independent_induction(program, law, fuel);
                return;
            }
            Definitions d(program, receiver);
            d.check.fuel = fuel;
            d.check.symbolic = true;
            d.check.verify(Formula{d.translation.term(law.statement)});
        } catch (const std::exception& error) {
            throw Diagnostic(law.statement.span, "cannot independently verify '" + name + "': " + error.what())
                .with_code("E1419").arg("law", name);
        }
    };
    std::map<SymbolId, std::vector<const IrLawRecord*>> exported;
    for (const auto& law : program.laws) {
        verify(law, law.owner);
        if (symbols.at(law.law_symbol).exported) exported[law.owner].push_back(&law);
    }
    // Inheriting an existing proof need not create another IR record. Its
    // receiver-relative calls may nevertheless have new implementations.
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        if (symbols[id].kind != SymbolKind::Module || symbols[id].base == no_symbol) continue;
        std::set<SymbolId> seen;
        for (auto base = id; base != no_symbol; base = symbols.at(base).base) {
            const auto found = exported.find(base);
            if (found == exported.end()) continue;
            for (const auto* law : found->second)
                if (seen.insert(law->law_symbol).second && base != id) verify(*law, id);
        }
    }
}

std::string module_profiles(const IrProgram& program) {
    Json profiles = Json::Object{};
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto* attr = find_attribute(program.symbols[id], AttributeId::ContractDigest);
        if (!attr) continue;
        auto profile = Translation{program, id, true}.profile();
        const auto& key = attr->value.text;
        if (profiles.contains(key) && profiles[key].dump() != profile.dump())
            throw Diagnostic(program.symbols[id].span, "ambiguous defaults for injectable contract").with_code("E0710");
        profiles[key] = std::move(profile);
    }
    return profiles.dump();
}

void prepare_module_contracts(IrProgram& program) {
    for (SymbolId i = 0; i < program.symbols.size(); ++i) {
        auto& f = program.symbols[i];
        if (f.kind != SymbolKind::Function || f.name != "contract_profiles" || f.has_body) continue;
        const auto file = source_file(program, i);
        if (file == no_symbol || program.symbols[file].library_path != "std/modules.nra") continue;
        IrNode literal{};
        literal.op = IrOp::String;
        literal.type = f.type;
        literal.span = f.span;
        literal.text = module_profiles(program);
        IrNode result{};
        result.op = IrOp::Return;
        result.span = f.span;
        result.operands.push_back(std::move(literal));
        f.has_body = true;
        program.bodies.push_back({i, {std::move(result)}});
    }
}

std::string module_certificate(const IrProgram& program, SymbolId contract, SymbolId provider) {
    try {
        const auto profile = Translation{program, contract, true}.profile();
        if (!profile["direct"].boolean()) return {};
        Definitions d(program, provider);
        auto& t = d.translation;
        Json certificate = Json::Object{};
        require(profile["methods"].size() <= 1024);
        std::size_t remaining = 65536;
        for (const auto& [name, spec] : profile["methods"].fields()) {
            SymbolId method = no_symbol;
            for (auto scope = provider; scope != no_symbol && method == no_symbol; scope = t.sym(scope).base)
                for (SymbolId id = 0; id < program.symbols.size(); ++id)
                    if (t.sym(id).owner == scope && t.sym(id).name == name && t.sym(id).exported &&
                        t.sym(id).kind == SymbolKind::Function) method = id;
            const auto key = t.target(method, provider);
            Formula table;
            const auto size = proof::rows(spec["in"]);
            require(size <= remaining);
            remaining -= size;
            for (std::size_t i = 0; i < size; ++i) {
                const auto answer = d.check.apply(key, proof::arguments(spec["in"], i));
                table.push_back(proof::ordinal(spec["out"], answer));
            }
            certificate[name] = std::move(table);
        }
        return certificate.dump();
    } catch (const std::exception&) {
        // An isolated image needs no finite certificate.
        return {};
    }
}

} // namespace neura
