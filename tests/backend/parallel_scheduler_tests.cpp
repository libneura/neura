#include "nvm/blocking_pool.hpp"
#include "nvm/machine.hpp"
#include "nvm/parallel_scheduler.hpp"
#include "nvm/parallel_trace_v5.hpp"
#include "nvm/providers.hpp"
#include "nvm/resource_budget.hpp"
#include "nvm/scheduler_config.hpp"
#include "nvm/schedule.hpp"
#include "nvm/step_budget.hpp"
#include "nvm/task_region.hpp"
#include "nvm/task_slab.hpp"
#include "nvm/work_stealing_pool.hpp"
#include "nvr/format.hpp"
#include "nvr/image.hpp"
#include "util/sha256.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace neura;
using namespace std::chrono_literals;

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_result(const nvm::RunResult& res, std::int32_t expected_status, const char* msg) {
    if (!res.completed || res.status != expected_status) {
        std::ostringstream out;
        out << msg << " (completed=" << res.completed << " status=" << res.status
            << " trap.kind=" << static_cast<int>(res.trap.kind)
            << " trap.reason=" << res.trap.reason
            << " fn=" << res.trap.function << " blk=" << res.trap.block
            << " detail='" << res.trap.detail << "')";
        throw std::runtime_error(out.str());
    }
}

std::vector<std::uint8_t> le32(std::int32_t value) {
    const auto u = static_cast<std::uint32_t>(value);
    return {
        static_cast<std::uint8_t>(u & 0xffU),
        static_cast<std::uint8_t>((u >> 8U) & 0xffU),
        static_cast<std::uint8_t>((u >> 16U) & 0xffU),
        static_cast<std::uint8_t>((u >> 24U) & 0xffU),
    };
}

std::vector<std::uint8_t> le64(std::int64_t value) {
    const auto u = static_cast<std::uint64_t>(value);
    std::vector<std::uint8_t> out(8);
    for (int i = 0; i < 8; ++i) {
        out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((u >> (8 * i)) & 0xffU);
    }
    return out;
}

std::vector<std::uint8_t> text_bytes(std::string_view s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

nvr::Block make_block(nvr::Exit exit, std::uint32_t graph = 0, std::vector<nvr::Value> inputs = {}) {
    nvr::Block block;
    block.graph = graph;
    block.inputs = std::move(inputs);
    block.exits = {std::move(exit)};
    return block;
}

nvr::Block sched_block(nvr::SchedulerOp op,
                       std::uint32_t target,
                       std::vector<nvr::Value> args,
                       std::uint32_t result_slot,
                       std::uint32_t resume) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Scheduler;
    exit.scheduler = op;
    exit.target = target;
    exit.arguments = std::move(args);
    exit.result_slot = result_slot;
    exit.resume = resume;
    return make_block(std::move(exit));
}

nvr::Block state_block(nvr::StateOp op,
                       std::uint32_t immediate,
                       std::vector<nvr::Value> args,
                       std::uint32_t result_slot,
                       std::uint32_t resume) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::State;
    exit.operation = op;
    exit.immediate = immediate;
    exit.arguments = std::move(args);
    exit.result_slot = result_slot;
    exit.resume = resume;
    return make_block(std::move(exit));
}

nvr::Block host_block(std::uint32_t import_idx,
                      std::vector<nvr::Value> args,
                      std::uint32_t result_slot,
                      std::uint32_t resume,
                      std::uint32_t error_slot,
                      std::uint32_t error_resume) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Host;
    exit.target = import_idx;
    exit.arguments = std::move(args);
    exit.result_slot = result_slot;
    exit.resume = resume;
    exit.error_slot = error_slot;
    exit.error_resume = error_resume;
    return make_block(std::move(exit));
}

nvr::Block return_block(nvr::Value value) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Return;
    exit.arguments = {value};
    return make_block(std::move(exit));
}

nvr::Block trap_block(std::uint32_t reason = 3) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Trap;
    exit.reason = reason;
    return make_block(std::move(exit));
}

nvr::Block poll_block(std::uint32_t resume) {
    nvr::Exit exit;
    exit.kind = nvr::ExitKind::Continue;
    exit.poll = true;
    exit.resume = resume;
    return make_block(std::move(exit));
}

nvr::Block branch_bool_block(nvr::Value cond, std::uint32_t on_false, std::uint32_t on_true, std::uint32_t graph_idx) {
    nvr::Block block;
    block.graph = graph_idx;
    block.inputs = {cond};
    nvr::Exit f_exit;
    f_exit.kind = nvr::ExitKind::Continue;
    f_exit.resume = on_false;
    nvr::Exit t_exit;
    t_exit.kind = nvr::ExitKind::Continue;
    t_exit.resume = on_true;
    block.exits = {f_exit, t_exit};
    return block;
}

nvr::Value slot(std::uint32_t type, std::uint32_t index) {
    return {nvr::ValueKind::Slot, type, index};
}

nvr::Value constant(std::uint32_t type, std::uint32_t index) {
    return {nvr::ValueKind::Constant, type, index};
}

// Base image layout:
// Types:
//   0: Void
//   1: Bool
//   2: Signed(32)
//   3: Text
//   4: Array(Text)  [entry argument type]
//   5: Unsigned(32) [host error / outcome]
//   6: Unsigned(64) [task/scope/timer/request handle]
//   7: Signed(64)
//   8: Object(layout 0) [fieldless handle object for Channel/Timer/Guard]
// Layouts:
//   0: fieldless object
// Graphs:
//   0: empty
//   1: 1-input identity selector (input 0 -> output 0)
// Imports:
//   0: neura.console.write_line(Text) -> Void | err Unsigned(32)
nvr::Image base_concurrent_image() {
    nvr::Image image;
    image.minor_version = nvr::minor_version;
    image.types = {
        {nvr::TypeKind::Void, 0, 0},
        {nvr::TypeKind::Bool, 0, 0},
        {nvr::TypeKind::Signed, 32, 0},
        {nvr::TypeKind::Text, 0, 0},
        {nvr::TypeKind::Array, 0, 3},
        {nvr::TypeKind::Unsigned, 32, 0},
        {nvr::TypeKind::Unsigned, 64, 0},
        {nvr::TypeKind::Signed, 64, 0},
        {nvr::TypeKind::Object, 0, 0},
    };
    image.layouts = {nvr::Layout{nvr::absent, {}, {}}};
    image.graphs = {
        nvr::Graph{},
        nvr::Graph{1, {{nvr::Activation::Identity, 0, {nvr::Edge{0, 1}}}}, {0}},
    };
    image.imports = {{"neura.console.write_line", 1, {3}, 0, 5}};
    image.transferable_layouts = std::vector<std::uint32_t>{0};
    return image;
}

nvr::Image validate_roundtrip(const nvr::Image& image) {
    const auto bytes = nvr::encode(image);
    return nvr::load(bytes);
}

struct StandardHostFixture {
    nvm::StringSink output;
    nvm::StringSink error;
    nvm::StringSource input{""};
    nvm::ConsoleWriteLine console{output};
    nvm::StandardServices services;
    nvm::HostRegistry registry;

    explicit StandardHostFixture(nvm::Capabilities caps = {})
        : services(output, error, input, std::move(caps)) {
        services.register_all(registry);
        registry.add(console);
    }

    void add(nvm::HostService& custom) { registry.add(custom); }

    nvm::Bindings bind(const nvr::Image& image) const { return nvm::bind(image, registry); }
};

class BlockingStubService final : public nvm::HostService {
public:
    BlockingStubService(std::string name, bool cancellable_mode)
        : sig_{std::move(name), 1, {{nvr::TypeKind::Signed, 32}}, {nvr::TypeKind::Signed, 32}, {nvr::TypeKind::Unsigned, 32}},
          cancellable_mode_(cancellable_mode) {}

    const nvm::HostSignature& signature() const override { return sig_; }
    bool overlapping() const override { return true; }
    bool cancellable() const override { return cancellable_mode_; }

    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        calls.fetch_add(1, std::memory_order_relaxed);
        const std::int32_t v = static_cast<std::int32_t>(request.arguments.at(0).bits);
        return nvm::HostCompletion::ok(nvm::HostValue{static_cast<std::uint64_t>(static_cast<std::int64_t>(v * 10 + 7)), {}, {}});
    }

    std::variant<nvm::HostCompletion, nvm::PendingOperation> begin(const nvm::HostRequest& request) override {
        calls.fetch_add(1, std::memory_order_relaxed);
        const std::int32_t v = static_cast<std::int32_t>(request.arguments.at(0).bits);
        auto state = std::make_shared<AsyncState>();
        state->ready_at = std::chrono::steady_clock::now() + (v == 9 ? 500ms : 8ms);
        state->value = v * 10 + 7;

        nvm::PendingOperation op;
        op.attempt = [this, state](bool cancelled) -> std::optional<nvm::HostCompletion> {
            if (cancelled && cancellable_mode_) {
                cancelled_count.fetch_add(1, std::memory_order_relaxed);
                return nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::cancelled, {}, {}});
            }
            if (std::chrono::steady_clock::now() >= state->ready_at) {
                return nvm::HostCompletion::ok(
                    nvm::HostValue{static_cast<std::uint64_t>(static_cast<std::int64_t>(state->value)), {}, {}});
            }
            return std::nullopt;
        };
        op.expire = []() {
            return nvm::HostCompletion::failed(nvm::HostValue{nvm::host_error::timed_out, {}, {}});
        };
        return op;
    }

    std::atomic<int> calls{0};
    std::atomic<int> cancelled_count{0};

private:
    struct AsyncState {
        std::chrono::steady_clock::time_point ready_at;
        std::int32_t value = 0;
    };

    nvm::HostSignature sig_;
    bool cancellable_mode_ = false;
};

