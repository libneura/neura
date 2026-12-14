#include "parallel_workers.hpp"

#include <atomic>
#include <stdexcept>
#include <utility>

namespace neura::nvm {
namespace {

// Outstanding tickets may outlive a coordinator. A new coordinator, even at
// the same address, cannot validate them. Never wrap or reissue a value.
std::uint64_t next_incarnation() {
    static std::atomic<std::uint64_t> serial = 0;
    auto current = serial.load(std::memory_order_relaxed);
    do {
        if (current == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("parallel coordinator incarnation exhausted");
    } while (!serial.compare_exchange_weak(current, current + 1, std::memory_order_relaxed));
    return current + 1;
}

// std::thread::id can be reused after a thread exits. Only construction
// enrolls this particular thread lifetime; an arbitrary producer reads
// zero (or its own unmatching stamp) without enrolling itself.
thread_local std::uint64_t wake_thread_stamp = 0;

std::uint64_t enroll_wake_authority() {
    if (!wake_thread_stamp) wake_thread_stamp = next_incarnation();
    return wake_thread_stamp;
}

} // namespace

ParallelWorkers::ParallelWorkers(std::size_t workers, std::size_t capacity, Ownership ownership)
    : incarnation_(next_incarnation()), ownership_(ownership), wake_authority_(enroll_wake_authority()),
      slots_(capacity), workers_(workers) {
    if (workers == 0 || capacity == 0)
        throw std::invalid_argument("parallel worker and slot counts must be positive");
    free_.reserve(capacity);
    for (auto i = capacity; i > 0; --i) free_.push_back(i - 1);
}

ParallelWorkers::~ParallelWorkers() {
    // As before, callers must have joined workers and quiesced producers.
    // Detect destruction while a lexical wake permit still points here.
    if (reserved_wake_ || reserved_park_) std::terminate();
}

void ParallelWorkers::push(Queue& queue, std::size_t slot) {
    if (queue.tail != empty) slots_[queue.tail].next = slot;
    else queue.head = slot;
    queue.tail = slot;
    slots_[slot].next = empty;
    slots_[slot].state = State::Runnable;
    ++runnable_;
}

std::size_t ParallelWorkers::pop(Queue& queue) {
    const auto slot = queue.head;
    queue.head = slots_[slot].next;
    if (queue.head == empty) queue.tail = empty;
    slots_[slot].next = empty;
    --runnable_;
    return slot;
}

ParallelWorkers::Task ParallelWorkers::ticket(std::size_t slot) const {
    return {slot, slots_[slot].generation, slots_[slot].payload, incarnation_};
}

bool ParallelWorkers::valid(Task task) const {
    return task.incarnation == incarnation_ && task.slot < slots_.size() &&
           slots_[task.slot].state != State::Free && slots_[task.slot].generation == task.generation;
}

bool ParallelWorkers::owned(std::size_t worker, Task task) const {
    return worker < workers_.size() && valid(task) && workers_[worker].current == task.slot;
}

bool ParallelWorkers::owned(std::size_t worker, Claim claim) const {
    return owned(worker, claim.task_) && ticket(claim.task_.slot) == claim.task_ &&
           slots_[claim.task_.slot].tenure == claim.tenure_;
}

void ParallelWorkers::release(std::size_t slot) {
    slots_[slot] = Slot{};
    free_.push_back(slot);
}

std::optional<ParallelWorkers::Task> ParallelWorkers::admit(Queue& queue, std::uint64_t payload) {
    if (stopped_ || free_.empty() || serial_ == std::numeric_limits<std::uint64_t>::max())
        return std::nullopt;
    const auto slot = free_.back();
    free_.pop_back();
    slots_[slot].generation = ++serial_;
    slots_[slot].payload = payload;
    push(queue, slot);
    ready_.notify_one();
    return ticket(slot);
}

std::optional<ParallelWorkers::Task> ParallelWorkers::submit(std::uint64_t payload) {
    std::lock_guard lock(mutex_);
    return admit(injection_, payload);
}

std::optional<ParallelWorkers::Task> ParallelWorkers::submit_local(std::size_t worker, std::uint64_t payload) {
    if (ownership_ != Ownership::LegacyTasks) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (worker >= workers_.size()) return std::nullopt;
    const auto slot = workers_[worker].current;
    if (slot == empty || slots_[slot].state != State::Running) return std::nullopt;
    return admit(workers_[worker].local, payload);
}

std::optional<ParallelWorkers::Task> ParallelWorkers::take(std::size_t index) {
    if (ownership_ != Ownership::LegacyTasks)
        throw std::logic_error("legacy take on strict parallel coordinator");
    const auto claim = take_owned(index);
    if (claim) return claim->task();
    return std::nullopt;
}

std::optional<ParallelWorkers::Claim> ParallelWorkers::take_claim(std::size_t index) {
    if (ownership_ != Ownership::StrictClaims)
        throw std::logic_error("strict take on legacy parallel coordinator");
    return take_owned(index);
}

std::optional<ParallelWorkers::Claim> ParallelWorkers::try_take_claim(std::size_t index) {
    if (ownership_ != Ownership::StrictClaims)
        throw std::logic_error("strict try-take on legacy parallel coordinator");
    return take_owned(index, false);
}

std::optional<ParallelWorkers::Claim>
ParallelWorkers::try_take_exact_injection_claim(std::size_t index, Task expected) {
    if (ownership_ != Ownership::StrictClaims) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (stopped_ || batch_pending() || index >= workers_.size() || injection_.head == empty) return std::nullopt;
    const auto& worker = workers_[index];
    const auto head = injection_.head;
    if (worker.taking || worker.current != empty || ticket(head) != expected ||
        slots_[head].tenure == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
    return claim_popped(index, pop(injection_));
}

bool ParallelWorkers::validate_injection_prefix(std::span<const InjectionRequest> requests, bool reversible) const {
    if (stopped_ || batch_pending() || requests.empty() || requests.size() > max_exact_injection_prefix)
        return false;
    auto slot = injection_.head;
    // A read-only pass, including the last lane. No queue links, tenures,
    // running slots, or worker-local fairness state change on refusal.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto& expected = requests[i];
        if (slot == empty || expected.worker >= workers_.size()) return false;
        const auto& worker = workers_[expected.worker];
        if (worker.taking || worker.current != empty || ticket(slot) != expected.task) return false;
        const auto& record = slots_[slot];
        // Reversible reservations must leave one fresh tenure for reuse.
        const auto last = std::numeric_limits<std::uint64_t>::max() - (reversible ? 1 : 0);
        if (record.state != State::Runnable || record.tenure >= last) return false;
        if (expected.previous ? Claim{expected.task, record.tenure} != *expected.previous : record.tenure != 0)
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (requests[j].worker == expected.worker || requests[j].task == expected.task) return false;
        slot = record.next;
    }
    return true;
}

bool ParallelWorkers::try_take_exact_injection_prefix(std::span<const InjectionRequest> requests,
                                                     std::span<std::optional<Claim>> claims) {
    if (ownership_ != Ownership::StrictClaims || requests.size() != claims.size()) return false;
    std::lock_guard lock(mutex_);
    if (!validate_injection_prefix(requests, false)) return false;
    for (const auto& claim : claims)
        if (claim) return false;
    for (std::size_t i = 0; i < requests.size(); ++i)
        claims[i] = claim_popped(requests[i].worker, pop(injection_));
    return true;
}

std::optional<ParallelWorkers::InjectionBatch> ParallelWorkers::reserve_exact_injection_prefix(
    std::span<const InjectionRequest> requests, std::span<std::optional<InjectionGrant>> grants,
    std::optional<InjectionGrant> incumbent) {
    if (ownership_ != Ownership::StrictClaims || requests.size() != grants.size()) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (reserved_park_ || batch_serial_ == std::numeric_limits<std::uint64_t>::max() ||
        !validate_injection_prefix(requests, true))
        return std::nullopt;
    for (const auto& grant : grants)
        if (grant) return std::nullopt;
    if (incumbent && (!owned(incumbent->worker, incumbent->claim) ||
        slots_[incumbent->claim.task().slot].state != State::Running)) return std::nullopt;
    batch_predecessor_ = incumbent;
    batch_size_ = requests.size();
    for (std::size_t i = 0; i < batch_size_; ++i) {
        const auto worker = requests[i].worker;
        const auto slot = pop(injection_);
        const InjectionGrant grant{worker, claim_popped(worker, slot)};
        slots_[slot].unspent_prefix = true;
        grants[i] = batch_grants_[i] = grant;
    }
    return InjectionBatch{incarnation_, ++batch_serial_};
}

bool ParallelWorkers::batch_matches(const InjectionBatch& batch) const {
    return !stopped_ && batch_pending() && batch.incarnation_ == incarnation_ && batch.serial_ == batch_serial_;
}

bool ParallelWorkers::batch_owns(const InjectionGrant& grant) const {
    if (!owned(grant.worker, grant.claim)) return false;
    const auto& slot = slots_[grant.claim.task().slot];
    return slot.unspent_prefix && slot.state == State::Running && slot.worker == grant.worker && slot.next == empty;
}

void ParallelWorkers::clear_batch() noexcept {
    for (auto i = batch_front_; i < batch_size_; ++i)
        batch_grants_[i].reset();
    batch_front_ = batch_size_ = 0;
    batch_predecessor_.reset();
}

bool ParallelWorkers::authorize_exact_injection_front(const InjectionBatch& batch, const InjectionGrant& grant) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    if (!batch_matches(batch) || batch_grants_[batch_front_] != grant || !batch_owns(grant) ||
        (batch_predecessor_ && owned(batch_predecessor_->worker, batch_predecessor_->claim))) return false;
    slots_[grant.claim.task().slot].unspent_prefix = false;
    batch_grants_[batch_front_++].reset();
    if (!batch_pending()) {
        clear_batch();
        ready_.notify_all();
    } else batch_predecessor_ = grant;
    return true;
}

bool ParallelWorkers::restore_exact_injection_suffix(const InjectionBatch& batch,
                                                      std::span<const InjectionGrant> suffix) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    if (!batch_matches(batch) || suffix.size() != batch_size_ - batch_front_ ||
        runnable_ > slots_.size() || suffix.size() > slots_.size() - runnable_) return false;
    for (std::size_t i = 0; i < suffix.size(); ++i)
        if (batch_grants_[batch_front_ + i] != suffix[i] || !batch_owns(suffix[i])) return false;

