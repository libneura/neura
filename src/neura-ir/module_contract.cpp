#include "module_contract.hpp"

#include "attributes.hpp"
#include "util/diagnostic.hpp"
#include "util/sha256.hpp"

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

} // namespace neura
