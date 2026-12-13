#include "mutator_rendezvous.hpp"

#include <atomic>
#include <limits>
#include <stdexcept>
#include <exception>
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

MutatorRendezvous::MutatorRendezvous(std::size_t workers) : state_(std::make_shared<SharedState>(workers)) {
    if (workers == 0) throw std::invalid_argument("mutator worker count must be positive");
}

MutatorRendezvous::~MutatorRendezvous() {
    stop();
}

MutatorRendezvous::Collection::Collection(Collection&& other) noexcept
    : state_(std::move(other.state_)), epoch_(other.epoch_) {}

MutatorRendezvous::Collection::~Collection() {
    if (state_) MutatorRendezvous::release(*state_, epoch_);
}

bool MutatorRendezvous::enter(std::size_t index) {
    auto& state = *state_;
    std::unique_lock lock(state.mutex);
    auto& worker = state.workers.at(index);
    if (worker.state != WorkerState::Idle) throw std::logic_error("mutator worker already registered");
    const auto self = std::this_thread::get_id();
    for (const auto& existing : state.workers) {
        if (existing.owner == self) throw std::logic_error("thread already owns a mutator worker");
    }
    worker = {WorkerState::Entering, self};
    state.changed.wait(lock, [&] { return state.phase == Phase::Idle || state.stopped; });
    if (state.stopped) {
        worker = {};
        return false;
    }
    worker.state = WorkerState::Active;
    ++state.active;
    return true;
}

MutatorRendezvous::Worker& MutatorRendezvous::owned_active(SharedState& state, std::size_t index) {
    auto& worker = state.workers.at(index);
    if (worker.state != WorkerState::Active || worker.owner != std::this_thread::get_id())
        throw std::logic_error("mutator worker is not active on this thread");
    return worker;
}

void MutatorRendezvous::leave(std::size_t index) {
    auto& state = *state_;
    std::lock_guard lock(state.mutex);
    auto& worker = owned_active(state, index);
    worker = {};
    if (--state.active == 0) state.changed.notify_all();
}

bool MutatorRendezvous::poll(std::size_t index) {
    auto& state = *state_;
    std::unique_lock lock(state.mutex);
    auto& worker = owned_active(state, index);
    if (state.phase == Phase::Idle && !state.stopped) return true;
    worker.state = WorkerState::AtSafepoint;
    if (--state.active == 0) state.changed.notify_all();
    // Even shutdown does not release workers to teardown managed state while
    // the collector holds a lease. stop() cancels only pending collection.
    state.changed.wait(lock, [&] { return state.phase == Phase::Idle; });
    if (state.stopped) {
        worker = {};
        return false;
    }
    worker.state = WorkerState::Active;
    ++state.active;
    return true;
}

std::optional<MutatorRendezvous::Epoch> MutatorRendezvous::request() {
    auto& state = *state_;
    std::lock_guard lock(state.mutex);
    if (state.stopped || state.phase != Phase::Idle) return std::nullopt;
    const auto epoch = next_epoch();
    if (epoch) {
        state.epoch = *epoch;
        state.phase = Phase::Pending;
    }
    return epoch;
}

std::optional<MutatorRendezvous::Collection> MutatorRendezvous::acquire(Epoch epoch) {
    auto& state = *state_;
    std::unique_lock lock(state.mutex);
    if (epoch != state.epoch || state.phase != Phase::Pending) return std::nullopt;
    const auto self = std::this_thread::get_id();
    for (const auto& worker : state.workers) {
        if (worker.state == WorkerState::Active && worker.owner == self)
            throw std::logic_error("active mutator cannot wait as collector");
    }
    state.changed.wait(lock, [&] { return epoch != state.epoch || state.phase != Phase::Pending || state.active == 0; });
    if (epoch != state.epoch || state.phase != Phase::Pending) return std::nullopt;
    state.phase = Phase::Collecting;
    return Collection(state_, epoch);
}

bool MutatorRendezvous::cancel(Epoch epoch) {
    auto& state = *state_;
    std::lock_guard lock(state.mutex);
    if (state.phase != Phase::Pending || state.epoch != epoch) return false;
    state.phase = Phase::Idle;
    state.changed.notify_all();
    return true;
}

void MutatorRendezvous::stop() {
    auto& state = *state_;
    std::lock_guard lock(state.mutex);
    state.stopped = true;
    if (state.phase == Phase::Pending) state.phase = Phase::Idle;
    state.changed.notify_all();
}

void MutatorRendezvous::release(SharedState& state, Epoch epoch) {
    std::lock_guard lock(state.mutex);
    if (state.phase != Phase::Collecting || epoch != state.epoch) std::terminate();
    state.phase = Phase::Idle;
    state.changed.notify_all();
}

} // namespace neura::nvm
