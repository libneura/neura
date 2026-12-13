#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <tuple>

namespace {

using namespace neura;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class VirtualClock final : public nvm::TaskClock {
public:
    explicit VirtualClock(bool deadline) : deadline_(deadline) {}
    std::int64_t now() override {
        // Cross the deadline only after real poll/host queries. No sleep,
        // wall-clock dependency or speculative worker access to this clock.
        if (deadline_ && ++reads_ == 8) now_ += 1'000'000'000;
        return now_;
    }
    void wait_until(std::int64_t deadline) override { now_ = deadline; }
    bool virtual_time() const override { return true; }

private:
    bool deadline_;
    unsigned reads_ = 0;
    std::int64_t now_ = 0;
};

class AlternatingChooser final : public nvm::ScheduleChooser {
public:
    std::size_t choose(std::uint64_t tick, std::size_t count) override {
        return tick % 3 == 0 ? count - 1 : 0;
    }
};

using EventKey = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t, std::uint64_t, std::string, std::string>;
class Observer final : public nvm::TaskObserver {
public:
    std::vector<EventKey> events;
    void event(const nvm::TaskEvent& e) override {
        events.emplace_back(e.kind, e.tick, e.task, e.other, e.detail, e.where);
    }
};

struct Observation {
    nvm::RunResult result;
    nvm::ScalarPairEvidence evidence;
    std::vector<EventKey> events;
    std::vector<std::uint64_t> schedule;
    std::string output;
};

Observation execute(const nvr::Image& image, std::uint64_t quantum, std::uint64_t steps,
                    bool experimental, bool deadline, bool overflow = false, unsigned fail_after = ~0U,
                    unsigned queued_workers = 0, unsigned probe = 0, bool many = false, bool call_budget = false,
                    bool alternate = false, unsigned overlap_workers = 2) {
    Observation out;
    out.evidence.simulate_startup_failure_after = fail_after;
    out.evidence.queued_workers = queued_workers;
    out.evidence.verify_initial_worker_barrier = probe == 1;
    out.evidence.verify_wait_for_result = probe == 1;
    out.evidence.verify_late_result = probe == 2;
    out.evidence.verify_reject_first_transition = probe == 3;
    out.evidence.exclusive_scalar_lease = probe >= 4;
    out.evidence.dual_scalar_escrow = probe == 5;
    out.evidence.overlapping_scalar_escrows = probe >= 6 && probe <= 9;
    out.evidence.verify_escrow_overlap = probe == 6 || probe == 9;
    out.evidence.overlap_worker_count = overlap_workers;
    out.evidence.yield_overlapping_scalar_prefixes = probe == 8 || probe == 9;
    out.evidence.verify_scalar_steal = probe == 9;
    out.evidence.verify_scalar_claim_isolation = probe == 10;
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    VirtualClock clock(deadline);
    nvm::Capabilities capabilities;
    capabilities.clock = true;
    nvm::StandardServices services(sink, error, input, capabilities);
    services.set_clock(&clock);
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    Observer observer;
    AlternatingChooser chooser;
    nvm::RunLimits limits;
    if (alternate) limits.chooser = &chooser;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_steps = steps;
    limits.profile = true;
    limits.observer = &observer;
    limits.schedule = &out.schedule;
    if (experimental) limits.scalar_pair_evidence = &out.evidence;
    const std::array<std::string, 5> args{"deadline", "overflow", "many", "call-budget", "many-with-deadline"};
    out.result = nvm::run(image, nvm::bind(image, providers),
                          std::span(args).first(call_budget ? 4 : many && deadline ? 5 : many ? 3 : overflow ? 2 : deadline ? 1 : 0),
                          limits, &clock);
    out.events = std::move(observer.events);
    out.output = sink.contents();
    return out;
}

nvm::Trace recorded(const nvr::Image& image, nvm::RunLimits limits, std::span<const std::string> args = {}) {
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    VirtualClock clock(false);
    nvm::Capabilities capabilities;
    capabilities.clock = true;
    nvm::StandardServices services(sink, error, input, capabilities);
    services.set_clock(&clock);
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    return nvm::record(image, nvm::bind(image, providers), args, limits, &clock);
}

void legacy_trace(const nvr::Image& image) {
    nvm::RunLimits normal;
    normal.tier = 0;
    normal.task_quantum = 1;
    nvm::ScalarPairEvidence evidence;
    auto lookahead = normal;
    lookahead.scalar_pair_evidence = &evidence;
    const auto reference = recorded(image, normal);
    const auto candidate = recorded(image, lookahead);
    check(nvm::write_trace(reference) == nvm::write_trace(candidate), "legacy trace encoding differs");
    check(nvm::replay(image, reference, {}, lookahead).matches &&
          nvm::replay(image, candidate, {}, normal).matches, "cross-replay failed");

    bool rejected = false;
    lookahead.tier = 1;
    try {
        nvm::Execution invalid(image, std::span<const std::string>{}, lookahead);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected, "unsupported lookahead configuration did not fail closed");
}

void same(const Observation& reference, const Observation& candidate) {
    const auto& a = reference.result;
    const auto& b = candidate.result;
    check(a.completed == b.completed && a.status == b.status && a.steps == b.steps &&
          a.host_requests == b.host_requests && a.function_steps == b.function_steps &&
          a.peak_heap_cells == b.peak_heap_cells && a.peak_tasks == b.peak_tasks,
          "run status or accounting differs");
    check(a.trap.kind == b.trap.kind && a.trap.reason == b.trap.reason &&
          a.trap.function == b.trap.function && a.trap.block == b.trap.block &&
          a.trap.detail == b.trap.detail && a.trap.callers == b.trap.callers,
          "trap identity differs");
    check(reference.events == candidate.events && reference.schedule == candidate.schedule &&
          reference.output == candidate.output, "reference schedule, events or output differ");
    const auto& evidence = candidate.evidence;
    check(evidence.worker_transitions + evidence.rejected_transitions <= evidence.blocks_committed &&
          evidence.worker_writes <= 128 * evidence.worker_transitions, "invalid worker delta accounting");
    const auto wanted = evidence.overlapping_scalar_escrows ? evidence.overlap_worker_count :
        evidence.exclusive_scalar_lease && !evidence.dual_scalar_escrow ? 1 :
        evidence.queued_workers ? evidence.queued_workers : 2;
    check(evidence.workers_started <= wanted && evidence.workers_started == evidence.workers_stopped &&
          (!evidence.pairs || evidence.workers_started == wanted),
          "run used an unbounded pool or did not join it");
    if (evidence.exclusive_scalar_lease) {
        check(evidence.pairs == 0 && evidence.queued_jobs == 0 &&
              evidence.peak_overlapping_escrows <= wanted && evidence.peak_overlap_graphs <= wanted &&
              evidence.overlap_native_yields <= evidence.leases_issued &&
              evidence.overlap_native_steals <= evidence.overlap_native_yields &&
              evidence.overlap_verified_steals <= evidence.overlap_native_steals &&
              evidence.escrow_packets_registered == evidence.escrow_packets_unpinned &&
              evidence.leases_issued == evidence.leases_settled && evidence.leases_issued <= 16 &&
              evidence.steps_reserved <= 4 * evidence.leases_issued &&
              evidence.steps_reserved == evidence.steps_retired + evidence.steps_returned &&
              evidence.steps_retired <= b.steps && evidence.blocks_committed <= evidence.steps_retired,
              "exclusive lease did not settle its exact reserved credits");
    } else if (evidence.queued_workers) {
        check(evidence.pairs == 0 && evidence.queued_jobs <= 32 &&
              evidence.peak_worker_leases <= wanted && evidence.acquired_jobs <= evidence.queued_jobs &&
              evidence.commits <= evidence.acquired_jobs && evidence.blocks_evaluated <= 4 * evidence.queued_jobs &&
              evidence.blocks_committed <= evidence.blocks_evaluated, "queued scalar budget differs");
    } else {
        check(evidence.pairs <= 8 && evidence.commits <= 2 * evidence.pairs &&
              evidence.both_committed_pairs <= evidence.pairs && evidence.blocks_evaluated <= 8 * evidence.pairs &&
              evidence.blocks_committed <= evidence.blocks_evaluated &&
              evidence.multi_block_slices <= evidence.commits, "probe work accounting differs");
    }
}

void verify_queued(const nvr::Image& image) {
    for (unsigned count : {1, 2, 4, 8}) {
        unsigned peak = 0, acquired = 0, late_jobs = 0, transitions = 0, writes = 0;
        for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
            const auto base = execute(image, quantum, 1'000'000, false, false, false, ~0U, 0, 0, true);
            for (unsigned probe : {0, 1, 2}) {
                const auto candidate = execute(image, quantum, 1'000'000, true, false, false, ~0U, count, probe, true);
                same(base, candidate);
                peak = std::max(peak, candidate.evidence.peak_worker_leases);
                acquired += candidate.evidence.acquired_jobs;
                late_jobs += candidate.evidence.late_jobs;
                transitions += candidate.evidence.worker_transitions;
                writes += candidate.evidence.worker_writes;
            }
        }
        std::cout << "queued " << count << " workers: peak " << peak << ", "
                  << acquired << " acquired, " << late_jobs << " late completions discarded, "
                  << transitions << " worker transition deltas, " << writes << " committed scalar writes\n";
        check(peak == count && acquired && late_jobs && transitions && writes,
              "queued-worker transition instrumentation was vacuous");
        for (auto max_steps : {120, 1'000'000}) {
            const auto base = execute(image, 1, max_steps, false, true);
            const auto candidate = execute(image, 1, max_steps, true, true, false, ~0U, count, 2);
            same(base, candidate);
        }
        if (count > 1) {
            const auto base = execute(image, 1, 1'000'000, false, false);
            const auto partial = execute(image, 1, 1'000'000, true, false, false, 1, count);
            same(base, partial);
            check(partial.evidence.workers_started == 1 && partial.evidence.workers_stopped == 1 &&
                  partial.evidence.queued_jobs == 0, "partial queued startup left a worker or a job");
        }
        nvm::RunLimits reference, enabled;
        reference.tier = enabled.tier = 0;
        reference.task_quantum = enabled.task_quantum = 1;
        nvm::ScalarPairEvidence replay_evidence;
        replay_evidence.queued_workers = count;
        enabled.scalar_pair_evidence = &replay_evidence;
        const auto before = recorded(image, reference);
        const auto after = recorded(image, enabled);
        const auto recorded_jobs = replay_evidence.queued_jobs;
        check(nvm::write_trace(before) == nvm::write_trace(after) &&
              nvm::replay(image, before, {}, enabled).matches &&
              nvm::replay(image, after, {}, reference).matches, "queued legacy traces differ");
        check(recorded_jobs && replay_evidence.queued_jobs > recorded_jobs,
              "queued record or replay never admitted any jobs");
    }
}

