#include "module_contract.hpp"

#include "attributes.hpp"
#include "frozen.hpp"
#include "purity.hpp"
#include "tags.hpp"
#include "util/diagnostic.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace neura {

// The same contract compiled in unrelated files must have the same identity.
// Hash a length-delimited description, never spans, symbol ordinals or proof
// choices. Replaceable defaults are additive and do not change the ABI.
std::string module_contract_digest(const IrProgram& program, SymbolId module) {
    const auto symbol = [&](SymbolId id) -> const IrSymbol& { return program.symbols.at(id); };
    std::map<SymbolId, std::map<std::string, SymbolId>> members;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.exported && item.owner != no_symbol && symbol(item.owner).kind == SymbolKind::Module)
            members[item.owner].emplace(item.name, id);
    }
    const auto requirement = [](const IrSymbol& item) {
        return has_attribute(item, AttributeId::ModuleRequirement) ||
               (item.kind == SymbolKind::Function && !item.has_body && !item.external && !item.host_binding &&
                !has_attribute(item, AttributeId::KernelBinding));
    };
    const auto public_type = [](const IrSymbol& item) -> const IrType& {
        if (const auto* type = find_attribute(item, AttributeId::PublicType)) return type->value.type;
        return item.type;
    };
    util::Sha256 hash;
    const auto write = [&](std::string_view text) {
        hash.update(std::to_string(text.size()));
        hash.update(":");
        hash.update(text);
    };
    const auto number = [&](auto n) { write(std::to_string(static_cast<std::uint64_t>(n))); };
    const auto path = [&](SymbolId id) {
        std::string result;
        while (id != no_symbol && symbol(id).kind != SymbolKind::File) {
            result = symbol(id).name + (result.empty() ? "" : "." + result);
            id = symbol(id).owner;
        }
        return result;
    };
    std::set<SymbolId> described;
    const auto type = [&](auto&& visit, const IrType& t) -> void {
        number(t.kind);
        write(t.name);
        write(path(t.symbol));
        number(t.arguments.size());
        for (const auto& arg : t.arguments) visit(visit, arg);
        if (t.kind == TypeKind::Enum && described.insert(t.symbol).second) {
            for (const auto& s : program.symbols) {
                if (s.owner != t.symbol || s.kind != SymbolKind::Variant) continue;
                write(s.name);
                number(s.payload_types.size());
                if (const auto* signature = find_attribute(s, AttributeId::PublicPayload)) {
                    for (const auto& part : signature->value.items) visit(visit, part.type);
                } else {
                    for (const auto& part : s.payload_types) visit(visit, part);
                }
            }
            write("");
        }
    };
    const auto tags = [&](const IrSymbol& item) {
        for (const auto* tag : find_attributes(item, AttributeId::Tag)) {
            const auto& parts = tag->value.items;
            write(parts[1].text);
            number(parts[2].items.size());
            for (const auto& pair : parts[2].items) {
                write(pair.items[0].text);
                const auto& value = pair.items[1];
                number(value.kind);
                number(value.integer);
                write(value.text);
            }
        }
        write("");
    };
    const auto term = [&](auto&& visit, const LawTerm& t) -> void {
        number(t.kind);
        type(type, t.type);
        write(path(t.symbol));
        write(path(t.receiver));
        number(t.index);
        write(t.text);
        number(t.terms.size());
        for (const auto& sub : t.terms) visit(visit, sub);
    };
    write("Neura module contract 1");
    // A replaceable default can introduce a grant even though its signature
    // is optional. Include the effective grants independently of the members.
    const auto capabilities = module_capabilities(program, module, module);
    number(capabilities.size());
    for (const auto& capability : capabilities) write(capability);
    for (auto scope = module; scope != no_symbol; scope = symbol(scope).base) {
        tags(symbol(scope));
        for (const auto& [name, id] : members[scope]) {
            const auto& item = symbol(id);
            if (!item.exported || name == "ContractDigest") continue;
            if (!requirement(item) && !item.constant && item.kind != SymbolKind::Law) continue;
            write(name);
            number(item.kind);
            number(has_attribute(item, AttributeId::Comptime));
            number(item.variadic);
            tags(item);
            if (item.kind == SymbolKind::Law && !item.generics.empty()) {
                write("law parameters");
                number(item.generics.size());
                for (const auto id : item.generics) {
                    const auto& parameter = symbol(id);
                    write(parameter.name);
                    number(parameter.bound.has_value());
                    if (parameter.bound) type(type, *parameter.bound);
                    number(parameter.additional_bounds.size());
                    for (const auto& bound : parameter.additional_bounds) type(type, bound);
                }
            }
            type(type, public_type(item));
            number(item.parameters.size());
            for (const auto p : item.parameters) {
                write(symbol(p).name);
                type(type, public_type(symbol(p)));
                tags(symbol(p));
            }
        }
        for (const auto& law : program.laws) {
            if (law.owner != scope || !symbol(law.law_symbol).exported) continue;
            write(symbol(law.law_symbol).name);
            term(term, law.statement);
        }
        write("");
    }
    std::string digest;
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : hash.finish()) {
        digest.push_back(hex[byte >> 4]);
        digest.push_back(hex[byte & 15]);
    }
    return digest;
}

