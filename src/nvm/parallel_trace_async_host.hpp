#pragma once

#include "parallel_trace.hpp"

namespace neura::nvm::parallel_trace {

// Internal single-owner transcript for one bounded ordinary async fixture.
// It stores copies only, not a provider, VM frames or a readiness source.
// Its owner must revalidate the actual parked VM identity at each boundary.
class AsyncHostTranscript final {
public:
    struct Origin {
        std::uint64_t task, scope, sequence;
        bool operator==(const Origin&) const = default;
    };
    struct Receipt {
        Origin origin;
        std::uint64_t generation;
        bool operator==(const Receipt&) const = default;
    };

    AsyncHostTranscript(Manifest manifest, std::size_t capacity);
    AsyncHostTranscript(std::span<const std::uint8_t> capture, Manifest manifest, std::size_t capacity);

    // Only after the canonical VM has really parked the issuing task. Both
    // journal positions are guaranteed before the owner may call begin().
    Receipt issue(Origin owner, std::uint64_t tick, std::uint64_t nanos);
    // Exact currently parked identity supplied by the one VM owner, a ticket
    // for this operation, and the captured virtual sample of a checked successful void reply.
    // Replay supplies no provider value; it selects and matches a recorded one.
    [[nodiscard]] Receipt next_replay_terminal(std::uint64_t tick);
    [[nodiscard]] std::uint64_t prepare_terminal(Receipt receipt, Origin parked, std::uint64_t tick,
                                                 std::optional<std::uint64_t> capture_sample);
    void publish_terminal(Receipt receipt);
    void abandon() noexcept;
    void finish(std::uint32_t result);
    [[nodiscard]] std::vector<std::uint8_t> encode() const;
    [[nodiscard]] State state() const { return state_; }

private:
    struct Slot {
        Receipt receipt;
        std::uint64_t earliest;
        std::optional<Journal::Ticket> terminal;
    };
    [[noreturn]] void refuse(const char* reason);
    [[nodiscard]] std::size_t slot_of(Receipt wanted);
    std::optional<Journal> journal_;
    std::optional<Gate> gate_;
    std::array<std::optional<Slot>, 2> live_;
    std::optional<std::size_t> prepared_;
    std::optional<Operation> terminal_;
    std::uint64_t next_sequence_ = 0;
    std::uint64_t last_sample_ = 0;
    State state_ = State::open;
};

} // namespace neura::nvm::parallel_trace
