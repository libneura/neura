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

void reparent_with_full_root() {
    const ResourceBudget process(amounts(2, 1));
    const auto service = process.child(ResourceBudget::unlimited());
    const auto parent = service.child(amounts(2, 1));
    const auto task = parent.child(amounts(2, 1));
    const auto sibling = service.child(amounts(2, 1));
    const ResourceBudget foreign(ResourceBudget::unlimited());
    auto charge = task.try_reserve(amounts(1, 1));
    auto obstruction = sibling.try_reserve(amounts(1, 0));
    require(charge.has_value() && obstruction.has_value(), "initial reparent fixture reservations refused");
    require(!charge->reparent(foreign), "cross-run move allowed");
    require(!charge->reparent(sibling.child(amounts(2, 0))), "destination cap bypassed");
    require(task.snapshot().reserved == amounts(1, 1), "failed move took source capacity");
    require(sibling.snapshot().reserved == amounts(1, 0), "failed move changed destination");
    require(service.snapshot().reserved == amounts(2, 1), "failed move changed parent");
    require(charge->reparent(sibling), "full common ancestor charged twice");
    require(task.snapshot().reserved == ResourceAmounts{}, "transfer did not free former leaf");
    require(sibling.snapshot().reserved == amounts(2, 1), "transfer did not charge destination");
    require(process.snapshot().reserved == amounts(2, 1), "transfer changed common root charge");
    require(charge->commit() && charge->reparent(service), "committed transfer to ancestor failed");
    require(sibling.snapshot().retained == ResourceAmounts{}, "move to ancestor retained child charge");
    require(service.snapshot().retained == amounts(1, 1), "move to ancestor released common charge");
    require(charge->reparent(task) && charge->reparent(task), "move back through ancestor failed");
    require(task.snapshot().retained == amounts(1, 1), "task charge not restored");
    charge.reset();
    obstruction.reset();
    require(process.snapshot().retained == ResourceAmounts{}, "moved charge leaked on release");
    require(process.snapshot().reserved == ResourceAmounts{}, "unrelated sibling reservation leaked");
}

void compete_to_reparent() {
    const ResourceBudget process(amounts(2, 0));
    const auto a = process.child(amounts(1, 0));
    const auto b = process.child(amounts(1, 0));
    const auto destination = process.child(amounts(1, 0));
    auto left = a.try_reserve(amounts(1, 0));
    auto right = b.try_reserve(amounts(1, 0));
    require(left.has_value() && right.has_value() && left->commit() && right->commit(), "fixture charge missing");
    std::barrier ready(2);
    bool first = false;
    bool second = false;
    {
        std::jthread move_left([&] { ready.arrive_and_wait(); first = left->reparent(destination); });
        std::jthread move_right([&] { ready.arrive_and_wait(); second = right->reparent(destination); });
    }
    require(first != second, "competing transfers duplicated or lost destination credit");
    require(destination.snapshot().retained == amounts(1, 0), "destination accounting differs");
    require(process.snapshot().retained == amounts(2, 0), "competing transfers changed the shared charge");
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
    reparent_with_full_root();
    compete_to_reparent();
    siblings_compete_for_last_credit();
    std::cout << "resource budget: hierarchical rollback, lifetime, overflow and contention pass\n";
}
