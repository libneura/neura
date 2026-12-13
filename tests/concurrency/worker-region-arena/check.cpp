#include "nvm/machine.hpp"
#include "nvm/driver.hpp"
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

Outcome execute(const nvr::Image& image, std::uint64_t quantum, bool enabled, std::uint64_t handle_limit = 8192) {
    Outcome out;
    out.evidence.queued_workers = 2;
    out.evidence.verify_initial_worker_barrier = true;
    out.evidence.verify_wait_for_result = true;
    out.evidence.verify_task_heap_permits = true;
    out.evidence.verify_worker_region_arenas = true;
    out.evidence.verify_worker_wide_tenure = true;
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
    evidence.verify_worker_wide_tenure = true;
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
    const auto width = nvm::ElementWidth::W4;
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

void verify_wide_adoption() {
    const std::array<std::uint64_t, 3> original{31, 0xfedcba9876543210ULL, 2};
    nvm::WorkerArrayArena arena;
    check(arena.allocate(44, nvm::ElementWidth::W8, original), "wide worker allocation was not initialized");
    auto parcel = arena.take_wide(44, original);
    check(parcel && !arena.take_wide(44, original), "wide payload was not transferred exactly once");
    const auto* words = parcel->words().data();
    nvm::Heap heap;
    const auto handle = heap.adopt_wide_array(std::move(*parcel));
    const auto entry = heap.find(handle);
    check(entry && parcel->words().empty() && heap.elements(entry).data == words,
          "adoption copied worker storage or left a live worker owner");
    check(heap.check().empty() && heap.length(entry) == original.size() &&
          heap.element(entry, 1) == original[1], "adopted wide array lost layout or bits");
    heap.set_element(entry, 0, 0xffffffffffffffffULL);
    check(heap.elements(entry).data == words && heap.element(entry, 0) == 0xffffffffffffffffULL,
          "wide mutation lost its backing payload or value");
    std::size_t drops = 0;
    heap.mark(entry);
    heap.sweep([&](auto, auto) { ++drops; });
    check(drops == 0 && heap.find(handle) && heap.check().empty(),
          "adopted array did not remain live through marked sweep");
    heap.sweep([&](auto, auto) { ++drops; }, true);
    check(drops == 1 && !heap.find(handle) && heap.check().empty(),
          "adopted array did not reclaim through background-sweep mode");
    bool consumed = false;
    try { heap.adopt_wide_array(std::move(*parcel)); }
    catch (const std::invalid_argument&) { consumed = true; }
    check(consumed, "a consumed parcel created a second managed entry");
}

void verify_draft_tenure() {
    const std::array<std::uint64_t, 3> input{99, 225, 742};
    nvm::ParallelWorkers scheduler(1, 1, nvm::ParallelWorkers::Ownership::StrictClaims);
    const auto task = scheduler.submit(0);
    check(task.has_value(), "could not enqueue draft owner");
    const auto old = scheduler.take_claim(0);
    check(old.has_value(), "could not acquire initial worker tenure");
    nvm::WorkerArrayArena arena;
    check(arena.begin_wide(*old, 44, input.size()) && arena.write_wide(*old, 0, input[0]) &&
          !arena.write_wide(*old, 2, input[2]) && !arena.seal_wide(*old),
          "draft accepted an uninitialized word");
    check(arena.yield_wide(*old) && scheduler.yield_local(0, *old) &&
          !arena.resume_wide(*old) && !arena.write_wide(*old, 1, input[1]),
          "yielded tenure could still mutate the draft");
    const auto current = scheduler.take_claim(0);
    check(current && current->immediately_after(*old) && arena.resume_wide(*current) &&
          !arena.write_wide(*old, 1, input[1]) && !arena.seal_wide(*old),
          "same worker reacquisition did not revoke its old tenure");
    for (std::size_t i = 1; i < input.size(); ++i)
        check(arena.write_wide(*current, i, input[i]), "fresh tenure cannot initialize remaining words");
    check(arena.seal_wide(*current) && scheduler.complete_claim(0, *current), "draft was not sealed");
    auto finalized = arena.take_wide(44, input);
    check(finalized && arena.resumed_wide(), "authority could not verify all finalized words");

    check(scheduler.submit(1).has_value(), "could not enqueue cancellable draft owner");
    const auto cancelled = scheduler.take_claim(0);
    nvm::WorkerArrayArena abandoned;
    check(cancelled && abandoned.begin_wide(*cancelled, 44, input.size()) &&
          abandoned.write_wide(*cancelled, 0, input[0]) && abandoned.yield_wide(*cancelled) &&
          scheduler.yield_local(0, *cancelled), "cancellation fixture did not stage a yielded draft");
    scheduler.stop();
    check(!scheduler.take_claim(0) && !abandoned.take_wide(44, input) &&
          !abandoned.resume_wide(*cancelled) && !abandoned.write_wide(*cancelled, 1, input[1]),
          "cancelled draft was still publishable/mutable");
}

void verify_compiled_collection(const nvr::Image& image, std::uint64_t quantum) {
    nvm::ScalarPairEvidence evidence;
    evidence.queued_workers = 2;
    evidence.verify_initial_worker_barrier = true;
    evidence.verify_wait_for_result = true;
    evidence.verify_task_heap_permits = true;
    evidence.verify_worker_region_arenas = true;
    evidence.verify_worker_wide_tenure = true;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    const auto bindings = nvm::bind(image, registry);
    const auto modes = nvm::host_modes_for(image, bindings);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_heap_cells = 650;
    limits.host_modes = &modes;
    limits.scalar_pair_evidence = &evidence;
    nvm::Execution execution(image, std::span<const std::string>{}, limits);
    std::vector<std::uint64_t> previous;
    std::uint64_t last_collection = 0;
    unsigned live_collection = 0;
    bool completed = false;
    for (unsigned step = 0; step < 20'000; ++step) {
        const auto event = execution.advance_slice(64);
        std::vector<std::uint64_t> current;
        if (evidence.worker_region_arrays_adopted) {
            for (const auto& entry : execution.heap_entry_widths())
                if (entry.kind == static_cast<unsigned>(nvm::EntryKind::Array) && entry.width == 8)
                    current.push_back(entry.handle);
            if (execution.collections() > last_collection &&
                std::ranges::any_of(current, [&](auto handle) { return std::ranges::binary_search(previous, handle); }))
                ++live_collection;
        }
        previous = std::move(current);
        last_collection = execution.collections();
        if (!event || event->kind == nvm::Event::Kind::Poll) continue;
        if (event->kind == nvm::Event::Kind::Completed) {
            completed = event->status == 0;
            break;
        }
        // The only external effect in this workload is writing test stdout.
        check(event->kind == nvm::Event::Kind::HostRequest && !event->overlapping &&
              image.imports[event->request.import].name == "neura.console.write_line",
              "unexpected host wait or trap in collection fixture");
        execution.complete(bindings.services[event->request.import]->invoke(event->request));
    }
    check(completed && execution.live_stack_cells() == 0 && live_collection > 0 &&
          evidence.worker_region_arrays_adopted > 0 &&
          evidence.worker_region_arrays_resumed == evidence.worker_region_arrays_adopted,
          "collection never observed a live wide array after resumed adoption");
    std::cout << "ordinary_collections=" << execution.collections()
              << " live_wide_samples=" << live_collection << '\n';
}

} // namespace

