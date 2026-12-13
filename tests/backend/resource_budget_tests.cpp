#include "nvm/resource_budget.hpp"

#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace {

using neura::nvm::ResourceAmounts;
using neura::nvm::ResourceBudget;
using neura::nvm::RetainedResource;

constexpr auto tasks = static_cast<std::size_t>(RetainedResource::Tasks);
constexpr auto pending = static_cast<std::size_t>(RetainedResource::PendingOperations);

ResourceAmounts amounts(std::uint64_t tasks_count, std::uint64_t requests_count) {
    ResourceAmounts amount{};
    amount[tasks] = tasks_count;
    amount[pending] = requests_count;
    return amount;
}

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

void hierarchy() {
    const ResourceBudget process(amounts(4, 5));
    const auto service = process.child(amounts(4, 4));
    const auto first = service.child(amounts(3, 3));
    const auto second = service.child(amounts(3, 3));

    require(!first.try_reserve(amounts(4, 0)), "leaf cap not enforced");
    auto a = first.try_reserve(amounts(2, 3));
    require(a.has_value(), "first reservation refused");
    require(!second.try_reserve(amounts(0, 2)), "service cap not enforced");
    require(!second.try_reserve(amounts(3, 1)), "ancestor task cap not enforced");
    require(second.snapshot().reserved == ResourceAmounts{}, "refusal leaked child reservation");
    require(process.snapshot().reserved == amounts(2, 3), "refusal leaked ancestor reservation");
    auto b = second.try_reserve(amounts(2, 1));
    require(b.has_value(), "usable capacity lost");
    require(a->commit() && !a->commit(), "commit must succeed once");
    require(process.snapshot().reserved == amounts(2, 1), "ancestor reservations not synchronized");
    require(process.snapshot().retained == amounts(2, 3), "ancestor charge missing");
    a = std::move(b);
    require(!b->commit(), "moved-from lease still owns capacity");
    require(process.snapshot().retained == ResourceAmounts{}, "move assignment leaked previous charge");
    require(a->commit(), "move lost reservation");
    a.reset();
    require(process.snapshot().retained == ResourceAmounts{}, "scope exit leaked charge");
}

void maximum_and_lifetime() {
    const auto max = ResourceBudget::unlimited()[tasks];
    const ResourceBudget root(ResourceBudget::unlimited());
    auto lease = root.child(ResourceBudget::unlimited()).try_reserve(amounts(max, 0));
    require(lease.has_value() && lease->commit(), "lease lost child lifetime");
    require(!root.try_reserve(amounts(1, 0)), "large counters wrapped");
    lease.reset();
    require(root.try_reserve(amounts(1, 0)).has_value(), "large charge not returned");

    auto orphan = ResourceBudget(amounts(1, 0)).try_reserve(amounts(1, 0));
    require(orphan.has_value() && orphan->commit(), "lease lost root lifetime");
    orphan.reset();
}

void siblings_compete_for_last_credit() {
    constexpr int workers = 8;
    constexpr int rounds = 200;
    const ResourceBudget root(amounts(1, 1));
    std::barrier start(workers);
    std::barrier attempt(workers);
    std::barrier release(workers);
    std::vector<std::atomic<int>> winners(rounds);
    std::vector<std::jthread> threads;
    for (int id = 0; id < workers; ++id) {
        threads.emplace_back([&, scope = root.child(amounts(1, 1))] {
            for (int round = 0; round < rounds; ++round) {
                start.arrive_and_wait();
                auto lease = scope.try_reserve(amounts(1, 1));
                if (lease) {
                    require(lease->commit(), "winning charge not committed");
                    ++winners[round];
                }
                attempt.arrive_and_wait();
                require(root.snapshot().retained == amounts(1, 1), "charge not visible consistently");
                release.arrive_and_wait();
            }
        });
    }
    threads.clear();
    for (const auto& tally : winners) require(tally.load() == 1, "last credit duplicated or lost");
    require(root.snapshot().retained == ResourceAmounts{}, "parallel runs leaked charges");
}

} // namespace

int main() {
    hierarchy();
    maximum_and_lifetime();
    siblings_compete_for_last_credit();
    std::cout << "resource budget: hierarchical rollback, lifetime, overflow and contention pass\n";
}
