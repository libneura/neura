#include "nvm/scheduler_config.hpp"
#include "nvm/machine.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef __linux__
#include <sched.h>
#endif

namespace neura::nvm {

namespace {

std::optional<std::string> read_small_text_file(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return std::nullopt;
    }
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return content;
}

std::string_view trim_ws(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

std::optional<std::uint64_t> parse_u64(std::string_view token) noexcept {
    token = trim_ws(token);
    if (token.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto* begin = token.data();
    const auto* end = begin + token.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::int64_t> parse_i64(std::string_view token) noexcept {
    token = trim_ws(token);
    if (token.empty()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const auto* begin = token.data();
    const auto* end = begin + token.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

#ifdef __linux__
std::optional<std::size_t> detect_affinity_cpus() noexcept {
    // Handle hosts with >1024 CPUs using dynamically sized cpu_set_t.
    for (int max_cpus = 1024; max_cpus <= 65536; max_cpus *= 2) {
        cpu_set_t* set = CPU_ALLOC(static_cast<std::size_t>(max_cpus));
        if (!set) {
            return std::nullopt;
        }
        const std::size_t size = CPU_ALLOC_SIZE(static_cast<std::size_t>(max_cpus));
        CPU_ZERO_S(size, set);
        const int rc = ::sched_getaffinity(0, size, set);
        if (rc == 0) {
            const int count = CPU_COUNT_S(size, set);
            CPU_FREE(set);
            if (count > 0) {
                return static_cast<std::size_t>(count);
            }
            return std::nullopt;
        }
        const int err = errno;
        CPU_FREE(set);
        if (err != EINVAL) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::string> current_cgroup_v2_rel_path() {
    auto proc_cgroup = read_small_text_file("/proc/self/cgroup");
    if (!proc_cgroup) {
        return std::nullopt;
    }
    std::string_view view(*proc_cgroup);
    while (!view.empty()) {
        const auto nl = view.find('\n');
        const auto line = trim_ws(nl == std::string_view::npos ? view : view.substr(0, nl));
        view = (nl == std::string_view::npos) ? std::string_view{} : view.substr(nl + 1);
        if (line.starts_with("0::")) {
            auto rel = trim_ws(line.substr(3));
            if (rel.empty() || rel.front() != '/') {
                return std::string("/");
            }
            return std::string(rel);
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> detect_cgroup_quota_cpus() {
    namespace fs = std::filesystem;
    std::optional<std::size_t> best;
    const auto update_best = [&](std::optional<std::size_t> candidate) {
        if (candidate && *candidate > 0) {
            best = best ? std::min(*best, *candidate) : *candidate;
        }
    };

    const fs::path cgroup_root("/sys/fs/cgroup");
    if (auto rel = current_cgroup_v2_rel_path()) {
        fs::path cur = cgroup_root;
        if (*rel != "/") {
            cur /= rel->substr(1);
        }
        std::error_code ec;
        while (fs::exists(cur, ec)) {
            if (auto content = read_small_text_file(cur / "cpu.max")) {
                update_best(parse_cgroup_v2_cpu_max(*content));
            }
            if (auto cpuset = read_small_text_file(cur / "cpuset.cpus.effective")) {
                update_best(parse_cpuset_cpu_count(*cpuset));
            }
            if (cur == cgroup_root) {
                break;
            }
            auto parent = cur.parent_path();
            if (parent.empty() || parent == cur) {
                break;
            }
            cur = std::move(parent);
        }
    }

    if (!best) {
        for (const char* dir : {"/sys/fs/cgroup/cpu", "/sys/fs/cgroup/cpu,cpuacct"}) {
            auto quota_text = read_small_text_file(fs::path(dir) / "cpu.cfs_quota_us");
            auto period_text = read_small_text_file(fs::path(dir) / "cpu.cfs_period_us");
            if (quota_text && period_text) {
                auto quota = parse_i64(*quota_text);
                auto period = parse_i64(*period_text);
                if (quota && period && *quota > 0 && *period > 0) {
                    const auto cpus = static_cast<std::size_t>(1 + (*quota - 1) / *period);
                    update_best(std::max<std::size_t>(1, cpus));
                }
            }
        }
    }
    return best;
}
#endif // __linux__

} // namespace

ParallelSchedulerConfig ParallelSchedulerConfig::normalized() const noexcept {
    ParallelSchedulerConfig out = *this;
    if (out.worker_step_quantum == 0) {
        out.worker_step_quantum = 1;
    }
    if (out.global_queue_capacity < 16) {
        out.global_queue_capacity = 16;
    }
    if (out.local_deque_capacity < 16) {
        out.local_deque_capacity = 16;
    }
    if (out.global_poll_interval == 0) {
        out.global_poll_interval = 1;
    }
    if (out.gc_soft_eviction_trigger_pct == 0 || out.gc_soft_eviction_trigger_pct > 100) {
        out.gc_soft_eviction_trigger_pct = 85;
    }
    if (out.gc_min_trigger_cells < 64) {
        out.gc_min_trigger_cells = 64;
    }
    if (out.gc_growth_factor < 2) {
        out.gc_growth_factor = 2;
    }
    if (out.max_in_flight_host_commands == 0) {
        out.max_in_flight_host_commands = 64;
    }
    if (out.trace_chunk_events == 0) {
        out.trace_chunk_events = 256;
    }
    return out;
}

std::string_view to_string(SchedulerMode mode) noexcept {
    switch (mode) {
    case SchedulerMode::Auto:
        return "auto";
    case SchedulerMode::Reference:
        return "reference";
    case SchedulerMode::Parallel:
        return "parallel";
    }
    return "reference";
}

std::string_view to_string(TraceRecordingPolicy policy) noexcept {
    switch (policy) {
    case TraceRecordingPolicy::Full:
        return "full";
    case TraceRecordingPolicy::Redacted:
        return "redacted";
    case TraceRecordingPolicy::MetadataOnly:
        return "metadata-only";
    }
    return "full";
}

std::string_view to_string(TraceOverflowPolicy policy) noexcept {
    switch (policy) {
    case TraceOverflowPolicy::FailRun:
        return "fail";
    case TraceOverflowPolicy::DropOptional:
        return "drop-optional";
    case TraceOverflowPolicy::Truncate:
        return "truncate";
    }
    return "fail";
}

std::optional<SchedulerMode> parse_scheduler_mode(std::string_view text) noexcept {
    text = trim_ws(text);
    if (text == "auto") return SchedulerMode::Auto;
    if (text == "reference") {
        return SchedulerMode::Reference;
    }
    if (text == "parallel") {
        return SchedulerMode::Parallel;
    }
    return std::nullopt;
}

std::optional<TraceRecordingPolicy> parse_trace_recording_policy(std::string_view text) noexcept {
    text = trim_ws(text);
    if (text == "full") {
        return TraceRecordingPolicy::Full;
    }
    if (text == "redacted") {
        return TraceRecordingPolicy::Redacted;
    }
    if (text == "metadata" || text == "metadata-only") {
        return TraceRecordingPolicy::MetadataOnly;
    }
    return std::nullopt;
}

std::optional<TraceOverflowPolicy> parse_trace_overflow_policy(std::string_view text) noexcept {
    text = trim_ws(text);
    if (text == "fail" || text == "fail-run") {
        return TraceOverflowPolicy::FailRun;
    }
    if (text == "drop" || text == "drop-optional") {
        return TraceOverflowPolicy::DropOptional;
    }
    if (text == "truncate") {
        return TraceOverflowPolicy::Truncate;
    }
    return std::nullopt;
}

std::optional<std::size_t> parse_cgroup_v2_cpu_max(std::string_view content) noexcept {
    content = trim_ws(content);
    if (content.empty()) {
        return std::nullopt;
    }
    const auto sep = content.find_first_of(" \t");
    if (sep == std::string_view::npos) {
        return std::nullopt;
    }
    const auto quota_tok = trim_ws(content.substr(0, sep));
    const auto period_tok = trim_ws(content.substr(sep + 1));
    if (quota_tok == "max") {
        return std::nullopt;
    }
    auto quota = parse_u64(quota_tok);
    auto period = parse_u64(period_tok);
    if (!quota || !period || *quota == 0 || *period == 0) {
        return std::nullopt;
    }
    const std::uint64_t cpus = 1 + (*quota - 1) / *period;
    return static_cast<std::size_t>(std::max<std::uint64_t>(1, cpus));
}

std::optional<std::size_t> parse_cpuset_cpu_count(std::string_view content) noexcept {
    content = trim_ws(content);
    if (content.empty()) {
        return std::nullopt;
    }
    std::size_t count = 0;
    while (!content.empty()) {
        const auto comma = content.find(',');
        const auto part = trim_ws(comma == std::string_view::npos ? content : content.substr(0, comma));
        content = (comma == std::string_view::npos) ? std::string_view{} : content.substr(comma + 1);
        if (part.empty()) {
            continue;
        }
        const auto dash = part.find('-');
        if (dash == std::string_view::npos) {
            if (!parse_u64(part) || count == SIZE_MAX) {
                return std::nullopt;
            }
            ++count;
        } else {
            auto lo = parse_u64(part.substr(0, dash));
            auto hi = parse_u64(part.substr(dash + 1));
            if (!lo || !hi || *hi < *lo || *hi - *lo >= SIZE_MAX - count) {
                return std::nullopt;
            }
            count += static_cast<std::size_t>(*hi - *lo + 1);
        }
    }
    return count > 0 ? std::optional<std::size_t>(count) : std::nullopt;
}

std::size_t detect_effective_worker_count() noexcept {
    std::size_t result = std::thread::hardware_concurrency();
#ifdef __linux__
    if (auto affinity = detect_affinity_cpus()) {
        result = result > 0 ? std::min(result, *affinity) : *affinity;
    }
    if (auto quota = detect_cgroup_quota_cpus()) {
        result = result > 0 ? std::min(result, *quota) : *quota;
    }
#endif
    return std::max<std::size_t>(1, result);
}

std::size_t resolve_worker_count(const ParallelSchedulerConfig& config) noexcept {
    if (config.workers > 0) {
        return config.workers;
    }
    return detect_effective_worker_count();
}

// Recognize short, self-contained arithmetic loops. A loop that only
// advances its counter between channel operations is not evidence of
// independent compute work. Bound the search even on a dense graph.
static bool compute_loop(const nvr::Function& fn) {
    using Kind = nvr::ExitKind;
    for (std::size_t end = 0; end < fn.blocks.size(); ++end) {
        for (const auto& edge : fn.blocks[end].exits) {
            if (edge.kind != Kind::Continue || !edge.poll || edge.resume >= end) continue;
            struct Visit { std::uint32_t block; bool work; };
            std::array<Visit, 32> pending;
            pending[0] = {edge.resume, false};
            std::size_t head = 0, tail = 1;
            while (head < tail) {
                const auto [block, work] = pending[head++];
                if (block == end && work) return true;
                if (block >= end) continue;
                for (const auto& step : fn.blocks[block].exits) {
                    if (tail == pending.size()) break;
                    if (step.kind != Kind::Continue || step.poll || step.resume <= block) continue;
                    const bool computes = std::ranges::any_of(step.assignments, [](const auto& assignment) {
                        return assignment.value.kind == nvr::ValueKind::Lanes;
                    });
                    pending[tail++] = {step.resume, work || computes};
                }
            }
        }
    }
    return false;
}

// Marks the nodes of a directed graph that lie on a cycle (Tarjan's
// algorithm with an explicit stack, so a deep graph cannot exhaust the
// host's).
static std::vector<char> on_cycle(const std::vector<std::vector<std::uint32_t>>& edges) {
    struct Visit { std::uint32_t node; std::size_t edge; };
    constexpr std::uint32_t none = UINT32_MAX;
    const auto count = edges.size();
    std::vector<char> cyclic(count, 0), open(count, 0);
    std::vector<std::uint32_t> order(count, none), low(count, 0), component;
    std::vector<Visit> visits;
    std::uint32_t next = 0;
    const auto enter = [&](std::uint32_t node) {
        order[node] = low[node] = next++;
        open[node] = 1;
        component.push_back(node);
        visits.push_back({node, 0});
    };
    for (std::uint32_t root = 0; root < count; ++root) {
        if (order[root] != none) continue;
        enter(root);
        while (!visits.empty()) {
            const auto node = visits.back().node;
            if (visits.back().edge < edges[node].size()) {
                const auto target = edges[node][visits.back().edge++];
                if (target == node) cyclic[node] = 1;
                if (order[target] == none) enter(target);
                else if (open[target]) low[node] = std::min(low[node], order[target]);
                continue;
            }
            visits.pop_back();
            if (!visits.empty()) low[visits.back().node] = std::min(low[visits.back().node], low[node]);
            if (low[node] != order[node]) continue;
            const bool several = component.back() != node;
            for (std::uint32_t member = none; member != node;) {
                member = component.back();
                component.pop_back();
                open[member] = 0;
                if (several) cyclic[member] = 1;
            }
        }
    }
    return cyclic;
}

// The operations that hand something to a task or collect it from one.
static bool passes_between_tasks(const nvr::Exit& exit) {
    using Op = nvr::SchedulerOp;
    if (exit.kind != nvr::ExitKind::Scheduler) return false;
    switch (exit.scheduler) {
    case Op::Spawn: case Op::Join: case Op::ChannelSend: case Op::ChannelReceive: case Op::ChannelTrySend:
    case Op::ChannelTryReceive: case Op::ParallelStart: case Op::ParallelFinish:
        return true;
    default:
        return false;
    }
}

// The functions that calls reach from `starts`, those included.
static std::vector<std::uint32_t> reached_by_calls(const nvr::Image& image, std::vector<std::uint32_t> starts) {
    std::vector<char> seen(image.functions.size(), 0);
    for (const auto f : starts) seen[f] = 1;
    for (std::size_t next = 0; next < starts.size(); ++next) {
        for (const auto& block : image.functions[starts[next]].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Call || seen[exit.target]) continue;
                seen[exit.target] = 1;
                starts.push_back(exit.target);
            }
        }
    }
    return starts;
}

// Whether the code that calls reach from `starts` can repeat a state
// operation: one in a loop or a recursion, or in a function called from one.
// The parallel engine takes the heap lock for each and runs none in native
// code, so such code is faster on the reference scheduler. An operation
// performed once, as reading a task's captures, does not matter.
// `coordinates`: a round that spawns, joins or uses a channel does not count
// as a repetition. The root task starts its tasks and collects their results
// in such loops, one round for each.
static bool repeats_state_operations(const nvr::Image& image, std::vector<std::uint32_t> starts, bool coordinates) {
    using Kind = nvr::ExitKind;
    const auto functions = reached_by_calls(image, std::move(starts));
    const auto count = image.functions.size();
    std::vector<std::vector<std::uint32_t>> calls(count);
    std::vector<char> passes(count, 0), repeated(count, 0), operates(count, 0);
    std::vector<std::uint32_t> pending;
    if (coordinates) {
        std::vector<std::vector<std::uint32_t>> callers(count);
        for (const auto f : functions) {
            for (const auto& block : image.functions[f].blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind == Kind::Call) callers[exit.target].push_back(f);
                    if (!passes_between_tasks(exit) || passes[f]) continue;
                    passes[f] = 1;
                    pending.push_back(f);
                }
            }
        }
        while (!pending.empty()) {
            const auto f = pending.back();
            pending.pop_back();
            for (const auto caller : callers[f]) {
                if (passes[caller]) continue;
                passes[caller] = 1;
                pending.push_back(caller);
            }
        }
    }
    const auto coordinating = [&](const nvr::Exit& exit) {
        return coordinates && (exit.kind == Kind::Call ? passes[exit.target] != 0 : passes_between_tasks(exit));
    };
    for (const auto f : functions) {
        const auto& blocks = image.functions[f].blocks;
        std::vector<std::vector<std::uint32_t>> flow(blocks.size());
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            for (const auto& exit : blocks[b].exits) {
                if (exit.kind == Kind::Return || exit.kind == Kind::Trap || exit.kind == Kind::MessageTrap ||
                    coordinating(exit)) continue;
                flow[b].push_back(exit.resume);
                if (exit.kind == Kind::Host) flow[b].push_back(exit.error_resume);
            }
        }
        const auto looped = on_cycle(flow);
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            for (const auto& exit : blocks[b].exits) {
                if (exit.kind == Kind::State) {
                    if (looped[b]) return true;
                    operates[f] = 1;
                } else if (exit.kind == Kind::Call && !coordinating(exit)) {
                    calls[f].push_back(exit.target);
                    if (looped[b]) repeated[exit.target] = 1;
                }
            }
        }
    }
    const auto recursive = on_cycle(calls);
    for (std::uint32_t f = 0; f < count; ++f) {
        if (recursive[f]) repeated[f] = 1;
        if (repeated[f]) pending.push_back(f);
    }
    while (!pending.empty()) {
        const auto f = pending.back();
        pending.pop_back();
        if (operates[f]) return true;
        for (const auto target : calls[f]) {
            if (repeated[target]) continue;
            repeated[target] = 1;
            pending.push_back(target);
        }
    }
    return false;
}

// TRNS also occurs in timer-only and map-only images. Inspect spawn
// targets and the functions called directly by their capture wrappers.
// Repeated spawns or recursive calls do not repeat the analysis.
static bool has_worker_loop(const nvr::Image& image) {
    using Kind = nvr::ExitKind;
    enum : unsigned char { Spawn = 1, Body = 2 };
    std::vector<unsigned char> flags(image.functions.size());
    std::vector<std::uint32_t> spawned;
    for (const auto& fn : image.functions) {
        for (const auto& block : fn.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != Kind::Scheduler) continue;
                using Op = nvr::SchedulerOp;
                // Timer, cancellation and request races remain opt-in.
                // A second worker can change their externally visible order.
                if (exit.scheduler == Op::ScopeCancel || exit.scheduler == Op::ScopeSetDeadline ||
                    exit.scheduler == Op::TimerOpen || exit.scheduler == Op::Select ||
                    nvr::is_request_operation(exit.scheduler)) return false;
                if (exit.scheduler == Op::Spawn && !(flags[exit.target] & Spawn)) {
                    flags[exit.target] |= Spawn;
                    spawned.push_back(exit.target);
                }
            }
        }
    }
    for (std::size_t f = 0; f < flags.size(); ++f) {
        if (!(flags[f] & Spawn)) continue;
        for (const auto& block : image.functions[f].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == Kind::Call) flags[exit.target] |= Body;
            }
        }
    }
    for (std::size_t f = 0; f < flags.size(); ++f) {
        if (!flags[f] || !compute_loop(image.functions[f])) continue;
        return !repeats_state_operations(image, std::move(spawned), false) &&
               !repeats_state_operations(image, {image.entry}, true);
    }
    return false;
}