void verify_exclusive_lease(const nvr::Image& image) {
    unsigned issued = 0, reserved = 0, retired = 0, refunded = 0, traps = 0, scalar_writes = 0;
    const auto collect = [&](const Observation& candidate) {
        const auto& e = candidate.evidence;
        issued += e.leases_issued;
        reserved += e.steps_reserved;
        retired += e.steps_retired;
        refunded += e.steps_returned;
        traps += e.terminal_lease_traps;
        scalar_writes += e.worker_writes;
    };
    for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
        for (auto steps : {50, 120, 1'000'000}) {
            for (bool deadline : {false, true}) {
                const auto base = execute(image, quantum, steps, false, deadline);
                const auto leased = execute(image, quantum, steps, true, deadline, false, ~0U, 0, 4);
                same(base, leased);
                collect(leased);
            }
        }
    }
    const auto base_trap = execute(image, 1, 1'000'000, false, false, true);
    const auto lease_trap = execute(image, 1, 1'000'000, true, false, true, ~0U, 0, 4);
    same(base_trap, lease_trap);
    check(lease_trap.evidence.terminal_lease_traps == 1 && lease_trap.evidence.steps_returned,
          "terminal worker trap did not settle credits");
    collect(lease_trap);
    const auto base_call = execute(image, 1, 1'000'000, false, false, false, ~0U, 0, 0, false, true);
    const auto leased_call = execute(image, 1, 1'000'000, true, false, false, ~0U, 0, 4, false, true);
    same(base_call, leased_call);
    check(base_call.result.trap.kind == nvm::TrapKind::StepLimit &&
          base_call.result.trap.detail.starts_with("8 steps per call") && leased_call.evidence.leases_issued,
          "per-call limit or worker lease was not exercised");
    collect(leased_call);
    check(issued && reserved > issued && retired > issued && refunded && traps && scalar_writes,
          "multi-block exclusive lease evidence was vacuous");

    nvm::RunLimits reference, enabled;
    reference.tier = enabled.tier = 0;
    reference.task_quantum = enabled.task_quantum = 1;
    nvm::ScalarPairEvidence recorder;
    recorder.exclusive_scalar_lease = true;
    enabled.scalar_pair_evidence = &recorder;
    const auto baseline = recorded(image, reference);
    const auto leased = recorded(image, enabled);
    const auto recorded_leases = recorder.leases_issued;
    check(nvm::write_trace(baseline) == nvm::write_trace(leased) &&
          nvm::replay(image, baseline, {}, enabled).matches &&
          nvm::replay(image, leased, {}, reference).matches &&
          recorded_leases > 0 && recorder.leases_issued > recorded_leases,
          "exclusive lease legacy trace divergence or vacuous replay");

    nvm::ScalarPairEvidence limited;
    limited.exclusive_scalar_lease = true;
    enabled.scalar_pair_evidence = &limited;
    {
        nvm::Execution execution(image, std::span<const std::string>{}, enabled);
        for (unsigned i = 0; i < 200 && !limited.leases_issued; ++i) {
            const auto start = execution.steps();
            check(!execution.advance_slice(1), "unexpected host event before one-step lease");
            check(execution.steps() - start <= 1, "exclusive lease overshot caller slice budget");
        }
        check(limited.leases_issued == 1 && limited.leases_settled == 1 &&
              limited.steps_reserved == 1 && limited.steps_retired == 1 && !limited.workers_stopped,
              "one-step slice did not execute exactly one reserved lease step");
    }
    check(limited.workers_stopped == 1, "exclusive slice abandonment left its worker live");

    const auto base = execute(image, 1, 1'000'000, false, false);
    const auto failed_start = execute(image, 1, 1'000'000, true, false, false, 0, 0, 4);
    same(base, failed_start);
    check(!failed_start.evidence.leases_issued && !failed_start.evidence.steps_reserved,
          "failed exclusive worker startup reserved credits or transferred a frame");

    std::cout << issued << " exclusive leases; " << reserved << " credits reserved, " << retired
              << " retired, " << refunded << " returned; " << traps << " terminal trap(s); "
              << scalar_writes << " scalar writes confirmed\n";
}

