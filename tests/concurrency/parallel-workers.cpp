// Standalone native test until ParallelWorkers is linked into the NVM:
// c++ -std=c++20 -pthread -Isrc/nvm src/nvm/parallel_workers.cpp tests/concurrency/parallel-workers.cpp -o /tmp/neura-parallel-workers-test

#include "nvm/parallel_workers.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>

using neura::nvm::ParallelWorkers;

static_assert(!std::is_constructible_v<ParallelWorkers::InjectionBatch, std::uint64_t, std::uint64_t>);
namespace {
thread_local bool no_allocation = false;
struct NoAllocation {
    NoAllocation() { no_allocation = true; }
    ~NoAllocation() { no_allocation = false; }
};
}

void* operator new(std::size_t size) {
    if (no_allocation) std::abort();
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }

static_assert(!std::is_constructible_v<ParallelWorkers::Claim, ParallelWorkers::Task, std::uint64_t>,
              "Only the coordinator may mint an execution claim");
static_assert(!std::is_constructible_v<ParallelWorkers::ClaimWait, ParallelWorkers::Claim, std::uint64_t>,
              "Only the coordinator may mint a wait for a strict claim");

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << "line " << __LINE__ << ": " << #expr << '\n'; std::abort(); } \
} while (false)

void bounded_fifo_and_locality() {
    ParallelWorkers pool(1, 14);
    const auto root = pool.submit(0).value();
    CHECK(pool.take(0) == root);
    const auto a = pool.submit(1).value();
    const auto b = pool.submit(2).value();
    for (std::uint64_t i = 3; i != 14; ++i) CHECK(pool.submit_local(0, i));
    CHECK(!pool.submit(14));
    CHECK(pool.complete(0, root));
    unsigned local = 0;
    unsigned global = 0;
    for (unsigned i = 0; i != 13; ++i) {
        const auto task = pool.take(0).value();
        if (task == a || task == b) {
            CHECK(task == (global == 0 ? a : b));
            if (global == 0) CHECK(local <= 8);
            ++global;
        } else {
            CHECK(task.payload == 3 + local);
            ++local;
        }
        CHECK(pool.complete(0, task));
    }
    CHECK(global == 2 && local == 11);
    pool.stop();
    CHECK(!pool.take(0));
}

void wait_ownership_and_stale_tickets() {
    ParallelWorkers pool(2, 1);
    auto first = pool.submit(33).value();
    CHECK(pool.take(0) == first);
    auto pre = pool.arm_wait(0, first).value();
    CHECK(pool.notify(pre));
    CHECK(!pool.notify(pre));
    CHECK(!pool.complete(1, first));
    CHECK(!pool.submit(44));
    CHECK(pool.commit_park(0, pre));
    CHECK(pool.take(1) == first);
    auto post = pool.arm_wait(1, first).value();
    CHECK(!pool.notify(pre));
    CHECK(!pool.commit_park(1, pre));
    CHECK(pool.commit_park(1, post));
    CHECK(!pool.submit(44));
    CHECK(pool.notify(post));
    CHECK(!pool.notify(post));
    CHECK(pool.take(0) == first);
    CHECK(pool.complete(0, first));

    auto second = pool.submit(55).value();
    CHECK(second.slot == first.slot && second.generation != first.generation);
    CHECK(pool.take(1) == second);
    auto later = pool.arm_wait(1, second).value();
    CHECK(!pool.notify(pre) && !pool.notify(post) && !pool.complete(1, first));
    ParallelWorkers other(2, 1);
    const auto unrelated = other.submit(55).value();
    CHECK(other.take(1) == unrelated);
    CHECK(!pool.complete(1, unrelated));
    pool.stop();
    CHECK(!pool.notify(later));
    CHECK(pool.commit_park(1, later));
    CHECK(!pool.complete(1, second));
}

void early_wake_does_not_publish_owned_work() {
    ParallelWorkers pool(2, 3);
    const auto first = pool.submit(10).value();
    CHECK(pool.take(0) == first);
    const auto wait = pool.arm_wait(0, first).value();
    CHECK(pool.notify(wait));
    const auto second = pool.submit(20).value();
    CHECK(pool.take(1) == second);
    CHECK(pool.complete(1, second));
    CHECK(pool.commit_park(0, wait));
    CHECK(pool.take(1) == first);
    const auto never = pool.arm_wait(1, first).value();
    CHECK(pool.commit_park(1, never));
    CHECK(pool.submit(30));
    pool.stop();
    CHECK(!pool.notify(never));
    CHECK(!pool.take(0) && !pool.take(1));
}

void concurrent_wake_and_shutdown() {
    ParallelWorkers pool(2, 2);
    std::atomic<unsigned> completed = 0;
    std::latch wait_armed(1), worker_can_claim(1);
    auto first = pool.submit(3).value();
    auto task = pool.take(0).value();
    CHECK(task == first);
    auto parked = pool.arm_wait(0, task).value();
    std::thread worker([&] {
        wait_armed.count_down();
        worker_can_claim.wait();
        CHECK(pool.take(1) == first);
        CHECK(pool.complete(1, first));
        ++completed;
        // stop() is allowed to race with the final sleep transition.
        CHECK(!pool.take(1));
    });
    wait_armed.wait();
    std::thread notifier([&] {
        CHECK(pool.notify(parked));
        CHECK(!pool.notify(parked));
    });
    worker_can_claim.count_down();
    CHECK(pool.commit_park(0, parked));
    notifier.join();
    while (completed.load() != 1) std::this_thread::yield();
    pool.stop();
    pool.stop();
    worker.join();
    CHECK(completed == 1 && !pool.submit(100));
}

void reconstructed_coordinator_rejects_retired_tickets() {
    alignas(ParallelWorkers) std::byte storage[sizeof(ParallelWorkers)];
    auto* pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1);
    const auto old_task = pool->submit(17).value();
    CHECK(pool->take(0) == old_task);
    const auto old_wait = pool->arm_wait(0, old_task).value();
    pool->stop();
    CHECK(pool->complete(0, old_task));
    std::destroy_at(pool);

    pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1);
    const auto new_task = pool->submit(17).value();
    CHECK(pool->take(0) == new_task);
    const auto new_wait = pool->arm_wait(0, new_task).value();
    CHECK(old_task.slot == new_task.slot && old_task.generation == new_task.generation);
    CHECK(old_wait.operation == new_wait.operation);
    CHECK(!pool->notify(old_wait));
    CHECK(!pool->complete(0, old_task));
    CHECK(!pool->commit_park(0, old_wait));
    CHECK(pool->complete(0, new_task));
    std::destroy_at(pool);
}

void duplicate_waiting_consumers_are_rejected() {
    ParallelWorkers pool(1, 1);
    std::latch start(2), rejected(1);
    std::atomic<unsigned> successes = 0;
    const auto take = [&] {
        start.arrive_and_wait();
        try {
            CHECK(!pool.take(0));
            ++successes;
        } catch (const std::logic_error&) {
            rejected.count_down();
        }
    };
    std::thread a(take), b(take);
    // No work or stop before this latch: one caller is waiting and the other
    // must reject. The standalone test is executed with an external timeout.
    rejected.wait();
    pool.stop();
    a.join();
    b.join();
    CHECK(successes == 1);
}

