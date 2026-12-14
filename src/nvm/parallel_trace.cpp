#include "parallel_trace.hpp"
#include "parallel_trace_async_host.hpp"

#include "nvm/host.hpp"

#include <algorithm>
#include <limits>

namespace neura::nvm::parallel_trace {
namespace {

constexpr std::array<std::uint8_t, 8> magic{'N', 'V', 'M', 'T', '5', 'I', '0', '1'};
constexpr std::array<std::uint8_t, 8> footer{'C', 'O', 'M', 'P', 'L', 'E', 'T', 'E'};
constexpr std::size_t overhead = magic.size() + Manifest{}.size() + footer.size() + 3 * 8;
constexpr std::size_t event_size = 7 * 8 + 2;
static_assert(sizeof(std::size_t) <= sizeof(std::uint64_t));

std::size_t checked_capacity(std::size_t capacity) {
    // Enforce both container limits without multiplying an uncontrolled count.
    if (capacity > (std::vector<std::uint8_t>{}.max_size() - overhead) / event_size ||
        capacity > std::vector<Event>{}.max_size()) {
        throw std::length_error("parallel trace capacity exceeds addressable range");
    }
    return capacity;
}

void put(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::uint64_t get(std::span<const std::uint8_t>& bytes) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
    bytes = bytes.subspan(8);
    return value;
}

// Detect incidental corruption, not tampering or unauthorized substitution.
std::uint64_t checksum(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto byte : bytes) hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}

bool valid_kind(std::uint8_t kind) {
    return kind >= static_cast<std::uint8_t>(Kind::spawn) && kind <= static_cast<std::uint8_t>(Kind::observable_commit);
}

void validate_shape(const Operation& op) {
    if (!valid_kind(static_cast<std::uint8_t>(op.kind))) throw InvalidCapture("invalid event kind");
    if (op.kind == Kind::observable_commit) {
        using Step = ObservableEvent::Kind;
        constexpr auto none = std::numeric_limits<std::uint64_t>::max();
        switch (static_cast<Step>(op.phase)) {
        case Step::ReceiveWait:
            if (!op.task || op.task == none || op.task != op.input || !op.object || !op.occurrence || !op.result) break;
            return;
        case Step::SendWait:
            if (!op.task || op.task == none || op.task != op.input || !op.object || !op.occurrence ||
                op.result > UINT32_MAX) break;
            return;
        case Step::HandoffReceive:
        case Step::HandoffSend:
            if (!op.input || op.input == none || op.input == op.task || !op.object || !op.occurrence ||
                op.result > UINT32_MAX) break;
            return;
        case Step::ScopeCancel:
            if (!op.result) break;
            if (op.input == none ? op.object || op.occurrence : !op.input || !op.object || !op.occurrence) break;
            return;
        case Step::ScopeCancelBatch:
            if (op.result && op.object >= 2 && op.object <= observable_scope_wait_limit &&
                op.input == none && !op.occurrence) return;
            break;
        case Step::ClockIntent:
        case Step::ClockAnswer:
            if (op.object == 1 && op.occurrence && !op.input &&
                (op.phase == static_cast<std::uint8_t>(Step::ClockIntent) ? !op.result : op.result <= INT64_MAX)) return;
            break;
        case Step::ScopeHostCancelChoice:
            if (op.task && op.task != none && op.object && op.occurrence && op.result <= 1) return;
            break;
        case Step::ScopeDeadlineArm:
            if (!op.object || !op.occurrence || op.input != none || op.result >= INT64_MAX) break;
            return;
        case Step::ScopeDeadlineExpire:
            if (!op.object || !op.occurrence || op.input >= INT64_MAX || op.result > INT64_MAX || op.result < op.input) break;
            return;
        }
        throw InvalidCapture("invalid observable channel commitment");
    }
    if (op.kind == Kind::channel_claim) {
        const auto receiver = static_cast<std::uint32_t>(op.input);
        if (!op.object || receiver == UINT32_MAX || receiver == op.task || op.task >= UINT32_MAX ||
            op.site > (op.input >> 32) || op.result > UINT32_MAX || op.phase != 0)
            throw InvalidCapture("invalid ordinary scalar channel claim");
        return;
    }
    if (op.kind == Kind::join_commit) {
        if (!op.site || !op.object || op.object == op.task || op.result > UINT32_MAX ||
            (op.phase != static_cast<unsigned>(JoinEvent::parked) &&
             op.phase != static_cast<unsigned>(JoinEvent::immediate))) throw InvalidCapture("invalid scalar join event");
        return;
    }
    if (op.kind == Kind::scoped_receipt) {
        const auto code = static_cast<ReceiptResult>(op.result & 0xffU);
        const auto stage = static_cast<ReceiptStage>(op.phase);
        const auto call = static_cast<ScopedCall>(op.site);
        if (op.task == 0 || op.object == 0 || op.input == 0 ||
            op.site < static_cast<unsigned>(ScopedCall::assign) || op.site > static_cast<unsigned>(ScopedCall::respond) ||
            op.phase > static_cast<unsigned>(ReceiptStage::retired)) {
            throw InvalidCapture("invalid scoped receipt identity");
        }
        switch (stage) {
        case ReceiptStage::issued:
        case ReceiptStage::delivered:
            if (code != ReceiptResult::none) throw InvalidCapture("invalid scoped receipt delivery outcome");
            break;
        case ReceiptStage::deadline:
            if (call != ScopedCall::permit || code != ReceiptResult::timeout)
                throw InvalidCapture("invalid scoped receipt deadline");
            break;
        case ReceiptStage::cancelled:
            if (call != ScopedCall::permit || code != ReceiptResult::cancelled)
                throw InvalidCapture("invalid scoped receipt cancellation");
            break;
        case ReceiptStage::retired:
            if (!((call == ScopedCall::respond && code == ReceiptResult::response) ||
                  (call == ScopedCall::permit && code == ReceiptResult::timeout))) {
                throw InvalidCapture("invalid scoped receipt terminal outcome");
            }
            break;
        }
        return;
    }
    if (op.kind == Kind::select_commit) {
        constexpr std::array<std::uint64_t, 4> outcomes{1, 0, 1, 2};
        if (op.site > 1 || op.phase >= outcomes.size() || op.result != outcomes[op.phase] ||
            (op.phase == 1 && op.site != 0) || op.object == static_cast<std::uint32_t>(op.input))
            throw InvalidCapture("invalid select registration or outcome shape");
        return;
    }
    if (op.kind == Kind::channel_commit) {
        if (op.phase != 0 || op.result > UINT32_MAX || op.site < static_cast<unsigned>(ChannelEvent::buffered_send) ||
            op.site > static_cast<unsigned>(ChannelEvent::cancelled_receive)) {
            throw InvalidCapture("invalid scalar channel event");
        }
        const auto subtype = static_cast<ChannelEvent>(op.site);
        const auto peer = static_cast<std::uint32_t>(op.input);
        const bool handoff = subtype == ChannelEvent::handoff_send || subtype == ChannelEvent::handoff_receive;
        const bool cancellation = subtype == ChannelEvent::cancelled_send || subtype == ChannelEvent::cancelled_receive;
        if ((peer != UINT32_MAX) != handoff || (handoff && op.task == peer) || (cancellation && op.result != 0)) {
            throw InvalidCapture("invalid channel transfer peer or result");
        }
        return;
    }
    if (op.kind != Kind::scheduler) return;
    if (op.phase != 0 || op.result != 0 || op.site < static_cast<unsigned>(SchedulerEvent::spawn) ||
        op.site > static_cast<unsigned>(SchedulerEvent::deadline)) {
        throw InvalidCapture("invalid scheduler event shape");
    }
    switch (static_cast<SchedulerEvent>(op.site)) {
    case SchedulerEvent::spawn:
        if (op.object == 0 || op.object == op.task) throw InvalidCapture("invalid spawned task identity");
        break;
    case SchedulerEvent::start:
    case SchedulerEvent::park:
    case SchedulerEvent::wake:
    case SchedulerEvent::finish:
        if (op.object != 0) throw InvalidCapture("unexpected object on task lifecycle event");
        break;
    case SchedulerEvent::cancel_scope:
    case SchedulerEvent::deadline:
        break;
    }
}

} // namespace

