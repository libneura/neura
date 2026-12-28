#include "nvm/parallel_scheduler.hpp"

#ifndef NEURA_WASM_RUNTIME

#include "kernels/kernel_binding.hpp"
#include "lift/evaluate.hpp"
#include "lift/lift.hpp"
#include "lift/lowered_block.hpp"
#include "nvm/channel_continuation.hpp"
#include "nvm/driver.hpp"
#include "nvm/heap.hpp"
#include "nvm/kernel_call.hpp"
#include "nvm/loop_program.hpp"
#include "nvm/parallel_item.hpp"
#include "nvm/mutator_rendezvous.hpp"
#include "nvm/parallel_frame_stack.hpp"
#include "nvm/run_support.hpp"
#include "nvm/scalar_text.hpp"
#include "nvm/step_budget.hpp"
#include "nvm/task_region.hpp"
#include "nvm/task_slab.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/work_stealing_pool.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef __linux__
#include <sys/eventfd.h>
#include <unistd.h>
#endif

namespace neura::nvm {

namespace {

constexpr std::uint64_t kTaskRecordHeapCells = 20;
constexpr std::uint64_t kScopeRecordHeapCells = 1;
constexpr std::uint64_t kChannelRecordHeapCells = 16;
constexpr std::uint64_t kTimerRecordHeapCells = 8;
constexpr std::uint64_t kGuardRecordHeapCells = 8;
constexpr std::uint64_t kStartedRequestHeapCells = 8;
constexpr std::uint64_t kParallelItemHeapCells = 8;
constexpr unsigned kMaxHostConvertDepth = 128;

std::uint64_t width_mask(unsigned width) noexcept {
    return width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1ULL;
}

std::uint64_t type_mask(const nvr::Type& type) noexcept {
    if (type.kind == nvr::TypeKind::Bool) return 1ULL;
    if (type.kind == nvr::TypeKind::Unsigned || type.kind == nvr::TypeKind::Signed ||
        type.kind == nvr::TypeKind::Float || type.kind == nvr::TypeKind::BFloat) {
        return width_mask(type.width);
    }
    return ~std::uint64_t{0};
}

ElementWidth heap_width(const nvr::Image& image, std::uint32_t element_type) {
    if (nvr::aggregate_components(image, element_type)) return ElementWidth::W8;
    const auto& t = image.types[element_type];
    if (nvr::is_reference(t.kind)) return ElementWidth::W8;
    const unsigned width = t.kind == nvr::TypeKind::Bool ? 8U : t.width;
    if (width <= 8) return ElementWidth::W1;
    if (width <= 16) return ElementWidth::W2;
    if (width <= 32) return ElementWidth::W4;
    return ElementWidth::W8;
}

bool byte_element_type(const nvr::Type& t) noexcept {
    return (t.kind == nvr::TypeKind::Unsigned || t.kind == nvr::TypeKind::Signed) && t.width == 8;
}

bool type_derives(const nvr::Image& image, std::uint32_t derived, std::uint32_t base) noexcept {
    if (derived == base) return true;
    if (derived >= image.layouts.size() || base >= image.layouts.size()) return false;
    std::uint32_t cur = derived;
    std::size_t guard = 0;
    while (cur != nvr::absent && cur < image.layouts.size() && guard < image.layouts.size()) {
        if (cur == base) return true;
        const auto& layout = image.layouts[cur];
        for (std::uint32_t iface : layout.interfaces) {
            if (iface == base || type_derives(image, iface, base)) return true;
        }
        cur = layout.parent;
        ++guard;
    }
    return false;
}

bool assignable_type(const nvr::Image& image, std::uint32_t actual, std::uint32_t expected) noexcept {
    if (actual == expected) return true;
    if (actual >= image.types.size() || expected >= image.types.size()) return false;
    const auto& a = image.types[actual];
    const auto& e = image.types[expected];
    if (a.kind != e.kind || a.width != e.width) return false;
    if (a.kind == nvr::TypeKind::Object) return type_derives(image, a.reference, e.reference);
    if (a.kind == nvr::TypeKind::Array || a.kind == nvr::TypeKind::List) {
        return a.reference == e.reference;
    }
    return true;
}

struct InternalFault : std::exception {
    TrapKind kind;
    std::uint32_t reason = 0;
    std::string detail;
    std::uint32_t function = nvr::absent;
    std::uint32_t block = nvr::absent;

    InternalFault(TrapKind k, std::string msg, std::uint32_t r = 0,
                  std::uint32_t fn = nvr::absent, std::uint32_t blk = nvr::absent)
        : kind(k), reason(r), detail(std::move(msg)), function(fn), block(blk) {}

    const char* what() const noexcept override { return detail.c_str(); }
};

[[noreturn]] void raise_fault(TrapKind kind, std::string detail, std::uint32_t reason = 0,
                              std::uint32_t fn = nvr::absent, std::uint32_t blk = nvr::absent) {
    throw InternalFault(kind, std::move(detail), reason, fn, blk);
}

bool utf8_byte_count_valid_slice(std::string_view text, std::size_t start, std::size_t end) noexcept {
    if (start > end || end > text.size()) return false;
    return nvr::valid_utf8(text.substr(start, end - start));
}

// Wakeable signal bridged to Coordinator PendingRequests loop so worker submissions
// and cancellations wake native waits without polling.
class CoordinatorWakeWork final : public BackgroundWork {
public:
    CoordinatorWakeWork() {
#ifdef __linux__
        efd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
    }
    ~CoordinatorWakeWork() override {
#ifdef __linux__
        if (efd_ >= 0) {
            ::close(efd_);
            efd_ = -1;
        }
#endif
    }

    CoordinatorWakeWork(const CoordinatorWakeWork&) = delete;
    CoordinatorWakeWork& operator=(const CoordinatorWakeWork&) = delete;

    void notify() noexcept {
        active_flag_.store(true, std::memory_order_release);
#ifdef __linux__
        if (efd_ >= 0) {
            const std::uint64_t one = 1;
            const auto ignored = ::write(efd_, &one, sizeof(one));
            (void)ignored;
        }
#endif
    }

    void drain() noexcept {
#ifdef __linux__
        if (efd_ >= 0) {
            std::uint64_t val = 0;
            while (::read(efd_, &val, sizeof(val)) > 0) {
            }
        }
#endif
        active_flag_.store(false, std::memory_order_release);
    }

    bool live() const override { return efd_ >= 0 || active_flag_.load(std::memory_order_acquire); }
    std::vector<PosixWait::Interest> interests() override {
        if (efd_ >= 0) return {{efd_, PosixWait::Events::Read}};
        return {};
    }
    std::int64_t wake_at(std::int64_t) override { return PendingOperation::no_deadline; }
    void run() override { drain(); }

private:
    int efd_ = -1;
    std::atomic<bool> active_flag_{false};
};

} // namespace

struct ParallelScheduler::Impl {
    enum class Lifecycle : std::uint8_t {
        Created = 0,
        Runnable,
        Running,
        Parking,
        Parked,
        Completed,
        Retired,
    };

    enum class ParkReason : std::uint8_t {
        None = 0,
        ScopeExit,
        Join,
        ChannelSend,
        ChannelReceive,
        Timer,
        Guard,
        Select,
        HostWait,
        RequestWait,
        ParallelWait,
        ReplayOrder,
    };

    struct HostContinuation {
        std::uint32_t import_index = 0;
        std::uint32_t success_slot = nvr::absent;
        std::uint32_t success_block = 0;
        std::uint32_t error_slot = nvr::absent;
        std::uint32_t error_block = 0;
    };

    struct SelectWaitArm {
        nvr::SelectArm kind = nvr::SelectArm::Receive;
        std::uint64_t target_id = 0;
        std::uint32_t elem_type = 0;
        std::uint64_t send_value = 0;
    };

    struct ScopeNode;
    struct ParallelTask {
        explicit ParallelTask(TaskKey k, LogicalTaskId lid, std::uint32_t fn, std::uint64_t created_scope)
            : key(k), logical_id(lid), entry_function(fn), spawned_in_scope(created_scope) {}

        TaskKey key;
        LogicalTaskId logical_id;
        std::uint32_t entry_function = 0;
        std::uint64_t spawned_in_scope = 0;

        // Per-task exclusive fields (modified only by worker executing Running task).
        ParallelFrameStack frame_stack;
        TaskPrivateSet private_objects;
        std::vector<std::uint64_t> scope_stack;
        std::uint32_t next_spawn_ordinal = 0;
        std::uint64_t selects_committed = 0;
        bool channel_resume = false;
        bool has_take_value = false;
        std::uint64_t take_value = 0;
        std::uint32_t take_type = 0;
        std::unordered_set<std::uint64_t> owned_scopes;
        std::unordered_set<std::uint64_t> held_guards;
        std::unordered_map<std::uint64_t, TaskKey> child_handles; // canonical/handle -> TaskKey
        std::unordered_set<std::uint64_t> started_requests;
        std::unordered_set<std::uint64_t> parallel_items;
        std::shared_ptr<GlobalsSnapshot> map_globals;

        std::optional<ResourceBudget::Lease> budget_lease;

        // Level 4 mutex guarding lifecycle transitions, waits, cancel flags, completion.
        mutable std::mutex mutex;
        Lifecycle state = Lifecycle::Created;
        ParkReason park_reason = ParkReason::None;
        std::uint64_t park_epoch = 1;
        std::uint32_t resume_block = 0;
        std::uint32_t result_slot = nvr::absent;
        bool woken_early = false;

        // Result of waking from park:
        std::uint32_t wake_outcome = 0;
        bool has_park_send_value = false;
        std::uint64_t park_send_value = 0;
        std::uint32_t park_send_type = 0;

        // Select state while parked:
        std::uint64_t selection_generation = 0;
        bool select_resolved = false;
        std::uint64_t chosen_select_arm = 0;
        std::vector<SelectWaitArm> parked_select_arms;

        // Pending synchronous/overlapping Host continuation while parked:
        std::uint64_t waiting_host_seq = 0;
        HostContinuation host_cont{};
        bool has_host_completion = false;
        HostCompletion host_completion{};

        // Cancellation:
        std::atomic<bool> cancel_requested{false};
        bool detached = false;
        std::vector<ScopeNode*> step_scopes;
        std::unordered_set<std::uint64_t> armed_timers;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> spawn_chain;
        std::atomic<std::uint64_t> position{0};
        const nvr::Exit* continuation = nullptr;
        std::vector<std::uint64_t> saved_args;

        // Completion / Join synchronization:
        bool finished = false;
        bool faulted = false;
        Trap trap{};
        std::uint64_t return_value = 0;
        std::uint32_t return_type = 0;

        struct JoinWaiter {
            TaskKey waiter;
            std::uint64_t park_epoch = 0;
            std::uint64_t select_gen = 0;
            std::uint32_t select_arm = nvr::absent;
        };
        std::vector<JoinWaiter> join_waiters;
    };

    struct ScopeNode {
        std::uint64_t id = 0;
        std::uint64_t parent_id = 0;
        TaskKey owner{};
        std::atomic<bool> cancelled{false};
        std::atomic<std::int64_t> deadline{nvr::no_deadline};
        std::uint64_t step_limit = 0;
        std::atomic<std::uint64_t> steps_used{0};
        std::vector<std::uint64_t> child_scopes;
        std::vector<TaskKey> live_child_tasks;
        std::optional<TaskKey> waiting_owner_exit;
        std::uint64_t waiting_exit_epoch = 0;
        std::vector<std::uint64_t> child_handles;
    };

    struct Waiter {
        TaskKey task;
        std::uint64_t park_epoch = 0;
        std::uint64_t select_gen = 0;
        std::uint32_t select_arm = nvr::absent;
        std::uint64_t send_value = 0;
    };

    struct ChannelState {
        // Explicit free can remove a channel between collections.
        // Invalidate worker pins before dropping registry ownership.
        std::atomic<bool> retired{false};
        std::uint64_t id = 0;
        std::uint64_t lock_id = 0;
        std::uint32_t elem_type = 0;
        std::int64_t capacity = 0;
        std::mutex mutex;
        bool closed = false;
        std::deque<std::uint64_t> buffer;
        std::deque<Waiter> send_waiters;
        std::deque<Waiter> recv_waiters;
        std::uint64_t transfer_seq = 1;
    };

    struct GuardState {
        std::uint64_t id = 0;
        std::uint64_t lock_id = 0;
        std::uint32_t value_type = 0;
        std::mutex mutex;
        bool held = false;
        TaskKey holder{};
        std::uint64_t value = 0;
        std::deque<Waiter> waiters;
    };

    struct TimerState {
        std::uint64_t id = 0;
        std::int64_t deadline = nvr::no_deadline;
        bool fired = false;
        TaskKey armed_by{};
        std::vector<Waiter> waiters;
    };

    struct StartedRequestState {
        std::uint64_t sequence = 0;
        std::uint32_t import_index = 0;
        TaskKey owner{};
        std::uint64_t logical_task = 0;
        std::uint64_t lock_id = 0;
        bool cancellable = false;
        bool overlapping = false;
        std::mutex mutex;
        bool delivered = false;
        bool cancelled_sent = false;
        bool orphaned = false;
        bool released = false;
        bool over_limit = false;
        std::uint64_t held_cells = 0;
        std::string invalid_problem;
        HostCompletion completion{};
        std::optional<Waiter> waiter;
    };

    struct ParallelItemState : ParallelItem {
        std::atomic<bool> claimed{false};
        std::atomic<bool> finished{false};
    };

    // Published lowerings live as long as the TierCache. Keep each worker's
    // hot entries local so a settled block never needs the cache mutex.
    struct BlockPlan {
        const nvr::Block* source = nullptr;
        const lift::LoweredBlock* lowered = nullptr;
        bool settled = false;
    };

    struct LoopPlan {
        const nvr::Block* source = nullptr;
        const tier2::Region* region = nullptr;
        const jit::Program* native = nullptr;
        std::uint64_t threshold = 0;
        std::uint32_t retry = 0;
        // What the cache keeps of the loop, its program once one is seen
        // there, and the blocks not yet counted there.
        TierCache::LoopRecord* record = nullptr;
        const tier3::LoopProgram* program = nullptr;
        std::uint64_t blocks = 0;
    };

    struct PathSlot {
        ChannelContinuation::Entry key{};
        std::unique_ptr<ChannelContinuation> path;
        unsigned attempts = 0;
    };

    struct alignas(64) WorkerScratch {
        std::array<PathSlot, 32> paths{};
        std::array<std::shared_ptr<ChannelState>, 8> rendezvous_channels;
        // Buffered channels can own large queues. A cache hit only pins
        // their storage for the duration of the transfer.
        std::array<std::weak_ptr<ChannelState>, 8> buffered_channels;
        std::vector<ChannelContinuation::Step> sample;
        std::array<LoopPlan, 64> loops{};
        std::vector<std::uint8_t> flags;
        tier3::LoopRunner loop_runner;
        std::uint64_t loop_program_blocks = 0;
        std::array<BlockPlan, 256> plans{};
        std::vector<std::uint64_t> arguments;
        std::uint64_t pending_steps = 0;

        detail::KernelScratch kernel;
        std::vector<std::int64_t> wires;
        std::vector<std::int64_t> wire_inputs;
        std::uint64_t receiver = 0;
        std::vector<std::uint64_t> inputs;
        std::vector<std::uint64_t> outputs;
        std::vector<std::uint64_t> registers;
        std::vector<std::uint64_t> temp_roots;
        std::uint64_t rng_state = 0;
        std::uint32_t local_pop_streak = 0;
        std::optional<TaskKey> next_local;
    };

    // Lifted blocks produce whole words. Keep them intact through the exit
    // when its reads match the lowered values. An unusual slice or selector
    // read falls back to the same lane materialization as the interpreter.
    struct BlockOutputs {
        std::vector<std::int64_t> lanes;
        const lift::LoweredBlock* lowered = nullptr;
        std::span<const std::uint64_t> words;
        std::uint32_t selected = 0;
        // The exit's arguments, filled only when its own assignments
        // overwrite a slot that one of them reads (commit_assignments).
        std::vector<std::uint64_t> arguments;
        bool held = false;
    };

    struct CoordinatorCommand {
        enum class Kind { Submit, Cancel, Stop };
        Kind kind = Kind::Submit;
        std::uint64_t sequence = 0;
        std::uint32_t import_index = 0;
        TaskKey owner{};
        std::uint64_t logical_task = 0;
        bool is_started_request = false;
        bool cancellable = false;
        HostRequest request{};
    };

    struct ScopedTempRoots {
        WorkerScratch& scratch;
        std::size_t saved_size = 0;
        explicit ScopedTempRoots(WorkerScratch& s) : scratch(s), saved_size(s.temp_roots.size()) {}
        ~ScopedTempRoots() { scratch.temp_roots.resize(saved_size); }
        void push(std::uint64_t h) {
            if (h != 0) scratch.temp_roots.push_back(h);
        }
    };

    Impl(const nvr::Image& image,
         const Bindings& bindings,
         std::span<const std::string> arguments,
         RunLimits limits,
         TaskClock* clock)
        : image_(image),
          bindings_(bindings),
          arguments_(arguments.begin(), arguments.end()),
          limits_(limits),
          config_(limits.parallel_config.normalized()),
          worker_count_(resolve_worker_count(config_)),
          clock_(clock ? clock : &default_clock_),
          metrics_(limits.scheduler_metrics ? limits.scheduler_metrics : &owned_metrics_),
          owned_metrics_(worker_count_),
          pool_(worker_count_, config_, metrics_),
          rendezvous_(worker_count_),
          step_budget_(limits.max_steps),
          regions_(metrics_),
          recorder_(limits.parallel_trace_recorder),
          replayer_(limits.parallel_trace_replayer) {
        // Replay has one writer. During recording, speculative computation
        // touches only private scratch. Every frame, heap or channel commit
        // still holds trace_order_, as do all charges to the run budget.
        serial_commits_ = worker_count_ == 1 || recorder_ || replayer_;
        // Parallel mutators use their own rendezvous and root enumeration.
        // The concurrent collector requires the reference engine's single writer.
        if (limits_.gc == GCMode::Concurrent || limits_.background_heap_release ||
            limits_.verify_background_mark || limits_.verify_concurrent_object_mark) {
            throw std::invalid_argument("the parallel scheduler supports --gc=auto or --gc=serial");
        }
        if (limits_.chooser) {
            throw std::invalid_argument("SchedulerMode::Parallel cannot combine with Reference ScheduleChooser");
        }
        if (limits_.observable_stream) {
            throw std::invalid_argument("SchedulerMode::Parallel cannot combine with observable_stream");
        }
        if (limits_.tier_shadow) {
            throw std::invalid_argument("SchedulerMode::Parallel cannot combine with tier_shadow");
        }
        if (bindings_.services.size() != image_.imports.size()) {
            throw std::invalid_argument("bindings service count does not match image imports");
        }
        Execution::validate_entry_arguments(image_, image_.entry, arguments_);
        if (limits_.host_modes && limits_.host_modes->size() != image_.imports.size()) {
            throw std::invalid_argument("host_modes size does not match image imports");
        }
        if (limits_.max_steps == 0) {
            throw std::invalid_argument("max_steps must be positive");
        }
        if (limits_.max_frames == 0) {
            throw std::invalid_argument("max_frames must be positive");
        }
        if (limits_.max_tasks == 0) {
            throw std::invalid_argument("max_tasks must be positive");
        }
        if (replayer_ && !replayer_->valid()) {
            throw std::invalid_argument(replayer_->validation_error().message);
        }

        if (replayer_) {
            const auto& m = replayer_->manifest();
            if (m.max_steps != limits_.max_steps || m.max_tasks != limits_.max_tasks ||
                m.max_heap_cells != limits_.max_heap_cells || !m.worker_count || m.worker_count > 1024) {
                throw std::invalid_argument("Trace v5 incompatible limits or worker count");
            }
        }
        worker_scratches_.resize(worker_count_);
        for (std::size_t i = 0; i < worker_count_; ++i) {
            worker_scratches_[i].rng_state =
                (config_.trace_seed != 0 ? config_.trace_seed : 0x517CC1B727220A95ULL) ^
                (static_cast<std::uint64_t>(i + 1) * 0x9E3779B97F4A7C15ULL);
        }

        const auto tier = std::min(limits_.tier, tier_ceiling());
        if (config_.enable_tier1 && tier >= 1) {
            if (limits_.tier_cache) {
                if (&limits_.tier_cache->image() != &image_)
                    throw std::invalid_argument("tier cache was created for another image");
                tier_cache_ = limits_.tier_cache;
            } else {
                owned_tier_cache_ = std::make_unique<TierCache>(image_);
                tier_cache_ = owned_tier_cache_.get();
            }
            if (tier >= 2 && !limits_.block_observer && !tier_check_enabled()) {
                const auto available = jit::availability(jit::combine(limits_.jit, jit::environment_mode()));
                if (!available.error.empty()) throw std::invalid_argument(available.error);
                native_loops_ = available.enabled;
                loop_programs_ = native_loops_ && tier_cache_->loop_programs();
            }
        }

        channel_paths_ = tier_cache_ && !limits_.profile &&
                         !limits_.block_observer && !tier_check_enabled();
        if (limits_.profile) {
            function_steps_.resize(image_.functions.size(), 0);
        }
        next_collection_ = std::max<std::uint64_t>(
            config_.gc_min_trigger_cells,
            limits_.max_heap_cells > 0 ? std::min<std::uint64_t>(256, limits_.max_heap_cells) : 256);

        try {
            initialize_globals_and_constants();
            initialize_root_task();
        } catch (const InternalFault& fault) {
            // Initial limits are program traps too. No root was admitted,
            // but run() must still record or verify the terminal outcome.
            record_fatal_trap({fault.kind, fault.reason, fault.function, fault.block, fault.detail, {}});
        }
        initial_text_counters_ = heap_.text_counters();
    }

    ~Impl() {
        stop_all();
    }

    static std::uint32_t thread_worker_index() noexcept {
        return current_worker_idx_;
    }

    void initialize_globals_and_constants() {
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        // Every entry built here remains rooted. Collection cannot make
        // room, so reject before allocating or changing the peak.
        const auto check_initial = [&](std::uint64_t heap_cells) {
            if (heap_.last_handle() >= limits_.max_handles)
                raise_fault(TrapKind::HandleLimit, "heap handle limit exceeded during initialization");
            if (limits_.max_heap_cells && heap_cells > limits_.max_heap_cells - live_cells_)
                raise_fault(TrapKind::HeapLimit, "heap limit exceeded during initialization");
        };
        const_values_.resize(image_.constants.size(), 0);
        for (std::size_t i = 0; i < image_.constants.size(); ++i) {
            const auto& c = image_.constants[i];
            const auto& t = image_.types[c.type];
            if (t.kind == nvr::TypeKind::Text || t.kind == nvr::TypeKind::Bytes) {
                check_initial(Heap::text_cells(c.payload.size()));
                const auto kind = t.kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes;
                std::string_view sv(reinterpret_cast<const char*>(c.payload.data()), c.payload.size());
                const std::uint64_t h = heap_.create_text(kind, c.type, sv);
                const_values_[i] = h;
                const_handles_.push_back(h);
                regions_.register_shared(h);
                regions_.mark_external_ref(h, true);
                add_heap_cells_locked(heap_.cells(heap_.find(h)));
            } else if (nvr::is_static_object_constant(t, c)) {
                // The loader requires a fieldless layout. As in the
                // reference VM, this belongs to the static region.
                check_initial(0);
                const auto cells = Heap::object_cells(0);
                if (cells > limits_.max_stack_cells || live_stack_cells_ > limits_.max_stack_cells - cells)
                    raise_fault(TrapKind::StackLimit, "static object constant exceeds stack cell limit");
                const auto h = heap_.create_object(t.reference, 0);
                const_values_[i] = h;
                static_handles_.push_back(h);
                heap_.set_region(heap_.find(h));
                regions_.register_shared(h);
                regions_.mark_nvr_region(h, true);
                regions_.mark_external_ref(h, true);
                live_stack_cells_ += cells;
                peak_stack_cells_ = live_stack_cells_;
            } else {
                std::uint64_t v = 0;
                for (std::size_t b = 0; b < c.payload.size() && b < 8; ++b) {
                    v |= static_cast<std::uint64_t>(c.payload[b]) << (8U * b);
                }
                const_values_[i] = v & type_mask(t);
            }
        }

        globals_.resize(image_.globals.size(), 0);
        global_initialized_.resize(image_.globals.size(), 0);
        for (std::size_t i = 0; i < image_.globals.size(); ++i) {
            const auto& g = image_.globals[i];
            if (g.initializer != nvr::absent && g.initializer < const_values_.size()) {
                globals_[i] = const_values_[g.initializer];
                global_initialized_[i] = 1;
            }
        }

        // Build entry arguments array (`text[]`).
        const auto& entry_fn = image_.functions[image_.entry];
        const std::uint32_t arg_arr_type = entry_fn.frame_types[0];
        const std::uint32_t text_type = image_.types[arg_arr_type].reference;
        std::vector<std::uint64_t> arg_handles;
        arg_handles.reserve(arguments_.size());
        for (const auto& arg : arguments_) {
            check_initial(Heap::text_cells(arg.size()));
            const std::uint64_t th = heap_.create_text(EntryKind::Text, text_type, arg);
            regions_.register_shared(th);
            add_heap_cells_locked(heap_.cells(heap_.find(th)));
            arg_handles.push_back(th);
        }
        check_initial(Heap::collection_cells(arg_handles.size()));
        arg_array_handle_ = heap_.create_collection(
            EntryKind::Array, arg_arr_type, ElementWidth::W8, arg_handles);
        regions_.register_shared(arg_array_handle_);
        add_heap_cells_locked(heap_.cells(heap_.find(arg_array_handle_)));

    }

    void initialize_root_task() {
        // NVR images explicitly enter and leave scopes through scheduler exits.
        // tasks also have an implicit root scope id 0 with no cancellation unless child scope entered.
        const auto& entry_fn = image_.functions[image_.entry];
        auto pin = tasks_.allocate(TaskKey{}, LogicalTaskId::root(), image_.entry, 0);
        if (!pin) {
            raise_fault(TrapKind::TaskLimit, "failed allocating root task");
        }
        root_key_ = pin->key();
        (*pin)->key = root_key_;
        (*pin)->frame_stack.push_frame(
            image_.entry, 0,
            static_cast<std::uint32_t>(entry_fn.frame_types.size()),
            0, nvr::absent, entry_fn.max_steps);
        (*pin)->frame_stack.write_slot(0, arg_array_handle_);
        (*pin)->state = Lifecycle::Runnable;
        metrics_->inc_tasks_spawned();
        metrics_->add_live_tasks(1);
        live_tasks_ = 1;
        peak_tasks_ = 1;

        pin->reset();
        enqueue_ready(root_key_);
    }

    void add_heap_cells_locked(std::uint64_t delta) noexcept {
        live_cells_ += delta;
        peak_cells_ = std::max(peak_cells_, live_cells_);
    }

    void sub_heap_cells_locked(std::uint64_t delta) noexcept {
        live_cells_ = (delta <= live_cells_) ? (live_cells_ - delta) : 0;
    }

    [[noreturn]] static void uninitialized(const ParallelFrameStack& fs, std::uint32_t slot) {
        raise_fault(TrapKind::UninitializedSlot, "uninitialized slot " + std::to_string(slot), 0,
                    fs.current().function, fs.current().current_block);
    }

    std::uint64_t read_value_from_frame(const ParallelFrameStack& fs, const nvr::Value& val) const {
        switch (val.kind) {
        case nvr::ValueKind::Constant:
            return const_values_.at(val.index);
        case nvr::ValueKind::Slot:
            if (!fs.is_initialized(val.index)) [[unlikely]] uninitialized(fs, val.index);
            return fs.read_slot(val.index);
        case nvr::ValueKind::Lanes:
            return 0;
        }
        return 0;
    }

    std::uint64_t read_value_or_lanes(const ParallelFrameStack& fs,
                                      const nvr::Value& val,
                                      const BlockOutputs& outputs) const {
        if (val.kind != nvr::ValueKind::Lanes) return read_value_from_frame(fs, val);
        return read_lanes(fs, val, outputs);
    }

    std::uint64_t read_lanes(const ParallelFrameStack& fs, const nvr::Value& val,
                             const BlockOutputs& outputs) const {
        const auto& t = image_.types[val.type];
        std::uint64_t bits = 0;
        const unsigned lanes = nvr::lane_count(t);
        std::span<const std::int64_t> values = outputs.lanes;
        std::vector<std::int64_t> expanded;
        if (outputs.lowered) {
            const auto& block = *outputs.lowered;
            if (!block.outputs.empty() && block.outputs.front().first_lane == val.index &&
                block.outputs.front().lanes == lanes) return outputs.words.front() & type_mask(t);
            const auto it = std::lower_bound(block.outputs.begin(), block.outputs.end(), val.index,
                [](const auto& output, auto lane) { return output.first_lane < lane; });
            if (it != block.outputs.end() && it->first_lane == val.index && it->lanes == lanes)
                return outputs.words[it - block.outputs.begin()] & type_mask(t);
            expanded.resize(block.output_lanes);
            lift::write_lanes(block, outputs.selected, outputs.words, expanded);
            values = expanded;
        }
        if (val.index > values.size() || lanes > values.size() - val.index || lanes > 64) {
            raise_fault(TrapKind::InvalidSelector, "missing graph output lanes");
        }
        for (unsigned i = 0; i < lanes; ++i) {
            const std::int64_t lane = values[val.index + i];
            if (lane != 0 && lane != 1) {
                raise_fault(TrapKind::NonBinaryLane, "graph output lane is not binary", 0,
                            fs.current().function, fs.current().current_block);
            }
            bits |= (static_cast<std::uint64_t>(lane) & 1ULL) << i;
        }
        return bits & type_mask(t);
    }

    // Materialize inputs for the graph interpreter.
    void materialize_block_inputs(const nvr::Block& block,
                                  const ParallelFrameStack& fs,
                                  std::vector<std::int64_t>& wire_inputs) const {
        const auto& graph = image_.graphs[block.graph];
        wire_inputs.resize(graph.input_lanes);
        std::size_t lane_pos = 0;
        for (std::size_t i = 0; i < block.inputs.size(); ++i) {
            const auto& v = block.inputs[i];
            const std::uint64_t raw = read_value_from_frame(fs, v);
            const unsigned lanes = nvr::lane_count(image_.types[v.type]);
            for (unsigned l = 0; l < lanes; ++l) {
                wire_inputs[lane_pos++] = static_cast<std::int64_t>((raw >> l) & 1ULL);
            }
        }
    }

