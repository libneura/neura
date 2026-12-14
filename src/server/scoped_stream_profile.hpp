#pragma once

#include "server/scoped_app_profile.hpp"

namespace neura::server {

// Closed internal v2 App ABI, distinct from the buffered v1 prepared role.
// No snapshots, installed host provider registration, foreign code or replay.
class ScopedStreamProfileV2 {
public:
    static constexpr std::uint64_t lifetime_steps = 2'000'000;
    static constexpr std::uint64_t request_steps = 4'096;
    enum class Operation : unsigned { Receive, Permit, Open, Chunk, Close };
    static constexpr unsigned lanes = 2;

    static ScopedStreamProfileV2 verify(std::shared_ptr<const nvr::Image> image) {
        return verify_exact(std::move(image), false);
    }
    static ScopedStreamProfileV2 verify_duplex(std::shared_ptr<const nvr::Image> image) {
        return verify_exact(std::move(image), true);
    }
    bool duplex() const { return duplex_; }

private:
    static ScopedStreamProfileV2 verify_exact(std::shared_ptr<const nvr::Image> image, bool duplex) {
        if (!image || !image->transferable_layouts || image->native_library || !image->callbacks.empty() ||
            image->imports.size() != 5)
            throw std::invalid_argument("streaming scoped App requires the closed v2 task ABI");
        for (const auto& f : image->functions) for (const auto& b : f.blocks) for (const auto& e : b.exits)
            if (e.kind == nvr::ExitKind::Scheduler && !ScopedAppProfileV1::supports(e.scheduler))
                throw std::invalid_argument("scheduler operation not supported by streaming scoped App v2");
        const nvm::HostType u64{nvr::TypeKind::Unsigned, 64}, u32{nvr::TypeKind::Unsigned, 32}, text{nvr::TypeKind::Text};
        const nvm::HostType u8{nvr::TypeKind::Unsigned, 8}, bytes{nvr::TypeKind::List, {u8}};
        const auto name = [duplex](std::string_view op) {
            return std::string(duplex ? "neura.service.scoped.duplex." : "neura.service.scoped.stream.") + std::string(op);
        };
        const auto version = duplex ? 3u : 2u;
        using Signature = ScopedAppProfileV1::Signature;
        const nvm::HostType assigned{nvr::TypeKind::Object, duplex
            ? std::vector<nvm::HostType>{u64, text, bytes} : std::vector<nvm::HostType>{u64, text}};
        Signature receive({name("receive"), version, {}, assigned, u32});
        Signature permit({name("permit"), version, {u64}, {}, u32});
        Signature open({name("open"), version, {u64, u32}, {}, u32});
        Signature chunk({name("chunk"), version, {u64, text}, {}, u32});
        Signature close({name("close"), version, {u64}, {}, u32});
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
        return ScopedStreamProfileV2(std::move(image), operations, duplex);
    }

public:
    const nvr::Image& image() const { return *image_; }
    std::size_t imports() const { return operations_.size(); }
    Operation operation(std::size_t index) const { return operations_.at(index); }

private:
    ScopedStreamProfileV2(std::shared_ptr<const nvr::Image> image, std::array<Operation, 5> operations, bool duplex)
        : image_(std::move(image)), operations_(operations), duplex_(duplex) {}
    const std::shared_ptr<const nvr::Image> image_;
    const std::array<Operation, 5> operations_;
    const bool duplex_;
};

} // namespace neura::server