Journal::Journal(Manifest manifest, std::size_t capacity)
    : storage_(std::make_shared<Storage>(manifest, checked_capacity(capacity))) {}

Journal::~Journal() {
    mark_incomplete();
}

Journal::Ticket::~Ticket() {
    if (!active_) return;
    const std::lock_guard lock(owner_->mutex_);
    --owner_->reserved_;
}

std::optional<Journal::Ticket> Journal::reserve() {
    const std::lock_guard lock(storage_->mutex_);
    if (storage_->state_ != State::open ||
        storage_->reserved_ >= storage_->events_.size() - storage_->committed_) return std::nullopt;
    ++storage_->reserved_;
    return Ticket(storage_);
}

Journal::SharedBatch::~SharedBatch() {
    if (!size_) return;
    const std::lock_guard lock(owner_->mutex_);
    owner_->reserved_ -= size_;
}

bool Journal::SharedBatch::commit(std::span<const Operation> rows) {
    if (!size_ || rows.size() != size_ || !std::ranges::all_of(rows, [](const Operation& row) {
        return row.kind == Kind::shared;
    })) return false;
    auto& journal = *owner_;
    const std::lock_guard lock(journal.mutex_);
    journal.reserved_ -= std::exchange(size_, 0);
    if (journal.state_ != State::open) return false;
    for (const auto& row : rows) {
        const auto sequence = journal.committed_++;
        journal.events_[sequence] = {sequence, row};
    }
    return true;
}

