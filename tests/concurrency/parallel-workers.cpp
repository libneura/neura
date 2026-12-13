// Standalone native test until ParallelWorkers is linked into the NVM:
// c++ -std=c++20 -pthread -Isrc/nvm src/nvm/parallel_workers.cpp tests/concurrency/parallel-workers.cpp -o /tmp/neura-parallel-workers-test

#include "nvm/parallel_workers.hpp"

#include <atomic>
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
    CHECK(!pool.complete_claim(0, other) && !pool.yield_local(0, other));
    CHECK(strict.complete_claim(0, other));
    strict.stop();
    const auto wait = pool.arm_wait(0, identity).value();
    CHECK(pool.notify(wait) && pool.commit_park(0, wait));
    CHECK(pool.take(0) == identity && pool.complete(0, identity));
    pool.stop();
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
    for (unsigned i = 0; i != 100; ++i) concurrent_wake_and_shutdown();
}
