#pragma once

#include "parallel_trace.hpp"

#include <algorithm>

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
                                                 std::optional<std::uint64_t> capture_sample,
                                                 bool captured_cancelled = false);
    void publish_terminal(Receipt receipt);
    void abandon() noexcept;
    void finish(std::uint32_t result);
    [[nodiscard]] std::vector<std::uint8_t> encode() const;
    [[nodiscard]] State state() const { return state_; }

private:
    struct Choice {
        std::uint64_t sample, tick;
        bool cancelled, notified;
    };
    struct Slot {
        Receipt receipt;
        std::uint64_t earliest;
        std::optional<Journal::Ticket> terminal;
        std::optional<Choice> choice;
    };
    friend class ObservableChannelStream;
    AsyncHostTranscript(ObservableChannelStream&, Journal*, Gate*);
    [[nodiscard]] bool valid_mixed_boundary() const noexcept;
    [[nodiscard]] bool settled() const noexcept;
    [[nodiscard]] bool cancellable() const noexcept;
    [[nodiscard]] std::uint8_t phase() const noexcept;
    [[nodiscard]] const Slot* slot_for(Origin) const noexcept;
    [[nodiscard]] bool describe_choice(Origin, std::uint64_t tick, std::uint64_t sample, ObservableEvent&) const noexcept;
    void publish_choice(const ObservableEvent&, std::uint64_t sample);
    void route_cancel(std::uint64_t sequence, std::uint64_t tick);
    [[nodiscard]] bool before_expiry_terminal_matches(const ObservableEvent&, std::uint64_t sample,
                                                      const Operation&) const noexcept;
    [[nodiscard]] bool prepared_cancelled() const noexcept;
    [[nodiscard]] std::uint64_t prepared_sample() const noexcept;
    [[nodiscard]] bool expects_vm_delivery(Origin, std::uint64_t tick) const noexcept;
    void publish_vm_terminal();
    void commit_terminal(Receipt);
    [[noreturn]] void refuse(const char* reason);
    [[nodiscard]] std::size_t slot_of(Receipt wanted);
    std::optional<Journal> owned_journal_;
    std::optional<Gate> owned_gate_;
    Journal* journal_ = nullptr;
    Gate* gate_ = nullptr;
    ObservableChannelStream* authority_ = nullptr;
    std::array<std::optional<Slot>, 2> live_;
    std::optional<std::size_t> prepared_;
    std::optional<Operation> terminal_;
    std::uint64_t next_sequence_ = 0;
    std::uint64_t last_sample_ = 0;
    State state_ = State::open;
};


namespace async_host_detail {
inline std::size_t bound(std::size_t capacity) {
    if (capacity > 16) throw InvalidCapture("ordinary async host profile exceeds bounded journal");
    return capacity;
}
constexpr std::uint8_t sleep_v1_phase = 1;

inline Operation event(AsyncHostTranscript::Receipt r, std::uint64_t tick, std::uint64_t payload, Kind kind,
                       std::uint8_t phase = sleep_v1_phase) {
    return {r.origin.task, tick, r.origin.sequence, r.origin.scope, r.generation, payload, kind, phase};
}
} // namespace

inline AsyncHostTranscript::AsyncHostTranscript(Manifest manifest, std::size_t capacity)
    : owned_journal_(std::in_place, manifest, async_host_detail::bound(capacity)), journal_(&*owned_journal_) {}
inline AsyncHostTranscript::AsyncHostTranscript(std::span<const std::uint8_t> data, Manifest manifest, std::size_t capacity)
    : owned_gate_(std::in_place, data, manifest, async_host_detail::bound(capacity)), gate_(&*owned_gate_) {}

inline AsyncHostTranscript::AsyncHostTranscript(ObservableChannelStream& owner, Journal* journal, Gate* gate)
    : journal_(journal), gate_(gate), authority_(&owner) {}

inline bool AsyncHostTranscript::valid_mixed_boundary() const noexcept {
    return !authority_ || (authority_->attached_ && authority_->state_ == State::open && !authority_->pending_count_);
}

inline bool AsyncHostTranscript::settled() const noexcept {
    return state_ == State::open && next_sequence_ != 0 && !prepared_ &&
           std::ranges::none_of(live_, [](const auto& slot) { return slot.has_value(); });
}