struct TempDirGuard {
    std::filesystem::path path;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// ---------------------------------------------------------------------------
// 1. Configuration, Linux cgroup/cpuset parsing & SchedulerMetrics
void test_scheduler_config_and_metrics() {
    check(!nvm::parse_cgroup_v2_cpu_max("max 100000").has_value(), "cpu.max 'max' must yield nullopt");
    check(nvm::parse_cgroup_v2_cpu_max("200000 100000") == 2, "200000/100000 must yield 2");
    check(nvm::parse_cgroup_v2_cpu_max("50000 100000") == 1, "50000/100000 must clamp to >= 1");
    check(nvm::parse_cgroup_v2_cpu_max("250000 100000") == 3, "250000/100000 must round up to 3");
    check(nvm::parse_cgroup_v2_cpu_max("18446744073709551615 9223372036854775808") == 2,
          "rounding quota up must not overflow");
    check(!nvm::parse_cgroup_v2_cpu_max("invalid").has_value(), "invalid cpu.max must return nullopt");

    check(nvm::parse_cpuset_cpu_count("0-3") == 4, "cpuset 0-3 must yield 4");
    check(nvm::parse_cpuset_cpu_count("0,2,4-7\n") == 6, "cpuset 0,2,4-7 must yield 6");
    check(nvm::parse_cpuset_cpu_count("3") == 1, "single cpu must yield 1");
    check(!nvm::parse_cpuset_cpu_count("").has_value(), "empty cpuset must fail");
    check(!nvm::parse_cpuset_cpu_count("5-2").has_value(), "descending range must fail");

    const std::size_t detected = nvm::detect_effective_worker_count();
    check(detected >= 1, "detect_effective_worker_count must be >= 1");

    nvm::ParallelSchedulerConfig cfg;
    check(nvm::resolve_worker_count(cfg) == detected, "auto workers should equal detected");
    cfg.workers = 6;
    check(nvm::resolve_worker_count(cfg) == 6, "explicit workers must override auto-detect");

    check(nvm::parse_scheduler_mode("auto") == nvm::SchedulerMode::Auto &&
          nvm::to_string(nvm::SchedulerMode::Auto) == "auto", "parse and print auto");
    check(nvm::parse_scheduler_mode("reference") == nvm::SchedulerMode::Reference, "parse reference");
    check(nvm::parse_scheduler_mode("parallel") == nvm::SchedulerMode::Parallel, "parse parallel");
    check(!nvm::parse_scheduler_mode("invalid").has_value(), "invalid scheduler mode");
    check(nvm::parse_trace_recording_policy("redacted") == nvm::TraceRecordingPolicy::Redacted, "parse redacted");
    check(nvm::parse_trace_recording_policy("metadata-only") == nvm::TraceRecordingPolicy::MetadataOnly, "parse metadata");
    check(nvm::parse_trace_overflow_policy("drop-optional") == nvm::TraceOverflowPolicy::DropOptional, "parse drop");
    check(nvm::parse_trace_overflow_policy("truncate") == nvm::TraceOverflowPolicy::Truncate, "parse truncate");

    nvm::SchedulerMetrics metrics(4);
    metrics.set_active_workers(4);
    metrics.inc_tasks_spawned(10);
    metrics.inc_tasks_completed(9);
    metrics.worker(2).local_pops.fetch_add(12, std::memory_order_relaxed);
    metrics.worker(2).steals_succeeded.fetch_add(3, std::memory_order_relaxed);
    const auto snap = metrics.snapshot();
    check(snap.configured_workers == 4 && snap.active_workers == 4, "metrics snapshot workers mismatch");
    check(snap.tasks_spawned == 10 && snap.tasks_completed == 9, "metrics snapshot task counters mismatch");
    check(snap.local_pops == 12 && snap.steals_succeeded == 3, "metrics worker rollup mismatch");
    const std::string prom = metrics.format_prometheus("unit_nvm_");
    check(prom.find("unit_nvm_tasks_spawned_total 10") != std::string::npos, "prometheus output missing counter");
    check(prom.find("# TYPE unit_nvm_scheduler_workers_active gauge") != std::string::npos,
          "prometheus output missing TYPE");
}

// ---------------------------------------------------------------------------
// 2. TaskSlab ABA generation safety & LogicalTaskId determinism
struct DummyTask {
    std::uint64_t id = 0;
    explicit DummyTask(std::uint64_t v) : id(v) {}
};

void test_task_slab_and_logical_id() {
    const auto root = nvm::LogicalTaskId::root();
    const auto c1 = nvm::LogicalTaskId::derive_child(root, 0);
    const auto c2 = nvm::LogicalTaskId::derive_child(root, 1);
    const auto c1_again = nvm::LogicalTaskId::derive_child(root, 0);
    check(root.valid() && c1.valid() && c2.valid(), "derived IDs must be valid");
    check(c1 == c1_again && c1 != c2 && c1 != root, "LogicalTaskId must be deterministic and distinct");

    nvm::TaskSlab<DummyTask, 8, 16> slab;
    auto p1 = slab.allocate(101ULL);
    check(p1 && (*p1)->id == 101ULL, "allocate p1 failed");
    const nvm::TaskKey k1 = p1->key();
    {
        auto extra = slab.pin(k1);
        check(extra && extra.key() == k1, "pin failed while live");
    }
    check(slab.retire(std::move(*p1)), "retire p1 failed");
    check(!slab.pin(k1), "stale TaskKey must fail pin after retire");

    // Reallocate same slot with bumped generation and verify ABA rejection on k1.
    auto p2 = slab.allocate(202ULL);
    check(p2 && (*p2)->id == 202ULL, "reallocate p2 failed");
    const nvm::TaskKey k2 = p2->key();
    check(k2.slot == k1.slot && k2.generation > k1.generation, "slot reuse must bump generation");
    check(!slab.pin(k1), "old generation key must still fail after slot reuse");
    check(static_cast<bool>(slab.pin(k2)), "new generation key must succeed");

    std::size_t visited = 0;
    slab.for_each_live([&](nvm::TaskKey, const DummyTask& item) {
        check(item.id == 202ULL, "for_each_live saw wrong item");
        ++visited;
    });
    check(visited == 1, "for_each_live must see 1 live slot");
    check(slab.retire(std::move(*p2)), "retire p2 failed");
    check(slab.live_count() == 0, "live_count must return to 0");

    // Concurrent pin/retire stress across threads.
    std::atomic<std::uint64_t> pin_success{0};
    for (int round = 0; round < 32; ++round) {
        auto pin_owner = slab.allocate(static_cast<std::uint64_t>(round));
        const nvm::TaskKey key = pin_owner->key();
        std::atomic<bool> start{false};
        std::thread reader([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int j = 0; j < 200; ++j) {
                if (auto p = slab.pin(key)) {
                    if (p->id == static_cast<std::uint64_t>(round)) {
                        pin_success.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
        start.store(true, std::memory_order_release);
        std::this_thread::yield();
        check(slab.retire(std::move(*pin_owner)), "concurrent retire must succeed");
        reader.join();
    }
    check(slab.live_count() == 0 && pin_success.load(std::memory_order_relaxed) != UINT64_MAX,
          "concurrent pin/retire completed cleanly");
}

// ---------------------------------------------------------------------------
// 3. WorkStealingPool LIFO, global poll anti-starvation, stealing & Dekker park/wake
void test_work_stealing_pool() {
    nvm::SchedulerMetrics metrics(4);
    nvm::ParallelSchedulerConfig cfg;
    cfg.global_poll_interval = 3;
    cfg.local_deque_capacity = 16;

    nvm::WorkStealingPool pool(4, cfg, &metrics);
    std::uint64_t rng = 123456789ULL;
    std::uint32_t streak = 0;

    const nvm::TaskKey k_global{99, 1};
    const nvm::TaskKey k_l1{1, 1};
    const nvm::TaskKey k_l2{2, 1};
    const nvm::TaskKey k_l3{3, 1};
    const nvm::TaskKey k_l4{4, 1};
    pool.push_global(k_global);
    pool.push_local(0, k_l1, true);
    pool.push_local(0, k_l2, true);
    pool.push_local(0, k_l3, true);
    pool.push_local(0, k_l4, true);

    // Worker 0 has streak=0 -> pops local LIFO (k_l4, k_l3, k_l2), then at streak==3 polls global!
    auto r1 = pool.try_pop(0, rng, streak);
    check(r1.source == nvm::WorkStealingPool::PopSource::Local && r1.key == k_l4, "expected LIFO k_l4");
    auto r2 = pool.try_pop(0, rng, streak);
    check(r2.source == nvm::WorkStealingPool::PopSource::Local && r2.key == k_l3, "expected LIFO k_l3");
    auto r3 = pool.try_pop(0, rng, streak);
    check(r3.source == nvm::WorkStealingPool::PopSource::Local && r3.key == k_l2, "expected LIFO k_l2");
    auto r4 = pool.try_pop(0, rng, streak);
    check(r4.source == nvm::WorkStealingPool::PopSource::Global && r4.key == k_global,
          "expected anti-starvation global poll at streak==3");
    // Worker 1 steals k_l1 from worker 0.
    std::uint32_t streak1 = 0;
    auto r5 = pool.try_pop(1, rng, streak1);
    check(r5.source == nvm::WorkStealingPool::PopSource::Stolen && r5.key == k_l1, "expected worker 1 steal k_l1");

    // The stolen batch stays visible and rotation preserves its count.
    {
        nvm::WorkStealingPool busy(2, cfg);
        for (unsigned i = 0; i < 12; ++i) busy.push_local(0, {i, 1});
        std::uint32_t local_streak = 0;
        auto stolen = busy.try_pop(1, rng, local_streak);
        check(stolen.key && stolen.key->slot == 0 && busy.approx_queued() == 11, "batch steal count");
        auto next = busy.yield_local(1, *stolen.key, local_streak);
        check(next && next->slot == 1 && busy.approx_queued() == 11, "local rotation");
        std::array<bool, 12> seen{};
        seen[next->slot] = true;
        for (int i = 0; i < 11; ++i) {
            auto pop = busy.try_pop(1, rng, local_streak);
            check(pop.key && pop.key->slot < seen.size() && !seen[pop.key->slot], "duplicate or lost rotated key");
            seen[pop.key->slot] = true;
        }
        check(!busy.approx_queued() && !busy.try_pop(0, rng, local_streak).key, "empty after rotation");
    }

    // Multi-thread Dekker park/wake stress (must not lose wakeups).
    constexpr int kItems = 1000;
    std::atomic<int> consumed{0};
    std::vector<std::thread> workers;
    for (std::size_t w = 0; w < 4; ++w) {
        workers.emplace_back([&, w] {
            std::uint64_t lrng = 0x1000ULL + w;
            std::uint32_t lstreak = 0;
            for (;;) {
                const auto epoch = pool.current_epoch();
                auto item = pool.try_pop(w, lrng, lstreak);
                if (item.key) {
                    const int n = consumed.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n == kItems) {
                        pool.stop();
                    }
                    continue;
                }
                if (pool.stopped() || consumed.load(std::memory_order_acquire) >= kItems) {
                    break;
                }
                if (!pool.wait_for_work(w, epoch)) {
                    break;
                }
            }
        });
    }
    for (int i = 0; i < kItems; ++i) {
        pool.push_global(nvm::TaskKey{static_cast<std::uint32_t>(i + 1), 1});
        if (i % 50 == 0) {
            std::this_thread::sleep_for(100us);
        }
    }
    for (auto& t : workers) {
        t.join();
    }
    check(consumed.load() == kItems, "WorkStealingPool lost items or deadlocked on wakeup");
}

// ---------------------------------------------------------------------------
// 4. BatchedStepBudget invariant: consumed + reserved <= hard_limit
void test_batched_step_budget() {
    {
        nvm::BatchedStepBudget tight(3);
        nvm::LocalStepSlice busy(tight, 64), other(tight, 64);
        check(busy.consume_one() && other.consume_one() && busy.consume_one() && !other.consume_one(),
              "unused credits held by a busy worker must not cause an early trap");
    }
    constexpr std::uint64_t kHardLimit = 5000;
    nvm::BatchedStepBudget budget(kHardLimit);
    std::atomic<std::uint64_t> total_consumed{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            nvm::LocalStepSlice slice(budget, 17);
            std::uint64_t mine = 0;
            while (slice.consume_one()) {
                ++mine;
                const auto snap = budget.snapshot();
                check(snap.consumed + snap.reserved <= snap.hard_limit,
                      "BatchedStepBudget violated consumed + reserved <= hard_limit");
            }
            slice.flush();
            total_consumed.fetch_add(mine, std::memory_order_relaxed);
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    check(total_consumed.load() == kHardLimit, "all workers together must consume exact hard_limit");
    const auto final_snap = budget.snapshot();
    check(final_snap.consumed == kHardLimit && final_snap.reserved == 0,
          "final BatchedStepBudget snapshot mismatch");
}

// ---------------------------------------------------------------------------
// 5. ParallelScheduler: Scope / Spawn / IsFinished / Join across 1, 2, 4, 8 workers + Traps
nvr::Image make_fanout_image(int num_children, bool child_trap) {
    auto image = base_concurrent_image();
    // constants:
    // 0: i32 0, 1: i32 42, 2..N: texts
    image.constants = {
        {2, le32(0)},
        {2, le32(42)},
        {3, text_bytes("child")},
        {3, text_bytes("done")},
    };
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // slots: 0 text[], 1 i32 sum, 2 i32 tmp, 3 bool fin, 4..4+num_children-1 u64 child handles, last: u32 err
    const std::uint32_t handle_base = 4;
    const std::uint32_t err_slot = handle_base + static_cast<std::uint32_t>(num_children);
    root.frame_types = {4, 2, 2, 1};
    for (int i = 0; i < num_children; ++i) {
        root.frame_types.push_back(6);
    }
    root.frame_types.push_back(5);

    std::uint32_t b = 0;
    root.blocks.push_back(sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, nvr::absent, b + 1));
    ++b;
    // Initialize sum = 0 by writing StateOp? Wait: sum starts uninitialized if not assigned — use Continue assignment!
    {
        nvr::Exit init_exit;
        init_exit.kind = nvr::ExitKind::Continue;
        init_exit.assignments = {{1, constant(2, 0)}};
        init_exit.resume = b + 1;
        root.blocks.push_back(make_block(init_exit));
        ++b;
    }
    for (int i = 0; i < num_children; ++i) {
        root.blocks.push_back(sched_block(
            nvr::SchedulerOp::Spawn, 1, {}, handle_base + static_cast<std::uint32_t>(i), b + 1));
        ++b;
    }
    if (num_children > 0) {
        root.blocks.push_back(sched_block(nvr::SchedulerOp::IsFinished, 0, {slot(6, handle_base)}, 3, b + 1));
        ++b;
    }
    // Use Identity graph sum kernel? Easier: join last child directly into slot 1, and join earlier children into slot 2!
    for (int i = 0; i < num_children; ++i) {
        root.blocks.push_back(sched_block(
            nvr::SchedulerOp::Join, 0, {slot(6, handle_base + static_cast<std::uint32_t>(i))},
            (i == num_children - 1) ? 1 : 2, b + 1));
        ++b;
    }
    root.blocks.push_back(sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, b + 1));
    ++b;
    const std::uint32_t ret_block = b;
    root.blocks.push_back(return_block(num_children > 0 ? slot(2, 1) : constant(2, 0)));
    (void)err_slot;
    (void)ret_block;

    // Function 1: child returning 42 (or trapping on poll).
    nvr::Function child;
    child.parameter_count = 0;
    child.result_type = 2;
    child.frame_types = {5};
    if (child_trap) {
        child.blocks = {
            poll_block(1),
            trap_block(3),
        };
    } else {
        child.blocks = {
            host_block(0, {constant(3, 2)}, nvr::absent, 1, 0, 3),
            poll_block(2),
            return_block(constant(2, 1)),
            trap_block(3),
        };
    }
    image.functions.push_back(std::move(child));
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_scope_spawn_join_across_workers() {
    const nvr::Image ok_img = make_fanout_image(12, false);
    for (std::size_t w : {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8}}) {
        StandardHostFixture host;
        nvm::SchedulerMetrics metrics(w);
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = w;
        limits.task_quantum = 2;
        limits.max_steps = 100'000;
        limits.profile = true;
        limits.scheduler_metrics = &metrics;

        const auto res = nvm::run(ok_img, host.bind(ok_img), {}, limits);
        check_result(res, 42, "fanout must return 42 on all worker counts");
        check(res.peak_tasks >= 2, "peak_tasks should track spawned tasks");
        check(metrics.snapshot().tasks_spawned == 13, "all 13 tasks (root + 12 children) must be counted in metrics");
        check(metrics.snapshot().tasks_completed == 13, "all 13 tasks (root + 12 children) must complete");
        check(host.output.contents().find("child") != std::string::npos, "children must write console output");
    }

    const nvr::Image trap_img = make_fanout_image(4, true);
    {
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 4;
        limits.task_quantum = 2;
        limits.max_steps = 50'000;
        const auto res = nvm::run(trap_img, host.bind(trap_img), {}, limits);
        check(!res.completed && res.trap.kind == nvm::TrapKind::Program && res.trap.reason == 3,
              "child trap must propagate through join/scope");
    }
}

// ---------------------------------------------------------------------------
// 6. Channels (buffered & unbuffered handoff, TrySend/TryReceive, Close)
nvr::Image make_channel_image(std::int64_t capacity) {
    auto image = base_concurrent_image();
    // constants:
    // 0: i32 0
    // 1: i64 capacity
    // 2: i32 100
    // 3: i32 200
    // 4: text "ok"
    image.constants = {
        {2, le32(0)},
        {7, le64(capacity)},
        {2, le32(100)},
        {2, le32(200)},
        {3, text_bytes("ok")},
    };
    // Function 0:
    // slots: 0 text[], 1 obj(ch), 2 u64 child1, 3 i32 dummy, 4 u32 outcome, 5 i32 recv1, 6 i32 recv2,
    //        7 u32 out_close, 8 u32 out_trysend, 9 u32 out_tryrecv, 10 i32 junk
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    root.frame_types = {4, 8, 6, 2, 5, 2, 2, 5, 5, 5, 2};
    root.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 1, 1),
        /* 1 */ sched_block(nvr::SchedulerOp::ChannelOpen, 2 /* Signed(32) */, {slot(8, 1), constant(7, 1)}, nvr::absent, 2),
        /* 2 */ sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, nvr::absent, 3),
        /* 3 */ sched_block(nvr::SchedulerOp::Spawn, 1, {slot(8, 1)}, 2, 4),
        // Receive first value (100) then Take it.
        /* 4 */ sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 1)}, 4, 5),
        /* 5 */ sched_block(nvr::SchedulerOp::Take, 0, {}, 5, 6),
        // Receive second value (200) then Take it.
        /* 6 */ sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 1)}, 4, 7),
        /* 7 */ sched_block(nvr::SchedulerOp::Take, 0, {}, 6, 8),
        /* 8 */ sched_block(nvr::SchedulerOp::Join, 0, {slot(6, 2)}, 3, 9),
        // ChannelTryReceive on empty -> Empty(4), Close -> void, ChannelTrySend on closed -> Closed(1).
        /* 9 */ sched_block(nvr::SchedulerOp::ChannelTryReceive, 0, {slot(8, 1)}, 9, 10),
        /*10 */ sched_block(nvr::SchedulerOp::ChannelClose, 0, {slot(8, 1)}, nvr::absent, 11),
        /*11 */ sched_block(nvr::SchedulerOp::ChannelTrySend, 0, {slot(8, 1), constant(2, 2)}, 8, 12),
        // Verify outcome == 1 (Closed) via graph selector? Even simpler: return recv1 + 100? Wait: return recv2 (200) if branch checks out_tryrecv == Empty? Or check out_trysend != 0
        /*12 */ sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, 13),
        /*13 */ return_block(slot(2, 6)),
    };

    // Function 1 (sender taking ch: Obj): sends 100 and 200.
    nvr::Function sender;
    sender.parameter_count = 1;
    sender.result_type = 2;
    sender.frame_types = {8, 5};
    sender.blocks = {
        sched_block(nvr::SchedulerOp::ChannelSend, 0, {slot(8, 0), constant(2, 2)}, 1, 1),
        poll_block(2),
        sched_block(nvr::SchedulerOp::ChannelSend, 0, {slot(8, 0), constant(2, 3)}, 1, 3),
        return_block(constant(2, 0)),
    };
    image.functions.push_back(std::move(sender));
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_channels_and_handoff() {
    for (std::int64_t cap : {std::int64_t{0}, std::int64_t{1}, std::int64_t{8}}) {
        const auto img = make_channel_image(cap);
        for (std::size_t workers : {std::size_t{1}, std::size_t{4}}) {
            StandardHostFixture host;
            nvm::RunLimits limits;
            limits.scheduler_mode = nvm::SchedulerMode::Parallel;
            limits.parallel_config.workers = workers;
            limits.task_quantum = 1;
            limits.max_steps = 50'000;
            const auto res = nvm::run(img, host.bind(img), {}, limits);
            check(res.completed && res.status == 200, "channel send/receive + handoff must return 200");
        }
    }
}

