#pragma once

#include "server/scoped_app_profile.hpp"

namespace neura::server {

// Structural preflight only. No launcher or callable provider uses this role.
// The caller must already hold a structurally loaded, immutable, pinned image.
class ScopedLookupProfileV4 {
public:
    enum class Operation : unsigned { Receive, Permit, Open, Chunk, Close, Lookup };
    static constexpr unsigned lanes = 2;
    static constexpr auto prefix = "neura.service.scoped.lookup.";
    static constexpr unsigned version = 4;

    static ScopedLookupProfileV4 verify(std::shared_ptr<const nvr::Image> image) {
        if (!image || !image->transferable_layouts || image->native_library || !image->callbacks.empty() ||
            image->imports.size() != count)
            throw std::invalid_argument("scoped lookup requires the exact six-import v4 task ABI");
        for (const auto& f : image->functions) for (const auto& b : f.blocks) for (const auto& e : b.exits)
            if (e.kind == nvr::ExitKind::Scheduler && !ScopedAppProfileV1::supports(e.scheduler))
                throw std::invalid_argument("scheduler operation not supported by scoped lookup v4");

        using nvm::HostType;
        using Signature = ScopedAppProfileV1::Signature;
        using nvr::TypeKind;
        const HostType u64{TypeKind::Unsigned, 64}, i64{TypeKind::Signed, 64}, u32{TypeKind::Unsigned, 32};
        const HostType text{TypeKind::Text}, u8{TypeKind::Unsigned, 8}, bytes{TypeKind::List, {u8}};
        const auto name = [](std::string_view suffix) { return std::string(prefix) + std::string(suffix); };
        const HostType assigned{TypeKind::Object, {u64, text, bytes}};
        Signature receive({name("receive"), version, {}, assigned, u32});
        Signature permit({name("permit"), version, {u64}, {}, u32});
        Signature open({name("open"), version, {u64, u32}, {}, u32});
        Signature chunk({name("chunk"), version, {u64, text}, {}, u32});
        Signature close({name("close"), version, {u64}, {}, u32});
        Signature lookup({name("read_i64"), version, {u64, u64}, i64, u32});
        const std::array<nvm::HostService*, count> expected{&receive, &permit, &open, &chunk, &close, &lookup};
        nvm::HostRegistry registry;
        for (auto* provider : expected) registry.add(*provider);
        const auto bound = nvm::bind(*image, registry);
        std::array<Operation, count> operations{};
        std::array<bool, count> seen{};
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = static_cast<std::size_t>(std::ranges::find(expected, bound.services[i]) - expected.begin());
            if (index >= count || std::exchange(seen[index], true))
                throw std::invalid_argument("scoped lookup v4 roles must each bind exactly once");
            operations[i] = static_cast<Operation>(index);
        }
        return ScopedLookupProfileV4(std::move(image), operations);
    }

    const nvr::Image& image() const { return *image_; }
    Operation operation(std::size_t index) const { return operations_.at(index); }

private:
    static constexpr std::size_t count = 6;
    ScopedLookupProfileV4(std::shared_ptr<const nvr::Image> image, std::array<Operation, count> operations)
        : image_(std::move(image)), operations_(operations) {}
    const std::shared_ptr<const nvr::Image> image_;
    const std::array<Operation, count> operations_;
};

} // namespace neura::server
