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
                    unsigned queued_workers = 0, unsigned probe = 0, bool many = false) {
    Observation out;
    out.evidence.simulate_startup_failure_after = fail_after;
    out.evidence.queued_workers = queued_workers;
    out.evidence.verify_initial_worker_barrier = probe == 1;
    out.evidence.verify_wait_for_result = probe == 1;
    out.evidence.verify_late_result = probe == 2;
    out.evidence.verify_reject_first_transition = probe == 3;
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
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_steps = steps;
    limits.profile = true;
    limits.observer = &observer;
    limits.schedule = &out.schedule;
    if (experimental) limits.scalar_pair_evidence = &out.evidence;
    const std::array<std::string, 3> args{"deadline", "overflow", "many"};
    out.result = nvm::run(image, nvm::bind(image, providers),
                          std::span(args).first(many ? 3 : overflow ? 2 : deadline ? 1 : 0), limits, &clock);
    out.events = std::move(observer.events);
    out.output = sink.contents();
    return out;
}

nvm::Trace recorded(const nvr::Image& image, nvm::RunLimits limits) {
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
    return nvm::record(image, nvm::bind(image, providers), {}, limits, &clock);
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
    const auto wanted = evidence.queued_workers ? evidence.queued_workers : 2;
    check(evidence.workers_started <= wanted && evidence.workers_started == evidence.workers_stopped &&
          (!evidence.pairs || evidence.workers_started == wanted),
          "run used an unbounded pool or did not join it");
    if (evidence.queued_workers) {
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