void yielded_claims_never_authorize_an_old_owner() {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    const auto identity = pool.submit(314).value();
    bool untagged_take_rejected = false;
    try { pool.take(0); } catch (const std::logic_error&) { untagged_take_rejected = true; }
    CHECK(untagged_take_rejected);
    const auto first = pool.take_claim(0).value();
    CHECK(first.task() == identity);
    CHECK(!pool.complete(0, first.task()));
    CHECK(!pool.arm_wait(0, first.task()) && !pool.submit_local(0, 99));
    CHECK(!pool.commit_park(0, {first.task(), 1}) && !pool.notify({first.task(), 1}));
    CHECK(!pool.yield_local(1, first));
    CHECK(pool.yield_local(0, first));
    CHECK(!pool.submit(315));  // The same continuation still owns capacity.
    CHECK(!pool.complete_claim(0, first));
    const auto second = pool.take_claim(0).value();
    CHECK(second.task() == identity && second != first);
    CHECK(!pool.complete(0, first.task()) && !pool.arm_wait(0, second.task()));
    CHECK(!pool.complete_claim(0, first) && !pool.yield_local(0, first));
    CHECK(pool.yield_local(0, second));
    const auto stolen = pool.take_claim(1).value();
    CHECK(stolen.task() == identity && stolen != first && stolen != second);
    CHECK(!pool.complete_claim(1, second) && !pool.yield_local(1, second));
    CHECK(!pool.complete_claim(0, stolen));
    pool.stop();
    CHECK(!pool.yield_local(1, stolen));
    CHECK(pool.complete_claim(1, stolen));  // In-flight owner can release after stop.
    CHECK(!pool.take_claim(0) && !pool.take_claim(1));
}

void nonblocking_steal_obeys_current_tenure() {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    CHECK(!pool.try_take_claim(0) && !pool.try_take_claim(1));
    const auto task = pool.submit(44).value();
    const auto local = pool.try_take_claim(0).value();
    CHECK(local.task() == task && !pool.try_take_claim(1));
    CHECK(pool.yield_local(0, local));
    const auto stolen = pool.try_take_claim(1).value();
    CHECK(stolen.immediately_after(local) && stolen.task() == task);
    CHECK(!pool.complete_claim(0, local) && !pool.complete_claim(1, local));
    CHECK(!pool.try_take_claim(0) && pool.complete_claim(1, stolen));
    pool.stop();
    CHECK(!pool.try_take_claim(1));
}

void legacy_coordinator_never_admits_claim_ownership() {
    ParallelWorkers pool(1, 1, ParallelWorkers::Ownership::LegacyTasks);
    const auto identity = pool.submit(314).value();
    bool tagged_take_rejected = false;
    try { pool.take_claim(0); } catch (const std::logic_error&) { tagged_take_rejected = true; }
    CHECK(tagged_take_rejected && pool.take(0) == identity);
    ParallelWorkers strict(1, 1, ParallelWorkers::Ownership::StrictClaims);
    CHECK(strict.submit(314));
    const auto other = strict.take_claim(0).value();
    CHECK(!pool.complete_claim(0, other) && !pool.yield_local(0, other) && !pool.yield_global(0, other));
    CHECK(!pool.arm_claim_wait(0, other));
    const auto strict_wait = strict.arm_claim_wait(0, other).value();
    CHECK(!pool.notify_claim(strict_wait) && !pool.cancel_claim_wait(strict_wait));
    CHECK(!pool.commit_claim_park(0, other, strict_wait));
    CHECK(strict.complete_claim(0, other));
    strict.stop();
    const auto wait = pool.arm_wait(0, identity).value();
    CHECK(pool.notify(wait) && pool.commit_park(0, wait));
    CHECK(pool.take(0) == identity && pool.complete(0, identity));
    pool.stop();
}

void strict_wait_migration_owns_published_frames() {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    const auto task = pool.submit(10).value();
    const auto first = pool.take_claim(0).value();
    CHECK(!pool.arm_claim_wait(1, first));
    CHECK(!pool.arm_claim_wait(0, first, static_cast<ParallelWorkers::WaitQueue>(255)));
    const auto early = pool.arm_claim_wait(0, first).value();
    CHECK(early.task() == task && !pool.arm_claim_wait(0, first));
    CHECK(!pool.yield_local(0, first) && !pool.yield_global(0, first));
    CHECK(!pool.commit_claim_park(1, first, early));
    CHECK(pool.owns_claim(0, first) && !pool.try_take_claim(1));

    // Caller-owned payload, accessed only under the old/new claim's custody.
    // No explicit atomic publication on these values: the park transaction
    // serializes the caller's frame/root publication with the new worker.
    unsigned rooted_value = 17;
    unsigned effect_value = 0;
    std::latch signaled(1);
    std::thread producer([&] {
        effect_value = 9;
        CHECK(pool.notify_claim(early));
        CHECK(!pool.cancel_claim_wait(early));
        signaled.count_down();
    });
    signaled.wait();
    CHECK(!pool.try_steal_claim(1, 0));
    std::thread thief([&] {
        const auto next = pool.take_claim(1).value();
        CHECK(next.immediately_after(first) && next.task() == task);
        CHECK(rooted_value == 77 && effect_value == 9);
        CHECK(!pool.arm_claim_wait(1, first));
        CHECK(!pool.commit_claim_park(1, next, early) && !pool.notify_claim(early));
        const auto late = pool.arm_claim_wait(1, next).value();
        CHECK(late != early && !pool.commit_claim_park(1, first, late));
        CHECK(pool.commit_claim_park(1, next, late));
        CHECK(!pool.try_take_claim(0));
        CHECK(pool.cancel_claim_wait(late));
        CHECK(!pool.notify_claim(late) && !pool.cancel_claim_wait(late));
        const auto resumed = pool.take_claim(1).value();
        CHECK(resumed.immediately_after(next) && !pool.arm_claim_wait(1, next));
        CHECK(!pool.commit_claim_park(1, resumed, late) && !pool.notify_claim(late));
        CHECK(pool.complete_claim(1, resumed));
    });
    rooted_value = 77;
    CHECK(pool.commit_claim_park(0, first, early));
    producer.join();
    thief.join();
    CHECK(!pool.owns_claim(0, first) && !pool.try_take_claim(0));
    const auto reused = pool.submit(task.payload).value();
    CHECK(reused.slot == task.slot && reused.generation != task.generation);
    const auto new_claim = pool.take_claim(0).value();
    CHECK(new_claim.initial_tenure());
    auto wait = pool.arm_claim_wait(0, new_claim).value();
    CHECK(!pool.notify_claim(early) && !pool.commit_claim_park(0, new_claim, early));
    CHECK(pool.commit_claim_park(0, new_claim, wait));
    pool.stop();
    CHECK(!pool.notify_claim(wait) && !pool.cancel_claim_wait(wait) && !pool.try_take_claim(0));
}

void strict_cancel_park_and_notify_race() {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    const auto task = pool.submit(771).value();
    const auto owner = pool.take_claim(0).value();
    const auto wait = pool.arm_claim_wait(0, owner).value();
    std::barrier start(3);
    bool notified = false, cancelled = false;
    std::thread producer([&] {
        start.arrive_and_wait();
        notified = pool.notify_claim(wait);
    });
    std::thread canceller([&] {
        start.arrive_and_wait();
        cancelled = pool.cancel_claim_wait(wait);
    });
    start.arrive_and_wait();
    CHECK(pool.commit_claim_park(0, owner, wait));
    producer.join();
    canceller.join();
    CHECK(notified != cancelled);
    const auto stolen = pool.try_take_claim(1).value();
    CHECK(stolen.task() == task && stolen.immediately_after(owner));
    CHECK(!pool.try_take_claim(0) && !pool.notify_claim(wait));
    CHECK(pool.complete_claim(1, stolen));
    CHECK(!pool.try_take_claim(0));
}

