#pragma once

#include "nvm/host.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <utility>

namespace neura::server {

// Internal profile for a verified, owner-thread reference App. This
// narrows a structurally loaded image; it does not replace nvr::load,
// authorize a digest, evaluate the guest, or expose a public provider.
class ScopedAppProfileV1 {
public:
    enum class Operation : unsigned { Receive, Permit, Respond };
    static constexpr unsigned lanes = 2;

    // The launcher must supply the immutable result of nvr::load for its
    // pinned image. Borrow no object/type/layout identifiers from another
    // image: compare the declared structural host signatures instead.
    static ScopedAppProfileV1 verify(std::shared_ptr<const nvr::Image> image) {
        if (!image || !image->transferable_layouts || image->native_library || !image->callbacks.empty())
            throw std::invalid_argument("scoped App needs a verified task image without foreign bindings");
        if (image->imports.size() != 3)
            throw std::invalid_argument("scoped App requires exactly three host imports");

        for (const auto& function : image->functions) for (const auto& block : function.blocks)
            for (const auto& exit : block.exits)
                if (exit.kind == nvr::ExitKind::Scheduler && !supports(exit.scheduler))
                    throw std::invalid_argument("scheduler operation not supported by scoped App profile v1");

        const nvm::HostType u64{nvr::TypeKind::Unsigned, 64};
        const nvm::HostType u32{nvr::TypeKind::Unsigned, 32};
        const nvm::HostType text{nvr::TypeKind::Text};
        Signature receive({"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {u64, text}}, u32});
        Signature permit({"neura.service.scoped.permit", 1, {u64}, {}, u32});
        Signature respond({"neura.service.scoped.respond", 1, {u64, u32, text}, {}, u32});
        const std::array<const nvm::HostService*, 3> signatures{&receive, &permit, &respond};
        nvm::HostRegistry registry;
        registry.add(receive);
        registry.add(permit);
        registry.add(respond);
        const auto bound = nvm::bind(*image, registry);
        std::array<Operation, 3> result{};
        std::array<bool, 3> seen{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto where = std::ranges::find(signatures, bound.services[i]);
            const auto index = static_cast<std::size_t>(where - signatures.begin());
            if (index >= seen.size() || std::exchange(seen[index], true))
                throw std::invalid_argument("scoped App host roles must each bind exactly once");
            result[i] = static_cast<Operation>(index);
        }
        return ScopedAppProfileV1(std::move(image), result);
    }

    const nvr::Image& image() const { return *image_; }
    Operation operation(std::size_t index) const { return operations_.at(index); }
    std::size_t imports() const { return operations_.size(); }

private:
    friend class ScopedStreamProfileV2;
    friend class ScopedLookupProfileV4;
    class Signature final : public nvm::HostService {
    public:
        explicit Signature(nvm::HostSignature signature) : signature_(std::move(signature)) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        nvm::HostCompletion invoke(const nvm::HostRequest&) override {
            throw std::logic_error("scoped App signatures do not install directly callable providers");
        }
    private:
        nvm::HostSignature signature_;
    };

    static bool supports(nvr::SchedulerOp op) {
        // A closed set: a new scheduler operation cannot accidentally gain
        // authority in this profile when NVR grows. No started host I/O,
        // timers/deadline registration, select, or nested parallel work.
        using enum nvr::SchedulerOp;
        switch (op) {
        case ScopeEnter: case ScopeExit: case Spawn: case Join: case IsFinished:
        case ScopeCancel: case ScopeIsCancelled: case ScopeDeadline: case TaskCancelled: case TaskDeadline:
        case Take: case ChannelOpen: case ChannelSend: case ChannelReceive:
        case ChannelTrySend: case ChannelTryReceive: case ChannelClose:
        case GuardOpen: case GuardEnter: case GuardExit:
            return true;
        default:
            return false;
        }
    }

    ScopedAppProfileV1(std::shared_ptr<const nvr::Image> image, std::array<Operation, 3> operations)
        : image_(std::move(image)), operations_(operations) {}

    std::shared_ptr<const nvr::Image> image_;
    std::array<Operation, 3> operations_;
};

} // namespace neura::server