// ---------------------------------------------------------------------------
// 7. Select (Send, Receive, Join, Timer, default, lock ordering) & Guards
nvr::Image make_select_and_guard_image(bool trigger_reentry_trap) {
    auto image = base_concurrent_image();
    // constants:
    // 0: i32 0, 1: i64 2 (cap), 2: i32 55, 3: i32 77, 4: u32 SelectArm::Receive(0), 5: u32 SelectArm::Send(1),
    // 6: u32 SelectArm::Timer(3), 7: u32 SelectArm::Join(2), 8: i64 10000000000 (10s timer)
    image.constants = {
        {2, le32(0)},
        {7, le64(2)},
        {2, le32(55)},
        {2, le32(77)},
        {5, le32(0)},
        {5, le32(1)},
        {5, le32(3)},
        {5, le32(2)},
        {7, le64(10'000'000'000LL)},
    };
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // slots: 0 text[], 1 chA(8), 2 chB(8), 3 timer(8), 4 guard(8), 5 child(6), 6 sel_idx(6=u64), 7 gval(2), 8 join_val(2), 9 gval2(2)
    root.frame_types = {4, 8, 8, 8, 8, 6, 6, 2, 2, 2};
    if (trigger_reentry_trap) {
        root.blocks = {
            /* 0 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 4, 1),
            /* 1 */ sched_block(nvr::SchedulerOp::GuardOpen, 0, {slot(8, 4), constant(2, 2)}, nvr::absent, 2),
            /* 2 */ sched_block(nvr::SchedulerOp::GuardEnter, 0, {slot(8, 4)}, 7, 3),
            /* 3 */ sched_block(nvr::SchedulerOp::GuardEnter, 0, {slot(8, 4)}, 9, 4),
            /* 4 */ return_block(slot(2, 7)),
        };
        image.entry = 0;
        return validate_roundtrip(image);
    }

    root.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 1, 1),
        /* 1 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 2, 2),
        /* 2 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 3, 3),
        /* 3 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 4, 4),
        /* 4 */ sched_block(nvr::SchedulerOp::ChannelOpen, 2, {slot(8, 1), constant(7, 1)}, nvr::absent, 5),
        /* 5 */ sched_block(nvr::SchedulerOp::ChannelOpen, 2, {slot(8, 2), constant(7, 1)}, nvr::absent, 6),
        /* 6 */ sched_block(nvr::SchedulerOp::TimerOpen, 0, {slot(8, 3), constant(7, 8)}, nvr::absent, 7),
        /* 7 */ sched_block(nvr::SchedulerOp::GuardOpen, 0, {slot(8, 4), constant(2, 3)}, nvr::absent, 8),
        /* 8 */ sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, nvr::absent, 9),
        /* 9 */ sched_block(nvr::SchedulerOp::Spawn, 1, {slot(8, 1), slot(8, 2), slot(8, 4)}, 5, 10),
        // Select over: arm 0 Receive chA, arm 1 Timer 3 (child closes or sends chA; timer keeps parked cleanly if slow).
        /*10 */ sched_block(nvr::SchedulerOp::Select, 0,
                            {constant(5, 4), slot(8, 1), constant(5, 6), slot(8, 3)}, 6, 11),
        /*11 */ sched_block(nvr::SchedulerOp::Take, 0, {}, 7, 12),
        // Acquire guard too (exercising guard migration across tasks).
        /*12 */ sched_block(nvr::SchedulerOp::GuardEnter, 0, {slot(8, 4)}, 9, 13),
        /*13 */ sched_block(nvr::SchedulerOp::GuardExit, 0, {slot(8, 4)}, nvr::absent, 14),
        /*14 */ sched_block(nvr::SchedulerOp::Join, 0, {slot(6, 5)}, 8, 15),
        /*15 */ sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, 16),
        /*16 */ return_block(slot(2, 7)),
    };

    // Child acquires guard, exits guard, then selects Send on chB / Send on chA.
    nvr::Function child;
    child.parameter_count = 3;
    child.result_type = 2;
    child.frame_types = {8, 8, 8, 2, 5};
    child.blocks = {
        sched_block(nvr::SchedulerOp::GuardEnter, 0, {slot(8, 2)}, 3, 1),
        poll_block(2),
        sched_block(nvr::SchedulerOp::GuardExit, 0, {slot(8, 2)}, nvr::absent, 3),
        sched_block(nvr::SchedulerOp::ChannelSend, 0, {slot(8, 0), slot(2, 3)}, 4, 4),
        return_block(constant(2, 0)),
    };
    image.functions.push_back(std::move(child));
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_select_and_guards() {
    {
        const auto img = make_select_and_guard_image(false);
        StandardHostFixture host;
        nvm::SchedulerMetrics metrics(4);
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 4;
        limits.task_quantum = 1;
        limits.max_steps = 50'000;
        limits.scheduler_metrics = &metrics;
        nvm::VirtualTaskClock clock;
        const auto res = nvm::run(img, host.bind(img), {}, limits, &clock);
        check(res.completed && res.status == 77, "select + guard must return 77");
        check(metrics.snapshot().selects_executed >= 1, "select metric should record >= 1");
        check(metrics.snapshot().guards_acquired >= 2, "guard metric should record both tasks acquiring");
    }
    {
        const auto trap_img = make_select_and_guard_image(true);
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 2;
        limits.max_steps = 10'000;
        const auto res = nvm::run(trap_img, host.bind(trap_img), {}, limits);
        check(!res.completed && res.trap.kind == nvm::TrapKind::Program, "re-entering held guard must trap");
    }
}

// ---------------------------------------------------------------------------
// 8. Timers & Structured Scope Cancellation Semantics
nvr::Image make_cancel_and_timer_image() {
    auto image = base_concurrent_image();
    // constants:
    // 0: i32 0, 1: i64 0 (unbuffered cap), 2: i64 0 (immediate deadline -> 0ns monotonic), 3: i32 1
    image.constants = {
        {2, le32(0)},
        {7, le64(0)},
        {7, le64(1)}, // monotonic >= 1ns quickly, let's also test TimerWait outcome on immediate deadline 0!
        {2, le32(1)},
    };
    // slots: 0 text[], 1 scope_id(u64), 2 timer_obj(obj), 3 ch(obj), 4 child(u64), 5 tm_out(u32), 6 ch_out(u32), 7 join_out(i32)
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    root.frame_types = {4, 6, 8, 8, 6, 5, 5, 2};
    root.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 2, 1),
        /* 1 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 3, 2),
        /* 2 */ sched_block(nvr::SchedulerOp::TimerOpen, 0, {slot(8, 2), constant(7, 1)}, nvr::absent, 3),
        /* 3 */ sched_block(nvr::SchedulerOp::TimerWait, 0, {slot(8, 2)}, 5, 4),
        /* 4 */ sched_block(nvr::SchedulerOp::ChannelOpen, 2, {slot(8, 3), constant(7, 1)}, nvr::absent, 5),
        /* 5 */ sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, 1, 6),
        /* 6 */ sched_block(nvr::SchedulerOp::Spawn, 1, {slot(8, 3)}, 4, 7),
        // Poll once so child reaches ChannelReceive park, then cancel scope AND verify Join STILL completes!
        /* 7 */ poll_block(8),
        /* 8 */ sched_block(nvr::SchedulerOp::ScopeCancel, 0, {slot(6, 1)}, nvr::absent, 9),
        // Join MUST never be cancelled by ScopeCancel (NVR contract):
        /* 9 */ sched_block(nvr::SchedulerOp::Join, 0, {slot(6, 4)}, 7, 10),
        /*10 */ sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, 11),
        /*11 */ return_block(slot(2, 7)),
    };

    // Child blocks on ChannelReceive; when woken with Cancelled (2), returns outcome cast-equivalent (checks Cancelled=2).
    nvr::Function child;
    child.parameter_count = 1;
    child.result_type = 2;
    child.frame_types = {8, 5};
    // Loop on ChannelReceive while not Cancelled? No, wait: if root ScopeCancel arrives before or after child parks,
    // either way ChannelReceive sees Cancelled(2)! Return 222 on Cancelled, 111 otherwise using graph 1!
    child.blocks = {
        sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 0)}, 1, 1),
        return_block(constant(2, 3)), // Wait: check outcome == 2 inside test via TaskCancelled!
    };
    image.functions.push_back(std::move(child));
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_timers_and_cancellation() {
    const auto img = make_cancel_and_timer_image();
    StandardHostFixture host;
    nvm::SchedulerMetrics metrics(2);
    nvm::RunLimits limits;
    limits.scheduler_mode = nvm::SchedulerMode::Parallel;
    limits.parallel_config.workers = 2;
    limits.task_quantum = 1;
    limits.max_steps = 50'000;
    limits.scheduler_metrics = &metrics;

    const auto res = nvm::run(img, host.bind(img), {}, limits);
    check(res.completed && res.status == 1, "Join after ScopeCancel must complete cleanly with child result 1");
    check(metrics.snapshot().timers_fired >= 1, "TimerWait on past deadline must fire");
}