void strict_stop_does_not_transfer_armed_custody() {
    ParallelWorkers pool(1, 1, ParallelWorkers::Ownership::StrictClaims);
    const auto task = pool.submit(6).value();
    const auto owner = pool.take_claim(0).value();
    const auto wait = pool.arm_claim_wait(0, owner).value();
    CHECK(pool.notify_claim(wait));
    pool.stop();
    pool.stop();
    CHECK(pool.owns_claim(0, owner));
    CHECK(!pool.notify_claim(wait) && !pool.cancel_claim_wait(wait));
    CHECK(!pool.arm_claim_wait(0, owner) && !pool.yield_global(0, owner));
    CHECK(!pool.submit(task.payload));
    CHECK(pool.commit_claim_park(0, owner, wait));
    CHECK(!pool.owns_claim(0, owner) && !pool.commit_claim_park(0, owner, wait));
    CHECK(!pool.try_take_claim(0));
}

void strict_stop_races_with_park_and_cancellation() {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    CHECK(pool.submit(4));
    const auto claim = pool.take_claim(0).value();
    const auto wait = pool.arm_claim_wait(0, claim).value();
    std::barrier start(3);
    std::thread stopper([&] {
        start.arrive_and_wait();
        pool.stop();
    });
    std::thread canceller([&] {
        start.arrive_and_wait();
        pool.cancel_claim_wait(wait);
    });
    start.arrive_and_wait();
    CHECK(pool.commit_claim_park(0, claim, wait));
    stopper.join();
    canceller.join();
    CHECK(!pool.owns_claim(0, claim));
    CHECK(!pool.notify_claim(wait) && !pool.cancel_claim_wait(wait));
    CHECK(!pool.try_take_claim(0) && !pool.try_take_claim(1));
    CHECK(!pool.submit(5));
}

void strict_reconstructed_coordinator_rejects_wait_aba() {
    alignas(ParallelWorkers) std::byte storage[sizeof(ParallelWorkers)];
    using Ownership = ParallelWorkers::Ownership;
    auto* pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1, Ownership::StrictClaims);
    const auto old_task = pool->submit(88).value();
    const auto old_claim = pool->take_claim(0).value();
    const auto old_wait = pool->arm_claim_wait(0, old_claim).value();
    CHECK(pool->complete_claim(0, old_claim));
    CHECK(!pool->notify_claim(old_wait));
    pool->stop();
    std::destroy_at(pool);
    pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1, Ownership::StrictClaims);
    const auto task = pool->submit(88).value();
    const auto claim = pool->take_claim(0).value();
    const auto wait = pool->arm_claim_wait(0, claim).value();
    CHECK(task.slot == old_task.slot && task.generation == old_task.generation &&
          task.incarnation != old_task.incarnation && claim.initial_tenure());
    CHECK(!pool->notify_claim(old_wait) && !pool->cancel_claim_wait(old_wait));
    CHECK(!pool->commit_claim_park(0, old_claim, old_wait) && !pool->commit_claim_park(0, claim, old_wait));
    CHECK(pool->commit_claim_park(0, claim, wait) && pool->notify_claim(wait));
    const auto resumed = pool->take_claim(0).value();
    CHECK(resumed.immediately_after(claim));
    CHECK(pool->complete_claim(0, resumed));
    pool->stop();
    std::destroy_at(pool);
}

void strict_injection_wait_and_yield_preserve_fifo() {
    ParallelWorkers pool(1, 4, ParallelWorkers::Ownership::StrictClaims);
    using WaitQueue = ParallelWorkers::WaitQueue;
    const auto a = pool.submit(1).value();
    const auto first = pool.take_claim(0).value();
    const auto b = pool.submit(2).value();
    const auto early = pool.arm_claim_wait(0, first, WaitQueue::Injection).value();
    CHECK(pool.notify_claim(early) && pool.commit_claim_park(0, first, early));
    const auto c = pool.submit(3).value();
    auto claim = pool.take_claim(0).value();
    CHECK(claim.task() == b && pool.complete_claim(0, claim));
    claim = pool.take_claim(0).value();
    CHECK(claim.task() == a && claim.immediately_after(first));
    CHECK(!pool.yield_global(0, first) && pool.yield_global(0, claim));
    claim = pool.take_claim(0).value();
    CHECK(claim.task() == c && pool.complete_claim(0, claim));
    claim = pool.take_claim(0).value();
    CHECK(claim.task() == a);
    const auto late = pool.arm_claim_wait(0, claim, WaitQueue::Injection).value();
    CHECK(pool.commit_claim_park(0, claim, late));
    const auto d = pool.submit(4).value();
    CHECK(pool.cancel_claim_wait(late));
    claim = pool.take_claim(0).value();
    CHECK(claim.task() == d && pool.complete_claim(0, claim));
    claim = pool.take_claim(0).value();
    CHECK(claim.task() == a && pool.complete_claim(0, claim));
    CHECK(!pool.try_take_claim(0));
}

void exact_injection_refusal_preserves_local_and_global_order() {
    using Ownership = ParallelWorkers::Ownership;
    ParallelWorkers pool(2, 4, Ownership::StrictClaims);
    const auto root = pool.submit(11).value();
    const auto original = pool.take_claim(0).value();
    CHECK(original.task() == root && pool.yield_local(0, original));

    const auto a = pool.submit(21).value();
    const auto b = pool.submit(22).value();
    auto wrong = a;
    ++wrong.payload;
    CHECK(!pool.try_take_exact_injection_claim(0, root)); // Local head, not injection.
    CHECK(!pool.try_take_exact_injection_claim(0, b));
    CHECK(!pool.try_take_exact_injection_claim(0, wrong));
    CHECK(!pool.try_take_exact_injection_claim(2, a));

    const auto local = pool.try_take_claim(0).value();
    CHECK(local.task() == root && local.immediately_after(original));
    CHECK(!pool.try_take_exact_injection_claim(0, a));
    CHECK(!pool.try_take_exact_injection_claim(1, b));
    const auto exact = pool.try_take_exact_injection_claim(1, a).value();
    CHECK(exact.task() == a && exact.initial_tenure());
    CHECK(!pool.try_take_exact_injection_claim(1, b));
    CHECK(pool.complete_claim(1, exact));
    CHECK(pool.yield_local(0, local));
    const auto stolen = pool.try_steal_claim(1, 0).value();
    CHECK(stolen.task() == root && stolen.immediately_after(local));
    CHECK(pool.complete_claim(1, stolen));
    const auto rest = pool.try_take_claim(0).value();
    CHECK(rest.task() == b && rest.initial_tenure());
    CHECK(pool.complete_claim(0, rest));
    CHECK(!pool.try_take_exact_injection_claim(0, b));

    // Exact acquisition is explicitly injection-only and must not consume a
    // local task even when the caller also has a ready local continuation.
    const auto x = pool.submit(31).value();
    const auto x_first = pool.take_claim(0).value();
    CHECK(pool.yield_local(0, x_first));
    const auto y = pool.submit(32).value();
    const auto y_first = pool.try_take_exact_injection_claim(0, y).value();
    CHECK(y_first.task() == y && y_first.initial_tenure() && pool.complete_claim(0, y_first));
    const auto x_next = pool.take_claim(0).value();
    CHECK(x_next.task() == x && x_next.immediately_after(x_first) && pool.complete_claim(0, x_next));
}

