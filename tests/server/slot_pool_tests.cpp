// The runner slots of the event loops (src/server/slot_pool.hpp): one user at
// a time, never more than there are permits, and none lost.
#include "server/slot_pool.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <iostream>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace neura;

void check(bool success, const std::string& message) {
    if (!success) throw std::runtime_error(message);
}

std::atomic<int> alive{0};
std::atomic<int> most{0};

struct Slot {
    Slot() {
        const int now = ++alive;
        int seen = most.load();
        while (now > seen && !most.compare_exchange_weak(seen, now)) {}
    }
    ~Slot() { --alive; }
    std::atomic<bool> used{false};
};

void test_reuse() {
    server::SlotPool<Slot> pool;
    auto first = pool.take();
    auto second = pool.take();
    auto* const last = second.get();
    check(first && second && first != second, "two users have two slots");
    check(pool.count().built == 2 && pool.count().free == 0, "both slots are in use");
    pool.give(std::move(second));
    pool.give(std::move(first));
    check(pool.count().built == 2 && pool.count().free == 2, "both slots are free");
    check(pool.take().release() == last, "a thread finds the slot that it gave back to its own cell");
    std::unique_ptr<Slot> taken(last);
    // Another thread takes the free one instead of building a third.
    std::thread([&] {
        auto slot = pool.take();
        check(pool.count().built == 2, "a free slot is found, whichever thread gave it back");
        pool.give(std::move(slot));
    }).join();
    pool.discard(std::move(taken));
    check(pool.count().built == 1 && pool.count().free == 1 && alive == 1, "a discarded slot is destroyed");
    pool.clear();
    check(pool.count().built == 0 && alive == 0, "no slot is left");
}

// More threads than permits and, in the second case, than shards.
void test_bound(int threads, int permits) {
    most = 0;
    std::atomic<bool> failed{false};
    {
        server::SlotPool<Slot> pool;
        std::counting_semaphore<> permit(permits);
        std::vector<std::thread> users;
        for (int user = 0; user < threads; ++user) {
            users.emplace_back([&, user] {
                for (int turn = 0; turn < 200000 / threads; ++turn) {
                    permit.acquire();
                    auto slot = pool.take();
                    if (slot->used.exchange(true)) failed = true;
                    if ((turn + user) % 7 == 0) std::this_thread::yield();
                    slot->used = false;
                    if ((turn + user) % 31 == 0) pool.discard(std::move(slot));
                    else pool.give(std::move(slot));
                    permit.release();
                }
            });
        }
        for (auto& user : users) user.join();
        const auto left = pool.count();
        check(left.built == left.free && static_cast<int>(left.built) == alive, "every slot was given back");
    }
    check(!failed, "a slot had two users");
    check(most <= permits, std::to_string(most) + " slots for " + std::to_string(permits) + " permits");
    check(alive == 0, "the pool destroys its slots");
}

// A search is held after it has passed the cell of `giver`. A slot given back
// then must not leave the search with nothing to find: once the giver's permit
// is another user's, that user can take the slot the search had yet to reach.
std::atomic<std::size_t> held_cell{server::thread_shards};
std::atomic<bool> held{false};
std::atomic<bool> passed{false};

struct HoldSearch {
    static void cell_searched(std::size_t cell) {
        if (cell != held_cell || held.exchange(true)) return;
        // The giver waits for the search to end, so this ends by the clock.
        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!passed && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
    }
};

void test_give_during_search() {
    most = 0;
    {
        server::SlotPool<Slot, HoldSearch> pool;
        std::counting_semaphore<> permit(2);
        std::array<std::size_t, 3> shards{};
        std::barrier ready(3);
        std::atomic<int> step{0};
        const auto wait_for = [&](int reached) {
            while (step < reached) std::this_thread::yield();
        };
        const auto user = [&](std::size_t index) {
            shards[index] = server::thread_shard();
            ready.arrive_and_wait();
            // Cells are searched in the order of the shards.
            const auto rank = std::ranges::count_if(shards, [&](std::size_t other) { return other < shards[index]; });
            if (rank == 0) { // The giver: it holds one of two slots when the search passes its cell.
                permit.acquire();
                auto slot = pool.take();
                step = 1;
                while (!held) std::this_thread::yield();
                pool.give(std::move(slot));
                permit.release();
            } else if (rank == 1) { // Leaves the other slot in its cell, and wants it back with the giver's permit.
                wait_for(1);
                permit.acquire();
                pool.give(pool.take());
                permit.release();
                step = 2;
                while (!held) std::this_thread::yield();
                permit.acquire();
                auto slot = pool.take();
                passed = true;
                wait_for(3); // Not before the search has ended without it.
                pool.give(std::move(slot));
                permit.release();
            } else { // Searches.
                wait_for(2);
                permit.acquire();
                held_cell = std::ranges::min(shards);
                auto slot = pool.take();
                step = 3;
                pool.give(std::move(slot));
                permit.release();
            }
        };
        std::vector<std::thread> users;
        for (std::size_t i = 0; i < shards.size(); ++i) users.emplace_back(user, i);
        for (auto& thread : users) thread.join();
        check(held, "the search was held");
        check(most == 2, std::to_string(most) + " slots for two permits when one is given back during a search");
    }
    check(alive == 0, "the pool destroys its slots");
}

void test_counters() {
    server::ShardedCounters<2> counters;
    std::vector<std::thread> threads;
    for (int i = 0; i < 20; ++i) {
        threads.emplace_back([&] {
            for (int n = 0; n < 1000; ++n) counters.add(n % 4 == 0 ? 0 : 1);
        });
    }
    for (auto& thread : threads) thread.join();
    check(counters.load(0) == 5000 && counters.load(1) == 15000, "every count is in the sum");
}

} // namespace

int main() {
    try {
        test_reuse();
        test_bound(4, 2);
        test_bound(24, 5);
        test_bound(6, 1);
        test_give_during_search();
        test_counters();
    } catch (const std::exception& error) {
        std::cerr << "slot pool: " << error.what() << '\n';
        return 1;
    }
    std::cout << "slot pool tests passed\n";
}
