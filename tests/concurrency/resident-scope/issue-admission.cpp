#include "nvm/parallel_workers.hpp"
#include "nvm/resident_issue_replay.hpp"

#include <iostream>
#include <latch>
#include <thread>

namespace {
using namespace neura::nvm;
namespace pt = parallel_trace;
using Replay = pt::ResidentIssueReplay;
constexpr auto issue = Replay::Issue{0, 2, 1, 18, 4, 7, 22, 1, true};
constexpr auto live = Replay::LiveIssue{0, 2, 1, true, true};
constexpr std::size_t capacity = 4;
constexpr pt::Manifest manifest{0x52, 0x53, 0x49, 0x31};

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
template<class F> void refuse(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("bad resident issue or terminal was accepted");
}
std::uint32_t compute(std::uint64_t identity) {
    return static_cast<std::uint32_t>(identity * 13 + issue.target * 7 - issue.arity);
}
constexpr auto complete_tick = 31u;

struct Record {
    std::vector<std::uint8_t> sealed;
    std::uint64_t incarnation;
};

Record record() {
    Replay recorder(manifest, capacity);
    ParallelWorkers queue(2, 1, ParallelWorkers::Ownership::StrictClaims);
    recorder.prepare_issue(issue, live);
    const auto submitted = queue.submit(issue.child);
    check(submitted.has_value(), "strict coordinator did not publish admitted issue");
    recorder.publish_issue(submitted->payload);

    std::optional<ParallelWorkers::Claim> source, moved;
    std::thread::id a_id, b_id;
    bool yielded = false, stale_refused = false, committed = false, allow_terminal = false;
    std::uint32_t computed = 0;
    std::latch yielded_ready(1), result_ready(1), terminal_ready(1);
    std::jthread a, b;
    struct Guard {
        std::latch& latch;
        bool released = false;
        void release() { if (!released) { released = true; latch.count_down(); } }
        ~Guard() { release(); }
    } release{terminal_ready};
    a = std::jthread([&] {
        a_id = std::this_thread::get_id();
        source = queue.try_take_claim(0);
        yielded = source && queue.yield_local(0, *source);
        yielded_ready.count_down();
        terminal_ready.wait();
    });
    b = std::jthread([&] {
        b_id = std::this_thread::get_id();
        yielded_ready.wait();
        if (yielded) {
            moved = queue.try_steal_claim(1, 0);
            if (moved) {
                stale_refused = !queue.owns_claim(0, *source) && !queue.complete_claim(0, *source);
                computed = compute(moved->task().payload);
            }
        }
        result_ready.count_down();
        terminal_ready.wait();
        if (moved && allow_terminal) committed = queue.complete_claim(1, *moved);
    });
    result_ready.wait();
    check(a_id != b_id && source && moved && moved->immediately_after(*source) && stale_refused &&
          moved->task().payload == issue.child && computed == compute(issue.child),
          "two real workers did not steal one exact logical issue and reject the stale tenure");

    const Replay::Terminal terminal{issue.child, complete_tick, computed};
    recorder.prepare_terminal(terminal, moved->task().payload, queue.owns_claim(1, *moved));
    refuse([&] { (void)recorder.encode(); });
    allow_terminal = true;
    release.release();
    a.join();
    b.join();
    check(committed, "authorized terminal did not complete on the actual owning worker");
    recorder.publish_terminal(terminal);
    recorder.finish(0);
    return {recorder.encode(), submitted->incarnation};
}

void replay(const Record& recorded) {
    Replay reader(recorded.sealed, manifest, capacity);
    ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
    reader.prepare_issue(issue, live);
    const auto issued = queue.submit(issue.child);
    check(issued && issued->incarnation != recorded.incarnation, "physical incarnation did not vary on replay");
    reader.publish_issue(issued->payload);

    const auto claim = queue.try_take_claim(0);
    check(claim && claim->task() == *issued, "actual strict replay did not obtain the issued logical child");
    const Replay::Terminal terminal{issued->payload, complete_tick, compute(claim->task().payload)};
    reader.prepare_terminal(terminal, claim->task().payload, queue.owns_claim(0, *claim));
    check(queue.complete_claim(0, *claim) && !queue.complete_claim(0, *claim),
          "strict replay consumed a terminal more than once");
    reader.publish_terminal(terminal);
    reader.finish(0);
    check(!queue.try_take_claim(0), "one-worker replay has an extra strict issue");
    refuse([&] { (void)reader.encode(); });
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, capacity);
    for (const auto& row : c.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return row.operation; }), "could not reseal malformed fixture");
    }
    check(out.finish(c.outcome), "cannot seal malformed fixture");
    return out.encode();
}