void exact_injection_rejects_aba_and_disabled_mode() {
    using Ownership = ParallelWorkers::Ownership;
    ParallelWorkers pool(1, 1, Ownership::StrictClaims);
    const auto old = pool.submit(8).value();
    const auto owner = pool.try_take_exact_injection_claim(0, old).value();
    CHECK(pool.complete_claim(0, owner));
    const auto fresh = pool.submit(8).value();
    CHECK(old.slot == fresh.slot && old.payload == fresh.payload && old.generation != fresh.generation);

    ParallelWorkers foreign(1, 1, Ownership::StrictClaims);
    const auto first_foreign = foreign.submit(8).value();
    const auto foreign_claim = foreign.try_take_exact_injection_claim(0, first_foreign).value();
    CHECK(foreign.complete_claim(0, foreign_claim));
    const auto foreign_now = foreign.submit(8).value();
    CHECK(foreign_now.slot == fresh.slot && foreign_now.generation == fresh.generation &&
          foreign_now.incarnation != fresh.incarnation);
    CHECK(!pool.try_take_exact_injection_claim(0, old));
    CHECK(!pool.try_take_exact_injection_claim(0, foreign_now));

    const auto live = pool.try_take_exact_injection_claim(0, fresh).value();
    CHECK(live.initial_tenure() && live.task() == fresh);
    CHECK(pool.yield_global(0, live));
    CHECK(!pool.try_take_exact_injection_claim(0, old));
    const auto reacquired = pool.try_take_exact_injection_claim(0, fresh).value();
    CHECK(reacquired.immediately_after(live));
    CHECK(pool.complete_claim(0, reacquired));

    ParallelWorkers legacy(1, 1, Ownership::LegacyTasks);
    const auto legacy_task = legacy.submit(8).value();
    CHECK(!legacy.try_take_exact_injection_claim(0, legacy_task));
    CHECK(legacy.take(0) == legacy_task && legacy.complete(0, legacy_task));
}

void exact_injection_two_workers_race_for_one_generation(bool stop) {
    ParallelWorkers pool(2, 1, ParallelWorkers::Ownership::StrictClaims);
    const auto expected = pool.submit(9).value();
    std::barrier start(3);
    std::atomic<unsigned> winners = 0;
    const auto compete = [&](std::size_t worker) {
        start.arrive_and_wait();
        if (const auto claim = pool.try_take_exact_injection_claim(worker, expected)) {
            CHECK(claim->initial_tenure() && claim->task() == expected);
            CHECK(!pool.try_take_exact_injection_claim(worker, expected));
            CHECK(++winners == 1);
            CHECK(pool.owns_claim(worker, *claim));
            CHECK(pool.complete_claim(worker, *claim)); // Stop must not steal live custody.
        }
    };
    std::thread a(compete, 0), b(compete, 1);
    start.arrive_and_wait();
    if (stop) pool.stop();
    a.join();
    b.join();
    if (!stop) CHECK(winners == 1);
    else CHECK(!pool.submit(9));
    CHECK(!pool.try_take_exact_injection_claim(0, expected));
    CHECK(!pool.try_take_exact_injection_claim(1, expected));
    CHECK(!pool.try_take_claim(0) && !pool.try_take_claim(1));
}

void exact_injection_prefix_conserves_queue_and_tenures() {
    using Request = ParallelWorkers::InjectionRequest;
    using Claim = std::optional<ParallelWorkers::Claim>;
    ParallelWorkers pool(4, 7, ParallelWorkers::Ownership::StrictClaims);
    const auto occupied = pool.submit(10).value();
    const auto holder = pool.try_take_exact_injection_claim(3, occupied).value();
    const auto a = pool.submit(11).value(), b = pool.submit(12).value(), c = pool.submit(13).value();
    const auto d = pool.submit(14).value(), tail = pool.submit(15).value();
    const std::array requests{Request{2, a, {}}, Request{0, b, {}}, Request{1, c, {}}, Request{3, d, {}}};
    std::array<Claim, 4> outputs{};
    auto broken = requests;
    ++broken.back().task.payload;
    auto all_empty = [&] { for (const auto& claim : outputs) CHECK(!claim); };
    CHECK(!pool.try_take_exact_injection_prefix(broken, outputs)); // Final identity wrong.
    all_empty();
    CHECK(!pool.try_take_exact_injection_prefix(requests, outputs)); // Final worker already owns a task.
    all_empty();
    CHECK(pool.owns_claim(3, holder) && pool.complete_claim(3, holder));
    broken = requests;
    broken.back().worker = broken.front().worker;
    CHECK(!pool.try_take_exact_injection_prefix(broken, outputs)); // Duplicate physical assignment.
    all_empty();
    broken = requests;
    broken.back().task = c;
    CHECK(!pool.try_take_exact_injection_prefix(broken, outputs)); // Duplicate logical identity.
    all_empty();
    ParallelWorkers foreign(1, 1, ParallelWorkers::Ownership::StrictClaims);
    broken = requests;
    broken.back().task = foreign.submit(d.payload).value();
    CHECK(!pool.try_take_exact_injection_prefix(broken, outputs));
    CHECK(!pool.try_take_exact_injection_prefix(requests, std::span(outputs).first(3)));
    CHECK(!pool.try_take_exact_injection_prefix({}, {}));
    all_empty();
    outputs.back() = holder; // Even a non-empty caller receipt must survive refusal unchanged.
    CHECK(!pool.try_take_exact_injection_prefix(requests, outputs));
    CHECK(outputs.back() == holder && !outputs.front());
    outputs.back().reset();
    CHECK(pool.try_take_exact_injection_prefix(requests, outputs));
    std::barrier all_live(5);
    std::array<std::thread::id, 4> workers;
    std::optional<ParallelWorkers::ClaimWait> wait;
    std::array<std::jthread, 4> workload;
    for (unsigned i = 0; i < workload.size(); ++i) {
        CHECK(outputs[i] && outputs[i]->initial_tenure() && outputs[i]->task() == requests[i].task);
        workload[i] = std::jthread([&, i] {
            const auto& claim = *outputs[i];
            const auto worker = requests[i].worker;
            workers[i] = std::this_thread::get_id();
            CHECK(pool.owns_claim(worker, claim));
            all_live.arrive_and_wait();
            if (i == 0) {
                wait = pool.arm_claim_wait(worker, claim, ParallelWorkers::WaitQueue::Injection);
                CHECK(wait && pool.commit_claim_park(worker, claim, *wait));
            } else if (i == 1) CHECK(pool.yield_global(worker, claim));
            else CHECK(pool.complete_claim(worker, claim));
        });
    }
    all_live.arrive_and_wait();
    for (unsigned i = 0; i < workers.size(); ++i) {
        CHECK(workers[i] != std::this_thread::get_id());
        for (unsigned j = 0; j < i; ++j) CHECK(workers[i] != workers[j]);
    }
    for (auto& worker : workload) worker.join();
    CHECK(wait && pool.cancel_claim_wait(*wait) && !pool.notify_claim(*wait));
    const std::array resumed{Request{3, tail, {}}, Request{0, b, outputs[1]}, Request{1, a, outputs[0]}};
    std::array<Claim, 3> fresh{};
    auto wrong_tenure = resumed;
    wrong_tenure.back().previous.reset(); // Same Task, wrong expectation of an initial tenure.
    CHECK(!pool.try_take_exact_injection_prefix(wrong_tenure, fresh));
    CHECK(!fresh[0] && !fresh[1] && !fresh[2]);
    CHECK(pool.try_take_exact_injection_prefix(resumed, fresh));
    CHECK(fresh[0]->initial_tenure() && fresh[1]->immediately_after(*outputs[1]) && fresh[2]->immediately_after(*outputs[0]));
    CHECK(!pool.owns_claim(0, *outputs[1]) && !pool.complete_claim(0, *outputs[1]));
    CHECK(!pool.cancel_claim_wait(*wait));
    CHECK(pool.yield_global(0, *fresh[1]));
    CHECK(pool.complete_claim(3, *fresh[0]) && pool.complete_claim(1, *fresh[2]));
    const std::array expected{Request{0, b, outputs[1]}}; // Full Task unchanged; prior tenure now two old.
    std::array<Claim, 1> one{};
    CHECK(!pool.try_take_exact_injection_prefix(expected, one) && !one[0]);
    const std::array retry{Request{0, b, fresh[1]}};
    CHECK(pool.try_take_exact_injection_prefix(retry, one) && one[0]->immediately_after(*fresh[1]));
    CHECK(pool.complete_claim(0, *one[0]) && !pool.try_take_claim(0));
    pool.stop();
    CHECK(!pool.try_take_exact_injection_prefix(retry, one));
}

