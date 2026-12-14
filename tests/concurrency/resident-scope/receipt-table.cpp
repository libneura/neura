#include "nvm/resident_receipt_table.hpp"

#include <iostream>

namespace {
using namespace neura::nvm;
namespace pt = parallel_trace;
using Table = pt::ResidentReceiptTable;
constexpr pt::Manifest manifest{0x4e, 0x56, 0x4d, 0x52, 0x54, 0x31};
constexpr std::size_t records = 8;
constexpr auto mode = ParallelWorkers::Ownership::StrictClaims;
constexpr std::array<Table::Issue, 3> children{
    Table::Issue{0, 2, 1, 11, 4, 7, 22, 1, true}, Table::Issue{0, 2, 2, 12, 4, 8, 22, 1, true},
    Table::Issue{1, 3, 3, 15, 6, 1, 27, 0, true}
};

void check(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
template<class Call> void refused(Call verify) {
    try { verify(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("resident receipt refusal was not enforced");
}

std::uint64_t bind(ParallelWorkers& workers) {
    const auto root = workers.submit(0);
    const auto claim = workers.try_take_claim(0);
    check(root && claim && claim->task() == *root && workers.complete_claim(0, *claim),
          "real strict root ticket did not establish an owning coordinator");
    return root->incarnation;
}
std::uint32_t scalar(std::uint64_t child) { return static_cast<std::uint32_t>(child * 17 + 3); }

struct Issued {
    Table::Lease receipt;
    ParallelWorkers::Task task;
};
Issued submit(Table& table, ParallelWorkers& workers, unsigned index) {
    const auto issue = children.at(index);
    const auto lease = table.prepare_issue(issue, {issue.parent, issue.scope, issue.child, true, true});
    const auto task = workers.submit(lease.child);
    check(task && task->payload == issue.child, "ordinary strict queue did not admit authorized logical child");
    table.publish_issue(lease, *task);
    return {lease, *task};
}
void terminal(Table& table, ParallelWorkers& worker, const Issued& issue,
              unsigned index, const ParallelWorkers::Claim& claim, std::uint64_t tick) {
    table.prepare_terminal(issue.receipt, {issue.receipt.child, tick, scalar(issue.receipt.child)}, worker, index, claim);
    const auto applied = worker.complete_claim(index, claim);
    table.publish_terminal(issue.receipt, applied);
}

enum class Variant { Normal, ReusedSlot, CrossRun, LostPublish, BadTerminal, PrematureParent, WrongScopeOwner };
struct Evidence { unsigned completed = 0, stale = 0; };

Evidence two_workers(Table& table, ParallelWorkers& workers, Variant variant = Variant::Normal) {
    Evidence evidence;
    const auto first = submit(table, workers, 0);
    const auto second = submit(table, workers, 1);
    const auto a = workers.try_take_claim(0);
    const auto b = workers.try_take_claim(1);
    check(a && b && a->task() == first.task && b->task() == second.task, "actual strict queue grants changed identity");

    if (variant == Variant::BadTerminal) {
        refused([&] { terminal(table, workers, second, 1, *b, 14); });
        check(workers.owns_claim(0, *a) && workers.owns_claim(1, *b),
              "wrong recorded terminal consumed a real claim");
        check(workers.complete_claim(0, *a) && workers.complete_claim(1, *b), "unchanged claims did not cleanly retire");
        refused([&] { table.finish(0); });
        return evidence;
    }
    terminal(table, workers, second, 1, *b, 14);
    ++evidence.completed;
    if (variant == Variant::WrongScopeOwner) {
        // Hold the actual live first task but propose transferring its
        // parent's previously observed scope ID to it.
        auto crossed = children[2];
        crossed.scope = children[0].scope;
        refused([&] { (void)table.prepare_issue(crossed, {1, crossed.scope, 3, true, true}); });
        check(workers.owns_claim(0, *a) && !workers.try_take_claim(1),
              "scope owner substitution changed a claim or issued new work");
        check(workers.complete_claim(0, *a), "scope owner refusal lost its original task");
        refused([&] { table.finish(0); });
        return evidence;
    }
    const auto third = submit(table, workers, 2);
    check(third.receipt.slot == second.receipt.slot && third.receipt.generation != second.receipt.generation &&
          third.task.slot == second.task.slot && third.task.generation != second.task.generation &&
          third.task.incarnation == second.task.incarnation,
          "same logical and physical slots were not reused under fresh identities");
    const auto c = workers.try_take_claim(1);
    check(c && c->task() == third.task && !workers.owns_claim(1, *b) && !workers.complete_claim(1, *b),
          "old native slot receipt survived actual reuse");
    ++evidence.stale;

    if (variant != Variant::Normal) {
        if (variant == Variant::ReusedSlot) {
            auto stale = third.receipt;
            stale.generation = second.receipt.generation;
            refused([&] { table.prepare_terminal(stale, {third.receipt.child, 18, scalar(3)}, workers, 1, *c); });
        } else if (variant == Variant::CrossRun) {
            ParallelWorkers foreign(1, 1, mode);
            const auto copy = foreign.submit(3);
            const auto other = foreign.try_take_claim(0);
            check(copy && other && copy->incarnation != third.task.incarnation, "foreign fixture has no distinct strict run");
            refused([&] { table.prepare_terminal(third.receipt, {3, 18, scalar(3)}, foreign, 0, *other); });
            check(foreign.complete_claim(0, *other), "refusal contaminated foreign claim");
        } else if (variant == Variant::PrematureParent) {
            refused([&] { table.prepare_terminal(first.receipt, {1, 18, scalar(1)}, workers, 0, *a); });
        } else {
            table.prepare_terminal(third.receipt, {3, 18, scalar(3)}, workers, 1, *c);
            refused([&] { table.publish_terminal(third.receipt, false); });
        }
        check(workers.owns_claim(0, *a) && workers.owns_claim(1, *c),
              "stale/foreign/lost receipt changed outstanding strict claims");
        check(workers.complete_claim(0, *a) && workers.complete_claim(1, *c), "remaining claims did not cleanly retire");
        refused([&] { table.finish(0); });
        return evidence;
    }
    terminal(table, workers, third, 1, *c, 18);
    terminal(table, workers, first, 0, *a, 22);
    evidence.completed += 2;
    table.finish(0);
    return evidence;
}

void replay_once(std::span<const std::uint8_t> archive) {
    std::vector<std::uint8_t> input(archive.begin(), archive.end());
    auto admitted = Table::admit_archive(input, manifest, records, 2);
    // The admitted replay owns validated data, not a mutable external
    // buffer, and it has not obtained a coordinator identity yet.
    std::ranges::fill(input, 0);
    ParallelWorkers workers(1, 2, mode);
    const auto run = bind(workers);
    Table reader(std::move(admitted), run);
    refused([&] { Table duplicate(std::move(admitted), run); });
    const auto first = submit(reader, workers, 0);
    const auto second = submit(reader, workers, 1);
    const auto before = workers.try_take_claim(0);
    check(before && before->task() == first.task, "one worker did not initially own the first task");
    const auto wait = workers.arm_claim_wait(0, *before, ParallelWorkers::WaitQueue::Injection);
    check(wait && workers.commit_claim_park(0, *before, *wait), "one-worker replay could not park the first strict claim");
    const auto b = workers.try_take_claim(0);
    check(b && b->task() == second.task, "parked first task blocked the one physical replay owner");
    terminal(reader, workers, second, 0, *b, 14);
    check(workers.notify_claim(*wait), "exact original strict wait did not become runnable");
    const auto a = workers.try_take_claim(0);
    check(a && a->immediately_after(*before) && !workers.owns_claim(0, *before) &&
          !workers.complete_claim(0, *before), "replay accepted a stale pre-park tenure");
    const auto third = submit(reader, workers, 2);
    const auto child_wait = workers.arm_claim_wait(0, *a, ParallelWorkers::WaitQueue::Injection);
    check(child_wait && workers.commit_claim_park(0, *a, *child_wait),
          "parent did not park on its still-live nested child");
    const auto c = workers.try_take_claim(0);
    check(c && c->task() == third.task, "one-worker replay did not reach the exact third issue");
    terminal(reader, workers, third, 0, *c, 18);
    check(workers.notify_claim(*child_wait), "exact parent wait did not wake after its child terminal");
    const auto parent = workers.try_take_claim(0);
    check(parent && parent->immediately_after(*a), "parent did not recover an exact fresh tenure after child completion");
    terminal(reader, workers, first, 0, *parent, 22);
    reader.finish(0);
    check(!workers.try_take_claim(0), "qualified replay has extra strict work");
    refused([&] { (void)reader.encode(); });
}

std::vector<std::uint8_t> seal(const pt::Capture& archive) {
    pt::Journal out(archive.manifest, records);
    for (const auto& event : archive.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return event.operation; }), "cannot write mutated receipt");
    }
    check(out.finish(archive.outcome), "cannot close mutated receipt");
    return out.encode();
}

void malformed(const pt::Capture& valid) {
    for (unsigned scenario = 0; scenario < 7; ++scenario) {
        auto bad = valid;
        if (scenario == 0) bad.events.pop_back();
        else if (scenario == 1) bad.events.push_back(bad.events.back());
        else if (scenario == 2) ++bad.events[2].operation.object;
        else if (scenario == 3) bad.events[3].operation.result -= 2;
        else if (scenario == 4) bad.outcome = 1;
        else if (scenario == 5) {
            std::swap(bad.events[4], bad.events[5]); // live child remains open behind its parent terminal
            bad.events[4].operation.site = 18;
            bad.events[5].operation.site = 22; // other checks still see legal time
        } else {
            bad.events[3].operation.object = bad.events[0].operation.object;
            bad.events[4].operation.object = bad.events[0].operation.object; // paired identity but wrong scope owner
        }
        ParallelWorkers workers(1, 2, mode);
        // No root claim and no coordinator ID are needed to refuse a bad
        // archive, so constructor failure cannot follow task publication.
        refused([&] { (void)Table::admit_archive(seal(bad), manifest, records, 2); });
        check(!workers.try_take_claim(0), "bad complete archive submitted or retained actual strict work");
    }
}

void short_credit() {
    ParallelWorkers workers(1, 2, mode);
    Table blocked(manifest, 3, 2, bind(workers));
    const auto first = submit(blocked, workers, 0);
    const auto second = children[1];
    // One terminal is outstanding and one record remains; the second
    // issuance needs its issue and terminal together.
    refused([&] { (void)blocked.prepare_issue(second, {0, 2, 2, true, true}); });
    refused([&] { (void)blocked.encode(); });
    const auto owner = workers.try_take_claim(0);
    check(owner && owner->task() == first.task && workers.complete_claim(0, *owner) &&
          !workers.try_take_claim(0), "short credit published a second child or changed the first one");
}

void retired_scope_owner() {
    ParallelWorkers workers(1, 2, mode);
    Table table(manifest, records, 2, bind(workers));
    const auto first = submit(table, workers, 0);
    const auto a = workers.try_take_claim(0);
    check(a && a->task() == first.task, "retired-scope fixture did not take first child");
    terminal(table, workers, first, 0, *a, 12);

    // Scope 2 no longer has any active table slots, but its original
    // owner is still pinned for the lifetime of the run.
    const auto issue = Table::Issue{0, 4, 2, 15, 4, 8, 22, 1, true};
    const auto lease = table.prepare_issue(issue, {0, 4, 2, true, true});
    const auto native = workers.submit(2);
    check(native.has_value(), "retired-scope fixture did not queue second child");
    table.publish_issue(lease, *native);
    const auto b = workers.try_take_claim(0);
    check(b && b->task() == *native, "retired-scope fixture did not take new owner");
    const auto mismatched = Table::Issue{2, 2, 3, 17, 6, 9, 22, 0, true};
    refused([&] { (void)table.prepare_issue(mismatched, {2, 2, 3, true, true}); });
    check(workers.owns_claim(0, *b) && workers.complete_claim(0, *b) && !workers.try_take_claim(0),
          "retired scope rebinding changed its active contender or submitted work");
    refused([&] { (void)table.encode(); });
}

void verify() {
    ParallelWorkers workers(2, 2, mode);
    Table capture(manifest, records, 2, bind(workers));
    const auto observed = two_workers(capture, workers);
    check(observed.completed == 3 && observed.stale == 1, "not all distinct terminals were checked");
    const auto bytes = capture.encode();
    const auto decoded = pt::decode(bytes, manifest, records);
    check(decoded.events.size() == 6 && decoded.events[2].operation.task == 2 &&
          decoded.events[3].operation.occurrence == 3 && decoded.events[4].operation.task == 3 && decoded.events[5].operation.task == 1,
          "out-of-issue-order strict terminal did not establish the archive order");
    replay_once(bytes);
    malformed(decoded);
    short_credit();
    retired_scope_owner();

    auto corrupt = decoded;
    corrupt.events[2].operation.result ^= 1;
    auto admitted = Table::admit_archive(seal(corrupt), manifest, records, 2);
    ParallelWorkers altered(2, 2, mode);
    Table rejected(std::move(admitted), bind(altered));
    (void)two_workers(rejected, altered, Variant::BadTerminal);
    for (const auto fault : {Variant::ReusedSlot, Variant::CrossRun, Variant::LostPublish,
                             Variant::PrematureParent, Variant::WrongScopeOwner}) {
        ParallelWorkers denied(2, 2, mode);
        Table capture_denied(manifest, records, 2, bind(denied));
        (void)two_workers(capture_denied, denied, fault);
        refused([&] { (void)capture_denied.encode(); });
    }
    std::cout << "actual_strict_issues=3 overlap_live_receipts=2 out_of_order_terminals=1 reused_slots=1 "
                 "one_worker_park_replays=1 detached_admitted_capsule=1 duplicate_bind_refusal=1 "
                 "bad_archives_before_admission=7 late_or_foreign_refusals=3 "
                 " structured_parent_or_scope_refusals=3 "
                 "bad_scalar_precommit=1 short_shared_credit=1 vm_hook=not-qualified\n";
}
} // namespace

int main() try {
    verify();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