    // Intrusive, fixed slots: one locked publication, no callback or
    // allocation. Preserve pending injection work, including tail appends
    // by earlier authorized claims while the unspent suffix was fenced.
    for (std::size_t i = suffix.size(); i != 0; --i) {
        const auto& grant = suffix[i - 1];
        const auto index = grant.claim.task().slot;
        auto& slot = slots_[index];
        workers_[grant.worker].current = empty;
        slot.worker = empty;
        slot.operation = 0;
        slot.notified = slot.unspent_prefix = false;
        slot.state = State::Runnable;
        slot.next = injection_.head;
        injection_.head = index;
        if (injection_.tail == empty) injection_.tail = index;
        ++runnable_;
    }
    clear_batch();
    ready_.notify_all();
    return true;
}

std::optional<ParallelWorkers::Claim> ParallelWorkers::try_steal_claim(std::size_t index, std::size_t peer) {
    if (ownership_ != Ownership::StrictClaims)
        throw std::logic_error("strict steal on legacy parallel coordinator");
    std::lock_guard lock(mutex_);
    if (index >= workers_.size() || peer >= workers_.size()) throw std::out_of_range("parallel worker index");
    const auto& worker = workers_[index];
    if (worker.taking || worker.current != empty)
        throw std::logic_error("parallel worker already has a consumer");
    if (stopped_ || batch_pending() || index == peer || workers_[peer].local.head == empty) return std::nullopt;
    return claim_popped(index, pop(workers_[peer].local));
}