inline bool AsyncHostTranscript::cancellable() const noexcept {
    return authority_ && authority_->allows_cancellable_async_checkpoint();
}
inline std::uint8_t AsyncHostTranscript::phase() const noexcept {
    return cancellable() ? 2 : async_host_detail::sleep_v1_phase;
}
inline const AsyncHostTranscript::Slot* AsyncHostTranscript::slot_for(Origin who) const noexcept {
    const auto slot = std::ranges::find_if(live_, [&](const auto& s) {
        return s && s->receipt.origin == who;
    });
    return slot == live_.end() ? nullptr : &slot->value();
}
inline bool AsyncHostTranscript::describe_choice(Origin who, std::uint64_t tick, std::uint64_t sample,
                                                 ObservableEvent& out) const noexcept {
    if (!cancellable() || !valid_mixed_boundary() || state_ != State::open || prepared_ || !sample || sample > 1024)
        return false;
    const auto* slot = slot_for(who);
    if (!slot || slot->choice) return false;
    out = {ObservableEvent::Kind::ScopeHostCancelChoice, who.task, tick, who.scope, who.sequence,
           slot->receipt.generation, static_cast<std::uint64_t>(slot->earliest > sample)};
    return true;
}
inline bool AsyncHostTranscript::before_expiry_terminal_matches(const ObservableEvent& event, std::uint64_t sample,
                                                                const Operation& next) const noexcept {
    const auto* slot = slot_for({event.actor, event.channel, event.waiter});
    return slot && async_host_detail::event(slot->receipt, event.tick, (sample << 1) | event.result,
                                            Kind::answer, phase()) == next;
}
inline void AsyncHostTranscript::publish_choice(const ObservableEvent& event, std::uint64_t sample) {
    const Receipt receipt{{event.actor, event.channel, event.waiter}, event.generation};
    auto& slot = live_[slot_of(receipt)];
    slot->choice = Choice{sample, event.tick, event.result != 0, false};
}
inline void AsyncHostTranscript::route_cancel(std::uint64_t sequence, std::uint64_t tick) {
    const auto slot = std::ranges::find_if(live_, [&](const auto& s) {
        return s && s->receipt.origin.sequence == sequence;
    });
    if (!valid_mixed_boundary() || state_ != State::open || slot == live_.end() || !slot->value().choice ||
        slot->value().choice->notified || slot->value().choice->tick != tick)
        refuse("scope cancellation notice lacks its exact committed host choice");
    slot->value().choice->notified = true;
}
inline bool AsyncHostTranscript::prepared_cancelled() const noexcept {
    return cancellable() && prepared_ && live_[*prepared_] && live_[*prepared_]->choice &&
           live_[*prepared_]->choice->cancelled;
}
inline std::uint64_t AsyncHostTranscript::prepared_sample() const noexcept {
    return terminal_ ? (cancellable() ? terminal_->result >> 1 : terminal_->result) : 0;
}

inline bool AsyncHostTranscript::expects_vm_delivery(Origin found, std::uint64_t tick) const noexcept {
    return authority_ && state_ == State::open && prepared_ && terminal_ && terminal_->site == tick &&
           live_[*prepared_] && live_[*prepared_]->receipt.origin == found &&
           (!cancellable() || (live_[*prepared_]->choice && live_[*prepared_]->choice->notified));
}

inline void AsyncHostTranscript::publish_vm_terminal() {
    if (!authority_ || state_ != State::open || !prepared_ || !live_[*prepared_])
        refuse("mixed host completion did not have a prepared terminal record");
    commit_terminal(live_[*prepared_]->receipt);
}

inline AsyncHostTranscript::Receipt AsyncHostTranscript::issue(Origin owner, std::uint64_t tick, std::uint64_t nanos) {
    if (state_ != State::open || !valid_mixed_boundary() || prepared_ || !owner.task || !owner.scope || !nanos || nanos > 1024 ||
        owner.sequence != next_sequence_ || next_sequence_ == UINT64_MAX || (cancellable() && next_sequence_))
        refuse("unsupported or stale ordinary parked host issue");
    const auto slot = std::ranges::find_if(live_, [](const auto& existing) { return !existing; });
    if (slot == live_.end() || std::ranges::any_of(live_, [&](const auto& existing) {
        return existing && existing->receipt.origin.task == owner.task;
    })) refuse("ordinary async host capacity or duplicate task issue");
    const Receipt receipt{owner, next_sequence_ + 1};
    const auto intent = async_host_detail::event(receipt, tick, nanos, Kind::intent, phase());
    // Locals return capacity if either side of the reservation fails.
    if (gate_) {
        if (gate_->commit(intent).status != GateStatus::committed)
            refuse("ordinary async host intent diverged before provider access");
        slot->emplace(Slot{receipt, nanos, std::nullopt, std::nullopt});
    } else {
        auto start = journal_->reserve();
        auto terminal = journal_->reserve();
        if (!start || !terminal || !start->commit([&]() noexcept { return intent; }))
            refuse("no journal for ordinary async host intent and terminal");
        slot->emplace(Slot{receipt, nanos, std::move(terminal), std::nullopt});
    }
    ++next_sequence_;
    return receipt;
}

inline std::size_t AsyncHostTranscript::slot_of(Receipt wanted) {
    const auto slot = std::ranges::find_if(live_, [&](const auto& candidate) {
        return candidate && candidate->receipt == wanted;
    });
    if (slot == live_.end()) refuse("unregistered or stale ordinary async host receipt");
    return static_cast<std::size_t>(slot - live_.begin());
}

