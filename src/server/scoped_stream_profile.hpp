#pragma once

#include "server/scoped_app_profile.hpp"

namespace neura::server {

// Closed internal v2 App ABI, distinct from the buffered v1 prepared role.
// No snapshots, installed host provider registration, foreign code or replay.
class ScopedStreamProfileV2 {
public:
    static constexpr std::uint64_t lifetime_steps = 2'000'000;
    enum class Operation : unsigned { Receive, Permit, Open, Chunk, Close };
    static constexpr unsigned lanes = 2;

    static ScopedStreamProfileV2 verify(std::shared_ptr<const nvr::Image> image) {
        if (!image || !image->transferable_layouts || image->native_library || !image->callbacks.empty() ||
            image->imports.size() != 5)
            throw std::invalid_argument("streaming scoped App requires the closed v2 task ABI");
        for (const auto& f : image->functions) for (const auto& b : f.blocks) for (const auto& e : b.exits)
            if (e.kind == nvr::ExitKind::Scheduler && !ScopedAppProfileV1::supports(e.scheduler))
                throw std::invalid_argument("scheduler operation not supported by streaming scoped App v2");
        const nvm::HostType u64{nvr::TypeKind::Unsigned, 64}, u32{nvr::TypeKind::Unsigned, 32}, text{nvr::TypeKind::Text};
        using Signature = ScopedAppProfileV1::Signature;
        Signature receive({"neura.service.scoped.stream.receive", 2, {}, {nvr::TypeKind::Object, {u64, text}}, u32});
        Signature permit({"neura.service.scoped.stream.permit", 2, {u64}, {}, u32});
        Signature open({"neura.service.scoped.stream.open", 2, {u64, u32}, {}, u32});
        Signature chunk({"neura.service.scoped.stream.chunk", 2, {u64, text}, {}, u32});
        Signature close({"neura.service.scoped.stream.close", 2, {u64}, {}, u32});
        const std::array<nvm::HostService*, 5> signatures{&receive, &permit, &open, &chunk, &close};
        nvm::HostRegistry registry;
        for (auto* provider : signatures) registry.add(*provider);
        const auto bound = nvm::bind(*image, registry);
        std::array<Operation, 5> operations{};
        std::array<bool, operations.size()> seen{};
        for (std::size_t i = 0; i < operations.size(); ++i) {
            const auto where = std::ranges::find(signatures, bound.services[i]);
            const auto index = static_cast<std::size_t>(where - signatures.begin());
            if (index >= operations.size() || std::exchange(seen[index], true))
                throw std::invalid_argument("scoped stream v2 roles must each bind exactly once");
            operations[i] = static_cast<Operation>(index);
        }
        return ScopedStreamProfileV2(std::move(image), operations);
    }

    const nvr::Image& image() const { return *image_; }
    std::size_t imports() const { return operations_.size(); }
    Operation operation(std::size_t index) const { return operations_.at(index); }

private:
    ScopedStreamProfileV2(std::shared_ptr<const nvr::Image> image, std::array<Operation, 5> operations)
        : image_(std::move(image)), operations_(operations) {}
    const std::shared_ptr<const nvr::Image> image_;
    const std::array<Operation, 5> operations_;
};

} // namespace neura::server