void wrong_issues(const pt::Capture& recorded) {
    for (unsigned variant = 0; variant < 9; ++variant) {
        auto bad = recorded;
        auto& first = bad.events[0].operation;
        switch (variant) {
        case 0: first.task = 1; break;
        case 1: ++first.object; break;
        case 2: ++first.occurrence; break;
        case 3: ++first.site; break;
        case 4: first.input ^= 1; break;
        case 5: ++first.result; break;
        case 6: bad.events.erase(bad.events.begin() + 1); break;
        case 7: ++bad.events[1].operation.object; break;
        case 8: std::swap(bad.events[0], bad.events[1]); break;
        }
        Replay reader(seal(bad), manifest, capacity);
        ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
        refuse([&] { reader.prepare_issue(issue, live); });
        check(!queue.try_take_claim(0), "wrong record silently published a new strict task");
        refuse([&] { reader.finish(0); });
    }
}

void wrong_terminals(const pt::Capture& recorded) {
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        auto bad = recorded;
        if (scenario == 0) bad.events[1].operation.result ^= 1;
        if (scenario == 1) bad.events.push_back(bad.events[1]);
        Replay reader(seal(bad), manifest, capacity);
        ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
        reader.prepare_issue(issue, live);
        const auto ticket = queue.submit(issue.child);
        check(ticket.has_value(), "positive issue for negative terminal did not submit");
        reader.publish_issue(ticket->payload);
        const auto old = queue.try_take_claim(0);
        check(old && queue.yield_global(0, *old), "fixture failed to retire first physical tenure");
        const auto current = queue.try_take_claim(0);
        check(current && current->immediately_after(*old) && !queue.owns_claim(0, *old),
              "fixture did not acquire distinct strict tenure");
        const auto terminal = Replay::Terminal{issue.child, complete_tick, compute(issue.child)};
        refuse([&] {
            reader.prepare_terminal(terminal, scenario == 3 ? 2 : current->task().payload,
                                    queue.owns_claim(0, scenario == 2 ? *old : *current));
        });
        check(queue.owns_claim(0, *current), "wrong/stale terminal consumed the actual strict claim");
        refuse([&] { reader.finish(0); });
        check(queue.complete_claim(0, *current), "bounded teardown did not release unchanged owner");
    }
}

void capacity_and_abandonment() {
    for (const bool bad_scope : {false, true}) {
        Replay recorder(manifest, capacity);
        auto stale = live;
        if (bad_scope) ++stale.owning_scope;
        else stale.capacity_checked = false;
        refuse([&] { recorder.prepare_issue(issue, stale); });
        refuse([&] { (void)recorder.encode(); });
    }
    for (const auto bound : {0U, 1U}) {
        Replay recorder(manifest, bound);
        ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
        refuse([&] { recorder.prepare_issue(issue, live); });
        check(!queue.try_take_claim(0), "journal without terminal credit allowed strict issue");
        refuse([&] { (void)recorder.encode(); });
    }
    {
        Replay recorder(manifest, capacity);
        ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
        const auto original = queue.submit(99);
        recorder.prepare_issue(issue, live);
        check(original && !queue.submit(issue.child), "strict worker capacity was not exhausted");
        recorder.abandon();
        refuse([&] { (void)recorder.encode(); });
        const auto owner = queue.try_take_claim(0);
        check(owner && owner->task() == *original && queue.complete_claim(0, *owner) &&
              !queue.try_take_claim(0), "failed strict submission replaced existing work");
    }
    for (const bool prepare_terminal : {false, true}) {
        Replay recorder(manifest, capacity);
        ParallelWorkers queue(1, 1, ParallelWorkers::Ownership::StrictClaims);
        recorder.prepare_issue(issue, live);
        const auto submitted = queue.submit(issue.child);
        check(submitted.has_value(), "incomplete capture fixture needs actual strict issue");
        recorder.publish_issue(submitted->payload);
        const auto claim = queue.try_take_claim(0);
        check(claim.has_value(), "incomplete capture fixture needs actual strict ownership");
        if (prepare_terminal) recorder.prepare_terminal({issue.child, complete_tick, compute(issue.child)},
                                                         claim->task().payload, queue.owns_claim(0, *claim));
        refuse([&] { recorder.finish(0); }); // no canonical terminal was published
        refuse([&] { (void)recorder.encode(); });
        check(queue.owns_claim(0, *claim) && queue.complete_claim(0, *claim), "refused closure consumed strict ownership");
    }
}
} // namespace

int main() try {
    const auto c = record();
    replay(c);
    const auto decoded = pt::decode(c.sealed, manifest, capacity);
    check(decoded.events.size() == 2, "unexpected number of issued and terminal operations");
    wrong_issues(decoded);
    wrong_terminals(decoded);
    capacity_and_abandonment();
    std::cout << "real_strict_residents=2 actual_peer_steals=1 one_worker_replays=1 distinct_incarnation=1"
                 " wrong_issue_prepublication=9 bad_terminal_precommit=4 exhausted_credit=2"
                 " failed_strict_admission=1 stale_live_issue=2 undelivered_refusal=2 resident_scope_vm_replay=not-qualified\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