std::optional<Journal::SharedBatch> Journal::reserve_shared_batch(std::size_t count) {
    if (!count || count > max_shared_batch) return {};
    auto& journal = *storage_;
    const std::lock_guard lock(journal.mutex_);
    if (journal.state_ != State::open ||
        count > journal.events_.size() - journal.committed_ - journal.reserved_) return {};
    journal.reserved_ += count;
    return SharedBatch(storage_, count);
}

bool Journal::finish(std::uint64_t outcome) {
    const std::lock_guard lock(storage_->mutex_);
    if (storage_->state_ != State::open || storage_->reserved_ != 0) return false;
    storage_->outcome_ = outcome;
    storage_->state_ = State::complete;
    return true;
}

void Journal::mark_incomplete() {
    const std::lock_guard lock(storage_->mutex_);
    if (storage_->state_ == State::open) storage_->state_ = State::incomplete;
}

State Journal::state() const {
    const std::lock_guard lock(storage_->mutex_);
    return storage_->state_;
}

std::vector<std::uint8_t> Journal::encode() const {
    // Finish and all writes synchronize here. Completed journals are immutable,
    // so allocation, serialization and checksum work need no lock.
    if (state() != State::complete) throw InvalidCapture("capture is not complete");
    std::vector<std::uint8_t> out;
    out.reserve(overhead + storage_->committed_ * event_size);
    out.insert(out.end(), magic.begin(), magic.end());
    out.insert(out.end(), storage_->manifest_.begin(), storage_->manifest_.end());
    put(out, storage_->committed_);
    for (std::size_t i = 0; i < storage_->committed_; ++i) {
        const auto& [sequence, op] = storage_->events_[i];
        const auto kind = static_cast<std::uint8_t>(op.kind);
        validate_shape(op);
        for (const auto value : {sequence, op.task, op.site, op.occurrence, op.object, op.input, op.result}) {
            put(out, value);
        }
        out.push_back(kind);
        out.push_back(op.phase);
    }
    out.insert(out.end(), footer.begin(), footer.end());
    put(out, storage_->outcome_);
    put(out, checksum(out));
    return out;
}

