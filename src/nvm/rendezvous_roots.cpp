#include "rendezvous_roots.hpp"

#include <atomic>
#include <limits>

namespace neura::nvm {
namespace {

std::uint64_t next_root_run() {
    static std::atomic<std::uint64_t> sequence = 0;
    auto value = sequence.load(std::memory_order_relaxed);
    do {
        if (value == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("root run identity exhausted");
    } while (!sequence.compare_exchange_weak(value, value + 1, std::memory_order_relaxed));
    return value + 1;
}

} // namespace

RendezvousRoots::RendezvousRoots(std::size_t workers, std::size_t capacity, std::size_t max_tasks)
    : rendezvous_(workers), views_(workers), run_(next_root_run()), tasks_(max_tasks) {
    const auto max = std::numeric_limits<std::size_t>::max();
    if (capacity == 0 || max_tasks > max - workers || workers + max_tasks > max / capacity)
        throw std::invalid_argument("invalid task or worker root capacity");
    scratch_.resize((workers + max_tasks) * capacity);
    for (auto& view : views_) view.roots.resize(capacity);
    free_tasks_.reserve(max_tasks);
    for (auto i = max_tasks; i > 0; --i) {
        tasks_[i - 1].roots.resize(capacity);
        free_tasks_.push_back(i - 1);
    }
}

bool RendezvousRoots::matches_parked_inventory(std::span<const ContinuationKey> expected) const noexcept {
    if (expected.size() > tasks_.size()) return false;
    for (std::size_t slot = 0; slot < tasks_.size(); ++slot) {
        const auto& actual = tasks_[slot];
        if (actual.state != TaskState::Parked) continue;
        const ContinuationKey key{{run_, actual.id, slot}, actual.continuation};
        if (expected.empty() || expected.front() != key) return false;
        expected = expected.subspan(1);
    }
    return expected.empty();
}

bool RendezvousRoots::enter(std::size_t worker) {
    if (!rendezvous_.enter(worker)) return false;
    // The mutator is now counted active, so collection cannot access views
    // until this caller next polls, parks or finishes.
    std::lock_guard lock(mutex_);
    auto& view = views_.at(worker);
    abandon(view);
    view.owner = std::this_thread::get_id();
    view.state = State::Active;
    return true;
}

RendezvousRoots::View& RendezvousRoots::owned(std::size_t worker, State state) {
    auto& view = views_.at(worker);
    if (view.state != state || view.owner != std::this_thread::get_id())
        throw std::logic_error("root view not owned by this thread");
    return view;
}

void RendezvousRoots::abandon(View& view) {
    view.state = State::Idle;
    view.owner = {};
    view.epoch = 0;
    view.complete = false;
    view.count = 0;
    view.task = no_task;
}

bool RendezvousRoots::publish(View& view, std::span<const Root> roots, Epoch epoch) {
    view.complete = roots.size() <= view.roots.size();
    view.count = 0;
    view.epoch = epoch;
    if (!view.complete) return false;
    std::ranges::copy(roots, view.roots.begin());
    view.count = roots.size();
    return true;
}

bool RendezvousRoots::park(std::size_t worker, std::span<const Root> complete) {
    {
        std::lock_guard lock(mutex_);
        auto& view = owned(worker);
        if (view.task != no_task) throw std::logic_error("bound root task requires park_task");
        if (!publish(view, complete, 0)) {
            if (pending_ != 0) cancel_locked(pending_);
            return false;
        }
        view.owner = {};
        view.state = State::Parked;
    }
    rendezvous_.leave(worker);
    return true;
}

RendezvousRoots::TaskView* RendezvousRoots::lookup(TaskKey key) {
    if (key.run != run_ || key.slot >= tasks_.size()) return nullptr;
    auto& task = tasks_[key.slot];
    return task.state != TaskState::Free && task.id == key.task ? &task : nullptr;
}

std::optional<RendezvousRoots::TaskKey> RendezvousRoots::bind_task(std::size_t worker) {
    std::lock_guard lock(mutex_);
    auto& view = owned(worker);
    if (view.task != no_task) throw std::logic_error("worker already owns a bound root task");
    if (stopped_ || free_tasks_.empty() ||
        task_sequence_ == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
    const auto slot = free_tasks_.back();
    free_tasks_.pop_back();
    auto& task = tasks_[slot];
    task.state = TaskState::Active;
    task.id = ++task_sequence_;
    task.continuation = 0;
    view.task = slot;
    return TaskKey{run_, task.id, slot};
}

std::optional<RendezvousRoots::ContinuationKey> RendezvousRoots::park_task(
        std::size_t worker, TaskKey key, std::span<const Root> complete) {
    ContinuationKey continuation{key, 0};
    {
        std::lock_guard lock(mutex_);
        auto& view = owned(worker);
        auto* task = lookup(key);
        if (!task || view.task != key.slot || task->state != TaskState::Active)
            return std::nullopt;
        if (stopped_ || complete.size() > task->roots.size() ||
            task->continuation == std::numeric_limits<std::uint64_t>::max()) {
            if (pending_ != 0) cancel_locked(pending_);
            return std::nullopt;
        }
        std::ranges::copy(complete, task->roots.begin());
        task->count = complete.size();
        continuation.version = ++task->continuation;
        task->state = TaskState::Parked;
        abandon(view);
    }
    // A collector still sees the publisher as active until this release.
    rendezvous_.leave(worker);
    return continuation;
}

bool RendezvousRoots::claim_task(std::size_t worker, ContinuationKey key) {
    // Fast rejection before a possible collection wait. Revalidate after
    // admission; another worker may claim before this one enters.
    {
        std::lock_guard lock(mutex_);
        const auto* task = lookup(key.task);
        if (stopped_ || !task || task->state != TaskState::Parked ||
            task->continuation != key.version || views_.at(worker).state != State::Idle)
            return false;
    }
    if (!rendezvous_.enter(worker)) return false;
    {
        std::lock_guard lock(mutex_);
        auto* task = lookup(key.task);
        auto& view = views_.at(worker);
        if (!stopped_ && task && task->state == TaskState::Parked &&
            task->continuation == key.version && view.state == State::Idle) {
            view.state = State::Claiming;
            view.owner = std::this_thread::get_id();
            view.task = key.task.slot;
            task->state = TaskState::Claiming;
            return true;
        }
    }
    rendezvous_.leave(worker);
    return false;
}

RendezvousRoots::TaskView& RendezvousRoots::owned_claim(std::size_t worker, ContinuationKey key) {
    auto& view = owned(worker, State::Claiming);
    auto* task = lookup(key.task);
    if (!task || view.task != key.task.slot || task->state != TaskState::Claiming ||
        task->continuation != key.version)
        throw std::logic_error("stale continuation claim");
    return *task;
}

std::optional<std::size_t> RendezvousRoots::snapshot_claim(
        std::size_t worker, ContinuationKey key, std::span<Root> destination) {
    std::lock_guard lock(mutex_);
    const auto& task = owned_claim(worker, key);
    if (destination.size() < task.count) return std::nullopt;
    std::copy_n(task.roots.begin(), task.count, destination.begin());
    return task.count;
}

void RendezvousRoots::confirm_claim(std::size_t worker, ContinuationKey key) {
    std::lock_guard lock(mutex_);
    auto& task = owned_claim(worker, key);
    // The destination is already an active mutator in rendezvous_, and
    // cannot acknowledge while Claiming. The immutable prior packet can
    // now be retired in favor of its restored active continuation.
    task.state = TaskState::Active;
    task.count = 0;
    views_[worker].state = State::Active;
}

void RendezvousRoots::abort_claim(std::size_t worker, ContinuationKey key) {
    {
        std::lock_guard lock(mutex_);
        auto& task = owned_claim(worker, key);
        task.state = TaskState::Parked;
        abandon(views_[worker]);
    }
    rendezvous_.leave(worker);
}

void RendezvousRoots::release_task(View& view) {
    if (view.task == no_task) return;
    auto& task = tasks_[view.task];
    task.state = TaskState::Free;
    task.count = 0;
    free_tasks_.push_back(view.task);
}

void RendezvousRoots::finish(std::size_t worker) {
    {
        std::lock_guard lock(mutex_);
        auto& view = owned(worker);
        release_task(view);
        abandon(view);
    }
    rendezvous_.leave(worker);
}

RendezvousRoots::Poll RendezvousRoots::poll(std::size_t worker, std::span<const Root> complete) {
    bool valid = true;
    {
        std::lock_guard lock(mutex_);
        auto& view = owned(worker);
        if (pending_ == 0 && !stopped_) return Poll::Continue;
        if (!stopped_) {
            valid = publish(view, complete, pending_);
            if (!valid) cancel_locked(pending_);
        }
    }
    // Cancellation may race a new request before this point. If so, a new
    // collector can get a lease, but the old view tag forces it to skip sweep.
    if (!rendezvous_.poll(worker)) {
        std::lock_guard lock(mutex_);
        // poll(false) releases the underlying slot. No new enter can race
        // this discard because both protocols are permanently stopped.
        auto& view = owned(worker);
        release_task(view);
        abandon(view);
        return Poll::Stopped;
    }
    return valid ? Poll::Continue : Poll::RootsTooLarge;
}

std::optional<RendezvousRoots::Epoch> RendezvousRoots::request() {
    std::lock_guard lock(mutex_);
    const auto epoch = rendezvous_.request();
    if (epoch) pending_ = *epoch;
    return epoch;
}

bool RendezvousRoots::cancel_locked(Epoch epoch) {
    if (!rendezvous_.cancel(epoch)) return false;
    if (pending_ == epoch) pending_ = 0;
    return true;
}

bool RendezvousRoots::cancel(Epoch epoch) {
    std::lock_guard lock(mutex_);
    return cancel_locked(epoch);
}

void RendezvousRoots::stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    pending_ = 0;
    rendezvous_.stop();
}

} // namespace neura::nvm
