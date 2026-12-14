#include "nvm/concurrent_edge_cards.hpp"
#include "nvm/heap.hpp"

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
    bool saved_new=true,saved_original=false,saved_again=true;
    const bool new_write=published && graph.replace(*published,{},&saved_new);
    const bool rewired = published && graph.replace(2, std::array<Id, 1>{*published},&saved_original);
    const bool rewired_again = graph.replace(2, {},&saved_again);
    const bool retired = graph.retire(3);
    edited.count_down();
    marker.join();
    check(initial == Mark::Pending && after == Mark::Complete && rewired && rewired_again && retired &&
          new_write && !saved_new && saved_original && !saved_again,
          "copied-row receipt did not distinguish pre-cut, repeat and post-cut writes");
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

void retire_an_already_saved_row() {
    Index graph(3);
    check(graph.publish({})==1 && graph.publish(std::array<Id,1>{1})==2,"retirement setup");
    const auto old=graph.begin(std::array<Id,1>{2});
    check(old && old->step(1)==Mark::Pending,"old rooted row not active");
    bool saved=false,original=false,postcut=true;
    const auto later=graph.publish({});
    check(later && graph.replace(2,{},&saved) && saved &&
          graph.retire(2,&original) && original &&
          graph.retire(*later,&postcut) && !postcut,"retire lost old ownership or admitted post-cut row");
    std::jthread helper(finish_on_worker,old,1);
    helper.join();
    auto result=graph.finish(old);
    check(result && result->retained_before_images==1,"retirement copied an already saved row again");
    expect(*result,{1,2});
}

void exact_current_cut() {
    Index graph(8), other(8);
    for (auto* index:{&graph,&other}) {
        check(index->publish({})==1 && index->publish(std::array<Id,1>{1})==2 &&
              index->publish({})==3,"current cut setup failed");
    }
    const std::array<Id,2> roots{2,3};
    auto old=graph.begin(roots);
    auto foreign=other.begin(roots);
    check(old && foreign && graph.still_current(old,roots) && !graph.finish_current(old,roots) &&
          !graph.still_current(foreign,roots),"incomplete or foreign cut acquired current authority");
    std::jthread helper(finish_on_worker,old,1);
    helper.join();
    check(!graph.finish_current(old,std::array<Id,1>{2}),"omitted root still authorized the current cut");
    const auto exact=graph.finish_current(old,std::array<Id,5>{3,0,2,2,3});
    check(exact && exact->epoch()>0 && exact->revision()>0 && exact->exact().reachable.size()==3 &&
          !graph.finish_current(old,roots),"normalized roots failed or cut consumed twice");

    for (unsigned mutation=0;mutation<3;++mutation) {
        auto cut=graph.begin(roots);
        check(cut && graph.still_current(cut,roots),"new exact cut not admitted");
        finish_on_worker(cut,2);
        if (mutation==0) check(graph.replace(2,std::array<Id,1>{1}),"equal rewrite could not commit");
        if (mutation==1) check(bool(graph.publish({})),"new frontier could not publish");
        if (mutation==2) check(graph.retire(3),"rooted row could not retire");
        check(!graph.still_current(cut,roots) && !graph.finish_current(cut,roots),
              "old comparison became current authority after a real revision");
        auto historical=graph.finish(cut);
        check(historical.has_value(),"revoked current certificate destroyed historical witness");
        expect(*historical,{1,2,3});
    }
}

// Exercise this prerequisite with real Neura Object storage. The fixture
// explicitly mediates all mutations; this is not a production Heap barrier.
// In particular, the helper must finish after actual Heap storage disappears.
void actual_heap_handoff() {
    neura::nvm::Heap heap;
    Index cards(8);
    const auto create = [&] {
        const auto handle = heap.create_object(0, 2);
        const auto card = cards.publish({});
        check(card && *card == handle, "fixture ran out of exact heap/card registrations");
        return *card;
    };
    const auto first = create(), mid = create(), old = create(), leaf = create(), coincidental_scalar = create();
    const auto store_reference = [&](Id owner, Id replacement) {
        const auto entry = heap.find(owner);
        if (!entry || !cards.replace(owner, std::array<Id, 1>{replacement})) return false;
        heap.set_field(entry, 0, replacement);
        return true;
    };
    check(store_reference(first, mid) && store_reference(mid, old) && store_reference(old, leaf),
          "actual Heap graph could not be initialized");
    heap.set_field(heap.find(first), 1, coincidental_scalar); // This slot is scalar.
    std::vector<Id> initial{first};
    const std::array<std::size_t, 1> typed_fields{0};
    for (std::size_t i = 0; i < initial.size(); ++i) {
        heap.visit_fields_reverse(heap.find(initial[i]), typed_fields, [&](std::uint64_t value) {
            const auto id = static_cast<Id>(value);
            if (id && std::ranges::find(initial, id) == initial.end()) initial.push_back(id);
        });
    }
    check(initial.size() == 4, "fixture's real typed heap walk was wrong");

    auto job = cards.begin(std::array{first});
    std::latch started(1), changed(1);
    Mark initial_step = Mark::Cancelled, end = Mark::Cancelled;
    std::jthread helper([&] {
        initial_step = job->step(1);
        started.count_down();
        changed.wait();
        while ((end = job->step(1)) == Mark::Pending) {}
    });
    started.wait();
    // Publication and retirement go through the tested barrier first.
    // No helper has a Heap pointer. Neither of these recycled payloads
    // may get read by the marker after the storage was destroyed.
    const bool rewired = store_reference(mid, 0);
    const bool retired = cards.retire(old);
    if (retired) heap.free(old);
    heap.set_field(heap.find(first), 1, leaf);
    changed.count_down();
    helper.join();
    auto result = cards.finish(job);
    check(rewired && retired && !heap.find(old) && initial_step == Mark::Pending && end == Mark::Complete &&
          result && result->retained_before_images == 2, "actual Heap mutation did not overlap a valid mark epoch");
    expect(*result, std::move(initial));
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
        retire_an_already_saved_row();
        exact_current_cut();
        actual_heap_handoff();
        repeated_concurrent_differential();
        refusal_and_lifetime();
        std::cout << "concurrent edge cards: timed witness, 16 differential epochs, bounded cancellation\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