std::optional<ParallelWorkers::Claim> ParallelWorkers::take_owned(std::size_t index, bool block) {
    std::unique_lock lock(mutex_);
    if (index >= workers_.size()) throw std::out_of_range("parallel worker index");
    auto& worker = workers_[index];
    if (worker.taking || worker.current != empty)
        throw std::logic_error("parallel worker already has a consumer");
    worker.taking = true;
    struct ClearTaking {
        bool& taking;
        ~ClearTaking() { taking = false; }
    } clear{worker.taking};
    if (block) ready_.wait(lock, [&] { return stopped_ || (!batch_pending() && runnable_ != 0); });
    if (stopped_ || batch_pending() || runnable_ == 0) return std::nullopt;

    std::size_t slot;
    if (injection_.head != empty &&
        (worker.local.head == empty || worker.local_streak >= max_local_streak)) {
        slot = pop(injection_);
        worker.local_streak = 0;
    } else if (worker.local.head != empty) {
        slot = pop(worker.local);
        if (worker.local_streak < max_local_streak) ++worker.local_streak;
    } else {
        // A ready item exists. Neither injection nor the local queue has it.
        do {
            worker.victim = (worker.victim + 1) % workers_.size();
        } while (workers_[worker.victim].local.head == empty);
        slot = pop(workers_[worker.victim].local);
    }
    return claim_popped(index, slot);
}