void exact_injection_prefix_competes_atomically(bool stop) {
    using Request = ParallelWorkers::InjectionRequest;
    using Claim = std::optional<ParallelWorkers::Claim>;
    ParallelWorkers pool(4, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto a = pool.submit(91).value(), b = pool.submit(92).value();
    std::barrier start(3);
    std::atomic<unsigned> winners = 0;
    const auto compete = [&](unsigned worker) {
        const std::array requests{Request{worker, a, {}}, Request{worker + 1, b, {}}};
        std::array<Claim, 2> outputs;
        start.arrive_and_wait();
        if (!pool.try_take_exact_injection_prefix(requests, outputs)) {
            CHECK(!outputs[0] && !outputs[1]);
            return;
        }
        CHECK(++winners == 1 && outputs[0]->initial_tenure() && outputs[1]->initial_tenure());
        CHECK(pool.owns_claim(worker, *outputs[0]) && pool.owns_claim(worker + 1, *outputs[1]));
        CHECK(pool.complete_claim(worker, *outputs[0]) && pool.complete_claim(worker + 1, *outputs[1]));
    };
    std::jthread a_thread(compete, 0), b_thread(compete, 2);
    start.arrive_and_wait();
    if (stop) pool.stop();
    a_thread.join();
    b_thread.join();
    CHECK(stop || winners == 1);
    for (unsigned i = 0; i < 4; ++i) CHECK(!pool.try_take_claim(i));
}

void reversible_prefix_exact_fifo(bool append_incumbent, bool commit_first) {
    using Request = ParallelWorkers::InjectionRequest;
    using Grant = ParallelWorkers::InjectionGrant;
    ParallelWorkers pool(4, 5, ParallelWorkers::Ownership::StrictClaims);
    const auto a = pool.submit(100).value();
    const auto a_claim = pool.take_claim(0).value();
    const auto b = pool.submit(101).value();
    const auto old_b = pool.take_claim(1).value();
    const auto wait = pool.arm_claim_wait(1, old_b, ParallelWorkers::WaitQueue::Injection).value();
    CHECK(pool.commit_claim_park(1, old_b, wait) && pool.notify_claim(wait));
    const auto c = pool.submit(102).value();
    const auto r = pool.submit(103).value();
    const std::array requests{Request{1, b, old_b}, Request{2, c, {}}};
    std::array<std::optional<Grant>, 2> granted{};
    auto wrong = requests;
    ++wrong.back().task.payload;
    CHECK(!pool.reserve_exact_injection_prefix(wrong, granted) && !granted[0] && !granted[1]);
    wrong = requests;
    wrong.back().worker = 0; // Occupied last lane.
    CHECK(!pool.reserve_exact_injection_prefix(wrong, granted) && !granted[0] && !granted[1]);
    const Grant incumbent{0, a_claim};
    CHECK(!pool.reserve_exact_injection_prefix(requests, granted, Grant{3, a_claim}));
    const auto batch = [&] {
        NoAllocation guard;
        return pool.reserve_exact_injection_prefix(requests, granted, incumbent).value();
    }();
    const std::array all{*granted[0], *granted[1]};
    CHECK(all[0].claim.immediately_after(old_b) && all[1].claim.initial_tenure());
    CHECK(!pool.notify_claim(wait) && !pool.cancel_claim_wait(wait));
    CHECK(!pool.try_take_claim(3) && !pool.try_take_exact_injection_claim(3, r) && !pool.try_steal_claim(3, 0));
    CHECK(pool.owns_claim(1, all[0].claim) && !pool.yield_global(1, all[0].claim) &&
          !pool.complete_claim(1, all[0].claim) && !pool.arm_claim_wait(1, all[0].claim));
    CHECK(!pool.authorize_exact_injection_front(batch, all[1]));
    CHECK(!pool.authorize_exact_injection_front(batch, all[0])); // Incumbent still owns A.
    auto corrupt = all;
    ++corrupt.back().worker;
    CHECK(!pool.restore_exact_injection_suffix(batch, corrupt)); // Wrong last lane, neither lost.
    CHECK(!pool.restore_exact_injection_suffix(batch, std::span(all).last(1)));
    CHECK(pool.owns_claim(1, all[0].claim) && pool.owns_claim(2, all[1].claim));
    const auto tail = pool.submit(104).value(); // Fill remaining capacity during batch.
    CHECK(!pool.submit(105));
    if (append_incumbent) CHECK(pool.yield_global(0, a_claim)); // A commits and appends.
    if (commit_first) {
        CHECK(pool.authorize_exact_injection_front(batch, all[0]));
        CHECK(!pool.authorize_exact_injection_front(batch, all[0]));
        CHECK(!pool.authorize_exact_injection_front(batch, all[1])); // B still owns its turn.
        CHECK(pool.yield_global(1, all[0].claim)); // B commits and appends.
        CHECK(!pool.restore_exact_injection_suffix(batch, all));
    }
    const auto suffix = std::span(all).subspan(commit_first);
    { NoAllocation guard; CHECK(pool.restore_exact_injection_suffix(batch, suffix)); }
    CHECK(!pool.restore_exact_injection_suffix(batch, suffix));
    CHECK(!pool.submit(105));
    CHECK(!pool.owns_claim(2, all[1].claim) && !pool.complete_claim(2, all[1].claim));
    const auto take = [&](std::size_t worker, ParallelWorkers::Task task,
                          std::optional<ParallelWorkers::Claim> previous = {}) {
        const std::array request{Request{worker, task, previous}};
        std::array<std::optional<ParallelWorkers::Claim>, 1> next{};
        CHECK(pool.try_take_exact_injection_prefix(request, next));
        CHECK(next[0]->task() == task);
        if (previous) CHECK(next[0]->immediately_after(*previous));
        return *next[0];
    };
    if (!commit_first) {
        const auto resumed_b = take(1, b, all[0].claim);
        CHECK(!pool.complete_claim(1, all[0].claim) && !pool.cancel_claim_wait(wait));
        CHECK(pool.complete_claim(1, resumed_b));
    }
    const auto resumed_c = take(2, c, all[1].claim);
    CHECK(!pool.yield_global(2, all[1].claim) && pool.complete_claim(2, resumed_c));
    CHECK(pool.complete_claim(3, take(3, r)));
    CHECK(pool.complete_claim(3, take(3, tail)));
    if (append_incumbent) CHECK(pool.complete_claim(0, take(0, a, a_claim)));
    else CHECK(pool.complete_claim(0, a_claim));
    if (commit_first) CHECK(pool.complete_claim(1, take(1, b, all[0].claim)));
    CHECK(!pool.try_take_claim(0));
}

void reversible_prefix_blocks_competition(bool stop) {
    using Request = ParallelWorkers::InjectionRequest;
    using Grant = ParallelWorkers::InjectionGrant;
    ParallelWorkers pool(4, 3, ParallelWorkers::Ownership::StrictClaims);
    const auto a = pool.submit(201).value(), b = pool.submit(202).value();
    CHECK(pool.submit(203)); // A competing take must not steal this tail.
    const std::array requests{Request{0, a, {}}, Request{1, b, {}}};
    std::array<std::optional<Grant>, 2> granted{};
    const auto batch = pool.reserve_exact_injection_prefix(requests, granted).value();
    const std::array all{*granted[0], *granted[1]};
    std::barrier start(3);
    std::latch rejected(1);
    std::atomic<unsigned> winners = 0;
    const auto take = [&] {
        start.arrive_and_wait();
        std::optional<ParallelWorkers::Claim> claim;
        try { claim = pool.take_claim(2); }
        catch (const std::logic_error&) { rejected.count_down(); return; }
        CHECK(++winners == 1);
        if (stop) CHECK(!claim);
        else CHECK(claim && claim->task() == a && claim->immediately_after(all[0].claim) &&
                   pool.complete_claim(2, *claim));
    };
    std::jthread contender(take), other(take);
    start.arrive_and_wait();
    rejected.wait(); // Real blocked competing take although an injection tail exists.
    if (stop) pool.stop();
    else CHECK(pool.restore_exact_injection_suffix(batch, all));
    contender.join();
    other.join();
    CHECK(winners == 1);
}

void reversible_prefix_native_custody() {
    using Request = ParallelWorkers::InjectionRequest;
    using Grant = ParallelWorkers::InjectionGrant;
    ParallelWorkers pool(3, 3, ParallelWorkers::Ownership::StrictClaims);
    const auto a = pool.submit(401).value(), b = pool.submit(402).value(), c = pool.submit(403).value();
    const std::array requests{Request{0, a, {}}, Request{1, b, {}}, Request{2, c, {}}};
    std::array<std::optional<Grant>, 3> granted{};
    const auto batch = pool.reserve_exact_injection_prefix(requests, granted).value();
    const std::array exact{*granted[0], *granted[1], *granted[2]};
    const std::array frame_words{15U, 22U, 33U}; // Tenure owners read only.
    std::array<unsigned, 3> results{};
    std::array<std::thread::id, 3> owners{};
    std::barrier live(4), drained(4);
    std::array<std::jthread, 3> workers;
    for (std::size_t i = 0; i < workers.size(); ++i)
        workers[i] = std::jthread([&, i] {
            CHECK(pool.owns_claim(i, exact[i].claim));
            owners[i] = std::this_thread::get_id();
            const auto v = frame_words[i];
            live.arrive_and_wait();
            results[i] = v * v;
            drained.arrive_and_wait();
        });
    live.arrive_and_wait();
    for (std::size_t i = 0; i < owners.size(); ++i) {
        CHECK(owners[i] != std::this_thread::get_id());
        CHECK(pool.owns_claim(i, exact[i].claim));
        for (std::size_t j = 0; j < i; ++j) CHECK(owners[i] != owners[j]);
    }
    drained.arrive_and_wait();
    for (auto& worker : workers) worker.join();
    CHECK((results == std::array{225U, 484U, 1089U}));
    { NoAllocation guard; CHECK(pool.authorize_exact_injection_front(batch, exact[0])); }
    CHECK(pool.yield_global(0, exact[0].claim));
    CHECK(pool.restore_exact_injection_suffix(batch, std::span(exact).last(2)));
    for (const auto i : {1U, 2U, 0U}) {
        const auto claim = pool.take_claim(i).value();
        CHECK(claim.immediately_after(exact[i].claim) && pool.complete_claim(i, claim));
    }
    pool.stop();
}

void reversible_prefix_stop_race() {
    using Request = ParallelWorkers::InjectionRequest;
    using Grant = ParallelWorkers::InjectionGrant;
    ParallelWorkers pool(2, 2, ParallelWorkers::Ownership::StrictClaims);
    const auto a = pool.submit(211).value(), b = pool.submit(212).value();
    const std::array requests{Request{0, a, {}}, Request{1, b, {}}};
    std::array<std::optional<Grant>, 2> granted{};
    const auto batch = pool.reserve_exact_injection_prefix(requests, granted).value();
    const std::array all{*granted[0], *granted[1]};
    std::barrier start(2);
    bool restored = false;
    std::jthread actor([&] { start.arrive_and_wait(); restored = pool.restore_exact_injection_suffix(batch, all); });
    start.arrive_and_wait();
    pool.stop();
    actor.join();
    CHECK(!pool.authorize_exact_injection_front(batch, all[0]) && !pool.restore_exact_injection_suffix(batch, all));
    CHECK(pool.complete_claim(0, all[0].claim) == !restored);
    CHECK(pool.complete_claim(1, all[1].claim) == !restored);
    CHECK(!pool.try_take_claim(0) && !pool.try_take_claim(1));
}

void reversible_prefix_receipt_aba() {
    using Request = ParallelWorkers::InjectionRequest;
    using Grant = ParallelWorkers::InjectionGrant;
    alignas(ParallelWorkers) std::byte storage[sizeof(ParallelWorkers)];
    auto* pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1,
                                   ParallelWorkers::Ownership::StrictClaims);
    const std::array first{Request{0, pool->submit(301).value(), {}}};
    std::array<std::optional<Grant>, 1> granted{};
    const auto old = pool->reserve_exact_injection_prefix(first, granted).value();
    pool->stop();
    CHECK(pool->complete_claim(0, granted[0]->claim));
    std::destroy_at(pool);
    pool = std::construct_at(reinterpret_cast<ParallelWorkers*>(storage), 1, 1,
                             ParallelWorkers::Ownership::StrictClaims);
    const std::array requests{Request{0, pool->submit(301).value(), {}}};
    granted[0].reset();
    const auto batch = pool->reserve_exact_injection_prefix(requests, granted).value();
    const std::array exact{*granted[0]};
    CHECK(!pool->restore_exact_injection_suffix(old, exact) && !pool->authorize_exact_injection_front(old, exact[0]));
    CHECK(pool->restore_exact_injection_suffix(batch, exact));
    const std::array again{Request{0, requests[0].task, exact[0].claim}};
    granted[0].reset();
    const auto newer = pool->reserve_exact_injection_prefix(again, granted).value();
    const std::array fresh{*granted[0]};
    CHECK(!pool->restore_exact_injection_suffix(batch, fresh) && !pool->authorize_exact_injection_front(batch, fresh[0]));
    CHECK(!pool->restore_exact_injection_suffix(newer, exact));
    CHECK(pool->authorize_exact_injection_front(newer, fresh[0]) && pool->complete_claim(0, fresh[0].claim));
    pool->stop();
    std::destroy_at(pool);
}

