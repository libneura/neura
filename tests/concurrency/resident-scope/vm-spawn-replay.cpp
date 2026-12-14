#include "nvm/machine.hpp"
#include "nvm/resident_vm_spawn_replay.hpp"
#include "nvm/trace_file.hpp"

#include <fstream>
#include <iostream>
#include <tuple>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Run = nvm::ResidentVmSpawnReplay;
const std::array<std::string, 1> arguments{"offset"};
void check(bool v, const char* msg) { if (!v) throw std::runtime_error(msg); }
template<class F> void refused(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("resident VM accepted a forbidden replay");
}
nvm::RunLimits limits(unsigned children = 1) {
    nvm::RunLimits out;
    out.scheduler_execution = nvm::SchedulerExecution::ResidentScope;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.task_quantum = 1;
    out.max_steps = 100'000;
    out.max_tasks = children + 1;
    return out;
}
std::span<const std::string> args(bool input) { return std::span(arguments).first(input ? 1 : 0); }

enum class End { Success, IssueRefused, TerminalRefused, Abandon };
void drive(Run& run, bool input, End end = End::Success, unsigned slice = 7) {
    nvm::Execution vm(run.image(), args(input), limits(), run);
    const auto rejection = [&] {
        const auto before = run.last_cut();
        check(before && vm.resident_spawn_cut() == *before && run.failed(),
              "replay refusal crossed the VM's actual prepublication snapshot");
        if (end == End::IssueRefused)
            check(before->next == 1 && before->submitted == 1 && before->tasks[1] == UINT64_MAX &&
                  before->queued[0] == UINT64_MAX && before->child_scope == 0, "changed Spawn published child or queue");
        else
            check(end == End::TerminalRefused && before->parent_wait == 1 && before->strict_parent_wait &&
                  before->owning_claim == 1 && before->frame_count == 1 && !before->retired && !before->wakes,
                  "bad terminal retired a child, cleaned its frame, or woke parent");
        refused([&] { (void)vm.advance(); });
        refused([&] { (void)run.encode(); });
    };
    try {
        for (unsigned i = 0; i < 10'000; ++i) {
            if (const auto event = vm.advance_slice(slice)) {
                const auto s = vm.resident_scope_stats();
                check(end == End::Success && event->kind == nvm::Event::Kind::Completed && !event->status && s &&
                      s->submitted == 2 && s->completed == 2 && s->workers_started == 1 && s->workers_joined == 1 &&
                      s->worker_child_graphs && s->join_parks == 1 && s->woken == 1 && !s->stopped_claims &&
                      s->rooted_worker_blocks == s->returned_frame_packets, "real resident child and parked Join not completed");
                return;
            }
            if (end == End::Abandon && run.last_cut()) {
                check(vm.resident_spawn_cut().submitted == 2, "abandonment did not leave an actually issued child");
                refused([&] { (void)run.encode(); });
                return;
            }
        }
    } catch (const pt::InvalidCapture&) { rejection(); return; }
    catch (const std::invalid_argument&) { rejection(); return; }
    throw std::runtime_error("resident VM exceeded its fixture budget");
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, std::max<std::size_t>(6, c.events.size()));
    for (const auto& e : c.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return e.operation; }), "cannot reseal changed fixture");
    }
    check(out.finish(c.outcome), "cannot finish changed fixture");
    return out.encode();
}

