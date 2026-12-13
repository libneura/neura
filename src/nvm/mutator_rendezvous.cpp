#include "mutator_rendezvous.hpp"

#include <atomic>
#include <limits>
#include <stdexcept>
#include <utility>

namespace neura::nvm {
namespace {

std::optional<MutatorRendezvous::Epoch> next_epoch() {
    using Epoch = MutatorRendezvous::Epoch;
    static std::atomic<Epoch> sequence = 0;
    auto value = sequence.load(std::memory_order_relaxed);
    do {
        if (value == std::numeric_limits<Epoch>::max()) return std::nullopt;
    } while (!sequence.compare_exchange_weak(value, value + 1, std::memory_order_relaxed));
    return value + 1;
}

} // namespace

MutatorRendezvous::MutatorRendezvous(std::size_t workers) : workers_(workers) {
    if (workers == 0) throw std::invalid_argument("mutator worker count must be positive");
}

MutatorRendezvous::Collection::Collection(Collection&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), epoch_(other.epoch_) {}

MutatorRendezvous::Collection::~Collection() {
    if (owner_) owner_->release(epoch_);
}

bool MutatorRendezvous::enter(std::size_t index) {
    std::unique_lock lock(mutex_);
    auto& worker = workers_.at(index);
    if (worker.state != WorkerState::Idle) throw std::logic_error("mutator worker already registered");
    const auto self = std::this_thread::get_id();
    for (const auto& existing : workers_) {
        if (existing.owner == self) throw std::logic_error("thread already owns a mutator worker");
    }
    worker = {WorkerState::Entering, self};
    changed_.wait(lock, [&] { return phase_ == Phase::Idle || stopped_; });
    if (stopped_) {
        worker = {};
        return false;
    }
    worker.state = WorkerState::Active;
    ++active_;
    return true;
}

MutatorRendezvous::Worker& MutatorRendezvous::owned_active(std::size_t index) {
    auto& worker = workers_.at(index);
    if (worker.state != WorkerState::Active || worker.owner != std::this_thread::get_id())
        throw std::logic_error("mutator worker is not active on this thread");
    return worker;
}

void MutatorRendezvous::leave(std::size_t index) {
    std::lock_guard lock(mutex_);
    auto& worker = owned_active(index);
    worker = {};
    if (--active_ == 0) changed_.notify_all();
}

bool MutatorRendezvous::poll(std::size_t index) {
    std::unique_lock lock(mutex_);
    auto& worker = owned_active(index);
    if (phase_ == Phase::Idle && !stopped_) return true;
    worker.state = WorkerState::AtSafepoint;
    if (--active_ == 0) changed_.notify_all();
    // Even shutdown does not release workers to teardown managed state while
    // the collector holds a lease. stop() cancels only pending collection.
    changed_.wait(lock, [&] { return phase_ == Phase::Idle; });
    if (stopped_) {
        worker = {};
        return false;
    }
    worker.state = WorkerState::Active;
    ++active_;
    return true;
}

std::optional<MutatorRendezvous::Epoch> MutatorRendezvous::request() {
    std::lock_guard lock(mutex_);
    if (stopped_ || phase_ != Phase::Idle) return std::nullopt;
    const auto epoch = next_epoch();
    if (epoch) {
        epoch_ = *epoch;
        phase_ = Phase::Pending;
    }
    return epoch;
}

std::optional<MutatorRendezvous::Collection> MutatorRendezvous::acquire(Epoch epoch) {
    std::unique_lock lock(mutex_);
    if (epoch != epoch_ || phase_ != Phase::Pending) return std::nullopt;
    const auto self = std::this_thread::get_id();
    for (const auto& worker : workers_) {
        if (worker.state == WorkerState::Active && worker.owner == self)
            throw std::logic_error("active mutator cannot wait as collector");
    }
    changed_.wait(lock, [&] { return epoch != epoch_ || phase_ != Phase::Pending || active_ == 0; });
    if (epoch != epoch_ || phase_ != Phase::Pending) return std::nullopt;
    phase_ = Phase::Collecting;
    return Collection(*this, epoch);
}

bool MutatorRendezvous::cancel(Epoch epoch) {
    std::lock_guard lock(mutex_);
    if (phase_ != Phase::Pending || epoch_ != epoch) return false;
    phase_ = Phase::Idle;
    changed_.notify_all();
    return true;
}

void MutatorRendezvous::stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    if (phase_ == Phase::Pending) phase_ = Phase::Idle;
    changed_.notify_all();
}

void MutatorRendezvous::release(Epoch epoch) {
    std::lock_guard lock(mutex_);
    if (phase_ != Phase::Collecting || epoch != epoch_) std::terminate();
    phase_ = Phase::Idle;
    changed_.notify_all();
}

} // namespace neura::nvm
