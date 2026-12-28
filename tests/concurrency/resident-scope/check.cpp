#include "nvm/opaque_graph_projection.hpp"
#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <thread>
#include <chrono>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <tuple>

namespace {
std::atomic<bool> poll_allocation_fence{false};
void require_outside_poll_fence() noexcept {
    if (poll_allocation_fence.load(std::memory_order_acquire)) std::abort();
}
}

void* operator new(std::size_t bytes) {
    require_outside_poll_fence();
    if (auto* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
// std::stable_sort takes its buffer with this form. The one of a sanitizer
// passes the fence by, and operator delete below cannot free its memory.
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(bytes);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

void* operator new(std::size_t bytes, std::align_val_t requested) {
    require_outside_poll_fence();
    const auto align = static_cast<std::size_t>(requested);
    if (bytes <= std::numeric_limits<std::size_t>::max() - align) {
        const auto size = bytes ? (bytes + align - 1) / align * align : align;
        if (auto* p = std::aligned_alloc(align, size)) return p;
    }
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes, std::align_val_t a) { return ::operator new(bytes, a); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {
using namespace neura;

void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Observer final : nvm::TaskObserver {
    using Row = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t, std::uint64_t, std::string>;
    std::vector<Row> rows;
    void event(const nvm::TaskEvent& event) override {
        require_outside_poll_fence(); // External callback must never observe an armed interval.
        rows.emplace_back(event.kind, event.tick, event.task, event.other, event.detail);
    }
};

struct Snapshot {
    nvm::Event outcome;
    std::uint64_t steps = 0, tick = 0, heap = 0, stack = 0, collections = 0;
    std::vector<std::uint64_t> schedule, functions;
    std::vector<Observer::Row> events;
    std::optional<nvm::ResidentScopeStats> native;
    std::optional<nvm::ResidentNumericPollStats> adoption;
    std::optional<nvm::ResidentChannelReceiptStats> channel_receipts;
    using Stamp = std::tuple<std::uint32_t, std::uint32_t, std::uint64_t, std::uint64_t>;
    std::vector<Stamp> blocks;
    std::uint64_t first_pair_budget_refusal = 0, first_channel_pair_budget_refusal = 0, first_reduction_budget_refusal = 0;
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
             std::uint64_t max_handles = std::uint64_t{1} << 32,
             bool pair = false, bool stale_head = false, bool stale_result = false, bool channels = false, bool reducer = false,
             nvm::ResidentRequeueProbe* requeue_probe = nullptr, bool cohort = false, bool helper = false,
             std::uint32_t frame_cap = nvm::RunLimits{}.max_frames, bool ready_send = false,
             nvm::ResidentReadySendProbe* ready_probe = nullptr,
             nvm::ResidentPendingTurnProbe* pending_probe = nullptr,
             nvm::ResidentDetachedTurnProbe* detached_probe = nullptr, bool adopt = false,
             bool capture_blocks = false, nvm::ResidentIndependentPairProbe* independent_pair = nullptr,
             nvm::ResidentCopyWindow* copies = nullptr) {
    Snapshot result;
    Observer observer;
    auto limits = settings(native, steps, task_cap, quantum);
    limits.max_heap_cells = max_heap;
    limits.max_handles = max_handles;
    limits.max_frames = frame_cap;
    if (pair) {
        limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopePair;
        limits.reject_first_resident_peer_head = stale_head;
        limits.reject_first_resident_peer_result = stale_result;
    }
    if (channels) {
        check(native, "resident channel test requested a reference run");
        limits.scheduler_execution = pair ? nvm::SchedulerExecution::ResidentScopePairChannels :
                                            nvm::SchedulerExecution::ResidentScopeChannels;
    }
    if (reducer) {
        check(native && channels && !pair, "invalid resident reducer test profile");
        limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReduction;
    }
    if (cohort && native) {
        limits.scheduler_execution = quantum == 2 ? nvm::SchedulerExecution::ResidentScopeCohortQ2 :
                                                   nvm::SchedulerExecution::ResidentScopeCohort;
        limits.reject_first_resident_peer_head = stale_head;
        limits.reject_first_resident_peer_result = stale_result;
    }
    if (helper && native) limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopeQ2HelperBridge;
    if (ready_send && native) limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReadySend;
    limits.schedule = &result.schedule;
    if (!cohort && !ready_send && !adopt && !capture_blocks) limits.observer = &observer;
    if (adopt) {
        limits.scheduler_execution = nvm::SchedulerExecution::ResidentNumericPollAdoption;
        limits.reject_first_resident_peer_result = stale_result;
    }
    nvm::Execution* observing = nullptr;
    if (capture_blocks) limits.block_observer = [&](auto function, auto block) {
        result.blocks.emplace_back(function, block, observing->tick(), observing->steps());
    };
    nvm::Execution execution(image, args, limits);
    observing = &execution;
    if (requeue_probe) execution.attach_resident_requeue_probe(*requeue_probe);
    if (independent_pair) execution.attach_resident_independent_pair_probe(*independent_pair);
    if (copies) execution.attach_resident_copy_window(*copies);
    if (ready_probe) execution.attach_resident_ready_send_probe(*ready_probe);
    if (pending_probe) execution.enable_resident_pending_turn(*pending_probe);
    if (detached_probe) execution.enable_resident_detached_turn(*detached_probe);
    if (!allowance) {
        result.outcome = execution.advance();
    } else {
        for (;;) {
            const auto before = execution.steps();
            const auto event = execution.advance_slice(allowance);
            check(execution.steps() - before <= allowance, "resident worker spent past its caller's exact slice");
            if (pair && (!result.first_pair_budget_refusal || (channels && !result.first_channel_pair_budget_refusal))) {
                const auto stats = execution.resident_scope_stats();
                if (stats && stats->pair_budget_refusals && !result.first_pair_budget_refusal)
                    result.first_pair_budget_refusal = execution.steps();
                if (stats && stats->channel_pair_budget_refusals && !result.first_channel_pair_budget_refusal)
                    result.first_channel_pair_budget_refusal = execution.steps();
            }
            if (reducer && !result.first_reduction_budget_refusal) {
                const auto stats = execution.resident_scope_stats();
                if (stats && stats->reduction_budget_refusals)
                    result.first_reduction_budget_refusal = execution.steps();
            }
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
    result.adoption = execution.resident_numeric_poll_stats();
    result.channel_receipts = execution.resident_channel_receipts();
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


void verify_interleaved_reference_turns(const nvr::Image& channels, const nvr::Image& calls) {
    const auto check_pair = [&](const nvr::Image& image, unsigned quantum,
                                std::array<std::vector<std::string>, 2> args,
                                std::array<std::uint64_t, 2> limits_per_run,
                                nvm::TrapKind expected_right, bool needs_distinct_preimages = true) {
        struct TurnCase {
            Observer observer;
            Snapshot actual;
            std::unique_ptr<nvm::Execution> execution;
            std::vector<std::int64_t> scratch, outputs;
            bool done = false;
        };
        std::array<TurnCase, 2> state;
        for (std::size_t i = 0; i < state.size(); ++i) {
            auto limits = settings(false, limits_per_run[i], 32, quantum);
            limits.observer = &state[i].observer;
            limits.schedule = &state[i].actual.schedule;
            state[i].execution = std::make_unique<nvm::Execution>(image, args[i], limits);
        }
        std::uint64_t paired_begins = 0, distinct_preimages = 0;
        while (!state[0].done || !state[1].done) {
            std::array<nvm::Execution::GraphStep, 2> steps{};
            std::array<bool, 2> begun{};
            for (std::size_t i = 0; i < state.size(); ++i) {
                auto& entry = state[i];
                if (entry.done) continue;
                if (auto event = entry.execution->begin_step(steps[i])) {
                    entry.actual.outcome = std::move(*event);
                    entry.done = true;
                } else begun[i] = true;
            }
            if (begun[0] && begun[1]) {
                ++paired_begins;
                if (steps[0].graph != steps[1].graph || !std::ranges::equal(steps[0].inputs, steps[1].inputs))
                    ++distinct_preimages;
            }
            // Leave both turns begun while reading their packed inputs,
            // then retire them in the opposite order. No worker is involved.
            for (std::size_t i = state.size(); i-- > 0;) {
                if (!begun[i]) continue;
                auto& entry = state[i];
                entry.outputs.resize(steps[i].output_count);
                const auto overflow = nvm::evaluate_outputs(image.graphs[steps[i].graph],
                    steps[i].inputs, entry.scratch, entry.outputs);
                if (overflow) {
                    entry.actual.outcome = entry.execution->fail_step(*overflow);
                    entry.done = true;
                } else if (auto event = entry.execution->finish_step(entry.outputs)) {
                    entry.actual.outcome = std::move(*event);
                    entry.done = true;
                }
            }
        }
        for (std::size_t i = 0; i < state.size(); ++i) {
            auto& entry = state[i];
            const auto& execution = *entry.execution;
            entry.actual.steps = execution.steps();
            entry.actual.tick = execution.tick();
            entry.actual.heap = execution.peak_heap_cells();
            entry.actual.collections = execution.collections();
            entry.actual.stack = execution.peak_stack_cells();
            entry.actual.functions = execution.function_steps();
            entry.actual.events = std::move(entry.observer.rows);
            same(run(image, false, 0, quantum, args[i], limits_per_run[i]), entry.actual);
        }
        check(state[0].actual.outcome.kind == nvm::Event::Kind::Completed &&
              state[0].actual.outcome.status == 0 && state[1].actual.outcome.kind == nvm::Event::Kind::Trapped &&
              state[1].actual.outcome.trap.kind == expected_right && paired_begins &&
              (!needs_distinct_preimages || distinct_preimages),
              "interleaved real reference turns didn't exercise distinct inputs and exact canonical fault");
        std::cout << "tier0 frame workspace q=" << quantum << " interleaved=" << paired_begins
                  << " distinct=" << distinct_preimages << " steps=" << state[0].actual.steps << '/'
                  << state[1].actual.steps << " reason=" << state[1].actual.outcome.trap.reason
                  << " trap=" << static_cast<unsigned>(expected_right) << '\n';
        return state[1].actual;
    };
    for (const auto quantum : {1u, 2u, 7u}) {
        const auto overflow = check_pair(channels, quantum, {{ {}, {"overflow", "poll"} }}, {100'000, 100'000},
                                         nvm::TrapKind::Program);
        check(overflow.outcome.trap.reason == 1, "ordinary source arithmetic trap lost its NVR reason");
        const auto limited = check_pair(channels, quantum, {{ {}, {"cancel"} }}, {100'000, 50},
                                        nvm::TrapKind::StepLimit, false);
        check(limited.steps == 50, "global step limit charged an extra interleaved block");
        const auto per_call = check_pair(calls, quantum, {{ {}, {"call", "step", "limit"} }}, {100'000, 100'000},
                                         nvm::TrapKind::StepLimit);
        check(per_call.outcome.trap.detail.find("steps per call") != std::string::npos,
              "ordinary compiled per-call budget lost its trap attribution");
    }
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

void verify_actual_pairs(const nvr::Image& image, const nvr::Image& controls) {
    constexpr auto heap = std::uint64_t{1} << 26;
    constexpr auto handles = std::uint64_t{1} << 32;
    const auto pair_run = [&](const nvr::Image& media, unsigned slice, unsigned quantum,
                              std::span<const std::string> args, bool stale_head = false,
                              bool stale_result = false, std::uint64_t maximum_steps = 100'000) {
        return run(media, true, slice, quantum, args, maximum_steps, 32, heap, handles, true, stale_head, stale_result);
    };
    const auto lifetime = [](const Snapshot& sample) {
        check(sample.native && sample.native->workers_started == 2 && sample.native->workers_joined == 2 &&
              sample.native->rooted_worker_blocks == sample.native->returned_frame_packets &&
              sample.native->pairs_issued == sample.native->peer_steps_retired + sample.native->peer_steps_revoked &&
              sample.native->paired_graph_overlaps <= sample.native->pairs_issued,
              "W2 leaked a physical worker, exact root packet, or independently reserved peer credit");
    };
    for (unsigned quantum : {1U, 2U}) {
        for (unsigned slice : {0U, 1U, 7U}) {
            const auto canonical = run(controls, false, slice, quantum, {});
            const auto pair = pair_run(controls, slice, quantum, {});
            same(canonical, pair);
            lifetime(pair);
            check(pair.outcome.kind == nvm::Event::Kind::Completed && pair.outcome.status == 0,
                  "ordinary two-resident source did not complete");
            if (slice == 1) {
                check(!pair.native->pairs_issued && pair.native->pair_budget_refusals && pair.first_pair_budget_refusal,
                      "short caller slice issued a second frame or never reached real pair admission");
                const auto limit = pair.first_pair_budget_refusal;
                const auto a = run(controls, false, 7, quantum, {}, limit);
                const auto b = pair_run(controls, 7, quantum, {}, false, false, limit);
                same(a, b);
                lifetime(b);
                check(b.outcome.trap.kind == nvm::TrapKind::StepLimit && b.steps == limit &&
                      b.native->pair_budget_refusals && !b.native->pairs_issued,
                      "global shortage changed the reference StepLimit or began a partially funded pair");
            } else {
                check(pair.native->pairs_issued && pair.native->pairs_issued == pair.native->paired_graph_overlaps &&
                      pair.native->pairs_issued == pair.native->peer_steps_retired,
                      "two real rooted frames did not both cross native first nodes and retire canonically");
            }
            std::cout << "actual_w2 q=" << quantum << " slice=" << slice
                      << " paired=" << pair.native->pairs_issued
                      << " overlaps=" << pair.native->paired_graph_overlaps
                      << " peer_retired=" << pair.native->peer_steps_retired
                      << " capacity_refused=" << pair.native->pair_budget_refusals << '\n';
        }
        const std::array<std::string, 1> cancel{"cancel"};
        const auto without = run(controls, false, 7, quantum, cancel);
        const auto cancelled = pair_run(controls, 7, quantum, cancel);
        same(without, cancelled);
        lifetime(cancelled);
        check(cancelled.outcome.kind == nvm::Event::Kind::Completed &&
              cancelled.native->pair_cancel_refusals && !cancelled.native->pairs_issued,
              "cancellation did not stop actual pair admission without losing ordinary child semantics");
        const auto expected = run(controls, false, 0, quantum, {});
        const auto stale_head = pair_run(controls, 0, quantum, {}, true, false);
        const auto stale_result = pair_run(controls, 0, quantum, {}, false, true);
        same(expected, stale_head);
        same(expected, stale_result);
        lifetime(stale_head);
        lifetime(stale_result);
        check(stale_head.native->pair_head_refusals == 1 && stale_head.native->pairs_issued &&
              !stale_head.native->peer_steps_revoked && stale_result.native->peer_steps_revoked == 1 &&
              !stale_result.native->pair_head_refusals && stale_result.native->peer_steps_retired,
              "wrong FIFO head or stale evaluated result changed logical ownership/accounting");
        std::cout << "actual_w2 q=" << quantum << " exact_head_refused=" << stale_head.native->pair_head_refusals
                  << " stale_result_revoked=" << stale_result.native->peer_steps_revoked
                  << " cancelled_pair_refusals=" << cancelled.native->pair_cancel_refusals << '\n';
    }
    const std::array<std::string, 2> bad{"overflow", "poll"};
    const auto canonical_trap = run(controls, false, 7, 2, bad);
    const auto native_trap = pair_run(controls, 7, 2, bad);
    same(canonical_trap, native_trap);
    lifetime(native_trap);
    check(native_trap.outcome.kind == nvm::Event::Kind::Trapped && native_trap.native->peer_steps_revoked == 1 &&
          native_trap.native->pairs_issued == native_trap.native->paired_graph_overlaps &&
          native_trap.native->stopped_claims == 2,
          "genuine poll-or-trap failure did not stop both exact claims with the peer unspent");
    std::cout << "actual_w2 canonical_trap_revoked=" << native_trap.native->peer_steps_revoked
              << " stopped_claims=" << native_trap.native->stopped_claims << '\n';

    auto mode = settings(true, 100'000, 32, 1);
    mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopePair;
    const auto native_trace = nvm::record(image, {}, {}, mode);
    const auto oracle = settings(false, 100'000, 32, 1);
    const auto ordinary_trace = nvm::record(image, {}, {}, oracle);
    check(nvm::write_trace(native_trace) == nvm::write_trace(ordinary_trace) &&
          nvm::replay(image, native_trace, {}, oracle).matches,
          "W2 changed the ordinary legacy recording or reference replay");

    mode.task_quantum = 3;
    reject(image, mode, "pair profile");
}

void verify_numeric_poll_adoption(const nvr::Image& image) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto sample = [&](bool native, unsigned slice, std::span<const std::string> args = {},
                            bool stale = false, std::uint64_t limit = 100'000) {
        return run(image, native, slice, 1, args, limit, 32, heap, handles, false, false, stale, false,
                   false, nullptr, false, false, nvm::RunLimits{}.max_frames, false, nullptr, nullptr, nullptr,
                   native, !native);
    };
    const auto expected = sample(false, 0);
    const auto actual = sample(true, 0);
    same(expected, actual);
    const auto& proof = *actual.adoption;
    check(proof.adopted && proof.overlaps && proof.value_overlaps && proof.roots >= proof.adopted &&
          proof.peer_rows == proof.adopted * 2 && proof.first_task && proof.first_peer &&
          proof.first_task != proof.first_peer && proof.updated_word != proof.previous_word &&
          proof.previous_word == proof.copied_previous_word && proof.peer_tick == proof.first_tick + 1 &&
          proof.peer_steps[0] == proof.first_step + 1 && proof.peer_steps[1] == proof.first_step + 2 &&
          actual.native->workers_started == 2 && actual.native->workers_joined == 2,
          "actual ordinary numeric frame writes were not simultaneously owned and canonically adopted");
    const auto has = [&](Snapshot::Stamp entry) {
        return std::ranges::find(expected.blocks, entry) != expected.blocks.end();
    };
    check(has({proof.function, proof.block, proof.first_tick, proof.first_step}) &&
          has({proof.peer_function, proof.peer_blocks[0], proof.peer_tick, proof.peer_steps[0]}) &&
          has({proof.peer_function, proof.peer_blocks[1], proof.peer_tick, proof.peer_steps[1]}),
          "actual A/B native receipts changed the oracle's exact block/step/tick");
    const auto& poll = image.functions[proof.function].blocks[proof.block];
    const auto& graph = image.graphs[poll.graph];
    check(poll.inputs.size() == 1 && graph.input_lanes == 32, "missing ordinary simultaneous assignment media");
    std::array<std::int64_t, 32> bits{};
    for (unsigned i = 0; i < bits.size(); ++i) bits[i] = (proof.previous_word >> i) & 1U;
    std::vector<std::int64_t> workspace, values(graph.outputs.size());
    check(!nvm::evaluate_outputs(graph, bits, workspace, values), "reference graph failed on adopted successful preimage");
    const auto& chosen = poll.exits.front(); // Real PairControls successful exit precedes its Trap.
    const auto target = poll.inputs.front().index;
    bool evaluated_update = false, copied_old = false;
    for (const auto assignment : chosen.assignments) {
        if (assignment.slot == target && assignment.value.kind == nvr::ValueKind::Lanes) {
            std::uint64_t word = 0;
            for (unsigned i = 0; i < bits.size(); ++i)
                word |= static_cast<std::uint64_t>(values.at(assignment.value.index + i)) << i;
            evaluated_update = proof.updated_word == word;
        }
        if (assignment.value.kind == nvr::ValueKind::Slot && assignment.value.index == target)
            copied_old = proof.copied_previous_word == proof.previous_word;
    }
    check(evaluated_update && copied_old, "native simultaneous words differ from old-input reference assignments");
    const auto stale = sample(true, 0, {}, true);
    same(expected, stale);
    check(stale.adoption->stale_peers == 1 && stale.adoption->peer_rows + 2 == stale.adoption->adopted * 2,
          "a stale peer published writes or spent reserved steps");
    const auto small_expected = sample(false, 2);
    const auto small = sample(true, 2);
    same(small_expected, small);
    check(small.adoption->credit_refusals && !small.adoption->waves && !small.adoption->overlaps &&
          !small.adoption->adopted && !small.adoption->peer_rows,
          "a two-credit API slice reached actual frame borrowing");
    const auto cap = proof.first_offer_step + 2; // Reach the first real offer with only two credits.
    const auto capped = sample(true, 0, {}, false, cap);
    same(sample(false, 0, {}, false, cap), capped);
    check(capped.outcome.trap.kind == nvm::TrapKind::StepLimit && capped.steps == cap &&
          capped.adoption->credit_refusals && !capped.adoption->waves,
          "a two-credit global cap reached actual frame borrowing");

    const std::array<std::string, 2> overflow{"overflow", "poll"};
    // This ordinary caller slice makes the actual overflow row incumbent
    // A while the exact next FIFO child can execute its real private writes.
    const auto trapped = sample(true, 4, overflow);
    same(sample(false, 4, overflow), trapped);
    const auto& failed = *trapped.adoption;
    check(trapped.outcome.kind == nvm::Event::Kind::Trapped && failed.trap_rollbacks == 1 &&
          failed.trap_peer_mutated == 1 && trapped.steps == failed.trap_before + 1 &&
          trapped.tick == failed.trap_tick && trapped.schedule.back() == failed.trap_a &&
          failed.trap_a && failed.trap_b && failed.trap_a != failed.trap_b,
          "real A trap did not roll back the independently mutated B with its credits unspent");
    auto limits = settings(true, 100'000, 32, 1);
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentNumericPollAdoption;
    const auto legacy = nvm::record(image, {}, {}, settings(false, 100'000, 32, 1));
    bool refused_record = false, refused_replay = false;
    try { (void)nvm::record(image, {}, {}, limits); }
    catch (const std::invalid_argument&) { refused_record = true; }
    try { (void)nvm::replay(image, legacy, {}, limits); }
    catch (const std::invalid_argument&) { refused_replay = true; }
    check(refused_record && refused_replay, "unsupported experimental profile entered an existing trace API");
    const auto require_refused_setup = [&](nvm::RunLimits unsupported) {
        bool refused = false;
        try { nvm::Execution rejected(image, {}, unsupported); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused, "incompatible numeric adoption configuration reached a resident worker");
    };
    {
        auto unsupported = limits;
        nvm::TaskDumpRequest dump;
        unsupported.task_dump = &dump;
        require_refused_setup(unsupported);
    }
    {
        auto unsupported = limits;
        unsupported.scoped_app_request_steps = 50;
        require_refused_setup(unsupported);
    }
    {
        auto unsupported = limits;
        unsupported.scoped_app_cleanup_steps = 2;
        require_refused_setup(unsupported);
    }
    std::cout << "numeric_poll_adoption waves=" << proof.waves << " rooted_pairs=" << proof.roots
              << " native_overlap=" << proof.overlaps << " changed_both=" << proof.value_overlaps << " adopted_a=" << proof.adopted << " retired_b_rows="
              << proof.peer_rows << " exact_a_b=" << proof.first_task << '/' << proof.first_peer << " ticks="
              << proof.first_tick << '/' << proof.peer_tick << " steps=" << proof.first_step << '/'
              << proof.peer_steps[0] << '/' << proof.peer_steps[1] << " old/new/copied=" << proof.previous_word
              << '/' << proof.updated_word << '/' << proof.copied_previous_word << " stale_b="
              << stale.adoption->stale_peers << " cap2_refusals=" << small.adoption->credit_refusals
              << " genuine_a_trap_rollbacks=" << failed.trap_rollbacks << " mutated_b_rolled_back="
              << failed.trap_peer_mutated << " trap_tasks=" << failed.trap_a << '/' << failed.trap_b
              << " trap_tick=" << failed.trap_tick << " trap_steps=" << failed.trap_before << '/' << trapped.steps << '\n';
}

void verify_resident_channels(const nvr::Image& image, const nvr::Image& buffered) {
    constexpr auto heap = std::uint64_t{1} << 26;
    constexpr auto handles = std::uint64_t{1} << 32;
    const auto channel_run = [&](const nvr::Image& media, unsigned slice, unsigned quantum,
                                 std::span<const std::string> args, std::uint64_t steps = 100'000) {
        return run(media, true, slice, quantum, args, steps, 32, heap, handles, false, false, false, true);
    };
    for (unsigned quantum : {1U, 2U, 7U}) {
        for (unsigned slice : {0U, 1U, 7U}) {
            const auto oracle = run(image, false, slice, quantum, {});
            const auto resident = channel_run(image, slice, quantum, {});
            same(oracle, resident);
            const auto& stats = *resident.native;
            check(resident.outcome.kind == nvm::Event::Kind::Completed && resident.outcome.status == 0 &&
                  stats.workers_started == 1 && stats.workers_joined == 1 && stats.completed == 9 &&
                  stats.send_parks == 4 && stats.receive_parks == 4 && stats.channel_delivered == 4 &&
                  stats.channel_closed == 2 && stats.channel_cancelled == 2 && !stats.stopped_channel_waits &&
                  stats.late_channel_wakes_refused == 8 && stats.stale_wakes_refused == 1 &&
                  stats.parked == stats.woken && stats.late_wakes_refused == stats.woken &&
                  stats.rooted_worker_blocks == stats.returned_frame_packets &&
                  stats.worker_child_graphs && !stats.pairs_issued,
                  "ordinary channel source did not exercise exact native parks and canonical FIFO outcomes");
            std::cout << "resident channels q=" << quantum << " slice=" << slice
                      << " send_parks=" << stats.send_parks << " recv_parks=" << stats.receive_parks
                      << " delivered=" << stats.channel_delivered << " closed=" << stats.channel_closed
                      << " cancelled=" << stats.channel_cancelled
                      << " stale_after_reacquisition=" << stats.late_channel_wakes_refused << '\n';
        }
    }
    const std::array<std::string, 1> deadlock{"deadlock"};
    const auto stuck_oracle = run(image, false, 1, 2, deadlock);
    const auto stuck = channel_run(image, 1, 2, deadlock);
    same(stuck_oracle, stuck);
    check(stuck.outcome.kind == nvm::Event::Kind::Trapped && stuck.outcome.trap.kind == nvm::TrapKind::Deadlock &&
          stuck.native->workers_joined == 1 && stuck.native->stopped_channel_waits == 3 &&
          !stuck.native->channel_delivered && stuck.native->rooted_worker_blocks == stuck.native->returned_frame_packets,
          "deadlock did not release the one native worker and all three exact pending channel waits");
    std::uint64_t cut_after_park = 0;
    {
        auto mode = settings(true, 100'000, 32, 2);
        mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeChannels;
        nvm::Execution execution(image, std::span<const std::string>{}, mode);
        while (!execution.resident_scope_stats() || !execution.resident_scope_stats()->send_parks)
            check(!execution.advance_slice(1), "compiled fixture did not park before its resource cut");
        cut_after_park = execution.steps();
        // The destructor must drain a run with an outstanding channel wait.
    }
    const auto limited_oracle = run(image, false, 1, 2, {}, cut_after_park);
    const auto limited = channel_run(image, 1, 2, {}, cut_after_park);
    same(limited_oracle, limited);
    check(limited.outcome.trap.kind == nvm::TrapKind::StepLimit && limited.native->workers_joined == 1 &&
          limited.native->stopped_channel_waits == 1 && !limited.native->channel_delivered,
          "resource exhaustion changed the canonical trap or leaked an unresolved waiter");

    const auto rejected = channel_run(buffered, 1, 1, {});
    check(rejected.outcome.kind == nvm::Event::Kind::Trapped &&
          rejected.outcome.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
          rejected.outcome.trap.detail.find("capacity must be zero") != std::string::npos &&
          rejected.native->workers_joined == 1 && !rejected.native->parked &&
          !std::ranges::any_of(rejected.events, [](const auto& event) {
              const auto kind = std::get<0>(event);
              return kind == nvm::TaskEvent::Kind::Close || kind == nvm::TaskEvent::Kind::Send ||
                     kind == nvm::TaskEvent::Kind::Receive;
          }), "nonzero real compiled channel capacity was not refused before any channel effect");
    const auto ordinary_buffered = run(buffered, false, 1, 1, {});
    check(ordinary_buffered.outcome.kind == nvm::Event::Kind::Completed && ordinary_buffered.outcome.status == 0,
          "bounded mode modified the reference scheduler's valid buffered behavior");

    const auto oracle = settings(false, 100'000, 32, 1);
    auto limits = settings(true, 100'000, 32, 1);
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopePair;
    reject(image, limits, "unsupported scheduling operation");
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopeChannels;
    const auto resident_trace = nvm::record(image, {}, {}, limits);
    const auto reference_trace = nvm::record(image, {}, {}, oracle);
    check(nvm::write_trace(resident_trace) == nvm::write_trace(reference_trace) &&
          nvm::replay(image, resident_trace, {}, oracle).matches,
          "ordinary native channel waits changed the archive or legacy reference replay");
}


void verify_persistent_copy_window(const nvr::Image& image) {
    const auto trial = [&](nvm::ResidentCopyWindow& proof, unsigned slice,
                           std::span<const std::string> args = {}, std::uint64_t cap = 100'000) {
        const auto reference = run(image, false, slice, 1, args, cap);
        const auto native = run(image, true, slice, 1, args, cap, 32, nvm::RunLimits{}.max_heap_cells,
            nvm::RunLimits{}.max_handles, true, false, false, true, false, nullptr, false, false,
            nvm::RunLimits{}.max_frames, false, nullptr, nullptr, nullptr, false, false, nullptr, &proof);
        same(reference, native);
        check(native.native->workers_started == proof.width && native.native->workers_joined == proof.width &&
              proof.started == proof.width && proof.joined == proof.width && !native.native->pairs_issued &&
              !native.native->returned_frame_packets && proof.peak_physical_slots <= proof.width &&
              proof.peak_semantic_slots <= proof.width && proof.issued_work <= proof.work_credit,
              "copy-only execution borrowed raw frames, leaked slots, or started a second pool");
        return native;
    };
    for (unsigned width : {1U, 2U, 4U, 8U}) {
        nvm::ResidentCopyWindow plain{width};
        check(trial(plain, 7).outcome.status == 0 && plain.offers && plain.fallback_rows &&
              !plain.out_of_order && !plain.authority_steps_while_held,
              "normal copied path depended on the diagnostic rendezvous or never populated slots");
        std::cout << "copy-window capacity=" << width << " started/joined=" << plain.started << "/" << plain.joined
                  << " peak_physical=" << plain.peak_physical_slots << " offered=" << plain.offers
                  << " native_rows=" << plain.native_rows << " fallbacks=" << plain.fallback_rows
                  << " misses=" << plain.window_misses << " issued_work=" << plain.issued_work << '\n';
    }
    for (unsigned width : {2U, 4U}) {
        nvm::ResidentCopyWindow ordered{width};
        ordered.witness_out_of_order = true;
        check(trial(ordered, 0).outcome.status == 0 && ordered.out_of_order == 1 &&
              ordered.authority_steps_while_held == 1 && ordered.window_misses && ordered.later_accepted == 1 &&
              ordered.first_late_task && ordered.first_early_task && ordered.first_late_task != ordered.first_early_task,
              "physical later receipt did not precede a real canonical earlier fallback while that slot stayed held");
        nvm::ResidentCopyWindow stale{width};
        stale.witness_out_of_order = stale.reject_first_receipt = true;
        check(trial(stale, 0).outcome.status == 0 && stale.out_of_order == 1 && stale.stale == 1 &&
              !stale.later_accepted && stale.authority_steps_while_held == 1,
              "invalidated copied continuation committed instead of ordinary authority fallback");
        std::cout << "copy-window witnessed_width=" << width << " early_return_task=" << ordered.first_early_task
                  << " first_fifo_task_held=" << ordered.first_late_task
                  << " authority_while_held=" << ordered.authority_steps_while_held
                  << " later_selected=" << ordered.later_accepted << " stale=" << stale.stale << '\n';
    }
    const std::array<std::string, 1> cancel{"cancel"};
    nvm::ResidentCopyWindow cancelled{4};
    check(trial(cancelled, 7, cancel).native->channel_cancelled == 4,
          "persistent copy window changed canonical victim cancellation");
    const std::array<std::string, 2> overflow{"overflow", "poll"};
    nvm::ResidentCopyWindow trapped{4};
    check(trial(trapped, 7, overflow).outcome.kind == nvm::Event::Kind::Trapped,
          "persistent copy window changed the true arithmetic trap");
    nvm::ResidentCopyWindow bounded{4, 1};
    check(trial(bounded, 1).outcome.status == 0 && bounded.credit_refusals && !bounded.offers &&
          !bounded.issued_work, "physical resource credit admitted a prohibited copied graph");
    nvm::ResidentCopyWindow cumulative{4, 40'000};
    check(trial(cumulative, 7).outcome.status == 0 && cumulative.offers && cumulative.credit_refusals &&
          cumulative.issued_work && cumulative.issued_work <= 40'000,
          "cumulative configured physical credit was bypassed after earlier real copies ran");
    nvm::ResidentCopyWindow tiny_slice{4};
    check(trial(tiny_slice, 1).outcome.status == 0 && tiny_slice.peak_semantic_slots <= 1,
          "one-step API slices speculatively admitted a second live semantic proposal");
    nvm::ResidentCopyWindow global{4};
    const auto limited = trial(global, 7, {}, 600);
    check(limited.outcome.trap.kind == nvm::TrapKind::StepLimit && limited.steps == 600,
          "worker receipts advanced the cumulative global limit");

    auto limits = settings(true, 100'000, 32, 1);
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopePairChannels;
    nvm::ResidentCopyWindow partial{4};
    partial.start_limit = 2;
    nvm::Execution execution(image, {}, limits);
    execution.attach_resident_copy_window(partial);
    const auto stopped = execution.advance();
    check(stopped.kind == nvm::Event::Kind::Trapped && stopped.trap.kind == nvm::TrapKind::TaskLimit &&
          partial.started == 2 && partial.joined == 2 && !partial.offers,
          "partial copied resident startup leaked workers or admitted guest work");
    std::cout << "copy-window partial_started_joined=" << partial.started << "/" << partial.joined
              << " low_credit_refused=" << bounded.credit_refusals << " cumulative_work=" << cumulative.issued_work
              << " global_steps=" << limited.steps << '\n';
}

void verify_independent_resident_pairs(const nvr::Image& image) {
    const auto trial = [&](nvm::ResidentIndependentPairProbe& proof, unsigned slice,
                           std::span<const std::string> args = {}, std::uint64_t cap = 100'000) {
        const auto reference = run(image, false, slice, 1, args, cap);
        const auto native = run(image, true, slice, 1, args, cap, 32, nvm::RunLimits{}.max_heap_cells,
            nvm::RunLimits{}.max_handles, true, false, false, true, false, nullptr, false, false,
            nvm::RunLimits{}.max_frames, false, nullptr, nullptr, nullptr, false, false, &proof);
        same(reference, native);
        check(native.native->workers_started == 2 && native.native->workers_joined == 2 &&
              proof.native_starts == 2 && proof.native_joins == 2 && !native.native->pairs_issued &&
              proof.offered == proof.retired_peers + proof.revoked_peers,
              "copied pair borrowed a synchronous wave, leaked workers, or lost a physical ticket");
        return native;
    };
    nvm::ResidentIndependentPairProbe normal;
    check(trial(normal, 0).outcome.status == 0 && normal.graph_overlaps && normal.primary_while_peer_running &&
          normal.retired_peers && !normal.revoked_peers && normal.duplicate_receipts_refused == normal.offered &&
          normal.first_primary_step && normal.first_primary_task && normal.first_peer_task &&
          normal.first_primary_task != normal.first_peer_task,
          "ordinary channel tasks did not independently retire A while B was executing on the same resident pool");
    nvm::ResidentIndependentPairProbe stale{true};
    check(trial(stale, 7).outcome.status == 0 && stale.stale_peer == 1 && stale.revoked_peers == 1 &&
          stale.primary_while_peer_running && stale.retired_peers,
          "stale result changed real FIFO selection or early peer effects");
    nvm::ResidentIndependentPairProbe short_slice;
    check(trial(short_slice, 1).outcome.status == 0 && short_slice.no_credit && !short_slice.offered,
          "one-credit slice launched unauthorized detached work");
    nvm::ResidentIndependentPairProbe limit;
    const auto at_limit = trial(limit, 7, {}, normal.first_primary_step);
    check(at_limit.outcome.trap.kind == nvm::TrapKind::StepLimit && at_limit.steps == normal.first_primary_step &&
          limit.no_credit && !limit.offered,
          "exact global credit cap launched a detached peer or changed the original limit");
    const std::array<std::string, 1> cancel{"cancel"};
    nvm::ResidentIndependentPairProbe cancelled;
    check(trial(cancelled, 7, cancel).native->channel_cancelled == 4 && !cancelled.offered,
          "cancelled peers were allowed to authorize independent work");
    const std::array<std::string, 2> overflow{"overflow", "poll"};
    nvm::ResidentIndependentPairProbe trapped;
    check(trial(trapped, 2, overflow).outcome.kind == nvm::Event::Kind::Trapped &&
          trapped.graph_overlaps && trapped.applied_primary_traps == 1 && trapped.revoked_peers == 1,
          "real primary failure did not revoke an overlapping unspent detached peer");
    std::cout << "independent resident offered=" << normal.offered << " graphs=" << normal.graph_overlaps
              << " primary_over_live_peer=" << normal.primary_while_peer_running
              << " peer_retired=" << normal.retired_peers << " stale_revoked=" << stale.revoked_peers
              << " native_trap_revoked=" << trapped.applied_primary_traps
              << " global_cut_refused=" << limit.no_credit << " capacity_refused=" << short_slice.no_credit
              << " first_hosts=" << normal.first_primary_task << "/" << normal.first_peer_task
              << " first_step=" << normal.first_primary_step << " started_joined=" << normal.native_starts << "/" << normal.native_joins << '\n';
}

void verify_resident_channel_pairs(const nvr::Image& image, const nvr::Image& buffered) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto native = [&](const nvr::Image& media, unsigned slice, unsigned quantum,
                            std::span<const std::string> args, bool wrong_head = false, bool stale_result = false,
                            std::uint64_t steps = 100'000) {
        return run(media, true, slice, quantum, args, steps, 32, heap, handles, true, wrong_head, stale_result, true);
    };
    const auto lifecycle = [](const Snapshot& sample) {
        const auto& stats = *sample.native;
        check(stats.workers_started == 2 && stats.workers_joined == 2 &&
              stats.rooted_worker_blocks == stats.returned_frame_packets &&
              stats.pairs_issued == stats.peer_steps_retired + stats.peer_steps_revoked &&
              stats.pairs_issued + stats.peer_steps_retired ==
                  stats.local_continue_stops + stats.local_trap_stops +
                  stats.local_failed_graph_stops + stats.local_checked_handbacks,
              "channel pair leaked a native worker, physical frame, or peer reservation");
    };
    for (unsigned quantum : {1U, 2U}) {
        for (unsigned slice : {0U, 1U, 7U}) {
            const auto reference = run(image, false, slice, quantum, {});
            const auto resident = native(image, slice, quantum, {});
            same(reference, resident);
            lifecycle(resident);
            const auto& stats = *resident.native;
            check(resident.outcome.kind == nvm::Event::Kind::Completed && resident.outcome.status == 0 &&
                  stats.channel_closed == 4 && stats.channel_delivered == 4 &&
                  stats.late_channel_wakes_refused == stats.send_parks + stats.receive_parks &&
                  stats.completed == 5 && !stats.stopped_channel_waits,
                  "compiled channel cohort did not park, close, send correct words, and join");
            const auto& receipts = *resident.channel_receipts;
            check(receipts.staged == 8 && receipts.selected == 8 && receipts.closed == 4 &&
                  receipts.received + receipts.sent == 4 && receipts.stale_receipts_refused == 8 &&
                  !receipts.unselected_at_stop && !receipts.cancelled,
                  "W2 retired without ordinary close/send/receive receipts for the exact choices");
            if (slice == 1) {
                const auto cap = resident.first_channel_pair_budget_refusal;
                check(cap && stats.channel_pair_budget_refusals && !stats.pairs_issued && !stats.channel_pair_overlaps,
                      "one-step cutoff granted a second credit or did not reach a real channel-pair candidate");
                const auto capped_reference = run(image, false, 7, quantum, {}, cap);
                const auto capped = native(image, 7, quantum, {}, false, false, cap);
                same(capped_reference, capped);
                lifecycle(capped);
                check(capped.outcome.trap.kind == nvm::TrapKind::StepLimit && capped.steps == cap &&
                      capped.native->channel_pair_budget_refusals && !capped.native->channel_pair_overlaps,
                      "global step cap changed the canonical outcome or charged a second woken task");
            } else {
                const auto& a = stats.first_channel_pair[0];
                const auto& b = stats.first_channel_pair[1];
                const auto observed_cycle = [&](const nvm::ResidentScopeStats::ChannelWake& receipt) {
                    const auto last = resident.events.end();
                    const auto park = std::ranges::find_if(resident.events, [&](const auto& event) {
                        return std::get<0>(event) == nvm::TaskEvent::Kind::Park &&
                            std::get<1>(event) == receipt.park_tick && std::get<2>(event) == receipt.task;
                    });
                    if (park == last) return false;
                    const auto close = std::ranges::find_if(std::next(park), last, [&](const auto& event) {
                        return std::get<0>(event) == nvm::TaskEvent::Kind::Close &&
                            std::get<3>(event) == receipt.channel;
                    });
                    if (close == last) return false;
                    const auto wake = std::ranges::find_if(std::next(close), last, [&](const auto& event) {
                        return std::get<0>(event) == nvm::TaskEvent::Kind::Wake &&
                            std::get<1>(event) == std::get<1>(*close) && std::get<2>(event) == receipt.task;
                    });
                    if (wake == last) return false;
                    return std::ranges::any_of(std::next(wake), last, [&](const auto& event) {
                        return std::get<0>(event) == nvm::TaskEvent::Kind::Send && std::get<2>(event) == receipt.task;
                    });
                };
                check(stats.channel_pair_overlaps && stats.channel_pair_peer_retired == stats.channel_pair_overlaps &&
                      stats.local_continue_stops && stats.local_assignment_words && !stats.local_checked_handbacks &&
                      a.task && b.task && a.task != b.task && a.park_tick != b.park_tick && a.channel == b.channel &&
                      a.outcome == nvr::SchedulerOutcome::Closed && b.outcome == nvr::SchedulerOutcome::Closed &&
                      observed_cycle(a) && observed_cycle(b),
                      "two real channel-woken child frames never overlapped before canonical retirement");
            }
            std::cout << "resident channel pair q=" << quantum << " slice=" << slice
                      << " overlaps=" << stats.channel_pair_overlaps << " first_tasks="
                      << stats.first_channel_pair[0].task << '/' << stats.first_channel_pair[1].task
                      << " first_park_ticks=" << stats.first_channel_pair[0].park_tick << '/'
                      << stats.first_channel_pair[1].park_tick
                      << " local_stops=" << stats.local_continue_stops << " local_words=" << stats.local_assignment_words
                      << " capacity_refused=" << stats.channel_pair_budget_refusals << '\n';
        }
        const auto reference = run(image, false, 7, quantum, {});
        const auto wrong_head = native(image, 7, quantum, {}, true, false);
        const auto stale = native(image, 7, quantum, {}, false, true);
        same(reference, wrong_head);
        same(reference, stale);
        lifecycle(wrong_head);
        lifecycle(stale);
        check(wrong_head.native->channel_pair_head_refusals == 1 &&
              wrong_head.native->channel_pair_peer_retired && !wrong_head.native->channel_pair_peer_revoked &&
              stale.native->channel_pair_peer_revoked == 1 && stale.native->channel_pair_peer_retired,
              "wrong native head or stale rooted result did not settle safely on this actual channel cohort");
        const std::array<std::string, 1> cancel{"cancel"};
        const auto reference_cancel = run(image, false, 7, quantum, cancel);
        const auto cancelled = native(image, 7, quantum, cancel);
        same(reference_cancel, cancelled);
        lifecycle(cancelled);
        check(cancelled.outcome.status == 0 && cancelled.native->channel_cancelled == 4 &&
              cancelled.native->channel_pair_cancel_refusals && !cancelled.native->channel_pair_overlaps &&
              !cancelled.native->channel_delivered, "cancelled waits published an unsupported pair or sent a value");
        check(cancelled.channel_receipts->selected == 4 && cancelled.channel_receipts->cancelled == 4 &&
              !cancelled.channel_receipts->received && !cancelled.channel_receipts->sent,
              "cancelled W2 peers retained delivered payloads");
    }
    const std::array<std::string, 2> overflow{"overflow", "poll"};
    for (const auto& [quantum, slice] : {std::pair{1U, 2U}, std::pair{2U, 7U}}) {
        const auto reference_trap = run(image, false, slice, quantum, overflow);
        const auto resident_trap = native(image, slice, quantum, overflow);
        same(reference_trap, resident_trap);
        lifecycle(resident_trap);
        const auto& stats = *resident_trap.native;
        check(resident_trap.outcome.kind == nvm::Event::Kind::Trapped &&
              stats.channel_pair_peer_revoked == 1 && stats.channel_pair_overlapping_primary_traps == 1 &&
              (stats.local_trap_stops + stats.local_failed_graph_stops == 1) && stats.stopped_claims == 2,
              "canonical arithmetic trap did not revoke an actually overlapping channel peer before charging it");
        std::cout << "resident channel pair q=" << quantum << " slice=" << slice
                  << " actual_overlapping_trap=" << stats.channel_pair_overlapping_primary_traps
                  << " peer_revoked=" << stats.channel_pair_peer_revoked << " stopped=" << stats.stopped_claims
                  << " steps=" << resident_trap.steps << '\n';
    }
    const auto rejected = native(buffered, 7, 2, {});
    lifecycle(rejected);
    check(rejected.outcome.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
          rejected.outcome.trap.detail.find("capacity must be zero") != std::string::npos &&
          !rejected.native->channel_closed && !rejected.native->pairs_issued,
          "channel pair mode published a buffered channel or a pair before refusal");

    auto limits = settings(true, 100'000, 32, 2);
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopePairChannels;
    const auto normal = settings(false, 100'000, 32, 2);
    const auto recorded = nvm::record(image, {}, {}, limits);
    check(nvm::write_trace(nvm::record(image, {}, {}, normal)) == nvm::write_trace(recorded) &&
          nvm::replay(image, recorded, {}, normal).matches,
          "two native channel owners changed the legacy reference archive");
}

void verify_managed_dispatch(const nvr::Image& image) {
    const nvr::TypeSystem types(image);
    unsigned admitted = 0;
    for (const auto& function : image.functions) for (const auto& block : function.blocks) {
        const auto& graph = image.graphs[block.graph];
        nvm::OpaqueGraphProjection plan;
        if (!plan.prepare(block, graph, types) || graph.nodes.empty() || block.exits.size() < 2) continue;
        auto call = std::ranges::find_if(block.exits, [&](const auto& exit) {
            return exit.kind == nvr::ExitKind::Call && !exit.arguments.empty() &&
                   exit.arguments.front().kind == nvr::ValueKind::Lanes &&
                   nvr::is_reference(types.type(exit.arguments.front().type).kind);
        });
        if (call == block.exits.end()) continue;
        ++admitted;
        const auto moved = call->arguments.front().index;
        const auto original = graph.outputs[moved];
        auto arithmetic = graph;
        arithmetic.nodes.front().edges.push_back({original, 1});
        check(!nvm::OpaqueGraphProjection{}.prepare(block, arithmetic, types),
              "worker admission exposed a managed input to graph arithmetic");
        auto selector = graph;
        selector.outputs[block.selector_start] = original;
        check(!nvm::OpaqueGraphProjection{}.prepare(block, selector, types),
              "worker admission exposed a managed input to the selector");
        auto reordered = graph;
        std::swap(reordered.outputs[moved], reordered.outputs[moved + 1]);
        check(!nvm::OpaqueGraphProjection{}.prepare(block, reordered, types),
              "worker admission allowed a reordered managed word");
        auto synthesized = graph;
        synthesized.outputs[moved + 63] = graph.input_lanes;
        check(!nvm::OpaqueGraphProjection{}.prepare(block, synthesized, types),
              "worker admission accepted a synthesized or partial reference");
    }
    check(admitted, "ordinary compiler output did not contain an exact managed receiver move");
    constexpr std::uint64_t heap = 400, handles = std::uint64_t{1} << 32;
    for (const unsigned q : {1U, 2U}) for (const bool pair : {false, true}) {
        for (const unsigned slice : {0U, 1U, 7U}) {
            const auto a = run(image, false, slice, q, {}, 100'000, 32, heap, handles);
            const auto b = run(image, true, slice, q, {}, 100'000, 32, heap, handles, pair);
            same(a, b);
            const auto& stats = *b.native;
            check(b.outcome.kind == nvm::Event::Kind::Completed && b.outcome.status == 0 &&
                  b.collections && stats.opaque_projection_blocks && stats.opaque_child_projections &&
                  stats.opaque_child_projections <= stats.opaque_projection_blocks &&
                  stats.resident_field_reads && stats.resident_field_stale_refused && !stats.resident_field_uninitialized &&
                  stats.stale_capsule_receipts_refused && stats.rooted_worker_blocks == stats.returned_frame_packets &&
                  stats.workers_started == stats.workers_joined, "real managed child graph or its rooted receipt was not exercised");
            std::cout << "managed dispatch q=" << q << " width=" << (pair ? 2 : 1) << " slice=" << slice
                      << " projected=" << stats.opaque_projection_blocks << " child=" << stats.opaque_child_projections
                      << " field_reads=" << stats.resident_field_reads
                      << " collections=" << b.collections << " steps=" << b.steps << '\n';
        }
        const std::array<std::string, 1> overflow{"overflow"};
        const auto a = run(image, false, 7, q, overflow, 100'000, 32, heap, handles);
        const auto b = run(image, true, 7, q, overflow, 100'000, 32, heap, handles, pair);
        same(a, b);
        check(b.outcome.kind == nvm::Event::Kind::Trapped && b.native->opaque_child_projections &&
              b.native->resident_field_reads &&
              b.native->returned_frame_packets == b.native->rooted_worker_blocks &&
              b.native->workers_started == b.native->workers_joined, "callee trap leaked real managed frame custody");
        const std::array<std::string, 2> missing{"absent", "receiver"};
        const auto nil = run(image, true, 7, q, missing, 100'000, 32, heap, handles, pair);
        same(run(image, false, 7, q, missing, 100'000, 32, heap, handles), nil);
        check(nil.outcome.kind == nvm::Event::Kind::Trapped && nil.outcome.trap.kind == nvm::TrapKind::NilReference &&
              nil.native->resident_field_reads && nil.native->workers_started == nil.native->workers_joined &&
              nil.native->rooted_worker_blocks == nil.native->returned_frame_packets,
              "nil receiver changed canonical failure or left a managed frame loan live");
        std::cout << "managed field terminal q=" << q << " width=" << (pair ? 2 : 1)
                  << " overflow_steps=" << b.steps << " overflow_reads=" << b.native->resident_field_reads
                  << " nil_steps=" << nil.steps << " nil_reads=" << nil.native->resident_field_reads << '\n';
        const auto short_cap = run(image, true, 7, q, {}, 1, 32, heap, handles, pair);
        same(run(image, false, 7, q, {}, 1, 32, heap, handles), short_cap);
        check(!short_cap.native->opaque_projection_blocks && !short_cap.native->resident_field_reads && short_cap.steps == 1 &&
              short_cap.outcome.trap.kind == nvm::TrapKind::StepLimit, "credit refusal allowed a managed loan");
    }
    auto mode = settings(true, 100'000, 32, 1);
    mode.max_heap_cells = heap;
    auto reference = mode;
    reference.scheduler_execution = nvm::SchedulerExecution::Reference;
    const auto captured = nvm::record(image, {}, {}, mode);
    check(nvm::write_trace(captured) == nvm::write_trace(nvm::record(image, {}, {}, reference)) &&
          nvm::replay(image, captured, {}, reference).matches, "managed graph projection changed legacy tape bytes");
}

void verify_mixed_capsules(const nvr::Image& image) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    for (unsigned quantum : {1U, 2U}) for (unsigned slice : {0U, 1U, 7U}) {
        const auto reference = run(image, false, slice, quantum, {});
        for (bool pair : {false, true}) {
            const auto native = run(image, true, slice, quantum, {}, 100'000, 32, heap, handles,
                                    pair, false, false, true);
            same(reference, native);
            const auto& stats = *native.native;
            check(native.outcome.kind == nvm::Event::Kind::Completed && native.outcome.status == 0 &&
                  stats.capsule_rooted_children == 4 && stats.channel_closed == 4 &&
                  stats.channel_delivered == 4 && stats.completed == 5 &&
                  stats.rooted_worker_blocks == stats.returned_frame_packets &&
                  stats.stale_capsule_receipts_refused && stats.workers_started == (pair ? 2U : 1U) &&
                  stats.workers_joined == stats.workers_started,
                  "mixed capture/branch source did not use the shared, restored native frame kernel");
            if (pair && slice != 1)
                check(stats.capsule_cross_function_overlaps > 0,
                      "heterogeneous rooted closure frames never overlapped using the shared capsule");
            else
                check(stats.capsule_cross_function_overlaps == 0,
                      "sequential bound unexpectedly issued a second capsule");
            std::cout << "mixed capsule q=" << quantum << " slice=" << slice << " width=" << (pair ? 2 : 1)
                      << " rooted_children=" << stats.capsule_rooted_children
                      << " cross_function_overlaps=" << stats.capsule_cross_function_overlaps
                      << " stale_receipts_refused=" << stats.stale_capsule_receipts_refused << '\n';
        }
    }
}

void verify_reducer(const nvr::Image& mixed, const nvr::Image& channel) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto reduce = [&](const nvr::Image& image, unsigned slice, unsigned q,
                            std::span<const std::string> args, std::uint64_t max = 100'000) {
        return run(image, true, slice, q, args, max, 32, heap, handles, false, false, false, true, true);
    };
    for (unsigned q : {1U, 2U}) {
        for (unsigned slice : {0U, 1U, 2U, 7U}) {
            const auto reference = run(mixed, false, slice, q, {});
            const auto native = reduce(mixed, slice, q, {});
            same(reference, native);
            const auto& stats = *native.native;
            check(native.outcome.kind == nvm::Event::Kind::Completed && native.outcome.status == 0 &&
                  stats.workers_started == 1 && stats.workers_joined == 1 &&
                  stats.rooted_worker_blocks == stats.returned_frame_packets && stats.capsule_rooted_children == 4,
                  "reducer changed canonical mixed child custody or result");
            if (slice == 1) {
                check(stats.reduction_budget_refusals && !stats.reductions_issued && !stats.reduction_blocks &&
                      native.first_reduction_budget_refusal, "one-credit slice authorized extra work");
                const auto cap = native.first_reduction_budget_refusal;
                const auto target = reduce(mixed, 7, q, {}, cap);
                same(run(mixed, false, 7, q, {}, cap), target);
                check(target.outcome.trap.kind == nvm::TrapKind::StepLimit && target.steps == cap &&
                      target.native->reduction_budget_refusals && target.native->workers_joined == 1,
                      "real global cap changed the canonical step trap or leaked frame loan");
            } else {
                check(stats.multi_block_reductions && stats.reduction_blocks > stats.reductions_issued &&
                      stats.reduction_branch_steps && stats.reduction_poll_stops,
                      "mixed source did not really retire a multi-block scalar prefix through both branches and polls");
            }
            std::cout << "resident reducer q=" << q << " slice=" << slice << " loans=" << stats.reductions_issued
                      << " multi_block=" << stats.multi_block_reductions << " steps=" << stats.reduction_blocks
                      << " branches=" << stats.reduction_branch_steps << " polls=" << stats.reduction_poll_stops
                      << " budget_refusals=" << stats.reduction_budget_refusals << '\n';
        }
        const std::array<std::string, 3> call_cap{"call", "frame", "limit"};
        const auto too_long = reduce(mixed, 7, q, call_cap);
        same(run(mixed, false, 7, q, call_cap), too_long);
        check(too_long.outcome.kind == nvm::Event::Kind::Trapped &&
              too_long.outcome.trap.kind == nvm::TrapKind::StepLimit &&
              too_long.outcome.trap.detail.find("29 steps per call") != std::string::npos &&
              too_long.native->reduction_blocks && too_long.native->reduction_budget_refusals &&
              too_long.native->rooted_worker_blocks == too_long.native->returned_frame_packets,
              "real inherited per-call budget was not respected by the same-frame worker reservation");
        const std::array<std::string, 1> cancel{"cancel"};
        const auto cancelled = reduce(channel, 7, q, cancel);
        same(run(channel, false, 7, q, cancel), cancelled);
        check(cancelled.outcome.status == 0 && cancelled.native->channel_cancelled == 4 &&
              cancelled.native->reduction_cancel_refusals && !cancelled.native->reductions_issued,
              "cancelled child spent a reduction reservation");
        const std::array<std::string, 2> overflow{"overflow", "poll"};
        const auto trapped = reduce(channel, 7, q, overflow);
        same(run(channel, false, 7, q, overflow), trapped);
        check(trapped.outcome.kind == nvm::Event::Kind::Trapped &&
              trapped.native->reductions_issued && trapped.native->workers_joined == 1 &&
              trapped.native->rooted_worker_blocks == trapped.native->returned_frame_packets &&
              trapped.native->reduction_traps == (q == 2 ? 1U : 0U),
              "throwing scalar child changed its exact reducer/ordinary boundary, canonical trap or restored loan");
        std::cout << "resident reducer q=" << q << " canonical_overflow_at=" << trapped.steps
                  << " reduced_graph_overflow=" << trapped.native->reduction_overflows
                  << " reduced_trap=" << trapped.native->reduction_traps << '\n';
    }
    auto mode = settings(true, 100'000, 32, 1);
    mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReduction;
    const auto normal = settings(false, 100'000, 32, 1);
    const auto trace = nvm::record(mixed, {}, {}, mode);
    check(nvm::write_trace(trace) == nvm::write_trace(nvm::record(mixed, {}, {}, normal)) &&
          nvm::replay(mixed, trace, {}, normal).matches, "same-frame reduction changed legacy trace or reference replay");
}

void verify_prepared_poll_requeue(const nvr::Image& mixed, const nvr::Image& channel) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto with_probe = [&](const nvr::Image& image, unsigned slice, unsigned q,
                                nvm::ResidentRequeueProbe& probe, std::span<const std::string> args = {}) {
        auto result = run(image, true, slice, q, args, 100'000, 32, heap, handles,
                          true, false, false, true, false, &probe);
        check(!poll_allocation_fence.load(std::memory_order_acquire), "allocation fence leaked past the poll");
        return result;
    };
    for (unsigned q : {1U, 2U}) {
        for (const auto* media : {&mixed, &channel}) {
            for (unsigned slice : {0U, 1U, 7U}) {
                nvm::ResidentRequeueProbe probe{&poll_allocation_fence};
                const auto native = with_probe(*media, slice, q, probe);
                same(run(*media, false, slice, q, {}), native);
                const auto& stats = *native.native;
                check(probe.entered_fence == stats.prepared_poll_requeues &&
                      probe.left_fence == probe.entered_fence && !probe.rejected_successors,
                      "poll transaction failed to exercise and leave the allocation guard exactly");
                if (slice == 1)
                    check(!probe.entered_fence && !stats.pairs_issued && stats.pair_budget_refusals,
                          "one-step allowance took a peer or entered a requeue grant");
                else
                    check(stats.pairs_issued && stats.pairs_issued <= probe.entered_fence &&
                          stats.paired_graph_overlaps, "no real exhausted canonical polls were covered");
                std::cout << "prepared requeue q=" << q << " slice=" << slice << " mixed=" << (media == &mixed)
                          << " guarded=" << probe.entered_fence << " pair_grants=" << stats.pairs_issued << '\n';
            }
        }
        nvm::ResidentRequeueProbe stale{&poll_allocation_fence, true};
        const auto rejected = with_probe(mixed, 7, q, stale);
        const auto reference = run(mixed, false, 7, q, {});
        same(reference, rejected);
        check(stale.rejected_successors == 1 && rejected.native->staged_poll_requeue_refusals == 1 &&
              !rejected.native->pair_head_refusals && !rejected.native->peer_steps_revoked &&
              rejected.native->pairs_issued && stale.entered_fence == stale.left_fence,
              "stale staged successor changed FIFO, strict claims or credits before the actual grant");
    }
    const std::array<std::string, 2> overflow{"overflow", "poll"};
    nvm::ResidentRequeueProbe trap{&poll_allocation_fence};
    const auto trapped = with_probe(channel, 7, 2, trap, overflow);
    same(run(channel, false, 7, 2, overflow), trapped);
    check(trapped.outcome.kind == nvm::Event::Kind::Trapped &&
          trapped.native->channel_pair_overlapping_primary_traps && trapped.native->channel_pair_peer_revoked &&
          trapped.native->stopped_claims == 2 && trap.entered_fence && trap.entered_fence == trap.left_fence,
          "a canonical primary trap failed to drain or left allocation guard active");
}

void verify_selected_q1_turn(const nvr::Image& image, const nvr::Image& channel) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto native = [&](const nvr::Image& media, unsigned slice, unsigned q,
                            std::span<const std::string> args = {}, std::uint64_t max = 100'000) {
        return run(media, true, slice, q, args, max, 32, heap, handles, false, false, false, true, true);
    };
    for (unsigned slice : {0U, 1U, 7U}) {
        const auto reduced = native(image, slice, 1);
        same(run(image, false, slice, 1, {}), reduced);
        const auto& stats = *reduced.native;
        check(reduced.outcome.kind == nvm::Event::Kind::Completed && reduced.outcome.status == 0 &&
              stats.workers_started == 1 && stats.workers_joined == 1 && !stats.pairs_issued &&
              stats.rooted_worker_blocks == stats.returned_frame_packets &&
              std::ranges::count_if(reduced.events, [](const auto& event) {
                  return std::get<0>(event) == nvm::TaskEvent::Kind::Close;
              }) == 2, "selected-q1 fixture did not reach both real canonical channel closures");
        if (slice == 1) {
            check(!stats.whole_turn_yields && stats.whole_turn_credit_refusals &&
                  !stats.first_whole_turn.task, "an insufficient slice certified a whole turn");
        } else {
            const auto& first = stats.first_whole_turn;
            check(stats.whole_turn_yields && stats.whole_turn_multi_block && first.task &&
                  first.first_step < first.last_step && first.last_step - first.first_step < 4 &&
                  first.function < image.functions.size() &&
                  first.first_block < image.functions[first.function].blocks.size() &&
                  first.last_block < image.functions[first.function].blocks.size() &&
                  std::ranges::any_of(image.functions[first.function].blocks[first.last_block].exits,
                      [](const auto& exit) { return exit.kind == nvr::ExitKind::Continue && exit.poll; }) &&
                  std::ranges::any_of(reduced.events, [&](const auto& event) {
                      return std::get<0>(event) == nvm::TaskEvent::Kind::Park &&
                          std::get<1>(event) == first.tick && std::get<2>(event) == first.task &&
                          std::get<4>(event) == "quantum spent";
                  }), "worker receipt was not an actual fresh same-frame terminal poll and canonical FIFO yield");
        }
        if (slice == 0)
            check(stats.whole_turn_call_boundaries && stats.whole_turn_return_boundaries &&
                  stats.whole_turn_other_boundaries && stats.whole_turn_midturn_poll_refusals,
                  "real call/return/authority boundaries or mid-turn polls disappeared from q1 certification");
        std::cout << "selected q1 slice=" << slice << " true_yields=" << stats.whole_turn_yields
                  << " multi=" << stats.whole_turn_multi_block << " call=" << stats.whole_turn_call_boundaries
                  << " ret=" << stats.whole_turn_return_boundaries << " sched=" << stats.whole_turn_scheduler_boundaries
                  << " other=" << stats.whole_turn_other_boundaries << " midturn=" << stats.whole_turn_midturn_poll_refusals
                  << " credit=" << stats.whole_turn_credit_refusals << '\n';
    }
    const auto q2 = native(image, 7, 2);
    same(run(image, false, 7, 2, {}), q2);
    check(!q2.native->whole_turn_yields && !q2.native->first_whole_turn.task,
          "q1 turn profile accidentally certified a wider quantum");
    const std::array<std::string, 1> cancel{"cancel"};
    const auto cancelled = native(channel, 7, 1, cancel);
    same(run(channel, false, 7, 1, cancel), cancelled);
    check(cancelled.native->whole_turn_cancel_refusals && !cancelled.native->whole_turn_yields,
          "cancelled selected tasks received a yield certificate");
    const std::array<std::string, 1> overflow{"overflow"};
    for (unsigned slice : {0U, 2U, 7U}) {
        const auto trapped = native(image, slice, 1, overflow);
        same(run(image, false, slice, 1, overflow), trapped);
        check(trapped.outcome.kind == nvm::Event::Kind::Trapped && trapped.native->workers_joined == 1 &&
              trapped.native->rooted_worker_blocks == trapped.native->returned_frame_packets &&
              !trapped.native->pairs_issued && trapped.native->whole_turn_traps == (slice == 2 ? 0U : 1U),
              "selected q1 overflow changed the actual trap certificate or canonical terminal outcome");
        std::cout << "selected q1 overflow slice=" << slice << " complete_traps=" << trapped.native->whole_turn_traps
                  << " canonical_step=" << trapped.steps << '\n';
    }
    auto mode = settings(true, 100'000, 32, 1);
    mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReduction;
    const auto canonical = settings(false, 100'000, 32, 1);
    const auto recorded = nvm::record(image, {}, {}, mode);
    check(nvm::write_trace(recorded) == nvm::write_trace(nvm::record(image, {}, {}, canonical)) &&
          nvm::replay(image, recorded, {}, canonical).matches,
          "selected q1 whole-turn observation changed the legacy archive or reference replay");
}

void verify_q1_cohort(const nvr::Image& image, const nvr::Image& endpoints, const nvr::Image& channel) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto get = [&](const nvr::Image& media, bool resident, unsigned slice,
                         std::span<const std::string> args = {}, std::uint64_t cap = 100'000, bool wrong = false) {
        nvm::ResidentRequeueProbe probe{&poll_allocation_fence};
        auto result = run(media, resident, slice, 1, args, cap, 32, heap, handles, false, wrong,
                          wrong, false, false, resident ? &probe : nullptr, true);
        if (resident)
            check(probe.entered_fence == result.native->prepared_poll_requeues &&
                  probe.left_fence == probe.entered_fence && !poll_allocation_fence.load(std::memory_order_acquire),
                  "cohort did not preserve the exact canonical no-allocation requeue");
        return result;
    };
    const auto paired = [&](const nvr::Image& media, unsigned slice, std::span<const std::string> args = {},
                            std::uint64_t cap = 100'000, bool wrong = false) {
        const auto got = get(media, true, slice, args, cap, wrong);
        same(get(media, false, slice, args, cap), got);
        const auto& st = *got.native;
        check(st.workers_started == 3 && st.workers_joined == 3 && !st.pairs_issued,
              "q1 cohort changed worker width or used W2 dispatcher");
        std::cout << "q1 cohort slice=" << slice << " args=" << args.size() << " cap=" << cap
                  << " waves=" << st.cohorts_issued << " overlap=" << st.cohorts_overlapped
                  << " distinct=" << st.cohorts_distinct_functions << " retired=" << st.cohorts_retired
                  << " restores=" << st.cohort_suffix_restores << " credit=" << st.cohort_budget_refusals
                  << " credit_restores=" << st.cohort_credit_rollbacks << " effect=" << st.cohort_effect_rollbacks
                  << " stale=" << st.cohort_stale_result_refusals << " head=" << st.cohort_head_refusals << " middle_traps=" << st.cohort_middle_traps
                  << " unspent=" << st.cohort_unspent_on_trap << " stopped=" << st.stopped_claims
                  << " step=" << got.steps << std::endl;
        return got;
    };
    const auto full = paired(image, 0, {}, 100'000, true);
    check(full.outcome.kind == nvm::Event::Kind::Completed && full.outcome.status == 0 &&
          full.native->cohorts_overlapped && full.native->cohorts_distinct_functions &&
          full.native->cohorts_retired && full.native->cohort_head_refusals == 1 &&
          full.native->cohort_stale_result_refusals == 1,
          "compiled diverse closure cohort did not retire actual three-owner work after stale-head rejection");
    // The endpoint fixture provides three differently shaped loops that
    // all end at polls in the same complete wave, not just an overlap
    // whose later effect-bearing boundary correctly forces rollback.
    const auto witnessed = paired(endpoints, 0);
    check(witnessed.outcome.kind == nvm::Event::Kind::Completed && witnessed.outcome.status == 0 &&
          witnessed.native->cohorts_retired, "distinct rooted poll witness did not complete");
    const auto& witness = witnessed.native->first_cohort;
    for (std::size_t i = 0; i < witness.size(); ++i) {
        const auto& turn = witness[i];
        check(turn.task && turn.tick && turn.tick <= witnessed.schedule.size() &&
              witnessed.schedule[turn.tick - 1] == turn.task && turn.function < endpoints.functions.size() &&
              turn.first_block < endpoints.functions[turn.function].blocks.size() &&
              turn.last_block < endpoints.functions[turn.function].blocks.size() && turn.last_step >= turn.first_step &&
              turn.last_step - turn.first_step < 4 && std::ranges::any_of(
                  endpoints.functions[turn.function].blocks[turn.last_block].exits,
                  [](const auto& exit) { return exit.kind == nvr::ExitKind::Continue && exit.poll; }),
              "distinct rooted cohort was not an exact, bounded real FIFO poll turn");
        for (std::size_t j = 0; j < i; ++j)
            check(turn.task != witness[j].task && turn.function != witness[j].function,
                  "cohort reused a task frame or closure body");
        if (i)
            check(turn.tick == witness[i - 1].tick + 1 && turn.first_step == witness[i - 1].last_step + 1,
                  "three native outcomes retired outside exact canonical tick and step order");
    }
    check(full.native->cohort_suffix_restores && full.native->cohort_endpoint_refusals &&
          full.native->cohort_effect_rollbacks,
          "effect or unavailable endpoint did not restore held FIFO claims");
    const auto short_slice = paired(image, 1);
    check(!short_slice.native->cohorts_issued && short_slice.native->cohort_budget_refusals,
          "one-step slice issued native cohort ownership");
    const auto short_credit = paired(image, 7);
    check(short_credit.native->cohort_credit_rollbacks && short_credit.native->cohort_suffix_restores,
          "bounded proposals that exhausted native credits did not restore the exact suffix");
    const auto global_bound = paired(image, 0, {}, 800);
    check(global_bound.outcome.kind == nvm::Event::Kind::Trapped &&
          global_bound.outcome.trap.kind == nvm::TrapKind::StepLimit && global_bound.steps == 800,
          "cohort changed the global charged limit");
    const std::array<std::string, 1> overflow{"overflow"};
    // Same ordinary arithmetic trap and reference step; the caller slice
    // determines which bounded waves fit before reaching it.
    const auto first_trap = paired(endpoints, 0, overflow);
    const auto middle_trap = paired(endpoints, 17, overflow);
    check(first_trap.outcome.kind == nvm::Event::Kind::Trapped && !first_trap.native->cohort_middle_traps &&
          first_trap.native->cohort_unspent_on_trap == 2 && first_trap.native->stopped_claims == 3 &&
          middle_trap.outcome.kind == nvm::Event::Kind::Trapped &&
          (middle_trap.outcome.trap.kind == nvm::TrapKind::Program ||
           middle_trap.outcome.trap.kind == nvm::TrapKind::GraphOverflow) &&
          middle_trap.native->cohort_middle_traps == 1 && middle_trap.native->cohort_unspent_on_trap == 1 &&
          middle_trap.native->stopped_claims == 2 && first_trap.steps == middle_trap.steps,
          "actual middle arithmetic trap did not leave exactly the last live claim unspent");
    const auto channel_run = paired(channel, 0);
    check(channel_run.outcome.kind == nvm::Event::Kind::Completed && channel_run.outcome.status == 0 &&
          channel_run.native->cohorts_retired && channel_run.native->channel_delivered == 4 &&
          channel_run.native->channel_closed == 4,
          "ordinary channel flow did not resume after three-computation wave");
    const std::array<std::string, 1> cancel{"cancel"};
    const auto cancelled = paired(channel, 0, cancel);
    check(cancelled.outcome.kind == nvm::Event::Kind::Completed && cancelled.outcome.status == 0 &&
          cancelled.native->channel_cancelled == 4, "pre-existing ordinary cancellation changed under cohort admission");
    const std::array<std::string, 3> limited{"ordinary", "call", "limit"};
    const auto call_bound = paired(image, 0, limited);
    check(call_bound.outcome.kind == nvm::Event::Kind::Trapped &&
          call_bound.outcome.trap.kind == nvm::TrapKind::StepLimit && !call_bound.native->cohorts_issued,
          "per-call scalar step cap was bypassed");
    auto limits = settings(true, 100'000, 32, 2);
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScopeCohort;
    reject(image, limits, "observer-free q1");
    limits.task_quantum = 1;
    Observer observer;
    limits.observer = &observer;
    reject(image, limits, "observer-free q1");
    limits.observer = nullptr;
    const auto reference = settings(false, 100'000, 32, 1);
    const auto archived = nvm::record(image, {}, {}, limits);
    check(nvm::write_trace(archived) == nvm::write_trace(nvm::record(image, {}, {}, reference)) &&
          nvm::replay(image, archived, {}, reference).matches,
          "private three-worker run changed the ordinary legacy archive");
}

void verify_q2_cohort(const nvr::Image& mixed, const nvr::Image& endpoints, const nvr::Image& channel) {
    constexpr auto heap = std::uint64_t{1} << 26, handles = std::uint64_t{1} << 32;
    const auto evaluate = [&](const nvr::Image& image, unsigned slice, std::span<const std::string> args = {},
                              std::uint64_t cap = 100'000, bool stale = false) {
        nvm::ResidentRequeueProbe probe{&poll_allocation_fence};
        const auto native = run(image, true, slice, 2, args, cap, 32, heap, handles, false, stale,
                                stale, false, false, &probe, true);
        const auto baseline = run(image, false, slice, 2, args, cap, 32, heap, handles, false, false,
                                  false, false, false, nullptr, true);
        same(baseline, native);
        const auto& stats = *native.native;
        check(stats.workers_started == 3 && stats.workers_joined == 3 && !stats.pairs_issued &&
              probe.entered_fence == probe.left_fence && probe.entered_fence == stats.prepared_poll_requeues &&
              !poll_allocation_fence.load(std::memory_order_acquire),
              "q2 cohort left ownership or changed the exact no-allocation publication boundary");
        std::cout << "q2 cohort slice=" << slice << " input=" << args.size() << " cap=" << cap
                  << " waves=" << stats.cohorts_issued << " overlap=" << stats.cohorts_overlapped
                  << " distinct=" << stats.cohorts_distinct_functions << " retired=" << stats.cohorts_retired
                  << " retained_polls=" << stats.q2_cohort_retained_polls << " recurrent=" << stats.q2_cohort_repeated_after_poll
                  << " guarded=" << probe.entered_fence << " restored=" << stats.cohort_suffix_restores
                  << " credit=" << stats.cohort_budget_refusals << " credit_restore=" << stats.cohort_credit_rollbacks
                  << " effect=" << stats.cohort_effect_rollbacks << " head=" << stats.cohort_head_refusals
                  << " stale=" << stats.cohort_stale_result_refusals << " middle=" << stats.cohort_middle_traps
                  << " unspent=" << stats.cohort_unspent_on_trap << " stopped=" << stats.stopped_claims
                  << " steps=" << native.steps << std::endl;
        return native;
    };

    const auto witnessed = evaluate(endpoints, 0, {}, 100'000, true);
    const auto& stats = *witnessed.native;
    check(witnessed.outcome.kind == nvm::Event::Kind::Completed && witnessed.outcome.status == 0 &&
          stats.cohorts_overlapped && stats.cohorts_distinct_functions && stats.cohorts_retired &&
          stats.q2_cohort_retained_polls && stats.q2_cohort_repeated_after_poll &&
          stats.cohort_head_refusals == 1 && stats.cohort_stale_result_refusals == 1,
          "actual q2 scheduler did not execute and retire a repeated-block rooted cohort after two real refusals");
    const auto& first = stats.first_cohort;
    const auto is_poll = [&](std::uint32_t function, std::uint32_t cursor) {
        return function < endpoints.functions.size() && cursor < endpoints.functions[function].blocks.size() &&
               std::ranges::any_of(endpoints.functions[function].blocks[cursor].exits, [](const auto& exit) {
                   return exit.kind == nvr::ExitKind::Continue && exit.poll;
               });
    };
    unsigned recurrent = 0;
    bool repeated_poll_pc = false;
    for (std::size_t i = 0; i < first.size(); ++i) {
        const auto& turn = first[i];
        const auto& poll = stats.first_q2_cohort[i];
        recurrent += poll.repeated_after_poll;
        repeated_poll_pc |= poll.first_poll_cursor == turn.last_block && poll.repeated_after_poll != 0;
        check(turn.task && turn.tick && witnessed.schedule.at(turn.tick - 1) == turn.task &&
              turn.first_step <= poll.first_poll_step && poll.first_poll_step < turn.last_step &&
              turn.last_step - turn.first_step < 12 && is_poll(turn.function, poll.first_poll_cursor) &&
              is_poll(turn.function, turn.last_block),
              "q2 witness does not have two individually charged canonical poll occurrences");
        for (std::size_t j = 0; j < i; ++j)
            check(turn.task != first[j].task && turn.function != first[j].function,
                  "q2 witness physically reused a task or had identical bodies");
        if (i) check(turn.tick == first[i - 1].tick + 1 && turn.first_step == first[i - 1].last_step + 1,
                     "q2 first-poll retention changed following task order or double charged");
    }
    check(recurrent && repeated_poll_pc, "no same-PC canonical polls on either side of the retained first poll");
    const auto too_short = evaluate(endpoints, 5);
    check(!too_short.native->cohorts_issued && !too_short.native->q2_cohort_retained_polls &&
          too_short.native->cohort_budget_refusals, "q2 candidate took ownership without two poll budgets per task");
    const auto clipped = evaluate(endpoints, 13);
    check(clipped.native->cohort_credit_rollbacks && clipped.native->cohort_suffix_restores,
          "partial q2 proposal was not rolled back at the caller credit cut");
    const auto global_cap = evaluate(endpoints, 0, {}, 800);
    check(global_cap.outcome.trap.kind == nvm::TrapKind::StepLimit && global_cap.steps == 800,
          "q2 proposal spent past the real global limit");
    const auto effects = evaluate(mixed, 0);
    check(effects.outcome.status == 0 && effects.native->cohort_effect_rollbacks && effects.native->cohort_suffix_restores,
          "q2 declined no call/return/scheduler boundary before resuming ordinary effects");
    const std::array<std::string, 3> call_cap{"ordinary", "call", "limit"};
    const auto call_bound = evaluate(mixed, 0, call_cap);
    check(call_bound.outcome.trap.kind == nvm::TrapKind::StepLimit && !call_bound.native->cohorts_issued,
          "q2 bypassed an ordinary per-call cap");
    const std::array<std::string, 1> cancel{"cancel"};
    const auto cancelled = evaluate(channel, 0, cancel);
    check(cancelled.outcome.status == 0 && cancelled.native->channel_cancelled == 4,
          "ordinary cancellation changed under q2 owner gating");
    const std::array<std::string, 1> overflow{"overflow"};
    // Both allowances reproduce the same ordinary q2 arithmetic failure.
    // With slice 29, the actual failing task is the middle of a live wave.
    const auto first_trap = evaluate(endpoints, 0, overflow);
    const auto middle_trap = evaluate(endpoints, 29, overflow);
    const auto arithmetic = [](const auto& run) {
        return run.outcome.kind == nvm::Event::Kind::Trapped &&
            (run.outcome.trap.kind == nvm::TrapKind::Program || run.outcome.trap.kind == nvm::TrapKind::GraphOverflow);
    };
    check(arithmetic(first_trap) && arithmetic(middle_trap) && first_trap.steps == middle_trap.steps &&
          !first_trap.native->cohort_middle_traps && first_trap.native->cohort_unspent_on_trap == 2 &&
          first_trap.native->stopped_claims == 3 && middle_trap.native->cohort_middle_traps == 1 &&
          middle_trap.native->cohort_unspent_on_trap == 1 && middle_trap.native->stopped_claims == 2,
          "actual middle q2 arithmetic failure charged or retired an untouched suffix");
    auto mode = settings(true, 100'000, 32, 2);
    mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeCohortQ2;
    const auto canonical = settings(false, 100'000, 32, 2);
    const auto trace = nvm::record(endpoints, {}, {}, mode);
    check(nvm::write_trace(trace) == nvm::write_trace(nvm::record(endpoints, {}, {}, canonical)) &&
          nvm::replay(endpoints, trace, {}, canonical).matches,
          "q2 cohort changed legacy canonical trace or fallback replay");
    mode.task_quantum = 1;
    reject(endpoints, mode, "observer-free q2");
}

void verify_helper_bridge(const nvr::Image& image, const nvr::Image& channel) {
    constexpr auto handles = std::uint64_t{1} << 32;
    const auto eval = [&](const nvr::Image& media, unsigned slice, std::span<const std::string> args = {},
                          std::uint64_t cap = 100'000, std::uint64_t heap_cap = std::uint64_t{1} << 26,
                          std::uint32_t frame_cap = nvm::RunLimits{}.max_frames) {
        nvm::ResidentRequeueProbe probe{&poll_allocation_fence};
        auto native = run(media, true, slice, 2, args, cap, 32, heap_cap, handles, false, false,
                          false, false, false, &probe, true, true, frame_cap);
        const auto reference = run(media, false, slice, 2, args, cap, 32, heap_cap, handles,
                                   false, false, false, false, false, nullptr, true, false, frame_cap);
        same(reference, native);
        const auto& st = *native.native;
        check(st.workers_started == 3 && st.workers_joined == 3 && probe.entered_fence == probe.left_fence &&
              probe.entered_fence == st.prepared_poll_requeues && !poll_allocation_fence.load(std::memory_order_acquire),
              "actual helper bridge lost worker or no-growth requeue authority");
        const auto& first = st.first_helper_bridge;
        std::cout << "q2 helper slice=" << slice << " input=" << args.size() << " cap=" << cap <<
                  " heap_cap=" << heap_cap << " frame_cap=" << frame_cap << " calls=" << st.helper_calls <<
                  " returns=" << st.helper_returns << " suffixes=" << st.helper_suffixes <<
                  " second_poll_refusals=" << st.helper_second_poll_refusals << " cuts=" << st.helper_credit_cuts <<
                  " call_sweeps=" << st.helper_call_collections << " total_sweeps=" << native.collections <<
                  " peak=" << native.heap <<
                  " steps=" << native.steps << " witness=" << first.task << "/" << first.tick <<
                  " call=" << first.caller << ":" << first.call_cursor << " helper=" << first.callee <<
                  ":" << first.return_cursor << " suffix=" << first.resume << ":" << first.final_poll <<
                  " trap=" << static_cast<unsigned>(native.outcome.trap.kind) << std::endl;
        return native;
    };
    const auto normal = eval(image, 0);
    const auto& st = *normal.native;
    const auto& proof = st.first_helper_bridge;
    check(normal.outcome.kind == nvm::Event::Kind::Completed && normal.outcome.status == 0 &&
          st.helper_calls && st.helper_returns && st.helper_suffixes && st.helper_second_poll_refusals &&
          st.rooted_worker_blocks == st.returned_frame_packets && st.prepared_poll_requeues >= st.helper_suffixes,
          "ordinary compiled helper never crossed a real call/return and multi-block native suffix");
    check(proof.task && proof.tick && proof.tick <= normal.schedule.size() &&
          normal.schedule[proof.tick - 1] == proof.task && proof.call_step < proof.return_step &&
          proof.suffix_first == proof.return_step + 1 && proof.suffix_last > proof.suffix_first &&
          proof.suffix_last - proof.suffix_first < 4 && proof.suffix_root_epoch > proof.prior_root_epoch &&
          proof.returned_word > 0 && proof.rooted_caller, "same-claim helper witness did not bind actual tick, value or fresh root epoch");
    const auto& call = image.functions.at(proof.caller).blocks.at(proof.call_cursor).exits.front();
    check(call.kind == nvr::ExitKind::Call && call.poll && call.target == proof.callee && call.resume == proof.resume &&
          std::ranges::any_of(image.functions.at(proof.callee).blocks.at(proof.return_cursor).exits,
                              [](const auto& exit) { return exit.kind == nvr::ExitKind::Return; }) &&
          std::ranges::any_of(image.functions.at(proof.caller).blocks.at(proof.final_poll).exits,
                              [](const auto& exit) { return exit.kind == nvr::ExitKind::Continue && exit.poll; }),
          "helper witness does not represent the actual emitted Call/Return and exhausted poll");
    const auto sliced = eval(image, 1);
    check(!sliced.native->helper_calls && !sliced.native->helper_suffixes && sliced.native->helper_credit_cuts,
          "one-block slices let the helper bridge overspend");
    (void)eval(image, 3);
    (void)eval(image, 7);
    const auto limit = eval(image, 0, {}, normal.steps - 2);
    check(limit.outcome.trap.kind == nvm::TrapKind::StepLimit && limit.steps == normal.steps - 2,
          "bridge overspent the actual caller-independent step cap");
    const std::array<std::string, 1> overflow{"arithmetic"};
    const auto bad = eval(image, 0, overflow);
    check(bad.outcome.kind == nvm::Event::Kind::Trapped &&
          (bad.outcome.trap.kind == nvm::TrapKind::Program || bad.outcome.trap.kind == nvm::TrapKind::GraphOverflow) &&
          bad.outcome.trap.function == proof.callee && bad.native->helper_calls == bad.native->helper_returns + 1,
          "actual in-bridge arithmetic helper trap changed function, ownership, or outcome");
    const std::array<std::string, 2> capped{"ordinary", "callee"};
    const auto callee_limit = eval(image, 0, capped);
    check(callee_limit.outcome.trap.kind == nvm::TrapKind::StepLimit &&
          callee_limit.outcome.trap.detail.find("1 steps per call") != std::string::npos &&
          callee_limit.native->helper_calls == callee_limit.native->helper_returns + 1,
          "helper's real in-bridge call budget was reset or bypassed");
    const std::array<std::string, 3> pressure{"pressure", "pressure", "pressure"};
    const auto collected = eval(image, 0, pressure, 100'000, 404);
    check(collected.outcome.kind == nvm::Event::Kind::Completed && collected.outcome.status == 0 &&
          collected.native->helper_call_collections && collected.native->helper_suffixes &&
          collected.native->first_helper_bridge.rooted_caller && collected.heap <= 404,
          "ordinary collection inside an actual Call did not preserve the caller and sibling roots");
    const auto frame_limit = eval(image, 0, {}, 100'000, std::uint64_t{1} << 26, 3);
    check(frame_limit.outcome.trap.kind == nvm::TrapKind::FrameLimit && !frame_limit.native->helper_suffixes,
          "ordinary frame limit was bypassed");
    const std::array<std::string, 1> cancel{"cancel"};
    const auto cancelled = eval(channel, 0, cancel);
    check(cancelled.outcome.status == 0 && cancelled.native->channel_cancelled == 4,
          "helper profile changed ordinary cooperative channel cancellation");
    auto mode = settings(true, 100'000, 32, 2);
    mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeQ2HelperBridge;
    const auto canonical = settings(false, 100'000, 32, 2);
    const auto trace = nvm::record(image, {}, {}, mode);
    check(nvm::write_trace(trace) == nvm::write_trace(nvm::record(image, {}, {}, canonical)) &&
          nvm::replay(image, trace, {}, canonical).matches, "helper bridge changed legacy canonical trace");
    mode.task_quantum = 1;
    reject(image, mode, "observer-free q2");
}

void verify_ready_send(const nvr::Image& image, const nvr::Image* mixed = nullptr) {
    const auto eval = [&](unsigned quantum, std::uint64_t slice, bool stale,
                          std::span<const std::string> args = {}, std::uint64_t cap = 100'000,
                          bool abort_open = false, bool refuse_api = false) {
        nvm::ResidentReadySendProbe probe{&poll_allocation_fence, stale};
        probe.abort_first_wake_open = abort_open;
        probe.refuse_first_wake_reservation = refuse_api;
        const auto perform = [&](bool native) {
            return run(image, native, slice, quantum, args, cap, 32, std::uint64_t{1} << 26, std::uint64_t{1} << 32,
                false, false, false, false, false, nullptr, false, false, nvm::RunLimits{}.max_frames,
                true, native ? &probe : nullptr);
        };
        auto trial = perform(true);
        if (!refuse_api) same(perform(false), trial);
        const auto& stats = *trial.native;
        const auto& first = stats.first_ready_send;
        const auto& numeric = stats.first_numeric_ready_send;
        check(stats.workers_started == 1 && stats.workers_joined == 1 &&
              probe.entered_fence == probe.left_fence && probe.entered_fence == stats.prepared_ready_sends &&
              probe.rejected_stamps == unsigned(stale) && !poll_allocation_fence.load(std::memory_order_acquire),
              "exact ready send witness lost queue provenance or no-allocation fence");
        check(probe.reserved_wakes == stats.prepared_ready_sends &&
              probe.aborted_unchanged == unsigned(abort_open) &&
              probe.api_refusals_unchanged == unsigned(refuse_api) &&
              probe.sealed_wakes + probe.aborted_unchanged == probe.reserved_wakes &&
              probe.published_reserved_wakes == probe.sealed_wakes,
              "exact reserved wake did not seal/publish once or abort before all logical mutation");
        std::cout << "ready send q=" << quantum << " slice=" << slice << " args=" << args.size() <<
            " stale=" << stale << " prepared=" << stats.prepared_ready_sends <<
            " numeric=" << stats.numeric_ready_sends << " refused=" << stats.ready_send_refusals <<
            " delivered=" << stats.channel_delivered << " first=" << first.sender << "/" << first.receiver <<
            "/" << first.park_tick << "/" << first.tick << "/" << first.step <<
            " numeric_site=" << numeric.native_function << ":" << numeric.native_block <<
            " reserved=" << probe.reserved_wakes << " sealed=" << probe.sealed_wakes <<
            " published=" << probe.published_reserved_wakes << " aborted=" << probe.aborted_unchanged <<
            " api_refused_unchanged=" << probe.api_refusals_unchanged << " first_numeric_word=" << numeric.payload << " calls=" << numeric.native_step << "/" << numeric.call_step <<
            "/" << numeric.step << " steps=" << trial.steps << " trap=" << static_cast<unsigned>(trial.outcome.trap.kind)
            << std::endl;
        return trial;
    };
    for (unsigned q : {1U, 2U}) {
        const auto normal = eval(q, 0, false);
        const auto& st = *normal.native;
        const auto& first = st.first_ready_send;
        check(normal.outcome.kind == nvm::Event::Kind::Completed && normal.outcome.status == 0 &&
              st.prepared_ready_sends == 2 && st.channel_delivered == 2 && first.receiver == 1 &&
              first.park_tick < first.tick && normal.schedule.at(first.tick - 1) == first.sender &&
              first.payload == static_cast<std::uint32_t>(-66),
              "ordinary compiler-built sender/receiver did not commit the two exact FIFO handoffs");
        check(normal.channel_receipts.has_value(), "missing resident channel receipt snapshot");
        const auto& receipt = *normal.channel_receipts;
        const auto& captured = receipt.first_received;
        check(receipt.staged == 2 && receipt.selected == 2 && receipt.stale_receipts_refused == 2 &&
              receipt.received == 2 && !receipt.unselected_at_stop && !receipt.sent && !receipt.closed &&
              !receipt.cancelled && captured.payload == static_cast<std::uint32_t>(-66) &&
              receipt.last_received.payload == 49 && receipt.last_received.task != captured.task &&
              captured.task == first.receiver && captured.park_tick == first.park_tick &&
              captured.channel == first.channel,
              "canonical published words did not survive the exact native reacquire in receive order");
        const auto& receiver = image.functions.at(captured.function);
        check(std::ranges::any_of(receiver.blocks, [&](const auto& block) {
            return std::ranges::any_of(block.exits, [&](const auto& exit) {
                return exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::ChannelReceive &&
                    exit.resume == captured.cursor && exit.result_slot == captured.slot;
            });
        }), "receipt is not bound to the compiled parked receive continuation");
        const auto& numeric = st.first_numeric_ready_send;
        check(st.numeric_ready_sends == 2 && numeric.sender == first.sender && numeric.receiver == first.receiver &&
              numeric.payload == first.payload && numeric.native_root && numeric.native_step + 2 == numeric.call_step &&
              numeric.call_step + 2 == numeric.step && numeric.step == first.step &&
              numeric.tick == first.tick, "actual native caller arithmetic was not carried into the ordinary send");
        const auto& caller = image.functions.at(numeric.native_function);
        const auto& math = caller.blocks.at(numeric.native_block);
        const auto& call = caller.blocks.at(numeric.call_block).exits.front();
        const auto& send = image.functions.at(numeric.send_function).blocks.at(numeric.send_block).exits.front();
        check(!image.graphs.at(math.graph).nodes.empty() && call.kind == nvr::ExitKind::Call &&
              call.target == numeric.send_function && send.kind == nvr::ExitKind::Scheduler &&
              send.scheduler == nvr::SchedulerOp::ChannelSend && call.arguments.at(1).kind == nvr::ValueKind::Slot &&
              send.arguments.at(1).kind == nvr::ValueKind::Slot &&
              std::ranges::any_of(math.exits, [&](const auto& exit) {
                  return std::ranges::any_of(exit.assignments, [&](const auto& a) {
                      return a.slot == call.arguments[1].index && a.value.kind == nvr::ValueKind::Lanes;
                  });
              }), "native witness is wrapper bookkeeping or lost its exact source slot");
        const auto stale = eval(q, 1, true);
        check(stale.native->prepared_ready_sends == 1 && stale.native->numeric_ready_sends == 1 &&
              stale.native->ready_send_refusals && stale.native->first_ready_send.receiver == 2 && stale.native->first_ready_send.payload == 49 &&
              stale.native->channel_delivered == 2,
              "corrupt private wait stamp lost or prematurely notified the actual FIFO receiver");
        check(stale.channel_receipts->received == 2 && stale.channel_receipts->stale_receipts_refused == 2 &&
              stale.channel_receipts->first_received.payload == captured.payload &&
              stale.channel_receipts->first_received.task == captured.task &&
              stale.channel_receipts->last_received.payload == 49,
              "bad prepared wait identity changed the authoritative ordinary receipt");
        const auto open_abort = eval(q, 1, false, {}, 100'000, true);
        check(open_abort.outcome.status == 0 && open_abort.channel_receipts &&
              open_abort.channel_receipts->received == 2 && open_abort.channel_receipts->staged == 2 &&
              open_abort.channel_receipts->selected == 2 &&
              open_abort.channel_receipts->first_received.payload == captured.payload &&
              open_abort.channel_receipts->last_received.payload == 49,
              "revoked lexical wake permit duplicated or changed a canonical delivery");
        const auto api_refused = eval(q, 1, false, {}, 100'000, false, true);
        check(api_refused.outcome.kind == nvm::Event::Kind::Trapped &&
              api_refused.outcome.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
              api_refused.outcome.trap.detail.starts_with("stale ready-send wake reservation (task ") &&
              api_refused.steps == first.step && !api_refused.native->prepared_ready_sends &&
              !api_refused.native->channel_delivered && api_refused.native->stopped_channel_waits >= 1 &&
              api_refused.channel_receipts && !api_refused.channel_receipts->staged &&
              !api_refused.channel_receipts->selected && !api_refused.channel_receipts->unselected_at_stop,
              "actual API refusal was not terminal before the first receiver wake");
        const std::array<std::string, 2> cancel{"cancel", "close"};
        const auto closed = eval(q, 7, false, cancel);
        check(closed.outcome.status == 0 && closed.native->channel_cancelled == 1 &&
              !closed.native->prepared_ready_sends && closed.native->ready_send_refusals,
              "cancelled or closed receiver was grandfathered into the ready-send cut");
        check(closed.channel_receipts->staged == 1 && closed.channel_receipts->selected == 1 &&
              closed.channel_receipts->cancelled == 1 && !closed.channel_receipts->received &&
              !closed.channel_receipts->sent && closed.channel_receipts->stale_receipts_refused == 1,
              "cancelled parked victim authorized a delivery receipt");
        const auto after_send = eval(q, 1, false, {}, first.step);
        check(after_send.outcome.trap.kind == nvm::TrapKind::StepLimit && after_send.steps == first.step &&
              after_send.channel_receipts->staged == 1 && !after_send.channel_receipts->selected &&
              after_send.channel_receipts->unselected_at_stop == 1 && !after_send.channel_receipts->received,
              "wake published at the exact budget boundary was consumed without canonical selection");
        std::cout << "channel receipt q=" << q << " signed_words=-66,49 stale="
                  << receipt.stale_receipts_refused << " cancelled=" << closed.channel_receipts->cancelled
                  << " unselected=" << after_send.channel_receipts->unselected_at_stop << '\n';
        const std::array<std::string, 1> overflow{"overflow"};
        const auto trapped = eval(q, 1, false, overflow);
        check(trapped.outcome.kind == nvm::Event::Kind::Trapped &&
              !trapped.native->prepared_ready_sends && !trapped.native->channel_delivered,
              "overflow published or woke a receiver");
        const auto limit = eval(q, 7, false, {}, first.step - 1);
        check(limit.outcome.trap.kind == nvm::TrapKind::StepLimit &&
              limit.steps == first.step - 1 && !limit.native->prepared_ready_sends && !limit.native->channel_delivered,
              "global credit cap bypassed by prepared send");
        auto mode = settings(true, 100'000, 32, q);
        mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReadySend;
        const auto canonical = settings(false, 100'000, 32, q);
        const auto trace = nvm::record(image, {}, {}, mode);
        check(nvm::write_trace(trace) == nvm::write_trace(nvm::record(image, {}, {}, canonical)) &&
              nvm::replay(image, trace, {}, canonical).matches,
              "prepared FIFO send changed canonical legacy archive");
        if (mixed) {
            const auto mixed_run = [&](bool native) {
                return run(*mixed, native, 7, q, {}, 100'000, 32, std::uint64_t{1} << 26, std::uint64_t{1} << 32,
                    false, false, false, false, false, nullptr, false, false, nvm::RunLimits{}.max_frames, true);
            };
            const auto actual = mixed_run(true);
            same(mixed_run(false), actual);
            check(actual.outcome.status == 0 && actual.native->prepared_ready_sends == 2 &&
                  !actual.native->numeric_ready_sends && actual.native->send_parks == 4 &&
                  actual.native->receive_parks >= 4 && actual.native->channel_delivered == 4 &&
                  actual.native->channel_closed == 2 && actual.native->channel_cancelled == 2,
                  "blocked/reverse rendezvous, cancelled waits or close entered the prepared sender path");
        }
    }
}

void verify_reserved_reverse(const nvr::Image& image) {
    for (unsigned quantum : {1U, 2U}) {
        const auto execute = [&](bool native, unsigned slice, nvm::ResidentReadySendProbe* probe = nullptr,
                                 std::uint64_t cap = 100'000) {
            return run(image, native, slice, quantum, {}, cap, 32, std::uint64_t{1} << 26,
                std::uint64_t{1} << 32, false, false, false, false, false, nullptr, false, false,
                nvm::RunLimits{}.max_frames, true, probe);
        };
        const auto reference = execute(false, 0);
        for (unsigned slice : {0U, 1U}) {
            nvm::ResidentReadySendProbe positive{&poll_allocation_fence};
            const auto actual = execute(true, slice, &positive);
            same(reference, actual);
            check(actual.outcome.kind == nvm::Event::Kind::Completed && !actual.outcome.status && actual.native &&
                  actual.native->workers_started == 1 && actual.native->workers_joined == 1 &&
                  actual.native->channel_delivered == 4 && actual.native->channel_cancelled == 2 &&
                  actual.native->channel_closed == 2 && actual.channel_receipts &&
                  actual.channel_receipts->selected == 8 && actual.channel_receipts->stale_receipts_refused == 8 &&
                  actual.channel_receipts->sent == 2 && actual.channel_receipts->received == 2 &&
                  positive.reverse_reserved == 2 && positive.reverse_sealed == 2 && positive.reverse_published == 2 &&
                  positive.reverse_entered == 2 && positive.reverse_left == 2 &&
                  positive.first_reverse_waiter == 1 && positive.first_reverse_offer == static_cast<std::uint32_t>(-41) &&
                  positive.first_reverse_step && !poll_allocation_fence.load(std::memory_order_acquire),
                  "real FIFO fixture did not use exactly two native reserved sender wakes");
            check(positive.park_reserved == 4 && positive.park_sealed == 4 && positive.park_committed == 4 &&
                  positive.park_frame_fifo_checks == 4 && positive.park_rooted_packets == 4 &&
                  positive.first_reserved_park_step < positive.first_reverse_step &&
                  !positive.park_aborted_unchanged && !positive.park_api_refusals_unchanged &&
                  actual.native->send_parks == 4 && actual.native->late_channel_wakes_refused == 8,
                  "real blocked sends did not pre-arm, suspend and wake on subsequent canonical operations");
            std::cout << "resident reverse q=" << quantum << " slice=" << slice << " signed_offer=-41"
                      << " wake=" << positive.first_reverse_waiter << " first_step=" << positive.first_reverse_step
                      << " reserved/published=" << positive.reverse_reserved << "/" << positive.reverse_published
                      << " steps=" << actual.steps << " prearmed_parks=" << positive.park_committed
                      << " first_park=" << positive.first_reserved_park_step << '\n';
            if (slice != 1) continue;
            nvm::ResidentReadySendProbe prearm_refusal{&poll_allocation_fence};
            prearm_refusal.refuse_first_park_reservation = true;
            const auto blocked = execute(true, 1, &prearm_refusal);
            check(blocked.outcome.kind == nvm::Event::Kind::Trapped &&
                  blocked.outcome.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
                  blocked.outcome.trap.detail.starts_with("stale sending-park reservation (task ") &&
                  blocked.steps == positive.first_reserved_park_step && blocked.native &&
                  !blocked.native->send_parks && !blocked.native->stopped_channel_waits &&
                  !blocked.native->channel_delivered && blocked.native->workers_joined == 1 &&
                  blocked.channel_receipts && !blocked.channel_receipts->staged && !blocked.channel_receipts->selected &&
                  prearm_refusal.park_api_refusals_unchanged == 1 && !prearm_refusal.park_reserved &&
                  !prearm_refusal.park_sealed && !prearm_refusal.park_committed &&
                  !prearm_refusal.park_frame_fifo_checks && !prearm_refusal.park_rooted_packets,
                  "actual pre-arm API refusal altered the live owner or parked a native continuation");

            nvm::ResidentReadySendProbe revoked{&poll_allocation_fence};
            revoked.abort_first_park_open = true;
            const auto after_revoke = execute(true, 1, &revoked);
            same(reference, after_revoke);
            check(after_revoke.native && after_revoke.native->send_parks == 4 &&
                  revoked.park_reserved == 4 && revoked.park_sealed == 3 && revoked.park_committed == 3 &&
                  revoked.park_aborted_unchanged == 1 && !revoked.park_api_refusals_unchanged,
                  "revoked pre-arm could not preserve the old canonical suspension and eventual delivery");

            nvm::ResidentReadySendProbe at_boundary{&poll_allocation_fence};
            const auto limited_park = execute(true, 1, &at_boundary, positive.first_reserved_park_step);
            same(execute(false, 1, nullptr, positive.first_reserved_park_step), limited_park);
            check(limited_park.outcome.trap.kind == nvm::TrapKind::StepLimit && limited_park.native &&
                  at_boundary.park_committed == 1 && at_boundary.park_frame_fifo_checks == 1 &&
                  at_boundary.park_rooted_packets == 1 && limited_park.native->stopped_channel_waits == 1 &&
                  !limited_park.native->channel_delivered && limited_park.native->workers_joined == 1 &&
                  limited_park.channel_receipts && !limited_park.channel_receipts->staged &&
                  !limited_park.channel_receipts->selected,
                  "terminal drain after exact prepared park published an unselected wake");
            std::cout << "resident prearm q=" << quantum << " api_refused_unchanged="
                      << prearm_refusal.park_api_refusals_unchanged << " revoke=" << revoked.park_aborted_unchanged
                      << " terminal_waits=" << limited_park.native->stopped_channel_waits <<
                      " frame_fifo_checks=" << at_boundary.park_frame_fifo_checks <<
                      " rooted=" << at_boundary.park_rooted_packets << '\n';
            nvm::ResidentReadySendProbe negative{&poll_allocation_fence};
            negative.refuse_first_reverse_reservation = true;
            const auto refused = execute(true, 1, &negative);
            check(refused.outcome.kind == nvm::Event::Kind::Trapped &&
                  refused.outcome.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
                  refused.outcome.trap.detail.starts_with("stale ready-receive wake reservation (task ") &&
                  refused.steps == positive.first_reverse_step && refused.native && !refused.native->channel_delivered &&
                  refused.native->stopped_channel_waits == 2 && refused.native->workers_joined == 1 &&
                  refused.channel_receipts && !refused.channel_receipts->staged && !refused.channel_receipts->selected &&
                  !refused.channel_receipts->unselected_at_stop && negative.reverse_api_refusals_unchanged == 1 &&
                  !negative.reverse_reserved && !negative.reverse_sealed && !negative.reverse_published &&
                  !negative.reverse_entered && !poll_allocation_fence.load(std::memory_order_acquire),
                  "actual reverse reservation refusal altered the FIFO, offered value or blocked sender");
            std::cout << "resident reverse q=" << quantum << " api_refused_unchanged=1 stopped_waits="
                      << refused.native->stopped_channel_waits << '\n';
        }

        // Observer-enabled resident channel mode remains on the old path.
        const auto observed = run(image, true, 1, quantum, {}, 100'000, 32, std::uint64_t{1} << 26,
            std::uint64_t{1} << 32, false, false, false, true);
        same(run(image, false, 1, quantum, {}), observed);
        auto native = settings(true, 100'000, 32, quantum);
        native.scheduler_execution = nvm::SchedulerExecution::ResidentScopeReadySend;
        const auto canonical = settings(false, 100'000, 32, quantum);
        const auto trace = nvm::record(image, {}, {}, native);
        check(nvm::write_trace(trace) == nvm::write_trace(nvm::record(image, {}, {}, canonical)) &&
              nvm::replay(image, trace, {}, canonical).matches, "reserved reverse wake changed legacy archives");
    }
}

void verify_pending_turn(const nvr::Image& image) {
    const auto eval = [&](nvm::ResidentPendingTurnProbe& probe, std::uint64_t slice = 0,
                          std::span<const std::string> args = {}, std::uint64_t cap = 100'000) {
        const auto perform = [&](bool native) {
            return run(image, native, slice, 1, args, cap, 32, std::uint64_t{1} << 26, std::uint64_t{1} << 32,
                false, false, false, false, false, nullptr, false, false, nvm::RunLimits{}.max_frames,
                true, nullptr, native ? &probe : nullptr);
        };
        auto trial = perform(true);
        same(perform(false), trial);
        check(trial.native && trial.native->workers_started == 2 && trial.native->workers_joined == 2,
              "pending turn did not issue and drain the genuine two physical lanes");
        const auto& w = probe.first;
        std::cout << "pending turn slice=" << slice << " cap=" << cap << " args=" << args.size()
            << " previews=" << probe.previews << " seals=" << probe.sealed << " choices=" << probe.selected
            << " applied=" << probe.applied << " discarded=" << probe.discarded << " rejected=" << probe.rejected_results
            << " wrong_choice=" << probe.rejected_choices << " handoffs=" << trial.native->prepared_ready_sends << " witness=" << w.sender << '/' << w.receiver
            << '/' << w.peer << " ticks=" << w.send_tick << '/' << w.selected_tick << " steps=" << w.send_step
            << '/' << w.applied_step << " graph=" << w.site << ':' << w.block << std::endl;
        return trial;
    };
    nvm::ResidentPendingTurnProbe normal;
    const auto actual = eval(normal);
    const auto& w = normal.first;
    check(actual.outcome.kind == nvm::Event::Kind::Completed && actual.outcome.status == 0 &&
          actual.native->prepared_ready_sends == 1 && normal.previews == 1 && normal.sealed == 1 &&
          normal.selected == 1 && normal.applied == 1 && !normal.discarded,
          "no ordinary prepared numeric row survived an actual completed ready send");
    check(w.sender != w.peer && w.receiver != w.peer && w.peer && w.frame_epoch &&
          w.send_tick + 1 == w.selected_tick && w.send_step < w.applied_step &&
          w.park_tick < w.send_tick && actual.schedule.at(w.send_tick - 1) == w.sender &&
          actual.schedule.at(w.selected_tick - 1) == w.peer &&
          actual.native->first_ready_send.receiver == w.receiver &&
          actual.native->first_ready_send.channel == w.channel &&
          !image.graphs.at(image.functions.at(w.site).blocks.at(w.block).graph).nodes.empty(),
          "B result was not tied to the actual next choice, native graph, and real FIFO handoff");
    nvm::ResidentPendingTurnProbe stale;
    stale.reject_first_result = true;
    const auto rejected = eval(stale);
    check(rejected.native->prepared_ready_sends == 1 && stale.sealed == 1 && stale.selected == 1 &&
          stale.rejected_results == 1 && stale.discarded == 1 && !stale.applied,
          "stale result altered the real send or bypassed ordinary B execution");
    nvm::ResidentPendingTurnProbe wrong_choice;
    wrong_choice.reject_first_choice = true;
    const auto misplaced = eval(wrong_choice);
    check(misplaced.native->prepared_ready_sends == 1 && wrong_choice.sealed == 1 &&
          wrong_choice.rejected_choices == 1 && !wrong_choice.selected && wrong_choice.discarded == 1 &&
          !wrong_choice.applied && misplaced.schedule.at(w.selected_tick - 1) == w.peer,
          "wrong predicted next ID altered the actual FIFO decision or used its row");
    nvm::ResidentPendingTurnProbe alternate;
    const std::array<std::string, 2> negative_peer{"negative", "peer"};
    check(eval(alternate, 0, negative_peer).outcome.status == 0 && alternate.applied == 1,
          "result was not safely consumed for different ordinary peer data");
    nvm::ResidentPendingTurnProbe unsliced;
    (void)eval(unsliced, 1);
    check(!unsliced.previews && !unsliced.applied, "one-step API slice spent hidden speculative work");
    nvm::ResidentPendingTurnProbe boundary;
    (void)eval(boundary, w.send_step + 1);
    check(boundary.sealed == 1 && boundary.discarded == 1 && !boundary.applied,
          "result crossed the execution API boundary");
    nvm::ResidentPendingTurnProbe limited;
    const auto cap = eval(limited, 0, {}, w.applied_step - 1);
    check(cap.outcome.trap.kind == nvm::TrapKind::StepLimit && cap.steps == w.applied_step - 1 &&
          cap.native->prepared_ready_sends == 1 && !limited.applied && limited.discarded == 1,
          "pending result overran normal canonical program credit");
    const std::array<std::string, 1> overflow{"overflow"};
    nvm::ResidentPendingTurnProbe trapped;
    const auto before_send = eval(trapped, 0, overflow);
    check(before_send.outcome.kind == nvm::Event::Kind::Trapped &&
          !before_send.native->prepared_ready_sends && !trapped.previews && !trapped.applied,
          "speculative B work crossed an actual earlier sender trap");
}

void verify_pending_join(const nvr::Image& image) {
    const auto eval = [&](nvm::ResidentPendingTurnProbe& probe, std::uint64_t slice = 0,
                          std::span<const std::string> args = {}, std::uint64_t cap = 100'000) {
        const auto perform = [&](bool native) {
            return run(image, native, slice, 1, args, cap, 32, std::uint64_t{1} << 26, std::uint64_t{1} << 32,
                false, false, false, false, false, nullptr, false, false, nvm::RunLimits{}.max_frames,
                true, nullptr, native ? &probe : nullptr);
        };
        auto trial = perform(true);
        same(perform(false), trial);
        check(trial.native && trial.native->workers_started == 2 && trial.native->workers_joined == 2 &&
              !trial.native->prepared_ready_sends, "ordinary JOIN gate leaked channel or worker ownership");
        const auto& w = probe.first;
        const auto& j = probe.joined;
        std::cout << "pending join slice=" << slice << " cap=" << cap << " args=" << args.size()
            << " previews=" << probe.previews << " sealed=" << probe.joins_sealed << " choice=" << probe.selected
            << " applied=" << probe.joins_applied << " discarded=" << probe.discarded << " woken=" << probe.joins_woken
            << " terminal=" << j.bits << " join_parks=" << trial.native->join_parks
            << " ids=" << w.sender << '/' << w.peer << " ticks=" << w.send_tick << '/' << w.selected_tick << '/' << j.wake_tick
            << " steps=" << w.send_step << '/' << w.applied_step << '/' << j.wake_step
            << " graph=" << w.site << ':' << w.block << std::endl;
        return trial;
    };
    nvm::ResidentPendingTurnProbe normal;
    const auto actual = eval(normal);
    const auto& w = normal.first;
    const auto& j = normal.joined;
    check(actual.outcome.kind == nvm::Event::Kind::Completed && actual.outcome.status == 0 &&
          actual.native->join_parks == 1 && normal.previews == 1 && normal.joins_sealed == 1 &&
          normal.selected == 1 && normal.joins_applied == 1 && normal.joins_woken == 1 && !normal.discarded &&
          j.parent == w.sender && j.child == w.peer && w.receiver == w.peer && j.scope == w.channel &&
          j.park_tick == w.send_tick && w.park_tick == w.send_tick && j.wake_tick >= w.selected_tick &&
          j.wake_step > w.applied_step && j.destination != nvr::absent && j.bits == 263 &&
          w.send_tick + 1 == w.selected_tick && w.send_step + 1 == w.applied_step &&
          actual.schedule.at(w.send_tick - 1) == w.sender && actual.schedule.at(w.selected_tick - 1) == w.peer &&
          !image.graphs.at(image.functions.at(w.site).blocks.at(w.block).graph).nodes.empty(),
          "no ordinary Joined park/next real child row/exact terminal wake and result");
    nvm::ResidentPendingTurnProbe stale;
    stale.reject_first_result = true;
    const auto rejected = eval(stale);
    check(rejected.native->join_parks == 1 && rejected.native->woken && stale.joins_sealed == 1 && stale.selected == 1 &&
          stale.rejected_results == 1 && stale.discarded == 1 && !stale.joins_applied && !stale.joins_woken,
          "stale retained Join row changed real child completion or parent wake");
    nvm::ResidentPendingTurnProbe boundary;
    // With immediate succession there is no spare step in which to issue
    // a preview and then cross the API except an allowance change; a
    // one-step final slice stops at the real park without extra work.
    const auto sliced = eval(boundary, 1);
    check(sliced.native->join_parks == 1 && !boundary.previews && !boundary.joins_applied,
          "one-step join slices ran hidden scalar work");
    nvm::ResidentPendingTurnProbe limited;
    const auto cap = eval(limited, 0, {}, w.applied_step - 1);
    check(cap.outcome.trap.kind == nvm::TrapKind::StepLimit && cap.steps == w.applied_step - 1 &&
          cap.native->join_parks == 1 && !limited.joins_applied && !limited.joins_woken,
          "prepared Join bypassed its canonical credit boundary");
    nvm::ResidentPendingTurnProbe trapped;
    const std::array<std::string, 1> overflow{"overflow"};
    const auto failed = eval(trapped, 0, overflow);
    check(failed.outcome.kind == nvm::Event::Kind::Trapped && failed.native->join_parks == 1 &&
          trapped.joins_applied == 1 && !trapped.joins_woken,
          "retained child row fabricated a completed Join after its real later trap");
    for (unsigned count : {2U, 3U, 4U}) {
        const std::vector<std::string> args(count, "ordinary");
        nvm::ResidentPendingTurnProbe refused;
        const auto normal_fallback = eval(refused, 0, args);
        check(normal_fallback.outcome.kind == nvm::Event::Kind::Completed && normal_fallback.outcome.status == 0 &&
              normal_fallback.native->join_parks == (count == 2 ? 0U : 1U) &&
              !refused.joins_sealed && !refused.joins_applied && !refused.joins_woken,
              "immediate, non-head or cancelled child was treated as an exact pending Join");
        if (count == 3) {
            const auto oracle = run(image, false, 0, 1, args);
            const auto ordinary_wait = std::ranges::find_if(oracle.events, [](const auto& row) {
                return std::get<0>(row) == nvm::TaskEvent::Kind::Park && std::get<2>(row) == 0 &&
                       std::get<4>(row) == "join of task 2";
            });
            check(ordinary_wait != oracle.events.end() && oracle.schedule.at(std::get<1>(*ordinary_wait)) == 1 &&
                  oracle.schedule == normal_fallback.schedule,
                  "non-head control did not really park for child 2 while FIFO selected child 1");
        }
    }
}

void verify_detached_turn(const nvr::Image& image) {
    using Gate = nvm::ResidentDetachedTurnProbe::Gate;
    const auto eval = [&](nvm::ResidentDetachedTurnProbe& probe, std::uint64_t slice,
                          bool hold_to_close, std::span<const std::string> args = {},
                          std::uint64_t cap = 100'000) {
        Gate gate;
        probe.gate = &gate;
        bool saw_crossing = false, saw_close = false, deadline = false;
        std::jthread controller([&] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (;;) {
                const auto flags = gate.events.load(std::memory_order_acquire);
                if ((flags & (Gate::SendPublished | Gate::WorkerHeld)) == (Gate::SendPublished | Gate::WorkerHeld) &&
                    !(flags & Gate::Release)) {
                    saw_crossing = true;
                    if (!hold_to_close) break;
                }
                if (flags & Gate::Closed) { saw_close = true; break; }
                if (std::chrono::steady_clock::now() >= end) { deadline = true; break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            gate.events.fetch_or(Gate::Release, std::memory_order_release);
            gate.events.notify_all();
        });
        const auto perform = [&](bool native) {
            return run(image, native, slice, 1, args, cap, 32, std::uint64_t{1} << 26, std::uint64_t{1} << 32,
                false, false, false, false, false, nullptr, false, false, nvm::RunLimits{}.max_frames,
                true, nullptr, nullptr, native ? &probe : nullptr);
        };
        auto actual = perform(true);
        controller.join();
        probe.gate = nullptr;
        same(perform(false), actual);
        check(!deadline && probe.closed == 1 && actual.native->workers_started == 1 &&
              actual.native->workers_joined == 1 && (!hold_to_close || saw_close),
              "detached auxiliary lane blocked the authority or did not close");
        std::cout << "detached send slice=" << slice << " cap=" << cap << " args=" << args.size()
            << " offered=" << probe.offered << " sealed=" << probe.sealed << " chosen=" << probe.chosen
            << " applied=" << probe.applied << " expired=" << probe.expired << " rejected=" << probe.rejected
            << " wrong_choice=" << probe.rejected_choices << " graph=" << probe.function << ':' << probe.block << " ticks=" << probe.send_tick << '/' << probe.selected_tick
            << " steps=" << probe.send_step << '/' << probe.applied_step
            << " held_across_send=" << saw_crossing << " hold_to_close=" << hold_to_close << std::endl;
        return std::pair{std::move(actual), saw_crossing};
    };
    nvm::ResidentDetachedTurnProbe normal;
    const auto [actual, outstanding] = eval(normal, 0, false);
    check(actual.outcome.status == 0 && actual.outcome.kind == nvm::Event::Kind::Completed && outstanding &&
          normal.offered == 1 && normal.sealed == 1 && normal.chosen == 1 && normal.applied == 1 &&
          normal.attempts == 1 && !normal.expired && actual.native->prepared_ready_sends == 1 &&
          normal.peer && normal.peer != normal.sender && normal.peer != normal.receiver &&
          normal.send_tick + 1 == normal.selected_tick && normal.send_step < normal.applied_step &&
          actual.schedule.at(normal.send_tick - 1) == normal.sender &&
          actual.schedule.at(normal.selected_tick - 1) == normal.peer &&
          actual.native->first_ready_send.receiver == normal.receiver &&
          !image.graphs.at(image.functions.at(normal.function).blocks.at(normal.block).graph).nodes.empty(),
          "no real A/R Send while B's outstanding native command could not publish, or no actual t+1 row retirement");

    nvm::ResidentDetachedTurnProbe stale;
    stale.reject_first_tenure = true;
    const auto [fallback, ignored_crossing] = eval(stale, 0, true);
    (void)ignored_crossing;
    check(fallback.outcome.status == 0 && fallback.native->prepared_ready_sends == 1 && stale.chosen == 1 &&
          stale.rejected == 1 && stale.expired == 1 && !stale.applied,
          "a stale tenure waited on or applied the saved row");
    nvm::ResidentDetachedTurnProbe wrong_choice;
    wrong_choice.reject_first_choice = true;
    const auto [other, ignored_choice_crossing] = eval(wrong_choice, 0, true);
    (void)ignored_choice_crossing;
    check(other.outcome.status == 0 && other.native->prepared_ready_sends == 1 &&
          other.schedule.at(normal.selected_tick - 1) == normal.peer &&
          wrong_choice.rejected_choices == 1 && wrong_choice.expired == 1 &&
          !wrong_choice.chosen && !wrong_choice.applied,
          "spoiled prediction changed the real next FIFO choice or used a detached result");
    nvm::ResidentDetachedTurnProbe sliced;
    const auto [after_slice, ignored_slice_crossing] = eval(sliced, normal.send_step + 1, true);
    (void)ignored_slice_crossing;
    check(after_slice.outcome.status == 0 && sliced.offered == 1 && sliced.sealed == 1 &&
          sliced.expired == 1 && !sliced.chosen && !sliced.applied && after_slice.native->prepared_ready_sends == 1,
          "bounded API slice drained or published an unrelated outstanding worker result");
    nvm::ResidentDetachedTurnProbe limited;
    const auto [cap, ignored_limit_crossing] = eval(limited, 0, true, {}, normal.applied_step - 1);
    (void)ignored_limit_crossing;
    check(cap.outcome.trap.kind == nvm::TrapKind::StepLimit && cap.steps == normal.applied_step - 1 &&
          cap.native->prepared_ready_sends == 1 && limited.sealed == 1 && limited.expired == 1 && !limited.applied,
          "canonical credit failure accepted a detached result or erased the real Send");
    const std::array<std::string, 1> overflow{"overflow"};
    nvm::ResidentDetachedTurnProbe early;
    const auto [fault, ignored_fault_crossing] = eval(early, 0, true, overflow);
    (void)ignored_fault_crossing;
    check(fault.outcome.kind == nvm::Event::Kind::Trapped && !early.offered && !early.sealed && !early.applied &&
          !fault.native->prepared_ready_sends, "earlier genuine A fault offered a row or woke R");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2) { verify_ready_send(load(argv[1])); return 0; }
        if (argc == 3 && std::string_view(argv[2]) == "--reserved-reverse") {
            verify_reserved_reverse(load(argv[1])); return 0;
        }
        if (argc == 4 && std::string_view(argv[1]) == "--tier0-frame-workspaces") {
            verify_interleaved_reference_turns(load(argv[2]), load(argv[3])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--persistent-copies") {
            verify_persistent_copy_window(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--independent-residents") {
            verify_independent_resident_pairs(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--numeric-poll-adoption") {
            verify_numeric_poll_adoption(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--pending-turn") {
            verify_pending_turn(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--pending-join") {
            verify_pending_join(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--detached-turn") {
            verify_detached_turn(load(argv[2])); return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--managed-dispatch") {
            verify_managed_dispatch(load(argv[2])); return 0;
        }
        check(argc == 16, "expected resident-scope, host, buffered channel, recursive, heap-pressure, pair, FIFO, channel pair, mixed, q1 endpoint, helper, ready send, pending turn, pending Join and managed dispatch media");
        const auto image = load(argv[1]);
        const auto pressure = load(argv[5]);
        const auto controls = load(argv[6]);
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
                          (b.native->reference_operand_blocks || b.native->opaque_projection_blocks) &&
                          !b.native->stopped_claims,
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
        verify_actual_pairs(image, controls);
        verify_numeric_poll_adoption(controls);
        const auto channels = load(argv[7]);
        verify_resident_channels(channels, unsupported);
        verify_resident_channel_pairs(load(argv[8]), unsupported);
        verify_independent_resident_pairs(load(argv[8]));
        verify_persistent_copy_window(load(argv[8]));
        verify_interleaved_reference_turns(load(argv[8]), load(argv[9]));
        const auto mixed = load(argv[9]);
        verify_mixed_capsules(mixed);
        const auto channel_pair = load(argv[8]);
        verify_reducer(mixed, channel_pair);
        verify_prepared_poll_requeue(mixed, channel_pair);
        verify_selected_q1_turn(load(argv[10]), channel_pair);
        verify_q1_cohort(mixed, load(argv[10]), channel_pair);
        verify_q2_cohort(mixed, load(argv[10]), channel_pair);
        verify_helper_bridge(load(argv[11]), channel_pair);
        verify_ready_send(load(argv[12]), &channels);
        verify_pending_turn(load(argv[13]));
        verify_detached_turn(load(argv[13]));
        verify_pending_join(load(argv[14]));
        verify_managed_dispatch(load(argv[15]));
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