inline AsyncHostTranscript::Receipt AsyncHostTranscript::next_replay_terminal(std::uint64_t tick) {
    if (state_ != State::open || !valid_mixed_boundary() || !gate_ || prepared_) refuse("invalid ordinary async replay cursor");
    const auto next = gate_->inspect();
    if (next.status != GateStatus::ready || !next.expected || next.expected->kind != Kind::answer ||
        next.expected->phase != phase() || next.expected->site != tick)
        refuse("ordinary async replay has no answer for this VM turn");
    const auto& expected = *next.expected;
    const auto slot = std::ranges::find_if(live_, [&](const auto& candidate) {
        return candidate && candidate->receipt.origin == Origin{expected.task, expected.object, expected.occurrence};
    });
    if (slot == live_.end()) refuse("ordinary async replay answer belongs to no live parked request");
    return slot->value().receipt;
}

inline std::uint64_t AsyncHostTranscript::prepare_terminal(Receipt receipt, Origin parked, std::uint64_t tick,
                                                    std::optional<std::uint64_t> capture_sample, bool captured_cancelled) {
    if (state_ != State::open || !valid_mixed_boundary() || prepared_ || parked != receipt.origin ||
        capture_sample.has_value() == static_cast<bool>(gate_) || (captured_cancelled && (!capture_sample || !cancellable())))
        refuse("invalid ordinary async host terminal ownership");
    const auto slot = slot_of(receipt);
    auto proposed = async_host_detail::event(receipt, tick, 0, Kind::answer, phase());
    const auto& choice = live_[slot]->choice;
    if (cancellable() && (!choice || !choice->notified || choice->tick != tick))
        refuse("ordinary cancelled host reply lacks its committed notice");
    // All starts originate at virtual time zero in this profile. This is
    // deliberately not a general model of arbitrary providers or response times.
    const auto min_sample = std::max({last_sample_, live_[slot]->earliest,
                                      authority_ ? authority_->mixed_scope_sample_ : 0});
    constexpr std::uint64_t max_sample = 1024;
    if (cancellable()) {
        const auto expected = (choice->sample << 1) | static_cast<std::uint64_t>(choice->cancelled);
        if (choice->sample < (authority_ ? authority_->mixed_scope_sample_ : 0) ||
            (capture_sample && (*capture_sample != choice->sample || captured_cancelled != choice->cancelled)))
            refuse("provider completion disagreed with the committed scope cancellation choice");
        if (gate_) {
            const auto matched = gate_->observe(proposed, [](std::uint64_t packed, const void* value) noexcept {
                return packed == *static_cast<const std::uint64_t*>(value);
            }, &expected);
            if (matched.status != GateStatus::committed || !matched.observation)
                refuse("cancelled-host answer diverged before consuming the VM wait");
        }
        proposed.result = expected;
    } else if (gate_) {
        const auto matched = gate_->observe(proposed, [](std::uint64_t sample, const void* lower) noexcept {
            return sample >= *static_cast<const std::uint64_t*>(lower) && sample <= max_sample;
        }, &min_sample);
        if (matched.status != GateStatus::committed || !matched.observation)
            refuse("ordinary async host answer diverged before VM delivery");
        proposed.result = *matched.observation;
    } else {
        if (*capture_sample < min_sample || *capture_sample > max_sample)
            refuse("early or invalid ordinary async host completion");
        proposed.result = *capture_sample;
    }
    terminal_ = proposed;
    prepared_ = slot;
    return prepared_sample();
}

inline void AsyncHostTranscript::publish_terminal(Receipt receipt) {
    if (authority_) refuse("mixed terminal publication requires the actual VM delivery");
    commit_terminal(receipt);
}

inline void AsyncHostTranscript::commit_terminal(Receipt receipt) {
    if (state_ != State::open || !prepared_ || !terminal_ || *prepared_ != slot_of(receipt))
        refuse("ordinary async host published a different or unprepared terminal");
    auto& slot = live_[*prepared_];
    if (journal_ && (!slot->terminal || !slot->terminal->commit([&]() noexcept { return *terminal_; })))
        refuse("ordinary async host terminal lost its reserved capacity");
    last_sample_ = prepared_sample();
    slot.reset();
    terminal_.reset();
    prepared_.reset();
}

inline void AsyncHostTranscript::abandon() noexcept {
    if (state_ != State::open) return;
    state_ = State::incomplete;
    if (authority_) authority_->abandon();
    else if (journal_) journal_->mark_incomplete();
    for (auto& slot : live_) slot.reset();
    terminal_.reset();
    prepared_.reset();
}

inline void AsyncHostTranscript::finish(std::uint32_t status) {
    if (authority_ || status != 0 || !settled())
        refuse("unresolved or failed ordinary async host transcript");
    if (gate_ ? gate_->finish(status).status != GateStatus::complete : !journal_->finish(status))
        refuse("ordinary async host archive did not close exactly");
    state_ = State::complete;
}

inline std::vector<std::uint8_t> AsyncHostTranscript::encode() const {
    if (authority_ || state_ != State::complete || !journal_) throw InvalidCapture("ordinary async host capture not complete");
    return journal_->encode();
}

[[noreturn]] inline void AsyncHostTranscript::refuse(const char* reason) {
    abandon();
    throw InvalidCapture(reason);
}


} // namespace neura::nvm::parallel_trace
