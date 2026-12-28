#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "util/sha256.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <tuple>

// The reservation arms only after capacity has been preflighted. Fail
// immediately if real FIFO publication asks the C++ allocator for storage.
namespace {
thread_local const neura::nvm::ReferencePairReservationEvidence* allocation_fence = nullptr;
std::atomic<bool> native_allocation_fence{false};
}

void* operator new(std::size_t size) {
    if (native_allocation_fence.load(std::memory_order_acquire) ||
        (allocation_fence && allocation_fence->publication_in_progress)) std::abort();
    if (auto* value = std::malloc(size ? size : 1)) return value;
    throw std::bad_alloc{};
}
// std::stable_sort takes its buffer with this form. The one of a sanitizer
// passes the fences by, and operator delete below cannot free its memory.
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
[[gnu::noinline]] void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { ::operator delete(value); }
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* value) noexcept { ::operator delete(value); }
void operator delete[](void* value, std::size_t) noexcept { ::operator delete(value); }

namespace {
using namespace neura;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

using EventKey = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t,
                            std::uint64_t, std::string, std::string>;

struct Observer : nvm::TaskObserver {
    std::vector<EventKey> events;
    void event(const nvm::TaskEvent& event) override {
        events.emplace_back(event.kind, event.tick, event.task, event.other, event.detail, event.where);
    }
};

struct Alternate : nvm::ScheduleChooser {
    std::size_t choose(std::uint64_t tick, std::size_t count) override {
        return tick % 3 == 0 ? count - 1 : 0;
    }
};

struct Output {
    nvm::RunResult result;
    nvm::WorkerHeapReadEvidence evidence;
    nvm::ReferencePairReservationEvidence reservation;
    std::vector<std::uint64_t> schedule;
    std::vector<EventKey> events;
    std::string text;
};

nvm::RunLimits settings(unsigned quantum, std::uint64_t cap) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = quantum;
    limits.max_steps = cap;
    limits.profile = true;
    return limits;
}

Output run(const nvr::Image& image, unsigned quantum, std::uint64_t cap,
           bool worker, unsigned scenario, bool alternate = false, bool paired = false,
           bool collect = false, bool write = false, bool reserve = false, bool rollback = false) {
    Output output;
    Observer observer;
    Alternate chooser;
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    auto limits = settings(quantum, cap);
    if (!reserve) limits.observer = &observer;
    limits.schedule = &output.schedule;
    if (alternate) limits.chooser = &chooser;
    if (worker) limits.worker_heap_read_evidence = &output.evidence;
    output.evidence.verify_paired_reads = paired;
    output.evidence.verify_paired_read_collection = collect;
    output.evidence.verify_private_writes = write;
    if (reserve) {
        limits.reference_pair_reservation = &output.reservation;
        output.reservation.rollback_first = rollback;
    }
    const std::array<std::string, 2> args{"outside the array", "unsupported narrow element"};
    output.result = nvm::run(image, nvm::bind(image, providers), std::span(args).first(scenario), limits);
    output.events = std::move(observer.events);
    output.text = sink.contents();
    return output;
}

nvm::Trace record(const nvr::Image& image, nvm::RunLimits limits, std::span<const std::string> args) {
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    return nvm::record(image, nvm::bind(image, providers), args, limits);
}

void same(const Output& a, const Output& b) {
    const auto& x = a.result;
    const auto& y = b.result;
    check(x.completed == y.completed && x.status == y.status && x.steps == y.steps &&
          x.host_requests == y.host_requests && x.function_steps == y.function_steps &&
          x.peak_heap_cells == y.peak_heap_cells && x.peak_stack_cells == y.peak_stack_cells &&
          x.peak_tasks == y.peak_tasks && x.peak_queued_messages == y.peak_queued_messages,
          "live read changed reference step accounting");
    check(x.trap.kind == y.trap.kind && x.trap.reason == y.trap.reason &&
          x.trap.function == y.trap.function && x.trap.block == y.trap.block &&
          x.trap.detail == y.trap.detail && x.trap.callers == y.trap.callers,
          "live read changed reference trap");
    check(a.schedule == b.schedule && a.events == b.events && a.text == b.text,
          "live read changed task events, schedule or output");
    const auto& e = b.evidence;
    check(e.handoffs <= e.max_reads && e.handoffs == e.settled &&
          e.handoffs == e.frame_migrations &&
          e.handoffs == e.reads + e.bounds + e.private_writes + e.private_write_bounds && !e.refused,
          "worker read did not settle each strict borrow exactly once");
}

