#include "host_completion_bridge.hpp"

#ifdef __linux__

#include <algorithm>
#include <array>
#include <limits>

namespace neura::nvm {

HostCompletionBridge::HostCompletionBridge(std::uint32_t capacity) : mailbox_(capacity), capacity_(capacity) {}

bool HostCompletionBridge::ExecutionId::operator==(const ExecutionId& other) const noexcept {
    return generation_ == other.generation_ && !bridge_.owner_before(other.bridge_) &&
           !other.bridge_.owner_before(bridge_);
}

bool HostCompletionBridge::owns(const ExecutionId& execution) const noexcept {
    return !closed_ && !execution.bridge_.owner_before(identity_) && !identity_.owner_before(execution.bridge_);
}

std::optional<HostCompletionBridge::ExecutionId> HostCompletionBridge::open_execution() {
    if (closed_ || executions_.size() >= capacity_ || generation_ == std::numeric_limits<std::uint64_t>::max())
        return std::nullopt;
    executions_.try_emplace(++generation_);
    return ExecutionId(identity_, generation_);
}

bool HostCompletionBridge::close_execution(const ExecutionId& execution) {
    if (!owns(execution)) return false;
    const auto saved = executions_.extract(execution.generation_);
    if (saved.empty()) return false;
    for (const auto& [sequence, key] : saved.mapped()) {
        mailbox_.retire(key);
        routes_.erase(key);
    }
    return true;
}

std::optional<HostCompletionBridge::Publisher> HostCompletionBridge::subscribe(const ExecutionId& execution,
                                                                              std::uint64_t sequence) {
    if (!owns(execution)) return std::nullopt;
    const auto at = executions_.find(execution.generation_);
    if (at == executions_.end() || at->second.contains(sequence)) return std::nullopt;
    auto wake = mailbox_.subscribe();
    if (!wake) return std::nullopt;
    try {
        auto signal = std::make_shared<ExternalSignal>();
        routes_.emplace(wake->key(), Route(execution, sequence, wake->key(), signal));
        at->second.emplace(sequence, wake->key());
        return Publisher(std::move(*wake), std::move(signal));
    } catch (...) {
        routes_.erase(wake->key());
        mailbox_.retire(wake->key());
        throw;
    }
}

bool HostCompletionBridge::retire(const ExecutionId& execution, std::uint64_t sequence) {
    if (!owns(execution)) return false;
    const auto owner = executions_.find(execution.generation_);
    if (owner == executions_.end()) return false;
    const auto found = owner->second.find(sequence);
    if (found == owner->second.end()) return false;
    mailbox_.retire(found->second);
    routes_.erase(found->second);
    owner->second.erase(found);
    return true;
}

void HostCompletionBridge::close() {
    mailbox_.close();
    closed_ = true;
    routes_.clear();
    executions_.clear();
}

ReactorWakeup::Publish HostCompletionBridge::Publisher::notify() const {
    // A late publication may set a retired private signal, but that route
    // cannot wake or target another operation. Publish readiness first so
    // a reactor woken by the mailbox always sees the signal.
    signal_->signal();
    return wake_.notify();
}

ReactorWakeup::Batch HostCompletionBridge::drain(std::span<Route> output) {
    std::array<ReactorWakeup::Key, max_batch> keys;
    const auto ready = mailbox_.drain(std::span(keys).first(std::min(output.size(), keys.size())));
    for (std::size_t i = 0; i < ready.count; ++i) output[i] = routes_.at(keys[i]);
    return ready;
}

std::optional<PendingRequests::Done> HostCompletionBridge::poll(const Route& route, const ExecutionId& execution,
                                                               PendingRequests& pending) {
    if (!owns(execution) || route.execution_ != execution || !mailbox_.active(route.key_)) return std::nullopt;
    return pending.poll_external(route.sequence_, route.signal_);
}

} // namespace neura::nvm

#endif // __linux__