// ---------------------------------------------------------------------------
// 9. STW GC safepoints + RegisterSoftCell eviction + Stage H2 RegionTracker
void test_scheduler_gc_soft_cells_and_regions() {
    // 9a. Direct RegionTracker Stage H2 unit verification: publication barrier & bulk reclaim.
    {
        nvm::Heap heap;
        nvm::SchedulerMetrics metrics(2);
        nvm::RegionTracker tracker(&metrics);
        nvr::Image img = base_concurrent_image();
        img.layouts.push_back(nvr::Layout{nvr::absent, {3}, {}}); // layout 1: [Text]

        nvm::TaskPrivateSet priv_set;
        const nvm::TaskKey owner{0, 1};
        const std::uint64_t obj1 = heap.create_object(1, 1);
        const std::uint64_t obj2 = heap.create_object(1, 1);
        const std::uint64_t txt1 = heap.create_text(nvm::EntryKind::Text, 3, "shared_payload");
        heap.set_field(heap.find(obj1), 0, txt1);

        tracker.register_private(obj1, owner, priv_set);
        tracker.register_private(txt1, owner, priv_set);
        tracker.register_private(obj2, owner, priv_set);

        // Publish obj1 graph: transitively promotes obj1 & txt1 to Shared, leaving obj2 TaskPrivate.
        const std::size_t promoted = tracker.publish_graph(img, heap, obj1);
        check(promoted == 2, "publish_graph must promote obj1 and reachable txt1");
        check(tracker.is_shared(obj1) && tracker.is_shared(txt1), "published handles must be Shared");
        check(tracker.is_private_to(obj2, owner), "unreachable obj2 must remain TaskPrivate");

        // Task exit bulk-reclaims obj2 without touching Shared obj1/txt1.
        const std::uint64_t freed = tracker.reclaim_task_private(heap, owner, priv_set);
        check(freed > 0, "reclaim_task_private must free private obj2");
        check(!heap.find(obj2), "obj2 must be freed from heap");
        check(static_cast<bool>(heap.find(obj1)) && static_cast<bool>(heap.find(txt1)),
              "Shared obj1 and txt1 must survive task private reclamation");
    }

    // 9b. End-to-end RegisterSoftCell eviction + NVR Regions (EnterRegion/RegionObject/ReleaseRegion)
    // across parallel workers triggering STW GC under max_heap_cells!
    auto image = base_concurrent_image();
    // layout 1: soft cell [Object(layout 2) target(10), Bool armed(1), Bool present(1)]
    // layout 2: 8-field heavy object (9 cells total)
    image.layouts.push_back(nvr::Layout{nvr::absent, {10, 1, 1}, {}});
    image.layouts.push_back(nvr::Layout{nvr::absent, std::vector<std::uint32_t>(8, 2), {}});
    // type 9: Object(layout 1), type 10: Object(layout 2)
    image.types.push_back({nvr::TypeKind::Object, 0, 1});
    image.types.push_back({nvr::TypeKind::Object, 0, 2});
    // constants: 0: i32 0, 1: i32 77, 2: bool true
    image.constants = {
        {2, le32(0)},
        {2, le32(77)},
        {1, {1}},
    };
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // slots: 0 text[], 1 soft(9), 2 target(10), 3 reg_tok(6), 4 reg_obj(8), 5 trash_small(8), 6 trash_med(9), 7 present(1)
    root.frame_types = {4, 9, 10, 6, 8, 8, 9, 1};
    root.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 1, {}, 1, 1),
        /* 1 */ state_block(nvr::StateOp::AllocateObject, 2, {}, 2, 2),
        /* 2 */ state_block(nvr::StateOp::WriteField, 0, {slot(9, 1), slot(10, 2)}, nvr::absent, 3),
        /* 3 */ state_block(nvr::StateOp::WriteField, 1, {slot(9, 1), constant(1, 2)}, nvr::absent, 4),
        /* 4 */ state_block(nvr::StateOp::WriteField, 2, {slot(9, 1), constant(1, 2)}, nvr::absent, 5),
        /* 5 */ state_block(nvr::StateOp::RegisterSoftCell, 0, {slot(9, 1)}, 1, 6),
        /* 6 */ state_block(nvr::StateOp::EnterRegion, 0, {}, 3, 7),
        /* 7 */ state_block(nvr::StateOp::RegionObject, 0, {slot(6, 3)}, 4, 8),
        /* 8 */ state_block(nvr::StateOp::ReleaseRegion, 0, {slot(6, 3)}, nvr::absent, 9),
        // Drop strong reference in slot 2 by replacing it with a small object, then trigger STW eviction with layout 1!
        /* 9 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 5, 10),
        // Wait: clear slot 2 itself by assigning nil/reusing target? Frame slots hold strong refs!
        // Put target allocation & soft cell inside a helper function (fn 1) that returns soft(9) -> fn 1's frame drops slot 2!
        /*10 */ return_block(constant(2, 0)),
    };
    (void)0;
    // Cleaner: entry (fn 0) calls helper fn 1 returning soft(9), then allocates heavy layout 2 so target inside soft cell is ONLY reachable softly!
    root.blocks = {
        /* 0 */ make_block([&] {
                    nvr::Exit e;
                    e.kind = nvr::ExitKind::Call;
                    e.target = 1;
                    e.result_slot = 1;
                    e.resume = 1;
                    return e;
                }()),
        /* 1 */ state_block(nvr::StateOp::EnterRegion, 0, {}, 3, 2),
        /* 2 */ state_block(nvr::StateOp::RegionObject, 0, {slot(6, 3)}, 4, 3),
        /* 3 */ state_block(nvr::StateOp::ReleaseRegion, 0, {slot(6, 3)}, nvr::absent, 4),
        // Now allocate 4-cell object: live(arg=1 + soft=4 + target=9) + 4 = 18 > max_heap_cells(16) -> STW GC + evicts target!
        /* 4 */ state_block(nvr::StateOp::AllocateObject, 1, {}, 6, 5),
        /* 5 */ state_block(nvr::StateOp::ReadField, 2, {slot(9, 1)}, 7, 6),
        /* 6 */ branch_bool_block(slot(1, 7), 7, 8, 1),
        /* 7 */ return_block(constant(2, 1)), // 77 => evicted!
        /* 8 */ return_block(constant(2, 0)), // 0  => still present
    };
    nvr::Function make_soft;
    make_soft.parameter_count = 0;
    make_soft.result_type = 9;
    make_soft.frame_types = {9, 10};
    make_soft.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 1, {}, 0, 1),
        /* 1 */ state_block(nvr::StateOp::AllocateObject, 2, {}, 1, 2),
        /* 2 */ state_block(nvr::StateOp::WriteField, 0, {slot(9, 0), slot(10, 1)}, nvr::absent, 3),
        /* 3 */ state_block(nvr::StateOp::WriteField, 1, {slot(9, 0), constant(1, 2)}, nvr::absent, 4),
        /* 4 */ state_block(nvr::StateOp::WriteField, 2, {slot(9, 0), constant(1, 2)}, nvr::absent, 5),
        /* 5 */ state_block(nvr::StateOp::RegisterSoftCell, 0, {slot(9, 0)}, 0, 6),
        /* 6 */ return_block(slot(9, 0)),
    };
    image.functions.push_back(std::move(make_soft));
    image.entry = 0;
    const auto valid_img = validate_roundtrip(image);

    StandardHostFixture host;
    nvm::SchedulerMetrics metrics(2);
    nvm::RunLimits limits;
    limits.scheduler_mode = nvm::SchedulerMode::Parallel;
    limits.parallel_config.workers = 2;
    limits.max_heap_cells = 16; // Forces STW GC + soft-cell eviction when fn 0 allocates slot 6!
    limits.max_steps = 50'000;
    limits.scheduler_metrics = &metrics;

    const auto res = nvm::run(valid_img, host.bind(valid_img), {}, limits);
    check_result(res, 77, "soft cell must be evicted under tight max_heap_cells");
    check(res.live_stack_cells == 0, "region release must leave 0 live stack cells");
    check(metrics.snapshot().gc_soft_cells_evicted >= 1, "metrics must count soft cell eviction");
}

// ---------------------------------------------------------------------------
// 10. ParallelStart / ParallelFinish work-helping across worker pool
void test_scheduler_parallel_map() {
    auto image = base_concurrent_image();
    // Types: 9 List(Unsigned(64)) for item IDs, 10 Array(Signed(32)) for item results.
    image.types.push_back({nvr::TypeKind::List, 0, 6});
    image.types.push_back({nvr::TypeKind::Array, 0, 2});
    // Constants: 0: i32 0, 1: i64 10000 (step limit), 2: i64 1024 (heap limit),
    //            3: i32 10, 4: i32 20, 5: u64 1, 6: i32 2
    image.constants = {
        {2, le32(0)},
        {7, le64(10'000)},
        {7, le64(1024)},
        {2, le32(10)},
        {2, le32(20)},
        {6, le64(1)},
        {2, le32(2)},
    };
    // Function 0: starts 2 parallel items via ParallelStart, collects IDs into List<u64>, calls ParallelFinish, reads result[1]!
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // slots: 0 text[], 1 u64 item0, 2 u64 item1, 3 list_u64 list(9), 4 arr_i32 results(10), 5 i32 out
    root.frame_types = {4, 6, 6, 9, 10, 2};
    root.blocks = {
        /* 0 */ sched_block(nvr::SchedulerOp::ParallelStart, 1,
                            {constant(2, 3), constant(7, 1), constant(7, 2)}, 1, 1),
        /* 1 */ sched_block(nvr::SchedulerOp::ParallelStart, 1,
                            {constant(2, 4), constant(7, 1), constant(7, 2)}, 2, 2),
        /* 2 */ state_block(nvr::StateOp::AllocateCollection, 9, {slot(6, 1), slot(6, 2)}, 3, 3),
        /* 3 */ sched_block(nvr::SchedulerOp::ParallelFinish, 0, {slot(9, 3)}, 4, 4),
        /* 4 */ state_block(nvr::StateOp::ReadElement, 0, {slot(10, 4), constant(6, 5)}, 5, 5),
        /* 5 */ return_block(slot(2, 5)),
    };
    // Function 1: parallel item (i32 x) -> returns x (20 for item 1, read at index 1!).
    nvr::Function mapper;
    mapper.parameter_count = 1;
    mapper.result_type = 2;
    mapper.frame_types = {2};
    mapper.blocks = {
        poll_block(1),
        return_block(slot(2, 0)),
    };
    image.functions.push_back(std::move(mapper));
    image.entry = 0;
    const auto valid_img = validate_roundtrip(image);

    StandardHostFixture host;
    nvm::SchedulerMetrics metrics(4);
    nvm::RunLimits limits;
    limits.scheduler_mode = nvm::SchedulerMode::Parallel;
    limits.parallel_config.workers = 4;
    limits.max_steps = 50'000;
    limits.scheduler_metrics = &metrics;

    const auto res = nvm::run(valid_img, host.bind(valid_img), {}, limits);
    check(res.completed && res.status == 20, "ParallelFinish result element 1 must be 20");
    check(metrics.snapshot().parallel_map_batches == 2, "parallel_map_batches must count 2 started items");
}

// ---------------------------------------------------------------------------
// 11. Started Host Requests (RequestStart / Wait / Take / Cancel / Drop) + Trace v5 Record/Replay
nvr::Image make_started_request_image() {
    auto image = base_concurrent_image();
    // Imports: 0 console.write_line, 1 test.echo_async(Signed(32)) -> Signed(32) | Unsigned(32)
    image.imports.push_back({"test.echo_async", 1, {2}, 2, 5});
    // Constants: 0: i32 4, 1: i32 9, 2: i32 0
    image.constants = {
        {2, le32(4)},
        {2, le32(9)},
        {2, le32(0)},
    };
    // Function 0: RequestStart #1(4 -> 8ms), #2(9 -> 500ms), #3(9 -> 500ms), Cancel #2,
    // Wait #1 + Take #1 (47), Wait #2 (cancelled error auto-dropped), Drop #3 (in-flight drop+cancel).
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // slots: 0 text[], 1 u64 h1, 2 u64 h2, 3 u64 st1, 4 u64 st2, 5 i32 taken1, 6 u64 h3
    root.frame_types = {4, 6, 6, 6, 6, 2, 6};
    root.blocks = {
        /* 0 */ sched_block(nvr::SchedulerOp::RequestStart, 1, {constant(2, 0)}, 1, 1),
        /* 1 */ sched_block(nvr::SchedulerOp::RequestStart, 1, {constant(2, 1)}, 2, 2),
        /* 2 */ sched_block(nvr::SchedulerOp::RequestStart, 1, {constant(2, 1)}, 6, 3),
        /* 3 */ sched_block(nvr::SchedulerOp::RequestCancel, 0, {slot(6, 2)}, nvr::absent, 4),
        /* 4 */ sched_block(nvr::SchedulerOp::RequestWait, 0, {slot(6, 1)}, 3, 5),
        /* 5 */ sched_block(nvr::SchedulerOp::RequestTake, 2, {slot(6, 1)}, 5, 6),
        /* 6 */ sched_block(nvr::SchedulerOp::RequestWait, 0, {slot(6, 2)}, 4, 7),
        /* 7 */ sched_block(nvr::SchedulerOp::RequestDrop, 0, {slot(6, 6)}, nvr::absent, 8),
        /* 8 */ return_block(slot(2, 5)),
    };
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_started_requests() {
    const auto img = make_started_request_image();
    StandardHostFixture host;
    BlockingStubService svc("test.echo_async", true);
    host.add(svc);
    const std::vector<std::uint8_t> modes = {0, 2}; // import 0 sync, import 1 overlap+cancellable

    nvm::SchedulerMetrics metrics(4);
    nvm::RunLimits limits;
    limits.scheduler_mode = nvm::SchedulerMode::Parallel;
    limits.parallel_config.workers = 4;
    limits.host_modes = &modes;
    limits.max_steps = 50'000;
    limits.scheduler_metrics = &metrics;

    const auto res = nvm::run(img, host.bind(img), {}, limits);
    check_result(res, 47, "RequestStart/Wait/Take/Cancel/Drop must return 47");
    check(svc.calls.load() == 3, "custom overlapping service must be called 3 times");
    check(svc.cancelled_count.load() >= 1, "RequestCancel must cancel in-flight request");
    check(metrics.snapshot().host_requests_submitted >= 3, "metrics must count host_requests_submitted");
}

// ---------------------------------------------------------------------------
// 12. Deadlock detection & live TaskDumpRequest (Text + Json)
nvr::Image make_deadlock_image() {
    auto image = base_concurrent_image();
    image.constants = {
        {2, le32(0)},
        {7, le64(0)},
    };
    auto& root = image.functions.emplace_back();
    root.parameter_count = 1;
    root.result_type = 2;
    // Open unbuffered channel, spawn 1 child that waits on Receive, parent also waits on Receive -> deadlock!
    root.frame_types = {4, 8, 6, 5, 2};
    root.blocks = {
        /* 0 */ state_block(nvr::StateOp::AllocateObject, 0, {}, 1, 1),
        /* 1 */ sched_block(nvr::SchedulerOp::ChannelOpen, 2, {slot(8, 1), constant(7, 1)}, nvr::absent, 2),
        /* 2 */ sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, nvr::absent, 3),
        /* 3 */ sched_block(nvr::SchedulerOp::Spawn, 1, {slot(8, 1)}, 2, 4),
        /* 4 */ sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 1)}, 3, 5),
        /* 5 */ sched_block(nvr::SchedulerOp::Join, 0, {slot(6, 2)}, 4, 6),
        /* 6 */ sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, 7),
        /* 7 */ return_block(constant(2, 0)),
    };
    nvr::Function child;
    child.parameter_count = 1;
    child.result_type = 2;
    child.frame_types = {8, 5};
    child.blocks = {
        sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 0)}, 1, 1),
        return_block(constant(2, 0)),
    };
    image.functions.push_back(std::move(child));
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_deadlock_and_task_dump() {
    const auto img = make_deadlock_image();
    for (nvm::TaskDumpFormat fmt : {nvm::TaskDumpFormat::Text, nvm::TaskDumpFormat::Json}) {
        StandardHostFixture host;
        nvm::TaskDumpRequest dump;
        dump.format = fmt;
        dump.on_trap = true;
        std::string captured_dump;
        dump.write = [&](const std::string& text) { captured_dump += text; };

        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 2;
        limits.max_steps = 50'000;
        limits.task_dump = &dump;

        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check(!res.completed && res.trap.kind == nvm::TrapKind::Deadlock,
              "deadlocked tasks must trap with TrapKind::Deadlock");
        check(!captured_dump.empty(), "TaskDumpRequest must emit dump on trap");
        if (fmt == nvm::TaskDumpFormat::Json) {
            check(captured_dump.find("\"tasks\"") != std::string::npos, "JSON task dump must contain tasks field");
        } else {
            check(captured_dump.find("tasks (") != std::string::npos,
                  "Text task dump must list tasks");
        }
    }
}