void verify(const nvr::Image& image) {
    unsigned reads = 0, bounds = 0, step_limit = 0;
    const std::array<std::string, 1> bad_index{"outside the array"};
    for (unsigned quantum : {1U, 2U, 7U, 1024U}) {
        for (unsigned scenario : {0U, 1U}) {
            for (auto alternate : {false, true}) {
                for (auto cap : {1U, 260U, 100'000U}) {
                    const auto reference = run(image, quantum, cap, false, scenario, alternate);
                    const auto live = run(image, quantum, cap, true, scenario, alternate);
                    same(reference, live);
                    reads += live.evidence.reads;
                    bounds += live.evidence.bounds;
                    if (cap == 1) check(!live.evidence.handoffs &&
                                      live.result.trap.kind == nvm::TrapKind::StepLimit,
                                      "worker executed beyond initial logical credit");
                    if (cap == 260 && live.result.trap.kind == nvm::TrapKind::StepLimit)
                        step_limit += live.evidence.reads;
                    if (cap == 100'000U) {
                        if (scenario == 0) check(live.result.completed && !live.evidence.bounds &&
                                            live.evidence.reads && live.text == "70368744180128 2720 2784\n",
                                            "fixture has no actual native W8 read or lost high bits");
                        else check(live.result.trap.kind == nvm::TrapKind::IndexOutOfBounds &&
                                   live.evidence.bounds == 1, "fixture has no native bounds receipt");
                    }
                }
            }
        }
        const auto narrow = run(image, quantum, 100'000, true, 2);
        same(run(image, quantum, 100'000, false, 2), narrow);
        check(narrow.result.completed && narrow.text == "70\n" && !narrow.evidence.handoffs,
              "a non-W8 array entered the worker borrow");
        auto serial = settings(quantum, 100'000);
        auto live = serial;
        nvm::WorkerHeapReadEvidence evidence;
        live.worker_heap_read_evidence = &evidence;
        for (auto args : {std::span<const std::string>{}, std::span<const std::string>{bad_index}}) {
            const auto original = record(image, serial, args);
            const auto future = record(image, live, args);
            const auto at_record = evidence.handoffs;
            check(nvm::write_trace(original) == nvm::write_trace(future) &&
                  nvm::replay(image, original, args, live).matches &&
                  nvm::replay(image, future, args, serial).matches && evidence.handoffs > at_record,
                  "actual native value/bounds changed recording bytes or cross replay");
        }
    }
    check(reads && bounds && step_limit, "missing actual native value, bounds or tight-credit case");
    std::cout << "actual_reads=" << reads << " native_bounds=" << bounds
              << " reads_before_step_limit=" << step_limit << '\n';
}

nvr::Image hook_image(nvr::Image image, bool recurse) {
    // The current frontend no longer writes old class hooks. Add supported
    // historical operations to the ordinary compiled child and re-load the
    // encoded image through the verifier before executing it.
    image.minor_version = nvr::released_minor_version;
    image.source_map.reset();
    const auto graph = std::ranges::find_if(image.graphs, [](const auto& g) {
        return !g.input_lanes && g.nodes.empty() && g.outputs.empty();
    });
    const auto word = std::ranges::find_if(image.types, [](const auto& type) {
        return type.kind == nvr::TypeKind::Unsigned && type.width == 32;
    });
    check(graph != image.graphs.end() && word != image.types.end(), "missing empty graph or hook policy type");
    const auto empty = static_cast<std::uint32_t>(graph - image.graphs.begin());
    const auto policy_type = static_cast<std::uint32_t>(word - image.types.begin());

    for (auto& fn : image.functions) {
        std::uint32_t receiver = nvr::absent;
        for (std::uint32_t at = 0; at < fn.blocks.size(); ++at) {
            auto& block = fn.blocks[at];
            if (block.exits.size() != 1) continue;
            auto& op = block.exits.front();
            if (op.kind != nvr::ExitKind::State) continue;
            if (op.operation == nvr::StateOp::AllocateObject) receiver = op.result_slot;
            if (op.operation != nvr::StateOp::ReadElement || receiver == nvr::absent) continue;
            const auto& array = image.types[op.arguments[0].type];
            if (array.kind != nvr::TypeKind::Array || image.types[array.reference].width != 64) continue;
            const auto marker_type = fn.frame_types[receiver];
            check(image.types[marker_type].kind == nvr::TypeKind::Object && !op.poll &&
                  op.assignments.empty(), "bad fixture receiver/read shape");
            const auto policy = static_cast<std::uint32_t>(image.constants.size());
            const auto layout = image.types[marker_type].reference + 1;
            nvr::Constant name{policy_type, {}};
            for (unsigned byte = 0; byte < 4; ++byte)
                name.payload.push_back(static_cast<std::uint8_t>(layout >> (byte * 8)));
            image.constants.push_back(std::move(name));
            const auto first = static_cast<std::uint32_t>(fn.blocks.size());
            const auto resume = op.resume;
            // Open two distinct events immediately before this read. That
            // interval has no host, poll or scheduler operation. Close both
            // on success, or probe same-receiver recursion after returning.
            for (auto& from : fn.blocks) {
                for (auto& edge : from.exits) {
                    if (edge.resume == at) edge.resume = first;
                    if (edge.error_resume == at) edge.error_resume = first;
                }
            }
            op.resume = first + 2;
            const auto add = [&](std::uint32_t to, bool enter, std::uint32_t kind) {
                nvr::Exit edge;
                edge.kind = nvr::ExitKind::State;
                edge.operation = enter ? nvr::StateOp::HookEnter : nvr::StateOp::HookLeave;
                edge.resume = to;
                if (enter) {
                    edge.immediate = kind;
                    edge.arguments = {{nvr::ValueKind::Constant, policy_type, policy},
                                      {nvr::ValueKind::Slot, marker_type, receiver}};
                }
                fn.blocks.push_back({empty, {}, 0, {std::move(edge)}});
            };
            add(first + 1, true, 0);
            add(at, true, 1);
            add(first + 3, recurse, 0);
            add(resume, false, 0);
            return nvr::load(nvr::encode(image));
        }
    }
    throw std::runtime_error("missing real class receiver at W8 read boundary");
}

void verify_nested_hooks(const nvr::Image& compiled) {
    unsigned moved = 0;
    for (bool recurse : {false, true}) {
        const auto image = hook_image(compiled, recurse);
        for (auto quantum : {1U, 7U, 1024U}) {
            const auto baseline = run(image, quantum, 100'000, false, 0);
            const auto tested = run(image, quantum, 100'000, true, 0);
            same(baseline, tested);
            check(tested.evidence.nested_hook_migrations != 0,
                  "no actual native continuation moved with two open hook events");
            check(recurse ? tested.result.trap.kind == nvm::TrapKind::HookRecursion
                          : tested.result.completed && tested.text == "70368744180128 2720 2784\n",
                  "hook cleanup or same-receiver recursion was lost on migration");
            const auto serial = settings(quantum, 100'000);
            auto live = serial;
            nvm::WorkerHeapReadEvidence evidence;
            live.worker_heap_read_evidence = &evidence;
            const auto a = record(image, serial, {});
            const auto b = record(image, live, {});
            check(evidence.nested_hook_migrations && nvm::write_trace(a) == nvm::write_trace(b) &&
                  nvm::replay(image, a, {}, live).matches && nvm::replay(image, b, {}, serial).matches,
                  "moved legacy hook lifetime changed record or replay");
            moved += tested.evidence.nested_hook_migrations;
        }
    }
    std::cout << "nested_hook_migrations=" << moved << '\n';
}

nvr::Image pre_read_poll_image(nvr::Image image) {
    const auto graph = std::ranges::find_if(image.graphs, [](const auto& g) {
        return !g.input_lanes && g.nodes.empty() && g.outputs.empty();
    });
    check(graph != image.graphs.end(), "missing empty graph for poll");
    const auto empty = static_cast<std::uint32_t>(graph - image.graphs.begin());
    image.source_map.reset();
    for (auto& fn : image.functions) {
        for (std::uint32_t pc = 0; pc < fn.blocks.size(); ++pc) {
            const auto& block = fn.blocks[pc];
            if (block.exits.size() != 1) continue;
            const auto& exit = block.exits.front();
            if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::ReadElement) continue;
            const auto& t = image.types[exit.arguments[0].type];
            if (t.kind != nvr::TypeKind::Array || image.types[t.reference].width != 64) continue;
            // Expose an ordinary poll directly before the real compiled load.
            // With quantum 1 each scoped child can suspend at that boundary.
            const auto target = static_cast<std::uint32_t>(fn.blocks.size());
            for (auto& from : fn.blocks)
                for (auto& edge : from.exits)
                    if (edge.resume == pc) edge.resume = target;
            nvr::Exit poll;
            poll.poll = true;
            poll.resume = pc;
            fn.blocks.push_back({empty, {}, 0, {poll}});
            return nvr::load(nvr::encode(image));
        }
    }
    throw std::runtime_error("missing real W8 pre-read poll boundary");
}

void verify_paired(const nvr::Image& compiled) {
    const auto image = pre_read_poll_image(compiled);
    unsigned waves = 0, observed = 0, retired = 0, discarded = 0;
    unsigned bounded = 0;
    for (auto quantum : {1U, 2U, 7U, 1024U}) {
        for (auto alternate : {false, true}) {
            for (auto cap : {1U, 240U, 100'000U}) {
                for (auto scenario : {0U, 1U}) {
                    const auto baseline = run(image, quantum, cap, false, scenario, alternate);
                    const auto tested = run(image, quantum, cap, true, scenario, alternate, true);
                    same(baseline, tested);
                    const auto& e = tested.evidence;
                    check(e.paired_waves == e.simultaneous_borrows &&
                          e.paired_secondary_commits + e.paired_secondary_discarded <= e.paired_waves,
                          "native placement or ordered retirement evidence did not balance");
                    if (cap == 1) check(!e.handoffs, "an uncredited pair began");
                    if (cap == 240 && tested.result.trap.kind == nvm::TrapKind::StepLimit)
                        bounded += e.paired_waves;
                    waves += e.paired_waves;
                    observed += e.simultaneous_borrows;
                    retired += e.paired_secondary_commits;
                    discarded += e.paired_secondary_discarded;
                }
            }
        }
    }
    auto serial = settings(1, 100'000);
    auto paired = serial;
    nvm::WorkerHeapReadEvidence evidence;
    evidence.verify_paired_reads = true;
    paired.worker_heap_read_evidence = &evidence;
    const std::array<std::string, 1> bad_index{"bounds"};
    for (auto args : {std::span<const std::string>{}, std::span<const std::string>{bad_index}}) {
        const auto vanilla = record(image, serial, args);
        const auto observed_run = record(image, paired, args);
        const auto at_record = evidence.paired_secondary_commits;
        check(at_record && nvm::write_trace(vanilla) == nvm::write_trace(observed_run) &&
              nvm::replay(image, vanilla, args, paired).matches &&
              nvm::replay(image, observed_run, args, serial).matches && evidence.paired_secondary_commits > at_record,
              "two live frames changed success/bounds trace or failed to retire a replayed sibling");
    }
    check(waves && observed && retired && discarded && bounded,
          "missing actual paired frame, retirement, discard or step-limit evidence");
    std::cout << "live_read_waves=" << waves << " simultaneous_borrows=" << observed
              << " authority_secondary_commits=" << retired << " discarded_receipts=" << discarded
              << " held_near_step_limit=" << bounded << '\n';
}

void verify_paired_collections(const nvr::Image& compiled) {
    const auto image = pre_read_poll_image(compiled);
    unsigned stops = 0, workers = 0, others = 0, retired = 0, refusals = 0;
    for (auto quantum : {1U, 2U, 7U}) {
        for (auto scenario : {0U, 1U}) {
            for (bool alternate : {false, true}) {
                for (auto cap : {1U, 240U, 100'000U}) {
                    const auto baseline = run(image, quantum, cap, false, scenario, alternate);
                    const auto stopped = run(image, quantum, cap, true, scenario, alternate, true, true);
                    same(baseline, stopped);
                    const auto& e = stopped.evidence;
                    check(e.paired_collections == e.simultaneous_borrows && 2 * e.paired_collections <= e.paired_collector_roots,
                          "collection interrupted unacknowledged or incomplete reader roots");
                    stops += e.paired_collections;
                    workers += e.paired_collector_roots;
                    others += e.paired_collector_other_roots;
                    retired += e.paired_secondary_commits;
                    refusals += e.paired_collection_admission_refusals;
                }
            }
        }
    }
    auto serial = settings(1, 100'000);
    auto stopped = serial;
    nvm::WorkerHeapReadEvidence evidence;
    evidence.verify_paired_reads = evidence.verify_paired_read_collection = true;
    stopped.worker_heap_read_evidence = &evidence;
    const std::array<std::string, 1> bad_index{"bounded failure"};
    for (auto args : {std::span<const std::string>{}, std::span<const std::string>{bad_index}}) {
        const auto vanilla = record(image, serial, args);
        const auto at_start = evidence.paired_collections;
        const auto swept = record(image, stopped, args);
        const auto at_record = evidence.paired_collections;
        check(at_record > at_start && nvm::write_trace(vanilla) == nvm::write_trace(swept) &&
              nvm::replay(image, vanilla, args, stopped).matches &&
              nvm::replay(image, swept, args, serial).matches && evidence.paired_collections > at_record,
              "canonical safepoint changed reference trace or failed to interrupt replay");
    }
    check(stops && workers && others && retired, "missing actual sweep or post-sweep ordered receipt");
    std::cout << "stopped_reader_collections=" << stops << " worker_roots=" << workers
              << " nonworker_roots=" << others << " commits_after_stop=" << retired
              << " early_reclaim_refusals=" << refusals << '\n';
}

void verify_paired_gc_scheduler_sources(const nvr::Image& compiled) {
    const auto image = pre_read_poll_image(compiled);
    unsigned actual = 0, refused = 0;
    for (bool alternate : {false, true}) {
        for (auto quantum : {1U, 2U, 7U}) {
            const auto baseline = run(image, quantum, 100'000, false, 0, alternate);
            const auto stopped = run(image, quantum, 100'000, true, 0, alternate, true, true);
            same(baseline, stopped);
            check(stopped.result.completed && stopped.text == "12345 67890 910 38000\n",
                  "buffered, parked or guarded payload did not survive world stop");
            actual += stopped.evidence.paired_collection_scheduler_resources;
            refused += stopped.evidence.paired_collection_admission_refusals;
        }
    }
    check(actual != 0, "collector did not stop with buffered, parked and guarded roots simultaneously");
    const auto baseline = run(image, 1, 100'000, false, 1);
    const auto with_dead_text = run(image, 1, 100'000, true, 1, false, true, true);
    same(baseline, with_dead_text);
    check(with_dead_text.result.completed && with_dead_text.text == "12345 67890 910 38160\n" &&
          with_dead_text.evidence.paired_collection_admission_refusals != 0,
          "diagnostic collector did not decline early reclamation");
    refused += with_dead_text.evidence.paired_collection_admission_refusals;
    std::cout << "stops_with_scheduler_roots=" << actual << " scheduler_root_refusals=" << refused << '\n';
}

void verify_live_writes(const nvr::Image& image) {
    unsigned writes = 0, write_bounds = 0, near_limit = 0;
    for (auto quantum : {1U, 2U, 7U, 1024U}) {
        for (auto scenario : {0U, 1U}) {
            for (bool alternate : {false, true}) {
                for (auto cap : {1U, 240U, 100'000U}) {
                    const auto baseline = run(image, quantum, cap, false, scenario, alternate);
                    const auto native = run(image, quantum, cap, true, scenario, alternate, false, false, true);
                    same(baseline, native);
                    const auto& e = native.evidence;
                    writes += e.private_writes;
                    write_bounds += e.private_write_bounds;
                    if (cap == 1) check(!e.private_writes, "uncharged native store committed");
                    if (cap == 240 && native.result.trap.kind == nvm::TrapKind::StepLimit)
                        near_limit += e.private_writes;
                    if (cap == 100'000 && scenario == 0)
                        check(native.result.completed && e.private_writes &&
                              native.text == "71468255821792 1099511629793 1099511632482\n",
                              "native store did not change the correct private wide words");
                    if (cap == 100'000 && scenario == 1)
                        check(native.result.trap.kind == nvm::TrapKind::IndexOutOfBounds && e.private_write_bounds == 1,
                              "native bounds receipt did not resume the canonical fault");
                }
            }
        }
        const auto narrow = run(image, quantum, 100'000, true, 2, false, false, false, true);
        same(run(image, quantum, 100'000, false, 2), narrow);
        check(narrow.result.completed && !narrow.evidence.private_writes && narrow.text == "31\n",
              "a narrow store entered the private W8 profile");

        const auto serial_limits = settings(quantum, 100'000);
        auto native_limits = serial_limits;
        nvm::WorkerHeapReadEvidence evidence;
        evidence.verify_private_writes = true;
        native_limits.worker_heap_read_evidence = &evidence;
        const std::array<std::string, 1> invalid{"invalid write"};
        for (auto args : {std::span<const std::string>{}, std::span<const std::string>{invalid}}) {
            const auto before = evidence.private_writes;
            const auto serial = record(image, serial_limits, args);
            const auto native = record(image, native_limits, args);
            const auto after = evidence.private_writes;
            check(after > before && nvm::write_trace(serial) == nvm::write_trace(native) &&
                  nvm::replay(image, serial, args, native_limits).matches &&
                  nvm::replay(image, native, args, serial_limits).matches && evidence.private_writes > after,
                  "native store or its bounds trap changed trace bytes or cross replay");
        }
    }
    check(writes && write_bounds && near_limit, "missing native store, checked bounds or tight credit evidence");
    std::cout << "exclusive_live_stores=" << writes << " live_store_bounds=" << write_bounds
              << " stores_before_step_limit=" << near_limit << '\n';
}

nvr::Image poll_bounded_store_image(nvr::Image image, unsigned quantum = 1) {
    const auto graph = std::ranges::find_if(image.graphs, [](const auto& g) {
        return !g.input_lanes && g.nodes.empty() && g.outputs.empty();
    });
    check(graph != image.graphs.end(), "missing empty graph for the store fixture poll");
    const auto empty = static_cast<std::uint32_t>(graph - image.graphs.begin());
    image.source_map.reset();
    for (auto& fn : image.functions) {
        for (std::uint32_t pc = 0; pc < fn.blocks.size(); ++pc) {
            auto& block = fn.blocks[pc];
            if (block.exits.size() != 1) continue;
            auto& store = block.exits.front();
            if (store.kind != nvr::ExitKind::State || store.operation != nvr::StateOp::WriteElement) continue;
            const auto& type = image.types[store.arguments[0].type];
            if (type.kind != nvr::TypeKind::Array || image.types[type.reference].width != 64) continue;
            const auto original_resume = store.resume;
            const auto pre = static_cast<std::uint32_t>(fn.blocks.size());
            for (auto& from : fn.blocks)
                for (auto& edge : from.exits)
                    if (edge.resume == pc) edge.resume = pre;
            store.resume = pre + quantum;
            nvr::Exit poll;
            poll.poll = true;
            for (unsigned i = 0; i < quantum; ++i) {
                poll.resume = i + 1 == quantum ? pc : static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                fn.blocks.push_back({empty, {}, 0, {poll}});
            }
            for (unsigned i = 0; i < quantum; ++i) {
                poll.resume = i + 1 == quantum ? original_resume : static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                fn.blocks.push_back({empty, {}, 0, {poll}});
            }
            return nvr::load(nvr::encode(image));
        }
    }
    throw std::runtime_error("missing verified W8 private store body");
}

struct SlicedReservation {
    nvm::ReferencePairReservationEvidence evidence;
    std::vector<std::uint64_t> schedule;
    std::vector<std::uint64_t> function_steps;
    using Site = std::tuple<std::uint32_t, std::uint32_t, std::uint64_t, std::uint64_t,
                            std::uint64_t, std::uint64_t, std::uint64_t>;
    std::vector<Site> task_sites;
    std::uint64_t steps = 0;
    std::uint64_t tick = 0;
    std::uint64_t peak_heap = 0;
    std::uint64_t peak_stack = 0;
    std::string output;
    std::int32_t status = 0;
};

SlicedReservation run_reserved_slices(const nvr::Image& image, std::uint64_t allowance, bool reserve,
                                      bool rollback = false, bool custom = false, unsigned quantum = 1,
                                      bool refuse_capacity = false, bool native = false, bool withdraw = false,
                                      unsigned worker_start_limit = 8, bool scalar = false, unsigned scalar_width = 2,
                                      bool steal = false, bool writer_handoff = false, bool reject_writer = false) {
    SlicedReservation result;
    result.evidence.rollback_first = rollback;
    result.evidence.reject_capacity_first = refuse_capacity;
    result.evidence.verify_native_stores = native;
    result.evidence.verify_native_writer_handoff = writer_handoff;
    result.evidence.reject_first_native_writer_handoff = reject_writer;
    result.evidence.verify_native_scalar_fragments = scalar;
    result.evidence.native_scalar_width = scalar_width;
    result.evidence.verify_native_scalar_steal = steal;
    result.evidence.withdraw_first_native_owner = withdraw;
    result.evidence.native_worker_start_limit = worker_start_limit;
    if (native || scalar) result.evidence.allocation_fence = &native_allocation_fence;
    struct AllocationFence {
        explicit AllocationFence(const nvm::ReferencePairReservationEvidence* evidence) {
            allocation_fence = evidence;
        }
        ~AllocationFence() { allocation_fence = nullptr; }
    } fence(reserve ? &result.evidence : nullptr);
    Alternate chooser;
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    const auto bindings = nvm::bind(image, providers);
    auto limits = settings(quantum, 100'000);
    limits.schedule = &result.schedule;
    if (reserve) limits.reference_pair_reservation = &result.evidence;
    if (custom) limits.chooser = &chooser;
    nvm::Execution exec(image, std::span<const std::string>{}, limits);
    for (;;) {
        const auto steps = exec.steps();
        const auto event = exec.advance_slice(allowance);
        check(exec.steps() - steps <= allowance, "reserved FIFO batch spent caller steps before authorization");
        if (!event) continue;
        if (event->kind == nvm::Event::Kind::Completed) {
            result.steps = exec.steps();
            result.function_steps = exec.function_steps();
            result.tick = exec.tick();
            for (const auto& site : exec.task_profile())
                result.task_sites.emplace_back(site.function, site.block, site.tasks, site.steps,
                                               site.runnable_ticks, site.channel_ticks, site.host_ticks);
            result.peak_heap = exec.peak_heap_cells();
            result.peak_stack = exec.peak_stack_cells();
            result.output = sink.contents();
            result.status = event->status;
            return result;
        }
        check(event->kind == nvm::Event::Kind::HostRequest && !event->overlapping,
              "unexpected event during reserved-slice fixture");
        exec.complete(bindings.services.at(event->request.import)->invoke(event->request));
    }
}

nvr::Image fifo_scalar_image(nvr::Image image, bool nonbinary = false, bool managed = false,
                                 std::uint64_t call_limit = 0, unsigned quantum = 1) {
    const auto empty = std::ranges::find_if(image.graphs, [](const auto& g) {
        return !g.input_lanes && g.nodes.empty() && g.outputs.empty();
    });
    check(empty != image.graphs.end(), "missing empty graph for scalar boundary");
    const auto poll_graph = static_cast<std::uint32_t>(empty - image.graphs.begin());
    image.source_map.reset();
    for (auto& fn : image.functions) {
        if (fn.parameter_count < 3 || image.types[fn.frame_types[2]].kind != nvr::TypeKind::Unsigned ||
            image.types[fn.frame_types[2]].width != 64) continue;
        for (std::uint32_t pc = 0; pc < fn.blocks.size(); ++pc) {
            auto& block = fn.blocks[pc];
            if (block.exits.size() != 1) continue;
            auto& store = block.exits.front();
            if (store.kind != nvr::ExitKind::State || store.operation != nvr::StateOp::WriteElement) continue;
            const auto receiver = store.arguments[0];
            const auto& array = image.types[receiver.type];
            if (receiver.kind != nvr::ValueKind::Slot || array.kind != nvr::TypeKind::Array ||
                array.reference != fn.frame_types[2]) continue;
            const nvr::Value slot{nvr::ValueKind::Slot, fn.frame_types[2], 2};
            store.arguments[2] = slot; // The real next store consumes both scalar results.
            const auto base = static_cast<std::uint32_t>(fn.blocks.size());
            for (auto& from : fn.blocks)
                for (auto& edge : from.exits)
                    if (edge.resume == pc) edge.resume = base;
            // Each graph toggles a different low bit. The second explicitly
            // reads the first one's assigned slot, not a detached constant.
            nvr::Exit poll;
            poll.poll = true;
            const auto add_poll = [&](std::uint32_t next) {
                poll.resume = next;
                fn.blocks.push_back({poll_graph, {}, 0, {poll}});
            };
            for (unsigned i = 0; i < quantum; ++i)
                add_poll(static_cast<std::uint32_t>(fn.blocks.size()) + 1);
            const unsigned repeats = quantum > 1 ? 3 : 1;
            for (unsigned repeat = 0; repeat < repeats; ++repeat) {
                for (std::uint32_t i = 0; i < 2; ++i) {
                    nvr::Graph graph;
                    graph.input_lanes = 64;
                    for (std::uint32_t bit = 0; bit < 64; ++bit) graph.outputs.push_back(bit == i ? 64 : bit);
                    graph.nodes.push_back({nvr::Activation::Identity, nonbinary && i == 1 ? 3 : 1, {{i, -1}}});
                    const auto graph_index = static_cast<std::uint32_t>(image.graphs.size());
                    image.graphs.push_back(std::move(graph));
                    nvr::Exit next;
                    next.resume = static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                    next.assignments.push_back({slot.index, {nvr::ValueKind::Lanes, slot.type, 0}});
                    if (managed && i == 1) next.assignments.push_back({receiver.index, receiver});
                    fn.blocks.push_back({graph_index, {slot}, 0, {next}});
                    if (i == 0) {
                        for (unsigned j = 1; j < quantum; ++j)
                            add_poll(static_cast<std::uint32_t>(fn.blocks.size()) + 1);
                    }
                }
                add_poll(repeat + 1 == repeats ? pc : static_cast<std::uint32_t>(fn.blocks.size()) + 1);
            }
            fn.max_steps = call_limit;
            return nvr::load(nvr::encode(image));
        }
    }
    throw std::runtime_error("missing scoped compiled scalar consumer");
}

#include "resident-replay.inc"
#include "resident-observable.inc"

void verify_resident_scalar_fragments(const nvr::Image& compiled) {
    const auto image = fifo_scalar_image(compiled);
    const auto baseline = run_reserved_slices(image, 6, false);
    const auto pure = run_reserved_slices(image, 6, true, false, false, 1, false, false, false, 2, true);
    const auto short_slice = run_reserved_slices(image, 5, true, false, false, 1, false, false, false, 2, true);
    const auto parity = [](const auto& a, const auto& b) {
        return a.steps == b.steps && a.tick == b.tick && a.schedule == b.schedule &&
               a.function_steps == b.function_steps && a.task_sites == b.task_sites &&
               a.peak_heap == b.peak_heap && a.peak_stack == b.peak_stack &&
               a.output == b.output && a.status == b.status;
    };
    const auto& result = pure.evidence;
    check(parity(baseline, pure) && parity(baseline, short_slice), "pure FIFO fragment changed application observables");
    check(result.scalar_fragment_grants && result.scalar_fragment_grants == result.completed &&
          result.scalar_graph_steps == 4 * result.completed && result.retired_steps == 6 * result.completed &&
          result.scalar_fragments_overlapped == 2 * result.completed &&
          result.native_worker_starts == 2 && result.native_worker_joins == 2 &&
          result.native_reused_waves + 1 == result.completed && !result.native_writes,
          "resident workers did not actually execute both dependent NVR graph fragments");
    check(short_slice.evidence.budget_refusals && !short_slice.evidence.reserved_steps &&
          !short_slice.evidence.native_worker_starts, "five caller credits started a six-credit scalar grant");
    const auto managed = fifo_scalar_image(compiled, false, true);
    const auto managed_reference = run_reserved_slices(managed, 6, false);
    const auto managed_attempt = run_reserved_slices(managed, 6, true, false, false, 1, false, false, false, 2, true);
    check(parity(managed_reference, managed_attempt) && !managed_attempt.evidence.reserved_steps,
          "managed slot assignment entered the pure scalar fragment");

    auto standard = settings(1, 100'000);
    auto enabled = standard;
    nvm::ReferencePairReservationEvidence evidence;
    evidence.verify_native_scalar_fragments = true;
    evidence.allocation_fence = &native_allocation_fence;
    enabled.reference_pair_reservation = &evidence;
    const auto traces = [&](const nvr::Image& tested, std::span<const std::string> args,
                            nvm::TrapKind expected, bool trapping) {
        const auto a = record(tested, standard, args);
        const auto b = record(tested, enabled, args);
        check((!trapping || b.trap.kind == expected) && nvm::write_trace(a) == nvm::write_trace(b) &&
              nvm::replay(tested, a, args, enabled).matches &&
              nvm::replay(tested, b, args, standard).matches,
              "resident scalar fragment changed canonical traps or replay");
    };
    traces(image, {}, nvm::TrapKind::StepLimit, false);
    check(evidence.scalar_fragment_grants > 0, "record/replay never used actual native scalar turns");
    const auto trap_refusals = evidence.scalar_trap_refusals;
    traces(fifo_scalar_image(compiled, true), {}, nvm::TrapKind::NonBinaryLane, true);
    check(evidence.scalar_trap_refusals > trap_refusals,
          "the worker never rejected an actual dynamic graph failure before canonical fallback");
    traces(fifo_scalar_image(compiled, false, false, 70), {}, nvm::TrapKind::StepLimit, true);
    std::cout << "resident_scalar_grants=" << result.scalar_fragment_grants
              << " overlapping_task_fragments=" << result.scalar_fragments_overlapped
              << " worker_graph_steps=" << result.scalar_graph_steps
              << " short_slice_refusals=" << short_slice.evidence.budget_refusals
              << " managed_transfer_refused=1 dynamic_refusals=" << evidence.scalar_trap_refusals << '\n';
}

void verify_wide_scalar_fragments(const nvr::Image& compiled, const nvr::Image& cancelled) {
    const auto image = fifo_scalar_image(compiled);
    const auto trapping = fifo_scalar_image(compiled, true);
    const auto call_limited = fifo_scalar_image(compiled, false, false, 70);
    const auto shape_refused = fifo_scalar_image(compiled, false, true);
    const auto cancel_image = fifo_scalar_image(cancelled);
    const auto parity = [](const auto& a, const auto& b) {
        return a.steps == b.steps && a.tick == b.tick && a.schedule == b.schedule &&
               a.function_steps == b.function_steps && a.task_sites == b.task_sites &&
               a.peak_heap == b.peak_heap && a.peak_stack == b.peak_stack &&
               a.output == b.output && a.status == b.status;
    };
    for (const unsigned width : {1U, 2U, 4U, 8U}) {
        const auto budget = width * 3;
        const auto reference = run_reserved_slices(image, budget, false);
        const auto run = [&](const nvr::Image& tested, unsigned allowance, unsigned start_cap = 8,
                             bool steal = true) {
            return run_reserved_slices(tested, allowance, true, false, false, 1, false, false, false,
                                       start_cap, true, width, steal);
        };
        const auto no_steal = run(image, budget, 8, false);
        const auto wide = run(image, budget);
        const auto short_run = run(image, budget - 1);
        const auto partial = run(image, budget, width - 1);
        const auto& found = wide.evidence;
        check(parity(reference, wide) && parity(no_steal, wide) &&
              parity(reference, short_run) && parity(reference, partial),
              "wide pure FIFO fragment changed authoritative schedule or application results");
        check(found.scalar_fragment_grants > 1 && found.scalar_peak_wave == width &&
              found.scalar_graph_steps == 2 * width * found.scalar_fragment_grants &&
              found.scalar_root_packet_migrations == width * found.scalar_fragment_grants &&
              found.scalar_root_handles >= found.scalar_root_packet_migrations &&
              found.scalar_fragments_overlapped == (width > 1 ? width * found.scalar_fragment_grants : 0) &&
              found.retired_steps == budget * found.scalar_fragment_grants &&
              found.native_worker_starts == width && found.native_worker_joins == width &&
              found.native_worker_park_cycles == width * (1 + found.scalar_fragment_grants) &&
              found.native_reused_waves + 1 == found.scalar_fragment_grants &&
              found.stale_native_claim_refusals == width * found.native_reused_waves,
              "configured width did not execute independent rooted frames across exact resident claims");
        const auto donations = (width / 2) * found.scalar_fragment_grants;
        check(found.scalar_stolen_continuations == donations && found.scalar_stolen_graph_steps == donations &&
              found.scalar_stale_steal_claim_refusals == donations && found.scalar_local_continuations == donations &&
              !no_steal.evidence.scalar_stolen_continuations &&
              no_steal.evidence.scalar_fragment_grants == found.scalar_fragment_grants,
              "resident peers did not steal the exact previously rooted native continuation");
        check(short_run.evidence.budget_refusals && !short_run.evidence.reserved_steps &&
              !short_run.evidence.native_worker_starts &&
              partial.evidence.native_worker_starts == width - 1 &&
              partial.evidence.native_worker_joins == width - 1 &&
              partial.evidence.returned_steps == partial.evidence.reserved_steps &&
              partial.evidence.reserved_steps && !partial.evidence.scalar_fragment_grants,
              "wide budget or partial startup allowed an invalid scalar wave");
        const auto rejected = run(shape_refused, budget);
        check(parity(run_reserved_slices(shape_refused, budget, false), rejected) &&
              !rejected.evidence.reserved_steps, "wide pure admission accepted a managed slot");

        const auto baseline = settings(1, 100'000);
        auto enabled = baseline;
        nvm::ReferencePairReservationEvidence trace_proof;
        trace_proof.verify_native_scalar_fragments = true;
        trace_proof.native_scalar_width = width;
        trace_proof.verify_native_scalar_steal = true;
        enabled.reference_pair_reservation = &trace_proof;
        for (const auto* tested : {&image, &trapping, &call_limited}) {
            const auto a = record(*tested, baseline, {});
            const auto b = record(*tested, enabled, {});
            check(a.steps == b.steps && nvm::write_trace(a) == nvm::write_trace(b) &&
                  nvm::replay(*tested, a, {}, enabled).matches &&
                  nvm::replay(*tested, b, {}, baseline).matches, "wide scope changed trace or checked trap");
            if (tested == &trapping) check(b.trap.kind == nvm::TrapKind::NonBinaryLane, "missing graph trap");
            if (tested == &call_limited) check(b.trap.kind == nvm::TrapKind::StepLimit, "missing frame-call trap");
        }
        const auto prior_grants = trace_proof.scalar_fragment_grants;
        const auto ca = record(cancel_image, baseline, {});
        const auto cb = record(cancel_image, enabled, {});
        check(ca.outcome.completed && cb.outcome.completed && ca.steps == cb.steps &&
              nvm::write_trace(ca) == nvm::write_trace(cb) &&
              nvm::replay(cancel_image, ca, {}, enabled).matches &&
              trace_proof.scalar_cancel_refusals && trace_proof.scalar_fragment_grants == prior_grants,
              "cancelled scope issued a wide native scalar grant or changed cancellation outcome");
        auto capped = baseline;
        auto enabled_capped = enabled;
        capped.max_steps = enabled_capped.max_steps = 300;
        const auto ga = record(image, capped, {});
        const auto gb = record(image, enabled_capped, {});
        check(gb.trap.kind == nvm::TrapKind::StepLimit && ga.steps == gb.steps &&
              nvm::write_trace(ga) == nvm::write_trace(gb) && nvm::replay(image, ga, {}, enabled_capped).matches,
              "wide scalar reservation changed cumulative step exhaustion");
        check(trace_proof.scalar_fragment_grants && trace_proof.scalar_peak_wave == width &&
              trace_proof.scalar_stolen_continuations == (width / 2) * trace_proof.scalar_fragment_grants &&
              trace_proof.native_worker_starts == trace_proof.native_worker_joins,
              "wide trace did not exercise native commits and final worker shutdown");
        std::cout << "wide_scalar_worker_count=" << width << " grants=" << found.scalar_fragment_grants
                  << " overlap=" << found.scalar_fragments_overlapped
                  << " rooted_frames=" << found.scalar_root_packet_migrations
                  << " rooted_handles=" << found.scalar_root_handles
                  << " graph_steps=" << found.scalar_graph_steps
                  << " partial_start_joins=" << partial.evidence.native_worker_joins
                  << " cancelled_refusals=" << trace_proof.scalar_cancel_refusals
                  << " stolen_continuations=" << found.scalar_stolen_continuations
                  << " stolen_graph_steps=" << found.scalar_stolen_graph_steps
                  << " local_continuations=" << found.scalar_local_continuations
                  << " stale_migration_refusals=" << found.scalar_stale_steal_claim_refusals << '\n';
    }
    nvm::ReferencePairReservationEvidence invalid;
    invalid.verify_native_scalar_fragments = true;
    invalid.native_scalar_width = 3;
    auto enabled = settings(1, 100'000);
    enabled.reference_pair_reservation = &invalid;
    bool refused = false;
    try { static_cast<void>(record(image, enabled, {})); }
    catch (const std::invalid_argument&) { refused = true; }
    check(refused && !invalid.native_worker_starts, "unsupported scalar worker width did not fail closed");
}

void verify_scalar_quantum(const nvr::Image& compiled, const nvr::Image& cancelled) {
    const auto parity = [](const auto& a, const auto& b) {
        return a.steps == b.steps && a.tick == b.tick && a.schedule == b.schedule &&
               a.function_steps == b.function_steps && a.task_sites == b.task_sites &&
               a.peak_heap == b.peak_heap && a.peak_stack == b.peak_stack &&
               a.output == b.output && a.status == b.status;
    };
    for (unsigned quantum : {2U, 3U, 4U}) {
        const auto image = fifo_scalar_image(compiled, false, false, 0, quantum);
        const auto invalid = fifo_scalar_image(compiled, true, false, 0, quantum);
        const auto count_limited = fifo_scalar_image(compiled, false, false, 80, quantum);
        const auto cancelled_image = fifo_scalar_image(cancelled, false, false, 0, quantum);
        for (unsigned width : {1U, 2U, 4U, 8U}) {
            const auto budget = width * (2 + quantum);
            const auto plain = run_reserved_slices(image, budget, false, false, false, quantum);
            const auto run = [&](std::uint64_t allowance) {
                return run_reserved_slices(image, allowance, true, false, false, quantum, false, false, false,
                                           8, true, width, true);
            };
            const auto native = run(127);
            const auto scarce = run(budget - 1);
            const auto& proof = native.evidence;
            const auto turns = width * proof.scalar_fragment_grants;
            if (!proof.scalar_fragment_grants || !scarce.evidence.budget_refusals ||
                !parity(plain, native) || !parity(plain, scarce))
                std::cerr << "scalar q=" << quantum << " w=" << width << " grants="
                          << proof.scalar_fragment_grants << " short=" << scarce.evidence.budget_refusals
                          << " parity=" << parity(plain, native) << ',' << parity(plain, scarce)
                          << " polls=" << proof.scalar_poll_steps << " graphs=" << proof.scalar_graph_steps
                          << " reserves=" << proof.reservations << " worker starts=" << proof.native_worker_starts
                          << " refusals=" << proof.scalar_trap_refusals << " native budget=" << proof.budget_refusals << '\n';
            check(parity(plain, native) && parity(plain, scarce) && proof.scalar_fragment_grants &&
                  proof.scalar_peak_wave == width && proof.scalar_graph_steps == turns * 2 &&
                  proof.scalar_poll_steps == turns * quantum && proof.scalar_interior_polls == turns * (quantum - 1) &&
                  proof.retired_steps == proof.scalar_poll_steps + proof.scalar_graph_steps &&
                  proof.scalar_root_packet_migrations == turns &&
                  proof.scalar_stolen_continuations == proof.scalar_fragment_grants * (width / 2) &&
                  scarce.evidence.budget_refusals && !scarce.evidence.reserved_steps,
                  "multi-poll scalar grant missed its complete FIFO quantum or changed canonical semantics");
            auto serial = settings(quantum, 100'000);
            auto enabled = serial;
            nvm::ReferencePairReservationEvidence trace;
            trace.verify_native_scalar_fragments = true;
            trace.verify_native_scalar_steal = true;
            trace.native_scalar_width = width;
            enabled.reference_pair_reservation = &trace;
            for (const auto* specimen : {&image, &invalid, &count_limited, &cancelled_image}) {
                const auto before = trace.scalar_fragment_grants;
                const auto a = record(*specimen, serial, {});
                const auto b = record(*specimen, enabled, {});
                check(a.steps == b.steps && nvm::write_trace(a) == nvm::write_trace(b) &&
                      nvm::replay(*specimen, a, {}, enabled).matches &&
                      nvm::replay(*specimen, b, {}, serial).matches,
                      "multi-poll scalar grant changed checked traps or legacy replay");
                if (specimen == &image)
                    check(b.outcome.completed && trace.scalar_fragment_grants > before,
                          "ordinary scoped join reached no verified multi-poll grants during replay");
                if (specimen == &invalid)
                    check(b.trap.kind == nvm::TrapKind::NonBinaryLane, "missing canonical graph trap");
                if (specimen == &count_limited)
                    check(b.trap.kind == nvm::TrapKind::StepLimit, "missing canonical call budget trap");
                if (specimen == &cancelled_image)
                    check(b.outcome.completed && trace.scalar_cancel_refusals && trace.scalar_fragment_grants == before,
                          "a cancelled scope published a multi-poll native turn");
            }
            std::cout << "scalar_quantum=" << quantum << " worker_width=" << width
                      << " native_grants=" << proof.scalar_fragment_grants
                      << " exact_interior_polls=" << proof.scalar_interior_polls
                      << " stolen_continuations=" << proof.scalar_stolen_continuations
                      << " cancelled_refusals=" << trace.scalar_cancel_refusals << '\n';
        }
    }
    const auto unsupported = fifo_scalar_image(compiled, false, false, 0, 5);
    const auto fallback = run_reserved_slices(unsupported, 28, true, false, false, 5, false, false, false, 8, true, 4, true);
    check(parity(run_reserved_slices(unsupported, 28, false, false, false, 5), fallback) &&
          !fallback.evidence.reserved_steps && !fallback.evidence.native_worker_starts,
          "unsupported quantum unexpectedly admitted a native wave");
}

void verify_scalar_cancellation(const nvr::Image& compiled) {
    const auto image = fifo_scalar_image(compiled);
    const auto standard = settings(1, 100'000);
    auto enabled = standard;
    nvm::ReferencePairReservationEvidence evidence;
    evidence.verify_native_scalar_fragments = true;
    enabled.reference_pair_reservation = &evidence;
    const auto a = record(image, standard, {});
    const auto b = record(image, enabled, {});
    check(a.outcome.completed && b.outcome.completed && a.steps == b.steps &&
          nvm::write_trace(a) == nvm::write_trace(b) && nvm::replay(image, a, {}, enabled).matches &&
          nvm::replay(image, b, {}, standard).matches && evidence.scalar_cancel_refusals > 0 &&
          !evidence.scalar_fragment_grants, "cancelled scope did not refuse worker fragments with exact parity");
    std::cout << "cancelled_fragment_refusals=" << evidence.scalar_cancel_refusals << '\n';
}

nvr::Image fifo_join_park_image(nvr::Image image, unsigned quantum, bool reissue = false) {
    const auto empty = std::ranges::find_if(image.graphs, [](const auto& graph) {
        return !graph.input_lanes && graph.nodes.empty() && graph.outputs.empty();
    });
    check(empty != image.graphs.end(), "join fixture has no empty graph");
    const auto poll_graph = static_cast<std::uint32_t>(empty - image.graphs.begin());
    image.source_map.reset();
    for (auto& fn : image.functions) {
        for (std::uint32_t pc = 0; pc < fn.blocks.size(); ++pc) {
            auto& source = fn.blocks[pc];
            if (source.exits.size() != 1 || source.exits[0].kind != nvr::ExitKind::Scheduler ||
                source.exits[0].scheduler != nvr::SchedulerOp::Join ||
                source.exits[0].arguments.front().kind != nvr::ValueKind::Slot) continue;
            auto& join = source.exits[0];
            const auto handle_type = join.arguments.front().type;
            if (join.result_slot >= fn.frame_types.size() ||
                image.types[fn.frame_types[join.result_slot]].kind != nvr::TypeKind::Signed ||
                image.types[fn.frame_types[join.result_slot]].width != 32) continue;
            // The compiler lowered plain Join into a typed helper whose
            // first argument is the wrapper object. Keep that exact helper
            // and its genuine checked handle extraction in place.
            const auto original_resume = join.resume;
            const auto base = static_cast<std::uint32_t>(fn.blocks.size());
            const auto scratch = static_cast<std::uint32_t>(fn.frame_types.size());
            const auto constant = static_cast<std::uint32_t>(image.constants.size());
            image.constants.push_back({handle_type, std::vector<std::uint8_t>(8)});
            fn.frame_types.push_back(handle_type);
            for (auto& block : fn.blocks)
                for (auto& edge : block.exits)
                    if (edge.resume == pc) edge.resume = base;
            join.resume = base + quantum + 2;
            for (unsigned i = 0; i < quantum; ++i) {
                nvr::Exit poll;
                poll.poll = true;
                poll.resume = static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                fn.blocks.push_back({poll_graph, {}, 0, {poll}});
            }
            const nvr::Value slot{nvr::ValueKind::Slot, handle_type, scratch};
            for (unsigned bit = 0; bit < 2; ++bit) {
                nvr::Graph graph;
                graph.input_lanes = 64;
                for (unsigned lane = 0; lane < 64; ++lane) graph.outputs.push_back(lane == bit ? 64 : lane);
                graph.nodes.push_back({nvr::Activation::Identity, 1, {{bit, -1}}});
                const auto graph_index = static_cast<std::uint32_t>(image.graphs.size());
                image.graphs.push_back(std::move(graph));
                nvr::Exit next;
                next.resume = bit == 0 ? static_cast<std::uint32_t>(fn.blocks.size()) + 1 : pc;
                next.assignments.push_back({slot.index, {nvr::ValueKind::Lanes, slot.type, 0}});
                const auto input = bit == 0 ? nvr::Value{nvr::ValueKind::Constant, handle_type, constant} : slot;
                fn.blocks.push_back({graph_index, {input}, 0, {next}});
            }
            if (reissue) {
                // Reach two worker-eligible, dependent scalar graph blocks
                // immediately after the compiler-produced Join wake. Their
                // scratch result is independently checked after a real poll.
                for (unsigned bit : {2U, 3U}) {
                    nvr::Graph graph;
                    graph.input_lanes = 64;
                    for (unsigned lane = 0; lane < 64; ++lane) graph.outputs.push_back(lane == bit ? 64 : lane);
                    graph.nodes.push_back({nvr::Activation::Identity, 1, {{bit, -1}}});
                    const auto graph_index = static_cast<std::uint32_t>(image.graphs.size());
                    image.graphs.push_back(std::move(graph));
                    nvr::Exit next;
                    next.resume = static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                    next.assignments.push_back({slot.index, {nvr::ValueKind::Lanes, slot.type, 0}});
                    fn.blocks.push_back({graph_index, {slot}, 0, {next}});
                }
                for (unsigned i = 0; i < quantum; ++i) {
                    nvr::Exit poll;
                    poll.poll = true;
                    poll.resume = static_cast<std::uint32_t>(fn.blocks.size()) + 1;
                    fn.blocks.push_back({poll_graph, {}, 0, {poll}});
                }
            }
            // After Join wakes, the real helper must see both pure receipt
            // writes before its normal return of the genuine child result.
            const auto guard = static_cast<std::uint32_t>(image.graphs.size());
            image.graphs.push_back(reissue ?
                nvr::Graph{64, {{nvr::Activation::Relu, -3, {{0, 1}, {1, 1}, {2, 1}, {3, 1}}}}, {64}} :
                nvr::Graph{64, {{nvr::Activation::Relu, -1, {{0, 1}, {1, 1}}}}, {64}});
            nvr::Exit failure, success;
            failure.kind = nvr::ExitKind::Trap;
            failure.reason = static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure);
            success.resume = original_resume;
            fn.blocks.push_back({guard, {slot}, 0, {failure, success}});
            return nvr::load(nvr::encode(image));
        }
    }
    throw std::runtime_error("missing ordinary compiled nested Join");
}

void verify_native_join_parking(const nvr::Image& compiled, unsigned width = 1) {
    struct JoinObserver final : nvm::JoinCommitObserver {
        std::vector<std::tuple<nvm::JoinCommit::Kind, std::uint64_t, std::uint64_t, std::uint64_t,
                               std::uint64_t, std::uint32_t>> commits;
        void committed(const nvm::JoinCommit& event) override {
            commits.emplace_back(event.kind, event.tick, event.parent, event.child, event.scope, event.value);
        }
    };
    for (unsigned quantum : {1U, 2U}) {
        const auto image = fifo_join_park_image(compiled, quantum);
        const std::array<std::string, 1> cancelled{"cancel"};
        const std::array<std::string, 2> fast_child{"immediate", "child"};
        for (const auto args : {std::span<const std::string>{}, std::span<const std::string>(cancelled),
                                std::span<const std::string>(fast_child)}) {
            for (bool lose_admission : {false, true}) {
                auto baseline = settings(quantum, 100'000);
                auto enabled = baseline;
                JoinObserver on_reference, on_native;
                baseline.join_commit_observer = &on_reference;
                enabled.join_commit_observer = &on_native;
                nvm::ReferencePairReservationEvidence proof;
                proof.verify_native_scalar_fragments = true;
                proof.verify_native_scalar_steal = true;
                proof.verify_native_join_park = true;
                proof.native_scalar_width = width;
                proof.reject_first_native_join_park = lose_admission;
                proof.allocation_fence = &native_allocation_fence;
                enabled.reference_pair_reservation = &proof;
                const auto a = record(image, baseline, args);
                const auto b = record(image, enabled, args);
                check(a.outcome.completed && b.outcome.completed && a.steps == b.steps &&
                      a.peak_heap_cells == b.peak_heap_cells && a.peak_stack_cells == b.peak_stack_cells &&
                      on_reference.commits == on_native.commits &&
                      nvm::write_trace(a) == nvm::write_trace(b),
                      "authoritative native Join park or wake changed results or event order");
                if (args.empty()) {
                    const bool correct = proof.native_join_parks && proof.native_join_parks == proof.native_join_wakes &&
                        proof.native_join_wakes == proof.native_join_resumes &&
                        proof.native_join_parks == width * proof.scalar_fragment_grants &&
                        // A rejected reservation can contain real worker
                        // steals but never a logical Join park or wake.
                        proof.scalar_stolen_continuations ==
                            (width / 2) * (proof.scalar_fragment_grants + proof.native_join_commit_refusals) &&
                        proof.native_join_commit_refusals == unsigned(lose_admission) &&
                        (!lose_admission || proof.returned_steps);
                    if (!correct)
                        std::cerr << "Join q=" << quantum << " width=" << width << " grants=" << proof.scalar_fragment_grants
                                  << " parks=" << proof.native_join_parks << " wakes=" << proof.native_join_wakes
                                  << " resumes=" << proof.native_join_resumes << " steals=" << proof.scalar_stolen_continuations
                                  << " refused=" << proof.native_join_commit_refusals << " returned=" << proof.returned_steps
                                  << " immediate=" << proof.native_join_immediate_refusals
                                  << " worker starts=" << proof.native_worker_starts
                                  << " budgets=" << proof.budget_refusals
                                  << " preflight=" << proof.reservations << '\n';
                    check(correct, "real worker-owned parent did not park, wake, and resume through canonical Join");
                    std::cout << "native_join_quantum=" << quantum << " worker_width=" << width
                              << " parks=" << proof.native_join_parks
                              << " wakes=" << proof.native_join_wakes
                              << " resumes=" << proof.native_join_resumes
                              << " peer_steals=" << proof.scalar_stolen_continuations
                              << " refused_before_commit=" << proof.native_join_commit_refusals << '\n';
                } else if (args.size() == 1) {
                    check(proof.scalar_cancel_refusals && !proof.native_join_parks,
                          "cancelled scope entered native Join park");
                } else {
                    check(proof.native_join_immediate_refusals && !proof.native_join_parks,
                          "a ready immediate Join entered native parked profile");
                }
                on_reference.commits.clear();
                on_native.commits.clear();
                check(nvm::replay(image, a, args, enabled).matches &&
                      nvm::replay(image, b, args, baseline).matches && on_native.commits == on_reference.commits,
                      "native parked Join changed cross-replay wake ordering");
            }
        }
    }
}

void verify_native_join_reissue(const nvr::Image& compiled, unsigned width) {
    struct JoinObserver final : nvm::JoinCommitObserver {
        std::vector<std::tuple<nvm::JoinCommit::Kind, std::uint64_t, std::uint64_t, std::uint64_t,
                               std::uint64_t, std::uint32_t>> commits;
        void committed(const nvm::JoinCommit& event) override {
            commits.emplace_back(event.kind, event.tick, event.parent, event.child, event.scope, event.value);
        }
    };
    for (unsigned quantum : {1U, 2U}) {
        const auto image = fifo_join_park_image(compiled, quantum, true);
        for (bool reject : {false, true}) {
            auto plain = settings(quantum, 100'000);
            auto enabled = plain;
            JoinObserver a_events, b_events;
            plain.join_commit_observer = &a_events;
            enabled.join_commit_observer = &b_events;
            nvm::ReferencePairReservationEvidence evidence;
            evidence.verify_native_scalar_fragments = true;
            evidence.verify_native_scalar_steal = true;
            evidence.verify_native_join_park = true;
            evidence.verify_native_join_reissue = true;
            evidence.reject_first_native_join_reissue = reject;
            evidence.native_scalar_width = width;
            evidence.allocation_fence = &native_allocation_fence;
            enabled.reference_pair_reservation = &evidence;
            const auto a = record(image, plain, {});
            const auto b = record(image, enabled, {});
            check(a.outcome.completed && b.outcome.completed && a.steps == b.steps &&
                  a.peak_heap_cells == b.peak_heap_cells && a.peak_stack_cells == b.peak_stack_cells &&
                  a_events.commits == b_events.commits && nvm::write_trace(a) == nvm::write_trace(b),
                  "resident Join-wake reissue changed reference observables");
            std::cout << "Join reissue q=" << quantum << " width=" << width
                      << " parks=" << evidence.native_join_parks << " wakes=" << evidence.native_join_wakes
                      << " reissued=" << evidence.native_join_reissues << " rejected=" << evidence.native_join_reissue_refusals
                      << " reference_fallback=" << evidence.native_join_reissue_reference_dispatches
                      << " spent=" << evidence.native_join_reissue_spent_refusals
                      << " reissue_peer_steals=" << evidence.native_join_reissue_stolen_tenures
                      << " refunded=" << evidence.returned_steps << '\n';
            check(evidence.native_join_reissues && evidence.native_join_reissues <= evidence.native_join_wakes &&
                  evidence.native_join_resumes == evidence.native_join_wakes &&
                  evidence.native_join_reissue_spent_refusals == evidence.native_join_resumes &&
                  evidence.native_join_reissue_refusals == width * static_cast<unsigned>(reject) &&
                  evidence.native_join_reissue_reference_dispatches == evidence.native_join_reissue_refusals &&
                  (!reject || evidence.returned_steps >= width * (2 + quantum)),
                  "actual one-shot Join-wake receipt was not reissued or expired on ordinary fallback");
            check(evidence.native_join_reissue_stolen_tenures * 2 ==
                      (width > 1 ? evidence.native_join_reissues + evidence.native_join_reissue_refusals : 0U),
                  "reissued live cohort did not obtain fresh resident worker tenures");
            a_events.commits.clear();
            b_events.commits.clear();
            check(nvm::replay(image, a, {}, enabled).matches &&
                  nvm::replay(image, b, {}, plain).matches && a_events.commits == b_events.commits,
                  "resident Join-wake reissue changed byte-oriented cross replay");
        }
    }
}

void verify_prepared_spawn(const nvr::Image& compiled, const nvr::Image& managed) {
    const auto execute = [](const nvr::Image& image, nvm::RunLimits limits) {
        Output result;
        Observer observer;
        limits.observer = &observer;
        limits.schedule = &result.schedule;
        nvm::StringSink out, error;
        nvm::StringSource input("");
        nvm::ConsoleWriteLine console(out);
        nvm::StandardServices services(out, error, input, {});
        nvm::HostRegistry providers;
        services.register_all(providers);
        providers.add(console);
        result.result = nvm::run(image, nvm::bind(image, providers), {}, limits);
        result.events = std::move(observer.events);
        result.text = out.contents();
        return result;
    };
    for (unsigned quantum : {1U, 2U}) {
        for (bool reject : {false, true}) {
            auto plain = settings(quantum, 100'000);
            auto opt = plain;
            nvm::PreparedSpawnEvidence proof;
            proof.reject_first_after_preparation = reject;
            proof.allocation_fence = &native_allocation_fence;
            opt.prepared_spawn_evidence = &proof;
            const auto a = execute(compiled, plain), b = execute(compiled, opt);
            same(a, b);
            check(b.result.completed && b.text == "168\n", "compiled scalar Spawn or genuine Join changed output");
            const auto events = [&](nvm::TaskEvent::Kind kind, std::uint64_t task) {
                return std::ranges::count_if(b.events, [&](const EventKey& event) {
                    return std::get<0>(event) == kind && std::get<2>(event) == task;
                });
            };
            unsigned child_runs = 0;
            for (const auto& event : b.events) {
                if (std::get<0>(event) != nvm::TaskEvent::Kind::Spawn) continue;
                const auto child = std::get<3>(event);
                check(events(nvm::TaskEvent::Kind::Start, child) == 1 &&
                      events(nvm::TaskEvent::Kind::Finish, child) == 1,
                      "a real spawned child had a missing or duplicate lifetime");
                ++child_runs;
            }
            check(child_runs == 7 && proof.committed == child_runs - static_cast<unsigned>(reject) &&
                  proof.prepared == child_runs && proof.spent_refusals == proof.committed &&
                  proof.fieldless_authority_bindings == proof.committed &&
                  proof.preparation_refusals == static_cast<unsigned>(reject) &&
                  !proof.scalar_refusals && proof.unjoinable_commits == static_cast<unsigned>(!reject),
                  "ordinary scalar Spawn did not publish an exact one-shot prepared child");
            const auto trace_plain = record(compiled, plain, {});
            nvm::PreparedSpawnEvidence record_proof;
            record_proof.reject_first_after_preparation = reject;
            record_proof.allocation_fence = &native_allocation_fence;
            opt.prepared_spawn_evidence = &record_proof;
            const auto trace_opt = record(compiled, opt, {});
            check(nvm::write_trace(trace_plain) == nvm::write_trace(trace_opt) &&
                  nvm::replay(compiled, trace_plain, {}, opt).matches &&
                  nvm::replay(compiled, trace_opt, {}, plain).matches,
                  "ordinary prepared Spawn changed byte-oriented legacy cross replay");
            std::cout << "prepared_spawn_quantum=" << quantum << " canonical_children=" << child_runs
                      << " published=" << proof.committed << " rolled_back=" << proof.preparation_refusals
                      << " spent_refusals=" << proof.spent_refusals << '\n';
        }
    }

    auto plain = settings(1, 100'000);
    auto opt = plain;
    nvm::PreparedSpawnEvidence proof;
    proof.allocation_fence = &native_allocation_fence;
    opt.prepared_spawn_evidence = &proof;
    same(execute(managed, plain), execute(managed, opt));
    check(proof.scalar_refusals == 16 && !proof.prepared && !proof.committed,
          "managed channel operands entered the scalar Spawn preparation");

    auto incompatible = opt;
    incompatible.verify_concurrent_object_mark = true;
    proof = {};
    bool refused_mixed = false;
    try { (void)execute(compiled, incompatible); }
    catch (const std::invalid_argument& error) {
        refused_mixed = std::string_view(error.what()) == "prepared spawn proof requires isolated tier-0 or exact native Join reissue";
    }
    check(refused_mixed && !proof.prepared && !proof.committed,
          "prepared Spawn mixed with concurrent GC shadow verification");

    plain.max_tasks = opt.max_tasks = 1;
    proof = {};
    const auto cap_plain = execute(compiled, plain), cap_prepared = execute(compiled, opt);
    same(cap_plain, cap_prepared);
    check(cap_prepared.result.trap.kind == nvm::TrapKind::TaskLimit && proof.canonical_task_traps == 1 &&
          !proof.prepared && !proof.committed, "prepared Spawn bypassed canonical task capacity");

    plain.max_tasks = opt.max_tasks = 65'536;
    bool heap_trap = false, swept = false;
    unsigned heap_trap_cap = 0;
    // Do not assume the same frame size in optimized and unoptimized images.
    for (std::uint64_t cap = 64; cap <= 1024 && !(heap_trap && swept); cap += 8) {
        plain.max_heap_cells = opt.max_heap_cells = cap;
        proof = {};
        const auto b = execute(compiled, opt);
        if (!proof.canonical_capacity_collections) continue;
        const auto a = execute(compiled, plain);
        same(a, b);
        swept = true;
        if (proof.canonical_heap_traps) {
            check(b.result.trap.kind == nvm::TrapKind::HeapLimit,
                  "prepared Spawn changed failure precedence in the canonical collector");
            heap_trap = true;
            heap_trap_cap = static_cast<unsigned>(cap);
        }
    }
    check(heap_trap && swept, "fixture did not enter canonical Spawn collection then HeapLimit");
    std::cout << "prepared_spawn_managed_denied task_cap_precedes_preparation heap_cap=" << heap_trap_cap << '\n';
}

void verify_composed_spawn_join(const nvr::Image& compiled, unsigned width = 1) {
    struct Observer final : nvm::JoinCommitObserver {
        std::vector<std::tuple<nvm::JoinCommit::Kind, std::uint64_t, std::uint64_t, std::uint64_t,
                               std::uint64_t, std::uint32_t>> events;
        void committed(const nvm::JoinCommit& event) override {
            events.emplace_back(event.kind, event.tick, event.parent, event.child, event.scope, event.value);
        }
    };
    for (unsigned q : {1U, 2U}) {
        const auto image = fifo_join_park_image(compiled, q, true);
        for (unsigned refusal : {0U, 1U, 2U}) {
            auto plain = settings(q, 100'000);
            auto composed = plain;
            Observer a_events, b_events;
            std::vector<std::uint64_t> a_schedule, b_schedule;
            plain.join_commit_observer = &a_events;
            composed.join_commit_observer = &b_events;
            plain.schedule = &a_schedule;
            composed.schedule = &b_schedule;
            nvm::PreparedSpawnEvidence preparation;
            preparation.compose_join_reissue = true;
            preparation.reject_first_after_preparation = refusal == 1;
            // Refuse a real nested worker child rather than the root's
            // first nonjoinable task or its two enclosing parents.
            preparation.reject_after_prepared_commits = 3;
            preparation.allocation_fence = &native_allocation_fence;
            nvm::ReferencePairReservationEvidence fifo;
            fifo.verify_native_scalar_fragments = true;
            fifo.verify_native_scalar_steal = true;
            fifo.verify_native_join_park = true;
            fifo.verify_native_join_reissue = true;
            fifo.reject_first_native_join_reissue = refusal == 2;
            fifo.native_scalar_width = width;
            fifo.allocation_fence = &native_allocation_fence;
            composed.prepared_spawn_evidence = &preparation;
            composed.reference_pair_reservation = &fifo;
            const auto a = record(image, plain, {});
            const auto b = record(image, composed, {});
            check(a.outcome.completed && b.outcome.completed && a.steps == b.steps &&
                  a.peak_heap_cells == b.peak_heap_cells && a.peak_stack_cells == b.peak_stack_cells &&
                  a_events.events == b_events.events && a_schedule == b_schedule &&
                  nvm::write_trace(a) == nvm::write_trace(b),
                  "composed prepared Spawn and resident Join wake changed canonical results");
            std::cout << "composed_spawn_join_quantum=" << q << " width=" << width << " refusal=" << refusal
                      << " prepared=" << preparation.committed
                      << " stamped=" << preparation.composed_child_receipts
                      << " parks=" << fifo.native_join_parks << " wakes=" << fifo.native_join_wakes
                      << " reissues=" << fifo.native_join_reissues
                      << " unstamped_refusals=" << preparation.unstamped_join_refusals
                      << " fallback_child=" << preparation.injected_rejected_child
                      << " injected_child_join_refusals=" << preparation.injected_child_join_refusals
                      << " reissue_refusals=" << fifo.native_join_reissue_refusals
                      << " reissue_peer_steals=" << fifo.native_join_reissue_stolen_tenures
                      << " refunded=" << fifo.returned_steps << '\n';
            const auto prepared = (width == 2 ? 8U : 7U) - static_cast<unsigned>(refusal == 1);
            const auto parked = (width == 2 ? 8U : 2U) - (refusal == 1 ? width : 0U);
            const auto reissued = parked - (refusal == 2 ? width : 0U);
            check(preparation.committed == prepared &&
                  preparation.composed_child_receipts == preparation.committed - static_cast<unsigned>(width == 1) &&
                  fifo.native_join_parks == parked && fifo.native_join_wakes == parked &&
                  fifo.native_join_resumes == parked && fifo.native_join_reissues == reissued &&
                  fifo.native_join_reissue_spent_refusals == fifo.native_join_resumes,
                  "actual prepared Spawn child did not progress through a composed one-shot Join wake reissue");
            if (width == 2) {
                check(preparation.scalar_refusals == 8 && fifo.scalar_peak_wave == 2 &&
                      fifo.native_worker_starts == 2 && fifo.native_worker_joins == 2 &&
                      fifo.native_join_reissue_stolen_tenures * 2 ==
                          fifo.native_join_reissues + fifo.native_join_reissue_refusals &&
                      fifo.scalar_stale_steal_claim_refusals == fifo.scalar_stolen_continuations &&
                      fifo.scalar_stolen_continuations == (parked + reissued + fifo.native_join_reissue_refusals) / 2,
                      "distinct real prepared children did not reach strict peer-stolen post-wake frames");
                std::array<std::vector<std::uint64_t>, 3> distinct;
                unsigned first = 0, second = 0;
                for (const auto& [kind, tick, parent, child, scope, result] : b_events.events) {
                    if (kind != nvm::JoinCommit::Kind::Parked || (result != 211 && result != 223)) continue;
                    distinct[0].push_back(parent);
                    distinct[1].push_back(child);
                    distinct[2].push_back(scope);
                    first += static_cast<unsigned>(result == 211);
                    second += static_cast<unsigned>(result == 223);
                }
                for (auto& ids : distinct) {
                    std::ranges::sort(ids);
                    check(ids.size() == 8 && std::adjacent_find(ids.begin(), ids.end()) == ids.end(),
                          "ordinary readiness cohort duplicated a parent, child, or scope wake");
                }
                check(first == 4 && second == 4 && std::ranges::any_of(b.entries, [](const auto& entry) {
                          return entry.arguments.size() == 1 &&
                              (entry.arguments[0].bytes == "1816" || entry.arguments[0].bytes == "1816\n");
                      }), "two real child result groups or final cohort output was lost");
            }
            if (refusal == 1) {
                const auto rejected = preparation.injected_rejected_child;
                const auto won_canonically = std::ranges::find_if(b_events.events, [&](const auto& event) {
                    return std::get<3>(event) == rejected && std::get<0>(event) == nvm::JoinCommit::Kind::Parked;
                });
                check(rejected && preparation.preparation_refusals == 1 && preparation.injected_child_join_refusals &&
                      won_canonically != b_events.events.end(),
                      "ordinary fallback child borrowed the prepared Join authority path or never reached it");
            }
            if (refusal == 2) {
                check(fifo.native_join_reissue_refusals == width &&
                      fifo.native_join_reissue_reference_dispatches == width &&
                      fifo.returned_steps == width * (2 + q),
                      "composed resident rejected grant did not refund and restore the exact full cohort");
            }
            a_events.events.clear();
            b_events.events.clear();
            check(nvm::replay(image, a, {}, composed).matches && nvm::replay(image, b, {}, plain).matches &&
                  a_events.events == b_events.events, "composed prepared Spawn or Join replay changed effects");
        }
    }
    if (width != 1) return;
    const auto image = fifo_join_park_image(compiled, 1, true);
    nvm::PreparedSpawnEvidence preparation;
    preparation.compose_join_reissue = true;
    nvm::ReferencePairReservationEvidence fifo;
    fifo.verify_native_scalar_fragments = true;
    fifo.verify_native_join_park = true;
    fifo.verify_native_join_reissue = true;
    fifo.native_scalar_width = 1;
    auto limited = settings(1, 100'000);
    limited.max_tasks = 1;
    const auto baseline = record(image, limited, {});
    auto composed = limited;
    composed.prepared_spawn_evidence = &preparation;
    composed.reference_pair_reservation = &fifo;
    const auto capped = record(image, composed, {});
    check(capped.trap.kind == nvm::TrapKind::TaskLimit &&
          nvm::write_trace(capped) == nvm::write_trace(baseline) &&
          preparation.canonical_task_traps == 1 && !preparation.prepared &&
          !preparation.composed_child_receipts && !fifo.native_join_parks && !fifo.native_join_reissues,
          "composed profile bypassed the canonical child cap");
    const auto invalid = [&] {
        try {
            (void)record(image, composed, {});
        } catch (const std::invalid_argument&) {
            return;
        }
        throw std::runtime_error("unsupported prepared Spawn/Join composition was admitted");
    };
    preparation.compose_join_reissue = false;
    invalid();
    preparation.compose_join_reissue = true;
    fifo.native_scalar_width = 2;
    invalid();
    fifo.native_scalar_width = 1;
    fifo.verify_native_join_reissue = false;
    invalid();
}

void verify_native_pool_destruction(const nvr::Image& image) {
    nvm::ReferencePairReservationEvidence evidence;
    evidence.verify_native_stores = true;
    evidence.allocation_fence = &native_allocation_fence;
    auto limits = settings(1, 100'000);
    limits.reference_pair_reservation = &evidence;
    {
        nvm::Execution exec(image, std::span<const std::string>{}, limits);
        for (unsigned i = 0; i < 1024 && !evidence.native_grants; ++i)
            check(!exec.advance_slice(4), "unexpected event before native pool destructor fixture");
        check(evidence.native_grants == 1 && evidence.native_worker_starts == 2 &&
              !evidence.native_worker_joins && evidence.native_worker_park_cycles == 4,
              "destructor fixture did not leave two idle residents parked");
    }
    check(evidence.native_worker_joins == 2, "dropping a live Execution did not join both resident workers");
}

void verify_reference_pair_reservations(const nvr::Image& compiled) {
    const auto image = poll_bounded_store_image(compiled);
    const auto baseline = run_reserved_slices(image, 4, false);
    const auto enough = run_reserved_slices(image, 4, true);
    const auto rolled = run_reserved_slices(image, 4, true, true);
    const auto no_capacity = run_reserved_slices(image, 4, true, false, false, 1, true);
    const auto native = run_reserved_slices(image, 4, true, false, false, 1, false, true);
    const auto withdraw = run_reserved_slices(image, 4, true, false, false, 1, false, true, true);
    const auto native_capacity = run_reserved_slices(image, 4, true, false, false, 1, true, true);
    const auto partial_start = run_reserved_slices(image, 4, true, false, false, 1, false, true, false, 1);
    const auto native_narrow = run_reserved_slices(image, 3, true, false, false, 1, false, true);
    const auto narrow = run_reserved_slices(image, 3, true);
    const auto chooser = run_reserved_slices(image, 4, true, false, true);
    const auto chooser_reference = run_reserved_slices(image, 4, false, false, true);
    const auto other_quantum = run_reserved_slices(image, 4, true, false, false, 2);
    const auto quantum_reference = run_reserved_slices(image, 4, false, false, false, 2);
    const auto parity = [](const auto& want, const auto& got) {
        return want.steps == got.steps && want.schedule == got.schedule && want.tick == got.tick &&
               want.task_sites == got.task_sites && want.function_steps == got.function_steps && want.peak_heap == got.peak_heap &&
               want.peak_stack == got.peak_stack && want.output == got.output && got.status == want.status;
    };
    check(parity(baseline, enough) && parity(baseline, rolled) && parity(baseline, narrow) &&
          parity(baseline, no_capacity) && parity(baseline, native) && parity(baseline, withdraw) &&
          parity(baseline, native_capacity) && parity(baseline, partial_start) && parity(baseline, native_narrow) &&
          parity(chooser_reference, chooser) && parity(quantum_reference, other_quantum),
          "reserved FIFO turns changed authoritative slice accounting or output");
    const auto& good = enough.evidence;
    const auto& returned = rolled.evidence;
    check(good.completed && good.completed == good.reservations && good.retired_steps == 4 * good.completed &&
          good.reserved_steps == good.retired_steps && !good.returned_steps,
          "reservation did not retire both real staged steps for both FIFO turns");
    check(returned.forced_rollbacks == 1 && returned.returned_steps == 4 && returned.completed &&
          returned.retired_steps + returned.returned_steps == returned.reserved_steps,
          "one forced rollback did not return every reservation credit");
    check(no_capacity.evidence.capacity_refusals == 1 && no_capacity.evidence.completed &&
          !no_capacity.evidence.returned_steps &&
          no_capacity.evidence.retired_steps == no_capacity.evidence.reserved_steps,
          "capacity rejection changed queue, reserved credits or accounting");
    check(narrow.evidence.budget_refusals && !narrow.evidence.reserved_steps &&
          !chooser.evidence.reserved_steps && !other_quantum.evidence.reserved_steps,
          "short caller allowance, custom chooser or unsupported quantum admitted a pair");
    const auto& writers = native.evidence;
    check(writers.native_grants == good.completed && writers.both_live_borrows == writers.native_grants &&
          writers.native_writes == 2 * writers.native_grants && !writers.native_refusals &&
          writers.zero_words && writers.high_words && writers.verified_untouched_neighbors,
          "paired native stores did not write real zero/high words under both held loans");
    check(writers.native_worker_starts == 2 && writers.native_worker_joins == 2 &&
          writers.native_reused_waves == writers.native_grants - 1 &&
          writers.stale_wave_refusals == writers.native_reused_waves &&
          writers.stale_native_claim_refusals == 2 * writers.native_reused_waves &&
          writers.native_worker_park_cycles == 2 * (writers.native_grants + 1),
          "resident workers did not reuse exact owners, park, reject stale generations and join");
    check(partial_start.evidence.native_worker_starts == 1 && partial_start.evidence.native_worker_joins == 1 &&
          partial_start.evidence.native_refusals > 0 && !partial_start.evidence.native_grants &&
          !partial_start.evidence.native_worker_park_cycles &&
          partial_start.evidence.returned_steps == partial_start.evidence.reserved_steps,
          "partial resident startup failed to join and fall back without admitting any wave");
    verify_native_pool_destruction(image);
    check(withdraw.evidence.lost_owner_aborts == 1 && withdraw.evidence.native_refusals == 1 &&
          withdraw.evidence.returned_steps == 4 && withdraw.evidence.native_grants &&
          withdraw.evidence.native_grants == withdraw.evidence.completed &&
          withdraw.evidence.retired_steps + withdraw.evidence.returned_steps == withdraw.evidence.reserved_steps &&
          withdraw.evidence.native_worker_starts == 2 && withdraw.evidence.native_worker_joins == 2 &&
          withdraw.evidence.native_reused_waves == withdraw.evidence.native_grants &&
          withdraw.evidence.stale_wave_refusals == withdraw.evidence.native_grants,
          "native owner loss failed to abort before irrevocable pair and return credits");
    check(!native_narrow.evidence.native_grants && !native_narrow.evidence.native_writes &&
          native_narrow.evidence.budget_refusals && native_capacity.evidence.capacity_refusals == 1 &&
          native_capacity.evidence.native_grants && !native_capacity.evidence.native_refusals,
          "native store was not fenced by slice or capacity limits");
    auto settings_serial = settings(1, 100'000);
    auto settings_pair = settings_serial;
    nvm::ReferencePairReservationEvidence records;
    records.verify_native_stores = true;
    records.allocation_fence = &native_allocation_fence;
    settings_pair.reference_pair_reservation = &records;
    const std::array<std::string, 1> invalid{"bounds"};
    for (auto args : {std::span<const std::string>{}, std::span<const std::string>{invalid}}) {
        const auto a = record(image, settings_serial, args);
        const auto b = record(image, settings_pair, args);
        check(nvm::write_trace(a) == nvm::write_trace(b) &&
              nvm::replay(image, b, args, settings_serial).matches &&
              nvm::replay(image, a, args, settings_pair).matches,
              "reservation changed success or bounds trap replay");
    }
    check(records.completed && records.native_grants == records.completed &&
          records.retired_steps == 4 * records.completed &&
          records.native_worker_starts > 0 && records.native_worker_joins == records.native_worker_starts,
          "real pair stores or worker shutdown were never exercised under record/replay");
    auto limited = settings_pair;
    limited.max_steps = 240;
    auto ordinary_limited = settings_serial;
    ordinary_limited.max_steps = 240;
    const auto a = record(image, ordinary_limited, {});
    const auto b = record(image, limited, {});
    check(b.trap.kind == nvm::TrapKind::StepLimit && a.steps == b.steps && a.peak_heap_cells == b.peak_heap_cells &&
          nvm::write_trace(a) == nvm::write_trace(b), "pair reservation changed cumulative StepLimit trap");
    std::cout << "fifo_pair_turns_reserved=" << good.completed << " exact_steps_retired=" << good.retired_steps
              << " rolled_back_credits=" << returned.returned_steps
              << " allocation_free_publications=" << good.completed
              << " capacity_refusals=" << no_capacity.evidence.capacity_refusals
              << " small_slice_refusals=" << narrow.evidence.budget_refusals << '\n';
    std::cout << "dual_native_store_grants=" << writers.native_grants
              << " live_loan_overlaps=" << writers.both_live_borrows
              << " physical_frame_words=" << writers.native_writes
              << " neighboring_words_verified=" << writers.verified_untouched_neighbors
              << " zero_words=" << writers.zero_words << " high_words=" << writers.high_words
              << " pregrant_owner_loss_aborts=" << withdraw.evidence.lost_owner_aborts << '\n';
    std::cout << "native_resident_starts=" << writers.native_worker_starts
              << " reused_waves=" << writers.native_reused_waves
              << " parked_residents=" << writers.native_worker_park_cycles
              << " stale_wave_refusals=" << writers.stale_wave_refusals
              << " stale_claim_refusals=" << writers.stale_native_claim_refusals
              << " joined_residents=" << writers.native_worker_joins
              << " partial_start_joins=" << partial_start.evidence.native_worker_joins << '\n';
}

void verify_native_store_quantum(const nvr::Image& compiled) {
    const auto parity = [](const auto& a, const auto& b) {
        return a.steps == b.steps && a.tick == b.tick && a.schedule == b.schedule &&
               a.function_steps == b.function_steps && a.task_sites == b.task_sites &&
               a.peak_heap == b.peak_heap && a.peak_stack == b.peak_stack &&
               a.output == b.output && a.status == b.status;
    };
    for (unsigned q : {2U, 3U, 4U}) {
        const auto image = poll_bounded_store_image(compiled, q);
        const auto budget = 2 * (q + 1);
        const auto reference = run_reserved_slices(image, 127, false, false, false, q);
        const auto run = [&](unsigned allowance, bool lose_owner = false, bool handoff = true,
                             bool reject_handoff = false) {
            return run_reserved_slices(image, allowance, true, false, false, q, false, true, lose_owner,
                                       8, false, 2, false, handoff, reject_handoff);
        };
        const auto no_handoff = run(127, false, false);
        const auto granted = run(127);
        const auto refused = run(budget - 1);
        const auto lost = run(127, true);
        const auto denied = run(127, false, true, true);
        const auto& proof = granted.evidence;
        if (!proof.native_grants || !refused.evidence.budget_refusals)
            std::cerr << "W8 quantum " << q << ": native grants=" << proof.native_grants
                      << " short budget refusals=" << refused.evidence.budget_refusals << '\n';
        check(parity(reference, granted) && parity(reference, refused) && parity(reference, lost) &&
              parity(reference, no_handoff) && parity(reference, denied) &&
              proof.native_grants == no_handoff.evidence.native_grants &&
              proof.native_grants > 1 && proof.native_grants == proof.completed &&
              proof.native_writes == 2 * proof.native_grants &&
              proof.both_live_borrows == proof.native_grants && proof.high_words && proof.zero_words &&
              proof.verified_untouched_neighbors &&
              proof.wide_store_poll_steps == 2 * q * proof.native_grants &&
              proof.wide_store_interior_polls == 2 * (q - 1) * proof.native_grants &&
              proof.retired_steps == budget * proof.native_grants &&
              !refused.evidence.reserved_steps && refused.evidence.budget_refusals &&
              lost.evidence.lost_owner_aborts == 1 && lost.evidence.returned_steps == budget &&
              lost.evidence.native_grants > 0 &&
              proof.native_writer_migrations == 2 * proof.native_grants &&
              proof.native_writer_stale_refusals == proof.native_writer_migrations &&
              !no_handoff.evidence.native_writer_migrations &&
              denied.evidence.native_writer_prearm_aborts == 1 && denied.evidence.returned_steps == budget &&
              denied.evidence.native_writer_migrations == 2 * denied.evidence.native_grants &&
              denied.evidence.native_writer_migrations > 0,
              "W8 store did not retire the complete canonical quantum or safely refuse");
        auto baseline = settings(q, 100'000);
        auto enabled = baseline;
        nvm::ReferencePairReservationEvidence trace;
        trace.verify_native_stores = true;
        trace.verify_native_writer_handoff = true;
        trace.allocation_fence = &native_allocation_fence;
        enabled.reference_pair_reservation = &trace;
        const std::array<std::string, 1> bad_index{"bounds"};
        for (auto args : {std::span<const std::string>{}, std::span<const std::string>{bad_index}}) {
            const auto a = record(image, baseline, args);
            const auto b = record(image, enabled, args);
            check(a.steps == b.steps && nvm::write_trace(a) == nvm::write_trace(b) &&
                  nvm::replay(image, a, args, enabled).matches &&
                  nvm::replay(image, b, args, baseline).matches &&
                  (args.empty() ? b.outcome.completed : b.trap.kind == nvm::TrapKind::IndexOutOfBounds),
                  "multi-poll native store changed the authoritative bounds trap or replay");
        }
        check(trace.native_grants && trace.wide_store_interior_polls &&
              trace.native_writer_migrations == 2 * trace.native_grants &&
              trace.native_worker_starts == trace.native_worker_joins,
              "multi-poll native store was not exercised during reference trace and cross replay");
        std::cout << "native_store_quantum=" << q << " live_store_pairs=" << proof.native_grants
                  << " exact_interior_polls=" << proof.wide_store_interior_polls
                  << " rollback_credits=" << lost.evidence.returned_steps
                  << " prearm_writer_steals=" << proof.native_writer_migrations
                  << " stale_writer_refusals=" << proof.native_writer_stale_refusals
                  << " denied_prearm_credits=" << denied.evidence.returned_steps << '\n';
    }
    const auto unsupported = poll_bounded_store_image(compiled, 5);
    const auto ordinary = run_reserved_slices(unsupported, 127, false, false, false, 5);
    const auto attempted = run_reserved_slices(unsupported, 127, true, false, false, 5, false, true);
    check(parity(ordinary, attempted) && !attempted.evidence.reserved_steps && !attempted.evidence.native_worker_starts,
          "unsupported quantum entered the native managed-store proof");
}

void reject_configuration(const nvr::Image& image) {
    nvm::WorkerHeapReadEvidence evidence;
    nvm::ScalarPairEvidence other;
    for (unsigned incompatible : {0U, 1U, 2U}) {
        auto limits = settings(1, 100'000);
        limits.worker_heap_read_evidence = &evidence;
        if (incompatible == 0) limits.tier = 1;
        else if (incompatible == 1) limits.scalar_pair_evidence = &other;
        else limits.background_heap_release = true;
        bool refused = false;
        try { static_cast<void>(record(image, limits, {})); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused && !evidence.handoffs, "unsupported proof combination did not fail closed");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && (std::string_view(argv[1]) == "--resident-channel-replay" ||
                          std::string_view(argv[1]) == "--resident-host-replay" ||
                          std::string_view(argv[1]) == "--resident-observable-stream")) {
            std::ifstream replay(argv[2], std::ios::binary);
            check(static_cast<bool>(replay), "cannot open installed-SDK resident replay fixture");
            const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(replay)), {});
            if (std::string_view(argv[1]) == "--resident-observable-stream")
                resident_observable::verify(nvr::load(bytes));
            else
                resident_replay::verify(nvr::load(bytes), std::string_view(argv[1]) == "--resident-host-replay");
            return 0;
        }
        check(argc >= 2 && argc <= 10, "expected compiled live read and optional GC/store/cancellation/wide/Join/Spawn fixtures");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled live read fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        reject_configuration(image);
        verify(image);
        verify_nested_hooks(image);
        verify_paired(image);
        verify_paired_collections(image);
        if (argc >= 3) {
            std::ifstream mixed(argv[2], std::ios::binary);
            check(static_cast<bool>(mixed), "cannot open compiled scheduler-root GC fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(mixed)), {});
            verify_paired_gc_scheduler_sources(nvr::load(varied));
        }
        if (argc >= 4) {
            std::ifstream writing(argv[3], std::ios::binary);
            check(static_cast<bool>(writing), "cannot open compiled live-wide-store fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(writing)), {});
            const auto image_write = nvr::load(varied);
            verify_live_writes(image_write);
            verify_reference_pair_reservations(image_write);
            verify_native_store_quantum(image_write);
            verify_resident_scalar_fragments(image_write);
        }
        std::optional<nvr::Image> cancelled;
        if (argc >= 5) {
            std::ifstream cancel(argv[4], std::ios::binary);
            check(static_cast<bool>(cancel), "cannot open compiled scalar cancellation fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(cancel)), {});
            cancelled = nvr::load(varied);
            verify_scalar_cancellation(*cancelled);
        }
        if (argc >= 6) {
            std::ifstream wide(argv[5], std::ios::binary);
            check(static_cast<bool>(wide), "cannot open compiled wide scalar fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(wide)), {});
            const auto image_wide = nvr::load(varied);
            verify_wide_scalar_fragments(image_wide, *cancelled);
            verify_scalar_quantum(image_wide, *cancelled);
        }
        if (argc >= 7) {
            std::ifstream joins(argv[6], std::ios::binary);
            check(static_cast<bool>(joins), "cannot open compiled native Join park fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(joins)), {});
            const auto compiled = nvr::load(varied);
            verify_native_join_parking(compiled);
            verify_native_join_reissue(compiled, 1);
        }
        if (argc >= 8) {
            std::ifstream cohort(argv[7], std::ios::binary);
            check(static_cast<bool>(cohort), "cannot open compiled peer Join cohort fixture");
            const std::vector<std::uint8_t> varied((std::istreambuf_iterator<char>(cohort)), {});
            const auto compiled = nvr::load(varied);
            verify_native_join_parking(compiled, 2);
            verify_native_join_reissue(compiled, 2);
            if (argc >= 9) {
                std::ifstream spawn(argv[8], std::ios::binary);
                check(static_cast<bool>(spawn), "cannot open compiled fieldless Spawn fixture");
                const std::vector<std::uint8_t> fieldless((std::istreambuf_iterator<char>(spawn)), {});
                const auto spawning = nvr::load(fieldless);
                verify_prepared_spawn(spawning, compiled);
                verify_composed_spawn_join(spawning);
            }
            if (argc >= 10) {
                std::ifstream peer(argv[9], std::ios::binary);
                check(static_cast<bool>(peer), "cannot open compiled prepared Spawn peer cohort fixture");
                const std::vector<std::uint8_t> cohort((std::istreambuf_iterator<char>(peer)), {});
                verify_composed_spawn_join(nvr::load(cohort), 2);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