int main(int argc, char** argv) {
    try {
        verify_arena();
        verify_wide_adoption();
        verify_draft_tenure();
        check(argc == 2, "expected compiled worker arena fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled worker arena fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        const bool wide = std::ranges::any_of(image.types, [&](const auto& type) {
            return type.kind == nvr::TypeKind::Array && image.types[type.reference].kind == nvr::TypeKind::Signed &&
                   image.types[type.reference].width == 64;
        });
        unsigned issued = 0, committed = 0, adopted = 0, resumed = 0, declined = 0;
        std::uint64_t selected_quantum = 0;
        for (auto quantum : {1U, 2U, 3U, 4U, 5U, 7U, 8U, 12U, 16U}) {
            const auto regular = execute(image, quantum, true);
            same(execute(image, quantum, false), regular);
            check(regular.run.completed && regular.run.status == 0, "scoped array program did not complete");
            issued += regular.evidence.worker_region_arrays_issued;
            committed += regular.evidence.worker_region_arrays_committed;
            adopted += regular.evidence.worker_region_arrays_adopted;
            resumed += regular.evidence.worker_region_arrays_resumed;
            declined += regular.evidence.worker_region_arrays_declined;
            if (wide ? regular.evidence.worker_region_arrays_adopted : regular.evidence.worker_region_arrays_committed)
                selected_quantum = quantum;
        }
        std::cout << "issued=" << issued << " committed=" << committed << " zero_copy=" << adopted
                  << " resumed=" << resumed << " declined=" << declined << std::endl;
        check(issued && committed && (wide ? adopted > 0 && resumed == adopted : adopted == 0 && resumed == 0),
              "compiled RegionCollection did not use its expected worker arena representation");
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
        if (wide) verify_compiled_collection(image, selected_quantum);
        std::cout << "canonical_handle_limit=passed replay_parity=passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