Capture decode(std::span<const std::uint8_t> bytes, const Manifest& expected, std::size_t max_events) {
    if (bytes.size() < overhead || !std::ranges::equal(bytes.first(magic.size()), magic)) {
        throw InvalidCapture("invalid envelope header");
    }
    if (!std::ranges::equal(bytes.subspan(magic.size(), expected.size()), expected)) {
        throw InvalidCapture("incompatible manifest");
    }
    auto tail = bytes.last(8);
    auto body = bytes.subspan(magic.size() + expected.size());
    const auto count = get(body);
    const auto payload = bytes.size() - overhead;
    if (count > max_events || count > std::vector<Event>{}.max_size() ||
        payload % event_size != 0 || count != payload / event_size) {
        throw InvalidCapture("invalid event count or length");
    }
    if (!std::ranges::equal(body.subspan(payload, footer.size()), footer)) {
        throw InvalidCapture("missing completion marker");
    }
    if (get(tail) != checksum(bytes.first(bytes.size() - 8))) throw InvalidCapture("capture checksum mismatch");
    Capture capture{expected, {}, 0};
    capture.events.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto sequence = get(body);
        if (sequence != i) throw InvalidCapture("noncontiguous sequence");
        Operation op{get(body), get(body), get(body), get(body), get(body), get(body),
                     static_cast<Kind>(body[0]), body[1]};
        validate_shape(op);
        body = body.subspan(2);
        capture.events.push_back({sequence, op});
    }
    body = body.subspan(footer.size());
    capture.outcome = get(body);
    return capture;
}

namespace {
EventKey key(const Operation& op) {
    return {op.task, op.site, op.occurrence, op.object, op.kind, op.phase};
}
} // namespace

Gate::Gate(std::span<const std::uint8_t> bytes, const Manifest& manifest, std::size_t max_events)
    : capture_(decode(bytes, manifest, max_events)) {}

const Operation* Gate::next_operation(std::size_t offset) const noexcept {
    return offset < capture_.events.size() - cursor_ ? &capture_.events[cursor_ + offset].operation : nullptr;
}

GateDecision Gate::inspect() const {
    if (terminal_) return *terminal_;
    GateDecision decision{GateStatus::ready, cursor_, {}, {}, {}};
    if (cursor_ < capture_.events.size()) decision.expected = key(capture_.events[cursor_].operation);
    return decision;
}

GateDecision Gate::fail(GateDecision decision, GateStatus status) {
    decision.status = status;
    terminal_ = decision;
    return decision;
}

GateDecision Gate::advance(GateDecision decision) {
    ++cursor_;
    decision.status = GateStatus::committed;
    return decision;
}

GateDecision Gate::compare(const Operation& operation) {
    auto decision = inspect();
    if (decision.status != GateStatus::ready) return decision;
    decision.attempted = key(operation);
    if (!decision.expected) return fail(decision, GateStatus::unexpected_event);
    if (decision.expected->task != operation.task) {
        decision.status = GateStatus::parked;
        return decision;
    }
    if (*decision.expected != *decision.attempted) return fail(decision, GateStatus::identity_mismatch);
    if (capture_.events[cursor_].operation.input != operation.input) {
        return fail(decision, GateStatus::input_mismatch);
    }
    return decision;
}

GateDecision Gate::commit(const Operation& operation) {
    auto decision = compare(operation);
    if (decision.status != GateStatus::ready) return decision;
    if (operation.kind == Kind::answer) return fail(decision, GateStatus::illegal_observation);
    if (capture_.events[cursor_].operation.result != operation.result) {
        return fail(decision, GateStatus::result_mismatch);
    }
    return advance(decision);
}