std::set<std::string> module_capabilities(const IrProgram& program, SymbolId provider, SymbolId contract) {
    std::set<std::string> granted;
    const auto collect = [&](const IrSymbol& item, bool declared) {
        for (const auto* tag : find_attributes(item, AttributeId::Tag)) {
            if (tag->value.items[1].text != "RequiresCapability") continue;
            for (const auto& arg : tag->value.items[2].items) {
                const auto& capability = arg.items[1].text;
                if (declared) granted.insert(capability);
                else if (!granted.contains(capability))
                    throw Diagnostic(item.span, "provider adds undeclared capability '" + capability + "'")
                        .with_code("E0905");
            }
        }
    };
    const auto scan = [&](SymbolId scope, bool declaration) {
        collect(program.symbols[scope], declaration);
        for (const auto& item : program.symbols) {
            if (item.owner == scope && item.kind == SymbolKind::Function && (item.exported || !declaration))
                collect(item, declaration);
        }
    };
    for (auto scope = contract; scope != no_symbol; scope = program.symbols[scope].base) scan(scope, true);
    for (auto scope = provider; scope != contract; scope = program.symbols[scope].base) scan(scope, false);
    return granted;
}

std::optional<TagMismatch> fulfilment_tag_mismatch(const IrSymbol& requirement, const IrSymbol& fulfilment) {
    for (const auto tag : {TagId::NoDiscard, TagId::ThreadSafe, TagId::NotThreadSafe})
        if (has_tag(requirement, tag) != has_tag(fulfilment, tag))
            return TagMismatch{std::string(find_tag(static_cast<std::uint16_t>(tag))->name), has_tag(requirement, tag)};
    return std::nullopt;
}

std::optional<ModuleStateIssue> parameterized_module_state(const IrProgram& program, const PurityAnalysis& purity,
                                                           SymbolId module) {
    const auto& symbols = program.symbols;
    const auto valid = [&](SymbolId id) { return id < symbols.size(); };
    const auto quoted = [&](SymbolId id) { return "'" + symbols[id].name + "'"; };
    const auto holds_object = [&](const auto& self, const IrType& type) -> bool {
        if (type.kind == TypeKind::Object) return true;
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return self(self, part); });
    };
    const auto local = [&](const IrNode& place) {
        return (place.op == IrOp::Load || place.op == IrOp::Reference) && valid(place.symbol) &&
               symbols[place.symbol].kind == SymbolKind::Local;
    };
    // The first operation of `node` that is not a constant computation.
    const auto effect = [&](const auto& self, const IrNode& node) -> std::optional<ModuleStateIssue> {
        switch (node.op) {
        case IrOp::Call:
            if (!valid(node.symbol) || !purity.pure(node.symbol))
                return ModuleStateIssue{node.span, "it calls " + (valid(node.symbol) ? quoted(node.symbol) : "a function") +
                                                       ", which is not pure"};
            break;
        case IrOp::VirtualCall: {
            const auto targets = purity.targets(node);
            if (targets.empty() || !std::ranges::all_of(targets, [&](SymbolId target) { return purity.pure(target); }))
                return ModuleStateIssue{node.span, "it calls " + (valid(node.symbol) ? quoted(node.symbol) : "a function") +
                                                       " through dispatch, which may not be pure"};
            break;
        }
        case IrOp::ExternalCall: case IrOp::CallClosure: case IrOp::MakeClosure: case IrOp::ConformanceCall:
            return ModuleStateIssue{node.span, "it calls a function whose effects are unknown"};
        case IrOp::Spawn: case IrOp::SchedulerCall: case IrOp::TaskScope:
            return ModuleStateIssue{node.span, "it uses the scheduler"};
        case IrOp::Allocate: case IrOp::Collection: case IrOp::RepeatCollection:
            return ModuleStateIssue{node.span, "it allocates an object, which each specialization would copy"};
        case IrOp::Append: case IrOp::RemoveAt:
            return ModuleStateIssue{node.span, "it changes a collection"};
        case IrOp::Store:
            if (node.operands.empty() || !local(node.operands.front()))
                return ModuleStateIssue{node.span, "it writes state"};
            break;
        case IrOp::Load: case IrOp::Reference:
            if (valid(node.symbol) && symbols[node.symbol].kind == SymbolKind::Global && !symbols[node.symbol].constant)
                return ModuleStateIssue{node.span, "it reads the reassignable binding " + quoted(node.symbol)};
            break;
        default: break;
        }
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region)
                if (auto found = self(self, child)) return found;
        return std::nullopt;
    };
    for (const auto& body : program.bodies) {
        if (body.owner != module) continue;
        for (const auto& statement : body.instructions) {
            if (statement.op != IrOp::Initialize || statement.operands.size() != 1 || !valid(statement.symbol) ||
                symbols[statement.symbol].kind != SymbolKind::Global || symbols[statement.symbol].owner != module)
                return ModuleStateIssue{statement.span, "it runs startup work, which each specialization would repeat"};
            const auto& global = symbols[statement.symbol];
            if (!global.constant) return ModuleStateIssue{statement.span, quoted(statement.symbol) + " is mutable state"};
            if (holds_object(holds_object, global.type))
                return ModuleStateIssue{statement.span, quoted(statement.symbol) +
                                                            " holds a class instance, which each specialization would copy"};
            if (auto part = mutable_part(program, global.type))
                return ModuleStateIssue{statement.span, quoted(statement.symbol) + " is not deeply immutable: " + part->text};
            if (auto found = effect(effect, statement.operands.front())) {
                found->reason = "the initializer of " + quoted(statement.symbol) + " is not a constant expression: " +
                                found->reason;
                return found;
            }
        }
    }
    return std::nullopt;
}

} // namespace neura