void resolve_auto_scheduler(const nvr::Image& image, RunLimits& limits) {
    if (limits.scheduler_mode != SchedulerMode::Auto) return;
    limits.scheduler_mode = SchedulerMode::Reference;
    if (limits.parallel_trace_recorder || limits.parallel_trace_replayer || limits.resource_budget) {
        limits.scheduler_mode = SchedulerMode::Parallel;
        return;
    }
    if (!image.transferable_layouts || limits.max_tasks < 2 || limits.parallel_config.workers == 1 ||
        limits.chooser || limits.observer || limits.schedule || limits.graph_device ||
        limits.tier_shadow || limits.keep_regions_at_end || limits.observable_stream ||
        limits.parallel_workers != 1 || limits.scheduler_execution != SchedulerExecution::Reference ||
        limits.gc == GCMode::Concurrent || limits.background_heap_release || limits.verify_background_mark ||
        limits.verify_concurrent_object_mark || limits.channel_commit_observer || limits.join_commit_observer ||
        limits.scalar_pair_evidence || limits.prepared_spawn_evidence || limits.host_scope_tracking ||
        limits.worker_heap_read_evidence || limits.reference_pair_reservation || limits.scoped_app_request_steps ||
        !has_worker_loop(image)) return;
    const auto workers = std::min<std::uint64_t>(resolve_worker_count(limits.parallel_config), limits.max_tasks);
    if (workers < 2) return;
    limits.parallel_config.workers = static_cast<std::size_t>(workers);
    limits.scheduler_mode = SchedulerMode::Parallel;
}

