#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace neura::nvm {

// Hierarchical accounting for simultaneously retained resources. This is
// not the execution step counter, an allocator, or a physical memory limit.
enum class RetainedResource : std::size_t {
    HeapCells, ManagedBytes, Tasks, PendingOperations, ChannelSlots,
    QueuedWork, Connections, ProviderHandles, BlockingOperations, TraceBytes,
    Count,
};

using ResourceAmounts = std::array<std::uint64_t, static_cast<std::size_t>(RetainedResource::Count)>;

class ResourceBudget {
    struct Domain {
        std::mutex mutex;
    };

    struct Node {
        std::shared_ptr<Domain> domain;
        std::shared_ptr<Node> parent;
        const ResourceAmounts limit;
        ResourceAmounts reserved{};
        ResourceAmounts retained{};
    };

public:
    struct Snapshot {
        ResourceAmounts limit;
        ResourceAmounts reserved;
        ResourceAmounts retained;
    };

    // A reservation, and subsequently the charge for that resource. Move
    // it with the resource when handing off ownership. A lease has exactly
    // one owner and cannot be used simultaneously by several threads.
    class Lease {
    public:
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        Lease(Lease&& other) noexcept
            : leaf_(std::move(other.leaf_)), amount_(other.amount_), retained_(other.retained_) {}

        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                release();
                leaf_ = std::move(other.leaf_);
                amount_ = other.amount_;
                retained_ = other.retained_;
            }
            return *this;
        }

        ~Lease() { release(); }

        // Reservation already counted against the cap. Committing does not
        // consume any additional capacity or invoke application code.
        bool commit() {
            if (!leaf_ || retained_) return false;
            const std::lock_guard guard(leaf_->domain->mutex);
            for (auto* n = leaf_.get(); n != nullptr; n = n->parent.get()) {
                for (std::size_t i = 0; i < amount_.size(); ++i) {
                    n->reserved[i] -= amount_[i];
                    n->retained[i] += amount_[i];
                }
            }
            retained_ = true;
            return true;
        }

        // Reparent this reservation or live charge within the same run's
        // hierarchy. The common ancestors already account for the resource,
        // including when they have no unused capacity. The caller still
        // owns the resource until its separate publication commit succeeds.
        bool reparent(const ResourceBudget& destination) {
            const auto source = leaf_;
            const auto target = destination.node_;
            if (!source || !target || source->domain != target->domain) return false;
            if (source == target) return true;
            const auto* shared = common_ancestor(source.get(), target.get());
            const std::lock_guard guard(source->domain->mutex);
            for (auto* n = target.get(); n != shared; n = n->parent.get()) {
                for (std::size_t i = 0; i < amount_.size(); ++i) {
                    if (amount_[i] > n->limit[i] - n->reserved[i] - n->retained[i]) return false;
                }
            }
            for (auto* n = source.get(); n != shared; n = n->parent.get()) {
                auto& counts = retained_ ? n->retained : n->reserved;
                for (std::size_t i = 0; i < amount_.size(); ++i) counts[i] -= amount_[i];
            }
            for (auto* n = target.get(); n != shared; n = n->parent.get()) {
                auto& counts = retained_ ? n->retained : n->reserved;
                for (std::size_t i = 0; i < amount_.size(); ++i) counts[i] += amount_[i];
            }
            // source keeps the old path alive until after guard releases.
            leaf_ = target;
            return true;
        }

    private:
        friend class ResourceBudget;
        Lease(std::shared_ptr<Node> leaf, const ResourceAmounts& amount)
            : leaf_(std::move(leaf)), amount_(amount) {}

        static const Node* common_ancestor(const Node* a, const Node* b) {
            const auto depth = [](const Node* p) {
                std::size_t levels = 0;
                for (; p; p = p->parent.get()) ++levels;
                return levels;
            };
            auto left = depth(a);
            auto right = depth(b);
            while (left > right) {
                a = a->parent.get();
                --left;
            }
            while (right > left) {
                b = b->parent.get();
                --right;
            }
            while (a != b) {
                a = a->parent.get();
                b = b->parent.get();
            }
            return a;
        }

        void release() {
            if (!leaf_) return;
            {
                const std::lock_guard guard(leaf_->domain->mutex);
                for (auto* n = leaf_.get(); n != nullptr; n = n->parent.get()) {
                    auto& counters = retained_ ? n->retained : n->reserved;
                    for (std::size_t i = 0; i < amount_.size(); ++i) counters[i] -= amount_[i];
                }
            }
            // The last reference may destroy the mutex; drop it unlocked.
            leaf_.reset();
        }

        std::shared_ptr<Node> leaf_;
        ResourceAmounts amount_;
        bool retained_ = false;
    };

    static constexpr ResourceAmounts unlimited() {
        ResourceAmounts result{};
        result.fill(std::numeric_limits<std::uint64_t>::max());
        return result;
    }

    explicit ResourceBudget(const ResourceAmounts& limit)
        : node_(std::make_shared<Node>(Node{std::make_shared<Domain>(), nullptr, limit})) {}

    ResourceBudget child(const ResourceAmounts& limit) const {
        return ResourceBudget(std::make_shared<Node>(Node{node_->domain, node_, limit}));
    }

    // The entire check and reservation shares one lock with commit, release
    // and snapshots. Siblings cannot both take the last parent credit.
    // The failure path mutates no ancestor and allocates nothing.
    [[nodiscard]] std::optional<Lease> try_reserve(const ResourceAmounts& amount) const {
        const std::lock_guard guard(node_->domain->mutex);
        for (auto* n = node_.get(); n != nullptr; n = n->parent.get()) {
            for (std::size_t i = 0; i < amount.size(); ++i) {
                if (amount[i] > n->limit[i] - n->reserved[i] - n->retained[i]) return std::nullopt;
            }
        }
        for (auto* n = node_.get(); n != nullptr; n = n->parent.get()) {
            for (std::size_t i = 0; i < amount.size(); ++i) n->reserved[i] += amount[i];
        }
        return Lease(node_, amount);
    }

    Snapshot snapshot() const {
        const std::lock_guard guard(node_->domain->mutex);
        return {node_->limit, node_->reserved, node_->retained};
    }

private:
    explicit ResourceBudget(std::shared_ptr<Node> node) : node_(std::move(node)) {}
    std::shared_ptr<Node> node_;
};

} // namespace neura::nvm