ParallelWorkers::Claim ParallelWorkers::claim_popped(std::size_t index, std::size_t slot) {
    workers_[index].current = slot;
    slots_[slot].state = State::Running;
    slots_[slot].worker = index;
    if (slots_[slot].tenure == std::numeric_limits<std::uint64_t>::max()) std::terminate();
    return Claim{ticket(slot), ++slots_[slot].tenure};
}

bool ParallelWorkers::complete(std::size_t worker, Task task) {
    if (ownership_ != Ownership::LegacyTasks) return false;
    std::lock_guard lock(mutex_);
    return owned(worker, task) && complete_owned(worker, task);
}

bool ParallelWorkers::complete_claim(std::size_t worker, Claim claim) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    return owned(worker, claim) && !park_pins(claim) && (!slots_[claim.task_.slot].unspent_prefix || stopped_) &&
           complete_owned(worker, claim.task_);
}

bool ParallelWorkers::owns_claim(std::size_t worker, const Claim& claim) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    return owned(worker, claim);
}

bool ParallelWorkers::complete_owned(std::size_t worker, Task task) {
    const auto state = slots_[task.slot].state;
    if (state != State::Running && state != State::Parking) return false;
    workers_[worker].current = empty;
    release(task.slot);
    return true;
}

bool ParallelWorkers::yield_local(std::size_t worker, Claim claim) {
    return yield_claim(worker, claim, WaitQueue::Local);
}

bool ParallelWorkers::yield_global(std::size_t worker, Claim claim) {
    return yield_claim(worker, claim, WaitQueue::Injection);
}

ParallelWorkers::Queue& ParallelWorkers::ready_queue(std::size_t worker, WaitQueue queue) {
    return queue == WaitQueue::Injection ? injection_ : workers_[worker].local;
}

bool ParallelWorkers::yield_claim(std::size_t worker, Claim claim, WaitQueue queue) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    if (stopped_ || !owned(worker, claim) || park_pins(claim)) return false;
    auto& slot = slots_[claim.task_.slot];
    if (slot.state != State::Running || slot.unspent_prefix ||
        slot.tenure == std::numeric_limits<std::uint64_t>::max()) return false;
    workers_[worker].current = empty;
    slot.worker = empty;
    slot.operation = 0;
    slot.notified = false;
    push(ready_queue(worker, queue), claim.task_.slot);
    ready_.notify_one();
    return true;
}

bool ParallelWorkers::valid(ClaimWait wait) const {
    const auto task = wait.claim_.task_;
    return valid(task) && ticket(task.slot) == task && slots_[task.slot].tenure == wait.claim_.tenure_;
}