void verify(std::span<const std::uint8_t> raw) {
    for (const bool input : {false, true}) {
        Run capture(raw, input, std::size_t{4});
        drive(capture, input);
        const auto archive = capture.encode();
        const auto c = pt::decode(archive, capture.manifest(), 4);
        std::optional<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> site;
        const auto& image = capture.image();
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto& fn = image.functions[f];
            for (std::uint32_t b = 0; b < fn.blocks.size(); ++b) for (const auto& exit : fn.blocks[b].exits)
                if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Spawn)
                    site.emplace(f, b, exit.target);
        }
        check(site && c.events.size() == 2 && c.events[0].operation.kind == pt::Kind::spawn &&
              c.events[0].operation.site == ((std::uint64_t(std::get<0>(*site)) << 32) | std::get<1>(*site)) &&
              c.events[0].operation.input >> 32 == std::get<2>(*site) && c.events[0].operation.occurrence == 1 &&
              c.events[1].operation.kind == pt::Kind::terminal && c.events[1].operation.task == 1 &&
              c.events[1].operation.result == (input ? 47563 : 34441),
              "archive does not match actual SDK site or independent i32 return");
        Run replay(raw, input, archive);
        drive(replay, input, End::Success, 1);
        check(replay.incarnation() && replay.incarnation() != capture.incarnation(), "replay reused old coordinator");
        refused([&] { Run wrong_input(raw, !input, archive); });
        const auto old_native = nvm::record(image, {}, args(input), limits());
        auto reference = limits();
        reference.scheduler_execution = nvm::SchedulerExecution::Reference;
        const auto old_reference = nvm::record(image, {}, args(input), reference);
        check(old_reference.outcome.completed && !old_reference.outcome.status &&
              nvm::write_trace(old_reference) == nvm::write_trace(old_native) &&
              nvm::replay(image, old_native, args(input), reference).matches, "ordinary legacy changed");

        for (unsigned mutation = 0; mutation < 8; ++mutation) {
            auto bad = c;
            auto& issue = bad.events[0].operation;
            auto& result = bad.events[1].operation;
            if (mutation == 0) { ++issue.object; ++result.object; }
            else if (mutation == 1) ++issue.site;
            else if (mutation == 2) issue.input ^= (std::uint64_t{1} << 32);
            else if (mutation == 3) issue.input ^= 1;
            else if (mutation == 4) result.result ^= 1;
            else if (mutation == 5) ++result.site;
            const bool erased = mutation >= 6;
            if (erased) bad.events.erase(bad.events.begin() + (mutation == 6 ? 0 : 1));
            auto bytes = seal(bad);
            if (erased) refused([&] { Run rejected(raw, input, bytes); });
            else { Run rejected(raw, input, bytes); drive(rejected, input, mutation < 4 ? End::IssueRefused : End::TerminalRefused); }
        }
        for (const std::size_t cap : {0u, 1u}) {
            Run short_record(raw, input, cap);
            drive(short_record, input, End::IssueRefused);
        }
        Run native_lost(raw, input, 4, Run::Stop::AfterSpawnGrant);
        drive(native_lost, input, End::IssueRefused);
        Run terminal_lost(raw, input, 4, Run::Stop::AfterReturnPreparation);
        drive(terminal_lost, input, End::TerminalRefused);
        Run abandoned(raw, input, std::size_t{4});
        drive(abandoned, input, End::Abandon, 1);
        refused([&] { (void)abandoned.encode(); });
    }
    std::cout << "real_sdk_spawns=2 real_child_terminals=2 fresh_single_worker_replays=2 wrong_event_precommit=12"
                 " missing_event_preattach=4 cap_refusals=4 native_denied_before_spawn=2"
                 " abandoned_after_real_spawn=2 abandoned_at_prepared_terminal=2 legacy_exact=2 m6=not-qualified\n";
}
enum class Cut { None, SecondIssue, FirstTerminal, SecondTerminal };
void drive_siblings(Run& run, const std::vector<std::string>& input, bool second_first,
                    Cut expected = Cut::None, unsigned slice = 0) {
    nvm::Execution vm(run.image(), input, limits(2), run);
    const auto refused_at_cut = [&] {
        const auto before = run.last_cut();
        check(before && *before == vm.resident_spawn_cut() && run.failed(), "sibling refusal changed actual VM state");
        check(before->tasks[0] == 0 && before->tasks[1] == 1, "earlier independently issued task lost");
        if (expected == Cut::SecondIssue) {
            check(before->next == 2 && before->submitted == 2 && before->live == 2 && before->child_scope == 1 &&
                  before->tasks[2] == UINT64_MAX && before->continuations[1] && !before->retired && !before->wakes,
                  "bad second issue published a task, consumed its sibling, or changed the root");
        } else if (expected == Cut::FirstTerminal || expected == Cut::SecondTerminal) {
            check(before->next == 3 && before->submitted == 3 && before->tasks[2] == 2 &&
                  before->frame_count == 1 && before->strict_parent_wait && !before->parent_value_initialized,
                  "bad terminal changed frame, real claims, or root wait");
            if (expected == Cut::FirstTerminal) {
                check(before->owning_claim == (second_first ? 2 : 1) && before->live == 3 &&
                      before->child_scope == 2 && before->parent_wait == 1 && !before->retired && !before->wakes &&
                      before->results[1] == 0 && before->results[2] == 0 &&
                      before->continuations[1] && before->continuations[2],
                      "first terminal did not fence two genuinely live siblings and original root Join");
            } else {
                check(second_first && before->owning_claim == 1 && before->child_scope == 1 &&
                      before->parent_wait == 1 && before->retired == 1 && !before->wakes &&
                      before->results[2] == 1316 && before->continuations[2] == 0,
                      "other-child terminal failed to retain its own actual result without waking root");
            }
        } else throw std::runtime_error("unexpected limb refused");
        refused([&] { (void)vm.advance(); });
        refused([&] { (void)run.encode(); });
    };
    try {
        for (unsigned i = 0; i < 100'000; ++i) {
            const auto event = slice ? vm.advance_slice(slice) : std::optional<nvm::Event>(vm.advance());
            if (!event) continue;
            const auto s = vm.resident_scope_stats();
            check(expected == Cut::None && event->kind == nvm::Event::Kind::Completed && !event->status &&
                  s && s->submitted == 3 && s->completed == 3 && s->workers_started == 1 && s->workers_joined == 1 &&
                  s->worker_child_graphs && s->join_parks == (second_first ? 1u : 2u) &&
                  s->woken == s->join_parks && !s->stopped_claims &&
                  s->rooted_worker_blocks == s->returned_frame_packets, "actual siblings or Join topology did not complete");
            return;
        }
    } catch (const pt::InvalidCapture&) { refused_at_cut(); return; }
    catch (const std::invalid_argument&) { refused_at_cut(); return; }
    throw std::runtime_error("actual sibling VM exceeded fixture budget");
}