GateDecision Gate::commit_shared_batch(std::span<const Operation> rows) {
    auto decision = inspect();
    if (decision.status != GateStatus::ready) return decision;
    if (rows.empty() || rows.size() > Journal::max_shared_batch)
        return fail(decision, GateStatus::illegal_observation);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        const auto* expected = next_operation(i);
        decision.sequence = cursor_ + i;
        decision.expected = expected ? std::optional{key(*expected)} : std::nullopt;
        decision.attempted = key(row);
        if (row.kind != Kind::shared) return fail(decision, GateStatus::illegal_observation);
        if (!expected) return fail(decision, GateStatus::unexpected_event);
        if (*decision.expected != *decision.attempted) return fail(decision, GateStatus::identity_mismatch);
        if (expected->input != row.input) return fail(decision, GateStatus::input_mismatch);
        if (expected->result != row.result) return fail(decision, GateStatus::result_mismatch);
    }
    cursor_ += rows.size();
    decision.status = GateStatus::committed;
    return decision;
}

GateDecision Gate::observe(const Operation& attempt, ValidateAnswer validate, const void* context) {
    auto decision = compare(attempt);
    if (decision.status != GateStatus::ready) return decision;
    if (attempt.kind != Kind::answer || !validate) return fail(decision, GateStatus::illegal_observation);
    const auto recorded = capture_.events[cursor_].operation.result;
    if (!validate(recorded, context)) return fail(decision, GateStatus::illegal_observation);
    decision.observation = recorded;
    return advance(decision);
}

GateDecision Gate::check_progress(std::span<const std::uint64_t> event_sources) {
    const auto decision = inspect();
    if (decision.status == GateStatus::ready && decision.expected &&
        std::ranges::find(event_sources, decision.expected->task) == event_sources.end()) {
        return fail(decision, GateStatus::stalled);
    }
    return decision;
}

GateDecision Gate::finish(std::uint64_t outcome) {
    const auto decision = inspect();
    if (decision.status != GateStatus::ready) return decision;
    if (decision.expected) return fail(decision, GateStatus::unconsumed_events);
    if (capture_.outcome != outcome) return fail(decision, GateStatus::outcome_mismatch);
    return fail(decision, GateStatus::complete);
}

namespace {
std::size_t channel_capacity(std::size_t capacity) {
    if (capacity > 8192) throw InvalidCapture("observable channel capacity exceeds the internal profile limit");
    return capacity;
}
}

ObservableChannelStream::ObservableChannelStream(Manifest manifest, std::size_t capacity, Policy policy)
    : journal_(std::in_place, manifest, channel_capacity(capacity)), policy_(policy) {
    if (allows_clock_checkpoint()) throw InvalidCapture("clock capture requires its explicit typed provider");
    if (allows_async_checkpoint()) async_.reset(new AsyncHostTranscript(*this, &*journal_, nullptr));
}

ObservableChannelStream::ObservableChannelStream(Manifest manifest, std::size_t capacity, HostService& clock)
    : journal_(std::in_place, manifest, channel_capacity(capacity)), policy_(Policy::ClockCheckpoint), clock_(&clock) {
    const auto& sig = clock.signature();
    if (sig.name != "neura.clock.monotonic" || sig.version != 1 || !sig.parameters.empty() ||
        sig.success.kind != nvr::TypeKind::Signed || sig.success.width != 64 || !sig.success.components.empty() ||
        sig.error.kind != nvr::TypeKind::Unsigned || sig.error.width != 32 || !sig.error.components.empty() ||
        clock.overlapping() || clock.cancellable() || clock.background())
        throw InvalidCapture("incompatible clock capture service");
}

ObservableChannelStream::ObservableChannelStream(std::span<const std::uint8_t> capture, Manifest manifest,
                                                 std::size_t capacity, Policy policy)
    : gate_(std::in_place, capture, manifest, channel_capacity(capacity)), policy_(policy) {
    if (allows_async_checkpoint()) async_.reset(new AsyncHostTranscript(*this, nullptr, &*gate_));
}