void verify_dual_escrow(const nvr::Image& image) {
    unsigned waves = 0, secondary = 0, refunded = 0, discarded = 0, writes = 0;
    for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
        for (bool deadline : {false, true}) {
            for (auto limit : {50, 120, 1'000'000}) {
                const auto base = execute(image, quantum, limit, false, deadline);
                const auto dual = execute(image, quantum, limit, true, deadline, false, ~0U, 0, 5);
                same(base, dual);
                waves += dual.evidence.dual_waves;
                secondary += dual.evidence.secondary_steps_retired;
                refunded += dual.evidence.steps_returned;
                discarded += dual.evidence.secondary_frames_discarded;
                writes += dual.evidence.worker_writes;
                check(dual.evidence.leases_issued == 2 * dual.evidence.dual_waves &&
                      dual.evidence.secondary_frames_dispatched <= dual.evidence.dual_waves,
                      "a paired lease did not settle to exactly one legal secondary dispatch");
            }
        }
    }
    const auto base = execute(image, 1, 1'000'000, false, false, true);
    const auto trapped = execute(image, 1, 1'000'000, true, false, true, ~0U, 0, 5);
    same(base, trapped);
    check(trapped.evidence.terminal_lease_traps == 1 && trapped.evidence.secondary_frames_discarded,
          "primary trap did not settle the undispatched peer");
    refunded += trapped.evidence.steps_returned;
    discarded += trapped.evidence.secondary_frames_discarded;
    check(waves && secondary && refunded && discarded && writes, "dual escrow evidence was vacuous");

    nvm::RunLimits normal, probe;
    normal.tier = probe.tier = 0;
    normal.task_quantum = probe.task_quantum = 1;
    nvm::ScalarPairEvidence evidence;
    evidence.exclusive_scalar_lease = evidence.dual_scalar_escrow = true;
    probe.scalar_pair_evidence = &evidence;
    const auto original = recorded(image, normal);
    const auto paired = recorded(image, probe);
    const auto recorded_waves = evidence.dual_waves;
    check(nvm::write_trace(original) == nvm::write_trace(paired) &&
          nvm::replay(image, original, {}, probe).matches && nvm::replay(image, paired, {}, normal).matches &&
          recorded_waves && evidence.dual_waves > recorded_waves, "dual escrow legacy replay diverged or did no work");
    std::cout << waves << " exclusive dual waves; " << secondary << " steps retired at secondary dispatches; "
              << refunded << " credits returned; " << discarded << " secondary leases discarded; "
              << writes << " scalar writes installed\n";
}


