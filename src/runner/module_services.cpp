#include "module_services.hpp"

#include "certified.hpp"
#include "proof/finite.hpp"
#include "nvm/provider_internal.hpp"

#include <charconv>
#include <map>
#include <utility>

namespace neura::runner {
namespace {

using namespace nvm::provider;
using nvm::HostCompletion;
using nvm::HostRequest;
using nvm::HostValue;
namespace error = nvm::host_error;

// A session is suspended at its ready request between operations. Its
// initialized globals, cumulative budgets, and service tables belong to it.
struct Session {
    nvr::Image image;
    nvm::StandardServices services;
    nvm::ConsoleWriteLine console;
    nvm::FunctionService ready{signature("neura.modules.ready", {}, void_type()),
                               [](const HostRequest&) { return HostCompletion::ok(); }};
    nvm::Bindings bindings;
    nvm::Execution execution;
    proof::Json methods;
    std::size_t default_fuel = 0;
    std::size_t default_cells = 0;

    Session(nvr::Image loaded, const nvm::RunLimits& limits, nvm::ConsoleSink& out, nvm::ConsoleSink& err,
            nvm::ConsoleSource& in, const nvm::Capabilities& caps)
        : image(std::move(loaded)), services(out, err, in, caps), console(out),
          execution(image, std::span<const std::string>{}, limits) {
        nvm::HostRegistry registry;
        services.register_all(registry);
        registry.add(console);
        registry.add(ready);
        bindings = nvm::bind(image, registry);
    }

    HostCompletion serve(const HostRequest& request) {
        return bindings.services.at(request.import)->invoke(request);
    }

    bool start() {
        for (;;) {
            const auto event = execution.advance();
            if (event.kind != nvm::Event::Kind::HostRequest) return false;
            if (bindings.services.at(event.request.import) == &ready) return true;
            execution.complete(serve(event.request));
        }
    }
};

// The isolated transport has no object references. Text is copied, and
// scalar integers and Boolean values have a canonical text representation.
std::optional<HostValue> argument(const nvr::Type& type, std::string_view input) {
    if (type.kind == Kind::Text) return bytes_value(std::string(input));
    if (type.kind == Kind::Bool) {
        if (input == "true" || input == "false") return scalar(input == "true");
        return {};
    }
    const auto parse = [&](auto& value) {
        const auto [end, ec] = std::from_chars(input.data(), input.data() + input.size(), value);
        return ec == std::errc{} && end == input.data() + input.size();
    };
    if (type.kind == Kind::Signed) {
        std::int64_t value;
        if (!parse(value)) return {};
        if (type.width == 64) return int64_value(value);
        const auto limit = std::int64_t{1} << (type.width - 1);
        if (value < -limit || value >= limit) return {};
        return scalar(static_cast<std::uint64_t>(value) & ((std::uint64_t{1} << type.width) - 1));
    }
    if (type.kind == Kind::Unsigned) {
        std::uint64_t value;
        if (parse(value) && (type.width == 64 || value < (std::uint64_t{1} << type.width))) return scalar(value);
    }
    return {};
}

HostCompletion result(const nvr::Type& type, const HostValue& value) {
    switch (type.kind) {
    case Kind::Text: case Kind::Void: return HostCompletion::ok(bytes_value(value.bytes));
    case Kind::Bool: return HostCompletion::ok(bytes_value(value.bits ? "true" : "false"));
    case Kind::Unsigned: return HostCompletion::ok(bytes_value(std::to_string(value.bits)));
    case Kind::Signed: {
        const auto shift = 64 - type.width;
        const auto integer = static_cast<std::int64_t>(value.bits << shift) >> shift;
        return HostCompletion::ok(bytes_value(std::to_string(integer)));
    }
    default: return fail(error::unsupported);
    }
}

void validate_scalar(const proof::Json& domain, std::string& input) {
    if (domain.is_number()) {
        input = proof::value(domain, proof::ordinal(domain, input));
        return;
    }
    if (domain.string() == "string") return;
    if (domain.string() == "void") {
        proof::require(input.empty());
        return;
    }
    const proof::Checker::Integer type(domain.string());
    input = type.text(type.read(input));
}

// A missing method uses the host's checked default expression. A call in
// that expression first searches the original image, preserving overrides,
// state and grants. Never retry a failed callback as a default.
std::string call_default(Session& session, const std::string& name, const proof::Values& inputs) {
    proof::Checker check;
    check.fuel = session.default_fuel;
    const auto& image = session.image;
    const auto& methods = std::as_const(session.methods);
    check.apply = [&](const std::string& method, proof::Values args) {
        const auto& spec = methods[method];
        proof::require(spec["in"].size() == args.size());
        for (std::size_t i = 0; i < args.size(); ++i) {
            validate_scalar(spec["in"][i], args[i]);
            proof::require(args[i].size() <= session.default_cells);
        }
        const auto target = "neura.module." + method;
        const auto callback = std::ranges::find(image.callbacks, target, &nvr::Callback::name);
        std::string answer;
        if (callback == image.callbacks.end()) {
            proof::require(spec.contains("default"));
            answer = check.run_default(spec, args);
        } else {
            const auto& fn = image.functions.at(callback->function);
            proof::require(args.size() == fn.parameter_count);
            std::vector<HostValue> values;
            for (std::size_t i = 0; i < args.size(); ++i)
                values.push_back(argument(image.types.at(fn.frame_types[i]), args[i]).value());
            const auto before = session.execution.steps();
            const auto reply = session.execution.invoke_callback(target, 1, values,
                [&](const HostRequest& nested) { return session.serve(nested); },
                proof::step_allowance(spec, check.remaining_steps));
            proof::require(reply.has_value());
            check.charge(session.execution.steps() - before);
            answer = result(image.types.at(fn.result_type), *reply).value.bytes;
        }
        validate_scalar(spec["out"], answer);
        proof::require(answer.size() <= session.default_cells);
        return answer;
    };
    auto answer = check.apply(name, inputs);
    session.default_fuel = check.fuel;
    return answer;
}

} // namespace

struct ModuleServices::State {
    std::set<std::string> trusted;
    bool admits(std::string_view bytes) const {
        // Hash the same complete bytes that decode will consume, including
        // the archive's own checksum. Never trust a digest from the file.
        return !trusted.empty() && bytes.size() <= modules::max_bytes && trusted.contains(util::sha256_hex(bytes));
    }