void verify_siblings(std::span<const std::uint8_t> raw) {
    for (const bool second_first : {true, false}) {
        const std::vector<std::string> input = second_first ? std::vector<std::string>{} :
                                                        std::vector<std::string>{"different", "schedule"};
        Run capture(raw, input, 4);
        drive_siblings(capture, input, second_first);
        const auto archive = capture.encode();
        const auto c = pt::decode(archive, capture.manifest(), 4);
        check(c.events.size() == 4, "sibling archive omitted an independent issue or terminal");
        const auto& first = c.events[0].operation;
        const auto& second = c.events[1].operation;
        const auto& a = c.events[2].operation;
        const auto& b = c.events[3].operation;
        check(first.kind == pt::Kind::spawn && first.occurrence == 1 &&
              second.kind == pt::Kind::spawn && second.occurrence == 2 && first.object == second.object &&
              first.site != second.site && static_cast<std::uint32_t>(first.input) == (second_first ? 5u : static_cast<std::uint32_t>(-2048)) &&
              static_cast<std::uint32_t>(second.input) == (second_first ? 11u : 7u) &&
              a.kind == pt::Kind::terminal && b.kind == pt::Kind::terminal && a.task == (second_first ? 2u : 1u) &&
              b.task == (second_first ? 1u : 2u) && a.result == (second_first ? 1316u : static_cast<std::uint32_t>(-743)) &&
              b.result == (second_first ? 17990u : 17992u), "logical sibling results/order disagree with independent computation");
        Run replay(raw, input, archive);
        drive_siblings(replay, input, second_first, Cut::None, 3);
        check(replay.incarnation() != capture.incarnation(), "sibling replay reused old strict incarnation");
        Run sliced_capture(raw, input, 4);
        drive_siblings(sliced_capture, input, second_first, Cut::None, 17);
        check(sliced_capture.encode() == archive, "slice limits changed the typed archive bytes");
        Run whole_replay(raw, input, archive);
        drive_siblings(whole_replay, input, second_first);
        refused([&] { Run incompatible(raw, std::vector<std::string>{"different", "Schedule"}, archive); });
        auto reference = limits(2);
        reference.scheduler_execution = nvm::SchedulerExecution::Reference;
        const auto legacy = nvm::record(capture.image(), {}, input, reference);
        const auto native = nvm::record(capture.image(), {}, input, limits(2));
        check(native.outcome.completed && !native.outcome.status && nvm::write_trace(legacy) == nvm::write_trace(native) &&
              nvm::replay(capture.image(), native, input, reference).matches, "legacy sibling bytes or workerless replay changed");

        if (!second_first) continue;
        for (unsigned mode = 0; mode < 4; ++mode) {
            auto wrong = limits(2);
            if (mode == 0) wrong.scheduler_execution = nvm::SchedulerExecution::ResidentScopePair;
            if (mode == 1) wrong.scheduler_execution = nvm::SchedulerExecution::ResidentScopeChannels;
            if (mode == 2) --wrong.max_handles;
            if (mode == 3) --wrong.max_stack_cells;
            Run reject(raw, input, archive);
            refused([&] { nvm::Execution vm(reject.image(), input, wrong, reject); });
            check(!reject.incarnation() && !reject.last_cut(), "incompatible profile created a strict worker/run");
        }
        for (unsigned m = 0; m < 8; ++m) {
            auto changed = c;
            Cut cut = m < 3 ? Cut::SecondIssue : m < 6 ? Cut::FirstTerminal : Cut::SecondTerminal;
            auto& issue = changed.events[1].operation;
            auto& terminal = changed.events[2].operation;
            if (m == 0) issue.input ^= 1; // Exact scalar envelope bits.
            if (m == 1) issue.input ^= std::uint64_t{1} << 32; // Callee.
            if (m == 2) issue.site ^= 1; // Ordinary Spawn site.
            if (m == 3) terminal.result ^= 1;
            if (m == 4) ++terminal.site;
            if (m == 5) {
                // Valid grammar, but the opposite legal-looking child order
                // cannot consume the current actual child's receipt.
                std::swap(changed.events[2].operation, changed.events[3].operation);
                std::swap(changed.events[2].operation.site, changed.events[3].operation.site);
            }
            if (m == 6) changed.events[3].operation.result ^= 1;
            if (m == 7) ++changed.events[3].operation.site;
            const auto bytes = seal(changed);
            Run reject(raw, input, bytes);
            drive_siblings(reject, input, second_first, cut, 1);
        }
        for (std::size_t row = 0; row < c.events.size(); ++row) {
            auto missing = c;
            missing.events.erase(missing.events.begin() + static_cast<std::ptrdiff_t>(row));
            const auto bytes = seal(missing);
            refused([&] { Run reject(raw, input, bytes); });
        }
        for (std::size_t cap : {2u, 3u}) {
            Run short_capture(raw, input, cap);
            drive_siblings(short_capture, input, second_first, Cut::SecondIssue, 1);
        }
        Run denied_issue(raw, input, 4, Run::Stop::AfterSpawnGrant);
        drive_siblings(denied_issue, input, second_first, Cut::SecondIssue);
        Run lost_second(raw, input, 4, Run::Stop::AfterReturnPreparation);
        drive_siblings(lost_second, input, second_first, Cut::FirstTerminal);
        Run other_receipt(raw, input, 4, Run::Stop::SubstituteSiblingClaim);
        drive_siblings(other_receipt, input, second_first, Cut::FirstTerminal);
        Run stale_same_task(raw, input, 4, Run::Stop::StaleClaim);
        drive_siblings(stale_same_task, input, second_first, Cut::FirstTerminal);
    }
    std::cout << "real_siblings=2 overlap_schedules=2 out_of_issue_completion=1 fresh_w1_replays=4"
                 " sliced_capture_byte_exact=2 wrong_precommit=8 missing_preattach=4 short_capacity_with_live_sibling=2"
                 " lost_issue_or_terminal=2 wrong_live_receipt=1 stale_actual_tenure=1 incompatible_profile=4 legacy_exact=2 m6=not-qualified\n";
}
struct CohortOutcome {
    std::uint64_t steps;
    nvm::ResidentScopeStats stats;
};
CohortOutcome drive_close(Run& run, bool capture, unsigned slice, bool refuse_close = false,
                         bool expected_unwitnessed = false) {
    auto l = limits(2);
    l.scheduler_execution = capture ? nvm::SchedulerExecution::ResidentScopePairChannels
                                    : nvm::SchedulerExecution::ResidentScopeChannels;
    nvm::Execution vm(run.image(), {}, l, run);
    const auto verify_refusal = [&]() -> CohortOutcome {
        const auto before = run.last_cut();
        if (expected_unwitnessed) {
            const auto s = vm.resident_scope_stats();
            check(run.failed() && s && s->completed == 3 && !s->channel_pair_overlaps,
                  "unwitnessed capture did not stop after the genuine single-step VM run");
        } else {
            check(refuse_close && run.failed() && before && *before == vm.resident_spawn_cut() &&
                  before->receivers == 2 && !before->channel_closed && !before->wakes &&
                  before->receiver_tasks[0] == 1 && before->receiver_tasks[1] == 2 &&
                  before->receiver_ticks[0] < before->receiver_ticks[1] && before->owning_claim == 0,
                  "close refusal changed frame, waiter FIFO, strict wake, or channel state");
        }
        refused([&] { (void)vm.advance(); });
        refused([&] { (void)run.encode(); });
        return {};
    };
    try {
        for (unsigned i = 0; i < 100'000; ++i) {
            const auto event = slice ? vm.advance_slice(slice) : std::optional<nvm::Event>(vm.advance());
            if (!event) continue;
            const auto s = vm.resident_scope_stats();
            check(!refuse_close && !expected_unwitnessed && event->kind == nvm::Event::Kind::Completed &&
                  !event->status && s && s->submitted == 3 && s->completed == 3 && s->receive_parks == 2 &&
                  s->channel_closed == 2 && s->late_channel_wakes_refused == 2 &&
                  s->worker_child_graphs && s->rooted_worker_blocks == s->returned_frame_packets &&
                  !s->stopped_claims && !s->stopped_channel_waits &&
                  s->workers_started == (capture ? 2u : 1u) && s->workers_joined == s->workers_started &&
                  (capture ? (s->channel_pair_overlaps && !s->channel_pair_peer_revoked &&
                              s->channel_pair_peer_retired == s->channel_pair_overlaps)
                           : (!s->pairs_issued && !s->channel_pair_overlaps)),
                  "real worker provenance or cohort lifecycle did not hold");
            return {vm.steps(), *s};
        }
    } catch (const pt::InvalidCapture&) { return verify_refusal(); }
    catch (const std::invalid_argument&) { return verify_refusal(); }
    throw std::runtime_error("cohort exceeded its finite fixture budget");
}