void verify_overlapping_escrows(const nvr::Image& image) {
    unsigned independent = 0, witnessed = 0, dispatched = 0, retired = 0, refunded = 0, revoked = 0;
    for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
        for (bool deadline : {false, true}) {
            for (auto limit : {50, 120, 150, 151, 170, 1'000'000}) {
                const auto base = execute(image, quantum, limit, false, deadline, false, ~0U, 0, 0, true);
                for (unsigned probe : {6, 7}) {
                    const auto opt = execute(image, quantum, limit, true, deadline, false, ~0U, 0, probe, true);
                    same(base, opt);
                    independent += opt.evidence.independent_turns;
                    witnessed += opt.evidence.overlap_verified;
                    dispatched += opt.evidence.overlap_frames_dispatched;
                    retired += opt.evidence.steps_retired;
                    refunded += opt.evidence.steps_returned;
                    revoked += opt.evidence.overlap_budget_revocations;
                    check(opt.evidence.overlap_verified <= opt.evidence.independent_turns &&
                          opt.evidence.overlap_frames_dispatched <= opt.evidence.leases_issued,
                          "overlap instrumentation or lease generations were not bounded");
                }
            }
        }
    }
    const auto base = execute(image, 1, 1'000'000, false, false, false, ~0U, 0, 0, true);
    const auto failed = execute(image, 1, 1'000'000, true, false, false, 1, 0, 6, true);
    same(base, failed);
    check(failed.evidence.workers_started == 1 && failed.evidence.workers_stopped == 1 &&
          !failed.evidence.leases_issued, "partial overlap worker startup left an owned frame");
    unsigned chosen_leases = 0;
    for (auto quantum : {1, 2, 3, 7}) {
        for (bool deadline : {false, true}) {
            const auto reordered = execute(image, quantum, 1'000'000, false, deadline, false, ~0U, 0, 0, true, false, true);
            const auto chosen = execute(image, quantum, 1'000'000, true, deadline, false, ~0U, 0, 6, true, false, true);
            same(reordered, chosen);
            if (chosen.evidence.overlap_verified) chosen_leases += chosen.evidence.overlap_frames_dispatched;
        }
    }
    check(chosen_leases, "non-FIFO chooser did not exercise an actual frame lease");
    const auto call = execute(image, 1, 1'000'000, false, false, false, ~0U, 0, 0, false, true);
    same(call, execute(image, 1, 1'000'000, true, false, false, ~0U, 0, 6, false, true));
    check(independent && witnessed && dispatched && retired && refunded && revoked,
          "overlap, authoritative retirement, or hard budget revocation was vacuous");

    const std::array<std::string, 3> args{"a", "b", "c"};
    nvm::RunLimits normal, probe;
    normal.tier = probe.tier = 0;
    normal.task_quantum = probe.task_quantum = 1;
    nvm::ScalarPairEvidence evidence;
    evidence.exclusive_scalar_lease = evidence.overlapping_scalar_escrows = evidence.verify_escrow_overlap = true;
    probe.scalar_pair_evidence = &evidence;
    const auto original = recorded(image, normal, args);
    const auto leased = recorded(image, probe, args);
    const auto witnessed_at_record = evidence.overlap_verified;
    check(nvm::write_trace(original) == nvm::write_trace(leased) && witnessed_at_record &&
          nvm::replay(image, original, args, probe).matches && nvm::replay(image, leased, args, normal).matches &&
          evidence.overlap_verified > witnessed_at_record, "overlapping escrows changed reference recording or replay");

    nvm::ScalarPairEvidence paused;
    paused.exclusive_scalar_lease = paused.overlapping_scalar_escrows = paused.verify_escrow_overlap = true;
    probe.scalar_pair_evidence = &paused;
    {
        nvm::Execution exec(image, args, probe);
        nvm::Execution oracle(image, args, normal);
        for (unsigned i = 0; i < 400 && !paused.overlap_verified; ++i) {
            const auto start = exec.steps();
            check(!exec.advance_slice(1) && !oracle.advance_slice(1),
                  "overlap abandonment reached a host effect too early");
            check(exec.steps() - start <= 1 && exec.steps() == oracle.steps(),
                  "scalar escrow overshot an externally visible slice");
        }
        check(paused.overlap_verified && paused.leases_issued == 2 && !paused.leases_settled,
              "test did not pause with two unsettled frame leases");
        for (const auto format : {nvm::TaskDumpFormat::Text, nvm::TaskDumpFormat::Json})
            check(exec.dump_tasks(format) == oracle.dump_tasks(format),
                  "paused escrow tasks changed their visible scheduler stacks");
    }
    check(paused.workers_stopped == 2 && paused.leases_issued == paused.leases_settled &&
          paused.steps_reserved == paused.steps_returned, "paused destruction leaked worker leases or credits");
    std::cout << independent << " unrelated reference steps, " << witnessed << " two-graph checkpoints, "
              << dispatched << " later authoritative dispatches, " << retired << " retired steps, "
              << refunded << " returned credits, " << revoked << " hard-budget revocations\n";
}


