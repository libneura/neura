#pragma once

#ifdef __linux__

#include "nvm/reactor_wakeup.hpp"
#include "nvm/providers.hpp"
#include "server/request_execution.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>

namespace neura::server {

// Internal M7 preview for detached, local scalar completions. One owner
// controls logical readiness and physical credit, independently of request
// transactions. A producer sees only scalar data and a weak mailbox route;
// it cannot see or mutate a Scope, App exchange, dispatcher, or VM.
class ScopedAppExternal {
    struct Identity {};
    struct Cell {
        enum class State { Open, Published, Closed };
        std::mutex mutex;
        State state = State::Open;
        std::int64_t value = 0;
    };
    struct Receipt;

public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::string_view service_name = "neura.service.preview.await_i64";
    static constexpr auto maximum_drain = std::chrono::seconds(5);

    class Owner {
    public:
        Owner() = default;
        Owner(const Owner&) = delete;
        Owner& operator=(const Owner&) = delete;
    private:
        friend class ScopedAppExternal;
        std::weak_ptr<Identity> root_;
        std::weak_ptr<Receipt> receipt_;
        Clock::time_point deadline_{};
        bool used_ = false;
        bool revoked_ = false;
    };

    enum class Publish { Queued, Duplicate, Closed };
    class Producer {
    public:
        std::int64_t input() const { return input_; }
        Publish complete(std::int64_t value) const {
            std::lock_guard lock(cell_->mutex);
            if (cell_->state == Cell::State::Closed) return Publish::Closed;
            if (cell_->state == Cell::State::Published) return Publish::Duplicate;
            cell_->value = value;
            cell_->state = Cell::State::Published;
            return wake_.notify() == nvm::ReactorWakeup::Publish::Queued ? Publish::Queued : Publish::Closed;
        }

    private:
        friend class ScopedAppExternal;
        Producer(std::int64_t input, nvm::ReactorWakeup::Publisher wake, std::shared_ptr<Cell> cell)
            : input_(input), wake_(std::move(wake)), cell_(std::move(cell)) {}
        std::int64_t input_;
        nvm::ReactorWakeup::Publisher wake_;
        std::shared_ptr<Cell> cell_;
    };

    struct Stats {
        std::size_t physical_pending = 0;
        std::uint64_t completed = 0, late = 0, closed = 0;
        bool draining = false, mailbox_closed = false;
        std::optional<Clock::time_point> cutoff;
    };

    explicit ScopedAppExternal(std::uint32_t capacity)
        : physical_(checked(capacity)), wake_(std::make_unique<nvm::ReactorWakeup>(capacity)) {}
    ScopedAppExternal(const ScopedAppExternal&) = delete;
    ScopedAppExternal& operator=(const ScopedAppExternal&) = delete;
    ~ScopedAppExternal() { close_physical(); }

    std::shared_ptr<Owner> open(Clock::time_point deadline) {
        if (drain_ || !wake_) throw std::logic_error("new external owner after drain");
        auto owner = std::make_shared<Owner>();
        owner->root_ = identity_;
        owner->deadline_ = deadline;
        return owner;
    }

    bool revoke(Owner& owner) {
        if (!owns(owner) || owner.revoked_) return false;
        owner.revoked_ = true;
        if (const auto receipt = owner.receipt_.lock()) {
            receipt->revoked = true;
            receipt->readiness.reset(); // Physical accounting keeps no dispatch route.
        }
        return true;
    }

    std::optional<Producer> take_producer(const Owner& owner) const {
        if (!owns(owner) || owner.revoked_) return {};
        const auto receipt = owner.receipt_.lock();
        if (!receipt || receipt->checked_out || receipt->revoked) return {};
        receipt->checked_out = true;
        return Producer(receipt->input, receipt->wake, receipt->cell);
    }

    void begin_drain(Clock::time_point cutoff) {
        cutoff = std::min(cutoff, Clock::now() + maximum_drain);
        if (!drain_ || cutoff < *drain_) drain_ = cutoff;
    }

    // Only the reactor owner calls this. It drains a bounded batch and
    // consumes each physical operation exactly once, independent of the
    // request's transaction result. A drain cutoff shuts the local
    // mailbox and invalidates tokens; it does not cancel native syscalls.
    void service(Clock::time_point now) {
        if (!wake_) return;
        if (drain_ && now >= *drain_) { close_physical(); return; }
        std::array<nvm::ReactorWakeup::Key, maximum_capacity> keys;
        const auto ready = wake_->drain(keys);
        for (std::size_t i = 0; i < ready.count; ++i) {
            const auto& key = keys[i];
            auto& slot = physical_.at(key.slot_hint());
            if (!slot || slot->wake.key() != key) throw std::logic_error("external completion used the wrong generation");
            auto receipt = std::move(slot);
            std::int64_t value;
            {
                std::lock_guard lock(receipt->cell->mutex);
                if (receipt->cell->state != Cell::State::Published)
                    throw std::logic_error("external receipt arrived before physical completion");
                value = receipt->cell->value;
                receipt->cell->state = Cell::State::Closed;
            }
            wake_->retire(key);
            --physical_pending_;
            bump(completed_);
            if (receipt->revoked || now >= receipt->deadline) {
                receipt->revoked = true;
                receipt->readiness.reset();
                bump(late_);
                continue;
            }
            receipt->answer = value;
            if (auto readiness = std::exchange(receipt->readiness, {})) readiness->signal();
        }
    }

