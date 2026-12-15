#include "nvm/parallel_scheduler.hpp"

#ifndef NEURA_WASM_RUNTIME

#include "kernels/kernel_binding.hpp"
#include "lift/evaluate.hpp"
#include "lift/lift.hpp"
#include "lift/lowered_block.hpp"
#include "nvm/driver.hpp"
#include "nvm/heap.hpp"
#include "nvm/mutator_rendezvous.hpp"
#include "nvm/parallel_frame_stack.hpp"
#include "nvm/run_support.hpp"
#include "nvm/scalar_text.hpp"
#include "nvm/step_budget.hpp"
#include "nvm/task_region.hpp"
#include "nvm/task_slab.hpp"
#include "nvm/tier1.hpp"
#include "nvm/work_stealing_pool.hpp"
#include "nvr/format.hpp"

#include <algorithm>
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

constexpr std::uint64_t kTaskRecordHeapCells = 8;
constexpr std::uint64_t kScopeRecordHeapCells = 4;
constexpr std::uint64_t kChannelRecordHeapCells = 8;
constexpr std::uint64_t kTimerRecordHeapCells = 4;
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
        bool has_take_value = false;
        std::uint64_t take_value = 0;
        std::uint32_t take_type = 0;
        std::unordered_set<std::uint64_t> owned_scopes;
        std::unordered_set<std::uint64_t> held_guards;
        std::unordered_set<std::uint64_t> children_canonical; // live direct children by TaskKey encoded or map below
        std::unordered_map<std::uint64_t, TaskKey> child_handles; // canonical/handle -> TaskKey
        std::unordered_set<std::uint64_t> started_requests;
        std::unordered_set<std::uint64_t> parallel_items;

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
        bool cancel_requested = false;
        bool replay_host_submitted = false;

        // Completion / Join synchronization:
        bool finished = false;
        bool faulted = false;
        Trap trap{};
        std::uint64_t return_value = 0;
        std::uint32_t return_type = 0;
        bool join_claimed = false;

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
        bool closed = false;
    };

    struct Waiter {
        TaskKey task;
        std::uint64_t park_epoch = 0;
        std::uint64_t select_gen = 0;
        std::uint32_t select_arm = nvr::absent;
        std::uint64_t send_value = 0;
    };

    struct ChannelState {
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

    struct ParallelItemState {
        std::uint64_t id = 0;
        std::uint32_t function = 0;
        std::uint64_t argument = 0;
        std::uint32_t arg_type = 0;
        std::uint32_t result_type = 0;
        std::int64_t step_limit = 0;
        std::int64_t heap_limit = 0;
        TaskKey parent{};
        std::atomic<bool> claimed{false};
        std::mutex mutex;
        bool finished = false;
        bool trapped = false;
        bool clamped_step_hit = false;
        bool clamped_heap_hit = false;
        Trap trap{};
        std::uint64_t result = 0;
        std::vector<TaskKey> waiters;
        std::vector<std::uint64_t> waiter_epochs;
    };

    struct WorkerScratch {
        std::vector<std::int64_t> wires;
        std::vector<std::uint64_t> inputs;
        std::vector<std::uint64_t> outputs;
        std::vector<std::uint64_t> registers;
        std::vector<std::uint64_t> temp_roots;
        std::uint64_t rng_state = 0;
        std::uint32_t local_pop_streak = 0;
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
          step_budget_(limits.max_steps, config_.worker_step_quantum),
          regions_(metrics_),
          recorder_(limits.parallel_trace_recorder),
          replayer_(limits.parallel_trace_replayer) {
        if (metrics_ == &owned_metrics_) {
            owned_metrics_ptr_.reset();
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

        worker_scratches_.resize(worker_count_);
        for (std::size_t i = 0; i < worker_count_; ++i) {
            worker_scratches_[i].rng_state =
                (config_.trace_seed != 0 ? config_.trace_seed : 0x517CC1B727220A95ULL) ^
                (static_cast<std::uint64_t>(i + 1) * 0x9E3779B97F4A7C15ULL);
        }

        if (config_.enable_tier1 && limits_.tier >= 1) {
            if (limits_.tier_cache) {
                tier_cache_ = limits_.tier_cache;
            } else {
                owned_tier_cache_ = std::make_unique<TierCache>(image_);
                tier_cache_ = owned_tier_cache_.get();
            }
        }

        if (limits_.profile) {
            function_steps_.resize(image_.functions.size(), 0);
        }
        next_collection_ = std::max<std::uint64_t>(
            config_.gc_min_trigger_cells,
            limits_.max_heap_cells > 0 ? std::min<std::uint64_t>(256, limits_.max_heap_cells) : 256);

        initialize_globals_and_constants();
        initialize_root_task();
    }

    ~Impl() {
        stop_all();
    }

    static std::uint32_t thread_worker_index() noexcept {
        return current_worker_idx_;
    }

    void initialize_globals_and_constants() {
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        const_values_.resize(image_.constants.size(), 0);
        for (std::size_t i = 0; i < image_.constants.size(); ++i) {
            const auto& c = image_.constants[i];
            const auto& t = image_.types[c.type];
            if (t.kind == nvr::TypeKind::Text) {
                std::string_view sv(reinterpret_cast<const char*>(c.payload.data()), c.payload.size());
                const std::uint64_t h = heap_.create_text(EntryKind::Text, c.type, sv);
                const_values_[i] = h;
                const_handles_.push_back(h);
                regions_.register_shared(h);
                regions_.mark_external_ref(h, true);
                add_heap_cells_locked(heap_.cells(heap_.find(h)));
            } else if (t.kind == nvr::TypeKind::Bytes) {
                std::string_view sv(reinterpret_cast<const char*>(c.payload.data()), c.payload.size());
                const std::uint64_t h = heap_.create_text(EntryKind::Bytes, c.type, sv);
                const_values_[i] = h;
                const_handles_.push_back(h);
                regions_.register_shared(h);
                regions_.mark_external_ref(h, true);
                add_heap_cells_locked(heap_.cells(heap_.find(h)));
            } else if (nvr::is_static_object_constant(t, c)) {
                const auto& layout = image_.layouts[t.reference];
                const std::uint64_t h = heap_.create_object(t.reference, layout.fields.size());
                const_values_[i] = h;
                const_handles_.push_back(h);
                regions_.register_shared(h);
                regions_.mark_external_ref(h, true);
                add_heap_cells_locked(heap_.cells(heap_.find(h)));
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
            const std::uint64_t th = heap_.create_text(EntryKind::Text, text_type, arg);
            regions_.register_shared(th);
            add_heap_cells_locked(heap_.cells(heap_.find(th)));
            arg_handles.push_back(th);
        }
        arg_array_handle_ = heap_.create_collection(
            EntryKind::Array, arg_arr_type, ElementWidth::W8, arg_handles);
        regions_.register_shared(arg_array_handle_);
        add_heap_cells_locked(heap_.cells(heap_.find(arg_array_handle_)));

        if (limits_.max_heap_cells > 0 && live_cells_ > limits_.max_heap_cells) {
            raise_fault(TrapKind::HeapLimit, "heap limit exceeded initializing arguments");
        }
        initial_text_counters_ = heap_.text_counters();
    }

    void initialize_root_task() {
        // Root scope id 1? Wait: NVR images explicitly enter/exit scopes via ScopeEnter/ScopeExit;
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
            0, nvr::absent, {}, entry_fn.max_steps);
        (*pin)->frame_stack.write_slot(0, arg_array_handle_);
        (*pin)->state = Lifecycle::Runnable;
        metrics_->inc_tasks_spawned();
        metrics_->add_live_tasks(1);
        peak_tasks_ = 1;
        metrics_->set_live_tasks(1);
        pin->reset();
        pool_.push_global(root_key_);
    }

    void add_heap_cells_locked(std::uint64_t delta) noexcept {
        live_cells_ += delta;
        peak_cells_ = std::max(peak_cells_, live_cells_);
    }

    void sub_heap_cells_locked(std::uint64_t delta) noexcept {
        live_cells_ = (delta <= live_cells_) ? (live_cells_ - delta) : 0;
    }

    std::uint64_t read_value_from_frame(const ParallelFrameStack& fs, const nvr::Value& val) const {
        switch (val.kind) {
        case nvr::ValueKind::Constant:
            return const_values_.at(val.index);
        case nvr::ValueKind::Slot:
            if (!fs.is_initialized(val.index)) {
                raise_fault(TrapKind::UninitializedSlot,
                            "uninitialized slot " + std::to_string(val.index), 0,
                            fs.current().function, fs.current().current_block);
            }
            return fs.read_slot(val.index);
        case nvr::ValueKind::Lanes:
            return 0;
        }
        return 0;
    }

    std::uint64_t read_value_or_lanes(const ParallelFrameStack& fs,
                                      const nvr::Value& val,
                                      std::span<const std::int64_t> outputs) const {
        if (val.kind == nvr::ValueKind::Lanes) {
            const auto& t = image_.types[val.type];
            std::uint64_t bits = 0;
            const unsigned lanes = nvr::lane_count(t);
            for (unsigned i = 0; i < lanes; ++i) {
                const std::int64_t lane = outputs[val.index + i];
                if (lane != 0 && lane != 1) {
                    raise_fault(TrapKind::NonBinaryLane, "graph output lane is not binary", 0,
                                fs.current().function, fs.current().current_block);
                }
                bits |= (static_cast<std::uint64_t>(lane) & 1ULL) << i;
            }
            return bits & type_mask(t);
        }
        return read_value_from_frame(fs, val);
    }

    // Materializes block graph inputs as lane bits and raw slot encodings for Tier 1.
    void materialize_block_inputs(const nvr::Block& block,
                                  const ParallelFrameStack& fs,
                                  std::vector<std::int64_t>& wire_inputs,
                                  std::vector<std::uint64_t>& raw_inputs) const {
        const auto& graph = image_.graphs[block.graph];
        wire_inputs.resize(graph.input_lanes);
        raw_inputs.resize(block.inputs.size());
        std::size_t lane_pos = 0;
        for (std::size_t i = 0; i < block.inputs.size(); ++i) {
            const auto& v = block.inputs[i];
            const std::uint64_t raw = read_value_from_frame(fs, v);
            raw_inputs[i] = raw;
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
                                 std::vector<std::int64_t>& lane_outputs_out) {
        WorkerScratch& scratch = worker_scratches_[worker_id];
        const auto& frame = task.frame_stack.current();
        const auto& graph = image_.graphs[block.graph];

        std::vector<std::int64_t> wire_inputs;
        materialize_block_inputs(block, task.frame_stack, wire_inputs, scratch.inputs);

        if (tier_cache_) {
            const std::uint64_t runs = tier_cache_->count(frame.function, frame.current_block);
            auto resolution = tier_cache_->lookup(frame.function, frame.current_block);
            if (!resolution.block && !resolution.settled &&
                runs >= tier_cache_->threshold(frame.function, frame.current_block)) {
                resolution = tier_cache_->resolve(frame.function, frame.current_block, runs);
            }
            if (resolution.block) {
                const lift::LoweredBlock& lb = *resolution.block;
                scratch.outputs.resize(lb.outputs.size());
                scratch.registers.resize(lb.input_widths.size() + lb.code.size() + 4);
                if (auto selected = lift::execute(lb, scratch.inputs, scratch.outputs, scratch.registers)) {
                    lane_outputs_out.assign(lb.output_lanes, 0);
                    lift::write_lanes(lb, *selected, scratch.outputs, lane_outputs_out);
                    return *selected;
                }
            }
        }

        // Tier 0 reference graph evaluator on worker-local scratch.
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

    void apply_assignments(ParallelFrameStack& fs,
                           const std::vector<nvr::Assignment>& assignments,
                           std::span<const std::int64_t> outputs) const {
        if (assignments.empty()) return;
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
            t.frame_stack.visit_reference_roots(image_, mark_handle);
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

        // Channels & Guards & ParallelItems: read snapshot of open containers under scheduler_mutex_.
        // Note: mutators are ALL stopped at safepoint right now so no concurrent container modifications occur,
        // and we lock Level 2 ONLY? Wait: STW safepoint holds heap_mutex_! NEVER acquire Level 2 under Level 5!
        // Instead, read open containers BEFORE taking heap_mutex_ OR store active container raw lists atomically/in worklist!
        // Even cleaner: collect channel/guard/parallel roots BEFORE locking heap_mutex_ or use dedicated root snapshot!
        for (std::uint64_t h : safepoint_container_roots_) {
            mark_handle(h);
        }

        // Graph trace from marked handles.
        while (!work.empty()) {
            const auto [h, ref] = work.back();
            work.pop_back();

            // If a storage handle alias points to primary object storage, mark members too.
            if (heap_.is_storage_handle(h)) {
                // Heap handles marking internal storage references when mark(handle, ref) returns true,
                // wait: trace fields/elements cleanly.
            }
            if (heap_.leaf(ref)) continue;

            const auto kind = heap_.kind(ref);
            if (kind == EntryKind::Object) {
                const std::uint32_t lid = heap_.type(ref);
                if (lid < image_.layouts.size()) {
                    const auto ftypes = RegionTracker::collect_layout_fields(image_, lid);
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
    }

    void snapshot_container_roots_before_gc() {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        safepoint_container_roots_.clear();
        for (const auto& [cid, ch] : channels_) {
            (void)cid;
            std::lock_guard<std::mutex> clock(ch->mutex);
            if (nvr::is_reference(image_.types[ch->elem_type].kind)) {
                for (std::uint64_t val : ch->buffer) safepoint_container_roots_.push_back(val);
                for (const auto& sw : ch->send_waiters) safepoint_container_roots_.push_back(sw.send_value);
            }
        }
        for (const auto& [gid, g] : guards_) {
            (void)gid;
            std::lock_guard<std::mutex> glock(g->mutex);
            if (g->value_type < image_.types.size() &&
                nvr::is_reference(image_.types[g->value_type].kind)) {
                safepoint_container_roots_.push_back(g->value);
            }
        }
        for (const auto& [pid, pi] : parallel_items_) {
            (void)pid;
            std::lock_guard<std::mutex> plock(pi->mutex);
            if (nvr::is_reference(image_.types[pi->arg_type].kind)) {
                safepoint_container_roots_.push_back(pi->argument);
            }
            if (pi->finished && !pi->trapped &&
                nvr::is_reference(image_.types[pi->result_type].kind)) {
                safepoint_container_roots_.push_back(pi->result);
            }
        }
    }

    // Updated STW collection entrypoint obeying Level 1 -> Level 2 -> Level 3 -> Level 5!
    void trigger_gc_safepoint(std::size_t worker_id, std::uint64_t min_needed_cells) {
        const auto start_tp = std::chrono::steady_clock::now();
        rendezvous_.leave(worker_id);

        if (auto epoch = rendezvous_.request()) {
            if (auto collection = rendezvous_.acquire(*epoch)) {
                // World is paused! Gather Level 2/3 container roots BEFORE Level 5 heap_mutex_.
                snapshot_container_roots_before_gc();
                std::lock_guard<std::mutex> hlock(heap_mutex_);
                const std::uint64_t before_cells = live_cells_;
                const auto mark_and_sweep = [&]() {
                    mark_all_roots_locked();
                    std::uint64_t freed_cells = 0;
                    heap_.sweep([&](std::uint64_t handle, std::uint64_t cells) {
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

                safepoint_container_roots_.clear();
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
    void execute_state_op(std::size_t worker_id, ParallelTask& task,
                          const nvr::Exit& exit, std::span<const std::int64_t> outputs) {
        WorkerScratch& scratch = worker_scratches_[worker_id];
        ScopedTempRoots temp_guard(scratch);

        std::vector<std::uint64_t> args;
        args.reserve(exit.arguments.size());
        for (const auto& a : exit.arguments) {
            const std::uint64_t val = read_value_or_lanes(task.frame_stack, a, outputs);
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
            const auto ftypes = RegionTracker::collect_layout_fields(image_, lid);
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
            store_result(heap_.length(ref));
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
        case nvr::StateOp::AppendElement: {
            const std::uint64_t add_words = args.size() - 1;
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
                for (std::size_t i = 1; i < args.size(); ++i) {
                    if (nvr::is_reference(image_.types[(*words)[i - 1]].kind)) {
                        regions_.publish_if_container_shared(image_, heap_, args[0], args[i]);
                    }
                }
                heap_.append_words(ref, std::span<const std::uint64_t>(args.data() + 1, add_words));
            } else {
                if (nvr::is_reference(image_.types[image_.types[tid].reference].kind)) {
                    regions_.publish_if_container_shared(image_, heap_, args[0], args[1]);
                }
                heap_.append(ref, args[1]);
            }
            heap_.advance_version(ref);
            break;
        }
        case nvr::StateOp::AppendRun: {
            execute_append_run(worker_id, task, exit, args);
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
            heap_.advance_version(ref);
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

    void move_to_region(ParallelTask& task, std::uint64_t entry_h, std::uint64_t dest_tok, bool) {
        if (entry_h == 0) return;
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        const auto ref = resolve_object_ref_locked(entry_h, "move-to-region");
        if (!heap_.in_region(ref)) {
            raise_fault(TrapKind::InvalidRegion, "move-to-region on non-region entry");
        }
        if (dest_tok != nvr::static_region_token) {
            auto* dest = find_open_region(task, dest_tok);
            if (!dest) {
                raise_fault(TrapKind::InvalidRegion, "move-to-region destination not open in task");
            }
            dest->handles.push_back(entry_h);
        } else {
            static_handles_.push_back(entry_h);
        }
    }

    void execute_append_run(std::size_t worker_id, ParallelTask& task,
                            const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const auto kind = static_cast<nvr::AppendRunKind>(exit.immediate);
        const std::int32_t start_idx = static_cast<std::int32_t>(static_cast<std::uint32_t>(args[1]));
        const std::int32_t end_idx = static_cast<std::int32_t>(static_cast<std::uint32_t>(args[2]));
        if (start_idx >= end_idx) {
            task.frame_stack.write_slot(exit.result_slot, static_cast<std::uint32_t>(start_idx));
            return;
        }
        const std::uint64_t iterations = static_cast<std::uint64_t>(end_idx - start_idx);
        const std::uint64_t step_per_iter = kind == nvr::AppendRunKind::Repeat ? 3
            : kind == nvr::AppendRunKind::TextFieldRange ? 5
            : kind == nvr::AppendRunKind::TextQuadRange ? 10 : 4;
        const std::uint64_t extra_steps = (iterations > 0 ? iterations - 1 : 0) * step_per_iter;
        for (std::uint64_t s = 0; s < extra_steps; ++s) {
            if (!consume_step_for_task(worker_id, task)) {
                raise_fault(TrapKind::StepLimit, "step limit exceeded in append-run");
            }
        }

        const std::uint64_t add_words = kind == nvr::AppendRunKind::Repeat
            ? iterations * (args.size() - 3)
            : iterations;
        bool in_reg = false;
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            in_reg = heap_.in_region(resolve_object_ref_locked(args[0], "append-run"));
        }
        if (!in_reg) {
            charge_meta_heap_cells_checked(worker_id, add_words, "append-run");
        } else {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (limits_.max_stack_cells > 0 && live_stack_cells_ + add_words > limits_.max_stack_cells) {
                raise_fault(TrapKind::StackLimit, "stack cell limit exceeded in append-run");
            }
            live_stack_cells_ += add_words;
            peak_stack_cells_ = std::max(peak_stack_cells_, live_stack_cells_);
        }

        std::lock_guard<std::mutex> hlock(heap_mutex_);
        const auto dst = resolve_object_ref_locked(args[0], "append-run");
        if (kind == nvr::AppendRunKind::Repeat) {
            std::span<const std::uint64_t> words(args.data() + 3, args.size() - 3);
            const auto tid = heap_.type(dst);
            if (const auto* comp = nvr::collection_components(image_, tid)) {
                for (std::size_t i = 0; i < comp->size(); ++i) {
                    if (nvr::is_reference(image_.types[(*comp)[i]].kind)) {
                        regions_.publish_if_container_shared(image_, heap_, args[0], words[i]);
                    }
                }
            } else if (nvr::is_reference(image_.types[image_.types[tid].reference].kind)) {
                regions_.publish_if_container_shared(image_, heap_, args[0], words[0]);
            }
            heap_.append_repeated(dst, words, iterations);
        } else {
            const auto src = resolve_object_ref_locked(args[4], "append-run source");
            heap_.append_byte_run(dst, src, static_cast<std::size_t>(start_idx),
                                  static_cast<std::uint8_t>(args[3] & 0xFFU), iterations);
        }
        heap_.advance_version(dst);
        task.frame_stack.write_slot(exit.result_slot, static_cast<std::uint32_t>(end_idx - 1));
    }

    void execute_kernel_op(std::size_t worker_id, ParallelTask& task,
                           const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const auto& kentry = image_.kernels.at(exit.immediate);
        const auto* kinfo = kernels::find_kernel(kentry.name, kentry.abi_version);
        if (!kinfo || !kinfo->thunk) {
            raise_fault(TrapKind::Program, "missing kernel " + kentry.name,
                        static_cast<std::uint32_t>(nvr::TrapReason::InvalidDispatch));
        }

        // Snapshot kernel view/text/bytes/state inputs into worker-local C++ buffers under Level 5.
        struct BufferArg {
            std::vector<std::uint8_t> bytes;
            std::uint64_t handle = 0;
            neura_text text_hdr{};
            neura_bytes bytes_hdr{};
            neura_view_u8 view_hdr{};
            neura_mut_u8 mut_hdr{};
            neura_state state_hdr{};
            neura_out_text out_text{};
            neura_out_bytes out_bytes{};
            std::uint64_t scalar_val = 0;
            bool write_back = false;
            bool is_out = false;
        };
        std::vector<BufferArg> bufs(args.size());
        std::vector<void*> arg_ptrs(args.size(), nullptr);
        std::vector<std::uint64_t> formula_args(args.size(), 0);

        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto kind = kinfo->params[i];
                switch (kind) {
                case kernels::Kind::Text: {
                    const auto ref = resolve_object_ref_locked(args[i], "kernel-text");
                    const auto sv = heap_.text(ref);
                    bufs[i].bytes.assign(sv.begin(), sv.end());
                    bufs[i].text_hdr = {reinterpret_cast<const uint8_t*>(bufs[i].bytes.data()), bufs[i].bytes.size()};
                    arg_ptrs[i] = &bufs[i].text_hdr;
                    formula_args[i] = sv.size();
                    break;
                }
                case kernels::Kind::Bytes: {
                    const auto ref = resolve_object_ref_locked(args[i], "kernel-bytes");
                    const std::size_t len = heap_.length(ref);
                    bufs[i].bytes.resize(len);
                    heap_.copy_out(ref, bufs[i].bytes.data(), ElementWidth::W1);
                    bufs[i].bytes_hdr = {bufs[i].bytes.data(), bufs[i].bytes.size()};
                    arg_ptrs[i] = &bufs[i].bytes_hdr;
                    formula_args[i] = len;
                    break;
                }
                case kernels::Kind::ViewI8: case kernels::Kind::ViewU8:
                case kernels::Kind::ViewI16: case kernels::Kind::ViewU16:
                case kernels::Kind::ViewI32: case kernels::Kind::ViewU32:
                case kernels::Kind::ViewI64: case kernels::Kind::ViewU64:
                case kernels::Kind::ViewF32: case kernels::Kind::ViewF64: {
                    const auto ref = resolve_object_ref_locked(args[i], "kernel-view");
                    const std::size_t len = heap_.length(ref);
                    const auto w = heap_width(image_, image_.types[heap_.type(ref)].reference);
                    const std::size_t esz = static_cast<std::size_t>(w);
                    bufs[i].bytes.resize(len * esz);
                    heap_.copy_out(ref, bufs[i].bytes.data(), w);
                    bufs[i].view_hdr = {bufs[i].bytes.data(), len};
                    arg_ptrs[i] = &bufs[i].view_hdr;
                    formula_args[i] = len;
                    break;
                }
                case kernels::Kind::MutI8: case kernels::Kind::MutU8:
                case kernels::Kind::MutI16: case kernels::Kind::MutU16:
                case kernels::Kind::MutI32: case kernels::Kind::MutU32:
                case kernels::Kind::MutI64: case kernels::Kind::MutU64:
                case kernels::Kind::MutF32: case kernels::Kind::MutF64: {
                    const auto ref = resolve_object_ref_locked(args[i], "kernel-mut");
                    const std::size_t len = heap_.length(ref);
                    const auto w = heap_width(image_, image_.types[heap_.type(ref)].reference);
                    const std::size_t esz = static_cast<std::size_t>(w);
                    bufs[i].bytes.resize(len * esz);
                    heap_.copy_out(ref, bufs[i].bytes.data(), w);
                    bufs[i].handle = args[i];
                    bufs[i].write_back = true;
                    bufs[i].mut_hdr = {bufs[i].bytes.data(), len};
                    arg_ptrs[i] = &bufs[i].mut_hdr;
                    formula_args[i] = len;
                    break;
                }
                default:
                    bufs[i].scalar_val = args[i];
                    formula_args[i] = args[i];
                    arg_ptrs[i] = &bufs[i].scalar_val;
                    break;
                }
            }
        }

        // Charge kernel step cost before executing.
        const std::uint64_t kcost = kernels::evaluate(kinfo->cost, formula_args.data());
        for (std::uint64_t s = 0; s < kcost; ++s) {
            if (!consume_step_for_task(worker_id, task)) {
                raise_fault(TrapKind::StepLimit, "step limit exceeded in kernel");
            }
        }

        std::uint64_t scalar_result = 0;
        neura_status status_result = NEURA_OK;
        void* res_ptr = (kinfo->result == kernels::Kind::Status) ? static_cast<void*>(&status_result)
                                                                 : static_cast<void*>(&scalar_result);

        // Execute kernel unlocked outside STW MutatorRendezvous so compute kernels never stall GC.
        rendezvous_.leave(worker_id);
        try {
            kinfo->thunk(arg_ptrs.data(), res_ptr);
        } catch (...) {
            rendezvous_.enter(worker_id);
            throw;
        }
        rendezvous_.enter(worker_id);

        if (kinfo->result == kernels::Kind::Status && status_result != NEURA_OK) {
            raise_fault(TrapKind::Program, "kernel returned error status",
                        static_cast<std::uint32_t>(status_result));
        }

        // Copy mutable outputs back under heap_mutex_.
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            for (const auto& b : bufs) {
                if (b.write_back && b.handle != 0) {
                    const auto ref = resolve_object_ref_locked(b.handle, "kernel-writeback");
                    const auto w = heap_width(image_, image_.types[heap_.type(ref)].reference);
                    const std::size_t len = heap_.length(ref);
                    heap_.copy_in(ref, b.bytes.data(), len, w);
                }
            }
        }
        if (exit.result_slot != nvr::absent) {
            task.frame_stack.write_slot(exit.result_slot, scalar_result);
        }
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
        coordinator_wake_.notify();
    }

    // Two-phase wakeup helper: updates state under `t.mutex`, pushes to pool on transition.
    bool wake_task(ParallelTask& t, std::uint64_t expected_epoch,
                   std::uint32_t outcome,
                   std::optional<std::pair<std::uint64_t, std::uint32_t>> take_val = std::nullopt,
                   std::optional<std::uint64_t> select_arm = std::nullopt) {
        bool push_to_pool = false;
        TaskKey key = t.key;
        {
            std::lock_guard<std::mutex> tlock(t.mutex);
            if (t.state != Lifecycle::Parking && t.state != Lifecycle::Parked) {
                return false;
            }
            if (t.park_epoch != expected_epoch) {
                return false;
            }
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
            if (wid < worker_count_) pool_.push_local(wid, key, true);
            else pool_.push_global(key);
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
            if (recorder_) {
                recorder_->record(ParallelTraceEvent{
                    0, ParallelEventKind::TaskWake, task.logical_id.canonical, 0,
                    task.chosen_select_arm, static_cast<std::int64_t>(task.wake_outcome), 0,
                    thread_worker_index(), {}});
            }
            return false;
        }
        task.state = Lifecycle::Parked;
        task.park_reason = reason;
        task.resume_block = resume_block;
        task.result_slot = result_slot;
        metrics_->add_parked_tasks(1);
        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
                0, ParallelEventKind::TaskPark, task.logical_id.canonical, 0,
                static_cast<std::uint64_t>(reason), resume_block, 0,
                thread_worker_index(), {}});
        }
        return true;
    }

    // Validates replay determinism gate.
    // Returns true if ready to proceed (matched event returned in `matched_out`).
    // Returns false if parked on ReplayOrder (`task` is ready to stop running on this worker).
    // Throws InternalFault(ProgramFailure / InvalidTaskOperation) on replay divergence.
    bool gate_replay(ParallelTask& task,
                     ParallelEventKind expected_kind,
                     std::optional<std::uint64_t> expected_obj,
                     std::uint32_t current_block,
                     ParallelTraceEvent& matched_out) {
        if (!replayer_) return true;

        auto res = replayer_->try_consume_committed(expected_kind, task.logical_id.canonical, expected_obj);
        if (res.outcome == ParallelTraceReplayer::GateOutcome::Matched) {
            matched_out = std::move(res.event);
            wake_replay_waiters();
            return true;
        }
        if (res.outcome == ParallelTraceReplayer::GateOutcome::Diverged) {
            raise_fault(TrapKind::InvalidTaskOperation, res.diagnostic.message);
        }

        // WaitTurn: park cleanly in replay_waiters_ so even 1-worker replay runs other tasks!
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            // Re-check inside scheduler_mutex_ to avoid missing cursor progress before parking.
            res = replayer_->try_consume_committed(expected_kind, task.logical_id.canonical, expected_obj);
            if (res.outcome == ParallelTraceReplayer::GateOutcome::Matched) {
                matched_out = std::move(res.event);
                wake_replay_waiters_locked();
                return true;
            }
            if (res.outcome == ParallelTraceReplayer::GateOutcome::Diverged) {
                raise_fault(TrapKind::InvalidTaskOperation, res.diagnostic.message);
            }

            std::lock_guard<std::mutex> tlock(task.mutex);
            task.state = Lifecycle::Parked;
            task.park_reason = ParkReason::ReplayOrder;
            task.resume_block = current_block;
            task.result_slot = nvr::absent;
            metrics_->add_parked_tasks(1);
            replay_waiters_.push_back(task.key);
        }
        return false;
    }

    void wake_replay_waiters_locked() {
        while (!replay_waiters_.empty()) {
            const TaskKey wk = replay_waiters_.back();
            replay_waiters_.pop_back();
            if (auto pin = tasks_.pin(wk)) {
                bool push = false;
                {
                    std::lock_guard<std::mutex> tlock(pin->mutex);
                    if (pin->state == Lifecycle::Parked &&
                        pin->park_reason == ParkReason::ReplayOrder) {
                        pin->state = Lifecycle::Runnable;
                        pin->park_reason = ParkReason::None;
                        metrics_->add_parked_tasks(-1);
                        push = true;
                    }
                }
                if (push) {
                    pool_.push_global(wk);
                }
            }
        }
    }

    void wake_replay_waiters() {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        wake_replay_waiters_locked();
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
            const auto ftypes = RegionTracker::collect_layout_fields(image_, lid);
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

    std::shared_ptr<GuardState> find_guard(std::uint64_t h) {
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        auto it = guards_.find(h);
        return it == guards_.end() ? nullptr : it->second;
    }

    std::uint64_t innermost_scope(const ParallelTask& task) const noexcept {
        return !task.scope_stack.empty() ? task.scope_stack.back() : task.spawned_in_scope;
    }

    bool consume_step_for_task(std::size_t worker_id, ParallelTask& task) {
        if (!step_slices_[worker_id]->consume_one()) {
            return false;
        }
        if (!task.frame_stack.charge_step_ceilings()) {
            raise_fault(TrapKind::FrameLimit, "frame max_steps limit exceeded");
        }
        if (std::uint64_t sid = innermost_scope(task); sid != 0) {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            while (sid != 0) {
                auto it = scopes_.find(sid);
                if (it == scopes_.end()) break;
                if (it->second->step_limit > 0) {
                    const std::uint64_t used = it->second->steps_used.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (used > it->second->step_limit) {
                        raise_fault(TrapKind::StepLimit, "scope step limit exceeded");
                    }
                }
                sid = it->second->parent_id;
            }
        }
        if (limits_.profile && task.frame_stack.current().function < function_steps_.size()) {
            function_steps_atomics_[task.frame_stack.current().function].fetch_add(1, std::memory_order_relaxed);
        }
        metrics_->worker(worker_id).steps_executed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void publish_value_if_ref(std::uint64_t val, std::uint32_t type_id) {
        if (val != 0 && type_id < image_.types.size() && nvr::is_reference(image_.types[type_id].kind)) {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            regions_.publish_graph(image_, heap_, val);
        }
    }

    bool task_context_cancelled_locked(const ParallelTask& task) const {
        if (task.cancel_requested) return true;
        std::uint64_t sid = innermost_scope(task);
        while (sid != 0) {
            auto sit = scopes_.find(sid);
            if (sit == scopes_.end()) break;
            if (sit->second->cancelled.load(std::memory_order_acquire)) return true;
            sid = sit->second->parent_id;
        }
        return false;
    }

    bool task_context_cancelled(const ParallelTask& task) const {
        if (task.cancel_requested) return true;
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        return task_context_cancelled_locked(task);
    }

    std::int64_t task_effective_deadline(const ParallelTask& task) const {
        std::int64_t d = nvr::no_deadline;
        std::lock_guard<std::mutex> slock(scheduler_mutex_);
        std::uint64_t sid = innermost_scope(task);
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
            sc.cancelled.store(true, std::memory_order_release);
            for (std::uint64_t child_sid : sc.child_scopes) sq.push_back(child_sid);
            for (const TaskKey& tk : sc.live_child_tasks) tasks_to_wake.push_back(tk);
            if (sc.owner.valid()) tasks_to_wake.push_back(sc.owner);
        }

        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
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
                    pin->cancel_requested = true;
                    for (std::uint64_t rseq : pin->started_requests) {
                        reqs_to_cancel.push_back(rseq);
                    }
                    if (pin->state == Lifecycle::Parked || pin->state == Lifecycle::Parking) {
                        if (pin->park_reason == ParkReason::ChannelSend ||
                            pin->park_reason == ParkReason::ChannelReceive ||
                            pin->park_reason == ParkReason::Timer) {
                            cancel_parked = true;
                            epoch = pin->park_epoch;
                        } else if (pin->park_reason == ParkReason::Select) {
                            for (std::size_t idx = 0; idx < pin->parked_select_arms.size(); ++idx) {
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
                              const nvr::Exit& exit, std::span<const std::int64_t> outputs) {
        using Op = nvr::SchedulerOp;
        const auto op = exit.scheduler;
        const std::uint32_t cur_block = task.frame_stack.current().current_block;

        std::vector<std::uint64_t> args;
        args.reserve(exit.arguments.size());
        for (const auto& a : exit.arguments) {
            args.push_back(read_value_or_lanes(task.frame_stack, a, outputs));
        }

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
                        node->deadline.store(pit->second->deadline.load(std::memory_order_acquire));
                        pit->second->child_scopes.push_back(sid);
                    }
                }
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
                // Must wait for structured children spawned in this scope to finish before closing scope!
                std::lock_guard<std::mutex> tlock(task.mutex);
                task.state = Lifecycle::Parking;
                ++task.park_epoch;
                task.woken_early = false;
                sit->second->waiting_owner_exit = task.key;
                sit->second->waiting_exit_epoch = task.park_epoch;
                slock.unlock();
                if (finalize_park_or_resume(task, ParkReason::ScopeExit, cur_block, nvr::absent)) {
                    return false;
                }
                return true; // Retry ScopeExit cleanly upon wakeup.
            }
            if (sit != scopes_.end()) {
                sit->second->closed = true;
            }
            slock.unlock();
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
                    it->second->deadline.store(deadline, std::memory_order_release);
                    if (clock_->now() >= deadline) {
                        cancel_scope_tree_locked(sid, task.logical_id.canonical);
                    }
                }
            }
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
            charge_meta_heap_cells_checked(worker_id, kTaskRecordHeapCells, "task");

            const auto& callee = image_.functions[exit.target];
            const std::uint32_t ordinal = task.next_spawn_ordinal++;
            const LogicalTaskId child_lid = LogicalTaskId::derive_child(task.logical_id, ordinal);

            ParallelTraceEvent matched{};
            if (replayer_ && !gate_replay(task, ParallelEventKind::TaskSpawn, child_lid.canonical,
                                          cur_block, matched)) {
                return false;
            }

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

            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (tasks_.live_count() >= limits_.max_tasks) {
                    raise_fault(TrapKind::TaskLimit, "task limit exceeded");
                }
            }

            const std::uint64_t active_scope = task.scope_stack.back();
            auto cpin = tasks_.allocate(TaskKey{}, child_lid, exit.target, active_scope);
            if (!cpin) {
                raise_fault(TrapKind::TaskLimit, "task slab exhausted");
            }
            const TaskKey ckey = cpin->key();
            (*cpin)->key = ckey;
            (*cpin)->budget_lease = std::move(child_lease);
            if ((*cpin)->budget_lease) (*cpin)->budget_lease->commit();
            (*cpin)->frame_stack.push_frame(
                exit.target, 0,
                static_cast<std::uint32_t>(callee.frame_types.size()),
                0, nvr::absent, {}, callee.max_steps);
            for (std::size_t i = 0; i < args.size(); ++i) {
                (*cpin)->frame_stack.write_slot(static_cast<std::uint32_t>(i), args[i]);
            }
            (*cpin)->state = Lifecycle::Runnable;
            const std::uint64_t child_handle = next_task_handle_.fetch_add(1, std::memory_order_relaxed);
            task.child_handles[child_handle] = ckey;

            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                if (auto sit = scopes_.find(active_scope); sit != scopes_.end()) {
                    sit->second->live_child_tasks.push_back(ckey);
                }
            }

            metrics_->inc_tasks_spawned();
            const std::size_t cur_live = tasks_.live_count();
            metrics_->set_live_tasks(cur_live);
            std::uint64_t expected_peak = peak_tasks_.load(std::memory_order_relaxed);
            while (cur_live > expected_peak &&
                   !peak_tasks_.compare_exchange_weak(expected_peak, cur_live, std::memory_order_relaxed)) {}

            if (recorder_) {
                recorder_->record(ParallelTraceEvent{
                    0, ParallelEventKind::TaskSpawn, task.logical_id.canonical,
                    child_lid.canonical, child_lid.canonical,
                    static_cast<std::int64_t>(ordinal), exit.target,
                    static_cast<std::uint32_t>(worker_id), {}});
            }

            cpin->reset();
            pool_.push_local(worker_id, ckey, true);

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
            task.child_handles.erase(it);
            tasks_.retire(ckey);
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
            auto ch = find_channel(args[0]);
            if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "channel send on non-channel");
            if (!assignable_type(image_, exit.arguments[1].type, ch->elem_type)) {
                raise_fault(TrapKind::InvalidTaskOperation, "channel element type mismatch");
            }
            verify_transferable_value(args[1], exit.arguments[1].type);
            publish_value_if_ref(args[1], ch->elem_type);

            ParallelTraceEvent matched{};
            if (replayer_ && !gate_replay(task, ParallelEventKind::ChannelTransfer, ch->id, cur_block, matched)) {
                return false;
            }

            const bool pre_cancelled = !is_try && task_context_cancelled(task);
            std::unique_lock<std::mutex> clock(ch->mutex);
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
                        if (recorder_) {
                            recorder_->record(ParallelTraceEvent{
                                0, ParallelEventKind::ChannelTransfer, task.logical_id.canonical,
                                rpin->logical_id.canonical, ch->id, 0, ch->transfer_seq++,
                                thread_worker_index(), {}});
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
                if (recorder_) {
                    recorder_->record(ParallelTraceEvent{
                        0, ParallelEventKind::ChannelTransfer, task.logical_id.canonical,
                        0, ch->id, 1, ch->transfer_seq++, thread_worker_index(), {}});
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

            bool cancelled_now = false;
            {
                std::lock_guard<std::mutex> tlock(task.mutex);
                if (pre_cancelled || task.cancel_requested) {
                    cancelled_now = true;
                } else {
                    task.state = Lifecycle::Parking;
                    task.park_reason = ParkReason::ChannelSend;
                    ++task.park_epoch;
                    task.woken_early = false;
                    task.has_park_send_value = true;
                    task.park_send_value = args[1];
                    task.park_send_type = ch->elem_type;
                    ch->send_waiters.push_back(Waiter{task.key, task.park_epoch, 0, nvr::absent, args[1]});
                }
            }
            clock.unlock();
            if (cancelled_now) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                return advance_resume();
            }
            if (finalize_park_or_resume(task, ParkReason::ChannelSend, exit.resume, exit.result_slot)) {
                return false;
            }
            return true;
        }
        case Op::ChannelReceive:
        case Op::ChannelTryReceive: {
            const bool is_try = (op == Op::ChannelTryReceive);
            auto ch = find_channel(args[0]);
            if (!ch) raise_fault(TrapKind::InvalidTaskOperation, "channel receive on non-channel");

            ParallelTraceEvent matched{};
            if (replayer_ && !gate_replay(task, ParallelEventKind::ChannelTransfer, ch->id, cur_block, matched)) {
                return false;
            }

            const bool pre_cancelled = !is_try && task_context_cancelled(task);
            std::unique_lock<std::mutex> clock(ch->mutex);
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
                if (recorder_) {
                    recorder_->record(ParallelTraceEvent{
                        0, ParallelEventKind::ChannelTransfer, task.logical_id.canonical,
                        0, ch->id, 2, ch->transfer_seq++, thread_worker_index(), {}});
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
                        if (recorder_) {
                            recorder_->record(ParallelTraceEvent{
                                0, ParallelEventKind::ChannelTransfer, task.logical_id.canonical,
                                spin->logical_id.canonical, ch->id, 3, ch->transfer_seq++,
                                thread_worker_index(), {}});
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

            bool cancelled_now = false;
            {
                std::lock_guard<std::mutex> tlock(task.mutex);
                if (pre_cancelled || task.cancel_requested) {
                    cancelled_now = true;
                } else {
                    task.state = Lifecycle::Parking;
                    task.park_reason = ParkReason::ChannelReceive;
                    ++task.park_epoch;
                    task.woken_early = false;
                    ch->recv_waiters.push_back(Waiter{task.key, task.park_epoch});
                }
            }
            clock.unlock();
            if (cancelled_now) {
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Cancelled));
                return advance_resume();
            }
            if (finalize_park_or_resume(task, ParkReason::ChannelReceive, exit.resume, exit.result_slot)) {
                return false;
            }
            return true;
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
                tm->fired = (clock_->now() >= deadline);
                if (tm->fired) {
                    metrics_->inc_timers_fired();
                }
                timers_[obj] = std::move(tm);
            }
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
                if (!tm.fired && clock_->now() >= tm.deadline) {
                    tm.fired = true;
                    metrics_->inc_timers_fired();
                }
                if (tm.fired) {
                    fired_now = true;
                } else if (task_context_cancelled_locked(task)) {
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
                    tm.waiters.push_back(Waiter{task.key, task.park_epoch});
                    need_park = true;
                }
            }
            if (fired_now) {
                if (recorder_) {
                    recorder_->record(ParallelTraceEvent{
                        0, ParallelEventKind::TimerFire, task.logical_id.canonical, 0,
                        obj, clock_->now(), 0, static_cast<std::uint32_t>(worker_id), {}});
                }
                task.frame_stack.write_slot(exit.result_slot,
                                            static_cast<std::uint32_t>(nvr::SchedulerOutcome::Done));
                return advance_resume();
            }
            if (need_park) {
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

            ParallelTraceEvent matched{};
            if (replayer_ && !gate_replay(task, ParallelEventKind::GuardAcquire, g->id, cur_block, matched)) {
                return false;
            }

            bool acquired_now = false;
            std::uint64_t gval = 0;
            {
                std::lock_guard<std::mutex> glock(g->mutex);
                if (!g->held) {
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
                    g->waiters.push_back(Waiter{task.key, task.park_epoch});
                }
            }
            if (acquired_now) {
                task.held_guards.insert(g->id);
                metrics_->inc_guards_acquired();
                if (recorder_) {
                    recorder_->record(ParallelTraceEvent{
                        0, ParallelEventKind::GuardAcquire, task.logical_id.canonical, 0,
                        g->id, 0, 0, static_cast<std::uint32_t>(worker_id), {}});
                }
                task.frame_stack.write_slot(exit.result_slot, gval);
                return advance_resume();
            }
            // Wait until guard is released; when woken, re-run GuardEnter to write guarded value cleanly.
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
            verify_transferable_value(arg, exit.arguments[0].type);
            charge_meta_heap_cells_checked(worker_id, kParallelItemHeapCells, "parallel item");
            publish_value_if_ref(arg, exit.arguments[0].type);

            const auto& callee = image_.functions[exit.target];
            const std::uint64_t pid = next_parallel_item_id_.fetch_add(1, std::memory_order_relaxed);
            auto item = std::make_shared<ParallelItemState>();
            item->id = pid;
            item->function = exit.target;
            item->argument = arg;
            item->arg_type = exit.arguments[0].type;
            item->result_type = callee.result_type;
            item->step_limit = step_limit;
            item->heap_limit = heap_limit;
            item->parent = task.key;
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

            if (recorder_) {
                recorder_->record(ParallelTraceEvent{
                    0, ParallelEventKind::ParallelMapDecision, task.logical_id.canonical, 0,
                    static_cast<std::uint64_t>(items.size()),
                    static_cast<std::int64_t>(worker_count_), 0,
                    static_cast<std::uint32_t>(worker_id), {}});
            }

            // Work-helping execution: publish items for idle workers to steal and execute on this worker too.
            if (!items.empty()) {
                {
                    std::lock_guard<std::mutex> pwlock(parallel_work_mutex_);
                    for (const auto& it : items) {
                        parallel_work_queue_.push_back(it);
                    }
                }
                if (items.size() > 1 && worker_count_ > 1) {
                    pool_.wake_all();
                }
                for (const auto& it : items) {
                    if (!it->claimed.exchange(true, std::memory_order_acq_rel)) {
                        execute_isolated_parallel_item(worker_id, *it);
                    }
                }
                for (const auto& it : items) {
                    for (;;) {
                        {
                            std::lock_guard<std::mutex> ilock(it->mutex);
                            if (it->finished) break;
                        }
                        if (auto extra = try_pop_parallel_item()) {
                            if (!(*extra)->claimed.exchange(true, std::memory_order_acq_rel)) {
                                execute_isolated_parallel_item(worker_id, **extra);
                            }
                            continue;
                        }
                        if (!rendezvous_.poll(worker_id)) {
                            return false;
                        }
                        std::this_thread::yield();
                    }
                }
            }

            // Check lowest-index trap first per NVR spec!
            std::vector<std::uint64_t> results;
            results.reserve(items.size());
            const std::uint32_t arr_elem_type = image_.types[res_arr_type].reference;
            for (const auto& item : items) {
                std::lock_guard<std::mutex> ilock(item->mutex);
                if (item->trapped) {
                    throw InternalFault(item->trap.kind, item->trap.detail,
                                        item->trap.reason, item->trap.function, item->trap.block);
                }
                if (!assignable_type(image_, item->result_type, arr_elem_type)) {
                    raise_fault(TrapKind::InvalidTaskOperation, "parallel item result type mismatch");
                }
                publish_value_if_ref(item->result, item->result_type);
                results.push_back(item->result);
            }

            // Retire completed item records cleanly.
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                for (std::uint64_t pid : item_ids) {
                    task.parallel_items.erase(pid);
                    parallel_items_.erase(pid);
                }
            }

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
            return execute_request_start(worker_id, task, exit, args);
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

    // Executes an isolated parallel item (no host/scheduler ops allowed, strict heap/step caps).
    void execute_isolated_parallel_item(std::size_t worker_id, ParallelItemState& item) {
        const auto budget_snap = step_budget_.snapshot();
        const std::uint64_t avail_steps = limits_.max_steps > budget_snap.consumed
            ? (limits_.max_steps - budget_snap.consumed) : 0;
        const std::uint64_t item_step_cap = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(item.step_limit), avail_steps);

        std::uint64_t avail_heap = ~std::uint64_t{0};
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            if (limits_.max_heap_cells > 0) {
                avail_heap = limits_.max_heap_cells > live_cells_ ? (limits_.max_heap_cells - live_cells_) : 0;
            }
        }
        const std::uint64_t item_heap_cap = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(item.heap_limit), avail_heap);

        const auto& fn = image_.functions[item.function];
        ParallelTask pseudo(TaskKey{}, LogicalTaskId::root(), item.function, 0);
        pseudo.frame_stack.push_frame(
            item.function, 0, static_cast<std::uint32_t>(fn.frame_types.size()),
            0, nvr::absent, {}, fn.max_steps);
        pseudo.frame_stack.write_slot(0, item.argument);

        std::uint64_t item_steps = 0;
        std::uint64_t initial_heap_live = 0;
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            initial_heap_live = live_cells_;
        }

        try {
            std::vector<std::int64_t> outs;
            while (!pseudo.frame_stack.empty()) {
                if (item_steps >= item_step_cap) {
                    raise_fault(TrapKind::StepLimit, "parallel item step limit exceeded");
                }
                if (!consume_step_for_task(worker_id, pseudo)) {
                    raise_fault(TrapKind::StepLimit, "run step limit exceeded in parallel item");
                }
                ++item_steps;
                if (limits_.max_heap_cells > 0) {
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    if (live_cells_ > initial_heap_live + item_heap_cap) {
                        raise_fault(TrapKind::HeapLimit, "parallel item heap limit exceeded");
                    }
                }
                rendezvous_.poll(worker_id);

                const auto& cur_f = pseudo.frame_stack.current();
                const auto& block = image_.functions[cur_f.function].blocks[cur_f.current_block];
                const std::uint32_t exit_idx = evaluate_block(worker_id, pseudo, block, outs);
                const auto& exit = block.exits[exit_idx];
                apply_assignments(pseudo.frame_stack, exit.assignments, outs);

                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                    pseudo.frame_stack.current().current_block = exit.resume;
                    break;
                case nvr::ExitKind::Call: {
                    if (pseudo.frame_stack.depth() >= limits_.max_frames) {
                        raise_fault(TrapKind::FrameLimit, "frame depth limit exceeded");
                    }
                    const auto& callee = image_.functions[exit.target];
                    std::vector<std::uint64_t> cargs(exit.arguments.size());
                    for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
                        cargs[i] = read_value_or_lanes(pseudo.frame_stack, exit.arguments[i], outs);
                    }
                    pseudo.frame_stack.current().caller_resume_block = exit.resume;
                    pseudo.frame_stack.push_frame(
                        exit.target, 0, static_cast<std::uint32_t>(callee.frame_types.size()),
                        exit.resume, exit.result_slot, {}, callee.max_steps);
                    for (std::size_t i = 0; i < cargs.size(); ++i) {
                        pseudo.frame_stack.write_slot(static_cast<std::uint32_t>(i), cargs[i]);
                    }
                    break;
                }
                case nvr::ExitKind::Return: {
                    const std::uint64_t ret_val = exit.arguments.empty()
                        ? 0 : read_value_or_lanes(pseudo.frame_stack, exit.arguments[0], outs);
                    const std::uint32_t ret_slot = pseudo.frame_stack.current().return_slot;
                    const std::uint32_t res_blk = pseudo.frame_stack.current().caller_resume_block;
                    release_regions_down_to(pseudo, 0);
                    pseudo.frame_stack.pop_frame();
                    if (pseudo.frame_stack.empty()) {
                        std::lock_guard<std::mutex> ilock(item.mutex);
                        item.finished = true;
                        item.result = ret_val;
                        return;
                    }
                    if (ret_slot != nvr::absent) pseudo.frame_stack.write_slot(ret_slot, ret_val);
                    pseudo.frame_stack.current().current_block = res_blk;
                    break;
                }
                case nvr::ExitKind::State:
                    execute_state_op(worker_id, pseudo, exit, outs);
                    if (!pseudo.frame_stack.empty()) pseudo.frame_stack.current().current_block = exit.resume;
                    break;
                case nvr::ExitKind::Trap:
                    raise_fault(TrapKind::Program, "trap in parallel item", exit.reason,
                                cur_f.function, cur_f.current_block);
                case nvr::ExitKind::MessageTrap: {
                    std::string msg = "parallel item trapped";
                    const std::uint64_t th = read_value_or_lanes(pseudo.frame_stack, exit.arguments[0], outs);
                    std::lock_guard<std::mutex> hlock(heap_mutex_);
                    if (const auto ref = heap_.find(th)) msg.assign(heap_.text(ref));
                    raise_fault(TrapKind::Program, std::move(msg), 3, cur_f.function, cur_f.current_block);
                }
                case nvr::ExitKind::Host:
                case nvr::ExitKind::Scheduler:
                    raise_fault(TrapKind::InvalidTaskOperation,
                                "parallel item cannot perform host or scheduler operations", 0,
                                cur_f.function, cur_f.current_block);
                }
            }
        } catch (const InternalFault& f) {
            release_regions_down_to(pseudo, 0);
            std::lock_guard<std::mutex> ilock(item.mutex);
            item.finished = true;
            item.trapped = true;
            item.trap = Trap{f.kind, f.reason, f.function, f.block, f.detail, {}};
        }
    }

    bool execute_select(std::size_t worker_id, ParallelTask& task,
                        const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const bool has_default = (exit.target & 1U) != 0;
        const std::uint32_t cur_block = task.frame_stack.current().current_block;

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
            a.kind = static_cast<nvr::SelectArm>(static_cast<std::uint32_t>(args[idx]));
            if (a.kind == nvr::SelectArm::Send) {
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
        const std::size_t start_arm = static_cast<std::size_t>(task.selects_committed % n);

        ParallelTraceEvent matched{};
        if (replayer_ && !gate_replay(task, ParallelEventKind::SelectChoice, n, cur_block, matched)) {
            return false;
        }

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
            if (recorder_) {
                recorder_->record(ParallelTraceEvent{
                    0, ParallelEventKind::SelectChoice, task.logical_id.canonical, 0,
                    n, static_cast<std::int64_t>(arm_idx),
                    static_cast<std::uint64_t>(outcome),
                    static_cast<std::uint32_t>(worker_id), {}});
            }
            task.frame_stack.write_slot(exit.result_slot, encoded);
            task.frame_stack.current().current_block = exit.resume;
            return true;
        };

        // Determine scan order starting from start_arm (or forced arm in replay mode!).
        std::optional<std::size_t> forced_arm;
        if (replayer_) {
            forced_arm = static_cast<std::size_t>(matched.value_i64);
        }

        std::optional<TaskKey> retire_child_after_unlock;
        const auto commit_and_unlock = [&](std::size_t arm_idx, nvr::SchedulerOutcome outcome) -> bool {
            const bool ok = commit_arm(arm_idx, outcome);
            locked_reqs.clear();
            locked_chs.clear();
            slock.unlock();
            if (retire_child_after_unlock) {
                tasks_.retire(*retire_child_after_unlock);
            }
            return ok;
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
                    if (!it->second->fired && clock_->now() >= it->second->deadline) {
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
                        task.child_handles.erase(arm.target_id);
                        cpin.reset();
                        retire_child_after_unlock = ckey;
                        if (rtype != nvr::absent && rtype < image_.types.size() &&
                            image_.types[rtype].kind != nvr::TypeKind::Void) {
                            publish_value_if_ref(rval, rtype);
                            task.has_take_value = true;
                            task.take_value = rval;
                            task.take_type = rtype;
                        }
                        return commit_and_unlock(arm_idx, nvr::SchedulerOutcome::Done);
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

        if (forced_arm && *forced_arm == n && has_default) {
            return commit_arm(n, nvr::SchedulerOutcome::Done);
        }
        if (forced_arm && *forced_arm < n && try_ready_arm(*forced_arm)) {
            return true;
        }

        for (std::size_t off = 0; off < n; ++off) {
            const std::size_t arm_idx = (start_arm + off) % n;
            if (try_ready_arm(arm_idx)) {
                return true;
            }
        }

        if (has_default) {
            return commit_arm(n, nvr::SchedulerOutcome::Done);
        }

        // Check cancellation (never cancels Join or Request arms per NVR.md).
        if (task_context_cancelled_locked(task)) {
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
                    timers_[arm.target_id]->waiters.push_back(w);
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
        // Woken early: write encoded (chosen_arm | outcome << 32) and increment selects_committed.
        ++task.selects_committed;
        metrics_->inc_selects_executed();
        const std::uint64_t encoded = task.chosen_select_arm | (static_cast<std::uint64_t>(task.wake_outcome) << 32U);
        task.frame_stack.write_slot(exit.result_slot, encoded);
        return true;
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
            target.select_resolved = true;
            ++target.selection_generation;
            target.chosen_select_arm = w.select_arm;
            target.wake_outcome = outcome;
            if (take_val) {
                target.has_take_value = true;
                target.take_value = take_val->first;
                target.take_type = take_val->second;
            }
            target.parked_select_arms.clear();
            if (target.state == Lifecycle::Parked) {
                target.state = Lifecycle::Runnable;
                metrics_->add_parked_tasks(-1);
                push = true;
            } else {
                target.state = Lifecycle::Runnable;
                target.woken_early = true;
            }
        }
        if (push) {
            {
                const std::uint64_t encoded =
                    static_cast<std::uint64_t>(w.select_arm) |
                    (static_cast<std::uint64_t>(outcome) << 32U);
                std::lock_guard<std::mutex> tlock(target.mutex);
                target.frame_stack.write_slot(target.result_slot, encoded);
                if (!target.frame_stack.empty()) {
                    target.frame_stack.current().current_block = target.resume_block;
                }
                ++target.selects_committed;
            }
            metrics_->inc_selects_executed();
            const std::uint32_t wid = thread_worker_index();
            if (wid < worker_count_) pool_.push_local(wid, w.task, true);
            else pool_.push_global(w.task);
        }
        return true;
    }

    bool service_overlaps(std::uint32_t import_index) const {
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

    HostRequest marshal_host_request(ParallelTask& task, std::uint32_t import_index,
                                     const std::vector<nvr::Value>& arg_specs,
                                     std::span<const std::int64_t> outputs) {
        HostRequest req;
        req.import = import_index;
        const auto& imp = image_.imports[import_index];
        req.arguments.reserve(arg_specs.size());
        std::lock_guard<std::mutex> hlock(heap_mutex_);
        for (std::size_t i = 0; i < arg_specs.size(); ++i) {
            const std::uint64_t val = read_value_or_lanes(task.frame_stack, arg_specs[i], outputs);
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
            0, nvr::absent, {}, fn.max_steps);
        for (std::size_t i = 0; i < args.size() && i < fn.parameter_count; ++i) {
            const std::uint64_t v = host_to_value(worker_id, task, args[i], fn.frame_types[i], 0);
            task.frame_stack.write_slot(static_cast<std::uint32_t>(i), v);
        }

        std::vector<std::int64_t> outs;
        while (task.frame_stack.depth() > target_depth) {
            if (!consume_step_for_task(worker_id, task)) {
                raise_fault(TrapKind::StepLimit, "step limit exceeded in callback");
            }
            rendezvous_.poll(worker_id);
            const auto& cur_f = task.frame_stack.current();
            const auto& blk = image_.functions[cur_f.function].blocks[cur_f.current_block];
            const std::uint32_t eidx = evaluate_block(worker_id, task, blk, outs);
            const auto& ex = blk.exits[eidx];
            apply_assignments(task.frame_stack, ex.assignments, outs);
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
                    cargs[i] = read_value_or_lanes(task.frame_stack, ex.arguments[i], outs);
                }
                task.frame_stack.push_frame(
                    ex.target, 0, static_cast<std::uint32_t>(cfn.frame_types.size()),
                    ex.resume, ex.result_slot, {}, cfn.max_steps);
                for (std::size_t i = 0; i < cargs.size(); ++i) {
                    task.frame_stack.write_slot(static_cast<std::uint32_t>(i), cargs[i]);
                }
                break;
            }
            case nvr::ExitKind::Return: {
                const std::uint64_t rval = ex.arguments.empty()
                    ? 0 : read_value_or_lanes(task.frame_stack, ex.arguments[0], outs);
                const std::uint32_t rslot = task.frame_stack.current().return_slot;
                const std::uint32_t rblk = task.frame_stack.current().caller_resume_block;
                const std::uint32_t rtype = fn.result_type;
                release_regions_down_to(task, 0);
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
                HostRequest nested = marshal_host_request(task, ex.target, ex.arguments, outs);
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

    bool execute_host_exit(std::size_t worker_id, ParallelTask& task,
                           const nvr::Exit& exit, std::span<const std::int64_t> outputs) {
        const std::uint32_t cur_block = task.frame_stack.current().current_block;
        const std::uint32_t import_index = exit.target;
        HostRequest req = marshal_host_request(task, import_index, exit.arguments, outputs);
        const HostContinuation cont{import_index, exit.result_slot, exit.resume,
                                    exit.error_slot, exit.error_resume};
        const std::uint64_t seq = next_host_sequence_.fetch_add(1, std::memory_order_relaxed);
        host_requests_.fetch_add(1, std::memory_order_relaxed);
        metrics_->inc_host_requests_submitted();

        if (replayer_) {
            if (!task.replay_host_submitted) {
                ParallelTraceEvent sub_ev{};
                if (!gate_replay(task, ParallelEventKind::HostSubmit, import_index, cur_block, sub_ev)) {
                    return false;
                }
                task.replay_host_submitted = true;
            }
            ParallelTraceEvent comp_ev{};
            if (!gate_replay(task, ParallelEventKind::HostComplete, import_index, cur_block, comp_ev)) {
                return false;
            }
            task.replay_host_submitted = false;
            HostCompletion virt{};
            if (!decode_host_completion(comp_ev.payload, virt)) {
                raise_fault(TrapKind::InvalidCompletion, "corrupted HostComplete payload in trace");
            }
            metrics_->inc_host_requests_completed();
            apply_host_completion(worker_id, task, cont, virt);
            return !finished_run();
        }

        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
                0, ParallelEventKind::HostSubmit, task.logical_id.canonical, 0,
                import_index, static_cast<std::int64_t>(seq), 0,
                static_cast<std::uint32_t>(worker_id), encode_host_arguments(req.arguments)});
        }

        // Fast-path synchronous non-overlapping service!
        if (!service_overlaps(import_index)) {
            HostCompletion comp = run_synchronous_host_call(worker_id, task, req);
            if (recorder_) {
                recorder_->record(ParallelTraceEvent{
                    0, ParallelEventKind::HostComplete, task.logical_id.canonical, 0,
                    import_index, static_cast<std::int64_t>(seq), 0,
                    static_cast<std::uint32_t>(worker_id), encode_host_completion(comp)});
            }
            metrics_->inc_host_requests_completed();
            apply_host_completion(worker_id, task, cont, comp);
            return !finished_run();
        }

        // Overlapping service: park task and dispatch to Coordinator PendingRequests loop!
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

        // Special park transition handling HostCompletion wakeup cleanly:
        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            if (task.woken_early && task.has_host_completion && task.state == Lifecycle::Runnable) {
                task.woken_early = false;
                task.state = Lifecycle::Running;
                const HostCompletion comp = std::move(task.host_completion);
                task.has_host_completion = false;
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
                               const nvr::Exit& exit, const std::vector<std::uint64_t>&) {
        const std::uint32_t cur_block = task.frame_stack.current().current_block;
        std::vector<std::int64_t> dummy_outs;
        HostRequest req = marshal_host_request(task, exit.target, exit.arguments, dummy_outs);
        if (pending_started_count_.load(std::memory_order_relaxed) >= limits_.max_pending_requests) {
            raise_fault(TrapKind::RequestLimit, "pending request limit exceeded");
        }
        charge_meta_heap_cells_checked(worker_id, kStartedRequestHeapCells, "started request");

        const std::uint64_t seq = next_host_sequence_.fetch_add(1, std::memory_order_relaxed);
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

        task.started_requests.insert(seq);
        const std::size_t cur_pend = pending_started_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        update_peak_pending(cur_pend);
        {
            std::lock_guard<std::mutex> slock(scheduler_mutex_);
            started_requests_[seq] = st;
        }

        if (replayer_) {
            ParallelTraceEvent matched{};
            if (!gate_replay(task, ParallelEventKind::HostSubmit, exit.target, cur_block, matched)) {
                return false;
            }
            // In replay mode, mark request delivered immediately or when HostComplete runs at Wait.
            task.frame_stack.write_slot(exit.result_slot, handle);
            task.frame_stack.current().current_block = exit.resume;
            return true;
        }

        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
                0, ParallelEventKind::HostSubmit, task.logical_id.canonical, 0,
                exit.target, static_cast<std::int64_t>(seq), 1,
                static_cast<std::uint32_t>(worker_id), encode_host_arguments(req.arguments)});
        }

        if (!st->overlapping) {
            HostCompletion comp = run_synchronous_host_call(worker_id, task, req);
            settle_started_completion(st, comp, worker_id);
        } else {
            enqueue_coordinator_command(CoordinatorCommand{
                CoordinatorCommand::Kind::Submit, seq, exit.target,
                task.key, task.logical_id.canonical, true, st->cancellable, std::move(req)});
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
        const bool comp_ok = comp.success;
        const std::uint64_t comp_bits = comp.value.bits;

        std::optional<Waiter> w;
        {
            std::lock_guard<std::mutex> rlock(st->mutex);
            if (st->orphaned || st->released) {
                pending_started_count_.fetch_sub(1, std::memory_order_relaxed);
                return;
            }
            if (recorder_ && !replayer_) {
                recorder_->record(ParallelTraceEvent{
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
                    if (limit > 0 && held_answer_cells_.load(std::memory_order_relaxed) + cells > limit) {
                        st->over_limit = true;
                        st->completion.value = HostValue{};
                    } else {
                        st->held_cells = cells;
                        const std::uint64_t hnow = held_answer_cells_.fetch_add(cells, std::memory_order_relaxed) + cells;
                        update_peak_held(hnow);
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
                    std::uint64_t outcome_u64 = 0;
                    if (!comp_ok) {
                        outcome_u64 = 1ULL | (comp_bits << 32U);
                    }
                    wake_task(*pin, w->park_epoch, static_cast<std::uint32_t>(outcome_u64));
                    // Actually outcome_u64 might use full 64 bits; RequestWait retries block upon wakeup!
                }
            }
        }
    }

    void drop_started_request(ParallelTask& task, const std::shared_ptr<StartedRequestState>& st) {
        task.started_requests.erase(st->sequence);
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
            pending_started_count_.fetch_sub(1, std::memory_order_relaxed);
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

        if (replayer_) {
            while (!finished_run()) {
                {
                    std::lock_guard<std::mutex> rlock(st->mutex);
                    if (st->delivered) {
                        break;
                    }
                }
                ParallelTraceEvent ce{};
                if (!gate_replay(task, ParallelEventKind::HostComplete, std::nullopt,
                                 task.frame_stack.current().current_block, ce)) {
                    return false;
                }
                HostCompletion comp;
                if (!decode_host_completion(ce.payload, comp)) {
                    raise_fault(TrapKind::InvalidCompletion, "corrupted trace host completion");
                }
                const std::uint64_t comp_seq = static_cast<std::uint64_t>(ce.value_i64);
                std::shared_ptr<StartedRequestState> target_st;
                {
                    std::lock_guard<std::mutex> slock(scheduler_mutex_);
                    auto sit = started_requests_.find(comp_seq);
                    if (sit != started_requests_.end()) {
                        target_st = sit->second;
                    }
                }
                if (!target_st) {
                    if (comp_seq == st->sequence) {
                        target_st = st;
                    } else {
                        continue;
                    }
                }
                if (target_st->import_index != ce.object_id) {
                    raise_fault(TrapKind::InvalidTaskOperation,
                                "replay host completion import mismatch for sequence");
                }
                settle_started_completion(target_st, comp, thread_worker_index());
            }
            if (finished_run()) {
                return false;
            }
        }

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
    void execute_task_slice(std::size_t worker_id, TaskSlab<ParallelTask>::Pin pin) {
        ParallelTask& task = *pin;
        metrics_->worker(worker_id).tasks_dispatched.fetch_add(1, std::memory_order_relaxed);
        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
                0, ParallelEventKind::TaskDispatch, task.logical_id.canonical, 0,
                0, 0, 0, static_cast<std::uint32_t>(worker_id), {}});
        }

        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            if (task.state != Lifecycle::Runnable) {
                return;
            }
            task.state = Lifecycle::Running;
            // Resume parked HostWait continuation immediately if completion was delivered while Parked!
            if (task.park_reason == ParkReason::HostWait && task.has_host_completion) {
                task.park_reason = ParkReason::None;
                const HostContinuation hc = task.host_cont;
                const HostCompletion comp = std::move(task.host_completion);
                task.has_host_completion = false;
                try {
                    apply_host_completion(worker_id, task, hc, comp);
                } catch (const InternalFault& f) {
                    handle_task_fault(worker_id, std::move(pin), f);
                    return;
                }
            } else {
                task.park_reason = ParkReason::None;
            }
        }

        std::uint64_t slice_steps = 0;
        const std::uint64_t max_slice = std::max<std::uint64_t>(1, limits_.task_quantum);

        try {
            std::vector<std::int64_t> outputs;
            while (!task.frame_stack.empty() && !finished_run()) {
                if (!consume_step_for_task(worker_id, task)) {
                    raise_fault(TrapKind::StepLimit, "step limit exceeded");
                }
                ++slice_steps;

                // Cooperative GC safepoint check every block.
                if (!rendezvous_.poll(worker_id)) {
                    return;
                }

                // Honor TaskDumpRequest cleanly at scheduling boundary if requested.
                if (limits_.task_dump && limits_.task_dump->take_requested()) {
                    if (limits_.task_dump->write) {
                        limits_.task_dump->write(dump_tasks(limits_.task_dump->format));
                    }
                }

                auto& cur_f = task.frame_stack.current();
                if (limits_.block_observer) {
                    limits_.block_observer(cur_f.function, cur_f.current_block);
                }

                const auto& block = image_.functions[cur_f.function].blocks[cur_f.current_block];
                const std::uint32_t exit_idx = evaluate_block(worker_id, task, block, outputs);
                const auto& exit = block.exits[exit_idx];
                apply_assignments(task.frame_stack, exit.assignments, outputs);

                // Poll checkpoint preemption bit OR slice quantum reached cleanly.
                bool should_yield = (exit.poll || slice_steps >= max_slice);

                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                    cur_f.current_block = exit.resume;
                    break;

                case nvr::ExitKind::Call: {
                    if (task.frame_stack.depth() >= limits_.max_frames) {
                        raise_fault(TrapKind::FrameLimit, "frame depth limit exceeded");
                    }
                    const auto& callee = image_.functions[exit.target];
                    std::vector<std::uint64_t> cargs(exit.arguments.size());
                    for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
                        cargs[i] = read_value_or_lanes(task.frame_stack, exit.arguments[i], outputs);
                    }
                    std::vector<std::uint32_t> extra_slots;
                    if (!callee.more_results.empty()) {
                        // In NVR multi-word Call, consecutive slots starting at result_slot receive words.
                        for (std::size_t m = 0; m < callee.more_results.size(); ++m) {
                            extra_slots.push_back(exit.result_slot + 1 + static_cast<std::uint32_t>(m));
                        }
                    }
                    task.frame_stack.push_frame(
                        exit.target, 0, static_cast<std::uint32_t>(callee.frame_types.size()),
                        exit.resume, exit.result_slot, std::move(extra_slots), callee.max_steps);
                    for (std::size_t i = 0; i < cargs.size(); ++i) {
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
                    std::vector<std::uint64_t> ret_words;
                    ret_words.reserve(exit.arguments.size());
                    for (const auto& rv : exit.arguments) {
                        ret_words.push_back(read_value_or_lanes(task.frame_stack, rv, outputs));
                    }
                    const std::uint32_t rslot = cur_f.return_slot;
                    const auto extra_rslots = cur_f.extra_return_slots;
                    const std::uint32_t rblk = cur_f.caller_resume_block;
                    const std::uint32_t res_type = image_.functions[cur_f.function].result_type;

                    // Auto-release any unclosed regions belonging to this frame before pop!
                    const std::size_t fdepth = task.frame_stack.depth();
                    while (auto* r = task.frame_stack.current_region()) {
                        if (r->frame_depth < fdepth) break;
                        release_regions_down_to(task, r->region_id);
                    }
                    task.frame_stack.pop_frame();

                    if (task.frame_stack.empty()) {
                        const std::uint64_t ret_val = ret_words.empty() ? 0 : ret_words[0];
                        finish_task_cleanly(worker_id, std::move(pin), ret_val, res_type);
                        return;
                    }
                    if (rslot != nvr::absent && !ret_words.empty()) {
                        task.frame_stack.write_slot(rslot, ret_words[0]);
                        for (std::size_t m = 0; m < extra_rslots.size() && (1 + m) < ret_words.size(); ++m) {
                            task.frame_stack.write_slot(extra_rslots[m], ret_words[1 + m]);
                        }
                    }
                    task.frame_stack.current().current_block = rblk;
                    break;
                }

                case nvr::ExitKind::State:
                    execute_state_op(worker_id, task, exit, outputs);
                    task.frame_stack.current().current_block = exit.resume;
                    break;

                case nvr::ExitKind::Host:
                    if (!execute_host_exit(worker_id, task, exit, outputs)) {
                        return; // Parked or finished.
                    }
                    break;

                case nvr::ExitKind::Scheduler:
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
                        const std::uint64_t th = read_value_or_lanes(task.frame_stack, exit.arguments[0], outputs);
                        std::lock_guard<std::mutex> hlock(heap_mutex_);
                        if (const auto ref = heap_.find(th)) msg.assign(heap_.text(ref));
                    }
                    raise_fault(TrapKind::Program, std::move(msg), 3,
                                cur_f.function, cur_f.current_block);
                }
                }

                if (should_yield && !task.frame_stack.empty() && !finished_run()) {
                    const TaskKey key = task.key;
                    {
                        std::lock_guard<std::mutex> tlock(task.mutex);
                        task.state = Lifecycle::Runnable;
                    }
                    pin.reset();
                    pool_.push_local(worker_id, key, false);
                    return;
                }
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
        for (std::uint64_t seq : started_copy) {
            std::shared_ptr<StartedRequestState> st;
            {
                std::lock_guard<std::mutex> slock(scheduler_mutex_);
                auto it = started_requests_.find(seq);
                if (it != started_requests_.end()) st = it->second;
            }
            if (st) drop_started_request(task, st);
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

        cleanup_task_resources(task);

        // Bulk reclaim remaining TaskPrivate allocations before retiring/finishing!
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const std::uint64_t rel = regions_.reclaim_task_private(heap_, key, task.private_objects);
            sub_heap_cells_locked(rel);
        }

        std::vector<ParallelTask::JoinWaiter> waiters;
        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            task.state = Lifecycle::Completed;
            task.finished = true;
            task.return_value = return_val;
            task.return_type = res_type;
            waiters = std::move(task.join_waiters);
        }
        metrics_->inc_tasks_completed();
        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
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

        pin.reset();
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

        if (limits_.task_dump && limits_.task_dump->on_trap && limits_.task_dump->write &&
            !trap_dumped_.exchange(true, std::memory_order_acq_rel)) {
            limits_.task_dump->write(dump_tasks(limits_.task_dump->format));
        }

        cleanup_task_resources(task);
        {
            std::lock_guard<std::mutex> hlock(heap_mutex_);
            const std::uint64_t rel = regions_.reclaim_task_private(heap_, task.key, task.private_objects);
            sub_heap_cells_locked(rel);
        }

        std::vector<ParallelTask::JoinWaiter> waiters;
        {
            std::lock_guard<std::mutex> tlock(task.mutex);
            task.state = Lifecycle::Completed;
            task.finished = true;
            task.faulted = true;
            task.trap = t;
            waiters = std::move(task.join_waiters);
        }
        metrics_->inc_tasks_faulted();

        // Any trap ends the program cleanly with deterministic exit status, matching NVM reference semantics.
        if (waiters.empty()) {
            pin.reset();
            record_fatal_trap(t);
            return;
        }
        for (const auto& jw : waiters) {
            if (auto wpin = tasks_.pin(jw.waiter)) {
                wake_task(*wpin, jw.park_epoch, 0);
            }
        }
        pin.reset();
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

        while (!pool_.stopped() && !finished_run()) {
            const std::uint64_t epoch = pool_.current_epoch();
            auto pop = pool_.try_pop(
                worker_id,
                worker_scratches_[worker_id].rng_state,
                worker_scratches_[worker_id].local_pop_streak);

            if (pop.key) {
                metrics_->set_runnable_tasks_approx(pool_.approx_queued());
                if (auto pin = tasks_.pin(*pop.key)) {
                    active_workers_.fetch_add(1, std::memory_order_relaxed);
                    metrics_->set_active_workers(active_workers_.load(std::memory_order_relaxed));
                    execute_task_slice(worker_id, std::move(pin));
                    active_workers_.fetch_sub(1, std::memory_order_relaxed);
                    metrics_->set_active_workers(active_workers_.load(std::memory_order_relaxed));
                }
                continue;
            }

            if (auto extra = try_pop_parallel_item()) {
                if (!(*extra)->claimed.exchange(true, std::memory_order_acq_rel)) {
                    active_workers_.fetch_add(1, std::memory_order_relaxed);
                    execute_isolated_parallel_item(worker_id, **extra);
                    active_workers_.fetch_sub(1, std::memory_order_relaxed);
                }
                continue;
            }

            // Before sleeping in WorkStealingPool, release slice budget & exit mutator epoch
            // so a sleeping worker NEVER stalls stop-the-world GC safepoints!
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

        step_slices_[worker_id]->flush();
        rendezvous_.leave(worker_id);
    }

    void coordinator_loop() {
        PendingRequests pending(*clock_);
        pending.add_background(&coordinator_wake_);
        for (HostService* svc : bindings_.services) {
            if (svc && svc->background()) {
                pending.add_background(svc->background());
            }
        }

        while (!finished_run() && !pool_.stopped()) {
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
                    pending_seq_info_[cmd.sequence] = cmd;
                    pending.add(cmd.sequence, svc->begin(cmd.request), cmd.cancellable);
                }
            }

            if (finished_run() || pool_.stopped()) break;

            // 2. Check timers and scope deadlines against clock_->now().
            const std::int64_t now_ns = clock_->now();
            std::optional<std::int64_t> earliest_timer;
            {
                std::vector<std::pair<std::shared_ptr<TimerState>, std::vector<Waiter>>> fired_timers;
                std::vector<std::uint64_t> expired_scopes;
                {
                    std::lock_guard<std::mutex> slock(scheduler_mutex_);
                    for (auto& [tid, tm] : timers_) {
                        if (!tm->fired) {
                            if (tm->deadline <= now_ns) {
                                tm->fired = true;
                                metrics_->inc_timers_fired();
                                fired_timers.emplace_back(tm, std::move(tm->waiters));
                                tm->waiters.clear();
                            } else {
                                earliest_timer = earliest_timer
                                    ? std::min(*earliest_timer, tm->deadline)
                                    : tm->deadline;
                            }
                        }
                    }
                    for (auto& [sid, sc] : scopes_) {
                        const std::int64_t d = sc->deadline.load(std::memory_order_acquire);
                        if (d != nvr::no_deadline && !sc->cancelled.load(std::memory_order_acquire)) {
                            if (d <= now_ns) {
                                expired_scopes.push_back(sid);
                            } else {
                                earliest_timer = earliest_timer ? std::min(*earliest_timer, d) : d;
                            }
                        }
                    }
                    for (std::uint64_t sid : expired_scopes) {
                        cancel_scope_tree_locked(sid, 0);
                    }
                }
                for (auto& [tm, waiters] : fired_timers) {
                    for (const auto& w : waiters) {
                        if (auto pin = tasks_.pin(w.task)) {
                            if (recorder_) {
                                recorder_->record(ParallelTraceEvent{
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

            const auto deliver_completed = [&](const std::vector<PendingRequests::Done>& completed) {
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
                            pending_started_count_.fetch_sub(1, std::memory_order_relaxed);
                        }
                    } else {
                        if (recorder_) {
                            recorder_->record(ParallelTraceEvent{
                                0, ParallelEventKind::HostComplete, info.logical_task, 0,
                                info.import_index, static_cast<std::int64_t>(done.sequence), 0, 0,
                                encode_host_completion(done.completion)});
                        }
                        metrics_->inc_host_requests_completed();
                        {
                            std::lock_guard<std::mutex> slock(scheduler_mutex_);
                            pending_ordinary_host_.erase(done.sequence);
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
                                pool_.push_global(info.owner);
                            }
                        }
                    }
                }
            };

            // 3. Poll native host completions without blocking.
            deliver_completed(pending.poll());

            if (finished_run() || pool_.stopped()) break;

            bool cmds_empty = false;
            {
                std::lock_guard<std::mutex> clock(coord_cmd_mutex_);
                cmds_empty = coord_cmds_.empty();
            }
            if (!cmds_empty) {
                continue;
            }

            const bool service_bg_live = std::any_of(
                bindings_.services.begin(), bindings_.services.end(),
                [](const HostService* svc) { return svc && svc->background() && svc->background()->live(); });

            // 4. Deadlock / replay-stall detection!
            const bool no_pending_host = pending_seq_info_.empty() && !service_bg_live;
            const std::size_t live = tasks_.live_count();
            const std::size_t sleeping = pool_.sleeping_count();
            const std::size_t active = active_workers_.load(std::memory_order_acquire);
            const std::size_t queued = pool_.approx_queued();
            if (live > 0 && sleeping == worker_count_ && active == 0 && queued == 0 &&
                cmds_empty && !earliest_timer.has_value() && no_pending_host) {
                if (replayer_) {
                    const auto diag = replayer_->diagnose_stall();
                    record_fatal_trap(Trap{TrapKind::InvalidTaskOperation, 0,
                                           nvr::absent, nvr::absent, diag.message, {}});
                } else {
                    record_fatal_trap(Trap{TrapKind::Deadlock, 0, nvr::absent, nvr::absent,
                                           "deadlock: no runnable tasks and no pending operations", {}});
                }
                break;
            }

            // 5. Reactive wait on native descriptors / deadlines / coordinator wakeup eventfd!
            if (pending_seq_info_.empty() && !earliest_timer.has_value()) {
#ifdef __linux__
                // Wait cleanly until woken by coordinator_wake_ eventfd or short quiesce check!
                deliver_completed(pending.wait(now_ns + 5'000'000LL));
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            } else {
                const std::int64_t wait_limit = earliest_timer.value_or(now_ns + 2'000'000LL);
                deliver_completed(pending.wait(wait_limit));
            }
        }
    }

    void enqueue_coordinator_command(CoordinatorCommand cmd) {
        {
            std::lock_guard<std::mutex> lock(coord_cmd_mutex_);
            coord_cmds_.push_back(std::move(cmd));
        }
        coordinator_wake_.notify();
    }

    bool finished_run() const noexcept {
        if (recorder_ && recorder_->overflow_failed()) return true;
        std::lock_guard<std::mutex> lock(scheduler_mutex_);
        return terminal_event_.has_value();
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
        coordinator_wake_.notify();
    }

    RunResult run() {
        step_slices_.resize(worker_count_);
        if (limits_.profile) {
            std::vector<std::atomic<std::uint64_t>> tmp(image_.functions.size());
            function_steps_atomics_.swap(tmp);
        }

        std::thread coordinator([this]() { coordinator_loop(); });
        std::vector<std::thread> workers;
        workers.reserve(worker_count_);
        for (std::size_t w = 0; w < worker_count_; ++w) {
            workers.emplace_back([this, w]() { worker_loop(w); });
        }

        for (auto& th : workers) {
            if (th.joinable()) th.join();
        }
        coordinator_wake_.notify();
        if (coordinator.joinable()) coordinator.join();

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

        if (recorder_) {
            recorder_->record(ParallelTraceEvent{
                0, ParallelEventKind::RunResultHeader, 1, 0, 0,
                final_ev.status, static_cast<std::uint64_t>(step_budget_.consumed_approx()),
                0, {}});
            recorder_->finish();
        }

        RunResult out;
        out.completed = (final_ev.kind == Event::Kind::Completed);
        out.status = final_ev.status;
        out.trap = final_ev.trap;
        out.steps = step_budget_.consumed_approx();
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
            e.fn = t.frame_stack.empty() ? t.entry_function : t.frame_stack.current().function;
            e.blk = t.frame_stack.empty() ? 0 : t.frame_stack.current().current_block;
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
                    << " fn=" << r.fn << " block=" << r.blk << "\n";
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
    std::unique_ptr<SchedulerMetrics> owned_metrics_ptr_;

    WorkStealingPool pool_;
    TaskSlab<ParallelTask> tasks_;
    MutatorRendezvous rendezvous_;
    BatchedStepBudget step_budget_;
    RegionTracker regions_;

    std::unique_ptr<TierCache> owned_tier_cache_;
    TierCache* tier_cache_ = nullptr;

    ParallelTraceRecorder* recorder_ = nullptr;
    ParallelTraceReplayer* replayer_ = nullptr;

    // Level 2 mutex guarding scheduler objects, scopes, timers, replay_waiters_, terminal_event_.
    mutable std::mutex scheduler_mutex_;
    TaskKey root_key_{};
    std::atomic<std::uint64_t> next_scope_id_{1};
    std::atomic<std::uint64_t> next_lock_id_{1};
    std::atomic<std::uint64_t> next_task_handle_{1};
    std::atomic<std::uint64_t> next_host_sequence_{1};
    std::atomic<std::uint64_t> next_parallel_item_id_{1};
    std::atomic<std::uint64_t> next_region_token_{1};

    std::unordered_map<std::uint64_t, std::unique_ptr<ScopeNode>> scopes_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ChannelState>> channels_;
    std::unordered_map<std::uint64_t, std::shared_ptr<TimerState>> timers_;
    std::unordered_map<std::uint64_t, std::shared_ptr<GuardState>> guards_;
    std::unordered_map<std::uint64_t, std::shared_ptr<StartedRequestState>> started_requests_;
    std::unordered_map<std::uint64_t, TaskKey> pending_ordinary_host_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ParallelItemState>> parallel_items_;
    std::vector<TaskKey> replay_waiters_;
    std::vector<std::uint64_t> safepoint_container_roots_;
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
    std::vector<WorkerScratch> worker_scratches_;
    std::vector<std::unique_ptr<LocalStepSlice>> step_slices_;

    // Coordinator command queue & tracking.
    CoordinatorWakeWork coordinator_wake_;
    std::mutex coord_cmd_mutex_;
    std::vector<CoordinatorCommand> coord_cmds_;
    std::unordered_map<std::uint64_t, CoordinatorCommand> pending_seq_info_;

    // Counters.
    std::atomic<std::size_t> active_workers_{0};
    std::atomic<std::uint64_t> host_requests_{0};
    std::atomic<std::uint64_t> peak_tasks_{0};
    std::atomic<std::uint64_t> queued_messages_{0};
    std::atomic<std::uint64_t> peak_queued_{0};
    std::atomic<std::size_t> pending_started_count_{0};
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