std::optional<std::uint64_t> ParallelWorkers::arm_wait_owned(std::size_t index, WaitQueue queue) {
    auto& slot = slots_[index];
    if (stopped_ || slot.state != State::Running || slot.unspent_prefix || serial_ == std::numeric_limits<std::uint64_t>::max() ||
        slot.tenure == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
    slot.state = State::Parking;
    slot.operation = ++serial_;
    slot.notified = false;
    slot.wait_queue = queue;
    return slot.operation;
}

bool ParallelWorkers::commit_park_owned(std::size_t worker, std::size_t index, std::uint64_t operation) {
    auto& slot = slots_[index];
    if (slot.state != State::Parking || slot.operation != operation) return false;
    workers_[worker].current = empty;
    if (stopped_) {
        release(index);
    } else if (slot.notified) {
        push(ready_queue(worker, slot.wait_queue), index);
        ready_.notify_one();
    } else {
        slot.state = State::Parked;
    }
    return true;
}

bool ParallelWorkers::notify_owned(std::size_t index, std::uint64_t operation) {
    if (stopped_) return false;
    auto& slot = slots_[index];
    if (slot.operation != operation || slot.notified ||
        (slot.state != State::Parking && slot.state != State::Parked)) return false;
    slot.notified = true;
    if (slot.state == State::Parked) {
        push(ready_queue(slot.worker, slot.wait_queue), index);
        ready_.notify_one();
    }
    return true;
}

std::optional<ParallelWorkers::Wait> ParallelWorkers::arm_wait(std::size_t worker, Task task) {
    if (ownership_ != Ownership::LegacyTasks) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (!owned(worker, task)) return std::nullopt;
    const auto operation = arm_wait_owned(task.slot, WaitQueue::Local);
    if (!operation) return std::nullopt;
    return Wait{task, *operation};
}

bool ParallelWorkers::commit_park(std::size_t worker, Wait wait) {
    if (ownership_ != Ownership::LegacyTasks) return false;
    std::lock_guard lock(mutex_);
    return owned(worker, wait.task) && commit_park_owned(worker, wait.task.slot, wait.operation);
}

bool ParallelWorkers::notify(Wait wait) {
    if (ownership_ != Ownership::LegacyTasks) return false;
    std::lock_guard lock(mutex_);
    return valid(wait.task) && notify_owned(wait.task.slot, wait.operation);
}

std::optional<ParallelWorkers::ClaimWait> ParallelWorkers::arm_claim_wait(std::size_t worker, Claim claim, WaitQueue queue) {
    if (ownership_ != Ownership::StrictClaims || (queue != WaitQueue::Local && queue != WaitQueue::Injection)) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (!owned(worker, claim) || park_pins(claim)) return std::nullopt;
    const auto operation = arm_wait_owned(claim.task_.slot, queue);
    if (!operation) return std::nullopt;
    return ClaimWait{claim, *operation};
}

bool ParallelWorkers::commit_claim_park(std::size_t worker, Claim claim, ClaimWait wait) {
    if (ownership_ != Ownership::StrictClaims || claim != wait.claim_) return false;
    std::lock_guard lock(mutex_);
    return owned(worker, claim) && !park_pins(claim) &&
           commit_park_owned(worker, claim.task_.slot, wait.operation_);
}

bool ParallelWorkers::park_pins(const Claim& claim) const noexcept {
    return reserved_park_ && reserved_park_->wait.claim_ == claim;
}

ParallelWorkers::ParkReservation::ParkReservation(ParkReservation&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}

ParallelWorkers::ParkReservation::~ParkReservation() {
    if (owner_ && !owner_->abort_reserved_park(false)) std::terminate();
}

std::optional<ParallelWorkers::ClaimWait> ParallelWorkers::ParkReservation::seal() noexcept {
    return owner_ ? owner_->seal_reserved_park() : std::nullopt;
}

ParallelWorkers::ParkPublication ParallelWorkers::ParkReservation::commit() noexcept {
    if (!owner_) return ParkPublication::Refused;
    const auto result = owner_->commit_reserved_park();
    if (result != ParkPublication::Refused) owner_ = nullptr;
    return result;
}

bool ParallelWorkers::ParkReservation::abort_before_suspend() noexcept {
    if (!owner_ || !owner_->abort_reserved_park(true)) return false;
    owner_ = nullptr;
    return true;
}

std::optional<ParallelWorkers::ParkReservation>
ParallelWorkers::reserve_claim_park(std::size_t worker, Claim claim, WaitQueue queue) {
    if (ownership_ != Ownership::StrictClaims || wake_thread_stamp != wake_authority_ ||
        (queue != WaitQueue::Local && queue != WaitQueue::Injection)) return {};
    std::lock_guard lock(mutex_);
    if (stopped_ || reserved_park_ || batch_pending() || !owned(worker, claim) ||
        serial_ == std::numeric_limits<std::uint64_t>::max() ||
        claim.tenure_ == std::numeric_limits<std::uint64_t>::max()) return {};
    const auto& slot = slots_[claim.task_.slot];
    if (slot.state != State::Running || slot.unspent_prefix) return {};
    // Never rewind the operation series, even when no token escaped. It
    // shares the same identity space as ordinary strict operations.
    reserved_park_ = ParkPlan{ClaimWait{claim, ++serial_}, worker, queue, slot.wait_queue,
                              slot.operation, slot.notified};
    return ParkReservation(*this);
}

std::optional<ParallelWorkers::ClaimWait> ParallelWorkers::seal_reserved_park() noexcept {
    if (wake_thread_stamp != wake_authority_) return {};
    std::lock_guard lock(mutex_);
    if (stopped_ || !reserved_park_ || reserved_park_->sealed) return {};
    auto& plan = *reserved_park_;
    const auto claim = plan.wait.claim_;
    auto& slot = slots_[claim.task_.slot];
    if (!owned(plan.worker, claim) || slot.state != State::Running || slot.unspent_prefix) std::terminate();
    slot.state = State::Parking;
    slot.operation = plan.wait.operation_;
    slot.notified = false;
    slot.wait_queue = plan.queue;
    plan.sealed = true;
    return plan.wait;
}

ParallelWorkers::ParkPublication ParallelWorkers::commit_reserved_park() noexcept {
    if (wake_thread_stamp != wake_authority_) return ParkPublication::Refused;
    std::lock_guard lock(mutex_);
    if (!reserved_park_ || !reserved_park_->sealed) return ParkPublication::Refused;
    const auto plan = *reserved_park_;
    const auto claim = plan.wait.claim_;
    const auto i = claim.task_.slot;
    if (!owned(plan.worker, claim)) std::terminate();
    const auto disposition = stopped_ ? ParkPublication::ReleasedByStop :
                             slots_[i].notified ? ParkPublication::Runnable : ParkPublication::Parked;
    // Stop cannot free Running/Parking slots. Once sealed the exact owner
    // can always relinquish; even a latched result is suppressed after stop.
    if (!commit_park_owned(plan.worker, i, plan.wait.operation_)) std::terminate();
    reserved_park_.reset();
    return disposition;
}

bool ParallelWorkers::abort_reserved_park(bool explicit_before_suspend) noexcept {
    if (wake_thread_stamp != wake_authority_) return false;
    std::lock_guard lock(mutex_);
    if (!reserved_park_) return false;
    const auto& plan = *reserved_park_;
    const auto claim = plan.wait.claim_;
    auto& slot = slots_[claim.task_.slot];
    if (!owned(plan.worker, claim)) std::terminate();
    if (plan.sealed) {
        if (slot.state != State::Parking || slot.operation != plan.wait.operation_) std::terminate();
        if (!explicit_before_suspend || slot.notified) return false;
        slot.state = State::Running;
        slot.operation = plan.prior_operation;
        slot.notified = plan.prior_notified;
        slot.wait_queue = plan.prior_queue;
    }
    reserved_park_.reset();
    return true;
}

bool ParallelWorkers::parked_wake_available(ClaimWait wait) const {
    if (stopped_ || !valid(wait) || reserved_wake_ == wait) return false;
    const auto& slot = slots_[wait.task().slot];
    return slot.state == State::Parked && slot.operation == wait.operation_ && !slot.notified;
}

bool ParallelWorkers::can_notify_parked_claim(ClaimWait wait) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    return parked_wake_available(wait);
}