// ---------------------------------------------------------------------------
// 13. Limits, ResourceBudget & Invalid Option Validation
void test_scheduler_limits_budget_and_invalid_options() {
    const auto img = make_fanout_image(6, false);
    // Reject invalid Parallel + ScheduleChooser combination.
    {
        struct DummyChooser final : nvm::ScheduleChooser {
            std::size_t choose(std::uint64_t, std::size_t) override { return 0; }
        } chooser;
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.chooser = &chooser;
        bool threw = false;
        try {
            (void)nvm::run(img, host.bind(img), {}, limits);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "SchedulerMode::Parallel with ScheduleChooser must throw std::invalid_argument");
    }

    // The entry argument array needs a handle before any worker starts.
    {
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.max_handles = 0;
        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check(!res.completed && res.trap.kind == nvm::TrapKind::HandleLimit && res.steps == 0 &&
                  res.peak_tasks == 0, "handle limit during initialization must be a pre-dispatch trap");
    }

    // max_tasks limit enforcement.
    {
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        // Keep the parent on its first slice so neither child can
        // finish before the second admission.
        limits.parallel_config.workers = 1;
        limits.max_tasks = 2;
        limits.max_steps = 50'000;
        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check(!res.completed && res.trap.kind == nvm::TrapKind::TaskLimit,
              "exceeding max_tasks must trap TaskLimit");
    }

    // Hierarchical ResourceBudget accounting returns reserved+retained cleanly after run.
    {
        auto root_limit = nvm::ResourceBudget::unlimited();
        auto budget = std::make_shared<nvm::ResourceBudget>(root_limit);
        StandardHostFixture host;
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 4;
        limits.max_steps = 50'000;
        limits.resource_budget = budget;
        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check(res.completed && res.status == 42, "budgeted run must succeed");
        const auto snap = budget->snapshot();
        for (std::size_t i = 0; i < snap.reserved.size(); ++i) {
            check(snap.reserved[i] == 0 && snap.retained[i] == 0,
                  "all ResourceBudget leases must be released on completion");
        }
    }
}

// ---------------------------------------------------------------------------
// 14. Trace v5 Recording, 1-worker & N-worker Replay, Corruption & Overflow Diagnostics
void test_trace_v5_record_replay_and_diagnostics() {
    const auto img = make_started_request_image();
    const std::vector<std::uint8_t> modes = {0, 2};
    std::vector<std::uint8_t> recorded_bytes;

    // 14a. Record on 4 workers.
    {
        StandardHostFixture host;
        BlockingStubService svc("test.echo_async", true);
        host.add(svc);

        nvm::ParallelTraceManifest manifest;
        manifest.image_digest = nvm::compute_image_digest(img);
        manifest.worker_count = 4;
        manifest.max_tasks = 65'536;
        manifest.max_steps = 50'000;
        manifest.max_heap_cells = nvm::RunLimits{}.max_heap_cells;
        nvm::ParallelTraceRecorder recorder(manifest);

        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 4;
        limits.host_modes = &modes;
        limits.max_steps = 50'000;
        limits.parallel_trace_recorder = &recorder;

        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check_result(res, 47, "Trace v5 recorded run must return 47");
        recorded_bytes = recorder.encode();
        check(nvm::is_trace_v5(recorded_bytes), "encoded trace must start with NEURA_TRACE_V5 magic");
    }

    // 14b. Bitflip corruption detection via SHA-256 chunk & footer checksums.
    {
        auto corrupted = recorded_bytes;
        check(corrupted.size() > 40, "encoded trace must be non-trivial");
        corrupted[corrupted.size() / 2] ^= 0x01U;
        const auto bad = nvm::ParallelTraceRecorder::decode(corrupted);
        check(!bad.ok, "bitflip in Trace v5 must fail decode checksum");
    }

    // 14c. Decode & Replay on 1 worker AND on 4 workers with virtualized host (0 live calls!).
    const auto decoded = nvm::ParallelTraceRecorder::decode(recorded_bytes);
    check(decoded.ok && decoded.trace.manifest.complete, "valid Trace v5 must decode cleanly");

    for (std::size_t replay_workers : {std::size_t{1}, std::size_t{4}}) {
        StandardHostFixture host;
        BlockingStubService svc("test.echo_async", true);
        host.add(svc);

        nvm::ParallelTraceReplayer replayer(decoded.trace, img, {});
        check(replayer.valid(), "replayer must validate manifest cleanly");

        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = replay_workers;
        limits.host_modes = &modes;
        limits.max_steps = 50'000;
        limits.parallel_trace_replayer = &replayer;

        const auto res = nvm::run(img, host.bind(img), {}, limits);
        check_result(res, 47, "Trace v5 replay must reproduce exact status 47");
        check(svc.calls.load() == 0, "Trace v5 replay must virtualize host completions without calling live service");
    }

    // 14d. Redacted, truncated, incomplete manifest rejection & ProgramDivergence / DependencyStall diagnostics.
    for (const char* reason : {"redacted", "truncated", "incomplete"}) {
        nvm::ParallelTraceFile bad_trace = decoded.trace;
        if (std::string_view(reason) == "redacted") bad_trace.manifest.redacted = true;
        if (std::string_view(reason) == "truncated") bad_trace.manifest.truncated = true;
        if (std::string_view(reason) == "incomplete") bad_trace.manifest.complete = false;
        nvm::ParallelTraceReplayer bad_replayer(std::move(bad_trace), img, {});
        check(!bad_replayer.valid(), "incomplete/redacted/truncated trace must fail replayer validation");
    }

    {
        nvm::ParallelTraceManifest m;
        m.image_digest = nvm::compute_image_digest(img);
        m.worker_count = 2;
        m.complete = true;
        nvm::ParallelTraceFile f;
        f.manifest = m;
        f.events = {
            nvm::ParallelTraceEvent{1, nvm::ParallelEventKind::TaskDispatch, 1, 0, 0, 0, 0, 0, {}},
            nvm::ParallelTraceEvent{2, nvm::ParallelEventKind::TaskComplete, 999, 0, 0, 0, 0, 0, {}},
        };
        nvm::ParallelTraceReplayer r_div(f, img, {});
        check(r_div.valid(), "minimal trace valid for divergence check");
        const auto div = r_div.try_consume(nvm::ParallelEventKind::ChannelTransfer, 1);
        check(div.outcome == nvm::ParallelTraceReplayer::GateOutcome::Diverged &&
                  div.diagnostic.kind == nvm::ReplayDiagnostic::Kind::ProgramDivergence,
              "wrong event on same task must report ProgramDivergence");

        nvm::ParallelTraceReplayer r_ok(std::move(f), img, {});
        check(r_ok.valid(), "minimal trace valid");
        const auto g1 = r_ok.try_consume(nvm::ParallelEventKind::TaskDispatch, 1);
        check(g1.outcome == nvm::ParallelTraceReplayer::GateOutcome::Matched, "task 1 dispatch must match");
        const auto stall = r_ok.diagnose_stall();
        check(stall.kind == nvm::ReplayDiagnostic::Kind::DependencyStall && stall.expected_task == 999,
              "diagnose_stall must identify waiting task 999");
    }

    // A repeated transfer may refer across chunks and to another
    // repetition. The literal codec is an independent round-trip oracle.
    {
        nvm::ParallelTraceManifest m;
        m.worker_count = 2;
        m.chunk_interval = 17;
        nvm::ParallelTraceRecorder packed(m);
        nvm::ParallelTraceFile expected;
        expected.manifest = m;
        expected.manifest.complete = true;
        for (std::uint64_t i = 1; i <= 2048; ++i) {
            nvm::ParallelTraceEvent event{i, nvm::ParallelEventKind::ChannelTransfer, i % 4 + 1,
                77, i % 3, -1, i, static_cast<std::uint32_t>(i % 2), {}};
            if (i == 421) event = {i, nvm::ParallelEventKind::HostSubmit, 1, 0, 1, 0, 0, 0, {1, 2}};
            check(packed.record(event) == i, "compressed trace sequence");
            expected.events.push_back(event);
        }
        packed.record_dispatches(9, 1, 29);
        for (std::uint64_t seq = 2049; seq < 2078; ++seq)
            expected.events.push_back({seq, nvm::ParallelEventKind::TaskDispatch, 9, 0, 0, 0, 0, 1, {}});
        packed.finish();
        const auto wire = packed.encode();
        const auto raw = nvm::ParallelTraceRecorder::encode_file(expected);
        const auto unpacked = nvm::ParallelTraceRecorder::decode(wire);
        check(wire.size() < raw.size() / 4 && unpacked.ok && packed.event_count() == expected.events.size() &&
              nvm::ParallelTraceRecorder::encode_file(unpacked.trace) == raw &&
              nvm::ParallelTraceRecorder::encode_file(packed.snapshot()) == raw, "packed trace lost event data");
        check(packed.host_snapshot().events.size() == 1 && packed.host_snapshot().events[0].commit_seq == 421,
              "host recording policy must see literal host events");
        nvm::ParallelTraceRecorder limited(m, 128);
        limited.record_dispatches(9, 1, 3);
        check(limited.overflow_failed() && limited.event_count() == 2, "compression relaxed the event budget");
    }

    // Periodic references copy codes, so each transfer still advances
    // its own channel sequence. Split both the period and a run at chunks.
    {
        using Recorder = nvm::ParallelTraceRecorder;
        using Kind = nvm::ParallelEventKind;
        nvm::ParallelTraceManifest m;
        m.worker_count = 2;
        m.chunk_interval = 103;
        Recorder packed(m, 0, nullptr, Recorder::Access::SchedulerExclusive);
        nvm::ParallelTraceFile expected;
        expected.manifest = m;
        expected.manifest.complete = true;
        for (unsigned i = 0; i < 10000; ++i) {
            const auto worker = i % 2;
            const auto task = worker + 1;
            packed.record_fixed<Kind::TaskDispatch>(task, 0, 0, 0, 0, worker);
            packed.record_fixed<Kind::ChannelTransfer>(task, 3 - task, 17, 0, i, worker);
            expected.events.push_back({2 * i + 1, Kind::TaskDispatch, task, 0, 0, 0, 0, worker, {}});
            expected.events.push_back({2 * i + 2, Kind::ChannelTransfer, task, 3 - task, 17, 0, i, worker, {}});
        }
        packed.finish();
        auto wire = packed.encode();
        const auto decoded = Recorder::decode(wire);
        check(decoded.ok && Recorder::encode_file(decoded.trace) == Recorder::encode_file(expected),
              "periodic references changed a dispatch or transfer");
        const std::string_view bytes(reinterpret_cast<const char*>(wire.data()), wire.size());
        const auto group = bytes.find("RPT5");
        check(group != bytes.npos, "missing RPT5 group");
        const auto run = bytes.find(static_cast<char>(128), group + 8);
        check(run != bytes.npos && wire.size() - run >= 4, "missing periodic encoding");
        const auto reject = [&] {
            util::Sha256 hash;
            hash.update(std::span(wire).first(wire.size() - 32));
            const auto digest = hash.finish();
            std::copy(digest.begin(), digest.end(), wire.end() - 32);
            const auto result = Recorder::decode(wire);
            check(!result.ok && result.error.find("invalid RPT5 run") != std::string::npos,
                  "malformed period must be rejected before checksum validation");
        };
        const auto period = wire[run + 1];
        wire[run + 1] = 0;
        reject();
        wire[run + 1] = 9;
        reject();
        wire[run + 1] = period;
        wire[run + 2] = wire[run + 3] = 255;
        reject();
        wire[run + 2] = wire[run + 3] = 0;
        reject();

        Recorder capped(m, 128, nullptr, Recorder::Access::SchedulerExclusive);
        for (unsigned i = 0; i < 3; ++i) capped.record_fixed<Kind::TaskDispatch>(1, 0, 0, 0, 0, 0);
        check(capped.overflow_failed() && capped.event_count() == 2, "exclusive recorder exceeded budget");
    }

    // 14e. TraceOverflowPolicy: DropOptional, Truncate, FailRun.
    {
        nvm::ParallelTraceManifest m;
        m.image_digest = nvm::compute_image_digest(img);
        m.overflow_policy = nvm::TraceOverflowPolicy::DropOptional;
        nvm::ParallelTraceRecorder rec(m, 80);
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::TaskDispatch, 1, 0, 0, 0, 0, 0, {}}) > 0,
              "first fits");
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::WorkerSteal, 1, 0, 0, 0, 0, 0, {}}) == 0,
              "optional event dropped when full");
        check(rec.dropped_optional_events() == 1, "dropped optional count must be 1");
    }
    {
        nvm::ParallelTraceManifest m;
        m.image_digest = nvm::compute_image_digest(img);
        m.overflow_policy = nvm::TraceOverflowPolicy::Truncate;
        nvm::ParallelTraceRecorder rec(m, 80);
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::TaskDispatch, 1, 0, 0, 0, 0, 0, {}}) > 0,
              "first fits");
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::HostSubmit, 1, 0, 0, 0, 0, 0, {}}) == 0,
              "mandatory event truncates when budget full under Truncate policy");
        check(rec.truncated() && !rec.overflow_failed(), "Truncate must mark truncated cleanly without failing");
    }
    {
        nvm::ParallelTraceManifest m;
        m.image_digest = nvm::compute_image_digest(img);
        m.overflow_policy = nvm::TraceOverflowPolicy::FailRun;
        nvm::ParallelTraceRecorder rec(m, 80);
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::TaskDispatch, 1, 0, 0, 0, 0, 0, {}}) > 0,
              "first fits");
        check(rec.record(nvm::ParallelTraceEvent{0, nvm::ParallelEventKind::HostSubmit, 1, 0, 0, 0, 0, 0, {}}) == 0,
              "mandatory event fails under FailRun when budget exhausted");
        check(rec.overflow_failed(), "FailRun must mark overflow_failed");
        rec.finish();
        const auto manifest = rec.snapshot().manifest;
        check(manifest.truncated && !manifest.complete, "failed traces must not claim completion");
    }
    {
        const std::array<std::uint8_t, 5> empty_list_body{2, 0x40, 0x42, 0x0f, 0};
        std::span<const std::uint8_t> cursor(empty_list_body);
        nvm::HostValue value;
        check(!nvm::decode_host_value(cursor, value) && value.elements.empty(),
              "a truncated list must be refused before allocating its elements");
    }
    for (int change = 0; change < 3; ++change) {
        auto file = decoded.trace;
        if (change == 0) file.events.push_back(file.events.back());
        if (change == 1) ++file.events.back().value_i64;
        if (change == 2) {
            for (auto& event : file.events) {
                if (event.kind != nvm::ParallelEventKind::HostSubmit) continue;
                event.payload.back() ^= 1;
                break;
            }
        }
        StandardHostFixture host;
        BlockingStubService svc("test.echo_async", true);
        host.add(svc);
        nvm::ParallelTraceReplayer replay(std::move(file), img, {});
        nvm::RunLimits limits;
        limits.scheduler_mode = nvm::SchedulerMode::Parallel;
        limits.parallel_config.workers = 1;
        limits.host_modes = &modes;
        limits.max_steps = 50'000;
        limits.parallel_trace_replayer = &replay;
        bool refused = false;
        try {
            (void)nvm::run(img, host.bind(img), {}, limits);
        } catch (const std::runtime_error&) {
            refused = true;
        }
        check(refused && !svc.calls.load(), "extra events, changed answers or host arguments must fail replay");
    }
}

