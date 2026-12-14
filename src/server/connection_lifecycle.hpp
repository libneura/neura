#pragma once

#include <array>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

namespace neura::server {

// Host-owner admission only. A transport can issue successive requests, but
// only one at a time under this HTTP/1 contract. This is not child/provider
// debt: the embedding must also enforce its independent physical run limits.
// The gate outlives its move-only leases. Lease objects are owner-confined;
// unrelated owners, reporting and drain arbitrate under the same mutex.
template <std::size_t Connections, std::size_t Requests>
class ConnectionLifecycle {
    static_assert(Connections > 0 && Requests > 0 && Requests <= Connections);

public:
    struct Snapshot {
        bool draining;
        std::size_t transports, requests, retiring_transports, drain_request_refusals;
    };

    class Request {
    public:
        Request(Request&& previous) noexcept
            : owner_(std::exchange(previous.owner_, nullptr)), slot_(previous.slot_) {}
        Request& operator=(Request&&) = delete;
        ~Request() { if (owner_) owner_->finish_request(slot_); }

    private:
        friend class ConnectionLifecycle;
        Request(ConnectionLifecycle& owner, std::size_t slot) : owner_(&owner), slot_(slot) {}
        ConnectionLifecycle* owner_;
        std::size_t slot_;
    };

    class Transport {
    public:
        Transport(Transport&& previous) noexcept
            : owner_(std::exchange(previous.owner_, nullptr)), slot_(previous.slot_) {}
        Transport& operator=(Transport&&) = delete;
        ~Transport() { close(); }

        std::optional<Request> admit_request() {
            return owner_ ? owner_->admit_request(slot_) : std::nullopt;
        }

        void close() {
            if (auto* owner = std::exchange(owner_, nullptr)) owner->finish_transport(slot_);
        }

    private:
        friend class ConnectionLifecycle;
        Transport(ConnectionLifecycle& owner, std::size_t slot) : owner_(&owner), slot_(slot) {}
        ConnectionLifecycle* owner_;
        std::size_t slot_;
    };

    std::optional<Transport> admit_transport() {
        const std::lock_guard lock(mutex_);
        if (draining_) return {};
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            // A logically closed connection cannot lend its slot while an
            // outstanding request owner still needs its retirement authority.
            auto& slot = slots_[i];
            if (!slot.connected && !slot.request) {
                slot.connected = true;
                return Transport(*this, i);
            }
        }
        return {};
    }

    void begin_drain() {
        const std::lock_guard lock(mutex_);
        draining_ = true;
    }

    Snapshot snapshot() const {
        const std::lock_guard lock(mutex_);
        Snapshot result{draining_, 0, active_requests_, 0, drain_request_refusals_};
        for (const auto& slot : slots_) {
            if (slot.connected) ++result.transports;
            else if (slot.request) ++result.retiring_transports;
        }
        return result;
    }

private:
    std::optional<Request> admit_request(std::size_t i) {
        const std::lock_guard lock(mutex_);
        auto& slot = slots_[i];
        if (draining_) {
            ++drain_request_refusals_;
            return {};
        }
        if (!slot.connected || slot.request || active_requests_ == Requests) return {};
        slot.request = true;
        ++active_requests_;
        return Request(*this, i);
    }

    void finish_request(std::size_t i) {
        const std::lock_guard lock(mutex_);
        slots_[i].request = false;
        --active_requests_;
    }

    void finish_transport(std::size_t i) {
        const std::lock_guard lock(mutex_);
        slots_[i].connected = false;
    }

    struct Slot { bool connected = false, request = false; };
    mutable std::mutex mutex_;
    std::array<Slot, Connections> slots_{};
    std::size_t active_requests_ = 0, drain_request_refusals_ = 0;
    bool draining_ = false;
};

} // namespace neura::server
