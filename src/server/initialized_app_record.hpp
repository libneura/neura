#pragma once

#include "server/bodyless_app_exchange.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace neura::server {

// Private M4 data-only record checkpoint. An approved pure donor completes
// with either one two-i64 object or a closed parent->leaf tree. No object
// handle leaves the donor. An opted-in App still runs ordinary startup
// and allocates its own record through a matching data binding or its
// reviewed cold initializer. This is not a process snapshot or replay.
class InitializedAppRecord final {
public:
    using Digest=std::array<std::uint8_t,32>;
    enum class Mode { Disabled, ExplicitCold, ExplicitCapture };
    enum class Shape { Pair, OwnedLeaf };
    static constexpr std::uint32_t schema=1, evaluator=1;
    static constexpr std::uint32_t cold_miss=0x584d3401;
    struct Identity {
        Digest application, initializer;
        std::uint32_t function, layout;
        std::int64_t config;
        std::uint64_t config_epoch;
        std::uint32_t schema_revision=schema, evaluator_revision=evaluator;
        Shape shape=Shape::Pair;
        std::uint32_t leaf_layout=nvr::absent;
        bool operator==(const Identity&) const = default;
    };

    static Digest digest(std::span<const std::uint8_t> bytes) {
        util::Sha256 hash;
        hash.update(bytes);
        return hash.finish();
    }

    static InitializedAppRecord prepare(Mode mode,Identity approved,
                                        std::vector<std::uint8_t> application,std::vector<std::uint8_t> initializer) {
        if ((mode!=Mode::ExplicitCold && mode!=Mode::ExplicitCapture) || !approved.config_epoch ||
            approved.schema_revision!=schema || approved.evaluator_revision!=evaluator ||
            (approved.shape!=Shape::Pair && approved.shape!=Shape::OwnedLeaf) ||
            ((approved.shape==Shape::Pair) != (approved.leaf_layout==nvr::absent)))
            throw std::invalid_argument("record checkpoint policy/version not eligible");
        if (application.empty() || application.size()>32*1024*1024 || initializer.empty() ||
            initializer.size()>1024*1024 || digest(application)!=approved.application ||
            digest(initializer)!=approved.initializer)
            throw std::invalid_argument("record checkpoint image did not match approved pin");
        auto app=std::make_shared<const nvr::Image>(nvr::load(application));
        if (app->transferable_layouts || app->native_library || !app->callbacks.empty() ||
            std::ranges::count_if(app->imports,[&](const auto& i){return i.name==binding(approved.shape);})!=1)
            throw std::invalid_argument("record checkpoint App requires one isolated typed binding");
        nvm::ServerRequest probe;
        probe.method="GET"; probe.target="/"; probe.scheme="http";
        (void)services(*app,std::make_shared<BodylessAppExchange>(std::move(probe),512,512),approved.config,approved.shape,{});

        const auto donor=nvr::load(initializer);
        verify_donor(donor,approved);
        std::optional<Fields> fields;
        if (mode==Mode::ExplicitCapture) {
            nvm::RunLimits limits;
            limits.tier=0;
            limits.jit=jit::Mode::Off;
            limits.tier_check_off="internal pure fixed-shape checkpoint initializer";
            limits.max_steps=32'768;
            limits.max_frames=32;
            limits.max_heap_cells=1024;
            limits.max_handles=256;
            const std::array args{std::bit_cast<std::uint64_t>(approved.config)};
            nvm::Execution init(donor,approved.function,args,limits);
            if (init.advance().kind!=nvm::Event::Kind::Completed)
                throw std::invalid_argument("record checkpoint donor failed bounded completion");
            if (approved.shape==Shape::Pair) {
                const auto pair=init.completed_plain_i64_pair(approved.function,approved.layout);
                if (!pair)
                    throw std::invalid_argument("record checkpoint donor did not finish with exactly one fully initialized object");
                fields=Fields{(*pair)[0],(*pair)[1],0};
            } else {
                fields=init.completed_plain_i64_tree(approved.function,approved.layout,approved.leaf_layout);
                if (!fields)
                    throw std::invalid_argument("record checkpoint donor did not finish with exactly one owned leaf");
            }
        }
        return InitializedAppRecord(std::move(approved),std::move(app),fields);
    }