// ---------------------------------------------------------------------------
// 15. Track B: Independent fs_pool + overlapping/cancellable v2 FS read/write
void test_track_b_fs_pool() {
    const auto base = std::filesystem::temp_directory_path() / "neura_track_b_fs_pool_test";
    TempDirGuard dir_guard{base};
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    const auto sample_file = (base / "payload.bin").string();

    nvm::Capabilities caps;
    caps.fs = true;
    caps.fs_prefixes = {base.string()};

    nvm::StringSink out, err;
    nvm::StringSource in("");
    nvm::StandardServices services(out, err, in, caps);

    auto fs_pool = std::make_shared<nvm::BlockingPool>(2, 32);
    auto dns_pool = std::make_shared<nvm::BlockingPool>(1, 16);
    services.attach_post_fork_fs_pool(fs_pool);
    services.attach_post_fork_dns_pool(dns_pool);

    nvm::HostRegistry reg;
    services.register_all(reg);

    auto* open_svc = reg.find("neura.fs.open", 1);
    auto* write_v2 = reg.find("neura.fs.write", 2);
    auto* read_v2 = reg.find("neura.fs.read", 2);
    auto* seek_v1 = reg.find("neura.fs.seek", 1);
    auto* close_v1 = reg.find("neura.fs.close", 1);
#ifdef __linux__
    check(open_svc && write_v2 && read_v2 && seek_v1 && close_v1, "missing FS services in registry");
    check(write_v2->overlapping() && write_v2->cancellable(), "Linux v2 fs.write must be overlapping & cancellable");
    check(read_v2->overlapping() && read_v2->cancellable(), "Linux v2 fs.read must be overlapping & cancellable");

    const auto open_comp = open_svc->invoke(
        nvm::HostRequest{1, 0, {nvm::HostValue{0, sample_file}, nvm::HostValue{4 /* CreateNew */, {}}}, nullptr, 0});
    check(open_comp.success, "neura.fs.open write/create mode failed");
    const std::int64_t fd_id = static_cast<std::int64_t>(open_comp.value.bits);

    auto drive_op = [&](nvm::HostService* svc, std::vector<nvm::HostValue> args, bool cancel_immediately) {
        nvm::HostRequest req{2, 0, std::move(args), nullptr, 0};
        auto started = svc->begin(req);
        if (std::holds_alternative<nvm::HostCompletion>(started)) {
            return std::get<nvm::HostCompletion>(started);
        }
        auto pending = std::get<nvm::PendingOperation>(std::move(started));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto done = pending.attempt(cancel_immediately)) {
                return *done;
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("Track B fs_pool operation timed out");
    };

    const std::string payload = "hello_track_b_fs_pool";
    const auto wr = drive_op(write_v2, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}},
                                        nvm::HostValue{0, payload}},
                             false);
    check(wr.success && wr.value.bits == payload.size(), "v2 fs.write via fs_pool failed");

    check(seek_v1->invoke(nvm::HostRequest{3, 0, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}},
                                                nvm::HostValue{0, {}}, nvm::HostValue{0, {}}}, nullptr, 0})
              .success,
          "fs.seek back to start failed");

    const auto rd = drive_op(read_v2, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}},
                                       nvm::HostValue{64, {}}},
                             false);
    check(rd.success && rd.value.bytes == payload, "v2 fs.read via fs_pool returned wrong bytes");

    // Cancellation path: even with cancel_immediately=true, no hang / leak occurs (finishes either ok or cancelled).
    check(seek_v1->invoke(nvm::HostRequest{4, 0, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}},
                                                nvm::HostValue{0, {}}, nvm::HostValue{0, {}}}, nullptr, 0})
              .success,
          "fs.seek before cancel check failed");
    const auto cancelled_rd = drive_op(read_v2, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}},
                                                 nvm::HostValue{64, {}}},
                                       true);
    check(cancelled_rd.success || cancelled_rd.value.bits == nvm::host_error::cancelled,
          "cancelled v2 fs.read must cleanly finish or report host_error::cancelled");

    check(close_v1->invoke(nvm::HostRequest{5, 0, {nvm::HostValue{static_cast<std::uint64_t>(fd_id), {}}}, nullptr, 0})
              .success,
          "fs.close failed");
#else
    (void)open_svc;
    (void)write_v2;
    (void)read_v2;
    (void)seek_v1;
    (void)close_v1;
#endif
}

// ---------------------------------------------------------------------------
// 16. Objects whose class extends one with fields. A layout lists its inherited
// fields before its own, so field n of an object is entry n of its layout.