void verify_refilled_escrow_widths(const nvr::Image& image) {
    for (unsigned workers : {2U, 4U, 8U}) {
        unsigned peak = 0, graphs = 0, refilled = 0, settled = 0, revoked = 0, retired = 0;
        for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
            for (bool alternate : {false, true}) {
                for (bool deadline : {false, true}) {
                    for (auto bound : {100, 140, 180, 1'000'000}) {
                        const auto base = execute(image, quantum, bound, false, deadline, false, ~0U, 0, 0,
                                                  true, false, alternate);
                        const auto test = execute(image, quantum, bound, true, deadline, false, ~0U, 0, 6,
                                                  true, false, alternate, workers);
                        same(base, test);
                        peak = std::max(peak, test.evidence.peak_overlapping_escrows);
                        graphs = std::max(graphs, test.evidence.peak_overlap_graphs);
                        refilled += test.evidence.refilled_escrow_slots;
                        settled += test.evidence.overlap_frames_dispatched;
                        revoked += test.evidence.overlap_budget_revocations;
                        retired += test.evidence.steps_retired;
                    }
                }
            }
        }
        const auto base = execute(image, 1, 1'000'000, false, false, false, ~0U, 0, 0, true);
        const auto failed = execute(image, 1, 1'000'000, true, false, false, workers - 1, 0, 6,
                                    true, false, false, workers);
        same(base, failed);
        check(failed.evidence.workers_started == workers - 1 && !failed.evidence.leases_issued,
              "partial worker startup admitted a logical escrow");
        check(peak == workers && graphs == workers && refilled && settled && retired,
              "broader frame ownership or independent refill was not exercised");

        const std::array<std::string, 3> args{"a", "b", "c"};
        nvm::RunLimits normal, probe;
        normal.tier = probe.tier = 0;
        normal.task_quantum = probe.task_quantum = 1;
        nvm::ScalarPairEvidence evidence;
        evidence.exclusive_scalar_lease = evidence.overlapping_scalar_escrows = evidence.verify_escrow_overlap = true;
        evidence.overlap_worker_count = workers;
        probe.scalar_pair_evidence = &evidence;
        const auto original = recorded(image, normal, args);
        const auto leased = recorded(image, probe, args);
        const auto initially_covered = evidence.overlap_verified;
        check(evidence.peak_overlap_graphs == workers && evidence.refilled_escrow_slots &&
              nvm::write_trace(original) == nvm::write_trace(leased) && initially_covered &&
              nvm::replay(image, original, args, probe).matches && nvm::replay(image, leased, args, normal).matches &&
              evidence.overlap_verified > initially_covered, "refilled escrow width changed byte trace or cross replay");
        std::cout << "escrow width " << workers << ": " << peak << " real frames, " << graphs << " graph checkpoints, "
                  << refilled << " independently refilled slots, " << settled << " later legal dispatches, "
                  << retired << " retired steps, " << revoked << " hard-budget revocations\n";
    }
}


