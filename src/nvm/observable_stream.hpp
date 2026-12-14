#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace neura::nvm {

// Internal reference-authority transaction interface. It is not a task
// observer or a public recording mode. The embedding outlives the VM.
struct HostRequest;

inline constexpr std::size_t observable_scope_wait_limit = 8;
struct ObservableEvent {
    enum class Kind : std::uint8_t {
        ReceiveWait = 1, HandoffSend, ScopeCancel, ScopeDeadlineArm, ScopeDeadlineExpire, ScopeCancelBatch,
        ClockIntent, ClockAnswer, ScopeHostCancelChoice, SendWait, HandoffReceive
    };
    Kind kind;
    std::uint64_t actor, tick, channel, waiter, generation, result;
};
class ObservableStream {
public:
    virtual ~ObservableStream() = default;
    virtual void attach() = 0;
    // Reserve/validate before the VM mutates the represented commitment.
    void prepare(const ObservableEvent& event) { prepare_batch(std::span(&event, 1)); }
    // A compound commitment must authorize every record before its
    // first shared mutation. The strict explicit-cancel profile bounds the batch.
    virtual void prepare_batch(std::span<const ObservableEvent>) = 0;
    [[nodiscard]] virtual bool allows_scope_deadline() const noexcept = 0;
    [[nodiscard]] virtual bool allows_resident_scalar() const noexcept = 0;
    [[nodiscard]] virtual bool allows_scope_cancel_batch() const noexcept = 0;
    [[nodiscard]] virtual bool allows_clock_checkpoint() const noexcept = 0;
    // The copied, already validated VM request, not an arbitrary dispatch API.
    // Authorize both records before obtaining the observation or touching
    // the pending frame. Only the owner can publish it after conversion.
    virtual std::uint64_t prepare_clock(const HostRequest&, std::uint64_t task, std::uint64_t tick) = 0;
    [[nodiscard]] virtual bool allows_async_checkpoint() const noexcept = 0;
    [[nodiscard]] virtual bool allows_cancellable_async_checkpoint() const noexcept = 0;
    virtual bool describe_host_cancel_choice(std::uint64_t task, std::uint64_t scope, std::uint64_t seq,
                                             std::uint64_t tick, std::uint64_t sample, ObservableEvent&) const noexcept = 0;
    virtual void route_observable_host_cancel(std::uint64_t sequence, std::uint64_t tick) = 0;
    [[nodiscard]] virtual bool has_prepared_async_completion() const noexcept = 0;
    [[nodiscard]] virtual bool checks_async_completion(std::uint64_t task, std::uint64_t scope,
                                                       std::uint64_t sequence, std::uint64_t tick) const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t prepared_async_sample() const noexcept = 0;
    [[nodiscard]] virtual bool prepared_async_cancelled() const noexcept = 0;
    virtual void publish_async_completion() = 0;
    // Only the VM authority calls this after publishing the operation.
    virtual void published() = 0;
    virtual void complete(std::uint32_t status) = 0;
    virtual void abandon() noexcept = 0;
    [[nodiscard]] virtual bool failed() const noexcept = 0;
    [[nodiscard]] virtual bool allows_sender_first() const noexcept { return false; }
};

} // namespace neura::nvm
