#include "certified.hpp"

#include "module_bounds.hpp"
#include "nvm/machine.hpp"
#include "proof/finite.hpp"

namespace neura::modules {

using proof::require;

namespace {

// Bound portable bodies before materializing any rows. A nested operation
// costs the same even if its table happens to have been built first.
struct DefaultBounds {
    const proof::Json& methods;
    std::map<std::string, std::uint64_t>& known;

    static std::uint64_t add(std::uint64_t a, std::uint64_t b) {
        require(b <= 100'000'000 && a <= 100'000'000 - b, "portable default exceeds runner limit");
        return a + b;
    }

    std::uint64_t operation(const std::string& name, unsigned depth = 0) {
        const auto [it, fresh] = known.emplace(name, 0);
        if (!fresh) {
            require(it->second, "cyclic portable default");
            return it->second;
        }
        const auto& spec = methods[name];
        require(spec.contains("default"), "missing required operation");
        return it->second = add(1, expression(spec["default"], depth));
    }

    // Match the block charges in Checker::run_default and evaluate. Only
    // one branch of an if executes. A call also pays for its continuation.
    std::uint64_t expression(const proof::Json& e, unsigned depth) {
        require(depth < 96 && e.is_array(), "invalid portable default or excessive nesting");
        const auto op = e[0u].string();
        if (op == "if") {
            const auto test = expression(e[1], depth + 1);
            return add(add(test, 1), std::max(expression(e[2], depth + 1), expression(e[3], depth + 1)));
        }
        std::uint64_t cost = 0;
        if (op == "call") cost = add(1, operation(e[1].string(), depth + 1));
        if (op == "guard" || op == "&&" || op == "||") cost = 1;
        for (const auto& part : e.items())
            if (part.is_array()) cost = add(cost, expression(part, depth + 1));
        return cost;
    }
};

} // namespace

std::uint32_t Operation::lookup(std::span<const std::uint32_t> args) const {
    require(args.size() == dimensions.size());
    std::size_t index = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        require(args[i] < dimensions[i]);
        index = index * dimensions[i] + args[i];
    }
    return results.at(index);
}