    // Evaluates block on Tier 1 if proven (thread-safe TierCache) or Tier 0 fallback.
    std::uint32_t evaluate_block(std::size_t worker_id,
                                 ParallelTask& task,
                                 const nvr::Block& block,
                                 BlockOutputs& result) {
        result.lowered = nullptr;
        auto& lane_outputs_out = result.lanes;
        WorkerScratch& scratch = worker_scratches_[worker_id];
        const auto& frame = task.frame_stack.current();
        const auto& graph = image_.graphs[block.graph];
        if (block.inputs.empty() && graph.outputs.empty() && graph.nodes.empty() && block.exits.size() == 1) {
            lane_outputs_out.clear();
            return 0;
        }

        if (tier_cache_) {
            auto& plan = scratch.plans[(frame.function * 31 + frame.current_block) % scratch.plans.size()];
            if (plan.source != &block) plan = {&block};
            if (!plan.settled) {
                auto resolution = tier_cache_->lookup(frame.function, frame.current_block);
                if (!resolution.settled) {
                    const auto runs = tier_cache_->count(frame.function, frame.current_block);
                    if (runs >= tier_cache_->threshold(frame.function, frame.current_block))
                        resolution = tier_cache_->resolve(frame.function, frame.current_block, runs);
                }
                plan.settled = resolution.settled;
                plan.lowered = resolution.block;
            }
            if (plan.lowered) {
                const lift::LoweredBlock& lb = *plan.lowered;
                if (lb.selection == lift::LoweredBlock::Selection::Dispatch) {
                    const auto tag = static_cast<std::uint32_t>(read_value_from_frame(task.frame_stack, block.inputs[0]));
                    scratch.receiver = read_value_from_frame(task.frame_stack, block.inputs[1]);
                    const auto it = std::lower_bound(lb.dispatch.begin(), lb.dispatch.end(), tag,
                        [](const auto& entry, auto key) { return entry.first < key; });
                    result.lowered = &lb;
                    result.selected = it != lb.dispatch.end() && it->first == tag ? it->second : lb.dispatch_default;
                    result.words = {&scratch.receiver, 1};
                    return result.selected;
                }
                if (scratch.inputs.size() < block.inputs.size()) scratch.inputs.resize(block.inputs.size());
                for (std::size_t i = 0; i < block.inputs.size(); ++i)
                    scratch.inputs[i] = read_value_from_frame(task.frame_stack, block.inputs[i]);
                if (scratch.outputs.size() < lb.outputs.size()) scratch.outputs.resize(lb.outputs.size());
                const auto needed = lb.input_widths.size() + lb.code.size() + 4;
                if (scratch.registers.size() < needed) scratch.registers.resize(needed);
                if (auto selected = lift::execute(lb, scratch.inputs, scratch.outputs, scratch.registers)) {
                    result.lowered = &lb;
                    result.selected = *selected;
                    result.words = scratch.outputs;
                    return *selected;
                }
            }
        }

        // Only the graph interpreter needs expanded input lanes.
        auto& wire_inputs = scratch.wire_inputs;
        materialize_block_inputs(block, task.frame_stack, wire_inputs);
        lane_outputs_out.resize(graph.outputs.size());
        if (auto overflow = evaluate_outputs(graph, wire_inputs, scratch.wires, lane_outputs_out)) {
            raise_fault(TrapKind::GraphOverflow,
                        "graph node " + std::to_string(*overflow) + " overflowed",
                        0, frame.function, frame.current_block);
        }
        if (block.exits.size() <= 1) {
            return 0;
        }
        const unsigned sel_lanes = nvr::selector_lanes(block.exits.size());
        std::uint32_t exit_idx = 0;
        for (unsigned i = 0; i < sel_lanes; ++i) {
            const std::int64_t bit = lane_outputs_out[block.selector_start + i];
            if (bit != 0 && bit != 1) {
                raise_fault(TrapKind::NonBinaryLane, "selector lane is not binary", 0,
                            frame.function, frame.current_block);
            }
            exit_idx |= static_cast<std::uint32_t>(bit) << i;
        }
        if (exit_idx >= block.exits.size()) {
            raise_fault(TrapKind::InvalidSelector,
                        "selector index " + std::to_string(exit_idx) + " out of range",
                        0, frame.function, frame.current_block);
        }
        return exit_idx;
    }

    struct PreparedLoop {
        const tier2::Region* region = nullptr;
        std::uint64_t steps = 0;
        std::uint32_t next = 0;
    };

    // A pure loop can run entirely in scratch. No heap access, reference
    // checks, calls or exits with effects can occur before we commit its
    // exact step count. On a lost budget race discard the speculative
    // registers and take the normal per-block path, including the trap.
    PreparedLoop prepare_loop(std::size_t worker_id, ParallelTask& task, std::uint64_t remaining,
                              unsigned turns = 1) {
        auto& fs = task.frame_stack;
        if (fs.has_step_ceiling() || !task.step_scopes.empty()) return {};
        auto& scratch = worker_scratches_[worker_id];
        auto& frame = fs.current();
        const auto fn = frame.function;
        const auto b = frame.current_block;
        const auto* block = &image_.functions[fn].blocks[b];
        auto& plan = scratch.loops[(fn * 31 + b) % scratch.loops.size()];
        if (plan.source != block) {
            plan = {block, nullptr, nullptr, std::max<std::uint64_t>(1, tier_cache_->region_threshold(fn, b))};
        }
        if (plan.threshold) {
            const auto arrivals = tier_cache_->count_region(fn, b);
            if (arrivals >= plan.threshold) {
                const auto result = tier_cache_->region(fn, b, arrivals);
                plan.threshold = result.retry_after;
                plan.region = result.region;
                plan.native = nullptr;
                plan.retry = 0;
                plan.record = nullptr;
                plan.program = nullptr;
                plan.blocks = 0;
                if (plan.region && !plan.region->program) {
                    plan.native = tier_cache_->native(*plan.region);
                    if (plan.native && loop_programs_) plan.record = &tier_cache_->loop_record(*plan.region);
                }
            }
        }
        if (!plan.native) return {};
        if (plan.retry) {
            --plan.retry;
            return {};
        }
        const auto& region = *plan.region;
        if (region.uses_float && !lift::float_environment_is_default()) return {};
        auto& regs = scratch.registers;
        auto& init = scratch.flags;
        if (regs.size() < region.register_count) regs.resize(region.register_count);
        if (init.size() < region.register_count) init.resize(region.register_count);
        for (std::size_t r = 0; r < region.slots.size(); ++r) {
            init[r] = fs.is_initialized(region.slots[r]);
            regs[r] = init[r] ? fs.read_slot(region.slots[r]) : 0;
        }
        // This scheduler meters the quantum in blocks. The region's Budget
        // checkpoints bound the distance to the next GC and shutdown poll
        // even if an embedder has selected a very large task quantum.
        const std::uint64_t start = 0;
        jit::Context ctx;
        ctx.steps = &start;
        ctx.max_steps = ctx.allowance = std::min<std::uint64_t>(remaining, 1024);
        ctx.registers = regs.data();
        ctx.initialized = init.data();
        ctx.region = &region;
        ctx.next_block = b;
        ctx.lift = jit::evaluate_helper;
        // A loop may reach a state exit (e.g. reading a field after
        // the last iteration). Leave *before* that block commits.
        ctx.state = ctx.check_reference = [](jit::Context* c, std::uint32_t, std::uint64_t, std::uint64_t) {
            c->status = 1;
            return std::uint64_t{0};
        };
        // Prefer whole iterations at the end of a batch. A checkpoint
        // gives a scheduling hint only. The native runner reports the
        // actual block count even if the loop has a shorter path.
        if (turns > 1 && region.checkpoints.size() == 1) {
            const auto period = region.checkpoints.front().steps;
            if (period && period <= turns) turns -= static_cast<unsigned>(turns % period);
        }
        // Grant the same task a short consecutive run of turns while
        // it only computes into scratch. Recheck the entry
        // proof and poll for GC at each boundary. Never cross an effect.
        std::uint64_t done = 0;
        const auto target = turns * ctx.allowance;
        const auto attempts = turns > 1 ? turns + 1 : 1;
        if (plan.record && !plan.program) {
            // Counted together now and then: every worker writes the count.
            const auto after = tier_cache_->loop_program_after() * region.blocks.size();
            if (plan.blocks >= std::min<std::uint64_t>(after, 4096)) {
                const auto total = plan.record->blocks.fetch_add(plan.blocks, std::memory_order_relaxed) + plan.blocks;
                plan.blocks = 0;
                if (total >= after) tier_cache_->build_loop_program(region, *plan.record);
            }
            // Settled is stored after the program.
            const bool settled = plan.record->settled.load(std::memory_order_acquire);
            plan.program = plan.record->program.load(std::memory_order_acquire);
            if (settled && !plan.program) plan.record = nullptr;
        }
        if (plan.program) {
            const auto ran = run_loop_program(scratch, fs, *plan.program, region, target, attempts);
            done = ran.steps;
            // The region's code goes on where the program stopped for want of
            // room: it ends a batch on the block the turn ends at.
            if (done && !ran.region) return {&region, done, ran.next};
        }
        for (unsigned turn = 0; turn < attempts && done < target; ++turn) {
            // A budget checkpoint can leave a short remainder on each
            // invocation. Finish that tail in private scratch too if it
            // fits, keeping it outside the trace order lock.
            ctx.max_steps = ctx.allowance = std::min<std::uint64_t>(1024, target - done);
            for (auto r : region.entry_reads) if (!init[r]) return {};
            for (auto [r, width] : region.entry_canonical) if (regs[r] >> width) return {};
            for (const auto& c : region.constants) regs[c.reg] = const_values_[c.index] & lift::mask_of(c.width);
            for (const auto& [r, value] : region.immediates) regs[r] = value;
            ctx.done = 0;
            plan.native->run(ctx);
            done += ctx.done;
            if (limits_.interrupted() || !ctx.done || ctx.next_block != b || ctx.outcome != static_cast<unsigned>(jit::Outcome::Budget) ||
                gc_requests_.load(std::memory_order_relaxed) || finished_run()) break;
        }
        plan.blocks += done;
        if (!done) {
            if (ctx.outcome == static_cast<std::uint32_t>(jit::Outcome::StateTraps) ||
                ctx.outcome == static_cast<std::uint32_t>(jit::Outcome::References))
                // A heap-dependent branch can later take the all-scalar
                // path again. Avoid probing it on every visit.
                plan.retry = 63;
            return {};
        }
        return {&region, done, ctx.next_block};
    }

    // The sections of a batch in the loop's program (loop_program.hpp), on a
    // copy of the frame, whose slots then go to the region's registers. The
    // result names the region when its code may go on from there.
    PreparedLoop run_loop_program(WorkerScratch& scratch, const ParallelFrameStack& fs,
                                  const tier3::LoopProgram& program, const tier2::Region& region,
                                  std::uint64_t target, unsigned attempts) {
        auto& runner = scratch.loop_runner;
        const auto count = fs.current().slot_count;
        const auto entry = fs.current().current_block;
        runner.size(count);
        for (std::uint32_t s = 0; s < count; ++s) {
            runner.flags()[s] = fs.is_initialized(s);
            runner.slots()[s] = runner.flags()[s] ? fs.read_slot(s) : 0;
        }
        std::uint64_t done = 0;
        auto next = entry;
        bool more = true;
        for (unsigned turn = 0; more && turn < attempts && done < target; ++turn) {
            // A section can end at a loop inside this one: go on from there.
            const auto* part = program.at(next);
            if (!part || !runner.admits(program, *part)) break;
            const auto section = runner.run(program, *part, const_values_.data(), std::min<std::uint64_t>(1024, target - done));
            done += section.blocks;
            next = section.next;
            more = section.budget && !limits_.interrupted() && !gc_requests_.load(std::memory_order_relaxed) &&
                   !finished_run();
            if (!section.blocks) break;
        }
        if (!done) return {};
        for (std::size_t r = 0; r < region.slots.size(); ++r) {
            scratch.flags[r] = runner.flags()[region.slots[r]];
            scratch.registers[r] = runner.slots()[region.slots[r]];
        }
        scratch.loop_program_blocks += done;
        return {more && next == entry ? &region : nullptr, done, next};
    }

    std::uint64_t commit_loop(std::size_t worker_id, ParallelTask& task, const PreparedLoop& prepared) {
        if (!prepared.region || !try_charge(worker_id, prepared.steps)) return 0;
        auto& fs = task.frame_stack;
        const auto& scratch = worker_scratches_[worker_id];
        const auto& region = *prepared.region;
        note_steps(worker_id, task, prepared.steps);
        for (auto r : region.written) {
            if (scratch.flags[r]) fs.write_slot(region.slots[r], scratch.registers[r]);
            else fs.clear_slot(region.slots[r]);
        }
        fs.current().current_block = prepared.next;
        return prepared.steps;
    }

    // Every argument and assignment of an exit reads the state before it.
    // The action runs after the assignments, so an argument in a slot they
    // overwrite is read here first, and all are kept together or not at all.
    //
    // The kept words are no roots. Another worker cannot collect before this
    // one polls or leaves the rendezvous, so each action must finish with
    // them, or make them roots, before it does either or allocates:
    // - A call, a return, and the read of a tag or a field copy them into
    //   frame slots or use them at once.
    // - Every other state operation makes them temporary roots first.
    // - A host call and a started request copy the values out of the heap
    //   before they charge, wait or leave.
    // - A scheduler operation may charge cells, which can collect, before it
    //   uses them: it holds them as temporary roots until it returns, and
    //   the continuation of a waiting task holds them while it waits.
    void commit_assignments(ParallelFrameStack& fs, const nvr::Exit& exit, BlockOutputs& outputs) const {
        if (outputs.held) [[unlikely]] {
            outputs.held = false;
            outputs.arguments.clear();
        }
        if (exit.assignments.empty()) return;
        if (!exit.arguments.empty()) hold_arguments(fs, exit, outputs);
        apply_assignments(fs, exit.assignments, outputs);
    }

    void hold_arguments(const ParallelFrameStack& fs, const nvr::Exit& exit, BlockOutputs& outputs) const {
        if (std::ranges::none_of(exit.arguments, [&](const auto& argument) {
                return argument.kind == nvr::ValueKind::Slot &&
                       std::ranges::any_of(exit.assignments,
                                           [&](const auto& a) { return a.slot == argument.index; });
            })) return;
        for (const auto& argument : exit.arguments)
            outputs.arguments.push_back(read_value_or_lanes(fs, argument, outputs));
        outputs.held = true;
    }

    std::uint64_t read_argument(const ParallelFrameStack& fs, const nvr::Exit& exit, std::size_t index,
                                const BlockOutputs& outputs) const {
        if (outputs.held) [[unlikely]] return outputs.arguments[index];
        return read_value_or_lanes(fs, exit.arguments[index], outputs);
    }

    void apply_assignments(ParallelFrameStack& fs,
                           const std::vector<nvr::Assignment>& assignments,
                           const BlockOutputs& outputs) const {
        if (assignments.empty()) return;
        if (assignments.size() == 1) {
            fs.write_slot(assignments[0].slot, read_value_or_lanes(fs, assignments[0].value, outputs));
            return;
        }
        if (assignments.size() <= 4) {
            std::uint64_t staged[4];
            for (std::size_t i = 0; i < assignments.size(); ++i)
                staged[i] = read_value_or_lanes(fs, assignments[i].value, outputs);
            for (std::size_t i = 0; i < assignments.size(); ++i)
                fs.write_slot(assignments[i].slot, staged[i]);
            return;
        }
        std::vector<std::uint64_t> staged(assignments.size());
        for (std::size_t i = 0; i < assignments.size(); ++i) {
            staged[i] = read_value_or_lanes(fs, assignments[i].value, outputs);
        }
        for (std::size_t i = 0; i < assignments.size(); ++i) {
            fs.write_slot(assignments[i].slot, staged[i]);
        }
    }

    void mark_all_roots_locked() {
        std::vector<std::pair<std::uint64_t, Heap::Ref>> work;
        const auto mark_handle = [&](std::uint64_t handle) {
            if (handle == 0) return;
            const auto ref = heap_.find(handle);
            if (ref && heap_.mark(handle, ref)) {
                work.emplace_back(handle, ref);
            }
        };

        for (std::uint64_t h : const_handles_) mark_handle(h);
        mark_handle(arg_array_handle_);
        for (std::uint64_t h : static_handles_) mark_handle(h);
        for (std::size_t i = 0; i < image_.globals.size(); ++i) {
            if (global_initialized_[i] && nvr::is_reference(image_.types[image_.globals[i].type].kind)) {
                mark_handle(globals_[i]);
            }
        }

        // Worker temporary roots active across allocations/marshaling.
        for (const auto& ws : worker_scratches_) {
            for (std::uint64_t h : ws.temp_roots) mark_handle(h);
        }

        // Live tasks' frames, regions, hooks, pending send/take/return values.
        tasks_.for_each_live([&](TaskKey, ParallelTask& t) {
            std::lock_guard tlock(t.mutex);
            t.frame_stack.visit_reference_roots(image_, mark_handle);
            if (t.continuation) {
                for (std::size_t i = 0; i < t.saved_args.size(); ++i) {
                    if (nvr::is_reference(image_.types[t.continuation->arguments[i].type].kind))
                        mark_handle(t.saved_args[i]);
                }
            }
            if (t.has_take_value && t.take_type < image_.types.size() &&
                nvr::is_reference(image_.types[t.take_type].kind)) {
                mark_handle(t.take_value);
            }
            if (t.finished && !t.faulted && t.return_type < image_.types.size() &&
                nvr::is_reference(image_.types[t.return_type].kind)) {
                mark_handle(t.return_value);
            }
            if (t.has_park_send_value && t.park_send_type < image_.types.size() &&
                nvr::is_reference(image_.types[t.park_send_type].kind)) {
                mark_handle(t.park_send_value);
            }
            for (const auto& arm : t.parked_select_arms) {
                if (arm.kind == nvr::SelectArm::Send && arm.elem_type < image_.types.size() &&
                    nvr::is_reference(image_.types[arm.elem_type].kind)) {
                    mark_handle(arm.send_value);
                }
            }
        });

        // Scheduler records follow their managed identity. Only parked
        // operations and held guards independently keep an identity alive.
        for (const auto& [id, ch] : channels_) {
            if (!ch->send_waiters.empty() || !ch->recv_waiters.empty()) mark_handle(id);
        }
        for (const auto& [id, g] : guards_) if (g->held || !g->waiters.empty()) mark_handle(id);
        for (const auto& [deadline, id] : timer_deadlines_) mark_handle(id);
        while (!work.empty()) {
            const auto [h, ref] = work.back();
            work.pop_back();
            if (auto it = channels_.find(h); it != channels_.end()) {
                const auto& ch = *it->second;
                if (nvr::is_reference(image_.types[ch.elem_type].kind)) {
                    for (auto val : ch.buffer) mark_handle(val);
                }
            }
            if (auto it = guards_.find(h); it != guards_.end()) {
                const auto& g = *it->second;
                if (nvr::is_reference(image_.types[g.value_type].kind)) mark_handle(g.value);
            }
            visit_references(ref, mark_handle);
        }
    }

    void visit_references(Heap::Ref ref, auto mark_handle) {
        if (heap_.leaf(ref)) return;

        const auto kind = heap_.kind(ref);
        if (kind == EntryKind::Object) {
            const std::uint32_t lid = heap_.type(ref);
            if (lid < image_.layouts.size()) {
                const auto& ftypes = image_.layouts[lid].fields;
                for (std::uint32_t fi = 0; fi < ftypes.size() && fi < heap_.field_count(ref); ++fi) {
                    if (!heap_.initialized(ref, fi)) continue;
                    if (nvr::is_reference(image_.types[ftypes[fi]].kind)) {
                        mark_handle(heap_.field(ref, fi));
                    }
                }
            }
        } else if (kind == EntryKind::Array || kind == EntryKind::List) {
            const std::uint32_t tid = heap_.type(ref);
            if (tid < image_.types.size()) {
                const std::uint32_t elem_tid = image_.types[tid].reference;
                if (const auto* agg = nvr::aggregate_components(image_, elem_tid)) {
                    const std::size_t stride = agg->size();
                    const std::size_t len = heap_.length(ref);
                    for (std::size_t base = 0; stride > 0 && base + stride <= len; base += stride) {
                        for (std::size_t c = 0; c < stride; ++c) {
                            if (nvr::is_reference(image_.types[(*agg)[c]].kind)) {
                                mark_handle(heap_.element(ref, base + c));
                            }
                        }
                    }
                } else if (elem_tid < image_.types.size() &&
                           nvr::is_reference(image_.types[elem_tid].kind)) {
                    const std::size_t len = heap_.length(ref);
                    for (std::size_t i = 0; i < len; ++i) {
                        mark_handle(heap_.element(ref, i));
                    }
                }
            }
        }
    }

    void release_scheduler_record(std::uint64_t h) {
        if (auto it = channels_.find(h); it != channels_.end()) {
            queued_messages_.fetch_sub(it->second->buffer.size(), std::memory_order_relaxed);
            it->second->retired.store(true, std::memory_order_release);
            channels_.erase(it);
            sub_heap_cells_locked(kChannelRecordHeapCells);
        }
        if (guards_.erase(h)) sub_heap_cells_locked(kGuardRecordHeapCells);
        if (auto it = timers_.find(h); it != timers_.end()) {
            timer_deadlines_.erase({it->second->deadline, h});
            timers_.erase(it);
            sub_heap_cells_locked(kTimerRecordHeapCells);
        }
    }

    // No scheduler or heap lock may be held when entering the rendezvous.
    void trigger_gc_safepoint(std::size_t worker_id, std::uint64_t min_needed_cells) {
        const auto start_tp = std::chrono::steady_clock::now();
        gc_requests_.fetch_add(1);
        rendezvous_.leave(worker_id);

        if (auto epoch = rendezvous_.request()) {
            if (auto collection = rendezvous_.acquire(*epoch)) {
                // Workers have stopped. Exclude coordinator changes to
                // timer queues and scope cancellation during marking.
                std::lock_guard slock(scheduler_mutex_);
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                // No transfer can be in progress across this safepoint.
                // Drop the worker pins before reclaiming dead channels.
                for (auto& scratch : worker_scratches_) {
                    scratch.rendezvous_channels.fill(nullptr);
                    scratch.buffered_channels.fill({});
                }
                const std::uint64_t before_cells = live_cells_;
                const auto mark_and_sweep = [&]() {
                    mark_all_roots_locked();
                    std::uint64_t freed_cells = 0;
                    heap_.sweep([&](std::uint64_t handle, std::uint64_t cells) {
                        release_scheduler_record(handle);
                        freed_cells += cells;
                        regions_.clear_handle(handle);
                    });
                    sub_heap_cells_locked(freed_cells);
                    std::erase_if(soft_cells_, [&](std::uint64_t h) { return !heap_.find(h); });
                };

                mark_and_sweep();

                std::uint64_t evicted_now = 0;
                if (limits_.max_heap_cells > 0 &&
                    live_cells_ + min_needed_cells > limits_.max_heap_cells &&
                    !soft_cells_.empty()) {
                    for (std::uint64_t sh : soft_cells_) {
                        const auto ref = heap_.find(sh);
                        if (!ref) continue;
                        if (heap_.initialized(ref, 1) && heap_.field(ref, 1) != 0) {
                            heap_.set_field(ref, 0, 0);
                            heap_.set_field(ref, 1, 0);
                            heap_.set_field(ref, 2, 0);
                            ++soft_evictions_;
                            ++evicted_now;
                        }
                    }
                    if (evicted_now > 0) {
                        mark_and_sweep();
                    }
                }

                tasks_.for_each_live([&](TaskKey key, ParallelTask& task) {
                    std::erase_if(task.private_objects.handles, [&](auto h) { return !regions_.is_private_to(h, key); });
                });
                ++collections_;
                const std::uint64_t growth_base = std::max<std::uint64_t>(
                    config_.gc_min_trigger_cells, live_cells_ * config_.gc_growth_factor);
                next_collection_ = limits_.max_heap_cells > 0
                    ? std::min(limits_.max_heap_cells, growth_base)
                    : growth_base;

                const std::uint64_t pause_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start_tp).count());
                const std::uint64_t reclaimed =
                    before_cells > live_cells_ ? (before_cells - live_cells_) : 0;
                metrics_->record_gc(pause_ns, reclaimed, evicted_now);
                if (recorder_) {
                    recorder_->record(ParallelTraceEvent{
                        0, ParallelEventKind::GcSafepoint, 0, 0,
                        reclaimed, static_cast<std::int64_t>(evicted_now),
                        live_cells_, static_cast<std::uint32_t>(worker_id), {}});
                }
            }
        }

