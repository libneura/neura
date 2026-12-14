#pragma once

#include "server/scoped_app_registry.hpp"

#include <mutex>

namespace neura::server {

// Owner-thread VM offers are separate from publication on the connection
// writer. A writer never owns the VM, a stack pointer, or an App provider.
class ScopedStreamLease {
public:
    using Clock = ScopedAppRegistry::Clock;
    enum class Kind { Open, Chunk, Finish };
    enum class Terminal { Pending, Complete, AbortedBeforePublication, Truncated };

    struct Receipt {
        ScopedAppRegistry::Key request;
        ScopedAppRegistry::Origin scope;
        std::uint64_t sequence;
        Kind kind;
        bool operator==(const Receipt&) const = default;
    };

    struct Offer {
        Receipt receipt;
        std::string bytes{};
    };

    struct Ack { Receipt receipt; bool success; };

    bool claim_writer() {
        const std::lock_guard lock(mutex_);
        if (writer_ || stopped_) return false;
        writer_ = identity();
        return true;
    }

    std::optional<Offer> take() {
        const std::lock_guard lock(mutex_);
        if (!correct_writer() || stopped_ || !pending_ || handed_ || Clock::now() >= due_) return {};
        auto copy = *pending_; // One bounded copy; on failure do not consume.
        handed_ = true;
        return copy;
    }

    // The decision is irrevocable before leaving the mutex. No network
    // writer enters this lock, and a Cancel can still suppress future work.
    bool authorize(const Receipt& receipt) {
        const std::lock_guard lock(mutex_);
        if (!correct_writer() || stopped_ || owned_ || !handed_ ||
            !pending_ || pending_->receipt != receipt || Clock::now() >= due_) return false;
        owned_ = true;
        published_ = true; // Conservative even if the transport later fails.
        return true;
    }

    bool complete(const Receipt& receipt, bool success) {
        const std::lock_guard lock(mutex_);
        if (!correct_writer() || !owned_ || !pending_ || pending_->receipt != receipt) return false;
        owned_ = false;
        pending_.reset();
        handed_ = false;
        if (!stopped_) {
            if (Clock::now() >= due_) stopped_ = true;
            else if (receipt.kind == Kind::Finish && success) terminal_ = Terminal::Complete;
            ack_ = Ack{receipt, success && !stopped_};
        }
        return true; // A logically revoked writer must still release physical debt.
    }

    // Connection-side reset may veto publication immediately, but only
    // the runtime owner may deliver the corresponding VM cancellation.
    void disconnect() {
        const std::lock_guard lock(mutex_);
        revoke_locked();
    }

    Terminal terminal() const {
        const std::lock_guard lock(mutex_);
        if (terminal_ == Terminal::Complete) return terminal_;
        return stopped_ ? (published_ ? Terminal::Truncated : Terminal::AbortedBeforePublication) : Terminal::Pending;
    }

    bool owns_physical(const Receipt& receipt) const {
        const std::lock_guard lock(mutex_);
        return owned_ && pending_ && pending_->receipt == receipt;
    }

    static constexpr std::size_t chunk_limit = 128, chunks_limit = 4, bytes_limit = 256;

private:
    friend class ScopedAppStreams;
    friend class PreparedScopedStreamRelay;
    friend class ScopedHttpOwnerExchange;
    explicit ScopedStreamLease(ScopedAppRegistry::Key key, Clock::time_point due) : request_(key), due_(due) {}
    struct OwnerIdentity {};
    static const std::shared_ptr<const OwnerIdentity>& identity() {
        static thread_local const auto owner = std::make_shared<const OwnerIdentity>();
        return owner;
    }
    bool correct_writer() const { return writer_.get() == identity().get(); }

    bool publish(Offer offer) {
        const std::lock_guard lock(mutex_);
        if (stopped_ || pending_ || ack_ || terminal_ != Terminal::Pending ||
            offer.receipt.request != request_ || Clock::now() >= due_) return false;
        if (offer.receipt.kind == Kind::Chunk) {
            if (offer.bytes.empty() || offer.bytes.size() > chunk_limit || chunks_ == chunks_limit ||
                offer.bytes.size() > bytes_limit - bytes_) return false;
            bytes_ += offer.bytes.size();
            ++chunks_;
        } else if (!offer.bytes.empty()) return false;
        pending_ = std::move(offer);
        return true;
    }
    std::optional<Ack> collect() {
        const std::lock_guard lock(mutex_);
        return std::exchange(ack_, {});
    }
    void tighten(Clock::time_point cutoff) {
        const std::lock_guard lock(mutex_);
        due_ = std::min(due_, cutoff);
    }
    bool idle() const {
        const std::lock_guard lock(mutex_);
        return !pending_ && !ack_;
    }
    void revoke_locked() {
        if (terminal_ == Terminal::Complete) return;
        stopped_ = true;
        ack_.reset();
        if (!owned_) {
            pending_.reset();
            handed_ = false;
        }
    }

    const ScopedAppRegistry::Key request_;
    Clock::time_point due_;
    mutable std::mutex mutex_;
    std::shared_ptr<const OwnerIdentity> writer_;
    std::optional<Offer> pending_;
    std::optional<Ack> ack_;
    std::size_t chunks_ = 0, bytes_ = 0;
    bool handed_ = false, owned_ = false, stopped_ = false, published_ = false;
    Terminal terminal_ = Terminal::Pending;
};

} // namespace neura::server
