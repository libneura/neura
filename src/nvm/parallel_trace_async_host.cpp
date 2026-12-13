#include "parallel_trace_async_host.hpp"

#include <algorithm>

namespace neura::nvm::parallel_trace {
namespace {
std::size_t bound(std::size_t capacity) {
    if (capacity > 16) throw InvalidCapture("ordinary async host profile exceeds bounded journal");
    return capacity;
}
constexpr std::uint8_t sleep_v1_phase = 1;

Operation event(AsyncHostTranscript::Receipt r, std::uint64_t tick, std::uint64_t payload, Kind kind) {
    return {r.origin.task, tick, r.origin.sequence, r.origin.scope, r.generation, payload, kind, sleep_v1_phase};
}
} // namespace

AsyncHostTranscript::AsyncHostTranscript(Manifest manifest, std::size_t capacity)
    : journal_(std::in_place, manifest, bound(capacity)) {}
AsyncHostTranscript::AsyncHostTranscript(std::span<const std::uint8_t> data, Manifest manifest, std::size_t capacity)
    : gate_(std::in_place, data, manifest, bound(capacity)) {}

AsyncHostTranscript::Receipt AsyncHostTranscript::issue(Origin owner, std::uint64_t tick, std::uint64_t nanos) {
    if (state_ != State::open || prepared_ || !owner.task || !owner.scope || !nanos || nanos > 1024 ||
        owner.sequence != next_sequence_ || next_sequence_ == UINT64_MAX)
        refuse("unsupported or stale ordinary parked host issue");
    const auto slot = std::ranges::find_if(live_, [](const auto& existing) { return !existing; });
    if (slot == live_.end() || std::ranges::any_of(live_, [&](const auto& existing) {
        return existing && existing->receipt.origin.task == owner.task;
    })) refuse("ordinary async host capacity or duplicate task issue");
    const Receipt receipt{owner, next_sequence_ + 1};
    const auto intent = event(receipt, tick, nanos, Kind::intent);
    // Locals return capacity if either side of the reservation fails.
    if (gate_) {
        if (gate_->commit(intent).status != GateStatus::committed)
            refuse("ordinary async host intent diverged before provider access");
        slot->emplace(Slot{receipt, nanos, std::nullopt});
    } else {
        auto start = journal_->reserve();
        auto terminal = journal_->reserve();
        if (!start || !terminal || !start->commit([&]() noexcept { return intent; }))
            refuse("no journal for ordinary async host intent and terminal");
        slot->emplace(Slot{receipt, nanos, std::move(terminal)});
    }
    ++next_sequence_;
    return receipt;
}

std::size_t AsyncHostTranscript::slot_of(Receipt wanted) {
    const auto slot = std::ranges::find_if(live_, [&](const auto& candidate) {
        return candidate && candidate->receipt == wanted;
    });
    if (slot == live_.end()) refuse("unregistered or stale ordinary async host receipt");
    return static_cast<std::size_t>(slot - live_.begin());
}

AsyncHostTranscript::Receipt AsyncHostTranscript::next_replay_terminal(std::uint64_t tick) {
    if (state_ != State::open || !gate_ || prepared_) refuse("invalid ordinary async replay cursor");
    const auto next = gate_->inspect();
    if (next.status != GateStatus::ready || !next.expected || next.expected->kind != Kind::answer ||
        next.expected->phase != sleep_v1_phase || next.expected->site != tick)
        refuse("ordinary async replay has no answer for this VM turn");
    const auto& expected = *next.expected;
    const auto slot = std::ranges::find_if(live_, [&](const auto& candidate) {
        return candidate && candidate->receipt.origin == Origin{expected.task, expected.object, expected.occurrence};
    });
    if (slot == live_.end()) refuse("ordinary async replay answer belongs to no live parked request");
    return slot->value().receipt;
}

std::uint64_t AsyncHostTranscript::prepare_terminal(Receipt receipt, Origin parked, std::uint64_t tick,
                                                    std::optional<std::uint64_t> capture_sample) {
    if (state_ != State::open || prepared_ || parked != receipt.origin ||
        capture_sample.has_value() == static_cast<bool>(gate_))
        refuse("invalid ordinary async host terminal ownership");
    const auto slot = slot_of(receipt);
    auto proposed = event(receipt, tick, 0, Kind::answer);
    // All starts originate at virtual time zero in this profile. This is
    // deliberately not a general model of arbitrary providers or response times.
    const auto min_sample = std::max(last_sample_, live_[slot]->earliest);
    constexpr std::uint64_t max_sample = 1024;
    if (gate_) {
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
    return proposed.result;
}

void AsyncHostTranscript::publish_terminal(Receipt receipt) {
    if (state_ != State::open || !prepared_ || !terminal_ || *prepared_ != slot_of(receipt))
        refuse("ordinary async host published a different or unprepared terminal");
    auto& slot = live_[*prepared_];
    if (journal_ && (!slot->terminal || !slot->terminal->commit([&]() noexcept { return *terminal_; })))
        refuse("ordinary async host terminal lost its reserved capacity");
    last_sample_ = terminal_->result;
    slot.reset();
    terminal_.reset();
    prepared_.reset();
}

void AsyncHostTranscript::abandon() noexcept {
    if (state_ != State::open) return;
    if (journal_) journal_->mark_incomplete();
    for (auto& slot : live_) slot.reset();
    terminal_.reset();
    prepared_.reset();
    state_ = State::incomplete;
}

void AsyncHostTranscript::finish(std::uint32_t status) {
    if (state_ != State::open || status != 0 || !next_sequence_ || prepared_ ||
        std::ranges::any_of(live_, [](const auto& slot) { return slot.has_value(); }))
        refuse("unresolved or failed ordinary async host transcript");
    if (gate_ ? gate_->finish(status).status != GateStatus::complete : !journal_->finish(status))
        refuse("ordinary async host archive did not close exactly");
    state_ = State::complete;
}

std::vector<std::uint8_t> AsyncHostTranscript::encode() const {
    if (state_ != State::complete || !journal_) throw InvalidCapture("ordinary async host capture not complete");
    return journal_->encode();
}

[[noreturn]] void AsyncHostTranscript::refuse(const char* reason) {
    abandon();
    throw InvalidCapture(reason);
}

} // namespace neura::nvm::parallel_trace