        rendezvous_.enter(worker_id);
        gc_requests_.fetch_sub(1);
    }

    template <typename AllocFn>
    std::uint64_t allocate_managed(std::size_t worker_id,
                                   ParallelTask* task,
                                   std::uint64_t need_cells,
                                   std::uint64_t need_handles,
                                   bool in_nvr_region,
                                   AllocFn&& alloc_fn) {
        if (!in_nvr_region) {
            bool collect_needed = false;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const bool over_next = (live_cells_ + need_cells > next_collection_);
                const bool over_hard = (limits_.max_heap_cells > 0 && live_cells_ + need_cells > limits_.max_heap_cells);
                const bool over_handles = (heap_.last_handle() + need_handles > limits_.max_handles);
                if (!over_next && !over_hard && !over_handles) {
                    if (limits_.resource_budget) {
                        ResourceAmounts charge{};
                        charge[static_cast<std::size_t>(RetainedResource::HeapCells)] = need_cells;
                        auto lease = limits_.resource_budget->try_reserve(charge);
                        if (!lease || !lease->commit()) {
                            raise_fault(TrapKind::HeapLimit, "resource budget heap limit exceeded");
                        }
                    }
                    const std::uint64_t h = alloc_fn(heap_);
                    add_heap_cells_locked(need_cells);
                    if (h != 0) {
                        if (task) regions_.register_private(h, task->key, task->private_objects);
                        else regions_.register_shared(h);
                    }
                    return h;
                }
                collect_needed = true;
            }
            if (collect_needed) {
                trigger_gc_safepoint(worker_id, need_cells);
            }
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (heap_.last_handle() + need_handles > limits_.max_handles) {
                raise_fault(TrapKind::HandleLimit, "heap handle limit exceeded");
            }
            if (limits_.max_heap_cells > 0 && live_cells_ + need_cells > limits_.max_heap_cells) {
                raise_fault(TrapKind::HeapLimit, "heap cell limit exceeded");
            }
            if (limits_.resource_budget) {
                ResourceAmounts charge{};
                charge[static_cast<std::size_t>(RetainedResource::HeapCells)] = need_cells;
                auto lease = limits_.resource_budget->try_reserve(charge);
                if (!lease || !lease->commit()) {
                    raise_fault(TrapKind::HeapLimit, "resource budget heap limit exceeded");
                }
            }
            const std::uint64_t h = alloc_fn(heap_);
            add_heap_cells_locked(need_cells);
            if (h != 0) {
                if (task) regions_.register_private(h, task->key, task->private_objects);
                else regions_.register_shared(h);
            }
            return h;
        } else {
            // Storage region allocation: charges stack cells, never collects!
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (heap_.last_handle() + need_handles > limits_.max_handles) {
                raise_fault(TrapKind::HandleLimit, "heap handle limit exceeded");
            }
            if (limits_.max_stack_cells > 0 && live_stack_cells_ + need_cells > limits_.max_stack_cells) {
                raise_fault(TrapKind::StackLimit, "stack cell limit exceeded");
            }
            const std::uint64_t h = alloc_fn(heap_);
            if (h != 0) {
                if (const auto ref = heap_.find(h)) {
                    heap_.set_region(ref);
                }
                regions_.register_shared(h);
                regions_.mark_nvr_region(h, true);
            }
            live_stack_cells_ += need_cells;
            peak_stack_cells_ = std::max(peak_stack_cells_, live_stack_cells_);
            return h;
        }
    }

    Heap::Ref resolve_object_ref_locked(std::uint64_t handle, const char* op_name,
                                        bool check_released = true) {
        if (handle == 0) {
            raise_fault(TrapKind::NilReference, std::string("nil reference in ") + op_name);
        }
        const auto ref = heap_.find(handle);
        if (!ref) {
            if (check_released && is_released_handle_locked(handle)) {
                raise_fault(TrapKind::ReleasedStorage, "released storage accessed");
            }
            raise_fault(TrapKind::InvalidHandle, std::string("invalid reference handle in ") + op_name);
        }
        return ref;
    }

    void record_released_handle_locked(std::uint64_t h) {
        released_handles_.insert(h);
    }

    bool is_released_handle_locked(std::uint64_t h) const noexcept {
        return released_handles_.contains(h);
    }

    void charge_meta_heap_cells_checked(std::size_t worker_id, std::uint64_t cells, const char* what) {
        bool need_gc = false;
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (limits_.max_heap_cells == 0 || live_cells_ + cells <= limits_.max_heap_cells) {
                add_heap_cells_locked(cells);
                return;
            }
            need_gc = true;
        }
        if (need_gc) {
            trigger_gc_safepoint(worker_id, cells);
        }
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        if (limits_.max_heap_cells > 0 && live_cells_ + cells > limits_.max_heap_cells) {
            raise_fault(TrapKind::HeapLimit, std::string("heap limit exceeded allocating ") + what);
        }
        add_heap_cells_locked(cells);
    }

    // Executes all 40 StateOps safely under Level 5 `heap_mutex_` (withKernel run unlocked).
    // Scalar heap reads need no temporary roots: the worker remains
    // registered throughout, with no allocations or rendezvous. Only
    // mutators touch the VM heap. The coordinator delivers HostValues and
    // never dereferences a VM handle.
    void read_object(ParallelTask& task, const nvr::Exit& exit, const BlockOutputs& outputs) {
        auto& fs = task.frame_stack;
        const auto handle = read_argument(fs, exit, 0, outputs);
        const bool tag = exit.operation == nvr::StateOp::ReadTag;
        std::unique_lock lock(heap_mutex_, std::defer_lock);
        if (!serial_commits_) lock.lock();
        const auto ref = resolve_object_ref_locked(handle, tag ? "read-tag" : "read-field");
        if (tag) {
            fs.write_slot(exit.result_slot, heap_.type(ref));
        } else {
            if (exit.immediate >= heap_.field_count(ref))
                raise_fault(TrapKind::InvalidHandle, "field index out of bounds");
            if (!heap_.initialized(ref, exit.immediate))
                raise_fault(TrapKind::UninitializedField, "uninitialized field " + std::to_string(exit.immediate));
            fs.write_slot(exit.result_slot, heap_.field(ref, exit.immediate));
        }
    }

    void execute_state_op(std::size_t worker_id, ParallelTask& task,
                          const nvr::Exit& exit, const BlockOutputs& outputs) {
        WorkerScratch& scratch = worker_scratches_[worker_id];
        ScopedTempRoots temp_guard(scratch);

        auto& args = scratch.arguments;
        args.clear();
        for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
            const auto& a = exit.arguments[i];
            const std::uint64_t val = read_argument(task.frame_stack, exit, i, outputs);
            args.push_back(val);
            if (a.type < image_.types.size() && nvr::is_reference(image_.types[a.type].kind)) {
                temp_guard.push(val);
            }
        }

        const auto op = exit.operation;
        if (op == nvr::StateOp::Kernel) {
            execute_kernel_op(worker_id, task, exit, args);
            return;
        }

        const auto store_result = [&](std::uint64_t v) {
            if (exit.result_slot != nvr::absent) {
                task.frame_stack.write_slot(exit.result_slot, v);
            }
        };

        switch (op) {
        case nvr::StateOp::AllocateObject: {
            const auto& layout = image_.layouts[exit.immediate];
            const std::uint64_t cells = Heap::object_cells(layout.fields.size());
            const std::uint64_t h = allocate_managed(
                worker_id, &task, cells, 1, false,
                [&](Heap& hp) { return hp.create_object(exit.immediate, layout.fields.size()); });
            store_result(h);
            break;
        }
        case nvr::StateOp::RegionObject: {
            const std::uint64_t token = args[0];
            const auto& layout = image_.layouts[exit.immediate];
            const std::uint64_t cells = Heap::object_cells(layout.fields.size());
            if (token != nvr::static_region_token) {
                auto* r = find_open_region(task, token);
                if (!r) raise_fault(TrapKind::InvalidRegion, "invalid region token");
                const std::uint64_t h = allocate_managed(
                    worker_id, &task, cells, 1, true,
                    [&](Heap& hp) { return hp.create_object(exit.immediate, layout.fields.size()); });
                r->handles.push_back(h);
                store_result(h);
            } else {
                const std::uint64_t h = allocate_managed(
                    worker_id, nullptr, cells, 1, true,
                    [&](Heap& hp) { return hp.create_object(exit.immediate, layout.fields.size()); });
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                static_handles_.push_back(h);
                store_result(h);
            }
            break;
        }
        case nvr::StateOp::ReadTag: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-tag");
            store_result(heap_.type(ref));
            break;
        }
        case nvr::StateOp::ReadField: {
            const bool extended = args.size() > 1;
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-field");
            if (exit.immediate >= heap_.field_count(ref)) {
                raise_fault(TrapKind::InvalidHandle, "field index out of bounds");
            }
            if (!heap_.initialized(ref, exit.immediate)) {
                if (extended) {
                    store_result(args[1]);
                    break;
                }
                raise_fault(TrapKind::UninitializedField,
                            "uninitialized field " + std::to_string(exit.immediate));
            }
            store_result(heap_.field(ref, exit.immediate));
            break;
        }
        case nvr::StateOp::WriteField: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "write-field");
            const auto lid = heap_.type(ref);
            const auto& ftypes = image_.layouts[lid].fields;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const std::uint32_t fidx = exit.immediate + static_cast<std::uint32_t>(i - 1);
                if (fidx >= heap_.field_count(ref)) {
                    raise_fault(TrapKind::InvalidHandle, "field write out of range");
                }
                if (fidx < ftypes.size() && nvr::is_reference(image_.types[ftypes[fidx]].kind)) {
                    regions_.publish_if_container_shared(image_, heap_, args[0], args[i]);
                }
                heap_.set_field(ref, fidx, args[i]);
            }
            break;
        }
        case nvr::StateOp::FreeObject: {
            std::lock_guard slock(scheduler_mutex_);
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "free-object");
            if (heap_.in_region(ref)) {
                raise_fault(TrapKind::InvalidRegion, "cannot free region entry");
            }
            if (heap_.is_storage_handle(args[0])) {
                raise_fault(TrapKind::InvalidHandle,
                            "invalid reference handle: pointer-owned storage is released by collection");
            }
            const std::uint64_t rel = heap_.cells_released_by(args[0], ref);
            release_scheduler_record(args[0]);
            heap_.free(args[0]);
            regions_.clear_handle(args[0]);
            sub_heap_cells_locked(rel);
            break;
        }
        case nvr::StateOp::ReadGlobal: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (exit.immediate >= globals_.size()) {
                raise_fault(TrapKind::InvalidHandle, "global index out of range");
            }
            if (!global_initialized_[exit.immediate]) {
                if (!args.empty()) {
                    store_result(args[0]);
                    break;
                }
                raise_fault(TrapKind::UninitializedGlobal,
                            "uninitialized global " + std::to_string(exit.immediate));
            }
            store_result(globals_[exit.immediate]);
            break;
        }
        case nvr::StateOp::WriteGlobal: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            for (std::size_t i = 0; i < args.size(); ++i) {
                const std::uint32_t gidx = exit.immediate + static_cast<std::uint32_t>(i);
                if (gidx >= globals_.size()) raise_fault(TrapKind::InvalidHandle, "global write out of range");
                if (nvr::is_reference(image_.types[image_.globals[gidx].type].kind)) {
                    regions_.publish_graph(image_, heap_, args[i]);
                }
                globals_[gidx] = args[i];
                global_initialized_[gidx] = 1;
            }
            break;
        }
        case nvr::StateOp::AllocateCollection:
        case nvr::StateOp::RegionCollection: {
            const bool is_reg = (op == nvr::StateOp::RegionCollection);
            const std::uint64_t token = is_reg ? args[0] : 0;
            const std::size_t first = is_reg ? 1 : 0;
            const auto& col_type = image_.types[exit.immediate];
            const auto ekind = col_type.kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto w = heap_width(image_, col_type.reference);
            const std::uint64_t cells = 1ULL + (args.size() - first);
            std::span<const std::uint64_t> elems(args.data() + first, args.size() - first);

            ParallelFrameStack::RegionEntry* reg = nullptr;
            if (is_reg && token != nvr::static_region_token) {
                reg = find_open_region(task, token);
                if (!reg) raise_fault(TrapKind::InvalidRegion, "invalid region token");
            }
            const std::uint64_t h = allocate_managed(
                worker_id, is_reg ? nullptr : &task, cells, 1, is_reg,
                [&](Heap& hp) { return hp.create_collection(ekind, exit.immediate, w, elems); });
            if (is_reg) {
                if (reg) reg->handles.push_back(h);
                else {
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    static_handles_.push_back(h);
                }
            }
            store_result(h);
            break;
        }
        case nvr::StateOp::RepeatCollection:
        case nvr::StateOp::RegionRepeat: {
            const bool is_reg = (op == nvr::StateOp::RegionRepeat);
            const std::uint64_t token = is_reg ? args[0] : 0;
            const std::size_t idx_pos = is_reg ? 1 : 0;
            const std::uint64_t length = args[idx_pos];
            const auto& col_type = image_.types[exit.immediate];
            const auto ekind = col_type.kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto* words_spec = nvr::collection_components(image_, exit.immediate);
            const std::size_t stride = words_spec ? words_spec->size() : 1;
            if (!stride || length > (std::numeric_limits<std::size_t>::max() / 8 - 1) / stride) {
                raise_fault(is_reg ? TrapKind::StackLimit : TrapKind::HeapLimit, "collection length overflow");
            }
            const std::uint64_t total_words = length * stride;
            const std::uint64_t cells = 1ULL + total_words;
            std::span<const std::uint64_t> word_vals(args.data() + idx_pos + 1, stride);

            ParallelFrameStack::RegionEntry* reg = nullptr;
            if (is_reg && token != nvr::static_region_token) {
                reg = find_open_region(task, token);
                if (!reg) raise_fault(TrapKind::InvalidRegion, "invalid region token");
            }
            const std::uint64_t h = allocate_managed(
                worker_id, is_reg ? nullptr : &task, cells, 1, is_reg,
                [&](Heap& hp) {
                    if (!words_spec) {
                        return hp.create_filled(ekind, exit.immediate,
                                                heap_width(image_, col_type.reference),
                                                length, word_vals[0]);
                    }
                    return hp.create_repeated(ekind, exit.immediate, length, word_vals);
                });
            if (is_reg) {
                if (reg) reg->handles.push_back(h);
                else {
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    static_handles_.push_back(h);
                }
            }
            store_result(h);
            break;
        }
        case nvr::StateOp::ReadLength: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-length");
            const auto* fields = nvr::collection_components(image_, exit.arguments[0].type);
            store_result(heap_.length(ref) / (fields ? fields->size() : 1));
            break;
        }
        case nvr::StateOp::ReadElement: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-element");
            const std::size_t idx = static_cast<std::size_t>(args[1]);
            if (idx >= heap_.length(ref)) {
                raise_fault(TrapKind::IndexOutOfBounds, "element index out of bounds");
            }
            store_result(heap_.element(ref, idx));
            break;
        }
        case nvr::StateOp::WriteElement: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "write-element");
            const std::size_t idx = static_cast<std::size_t>(args[1]);
            if (idx >= heap_.length(ref)) {
                raise_fault(TrapKind::IndexOutOfBounds, "element write out of bounds");
            }
            const auto tid = heap_.type(ref);
            if (nvr::is_reference(image_.types[image_.types[tid].reference].kind)) {
                regions_.publish_if_container_shared(image_, heap_, args[0], args[2]);
            }
            heap_.set_element(ref, idx, args[2]);
            break;
        }
        case nvr::StateOp::ReadComponent: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-component");
            const auto* words = nvr::collection_components(image_, heap_.type(ref));
            const std::size_t stride = words ? words->size() : 1;
            if (!stride || args[1] >= heap_.length(ref) / stride)
                raise_fault(TrapKind::IndexOutOfBounds, "component index out of bounds");
            const std::size_t pos = static_cast<std::size_t>(args[1]) * stride + exit.immediate;
            if (pos >= heap_.length(ref)) {
                raise_fault(TrapKind::IndexOutOfBounds, "component index out of bounds");
            }
            store_result(heap_.element(ref, pos));
            break;
        }
        case nvr::StateOp::WriteComponent: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "write-component");
            const auto* words = nvr::collection_components(image_, heap_.type(ref));
            const std::size_t stride = words ? words->size() : 1;
            if (!stride || args[1] >= heap_.length(ref) / stride)
                raise_fault(TrapKind::IndexOutOfBounds, "component index out of bounds");
            const std::size_t base = static_cast<std::size_t>(args[1]) * stride;
            for (std::size_t i = 2; i < args.size(); ++i) {
                const std::size_t pos = base + exit.immediate + (i - 2);
                if (pos >= heap_.length(ref)) {
                    raise_fault(TrapKind::IndexOutOfBounds, "component write out of bounds");
                }
                if (words && nvr::is_reference(image_.types[(*words)[exit.immediate + (i - 2)]].kind)) {
                    regions_.publish_if_container_shared(image_, heap_, args[0], args[i]);
                }
                heap_.set_element(ref, pos, args[i]);
            }
            break;
        }
        case nvr::StateOp::AppendRun:
        case nvr::StateOp::AppendElement: {
            // Like the reference scheduler, commit only the current
            // element. The circuit owns the increment, test and polls.
            // TextQuadRange has already appended the first three bytes
            // of its group. Its index names the group, not the last byte.
            const bool run = op == nvr::StateOp::AppendRun;
            const auto first = run ? 3u : 1u;
            const bool copy = run && exit.immediate != static_cast<std::uint32_t>(nvr::AppendRunKind::Repeat);
            const auto element = std::span<const std::uint64_t>(args).subspan(first, copy ? 1 : std::dynamic_extent);
            const auto add_words = element.size();
            bool in_reg = false;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto ref = resolve_object_ref_locked(args[0], "append-element");
                in_reg = heap_.in_region(ref);
            }
            if (!in_reg) {
                charge_meta_heap_cells_checked(worker_id, add_words, "append-element");
            } else {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                if (limits_.max_stack_cells > 0 && live_stack_cells_ + add_words > limits_.max_stack_cells) {
                    raise_fault(TrapKind::StackLimit, "stack cell limit exceeded in region append");
                }
                live_stack_cells_ += add_words;
                peak_stack_cells_ = std::max(peak_stack_cells_, live_stack_cells_);
            }
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "append-element");
            const auto tid = heap_.type(ref);
            if (const auto* words = nvr::collection_components(image_, tid)) {
                for (std::size_t i = 0; i < element.size(); ++i) {
                    if (nvr::is_reference(image_.types[(*words)[i]].kind)) {
                        regions_.publish_if_container_shared(image_, heap_, args[0], element[i]);
                    }
                }
                heap_.append_words(ref, element);
            } else {
                if (nvr::is_reference(image_.types[image_.types[tid].reference].kind)) {
                    regions_.publish_if_container_shared(image_, heap_, args[0], element.front());
                }
                heap_.append(ref, element.front());
            }
            if (run) store_result(args[1]);
            break;
        }
        case nvr::StateOp::RemoveElement: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "remove-element");
            const std::size_t idx = static_cast<std::size_t>(args[1]);
            const auto* words = nvr::collection_components(image_, heap_.type(ref));
            const std::size_t stride = words ? words->size() : 1;
            const std::size_t elem_count = heap_.length(ref) / stride;
            if (idx >= elem_count) {
                raise_fault(TrapKind::IndexOutOfBounds, "remove index out of bounds");
            }
            const std::uint64_t before = heap_.cells(ref);
            if (words) heap_.remove_words(ref, idx * stride, stride);
            else heap_.remove(ref, idx);
            const std::uint64_t after = heap_.cells(ref);
            if (before > after) {
                const std::uint64_t rel = before - after;
                if (heap_.in_region(ref)) live_stack_cells_ = rel <= live_stack_cells_ ? live_stack_cells_ - rel : 0;
                else sub_heap_cells_locked(rel);
            }
            break;
        }
        case nvr::StateOp::ReadVersion: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "read-version");
            store_result(heap_.version(ref));
            break;
        }
        case nvr::StateOp::ConstructText: {
            std::string bytes;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto src = resolve_object_ref_locked(args[0], "construct-text");
                const std::size_t len = heap_.length(src);
                bytes.resize(len);
                heap_.copy_out(src, bytes.data(), ElementWidth::W1);
            }
            const auto kind = image_.types[exit.immediate].kind;
            if (kind == nvr::TypeKind::Text && !nvr::valid_utf8(bytes)) {
                raise_fault(TrapKind::InvalidText, "construct-text received invalid UTF-8");
            }
            const auto ek = kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes;
            const std::uint64_t cells = 1ULL + bytes.size();
            const std::uint64_t h = allocate_managed(
                worker_id, &task, cells, 1, false,
                [&](Heap& hp) { return hp.create_text(ek, exit.immediate, bytes); });
            store_result(h);
            break;
        }
        case nvr::StateOp::TextFromUtf8: {
            std::string bytes;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto src = resolve_object_ref_locked(args[0], "text-from-utf8");
                const std::size_t len = heap_.length(src);
                bytes.resize(len);
                heap_.copy_out(src, bytes.data(), ElementWidth::W1);
            }
            const bool valid = nvr::valid_utf8(bytes);
            const auto& layout = image_.layouts[exit.immediate];
            const std::uint32_t text_type = layout.fields[1];
            const std::uint64_t text_cells = 1ULL + (valid ? bytes.size() : 0);
            const std::uint64_t text_h = allocate_managed(
                worker_id, &task, text_cells, 1, false,
                [&](Heap& hp) {
                    return hp.create_text(EntryKind::Text, text_type,
                                          valid ? std::string_view(bytes) : std::string_view{});
                });
            temp_guard.push(text_h);
            const std::uint64_t obj_cells = Heap::object_cells(2);
            const std::uint64_t obj_h = allocate_managed(
                worker_id, &task, obj_cells, 1, false,
                [&](Heap& hp) { return hp.create_object(exit.immediate, 2); });
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto oref = heap_.find(obj_h);
                regions_.publish_if_container_shared(image_, heap_, obj_h, text_h);
                heap_.set_field(oref, 0, valid ? 1 : 0);
                heap_.set_field(oref, 1, text_h);
            }
            store_result(obj_h);
            break;
        }
        case nvr::StateOp::TextSlice: {
            std::string slice;
            std::uint32_t text_type = 0;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto ref = resolve_object_ref_locked(args[0], "text-slice");
                text_type = heap_.type(ref);
                const std::string_view sv = heap_.text(ref);
                const std::size_t start = static_cast<std::size_t>(args[1]);
                const std::size_t end = static_cast<std::size_t>(args[2]);
                if (!utf8_byte_count_valid_slice(sv, start, end)) {
                    raise_fault(TrapKind::IndexOutOfBounds, "invalid text slice range");
                }
                slice.assign(sv.substr(start, end - start));
            }
            const std::uint64_t h = allocate_managed(
                worker_id, &task, 1ULL + slice.size(), 1, false,
                [&](Heap& hp) { return hp.create_text(EntryKind::Text, text_type, slice); });
            store_result(h);
            break;
        }
        case nvr::StateOp::TextEqual: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto r1 = resolve_object_ref_locked(args[0], "text-equal");
            const auto r2 = resolve_object_ref_locked(args[1], "text-equal");
            store_result(heap_.text(r1) == heap_.text(r2) ? 1 : 0);
            break;
        }
        case nvr::StateOp::ConcatText: {
            std::vector<std::string> parts(args.size());
            std::size_t total = 0;
            std::uint32_t text_type = 0;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                for (std::size_t i = 0; i < args.size(); ++i) {
                    const auto ref = resolve_object_ref_locked(args[i], "concat-text");
                    if (i == 0) text_type = heap_.type(ref);
                    const auto sv = heap_.text(ref);
                    parts[i].assign(sv);
                    total += sv.size();
                }
            }
            std::vector<std::string_view> views;
            views.reserve(parts.size());
            for (const auto& p : parts) views.push_back(p);
            const std::uint64_t h = allocate_managed(
                worker_id, &task, 1ULL + total, 1, false,
                [&](Heap& hp) { return hp.create_text_parts(text_type, total, views); });
            store_result(h);
            break;
        }
        case nvr::StateOp::ScalarText: {
            std::string formatted;
            if (args.size() == 1) {
                formatted = scalar_text(image_.types[exit.arguments[0].type], args[0]);
            } else {
                const std::size_t ordinal = static_cast<std::size_t>(args[0]);
                if (ordinal + 1 >= args.size()) {
                    raise_fault(TrapKind::IndexOutOfBounds, "enum ordinal out of range in scalar-text");
                }
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto ref = resolve_object_ref_locked(args[ordinal + 1], "scalar-text");
                formatted.assign(heap_.text(ref));
            }
            const std::uint32_t text_type = image_.functions[task.frame_stack.current().function].frame_types[exit.result_slot];
            const std::uint64_t h = allocate_managed(
                worker_id, &task, 1ULL + formatted.size(), 1, false,
                [&](Heap& hp) { return hp.create_text(EntryKind::Text, text_type, formatted); });
            store_result(h);
            break;
        }
        case nvr::StateOp::ClassHash: {
            if (args[0] == 0) {
                store_result(0);
                break;
            }
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "class-hash");
            const std::uint64_t id = heap_.ensure_identity(ref);
            std::uint64_t x = id * 0x9E3779B97F4A7C15ULL;
            x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
            store_result(static_cast<std::uint32_t>(x ^ (x >> 32U)));
            break;
        }
        case nvr::StateOp::ClassText: {
            std::string formatted;
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto nref = resolve_object_ref_locked(args[1], "class-text");
                formatted.assign(heap_.text(nref));
                if (args[0] == 0) {
                    formatted += "(nil)";
                } else {
                    const auto oref = resolve_object_ref_locked(args[0], "class-text");
                    const std::uint64_t id = heap_.ensure_identity(oref);
                    formatted += "@" + std::to_string(id);
                }
            }
            const std::uint32_t text_type = image_.functions[task.frame_stack.current().function].frame_types[exit.result_slot];
            const std::uint64_t h = allocate_managed(
                worker_id, &task, 1ULL + formatted.size(), 1, false,
                [&](Heap& hp) { return hp.create_text(EntryKind::Text, text_type, formatted); });
            store_result(h);
            break;
        }
        case nvr::StateOp::ClassIs: {
            if (args[0] == 0) {
                store_result(0);
                break;
            }
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "class-is");
            store_result(type_derives(image_, heap_.type(ref), exit.immediate) ? 1 : 0);
            break;
        }
        case nvr::StateOp::ClassCast: {
            if (args[0] == 0) {
                if (args.size() > 1 && args[1] != 0) {
                    const std::uint32_t policy_layout = static_cast<std::uint32_t>(args[1] - 1);
                    if (!type_derives(image_, policy_layout, exit.immediate)) {
                        raise_fault(TrapKind::InvalidCast, "invalid cast on policy-carrying nil");
                    }
                }
                store_result(0);
                break;
            }
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "class-cast");
            if (!type_derives(image_, heap_.type(ref), exit.immediate)) {
                raise_fault(TrapKind::InvalidCast, "invalid class cast");
            }
            store_result(args[0]);
            break;
        }
        case nvr::StateOp::RetainCellStorage:
        case nvr::StateOp::RetainObjectStorage: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "retain-storage");
            if (heap_.in_region(ref)) {
                raise_fault(TrapKind::InvalidRegion, "cannot retain region storage");
            }
            if (heap_.is_storage_handle(args[0])) {
                store_result(args[0]);
                break;
            }
            if (heap_.last_handle() + 1 > limits_.max_handles) {
                raise_fault(TrapKind::HandleLimit, "handle limit exceeded retaining storage");
            }
            const std::uint64_t sh = heap_.retain_storage(args[0], ref);
            regions_.register_shared(sh);
            store_result(sh);
            break;
        }
        case nvr::StateOp::RegisterSoftCell: {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const auto ref = resolve_object_ref_locked(args[0], "register-soft-cell");
            if (heap_.in_region(ref)) {
                raise_fault(TrapKind::InvalidRegion, "cannot register soft cell in region");
            }
            const std::uint32_t lid = heap_.type(ref);
            if (lid >= image_.layouts.size() || image_.layouts[lid].fields.size() != 3 ||
                image_.layouts[lid].parent != nvr::absent) {
                raise_fault(TrapKind::InvalidHandle, "invalid soft cell layout");
            }
            regions_.mark_soft_cell(args[0], true);
            soft_cells_.push_back(args[0]);
            store_result(args[0]);
            break;
        }
        case nvr::StateOp::EnterRegion: {
            const std::uint64_t tok = next_region_token_.fetch_add(1, std::memory_order_relaxed);
            task.frame_stack.push_region(live_stack_cells_approx(), tok);
            store_result(tok);
            break;
        }
        case nvr::StateOp::ReleaseRegion: {
            const std::uint64_t tok = args[0];
            auto* reg = find_open_region(task, tok);
            if (!reg || reg->frame_depth != task.frame_stack.depth()) {
                raise_fault(TrapKind::InvalidRegion, "release-region invalid token or wrong frame");
            }
            release_regions_down_to(task, reg->region_id);
            break;
        }
        case nvr::StateOp::MoveToRegion: {
            const std::uint64_t entry_h = args[0];
            const std::uint64_t dest_tok = args[1];
            move_to_region(task, entry_h, dest_tok, exit.immediate == 1);
            break;
        }
        case nvr::StateOp::HookEnter: {
            if (task.frame_stack.current_frame_hook_count() >= nvr::max_hook_events) {
                raise_fault(TrapKind::HookLimit, "class hook nesting limit exceeded");
            }
            ParallelFrameStack::HookEntry entry{
                exit.immediate, static_cast<std::uint32_t>(args[0]), args[1], task.frame_stack.depth()};
            task.frame_stack.push_hook(entry);
            break;
        }
        case nvr::StateOp::HookLeave: {
            if (!task.frame_stack.has_hook() || task.frame_stack.current_frame_hook_count() == 0) {
                raise_fault(TrapKind::InvalidHook, "invalid class hook operation: empty hook stack");
            }
            task.frame_stack.pop_hook();
            break;
        }
        case nvr::StateOp::Kernel:
            break;
        }
    }

    std::size_t live_stack_cells_approx() {
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        return live_stack_cells_;
    }

    ParallelFrameStack::RegionEntry* find_open_region(ParallelTask& task, std::uint64_t tok) {
        return task.frame_stack.find_region_by_id(tok);
    }

    void release_regions_down_to(ParallelTask& task, std::uint64_t region_id) {
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        while (task.frame_stack.has_region()) {
            auto popped = task.frame_stack.pop_region();
            for (std::uint64_t h : popped.handles) {
                const auto ref = heap_.find(h);
                if (ref) {
                    const std::uint64_t c = heap_.cells_released_by(h, ref);
                    live_stack_cells_ = c <= live_stack_cells_ ? live_stack_cells_ - c : 0;
                    heap_.free(h);
                    record_released_handle_locked(h);
                    regions_.clear_handle(h);
                }
            }
            if (popped.region_id == region_id) break;
        }
    }

    void move_to_region(ParallelTask& task, std::uint64_t entry_h, std::uint64_t token, bool returning) {
        if (!entry_h && returning) return;
        std::lock_guard lock(heap_mutex_);
        auto& stack = task.frame_stack;
        auto* dest = find_open_region(task, token);
        if (!dest && token != nvr::static_region_token)
            raise_fault(TrapKind::InvalidRegion, "destination region is not open");
        if (returning && dest && dest->frame_depth >= stack.depth())
            raise_fault(TrapKind::InvalidRegion, "result region must belong to a caller");
        auto& destination = dest ? dest->handles : static_handles_;
        auto* source = stack.owner_of(entry_h);
        std::vector<std::uint64_t> todo{entry_h};
        while (!todo.empty()) {
            const auto h = todo.back();
            todo.pop_back();
            if (std::ranges::find(destination, h) != destination.end()) continue;
            const auto ref = resolve_object_ref_locked(h, "move-to-region");
            if (returning && !heap_.in_region(ref)) continue;
            auto* owner = stack.owner_of(h);
            if (!owner || (dest && dest > owner) || (returning && owner->frame_depth != stack.depth()))
                raise_fault(TrapKind::InvalidRegion, "invalid region transfer");
            std::erase(owner->handles, h);
            destination.push_back(h);
            visit_references(ref, [&](auto child) {
                if (!child) return;
                if (returning) {
                    const auto item = heap_.find(child);
                    if (item && heap_.kind(item) == EntryKind::Array) todo.push_back(child);
                } else if (stack.owner_of(child) == source) todo.push_back(child);
            });
        }
    }

    void execute_kernel_op(std::size_t worker_id, ParallelTask& task,
                           const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const auto& kentry = image_.kernels.at(exit.immediate);
        const auto* kinfo = kernels::find_kernel(kentry.name, kentry.abi_version);
        if (!kinfo || !kinfo->thunk) {
            raise_fault(TrapKind::Program, "missing kernel " + kentry.name,
                        static_cast<std::uint32_t>(nvr::TrapReason::InvalidDispatch));
        }

        const auto& binding = kernels::binding_of(*kinfo);
        if (binding.problem || kinfo->param_count > detail::max_kernel_params ||
            binding.arguments.size() != args.size()) {
            raise_fault(TrapKind::InvalidCompletion, "invalid kernel binding");
        }
        // Keep views stable through write-back. The common ABI adapter only
        // allocates once it has stopped using all borrowed input pointers.
        std::unique_lock lock(heap_mutex_);
        auto& scratch = worker_scratches_[worker_id];
        ScopedTempRoots temp(scratch);
        const auto prepare = [&](std::span<const std::uint64_t> roots) {
            if (lock.owns_lock()) lock.unlock();
            for (auto h : roots) temp.push(h);
        };
        const auto value = detail::invoke_kernel(image_, heap_, binding, scratch.kernel, exit, args,
            [&](auto h, auto) { return resolve_object_ref_locked(h, "kernel"); },
            [&](auto cost) { charge_steps(worker_id, task, cost); },
            [&](auto kind, auto type, std::string_view bytes, auto roots) {
                prepare(roots);
                return allocate_managed(worker_id, &task, Heap::text_cells(bytes.size()), 1, false,
                    [&](Heap& hp) { return hp.create_text(kind, type, bytes); });
            },
            [&](auto type, std::string_view bytes, auto roots) {
                prepare(roots);
                return allocate_managed(worker_id, &task, 1 + bytes.size(), 1, false,
                    [&](Heap& hp) { return hp.create_byte_collection(EntryKind::List, type, bytes); });
            },
            [&](auto layout, std::span<const std::uint64_t> fields, auto roots) {
                prepare(roots);
                return allocate_managed(worker_id, &task, 1 + fields.size(), 1, false,
                    [&](Heap& hp) { return hp.create_object(layout, fields); });
            },
            [](TrapKind kind, std::string msg = {}, std::uint32_t reason = 0) {
                raise_fault(kind, std::move(msg), reason);
            });
        if (exit.result_slot != nvr::absent) task.frame_stack.write_slot(exit.result_slot, value);
    }

    // Host marshaling between Heap objects and HostValue.
    std::uint64_t host_answer_cells(const HostValue& value, std::uint32_t type_index, unsigned depth) const {
        if (depth > kMaxHostConvertDepth) return 0;
        const auto& t = image_.types[type_index];
        switch (t.kind) {
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes:
            return 1 + value.bytes.size();
        case nvr::TypeKind::Object:
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const bool tuple = (t.kind == nvr::TypeKind::Object);
            if (!tuple && byte_element_type(image_.types[t.reference])) {
                return 1 + value.bytes.size();
            }
            std::uint64_t cells = 1 + value.elements.size();
            for (std::size_t i = 0; i < value.elements.size(); ++i) {
                std::uint32_t elem = t.reference;
                if (tuple) {
                    const auto& fields = image_.layouts[t.reference].fields;
                    if (i >= fields.size()) break;
                    elem = fields[i];
                }
                if (nvr::is_reference(image_.types[elem].kind)) {
                    cells += host_answer_cells(value.elements[i], elem, depth + 1);
                }
            }
            return cells;
        }
        default:
            return 0;
        }
    }

    HostValue value_to_host_locked(std::uint64_t bits, std::uint32_t type_index, unsigned depth) {
        if (depth > kMaxHostConvertDepth) {
            raise_fault(TrapKind::InvalidHandle, "host value nesting limit exceeded");
        }
        const auto& t = image_.types[type_index];
        if (!nvr::is_reference(t.kind)) {
            if (t.kind == nvr::TypeKind::Void) return HostValue{};
            return HostValue{bits & type_mask(t), {}, {}};
        }
        if (bits == 0) {
            raise_fault(TrapKind::NilReference, "nil reference passed to host service");
        }
        const auto ref = resolve_object_ref_locked(bits, "value-to-host");
        switch (t.kind) {
        case nvr::TypeKind::Text: {
            const auto sv = heap_.text(ref);
            return HostValue{0, std::string(sv), {}};
        }
        case nvr::TypeKind::Bytes: {
            std::string b(heap_.length(ref), '\0');
            heap_.copy_out(ref, b.data(), ElementWidth::W1);
            return HostValue{0, std::move(b), {}};
        }
        case nvr::TypeKind::Object: {
            HostValue out;
            const auto& fields = image_.layouts[t.reference].fields;
            out.elements.reserve(fields.size());
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (!heap_.initialized(ref, static_cast<std::uint32_t>(i))) {
                    raise_fault(TrapKind::UninitializedField, "uninitialized field in host argument");
                }
                out.elements.push_back(value_to_host_locked(
                    heap_.field(ref, static_cast<std::uint32_t>(i)), fields[i], depth + 1));
            }
            return out;
        }
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const auto& elem_t = image_.types[t.reference];
            const std::size_t len = heap_.length(ref);
            if (byte_element_type(elem_t)) {
                std::string b(len, '\0');
                heap_.copy_out(ref, b.data(), ElementWidth::W1);
                return HostValue{0, std::move(b), {}};
            }
            HostValue out;
            out.elements.reserve(len);
            for (std::size_t i = 0; i < len; ++i) {
                out.elements.push_back(value_to_host_locked(heap_.element(ref, i), t.reference, depth + 1));
            }
            return out;
        }
        default:
            return HostValue{};
        }
    }

    std::uint64_t host_to_value(std::size_t worker_id, ParallelTask& task,
                                const HostValue& val, std::uint32_t type_index, unsigned depth) {
        if (depth > kMaxHostConvertDepth) {
            raise_fault(TrapKind::InvalidCompletion, "host completion exceeds nesting depth");
        }
        const auto& t = image_.types[type_index];
        switch (t.kind) {
        case nvr::TypeKind::Void:
            return 0;
        case nvr::TypeKind::Bool:
        case nvr::TypeKind::Unsigned:
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Float:
        case nvr::TypeKind::BFloat: {
            const std::uint64_t m = type_mask(t);
            if ((val.bits & ~m) != 0) {
                raise_fault(TrapKind::InvalidCompletion, "scalar completion exceeds type width");
            }
            return val.bits & m;
        }
        case nvr::TypeKind::Text: {
            if (!nvr::valid_utf8(val.bytes)) {
                raise_fault(TrapKind::InvalidCompletion, "host returned invalid UTF-8 text");
            }
            return allocate_managed(
                worker_id, &task, 1ULL + val.bytes.size(), 1, false,
                [&](Heap& hp) { return hp.create_text(EntryKind::Text, type_index, val.bytes); });
        }
        case nvr::TypeKind::Bytes: {
            return allocate_managed(
                worker_id, &task, 1ULL + val.bytes.size(), 1, false,
                [&](Heap& hp) { return hp.create_text(EntryKind::Bytes, type_index, val.bytes); });
        }
        case nvr::TypeKind::Object: {
            const auto& fields = image_.layouts[t.reference].fields;
            if (val.elements.size() != fields.size()) {
                raise_fault(TrapKind::InvalidCompletion, "host object field count mismatch");
            }
            WorkerScratch& ws = worker_scratches_[worker_id];
            ScopedTempRoots temp(ws);
            std::vector<std::uint64_t> converted(fields.size());
            for (std::size_t i = 0; i < fields.size(); ++i) {
                converted[i] = host_to_value(worker_id, task, val.elements[i], fields[i], depth + 1);
                if (nvr::is_reference(image_.types[fields[i]].kind)) temp.push(converted[i]);
            }
            const std::uint64_t obj = allocate_managed(
                worker_id, &task, Heap::object_cells(fields.size()), 1, false,
                [&](Heap& hp) { return hp.create_object(t.reference, fields.size()); });
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto oref = heap_.find(obj);
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    heap_.set_field(oref, static_cast<std::uint32_t>(i), converted[i]);
                }
            }
            return obj;
        }
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const auto ekind = t.kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto& etype = image_.types[t.reference];
            if (byte_element_type(etype)) {
                return allocate_managed(
                    worker_id, &task, 1ULL + val.bytes.size(), 1, false,
                    [&](Heap& hp) {
                        std::vector<std::uint64_t> bytes(val.bytes.size());
                        for (std::size_t i = 0; i < val.bytes.size(); ++i) {
                            bytes[i] = static_cast<std::uint8_t>(val.bytes[i]);
                        }
                        return hp.create_collection(ekind, type_index, ElementWidth::W1, bytes);
                    });
            }
            WorkerScratch& ws = worker_scratches_[worker_id];
            ScopedTempRoots temp(ws);
            std::vector<std::uint64_t> converted;
            converted.reserve(val.elements.size());
            for (const auto& elem : val.elements) {
                const std::uint64_t v = host_to_value(worker_id, task, elem, t.reference, depth + 1);
                if (nvr::is_reference(etype.kind)) temp.push(v);
                converted.push_back(v);
            }
            const auto w = heap_width(image_, t.reference);
            return allocate_managed(
                worker_id, &task, 1ULL + converted.size(), 1, false,
                [&](Heap& hp) { return hp.create_collection(ekind, type_index, w, converted); });
        }
        default:
            return 0;
        }
    }

    bool valid_process_exit(const nvr::Import& imp, const HostCompletion& c) const {
        return c.exit_status.has_value() && imp.name == "neura.process.exit" && imp.interface_version == 1;
    }

    void trigger_process_exit(std::int32_t status) {
        std::lock_guard<std::mutex> lock(scheduler_mutex_);
        if (!terminal_event_) {
            Event ev;
            ev.kind = Event::Kind::Completed;
            ev.status = status;
            terminal_event_ = std::move(ev);
        }
        pool_.stop();
        coord_changed_.notify_one();
        coordinator_wake_.notify();
    }

    void record_fatal_trap(const Trap& t) {
        bool won = false;
        {
            std::lock_guard<std::mutex> lock(scheduler_mutex_);
            if (!terminal_event_) {
                Event ev;
                ev.kind = Event::Kind::Trapped;
                ev.status = exit_status(t);
                ev.trap = t;
                terminal_event_ = std::move(ev);
                won = true;
            }
        }
        if (won && limits_.task_dump && limits_.task_dump->on_trap && limits_.task_dump->write &&
            !trap_dumped_.exchange(true, std::memory_order_acq_rel)) {
            limits_.task_dump->write(dump_tasks(limits_.task_dump->format));
        }
        pool_.stop();
        coord_changed_.notify_one();
        coordinator_wake_.notify();
    }

    // Two-phase wakeup helper: updates state under `t.mutex`, pushes to pool on transition.
    bool wake_task(ParallelTask& t, std::uint64_t expected_epoch,
                   std::uint32_t outcome,
                   std::optional<std::pair<std::uint64_t, std::uint32_t>> take_val = std::nullopt,
                   std::optional<std::uint64_t> select_arm = std::nullopt) {
        bool push_to_pool = false;
        bool channel_wake = false;
        TaskKey key = t.key;
        {
            std::lock_guard<std::mutex> tlock(t.mutex);
            if (t.state != Lifecycle::Parking && t.state != Lifecycle::Parked) {
                return false;
            }
            if (t.park_epoch != expected_epoch) {
                return false;
            }
            if (outcome == static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled)) {
                if (t.park_reason == ParkReason::Timer)
                    t.parked_select_arms.push_back({nvr::SelectArm::Timer, t.saved_args.at(0)});
                if (t.park_reason == ParkReason::ChannelSend || t.park_reason == ParkReason::ChannelReceive)
                    t.parked_select_arms.push_back({t.park_reason == ParkReason::ChannelSend ?
                        nvr::SelectArm::Send : nvr::SelectArm::Receive, t.saved_args.at(0)});
            }
            t.has_park_send_value = false;
            t.wake_outcome = outcome;
            if (take_val) {
                t.has_take_value = true;
                t.take_value = take_val->first;
                t.take_type = take_val->second;
            }
            if (select_arm) {
                t.select_resolved = true;
                t.chosen_select_arm = *select_arm;
                ++t.selection_generation;
                t.parked_select_arms.clear();
            }
            if (t.state == Lifecycle::Parked) {
                if (t.result_slot != nvr::absent) {
                    t.frame_stack.write_slot(t.result_slot, outcome);
                }
                if (!t.frame_stack.empty()) {
                    t.frame_stack.current().current_block = t.resume_block;
                }
                channel_wake = t.park_reason == ParkReason::ChannelSend || t.park_reason == ParkReason::ChannelReceive;
                t.state = Lifecycle::Runnable;
                metrics_->add_parked_tasks(-1);
                push_to_pool = true;
            } else {
                // Still inside Parking transition: set woken_early + Runnable so parker won't sleep.
                t.state = Lifecycle::Runnable;
                t.woken_early = true;
            }
        }
        if (push_to_pool) {
            const std::uint32_t wid = thread_worker_index();
            enqueue_ready(key, wid, channel_wake);
        }
        return true;
    }

    // Completes transition from Parking -> Parked or immediately back to Running if woken_early.
    // Caller must already have transitioned `task.state = Lifecycle::Parking` and incremented `park_epoch`.
    // Returns true if task actually parked (worker should drop pin and return to pool).
    bool finalize_park_or_resume(ParallelTask& task, ParkReason reason, std::uint32_t resume_block,
                                 std::uint32_t result_slot) {
        std::lock_guard<std::mutex> tlock(task.mutex);
        if (task.woken_early && task.state == Lifecycle::Runnable) {
            task.woken_early = false;
            task.state = Lifecycle::Running;
            task.frame_stack.current().current_block = resume_block;
            if (result_slot != nvr::absent) {
                task.frame_stack.write_slot(result_slot, task.wake_outcome);
            }
            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::TaskWake, task.logical_id.canonical, 0,
                    task.chosen_select_arm, static_cast<std::int64_t>(task.wake_outcome), 0,
                    thread_worker_index(), {}});
            }
            return false;
        }
        park_locked(task, reason, resume_block, result_slot, thread_worker_index());
        return true;
    }

    // When both the waiter list and the task remain locked, registration
    // and publication are one transition. No early-wake window is needed.
    void park_locked(ParallelTask& task, ParkReason reason, std::uint32_t resume_block,
                     std::uint32_t result_slot, std::uint32_t worker) {
        task.state = Lifecycle::Parked;
        task.park_reason = reason;
        task.resume_block = resume_block;
        task.result_slot = result_slot;
        metrics_->add_parked_tasks(1);
        if (recorder_ || replayer_) {
            observe_fixed<ParallelEventKind::TaskPark>(task.logical_id.canonical, 0,
                static_cast<std::uint64_t>(reason), resume_block, 0, worker);
        }
    }

    // Tracing gives whole task slices and coordinator deliveries a single
    // commit order. Replay dispatches only the recorded runnable task. It
    // never speculates an exit or forces an unready select arm.
    template<ParallelEventKind kind>
    void observe_fixed(std::uint64_t task, std::uint64_t related, std::uint64_t object, std::int64_t value,
                       std::uint64_t sequence, std::uint32_t worker) {
        if (recorder_) recorder_->record_fixed<kind>(task, related, object, value, sequence, worker);
        else observe({0, kind, task, related, object, value, sequence, worker, {}});
    }

    void observe(ParallelTraceEvent event) {
        if (recorder_) {
            recorder_->record(std::move(event));
        } else if (replayer_) {
            const auto got = replayer_->try_consume(event.kind, event.task_canonical,
                                                    event.object_id, event.related_task_canonical);
            if (got.outcome != ParallelTraceReplayer::GateOutcome::Matched ||
                got.event.value_i64 != event.value_i64 || got.event.value_u64 != event.value_u64 ||
                got.event.payload != event.payload) {
                throw std::runtime_error("Trace v5 divergence at " + std::string(to_string(event.kind)) +
                    " for task " + std::to_string(event.task_canonical) + " " + got.diagnostic.message);
            }
        }
    }

    std::int64_t task_clock(const ParallelTask& task) {
        if (!recorder_ && !replayer_) return clock_->now();
        const auto now = replayer_ ? replayer_->try_peek_current().value().value_i64 : clock_->now();
        observe({0, ParallelEventKind::ClockRead, task.logical_id.canonical, 0, 0, now, 0, thread_worker_index(), {}});
        return now;
    }

    HostCompletion recorded_answer(std::uint64_t sequence) const {
        const auto next = replayer_->try_peek_current();
        HostCompletion answer;
        if (!next || next->kind != ParallelEventKind::HostComplete ||
            next->value_i64 != static_cast<std::int64_t>(sequence) ||
            !decode_host_completion(next->payload, answer)) {
            throw std::runtime_error("Trace v5 divergence at host completion");
        }
        return answer;
    }

    void enqueue_ready(TaskKey key, std::size_t local = SIZE_MAX, bool channel_wake = false) {
        if (replayer_) {
            auto pin = tasks_.pin(key);
            if (!pin || !replay_ready_.emplace(pin->logical_id.canonical, key).second)
                throw std::runtime_error("Trace v5 duplicate or retired task");
        } else if (local < worker_count_) {
            // A single worker can consume its next local wake directly.
            // So can any worker for the peer of a channel operation: the
            // waker usually parks on the same channel next, and a peer
            // pushed to the pool instead costs a wake of a sleeping worker
            // per handoff, which then steals the peer away just before
            // this worker runs out of work and sleeps in its turn. A waker
            // that keeps running gives way at the end of its slice, where
            // it goes to the global queue for another worker to take, so a
            // pair that computes on both sides still spreads out. Every
            // global_poll_interval-th wake in a row goes to the pool.
            // The owner cannot sleep or skip a yield with a pending key.
            auto& scratch = worker_scratches_[local];
            if ((worker_count_ == 1 || channel_wake) && !scratch.next_local &&
                scratch.local_pop_streak < config_.global_poll_interval) {
                scratch.next_local = key;
                ++scratch.local_pop_streak;
                metrics_->worker(local).local_pops.fetch_add(1, std::memory_order_relaxed);
            } else {
                pool_.push_local(local, key, true);
            }
        } else pool_.push_global(key);
    }

    void verify_transferable_value(std::uint64_t val, std::uint32_t type_id) {
        if (!image_.transferable_layouts) {
            raise_fault(TrapKind::InvalidTaskOperation, "image lacks TRNS transferable layouts");
        }
        const auto& t = image_.types[type_id];
        if (!nvr::is_reference(t.kind)) return;
        if (val == 0 || t.kind == nvr::TypeKind::Text || t.kind == nvr::TypeKind::Bytes) return;
        if (t.kind != nvr::TypeKind::Object) {
            raise_fault(TrapKind::InvalidTaskOperation, "non-transferable reference type");
        }
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        std::unordered_set<std::uint64_t> visited;
        std::deque<std::uint64_t> q{val};
        while (!q.empty()) {
            const std::uint64_t h = q.front();
            q.pop_front();
            if (h == 0 || !visited.insert(h).second) continue;
            const auto ref = resolve_object_ref_locked(h, "transferable-check");
            const std::uint32_t lid = heap_.type(ref);
            const auto& trns = *image_.transferable_layouts;
            if (!std::binary_search(trns.begin(), trns.end(), lid)) {
                raise_fault(TrapKind::InvalidTaskOperation,
                            "object layout " + std::to_string(lid) + " is not transferable");
            }
            const auto& ftypes = image_.layouts[lid].fields;
            for (std::uint32_t fi = 0; fi < ftypes.size() && fi < heap_.field_count(ref); ++fi) {
                if (!heap_.initialized(ref, fi)) continue;
                const auto& ft = image_.types[ftypes[fi]];
                if (ft.kind == nvr::TypeKind::Object) q.push_back(heap_.field(ref, fi));
            }
        }
    }

    bool is_scheduler_object_handle_locked(std::uint64_t h) const {
        return channels_.contains(h) || timers_.contains(h) || guards_.contains(h);
    }

    std::shared_ptr<ChannelState> find_channel(std::uint64_t h) {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        auto it = channels_.find(h);
        return it == channels_.end() ? nullptr : it->second;
    }

    // Channel registries and wait queues are mutated by workers. With
    // a single writer, transfers cannot overlap removal, select or GC.
    // Cancellation from the coordinator still races at the task's mutex.
    ChannelState* channel_for_transfer(std::size_t worker, std::uint64_t h, std::shared_ptr<ChannelState>& keep_alive) {
        if (serial_commits_) {
            auto it = channels_.find(h);
            return it == channels_.end() ? nullptr : it->second.get();
        }
        // Send and receive cannot reenter this worker or safepoint.
        // Keep a bounded set of rendezvous pins across transfers. Never
        // retain a message buffer after its channel is explicitly freed.
        auto& slots = worker_scratches_[worker].rendezvous_channels;
        auto& cached = slots[h % slots.size()];
        if (cached && cached->id == h && !cached->retired.load(std::memory_order_acquire))
            return cached.get();
        auto& buffers = worker_scratches_[worker].buffered_channels;
        auto& buffered = buffers[h % buffers.size()];
        keep_alive = buffered.lock();
        if (keep_alive && keep_alive->id == h && !keep_alive->retired.load(std::memory_order_acquire))
            return keep_alive.get();
        keep_alive = find_channel(h);
        if (keep_alive && !keep_alive->capacity) cached = keep_alive;
        if (keep_alive && keep_alive->capacity) buffered = keep_alive;
        return keep_alive.get();
    }

    std::shared_ptr<GuardState> find_guard(std::uint64_t h) {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        auto it = guards_.find(h);
        return it == guards_.end() ? nullptr : it->second;
    }

    std::uint64_t innermost_scope(const ParallelTask& task) const noexcept {
        return !task.scope_stack.empty() ? task.scope_stack.back() : task.spawned_in_scope;
    }

    // Only workers charge the execution. With a sole mutator no other
    // slice can reclaim credits. Read its total only after the worker joins.
    bool try_charge(std::size_t worker_id, std::uint64_t count) {
        if (!serial_commits_) return step_slices_[worker_id]->consume(count);
        if (count > limits_.max_steps - single_steps_) return false;
        single_steps_ += count;
        return true;
    }

    std::uint64_t total_steps() const {
        return serial_commits_ ? single_steps_ : step_budget_.consumed_approx();
    }

    void flush_step_metrics(std::size_t worker_id) {
        auto& pending = worker_scratches_[worker_id].pending_steps;
        if (pending) {
            metrics_->worker(worker_id).steps_executed.fetch_add(pending, std::memory_order_relaxed);
            pending = 0;
        }
    }

    void note_steps(std::size_t worker_id, ParallelTask& task, std::uint64_t count) {
        if (limits_.profile) {
            function_steps_atomics_[task.frame_stack.current().function].fetch_add(count, std::memory_order_relaxed);
        }
        auto& pending = worker_scratches_[worker_id].pending_steps;
        pending += count;
        if (pending >= 1024) flush_step_metrics(worker_id);
    }

    void charge_steps(std::size_t worker_id, ParallelTask& task, std::uint64_t count) {
        if (!try_charge(worker_id, count)) {
            raise_fault(TrapKind::StepLimit, std::to_string(limits_.max_steps) + " steps");
        }
        if (!task.frame_stack.charge_step_ceilings(count)) {
            raise_fault(TrapKind::StepLimit, "frame max_steps limit exceeded");
        }
        // Structured lifetime keeps the inherited budget pointers valid
        // until every child finishes. Most scopes have no budget.
        for (auto* scope : task.step_scopes) {
            auto used = scope->steps_used.load(std::memory_order_relaxed);
            do {
                if (count > scope->step_limit - used) raise_fault(TrapKind::StepLimit, "scope step limit exceeded");
            } while (!scope->steps_used.compare_exchange_weak(used, used + count, std::memory_order_relaxed));
        }
        note_steps(worker_id, task, count);
    }

    void publish_value_if_ref(std::uint64_t val, std::uint32_t type_id) {
        if (val != 0 && type_id < image_.types.size() && nvr::is_reference(image_.types[type_id].kind)) {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            regions_.publish_graph(image_, heap_, val);
        }
    }

    bool task_context_cancelled(const ParallelTask& task) const {
        return task.cancel_requested.load(std::memory_order_acquire);
    }

    std::int64_t task_effective_deadline(const ParallelTask& task) const {
        std::int64_t d = nvr::no_deadline;
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        std::uint64_t sid = task.spawned_in_scope;
        while (sid != 0) {
            auto sit = scopes_.find(sid);
            if (sit == scopes_.end()) break;
            d = std::min(d, sit->second->deadline.load(std::memory_order_acquire));
            sid = sit->second->parent_id;
        }
        return d;
    }

    void cancel_scope_tree_locked(std::uint64_t root_scope_id, std::uint64_t actor_task_canonical) {
        std::deque<std::uint64_t> sq{root_scope_id};
        std::vector<TaskKey> tasks_to_wake;
        std::vector<std::uint64_t> reqs_to_cancel;

        while (!sq.empty()) {
            const std::uint64_t sid = sq.front();
            sq.pop_front();
            auto it = scopes_.find(sid);
            if (it == scopes_.end()) continue;
            auto& sc = *it->second;
            if (sc.cancelled.exchange(true)) continue;
            scope_deadlines_.erase({sc.deadline.load(), sid});
            for (std::uint64_t child_sid : sc.child_scopes) sq.push_back(child_sid);
            for (const TaskKey& tk : sc.live_child_tasks) tasks_to_wake.push_back(tk);

        }

        if (recorder_ || replayer_) {
            observe(ParallelTraceEvent{
                0, ParallelEventKind::ScopeCancel, actor_task_canonical, 0,
                root_scope_id, 0, 0, thread_worker_index(), {}});
        }

        for (const TaskKey& tk : tasks_to_wake) {
            if (auto pin = tasks_.pin(tk)) {
                bool cancel_parked = false;
                bool is_select_parked = false;
                std::uint64_t epoch = 0;
                std::uint64_t sgen = 0;
                std::uint32_t cancel_arm = nvr::absent;
                {
                    std::lock_guard<std::mutex> tlock(pin->mutex);
                    if (pin->cancel_requested.exchange(true)) continue;
                    metrics_->inc_tasks_cancelled();
                    for (std::uint64_t rseq : pin->started_requests) {
                        reqs_to_cancel.push_back(rseq);
                    }
                    if (pin->state == Lifecycle::Parked || pin->state == Lifecycle::Parking) {
                        if (pin->park_reason == ParkReason::HostWait && service_cancellable(pin->host_cont.import_index))
                            reqs_to_cancel.push_back(pin->waiting_host_seq);
                        if (pin->park_reason == ParkReason::ChannelSend ||
                            pin->park_reason == ParkReason::ChannelReceive ||
                            pin->park_reason == ParkReason::Timer) {
                            cancel_parked = true;
                            epoch = pin->park_epoch;
                        } else if (pin->park_reason == ParkReason::Select) {
                            for (std::size_t off = 0; off < pin->parked_select_arms.size(); ++off) {
                                const auto idx = (pin->selects_committed + off) % pin->parked_select_arms.size();
                                const auto kind = pin->parked_select_arms[idx].kind;
                                if (kind != nvr::SelectArm::Join && kind != nvr::SelectArm::Request) {
                                    is_select_parked = true;
                                    cancel_parked = true;
                                    cancel_arm = static_cast<std::uint32_t>(idx);
                                    epoch = pin->park_epoch;
                                    sgen = pin->selection_generation;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (cancel_parked) {
                    const std::uint32_t canc = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled);
                    if (is_select_parked) {
                        resolve_select_waiter(*pin, Waiter{tk, epoch, sgen, cancel_arm, 0}, canc, std::nullopt);
                    } else {
                        wake_task(*pin, epoch, canc, std::nullopt, std::nullopt);
                    }
                }
            }
        }

        for (std::uint64_t seq : reqs_to_cancel) {
            enqueue_coordinator_command(CoordinatorCommand{
                CoordinatorCommand::Kind::Cancel, seq, 0, {}, 0, true, true, {}});
        }
    }

    // Executes SchedulerOp exit. Returns false if the task has parked or finished (stop current slice).
    bool execute_scheduler_op(std::size_t worker_id, ParallelTask& task,
                              const nvr::Exit& exit, const BlockOutputs& outputs) {
        using Op = nvr::SchedulerOp;
        const auto op = exit.scheduler;
        const std::uint32_t cur_block = task.frame_stack.current().current_block;

        // A wait continues the already selected exit. Preserve lane arguments
        // even when assignments overwrite slots in the original block.
        auto& args = task.saved_args;
        if (!task.continuation) {
            args.clear();
            for (std::size_t i = 0; i < exit.arguments.size(); ++i)
                args.push_back(read_argument(task.frame_stack, exit, i, outputs));
        }
        // An operation can collect before it uses an argument, and the exit
        // may have overwritten the slot that kept it. While the task waits,
        // the continuation makes the arguments roots.
        ScopedTempRoots roots(worker_scratches_[worker_id]);
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (nvr::is_reference(image_.types[exit.arguments[i].type].kind)) roots.push(args[i]);
        }
        task.continuation = nullptr;
        const auto save_wait = [&] { task.continuation = &exit; };

        const auto advance_resume = [&]() {
            task.frame_stack.current().current_block = exit.resume;
            return true;
        };

        switch (op) {
        case Op::ScopeEnter: {
            charge_meta_heap_cells_checked(worker_id, kScopeRecordHeapCells, "scope");
            const std::uint64_t step_limit = args.empty() ? 0 : args[0];
            std::uint64_t sid = 0;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                sid = next_scope_id_++;
                auto node = std::make_unique<ScopeNode>();
                node->id = sid;
                node->parent_id = innermost_scope(task);
                node->owner = task.key;
                node->step_limit = step_limit;
                if (node->parent_id != 0) {
                    if (auto pit = scopes_.find(node->parent_id); pit != scopes_.end()) {
                        node->cancelled.store(pit->second->cancelled.load(std::memory_order_acquire));

                        pit->second->child_scopes.push_back(sid);
                    }
                }
                if (step_limit) task.step_scopes.push_back(node.get());
                scopes_[sid] = std::move(node);
            }
            task.scope_stack.push_back(sid);
            task.owned_scopes.insert(sid);
            if (exit.result_slot != nvr::absent) {
                task.frame_stack.write_slot(exit.result_slot, sid);
            }
            return advance_resume();
        }
        case Op::ScopeExit: {
            if (task.scope_stack.empty()) {
                raise_fault(TrapKind::InvalidTaskOperation, "scope-exit without an open scope");
            }
            const std::uint64_t sid = task.scope_stack.back();
            std::unique_lock<std::mutex> slock(scheduler_mutex_);
            auto sit = scopes_.find(sid);
            if (sit != scopes_.end() && !sit->second->live_child_tasks.empty()) {
                {
                    std::lock_guard tlock(task.mutex);
                    task.state = Lifecycle::Parking;
                    ++task.park_epoch;
                    task.woken_early = false;
                    save_wait();
                    sit->second->waiting_owner_exit = task.key;
                    sit->second->waiting_exit_epoch = task.park_epoch;
                }
                slock.unlock();
                return !finalize_park_or_resume(task, ParkReason::ScopeExit, cur_block, nvr::absent);
            }
            if (sit == scopes_.end()) raise_fault(TrapKind::InvalidTaskOperation, "missing scope");
            if (sit->second->step_limit) task.step_scopes.pop_back();
            if (const auto parent = sit->second->parent_id) std::erase(scopes_.at(parent)->child_scopes, sid);
            auto handles = std::move(sit->second->child_handles);
            scope_deadlines_.erase({sit->second->deadline.load(), sid});
            scopes_.erase(sit);
            slock.unlock();
            for (auto h : handles) {
                const auto key = task.child_handles.at(h);
                task.child_handles.erase(h);
                tasks_.retire(key);
            }

            {
                std::lock_guard hlock(heap_mutex_);
                sub_heap_cells_locked(kScopeRecordHeapCells + handles.size() * kTaskRecordHeapCells);
            }
            task.scope_stack.pop_back();
            task.owned_scopes.erase(sid);
            return advance_resume();
        }
        case Op::ScopeCancel: {
            const std::uint64_t sid = args[0];
            if (!task.owned_scopes.contains(sid)) {
                raise_fault(TrapKind::InvalidTaskOperation, "scope-cancel on unowned scope");
            }
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            cancel_scope_tree_locked(sid, task.logical_id.canonical);
            return advance_resume();
        }
        case Op::ScopeIsCancelled: {
            const std::uint64_t sid = args[0];
            if (!task.owned_scopes.contains(sid)) {
                raise_fault(TrapKind::InvalidTaskOperation, "scope-is-cancelled on unowned scope");
            }
            bool c = false;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (auto it = scopes_.find(sid); it != scopes_.end()) {
                    c = it->second->cancelled.load(std::memory_order_acquire);
                }
            }
            task.frame_stack.write_slot(exit.result_slot, c ? 1 : 0);
            return advance_resume();
        }
        case Op::ScopeSetDeadline: {
            const std::uint64_t sid = args[0];
            const std::int64_t deadline = static_cast<std::int64_t>(args[1]);
            if (!task.owned_scopes.contains(sid)) {
                raise_fault(TrapKind::InvalidTaskOperation, "scope-set-deadline on unowned scope");
            }
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (auto it = scopes_.find(sid); it != scopes_.end()) {
                    scope_deadlines_.erase({it->second->deadline.exchange(deadline), sid});
                    if (!it->second->cancelled && deadline != nvr::no_deadline) scope_deadlines_.emplace(deadline, sid);
                    if (task_clock(task) >= deadline) {
                        cancel_scope_tree_locked(sid, task.logical_id.canonical);
                    }
                }
            }
            coord_changed_.notify_one();
            coordinator_wake_.notify();
            return advance_resume();
        }
        case Op::ScopeDeadline: {
            const std::uint64_t sid = args[0];
            if (!task.owned_scopes.contains(sid)) {
                raise_fault(TrapKind::InvalidTaskOperation, "scope-deadline on unowned scope");
            }
            std::int64_t d = nvr::no_deadline;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                std::uint64_t cur = sid;
                while (cur != 0) {
                    auto it = scopes_.find(cur);
                    if (it == scopes_.end()) break;
                    d = std::min(d, it->second->deadline.load(std::memory_order_acquire));
                    cur = it->second->parent_id;
                }
            }
            task.frame_stack.write_slot(exit.result_slot, static_cast<std::uint64_t>(d));
            return advance_resume();
        }
        case Op::TaskCancelled: {
            task.frame_stack.write_slot(exit.result_slot, task_context_cancelled(task) ? 1 : 0);
            return advance_resume();
        }
        case Op::TaskDeadline: {
            task.frame_stack.write_slot(exit.result_slot,
                                        static_cast<std::uint64_t>(task_effective_deadline(task)));
            return advance_resume();
        }
        case Op::Take: {
            if (!task.has_take_value) {
                raise_fault(TrapKind::InvalidTaskOperation, "take without a waiting value");
            }
            const std::uint32_t slot_type =
                image_.functions[task.frame_stack.current().function].frame_types[exit.result_slot];
            if (!assignable_type(image_, task.take_type, slot_type)) {
                raise_fault(TrapKind::InvalidTaskOperation, "take slot type incompatible");
            }
            task.frame_stack.write_slot(exit.result_slot, task.take_value);
            task.has_take_value = false;
            task.take_value = 0;
            return advance_resume();
        }
        case Op::Spawn: {
            if (task.scope_stack.empty()) {
                raise_fault(TrapKind::InvalidTaskOperation, "spawn outside an open scope");
            }
            for (std::size_t i = 0; i < args.size(); ++i) {
                verify_transferable_value(args[i], exit.arguments[i].type);
            }

            const auto& callee = image_.functions[exit.target];
            const std::uint32_t ordinal = task.next_spawn_ordinal;
            const LogicalTaskId child_lid = LogicalTaskId::derive_child(task.logical_id, ordinal);

            charge_meta_heap_cells_checked(worker_id, kTaskRecordHeapCells + 1 + callee.frame_types.size(), "task");
            ++task.next_spawn_ordinal;
            // Publication barrier for all transferred spawn arguments before child starts!
            for (std::size_t i = 0; i < args.size(); ++i) {
                publish_value_if_ref(args[i], exit.arguments[i].type);
            }

            std::optional<ResourceBudget::Lease> child_lease;
            if (limits_.resource_budget) {
                ResourceAmounts charge{};
                charge[static_cast<std::size_t>(RetainedResource::Tasks)] = 1;
                child_lease = limits_.resource_budget->try_reserve(charge);
                if (!child_lease) {
                    raise_fault(TrapKind::TaskLimit, "resource budget task limit exceeded");
                }
            }

            std::unique_lock spawn_lock(scheduler_mutex_);
            if (live_tasks_ >= limits_.max_tasks) {
                raise_fault(TrapKind::TaskLimit, "task limit exceeded");
            }
            const std::uint64_t active_scope = task.scope_stack.back();
            auto cpin = tasks_.allocate(TaskKey{}, child_lid, exit.target, active_scope);
            if (!cpin) {
                raise_fault(TrapKind::TaskLimit, "task slab exhausted");
            }
            const TaskKey ckey = cpin->key();
            std::unique_lock child_lock((*cpin)->mutex);
            (*cpin)->key = ckey;
            (*cpin)->step_scopes = task.step_scopes;
            (*cpin)->detached = exit.result_slot == nvr::absent;
            (*cpin)->spawn_chain.emplace_back(task.frame_stack.current().function, cur_block);
            for (const auto& site : task.spawn_chain) {
                if ((*cpin)->spawn_chain.size() >= 32) break;
                (*cpin)->spawn_chain.push_back(site);
            }
            (*cpin)->budget_lease = std::move(child_lease);
            if ((*cpin)->budget_lease) (*cpin)->budget_lease->commit();
            (*cpin)->frame_stack.push_frame(
                exit.target, 0,
                static_cast<std::uint32_t>(callee.frame_types.size()),
                0, nvr::absent, callee.max_steps);
            for (std::size_t i = 0; i < args.size(); ++i) {
                (*cpin)->frame_stack.write_slot(static_cast<std::uint32_t>(i), args[i]);
            }
            (*cpin)->state = Lifecycle::Runnable;
            const std::uint64_t child_handle = next_task_handle_.fetch_add(1, std::memory_order_relaxed);
            auto& scope = *scopes_.at(active_scope);
            if (!(*cpin)->detached) {
                task.child_handles[child_handle] = ckey;
                scope.child_handles.push_back(child_handle);
            }
            (*cpin)->cancel_requested = scope.cancelled.load();
            scope.live_child_tasks.push_back(ckey);
            const auto cur_live = ++live_tasks_;
            metrics_->add_live_tasks(1);
            child_lock.unlock();
            spawn_lock.unlock();

            metrics_->inc_tasks_spawned();
            std::uint64_t expected_peak = peak_tasks_.load(std::memory_order_relaxed);
            while (cur_live > expected_peak &&
                   !peak_tasks_.compare_exchange_weak(expected_peak, cur_live, std::memory_order_relaxed)) {}

            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::TaskSpawn, task.logical_id.canonical,
                    child_lid.canonical, child_lid.canonical,
                    static_cast<std::int64_t>(ordinal), exit.target,
                    static_cast<std::uint32_t>(worker_id), {}});
            }

            cpin->reset();
            // Spread a burst of siblings across stealable deques. Otherwise
            // the first few thieves can each take one task and leave the
            // parent with most of the remaining work until they finish.
            if (worker_count_ > 1 && config_.enable_work_stealing && !replayer_)
                pool_.push_local((worker_id + ordinal + 1) % worker_count_, ckey);
            else enqueue_ready(ckey, worker_id);

            if (exit.result_slot != nvr::absent) {
                task.frame_stack.write_slot(exit.result_slot, child_handle);
            }
            return advance_resume();
        }
        case Op::Join: {
            const std::uint64_t ch = args[0];
            auto it = task.child_handles.find(ch);
            if (it == task.child_handles.end()) {
                raise_fault(TrapKind::InvalidTaskOperation, "join on invalid or non-child task handle");
            }
            const TaskKey ckey = it->second;
            auto cpin = tasks_.pin(ckey);
            if (!cpin) {
                raise_fault(TrapKind::InvalidTaskOperation, "join target task already retired");
            }
            bool ready_now = false;
            std::uint64_t rval = 0;
            std::uint32_t rtype = 0;
            bool faulted = false;
            Trap ctrap{};
            {
                std::lock_guard<std::mutex> clock(cpin->mutex);
                if (cpin->finished) {
                    ready_now = true;
                    rval = cpin->return_value;
                    rtype = cpin->return_type;
                    faulted = cpin->faulted;
                    ctrap = cpin->trap;
                } else {
                    std::lock_guard<std::mutex> tlock(task.mutex);
                    task.state = Lifecycle::Parking;
                    ++task.park_epoch;
                    task.woken_early = false;
                    save_wait();
                    cpin->join_waiters.push_back(ParallelTask::JoinWaiter{task.key, task.park_epoch});
                }
            }
            if (!ready_now) {
                cpin.reset();
                if (finalize_park_or_resume(task, ParkReason::Join, cur_block, nvr::absent)) {
                    return false;
                }
                return true; // Re-run Join upon wake!
            }
            cpin.reset();
            if (faulted) {
                throw InternalFault(ctrap.kind, ctrap.detail, ctrap.reason, ctrap.function, ctrap.block);
            }

            if (exit.result_slot != nvr::absent) {
                publish_value_if_ref(rval, rtype);
                task.frame_stack.write_slot(exit.result_slot, rval);
            }
            return advance_resume();
        }
        case Op::IsFinished: {
            const std::uint64_t ch = args[0];
            auto it = task.child_handles.find(ch);
            if (it == task.child_handles.end()) {
                raise_fault(TrapKind::InvalidTaskOperation, "is-finished on non-child task handle");
            }
            auto cpin = tasks_.pin(it->second);
            if (!cpin) {
                raise_fault(TrapKind::InvalidTaskOperation, "is-finished target task invalid");
            }
            bool done = false;
            {
                std::lock_guard<std::mutex> clock(cpin->mutex);
                done = cpin->finished;
            }
            task.frame_stack.write_slot(exit.result_slot, done ? 1 : 0);
            return advance_resume();
        }
        case Op::ChannelOpen: {
            const std::uint64_t obj = args[0];
            const std::int64_t cap = static_cast<std::int64_t>(args[1]);
            if (cap < 0) raise_fault(TrapKind::InvalidTaskOperation, "negative channel capacity");
            charge_meta_heap_cells_checked(worker_id, kChannelRecordHeapCells, "channel");
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                resolve_object_ref_locked(obj, "channel-open");
                regions_.publish_graph(image_, heap_, obj);
                regions_.mark_external_ref(obj, true);
            }
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            if (is_scheduler_object_handle_locked(obj)) {
                raise_fault(TrapKind::InvalidTaskOperation, "object is already a scheduler object");
            }
            auto ch = std::make_shared<ChannelState>();
            ch->id = obj;
            ch->lock_id = next_lock_id_.fetch_add(1, std::memory_order_relaxed);
            ch->elem_type = exit.target;
            ch->capacity = cap;
            channels_[obj] = std::move(ch);
            metrics_->inc_channels_created();
            return advance_resume();
        }
        case Op::ChannelClose: {
            auto ch = find_channel(args[0]);
            if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "channel-close on non-channel");
            std::vector<Waiter> sends;
            std::vector<Waiter> recvs;
            {
                std::lock_guard<std::mutex> clock(ch->mutex);
                ch->closed = true;
                while (!ch->send_waiters.empty()) {
                    sends.push_back(ch->send_waiters.front());
                    ch->send_waiters.pop_front();
                }
                while (!ch->recv_waiters.empty()) {
                    recvs.push_back(ch->recv_waiters.front());
                    ch->recv_waiters.pop_front();
                }
            }
            const std::uint32_t closed_out = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Closed);
            for (const auto& w : sends) {
                if (auto pin = tasks_.pin(w.task)) {
                    if (w.select_arm != nvr::absent) {
                        resolve_select_waiter(*pin, w, closed_out, std::nullopt);
                    } else {
                        wake_task(*pin, w.park_epoch, closed_out);
                    }
                }
            }
            for (const auto& w : recvs) {
                if (auto pin = tasks_.pin(w.task)) {
                    if (w.select_arm != nvr::absent) {
                        resolve_select_waiter(*pin, w, closed_out, std::nullopt);
                    } else {
                        wake_task(*pin, w.park_epoch, closed_out);
                    }
                }
            }
            return advance_resume();
        }
        case Op::ChannelSend:
        case Op::ChannelTrySend: {
            const bool is_try = (op == Op::ChannelTrySend);
            std::shared_ptr<ChannelState> keep_alive;
            auto* ch = channel_for_transfer(worker_id, args[0], keep_alive);
            if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "channel send on non-channel");
            if (!assignable_type(image_, exit.arguments[1].type, ch->elem_type)) {
                raise_fault(TrapKind::InvalidTaskOperation, "channel element type mismatch");
            }
            verify_transferable_value(args[1], exit.arguments[1].type);
            publish_value_if_ref(args[1], ch->elem_type);

            const bool pre_cancelled = !is_try && task_context_cancelled(task);
            std::unique_lock clock(ch->mutex, std::defer_lock);
            if (!serial_commits_) clock.lock();
            if (ch->closed) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Closed));
                return advance_resume();
            }

            // Deliver directly to longest-parked valid receiver if present!
            while (!ch->recv_waiters.empty()) {
                const Waiter rw = ch->recv_waiters.front();
                ch->recv_waiters.pop_front();
                if (auto rpin = tasks_.pin(rw.task)) {
                    const std::uint32_t done_out = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done);
                    bool delivered = false;
                    if (rw.select_arm != nvr::absent) {
                        delivered = resolve_select_waiter(*rpin, rw, done_out, std::pair{args[1], ch->elem_type});
                    } else {
                        delivered = wake_task(*rpin, rw.park_epoch, done_out, std::pair{args[1], ch->elem_type});
                    }
                    if (delivered) {
                        metrics_->inc_channel_messages();
                        if (recorder_ || replayer_) {
                            observe_fixed<ParallelEventKind::ChannelTransfer>(task.logical_id.canonical,
                                rpin->logical_id.canonical, ch->id, 0, ch->transfer_seq++,
                                static_cast<std::uint32_t>(worker_id));
                        }
                        task.frame_stack.write_slot(exit.result_slot, done_out);
                        return advance_resume();
                    }
                }
            }

            // Otherwise buffer if capacity > 0 and room exists.
            if (ch->capacity > 0 && static_cast<std::int64_t>(ch->buffer.size()) < ch->capacity) {
                const std::size_t total_q = queued_messages_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (total_q > limits_.max_queued_messages) {
                    queued_messages_.fetch_sub(1, std::memory_order_relaxed);
                    raise_fault(TrapKind::MessageLimit, "queued message limit exceeded");
                }
                update_peak_queued(total_q);
                ch->buffer.push_back(args[1]);
                metrics_->inc_channel_messages();
                if (recorder_ || replayer_) {
                    observe_fixed<ParallelEventKind::ChannelTransfer>(task.logical_id.canonical,
                        0, ch->id, 1, ch->transfer_seq++, static_cast<std::uint32_t>(worker_id));
                }
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                return advance_resume();
            }

            if (is_try) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Full));
                return advance_resume();
            }

            std::lock_guard tlock(task.mutex);
            if (pre_cancelled || task.cancel_requested) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                return advance_resume();
            }
            ++task.park_epoch;
            task.woken_early = false;
            task.has_park_send_value = true;
            task.park_send_value = args[1];
            task.park_send_type = ch->elem_type;
            ch->send_waiters.push_back(Waiter{task.key, task.park_epoch, 0, nvr::absent, args[1]});
            park_locked(task, ParkReason::ChannelSend, exit.resume, exit.result_slot, static_cast<std::uint32_t>(worker_id));
            return false;
        }
        case Op::ChannelReceive:
        case Op::ChannelTryReceive: {
            const bool is_try = (op == Op::ChannelTryReceive);
            std::shared_ptr<ChannelState> keep_alive;
            auto* ch = channel_for_transfer(worker_id, args[0], keep_alive);
            if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "channel receive on non-channel");

            const bool pre_cancelled = !is_try && task_context_cancelled(task);
            std::unique_lock clock(ch->mutex, std::defer_lock);
            if (!serial_commits_) clock.lock();
            if (!ch->buffer.empty()) {
                const std::uint64_t val = ch->buffer.front();
                ch->buffer.pop_front();
                queued_messages_.fetch_sub(1, std::memory_order_relaxed);
                // If a sender was blocked because buffer was full, admit oldest blocked sender!
                while (!ch->send_waiters.empty()) {
                    const Waiter sw = ch->send_waiters.front();
                    ch->send_waiters.pop_front();
                    if (auto spin = tasks_.pin(sw.task)) {
                        const std::uint32_t done_out = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done);
                        bool woke = false;
                        if (sw.select_arm != nvr::absent) {
                            woke = resolve_select_waiter(*spin, sw, done_out, std::nullopt);
                        } else {
                            woke = wake_task(*spin, sw.park_epoch, done_out);
                        }
                        if (woke) {
                            ch->buffer.push_back(sw.send_value);
                            queued_messages_.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
                task.has_take_value = true;
                task.take_value = val;
                task.take_type = ch->elem_type;
                if (recorder_ || replayer_) {
                    observe_fixed<ParallelEventKind::ChannelTransfer>(task.logical_id.canonical,
                        0, ch->id, 2, ch->transfer_seq++, static_cast<std::uint32_t>(worker_id));
                }
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                return advance_resume();
            }

            // Empty buffer: check unbuffered / parked senders!
            while (!ch->send_waiters.empty()) {
                const Waiter sw = ch->send_waiters.front();
                ch->send_waiters.pop_front();
                if (auto spin = tasks_.pin(sw.task)) {
                    const std::uint32_t done_out = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done);
                    bool took = false;
                    if (sw.select_arm != nvr::absent) {
                        took = resolve_select_waiter(*spin, sw, done_out, std::nullopt);
                    } else {
                        took = wake_task(*spin, sw.park_epoch, done_out);
                    }
                    if (took) {
                        task.has_take_value = true;
                        task.take_value = sw.send_value;
                        task.take_type = ch->elem_type;
                        metrics_->inc_channel_messages();
                        if (recorder_ || replayer_) {
                            observe_fixed<ParallelEventKind::ChannelTransfer>(task.logical_id.canonical,
                                spin->logical_id.canonical, ch->id, 3, ch->transfer_seq++,
                                static_cast<std::uint32_t>(worker_id));
                        }
                        task.frame_stack.write_slot(exit.result_slot, done_out);
                        return advance_resume();
                    }
                }
            }

            if (ch->closed) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Closed));
                return advance_resume();
            }
            if (is_try) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Empty));
                return advance_resume();
            }

            std::lock_guard tlock(task.mutex);
            if (pre_cancelled || task.cancel_requested) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                return advance_resume();
            }
            ++task.park_epoch;
            task.woken_early = false;
            ch->recv_waiters.push_back(Waiter{task.key, task.park_epoch});
            park_locked(task, ParkReason::ChannelReceive, exit.resume, exit.result_slot, static_cast<std::uint32_t>(worker_id));
            return false;
        }
        case Op::TimerOpen: {
            const std::uint64_t obj = args[0];
            const std::int64_t deadline = static_cast<std::int64_t>(args[1]);
            charge_meta_heap_cells_checked(worker_id, kTimerRecordHeapCells, "timer");
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                resolve_object_ref_locked(obj, "timer-open");
                regions_.publish_graph(image_, heap_, obj);
                regions_.mark_external_ref(obj, true);
            }
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (is_scheduler_object_handle_locked(obj)) {
                    raise_fault(TrapKind::InvalidTaskOperation, "object is already a scheduler object");
                }
                auto tm = std::make_shared<TimerState>();
                tm->id = obj;
                tm->deadline = deadline;
                tm->fired = (task_clock(task) >= deadline);
                if (tm->fired) {
                    metrics_->inc_timers_fired();
                }
                timers_[obj] = std::move(tm);
            }
            coord_changed_.notify_one();
            coordinator_wake_.notify();
            return advance_resume();
        }
        case Op::TimerWait: {
            const std::uint64_t obj = args[0];
            bool fired_now = false;
            bool need_park = false;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                auto it = timers_.find(obj);
                if (it == timers_.end()) raise_fault(TrapKind::InvalidTaskOperation, "timer-wait on non-timer");
                auto& tm = *it->second;
                if (!tm.fired && tm.waiters.empty() && task_clock(task) >= tm.deadline) {
                    disarm_timer(tm);
                    tm.fired = true;
                    metrics_->inc_timers_fired();
                }
                if (tm.fired) {
                    fired_now = true;
                } else if (task_context_cancelled(task)) {
                    task.frame_stack.write_slot(exit.result_slot,
                                                static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                    return advance_resume();
                } else {
                    std::lock_guard<std::mutex> tlock(task.mutex);
                    if (task.cancel_requested) {
                        task.frame_stack.write_slot(exit.result_slot,
                                                    static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                        return advance_resume();
                    }
                    task.state = Lifecycle::Parking;
                    task.park_reason = ParkReason::Timer;
                    ++task.park_epoch;
                    task.woken_early = false;
                    timer_deadlines_.emplace(tm.deadline, tm.id);
                    tm.waiters.push_back(Waiter{task.key, task.park_epoch});
                    need_park = true;
                }
            }
            if (fired_now) {
                if (recorder_ || replayer_) {
                    observe(ParallelTraceEvent{
                        0, ParallelEventKind::TimerFire, task.logical_id.canonical, 0,
                        obj, task_clock(task), 0, static_cast<std::uint32_t>(worker_id), {}});
                }
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                return advance_resume();
            }
            if (need_park) {
                coord_changed_.notify_one();
                coordinator_wake_.notify();
                if (finalize_park_or_resume(task, ParkReason::Timer, exit.resume, exit.result_slot)) {
                    return false;
                }
                return true;
            }
            return advance_resume();
        }
        case Op::GuardOpen: {
            const std::uint64_t obj = args[0];
            const std::uint64_t val = args[1];
            const std::uint32_t vtype = exit.arguments[1].type;
            charge_meta_heap_cells_checked(worker_id, kGuardRecordHeapCells, "guard");
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                resolve_object_ref_locked(obj, "guard-open");
                regions_.publish_graph(image_, heap_, obj);
                regions_.mark_external_ref(obj, true);
                if (nvr::is_reference(image_.types[vtype].kind)) {
                    regions_.publish_graph(image_, heap_, val);
                }
            }
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            if (is_scheduler_object_handle_locked(obj)) {
                raise_fault(TrapKind::InvalidTaskOperation, "object is already a scheduler object");
            }
            auto g = std::make_shared<GuardState>();
            g->id = obj;
            g->lock_id = next_lock_id_.fetch_add(1, std::memory_order_relaxed);
            g->value_type = vtype;
            g->value = val;
            guards_[obj] = std::move(g);
            return advance_resume();
        }
        case Op::GuardEnter: {
            auto g = find_guard(args[0]);
            if (!g) raise_fault(TrapKind::InvalidTaskOperation, "guard-enter on non-guard");
            const std::uint32_t slot_type =
                image_.functions[task.frame_stack.current().function].frame_types[exit.result_slot];
            if (!assignable_type(image_, g->value_type, slot_type)) {
                raise_fault(TrapKind::InvalidTaskOperation, "guard slot type mismatch");
            }
            if (task.held_guards.contains(g->id)) {
                raise_fault(TrapKind::Program, "invalid state: guard already held", 3);
            }

            bool acquired_now = false;
            std::uint64_t gval = 0;
            {
                std::lock_guard<std::mutex> glock(g->mutex);
                if (!g->held || g->holder == task.key) {
                    g->held = true;
                    if (g->holder.valid() && g->holder != task.key) {
                        metrics_->inc_guards_migrated();
                    }
                    g->holder = task.key;
                    gval = g->value;
                    acquired_now = true;
                } else {
                    std::lock_guard<std::mutex> tlock(task.mutex);
                    task.state = Lifecycle::Parking;
                    ++task.park_epoch;
                    task.woken_early = false;
                    save_wait();
                    g->waiters.push_back(Waiter{task.key, task.park_epoch});
                }
            }
            if (acquired_now) {
                task.held_guards.insert(g->id);
                metrics_->inc_guards_acquired();
                if (recorder_ || replayer_) {
                    observe(ParallelTraceEvent{
                        0, ParallelEventKind::GuardAcquire, task.logical_id.canonical, 0,
                        g->id, 0, 0, static_cast<std::uint32_t>(worker_id), {}});
                }
                task.frame_stack.write_slot(exit.result_slot, gval);
                return advance_resume();
            }
            // The releaser reserves ownership for the first live waiter.
            if (finalize_park_or_resume(task, ParkReason::Guard, cur_block, nvr::absent)) {
                return false;
            }
            return true;
        }
        case Op::GuardExit: {
            auto g = find_guard(args[0]);
            if (!g) raise_fault(TrapKind::InvalidTaskOperation, "guard-exit on non-guard");
            if (!task.held_guards.contains(g->id)) {
                raise_fault(TrapKind::InvalidTaskOperation, "guard-exit when task does not hold guard");
            }
            task.held_guards.erase(g->id);
            std::optional<Waiter> next_waiter;
            {
                std::lock_guard<std::mutex> glock(g->mutex);
                g->held = false;
                while (!g->waiters.empty()) {
                    next_waiter = g->waiters.front();
                    g->waiters.pop_front();
                    if (auto wpin = tasks_.pin(next_waiter->task)) {
                        if (wake_task(*wpin, next_waiter->park_epoch, 0)) {
                            g->held = true;
                            g->holder = next_waiter->task;
                            metrics_->inc_guards_migrated();
                            break;
                        }
                    }
                }
            }
            return advance_resume();
        }
        case Op::Select: {
            return execute_select(worker_id, task, exit, args);
        }
        case Op::ParallelStart: {
            const std::uint64_t arg = args[0];
            const std::int64_t step_limit = static_cast<std::int64_t>(args[1]);
            const std::int64_t heap_limit = static_cast<std::int64_t>(args[2]);
            if (step_limit <= 0 || heap_limit <= 0) {
                raise_fault(TrapKind::InvalidTaskOperation, "parallel-start limits must be positive");
            }
            const auto pid = next_parallel_item_id_.fetch_add(1, std::memory_order_relaxed);
            auto item = std::make_shared<ParallelItemState>();
            item->id = pid;
            item->function = exit.target;
            item->index = task.parallel_items.size();
            {
                std::lock_guard slock(scheduler_mutex_);
                std::lock_guard hlock(heap_mutex_);
                const auto detach = [&](auto value, auto type) {
                    return detach_value(image_, heap_, value, type,
                        [&](auto h, auto) { return resolve_object_ref_locked(h, "parallel item"); },
                        [&](auto h) { return is_scheduler_object_handle_locked(h); },
                        [](auto k, auto msg) { raise_fault(k, msg); });
                };
                item->argument = detach(arg, exit.arguments[0].type);
                if (!task.map_globals) {
                    task.map_globals = std::make_shared<GlobalsSnapshot>();
                    for (std::uint32_t i = 0; i < globals_.size(); ++i) {
                        const auto type = image_.globals[i].type;
                        if (!global_initialized_[i] || !nvr::is_transferable(image_, type)) continue;
                        try {
                            task.map_globals->emplace_back(i, detach(globals_[i], type));
                        } catch (const InternalFault&) {
                            // Non-transferable dynamic layouts are invisible to the item.
                        }
                    }
                }
                item->globals = task.map_globals;
            }
            item->charged_cells = kParallelItemHeapCells + item->argument.cells();
            charge_meta_heap_cells_checked(worker_id, item->charged_cells, "parallel item");
            item->max_steps = std::min<std::uint64_t>(step_limit, limits_.max_steps - step_budget_.consumed_approx());
            if (!item->max_steps) raise_fault(TrapKind::StepLimit, std::to_string(limits_.max_steps) + " steps");
            item->max_cells = static_cast<std::uint64_t>(heap_limit);
            const auto clamp = [&] {
                std::lock_guard hlock(heap_mutex_);
                item->start_live_cells = live_cells_;
                return limits_.max_heap_cells && item->max_cells > limits_.max_heap_cells - live_cells_;
            };
            if (clamp()) {
                trigger_gc_safepoint(worker_id, 0);
                if (clamp()) item->max_cells = limits_.max_heap_cells - item->start_live_cells;
            }
            if (!item->max_cells) raise_fault(TrapKind::HeapLimit, "no cells left for parallel item");
            task.parallel_items.insert(pid);
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                parallel_items_[pid] = item;
            }
            metrics_->inc_parallel_map_batches();
            task.frame_stack.write_slot(exit.result_slot, pid);
            return advance_resume();
        }
        case Op::ParallelFinish: {
            const std::uint64_t list_h = args[0];
            const bool has_reg = args.size() == 2;
            const std::uint64_t reg_tok = has_reg ? args[1] : 0;

            std::vector<std::uint64_t> item_ids;
            std::uint32_t res_arr_type = image_.functions[task.frame_stack.current().function].frame_types[exit.result_slot];
            {
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const auto lref = resolve_object_ref_locked(list_h, "parallel-finish");
                const std::size_t n = heap_.length(lref);
                item_ids.reserve(n);
                for (std::size_t i = 0; i < n; ++i) {
                    item_ids.push_back(heap_.element(lref, i));
                }
            }

            std::vector<std::shared_ptr<ParallelItemState>> items;
            items.reserve(item_ids.size());
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                for (std::uint64_t pid : item_ids) {
                    auto it = parallel_items_.find(pid);
                    if (it == parallel_items_.end() || !task.parallel_items.contains(pid)) {
                        raise_fault(TrapKind::InvalidTaskOperation, "invalid parallel item identity");
                    }
                    items.push_back(it->second);
                }
            }

            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::ParallelMapDecision, task.logical_id.canonical, 0,
                    static_cast<std::uint64_t>(items.size()),
                    static_cast<std::int64_t>(replayer_ ? replayer_->manifest().worker_count : worker_count_), 0,
                    static_cast<std::uint32_t>(worker_id), {}});
            }

            // Work-helping execution: publish items for idle workers to steal and execute on this worker too.
            if (!items.empty()) {
                if (!replayer_ && worker_count_ > 1) {
                    std::lock_guard<std::mutex> pwlock(parallel_work_mutex_);
                    for (const auto& it : items) {
                        parallel_work_queue_.push_back(it);
                    }
                }
                if (!replayer_ && worker_count_ > 1) {
                    pool_.wake_all();
                }
                for (const auto& it : items) {
                    if (finished_run()) return false;
                    if (!it->claimed.exchange(true, std::memory_order_acq_rel)) {
                        execute_isolated_parallel_item(worker_id, *it);
                    }
                }
                for (const auto& it : items) {
                    for (;;) {
                        if (it->finished.load(std::memory_order_acquire)) break;
                        // A failed helper may have claimed the item but
                        // exited before publishing its result.
                        if (finished_run()) return false;
                        if (auto extra = try_pop_parallel_item()) {
                            if (!(*extra)->claimed.exchange(true, std::memory_order_acq_rel)) {
                                execute_isolated_parallel_item(worker_id, **extra);
                            }
                            continue;
                        }
                        if (gc_requests_.load(std::memory_order_relaxed) && !rendezvous_.poll(worker_id)) {
                            return false;
                        }
                        std::this_thread::yield();
                    }
                }
            }

            // The producer can finish every item before a helper wakes.
            // Do not keep detached graphs alive in the helper queue.
            if (worker_count_ > 1 && !replayer_) {
                std::lock_guard lock(parallel_work_mutex_);
                std::erase_if(parallel_work_queue_, [](const auto& entry) { return entry->claimed.load(); });
            }
            // Check the lowest-index trap first.
            std::vector<std::uint64_t> results;
            results.reserve(items.size());
            const std::uint32_t arr_elem_type = image_.types[res_arr_type].reference;
            ScopedTempRoots roots(worker_scratches_[worker_id]);
            for (const auto& item : items) {
                {
                    std::lock_guard lock(heap_mutex_);
                    sub_heap_cells_locked(item->charged_cells);
                    peak_cells_ = std::max(peak_cells_, item->start_live_cells + item->own_peak_cells);
                }
                if (item->trapped) {
                    throw InternalFault(item->trap.kind, item->trap.detail +
                        (item->trap.detail.empty() ? "(item " : " (item ") +
                        std::to_string(item->index) + " of a parallel map)",
                        item->trap.reason, item->trap.function, item->trap.block);
                }
                if (!assignable_type(image_, image_.functions[item->function].result_type, arr_elem_type)) {
                    raise_fault(TrapKind::InvalidTaskOperation, "parallel item result type mismatch");
                }
                charge_steps(worker_id, task, item->steps);
                results.push_back(import_item(worker_id, task, item->result, roots));
            }

            // Retire completed item records cleanly.
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                for (std::uint64_t pid : item_ids) {
                    task.parallel_items.erase(pid);
                    parallel_items_.erase(pid);
                }
            }

            if (task.parallel_items.empty()) task.map_globals.reset();

            // Allocate result array in heap or specified region.
            ParallelFrameStack::RegionEntry* reg = nullptr;
            if (has_reg && reg_tok != nvr::static_region_token) {
                reg = find_open_region(task, reg_tok);
                if (!reg) raise_fault(TrapKind::InvalidRegion, "parallel-finish invalid region token");
            }
            const auto w = heap_width(image_, arr_elem_type);
            const std::uint64_t out_arr = allocate_managed(
                worker_id, has_reg ? nullptr : &task, 1ULL + results.size(), 1, has_reg,
                [&](Heap& hp) {
                    return hp.create_collection(EntryKind::Array, res_arr_type, w, results);
                });
            if (has_reg) {
                if (reg) reg->handles.push_back(out_arr);
                else {
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    static_handles_.push_back(out_arr);
                }
            }
            task.frame_stack.write_slot(exit.result_slot, out_arr);
            return advance_resume();
        }
        case Op::RequestStart: {
            return execute_request_start(worker_id, task, exit, outputs);
        }
        case Op::RequestWait: {
            return execute_request_wait(worker_id, task, exit, args[0]);
        }
        case Op::RequestTake: {
            return execute_request_take(worker_id, task, exit, args[0]);
        }
        case Op::RequestCancel: {
            const std::uint64_t handle = args[0];
            if (handle == 0) return advance_resume();
            const std::uint64_t seq = handle - 1;
            auto req = find_started_request(task, seq, "request-cancel");
            {
                std::lock_guard<std::mutex> rlock(req->mutex);
                if (!req->delivered && req->cancellable && !req->cancelled_sent) {
                    req->cancelled_sent = true;
                    enqueue_coordinator_command(CoordinatorCommand{
                        CoordinatorCommand::Kind::Cancel, seq, req->import_index,
                        task.key, task.logical_id.canonical, true, true, {}});
                }
            }
            return advance_resume();
        }
        case Op::RequestDrop: {
            const std::uint64_t handle = args[0];
            if (handle == 0) return advance_resume();
            const std::uint64_t seq = handle - 1;
            auto req = find_started_request(task, seq, "request-drop");
            drop_started_request(task, req);
            return advance_resume();
        }
        }
        return advance_resume();
    }

    // Each item runs in its own Execution::State, including its own GC roots,
    // call stack, region lifetimes and hard heap ceiling.
    void execute_isolated_parallel_item(std::size_t worker_id, ParallelItemState& item) {
        auto limits = limits_;
        limits.tier_cache = tier_cache_;
        limits.tier_times = nullptr;
        rendezvous_.leave(worker_id);
        try {
            item.run(image_, limits);
        } catch (...) {
            rendezvous_.enter(worker_id);
            throw;
        }
        rendezvous_.enter(worker_id);
        item.finished.store(true, std::memory_order_release);
    }

    std::uint64_t import_item(std::size_t worker_id, ParallelTask& task,
                              const PortableGraph& graph, ScopedTempRoots& roots) {
        if (!graph.reference || !graph.root) return graph.root;
        std::vector<std::uint64_t> handles{0};
        for (const auto& node : graph.nodes) {
            const auto h = allocate_managed(worker_id, &task, 1 + node.cells.size() + node.bytes.size(), 1, false,
                [&](Heap& hp) {
                    if (node.kind != EntryKind::Object) return hp.create_text(node.kind, node.type, node.bytes);
                    return hp.create(Heap::Builder::object(node.type, node.cells.size()));
                });
            roots.push(h);
            handles.push_back(h);
        }
        std::lock_guard lock(heap_mutex_);
        for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
            const auto& node = graph.nodes[i];
            for (std::uint32_t f = 0; f < node.cells.size(); ++f) {
                if (!node.initialized[f]) continue;
                const auto bits = node.cells[f];
                heap_.set_field(heap_.find(handles[i + 1]), f, node.reference[f] ? handles.at(bits) : bits);
            }
        }
        return handles.at(graph.root);
    }

    bool execute_select(std::size_t worker_id, ParallelTask& task,
                        const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const bool has_default = (exit.target & 1U) != 0;

        struct ParsedArm {
            nvr::SelectArm kind = nvr::SelectArm::Receive;
            std::uint64_t target_id = 0;
            std::uint64_t send_value = 0;
            std::uint32_t send_type = 0;
        };
        std::vector<ParsedArm> arms;
        std::size_t idx = 0;
        while (idx < exit.arguments.size()) {
            ParsedArm a;
            if (idx + 1 >= args.size()) raise_fault(TrapKind::InvalidTaskOperation, "incomplete select arm");
            a.kind = static_cast<nvr::SelectArm>(static_cast<std::uint32_t>(args[idx]));
            if (a.kind == nvr::SelectArm::Send) {
                if (idx + 2 >= args.size()) raise_fault(TrapKind::InvalidTaskOperation, "incomplete select send");
                a.target_id = args[idx + 1];
                a.send_value = args[idx + 2];
                a.send_type = exit.arguments[idx + 2].type;
                verify_transferable_value(a.send_value, a.send_type);
                idx += 3;
            } else {
                a.target_id = args[idx + 1];
                idx += 2;
            }
            arms.push_back(a);
        }

        const std::size_t n = arms.size();
        if (!n) raise_fault(TrapKind::InvalidTaskOperation, "empty select");
        const std::size_t start_arm = static_cast<std::size_t>(task.selects_committed % n);

        // Validate arms & collect deduplicated Level 3 locks sorted by lock_id!
        std::vector<std::pair<std::uint64_t, std::shared_ptr<ChannelState>>> lock_channels;
        std::vector<std::pair<std::uint64_t, std::shared_ptr<StartedRequestState>>> lock_requests;

        for (const auto& arm : arms) {
            if (arm.kind == nvr::SelectArm::Receive || arm.kind == nvr::SelectArm::Send) {
                auto ch = find_channel(arm.target_id);
                if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "select on non-channel");
                if (arm.kind == nvr::SelectArm::Send) {
                    if (!assignable_type(image_, arm.send_type, ch->elem_type)) {
                        raise_fault(TrapKind::InvalidTaskOperation, "select send type mismatch");
                    }
                    publish_value_if_ref(arm.send_value, ch->elem_type);
                }
                lock_channels.emplace_back(ch->lock_id, ch);
            } else if (arm.kind == nvr::SelectArm::Request && arm.target_id != 0) {
                auto req = find_started_request(task, arm.target_id - 1, "select request");
                lock_requests.emplace_back(req->lock_id, req);
            } else if (arm.kind == nvr::SelectArm::Join) {
                if (!task.child_handles.contains(arm.target_id)) {
                    raise_fault(TrapKind::InvalidTaskOperation, "select join on non-child task");
                }
            } else if (arm.kind == nvr::SelectArm::Timer) {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (!timers_.contains(arm.target_id)) {
                    raise_fault(TrapKind::InvalidTaskOperation, "select on non-timer");
                }
            }
        }

        auto cmp = [](const auto& a, const auto& b) { return a.first < b.first; };
        auto eq = [](const auto& a, const auto& b) { return a.first == b.first; };
        std::sort(lock_channels.begin(), lock_channels.end(), cmp);
        lock_channels.erase(std::unique(lock_channels.begin(), lock_channels.end(), eq), lock_channels.end());
        std::sort(lock_requests.begin(), lock_requests.end(), cmp);
        lock_requests.erase(std::unique(lock_requests.begin(), lock_requests.end(), eq), lock_requests.end());

        // Lock Level 2 (scheduler_mutex_) + all deduplicated Level 3 locks in strict order.
        std::unique_lock<std::mutex> slock(scheduler_mutex_);
        std::vector<std::unique_lock<std::mutex>> locked_chs;
        locked_chs.reserve(lock_channels.size());
        for (const auto& [lid, ch] : lock_channels) locked_chs.emplace_back(ch->mutex);
        std::vector<std::unique_lock<std::mutex>> locked_reqs;
        locked_reqs.reserve(lock_requests.size());
        for (const auto& [lid, req] : lock_requests) locked_reqs.emplace_back(req->mutex);

        const auto commit_arm = [&](std::size_t arm_idx, nvr::SchedulerOutcome outcome) -> bool {
            ++task.selects_committed;
            metrics_->inc_selects_executed();
            const std::uint64_t encoded = static_cast<std::uint64_t>(arm_idx) |
                                          (static_cast<std::uint64_t>(static_cast<std::uint32_t>(outcome)) << 32U);
            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::SelectChoice, task.logical_id.canonical, 0,
                    n, static_cast<std::int64_t>(arm_idx),
                    static_cast<std::uint64_t>(outcome),
                    static_cast<std::uint32_t>(worker_id), {}});
            }
            task.frame_stack.write_slot(exit.result_slot, encoded);
            task.frame_stack.current().current_block = exit.resume;
            return true;
        };

        const auto try_ready_arm = [&](std::size_t arm_idx) -> bool {
            const auto& arm = arms[arm_idx];
            if (arm.kind == nvr::SelectArm::Receive) {
                auto ch = channels_[arm.target_id];
                if (!ch->buffer.empty()) {
                    const std::uint64_t v = ch->buffer.front();
                    ch->buffer.pop_front();
                    queued_messages_.fetch_sub(1, std::memory_order_relaxed);
                    while (!ch->send_waiters.empty()) {
                        const Waiter sw = ch->send_waiters.front();
                        ch->send_waiters.pop_front();
                        if (auto spin = tasks_.pin(sw.task)) {
                            const bool woke = (sw.select_arm != nvr::absent)
                                ? resolve_select_waiter(*spin, sw, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done), std::nullopt)
                                : wake_task(*spin, sw.park_epoch, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                            if (woke) {
                                ch->buffer.push_back(sw.send_value);
                                queued_messages_.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                        }
                    }
                    task.has_take_value = true;
                    task.take_value = v;
                    task.take_type = ch->elem_type;
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                }
                while (!ch->send_waiters.empty()) {
                    const Waiter sw = ch->send_waiters.front();
                    ch->send_waiters.pop_front();
                    if (auto spin = tasks_.pin(sw.task)) {
                        const bool took = (sw.select_arm != nvr::absent)
                            ? resolve_select_waiter(*spin, sw, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done), std::nullopt)
                            : wake_task(*spin, sw.park_epoch, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                        if (took) {
                            task.has_take_value = true;
                            task.take_value = sw.send_value;
                            task.take_type = ch->elem_type;
                            metrics_->inc_channel_messages();
                            return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                        }
                    }
                }
                if (ch->closed) {
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Closed);
                }
            } else if (arm.kind == nvr::SelectArm::Send) {
                auto ch = channels_[arm.target_id];
                if (ch->closed) return commit_arm(arm_idx, nvr::SchedulerOutcome::Closed);
                while (!ch->recv_waiters.empty()) {
                    const Waiter rw = ch->recv_waiters.front();
                    ch->recv_waiters.pop_front();
                    if (auto rpin = tasks_.pin(rw.task)) {
                        const bool deliv = (rw.select_arm != nvr::absent)
                            ? resolve_select_waiter(*rpin, rw, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done),
                                                    std::pair{arm.send_value, ch->elem_type})
                            : wake_task(*rpin, rw.park_epoch, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done),
                                        std::pair{arm.send_value, ch->elem_type});
                        if (deliv) {
                            metrics_->inc_channel_messages();
                            return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                        }
                    }
                }
                if (ch->capacity > 0 && static_cast<std::int64_t>(ch->buffer.size()) < ch->capacity) {
                    const std::size_t q = queued_messages_.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (q > limits_.max_queued_messages) {
                        queued_messages_.fetch_sub(1, std::memory_order_relaxed);
                        raise_fault(TrapKind::MessageLimit, "queued message limit exceeded");
                    }
                    update_peak_queued(q);
                    ch->buffer.push_back(arm.send_value);
                    metrics_->inc_channel_messages();
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                }
            } else if (arm.kind == nvr::SelectArm::Timer) {
                auto it = timers_.find(arm.target_id);
                if (it != timers_.end()) {
                    if (!it->second->fired && it->second->waiters.empty() && task_clock(task) >= it->second->deadline) {
                        disarm_timer(*it->second);
                        it->second->fired = true;
                        metrics_->inc_timers_fired();
                    }
                    if (it->second->fired) return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                }
            } else if (arm.kind == nvr::SelectArm::Join) {
                const TaskKey ckey = task.child_handles[arm.target_id];
                if (auto cpin = tasks_.pin(ckey)) {
                    bool fin = false;
                    std::uint64_t rval = 0;
                    std::uint32_t rtype = 0;
                    bool faulted = false;
                    Trap ctrap{};
                    {
                        std::lock_guard<std::mutex> clock(cpin->mutex);
                        fin = cpin->finished;
                        if (fin) {
                            rval = cpin->return_value;
                            rtype = cpin->return_type;
                            faulted = cpin->faulted;
                            ctrap = cpin->trap;
                        }
                    }
                    if (fin) {
                        if (faulted) throw InternalFault(ctrap.kind, ctrap.detail, ctrap.reason, ctrap.function, ctrap.block);
                        cpin.reset();
                        if (rtype != nvr::absent && rtype < image_.types.size() &&
                            image_.types[rtype].kind != nvr::TypeKind::Void) {
                            publish_value_if_ref(rval, rtype);
                            task.has_take_value = true;
                            task.take_value = rval;
                            task.take_type = rtype;
                        }
                        return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                    }
                }
            } else if (arm.kind == nvr::SelectArm::Request) {
                if (arm.target_id == 0) {
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                }
                const auto req_it = started_requests_.find(arm.target_id - 1);
                if (req_it != started_requests_.end() && req_it->second->delivered) {
                    const auto& req = *req_it->second;
                    if (!req.invalid_problem.empty()) raise_fault(TrapKind::InvalidCompletion, req.invalid_problem);
                    if (req.over_limit) raise_fault(TrapKind::HeapLimit, "held host answer limit exceeded");
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Done);
                }
            }
            return false;
        };

        for (std::size_t off = 0; off < n; ++off) {
            const std::size_t arm_idx = (start_arm + off) % n;
            if (try_ready_arm(arm_idx)) {
                return true;
            }
        }

        if (has_default) {
            for (const auto& arm : arms) {
                if (arm.kind != nvr::SelectArm::Timer) continue;
                auto& tm = *timers_.at(arm.target_id);
                if (timer_deadlines_.emplace(tm.deadline, tm.id).second) {
                    tm.armed_by = task.key;
                    task.armed_timers.insert(tm.id);
                }
            }
            return commit_arm(n, nvr::SchedulerOutcome::Done);
        }

        // Check cancellation (never cancels Join or Request arms per NVR.md).
        if (task_context_cancelled(task)) {
            for (std::size_t off = 0; off < n; ++off) {
                const std::size_t arm_idx = (start_arm + off) % n;
                if (arms[arm_idx].kind != nvr::SelectArm::Join &&
                    arms[arm_idx].kind != nvr::SelectArm::Request) {
                    return commit_arm(arm_idx, nvr::SchedulerOutcome::Cancelled);
                }
            }
        }

        // Park cleanly on every arm under held Level 2 + Level 3 locks!
        std::uint64_t gen = 0;
        std::uint64_t epoch = 0;
        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            task.state = Lifecycle::Parking;
            task.park_reason = ParkReason::Select;
            ++task.park_epoch;
            ++task.selection_generation;
            task.woken_early = false;
            task.select_resolved = false;
            task.parked_select_arms.clear();
            epoch = task.park_epoch;
            gen = task.selection_generation;

            for (std::size_t arm_idx = 0; arm_idx < n; ++arm_idx) {
                const auto& arm = arms[arm_idx];
                task.parked_select_arms.push_back(SelectWaitArm{
                    arm.kind, arm.target_id,
                    arm.kind == nvr::SelectArm::Send ? channels_[arm.target_id]->elem_type : 0,
                    arm.send_value});
                Waiter w{task.key, epoch, gen, static_cast<std::uint32_t>(arm_idx), arm.send_value};
                if (arm.kind == nvr::SelectArm::Receive) {
                    channels_[arm.target_id]->recv_waiters.push_back(w);
                } else if (arm.kind == nvr::SelectArm::Send) {
                    channels_[arm.target_id]->send_waiters.push_back(w);
                } else if (arm.kind == nvr::SelectArm::Timer) {
                    auto& tm = *timers_.at(arm.target_id);
                    timer_deadlines_.emplace(tm.deadline, tm.id);
                    tm.waiters.push_back(w);
                } else if (arm.kind == nvr::SelectArm::Join) {
                    if (auto cpin = tasks_.pin(task.child_handles[arm.target_id])) {
                        std::lock_guard<std::mutex> clock(cpin->mutex);
                        cpin->join_waiters.push_back(ParallelTask::JoinWaiter{
                            task.key, epoch, gen, static_cast<std::uint32_t>(arm_idx)});
                    }
                } else if (arm.kind == nvr::SelectArm::Request && arm.target_id != 0) {
                    started_requests_[arm.target_id - 1]->waiter = w;
                }
            }
        }
        locked_reqs.clear();
        locked_chs.clear();
        slock.unlock();
        if (finalize_park_or_resume(task, ParkReason::Select, exit.resume, exit.result_slot)) {
            return false;
        }
        unlink_select(task);
        // Woken early: write encoded (chosen_arm | outcome << 32) and increment selects_committed.
        ++task.selects_committed;
        metrics_->inc_selects_executed();
        const std::uint64_t encoded = task.chosen_select_arm | (static_cast<std::uint64_t>(task.wake_outcome) << 32U);
        task.frame_stack.write_slot(exit.result_slot, encoded);
        return true;
    }

    // The winner may hold one of the selected objects. Unlink the other
    // registrations on the resumed task, before executing its next block.
    void unlink_select(ParallelTask& task) {
        if (task.parked_select_arms.empty()) return;
        const auto mine = [&](const auto& w) {
            return w.park_epoch == task.park_epoch;
        };
        std::lock_guard slock(scheduler_mutex_);
        for (const auto& arm : task.parked_select_arms) {
            const auto h = arm.target_id;
            if (arm.kind == nvr::SelectArm::Timer) {
                if (auto it = timers_.find(h); it != timers_.end()) {
                    auto& tm = *it->second;
                    std::erase_if(tm.waiters, [&](const auto& w) { return w.task == task.key && mine(w); });
                    if (tm.waiters.empty() && !tm.armed_by.valid()) timer_deadlines_.erase({tm.deadline, h});
                }
            } else if (arm.kind == nvr::SelectArm::Join) {
                if (auto child = tasks_.pin(task.child_handles.at(h))) {
                    std::lock_guard lock(child->mutex);
                    std::erase_if(child->join_waiters, [&](const auto& w) { return w.waiter == task.key && mine(w); });
                }
            } else if (arm.kind == nvr::SelectArm::Request) {
                if (auto it = started_requests_.find(h - 1); it != started_requests_.end()) {
                    std::lock_guard lock(it->second->mutex);
                    it->second->waiter.reset();
                }
            } else if (auto it = channels_.find(h); it != channels_.end()) {
                auto& ch = *it->second;
                std::lock_guard lock(ch.mutex);
                auto& q = arm.kind == nvr::SelectArm::Send ? ch.send_waiters : ch.recv_waiters;
                std::erase_if(q, [&](const auto& w) { return w.task == task.key && mine(w); });
            }
        }
        task.parked_select_arms.clear();
    }

    bool resolve_select_waiter(ParallelTask& target, const Waiter& w,
                               std::uint32_t outcome,
                               std::optional<std::pair<std::uint64_t, std::uint32_t>> take_val) {
        bool push = false;
        {
            std::lock_guard<std::mutex> tlock(target.mutex);
            if (target.select_resolved || target.selection_generation != w.select_gen) {
                return false;
            }
            if ((target.state != Lifecycle::Parking && target.state != Lifecycle::Parked) ||
                target.park_epoch != w.park_epoch) {
                return false;
            }
            if (recorder_ || replayer_) {
                observe({0, ParallelEventKind::SelectChoice, target.logical_id.canonical, 0,
                    target.parked_select_arms.size(), w.select_arm, outcome, thread_worker_index(), {}});
            }
            target.select_resolved = true;
            ++target.selection_generation;
            target.chosen_select_arm = w.select_arm;
            target.wake_outcome = outcome;
            if (take_val) {
                target.has_take_value = true;
                target.take_value = take_val->first;
                target.take_type = take_val->second;
            }

            if (target.state == Lifecycle::Parked) {
                const auto encoded = std::uint64_t{w.select_arm} | (std::uint64_t{outcome} << 32U);
                target.frame_stack.write_slot(target.result_slot, encoded);
                target.frame_stack.current().current_block = target.resume_block;
                ++target.selects_committed;
                target.state = Lifecycle::Runnable;
                metrics_->add_parked_tasks(-1);
                push = true;
            } else {
                target.state = Lifecycle::Runnable;
                target.woken_early = true;
            }
        }
        if (push) {
            metrics_->inc_selects_executed();
            const std::uint32_t wid = thread_worker_index();
            enqueue_ready(w.task, wid);
        }
        return true;
    }

    // HostSubmit bit 0 denotes a started request. For resolve v1 the
    // embedding can attach a DNS pool before binding the image. Bit 1
    // records that choice. Older traces used synchronous resolution.
    bool variable_resolution(std::uint32_t index) const {
        const auto& service = image_.imports[index];
        return service.interface_version == 1 && service.name == "neura.net.resolve";
    }

    std::uint64_t submit_flags(std::uint32_t index, bool started, bool overlaps) const {
        return (started ? 1u : 0u) | (overlaps && variable_resolution(index) ? 2u : 0u);
    }

    bool service_overlaps(std::uint32_t import_index) const {
        if (replayer_ && variable_resolution(import_index)) {
            // observe() still matches the entire submit, including its
            // import, sequence, arguments, started bit and any unknown bits.
            const auto next = replayer_->try_peek_current();
            return next && next->kind == ParallelEventKind::HostSubmit && (next->value_u64 & 2u);
        }
        if (limits_.host_modes && import_index < limits_.host_modes->size()) {
            return (*limits_.host_modes)[import_index] != 0;
        }
        return bindings_.services[import_index]->overlapping();
    }

    bool service_cancellable(std::uint32_t import_index) const {
        if (limits_.host_modes && import_index < limits_.host_modes->size()) {
            return (*limits_.host_modes)[import_index] >= 2;
        }
        return bindings_.services[import_index]->cancellable();
    }

    HostRequest marshal_host_request(ParallelTask& task, const nvr::Exit& exit, const BlockOutputs& outputs) {
        HostRequest req;
        req.import = exit.target;
        const auto& imp = image_.imports[exit.target];
        req.arguments.reserve(exit.arguments.size());
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
            const std::uint64_t val = read_argument(task.frame_stack, exit, i, outputs);
            req.arguments.push_back(value_to_host_locked(val, imp.parameter_types[i], 0));
        }
        return req;
    }

    HostCompletion run_synchronous_host_call(std::size_t worker_id, ParallelTask& task,
                                             const HostRequest& base_req) {
        struct LocalCallbacks final : CallbackContext {
            Impl& self;
            std::size_t worker_id;
            ParallelTask& task;
            LocalCallbacks(Impl& s, std::size_t w, ParallelTask& t)
                : self(s), worker_id(w), task(t) {}
            std::optional<HostValue> call(std::string_view name, std::uint32_t version,
                                          const std::vector<HostValue>& args) override {
                self.rendezvous_.enter(worker_id);
                try {
                    auto res = self.execute_callback_on_task(worker_id, task, name, version, args);
                    self.rendezvous_.leave(worker_id);
                    return res;
                } catch (...) {
                    self.rendezvous_.leave(worker_id);
                    throw;
                }
            }
        } cb(*this, worker_id, task);

        HostRequest with_cb = base_req;
        with_cb.callbacks = &cb;
        HostService* svc = bindings_.services[base_req.import];

        rendezvous_.leave(worker_id);
        HostCompletion completion;
        try {
            std::lock_guard lock(provider_mutex_);
            completion = svc->invoke(with_cb);
        } catch (...) {
            rendezvous_.enter(worker_id);
            throw;
        }
        rendezvous_.enter(worker_id);
        return completion;
    }

    std::optional<HostValue> execute_callback_on_task(std::size_t worker_id, ParallelTask& task,
                                                      std::string_view name, std::uint32_t version,
                                                      const std::vector<HostValue>& args) {
        std::uint32_t cb_fn = nvr::absent;
        for (const auto& cb : image_.callbacks) {
            if (cb.name == name && cb.interface_version == version) {
                cb_fn = cb.function;
                break;
            }
        }
        if (cb_fn == nvr::absent) {
            raise_fault(TrapKind::Program, "unknown host callback",
                        static_cast<std::uint32_t>(nvr::TrapReason::InvalidDispatch));
        }
        const auto& fn = image_.functions[cb_fn];
        const std::size_t target_depth = task.frame_stack.depth();
        if (target_depth >= limits_.max_frames) {
            raise_fault(TrapKind::FrameLimit, "frame depth exceeded in callback");
        }
        task.frame_stack.push_frame(
            cb_fn, 0, static_cast<std::uint32_t>(fn.frame_types.size()),
            0, nvr::absent, fn.max_steps);
        for (std::size_t i = 0; i < args.size() && i < fn.parameter_count; ++i) {
            const std::uint64_t v = host_to_value(worker_id, task, args[i], fn.frame_types[i], 0);
            task.frame_stack.write_slot(static_cast<std::uint32_t>(i), v);
        }

        BlockOutputs outs;
        while (task.frame_stack.depth() > target_depth) {
            if (limits_.interrupted()) raise_fault(TrapKind::StepLimit, "request cancelled");
            charge_steps(worker_id, task, 1);
            rendezvous_.poll(worker_id);
            const auto& cur_f = task.frame_stack.current();
            const auto& blk = image_.functions[cur_f.function].blocks[cur_f.current_block];
            const std::uint32_t eidx = evaluate_block(worker_id, task, blk, outs);
            const auto& ex = blk.exits[eidx];
            commit_assignments(task.frame_stack, ex, outs);
            switch (ex.kind) {
            case nvr::ExitKind::Continue:
                task.frame_stack.current().current_block = ex.resume;
                break;
            case nvr::ExitKind::Call: {
                if (task.frame_stack.depth() >= limits_.max_frames) {
                    raise_fault(TrapKind::FrameLimit, "frame depth exceeded");
                }
                const auto& cfn = image_.functions[ex.target];
                std::vector<std::uint64_t> cargs(ex.arguments.size());
                for (std::size_t i = 0; i < ex.arguments.size(); ++i) {
                    cargs[i] = read_argument(task.frame_stack, ex, i, outs);
                }
                task.frame_stack.push_frame(
                    ex.target, 0, static_cast<std::uint32_t>(cfn.frame_types.size()),
                    ex.resume, ex.result_slot, cfn.max_steps);
                for (std::size_t i = 0; i < cargs.size(); ++i) {
                    task.frame_stack.write_slot(static_cast<std::uint32_t>(i), cargs[i]);
                }
                break;
            }
            case nvr::ExitKind::Return: {
                const std::uint64_t rval = ex.arguments.empty()
                    ? 0 : read_argument(task.frame_stack, ex, 0, outs);
                const std::uint32_t rslot = task.frame_stack.current().return_slot;
                const std::uint32_t rblk = task.frame_stack.current().caller_resume_block;
                const std::uint32_t rtype = fn.result_type;
                while (auto* r = task.frame_stack.current_region()) {
                    if (r->frame_depth < task.frame_stack.depth()) break;
                    release_regions_down_to(task, r->region_id);
                }
                task.frame_stack.pop_frame();
                if (task.frame_stack.depth() == target_depth) {
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    return value_to_host_locked(rval, rtype, 0);
                }
                if (rslot != nvr::absent) task.frame_stack.write_slot(rslot, rval);
                task.frame_stack.current().current_block = rblk;
                break;
            }
            case nvr::ExitKind::State:
                execute_state_op(worker_id, task, ex, outs);
                task.frame_stack.current().current_block = ex.resume;
                break;
            case nvr::ExitKind::Host: {
                HostRequest nested = marshal_host_request(task, ex, outs);
                HostCompletion comp = run_synchronous_host_call(worker_id, task, nested);
                if (comp.exit_status && valid_process_exit(image_.imports[ex.target], comp)) {
                    trigger_process_exit(*comp.exit_status);
                    return std::nullopt;
                }
                apply_host_completion(worker_id, task,
                                      HostContinuation{ex.target, ex.result_slot, ex.resume,
                                                       ex.error_slot, ex.error_resume},
                                      comp);
                break;
            }
            case nvr::ExitKind::Trap:
                raise_fault(TrapKind::Program, "trap in callback", ex.reason,
                            cur_f.function, cur_f.current_block);
            case nvr::ExitKind::MessageTrap:
                raise_fault(TrapKind::Program, "message trap in callback", 3,
                            cur_f.function, cur_f.current_block);
            case nvr::ExitKind::Scheduler:
                raise_fault(TrapKind::InvalidTaskOperation, "scheduler exit inside callback");
            }
        }
        return std::nullopt;
    }

    void apply_host_completion(std::size_t worker_id, ParallelTask& task,
                               const HostContinuation& cont, const HostCompletion& comp) {
        const auto& imp = image_.imports[cont.import_index];
        if (comp.exit_status) {
            if (valid_process_exit(imp, comp)) {
                trigger_process_exit(*comp.exit_status);
                return;
            }
            raise_fault(TrapKind::InvalidCompletion, "invalid exit completion from host");
        }
        if (comp.success) {
            if (cont.success_slot != nvr::absent) {
                const std::uint64_t val = host_to_value(worker_id, task, comp.value, imp.success_type, 0);
                task.frame_stack.write_slot(cont.success_slot, val);
            }
            task.frame_stack.current().current_block = cont.success_block;
        } else {
            if (cont.error_slot != nvr::absent) {
                const std::uint64_t val = host_to_value(worker_id, task, comp.value, imp.error_type, 0);
                task.frame_stack.write_slot(cont.error_slot, val);
            }
            task.frame_stack.current().current_block = cont.error_block;
        }
    }

    void reserve_pending() {
        auto count = pending_count_.load(std::memory_order_relaxed);
        do {
            if (count >= limits_.max_pending_requests) raise_fault(TrapKind::RequestLimit, "pending request limit exceeded");
        } while (!pending_count_.compare_exchange_weak(count, count + 1, std::memory_order_relaxed));
        update_peak_pending(count + 1);
    }

    bool execute_host_exit(std::size_t worker_id, ParallelTask& task,
                           const nvr::Exit& exit, const BlockOutputs& outputs) {
        const std::uint32_t import_index = exit.target;
        HostRequest req = marshal_host_request(task, exit, outputs);
        const HostContinuation cont{import_index, exit.result_slot, exit.resume,
                                    exit.error_slot, exit.error_resume};
        const std::uint64_t seq = next_host_sequence_.fetch_add(1, std::memory_order_relaxed);
        req.sequence = seq;
        host_requests_.fetch_add(1, std::memory_order_relaxed);
        metrics_->inc_host_requests_submitted();

        const bool overlaps = service_overlaps(import_index);
        if (recorder_ || replayer_) {
            observe(ParallelTraceEvent{
                0, ParallelEventKind::HostSubmit, task.logical_id.canonical, 0,
                import_index, static_cast<std::int64_t>(seq), submit_flags(import_index, false, overlaps),
                static_cast<std::uint32_t>(worker_id), encode_host_arguments(req.arguments)});
        }

        // Fast-path synchronous non-overlapping service!
        if (!overlaps) {
            HostCompletion comp = replayer_ ? recorded_answer(seq) : run_synchronous_host_call(worker_id, task, req);
            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::HostComplete, task.logical_id.canonical, 0,
                    import_index, static_cast<std::int64_t>(seq), 0,
                    static_cast<std::uint32_t>(worker_id), encode_host_completion(comp)});
            }
            metrics_->inc_host_requests_completed();
            apply_host_completion(worker_id, task, cont, comp);
            return !finished_run();
        }

        reserve_pending();
        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            task.state = Lifecycle::Parking;
            task.park_reason = ParkReason::HostWait;
            ++task.park_epoch;
            task.woken_early = false;
            task.waiting_host_seq = seq;
            task.host_cont = cont;
            task.has_host_completion = false;
        }
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            pending_ordinary_host_[seq] = task.key;
        }
        enqueue_coordinator_command(CoordinatorCommand{
            CoordinatorCommand::Kind::Submit, seq, import_index,
            task.key, task.logical_id.canonical, false, service_cancellable(import_index),
            std::move(req)});

        if (service_cancellable(import_index) && task_context_cancelled(task))
            enqueue_coordinator_command({CoordinatorCommand::Kind::Cancel, seq});
        // Special park transition handling HostCompletion wakeup cleanly:
        {
            std::unique_lock tlock(task.mutex);
            if (task.woken_early && task.has_host_completion && task.state == Lifecycle::Runnable) {
                task.woken_early = false;
                task.state = Lifecycle::Running;
                const HostCompletion comp = std::move(task.host_completion);
                task.has_host_completion = false;
                tlock.unlock();
                apply_host_completion(worker_id, task, cont, comp);
                return !finished_run();
            }
            task.state = Lifecycle::Parked;
            task.park_reason = ParkReason::HostWait;
            metrics_->add_parked_tasks(1);
        }
        return false;
    }

    bool execute_request_start(std::size_t worker_id, ParallelTask& task,
                               const nvr::Exit& exit, const BlockOutputs& outputs) {
        HostRequest req = marshal_host_request(task, exit, outputs);
        charge_meta_heap_cells_checked(worker_id, kStartedRequestHeapCells, "started request");

        const std::uint64_t seq = next_host_sequence_.fetch_add(1, std::memory_order_relaxed);
        req.sequence = seq;
        const std::uint64_t handle = seq + 1;
        host_requests_.fetch_add(1, std::memory_order_relaxed);
        metrics_->inc_host_requests_submitted();

        auto st = std::make_shared<StartedRequestState>();
        st->sequence = seq;
        st->import_index = exit.target;
        st->owner = task.key;
        st->logical_task = task.logical_id.canonical;
        st->lock_id = next_lock_id_.fetch_add(1, std::memory_order_relaxed);
        st->cancellable = service_cancellable(exit.target);
        st->overlapping = service_overlaps(exit.target);

        reserve_pending();
        {
            std::lock_guard lock(task.mutex);
            task.started_requests.insert(seq);
        }
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            started_requests_[seq] = st;
        }

        if (recorder_ || replayer_) {
            observe(ParallelTraceEvent{
                0, ParallelEventKind::HostSubmit, task.logical_id.canonical, 0,
                exit.target, static_cast<std::int64_t>(seq), submit_flags(exit.target, true, st->overlapping),
                static_cast<std::uint32_t>(worker_id), encode_host_arguments(req.arguments)});
        }

        if (!st->overlapping) {
            HostCompletion comp = replayer_ ? recorded_answer(seq) : run_synchronous_host_call(worker_id, task, req);
            settle_started_completion(st, comp, worker_id);
        } else {
            enqueue_coordinator_command(CoordinatorCommand{
                CoordinatorCommand::Kind::Submit, seq, exit.target,
                task.key, task.logical_id.canonical, true, st->cancellable, std::move(req)});
            if (st->cancellable && task_context_cancelled(task))
                enqueue_coordinator_command({CoordinatorCommand::Kind::Cancel, seq});
        }
        task.frame_stack.write_slot(exit.result_slot, handle);
        task.frame_stack.current().current_block = exit.resume;
        return !finished_run();
    }

    std::shared_ptr<StartedRequestState> find_started_request(
        ParallelTask& task, std::uint64_t seq, const char* op) {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        auto it = started_requests_.find(seq);
        if (it == started_requests_.end()) {
            raise_fault(TrapKind::InvalidTaskOperation, std::string(op) + ": not a started host request");
        }
        if (it->second->owner != task.key) {
            raise_fault(TrapKind::InvalidTaskOperation,
                        "a started host request belongs to the task that started it");
        }
        return it->second;
    }

    void settle_started_completion(const std::shared_ptr<StartedRequestState>& st,
                                   const HostCompletion& comp,
                                   std::uint32_t actor_worker_id) {
        const auto& imp = image_.imports[st->import_index];
        const bool is_exit = comp.exit_status && valid_process_exit(imp, comp);

        std::optional<Waiter> w;
        {
            std::lock_guard<std::mutex> rlock(st->mutex);
            if (st->orphaned || st->released) {
                pending_count_.fetch_sub(1, std::memory_order_relaxed);
                return;
            }
            if (recorder_ || replayer_) {
                observe(ParallelTraceEvent{
                    0, ParallelEventKind::HostComplete, st->logical_task, 0,
                    st->import_index, static_cast<std::int64_t>(st->sequence), 1,
                    actor_worker_id, encode_host_completion(comp)});
            }
            metrics_->inc_host_requests_completed();
            if (!is_exit) {
                st->delivered = true;
                st->completion = comp;
                if (comp.exit_status) {
                    st->invalid_problem = "invalid process exit completion";
                } else if (!comp.success && (comp.value.bits & ~std::uint64_t{0xffffffffU}) != 0) {
                    st->invalid_problem = "numeric completion exceeds its width";
                } else if (comp.success) {
                    const std::uint64_t limit = limits_.max_held_answer_cells != 0
                        ? limits_.max_held_answer_cells : limits_.max_heap_cells;
                    const std::uint64_t cells = host_answer_cells(comp.value, imp.success_type, 0);
                    auto held = held_answer_cells_.load(std::memory_order_relaxed);
                    const auto cap = limit ? limit : UINT64_MAX;
                    while (cells <= cap - held && !held_answer_cells_.compare_exchange_weak(
                        held, held + cells, std::memory_order_relaxed)) {}
                    if (cells > cap - held) {
                        st->over_limit = true;
                        st->completion.value = HostValue{};
                    } else {
                        st->held_cells = cells;
                        update_peak_held(held + cells);
                    }
                }
                w = st->waiter;
                st->waiter.reset();
            }
        }
        if (is_exit) {
            trigger_process_exit(*comp.exit_status);
            return;
        }
        if (w) {
            if (auto pin = tasks_.pin(w->task)) {
                const std::uint32_t done_out = static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done);
                if (w->select_arm != nvr::absent) {
                    resolve_select_waiter(*pin, *w, done_out, std::nullopt);
                } else {
                    // The saved RequestWait exit consumes the full answer.
                    wake_task(*pin, w->park_epoch, 0);
                }
            }
        }
    }

    void drop_started_request(ParallelTask& task, const std::shared_ptr<StartedRequestState>& st) {
        {
            std::lock_guard lock(task.mutex);
            task.started_requests.erase(st->sequence);
        }
        {
            std::lock_guard lock(heap_mutex_);
            sub_heap_cells_locked(kStartedRequestHeapCells);
        }
        bool release_now = false;
        {
            std::lock_guard<std::mutex> rlock(st->mutex);
            if (st->held_cells > 0) {
                held_answer_cells_.fetch_sub(st->held_cells, std::memory_order_relaxed);
                st->held_cells = 0;
            }
            if (st->delivered) {
                st->released = true;
                release_now = true;
            } else {
                st->orphaned = true;
                if (st->cancellable && !st->cancelled_sent) {
                    st->cancelled_sent = true;
                    enqueue_coordinator_command(CoordinatorCommand{
                        CoordinatorCommand::Kind::Cancel, st->sequence, st->import_index,
                        task.key, task.logical_id.canonical, true, true, {}});
                }
            }
        }
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            started_requests_.erase(st->sequence);
        }
        if (release_now) {
            pending_count_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    bool execute_request_wait(std::size_t, ParallelTask& task,
                              const nvr::Exit& exit, std::uint64_t handle) {
        if (handle == 0) {
            task.frame_stack.write_slot(exit.result_slot, 0);
            task.frame_stack.current().current_block = exit.resume;
            return true;
        }
        const std::uint64_t seq = handle - 1;
        auto st = find_started_request(task, seq, "request-wait");

        bool delivered = false;
        bool ok = false;
        std::uint64_t err_bits = 0;
        std::string prob;
        bool over = false;
        {
            std::lock_guard<std::mutex> rlock(st->mutex);
            if (st->delivered) {
                delivered = true;
                ok = st->completion.success;
                err_bits = st->completion.value.bits;
                prob = st->invalid_problem;
                over = st->over_limit;
            } else {
                std::lock_guard<std::mutex> tlock(task.mutex);
                task.state = Lifecycle::Parking;
                task.park_reason = ParkReason::RequestWait;
                ++task.park_epoch;
                task.woken_early = false;
                task.continuation = &exit;
                st->waiter = Waiter{task.key, task.park_epoch};
            }
        }
        if (!delivered) {
            // Park cleanly at current block so upon delivery RequestWait re-runs and computes 64-bit outcome!
            if (finalize_park_or_resume(task, ParkReason::RequestWait,
                                        task.frame_stack.current().current_block, nvr::absent)) {
                return false;
            }
            return true;
        }
        if (!prob.empty()) raise_fault(TrapKind::InvalidCompletion, prob);
        if (over) raise_fault(TrapKind::HeapLimit, "held host answer limit exceeded");

        const std::uint64_t outcome = ok ? 0 : (1ULL | (err_bits << 32U));
        if (!ok) {
            drop_started_request(task, st);
        }
        task.frame_stack.write_slot(exit.result_slot, outcome);
        task.frame_stack.current().current_block = exit.resume;
        return true;
    }

    bool execute_request_take(std::size_t worker_id, ParallelTask& task,
                              const nvr::Exit& exit, std::uint64_t handle) {
        if (handle == 0) raise_fault(TrapKind::InvalidTaskOperation, "request-take on handle 0");
        const std::uint64_t seq = handle - 1;
        auto st = find_started_request(task, seq, "request-take");

        HostCompletion comp;
        {
            std::lock_guard<std::mutex> rlock(st->mutex);
            if (!st->delivered) {
                raise_fault(TrapKind::InvalidTaskOperation, "started host request taken before it completed");
            }
            if (!st->invalid_problem.empty()) raise_fault(TrapKind::InvalidCompletion, st->invalid_problem);
            if (st->over_limit) raise_fault(TrapKind::HeapLimit, "held host answer limit exceeded");
            if (!st->completion.success) {
                raise_fault(TrapKind::InvalidTaskOperation, "started host request taken after it failed");
            }
            if (exit.target != image_.imports[st->import_index].success_type) {
                raise_fault(TrapKind::InvalidTaskOperation, "started host request taken as another type");
            }
            comp = st->completion;
        }

        const std::uint64_t val = host_to_value(
            worker_id, task, comp.value, image_.imports[st->import_index].success_type, 0);
        drop_started_request(task, st);
        if (exit.result_slot != nvr::absent) {
            task.frame_stack.write_slot(exit.result_slot, val);
        }
        task.frame_stack.current().current_block = exit.resume;
        return true;
    }

    // Core per-task execution loop running a slice of steps on worker `worker_id`.
    void execute_task_slice(std::size_t worker_id, TaskSlab<ParallelTask>::Pin pin, PreparedLoop prepared) {
        ParallelTask& task = *pin;
        metrics_->worker(worker_id).tasks_dispatched.fetch_add(1, std::memory_order_relaxed);
        if (recorder_ || replayer_) {
            observe_fixed<ParallelEventKind::TaskDispatch>(task.logical_id.canonical, 0,
                0, 0, 0, static_cast<std::uint32_t>(worker_id));
        }

        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            if (task.state != Lifecycle::Runnable) {
                return;
            }
            task.state = Lifecycle::Running;
            task.park_reason = ParkReason::None;
        }

        std::uint64_t slice_steps = 0;
        const std::uint64_t max_slice = std::max<std::uint64_t>(1, limits_.task_quantum);

        try {
            unlink_select(task);
            if (task.has_host_completion) {
                task.has_host_completion = false;
                auto completion = std::move(task.host_completion);
                apply_host_completion(worker_id, task, task.host_cont, completion);
            }
            if (prepared.region) {
                slice_steps = commit_loop(worker_id, task, prepared);
                // No other event can occur in these pure turns. Record
                // each boundary so replay can use any execution tier.
                const auto extra = static_cast<std::uint32_t>(slice_steps ? (slice_steps - 1) / max_slice : 0);
                if (extra) {
                    if (recorder_) {
                        recorder_->record_dispatches(task.logical_id.canonical,
                                                     static_cast<std::uint32_t>(worker_id), extra);
                    }
                    worker_scratches_[worker_id].local_pop_streak += extra;
                    metrics_->worker(worker_id).tasks_dispatched.fetch_add(extra, std::memory_order_relaxed);
                    slice_steps -= extra * max_slice;
                }
            }
            BlockOutputs outputs;
            auto& scratch = worker_scratches_[worker_id];
            PathSlot* sampling = nullptr;
            while (!task.frame_stack.empty() && !finished_run()) {
                if (limits_.interrupted()) raise_fault(TrapKind::StepLimit, "request cancelled");
                if (slice_steps >= max_slice) {
                    if (!recorder_ && !replayer_ &&
                        !scratch.next_local && (!pool_.approx_queued() ||
                        pool_.renew_local(worker_id, scratch.local_pop_streak))) {
                        sampling = nullptr;
                        slice_steps = 0;
                        continue;
                    }
                    const TaskKey key = task.key;
                    {
                        std::lock_guard<std::mutex> tlock(task.mutex);
                        task.state = Lifecycle::Runnable;
                    }
                    pin.reset();
                    if (replayer_ || scratch.next_local || worker_count_ == 1) enqueue_ready(key);
                    else scratch.next_local = pool_.yield_local(worker_id, key, scratch.local_pop_streak);
                    return;
                }
                bool charged = false;
                if (task.channel_resume) {
                    task.channel_resume = false;
                    auto& fs = task.frame_stack;
                    if (!task.continuation && fs.depth() >= 2 && fs.current().slot_count && !fs.has_step_ceiling() &&
                        task.step_scopes.empty() && !fs.has_region() && !fs.has_hook()) {
                        const auto key = ChannelContinuation::Entry::from(fs);
                        auto& slot = scratch.paths[(key.caller * 13 + key.function * 7 + key.resume) % scratch.paths.size()];
                        if (slot.key != key) slot = {key, nullptr, 0};
                        if (auto* path = slot.path.get()) {
                            // Each worker owns its compiled path and scratch. The
                            // task is pinned, and channel commits still take the
                            // normal waiter, select and cancellation paths.
                            std::unique_lock lock(heap_mutex_, std::defer_lock);
                            if (!serial_commits_ && path->reads_heap) lock.lock();
                            if (path->steps < max_slice - slice_steps &&
                                fs.depth() + path->extra_depth <= limits_.max_frames &&
                                (path->take_type == nvr::absent ||
                                 (task.has_take_value && task.take_type == path->take_type)) &&
                                path->run(fs, heap_, globals_, global_initialized_, task.take_value,
                                          [&](unsigned count) { return try_charge(worker_id, count + 1); })) {
                                // The path ends just before the transfer block.
                                // Reserve both together or fall back to single
                                // steps, preserving the exact limit trap.
                                charged = true;
                                if (path->take_type != nvr::absent) {
                                    task.has_take_value = false;
                                    task.take_value = 0;
                                }
                                slice_steps += path->steps;
                                scratch.pending_steps += path->steps;
                            }
                        } else if (++slot.attempts >= 32 && slot.attempts <= 1024 && slot.attempts % 32 == 0) {
                            scratch.sample.clear();
                            sampling = &slot;
                        }
                    }
                }
                if (task.continuation) {
                    if (!execute_scheduler_op(worker_id, task, *task.continuation, {})) return;
                    continue;
                }
                if (charged || (serial_commits_ && single_steps_ < limits_.max_steps && !limits_.profile &&
                                !task.frame_stack.has_step_ceiling() && task.step_scopes.empty())) {
                    if (!charged) ++single_steps_;
                    if (++scratch.pending_steps >= 1024) flush_step_metrics(worker_id);
                } else {
                    charge_steps(worker_id, task, 1);
                }
                ++slice_steps;

                // Cooperative GC safepoint check every block.
                if (gc_requests_.load(std::memory_order_relaxed) && !rendezvous_.poll(worker_id)) {
                    return;
                }

                // Honor TaskDumpRequest cleanly at scheduling boundary if requested.
                if (limits_.task_dump && limits_.task_dump->take_requested()) {
                    if (limits_.task_dump->write) {
                        limits_.task_dump->write(dump_tasks(limits_.task_dump->format));
                    }
                }

                auto& cur_f = task.frame_stack.current();
                task.position.store((std::uint64_t{cur_f.function} << 32) | cur_f.current_block, std::memory_order_relaxed);
                if (limits_.block_observer) {
                    limits_.block_observer(cur_f.function, cur_f.current_block);
                }

                const auto& block = image_.functions[cur_f.function].blocks[cur_f.current_block];
                const auto& graph = image_.graphs[block.graph];
                const bool empty = block.inputs.empty() && graph.outputs.empty() && graph.nodes.empty() &&
                                   block.exits.size() == 1;
                const auto& exit = block.exits[empty ? 0 : evaluate_block(worker_id, task, block, outputs)];
                if (empty) {
                    outputs.lowered = nullptr;
                    outputs.lanes.clear();
                }
                if (sampling) {
                    if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler != nvr::SchedulerOp::Take) {
                        if (exit.scheduler == nvr::SchedulerOp::ChannelSend ||
                            exit.scheduler == nvr::SchedulerOp::ChannelReceive) {
                            auto plan = std::make_unique<ChannelContinuation>();
                            if (plan->build(image_, const_values_, sampling->key, scratch.sample))
                                sampling->path = std::move(plan);
                        }
                        sampling = nullptr;
                    } else if (scratch.sample.size() == ChannelContinuation::max_steps ||
                               exit.kind == nvr::ExitKind::Host) sampling = nullptr;
                    else scratch.sample.push_back({&exit, outputs.lowered});
                }
                commit_assignments(task.frame_stack, exit, outputs);

                // A poll checks for rendezvous without forcing a context switch.
                const bool should_yield = slice_steps >= max_slice;

                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                    cur_f.current_block = exit.resume;
                    if (exit.poll && native_loops_ && !should_yield && !sampling) {
                        // With nobody waiting the task would start turn after
                        // turn here. It may as well take them as one batch,
                        // which looks for a collection as often.
                        const bool alone = !recorder_ && !replayer_ && worker_count_ > 1 &&
                                           config_.enable_work_stealing && max_slice > 1 && !scratch.next_local &&
                                           !pool_.approx_queued();
                        const auto loop = alone ? prepare_loop(worker_id, task, max_slice, 32)
                                                : prepare_loop(worker_id, task, max_slice - slice_steps);
                        slice_steps += commit_loop(worker_id, task, loop);
                        if (alone && slice_steps > max_slice) slice_steps = (slice_steps - 1) % max_slice + 1;
                    }
                    break;

                case nvr::ExitKind::Call: {
                    if (task.frame_stack.depth() >= limits_.max_frames) {
                        raise_fault(TrapKind::FrameLimit, "frame depth limit exceeded");
                    }
                    const auto& callee = image_.functions[exit.target];
                    const auto count = exit.arguments.size();
                    auto& cargs = scratch.arguments;
                    if (cargs.size() < count) cargs.resize(count);
                    for (std::size_t i = 0; i < count; ++i)
                        cargs[i] = read_argument(task.frame_stack, exit, i, outputs);
                    task.frame_stack.push_frame(
                        exit.target, 0, static_cast<std::uint32_t>(callee.frame_types.size()),
                        exit.resume, exit.result_slot, callee.max_steps);
                    for (std::size_t i = 0; i < count; ++i) {
                        task.frame_stack.write_slot(static_cast<std::uint32_t>(i), cargs[i]);
                    }
                    break;
                }

                case nvr::ExitKind::Return: {
                    // Check balanced hooks & open regions per NVR.md.
                    if (task.frame_stack.current_frame_hook_count() > 0) {
                        raise_fault(TrapKind::InvalidHook, "frame returned with open hook event");
                    }
                    if (!task.scope_stack.empty() && task.frame_stack.depth() == 1) {
                        raise_fault(TrapKind::InvalidTaskOperation, "task returned with open scope");
                    }
                    // The caller is a disjoint frame. No temporary vector
                    // is needed, even for consecutive multi-word results.
                    std::uint64_t ret_val = 0;
                    for (std::uint32_t i = 0; i < exit.arguments.size(); ++i) {
                        const auto word = read_argument(task.frame_stack, exit, i, outputs);
                        if (i == 0) ret_val = word;
                        if (cur_f.return_slot != nvr::absent)
                            task.frame_stack.write_caller_slot(cur_f.return_slot + i, word);
                    }
                    const std::uint32_t rblk = cur_f.caller_resume_block;
                    const std::uint32_t res_type = image_.functions[cur_f.function].result_type;

                    // Release only the regions belonging to this frame.
                    const std::size_t fdepth = task.frame_stack.depth();
                    while (auto* r = task.frame_stack.current_region()) {
                        if (r->frame_depth < fdepth) break;
                        release_regions_down_to(task, r->region_id);
                    }
                    task.frame_stack.pop_frame();

                    if (task.frame_stack.empty()) {
                        finish_task_cleanly(worker_id, std::move(pin), ret_val, res_type);
                        return;
                    }
                    task.frame_stack.current().current_block = rblk;
                    break;
                }

                case nvr::ExitKind::State:
                    if ((exit.operation == nvr::StateOp::ReadTag || exit.operation == nvr::StateOp::ReadField) &&
                        exit.arguments.size() == 1) {
                        read_object(task, exit, outputs);
                    } else {
                        execute_state_op(worker_id, task, exit, outputs);
                    }
                    task.frame_stack.current().current_block = exit.resume;
                    break;

                case nvr::ExitKind::Host:
                    if (!execute_host_exit(worker_id, task, exit, outputs)) {
                        return; // Parked or finished.
                    }
                    break;

                case nvr::ExitKind::Scheduler:
                    if (channel_paths_ && (exit.scheduler == nvr::SchedulerOp::ChannelSend ||
                                           exit.scheduler == nvr::SchedulerOp::ChannelReceive))
                        task.channel_resume = true;
                    if (!execute_scheduler_op(worker_id, task, exit, outputs)) {
                        return; // Parked cleanly.
                    }
                    break;

                case nvr::ExitKind::Trap:
                    raise_fault(TrapKind::Program,
                                "program trap reason " + std::to_string(exit.reason),
                                exit.reason, cur_f.function, cur_f.current_block);

                case nvr::ExitKind::MessageTrap: {
                    std::string msg = "program trap";
                    if (!exit.arguments.empty()) {
                        const std::uint64_t th = read_argument(task.frame_stack, exit, 0, outputs);
                        std::lock_guard<std::mutex> hlock(heap_mutex_);
                        if (const auto ref = heap_.find(th)) msg.assign(heap_.text(ref));
                    }
                    raise_fault(TrapKind::Program, std::move(msg), 3,
                                cur_f.function, cur_f.current_block);
                }
                }

                if (!task.parked_select_arms.empty()) unlink_select(task);
            }
        } catch (const InternalFault& f) {
            handle_task_fault(worker_id, std::move(pin), f);
        } catch (const std::exception& ex) {
            handle_task_fault(worker_id, std::move(pin),
                              InternalFault(TrapKind::Program, ex.what(), 3));
        }
    }

    void cleanup_task_resources(ParallelTask& task) {
        // Release regions, cancel pending started requests, remove from parent scope.
        while (task.frame_stack.has_region()) {
            auto* r = task.frame_stack.current_region();
            release_regions_down_to(task, r->region_id);
        }
        auto started_copy = std::vector<std::uint64_t>(task.started_requests.begin(), task.started_requests.end());
        std::sort(started_copy.begin(), started_copy.end());
        for (std::uint64_t seq : started_copy) {
            std::shared_ptr<StartedRequestState> st;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                auto it = started_requests_.find(seq);
                if (it != started_requests_.end()) st = it->second;
            }
            if (st) drop_started_request(task, st);
        }

        {
            std::lock_guard lock(scheduler_mutex_);
            for (const auto id : task.armed_timers) {
                if (auto it = timers_.find(id); it != timers_.end()) {
                    auto& tm = *it->second;
                    tm.armed_by = {};
                    if (tm.waiters.empty()) timer_deadlines_.erase({tm.deadline, id});
                }
            }
            task.armed_timers.clear();
        }
        if (task.spawned_in_scope != 0) {
            TaskKey waiting_owner{};
            std::uint64_t waiting_epoch = 0;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                auto sit = scopes_.find(task.spawned_in_scope);
                if (sit != scopes_.end()) {
                    auto& list = sit->second->live_child_tasks;
                    std::erase(list, task.key);
                    if (list.empty() && sit->second->waiting_owner_exit.has_value()) {
                        waiting_owner = *sit->second->waiting_owner_exit;
                        waiting_epoch = sit->second->waiting_exit_epoch;
                        sit->second->waiting_owner_exit.reset();
                    }
                }
            }
            if (waiting_owner.valid()) {
                if (auto opin = tasks_.pin(waiting_owner)) {
                    wake_task(*opin, waiting_epoch, 0);
                }
            }
        }
    }

    void finish_task_cleanly(std::size_t, TaskSlab<ParallelTask>::Pin pin,
                             std::uint64_t return_val, std::uint32_t res_type) {
        ParallelTask& task = *pin;
        const TaskKey key = task.key;
        const bool is_root = (key == root_key_);

        if (return_val != 0 && res_type < image_.types.size()) {
            publish_value_if_ref(return_val, res_type);
        }

        // Bulk reclaim remaining TaskPrivate allocations before retiring/finishing!
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const std::uint64_t rel = regions_.reclaim_task_private(heap_, key, task.private_objects);
            sub_heap_cells_locked(rel);
            if (!is_root) sub_heap_cells_locked(1 + image_.functions[task.entry_function].frame_types.size());
        }
        task.frame_stack = ParallelFrameStack{};
        task.private_objects = TaskPrivateSet{};
        task.has_take_value = false;
        task.budget_lease.reset();

        std::vector<ParallelTask::JoinWaiter> waiters;
        {
            // Pair with select's ready check and waiter registration.
            std::lock_guard slock(scheduler_mutex_);
            std::lock_guard tlock(task.mutex);
            --live_tasks_;
            metrics_->add_live_tasks(-1);
            task.state = Lifecycle::Completed;
            task.finished = true;
            task.return_value = return_val;
            task.return_type = res_type;
            waiters = std::move(task.join_waiters);
        }
        metrics_->inc_tasks_completed();
        if (recorder_ || replayer_) {
            observe(ParallelTraceEvent{
                0, ParallelEventKind::TaskComplete, task.logical_id.canonical, 0,
                0, static_cast<std::int64_t>(return_val), 0, thread_worker_index(), {}});
        }

        for (const auto& jw : waiters) {
            if (auto wpin = tasks_.pin(jw.waiter)) {
                if (jw.select_arm != nvr::absent) {
                    Waiter w{jw.waiter, jw.park_epoch, jw.select_gen, jw.select_arm, 0};
                    if (res_type < image_.types.size() && image_.types[res_type].kind != nvr::TypeKind::Void) {
                        resolve_select_waiter(*wpin, w, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done),
                                              std::pair{return_val, res_type});
                    } else {
                        resolve_select_waiter(*wpin, w, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done),
                                              std::nullopt);
                    }
                } else {
                    wake_task(*wpin, jw.park_epoch, 0);
                }
            }
        }

        cleanup_task_resources(task);
        if (task.detached) {
            tasks_.retire(std::move(pin));

            std::lock_guard hlock(heap_mutex_);
            sub_heap_cells_locked(kTaskRecordHeapCells);
        } else {
            pin.reset();
        }
        if (is_root) {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            if (!terminal_event_) {
                Event ev;
                ev.kind = Event::Kind::Completed;
                ev.status = static_cast<std::int32_t>(static_cast<std::uint32_t>(return_val));
                ev.result = return_val;
                terminal_event_ = std::move(ev);
            }
            pool_.stop();
            coord_changed_.notify_one();
            coordinator_wake_.notify();
        }
    }

    void handle_task_fault(std::size_t, TaskSlab<ParallelTask>::Pin pin, const InternalFault& f) {
        ParallelTask& task = *pin;
        Trap t;
        t.kind = f.kind;
        t.reason = f.reason;
        t.detail = f.detail;
        t.function = f.function;
        t.block = f.block;
        if (t.function == nvr::absent && !task.frame_stack.empty()) {
            t.function = task.frame_stack.current().function;
            t.block = task.frame_stack.current().current_block;
        }
        const auto& frames = task.frame_stack.frames();
        if (frames.size() > 1) {
            for (std::size_t i = frames.size() - 1; i-- > 0;) {
                t.callers.emplace_back(frames[i].function, frames[i].current_block);
            }
        }

        for (const auto& site : task.spawn_chain) {
            const auto location = frame_location(image_, std::span(&site, 1));
            t.detail += " spawned";
            if (location.at) t.detail += location_suffix(location);
            else t.detail += " at function " + std::to_string(site.first) + " block " + std::to_string(site.second);
        }
        metrics_->inc_tasks_faulted();
        // Publish failure before waking any scope owner. No child can win
        // the race to a successful terminal result after another has trapped.
        record_fatal_trap(t);
    }

    std::optional<std::shared_ptr<ParallelItemState>> try_pop_parallel_item() {
        std::lock_guard<std::mutex> pwlock(parallel_work_mutex_);
        if (parallel_work_queue_.empty()) return std::nullopt;
        auto item = std::move(parallel_work_queue_.front());
        parallel_work_queue_.pop_front();
        return item;
    }

    void worker_loop(std::size_t worker_id) {
        current_worker_idx_ = static_cast<std::uint32_t>(worker_id);
        step_slices_[worker_id] = std::make_unique<LocalStepSlice>(step_budget_, config_.worker_step_quantum);

        if (!rendezvous_.enter(worker_id)) {
            return;
        }

        bool active = false;
        const auto set_active = [&](bool next) {
            if (active == next) return;
            active = next;
            if (active) active_workers_.fetch_add(1, std::memory_order_relaxed);
            else active_workers_.fetch_sub(1, std::memory_order_relaxed);
            metrics_->set_active_workers(active_workers_.load(std::memory_order_relaxed));
        };
        auto& scratch = worker_scratches_[worker_id];
        while (!finished_run()) {
            std::uint64_t epoch = 0;
            auto next = std::exchange(scratch.next_local, std::nullopt);
            if (!next) {
                epoch = pool_.current_epoch();
                next = pool_.try_pop(worker_id, scratch.rng_state, scratch.local_pop_streak).key;
                metrics_->set_runnable_tasks_approx(pool_.approx_queued());
            }
            if (next) {
                if (auto pin = tasks_.pin(*next)) {
                    set_active(true);
                    std::unique_lock order(trace_order_, std::defer_lock);
                    PreparedLoop prepared;
                    // Only read the exclusively dequeued task. Its frame
                    // stays intact and rooted until the dispatch event
                    // commits. A complete turn goes directly to the
                    // usual yield path, including rotation and stealing.
                    // Batch only where idle peers can steal waiting work.
                    // A lone worker must rotate through its ready queue
                    // at each quantum to keep channel and I/O latency bounded.
                    const auto* dump = limits_.task_dump;
                    if (native_loops_ && worker_count_ > 1 && config_.enable_work_stealing &&
                        limits_.task_quantum > 1 && !pin->channel_resume &&
                        !gc_requests_.load(std::memory_order_relaxed) &&
                        !(dump && (dump->requested.load(std::memory_order_relaxed) ||
                                   (dump->process_signal && dump->process_signal->test(std::memory_order_relaxed)))) &&
                        !pin->continuation && !pin->has_host_completion && pin->parked_select_arms.empty()) {
                        // Poll early if a short tail would fragment the next batch.
                        if (scratch.local_pop_streak >= config_.global_poll_interval / 2 &&
                            !pool_.global_size()) scratch.local_pop_streak = 0;
                        const auto turns = scratch.local_pop_streak < config_.global_poll_interval
                            ? std::min<unsigned>(32, config_.global_poll_interval - scratch.local_pop_streak) : 1;
                        prepared = prepare_loop(worker_id, *pin, limits_.task_quantum, turns);
                    }
                    if (recorder_) {
                        // A pure dispatch typically holds the lock for
                        // just its commit. Avoid leaving and rejoining the
                        // mutator set on each short contention.
                        for (unsigned i = 0; i < 8 && !order.try_lock(); ++i) {
                            if (!prepared.region || gc_requests_.load(std::memory_order_relaxed)) break;
                            std::this_thread::yield();
                        }
                        if (!order.owns_lock()) {
                            // A collector holding the order lock may be
                            // waiting for this worker to leave the epoch.
                            rendezvous_.leave(worker_id);
                            order.lock();
                            if (!rendezvous_.enter(worker_id)) return;
                        }
                        if (finished_run()) break;
                    }
                    execute_task_slice(worker_id, std::move(pin), prepared);
                    // A bounded chain of direct wakes is already ordered
                    // on this worker. Amortize coordinator synchronization.
                    if (recorder_ && worker_count_ == 1) {
                        for (unsigned i = 1; i < 32 && scratch.next_local && !finished_run(); ++i) {
                            auto peer = tasks_.pin(*std::exchange(scratch.next_local, std::nullopt));
                            if (peer) execute_task_slice(worker_id, std::move(peer), {});
                        }
                    }
                }
                continue;
            }

            if (auto extra = try_pop_parallel_item()) {
                if (!(*extra)->claimed.exchange(true, std::memory_order_acq_rel)) {
                    set_active(true);
                    execute_isolated_parallel_item(worker_id, **extra);
                }
                continue;
            }

            // Before sleeping in WorkStealingPool, release slice budget & exit mutator epoch
            // so a sleeping worker NEVER stalls stop-the-world GC safepoints!
            set_active(false);
            flush_step_metrics(worker_id);
            step_slices_[worker_id]->flush();
            rendezvous_.leave(worker_id);
            const bool woken = pool_.wait_for_work(worker_id, epoch);
            if (!woken || pool_.stopped() || finished_run()) {
                return;
            }
            if (!rendezvous_.enter(worker_id)) {
                return;
            }
        }

        set_active(false);
        step_slices_[worker_id]->flush();
        rendezvous_.leave(worker_id);
    }

    // With scheduler_mutex_ held. An armed default survives collection
    // until its deadline or the end of the task that armed it.
    void disarm_timer(TimerState& tm) {
        timer_deadlines_.erase({tm.deadline, tm.id});
        if (auto owner = tasks_.pin(tm.armed_by)) owner->armed_timers.erase(tm.id);
        tm.armed_by = {};
    }

    std::optional<std::int64_t> process_timers(std::int64_t now_ns) {
        std::unique_lock order(trace_order_, std::defer_lock);
        if (recorder_) {
            {
                std::lock_guard lock(scheduler_mutex_);
                if (timer_deadlines_.empty() && scope_deadlines_.empty()) return std::nullopt;
            }
            order.lock();
        }
        if (finished_run()) return std::nullopt;
        std::optional<std::int64_t> earliest_timer;
        {
            std::vector<std::pair<std::shared_ptr<TimerState>, std::vector<Waiter>>> fired_timers;
            std::vector<std::uint64_t> expired_scopes;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                while (!timer_deadlines_.empty() && timer_deadlines_.begin()->first <= now_ns) {
                    auto tm = timers_.at(timer_deadlines_.begin()->second);
                    disarm_timer(*tm);
                    tm->fired = true;
                    metrics_->inc_timers_fired();
                    fired_timers.emplace_back(tm, std::move(tm->waiters));
                    tm->waiters.clear();
                }
                while (!scope_deadlines_.empty() && scope_deadlines_.begin()->first <= now_ns) {
                    expired_scopes.push_back(scope_deadlines_.begin()->second);
                    scope_deadlines_.erase(scope_deadlines_.begin());
                }
                if ((!expired_scopes.empty() || !fired_timers.empty()) && (recorder_ || replayer_)) {
                    observe({0, ParallelEventKind::ClockRead, 0, 0, 0, now_ns, 0, 0, {}});
                }
                for (std::uint64_t sid : expired_scopes) {
                    cancel_scope_tree_locked(sid, 0);
                }
                if (!timer_deadlines_.empty()) earliest_timer = timer_deadlines_.begin()->first;
                if (!scope_deadlines_.empty())
                    earliest_timer = std::min(earliest_timer.value_or(INT64_MAX), scope_deadlines_.begin()->first);
            }
            for (auto& [tm, waiters] : fired_timers) {
                for (const auto& w : waiters) {
                    if (auto pin = tasks_.pin(w.task)) {
                        if (recorder_ || replayer_) {
                            observe(ParallelTraceEvent{
                                0, ParallelEventKind::TimerFire, pin->logical_id.canonical,
                                0, tm->id, now_ns, 0, 0, {}});
                        }
                        if (w.select_arm != nvr::absent) {
                            resolve_select_waiter(*pin, w, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done),
                                                  std::nullopt);
                        } else {
                            wake_task(*pin, w.park_epoch, static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                        }
                    }
                }
            }
        }

        return earliest_timer;
    }

    void deliver_completed(const std::vector<PendingRequests::Done>& completed) {
        if (completed.empty()) return;
        std::unique_lock order(trace_order_, std::defer_lock);
        if (recorder_) order.lock();
        // A dropped request can finish while the terminal slice owns the
        // order lock. Its answer was never delivered to this execution.
        if (finished_run()) return;
        for (const auto& done : completed) {
            auto info_it = pending_seq_info_.find(done.sequence);
            if (info_it == pending_seq_info_.end()) continue;
            const auto info = info_it->second;
            pending_seq_info_.erase(info_it);

            if (info.is_started_request) {
                std::shared_ptr<StartedRequestState> st;
                {
                    std::lock_guard<std::mutex> slock(scheduler_mutex_);
                    auto sit = started_requests_.find(done.sequence);
                    if (sit != started_requests_.end()) st = sit->second;
                }
                if (st) {
                    settle_started_completion(st, done.completion, 0);
                } else {
                    if (recorder_ || replayer_) observe({0, ParallelEventKind::HostComplete, info.logical_task, 0,
                        info.import_index, static_cast<std::int64_t>(done.sequence), 1, 0, encode_host_completion(done.completion)});
                    pending_count_.fetch_sub(1, std::memory_order_relaxed);
                }
            } else {
                if (recorder_ || replayer_) {
                    observe(ParallelTraceEvent{
                        0, ParallelEventKind::HostComplete, info.logical_task, 0,
                        info.import_index, static_cast<std::int64_t>(done.sequence), 0, 0,
                        encode_host_completion(done.completion)});
                }
                metrics_->inc_host_requests_completed();
                {
                    std::lock_guard<std::mutex> slock(scheduler_mutex_);
                    pending_ordinary_host_.erase(done.sequence);
                    pending_count_.fetch_sub(1, std::memory_order_relaxed);
                }
                if (auto pin = tasks_.pin(info.owner)) {
                    bool push = false;
                    {
                        std::lock_guard<std::mutex> tlock(pin->mutex);
                        pin->host_completion = done.completion;
                        pin->has_host_completion = true;
                        if (pin->state == Lifecycle::Parked) {
                            pin->state = Lifecycle::Runnable;
                            metrics_->add_parked_tasks(-1);
                            push = true;
                        } else if (pin->state == Lifecycle::Parking) {
                            pin->state = Lifecycle::Runnable;
                            pin->woken_early = true;
                        }
                    }
                    if (push) {
                        enqueue_ready(info.owner);
                    }
                }
            }
        }
    }

    void deadlock() {
        // Only called at quiescence. Follow a concrete dependency from the
        // root until the wait has no unique owner, or the chain cycles.
        std::ostringstream detail;
        detail << "all tasks are parked\nwait chain: ";
        auto key = root_key_;
        std::unordered_set<std::uint64_t> seen;
        while (auto task = tasks_.pin(key)) {
            if (!seen.empty()) detail << " -> ";
            detail << "task " << task->logical_id.canonical;
            if (!seen.insert(task->logical_id.canonical).second) break;
            const auto object = task->saved_args.empty() ? 0 : task->saved_args.front();
            if (task->park_reason == ParkReason::Join) {
                detail << " waits to join";
                key = task->child_handles.at(object);
            } else if (task->park_reason == ParkReason::ScopeExit) {
                detail << " waits for scope " << task->scope_stack.back();
                key = scopes_.at(task->scope_stack.back())->live_child_tasks.front();
            } else if (task->park_reason == ParkReason::Guard) {
                detail << " waits for guard " << object;
                key = guards_.at(object)->holder;
            } else {
                if (task->park_reason == ParkReason::ChannelSend || task->park_reason == ParkReason::ChannelReceive) {
                    const auto& channel = *channels_.at(object);
                    detail << (task->park_reason == ParkReason::ChannelSend ? " sends on" : " receives on")
                           << " channel " << object << " (" << channel.buffer.size() << " of "
                           << channel.capacity << " queued)";
                } else if (task->park_reason == ParkReason::Select) {
                    detail << " waits on " << task->parked_select_arms.size() << " select arms";
                }
                break;
            }
        }
        detail << '\n' << dump_tasks(TaskDumpFormat::Text);
        record_fatal_trap({TrapKind::Deadlock, 0, nvr::absent, nvr::absent, detail.str(), {}});
    }

    void replay_loop() {
        current_worker_idx_ = 0;
        step_slices_[0] = std::make_unique<LocalStepSlice>(step_budget_, config_.worker_step_quantum);
        rendezvous_.enter(0);
        while (!finished_run()) {
            const auto next = replayer_->try_peek_current();
            if (!next) throw std::runtime_error("Trace v5 ended before the run");
            const auto cursor = replayer_->cursor();
            if (next->kind == ParallelEventKind::TaskDispatch) {
                auto task = replay_ready_.extract(next->task_canonical);
                if (task.empty()) throw std::runtime_error("Trace v5 requested a task that is not runnable");
                execute_task_slice(0, tasks_.pin(task.mapped()), {});
            } else if (next->kind == ParallelEventKind::ClockRead && !next->task_canonical) {
                process_timers(next->value_i64);
            } else if (next->kind == ParallelEventKind::HostComplete) {
                const auto seq = static_cast<std::uint64_t>(next->value_i64);
                if (!pending_seq_info_.contains(seq)) throw std::runtime_error("Trace v5 unknown host sequence");
                deliver_completed({{seq, recorded_answer(seq), false}});
            } else if (next->kind == ParallelEventKind::RunResultHeader && replay_ready_.empty() &&
                       pending_seq_info_.empty()) {
                deadlock();
                break;
            }
            if (replayer_->cursor() == cursor)
                throw std::runtime_error("Trace v5 divergence at event " + std::to_string(next->commit_seq));
        }
        step_slices_[0]->flush();
        rendezvous_.leave(0);
        current_worker_idx_ = UINT32_MAX;
    }

    void coordinator_loop() {
        PendingRequests pending(*clock_);
        pending.add_background(&coordinator_wake_);
        std::unique_lock provider(provider_mutex_);
        for (HostService* svc : bindings_.services) {
            if (svc && svc->background()) {
                pending.add_background(svc->background());
            }
        }

        provider.unlock();
        while (!finished_run() && !pool_.stopped()) {
            const auto epoch = pool_.current_epoch();
            const bool idle = pool_.sleeping_count() == worker_count_ && pool_.approx_queued() == 0;
            provider.lock();
            // 1. Drain commands sent from workers.
            std::vector<CoordinatorCommand> cmds;
            {
                std::lock_guard<std::mutex> clock(coord_cmd_mutex_);
                cmds.swap(coord_cmds_);
            }
            coordinator_wake_.drain();

            for (auto& cmd : cmds) {
                if (cmd.kind == CoordinatorCommand::Kind::Stop) {
                    pool_.stop();
                    break;
                }
                if (cmd.kind == CoordinatorCommand::Kind::Cancel) {
                    pending.cancel(cmd.sequence);
                    continue;
                }
                if (cmd.kind == CoordinatorCommand::Kind::Submit) {
                    HostService* svc = bindings_.services[cmd.import_index];
                    cmd.request.now = clock_->now();
                    pending_seq_info_[cmd.sequence] = cmd;
                    pending.add(cmd.sequence, svc->begin(cmd.request), cmd.cancellable);
                }
            }

            if (finished_run() || pool_.stopped()) break;

            provider.unlock();
            // 2. Check timers and scope deadlines against clock_->now().
            const std::int64_t now_ns = clock_->now();
            auto earliest_timer = process_timers(now_ns);
            const auto end = limits_.request_deadline;
            if (limits_.interrupted()) {
                record_fatal_trap({TrapKind::StepLimit, 0, nvr::absent, nvr::absent, "request cancelled", {}});
                break;
            }
            if (end != PendingOperation::no_deadline) {
                if (now_ns >= end) {
                    record_fatal_trap({TrapKind::StepLimit, 0, nvr::absent, nvr::absent, "request deadline passed", {}});
                    break;
                }
                if (!pending.empty() || earliest_timer) earliest_timer = std::min(end, earliest_timer.value_or(end));
            }

            // 3. Poll native host completions without blocking.
            provider.lock();
            // A virtual clock has no external passage of time between
            // dispatches. Publish outstanding answers at quiescence so a
            // cancelled child can observe its cancellation before its I/O.
            auto ready = clock_->virtual_time() && !idle ? std::vector<PendingRequests::Done>{} : pending.poll();
            provider.unlock();
            deliver_completed(ready);

            if (finished_run() || pool_.stopped()) break;

            bool cmds_empty = false;
            {
                std::lock_guard<std::mutex> clock(coord_cmd_mutex_);
                cmds_empty = coord_cmds_.empty();
            }
            if (!cmds_empty) {
                continue;
            }

            provider.lock();
            const bool service_bg_live = std::any_of(
                bindings_.services.begin(), bindings_.services.end(),
                [](const HostService* svc) { return svc && svc->background() && svc->background()->live(); });

            provider.unlock();
            if (pool_.current_epoch() != epoch) continue;
            // 4. Deadlock / replay-stall detection!
            const bool no_pending_host = pending_seq_info_.empty() && !service_bg_live;
            const std::size_t live = tasks_.live_count();
            const std::size_t sleeping = pool_.sleeping_count();
            const std::size_t active = active_workers_.load(std::memory_order_acquire);
            const std::size_t queued = pool_.approx_queued();
            if (idle && live > 0 && sleeping == worker_count_ && active == 0 && queued == 0 &&
                cmds_empty && !earliest_timer.has_value() && no_pending_host) {
                deadlock();
                break;
            }

            // Virtual time advances only from a stable, quiescent set of
            // workers. Never use a housekeeping timeout as a virtual deadline.
            if (!idle || (pending.empty() && !earliest_timer)) {
                std::unique_lock lock(coord_cmd_mutex_);
                coord_changed_.wait_for(lock, std::chrono::microseconds(200));
                continue;
            }
            // The embedder sets the interrupt word without a wake-up, so look at
            // it now and then. This bounds the real wait only.
            auto until = earliest_timer;
            if (limits_.request_cancelled && !clock_->virtual_time()) {
                constexpr std::int64_t cancel_check_ns = 10'000'000;
                until = std::min(until.value_or(PendingOperation::no_deadline), clock_->now() + cancel_check_ns);
            }
            provider.lock();
            auto completed = pending.wait(until);
            provider.unlock();
            deliver_completed(completed);
        }
    }

    void enqueue_coordinator_command(CoordinatorCommand cmd) {
        if (replayer_) {
            if (cmd.kind == CoordinatorCommand::Kind::Submit) pending_seq_info_[cmd.sequence] = std::move(cmd);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(coord_cmd_mutex_);
            coord_cmds_.push_back(std::move(cmd));
        }
        coord_changed_.notify_one();
        coordinator_wake_.notify();
    }

    bool finished_run() const noexcept {
        if (recorder_ && recorder_->overflow_failed()) return true;
        return pool_.stopped();
    }

    void update_peak_queued(std::size_t val) noexcept {
        std::uint64_t cur = peak_queued_.load(std::memory_order_relaxed);
        while (val > cur && !peak_queued_.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
    }

    void update_peak_pending(std::size_t val) noexcept {
        std::uint64_t cur = peak_pending_.load(std::memory_order_relaxed);
        while (val > cur && !peak_pending_.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
    }

    void update_peak_held(std::uint64_t val) noexcept {
        std::uint64_t cur = peak_held_cells_.load(std::memory_order_relaxed);
        while (val > cur && !peak_held_cells_.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
    }

    void stop_all() {
        pool_.stop();
        rendezvous_.stop();
        coord_changed_.notify_one();
        coordinator_wake_.notify();
    }

    RunResult run() {
        step_slices_.resize(worker_count_);
        if (recorder_ || replayer_) {
            observe({0, ParallelEventKind::RunConfig, 0, limits_.max_frames, limits_.max_pending_requests,
                static_cast<std::int64_t>(limits_.task_quantum), limits_.max_queued_messages, 0,
                encode_host_arguments(std::array<HostValue, 5>{{{limits_.max_stack_cells, {}},
                    {limits_.max_handles, {}}, {limits_.max_held_answer_cells, {}},
                    {replayer_ ? replayer_->manifest().worker_count : worker_count_, {}},
                    {replayer_ ? replayer_->manifest().seed : config_.trace_seed, {}}}})});

        }
        if (limits_.profile) {
            std::vector<std::atomic<std::uint64_t>> tmp(image_.functions.size());
            function_steps_atomics_.swap(tmp);
        }

        const auto guarded = [&](auto work) {
            try {
                work();
                return;
            } catch (const std::exception& e) {
                record_fatal_trap({TrapKind::InvalidCompletion, 0, nvr::absent, nvr::absent, e.what(), {}});
            } catch (...) {
                record_fatal_trap({TrapKind::InvalidCompletion, 0, nvr::absent, nvr::absent, "worker failure", {}});
            }
            // A worker unwinding outside a task can still be registered
            // as a mutator. Cancel a collector waiting for it to poll.
            stop_all();
        };
        if (terminal_event_) {
            // Initialization failed before the first dispatch.
        } else if (replayer_) {
            replay_loop();
        } else {
            std::vector<std::thread> workers;
            workers.reserve(worker_count_);
            std::thread coordinator([&] {
                guarded([&] { coordinator_loop(); });
                pool_.stop();
            });
            try {
                for (std::size_t w = 0; w < worker_count_; ++w) {
                    workers.emplace_back([&, w] { guarded([&] { worker_loop(w); }); });
                }
            } catch (...) {
                stop_all();
                for (auto& th : workers) th.join();
                coordinator.join();
                throw;
            }
            for (auto& th : workers) th.join();
            coord_changed_.notify_one();
            coordinator_wake_.notify();
            coordinator.join();
        }

        for (std::size_t w = 0; w < worker_count_; ++w) flush_step_metrics(w);
        if (tier_cache_) {
            std::uint64_t blocks = 0;
            for (const auto& scratch : worker_scratches_) blocks += scratch.loop_program_blocks;
            tier_cache_->note_loop_program_blocks(blocks);
        }

        // Traps and process.exit can leave live or parked tasks behind.
        // Remove this run's remaining contribution from shared server gauges.
        metrics_->add_live_tasks(-static_cast<std::int64_t>(live_tasks_));
        tasks_.for_each_live([&](TaskKey, ParallelTask& task) {
            if (task.state == Lifecycle::Parked) metrics_->add_parked_tasks(-1);
        });

        if (!limits_.keep_regions_at_end) {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            for (std::uint64_t sh : static_handles_) {
                if (const auto ref = heap_.find(sh)) {
                    const std::uint64_t c = heap_.cells_released_by(sh, ref);
                    live_stack_cells_ = c <= live_stack_cells_ ? live_stack_cells_ - c : 0;
                    heap_.free(sh);
                }
            }
            static_handles_.clear();
        }

        Event final_ev;
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            if (recorder_ && recorder_->overflow_failed()) {
                final_ev.kind = Event::Kind::Trapped;
                final_ev.trap = Trap{TrapKind::StepLimit, 0, nvr::absent, nvr::absent,
                                     "trace buffer limit exceeded (TraceOverflowPolicy::FailRun)", {}};
                final_ev.status = exit_status(final_ev.trap);
            } else if (terminal_event_) {
                final_ev = *terminal_event_;
            } else {
                final_ev.kind = Event::Kind::Trapped;
                final_ev.trap = Trap{TrapKind::Deadlock, 0, nvr::absent, nvr::absent,
                                     "execution ended without terminal result", {}};
                final_ev.status = exit_status(final_ev.trap);
            }
        }

        if (recorder_ || replayer_) {
            const bool trapped = final_ev.kind == Event::Kind::Trapped;
            observe({0, ParallelEventKind::RunResultHeader, 1, host_requests_.load(),
                     trapped ? 1 + static_cast<std::uint64_t>(final_ev.trap.kind) : 0,
                     final_ev.status, total_steps(), 0,
                     encode_host_arguments(std::array<HostValue, 3>{{{final_ev.trap.reason, {}},
                         {final_ev.trap.function, {}}, {final_ev.trap.block, {}}}})});
            if (replayer_ && !replayer_->at_end()) throw std::runtime_error("Trace v5 contains unconsumed events");
            if (recorder_) {
                recorder_->finish();
                if (recorder_->overflow_failed()) {
                    final_ev.kind = Event::Kind::Trapped;
                    final_ev.trap = {TrapKind::StepLimit, 0, nvr::absent, nvr::absent, "trace buffer limit exceeded", {}};
                    final_ev.status = exit_status(final_ev.trap);
                }
            }
        }

        RunResult out;
        out.completed = (final_ev.kind == Event::Kind::Completed);
        out.status = final_ev.status;
        out.trap = final_ev.trap;
        out.steps = total_steps();
        out.host_requests = host_requests_.load(std::memory_order_relaxed);
        out.peak_heap_cells = peak_cells_;
        out.peak_tasks = peak_tasks_.load(std::memory_order_relaxed);
        out.peak_queued_messages = peak_queued_.load(std::memory_order_relaxed);
        out.peak_pending_requests = peak_pending_.load(std::memory_order_relaxed);
        out.peak_stack_cells = peak_stack_cells_;
        out.live_stack_cells = live_stack_cells_;
        const auto tc = heap_.text_counters();
        out.text_allocations = tc.allocations - initial_text_counters_.allocations;
        out.text_bytes_copied = tc.bytes_copied - initial_text_counters_.bytes_copied;
        if (limits_.profile) {
            out.function_steps.resize(function_steps_atomics_.size());
            for (std::size_t i = 0; i < function_steps_atomics_.size(); ++i) {
                out.function_steps[i] = function_steps_atomics_[i].load(std::memory_order_relaxed);
            }
        }
        return out;
    }

    std::string dump_tasks(TaskDumpFormat format) const {
        struct Entry {
            std::uint64_t id = 0;
            std::uint64_t parent = 0;
            std::uint32_t fn = 0;
            std::uint32_t blk = 0;
            Lifecycle state = Lifecycle::Created;
            ParkReason park = ParkReason::None;
        };
        std::vector<Entry> rows;
        tasks_.for_each_live([&](TaskKey, ParallelTask& t) {
            std::lock_guard<std::mutex> tlock(t.mutex);
            Entry e;
            e.id = t.logical_id.canonical;
            e.parent = t.logical_id.parent_canonical;
            const auto pos = t.position.load(std::memory_order_relaxed);
            e.fn = pos ? static_cast<std::uint32_t>(pos >> 32) : t.entry_function;
            e.blk = static_cast<std::uint32_t>(pos);
            e.state = t.state;
            e.park = t.park_reason;
            rows.push_back(e);
        });
        std::sort(rows.begin(), rows.end(), [](const Entry& a, const Entry& b) { return a.id < b.id; });

        const auto state_name = [](Lifecycle st) -> std::string_view {
            switch (st) {
            case Lifecycle::Created: return "created";
            case Lifecycle::Runnable: return "runnable";
            case Lifecycle::Running: return "running";
            case Lifecycle::Parking: return "parking";
            case Lifecycle::Parked: return "parked";
            case Lifecycle::Completed: return "completed";
            case Lifecycle::Retired: return "retired";
            }
            return "unknown";
        };

        const auto wait_name = [](ParkReason reason) {
            static constexpr const char* names[] = {"none", "scope exit", "join", "channel send", "channel receive",
                "timer", "guard", "select", "host request", "request wait", "parallel map", "replay"};
            return names[static_cast<unsigned>(reason)];
        };
        std::ostringstream out;
        if (format == TaskDumpFormat::Json) {
            out << "{\"scheduler\":\"parallel\",\"workers\":" << worker_count_ << ",\"tasks\":[";
            for (std::size_t i = 0; i < rows.size(); ++i) {
                if (i != 0) out << ',';
                out << "{\"id\":" << rows[i].id
                    << ",\"parent\":" << rows[i].parent
                    << ",\"state\":\"" << state_name(rows[i].state) << "\""
                    << ",\"function\":" << rows[i].fn
                    << ",\"block\":" << rows[i].blk << '}';
            }
            out << "]}";
        } else {
            out << "tasks (" << rows.size() << ", parallel workers=" << worker_count_ << ")\n";
            for (const auto& r : rows) {
                out << "  task " << r.id << " parent=" << r.parent
                    << " state=" << state_name(r.state)
                    << " wait=" << wait_name(r.park) << " fn=" << r.fn << " block=" << r.blk << "\n";
            }
        }
        return out.str();
    }

    const nvr::Image& image_;
    const Bindings& bindings_;
    std::vector<std::string> arguments_;
    RunLimits limits_;
    ParallelSchedulerConfig config_;
    std::size_t worker_count_ = 1;
    SteadyTaskClock default_clock_;
    TaskClock* clock_ = nullptr;

    SchedulerMetrics* metrics_ = nullptr;
    SchedulerMetrics owned_metrics_;

    WorkStealingPool pool_;
    TaskSlab<ParallelTask> tasks_;
    MutatorRendezvous rendezvous_;
    std::atomic<unsigned> gc_requests_{0};
    BatchedStepBudget step_budget_;
    RegionTracker regions_;

    std::unique_ptr<TierCache> owned_tier_cache_;
    TierCache* tier_cache_ = nullptr;
    bool native_loops_ = false;
    bool loop_programs_ = false;

    ParallelTraceRecorder* recorder_ = nullptr;
    ParallelTraceReplayer* replayer_ = nullptr;

    // Guards scheduler objects, scopes, timers and terminal_event_.
    mutable std::mutex scheduler_mutex_;
    TaskKey root_key_{};
    // Completed handles remain joinable until scope exit, but no longer
    // consume live task capacity. Mutated only under scheduler_mutex_.
    std::uint64_t live_tasks_ = 0;
    std::atomic<std::uint64_t> next_scope_id_{1};
    std::atomic<std::uint64_t> next_lock_id_{1};
    std::atomic<std::uint64_t> next_task_handle_{1};
    std::atomic<std::uint64_t> next_host_sequence_{0};
    std::atomic<std::uint64_t> next_parallel_item_id_{1};
    std::atomic<std::uint64_t> next_region_token_{1};

    std::unordered_map<std::uint64_t, std::unique_ptr<ScopeNode>> scopes_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ChannelState>> channels_;
    std::unordered_map<std::uint64_t, std::shared_ptr<TimerState>> timers_;
    using Deadline = std::pair<std::int64_t, std::uint64_t>;
    std::set<Deadline> scope_deadlines_, timer_deadlines_;
    std::unordered_map<std::uint64_t, std::shared_ptr<GuardState>> guards_;
    std::unordered_map<std::uint64_t, std::shared_ptr<StartedRequestState>> started_requests_;
    std::unordered_map<std::uint64_t, TaskKey> pending_ordinary_host_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ParallelItemState>> parallel_items_;
    std::mutex trace_order_;
    std::unordered_map<std::uint64_t, TaskKey> replay_ready_;

    std::optional<Event> terminal_event_;
    std::atomic<bool> trap_dumped_{false};

    // Work-helping queue for isolated Parallel.map items across idle NVM workers.
    std::mutex parallel_work_mutex_;
    std::deque<std::shared_ptr<ParallelItemState>> parallel_work_queue_;

    // Level 5 Heap & VM global memory state.
    mutable std::mutex heap_mutex_;
    Heap heap_;
    std::uint64_t live_cells_ = 0;
    std::uint64_t peak_cells_ = 0;
    std::uint64_t next_collection_ = 256;
    std::uint64_t live_stack_cells_ = 0;
    std::uint64_t peak_stack_cells_ = 0;
    std::uint64_t collections_ = 0;
    std::uint64_t soft_evictions_ = 0;
    std::vector<std::uint64_t> soft_cells_;
    std::vector<std::uint64_t> static_handles_;
    std::unordered_set<std::uint64_t> released_handles_;
    Heap::TextCounters initial_text_counters_{};

    std::vector<std::uint64_t> const_values_;
    std::vector<std::uint64_t> const_handles_;
    std::uint64_t arg_array_handle_ = 0;
    std::vector<std::uint64_t> globals_;
    std::vector<std::uint8_t> global_initialized_;

    // Per-worker state.
    bool channel_paths_ = false;
    bool serial_commits_ = false;
    std::uint64_t single_steps_ = 0;
    std::vector<WorkerScratch> worker_scratches_;
    std::vector<std::unique_ptr<LocalStepSlice>> step_slices_;

    // Coordinator command queue & tracking.
    // Host callbacks can synchronously invoke another provider on this
    // same thread. Workers leave the rendezvous before waiting here.
    std::recursive_mutex provider_mutex_;
    CoordinatorWakeWork coordinator_wake_;
    std::mutex coord_cmd_mutex_;
    std::condition_variable coord_changed_;
    std::vector<CoordinatorCommand> coord_cmds_;
    std::unordered_map<std::uint64_t, CoordinatorCommand> pending_seq_info_;

    // Counters.
    std::atomic<std::size_t> active_workers_{0};
    std::atomic<std::uint64_t> host_requests_{0};
    std::atomic<std::uint64_t> peak_tasks_{0};
    std::atomic<std::uint64_t> queued_messages_{0};
    std::atomic<std::uint64_t> peak_queued_{0};
    std::atomic<std::size_t> pending_count_{0};
    std::atomic<std::uint64_t> peak_pending_{0};
    std::atomic<std::uint64_t> held_answer_cells_{0};
    std::atomic<std::uint64_t> peak_held_cells_{0};
    std::vector<std::uint64_t> function_steps_;
    std::vector<std::atomic<std::uint64_t>> function_steps_atomics_;

    static inline thread_local std::uint32_t current_worker_idx_ = std::numeric_limits<std::uint32_t>::max();
};

ParallelScheduler::ParallelScheduler(const nvr::Image& image,
                                     const Bindings& bindings,
                                     std::span<const std::string> arguments,
                                     RunLimits limits,
                                     TaskClock* clock)
    : impl_(std::make_unique<Impl>(image, bindings, arguments, limits, clock)) {}

ParallelScheduler::~ParallelScheduler() = default;

RunResult ParallelScheduler::run() {
    return impl_->run();
}

std::string ParallelScheduler::dump_tasks(TaskDumpFormat format) const {
    return impl_->dump_tasks(format);
}

SchedulerMetricsSnapshot ParallelScheduler::metrics_snapshot() const noexcept {
    return impl_->metrics_->snapshot();
}

std::string ParallelScheduler::prometheus_metrics(std::string_view prefix) const {
    return impl_->metrics_->format_prometheus(prefix);
}

void ParallelScheduler::debug_fill_kernel_buffers(std::uint8_t fill, std::size_t bytes) {
    for (auto& scratch : impl_->worker_scratches_) {
        scratch.kernel.buffers.assign(detail::max_kernel_params, std::vector<std::uint8_t>(bytes, fill));
    }
}

RunResult run_parallel(const nvr::Image& image,
                       const Bindings& bindings,
                       std::span<const std::string> arguments,
                       RunLimits limits,
                       TaskClock* clock) {
    ParallelScheduler scheduler(image, bindings, arguments, limits, clock);
    return scheduler.run();
}

} // namespace neura::nvm

#endif // NEURA_WASM_RUNTIME