    std::unique_ptr<RequestExecution> make_request(const Identity& expected,
          std::shared_ptr<BodylessAppExchange> exchange,RequestExecution::Limits limits,RequestExecution::Done done) const {
        if (expected!=approved_ || !exchange)
            throw std::invalid_argument("stale record checkpoint identity or missing isolated exchange");
        return std::make_unique<RequestExecution>(app_,std::span<const std::string>{},
            services(*app_,std::move(exchange),approved_.config,approved_.shape,fields_),limits,std::move(done));
    }

    bool captured() const noexcept { return fields_.has_value(); }

private:
    using Fields=std::array<std::uint64_t,3>;
    static constexpr std::string_view binding(Shape shape) {
        return shape==Shape::Pair ? "neura.service.snapshot.record_i64_pair" :
                                   "neura.service.snapshot.record_i64_owned_leaf";
    }
    static constexpr std::size_t field_count(Shape shape) { return shape==Shape::Pair ? 2 : 3; }
    static constexpr nvr::Type i64{nvr::TypeKind::Signed,64};

    class RecordFields final : public AsyncRequestService {
    public:
        RecordFields(std::int64_t config,Shape shape,std::optional<Fields> fields)
            : expected_(std::bit_cast<std::uint64_t>(config)),fields_(fields),field_count_(field_count(shape)),
              signature_{std::string(binding(shape)),1,{nvm::HostType(i64)},
                  {nvr::TypeKind::Object,std::vector<nvm::HostType>(field_count_,nvm::HostType(i64))},
                  {nvr::TypeKind::Unsigned,32}} {}
        const nvm::HostSignature& signature() const override { return signature_; }
        Started begin_async(const nvm::HostRequest& req,std::shared_ptr<RequestReadiness>) override {
            if (used_ || req.arguments.size()!=1 || req.arguments[0].bits!=expected_ ||
                !req.arguments[0].bytes.empty() || !req.arguments[0].elements.empty())
                return nvm::HostCompletion::failed({nvm::host_error::capability_denied,{},{}});
            used_=true;
            if (!fields_) return nvm::HostCompletion::failed({cold_miss,{},{}});
            nvm::HostValue pair;
            for (std::size_t i=0;i<field_count_;++i) pair.elements.push_back({(*fields_)[i],{},{}});
            return nvm::HostCompletion::ok(std::move(pair));
        }
    private:
        const std::uint64_t expected_;
        const std::optional<Fields> fields_;
        const std::size_t field_count_;
        bool used_=false;
        const nvm::HostSignature signature_;
    };

    static RequestExecution::Services services(const nvr::Image& image,std::shared_ptr<BodylessAppExchange> exchange,
                                                std::int64_t config,Shape shape,std::optional<Fields> fields) {
        RequestExecution::Services local;
        local.push_back(std::make_unique<RecordFields>(config,shape,fields));
        return BodylessAppExchange::bind_local(image,std::move(exchange),std::move(local),
                                               BodylessAppExchange::Profile::PureRecordCheckpoint);
    }

    static bool scalar(nvr::TypeKind kind) {
        return kind==nvr::TypeKind::Bool || kind==nvr::TypeKind::Signed || kind==nvr::TypeKind::Unsigned;
    }

