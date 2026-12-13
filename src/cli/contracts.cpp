#include "contracts.hpp"
#include "app/project.hpp"
#include "commands.hpp"
#include "module_path.hpp"
#include "neura-ir/ir.hpp"
#include "neura-ir/verifier.hpp"
#include "tooling/json.hpp"

#include <algorithm>
#include <set>

namespace neura::cli {
namespace {
using tooling::Json;

// A named enum payload contributes five containers to the schema for
// one of the 32 permitted type levels. Keep the editor parser's lower
// limit for ordinary messages.
constexpr unsigned contract_depth = 192;

// Every existing key is pinned. Only an object schema's properties
// may grow, and then only by optional fields (required stays identical).
bool compatible(const Json& before, const Json& after, bool properties = false) {
    if (before.is_object()) {
        if (!after.is_object() || (!properties && before.size() != after.size())) return false;
        for (const auto& [key, value] : before.fields()) {
            const bool object = before.contains("type") && before["type"].is_string() &&
                                before["type"].string() == "object";
            if (!after.contains(key) || !compatible(value, after[key], key == "properties" && object)) return false;
        }
        return true;
    }
    if (before.is_array()) {
        if (!after.is_array() || before.size() != after.size()) return false;
        for (std::size_t i = 0; i < before.size(); ++i)
            if (!compatible(before[i], after[i])) return false;
        return true;
    }
    return before.dump() == after.dump();
}

Json openapi(const Json& endpoints) {
    Json paths(Json::Object{});
    for (const auto& [name, ep] : endpoints.fields()) {
        if (!ep["bridge"].string().empty()) continue;
        auto method = ep["method"].string();
        for (auto& c : method) c = static_cast<char>(c + ('a' - 'A'));
        Json::Array parameters{Json{{"name", "Neura-Version"}, {"in", "header"}, {"required", true},
            {"schema", Json{{"type", "string"}, {"const", std::to_string(ep["version"].integer())}}}}};
        Json::Object fields;
        Json::Array required;
        for (const auto& [param, binding] : ep["parameters"].fields()) {
            if (binding["in"].string() == "body") {
                fields.emplace(param, binding["schema"]);
                required.emplace_back(param);
            } else parameters.emplace_back(Json{{"name", param}, {"in", binding["in"]}, {"required", true},
                                                {"schema", binding["schema"]}});
        }
        const auto media = ep["stream"].boolean() ? "application/x-ndjson" : "application/json";
        Json ok{{"description", "Success"}};
        if (method == "head")
            ok["headers"]["Neura-Result"] = Json{{"description", "Percent-encoded JSON"}, {"schema", Json{{"type", "string"}}}};
        else ok["content"][media]["schema"] = ep["result"];
        Json response{{"200", std::move(ok)}, {"400", Json{{"description", "Invalid parameters"}}},
                      {"409", Json{{"description", "Version mismatch"}}},
                      {"500", Json{{"description", "Internal error"}}}};
        Json op{{"operationId", name}, {"parameters", std::move(parameters)}};
        if (!ep["policy"].string().empty()) {
            op["x-neura-policy"] = ep["policy"];
            op["security"] = Json::Array{Json{{"session", Json::Array{}}}, Json{{"bearer", Json::Array{}}},
                                         Json{{"legacySession", Json::Array{}}}};
            response["401"] = Json{{"description", "Authentication required"}};
            response["403"] = Json{{"description", "Origin refused"}};
        }
        if (method != "get" && method != "head")
            response["403"] = Json{{"description", "Origin refused"}};
        if (!fields.empty()) {
            op["requestBody"]["required"] = true;
            op["requestBody"]["content"]["application/json"]["schema"] = Json{{"type", "object"},
                {"properties", std::move(fields)}, {"required", std::move(required)}};
        }
        op["responses"] = std::move(response);
        paths[ep["path"].string()][method] = std::move(op);
    }
    Json schemes{{"session", Json{{"type", "apiKey"}, {"in", "cookie"}, {"name", "__Host-neura_session"}}},
                 {"legacySession", Json{{"type", "apiKey"}, {"in", "cookie"}, {"name", "neura_session"}}},
                 {"bearer", Json{{"type", "http"}, {"scheme", "bearer"}}}};
    return Json{{"openapi", "3.1.0"}, {"info", Json{{"title", "Neura endpoints"}, {"version", "1"}}},
                {"paths", std::move(paths)}, {"components", Json{{"securitySchemes", std::move(schemes)}}}};
}
} // namespace

namespace {
// One project lock pins every target's endpoints. A server build owns the
// HTTP entries, a desktop build the .Bridge operations (a nonempty bridge).
bool in_scope(const Json& entry, ContractScope scope) {
    if (scope == ContractScope::All) return true;
    const bool bridge = entry.contains("bridge") && entry["bridge"].is_string() && !entry["bridge"].string().empty();
    return bridge == (scope == ContractScope::Desktop);
}

Json scoped(const Json& entries, ContractScope scope) {
    Json result(Json::Object{});
    for (const auto& [id, entry] : entries.fields())
        if (in_scope(entry, scope)) result[id] = entry;
    return result;
}
} // namespace

void check_contracts(const fs::path& lock, const std::string& description, ContractScope scope) {
    const auto next = scoped(Json::parse(description, contract_depth), scope);
    const auto site = Span{app::display_path(lock)};
    Json old;
    try {
        old = Json::parse(app::read_file(lock), contract_depth);
    } catch (const std::exception& error) {
        throw Diagnostic(site, "cannot read contracts.lock: " + std::string(error.what())).with_code("E1042");
    }
    if (!old.is_object()) throw Diagnostic(site, "invalid contracts.lock: expected a JSON object").with_code("E1042");
    for (const auto& [id, previous] : old.fields()) {
        const auto separator = id.rfind('.');
        const auto invalid = [&](const std::string& why) {
            return Diagnostic(site, "invalid contracts.lock entry '" + id + "': " + why).with_code("E1042")
                .help("restore contracts.lock from version control, or recreate it with --update-lock");
        };
        if (separator == std::string::npos || !separator || separator == id.size() - 1)
            throw invalid("expected a name 'Module.endpoint'");
        if (!previous.is_object()) throw invalid("expected an object");
        // Each key the comparison reads, with the type it must have.
        const std::pair<const char*, bool (Json::*)() const> keys[] = {
            {"method", &Json::is_string}, {"path", &Json::is_string}, {"version", &Json::is_number},
            {"policy", &Json::is_string}, {"bridge", &Json::is_string}, {"stream", &Json::is_bool},
            {"parameters", &Json::is_object}, {"result", &Json::is_object}};
        for (const auto& [key, is] : keys) {
            if (!previous.contains(key)) throw invalid("missing key '" + std::string(key) + "'");
            if (!(previous[key].*is)()) throw invalid("key '" + std::string(key) + "' has the wrong type");
        }
        std::int64_t version = 0;
        try {
            version = previous["version"].integer();
        } catch (const std::exception&) {
            throw invalid("key 'version' must be a positive integer");
        }
        if (version <= 0) throw invalid("key 'version' must be a positive integer");
        if (!in_scope(previous, scope)) continue;
        const auto prefix = id.substr(0, separator + 1);
        if (next.contains(id)) {
            if (next[id]["version"].integer() > version || compatible(previous, next[id])) continue;
        } else if (std::ranges::any_of(next.fields(), [&](const auto& item) {
            return item.first.starts_with(prefix) && item.second["version"].integer() > version;
        })) continue;
        throw Diagnostic(site, "breaking change to endpoint '" + id + "' without increasing .Server version")
            .with_code("E1042");
    }
}

void apply_contracts_lock(const fs::path& lock, const std::string& description, bool update, ContractScope scope) {
    std::error_code error;
    const bool present = fs::exists(lock, error);
    const auto next = Json::parse(description, contract_depth);
    // A program with no endpoint pins nothing, so it needs no lock.
    if (!present && !update) {
        if (scoped(next, scope).size() == 0) return;
        throw Diagnostic(Span{app::display_path(lock)}, "contracts.lock is missing").with_code("E1042")
            .label("a server or desktop build with endpoints checks them against this lock")
            .help("create it with `neura build --project <directory> --target <name> --update-lock` "
                  "(or `neura contracts --project <directory> --write`) and check it in");
    }
    if (present) check_contracts(lock, description, scope);
    if (!update) return;
    // Replace this target's entries and keep the other targets' entries.
    Json merged(Json::Object{});
    if (present) {
        const auto old = Json::parse(app::read_file(lock), contract_depth);
        for (const auto& [id, entry] : old.fields())
            if (!in_scope(entry, scope)) merged[id] = entry;
    }
    const auto owned = scoped(next, scope);
    for (const auto& [id, entry] : owned.fields()) merged[id] = entry;
    app::write_file(lock, merged.dump() + "\n");
}

int contracts(Options options) {
    auto root = fs::current_path();
    if (options.files.empty() || options.contracts_project) {
        auto manifest = options.contracts_project.value_or(root / "neura.toml");
        if (fs::is_directory(manifest)) manifest /= "neura.toml";
        auto project = app::load_project(fs::absolute(manifest));
        root = project.resolved.root;
        for (const auto& [name, target] : project.manifest.targets) {
            // Desktop .Bridge endpoints are pinned like server endpoints.
            if (target.kind.value != project::TargetKind::Server && target.kind.value != project::TargetKind::Desktop)
                continue;
            const auto package = target.package.value;
            const auto parent = project.resolved.packages.at(package).root.value.parent_path();
            options.files.push_back(parent / module_path(target.entry.value));
            for (auto& path : app::package_import_roots(project, package)) options.roots.push_back(path);
        }
        if (options.files.empty()) throw std::runtime_error("contracts needs a server target or source files");
        if (auto errors = app::check_closure(project, options.files); !errors.empty()) throw errors.front();
    } else root = options.files.front().parent_path();
    auto program = load_source_program(options);
    require_valid_lowered_ir(program, "checking endpoint contracts");
    const auto lock = root / "contracts.lock";
    if (fs::exists(lock)) check_contracts(lock, program.contracts);
    const auto text = program.contracts + "\n";
    if (options.output &&
        (fs::weakly_canonical(*options.output) == fs::weakly_canonical(lock) ||
         (fs::exists(lock) && fs::exists(*options.output) && fs::equivalent(lock, *options.output))))
        throw Diagnostic(Span{app::display_path(lock)}, "the OpenAPI description cannot replace contracts.lock")
            .with_code("E1042");
    std::string document;
    if (options.openapi || options.output)
        document = openapi(Json::parse(program.contracts, contract_depth)).dump() + "\n";
    if (options.contracts_check) {
        if (!fs::exists(lock) || app::read_file(lock) != text)
            throw Diagnostic(Span{app::display_path(lock)}, "contracts.lock is absent or stale").with_code("E1042");
    } else if (options.contracts_write) {
        app::write_file(lock, text);
    }
    if (options.openapi || options.output) {
        if (options.output) app::write_file(fs::absolute(*options.output), document);
        else std::cout << document;
    } else if (!options.contracts_check && !options.contracts_write) {
        // Without --write the command only describes: it never leaves a
        // lock beside a source file it was given.
        std::cout << text;
    }
    return 0;
}

} // namespace neura::cli