SchedulerMetrics::SchedulerMetrics(std::size_t workers)
    : workers_(std::max<std::size_t>(1, workers)) {}

void SchedulerMetrics::record_gc(std::uint64_t pause_ns,
                                 std::uint64_t reclaimed_cells,
                                 std::uint64_t evicted_soft) noexcept {
    gc_collections_.value.fetch_add(1, std::memory_order_relaxed);
    gc_cells_reclaimed_.value.fetch_add(reclaimed_cells, std::memory_order_relaxed);
    gc_soft_cells_evicted_.value.fetch_add(evicted_soft, std::memory_order_relaxed);
    gc_total_pause_ns_.value.fetch_add(pause_ns, std::memory_order_relaxed);
    auto current_max = gc_max_pause_ns_.value.load(std::memory_order_relaxed);
    while (pause_ns > current_max &&
           !gc_max_pause_ns_.value.compare_exchange_weak(current_max, pause_ns, std::memory_order_relaxed)) {
    }
}

SchedulerMetricsSnapshot SchedulerMetrics::snapshot() const noexcept {
    SchedulerMetricsSnapshot snap;
    snap.configured_workers = workers_.size();
    snap.active_workers = active_workers_.value.load(std::memory_order_relaxed);
    snap.runnable_tasks_approx = runnable_tasks_approx_.value.load(std::memory_order_relaxed);
    snap.live_tasks = live_tasks_.value.load(std::memory_order_relaxed);
    snap.parked_tasks = parked_tasks_.value.load(std::memory_order_relaxed);

    for (const auto& w : workers_) {
        snap.tasks_dispatched += w.tasks_dispatched.load(std::memory_order_relaxed);
        snap.steps_executed += w.steps_executed.load(std::memory_order_relaxed);
        snap.local_pops += w.local_pops.load(std::memory_order_relaxed);
        snap.global_pops += w.global_pops.load(std::memory_order_relaxed);
        snap.steals_attempted += w.steals_attempted.load(std::memory_order_relaxed);
        snap.steals_succeeded += w.steals_succeeded.load(std::memory_order_relaxed);
        snap.worker_parks += w.worker_parks.load(std::memory_order_relaxed);
        snap.worker_wakes += w.worker_wakes.load(std::memory_order_relaxed);
    }

    snap.tasks_spawned = tasks_spawned_.value.load(std::memory_order_relaxed);
    snap.tasks_completed = tasks_completed_.value.load(std::memory_order_relaxed);
    snap.tasks_cancelled = tasks_cancelled_.value.load(std::memory_order_relaxed);
    snap.tasks_faulted = tasks_faulted_.value.load(std::memory_order_relaxed);
    snap.channels_created = channels_created_.value.load(std::memory_order_relaxed);
    snap.channel_messages = channel_messages_.value.load(std::memory_order_relaxed);
    snap.selects_executed = selects_executed_.value.load(std::memory_order_relaxed);
    snap.timers_fired = timers_fired_.value.load(std::memory_order_relaxed);
    snap.guards_acquired = guards_acquired_.value.load(std::memory_order_relaxed);
    snap.guards_migrated = guards_migrated_.value.load(std::memory_order_relaxed);
    snap.host_requests_submitted = host_requests_submitted_.value.load(std::memory_order_relaxed);
    snap.host_requests_completed = host_requests_completed_.value.load(std::memory_order_relaxed);
    snap.parallel_map_batches = parallel_map_batches_.value.load(std::memory_order_relaxed);

    snap.gc_collections = gc_collections_.value.load(std::memory_order_relaxed);
    snap.gc_cells_reclaimed = gc_cells_reclaimed_.value.load(std::memory_order_relaxed);
    snap.gc_soft_cells_evicted = gc_soft_cells_evicted_.value.load(std::memory_order_relaxed);
    snap.gc_total_pause_ns = gc_total_pause_ns_.value.load(std::memory_order_relaxed);
    snap.gc_max_pause_ns = gc_max_pause_ns_.value.load(std::memory_order_relaxed);
    snap.region_private_allocs = region_private_allocs_.value.load(std::memory_order_relaxed);
    snap.region_publications = region_publications_.value.load(std::memory_order_relaxed);
    snap.region_bulk_reclaimed = region_bulk_reclaimed_.value.load(std::memory_order_relaxed);

    snap.trace_events_recorded = trace_events_recorded_.value.load(std::memory_order_relaxed);
    snap.trace_bytes_recorded = trace_bytes_recorded_.value.load(std::memory_order_relaxed);
    snap.trace_dropped_events = trace_dropped_events_.value.load(std::memory_order_relaxed);
    return snap;
}

