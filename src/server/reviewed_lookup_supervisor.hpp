#pragma once

#ifdef __linux__
#include "server/reviewed_lookup_http.hpp"

namespace neura::server {

// Private finite supervisor, not a listener or auto-restart loop. Each
// active incarnation is separately authenticated against immutable config.
// The old physical tail owns no data/wire authority in its replacement.
class ReviewedLookupSupervisor final {
public:
    using Clock=ReviewedLookupHttp::Clock;
    struct Snapshot {
        std::optional<std::uint64_t> active,retired;
        std::uint64_t blocking_reserved, blocking_retained, provider_retained;
    };

    ReviewedLookupSupervisor(worker::PreparedMuxImage image,std::string catalog,std::string approved_pin)
        : ReviewedLookupSupervisor(std::move(image),std::move(catalog),std::move(approved_pin),
            [](std::uint64_t id,std::string bytes,std::string_view digest) {
                return private_lookup::Owner(id,std::move(bytes),digest);
            }) {}
    ReviewedLookupSupervisor(const ReviewedLookupSupervisor&)=delete;
    ReviewedLookupSupervisor& operator=(const ReviewedLookupSupervisor&)=delete;

    // The connection owner holds its shared token through all callbacks.
    // A retired service is already draining and can't accept another owner.
    std::shared_ptr<ReviewedLookupHttp> start(Clock::time_point ready_by) {
        require_owner();
        if (active_ || Clock::now()>=ready_by) return {};
        // No second live child: active is cleared only after exact reap
        // and connection/request cleanup. This does not await old SQLite.
        active_=std::shared_ptr<ReviewedLookupHttp>(new ReviewedLookupHttp(
            image_,catalog_,approved_pin_,ready_by,factory_,
            ReviewedLookupHttp::Relay::Mode::EscrowCapacity,physical_capacity_));
        return active_;
    }

    bool retire_failed(std::uint64_t exact_incarnation) {
        require_owner();
        if (retired_ || !active_ || active_->incarnation()!=exact_incarnation ||
            !active_->dead_and_detached()) return false;
        retired_=std::move(active_);
        return true;
    }

    std::optional<private_lookup::Route> collect_retired(std::uint64_t exact_incarnation) {
        require_owner();
        if (!retired_ || retired_->incarnation()!=exact_incarnation) return {};
        auto receipt=retired_->take_physical_tail();
        // Sample only *the old owner*, never use the total shared count
        // as an old-route receipt (a new job may already be live).
        const bool still_physical=retired_->relay_.physical_debt();
        if (!receipt && !still_physical) receipt=retired_->take_physical_tail();
        if (receipt && receipt->process!=exact_incarnation)
            throw std::logic_error("physical completion escaped its verified process incarnation");
        // Shared responder tokens may still retain the object. Keep the
        // one retirement lane reserved until those users actually leave.
        if (!still_physical && retired_.use_count()==1) retired_.reset();
        return receipt;
    }

    Snapshot snapshot() const {
        require_owner();
        const auto limits=physical_capacity_->snapshot();
        constexpr auto blocking=static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations);
        constexpr auto provider=static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles);
        return {active_ ? std::optional(active_->incarnation()) : std::nullopt,
                retired_ ? std::optional(retired_->incarnation()) : std::nullopt,
                limits.reserved[blocking],limits.retained[blocking],limits.retained[provider]};
    }

private:
    friend class private_lookup::OwnerProbe;
    using Factory=private_lookup::Owner (*)(std::uint64_t,std::string,std::string_view);
    ReviewedLookupSupervisor(worker::PreparedMuxImage image,std::string catalog,std::string approved_pin,Factory factory)
        : image_(std::move(image)),catalog_(std::move(catalog)),approved_pin_(std::move(approved_pin)),factory_(factory),
          physical_capacity_(std::make_shared<const nvm::ResourceBudget>(one_physical_ticket())) {}

    static nvm::ResourceAmounts one_physical_ticket() {
        nvm::ResourceAmounts upper{};
        upper[static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations)]=1;
        upper[static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles)]=1;
        return upper;
    }
    void require_owner() const {
        if (owner_!=std::this_thread::get_id()) throw std::logic_error("lookup supervisor used off reactor");
    }
    const std::thread::id owner_=std::this_thread::get_id();
    worker::PreparedMuxImage image_;
    const std::string catalog_,approved_pin_;
    const Factory factory_;
    const private_lookup::Owner::PhysicalBudget physical_capacity_;
    std::shared_ptr<ReviewedLookupHttp> active_,retired_;
};

} // namespace neura::server
#endif