void verify_native_scalar_steals(const nvr::Image& image) {
    for (unsigned width : {2U, 4U, 8U}) {
        unsigned yields = 0, steals = 0, witnessed = 0;
        for (auto quantum : {1, 3, 7, 1024}) {
            for (bool deadline : {false, true}) {
                for (auto budget : {150, 1'000'000}) {
                    const auto serial = execute(image, quantum, budget, false, deadline, false, ~0U, 0, 0,
                                                true, false, true);
                    for (auto profile : {8U, 9U}) {
                        const auto result = execute(image, quantum, budget, true, deadline, false, ~0U, 0, profile,
                                                    true, false, true, width);
                        same(serial, result);
                        yields += result.evidence.overlap_native_yields;
                        steals += result.evidence.overlap_native_steals;
                        witnessed += result.evidence.overlap_verified_steals;
                    }
                }
            }
        }
        check(yields && steals && witnessed, "native local queue did not move an actual NVR prefix onto a peer");
        const std::array<std::string, 3> args{"a", "b", "c"};
        nvm::RunLimits normal, mode;
        normal.tier = mode.tier = 0;
        normal.task_quantum = mode.task_quantum = 1;
        nvm::ScalarPairEvidence evidence;
        evidence.exclusive_scalar_lease = evidence.overlapping_scalar_escrows = evidence.verify_escrow_overlap = true;
        evidence.yield_overlapping_scalar_prefixes = evidence.verify_scalar_steal = true;
        evidence.overlap_worker_count = width;
        mode.scalar_pair_evidence = &evidence;
        const auto original = recorded(image, normal, args);
        const auto stayed = recorded(image, mode, args);
        const auto recorded_steals = evidence.overlap_verified_steals;
        check(recorded_steals && nvm::write_trace(original) == nvm::write_trace(stayed) &&
              nvm::replay(image, original, args, mode).matches && nvm::replay(image, stayed, args, normal).matches &&
              evidence.overlap_verified_steals > recorded_steals,
              "actual native steal changed legacy recording or cross replay");
        nvm::ScalarPairEvidence abandoned;
        abandoned.exclusive_scalar_lease = abandoned.overlapping_scalar_escrows = abandoned.verify_escrow_overlap = true;
        abandoned.yield_overlapping_scalar_prefixes = abandoned.verify_scalar_steal = true;
        abandoned.overlap_worker_count = width;
        mode.scalar_pair_evidence = &abandoned;
        {
            nvm::Execution exec(image, args, mode);
            for (unsigned i = 0; i < 800 && !abandoned.overlap_verified; ++i)
                check(!exec.advance_slice(1), "native stop case left before admission");
            check(abandoned.overlap_verified && abandoned.leases_issued == width && !abandoned.leases_settled,
                  "native stop case did not hold all detached continuations");
        }
        check(abandoned.workers_started == width && abandoned.workers_stopped == width &&
              abandoned.leases_issued == abandoned.leases_settled &&
              abandoned.steps_reserved == abandoned.steps_returned &&
              abandoned.escrow_packets_registered == abandoned.escrow_packets_unpinned,
              "stop leaked a local-queue continuation, root ticket, or reservation");
        std::cout << "native local queue width " << width << ": " << yields << " continuations yielded after a graph, "
                  << steals << " peer-resumed continuations, " << witnessed << " forced peer witnesses\n";
    }
}