std::string SchedulerMetrics::format_prometheus(std::string_view prefix) const {
    const auto s = snapshot();
    std::ostringstream out;
    const auto emit_gauge = [&](std::string_view name, std::string_view help, std::uint64_t val) {
        out << "# HELP " << prefix << name << ' ' << help << '\n'
            << "# TYPE " << prefix << name << " gauge\n"
            << prefix << name << ' ' << val << '\n';
    };
    const auto emit_counter = [&](std::string_view name, std::string_view help, std::uint64_t val) {
        out << "# HELP " << prefix << name << ' ' << help << '\n'
            << "# TYPE " << prefix << name << " counter\n"
            << prefix << name << ' ' << val << '\n';
    };

    emit_gauge("scheduler_workers_configured", "Configured worker threads", s.configured_workers);
    emit_gauge("scheduler_workers_active", "Currently executing worker threads", s.active_workers);
    emit_gauge("scheduler_runnable_tasks", "Approximate queued runnable tasks", s.runnable_tasks_approx);
    emit_gauge("scheduler_live_tasks", "Currently allocated live tasks", s.live_tasks);
    emit_gauge("scheduler_parked_tasks", "Currently parked tasks", s.parked_tasks);

    emit_counter("tasks_spawned_total", "Total tasks spawned", s.tasks_spawned);
    emit_counter("tasks_completed_total", "Total tasks completed", s.tasks_completed);
    emit_counter("tasks_cancelled_total", "Total tasks cancelled", s.tasks_cancelled);
    emit_counter("tasks_faulted_total", "Total tasks faulted", s.tasks_faulted);
    emit_counter("tasks_dispatched_total", "Total task dispatch slices", s.tasks_dispatched);
    emit_counter("steps_executed_total", "Total NVM steps executed", s.steps_executed);
    emit_counter("steals_attempted_total", "Total work-stealing attempts", s.steals_attempted);
    emit_counter("steals_succeeded_total", "Total successful work-stealing pops", s.steals_succeeded);
    emit_counter("worker_parks_total", "Total worker park sleeps", s.worker_parks);
    emit_counter("worker_wakes_total", "Total worker wakeups", s.worker_wakes);
    emit_counter("channels_created_total", "Total channels created", s.channels_created);
    emit_counter("channel_messages_total", "Total channel messages transferred", s.channel_messages);
    emit_counter("selects_executed_total", "Total select operations executed", s.selects_executed);
    emit_counter("timers_fired_total", "Total timers fired", s.timers_fired);
    emit_counter("guards_acquired_total", "Total dynamic guards acquired", s.guards_acquired);
    emit_counter("guards_migrated_total", "Total guard ownership migrations", s.guards_migrated);
    emit_counter("host_requests_submitted_total", "Total host requests submitted", s.host_requests_submitted);
    emit_counter("host_requests_completed_total", "Total host requests completed", s.host_requests_completed);
    emit_counter("parallel_map_batches_total", "Total Parallel.map work-helping batches", s.parallel_map_batches);
    emit_counter("gc_collections_total", "Total stop-the-world GC collections", s.gc_collections);
    emit_counter("gc_cells_reclaimed_total", "Total heap cells reclaimed by GC", s.gc_cells_reclaimed);
    emit_counter("gc_soft_cells_evicted_total", "Total soft cache cells evicted", s.gc_soft_cells_evicted);
    emit_counter("gc_pause_nanoseconds_total", "Cumulative stop-the-world GC pause nanoseconds", s.gc_total_pause_ns);
    emit_gauge("gc_max_pause_nanoseconds", "Maximum observed GC pause nanoseconds", s.gc_max_pause_ns);
    emit_counter("region_private_allocs_total", "Total task-private allocations", s.region_private_allocs);
    emit_counter("region_publications_total", "Total task-private objects promoted on publication", s.region_publications);
    emit_counter("region_bulk_reclaimed_total", "Total task-private objects bulk reclaimed", s.region_bulk_reclaimed);
    emit_counter("trace_events_recorded_total", "Total Trace v5 events recorded", s.trace_events_recorded);
    emit_counter("trace_bytes_recorded_total", "Total Trace v5 bytes recorded", s.trace_bytes_recorded);
    emit_counter("trace_dropped_events_total", "Total Trace v5 optional events dropped", s.trace_dropped_events);
    return out.str();
}

} // namespace neura::nvm