ObservableChannelStream::~ObservableChannelStream() = default;
AsyncHostTranscript& ObservableChannelStream::async_host() {
    if (!async_) fail("observable stream has no ordinary scoped async coordinator");
    return *async_;
}

bool ObservableChannelStream::has_prepared_async_completion() const noexcept {
    return async_ && (async_->prepared_.has_value() ||
        (allows_cancellable_async_checkpoint() && std::ranges::any_of(async_->live_, [](const auto& s) {
            return s && s->choice && s->choice->notified;
        })));
}

bool ObservableChannelStream::checks_async_completion(std::uint64_t task, std::uint64_t scope,
                                                      std::uint64_t sequence, std::uint64_t tick) const noexcept {
    return async_ && attached_ && state_ == State::open && !pending_count_ &&
           async_->expects_vm_delivery({task, scope, sequence}, tick);
}

std::uint64_t ObservableChannelStream::prepared_async_sample() const noexcept {
    return async_ ? async_->prepared_sample() : 0;
}
bool ObservableChannelStream::prepared_async_cancelled() const noexcept {
    return async_ && async_->prepared_cancelled();
}
bool ObservableChannelStream::describe_host_cancel_choice(std::uint64_t task, std::uint64_t scope, std::uint64_t seq,
                                                         std::uint64_t tick, std::uint64_t sample,
                                                         ObservableEvent& event) const noexcept {
    return async_ && async_->describe_choice({task, scope, seq}, tick, sample, event);
}
void ObservableChannelStream::route_observable_host_cancel(std::uint64_t sequence, std::uint64_t tick) {
    if (!async_ || !allows_cancellable_async_checkpoint()) fail("unsupported observable host cancellation notice");
    async_->route_cancel(sequence, tick);
}
void ObservableChannelStream::publish_async_completion() {
    if (!async_ || pending_count_ || state_ != State::open)
        fail("invalid mixed async terminal publication");
    async_->publish_vm_terminal();
}

void ObservableChannelStream::attach() {
    if (attached_ || state_ != State::open) fail("observable channel stream must belong to exactly one run");
    attached_ = true;
}