    Stats stats() const {
        return {physical_pending_, completed_, late_, closed_, drain_.has_value(), !wake_, drain_};
    }
    int descriptor() const { return wake_ ? wake_->watch().descriptor() : -1; }

    // Explicit owner-polled mode for an already verified same-heap host
    // operation. The adapter that owns the VM route must validate it
    // separately at submission and immediately before any commitment.
    AsyncRequestService::Started stage_detached(Owner& owner) {
        return begin(owner, 0, {});
    }

    std::unique_ptr<AsyncRequestService> provider(const std::shared_ptr<Owner>& owner) {
        if (!owner || !owns(*owner)) throw std::invalid_argument("foreign external scope owner");
        return std::make_unique<Provider>(*this, owner);
    }

private:
    static constexpr std::uint32_t maximum_capacity = 16;

    struct Receipt {
        Receipt(std::int64_t input, Clock::time_point deadline, nvm::ReactorWakeup::Publisher wake,
                std::shared_ptr<RequestReadiness> readiness)
            : input(input), deadline(deadline), wake(std::move(wake)), readiness(std::move(readiness)) {}
        const std::int64_t input;
        const Clock::time_point deadline;
        const nvm::ReactorWakeup::Publisher wake;
        const std::shared_ptr<Cell> cell = std::make_shared<Cell>();
        std::shared_ptr<RequestReadiness> readiness;
        std::optional<std::int64_t> answer;
        bool revoked = false;
        bool checked_out = false;
    };

    class Provider final : public AsyncRequestService {
    public:
        Provider(ScopedAppExternal& gate, std::shared_ptr<Owner> owner) : gate_(gate), owner_(std::move(owner)) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> readiness) override {
            if (request.arguments.size() != 1 || !request.arguments.front().bytes.empty() ||
                !request.arguments.front().elements.empty())
                return failure(nvm::host_error::invalid_input);
            return gate_.begin(*owner_, std::bit_cast<std::int64_t>(request.arguments.front().bits), std::move(readiness));
        }
    private:
        inline static const nvm::HostType i64{nvr::TypeKind::Signed, 64};
        inline static const nvm::HostSignature signature_{std::string(service_name), 1,
            {i64}, i64, {nvr::TypeKind::Unsigned, 32}};
        ScopedAppExternal& gate_; // Owner lane only, and the root outlives its providers.
        const std::shared_ptr<Owner> owner_;
    };

    static void bump(std::uint64_t& count) { if (count != UINT64_MAX) ++count; }
    static std::uint32_t checked(std::uint32_t capacity) {
        if (capacity == 0 || capacity > maximum_capacity) throw std::invalid_argument("invalid external receipt capacity");
        return capacity;
    }
    static nvm::HostCompletion failure(std::uint32_t code) {
        return nvm::HostCompletion::failed(nvm::HostValue{code, {}});
    }
    bool owns(const Owner& owner) const { return owner.root_.lock() == identity_; }

    AsyncRequestService::Started begin(Owner& owner, std::int64_t input,
                                        std::shared_ptr<RequestReadiness> readiness) {
        if (!owns(owner) || owner.used_) return failure(nvm::host_error::invalid_input);
        const auto now = Clock::now();
        if (owner.revoked_ || !wake_ || (drain_ && now >= *drain_)) return failure(nvm::host_error::cancelled);
        if (now >= owner.deadline_) return failure(nvm::host_error::timed_out);
        auto publisher = wake_->subscribe();
        if (!publisher) return failure(nvm::host_error::busy);
        try {
            auto receipt = std::make_shared<Receipt>(input, owner.deadline_, *publisher, std::move(readiness));
            nvm::PendingOperation operation;
            operation.attempt = [receipt](bool cancelled) -> std::optional<nvm::HostCompletion> {
                if (cancelled || receipt->revoked) return failure(nvm::host_error::cancelled);
                if (!receipt->answer) return {};
                return nvm::HostCompletion::ok({std::bit_cast<std::uint64_t>(*receipt->answer), {}, {}});
            };
            auto& slot = physical_.at(publisher->key().slot_hint());
            if (slot) throw std::logic_error("external receipt slot already physically owned");
            slot = receipt;
            ++physical_pending_;
            owner.receipt_ = receipt;
            owner.used_ = true;
            return operation;
        } catch (...) {
            wake_->retire(publisher->key());
            throw;
        }
    }

    void close_physical() noexcept {
        if (!wake_) return;
        wake_->close();
        for (auto& slot : physical_) {
            if (!slot) continue;
            auto receipt = std::move(slot);
            {
                std::lock_guard lock(receipt->cell->mutex);
                receipt->cell->state = Cell::State::Closed;
            }
            receipt->revoked = true;
            receipt->readiness.reset();
            --physical_pending_;
            bump(closed_);
        }
        // No exposed watcher can pin the fixture's kernel descriptor.
        wake_.reset();
    }

    const std::shared_ptr<Identity> identity_ = std::make_shared<Identity>();
    std::vector<std::shared_ptr<Receipt>> physical_;
    std::unique_ptr<nvm::ReactorWakeup> wake_;
    std::optional<Clock::time_point> drain_;
    std::size_t physical_pending_ = 0;
    std::uint64_t completed_ = 0, late_ = 0, closed_ = 0;
};

} // namespace neura::server
#endif // __linux__
