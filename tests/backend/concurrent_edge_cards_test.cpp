#include "nvm/concurrent_edge_cards.hpp"

#include <array>
#include <exception>
#include <iostream>
#include <latch>
#include <random>
#include <thread>

namespace {
using Index = neura::nvm::detail::ConcurrentEdgeCards;
using Id = Index::Id;
using Mark = Index::Mark;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void expect(Index::Result& result, std::vector<Id> want) {
    std::ranges::sort(result.reachable);
    std::ranges::sort(want);
    check(result.reachable == want, "concurrent mark disagrees with beginning-of-epoch graph");
}
void finish_on_worker(const Index::Ticket& job, std::size_t size) {
    while (job->step(size) == Mark::Pending) {}
}

// The helper reads root and then parks outside the index. The real authority
// mutates one as-yet-unread descendant twice and retires another. A full
// snapshot taken by the helper after the handshake would give the wrong set.
void mutation_during_mark() {
    Index graph(8);
    for (Id id = 1; id <= 5; ++id) check(graph.publish({}) == id, "could not publish card");
    check(graph.replace(1, std::array<Id, 1>{2}) && graph.replace(2, std::array<Id, 1>{3}) &&
          graph.replace(3, std::array<Id, 2>{4, 1}) && graph.retire(5), "could not seed graph");
    const std::array<Id, 4> roots{1, 0, 1, 5};
    auto job = graph.begin(roots);
    check(job && !graph.begin(roots) && !graph.finish(job), "overlapping or incomplete epoch accepted");
    std::latch first_scan(1), edited(1);
    Mark initial = Mark::Cancelled, after = Mark::Cancelled;
    std::jthread marker([&] {
        initial = job->step(1);
        first_scan.count_down();
        edited.wait();
        while ((after = job->step(1)) == Mark::Pending) {}
    });
    first_scan.wait();
    auto published = graph.publish({});
    const bool rewired = published && graph.replace(2, std::array<Id, 1>{*published});
    const bool rewired_again = graph.replace(2, {});
    const bool retired = graph.retire(3);
    edited.count_down();
    marker.join();
    check(initial == Mark::Pending && after == Mark::Complete && rewired && rewired_again && retired,
          "real helper/authority overlap witness failed");
    auto first = graph.finish(job);
    check(first && first->rows_read == 5 && first->retained_before_images == 2, "epoch copied more than its changed old cards");
    expect(*first, {1, 2, 3, 4});
    check(!graph.finish(job) && job->step(7) == Mark::Complete, "epoch result was consumed twice");

    auto following = graph.begin(std::array<Id, 3>{1, 3, *published});
    std::jthread next(finish_on_worker, following, 2);
    next.join();
    auto second = graph.finish(following);
    check(second && second->retained_before_images == 0, "old snapshots leaked across epoch reuse");
    expect(*second, {1, 2, *published});
}

// Independently compute reachability, then race real first/repeated writes
// against many bounded background reads, including overwritten unvisited rows.
void repeated_concurrent_differential() {
    constexpr Id count = 512;
    using Row = std::array<Id, 3>;
    std::mt19937 dice(0x5a7b);
    Index graph(count);
    std::vector<Row> original(count + 1);
    for (Id i = 1; i <= count; ++i) check(graph.publish({}) == i, "differential setup failed");
    for (Id i = 1; i < count; ++i) {
        original[i] = {i + 1, static_cast<Id>(dice() % (count + 1)), i};
        check(graph.replace(i, original[i]), "differential seed write failed");
    }
    for (int round = 0; round < 16; ++round) {
        std::vector<Id> exact, todo{1};
        std::vector<bool> covered(count + 1);
        while (!todo.empty()) {
            const auto id = todo.back();
            todo.pop_back();
            if (!id || covered[id]) continue;
            covered[id] = true;
            exact.push_back(id);
            for (const auto edge : original[id]) todo.push_back(edge);
        }
        const auto job = graph.begin(std::array<Id, 1>{1});
        std::latch start(2);
        std::jthread helper([&] { start.arrive_and_wait(); finish_on_worker(job, 3); });
        start.arrive_and_wait();
        for (Id i = 1; i <= count; ++i) {
            original[i] = {static_cast<Id>(dice() % (count + 1)), static_cast<Id>(dice() % (count + 1)), 0};
            check(graph.replace(i, original[i]) && graph.replace(i, original[i]), "concurrent owner write failed");
            if (i % 11 == 0) std::this_thread::yield();
        }
        helper.join();
        auto result = graph.finish(job);
        check(result && result->retained_before_images == count && result->rows_read == exact.size(), "wrong bounded differential accounting");
        expect(*result, std::move(exact));
    }
}

void refusal_and_lifetime() {
    Index::Ticket pinned;
    {
        Index graph(2);
        check(graph.publish({}) == 1 && graph.publish(std::array<Id, 1>{1}) == 2, "lifetime setup failed");
        check(!graph.begin(std::array<Id, Index::max_roots + 1>{}) && !graph.begin(std::array<Id, 1>{3}),
              "invalid roots admitted");
        const auto first = graph.begin(std::array<Id, 1>{2});
        check(first->step(1) == Mark::Pending && !graph.publish({}) && first->step(1) == Mark::Cancelled &&
              !graph.finish(first), "capacity failure published a partial mark");

        const auto second = graph.begin(std::array<Id, 1>{2});
        check(!graph.replace(2, std::array<Id, Index::max_edges + 1>{}) && !graph.finish(second) &&
              second->step(1) == Mark::Cancelled, "unsupported edge row did not invalidate epoch");
        const auto third = graph.begin(std::array<Id, 1>{2});
        check(!graph.cancel(first) && graph.cancel(third) && !graph.cancel(third) &&
              third->step(2) == Mark::Cancelled, "cancellation did not bind the exact generation");

        pinned = graph.begin(std::array<Id, 1>{2});
        bool denied = false;
        std::jthread foreign([&] {
            try { (void)graph.retire(1); }
            catch (const std::logic_error&) { denied = true; }
        });
        foreign.join();
        check(denied, "non-owner published a mutation");
    }
    check(pinned->step(1) == Mark::Cancelled, "owner shutdown left a usable old graph");

    Index larger(Index::max_cards);
    for (Id i = 1; i <= Index::max_cards; ++i)
        check(larger.publish({}) == i, "could not seed bounded graph");
    for (Id i = 1; i < Index::max_cards; ++i) check(larger.replace(i, std::array<Id, 1>{i + 1}), "chain write failed");
    auto job = larger.begin(std::array<Id, 1>{1});
    check(job->step(Index::max_cards) == Mark::Pending && !larger.finish(job), "requested budget bypassed hard batch cap");
    std::latch start(2);
    std::jthread other([&] { start.arrive_and_wait(); finish_on_worker(job, 1); });
    start.arrive_and_wait();
    const auto cancelled = larger.cancel(job);
    other.join();
    check(cancelled && !larger.finish(job) && job->step(1) == Mark::Cancelled, "racing revocation allowed a result");
}
} // namespace

int main() {
    try {
        mutation_during_mark();
        repeated_concurrent_differential();
        refusal_and_lifetime();
        std::cout << "concurrent edge cards: timed witness, 16 differential epochs, bounded cancellation\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
