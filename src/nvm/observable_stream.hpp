#pragma once

#include <cstdint>

namespace neura::nvm {

// Internal reference-authority transaction interface. It is not a task
// observer or a public recording mode. The embedding outlives the VM.
struct ObservableEvent {
    enum class Kind : std::uint8_t { ReceiveWait = 1, HandoffSend, ScopeCancel };
    Kind kind;
    std::uint64_t actor, tick, channel, waiter, generation, result;
};
class ObservableStream {
public:
    virtual ~ObservableStream() = default;
    virtual void attach() = 0;
    // Reserve/validate before the VM mutates the represented commitment.
    virtual void prepare(const ObservableEvent&) = 0;
    // Only the VM authority calls this after publishing the operation.
    virtual void published() = 0;
    virtual void complete(std::uint32_t status) = 0;
    virtual void abandon() noexcept = 0;
    [[nodiscard]] virtual bool failed() const noexcept = 0;
};

} // namespace neura::nvm