static_assert(!std::is_copy_constructible_v<ParallelWorkers::WakeReservation>);
static_assert(std::is_nothrow_move_constructible_v<ParallelWorkers::WakeReservation>);

void wake_reservation_lifetime_and_visibility() {
    using Pool = ParallelWorkers;
    using Published = Pool::WakePublication;
    Pool pool(2, 4, Pool::Ownership::StrictClaims);
    const auto expected = pool.submit(601).value();
    const auto original = pool.take_claim(0).value();
    const auto parked = pool.arm_claim_wait(0, original, Pool::WaitQueue::Injection).value();
    CHECK(!pool.reserve_parked_wake(parked)); // cannot reserve while Parking
    CHECK(pool.commit_claim_park(0, original, parked));
    Pool foreign(1, 1, Pool::Ownership::StrictClaims);
    CHECK(!foreign.reserve_parked_wake(parked));
    {
        NoAllocation fence;
        auto open = pool.reserve_parked_wake(parked).value();
        CHECK(open.publish() == Published::Refused);
        CHECK(!pool.reserve_parked_wake(parked) && !pool.can_notify_parked_claim(parked));
        CHECK(!pool.notify_claim(parked) && !pool.cancel_claim_wait(parked));
        // Open destructor revokes without publishing.
    }
    CHECK(pool.can_notify_parked_claim(parked) && !pool.try_take_claim(1));
    {
        NoAllocation fence;
        auto revoked = pool.reserve_parked_wake(parked).value();
        CHECK(revoked.seal() && !revoked.seal());
        CHECK(revoked.abort_before_effect() && !revoked.abort_before_effect());
    }
    CHECK(pool.can_notify_parked_claim(parked) && !pool.try_take_claim(1));

    const auto ahead = pool.submit(602).value();
    auto original_permit = pool.reserve_parked_wake(parked).value();
    auto permit = std::move(original_permit);
    CHECK(!original_permit.seal() && original_permit.publish() == Published::Refused);
    std::thread competitor([&] {
        CHECK(!pool.reserve_parked_wake(parked));
        CHECK(!permit.seal() && permit.publish() == Published::Refused && !permit.abort_before_effect());
        CHECK(!pool.notify_claim(parked) && !pool.cancel_claim_wait(parked));
        const auto other = pool.try_take_claim(1).value();
        CHECK(other.task() == ahead && pool.complete_claim(1, other));
    });
    competitor.join();
    CHECK(permit.seal());
    int authoritative_payload = 0;
    std::latch taking(1);
    std::thread receiver([&] {
        taking.count_down();
        const auto active = pool.take_claim(1).value();
        CHECK(active.task() == expected && active.immediately_after(original));
        CHECK(authoritative_payload == 734);
        const auto newer_wait = pool.arm_claim_wait(1, active, Pool::WaitQueue::Injection).value();
        CHECK(!pool.notify_claim(parked) && !pool.cancel_claim_wait(parked));
        // Old notify-before-park behavior remains supported for a new wait.
        CHECK(pool.notify_claim(newer_wait));
        CHECK(pool.commit_claim_park(1, active, newer_wait));
    });
    taking.wait();
    CHECK(!pool.notify_claim(parked) && !pool.cancel_claim_wait(parked));
    authoritative_payload = 734;
    {
        NoAllocation fence;
        CHECK(permit.publish() == Published::Runnable && permit.publish() == Published::Refused);
    }
    receiver.join();
    CHECK(!pool.reserve_parked_wake(parked));
    const auto last = pool.take_claim(0).value();
    CHECK(last.task() == expected && pool.complete_claim(0, last));
    pool.stop();
}