bool ParallelWorkers::notify_claim(ClaimWait wait) {
    if (ownership_ != Ownership::StrictClaims) return false;
    std::lock_guard lock(mutex_);
    return reserved_wake_ != wait && valid(wait) && notify_owned(wait.task().slot, wait.operation_);
}

bool ParallelWorkers::cancel_claim_wait(ClaimWait wait) {
    return notify_claim(wait);
}

ParallelWorkers::WakeReservation::WakeReservation(WakeReservation&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}

ParallelWorkers::WakeReservation::~WakeReservation() {
    if (owner_ && !owner_->abort_reserved_wake(false)) std::terminate();
}

bool ParallelWorkers::WakeReservation::seal() noexcept {
    return owner_ && owner_->seal_reserved_wake();
}

ParallelWorkers::WakePublication ParallelWorkers::WakeReservation::publish() noexcept {
    if (!owner_) return WakePublication::Refused;
    const auto result = owner_->publish_reserved_wake();
    if (result != WakePublication::Refused) owner_ = nullptr;
    return result;
}

bool ParallelWorkers::WakeReservation::abort_before_effect() noexcept {
    if (!owner_ || !owner_->abort_reserved_wake(true)) return false;
    owner_ = nullptr;
    return true;
}

std::optional<ParallelWorkers::WakeReservation> ParallelWorkers::reserve_parked_wake(ClaimWait wait) {
    if (ownership_ != Ownership::StrictClaims || wake_thread_stamp != wake_authority_) return {};
    std::lock_guard lock(mutex_);
    if (reserved_wake_ || !parked_wake_available(wait)) return {};
    reserved_wake_ = wait;
    return WakeReservation(*this);
}