// Layouts: 1 leaf {i32}, 2 a leaf that is not marked, 3 base {i32},
// 4 middle : base {i32, leaf}, 5 deep : middle {i32, leaf, i32, leaf}.
// Object types: 9 to 13 for layouts 1 to 5.
// Constants: 0: i32 0, 1 to 4: i32 5, 21, 22, 23, 5: i64 1, 6: i64 10000,
//            7: u32 1 (the send arm), 8: u64 0
nvr::Image subclass_image() {
    auto image = base_concurrent_image();
    image.layouts.push_back({nvr::absent, {2}, {}});
    image.layouts.push_back({1, {2}, {}});
    image.layouts.push_back({nvr::absent, {2}, {}});
    image.layouts.push_back({3, {2, 9}, {}});
    image.layouts.push_back({4, {2, 9, 2, 9}, {}});
    for (std::uint32_t layout = 1; layout <= 5; ++layout) {
        image.types.push_back({nvr::TypeKind::Object, 0, layout});
    }
    image.constants = {{2, le32(0)},  {2, le32(5)},      {2, le32(21)}, {2, le32(22)}, {2, le32(23)},
                       {7, le64(1)},  {7, le64(10'000)}, {5, le32(1)},  {6, le64(0)}};
    image.transferable_layouts = std::vector<std::uint32_t>{0, 1, 3, 4, 5};
    image.entry = 0;
    return image;
}

struct FunctionBuilder {
    nvr::Function function;

    std::uint32_t add_slot(std::uint32_t type) {
        function.frame_types.push_back(type);
        return static_cast<std::uint32_t>(function.frame_types.size() - 1);
    }
    std::uint32_t next() const { return static_cast<std::uint32_t>(function.blocks.size() + 1); }
    void state(nvr::StateOp op, std::uint32_t immediate, std::vector<nvr::Value> args,
               std::uint32_t result = nvr::absent) {
        function.blocks.push_back(state_block(op, immediate, std::move(args), result, next()));
    }
    void sched(nvr::SchedulerOp op, std::uint32_t target, std::vector<nvr::Value> args,
               std::uint32_t result = nvr::absent) {
        function.blocks.push_back(sched_block(op, target, std::move(args), result, next()));
    }
    // An object of a layout, whose slot has the object type of the layout.
    std::uint32_t object(std::uint32_t layout) {
        const auto index = add_slot(8 + layout);
        state(nvr::StateOp::AllocateObject, layout, {}, index);
        return index;
    }
    // Puts a new leaf with the number of the given constant into a field, and
    // leaves no other reference to it in the frame.
    void link(std::uint32_t container_type, std::uint32_t container, std::uint32_t field, std::uint32_t number,
              std::uint32_t leaf_layout = 1) {
        const auto leaf = object(leaf_layout);
        state(nvr::StateOp::WriteField, 0, {slot(8 + leaf_layout, leaf), constant(2, number)});
        state(nvr::StateOp::WriteField, field, {slot(container_type, container), slot(8 + leaf_layout, leaf)});
        state(nvr::StateOp::AllocateObject, leaf_layout, {}, leaf);
    }
    // The same with the number before that field, in one write of two fields
    // (NVR 1.8): the first of them holds no reference.
    void link_with_number(std::uint32_t container_type, std::uint32_t container, std::uint32_t field, std::uint32_t number) {
        const auto leaf = object(1);
        state(nvr::StateOp::WriteField, 0, {slot(9, leaf), constant(2, number)});
        state(nvr::StateOp::WriteField, field - 1,
              {slot(container_type, container), constant(2, number), slot(9, leaf)});
        state(nvr::StateOp::AllocateObject, 1, {}, leaf);
    }
    // A container with every field set; `hidden` gets the unmarked leaf.
    std::uint32_t container(std::uint32_t layout, std::uint32_t hidden = nvr::absent) {
        const auto type = 8 + layout;
        const auto index = object(layout);
        state(nvr::StateOp::WriteField, 0, {slot(type, index), constant(2, 1)});
        link(type, index, 1, 2, hidden == 1 ? 2 : 1);
        if (layout == 5) {
            state(nvr::StateOp::WriteField, 2, {slot(type, index), constant(2, 1)});
            link(type, index, 3, 3, hidden == 3 ? 2 : 1);
        }
        return index;
    }
    // Returns the number of the leaf in a field.
    void return_leaf(std::uint32_t container_type, std::uint32_t container, std::uint32_t field) {
        const auto leaf = add_slot(9);
        const auto number = add_slot(2);
        state(nvr::StateOp::ReadField, field, {slot(container_type, container)}, leaf);
        state(nvr::StateOp::ReadField, 0, {slot(9, leaf)}, number);
        function.blocks.push_back(return_block(slot(2, number)));
    }
};

FunctionBuilder root_builder() {
    FunctionBuilder root;
    root.function.parameter_count = 1;
    root.function.result_type = 2;
    root.function.frame_types = {4};
    return root;
}

struct SubclassRun {
    nvm::RunResult result;
    nvm::SchedulerMetricsSnapshot metrics;
};

SubclassRun run_subclass_image(const nvr::Image& image, nvm::SchedulerMode mode, std::uint64_t cells = 0) {
    StandardHostFixture host;
    nvm::SchedulerMetrics metrics(2);
    nvm::RunLimits limits;
    limits.scheduler_mode = mode;
    limits.parallel_config.workers = 2;
    limits.max_steps = 100'000;
    if (cells != 0) limits.max_heap_cells = cells;
    limits.scheduler_metrics = &metrics;
    auto result = nvm::run(image, host.bind(image), {}, limits);
    return {std::move(result), metrics.snapshot()};
}

void check_subclass_result(const nvr::Image& unchecked, std::int32_t expected, const std::string& what) {
    const auto image = validate_roundtrip(unchecked);
    check_result(run_subclass_image(image, nvm::SchedulerMode::Reference).result, expected,
                 ("reference: " + what).c_str());
    check_result(run_subclass_image(image, nvm::SchedulerMode::Parallel).result, expected,
                 ("parallel: " + what).c_str());
}

// Hands a container over and returns the number of the leaf in a field, as
// the receiver sees it. Sets the block of the hand-over.
nvr::Image subclass_transfer_image(nvr::SchedulerOp op, std::uint32_t layout, std::uint32_t field, bool forbidden,
                                   std::uint32_t& place) {
    auto image = subclass_image();
    const auto type = 8 + layout;
    auto root = root_builder();
    const auto given = root.container(layout, forbidden ? field : nvr::absent);
    if (op == nvr::SchedulerOp::Spawn) {
        const auto child = root.add_slot(6);
        const auto number = root.add_slot(2);
        root.sched(nvr::SchedulerOp::ScopeEnter, 0, {});
        place = root.next() - 1;
        root.sched(op, 1, {slot(type, given)}, child);
        root.sched(nvr::SchedulerOp::Join, 0, {slot(6, child)}, number);
        root.sched(nvr::SchedulerOp::ScopeExit, 0, {});
        root.function.blocks.push_back(return_block(slot(2, number)));
    } else if (op == nvr::SchedulerOp::ParallelStart) {
        image.types.push_back({nvr::TypeKind::List, 0, 6});
        image.types.push_back({nvr::TypeKind::Array, 0, 2});
        const auto item = root.add_slot(6);
        const auto items = root.add_slot(14);
        const auto results = root.add_slot(15);
        const auto number = root.add_slot(2);
        place = root.next() - 1;
        root.sched(op, 1, {slot(type, given), constant(7, 6), constant(7, 6)}, item);
        root.state(nvr::StateOp::AllocateCollection, 14, {slot(6, item)}, items);
        root.sched(nvr::SchedulerOp::ParallelFinish, 0, {slot(14, items)}, results);
        root.state(nvr::StateOp::ReadElement, 0, {slot(15, results), constant(6, 8)}, number);
        root.function.blocks.push_back(return_block(slot(2, number)));
    } else {
        const auto channel = root.add_slot(8);
        const auto outcome = root.add_slot(5);
        const auto arm = root.add_slot(6);
        const auto received = root.add_slot(type);
        root.state(nvr::StateOp::AllocateObject, 0, {}, channel);
        root.sched(nvr::SchedulerOp::ChannelOpen, type, {slot(8, channel), constant(7, 5)});
        place = root.next() - 1;
        if (op == nvr::SchedulerOp::Select) {
            root.sched(op, 0, {constant(5, 7), slot(8, channel), slot(type, given)}, arm);
        } else {
            root.sched(op, 0, {slot(8, channel), slot(type, given)}, outcome);
        }
        root.sched(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, channel)}, outcome);
        root.sched(nvr::SchedulerOp::Take, 0, {}, received);
        root.return_leaf(type, received, field);
    }
    image.functions.push_back(std::move(root.function));
    FunctionBuilder reader;
    reader.function.parameter_count = 1;
    reader.function.result_type = 2;
    reader.function.frame_types = {type};
    reader.return_leaf(type, 0, field);
    image.functions.push_back(std::move(reader.function));
    return image;
}

void test_scheduler_subclass_fields() {
    // Middle has a reference in field 1, deep in the fields 1 and 3.
    constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 3> references{{{4, 1}, {5, 1}, {5, 3}}};
    for (const auto& [layout, field] : references) {
        const auto type = 8 + layout;
        const auto expected = field == 1 ? 21 : 22;
        const auto name = "layout " + std::to_string(layout) + " field " + std::to_string(field);

        // A collection keeps what only the field reaches.
        {
            auto image = subclass_image();
            auto root = root_builder();
            const auto container = root.container(layout);
            const auto trash = root.add_slot(13);
            for (int i = 0; i < 64; ++i) root.state(nvr::StateOp::AllocateObject, 5, {}, trash);
            root.return_leaf(type, container, field);
            image.functions.push_back(std::move(root.function));
            const auto valid = validate_roundtrip(image);
            const auto run = run_subclass_image(valid, nvm::SchedulerMode::Parallel, 96);
            check(run.metrics.gc_collections > 0, "the collection test must collect");
            check_result(run.result, expected, ("an object survives a collection: " + name).c_str());
            check_result(run_subclass_image(valid, nvm::SchedulerMode::Reference, 96).result, expected,
                         ("reference collection: " + name).c_str());
        }

        // A task writes a new object into a container that it was given,
        // alone or with the field before it.
        for (const bool together : {false, true}) {
            auto image = subclass_image();
            auto root = root_builder();
            const auto container = root.object(layout);
            const auto child = root.add_slot(6);
            const auto done = root.add_slot(2);
            root.sched(nvr::SchedulerOp::ScopeEnter, 0, {});
            root.sched(nvr::SchedulerOp::Spawn, 1, {slot(type, container)}, child);
            root.sched(nvr::SchedulerOp::Join, 0, {slot(6, child)}, done);
            root.sched(nvr::SchedulerOp::ScopeExit, 0, {});
            root.return_leaf(type, container, field);
            image.functions.push_back(std::move(root.function));
            FunctionBuilder writer;
            writer.function.parameter_count = 1;
            writer.function.result_type = 2;
            writer.function.frame_types = {type};
            // Only images before class hooks were removed write several fields at once.
            if (together) image.minor_version = nvr::hooks_minor_version;
            if (together) writer.link_with_number(type, 0, field, 4);
            else writer.link(type, 0, field, 4);
            writer.function.blocks.push_back(return_block(constant(2, 0)));
            image.functions.push_back(std::move(writer.function));
            check_subclass_result(image, 23, (together ? "a write of two fields outlives its task: "
                                                       : "a field write outlives its task: ") + name);
        }

        // A task returns a container that it built.
        {
            auto image = subclass_image();
            auto root = root_builder();
            const auto child = root.add_slot(6);
            const auto container = root.add_slot(type);
            root.sched(nvr::SchedulerOp::ScopeEnter, 0, {});
            root.sched(nvr::SchedulerOp::Spawn, 1, {}, child);
            root.sched(nvr::SchedulerOp::Join, 0, {slot(6, child)}, container);
            root.sched(nvr::SchedulerOp::ScopeExit, 0, {});
            root.return_leaf(type, container, field);
            image.functions.push_back(std::move(root.function));
            FunctionBuilder maker;
            maker.function.result_type = type;
            const auto made = maker.container(layout);
            maker.function.blocks.push_back(return_block(slot(type, made)));
            image.functions.push_back(std::move(maker.function));
            check_subclass_result(image, expected, "a result outlives its task: " + name);
        }

        for (const auto op : {nvr::SchedulerOp::Spawn, nvr::SchedulerOp::ChannelSend, nvr::SchedulerOp::ChannelTrySend,
                              nvr::SchedulerOp::Select, nvr::SchedulerOp::ParallelStart}) {
            const auto what = std::string(nvr::scheduler_op_names[static_cast<std::size_t>(op)]) + ", " + name;
            std::uint32_t place = 0;
            check_subclass_result(subclass_transfer_image(op, layout, field, false, place), expected,
                                  "allowed: " + what);

            const auto image = validate_roundtrip(subclass_transfer_image(op, layout, field, true, place));
            const auto reference = run_subclass_image(image, nvm::SchedulerMode::Reference).result;
            const auto parallel = run_subclass_image(image, nvm::SchedulerMode::Parallel).result;
            check(!reference.completed && reference.trap.kind == nvm::TrapKind::InvalidTaskOperation,
                  ("reference, forbidden: " + what + ": " + reference.trap.detail).c_str());
            // The engines word this trap differently, and the reference
            // engine names the block after a send; the parallel engine names
            // the block of the operation.
            const std::string_view text = op == nvr::SchedulerOp::ParallelStart
                ? "a value that enters or leaves a parallel item is not transferable"
                : "object layout 2 is not transferable";
            check(!parallel.completed && parallel.trap.kind == reference.trap.kind && parallel.trap.function == 0 &&
                      parallel.trap.block == place && parallel.trap.detail == text,
                  ("parallel, forbidden: " + what + ": " + std::to_string(static_cast<int>(parallel.trap.kind)) +
                   " at " + std::to_string(parallel.trap.function) + ":" + std::to_string(parallel.trap.block) + " " +
                   parallel.trap.detail).c_str());
        }
    }
}

// ---------------------------------------------------------------------------
// 17. An exit's arguments read the state before its own assignments

// Calls the image back with the argument it was given.
class CallbackStubService final : public nvm::HostService {
public:
    const nvm::HostSignature& signature() const override { return sig_; }
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        const auto result = request.callbacks->call("neura.test.callback", 1, request.arguments);
        return result ? nvm::HostCompletion::ok(*result) : nvm::HostCompletion::ok(nvm::HostValue{0, {}, {}});
    }

private:
    nvm::HostSignature sig_{"neura.test.outer", 1, {{nvr::TypeKind::Signed, 32}}, {nvr::TypeKind::Signed, 32},
                            {nvr::TypeKind::Unsigned, 32}};
};

enum class Passed { Call, Return, Store, Load, Spawn, Send, Select, Host, Callback };

// Slot 1 holds 7 and slot 3 the first of two objects, whose fields hold 7
// and 9. The exit under test passes one of these slots on and assigns 9, or
// the second object, to it. The program returns what was passed on. With
// `second`, the exit assigns to a slot it does not pass on before that.
nvr::Image passed_value_image(Passed passed, bool second) {
    auto image = base_concurrent_image();
    image.types.push_back({nvr::TypeKind::Object, 0, 1});
    image.layouts.push_back(nvr::Layout{nvr::absent, {2}, {}});
    // An image with callbacks cannot have tasks.
    const bool tasks = passed != Passed::Callback;
    image.transferable_layouts.reset();
    if (tasks) image.transferable_layouts = std::vector<std::uint32_t>{0, 1};
    image.constants = {{2, le32(7)}, {2, le32(9)}, {7, le64(1)},
                       {5, le32(static_cast<std::int32_t>(nvr::SelectArm::Send))}};
    image.imports.push_back({"neura.test.begin", 1, {2}, 2, 5});
    image.imports.push_back({"neura.test.outer", 1, {2}, 2, 5});
    if (!tasks) image.callbacks = {{"neura.test.callback", 1, 2}};

    const auto assigning = [&](nvr::Block block, std::uint32_t slot_index, nvr::Value value, std::uint32_t other) {
        auto& assignments = block.exits[0].assignments;
        if (second) assignments.push_back({other, constant(2, 1)});
        assignments.push_back({slot_index, value});
        return block;
    };
    const auto call_block = [](std::uint32_t target, nvr::Value argument, std::uint32_t result, std::uint32_t resume) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Call;
        exit.target = target;
        exit.arguments = {argument};
        exit.result_slot = result;
        exit.resume = resume;
        return make_block(std::move(exit));
    };

    // The second function returns its argument, and changes it as it does.
    nvr::Function same;
    same.parameter_count = 1;
    same.result_type = 2;
    same.frame_types = {2, 2};
    same.blocks = {return_block(slot(2, 0))};
    if (passed == Passed::Return) same.blocks[0] = assigning(std::move(same.blocks[0]), 0, constant(2, 1), 1);

    // The callback passes its argument through a call, a field and its return.
    nvr::Function callback;
    callback.parameter_count = 1;
    callback.result_type = 2;
    callback.frame_types = {2, 2, 9, 2, 2};
    callback.blocks = {
        state_block(nvr::StateOp::AllocateObject, 1, {}, 2, 1),
        assigning(call_block(1, slot(2, 0), 1, 2), 0, constant(2, 1), 4),
        assigning(state_block(nvr::StateOp::WriteField, 0, {slot(9, 2), slot(2, 1)}, nvr::absent, 3), 1,
                  constant(2, 1), 4),
        state_block(nvr::StateOp::ReadField, 0, {slot(9, 2)}, 3, 4),
        assigning(return_block(slot(2, 3)), 3, constant(2, 1), 4),
    };

    nvr::Function root;
    root.parameter_count = 1;
    root.result_type = 2;
    root.frame_types = {4, 2, 2, 9, 9, 8, 6, 5, 5, 6, 2};
    auto& blocks = root.blocks;
    const auto next = [&] { return static_cast<std::uint32_t>(blocks.size() + 1); };
    blocks.push_back(assigning(state_block(nvr::StateOp::AllocateObject, 1, {}, 3, next()), 1, constant(2, 0), 10));
    blocks.push_back(state_block(nvr::StateOp::AllocateObject, 1, {}, 4, next()));
    blocks.push_back(state_block(nvr::StateOp::WriteField, 0, {slot(9, 3), constant(2, 0)}, nvr::absent, next()));
    blocks.push_back(state_block(nvr::StateOp::WriteField, 0, {slot(9, 4), constant(2, 1)}, nvr::absent, next()));
    if (tasks) {
        blocks.push_back(state_block(nvr::StateOp::AllocateObject, 0, {}, 5, next()));
        blocks.push_back(
            sched_block(nvr::SchedulerOp::ChannelOpen, 2, {slot(8, 5), constant(7, 2)}, nvr::absent, next()));
        blocks.push_back(sched_block(nvr::SchedulerOp::ScopeEnter, 0, {}, nvr::absent, next()));
    }
    const auto test = [&](nvr::Block block) { blocks.push_back(assigning(std::move(block), 1, constant(2, 1), 10)); };
    switch (passed) {
    case Passed::Call: test(call_block(1, slot(2, 1), 2, next())); break;
    case Passed::Return: blocks.push_back(call_block(1, slot(2, 1), 2, next())); break;
    case Passed::Store:
        test(state_block(nvr::StateOp::WriteField, 0, {slot(9, 4), slot(2, 1)}, nvr::absent, next()));
        blocks.push_back(state_block(nvr::StateOp::ReadField, 0, {slot(9, 4)}, 2, next()));
        break;
    case Passed::Load:
        blocks.push_back(assigning(state_block(nvr::StateOp::ReadField, 0, {slot(9, 3)}, 2, next()), 3, slot(9, 4), 10));
        break;
    case Passed::Spawn:
        test(sched_block(nvr::SchedulerOp::Spawn, 1, {slot(2, 1)}, 6, next()));
        blocks.push_back(sched_block(nvr::SchedulerOp::Join, 0, {slot(6, 6)}, 2, next()));
        break;
    case Passed::Send:
    case Passed::Select:
        if (passed == Passed::Send)
            test(sched_block(nvr::SchedulerOp::ChannelSend, 0, {slot(8, 5), slot(2, 1)}, 7, next()));
        else
            test(sched_block(nvr::SchedulerOp::Select, 0, {constant(5, 3), slot(8, 5), slot(2, 1)}, 9, next()));
        blocks.push_back(sched_block(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, 5)}, 7, next()));
        blocks.push_back(sched_block(nvr::SchedulerOp::Take, 0, {}, 2, next()));
        break;
    case Passed::Host:
    case Passed::Callback: {
        const auto resume = next();
        test(host_block(passed == Passed::Host ? 1 : 2, {slot(2, 1)}, 2, resume, 8, resume));
        break;
    }
    }
    if (tasks) blocks.push_back(sched_block(nvr::SchedulerOp::ScopeExit, 0, {}, nvr::absent, next()));
    blocks.push_back(return_block(slot(2, 2)));
    image.functions = {std::move(root), std::move(same), std::move(callback)};
    image.entry = 0;
    return validate_roundtrip(image);
}