void wake_reservation_stop(bool seal_first, bool abort_after_seal) {
    using Pool = ParallelWorkers;
    using Published = Pool::WakePublication;
    Pool pool(1, 1, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(631));
    const auto original = pool.take_claim(0).value();
    const auto parked = pool.arm_claim_wait(0, original).value();
    CHECK(pool.commit_claim_park(0, original, parked));
    auto permit = pool.reserve_parked_wake(parked).value();
    if (seal_first) CHECK(permit.seal());
    std::thread stop([&] {
        pool.stop();
        pool.stop();
        CHECK(!pool.notify_claim(parked) && !pool.cancel_claim_wait(parked));
    });
    stop.join();
    CHECK(!pool.try_take_claim(0) && !pool.submit(632));
    NoAllocation fence;
    if (seal_first && !abort_after_seal) {
        // Suppression requires that stop retained the exact Parked slot and
        // that the authority can settle without a fallible late notification.
        CHECK(permit.publish() == Published::SuppressedByStop);
    } else {
        CHECK(!permit.seal());
        if (!seal_first) CHECK(permit.publish() == Published::Refused);
        CHECK(permit.abort_before_effect());
    }
    CHECK(permit.publish() == Published::Refused);
}

void wake_reservation_contends_with_stop_and_notifier() {
    using Pool = ParallelWorkers;
    using Published = Pool::WakePublication;
    Pool pool(1, 1, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(651));
    const auto original = pool.take_claim(0).value();
    const auto parked = pool.arm_claim_wait(0, original).value();
    CHECK(pool.commit_claim_park(0, original, parked));
    auto permit = pool.reserve_parked_wake(parked).value();
    std::barrier start(3);
    std::thread competing([&] {
        start.arrive_and_wait();
        CHECK(!pool.cancel_claim_wait(parked));
    });
    std::thread stopping([&] {
        start.arrive_and_wait();
        pool.stop();
    });
    start.arrive_and_wait();
    const bool sealed = permit.seal();
    competing.join();
    stopping.join();
    if (sealed) CHECK(permit.publish() == Published::SuppressedByStop);
    else CHECK(permit.abort_before_effect());
    CHECK(!pool.notify_claim(parked) && !pool.try_take_claim(0));
}

static_assert(!std::is_copy_constructible_v<ParallelWorkers::ParkReservation>);
static_assert(std::is_nothrow_move_constructible_v<ParallelWorkers::ParkReservation>);

void park_permit_capacity_and_abort() {
    using Pool = ParallelWorkers;
    using Published = Pool::ParkPublication;
    Pool pool(2, 3, Pool::Ownership::StrictClaims);
    const auto expected = pool.submit(701).value();
    const auto other = pool.submit(702).value();
    const auto claim = pool.take_claim(0).value();
    const auto peer = pool.take_claim(1).value();
    const auto tail = pool.submit(703).value();
    CHECK(!pool.submit(704));
    Pool foreign(1, 1, Pool::Ownership::StrictClaims);
    CHECK(!foreign.reserve_claim_park(0, claim) && !pool.reserve_claim_park(1, claim));
    {
        NoAllocation check_no_growth;
        auto open = pool.reserve_claim_park(0, claim).value();
        CHECK(!pool.reserve_claim_park(0, claim) && !pool.reserve_claim_park(1, peer));
        CHECK(open.commit() == Published::Refused && pool.owns_claim(0, claim));
        CHECK(!pool.yield_global(0, claim) && !pool.complete_claim(0, claim) && !pool.arm_claim_wait(0, claim));
        CHECK(!pool.submit(704));
        // Open destructor revokes; no runnable publication.
    }
    CHECK(pool.owns_claim(0, claim) && pool.owns_claim(1, peer));
    CHECK(pool.complete_claim(1, peer));
    std::optional<Pool::ClaimWait> retired;
    {
        NoAllocation check_no_growth;
        auto open = pool.reserve_claim_park(0, claim).value();
        auto permit = std::move(open);
        CHECK(!open.seal() && open.commit() == Published::Refused && !open.abort_before_suspend());
        retired = permit.seal();
        CHECK(retired && !permit.seal());
        CHECK(!pool.commit_claim_park(0, claim, *retired)); // Generic commit must not steal the permit.
        CHECK(!pool.complete_claim(0, claim));
        CHECK(permit.abort_before_suspend() && !permit.abort_before_suspend());
        CHECK(!pool.notify_claim(*retired) && !pool.cancel_claim_wait(*retired));
    }
    // The same exact worker still owns its original continuation after
    // rollback, and the unrelated prior FIFO entry is unchanged.
    CHECK(pool.owns_claim(0, claim) && peer.task() == other);
    const auto prior = pool.try_take_exact_injection_claim(1, tail).value();
    CHECK(pool.complete_claim(1, prior));
    const auto second = pool.reserve_claim_park(0, claim).value().abort_before_suspend();
    CHECK(second);
    auto next = pool.reserve_claim_park(0, claim).value();
    const auto fresh_wait = next.seal().value();
    CHECK(fresh_wait != *retired && !pool.notify_claim(*retired));
    CHECK(next.commit() == Published::Parked && next.commit() == Published::Refused);
    CHECK(pool.can_notify_parked_claim(fresh_wait) && pool.notify_claim(fresh_wait));
    CHECK(!pool.cancel_claim_wait(fresh_wait));
    const auto resumed = pool.take_claim(1).value();
    CHECK(resumed.task() == expected && resumed.immediately_after(claim));
    CHECK(!pool.notify_claim(fresh_wait) && !pool.reserve_claim_park(0, claim));
    CHECK(pool.complete_claim(1, resumed));
    pool.stop();
}

