#pragma once

#include "server/bodyless_app_exchange.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace neura::server {

// Data-only A2 prerequisite: a separate verified initializer completes
// and only one integer survives. Every App VM still starts normally.
class InitializedAppSeed {
public:
    using Digest = std::array<std::uint8_t, 32>;
    enum class Policy { Disabled, ExplicitPureSeed };
    static constexpr std::uint32_t schema = 1;
    static constexpr std::uint32_t evaluator_revision = 1;

    struct Identity {
        Digest app;
        Digest initializer;
        std::uint32_t function;
        std::int64_t config;
        std::uint64_t config_epoch;
        std::uint32_t schema_version = schema;
        std::uint32_t runtime_revision = evaluator_revision;
        bool operator==(const Identity&) const = default;
    };

    static InitializedAppSeed capture(Policy policy, Identity approved, std::vector<std::uint8_t> app,
                                      std::vector<std::uint8_t> initializer) {
        check_policy(policy, approved);
        // Hash and parse the same owned bytes, never an approval pathname.
        if (app.empty() || app.size() > 32 * 1024 * 1024 || initializer.empty() || initializer.size() > 1024 * 1024 ||
            digest(app) != approved.app || digest(initializer) != approved.initializer)
            throw std::invalid_argument("initialized App seed image did not match its approved pin");
        auto application = std::make_shared<const nvr::Image>(nvr::load(app));
        if (application->transferable_layouts || application->native_library || !application->callbacks.empty() ||
            std::ranges::count_if(application->imports, [](const auto& op) { return op.name == service_name; }) != 1)
            throw std::invalid_argument("initialized App seed requires a serial App with one typed seed import");

        // Check exact App provider bindings without executing App code.
        nvm::ServerRequest probe;
        probe.method = "GET";
        probe.target = "/";
        probe.scheme = "http";
        (void)bindings(*application, std::make_shared<BodylessAppExchange>(std::move(probe), 512, 512), 0);

        const auto program = nvr::load(initializer);
        verify_initializer(program, approved.function);
        nvm::RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        limits.tier_check_off = "verified pure seed initializer";
        limits.max_steps = 32'768;
        limits.max_frames = 32;
        limits.max_heap_cells = 1'024;
        const std::array argument{std::bit_cast<std::uint64_t>(approved.config)};
        nvm::Execution call(program, approved.function, argument, limits);
        const auto done = call.advance();
        if (done.kind != nvm::Event::Kind::Completed)
            throw std::invalid_argument("seed initializer failed to reach bounded completion");
        return InitializedAppSeed(std::move(approved), std::move(application), done.result);
    }

    std::unique_ptr<RequestExecution> make_request(Policy policy, const Identity& expected,
        std::shared_ptr<BodylessAppExchange> exchange, RequestExecution::Limits limits, RequestExecution::Done done) const {
        check_policy(policy, expected);
        if (approved_ != expected || !exchange)
            throw std::invalid_argument("stale initialized App seed identity or missing request exchange");
        // Keep the copied-value provider inseparable from its pinned App.
        return std::make_unique<RequestExecution>(app_, std::span<const std::string>{},
            bindings(*app_, std::move(exchange), seed_), limits, std::move(done));
    }

    static Digest digest(std::span<const std::uint8_t> bytes) {
        util::Sha256 hash;
        hash.update(bytes);
        return hash.finish();
    }

private:
    static constexpr std::string_view service_name = "neura.service.snapshot.seed_i64";