void verify_close(std::span<const std::uint8_t> raw) {
    using K = nvm::ResidentCloseEvent::Kind;
    Run capture(Run::CloseCohort{}, raw, std::size_t{10});
    const auto w2 = drive_close(capture, true, 0);
    const auto archived = capture.encode();
    const auto decoded = pt::decode(archived, capture.manifest(), 10);
    const auto index = [&](K k) {
        const auto i = std::ranges::find_if(decoded.events, [&](const auto& e) {
            return e.operation.kind == pt::Kind::shared && e.operation.phase == static_cast<unsigned>(k);
        });
        check(i != decoded.events.end(), "missing canonical channel row");
        return static_cast<std::size_t>(i - decoded.events.begin());
    };
    const auto close = index(K::Close);
    const auto park = index(K::Park);
    check(decoded.events.size() == 10 && decoded.events.front().operation.phase == static_cast<unsigned>(K::Open),
          "incomplete real cohort archive");
    for (const auto& w : w2.stats.first_channel_pair) {
        check(w.task && w.outcome == nvr::SchedulerOutcome::Closed &&
            std::ranges::any_of(std::span(decoded.events).subspan(close + 1, 2), [&](const auto& e) {
                const auto& op = e.operation;
                return op.phase == static_cast<unsigned>(K::Wake) && op.input == w.task &&
                       op.occurrence == w.park_tick && op.object == w.channel;
            }) && std::ranges::any_of(decoded.events, [&](const auto& e) {
                return e.operation.kind == pt::Kind::terminal && e.operation.task == w.task &&
                       e.operation.result == (w.task == 1 ? 131u : 142u);
            }), "pair witness is not this archive's actual parked/woken/returned task");
    }
    check(w2.stats.first_channel_pair[0].task != w2.stats.first_channel_pair[1].task, "duplicated concurrent worker witness");
    for (unsigned slice : {0u, 1u, 7u}) {
        Run replay(Run::CloseCohort{}, raw, archived);
        const auto w1 = drive_close(replay, false, slice);
        check(w1.steps == w2.steps && replay.incarnation() != capture.incarnation(),
              "replay did not use a fresh actual single worker, or changed logical work");
    }
    Run sliced(Run::CloseCohort{}, raw, std::size_t{10});
    check(drive_close(sliced, true, 7).steps == w2.steps && sliced.encode() == archived, "W2 slicing changed archive bytes");
    Run no_overlap(Run::CloseCohort{}, raw, std::size_t{10});
    (void)drive_close(no_overlap, true, 1, false, true);

    auto changed = decoded;
    for (auto& row : std::span(changed.events).subspan(close, 3)) ++row.operation.site;
    Run wrong_tick(Run::CloseCohort{}, raw, seal(changed));
    (void)drive_close(wrong_tick, false, 3, true);
    for (const auto bad_row : {park, close + 2, decoded.events.size() - 1}) {
        changed = decoded;
        changed.events.erase(changed.events.begin() + static_cast<std::ptrdiff_t>(bad_row));
        refused([&] { Run reject(Run::CloseCohort{}, raw, seal(changed)); });
    }
    changed = decoded;
    ++changed.events[close + 2].operation.occurrence;
    refused([&] { Run reject(Run::CloseCohort{}, raw, seal(changed)); });
    for (const std::size_t cap : {7u, 8u, 9u}) {
        Run short_capacity(Run::CloseCohort{}, raw, cap);
        (void)drive_close(short_capacity, true, 7, true);
    }

    auto pair = limits(2);
    pair.scheduler_execution = nvm::SchedulerExecution::ResidentScopePairChannels;
    auto reference = pair;
    reference.scheduler_execution = nvm::SchedulerExecution::Reference;
    const auto old_pair = nvm::record(capture.image(), {}, {}, pair);
    const auto old_reference = nvm::record(capture.image(), {}, {}, reference);
    check(old_pair.outcome.completed && !old_pair.outcome.status &&
          nvm::write_trace(old_reference) == nvm::write_trace(old_pair) &&
          nvm::replay(capture.image(), old_pair, {}, reference).matches, "legacy close-cohort trace changed");
    std::cout << "real_capture_workers=2 witnessed_cohort_pair=" << w2.stats.channel_pair_overlaps
              << " paired_peers_retired=" << w2.stats.channel_pair_peer_retired
              << " replay_workers=1 replay_slices=3 scope_children=2 canonical_rows=10"
                 " malformed_preadmission=4 close_refused_before_mutation=4 unwitnessed_unsealable=1"
                 " legacy_exact=1 general_m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2 || (argc == 3 && (std::string_view(argv[2]) == "--siblings" || std::string_view(argv[2]) == "--close")), "expected compiled resident spawn fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "cannot read resident spawn fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(file)), {});
    if (argc == 3 && std::string_view(argv[2]) == "--close") verify_close(raw);
    else if (argc == 3) verify_siblings(raw);
    else verify(raw);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
