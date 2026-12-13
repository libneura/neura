#include "nvm/machine.hpp"
#include "nvm/worker_array_arena.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace neura;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Outcome {
    nvm::RunResult run;
    nvm::ScalarPairEvidence evidence;
    std::vector<std::uint64_t> schedule;
    std::string output;
};

Outcome execute(const nvr::Image& image, std::uint64_t quantum, bool enabled, std::uint64_t handle_limit = 512) {
    Outcome out;
    out.evidence.queued_workers = 2;
    out.evidence.verify_initial_worker_barrier = true;
    out.evidence.verify_wait_for_result = true;
    out.evidence.verify_task_heap_permits = true;
    out.evidence.verify_worker_region_arenas = true;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_heap_cells = 650;
    limits.max_handles = handle_limit;
    limits.schedule = &out.schedule;
    if (enabled) limits.scalar_pair_evidence = &out.evidence;
    out.run = nvm::run(image, nvm::bind(image, registry), {}, limits);
    out.output = stdout.contents();
    return out;
}

void same(const Outcome& reference, const Outcome& tested) {
    const auto& a = reference.run;
    const auto& b = tested.run;
    check(a.completed == b.completed && a.status == b.status && a.steps == b.steps &&
          a.host_requests == b.host_requests && a.peak_heap_cells == b.peak_heap_cells &&
          a.peak_tasks == b.peak_tasks && a.peak_stack_cells == b.peak_stack_cells &&
          a.live_stack_cells == 0 && b.live_stack_cells == 0,
          "worker arena changed reference outcome or accounting");
    check(a.trap.kind == b.trap.kind && a.trap.detail == b.trap.detail &&
          a.trap.function == b.trap.function && a.trap.block == b.trap.block &&
          a.trap.callers == b.trap.callers, "worker arena changed fault");
    check(reference.schedule == tested.schedule && reference.output == tested.output,
          "worker arena changed reference schedule or output");
}
nvm::Trace record_arena(const nvr::Image& image, std::uint64_t quantum, bool enabled) {
    nvm::ScalarPairEvidence evidence;
    evidence.queued_workers = 2;
    evidence.verify_initial_worker_barrier = true;
    evidence.verify_wait_for_result = true;
    evidence.verify_task_heap_permits = true;
    evidence.verify_worker_region_arenas = true;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_heap_cells = 650;
    if (enabled) limits.scalar_pair_evidence = &evidence;
    auto trace = nvm::record(image, nvm::bind(image, registry), {}, limits);
    if (enabled) check(evidence.worker_region_arrays_committed > 0, "no arena builder published during recording");
    check(nvm::replay(image, trace, {}, limits).matches, "worker arena trace did not replay");
    return trace;
}

void verify_arena() {
    const std::array<std::uint64_t, 3> original{31, 123, 2};
    const auto width = nvm::ElementWidth::W8;
    nvm::WorkerArrayArena arena;
    check(arena.allocate(44, width, original), "arena allocation did not initialize its integer array");
    auto parcel = arena.take(44, width, original);
    check(parcel && !arena.take(44, width, original), "arena allocation did not transfer exactly once");
    // Adopt into the real heap through the canonical allocator, then exercise
    // sweep with no worker/non-managed pointer retained by the collector.
    nvm::Heap heap;
    const auto handle = heap.create(std::move(*parcel));
    const auto live = heap.find(handle);
    check(live && heap.length(live) == original.size(), "transferred parcel did not become real GC storage");
    for (std::size_t i = 0; i < original.size(); ++i)
        check(heap.element(live, i) == original[i], "transferred array changed initialized contents");
    std::size_t drops = 0;
    heap.mark(live);
    heap.sweep([&](auto, auto) { ++drops; });
    check(drops == 0 && heap.find(handle), "published array did not survive while marked");
    heap.sweep([&](auto, auto) { ++drops; });
    check(drops == 1 && !heap.find(handle), "published array did not end with its authority lifetime");

    nvm::WorkerArrayArena stale;
    check(stale.allocate(44, width, original), "stale test could not allocate");
    auto newer = original;
    ++newer[1];
    check(!stale.take(44, width, newer) && !stale.take(44, width, original),
          "stale parcel remained available after validation failed");

    nvm::WorkerArrayArena invalid_type;
    check(invalid_type.allocate(44, width, original) &&
          !invalid_type.take(91, nvm::ElementWidth::W2, original), "incompatible layout was accepted");

    const std::array<std::uint64_t, nvm::WorkerArrayArena::max_cells + 1> over_capacity{};
    nvm::WorkerArrayArena full;
    check(!full.allocate(44, width, over_capacity) && !full.allocate(44, width, original),
          "oversized arena allocation or reuse was accepted");
}

} // namespace

int main(int argc, char** argv) {
    try {
        verify_arena();
        check(argc == 2, "expected compiled worker arena fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled worker arena fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned issued = 0, committed = 0, declined = 0;
        std::uint64_t selected_quantum = 0;
        for (auto quantum : {1U, 2U, 3U, 4U, 5U, 7U, 8U, 12U, 16U}) {
            const auto regular = execute(image, quantum, true);
            same(execute(image, quantum, false), regular);
            check(regular.run.completed && regular.run.status == 0, "scoped array program did not complete");
            issued += regular.evidence.worker_region_arrays_issued;
            committed += regular.evidence.worker_region_arrays_committed;
            declined += regular.evidence.worker_region_arrays_declined;
            if (regular.evidence.worker_region_arrays_committed) selected_quantum = quantum;
        }
        std::cout << "issued=" << issued << " committed=" << committed << " declined=" << declined << std::endl;
        check(issued && committed, "no actual compiled RegionCollection used a worker-owned arena");
        bool limit_from_commit = false;
        for (std::uint64_t limit = 1; limit <= 96 && !limit_from_commit; ++limit) {
            const auto failed = execute(image, selected_quantum, true, limit);
            if (failed.evidence.worker_region_array_limits) {
                same(execute(image, selected_quantum, false, limit), failed);
                check(!failed.run.completed && failed.run.trap.kind == nvm::TrapKind::HandleLimit,
                      "arena bypassed canonical handle budget");
                limit_from_commit = true;
            }
        }
        check(limit_from_commit, "no canonical limit failure while publishing an arena array");
        check(nvm::write_trace(record_arena(image, selected_quantum, false)) ==
              nvm::write_trace(record_arena(image, selected_quantum, true)),
              "worker allocation changed authoritative replay sequence");
        std::cout << "canonical_handle_limit=passed replay_parity=passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