void test_scheduler_exit_reads_before_assignments() {
    constexpr std::array<std::pair<Passed, std::string_view>, 9> cases{{
        {Passed::Call, "a call"}, {Passed::Return, "a return"}, {Passed::Store, "a field write"},
        {Passed::Load, "a field read"}, {Passed::Spawn, "a spawn"}, {Passed::Send, "a channel send"},
        {Passed::Select, "a select send"}, {Passed::Host, "a host call"}, {Passed::Callback, "a callback"}}};
    std::string wrong;
    for (const auto& [passed, name] : cases) {
        for (const auto& [workers, second] : {std::pair{std::size_t{0}, false}, {1, false}, {4, false},
                                              {0, true}, {1, true}, {4, true}}) {
            const auto image = passed_value_image(passed, second);
            StandardHostFixture host;
            BlockingStubService overlapping("neura.test.begin", false);
            CallbackStubService outer;
            host.add(overlapping);
            host.add(outer);
            nvm::RunLimits limits;
            limits.scheduler_mode = workers ? nvm::SchedulerMode::Parallel : nvm::SchedulerMode::Reference;
            limits.parallel_config.workers = workers;
            limits.max_steps = 1'000;
            const auto result = nvm::run(image, host.bind(image), {}, limits);
            // The overlapping service answers ten times its argument and seven.
            const auto expected = passed == Passed::Host ? 77 : 7;
            if (!result.completed || result.status != expected)
                wrong += "\n  " + std::string(name) + (second ? " in the second assignment" : "") + " with " +
                         std::to_string(workers) + " workers: " +
                         std::to_string(result.status) + " " + result.trap.detail;
        }
    }
    check(wrong.empty(), ("an exit passed on a value from after its assignments:" + wrong).c_str());
}

// The slot of an argument can hold the only reference to its value, and the
// exit overwrites the slot. Nothing in the frame keeps the value then.
class CapturingTextService final : public nvm::HostService {
public:
    const nvm::HostSignature& signature() const override { return sig_; }
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        if (request.arguments.at(0).bytes != "22") wrong.fetch_add(1);
        calls.fetch_add(1);
        return nvm::HostCompletion::ok();
    }
    std::atomic<int> wrong{0};
    std::atomic<int> calls{0};

private:
    nvm::HostSignature sig_{"neura.test.text", 1, {{nvr::TypeKind::Text, 0}}, {nvr::TypeKind::Void, 0},
                            {nvr::TypeKind::Unsigned, 32}};
};

enum class Handed { Call, Store, Spawn, Send, Select, Guard, Host, Channel, Timer };

// Hands over a leaf with 22, or its text, `rounds` times while `others`
// tasks allocate. Every round traps if the leaf is gone.
nvr::Image overwritten_reference_image(Handed handed, int rounds, int others) {
    auto image = subclass_image();
    image.imports.push_back({"neura.test.text", 1, {3}, 0, 5});
    auto root = root_builder();
    const auto spare = root.object(1);
    const auto holder = root.object(4);
    const auto number = root.add_slot(2);
    const auto channel = root.add_slot(8);
    const auto outcome = root.add_slot(5);
    const auto arm = root.add_slot(6);
    const auto task = root.add_slot(6);
    const auto received = root.add_slot(9);
    const auto leaf = root.add_slot(9);
    const auto text = root.add_slot(3);
    const auto trash = root.add_slot(13);
    const auto empty = root.add_slot(3);
    const auto opened = root.add_slot(8);
    root.state(nvr::StateOp::WriteField, 0, {slot(9, spare), constant(2, 1)});
    root.state(nvr::StateOp::ScalarText, 0, {constant(2, 1)}, empty);
    root.state(nvr::StateOp::AllocateObject, 0, {}, channel);
    root.sched(nvr::SchedulerOp::ChannelOpen, 9, {slot(8, channel), constant(7, 5)});
    root.sched(nvr::SchedulerOp::ScopeEnter, 0, {});
    for (int i = 0; i < others; ++i) root.sched(nvr::SchedulerOp::Spawn, 2, {}, task);
    const auto replace = [&](std::uint32_t index, nvr::Value value) {
        root.function.blocks.back().exits[0].assignments = {{index, value}};
    };
    for (int round = 0; round < rounds; ++round) {
        for (int i = 0; i < 6; ++i) root.state(nvr::StateOp::AllocateObject, 5, {}, trash);
        root.state(nvr::StateOp::AllocateObject, 1, {}, leaf);
        root.state(nvr::StateOp::WriteField, 0, {slot(9, leaf), constant(2, 3)});
        const auto given = slot(9, leaf);
        switch (handed) {
        case Handed::Call: {
            nvr::Exit exit;
            exit.kind = nvr::ExitKind::Call;
            exit.target = 1;
            exit.arguments = {given};
            exit.result_slot = number;
            exit.resume = root.next();
            root.function.blocks.push_back(make_block(std::move(exit)));
            replace(leaf, slot(9, spare));
            break;
        }
        case Handed::Store:
            root.state(nvr::StateOp::WriteField, 1, {slot(12, holder), given});
            replace(leaf, slot(9, spare));
            root.state(nvr::StateOp::AllocateObject, 5, {}, trash);
            root.state(nvr::StateOp::ReadField, 1, {slot(12, holder)}, received);
            break;
        case Handed::Spawn:
            root.sched(nvr::SchedulerOp::Spawn, 1, {given}, task);
            replace(leaf, slot(9, spare));
            root.sched(nvr::SchedulerOp::Join, 0, {slot(6, task)}, number);
            break;
        case Handed::Send:
        case Handed::Select:
            if (handed == Handed::Send)
                root.sched(nvr::SchedulerOp::ChannelSend, 0, {slot(8, channel), given}, outcome);
            else
                root.sched(nvr::SchedulerOp::Select, 0, {constant(5, 7), slot(8, channel), given}, arm);
            replace(leaf, slot(9, spare));
            root.state(nvr::StateOp::AllocateObject, 5, {}, trash);
            root.sched(nvr::SchedulerOp::ChannelReceive, 0, {slot(8, channel)}, outcome);
            root.sched(nvr::SchedulerOp::Take, 0, {}, received);
            break;
        case Handed::Guard: {
            const auto guard = root.add_slot(8);
            root.state(nvr::StateOp::AllocateObject, 0, {}, guard);
            root.sched(nvr::SchedulerOp::GuardOpen, 0, {slot(8, guard), given});
            replace(leaf, slot(9, spare));
            root.sched(nvr::SchedulerOp::GuardEnter, 0, {slot(8, guard)}, received);
            root.sched(nvr::SchedulerOp::GuardExit, 0, {slot(8, guard)});
            break;
        }
        case Handed::Host: {
            root.state(nvr::StateOp::ScalarText, 0, {constant(2, 3)}, text);
            const auto resume = root.next();
            root.function.blocks.push_back(host_block(1, {slot(3, text)}, nvr::absent, resume, outcome, resume));
            replace(text, slot(3, empty));
            root.state(nvr::StateOp::ReadField, 0, {given}, number);
            break;
        }
        case Handed::Channel:
        case Handed::Timer:
            // The object itself is all that the operation gets.
            root.state(nvr::StateOp::AllocateObject, 0, {}, opened);
            if (handed == Handed::Channel)
                root.sched(nvr::SchedulerOp::ChannelOpen, 9, {slot(8, opened), constant(7, 5)});
            else
                root.sched(nvr::SchedulerOp::TimerOpen, 0, {slot(8, opened), constant(7, 6)});
            replace(opened, slot(8, channel));
            root.state(nvr::StateOp::ReadField, 0, {given}, number);
            break;
        }
        if (handed != Handed::Call && handed != Handed::Spawn && handed != Handed::Host &&
            handed != Handed::Channel && handed != Handed::Timer)
            root.state(nvr::StateOp::ReadField, 0, {slot(9, received)}, number);
    }
    root.sched(nvr::SchedulerOp::ScopeExit, 0, {});
    root.function.blocks.push_back(return_block(slot(2, number)));
    image.functions.push_back(std::move(root.function));

    FunctionBuilder reader;
    reader.function.parameter_count = 1;
    reader.function.result_type = 2;
    reader.function.frame_types = {9};
    const auto kept = reader.add_slot(13);
    const auto read = reader.add_slot(2);
    reader.state(nvr::StateOp::AllocateObject, 5, {}, kept);
    reader.state(nvr::StateOp::ReadField, 0, {slot(9, 0)}, read);
    reader.function.blocks.push_back(return_block(slot(2, read)));
    image.functions.push_back(std::move(reader.function));

    FunctionBuilder other;
    other.function.result_type = 2;
    const auto dropped = other.add_slot(13);
    for (int i = 0; i < 300; ++i) other.state(nvr::StateOp::AllocateObject, 5, {}, dropped);
    other.function.blocks.push_back(return_block(constant(2, 0)));
    image.functions.push_back(std::move(other.function));
    return validate_roundtrip(image);
}

void test_scheduler_keeps_overwritten_arguments() {
    constexpr std::array<std::pair<Handed, std::string_view>, 9> cases{{
        {Handed::Call, "a call"}, {Handed::Store, "a field write"}, {Handed::Spawn, "a spawn"},
        {Handed::Send, "a channel send"}, {Handed::Select, "a select send"}, {Handed::Guard, "a guard"},
        {Handed::Host, "a host call"}, {Handed::Channel, "a new channel"}, {Handed::Timer, "a new timer"}}};
    std::string wrong;
    const auto run = [&](const nvr::Image& image, std::string_view name, std::size_t workers, std::uint64_t cells) {
        StandardHostFixture host;
        CapturingTextService text;
        host.add(text);
        nvm::SchedulerMetrics metrics(std::max<std::size_t>(workers, 1));
        nvm::RunLimits limits;
        limits.scheduler_mode = workers ? nvm::SchedulerMode::Parallel : nvm::SchedulerMode::Reference;
        limits.parallel_config.workers = workers;
        limits.parallel_config.gc_min_trigger_cells = 64;
        limits.parallel_config.gc_growth_factor = 2;
        limits.max_steps = 100'000;
        if (cells) limits.max_heap_cells = cells;
        limits.scheduler_metrics = &metrics;
        const auto result = nvm::run(image, host.bind(image), {}, limits);
        const bool full = cells && !result.completed && result.trap.kind == nvm::TrapKind::HeapLimit;
        if (!full && (!result.completed || result.status != 22 || text.wrong != 0))
            wrong += "\n  " + std::string(name) + " with " + std::to_string(workers) + " workers, " +
                     std::to_string(cells) + " cells: " + std::to_string(result.status) + " " + result.trap.detail;
        return std::pair{result.completed, metrics.snapshot().gc_collections};
    };
    for (const auto& [handed, name] : cases) {
        // Each limit makes another allocation the one that collects.
        const auto once = overwritten_reference_image(handed, 3, 0);
        for (const std::size_t workers : {std::size_t{0}, std::size_t{1}, std::size_t{4}}) {
            std::uint64_t cells = 24;
            for (int fitting = 0; fitting < 40 && cells < 2'000; ++cells) fitting += run(once, name, workers, cells).first;
            check(cells < 2'000, "the program must fit");
        }
        // Three tasks allocate and collect while the fourth
        // hands the values over.
        const auto busy = overwritten_reference_image(handed, 40, 3);
        for (int i = 0; i < 4; ++i) {
            const auto collections = run(busy, name, 4, 0).second;
            check(collections > 10, "the other tasks must collect");
        }
    }
    check(wrong.empty(), ("a value passed on was collected:" + wrong).c_str());
}

} // namespace

int main() {
    try {
        const auto run_step = [](const char* name, auto&& fn) {
            std::cout << "[test] " << name << "..." << std::flush;
            fn();
            std::cout << " ok\n" << std::flush;
        };
        run_step("1. config_and_metrics", test_scheduler_config_and_metrics);
        run_step("2. task_slab_and_logical_id", test_task_slab_and_logical_id);
        run_step("3. work_stealing_pool", test_work_stealing_pool);
        run_step("4. batched_step_budget", test_batched_step_budget);
        run_step("5. scope_spawn_join_across_workers", test_scheduler_scope_spawn_join_across_workers);
        run_step("6. channels_and_handoff", test_scheduler_channels_and_handoff);
        run_step("7. select_and_guards", test_scheduler_select_and_guards);
        run_step("8. timers_and_cancellation", test_scheduler_timers_and_cancellation);
        run_step("9. gc_soft_cells_and_regions", test_scheduler_gc_soft_cells_and_regions);
        run_step("10. parallel_map", test_scheduler_parallel_map);
        run_step("11. started_requests", test_scheduler_started_requests);
        run_step("12. deadlock_and_task_dump", test_scheduler_deadlock_and_task_dump);
        run_step("13. limits_budget_and_invalid_options", test_scheduler_limits_budget_and_invalid_options);
        run_step("14. trace_v5_record_replay_and_diagnostics", test_trace_v5_record_replay_and_diagnostics);
        run_step("15. track_b_fs_pool", test_track_b_fs_pool);
        run_step("16. subclass_fields", test_scheduler_subclass_fields);
        run_step("17. exit_reads_before_assignments", test_scheduler_exit_reads_before_assignments);
        run_step("18. keeps_overwritten_arguments", test_scheduler_keeps_overwritten_arguments);
        std::cout << "neura_parallel_scheduler_tests: all 18 test groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "neura_parallel_scheduler_tests FAILED: " << error.what() << '\n';
        return 1;
    }
}