Certified certify(const Archive& archive, std::string_view expected, std::string_view profiles, std::uint64_t limit) {
    using proof::Json;
    require(limit && archive.contract == expected && archive.capabilities.empty() &&
            archive.certified && !archive.tested && !archive.certificate.empty(),
            "expected a finite, certified provider");
    const auto contracts = Json::parse(profiles);
    const auto& contract = contracts[expected];
    const auto& specs = contract["methods"];
    require(contract["direct"].boolean() && contract["goals"].size() && specs.is_object());
    require(contract["id"].string() == archive.id && archive.certified >= contract["goals"].size(),
            "invalid contract identity or missing obligations");
    const auto certificate = Json::parse(archive.certificate);
    const auto& tables = certificate["operations"];
    require(tables.is_object() && certificate.size() == 3 && certificate.dump() == archive.certificate,
            "noncanonical operation tables");
    require(certificate["image"].string() == artifact_digest(archive.image) &&
            certificate["evidence"].string() == artifact_digest(archive.evidence),
            "finite certificate refers to different artifacts");

    const auto image = nvr::load(archive.image);
    check_image(image, {});
    auto bounds = static_bounds(image);
    require(bounds.maximum <= limit, "provider exceeds the requested step bound");
    require(tables.size() == image.callbacks.size() && tables.size() <= 1024);
    // Bound the total verification work independently of the caller's
    // per-invocation bound. Never bind a host service to the provider.
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.max_steps = 1'000'000;
    limits.max_heap_cells = 1 << 20;
    std::uint64_t total = bounds.start;
    std::size_t remaining = 65536;
    DefaultBounds defaults{specs, bounds.operations};
    for (const auto& [name, spec] : specs.fields()) {
        const auto size = proof::rows(spec["in"]);
        require(size <= remaining, "too many finite rows");
        remaining -= size;
        const auto cost = defaults.operation(name);
        require(cost <= proof::step_allowance(spec), "cannot establish contract .MaxSteps");
        // Only the delivered callbacks execute NVM blocks during verification.
        // The host's portable expressions have their own evaluation budget.
        if (!tables.contains(name)) continue;
        total += size * cost;
        require(total <= limits.max_steps, "provider verification exceeds the work limit");
    }
    nvm::Execution vm(image, std::span<const std::string>{}, limits);
    require(vm.advance().kind == nvm::Event::Kind::HostRequest, "provider did not reach ready");
    Certified verified;
    // Establish extensional equality between the certificate and the
    // delivered image, including unreachable-by-the-laws input rows.
    for (const auto& callback : image.callbacks) {
        const auto name = callback.name.substr(std::string_view("neura.module.").size());
        // A callback that the contract does not list has no specification to
        // check it against, so it can never be verified.
        require(specs.contains(name), "provider callback is not an operation of the contract");
        const auto& spec = specs[name];
        const auto& inputs = spec["in"];
        const auto& answers = tables[name];
        const auto& fn = image.functions.at(callback.function);
        const auto matches = [&](std::uint32_t type, const Json& domain) {
            const auto& t = image.types.at(type);
            return domain.integer() == -1 ? t.kind == nvr::TypeKind::Bool :
                t.kind == nvr::TypeKind::Unsigned && t.width == 32;
        };
        require(fn.parameter_count == inputs.size() && matches(fn.result_type, spec["out"]));
        require(answers.is_array() && answers.size() == proof::rows(inputs));
        auto& table = verified[name];
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            require(matches(fn.frame_types.at(i), inputs[i]));
            table.dimensions.push_back(proof::cardinality(inputs[i]));
        }
        const auto count = proof::cardinality(spec["out"]);
        for (std::size_t row = 0; row < answers.size(); ++row) {
            std::vector<nvm::HostValue> args(inputs.size());
            auto index = row;
            for (auto i = inputs.size(); i-- > 0;) {
                args[i].bits = index % table.dimensions[i];
                index /= table.dimensions[i];
            }
            auto reply = vm.invoke_callback(callback.name, 1, args, [](const nvm::HostRequest&) -> nvm::HostCompletion {
                throw std::runtime_error("host call during proof verification");
            });
            require(reply && reply->bits < count && answers[row].integer(-1) == static_cast<std::int64_t>(reply->bits),
                    "finite certificate disagrees with circuit");
            table.results.push_back(static_cast<std::uint32_t>(reply->bits));
        }
    }

    // Additive methods bind only to this provider. Validate every result
    // before publishing the handle, even if no law calls the new method.
    proof::Checker check;
    check.apply = [&](const std::string& name, proof::Values args) {
        const auto& spec = specs[name];
        const auto& inputs = spec["in"];
        require(inputs.size() == args.size());
        if (auto it = verified.find(name); it != verified.end()) {
            std::vector<std::uint32_t> indices;
            for (std::size_t i = 0; i < args.size(); ++i)
                indices.push_back(static_cast<std::uint32_t>(proof::ordinal(inputs[i], args[i])));
            return proof::value(spec["out"], it->second.lookup(indices));
        }
        require(spec.contains("default"));
        return check.evaluate(spec["default"], args);
    };
    for (const auto& [name, spec] : specs.fields()) {
        if (verified.contains(name)) continue;
        Operation table;
        const auto& inputs = spec["in"];
        for (const auto& type : inputs.items()) table.dimensions.push_back(proof::cardinality(type));
        const auto count = proof::rows(inputs);
        for (std::size_t row = 0; row < count; ++row) {
            const auto answer = check.apply(name, proof::arguments(inputs, row));
            table.results.push_back(static_cast<std::uint32_t>(proof::ordinal(spec["out"], answer)));
        }
        verified.emplace(name, std::move(table));
    }
    check.verify(contract["goals"]);
    return verified;
}

} // namespace neura::modules
