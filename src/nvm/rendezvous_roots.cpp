#include "rendezvous_roots.hpp"

#include <limits>

namespace neura::nvm {

RendezvousRoots::RendezvousRoots(std::size_t workers, std::size_t capacity)
    : rendezvous_(workers), views_(workers) {
    if (capacity == 0 || workers > std::numeric_limits<std::size_t>::max() / capacity)
        throw std::invalid_argument("invalid root capacity per worker");
    scratch_.resize(workers * capacity);
    for (auto& view : views_) view.roots.resize(capacity);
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

RendezvousRoots::View& RendezvousRoots::owned(std::size_t worker) {
    auto& view = views_.at(worker);
    if (view.state != State::Active || view.owner != std::this_thread::get_id())
        throw std::logic_error("root view not owned by this thread");
    return view;
}

void RendezvousRoots::abandon(View& view) {
    view.state = State::Idle;
    view.owner = {};
    view.epoch = 0;
    view.complete = false;
    view.count = 0;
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

void RendezvousRoots::finish(std::size_t worker) {
    {
        std::lock_guard lock(mutex_);
        abandon(owned(worker));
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
        abandon(owned(worker));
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
