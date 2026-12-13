#pragma once

#include "derive_json.hpp"

#include <map>
#include <set>

namespace neura {

// A checked signature, before lowering has removed the request context from
// the browser view. None of these compiler-side objects is needed at runtime.
struct Endpoint {
    SymbolId function = no_symbol;
    SymbolId validator = no_symbol;
    std::string method, path, version, policy, bridge;
    std::string max_age, max_steps;
    std::vector<SymbolId> invalidates;
    std::set<std::string> holes;
    bool context = false;
    bool stream = false;
    bool query() const { return method == "GET" || method == "HEAD"; }
    std::string binding(const std::string& name) const {
        if (holes.contains(name)) return "path";
        return query() || method == "DELETE" ? "query" : "body";
    }
    // One codec per non-context parameter, then the response.
    std::vector<std::vector<CodecShape>> schemas;
};

enum class ApplicationTarget { Shared, Web, Server, Desktop, Contracts };
struct ApplicationOptions {
    ApplicationTarget target = ApplicationTarget::Shared;
    std::vector<std::string> package_roots;
    // A project build's root (--project-root): its neura.toml is the only
    // manifest a checked SQL island reads.
    std::string project_root;
};

// Per-source lowering data only. Scoped class names become literal strings,
// so their dependency on a stylesheet is no longer an IR Load.
struct WebAssetUses {
    std::map<std::string, std::set<SymbolId>> owners;
    std::map<SymbolId, std::set<SymbolId>> sheets;
};

// The stable, name-based description used by the contracts command.
std::string_view endpoint_projection(const IrProgram& program);
std::string endpoint_module(const IrProgram& program, const std::vector<Endpoint>& endpoints, bool web, bool hooks);
std::string endpoint_description(const IrProgram& program, const std::vector<Endpoint>& endpoints);
void check_query_writes(const IrProgram& program, const std::vector<Endpoint>& endpoints);
void partition_web(IrProgram& program, const std::vector<Endpoint>& endpoints, SymbolId entry_file,
                   const std::set<SymbolId>& support, const WebAssetUses& assets);

} // namespace neura
