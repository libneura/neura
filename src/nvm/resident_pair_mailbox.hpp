#pragma once

#include "nvm/parallel_workers.hpp"
#include "nvm/resident_turn_plan.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <system_error>
#include <thread>

namespace neura::nvm {

namespace detail {
// Same checked Tier-0 kernel as evaluate_graph, with a rendezvous after its
// first successful node. The caller guarantees pre-sized, private wires.
std::optional<std::size_t> evaluate_resident_graph(
    const nvr::Graph& graph, std::span<std::int64_t> wires,
    void (*checkpoint)(void*) noexcept, void* context) noexcept;
}

// Internal two-owner transport. It does not own the VM or authorize logical
// retirement. The dispatch authority must hold exact, independently rooted
// frames and two genuine strict claims while these packets are outstanding.
// A packet contains only scalar wires, immutable code, and receipt identities.
class ResidentPairMailbox {
public:
    struct Packet {
        ResidentTurnIdentity identity;
        ParallelWorkers::Claim claim;
        const nvr::Graph* graph;
        std::span<std::int64_t> wires;
    };

    enum class Status : std::uint8_t { Evaluated, Overflow, LostClaim };

    struct Receipt {
        ResidentTurnIdentity identity;
        ParallelWorkers::Claim claim;
        Status status;
        std::optional<std::size_t> failing_node;
        std::thread::id thread;
    };

    struct Batch {
        std::uint64_t generation;
    };

    struct Result {
        std::array<Receipt, 2> receipts;
        bool both_entered_checked_graph;
    };

    explicit ResidentPairMailbox(ParallelWorkers& coordinator) : coordinator_(coordinator) {}

    ~ResidentPairMailbox() { stop(); }

    ResidentPairMailbox(const ResidentPairMailbox&) = delete;
    ResidentPairMailbox& operator=(const ResidentPairMailbox&) = delete;

    bool start() {
        std::unique_lock lock(mutex_);
        if (stopped_ || starting_ || workers_[0].joinable()) return false;
        starting_ = true;
        try {
            for (unsigned i = 0; i != workers_.size(); ++i)
                workers_[i] = std::jthread([this, i] { resident(i); });
        } catch (const std::system_error&) {
            lock.unlock();
            stop();
            return false;
        } catch (const std::bad_alloc&) {
            lock.unlock();
            stop();
            return false;
        }
        completion_.wait(lock, [&] { return stopped_ || ready_workers_ == workers_.size(); });
        starting_ = false;
        return !stopped_;
    }