    class SeedProvider final : public AsyncRequestService {
    public:
        explicit SeedProvider(std::uint64_t value) : value_(value) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness>) override {
            if (!request.arguments.empty())
                return nvm::HostCompletion::failed({nvm::host_error::invalid_input, {}, {}});
            return nvm::HostCompletion::ok({value_, {}, {}});
        }
    private:
        const std::uint64_t value_;
        const nvm::HostSignature signature_{std::string(service_name), 1, {},
            {nvr::TypeKind::Signed, 64}, {nvr::TypeKind::Unsigned, 32}};
    };

    static RequestExecution::Services bindings(const nvr::Image& image, std::shared_ptr<BodylessAppExchange> exchange,
                                               std::uint64_t seed) {
        RequestExecution::Services local;
        local.push_back(std::make_unique<SeedProvider>(seed));
        return BodylessAppExchange::bind_local(image, std::move(exchange), std::move(local),
                                               BodylessAppExchange::Profile::PureSeed);
    }

    static void check_policy(Policy policy, const Identity& identity) {
        if (policy != Policy::ExplicitPureSeed || identity.schema_version != schema ||
            identity.runtime_revision != evaluator_revision || !identity.config_epoch)
            throw std::invalid_argument("initialized App seed policy or compatibility revision not eligible");
    }

    static bool integer(nvr::TypeKind kind) {
        using enum nvr::TypeKind;
        return kind == Bool || kind == Signed || kind == Unsigned;
    }

    static void verify_initializer(const nvr::Image& image, std::uint32_t function) {
        // No global or handle-bearing static object, even unreachable:
        // the VM initializes the complete constant pool before a direct call.
        // SDK diagnostic text may exist only in this temporary heap.
        if (!image.imports.empty() || !image.callbacks.empty() || image.native_library ||
            image.transferable_layouts || !image.globals.empty() || function >= image.functions.size() ||
            !std::ranges::all_of(image.constants, [&](const auto& value) {
                const auto kind = image.types[value.type].kind;
                return integer(kind) || kind == nvr::TypeKind::Text;
            }))
            throw std::invalid_argument("initialized App seed initializer is not an integer-only artifact");
        const auto& root = image.functions[function];
        const nvr::Type i64{nvr::TypeKind::Signed, 64};
        if (root.parameter_count != 1 || image.types[root.frame_types.front()] != i64 ||
            image.types[root.result_type] != i64 || !root.more_results.empty())
            throw std::invalid_argument("initialized App seed requires an explicitly pinned i64-to-i64 entry");

        std::vector<bool> seen(image.functions.size());
        std::vector<std::uint32_t> pending{function};
        seen[function] = true;
        const auto scalar = [&](std::uint32_t type) { return integer(image.types[type].kind); };
        const auto integral = [&](const nvr::Value& value) { return scalar(value.type); };
        while (!pending.empty()) {
            const auto& current = image.functions[pending.back()];
            pending.pop_back();
            if (!scalar(current.result_type) || !std::ranges::all_of(current.more_results, scalar) ||
                !std::ranges::all_of(current.frame_types, scalar))
                throw std::invalid_argument("initializer would retain a non-integer stack value");
            for (const auto& block : current.blocks) {
                if (!std::ranges::all_of(block.inputs, integral))
                    throw std::invalid_argument("initializer graph input is not an integer");
                for (const auto& exit : block.exits) {
                    using enum nvr::ExitKind;
                    if (exit.kind != Continue && exit.kind != Call && exit.kind != Return && exit.kind != Trap)
                        throw std::invalid_argument("initializer can commit a non-pure operation");
                    if (!std::ranges::all_of(exit.arguments, integral) ||
                        !std::ranges::all_of(exit.assignments, [&](const auto& item) { return integral(item.value); }))
                        throw std::invalid_argument("initializer exit value is not an integer");
                    if (exit.kind == Call && !seen[exit.target]) {
                        seen[exit.target] = true;
                        pending.push_back(exit.target);
                    }
                }
            }
        }
    }

    InitializedAppSeed(Identity id, std::shared_ptr<const nvr::Image> app, std::uint64_t seed)
        : approved_(std::move(id)), app_(std::move(app)), seed_(seed) {}

    const Identity approved_;
    const std::shared_ptr<const nvr::Image> app_;
    const std::uint64_t seed_;
};

} // namespace neura::server