void ObservableChannelStream::prepare_batch(std::span<const ObservableEvent> events) {
    using Step = ObservableEvent::Kind;
    constexpr auto no_waiter = std::numeric_limits<std::uint64_t>::max();
    if (!attached_ || state_ != State::open || pending_count_ || has_prepared_async_completion() || events.empty() || events.size() > pending_.size())
        fail("observable transaction already active, closed, or over its batch bound");
    const auto& first = events.front();
    const bool sender_first = first.kind == Step::SendWait || first.kind == Step::HandoffReceive;
    if (sender_first != allows_sender_first() || (sender_first && events.size() != 1))
        fail("observable phase outside sender-first compatibility policy");
    const bool host_cancel = first.kind == Step::ScopeDeadlineExpire && allows_cancellable_async_checkpoint();
    if (first.kind == Step::ScopeCancelBatch) {
        if (!allows_scope_cancel_batch() || events.size() < 3 || first.channel != events.size() - 1)
            fail("unsupported scope cancellation batch");
        std::uint64_t previous = 0;
        for (const auto& member : events.subspan(1)) {
            if (member.kind != Step::ScopeCancel || member.actor != first.actor || member.tick != first.tick ||
                member.result != first.result || member.waiter <= previous || member.waiter == no_waiter)
                fail("noncanonical scope cancellation batch member");
            previous = member.waiter;
        }
    } else if (events.size() != 1 || first.kind == Step::ScopeDeadlineExpire) {
        if (!allows_scope_deadline() || events.size() != 2 || first.kind != Step::ScopeDeadlineExpire)
            fail("unsupported compound observable commitment");
        const auto& second = events[1];
        if (async_ && first.result < std::max(mixed_scope_sample_, async_->last_sample_))
            fail("observable scope time precedes an already committed sample");
        if (host_cancel) {
            ObservableEvent expected{};
            if (second.kind != Step::ScopeHostCancelChoice || second.channel != first.channel || second.tick != first.tick ||
                !describe_host_cancel_choice(second.actor, second.channel, second.waiter, second.tick, first.result, expected) ||
                second.generation != expected.generation || second.result != expected.result)
                fail("observable expiry has no exact ordinary host choice");
        } else if (second.kind != Step::ScopeCancel || second.actor != first.actor || second.tick != first.tick ||
                   second.result != first.channel || second.waiter == no_waiter) {
            fail("unsupported compound observable commitment");
        }
    } else if (first.kind == Step::ClockIntent || first.kind == Step::ClockAnswer ||
               first.kind == Step::ScopeHostCancelChoice ||
               (first.kind == Step::ScopeDeadlineArm && !allows_scope_deadline())) {
        fail("unsupported observable clock commitment");
    }
    try {
        for (std::size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            const Operation op{e.actor, e.tick, e.generation, e.channel, e.waiter, e.result,
                               Kind::observable_commit, static_cast<std::uint8_t>(e.kind)};
            validate_shape(op);
            if (gate_) {
                if (gate_->commit(op).status != GateStatus::committed)
                    throw InvalidCapture("observable record diverged before VM commitment");
            } else {
                auto next = journal_->reserve();
                if (!next) throw InvalidCapture("observable capacity exhausted before VM commitment");
                credits_[i].emplace(std::move(*next));
            }
            pending_[i] = op;
        }
        if (gate_ && host_cancel) {
            // The terminal's credit was held from issue in capture. In
            // replay, look ahead without consuming it. A bad terminal
            // suffix must not let the expiry or queue mutate.
            const auto* terminal = gate_->next_operation();
            const auto* surplus = gate_->next_operation(1);
            if (!terminal || !async_->before_expiry_terminal_matches(events[1], first.result, *terminal) ||
                (surplus && (surplus->kind == Kind::answer ||
                    (surplus->kind == Kind::observable_commit &&
                     surplus->phase == static_cast<std::uint8_t>(Step::ScopeHostCancelChoice)))))
                throw InvalidCapture("ordinary host terminal suffix disagrees before scope expiry");
        }
        if (gate_ && allows_scope_cancel_batch() &&
            (first.kind == Step::ScopeCancelBatch || first.kind == Step::ScopeCancel)) {
            // A checksummed capture can append a false extra member even
            // when every actual member and the count header matched. A scope
            // can commit cancellation only once, at the represented turn.
            const auto* next = gate_->next_operation();
            if (next && next->kind == Kind::observable_commit && next->task == first.actor &&
                next->site == first.tick && next->result == first.result &&
                (next->phase == static_cast<std::uint8_t>(Step::ScopeCancel) ||
                 next->phase == static_cast<std::uint8_t>(Step::ScopeCancelBatch)))
                throw InvalidCapture("unexpected continuation of scope cancellation batch");
        }
        // A late refusal abandons the entire run and all reservations.
        // No guest mutation is possible until this compound gate returns.
        pending_count_ = events.size();
    } catch (...) {
        abandon();
        throw;
    }
}