    static void verify_donor(const nvr::Image& image,const Identity& id) {
        if (!image.imports.empty() || !image.callbacks.empty() || image.native_library ||
            image.transferable_layouts || !image.globals.empty() || id.function>=image.functions.size() ||
            id.layout>=image.layouts.size() || !std::ranges::all_of(image.constants,[&](const auto& c) {
                const auto kind=image.types[c.type].kind;
                // The SDK shell's unused diagnostic text is allowed in
                // its temporary constants, never in reachable donor code.
                return scalar(kind) || kind==nvr::TypeKind::Text;
            })) throw std::invalid_argument("record checkpoint donor contains external or nonlocal state");
        if (id.shape==Shape::Pair) {
            if (!nvm::Execution::checkpoint_plain_i64_pair_layout(image,id.layout))
                throw std::invalid_argument("record checkpoint requires exact plain two-i64 layout");
        } else if (!nvm::Execution::checkpoint_plain_i64_tree_layout(image,id.layout,id.leaf_layout)) {
            throw std::invalid_argument("record checkpoint requires exact plain owned-leaf layouts");
        }
        const auto object=[&](std::uint32_t type,std::uint32_t layout) {
            return image.types[type].kind==nvr::TypeKind::Object && image.types[type].reference==layout;
        };
        const auto owned=[&](std::uint32_t type) {
            return object(type,id.layout) || (id.shape==Shape::OwnedLeaf && object(type,id.leaf_layout));
        };
        const auto allowed=[&](std::uint32_t type) { return scalar(image.types[type].kind) || owned(type); };
        const auto allowed_value=[&](const nvr::Value& value) { return allowed(value.type); };
        const auto& entry=image.functions[id.function];
        if (entry.parameter_count!=1 || image.types[entry.frame_types.front()]!=i64 ||
            !object(entry.result_type,id.layout) || !entry.more_results.empty())
            throw std::invalid_argument("record checkpoint donor has wrong direct signature");
        std::vector<bool> seen(image.functions.size());
        std::vector<std::uint32_t> pending{id.function};
        std::size_t allocation_sites=0, leaf_sites=0;
        seen[id.function]=true;
        while (!pending.empty()) {
            const auto& f=image.functions[pending.back()];
            pending.pop_back();
            if ((!allowed(f.result_type) && image.types[f.result_type].kind!=nvr::TypeKind::Void) ||
                !f.more_results.empty() || !std::ranges::all_of(f.frame_types,allowed))
                throw std::invalid_argument("record checkpoint donor can retain an unsupported value");
            for (const auto& block:f.blocks) {
                if (!std::ranges::all_of(block.inputs,allowed_value))
                    throw std::invalid_argument("record checkpoint donor can retain an unsupported value");
                for (const auto& e:block.exits) {
                    if (!std::ranges::all_of(e.arguments,allowed_value) ||
                        !std::ranges::all_of(e.assignments,[&](const auto& item){return allowed_value(item.value);}))
                        throw std::invalid_argument("record checkpoint donor can retain an unsupported value");
                    using enum nvr::ExitKind;
                    switch (e.kind) {
                    case Continue: case Return: case Trap: break;
                    case Call:
                        if (!seen[e.target]) { pending.push_back(e.target); seen[e.target]=true; }
                        break;
                    case State:
                        if (e.operation==nvr::StateOp::AllocateObject && e.immediate==id.layout) ++allocation_sites;
                        else if (e.operation==nvr::StateOp::AllocateObject && id.shape==Shape::OwnedLeaf &&
                                 e.immediate==id.leaf_layout) ++leaf_sites;
                        else if (e.operation!=nvr::StateOp::WriteField || e.arguments.empty() ||
                                 !owned(e.arguments.front().type))
                            throw std::invalid_argument("record checkpoint donor can perform an unsupported state operation");
                        break;
                    default: throw std::invalid_argument("record checkpoint donor can commit an external effect");
                    }
                }
            }
        }
        if (allocation_sites!=1 || leaf_sites!=static_cast<std::size_t>(id.shape==Shape::OwnedLeaf))
            throw std::invalid_argument("record checkpoint donor must contain one allocation site per approved layout");
    }

    InitializedAppRecord(Identity approved,std::shared_ptr<const nvr::Image> app,std::optional<Fields> fields)
        : approved_(std::move(approved)),app_(std::move(app)),fields_(fields) {}
    const Identity approved_;
    const std::shared_ptr<const nvr::Image> app_;
    const std::optional<Fields> fields_;
};

} // namespace neura::server
