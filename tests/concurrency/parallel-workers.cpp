// Standalone native test until ParallelWorkers is linked into the NVM:
// c++ -std=c++20 -pthread -Isrc/nvm src/nvm/parallel_workers.cpp tests/concurrency/parallel-workers.cpp -o /tmp/neura-parallel-workers-test

#include "nvm/parallel_workers.hpp"

#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>

using neura::nvm::ParallelWorkers;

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
    for (unsigned i = 0; i != 100; ++i) {
        concurrent_wake_and_shutdown();
        strict_cancel_park_and_notify_race();
        strict_stop_races_with_park_and_cancellation();
        exact_injection_two_workers_race_for_one_generation(false);
        exact_injection_two_workers_race_for_one_generation(true);
    }
}