std::uint64_t ObservableChannelStream::prepare_clock(const HostRequest& request, std::uint64_t task,
                                                      std::uint64_t tick) {
    using Step = ObservableEvent::Kind;
    if (!attached_ || state_ != State::open || pending_count_ || !allows_clock_checkpoint() ||
        request.import != 0 || request.sequence == UINT64_MAX || !request.arguments.empty() ||
        request.callbacks || request.now)
        fail("unsupported observable clock request");
    const Operation intent{task, tick, request.sequence + 1, 1, 0, 0,
                           Kind::observable_commit, static_cast<std::uint8_t>(Step::ClockIntent)};
    auto answer = intent;
    answer.phase = static_cast<std::uint8_t>(Step::ClockAnswer);
    try {
        if (gate_) {
            if (gate_->commit(intent).status != GateStatus::committed) fail("observable clock intent diverged");
            const auto* recorded = gate_->next_operation();
            if (!recorded || recorded->result > INT64_MAX) fail("missing or invalid virtual clock reply");
            answer.result = recorded->result;
            if (gate_->commit(answer).status != GateStatus::committed) fail("observable clock reply diverged");
            const auto* surplus = gate_->next_operation();
            if (surplus && surplus->kind == Kind::observable_commit && surplus->task == task && surplus->site == tick &&
                surplus->occurrence == intent.occurrence && surplus->object == intent.object &&
                (surplus->phase == intent.phase || surplus->phase == answer.phase))
                fail("duplicated observable clock receipt");
        } else {
            for (std::size_t i = 0; i < 2; ++i) {
                auto credit = journal_->reserve();
                if (!credit) fail("observable clock capacity exhausted before provider access");
                credits_[i].emplace(std::move(*credit));
            }
            // Mark this preparation busy before invoking even a synchronous
            // service. The replay constructor has no live service capability.
            pending_count_ = 2;
            const auto response = clock_->invoke(request);
            if (state_ != State::open || !response.success || response.exit_status || !response.value.bytes.empty() ||
                !response.value.elements.empty() || response.value.bits > INT64_MAX)
                fail("unsupported clock capture response");
            answer.result = response.value.bits;
        }
        pending_[0] = intent;
        pending_[1] = answer;
        pending_count_ = 2;
        return answer.result;
    } catch (...) {
        abandon();
        throw;
    }
}

void ObservableChannelStream::published() {
    if (!pending_count_ || state_ != State::open) fail("observable publication without exact authorization");
    for (std::size_t i = 0; i < pending_count_; ++i) {
        if (credits_[i] && !credits_[i]->commit([&]() noexcept { return pending_[i]; }))
            fail("observable stream lost its reserved commitment");
        credits_[i].reset();
    }
    if (async_ && pending_[0].phase == static_cast<std::uint8_t>(ObservableEvent::Kind::ScopeDeadlineExpire)) {
        mixed_scope_sample_ = pending_[0].result;
        if (allows_cancellable_async_checkpoint()) {
            const auto& choice = pending_[1];
            async_->publish_choice({ObservableEvent::Kind::ScopeHostCancelChoice, choice.task, choice.site, choice.object,
                                    choice.input, choice.occurrence, choice.result}, mixed_scope_sample_);
        }
    }
    sender_first_exchanged_ |= pending_[0].phase == static_cast<std::uint8_t>(ObservableEvent::Kind::HandoffReceive);
    pending_count_ = 0;
}

void ObservableChannelStream::complete(std::uint32_t status) {
    if (!attached_ || state_ != State::open || pending_count_ || (async_ && !async_->settled()) ||
        (allows_sender_first() && !sender_first_exchanged_))
        fail("observable channel completion has unfinished effects");
    if (gate_ ? gate_->finish(status).status != GateStatus::complete : !journal_->finish(status))
        fail("observable channel terminal outcome diverged");
    state_ = State::complete;
    if (async_) async_->state_ = State::complete;
}

void ObservableChannelStream::abandon() noexcept {
    if (state_ != State::open) return;
    state_ = State::incomplete;
    if (async_) async_->abandon();
    for (auto& credit : credits_) credit.reset();
    pending_count_ = 0;
    if (journal_) journal_->mark_incomplete();
}

std::vector<std::uint8_t> ObservableChannelStream::encode() const {
    if (!journal_ || state_ != State::complete) throw InvalidCapture("observable channel capture is incomplete or was replayed");
    return journal_->encode();
}

[[noreturn]] void ObservableChannelStream::fail(const char* reason) {
    abandon();
    throw InvalidCapture(reason);
}

} // namespace neura::nvm::parallel_trace