bool ParallelWorkers::seal_reserved_wake() noexcept {
    if (wake_thread_stamp != wake_authority_) return false;
    std::lock_guard lock(mutex_);
    if (!reserved_wake_ || wake_sealed_ || stopped_) return false;
    // Only the original authority can enter the sealed phase. From here
    // shutdown may suppress enqueue but cannot reclaim the protected slot.
    wake_sealed_ = true;
    return true;
}

ParallelWorkers::WakePublication ParallelWorkers::publish_reserved_wake() noexcept {
    if (wake_thread_stamp != wake_authority_) return WakePublication::Refused;
    std::lock_guard lock(mutex_);
    if (!reserved_wake_ || !wake_sealed_) return WakePublication::Refused;
    const auto wait = *reserved_wake_;
    const auto i = wait.task().slot;
    if (!valid(wait) || slots_[i].state != State::Parked || slots_[i].operation != wait.operation_)
        std::terminate();
    reserved_wake_.reset();
    wake_sealed_ = false;
    if (stopped_) {
        release(i);
        return WakePublication::SuppressedByStop;
    }
    if (!notify_owned(i, wait.operation_)) std::terminate();
    return WakePublication::Runnable;
}

bool ParallelWorkers::abort_reserved_wake(bool explicit_before_effect) noexcept {
    if (wake_thread_stamp != wake_authority_) return false;
    std::lock_guard lock(mutex_);
    if (!reserved_wake_ || (wake_sealed_ && !explicit_before_effect)) return false;
    if (stopped_ && wake_sealed_) release(reserved_wake_->task().slot);
    reserved_wake_.reset();
    wake_sealed_ = false;
    return true;
}

void ParallelWorkers::stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    clear_batch();
    injection_ = {};
    for (auto& worker : workers_) worker.local = {};
    const auto pinned = wake_sealed_ ? reserved_wake_->task().slot : empty;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (i != pinned && (slots_[i].state == State::Runnable || slots_[i].state == State::Parked)) release(i);
    }
    runnable_ = 0;
    ready_.notify_all();
}

} // namespace neura::nvm
