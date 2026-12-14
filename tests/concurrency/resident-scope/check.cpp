#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <thread>
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <tuple>

namespace {
using namespace neura;

void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Observer final : nvm::TaskObserver {
    using Row = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t, std::uint64_t, std::string>;
    std::vector<Row> rows;
    void event(const nvm::TaskEvent& event) override {
        rows.emplace_back(event.kind, event.tick, event.task, event.other, event.detail);
    }
};

struct Snapshot {
    nvm::Event outcome;
    std::uint64_t steps = 0, tick = 0, heap = 0, stack = 0, collections = 0;
    std::vector<std::uint64_t> schedule, functions;
    std::vector<Observer::Row> events;
    std::optional<nvm::ResidentScopeStats> native;
};

nvm::RunLimits settings(bool native, std::uint64_t steps, std::uint64_t task_cap, unsigned quantum) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.profile = true;
    limits.max_steps = steps;
    limits.max_tasks = task_cap;
    limits.task_quantum = quantum;
    if (native) limits.scheduler_execution = nvm::SchedulerExecution::ResidentScope;
    return limits;
}

Snapshot run(const nvr::Image& image, bool native, std::uint64_t allowance, unsigned quantum,
             std::span<const std::string> args, std::uint64_t steps = 100'000, std::uint64_t task_cap = 32,
             std::uint64_t max_heap = std::uint64_t{1} << 26,
             std::uint64_t max_handles = std::uint64_t{1} << 32) {
    Snapshot result;
    Observer observer;
    auto limits = settings(native, steps, task_cap, quantum);
    limits.max_heap_cells = max_heap;
    limits.max_handles = max_handles;
    limits.schedule = &result.schedule;
    limits.observer = &observer;
    nvm::Execution execution(image, args, limits);
    if (!allowance) {
        result.outcome = execution.advance();
    } else {
        for (;;) {
            const auto before = execution.steps();
            const auto event = execution.advance_slice(allowance);
            check(execution.steps() - before <= allowance, "resident worker spent past its caller's exact slice");
            if (!event) continue;
            result.outcome = *event;
            break;
        }
    }
    result.steps = execution.steps();
    result.tick = execution.tick();
    result.heap = execution.peak_heap_cells();
    result.collections = execution.collections();
    result.stack = execution.peak_stack_cells();
    result.functions = execution.function_steps();
    result.events = std::move(observer.rows);
    result.native = execution.resident_scope_stats();
    check(result.outcome.kind == nvm::Event::Kind::Completed ||
          result.outcome.kind == nvm::Event::Kind::Trapped, "host or scheduler request escaped the resident profile");
    return result;
}

void same(const Snapshot& a, const Snapshot& b) {
    const auto& x = a.outcome;
    const auto& y = b.outcome;
    check(!a.native && x.kind == y.kind && x.status == y.status && x.result == y.result &&
          x.trap.kind == y.trap.kind && x.trap.reason == y.trap.reason &&
          x.trap.function == y.trap.function && x.trap.block == y.trap.block &&
          x.trap.callers == y.trap.callers && x.trap.detail == y.trap.detail &&
          a.steps == b.steps && a.tick == b.tick && a.heap == b.heap && a.stack == b.stack && a.collections == b.collections &&
          a.schedule == b.schedule && a.functions == b.functions && a.events == b.events,
          "resident scope mode changed canonical reference schedule, scope effects, counters, or trap");
}

nvr::Image load(const char* path) {
    std::ifstream file(path, std::ios::binary);
    check(static_cast<bool>(file), "missing compiler-built scoped task image");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    return nvr::load(bytes);
}

// Retype the scalar operands of real compiler-emitted arithmetic with
// distinct, structurally equivalent TYPE entries. The loader/verifier,
// graphs, scoped program, and arithmetic remain otherwise unchanged.
nvr::Image equivalent_scalar_types(nvr::Image image) {
    const auto original = image.types.size();
    std::vector<std::uint32_t> duplicate(original, nvr::absent);
    bool slots = false;
    const auto scalar = [&](std::uint32_t id) {
        const auto kind = image.types[id].kind;
        return kind == nvr::TypeKind::Bool || kind == nvr::TypeKind::Unsigned || kind == nvr::TypeKind::Signed;
    };
    for (auto& fn : image.functions) for (auto& block : fn.blocks) {
        if (image.graphs[block.graph].nodes.empty() || !std::ranges::all_of(block.inputs, [&](const auto& input) {
                return scalar(input.type);
            }))
            continue;
        for (auto& input : block.inputs) {
            const auto id = input.type;
            if (duplicate[id] == nvr::absent) {
                duplicate[id] = static_cast<std::uint32_t>(image.types.size());
                const auto type = image.types[id];
                image.types.push_back(type);
            }
            slots |= input.kind == nvr::ValueKind::Slot;
            input.type = duplicate[id];
        }
    }
    check(slots, "ordinary compiled circuit did not contain a scalar slot operand");
    const nvr::Image loaded = nvr::load(nvr::encode(image));
    check(loaded.types.size() > original, "loader did not preserve distinct structurally equal TYPE entries");
    return loaded;
}

