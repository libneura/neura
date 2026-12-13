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
                    bool experimental, bool deadline, bool overflow = false, unsigned fail_after = 2) {
    Observation out;
    out.evidence.simulate_startup_failure_after = fail_after;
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
    const std::array<std::string, 2> args{"deadline", "overflow"};
    out.result = nvm::run(image, nvm::bind(image, providers),
                          std::span(args).first(overflow ? 2 : deadline ? 1 : 0), limits, &clock);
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
    check(candidate.evidence.workers_started <= 2 &&
          candidate.evidence.workers_started == candidate.evidence.workers_stopped &&
          (!candidate.evidence.pairs || candidate.evidence.workers_started == 2),
          "run used an unbounded pool or did not join it");
    check(candidate.evidence.pairs <= 8 && candidate.evidence.commits <= 2 * candidate.evidence.pairs &&
          candidate.evidence.both_committed_pairs <= candidate.evidence.pairs &&
          candidate.evidence.blocks_evaluated <= 8 * candidate.evidence.pairs &&
          candidate.evidence.blocks_committed <= candidate.evidence.blocks_evaluated &&
          candidate.evidence.multi_block_slices <= candidate.evidence.commits, "probe work accounting differs");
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