    std::optional<Batch> publish(const std::array<Packet, 2>& packets) {
        std::lock_guard lock(mutex_);
        if (starting_ || stopped_ || active_ || ready_workers_ != workers_.size() ||
            generation_ == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        const auto& a = packets[0];
        const auto& b = packets[1];
        if (a.identity.task == b.identity.task || a.claim.task() == b.claim.task() ||
            a.identity.root_generation == b.identity.root_generation) return std::nullopt;
        for (unsigned i = 0; i != packets.size(); ++i) {
            const auto& packet = packets[i];
            if (!packet.graph || packet.graph->nodes.empty() || !packet.identity.root_generation ||
                !packet.identity.claim_generation || !packet.identity.frame_depth ||
                packet.identity.task != packet.claim.task().payload ||
                packet.wires.size() != std::size_t{packet.graph->input_lanes} + packet.graph->nodes.size() ||
                !coordinator_.owns_claim(i, packet.claim)) return std::nullopt;
        }
        const std::less<const std::int64_t*> before;
        if (before(a.wires.data(), b.wires.data() + b.wires.size()) &&
            before(b.wires.data(), a.wires.data() + a.wires.size())) return std::nullopt;
        arrivals_.store(0, std::memory_order_relaxed);
        positive_.store(0, std::memory_order_relaxed);
        authority_ = std::this_thread::get_id();
        complete_ = 0;
        active_ = true;
        for (unsigned i = 0; i != packets.size(); ++i) slots_[i].packet = packets[i];
        const Batch batch{++generation_};
        ready_.notify_all();
        return batch;
    }

    std::optional<Result> drain(Batch batch) {
        std::unique_lock lock(mutex_);
        if (!active_ || draining_ || batch.generation != generation_) return std::nullopt;
        draining_ = true;
        completion_.wait(lock, [&] { return complete_ == slots_.size(); });
        Result result{{*slots_[0].receipt, *slots_[1].receipt},
                      positive_.load(std::memory_order_acquire) == 3 &&
                          slots_[0].receipt->thread != slots_[1].receipt->thread};
        for (auto& slot : slots_) slot = {};
        active_ = false;
        draining_ = false;
        return result;
    }

    // In-flight work is bounded and never cancelled mid-graph. Once
    // published, both workers must meet the checkpoint (even on a lost
    // claim/early trap), complete the receipt, then exit. Caller retains
    // each packet until drain or return from stop.
    void stop() noexcept {
        std::call_once(stop_once_, [&] {
            {
                std::lock_guard lock(mutex_);
                stopped_ = true;
                ready_.notify_all();
                completion_.notify_all();
            }
            join_threads();
        });
    }

private:
    struct Slot {
        std::optional<Packet> packet;
        std::optional<Receipt> receipt;
    };
    struct Rendezvous {
        ResidentPairMailbox& owner;
        unsigned bit;
        bool reached = false;

        void arrive(bool graph_first_node) noexcept {
            if (reached) return;
            reached = true;
            if (graph_first_node) owner.positive_.fetch_or(bit, std::memory_order_release);
            owner.arrivals_.fetch_or(bit, std::memory_order_acq_rel);
            owner.arrivals_.notify_all();
            for (auto seen = owner.arrivals_.load(std::memory_order_acquire); seen != 3;
                 seen = owner.arrivals_.load(std::memory_order_acquire))
                owner.arrivals_.wait(seen, std::memory_order_acquire);
        }
    };

    void join_threads() noexcept {
        for (auto& worker : workers_) if (worker.joinable()) worker.join();
    }

    void resident(unsigned i) noexcept {
        std::unique_lock lock(mutex_);
        ++ready_workers_;
        completion_.notify_all();
        std::uint64_t seen = 0;
        for (;;) {
            ready_.wait(lock, [&] { return stopped_ || (active_ && generation_ != seen); });
            if (!active_ || generation_ == seen) {
                // No new packet belongs to us after stop.
                if (stopped_) return;
                std::terminate();
            }
            seen = generation_;
            const auto packet = *slots_[i].packet;
            const auto thread = std::this_thread::get_id();
            if (thread == authority_) std::terminate();
            lock.unlock();

            Rendezvous rendezvous{*this, 1U << i};
            Receipt receipt{packet.identity, packet.claim, Status::LostClaim, {}, thread};
            if (coordinator_.owns_claim(i, packet.claim)) {
                receipt.failing_node = detail::evaluate_resident_graph(
                    *packet.graph, packet.wires, [](void* context) noexcept {
                        static_cast<Rendezvous*>(context)->arrive(true);
                    }, &rendezvous);
                if (coordinator_.owns_claim(i, packet.claim))
                    receipt.status = receipt.failing_node ? Status::Overflow : Status::Evaluated;
            }
            // Handles an overflow before node one, or no longer owned
            // claim, without wedging the still-live peer.
            rendezvous.arrive(false);
            lock.lock();
            if (!active_ || generation_ != seen || slots_[i].receipt) std::terminate();
            slots_[i].receipt = receipt;
            ++complete_;
            completion_.notify_all();
        }
    }

    ParallelWorkers& coordinator_;
    std::mutex mutex_;
    std::condition_variable ready_, completion_;
    std::array<std::jthread, 2> workers_;
    std::array<Slot, 2> slots_;
    std::once_flag stop_once_;
    std::atomic<unsigned> arrivals_{0}, positive_{0};
    std::thread::id authority_;
    std::uint64_t generation_ = 0;
    unsigned ready_workers_ = 0, complete_ = 0;
    bool starting_ = false, stopped_ = false, active_ = false, draining_ = false;
};

} // namespace neura::nvm