void park_permit_excludes_unspent_prefix() {
    using Pool = ParallelWorkers;
    Pool pool(2, 2, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(711));
    const auto incumbent = pool.take_claim(0).value();
    const std::array requests{Pool::InjectionRequest{1, pool.submit(712).value(), {}}};
    std::array<std::optional<Pool::InjectionGrant>, 1> grants{};
    auto open = pool.reserve_claim_park(0, incumbent).value();
    CHECK(!pool.reserve_exact_injection_prefix(requests, grants, Pool::InjectionGrant{0, incumbent}));
    CHECK(!grants[0] && pool.owns_claim(0, incumbent));
    CHECK(open.abort_before_suspend());
    const auto batch = pool.reserve_exact_injection_prefix(requests, grants, Pool::InjectionGrant{0, incumbent}).value();
    CHECK(!pool.reserve_claim_park(0, incumbent) && !pool.reserve_claim_park(1, grants[0]->claim));
    const std::array restore{*grants[0]};
    CHECK(pool.restore_exact_injection_suffix(batch, restore));
    CHECK(pool.complete_claim(0, incumbent));
    const auto peer = pool.try_take_exact_injection_claim(1, requests[0].task).value();
    CHECK(peer.immediately_after(grants[0]->claim) && pool.complete_claim(1, peer));
    pool.stop();
}

void park_permit_early_signal(bool cancel_first) {
    using Pool = ParallelWorkers;
    using Published = Pool::ParkPublication;
    Pool pool(2, 2, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(721));
    const auto owner = pool.take_claim(0).value();
    auto permit = pool.reserve_claim_park(0, owner, Pool::WaitQueue::Local).value();
    std::thread outsider([&] {
        CHECK(!pool.reserve_claim_park(0, owner) && !permit.seal());
        CHECK(permit.commit() == Published::Refused && !permit.abort_before_suspend());
    });
    outsider.join();
    const auto wait = permit.seal().value();
    std::thread producer([&] {
        if (cancel_first) CHECK(pool.cancel_claim_wait(wait) && !pool.notify_claim(wait));
        else CHECK(pool.notify_claim(wait) && !pool.cancel_claim_wait(wait));
        CHECK(!pool.try_take_claim(1)); // Signal latches, not readiness or custody.
    });
    producer.join();
    CHECK(!permit.abort_before_suspend()); // Accepted close/producer notice cannot be silently dropped.
    CHECK(!pool.can_notify_parked_claim(wait));
    int suspended_payload = 0;
    std::latch taking(1);
    std::thread consumer([&] {
        taking.count_down();
        const auto next = pool.take_claim(1).value();
        CHECK(next.immediately_after(owner) && suspended_payload == 891);
        CHECK(pool.complete_claim(1, next));
    });
    taking.wait();
    suspended_payload = 891; // Stands in for caller-owned frame/roots, not part of coordinator.
    {
        NoAllocation check_no_growth;
        CHECK(permit.commit() == Published::Runnable);
    }
    consumer.join();
    CHECK(!pool.notify_claim(wait) && !pool.cancel_claim_wait(wait));
    pool.stop();
}

void park_permit_stop(unsigned cut) {
    using Pool = ParallelWorkers;
    using Published = Pool::ParkPublication;
    Pool pool(2, 1, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(731));
    const auto owner = pool.take_claim(0).value();
    auto permit = pool.reserve_claim_park(0, owner).value();
    std::optional<Pool::ClaimWait> wait;
    if (cut != 0) wait = permit.seal();
    if (cut == 2) CHECK(pool.cancel_claim_wait(*wait));
    if (cut == 3) CHECK(permit.commit() == Published::Parked);
    std::thread closing([&] {
        pool.stop();
        pool.stop();
        if (wait) CHECK(!pool.cancel_claim_wait(*wait) && !pool.notify_claim(*wait));
        CHECK(!pool.try_take_claim(1) && !pool.submit(732));
    });
    closing.join();
    NoAllocation check_no_growth;
    if (cut == 0) {
        CHECK(pool.owns_claim(0, owner) && !permit.seal() && !pool.complete_claim(0, owner));
        CHECK(permit.abort_before_suspend() && pool.complete_claim(0, owner));
    } else if (cut == 1 || cut == 2) {
        CHECK(pool.owns_claim(0, owner) && !pool.complete_claim(0, owner));
        CHECK(permit.commit() == Published::ReleasedByStop && !pool.owns_claim(0, owner));
    }
    CHECK(!pool.try_take_claim(1) && permit.commit() == Published::Refused);
}

void park_permit_competes_with_stop_and_notice() {
    using Pool = ParallelWorkers;
    using Published = Pool::ParkPublication;
    Pool pool(1, 1, Pool::Ownership::StrictClaims);
    CHECK(pool.submit(741));
    const auto owner = pool.take_claim(0).value();
    auto permit = pool.reserve_claim_park(0, owner).value();
    const auto wait = permit.seal().value();
    std::barrier go(3);
    std::thread signal([&] {
        go.arrive_and_wait();
        (void)pool.cancel_claim_wait(wait);
    });
    std::thread stop([&] {
        go.arrive_and_wait();
        pool.stop();
    });
    go.arrive_and_wait();
    const auto published = permit.commit();
    CHECK(published == Published::Parked || published == Published::Runnable || published == Published::ReleasedByStop);
    signal.join();
    stop.join();
    CHECK(!pool.owns_claim(0, owner) && !pool.try_take_claim(0) && !pool.notify_claim(wait));
}

int main() {
    reconstructed_coordinator_rejects_retired_tickets();
    duplicate_waiting_consumers_are_rejected();
    bounded_fifo_and_locality();
    wait_ownership_and_stale_tickets();
    early_wake_does_not_publish_owned_work();
    yielded_claims_never_authorize_an_old_owner();
    nonblocking_steal_obeys_current_tenure();
    legacy_coordinator_never_admits_claim_ownership();
    strict_wait_migration_owns_published_frames();
    strict_stop_does_not_transfer_armed_custody();
    strict_reconstructed_coordinator_rejects_wait_aba();
    strict_injection_wait_and_yield_preserve_fifo();
    exact_injection_refusal_preserves_local_and_global_order();
    exact_injection_rejects_aba_and_disabled_mode();
    exact_injection_prefix_conserves_queue_and_tenures();
    reversible_prefix_exact_fifo(false, false);
    reversible_prefix_exact_fifo(true, false);
    reversible_prefix_exact_fifo(true, true);
    reversible_prefix_native_custody();
    reversible_prefix_receipt_aba();
    wake_reservation_lifetime_and_visibility();
    wake_reservation_stop(false, false);
    wake_reservation_stop(true, false);
    wake_reservation_stop(true, true);
    park_permit_capacity_and_abort();
    park_permit_excludes_unspent_prefix();
    park_permit_early_signal(false);
    park_permit_early_signal(true);
    for (unsigned cut = 0; cut != 4; ++cut) park_permit_stop(cut);
    for (unsigned i = 0; i != 100; ++i) {
        concurrent_wake_and_shutdown();
        strict_cancel_park_and_notify_race();
        strict_stop_races_with_park_and_cancellation();
        exact_injection_two_workers_race_for_one_generation(false);
        exact_injection_two_workers_race_for_one_generation(true);
        exact_injection_prefix_competes_atomically(false);
        exact_injection_prefix_competes_atomically(true);
        reversible_prefix_blocks_competition(false);
        reversible_prefix_blocks_competition(true);
        reversible_prefix_stop_race();
        wake_reservation_contends_with_stop_and_notifier();
        park_permit_competes_with_stop_and_notice();
    }
}