void verify_strict_claim_isolation(const nvr::Image& image) {
    unsigned untagged = 0, stale_same_worker = 0;
    for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
        for (bool deadline : {false, true}) {
            for (auto max_steps : {120, 1'000'000}) {
                const auto reference = execute(image, quantum, max_steps, false, deadline);
                const auto tested = execute(image, quantum, max_steps, true, deadline, false, ~0U, 0, 10);
                same(reference, tested);
                untagged += tested.evidence.scalar_legacy_attempts_rejected;
                stale_same_worker += tested.evidence.scalar_old_same_worker_claims_rejected;
            }
        }
    }
    check(stale_same_worker && untagged >= 6 * stale_same_worker,
          "the real detached cursor did not reject untagged or stale same-worker access");
    nvm::RunLimits normal, proof;
    normal.tier = proof.tier = 0;
    normal.task_quantum = proof.task_quantum = 1;
    nvm::ScalarPairEvidence evidence;
    evidence.exclusive_scalar_lease = evidence.verify_scalar_claim_isolation = true;
    proof.scalar_pair_evidence = &evidence;
    const auto reference = recorded(image, normal);
    const auto tested = recorded(image, proof);
    const auto stale_when_recorded = evidence.scalar_old_same_worker_claims_rejected;
    check(stale_when_recorded && nvm::write_trace(reference) == nvm::write_trace(tested) &&
          nvm::replay(image, reference, {}, proof).matches && nvm::replay(image, tested, {}, normal).matches &&
          evidence.scalar_old_same_worker_claims_rejected > stale_when_recorded,
          "same-worker reacquisition changed recorded behavior or was not exercised");
    std::cout << untagged << " rejected untagged actions and " << stale_same_worker
              << " rejected old same-worker tenures on actual detached cursors\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected validated .nvr fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot read scalar-pair fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        legacy_trace(image);
        verify_queued(image);
        verify_exclusive_lease(image);
        verify_dual_escrow(image);
        verify_overlapping_escrows(image);
        verify_refilled_escrow_widths(image);
        verify_native_scalar_steals(image);
        verify_strict_claim_isolation(image);
        unsigned pairs = 0, committed = 0, both = 0, rejected = 0, deadlines = 0;
        unsigned evaluated_blocks = 0, committed_blocks = 0, multiblock = 0;
        for (auto quantum : {1, 2, 3, 7, 64, 1024}) {
            for (bool deadline : {false, true}) {
                for (auto max_steps : {50, 120, 1'000'000}) {
                    const auto base = execute(image, quantum, max_steps, false, deadline);
                    const auto opt = execute(image, quantum, max_steps, true, deadline);
                    same(base, opt);
                    pairs += opt.evidence.pairs;
                    committed += opt.evidence.commits;
                    both += opt.evidence.both_committed_pairs;
                    rejected += opt.evidence.pairs * 2 - opt.evidence.commits;
                    evaluated_blocks += opt.evidence.blocks_evaluated;
                    committed_blocks += opt.evidence.blocks_committed;
                    multiblock += opt.evidence.multi_block_slices;
                    for (const auto& e : base.events)
                        if (std::get<0>(e) == nvm::TaskEvent::Kind::DeadlineExpired) ++deadlines;
                    if (max_steps < 1000)
                        check(!base.result.completed && base.result.trap.kind == nvm::TrapKind::StepLimit,
                              "low-budget runs must really trap");
                }
            }
        }
        const auto base_trap = execute(image, 1, 1'000'000, false, false, true);
        const auto probe_trap = execute(image, 1, 1'000'000, true, false, true);
        same(base_trap, probe_trap);
        check(!base_trap.result.completed && base_trap.result.trap.kind == nvm::TrapKind::Program,
              "overflow path must terminate at the authoritative trap");
        check(probe_trap.evidence.blocks_evaluated > probe_trap.evidence.blocks_committed,
              "authoritative trap did not discard any speculative work");
        pairs += probe_trap.evidence.pairs;
        committed += probe_trap.evidence.commits;
        both += probe_trap.evidence.both_committed_pairs;
        rejected += probe_trap.evidence.pairs * 2 - probe_trap.evidence.commits;
        evaluated_blocks += probe_trap.evidence.blocks_evaluated;
        committed_blocks += probe_trap.evidence.blocks_committed;
        multiblock += probe_trap.evidence.multi_block_slices;
        const auto reject_reference = execute(image, 1, 1'000'000, false, false);
        const auto rejected_transition = execute(image, 1, 1'000'000, true, false, false, ~0U, 0, 3);
        same(reject_reference, rejected_transition);
        check(rejected_transition.evidence.rejected_transitions == 1 &&
              rejected_transition.evidence.worker_transitions != 0 && rejected_transition.evidence.worker_writes != 0,
              "worker transition validation and rejection were not exercised");
        const auto reference = execute(image, 1, 1'000'000, false, false);
        const auto partial = execute(image, 1, 1'000'000, true, false, false, 1);
        same(reference, partial);
        check(partial.evidence.workers_started == 1 && partial.evidence.workers_stopped == 1 &&
              partial.evidence.pairs == 0, "partial worker startup was not safely joined");

        nvm::ScalarPairEvidence abandoned;
        nvm::RunLimits slice;
        slice.tier = 0;
        slice.task_quantum = 1;
        slice.scalar_pair_evidence = &abandoned;
        {
            nvm::Execution running(image, std::span<const std::string>{}, slice);
            for (unsigned i = 0; i < 200 && !abandoned.pairs; ++i) {
                check(!running.advance_slice(1), "abandon test reached a host event before a pair");
            }
            check(abandoned.pairs && abandoned.workers_started == 2 && !abandoned.workers_stopped,
                  "slice never left the persistent pool live");
        }
        check(abandoned.workers_stopped == 2, "abandoning an execution left a native worker live");

        nvm::ScalarPairEvidence abandon_queue;
        abandon_queue.queued_workers = 2;
        abandon_queue.verify_late_result = true;
        slice.scalar_pair_evidence = &abandon_queue;
        {
            nvm::Execution running(image, std::span<const std::string>{}, slice);
            for (unsigned i = 0; i < 200 && !abandon_queue.queued_jobs; ++i) {
                check(!running.advance_slice(1), "queued abandon test reached a host event");
            }
            check(abandon_queue.queued_jobs == 1 && abandon_queue.workers_started == 2 &&
                  !abandon_queue.workers_stopped, "queued abandonment never had a worker-owned packet");
        }
        check(abandon_queue.workers_stopped == 2 && abandon_queue.acquired_jobs == 0,
              "abandoning a held packet leaked a worker or committed an effect");


        std::cout << pairs << " synchronized pairs, " << committed << " committed candidates, "
                  << both << " pairs with both committed, " << rejected << " unused candidates, "
                  << deadlines << " deadline expirations; "
                  << committed_blocks << "/" << evaluated_blocks << " blocks committed in "
                  << multiblock << " multi-block slices; startup/shutdown and slices verified\n";
        check(pairs && committed && both && rejected && deadlines && multiblock &&
              committed_blocks > committed && evaluated_blocks > committed_blocks,
              "scalar-slice test was vacuous");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