void reject(const nvr::Image& image, nvm::RunLimits limits, const char* text) {
    try {
        nvm::Execution execution(image, std::span<const std::string>{}, limits);
    } catch (const std::invalid_argument& failure) {
        check(std::string_view(failure.what()).find(text) != std::string_view::npos,
              "resident admission rejected at the wrong stage");
        return;
    }
    throw std::runtime_error("unsupported resident scope mode was admitted");
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 6, "expected ordinary resident-scope, host, channel, recursive, and heap-pressure fixtures");
        const auto image = load(argv[1]);
        const auto pressure = load(argv[5]);
        const auto forbidden = load(argv[2]);
        const auto unsupported = load(argv[3]);
        const auto recursive = load(argv[4]);
        const std::array<std::string, 1> cancel{"cancel"};
        for (unsigned q : {1U, 2U}) {
            for (unsigned slice : {0U, 1U, 7U}) {
                for (const bool cancelled : {false, true}) {
                    const auto args = cancelled ? std::span<const std::string>(cancel) :
                                                  std::span<const std::string>{};
                    const auto a = run(image, false, slice, q, args);
                    const auto b = run(image, true, slice, q, args);
                    same(a, b);
                    check(b.outcome.kind == nvm::Event::Kind::Completed && b.outcome.status == 0 &&
                          b.native && b.native->workers_started == 1 && b.native->workers_joined == 1 &&
                          b.native->submitted == 8 && b.native->completed == 8 &&
                          b.native->yielded && b.native->join_parks && b.native->scope_parks &&
                          b.native->parked == b.native->woken && b.native->stale_wakes_refused == 1 &&
                          b.native->late_wakes_refused == b.native->woken &&
                          b.native->stale_claims_refused == b.native->yielded + b.native->woken &&
                          b.native->claimed == b.native->submitted + b.native->yielded + b.native->woken &&
                          b.native->rooted_worker_blocks && b.native->worker_child_graphs &&
                          b.native->rooted_worker_blocks == b.native->returned_frame_packets &&
                          b.native->reference_operand_blocks && !b.native->stopped_claims,
                          "ordinary source did not traverse the real strict resident lifecycle");
                    std::cout << "resident_scope q=" << q << " slice=" << slice << " cancel=" << cancelled
                              << " child_graphs=" << b.native->worker_child_graphs << " rooted=" << b.native->rooted_worker_blocks
                              << " claims=" << b.native->claimed << " yields=" << b.native->yielded
                              << " join_parks=" << b.native->join_parks << " scope_parks=" << b.native->scope_parks
                              << " wakes=" << b.native->woken << " stale_wakes=" << b.native->stale_wakes_refused
                              << " refused_after_reacquisition=" << b.native->late_wakes_refused << '\n';
                }
            }
        }
        for (const auto& [steps, cap] : {std::pair{1U, 32U}, std::pair{140U, 32U},
                                        std::pair{100'000U, 1U}, std::pair{100'000U, 2U}}) {
            const auto a = run(image, false, 1, 1, {}, steps, cap);
            const auto b = run(image, true, 1, 1, {}, steps, cap);
            same(a, b);
            check(b.outcome.kind == nvm::Event::Kind::Trapped && b.native &&
                  b.native->workers_started == b.native->workers_joined &&
                  b.native->submitted <= (cap == 1 ? 1U : 8U) && b.native->stopped_claims == 1,
                  "resource trap did not stop the real resident without bypassing admission");
        }
        const auto equivalent = equivalent_scalar_types(image);
        const auto equivalent_reference = run(equivalent, false, 1, 1, {});
        const auto equivalent_resident = run(equivalent, true, 1, 1, {});
        const auto ordinary = run(image, false, 1, 1, {});
        same(equivalent_reference, equivalent_resident);
        check(equivalent_resident.native && equivalent_resident.native->worker_child_graphs &&
              equivalent_resident.outcome.kind == nvm::Event::Kind::Completed &&
              equivalent_resident.outcome.status == 0 && equivalent_resident.steps == ordinary.steps &&
              equivalent_resident.schedule == ordinary.schedule,
              "equivalent NVR scalar types failed resident execution or changed the real program");

        const std::array<std::string, 2> bad_arithmetic{"divide", "zero"};
        const auto a = run(image, false, 1, 1, bad_arithmetic);
        const auto b = run(image, true, 1, 1, bad_arithmetic);
        same(a, b);
        check(b.outcome.kind == nvm::Event::Kind::Trapped && b.native &&
              b.native->worker_child_graphs && b.native->stopped_claims == 1 &&
              b.native->workers_joined == 1 &&
              b.native->rooted_worker_blocks == b.native->returned_frame_packets,
              "ordinary arithmetic trap lost its worker/root cleanup");

        for (const auto quantum : {1U, 2U, 7U}) {
            const auto a = run(pressure, false, 7, quantum, {}, 100'000, 32, 500);
            const auto b = run(pressure, true, 7, quantum, {}, 100'000, 32, 500);
            same(a, b);
            check(b.outcome.kind == nvm::Event::Kind::Completed && b.outcome.status == 0 &&
                  b.collections > 0 && b.native && b.native->worker_child_graphs &&
                  b.native->rooted_worker_blocks == b.native->returned_frame_packets &&
                  b.native->workers_started == b.native->workers_joined,
                  "real guarded allocations did not preserve roots through ordinary serial collections");
            std::cout << "resident guarded allocation q=" << quantum << " collections=" << b.collections
                      << " steps=" << b.steps << " peak_heap=" << b.heap
                      << " matched_frame_receipts=" << b.native->returned_frame_packets << '\n';
        }
        {
            const auto a = run(pressure, false, 7, 2, {}, 100'000, 32, 500, 24);
            const auto b = run(pressure, true, 7, 2, {}, 100'000, 32, 500, 24);
            same(a, b);
            check(b.outcome.kind == nvm::Event::Kind::Trapped && b.outcome.trap.kind == nvm::TrapKind::HandleLimit &&
                  b.native && b.native->worker_child_graphs &&
                  b.native->rooted_worker_blocks == b.native->returned_frame_packets &&
                  b.native->workers_started == b.native->workers_joined,
                  "ordinary handle exhaustion failed to retire worker and frame custody exactly");
        }

        const auto plain_limits = settings(false, 100'000, 32, 1);
        const auto reference = nvm::record(image, {}, {}, plain_limits);
        const auto native = nvm::record(image, {}, {}, settings(true, 100'000, 32, 1));
        check(nvm::write_trace(reference) == nvm::write_trace(native) &&
              nvm::replay(image, native, {}, plain_limits).matches,
              "resident scope changed the existing legacy reference archive");

        reject(forbidden, settings(true, 100'000, 32, 1), "host-free");
        reject(unsupported, settings(true, 100'000, 32, 1), "unsupported scheduling operation");
        const auto reference_recursion = run(recursive, false, 1, 1, {});
        check(reference_recursion.outcome.kind == nvm::Event::Kind::Completed && reference_recursion.outcome.status == 0,
              "root-capacity refusal fixture is not an ordinary legal recursive program");
        reject(recursive, settings(true, 100'000, 32, 1), "recursive call chain");
        reject(image, settings(true, 100'000, 33, 1), "max_tasks");
        {
            namespace pt = nvm::parallel_trace;
            pt::ObservableChannelStream stream(pt::Manifest{}, 4);
            auto limits = settings(true, 100'000, 32, 1);
            limits.observable_stream = &stream;
            reject(image, limits, "resident scope admission");
            check(stream.state() == pt::State::open, "incompatible resident scope attached observable authority");
            limits.observable_stream = nullptr;
            limits.verify_concurrent_object_mark = true;
            reject(image, limits, "resident scope admission");
        }
        {
            auto limits = settings(true, 100'000, 32, 1);
            nvm::Execution execution(image, std::span<const std::string>{}, limits);
            check(!execution.advance_slice(30) && execution.resident_scope_stats()->workers_started == 1,
                  "early destruction fixture did not leave live scheduler work");
            const auto spent = execution.steps();
            const auto before = execution.collections();
            for (const bool sliced : {false, true}) {
                bool refused = false;
                std::jthread wrong_authority([&] {
                    try {
                        if (sliced) (void)execution.advance_slice(1);
                        else (void)execution.advance();
                    } catch (const std::logic_error& error) {
                        refused = std::string_view(error.what()).find("original authority thread") != std::string_view::npos;
                    }
                });
                wrong_authority.join();
                check(refused && execution.steps() == spent && execution.collections() == before,
                      "foreign authority changed scheduling or heap state before refusal");
            }
            const auto reject_external_step = [&](const auto& step) {
                try {
                    step();
                } catch (const std::logic_error& failure) {
                    check(std::string_view(failure.what()).find("resident scope dispatcher") != std::string_view::npos &&
                          execution.steps() == spent, "external graph step mutated a resident execution before refusal");
                    return;
                }
                throw std::runtime_error("native mode escaped to an external reference step");
            };
            reject_external_step([&] {
                nvm::Execution::GraphStep graph;
                (void)execution.begin_step(graph);
            });
        }
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