    std::map<std::int64_t, std::unique_ptr<Session>> sessions;
    std::int64_t next = 1;
    std::map<std::uint64_t, modules::Certified> providers;
};

void ModuleServices::set_trusted_archives(std::set<std::string> sha256) {
    state_->trusted = std::move(sha256);
}

ModuleServices::~ModuleServices() = default;

ModuleServices::ModuleServices(nvm::ConsoleSink& output, nvm::ConsoleSink& err, nvm::ConsoleSource& input,
                               const nvm::Capabilities& capabilities, nvm::StandardServices& run)
    : state_(std::make_unique<State>()) {
    const auto add = [&](nvm::HostSignature sig, nvm::FunctionService::Handler handler) {
        services_.push_back(std::make_unique<nvm::FunctionService>(std::move(sig), std::move(handler)));
    };
    const auto open = [this, &output, &err, &input, &run, capabilities](const HostRequest& request) {
        const auto& args = request.arguments;
        const auto steps = as_int64(args[3]);
        const auto cells = as_int64(args[4]);
        if (steps <= 0 || cells <= 0) return fail(error::invalid_input);
        nvm::RunLimits limits;
        if (static_cast<std::uint64_t>(steps) > limits.max_steps ||
            static_cast<std::uint64_t>(cells) > limits.max_heap_cells || state_->sessions.size() >= 16)
            return fail(error::too_large);
        limits.max_steps = steps;
        limits.max_heap_cells = cells;
        limits.max_stack_cells = std::min(limits.max_stack_cells, limits.max_heap_cells);
        limits.max_frames = std::min<std::uint64_t>(limits.max_frames, limits.max_heap_cells);
        try {
            const auto& bytes = args[0].bytes;
            if (!state_->admits(bytes)) return denied();
            auto archive = modules::decode({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
            if (archive.contract != args[1].bytes) return fail(error::invalid_input);
            const auto granted = [&](std::string_view cap) {
                return std::ranges::any_of(args[2].elements, [&](const auto& grant) { return grant.bytes == cap; });
            };
            auto caps = capabilities;
            caps.raw = caps.ebpf = caps.native = caps.app = caps.http_server = caps.sql = false;
            caps.fs &= granted("fs");
            caps.net &= granted("net");
            caps.http_client &= granted("http_client");
            caps.entropy &= granted("entropy");
            caps.env &= granted("env");
            caps.clock &= granted("clock");
            for (const auto& cap : archive.capabilities) {
                if ((cap == "fs" && caps.fs) || (cap == "net" && caps.net) ||
                    (cap == "http_client" && caps.http_client) || (cap == "clock" && caps.clock) ||
                    (cap == "entropy" && caps.entropy) || (cap == "env" && caps.env) ||
                    (cap == "console" && granted(cap))) continue;
                return denied();
            }
            auto image = nvr::load(archive.image);
            modules::check_image(image, archive.capabilities);
            auto session = std::make_unique<Session>(std::move(image), limits, output, err, input, caps);
            session->services.share_exchanges(run);
            if (args.size() == 6) {
                const auto profiles = proof::Json::parse(args[5].bytes);
                session->methods = profiles[archive.contract]["methods"];
                session->default_fuel = static_cast<std::size_t>(steps);
                session->default_cells = static_cast<std::size_t>(cells);
            }
            if (!session->start()) return fail(error::interrupted);
            const auto id = state_->next++;
            state_->sessions.emplace(id, std::move(session));
            return HostCompletion::ok(int64_value(id));
        } catch (const std::exception&) {
            return fail(error::invalid_input);
        }
    };
    add(signature("neura.modules.open", {byte_list(), text(), text_list(), int64(), int64()}, int64()), open);
    add({"neura.modules.open", 2, {byte_list(), text(), text_list(), int64(), int64(), text()}, int64(), uint32()}, open);

    const nvm::HostType token(Kind::Unsigned, 64);
    add(signature("neura.modules.certify", {byte_list(), int64(), text(), text()}, token),
        [this](const HostRequest& request) {
            const auto& args = request.arguments;
            const auto limit = as_int64(args[1]);
            if (limit <= 0) return fail(error::invalid_input);
            if (state_->providers.size() >= 16) return fail(error::too_large);
            try {
                const auto& bytes = args[0].bytes;
                if (!state_->admits(bytes)) return denied();
                const auto archive = modules::decode({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
                auto provider = modules::certify(archive, args[2].bytes, args[3].bytes, limit);
                const auto id = (std::uint64_t{1} << 48) + state_->providers.size();
                state_->providers.emplace(id, std::move(provider));
                return HostCompletion::ok(scalar(id));
            } catch (const std::exception&) {
                return fail(error::invalid_input);
            }
        });
    const nvm::HostType words(Kind::List, std::vector<nvm::HostType>{uint32()});
    add(signature("neura.modules.lookup", {token, text(), words}, uint32()), [this](const HostRequest& request) {
        const auto& args = request.arguments;
        try {
            const auto& operation = state_->providers.at(args[0].bits).at(args[1].bytes);
            std::vector<std::uint32_t> values;
            for (const auto& arg : args[2].elements) values.push_back(static_cast<std::uint32_t>(arg.bits));
            return HostCompletion::ok(scalar(operation.lookup(values)));
        } catch (const std::exception&) {
            return fail(error::invalid_input);
        }
    });
    add(signature("neura.modules.call", {int64(), text(), text_list()}, text()), [this](const HostRequest& request) {
        const auto& args = request.arguments;
        const auto it = state_->sessions.find(as_int64(args[0]));
        if (it == state_->sessions.end()) return fail(error::not_found);
        auto& session = *it->second;
        const auto& image = session.image;
        const auto name = "neura.module." + args[1].bytes;
        const auto entry = std::ranges::find(image.callbacks, name, &nvr::Callback::name);
        const auto& spec = std::as_const(session.methods)[args[1].bytes];
        if (entry == image.callbacks.end()) {
            if (!spec.contains("default")) return fail(error::not_found);
            if (args[2].elements.size() != spec["in"].size()) return fail(error::invalid_input);
            proof::Values inputs;
            for (const auto& arg : args[2].elements) inputs.push_back(arg.bytes);
            try {
                for (std::size_t i = 0; i < inputs.size(); ++i) validate_scalar(spec["in"][i], inputs[i]);
            } catch (const std::exception&) { return fail(error::invalid_input); }
            try {
                return HostCompletion::ok(bytes_value(call_default(session, args[1].bytes, inputs)));
            } catch (const std::exception&) {
                state_->sessions.erase(it);
                return fail(error::interrupted);
            }
        }
        const auto& fn = image.functions.at(entry->function);
        if (args[2].elements.size() != fn.parameter_count) return fail(error::invalid_input);
        std::vector<HostValue> values;
        for (std::size_t i = 0; i < fn.parameter_count; ++i) {
            auto value = argument(image.types.at(fn.frame_types[i]), args[2].elements[i].bytes);
            if (!value) return fail(error::invalid_input);
            values.push_back(std::move(*value));
        }
        try {
            const auto reply = session.execution.invoke_callback(name, 1, values,
                [&](const HostRequest& nested) { return session.serve(nested); }, proof::step_allowance(spec));
            if (reply) return result(image.types.at(fn.result_type), *reply);
        } catch (const std::exception&) {
            // A failed provider never resumes, even if the host catches the error.
        }
        state_->sessions.erase(it);
        return fail(error::interrupted);
    });
    add(signature("neura.modules.close", {int64()}, void_type()), [this](const HostRequest& request) {
        if (!state_->sessions.erase(as_int64(request.arguments.at(0)))) return fail(error::not_found);
        return HostCompletion::ok();
    });
}

void ModuleServices::register_all(nvm::HostRegistry& registry) {
    for (auto& service : services_) registry.add(*service);
}

void ModuleServices::end_run() {
    // What the run left untouched is only read, so a forked worker keeps
    // sharing its page.
    if (!state_->sessions.empty()) state_->sessions.clear();
    if (!state_->providers.empty()) state_->providers.clear();
    if (state_->next != 1) state_->next = 1;
}

} // namespace neura::runner
