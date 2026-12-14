#include "machine.hpp"
#include "observable_stream.hpp"
#include "resident_spawn_authority.hpp"
#include "resident_fifo_authority.hpp"
#include "providers.hpp"

#include "addressable.hpp"
#include "graph_device.hpp"
#include "gc_journal.hpp"
#include "heap.hpp"
#include "heap_roots.hpp"
#include "mark_probe.hpp"
#include "run_support.hpp"
#include "scalar_text.hpp"
#include "scoped_request_escrow.hpp"
#include "tier1.hpp"
#include "tier2.hpp"
#include "tier3.hpp"
#include "ui_layouts.hpp"

#ifndef NEURA_WASM_RUNTIME
#include "concurrent_object_mark_probe.hpp"
#include "driver.hpp"
#include "parallel_workers.hpp"
#include "private_array_transaction.hpp"
#include "private_heap_read_gate.hpp"
#include "rendezvous_roots.hpp"
#include "resident_heap_access.hpp"
#include "resident_turn_plan.hpp"
#include "worker_array_arena.hpp"
#include <exception>
#include <future>
#include "jit/tier3_native.hpp"
#ifdef NEURA_TEST_FRAME_HOOKS
#include "tier3_frame_liveness.hpp"
#include <sstream>
#endif
#endif
#include "lift/evaluate.hpp"
#include "nvr/format.hpp"
#include "nvr/names.hpp"

#include "kernel_binding.hpp"
#ifndef NEURA_WASM_RUNTIME
#include "platform/host_memory.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace neura::nvm {

std::string_view describe(TrapKind kind) {
    switch (kind) {
    case TrapKind::Program: return "program trap";
    case TrapKind::GraphOverflow: return "graph arithmetic overflow";
    case TrapKind::NonBinaryLane: return "output lane is not zero or one";
    case TrapKind::InvalidSelector: return "invalid exit selector";
    case TrapKind::UninitializedSlot: return "read of an uninitialized frame slot";
    case TrapKind::UninitializedField: return "read of an uninitialized field";
    case TrapKind::UninitializedGlobal: return "read of an uninitialized global";
    case TrapKind::InvalidHandle: return "invalid reference handle";
    case TrapKind::NilReference: return "nil class reference";
    case TrapKind::InvalidCast: return "invalid class cast";
    case TrapKind::ReferenceType: return "reference has an incompatible runtime type";
    case TrapKind::IndexOutOfBounds: return "index out of bounds";
    case TrapKind::InvalidText: return "text is not valid UTF-8";
    case TrapKind::InvalidCompletion: return "ill-typed host completion";
    case TrapKind::StepLimit: return "step limit exceeded";
    case TrapKind::FrameLimit: return "frame depth limit exceeded";
    case TrapKind::HeapLimit: return "heap limit exceeded";
    case TrapKind::HandleLimit: return "handle space exhausted";
    case TrapKind::TaskLimit: return "task limit exceeded";
    case TrapKind::MessageLimit: return "queued message limit exceeded";
    case TrapKind::RequestLimit: return "pending request limit exceeded";
    case TrapKind::InvalidTaskOperation: return "invalid task operation";
    case TrapKind::Deadlock: return "deadlock";
    case TrapKind::StackLimit: return "stack limit exceeded";
    case TrapKind::ReleasedStorage: return "released storage accessed";
    case TrapKind::InvalidRegion: return "invalid region operation";
    case TrapKind::HookRecursion: return "class hook recursion";
    case TrapKind::HookLimit: return "class hook nesting limit exceeded";
    case TrapKind::InvalidHook: return "invalid class hook operation";
    }
    return "trap";
}

int exit_status(const Trap& trap) {
    constexpr int illegal_instruction = 132;
    constexpr int abort = 134;
    constexpr int arithmetic_error = 136;
    constexpr int out_of_memory = 137;
    constexpr int segmentation_fault = 139;
    constexpr int cpu_time_exceeded = 152;
    switch (trap.kind) {
    case TrapKind::Program:
        switch (trap.reason) {
        case 1: return arithmetic_error;
        case 2: return segmentation_fault;
        case 3: return abort;
        case 4: return illegal_instruction;
        case 5: return abort;
        case 8: return abort;
        default: return illegal_instruction;
        }
    case TrapKind::InvalidCast:
    case TrapKind::HookRecursion:
    case TrapKind::Deadlock: return abort;
    case TrapKind::HookLimit: return segmentation_fault;
    case TrapKind::InvalidHook: return illegal_instruction;
    case TrapKind::UninitializedSlot:
    case TrapKind::UninitializedField:
    case TrapKind::UninitializedGlobal:
    case TrapKind::InvalidHandle:
    case TrapKind::NilReference:
    case TrapKind::IndexOutOfBounds:
    case TrapKind::FrameLimit:
    case TrapKind::StackLimit:
    case TrapKind::ReleasedStorage: return segmentation_fault;
    case TrapKind::GraphOverflow:
    case TrapKind::NonBinaryLane:
    case TrapKind::InvalidSelector:
    case TrapKind::ReferenceType:
    case TrapKind::InvalidText:
    case TrapKind::InvalidCompletion:
    case TrapKind::InvalidRegion:
    case TrapKind::InvalidTaskOperation: return illegal_instruction;
    case TrapKind::HeapLimit:
    case TrapKind::HandleLimit:
    case TrapKind::TaskLimit:
    case TrapKind::MessageLimit:
    case TrapKind::RequestLimit: return out_of_memory;
    case TrapKind::StepLimit: return cpu_time_exceeded;
    }
    return illegal_instruction;
}

namespace {

constexpr auto max_text_bytes = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());

std::string_view reason_text(std::uint32_t reason) {
    switch (reason) {
    case 1: return "source arithmetic failure";
    case 2: return "source bounds failure";
    case 3: return "explicit program failure";
    case 4: return "invalid dispatch";
    case 5: return "collection modified during iteration";
    case 8: return "absent optional value";
    default: return "undefined trap reason";
    }
}

} // namespace

std::string describe(const Trap& trap, const nvr::Image& image, bool include_indices) {
    if (trap.kind == TrapKind::Deadlock) return "deadlock: " + trap.detail;
    std::string text = trap.kind == TrapKind::Program
        ? std::string(reason_text(trap.reason)) + " (trap reason " + std::to_string(trap.reason) + ")"
        : std::string(describe(trap.kind));
    if (!trap.detail.empty()) {
        text += ": ";
        constexpr std::string_view hex = "0123456789abcdef";
        for (const auto c : trap.detail) {
            const auto byte = static_cast<unsigned char>(c);
            if (c == '\n') text += "\\n";
            else if (c == '\r') text += "\\r";
            else if (c == '\0') text += "\\0";
            else if (byte < 0x20U || byte == 0x7fU) {
                text += "\\x";
                text += hex[byte >> 4];
                text += hex[byte & 0xfU];
            }
            else text += c;
        }
    }
    if (trap.function == nvr::absent) {
        return text + " before entry";
    }
    if (include_indices)
        text += " in function " + std::to_string(trap.function) + " block " + std::to_string(trap.block);
    return text + location_suffix(trap_location(trap, image));
}

FrameLocation frame_location(const nvr::Image& image, std::span<const std::pair<std::uint32_t, std::uint32_t>> frames) {
    if (!image.source_map) return {};
    const auto& entries = *image.source_map;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const auto [function, block] = frames[index];
        const auto it = std::lower_bound(entries.begin(), entries.end(), std::make_pair(function, block),
                                         [](const nvr::SourceLocation& entry, const auto& key) {
                                             return std::make_pair(entry.function, entry.block) < key;
                                         });
        if (it != entries.end() && it->function == function && it->block == block) return {&*it, index != 0};
    }
    return {};
}

std::string location_suffix(const FrameLocation& location) {
    if (!location.at) return {};
    return (location.caller ? " called from " : " at ") + location.at->path + ":" + std::to_string(location.at->line) +
           ":" + std::to_string(location.at->column);
}

FrameLocation trap_location(const Trap& trap, const nvr::Image& image) {
    if (trap.function == nvr::absent) return {};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> frames{{trap.function, trap.block}};
    frames.insert(frames.end(), trap.callers.begin(), trap.callers.end());
    return frame_location(image, frames);
}

// Kernel arguments passed as a view into the heap entry instead of a packed
// copy, over the life of the process. Read by tests only; it decides nothing.
// Tests declare it themselves, so the public headers do not name it.
std::atomic<std::uint64_t> kernel_views_in_place{0};

namespace {

struct Fault {
    Trap trap;
    // The run has tasks and asked for a task dump on a trap: the dump is
    // written when the fault becomes the run's trap (State::trap), not when
    // it is raised, since a region that catches a fault and deoptimizes
    // has not trapped.
    bool dump = false;
};

bool checked_add(std::int64_t a, std::int64_t b, std::int64_t& result) {
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b)) {
        return false;
    }
    result = a + b;
    return true;
}

bool checked_multiply(std::int64_t a, std::int64_t b, std::int64_t& result) {
    if (a == 0 || b == 0) {
        result = 0;
        return true;
    }
    const auto magnitude = [](std::int64_t v) {
        return v < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(v) : static_cast<std::uint64_t>(v);
    };
    const auto ma = magnitude(a);
    const auto mb = magnitude(b);
    if (ma > std::numeric_limits<std::uint64_t>::max() / mb) {
        return false;
    }
    const auto product = ma * mb;
    constexpr auto max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if ((a < 0) != (b < 0)) {
        if (product > max + 1) {
            return false;
        }
        result = product == max + 1 ? std::numeric_limits<std::int64_t>::min()
                                    : -static_cast<std::int64_t>(product);
        return true;
    }
    if (product > max) {
        return false;
    }
    result = static_cast<std::int64_t>(product);
    return true;
}

// Whether a * b or a + b falls outside int64; otherwise `result` holds it.
// The compiler builtins decide exactly what checked_multiply and checked_add
// decide: whether the true result is representable.
bool multiply_overflows(std::int64_t a, std::int64_t b, std::int64_t& result) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, &result);
#else
    return !checked_multiply(a, b, result);
#endif
}

bool add_overflows(std::int64_t a, std::int64_t b, std::int64_t& result) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, &result);
#else
    return !checked_add(a, b, result);
#endif
}

std::uint64_t mask(unsigned width) {
    return width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
}

void validate_utf8_arguments(std::span<const std::string> arguments) {
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (!nvr::valid_utf8(arguments[i])) {
            throw std::invalid_argument("argument " + std::to_string(i + 1) + " is not valid UTF-8");
        }
    }
}

// The two kernels of the reference evaluator. Both visit nodes in order and
// each node's edges in stored order, add each product to the running sum, and
// stop at the first product or partial sum outside int64, returning that
// node before its activation is written. They differ only in speed:
//
// - Sparse skips a zero wire with a branch before multiplying, which pays
//   off when nearly every wire is zero, as in most integer circuits.
// - Dense multiplies every edge without a data-dependent branch, which pays
//   off when zeros are mixed with other values, as in float circuits, where
//   the branch above mispredicts.
//
// A zero wire contributes a zero product, which never overflows and leaves
// the sum unchanged, so skipping it changes nothing but the time taken.
// `zeros`, when given, counts the edges whose wire is zero.
template <bool Sparse, bool Count, bool FirstNodeCheckpoint = false>
std::optional<std::size_t> evaluate_kernel(const nvr::Graph& graph, std::span<std::int64_t> wires,
                                           std::uint64_t* zeros = nullptr,
                                           void (*checkpoint)(void*) noexcept = nullptr, void* context = nullptr) {
    for (std::size_t n = 0; n < graph.nodes.size(); ++n) {
        const auto& node = graph.nodes[n];
        std::int64_t sum = node.bias;
        for (const auto& edge : node.edges) {
            std::int64_t product = 0;
            if constexpr (Count) *zeros += wires[edge.source] == 0;
            if constexpr (Sparse) {
                // checked_multiply returns at once for a zero operand.
                if (!checked_multiply(wires[edge.source], edge.weight, product) || !checked_add(sum, product, sum)) {
                    return n;
                }
            } else {
                if (multiply_overflows(wires[edge.source], edge.weight, product) || add_overflows(sum, product, sum)) {
                    return n;
                }
            }
        }
        wires[graph.input_lanes + n] = node.activation == nvr::Activation::Relu ? std::max<std::int64_t>(0, sum) : sum;
        if constexpr (FirstNodeCheckpoint) if (n == 0) checkpoint(context);
    }
    return std::nullopt;
}

std::optional<std::size_t> evaluate_nodes(const nvr::Graph& graph, std::span<std::int64_t> wires) {
    return evaluate_kernel<true, false>(graph, wires);
}

#ifndef NEURA_WASM_RUNTIME
struct ScalarOperand {
    nvr::ValueKind kind;
    std::uint32_t index;
    unsigned width;
    std::uint64_t constant = 0;
};

struct ScalarGraphExit {
    std::uint32_t resume = nvr::absent;  // A poll or trap never advances the private cursor.
    std::vector<std::pair<std::uint32_t, ScalarOperand>> assignments;
};

constexpr std::size_t scalar_slice_max_slots = 128;

struct ScalarGraphBlock {
    struct Write {
        std::uint64_t value;
        std::uint64_t prior;
    };
    struct CopiedScalarArray {
        static constexpr std::size_t max_cells = PrivateArrayTransaction::max_cells;
        ScalarOperand index{};
        std::optional<ScalarOperand> replacement;
        std::array<std::uint64_t, max_cells> cells{};
        std::size_t size = 0;
        std::uint64_t selected_index = 0;
        std::optional<std::uint64_t> selected_value;
        std::optional<PrivateArrayTransaction> transaction;
    };
    struct RegionArrayBuild {
        WorkerArrayArena arena;
        std::array<ScalarOperand, WorkerArrayArena::max_cells> words{};
        std::uint32_t type = nvr::absent;
        ElementWidth width = ElementWidth::W1;
        std::size_t size = 0;
    };
    std::unique_ptr<CopiedScalarArray> copied_read;
    std::unique_ptr<RegionArrayBuild> region_array;
    // The worker can resolve only a detached scalar operand. No channel
    // handle, waiter identity, heap entry, or cancellation state crosses.
    std::optional<ScalarOperand> wake_payload;
    std::optional<std::uint64_t> wake_value;
    bool wake_read_prefix = false;
    std::optional<ScalarOperand> join_payload;
    std::optional<std::uint64_t> join_value;
    std::uint32_t join_exit = nvr::absent;
    const nvr::Graph* graph = nullptr;
    std::vector<std::int64_t> wires;
    std::vector<ScalarOperand> inputs;
    std::array<ScalarGraphExit, 8> exits;
    std::size_t exit_count = 0;
    std::optional<std::size_t> failed;
    std::array<Write, scalar_slice_max_slots> writes{};
    std::uint32_t proposed_exit = nvr::absent;
    std::uint32_t proposed_resume = nvr::absent;
    std::uint32_t block = 0;
    std::uint32_t selector = 0;
    unsigned selector_width = 0;
    bool contains_poll = false;
};

struct ScalarSliceJob {
    static constexpr std::size_t max_blocks = 4;
    static constexpr std::size_t max_slots = scalar_slice_max_slots;
    std::array<ScalarGraphBlock, max_blocks> blocks;
    std::array<std::size_t, max_blocks> execution_order{};
    std::array<std::uint64_t, max_slots> slots{};
    std::array<bool, max_slots> initialized{};
    std::size_t prepared = 0;
    std::size_t evaluated = 0;
    std::uint32_t cursor = 0;

    std::optional<std::uint64_t> read(const ScalarOperand& value, const ScalarGraphBlock& block) const {
        switch (value.kind) {
        case nvr::ValueKind::Slot:
            return initialized[value.index] ? std::optional{slots[value.index]} : std::nullopt;
        case nvr::ValueKind::Constant:
            return value.constant;
        case nvr::ValueKind::Lanes: {
            std::uint64_t bits = 0;
            for (unsigned bit = 0; bit < value.width; ++bit) {
                const auto lane = block.wires[block.graph->outputs[value.index + bit]];
                if (lane != 0 && lane != 1) return std::nullopt;
                bits |= static_cast<std::uint64_t>(lane) << bit;
            }
            return bits;
        }
        }
        return std::nullopt;
    }

    bool included(std::uint32_t target) const {
        return std::ranges::any_of(std::span(blocks).first(prepared),
                                   [target](const auto& block) { return block.block == target; });
    }

    void evaluate() { evaluate([] {}); }

    template<class FirstGraph>
    void evaluate(FirstGraph&& first_graph) { advance(max_blocks, first_graph); }

    // Execute only the detached portion allowed by this worker's tenure.
    // The copied slots and NVR cursor already encode the continuation; the
    // ordered results preserve the exact visited set across native migration.
    template<class FirstGraph>
    bool advance(std::size_t slice, FirstGraph&& first_graph,
                 const ParallelWorkers::Claim* region_tenure = nullptr) {
        std::array<bool, max_blocks> visited{};
        for (auto previous : std::span(execution_order).first(evaluated)) visited[previous] = true;
        while (evaluated < prepared) {
            std::size_t index = 0;
            while (index < prepared && blocks[index].block != cursor) ++index;
            if (index == prepared || visited[index]) return false;
            auto& block = blocks[index];
            std::size_t lane = 0;
            for (const auto& input : block.inputs) {
                const auto bits = read(input, block);
                if (!bits) return false;  // The authoritative read may trap.
                for (unsigned bit = 0; bit < input.width; ++bit)
                    block.wires[lane++] = static_cast<std::int64_t>((*bits >> bit) & 1U);
            }
            if (block.region_array) {
                auto& build = *block.region_array;
                std::array<std::uint64_t, WorkerArrayArena::max_cells> words;
                for (std::size_t word = 0; word < build.size; ++word) {
                    const auto value = read(build.words[word], block);
                    if (!value) return false;
                    words[word] = *value;
                }
                try {
                    if (region_tenure && build.width == ElementWidth::W8 && build.size >= 2) {
                        auto& arena = build.arena;
                        if (!arena.awaiting_wide_resume()) {
                            if (arena.begin_wide(*region_tenure, build.type, build.size) &&
                                arena.write_wide(*region_tenure, 0, words[0]) && arena.yield_wide(*region_tenure))
                                return true;
                        } else if (arena.resume_wide(*region_tenure)) {
                            for (std::size_t i = 1; i < build.size; ++i)
                                if (!arena.write_wide(*region_tenure, i, words[i])) return false;
                            if (!arena.seal_wide(*region_tenure)) return false;
                        }
                    } else {
                        build.arena.allocate(build.type, build.width, std::span(words).first(build.size));
                    }
                } catch (const std::bad_alloc&) {
                    // Optional staging must not become a language-level failure.
                }
                execution_order[evaluated++] = index;
                return false;
            }
            if (block.copied_read) {
                auto& array = *block.copied_read;
                const auto chosen = read(array.index, block);
                if (chosen && *chosen < array.size) {
                    array.selected_index = *chosen;
                    array.selected_value = array.cells[*chosen];
                    if (array.transaction && array.replacement) {
                        if (const auto value = read(*array.replacement, block))
                            array.transaction->write(static_cast<std::size_t>(*chosen), *value);
                    }
                }
                // No trap is synthesized by speculative work. The
                // authoritative VM handles every declined/bounds read.
                execution_order[evaluated++] = index;
                return false;
            }
            block.failed = evaluate_nodes(*block.graph, block.wires);
            execution_order[evaluated++] = index;
            if (evaluated == 1) first_graph();
            visited[index] = true;
            if (block.failed) return false;
            if (block.wake_payload) {
                block.wake_value = read(*block.wake_payload, block);
                return false;  // The authority owns the scheduler effect.
            }

            std::uint32_t selected = 0;
            for (unsigned bit = 0; bit < block.selector_width; ++bit) {
                const auto lane = block.wires[block.graph->outputs[block.selector + bit]];
                if (lane != 0 && lane != 1) return false;
                selected |= static_cast<std::uint32_t>(lane) << bit;
            }
            if (selected >= block.exit_count) return false;
            if (block.join_payload && selected == block.join_exit) {
                block.join_value = read(*block.join_payload, block);
                return false;  // Real frame return and plain join remain authority operations.
            }
            const auto& exit = block.exits[selected];
            if (exit.resume == nvr::absent) return false;
            for (std::size_t i = 0; i < exit.assignments.size(); ++i) {
                const auto& operand = exit.assignments[i].second;
                const auto value = read(operand, block);
                if (!value) return false;
                // A slot used only by the exit may not have been one of
                // the graph inputs. Retain that pre-state in the proposal.
                block.writes[i] = {*value, operand.kind == nvr::ValueKind::Slot ? slots[operand.index] : 0};
            }
            block.proposed_exit = selected;
            block.proposed_resume = exit.resume;
            if (!included(exit.resume)) return false;
            for (std::size_t i = 0; i < exit.assignments.size(); ++i) {
                const auto slot = exit.assignments[i].first;
                slots[slot] = block.writes[i].value;
                initialized[slot] = true;
            }
            cursor = exit.resume;
            if (--slice == 0) {
                if (evaluated == prepared) return false;
                for (std::size_t next = 0; next < prepared; ++next)
                    if (blocks[next].block == cursor) return !visited[next];
                return false;
            }
        }
        return false;
    }
};

// Owns the complete worker-side state. Workers can only acquire detached
// graph jobs via the bounded, per-run coordinator, not pointers to the VM.
class ScalarGraphPool {
public:
    ~ScalarGraphPool() { stop(); }

    bool start(unsigned fail_after) {
        try {
            for (std::size_t i = 0; i < workers_.size(); ++i) {
                if (i == fail_after) {
                    stop();
                    return false;
                }
                workers_[i] = std::jthread([this, i] { work(i); });
                ++starts_;
            }
            return true;
        } catch (const std::system_error&) {
            stop();
            return false;
        }
    }

    bool evaluate(ScalarSliceJob& first, ScalarSliceJob& second) {
        jobs_ = {&first, &second};
        entered_.store(0, std::memory_order_relaxed);
        completed_.store(0, std::memory_order_relaxed);
        gate_.store(Gate::Waiting, std::memory_order_relaxed);
        // Coordinator publication establishes happens-before for each job.
        if (!workers_domain_.submit(0) || !workers_domain_.submit(1)) {
            stop();
            return false;
        }
        wait_both(entered_);
        gate_.store(Gate::Run, std::memory_order_release);
        gate_.notify_all();
        wait_both(completed_);
        jobs_ = {};
        return true;
    }

    void stop() {
        if (std::exchange(stopped_, true)) return;
        gate_.store(Gate::Abort, std::memory_order_release);
        gate_.notify_all();
        workers_domain_.stop();
        for (auto& worker : workers_) {
            if (!worker.joinable()) continue;
            worker.join();
            ++stops_;
        }
        jobs_ = {};
    }

    unsigned starts() const { return starts_; }
    unsigned stops() const { return stops_; }

private:
    enum class Gate { Waiting, Run, Abort };

    static void wait_both(const std::atomic<unsigned>& count) {
        for (auto seen = count.load(std::memory_order_acquire); seen != 2;
             seen = count.load(std::memory_order_acquire)) count.wait(seen, std::memory_order_acquire);
    }

    void work(std::size_t worker) {
        while (const auto ticket = workers_domain_.take(worker)) {
            auto& job = *jobs_[ticket->payload];
            entered_.fetch_add(1, std::memory_order_release);
            entered_.notify_one();
            gate_.wait(Gate::Waiting, std::memory_order_acquire);
            if (gate_.load(std::memory_order_acquire) == Gate::Run)
                job.evaluate();
            workers_domain_.complete(worker, *ticket);
            // Publish results only after returning the lease. The two RMWs
            // form a release sequence so the authority sees both writes.
            completed_.fetch_add(1, std::memory_order_acq_rel);
            completed_.notify_one();
        }
    }

    ParallelWorkers workers_domain_{2, 2};
    std::array<std::jthread, 2> workers_;
    std::array<ScalarSliceJob*, 2> jobs_{};
    std::atomic<Gate> gate_{Gate::Waiting};
    std::atomic<unsigned> entered_ = 0;
    std::atomic<unsigned> completed_ = 0;
    unsigned starts_ = 0;
    unsigned stops_ = 0;
    bool stopped_ = false;
};

// Only this queue owns packet storage after submission. A generation from
// ParallelWorkers cannot name a newer packet in the same physical slot.
class QueuedScalarPool {
public:
    using Ticket = ParallelWorkers::Task;
    static constexpr std::size_t max_workers = 8;

    struct RootOffer {
        std::uint64_t serial;
        std::span<const ManagedRoot> ids; // Stable escrow metadata only, never frame/heap storage.
    };
    struct RootAcknowledgement {
        Ticket ticket;
        std::uint64_t serial;
    };
    struct RootFence {
        RendezvousRoots* world;
        std::array<std::optional<RootAcknowledgement>, max_workers> ordered;
        std::size_t width;
    };

    explicit QueuedScalarPool(const ScalarPairEvidence& options, bool overlap_probe = false,
                              std::size_t root_capacity = 0)
        : workers_domain_(options.queued_workers, options.queued_workers, ParallelWorkers::Ownership::StrictClaims),
          count_(options.queued_workers), hold_(options.verify_initial_worker_barrier),
          late_(options.verify_late_result), wait_(options.verify_wait_for_result),
          overlap_probe_(overlap_probe), native_yield_(options.yield_overlapping_scalar_prefixes),
          force_steal_(options.verify_scalar_steal), verify_claim_(options.verify_scalar_claim_isolation),
          region_tenure_(options.verify_worker_wide_tenure),
          root_world_(root_capacity ? std::make_unique<RendezvousRoots>(count_, root_capacity) : nullptr) {
        if (verify_claim_ && count_ != 1) throw std::invalid_argument("claim isolation probe needs one worker");
    }
    ~QueuedScalarPool() { stop(); }

    bool start(unsigned fail_after) {
        try {
            for (std::size_t i = 0; i < count_ && i != fail_after; ++i) {
                workers_[i] = std::jthread([this, i] { work(i); });
                ++starts_;
            }
        } catch (const std::system_error&) {
            // Stop even if a previous native worker is already parked.
        }
        if (starts_ != count_) {
            stop();
            return false;
        }
        return true;
    }

    std::optional<Ticket> submit(std::unique_ptr<ScalarSliceJob> job, std::optional<RootOffer> offer = {}) {
        std::unique_lock lock(mutex_);
        for (std::size_t i = 0; i < count_; ++i) {
            auto& slot = slots_[i];
            if (slot.ticket) continue;
            const auto ticket = workers_domain_.submit(i);
            if (!ticket) return std::nullopt;
            slot.ticket = ticket;
            slot.root_offer = hold_ && root_world_ ? offer : std::nullopt;
            slot.job = std::move(job);
            slot.force_late = late_ && jobs_ == 0;
            ++jobs_;
            if (slot.force_late) ready_.wait(lock, [&] { return slot.running; });
            return ticket;
        }
        return std::nullopt;
    }

    unsigned await_first_graphs() {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return checkpoints_ == count_; });
        return actual_graphs_;
    }

    std::optional<RootFence> root_fence() {
        std::lock_guard lock(mutex_);
        if (!root_world_ || !hold_ || stopping_ || actual_graphs_ != count_ ||
            checkpoints_ != count_ || active_ != count_) return std::nullopt;
        if (std::ranges::any_of(std::span(root_acks_).first(count_),
                [](const auto& ack) { return !ack; })) return std::nullopt;
        return RootFence{root_world_.get(), root_acks_, count_};
    }

    // Called by the sole reference authority after RendezvousRoots::collect
    // has returned and the actual serial sweep lease is no longer held.
    void witnessed_root_cut() {
        std::lock_guard lock(mutex_);
        if (!root_world_ || !hold_ || stopping_ || active_ != count_) std::terminate();
        root_cut_retired_ = true;
    }

    void release_initial_wave() {
        std::unique_lock lock(mutex_);
        if (!hold_ || jobs_ != count_) return;
        // Verification only: let reference turns proceed while a partial
        // wave queues. Hold leases even if those turns revoke old jobs so
        // all worker entries can be observed before opening the gate.
        ready_.wait(lock, [&] { return active_ == count_; });
        hold_ = false;
        ready_.notify_all();
    }

    std::unique_ptr<ScalarSliceJob> claim(Ticket ticket, bool eligible) {
        std::unique_lock lock(mutex_);
        if (ticket.payload >= count_) return {};
        auto& slot = slots_[ticket.payload];
        if (slot.ticket != ticket) return {};
        if (eligible && wait_ && !hold_ && !slot.force_late)
            ready_.wait(lock, [&] { return slot.ready; });
        if (slot.ready) {
            auto job = eligible ? std::move(slot.job) : nullptr;
            slot = {};
            if (job) ++acquired_;
            return job;
        }
        // The real task is about to run, so its detached job may no longer
        // be accepted. Its packet cannot be released while a worker owns it.
        slot.revoked = true;
        ready_.notify_all();
        return {};
    }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            if (std::exchange(stopping_, true)) return;
            ready_.notify_all();
        }
        workers_domain_.stop();
        for (auto& worker : workers_) {
            if (!worker.joinable()) continue;
            worker.join();
            ++stops_;
        }
        for (auto& slot : slots_) slot = {};
    }

    unsigned starts() const { return starts_; }
    unsigned root_resumptions() const noexcept { return root_resumed_.load(std::memory_order_relaxed); }
    unsigned stops() const { return stops_; }
    unsigned acquired() const { return acquired_; }
    unsigned late() const { return dropped_; }
    unsigned peak() const { return peak_; }
    unsigned evaluated() const { return evaluated_; }
    // Read only after stop() joined every worker.
    unsigned native_yields() const { return native_yields_; }
    unsigned native_steals() const { return native_steals_; }
    unsigned verified_steals() const { return verified_steals_; }
    unsigned rejected_legacy() const { return rejected_legacy_; }
    unsigned rejected_stale_same_worker() const { return rejected_stale_same_worker_; }

private:
    struct Slot {
        std::optional<Ticket> ticket;
        std::unique_ptr<ScalarSliceJob> job;
        bool running = false;
        bool ready = false;
        bool revoked = false;
        bool force_late = false;
        std::optional<std::size_t> yielded_from;
        std::optional<RootOffer> root_offer;
    };

    void work(std::size_t worker) {
        while (const auto claim = workers_domain_.take_claim(worker)) {
            const auto& ticket = claim->task();
            auto& slot = slots_[ticket.payload];
            ScalarSliceJob* job = nullptr;
            bool request_yield = false, migrated = false, proves_steal = false;
            {
                std::unique_lock lock(mutex_);
                if (slot.ticket != ticket || !slot.job) std::terminate();
                if (verify_claim_) {
                    // Deliberate boundary probe on the actual native job,
                    // with a valid stable task ID but the wrong authority.
                    if (workers_domain_.complete(worker, ticket) ||
                        workers_domain_.arm_wait(worker, ticket) ||
                        workers_domain_.submit_local(worker, ticket.payload)) std::terminate();
                    rejected_legacy_ += 3;
                    if (slot.yielded_from == worker) {
                        if (!prior_probe_claim_ || prior_probe_claim_->task() != ticket ||
                            workers_domain_.complete_claim(worker, *prior_probe_claim_) ||
                            workers_domain_.yield_local(worker, *prior_probe_claim_)) std::terminate();
                        prior_probe_claim_.reset();
                        ++rejected_stale_same_worker_;
                    }
                }
                slot.running = true;
                peak_ = std::max(peak_, ++active_);
                if (slot.yielded_from) {
                    migrated = *slot.yielded_from != worker;
                    proves_steal = migrated && proof_ticket_ == ticket;
                    if (proves_steal) proof_claimed_ = true;
                }
                request_yield = native_yield_ && !slot.yielded_from;
                ready_.notify_all();
                ready_.wait(lock, [&] {
                    return stopping_ || ((!hold_ || overlap_probe_) && (!slot.force_late || slot.revoked));
                });
                if (!stopping_ && (!slot.revoked || slot.force_late)) job = slot.job.get();
            }
            const auto already_evaluated = job ? job->evaluated : 0;
            if (job) {
                struct RootAdmission {
                    RendezvousRoots* world;
                    std::size_t worker;
                    bool active;
                    ~RootAdmission() { if (active) world->finish(worker); }
                } roots{root_world_.get(), worker, static_cast<bool>(slot.root_offer)};
                if (roots.active && !roots.world->enter(worker)) std::terminate();
                bool reached_checkpoint = false;
                const auto checkpoint = [&](bool graph_ran) {
                    reached_checkpoint = true;
                    std::unique_lock lock(mutex_);
                    if (!hold_) return;
                    bool parked_roots = false;
                    if (graph_ran && roots.active) {
                        const auto offered = *slot.root_offer;
                        if (!offered.serial || !claim->initial_tenure() || root_acks_[worker]) std::terminate();
                        lock.unlock();  // Never sleep for a root lease under the pool lock.
                        if (!roots.world->park(worker, offered.ids)) std::terminate();
                        roots.active = false;
                        lock.lock();
                        root_acks_[worker] = RootAcknowledgement{ticket, offered.serial};
                        parked_roots = true;
                    } else if (roots.active) {
                        lock.unlock();
                        roots.world->finish(worker);
                        roots.active = false;
                        lock.lock();
                    }
                    ++checkpoints_;
                    if (graph_ran) ++actual_graphs_;
                    ready_.notify_all();
                    ready_.wait(lock, [&] { return !hold_ || stopping_; });
                    const auto positive_resume = parked_roots && root_cut_retired_ && !stopping_;
                    lock.unlock();
                    if (parked_roots) {
                        // If a collector lease were still live, enter would
                        // wait. Drop the registry snapshot before the copied
                        // scalar job can leave its actual first-graph poll.
                        if (!roots.world->enter(worker)) std::terminate();
                        roots.active = true;
                        if (positive_resume) root_resumed_.fetch_add(1, std::memory_order_relaxed);
                    }
                };
                const auto on_first_graph = [&] {
                    if (overlap_probe_) checkpoint(true);
                };
                const bool more = job->advance(request_yield ? 1 : ScalarSliceJob::max_blocks, on_first_graph,
                                               region_tenure_ ? &*claim : nullptr);
                if (overlap_probe_ && !reached_checkpoint && already_evaluated == 0)
                    checkpoint(false);  // A declined candidate cannot stall the initial proof.
                if (more) {
                    std::unique_lock lock(mutex_);
                    // Same lock order as submit(): pool publication mutex,
                    // then coordinator. Once yielded, no touches to job/slot.
                    if (!stopping_ && !slot.revoked && workers_domain_.yield_local(worker, *claim)) {
                        slot.yielded_from = worker;
                        if (verify_claim_) prior_probe_claim_ = *claim;
                        slot.running = false;
                        --active_;
                        ++native_yields_;
                        if (force_steal_ && !proof_ticket_) {
                            proof_ticket_ = ticket;
                            // A peer must take this exact queued ticket.
                            // Stop releases the proof even if admission ends.
                            ready_.wait(lock, [&] { return proof_claimed_ || stopping_; });
                        }
                        continue;
                    }
                    const auto finish_here = !stopping_ && !slot.revoked;
                    lock.unlock();
                    if (finish_here) job->evaluate();
                }
            }
            if (!workers_domain_.complete_claim(worker, *claim)) std::terminate();
            {
                std::lock_guard lock(mutex_);
                --active_;
                if (job) {
                    evaluated_ += static_cast<unsigned>(job->evaluated);
                    if (migrated && job->evaluated > already_evaluated) {
                        ++native_steals_;
                        if (proves_steal) ++verified_steals_;
                    }
                }
                if (slot.revoked) {
                    if (job) ++dropped_;
                    slot = {};
                } else {
                    slot.ready = true;
                }
                ready_.notify_all();
            }
        }
    }

    ParallelWorkers workers_domain_;
    const std::size_t count_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::array<Slot, max_workers> slots_;
    std::array<std::jthread, max_workers> workers_;
    bool hold_;
    const bool late_;
    const bool wait_;
    const bool overlap_probe_;
    const bool native_yield_;
    const bool force_steal_;
    const bool verify_claim_;
    const bool region_tenure_;
    std::unique_ptr<RendezvousRoots> root_world_;
    std::array<std::optional<RootAcknowledgement>, max_workers> root_acks_{};
    bool root_cut_retired_ = false;
    std::atomic<unsigned> root_resumed_{0};
    // The isolation probe is limited to one worker and one live packet.
    std::optional<ParallelWorkers::Claim> prior_probe_claim_;
    unsigned rejected_legacy_ = 0;
    unsigned rejected_stale_same_worker_ = 0;
    std::optional<Ticket> proof_ticket_;
    bool proof_claimed_ = false;
    unsigned native_yields_ = 0;
    unsigned native_steals_ = 0;
    unsigned verified_steals_ = 0;
    unsigned checkpoints_ = 0;
    unsigned actual_graphs_ = 0;
    bool stopping_ = false;
    unsigned active_ = 0;
    unsigned jobs_ = 0;
    unsigned acquired_ = 0;
    unsigned peak_ = 0;
    unsigned dropped_ = 0;
    unsigned evaluated_ = 0;
    unsigned starts_ = 0;
    unsigned stops_ = 0;
};
#endif

std::span<std::int64_t> lanes(std::vector<std::int64_t>& storage, std::size_t count) {
    if (storage.size() < count) storage.resize(count);
    return std::span(storage).first(count);
}

std::optional<std::size_t> evaluate_loaded_outputs(const nvr::Graph& graph, std::span<std::int64_t> wires,
                                                   std::span<std::int64_t> outputs) {
    if (const auto failed = evaluate_nodes(graph, wires)) return failed;
    for (std::size_t i = 0; i < graph.outputs.size(); ++i) {
        outputs[i] = wires[graph.outputs[i]];
    }
    return std::nullopt;
}

} // namespace

namespace detail {

std::optional<std::size_t> evaluate_resident_graph(
        const nvr::Graph& graph, std::span<std::int64_t> wires,
        void (*checkpoint)(void*) noexcept, void* context) noexcept {
    return evaluate_kernel<true, false, true>(graph, wires, nullptr, checkpoint, context);
}

} // namespace detail

std::optional<std::size_t> evaluate_graph(const nvr::Graph& graph, std::vector<std::int64_t>& wires) {
    wires.resize(detail::add_elements(graph.input_lanes, graph.nodes.size(), wires.max_size()));
    return evaluate_nodes(graph, wires);
}

std::optional<std::size_t> evaluate_outputs(const nvr::Graph& graph, std::span<const std::int64_t> inputs,
                                            std::vector<std::int64_t>& scratch, std::span<std::int64_t> outputs) {
    // Every graph wire is overwritten before it is read. Keep the scratch
    // at its largest size when alternating between different graphs.
    auto wires = lanes(scratch, std::size_t{graph.input_lanes} + graph.nodes.size());
    std::ranges::copy(inputs, wires.begin());
    return evaluate_loaded_outputs(graph, wires, outputs);
}

// The code of NEURA_TIER_CHECK=2 (tier_shadow.inc) runs only when a run has a
// shadow: it is kept out of line and apart from the hot code, so that the
// paths it hooks into compile as they would without it.
#if defined(__GNUC__) || defined(__clang__)
#define NEURA_SHADOW_PATH [[gnu::cold, gnu::noinline]]
#else
#define NEURA_SHADOW_PATH
#endif

class Execution::State {
    struct ParallelItem;
#ifndef NEURA_WASM_RUNTIME
    struct ScalarCandidate;
    struct OverlappingEscrowSlot;
    struct OverlappingEscrowState;
#endif

    struct ScopedStepBudget {
        std::uint64_t scope = 0;
        std::uint64_t remaining = 0;
        bool cleanup_open = false;
    };
    using ScopedStepBudgets = std::array<ScopedStepBudget, 8>;

public:
    State(const nvr::Image& image, std::span<const std::string> arguments, RunLimits limits,
          std::optional<std::uint32_t> entry = {}, ResidentSpawnAuthority* replay = nullptr,
          ResidentFifoAuthority* fifo_trace = nullptr)
        : image_(image), types_(image), limits_(limits), ceiling_steps_(limits.max_steps), resident_spawn_authority_(replay),
          resident_fifo_authority_(fifo_trace), entry_(entry) {
        check_device();
        check_task_settings();
        setup_tier();
        if (entry_) validate_entry_arguments(image, *entry_, arguments);
        else validate_utf8_arguments(arguments);
        arguments_.assign(arguments.begin(), arguments.end());
        if (resident_spawn_authority_) resident_spawn_authority_->attach(image_, arguments_);
        if (resident_fifo_authority_) resident_fifo_authority_->attach(image_, arguments_);
        plan_shadow(true);
        if (limits_.observable_stream) {
            observable_waits_ = std::make_unique<std::map<std::uint64_t, std::uint64_t>>();
            limits_.observable_stream->attach();
        }
    }

    State(const nvr::Image& image, std::uint32_t function, std::span<const std::uint64_t> arguments, RunLimits limits)
        : image_(image), types_(image), limits_(limits), ceiling_steps_(limits.max_steps), start_function_(function) {
        check_device();
        check_task_settings();
        setup_tier();
        validate_call_arguments(image, function, arguments);
        start_arguments_.assign(arguments.begin(), arguments.end());
        plan_shadow(true);
    }

    // An isolated parallel item: one call of `item.function` on the item's
    // argument, with the starting run's transferable constants as globals,
    // its own heap, and no scheduler. See run_item. `shadowed`: the run
    // that started it has a shadow (NEURA_TIER_CHECK=2), and so does it.
    State(const nvr::Image& image, RunLimits limits, const ParallelItem& item, bool shadowed)
        : image_(image), types_(image), limits_(limits), ceiling_steps_(limits.max_steps), start_function_(item.function), item_(&item) {
        setup_tier();
        plan_shadow(shadowed);
    }

    ~State() {
        if (resident_spawn_authority_ && !finished_) resident_spawn_authority_->abandon();
        if (resident_fifo_authority_ && !finished_) resident_fifo_authority_->abandon();
        if (limits_.observable_stream && !finished_) limits_.observable_stream->abandon();
#ifndef NEURA_WASM_RUNTIME
        stop_resident_scope();
        stop_reference_native_workers();
        stop_exclusive_scalar_pool();
        stop_queued_scalars();
        stop_scalar_pool();
        stop_parallel_workers();
        if (mark_probe_) finish_mark_probe(true);
        concurrent_object_probe_.reset();
        restore_all_persistent_hosts();
        if (gc_journal_) {
            gc_journal_->finish_epoch();
            if (times_) {
                const auto& c = gc_journal_->counts();
                std::fprintf(stderr,
                             "tier: gc-journal epochs %llu, writes %llu, recorded %llu, overflows %llu, rejected %llu, completed logs %llu\n",
                             static_cast<unsigned long long>(c.epochs), static_cast<unsigned long long>(c.writes),
                             static_cast<unsigned long long>(c.recorded), static_cast<unsigned long long>(c.overflows),
                             static_cast<unsigned long long>(c.rejected), static_cast<unsigned long long>(c.completed));
            }
        }
#ifdef NEURA_TEST_FRAME_HOOKS
        if (frame_replay_) {
            std::fprintf(stderr, "frame-recovery-summary {\"captured\":%u,\"forced\":%llu,\"omitted\":%llu}\n",
                         frame_replay_reports_ + frame_replay_entry_reports_,
                         static_cast<unsigned long long>(frame_replay_events_),
                         static_cast<unsigned long long>(frame_replay_omitted_));
        }
#endif
#endif
        stop_tracking_heap();
        // A shadow's tier steps are not the run's (NEURA_TIER_CHECK=2).
        if (tier_ && !shadow_role_) {
            tier_->add_steps(tier_steps_);
            flush_reference_steps();
            flush_region_events();
        }
    }

    void setup_scoped_app_budgets() {
        if (!limits_.scoped_app_request_steps) {
            if (limits_.scoped_app_receive_import != nvr::absent || limits_.scoped_app_checkpoint_margin ||
                limits_.scoped_app_cleanup_steps || limits_.scoped_app_credit_lanes)
                throw std::invalid_argument("scoped App checkpoint policy requires a positive request budget");
            return;
        }
#ifdef NEURA_WASM_RUNTIME
        throw std::invalid_argument("scoped App step budgets require a native reference execution");
#endif
        if (!limits_.host_scope_tracking || !image_.transferable_layouts || !image_.callbacks.empty() ||
            image_.native_library || item_ || start_function_ || entry_ || limits_.tier != 0 ||
            limits_.jit != jit::Mode::Off || limits_.graph_device || limits_.scalar_pair_evidence ||
            limits_.worker_heap_read_evidence || limits_.parallel_workers != 1 || limits_.tier_shadow || tier_shadow_enabled() ||
            limits_.chooser || limits_.observer || limits_.schedule || limits_.channel_commit_observer ||
            limits_.join_commit_observer || !limits_.host_modes || limits_.background_heap_release ||
            limits_.verify_background_mark || limits_.scoped_app_request_steps > ceiling_steps_ ||
            limits_.scoped_app_receive_import >= image_.imports.size() ||
            limits_.scoped_app_receive_import >= limits_.host_modes->size() ||
            (*limits_.host_modes)[limits_.scoped_app_receive_import] != 2) {
            throw std::invalid_argument("scoped App step budgets require a private Tier-0 reference run");
        }
        if (limits_.scoped_app_cleanup_steps >= limits_.scoped_app_request_steps ||
            limits_.scoped_app_checkpoint_margin > limits_.scoped_app_request_steps - limits_.scoped_app_cleanup_steps ||
            (limits_.scoped_app_checkpoint_margin && !limits_.scoped_app_cleanup_steps))
            throw std::invalid_argument("scoped App cleanup reserve or checkpoint margin is outside its request budget");
        if (limits_.scoped_app_credit_lanes &&
            (limits_.scoped_app_credit_lanes != limits_.max_pending_requests ||
             limits_.scoped_app_credit_lanes > 8))
            throw std::invalid_argument("scoped App credits need bounded exact Receive lanes");
        // These operations can charge detached steps or outlive the
        // structured receipt; neither belongs to this initial profile.
        using Op = nvr::SchedulerOp;
        for (const auto& function : image_.functions) for (const auto& block : function.blocks)
            for (const auto& exit : block.exits)
                if (exit.kind == nvr::ExitKind::Scheduler && (nvr::is_request_operation(exit.scheduler) ||
                    nvr::selects_a_request(image_, exit) || exit.scheduler == Op::ParallelStart ||
                    exit.scheduler == Op::ParallelFinish))
                    throw std::invalid_argument("scoped App step budgets do not support detached execution or started I/O");
        scoped_step_budgets_ = std::make_unique<ScopedStepBudgets>();
    }

    void setup_concurrent_object_probe() {
        if (!limits_.verify_concurrent_object_mark) return;
#ifdef NEURA_WASM_RUNTIME
        throw std::invalid_argument("concurrent object mark verification needs a native interpreter");
#else
        using Kind = nvr::ExitKind;
        using Op = nvr::StateOp;
        // Positive allowlist: anything with another route to managed
        // writes, object identities/aliases or retention is ineligible.
        if (item_ || image_.native_library || !image_.callbacks.empty() || !image_.imports.empty() ||
            !image_.kernels.empty() || limits_.tier != 0 || limits_.jit != jit::Mode::Off || limits_.tier_shadow || limits_.graph_device ||
            limits_.parallel_workers != 1 || limits_.background_heap_release || limits_.verify_background_mark ||
            limits_.chooser || limits_.observer || limits_.schedule || limits_.block_observer ||
            limits_.channel_commit_observer || limits_.join_commit_observer ||
            limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence || limits_.reference_pair_reservation ||
            limits_.host_scope_tracking || limits_.scoped_app_request_steps || limits_.scoped_app_cleanup_steps ||
            limits_.scoped_app_checkpoint_margin || limits_.scoped_app_receive_import != nvr::absent ||
            limits_.scoped_app_credit_lanes || limits_.observable_stream ||
            limits_.keep_regions_at_end || tier_shadow_enabled() || tier_check_enabled() ||
            std::getenv("NEURA_VERIFY_VM_ROOTS") || std::getenv("NEURA_EXPERIMENT_GC_JOURNAL"))
            throw std::invalid_argument("concurrent object mark verification requires an isolated tier-0 object image, --jit=off, and no host or native operations");
        for (const auto& function : image_.functions) for (const auto& block : function.blocks)
            for (const auto& exit : block.exits) {
                switch (exit.kind) {
                case Kind::Continue: case Kind::Call: case Kind::Return: case Kind::Trap: case Kind::MessageTrap:
                    continue;
                case Kind::Scheduler:
                    switch (exit.scheduler) {
                    case nvr::SchedulerOp::ScopeEnter: case nvr::SchedulerOp::ScopeExit:
                    case nvr::SchedulerOp::Join: case nvr::SchedulerOp::IsFinished:
                        continue;
                    case nvr::SchedulerOp::Spawn: {
                        // The compiler passes a managed closure even for a
                        // no-capture spawn. A verified fieldless envelope
                        // cannot transfer a graph before or after this cut.
                        const auto leaf_argument = [&](const auto& arg) {
                            const auto& t = type(arg.type);
                            if (!nvr::is_reference(t.kind)) return true;
                            if (t.kind != nvr::TypeKind::Object || !nvr::is_transferable(image_, arg.type)) return false;
                            for (std::uint32_t layout = 0; layout < image_.layouts.size(); ++layout)
                                if (types_.derives(layout, t.reference) && !image_.layouts[layout].fields.empty())
                                    return false;
                            return true;
                        };
                        const auto& callee = image_.functions[exit.target];
                        if (std::ranges::all_of(exit.arguments, leaf_argument) && callee.more_results.empty() &&
                            !nvr::is_reference(type(callee.result_type).kind)) continue;
                        break;
                    }
                    default: break;
                    }
                    throw std::invalid_argument("unsupported scheduler operation in concurrent object mark verification");
                case Kind::State:
                    switch (exit.operation) {
                    case Op::AllocateObject: case Op::WriteField: case Op::ReadField:
                    case Op::ReadTag: case Op::FreeObject: case Op::ReadGlobal: case Op::WriteGlobal:
                    case Op::ClassIs: case Op::ClassCast:
                        continue;
                    default: break;
                    }
                    [[fallthrough]];
                default:
                    throw std::invalid_argument("unsupported state operation in concurrent object mark verification");
                }
            }
        try {
            concurrent_object_probe_ = std::make_unique<detail::ConcurrentObjectMarkProbe>(detail::ConcurrentEdgeCards::max_cards);
        } catch (const std::bad_alloc&) {
            std::fputs("gc-object-shadow: disabled (initial bounded allocation failed)\n", stderr);
        }
#endif
    }

    // Tier 1 runs without a graph device, below the process's ceiling. A
    // run without a shared cache keeps its own and gives it to its parallel
    // items.
    void setup_tier() {
        setup_concurrent_object_probe();
        setup_scoped_app_budgets();
        // Setting up an execution is part of loading for --tier-stats.
        time_as(TierTimes::Category::Load);
#ifndef NEURA_WASM_RUNTIME
        if (const auto* mode = std::getenv("NEURA_VERIFY_VM_ROOTS"); mode && std::string_view(mode) == "1") {
            if (item_ || limits_.parallel_workers != 1 || limits_.graph_device ||
                limits_.background_heap_release || limits_.verify_background_mark ||
                limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence ||
                limits_.tier_shadow || tier_shadow_enabled() || tier_check_enabled()) {
                throw std::invalid_argument("NEURA_VERIFY_VM_ROOTS requires a serial interpreter without device or shadow execution");
            }
            verify_vm_roots_ = true;
        }
        if (const auto* mode = std::getenv("NEURA_VERIFY_H1_HOST_ROOTS"); mode && std::string_view(mode) == "1") {
            if (!verify_vm_roots_ || limits_.tier != 0 || limits_.jit != jit::Mode::Off ||
                !image_.transferable_layouts || image_.native_library || !image_.callbacks.empty() ||
                std::getenv("NEURA_EXPERIMENT_GC_JOURNAL"))
                throw std::invalid_argument("NEURA_VERIFY_H1_HOST_ROOTS requires NEURA_VERIFY_VM_ROOTS, task tier 0, --jit=off, and no native callbacks");
            for (const auto& function : image_.functions) for (const auto& block : function.blocks)
                for (const auto& exit : block.exits)
                    if (exit.kind == nvr::ExitKind::Scheduler && nvr::is_request_operation(exit.scheduler))
                        throw std::invalid_argument("NEURA_VERIFY_H1_HOST_ROOTS does not support started requests");
            verify_h1_host_roots_ = true;
        }
        if (const auto* mode = std::getenv("NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT"); mode && std::string_view(mode) == "1") {
            if (!verify_h1_host_roots_ || limits_.observer || limits_.chooser || limits_.schedule ||
                limits_.task_dump || limits_.block_observer || limits_.join_commit_observer ||
                limits_.channel_commit_observer || limits_.reference_pair_reservation || limits_.observable_stream ||
                limits_.scoped_app_request_steps || limits_.scoped_app_credit_lanes || !limits_.host_scope_tracking ||
                (limits_.host_modes && std::ranges::any_of(*limits_.host_modes, [](auto mode) { return mode > 2; })))
                throw std::invalid_argument("persistent HostWait custody requires the H1 root audit and private tracked FIFO scopes without callbacks");
            for (const auto& function : image_.functions) for (const auto& block : function.blocks)
                for (const auto& exit : block.exits) {
                    if (exit.kind == nvr::ExitKind::Scheduler) {
                        using Op = nvr::SchedulerOp;
                        if (exit.scheduler != Op::ScopeEnter && exit.scheduler != Op::ScopeExit &&
                            exit.scheduler != Op::Spawn && exit.scheduler != Op::Join && exit.scheduler != Op::IsFinished &&
                            exit.scheduler != Op::ScopeCancel && exit.scheduler != Op::ScopeSetDeadline &&
                            exit.scheduler != Op::TaskCancelled)
                            throw std::invalid_argument("persistent HostWait custody does not support other scheduler operations");
                    } else if (exit.kind == nvr::ExitKind::State) {
                        using Op = nvr::StateOp;
                        switch (exit.operation) {
                        case Op::RetainCellStorage: case Op::RetainObjectStorage: case Op::RegisterSoftCell:
                        case Op::EnterRegion: case Op::ReleaseRegion: case Op::RegionObject: case Op::RegionCollection:
                        case Op::RegionRepeat: case Op::MoveToRegion: case Op::FreeObject: case Op::Kernel:
                            throw std::invalid_argument("persistent HostWait custody excludes alias, weak, region and native operations");
                        default: break;
                        }
                    }
                }
            persistent_host_frames_ = std::make_unique<PersistentHostFrames>();
        }
        if (const auto* mode = std::getenv("NEURA_EXPERIMENT_PREFETCH_PAGES"); mode && std::string_view(mode) == "1")
            heap_.prefetch_handle_pages(limits_.max_handles);
        if (!item_ && !limits_.tier_shadow) {
            if (const auto* mode = std::getenv("NEURA_EXPERIMENT_GC_JOURNAL");
                mode && !tier_check_enabled() && !tier_shadow_enabled()) {
                const std::string_view value(mode);
                std::size_t capacity = 0;
                const auto result = std::from_chars(value.data(), value.data() + value.size(), capacity);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    capacity <= detail::GcJournal::max_capacity) {
                    gc_journal_.emplace(capacity);
                    // Active and inactive controls use the same Tier 3
                    // variant, routing writes through the typed helpers.
                    limits_.background_heap_release = false;
                    limits_.verify_background_mark = false;
                    begin_gc_journal_epoch();
                }
            }
        }
#endif
#ifdef NEURA_WASM_RUNTIME
        limits_.parallel_workers = 1;
#endif
        if (limits_.graph_device || std::min(limits_.tier, tier_ceiling()) < 1) {
            limits_.tier_cache = nullptr;
            return;
        }
        if (limits_.tier_cache && &limits_.tier_cache->image() != &image_) {
            throw std::invalid_argument("tier cache was created for another image");
        }
        if (!limits_.tier_cache) {
            own_tier_ = std::make_unique<TierCache>(image_);
            limits_.tier_cache = own_tier_.get();
        }
        tier_ = limits_.tier_cache;
        tier_check_ = tier_check_enabled();
        // A region stays in one frame and honors the remaining call budget
        // through its allowance. A function program can push/pop frames
        // natively, so keep calls and returns on the dispatcher for STEP.
        tier2_ = std::min(limits_.tier, tier_ceiling()) >= 2 && !limits_.block_observer;
        programs_ = tier_->programs() &&
                    std::ranges::none_of(image_.functions, [](const auto& f) { return f.max_steps != 0; });
#ifdef NEURA_WASM_RUNTIME
        if (tier2_ && limits_.jit == jit::Mode::On) throw std::invalid_argument("the browser runtime has no native code");
#else
#ifdef NEURA_TEST_FRAME_HOOKS
        frame_replay_ = tier3::frame_replay_seed().has_value();
#endif
        // Tier 3 runs function programs: it is on when the cache turns
        // them native (docs/runtime/NVM.md, "Execution tiers").
        tier3_ = tier2_ && programs_ && tier_->native_enabled();
        // Native code exists only at tier 2 (docs/runtime/NVM.md, "Native
        // compilation"). --jit=on fails here, before the run starts, when
        // the platform cannot run it.
        if (tier2_) {
            const auto mode = jit::combine(limits_.jit, jit::environment_mode());
            if (verify_vm_roots_ && mode == jit::Mode::On) {
                throw std::invalid_argument("NEURA_VERIFY_VM_ROOTS requires --jit=off and NEURA_TIER3=off");
            }
            const auto available = jit::availability(mode);
            if (!available.error.empty()) throw std::invalid_argument(available.error);
            jit_ = available.enabled;
            tier_->note_jit(mode, available);
            jit_context_.owner = this;
            jit_context_.lift = jit::evaluate_helper;
            jit_context_.check_reference = &State::jit_check_reference;
            jit_context_.state = &State::jit_state;
            jit_context_.poll = &State::jit_poll;
        }
        // The default tier 3 (NEURA_TIER3 unset) is native code or nothing:
        // a run with native code off runs as it did before tier 3.
        if (tier3_ && tier_->tier3_implicit() && !jit_) {
            tier3_ = false;
            programs_ = tier_->programs_without_tier3();
        }
        // Native programs run their machine code where the cache made it
        // and native code is enabled, else the IR interpreter.
        if (tier3_) {
            tier3_native_ = jit_ && tier_->machine_code();
            std::string off;
            if (tier_->options().tier3 == TierOptions::Tier3::Native && !tier3_native_) {
                off = !tier_->machine_code() ? tier_->machine_code_off() : "native code is off (--jit=off or NEURA_JIT=off)";
            }
            tier_->note_native(tier3_native_, off);
        }
        if (verify_vm_roots_ && (jit_ || tier3_)) {
            throw std::invalid_argument("NEURA_VERIFY_VM_ROOTS requires --jit=off and NEURA_TIER3=off");
        }
#endif
    }

#ifndef NEURA_WASM_RUNTIME
    // Only the serial driver owns the whole Execution. An externally
    // advanced Execution can be stopped and inspected between reference steps.
    void allow_sparse_frames() {
        tier3_full_frames_ = !tier3_native_ || gc_journal_.has_value() || limits_.parallel_workers != 1 || limits_.keep_regions_at_end ||
                             limits_.tier_shadow || tier_shadow_enabled() || tier3::verify_enabled();
#ifdef NEURA_TEST_FRAME_HOOKS
        tier3_full_frames_ = tier3_full_frames_ || std::getenv("NEURA_TIER3_TEST_FULL_FRAMES") != nullptr;
#endif
    }
#endif

    // --tier-stats: the wall time from here on belongs to `category`. The
    // clock is read only when that changes the category, so a run of steps
    // at one tier is one interval.
    void time_as(TierTimes::Category category) {
        if (times_) times_->enter(category);
    }

    bool compatible_observable_resident() const noexcept {
        const auto* proof = limits_.reference_pair_reservation;
        if (!proof) return false;
        const auto width = proof->native_scalar_width;
        return limits_.observable_stream && limits_.observable_stream->allows_resident_scalar() &&
               (width == 1 || width == 2 || width == 4 || width == 8) && limits_.task_quantum == 1 &&
               !limits_.prepared_spawn_evidence && !limits_.host_modes && proof->verify_native_scalar_fragments &&
               !proof->verify_native_stores && !proof->verify_native_writer_handoff &&
               !proof->reject_first_native_writer_handoff && !proof->withdraw_first_native_owner &&
               !proof->verify_native_join_park && !proof->verify_native_join_reissue &&
               !proof->reject_first_native_join_park && !proof->reject_first_native_join_reissue;
    }

    void check_observable_profile() const {
        if (!limits_.observable_stream) return;
        if (const auto* mode = std::getenv("NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT"); mode && std::string_view(mode) == "1")
            throw std::invalid_argument("observable stream cannot combine with persistent HostWait custody");
#ifdef NEURA_WASM_RUNTIME
        throw std::invalid_argument("observable stream requires native reference execution");
#endif
        if (!image_.transferable_layouts || image_.native_library || !image_.callbacks.empty() ||
            entry_ || start_function_ || item_ || limits_.tier != 0 ||
            limits_.jit != jit::Mode::Off || limits_.graph_device || limits_.parallel_workers != 1 ||
            limits_.tier_shadow || tier_shadow_enabled() || limits_.observer || limits_.chooser ||
            limits_.block_observer || limits_.task_dump || limits_.channel_commit_observer ||
            limits_.join_commit_observer || limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence ||
            (limits_.reference_pair_reservation && !compatible_observable_resident()) ||
            limits_.prepared_spawn_evidence || limits_.scoped_app_request_steps ||
            limits_.background_heap_release || limits_.verify_background_mark || limits_.verify_concurrent_object_mark)
            throw std::invalid_argument("unsupported observable stream execution profile");
        const bool async = limits_.observable_stream->allows_async_checkpoint();
        if (limits_.host_scope_tracking != async)
            throw std::invalid_argument("observable stream requires exact host scope tracking only for ordinary async");
        if (async) {
            if (image_.imports.size() != 1 || !limits_.host_modes || limits_.host_modes->size() != 1 ||
                (*limits_.host_modes)[0] != (limits_.observable_stream->allows_cancellable_async_checkpoint() ? 2 : 1))
                throw std::invalid_argument("ordinary async checkpoint has an incompatible overlapping mode");
            const auto& sleep = image_.imports.front();
            const auto interface_version = limits_.observable_stream->allows_cancellable_async_checkpoint() ? 2u : 1u;
            if (sleep.name != "neura.clock.sleep" || sleep.interface_version != interface_version || sleep.parameter_types.size() != 1 ||
                type(sleep.parameter_types[0]) != nvr::Type{nvr::TypeKind::Signed, 64} ||
                type(sleep.success_type) != nvr::Type{nvr::TypeKind::Void} ||
                type(sleep.error_type) != nvr::Type{nvr::TypeKind::Unsigned, 32})
                throw std::invalid_argument("unsupported ordinary async checkpoint import");
        } else if (limits_.observable_stream->allows_clock_checkpoint()) {
            if (image_.imports.size() != 1 || limits_.host_modes)
                throw std::invalid_argument("clock checkpoint requires one synchronous import and no provider mode table");
            const auto& clock = image_.imports.front();
            if (clock.name != "neura.clock.monotonic" || clock.interface_version != 1 || !clock.parameter_types.empty() ||
                type(clock.success_type) != nvr::Type{nvr::TypeKind::Signed, 64} ||
                type(clock.error_type) != nvr::Type{nvr::TypeKind::Unsigned, 32})
                throw std::invalid_argument("unsupported clock checkpoint import");
        } else if (!image_.imports.empty()) {
            throw std::invalid_argument("observable stream cannot expose host imports");
        }
        using Op = nvr::SchedulerOp;
        for (const auto& fn : image_.functions) for (const auto& block : fn.blocks) for (const auto& exit : block.exits) {
            if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::RegisterSoftCell)
                throw std::invalid_argument("observable soft-reference eviction is not represented");
            if (exit.kind != nvr::ExitKind::Scheduler) continue;
            switch (exit.scheduler) {
            case Op::ScopeEnter:
                if (exit.arguments.empty()) break;
                throw std::invalid_argument("observable stream does not represent scope budgets");
            case Op::ScopeSetDeadline:
                if (limits_.observable_stream->allows_scope_deadline()) break;
                [[fallthrough]];
            default:
                throw std::invalid_argument("scheduler operation outside observable stream profile");
            case Op::ScopeExit:
            case Op::ScopeCancel:
            case Op::ScopeIsCancelled:
            case Op::TaskCancelled:
            case Op::Spawn:
            case Op::Join:
            case Op::IsFinished:
            case Op::ChannelOpen:
            case Op::ChannelSend:
            case Op::ChannelReceive:
            case Op::Take:
                break;
            }
        }
    }

    bool resident_channel_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopeChannels ||
               limits_.scheduler_execution == SchedulerExecution::ResidentScopePairChannels ||
               limits_.scheduler_execution == SchedulerExecution::ResidentScopeReduction || resident_cohort_mode();
    }

    bool resident_cohort_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopeCohort || resident_cohort_q2_mode();
    }

    bool resident_cohort_q2_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopeCohortQ2 || resident_helper_mode();
    }

    bool resident_helper_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopeQ2HelperBridge;
    }

    bool resident_pair_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopePair ||
               limits_.scheduler_execution == SchedulerExecution::ResidentScopePairChannels;
    }

    bool resident_pair_channel_mode() const noexcept {
        return limits_.scheduler_execution == SchedulerExecution::ResidentScopePairChannels;
    }

    // A concurrent image needs a positive quantum; reject it before any run state exists.
    void check_task_settings() const {
        if (resident_fifo_authority_ && (resident_spawn_authority_ || limits_.scheduler_execution !=
            (resident_fifo_authority_->recording() ? SchedulerExecution::ResidentScopeCohort :
                                                     SchedulerExecution::ResidentScopeChannels) ||
            limits_.task_quantum != 1 || limits_.max_tasks != 32 || limits_.max_steps != 100'000 ||
            limits_.max_frames != RunLimits{}.max_frames || limits_.max_heap_cells != RunLimits{}.max_heap_cells ||
            limits_.max_stack_cells != RunLimits{}.max_stack_cells || limits_.max_handles != RunLimits{}.max_handles ||
            limits_.max_pending_requests != RunLimits{}.max_pending_requests ||
            limits_.max_held_answer_cells != RunLimits{}.max_held_answer_cells ||
            limits_.max_queued_messages != RunLimits{}.max_queued_messages ||
            limits_.observer || limits_.block_observer || limits_.join_commit_observer || limits_.host_modes ||
            limits_.keep_regions_at_end || limits_.reject_first_resident_peer_head ||
            limits_.reject_first_resident_peer_result))
            throw std::invalid_argument("resident FIFO transcript requires the closed q1 W3-capture/W1-replay policy");
        if (resident_spawn_authority_ && (limits_.scheduler_execution !=
            (resident_spawn_authority_->close_cohort() ?
                (resident_spawn_authority_->recording_cohort() ? SchedulerExecution::ResidentScopePairChannels
                                                               : SchedulerExecution::ResidentScopeChannels)
                : SchedulerExecution::ResidentScope) ||
            limits_.task_quantum != 1 || limits_.jit != jit::Mode::Off ||
            resident_spawn_authority_->children() < 1 || resident_spawn_authority_->children() > 2 ||
            limits_.max_tasks != resident_spawn_authority_->children() + 1 ||
            limits_.max_steps != 100'000 || limits_.max_frames != RunLimits{}.max_frames ||
            limits_.max_heap_cells != RunLimits{}.max_heap_cells ||
            (resident_spawn_authority_->children() == 2 && (limits_.max_handles != RunLimits{}.max_handles ||
             limits_.max_stack_cells != RunLimits{}.max_stack_cells)) || limits_.observer || limits_.block_observer ||
            limits_.join_commit_observer || limits_.host_modes || limits_.keep_regions_at_end ||
            limits_.scoped_app_cleanup_steps || limits_.scoped_app_checkpoint_margin ||
            (resident_spawn_authority_->close_cohort() && (limits_.max_queued_messages != RunLimits{}.max_queued_messages ||
             limits_.max_pending_requests != RunLimits{}.max_pending_requests ||
             limits_.max_held_answer_cells != RunLimits{}.max_held_answer_cells))))
            throw std::invalid_argument("resident spawn replay requires the closed one-worker profile");

        if (limits_.scheduler_execution != SchedulerExecution::Reference &&
            limits_.scheduler_execution != SchedulerExecution::ResidentScope &&
            !resident_pair_mode() && !resident_channel_mode())
            throw std::invalid_argument("unknown internal scheduler execution policy");
        if (limits_.scheduler_execution != SchedulerExecution::Reference) {
#ifdef NEURA_WASM_RUNTIME
            throw std::invalid_argument("resident scope dispatcher requires a native execution");
#else
            check_resident_scope_settings();
#endif
        }
        check_observable_profile();
        if (image_.transferable_layouts && limits_.task_quantum == 0) {
            throw std::invalid_argument("task quantum must be positive");
        }
        if (limits_.prepared_spawn_evidence) {
#ifdef NEURA_WASM_RUNTIME
            throw std::invalid_argument("prepared spawn proof requires a native run");
#else
            const auto& prepared = *limits_.prepared_spawn_evidence;
            const auto* fifo = limits_.reference_pair_reservation;
            if (limits_.tier != 0 || limits_.graph_device || limits_.jit == jit::Mode::On ||
                limits_.tier_shadow || tier_shadow_enabled() || limits_.parallel_workers != 1 ||
                !image_.transferable_layouts || !image_.callbacks.empty() || image_.native_library ||
                std::ranges::any_of(image_.imports, [](const auto& import) { return import.name.starts_with("neura.ffi."); }) ||
                limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence || limits_.background_heap_release ||
                limits_.verify_background_mark || limits_.verify_concurrent_object_mark || limits_.observable_stream ||
                limits_.host_scope_tracking || limits_.scoped_app_request_steps || limits_.scoped_app_credit_lanes ||
                prepared.compose_join_reissue != static_cast<bool>(fifo) ||
                (fifo && (!fifo->verify_native_scalar_fragments || !fifo->verify_native_join_park ||
                          !fifo->verify_native_join_reissue || fifo->verify_native_stores ||
                          fifo->verify_native_writer_handoff ||
                          (fifo->native_scalar_width != 1 &&
                           (fifo->native_scalar_width != 2 || !fifo->verify_native_scalar_steal)) ||
                          limits_.task_quantum > 2 || limits_.observer || limits_.block_observer || limits_.task_dump ||
                          limits_.channel_commit_observer)))
                throw std::invalid_argument("prepared spawn proof requires isolated tier-0 or exact native Join reissue");
#endif
        }
        if (limits_.reference_pair_reservation) {
#ifdef NEURA_WASM_RUNTIME
            throw std::invalid_argument("reference pair reservation proof requires a native run");
#else
            const auto& pair = *limits_.reference_pair_reservation;
            const auto width = pair.native_scalar_width;
            if ((pair.verify_native_stores && pair.verify_native_scalar_fragments) ||
                (pair.verify_native_scalar_steal && !pair.verify_native_scalar_fragments) ||
                (pair.verify_native_writer_handoff && !pair.verify_native_stores) ||
                (pair.verify_native_join_park && !pair.verify_native_scalar_fragments) ||
                (pair.verify_native_join_reissue && !pair.verify_native_join_park) ||
                (pair.reject_first_native_join_reissue && !pair.verify_native_join_reissue) ||
                (pair.verify_native_scalar_fragments && width != 1 && width != 2 && width != 4 && width != 8) ||
                limits_.tier != 0 || limits_.graph_device || limits_.jit == jit::Mode::On ||
                limits_.tier_shadow || tier_shadow_enabled() || limits_.parallel_workers != 1 ||
                !image_.transferable_layouts || !image_.callbacks.empty() || image_.native_library ||
                std::ranges::any_of(image_.imports, [](const auto& import) { return import.name.starts_with("neura.ffi."); }) ||
                limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence ||
                limits_.host_scope_tracking || limits_.scoped_app_request_steps ||
                limits_.background_heap_release || limits_.verify_background_mark)
                throw std::invalid_argument("reference pair reservation requires an isolated tier-0 task run");
#endif
        }
        if (limits_.worker_heap_read_evidence) {
#ifdef NEURA_WASM_RUNTIME
            throw std::invalid_argument("worker heap read proof requires native threads");
#else
            if (!image_.transferable_layouts || !image_.callbacks.empty() || image_.native_library ||
                image_.types.size() > 4096 ||
                std::ranges::any_of(image_.imports, [](const auto& import) { return import.name.starts_with("neura.ffi."); }) ||
                limits_.tier != 0 || limits_.graph_device || limits_.jit == jit::Mode::On ||
                limits_.tier_shadow || tier_shadow_enabled() || limits_.parallel_workers != 1 ||
                limits_.background_heap_release || limits_.verify_background_mark || limits_.scalar_pair_evidence ||
                (limits_.worker_heap_read_evidence->verify_paired_read_collection &&
                    !limits_.worker_heap_read_evidence->verify_paired_reads) ||
                (limits_.worker_heap_read_evidence->verify_paired_reads &&
                    (limits_.host_scope_tracking || limits_.scoped_app_request_steps)) ||
                (limits_.worker_heap_read_evidence->verify_private_writes &&
                    (limits_.worker_heap_read_evidence->verify_paired_reads || limits_.host_scope_tracking ||
                     limits_.scoped_app_request_steps)))
                throw std::invalid_argument("worker heap read proof requires an isolated native tier-0 task run");
#endif
        }
        if (limits_.scalar_pair_evidence) {
#ifdef NEURA_WASM_RUNTIME
            throw std::invalid_argument("scalar-pair lookahead requires native threads");
#else
            const auto& evidence = *limits_.scalar_pair_evidence;
            if (evidence.verify_resident_root_safepoint &&
                (!evidence.exclusive_scalar_lease || !evidence.overlapping_scalar_escrows ||
                 !evidence.verify_escrow_overlap || evidence.yield_overlapping_scalar_prefixes ||
                 limits_.jit != jit::Mode::Off || limits_.task_dump || limits_.observer ||
                 limits_.block_observer || limits_.chooser || std::getenv("NEURA_EXPERIMENT_GC_JOURNAL")))
                throw std::invalid_argument("resident root safepoint needs the private serial escrow probe without native heap workers");
            if (evidence.queued_workers > QueuedScalarPool::max_workers ||
                (evidence.verify_dual_escrow_roots && !evidence.dual_scalar_escrow) ||
                ((evidence.dual_scalar_escrow || evidence.overlapping_scalar_escrows) && !evidence.exclusive_scalar_lease) ||
                (evidence.dual_scalar_escrow && evidence.overlapping_scalar_escrows) ||
                (evidence.verify_escrow_overlap && !evidence.overlapping_scalar_escrows) ||
                (evidence.yield_overlapping_scalar_prefixes && !evidence.overlapping_scalar_escrows) ||
                (evidence.verify_scalar_steal &&
                 (!evidence.yield_overlapping_scalar_prefixes || !evidence.verify_escrow_overlap)) ||
                (evidence.verify_scalar_claim_isolation &&
                 (!evidence.exclusive_scalar_lease || evidence.dual_scalar_escrow || evidence.overlapping_scalar_escrows)) ||
                (evidence.worker_channel_wake && (!evidence.exclusive_scalar_lease || evidence.dual_scalar_escrow)) ||
                (evidence.worker_join_completion && (!evidence.exclusive_scalar_lease ||
                  evidence.dual_scalar_escrow || evidence.worker_channel_wake)) ||
                (evidence.verify_reject_first_worker_join && !evidence.worker_join_completion) ||
                (!evidence.overlapping_scalar_escrows && evidence.overlap_worker_count != 2) ||
                (evidence.overlap_worker_count != 2 && evidence.overlap_worker_count != 4 &&
                 evidence.overlap_worker_count != 8) ||
                (evidence.verify_task_heap_permits && evidence.queued_workers == 0) ||
                ((evidence.verify_copied_private_reads || evidence.verify_copied_private_writes ||
                  evidence.verify_worker_region_arenas) && !evidence.verify_task_heap_permits) ||
                (evidence.verify_reject_first_private_transaction && !evidence.verify_copied_private_writes) ||
                (evidence.verify_worker_wide_tenure && !evidence.verify_worker_region_arenas) ||
                (evidence.verify_late_result && evidence.verify_initial_worker_barrier) ||
                (evidence.exclusive_scalar_lease && (evidence.queued_workers || limits_.block_observer ||
                                                      evidence.verify_late_result || evidence.verify_initial_worker_barrier)))
                throw std::invalid_argument("unsupported scalar queue evidence configuration");
            if (!image_.transferable_layouts || !image_.callbacks.empty() || image_.native_library ||
                std::ranges::any_of(image_.imports, [](const auto& import) { return import.name.starts_with("neura.ffi."); }) ||
                limits_.tier != 0 || limits_.graph_device ||
                limits_.jit == jit::Mode::On || limits_.tier_shadow || tier_shadow_enabled() ||
                limits_.parallel_workers != 1 || limits_.background_heap_release ||
                limits_.verify_background_mark) {
                throw std::invalid_argument("scalar-pair lookahead requires a tier-0 native task run without other workers");
            }
#endif
        }
    }

    void initialize(FleetHeapCells& heap) {
#ifndef NEURA_WASM_RUNTIME
        if (persistent_host_frames_)
            throw std::invalid_argument("persistent HostWait custody is unavailable inside a fleet");
#endif
        if (limits_.verify_concurrent_object_mark)
            throw std::invalid_argument("concurrent object mark verification is unavailable inside a fleet");
        if (limits_.scheduler_execution != SchedulerExecution::Reference)
            throw std::invalid_argument("resident scope dispatcher cannot run inside a fleet");
        if (limits_.prepared_spawn_evidence)
            throw std::invalid_argument("prepared spawn proof is unavailable inside a fleet");
        if (limits_.reference_pair_reservation)
            throw std::invalid_argument("reference pair reservation is unavailable inside a fleet");
        if (limits_.worker_heap_read_evidence)
            throw std::invalid_argument("worker heap read proof is unavailable inside a fleet");
        if (scoped_step_budgets_)
            throw std::invalid_argument("scoped App step budgets are unavailable inside a fleet");
        if (limits_.scalar_pair_evidence)
            throw std::invalid_argument("scalar-pair lookahead is unavailable inside a fleet");
        if (started_) return;
        // A fleet's member has no shadow (NEURA_TIER_CHECK=2).
        if (shadow_) shadow_leave_fleet();
        fleet_heap_ = &heap;
        reject_gc_journal_epoch();
        try {
            start();
        } catch (const Fault& failure) {
            trap(failure);
        }
    }

    Event advance()
#ifdef NEURA_WASM_RUNTIME
    try
#endif
    {
        if ((resident_spawn_authority_ && resident_spawn_authority_->failed()) ||
            (resident_fifo_authority_ && resident_fifo_authority_->failed()))
            throw std::invalid_argument("a refused resident replay cannot advance");
#ifndef NEURA_WASM_RUNTIME
        require_resident_authority_thread();
#endif
        if (limits_.observable_stream && limits_.observable_stream->has_prepared_async_completion())
            unsupported_observable("deliver the exact prepared async completion before resuming");
        if (limits_.observable_stream && limits_.observable_stream->failed())
            throw std::invalid_argument("an abandoned observable run cannot resume");
        // A run with a shadow (NEURA_TIER_CHECK=2) runs this loop with its
        // sync points in shadowed_advance.
        if (shadow_) return shadowed_advance();
        if (finished_) {
            return *finished_;
        }
        if (pending_) {
            throw std::logic_error("advance() called while a host request is pending");
        }
        // An image without tasks has no scheduling points; it answers a
        // dump request between host requests.
        serve_dump_request();
        for (;;) {
            // Regions run while the current block has one; the block where
            // the last one stopped, and any block without one, runs at tier 1.
            if (tier2_) run_regions(std::numeric_limits<std::uint64_t>::max());
            if (auto event = step(wires_)) {
                // A request, poll, or wait leaves for the host until the
                // next step; after the last event the time is the runner's.
                const bool ended = event->kind == Event::Kind::Completed || event->kind == Event::Kind::Trapped;
                time_as(ended ? TierTimes::Category::Other : TierTimes::Category::Host);
                return std::move(*event);
            }
        }
    }
#ifdef NEURA_WASM_RUNTIME
    catch (const std::bad_alloc&) {
        try {
            fault(TrapKind::HeapLimit, "the wasm memory allocator could not grow");
        } catch (const Fault& failure) {
            return trap(failure);
        }
    }
#endif

    bool scoped_host_task_live(std::uint64_t task, std::uint64_t scope) const {
        if (!limits_.host_scope_tracking || limits_.tier != 0 || shadow_ || !scheduler_ || finished_ || !task || !scope ||
            !scheduler_->scopes.contains(scope)) return false;
        const auto found = scheduler_->tasks.find(task);
        return found != scheduler_->tasks.end() && found->second.context == scope &&
               found->second.state != TaskState::Finished;
    }

    std::uint64_t scoped_host_request_scope(std::uint64_t task, std::uint64_t sequence) const {
        if (!limits_.host_scope_tracking || limits_.tier != 0 || shadow_ || !scheduler_ || finished_ || !task) return 0;
        const auto pending = scheduler_->requests.find(sequence);
        if (pending == scheduler_->requests.end() || pending->second != task) return 0;
        const auto found = scheduler_->tasks.find(task);
        if (found == scheduler_->tasks.end()) return 0;
        const auto& owner = found->second;
        return owner.state == TaskState::HostWait && !owner.started_wait && owner.waiting_for == sequence &&
               scheduler_->scopes.contains(owner.context) && !cancelled(owner.context) ? owner.context : 0;
    }

    Execution::ScopedAppRequestBudget reserve_scoped_app_request(std::uint64_t task, std::uint64_t sequence) {
        using Budget = Execution::ScopedAppRequestBudget;
        if (!scoped_step_budgets_) return Budget::Granted;
        const auto scope = scoped_host_request_scope(task, sequence);
        if (!scope || inherited_scoped_budget(scope)) return Budget::Invalid; // No nested or repeated mint.
        const auto& child = scheduler_->tasks.at(task);
        if (child.pending.import != limits_.scoped_app_receive_import) return Budget::Invalid;
        const auto& parent = scheduler_->tasks.at(child.parent);
        const auto& nursery = parent.scopes.at(child.parent_scope);
        if (nursery.id != scope || nursery.live_children != 1) return Budget::Invalid;
        const auto free = std::ranges::find(*scoped_step_budgets_, std::uint64_t{0}, &ScopedStepBudget::scope);
        if (free == scoped_step_budgets_->end()) return scoped_app_escrow_ ? Budget::Capacity : Budget::Invalid;
        if (scoped_app_escrow_) {
            const auto minted = scoped_app_escrow_->reserve(steps_, scope, limits_.scoped_app_request_steps);
            if (minted != ScopedRequestEscrow::Mint::Granted)
                return minted == ScopedRequestEscrow::Mint::Capacity ? Budget::Capacity : Budget::Invalid;
        }
        *free = {scope, limits_.scoped_app_request_steps};
        scoped_app_request_started_ = true;
        return Budget::Granted;
    }

    std::optional<Execution::ScopedAppCredit> enable_scoped_app_escrow(std::uint64_t generation,
            std::uint64_t credit, std::uint64_t service_reserve, std::span<const Execution::ScopedAppReceive> receivers) {
        if (scoped_app_escrow_ || scoped_app_request_started_ || !limits_.scoped_app_credit_lanes ||
            limits_.scheduler_execution != SchedulerExecution::Reference || resident_spawn_authority_ ||
            limits_.observable_stream || limits_.verify_concurrent_object_mark || limits_.reference_pair_reservation ||
            !service_reserve || credit < service_reserve || credit - service_reserve < limits_.scoped_app_request_steps)
            return {};
        // A guest ScopeEnter with an absolute scope budget can tighten the
        // run limit beneath escrow. Keep it out of this exact profile.
        for (const auto& function : image_.functions) for (const auto& block : function.blocks)
            for (const auto& exit : block.exits)
                if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::ScopeEnter &&
                    !exit.arguments.empty()) return {};
        auto escrow = std::make_unique<ScopedRequestEscrow>(ceiling_steps_);
        if (!escrow->renew(steps_, credit, service_reserve)) return {};
        const auto grant = renew_scoped_app_credit(generation, credit, receivers);
        if (!grant) return {};
        scoped_service_reserve_ = service_reserve;
        scoped_app_escrow_ = std::move(escrow);
        return grant;
    }

    std::optional<Execution::ScopedAppEscrowCut> scoped_app_escrow_cut() const {
        if (!scoped_app_escrow_) return {};
        const auto cut = scoped_app_escrow_->snapshot(steps_);
        return Execution::ScopedAppEscrowCut{cut.charged, cut.hard, cut.window, cut.root, cut.reserved, cut.live};
    }

    std::optional<Execution::ScopedAppCredit> renew_scoped_app_credit(
            std::uint64_t generation, std::uint64_t credit, std::span<const Execution::ScopedAppReceive> receivers) {
        if (!limits_.scoped_app_credit_lanes || generation <= scoped_credit_generation_ ||
            !credit || credit > Execution::max_scoped_app_credit)
            return {};
        // A delivered generation cannot become valid later merely because a
        // rejected active scope eventually retired. This does not charge or
        // alter step allowance on rejection.
        scoped_credit_generation_ = generation;
        if (finished_ || !scheduler_ || !scoped_step_budgets_ || frames_.size() || pending_ ||
            active_block_ || parallel_ || receivers.size() != limits_.scoped_app_credit_lanes || !scheduler_->deciding ||
            !scheduler_->runnable.empty() || !scheduler_->deadlines.empty() || !scheduler_->cancellations.empty() ||
            !scheduler_->started.empty() || scheduler_->held || scheduler_->queued ||
            !scheduler_->budgets.empty() || scheduler_->requests.size() != receivers.size() ||
            std::ranges::any_of(*scoped_step_budgets_, [](const auto& budget) { return budget.scope != 0; }) ||
            std::ranges::any_of(scheduler_->guards, [](const auto& entry) {
                return entry.second.held || !entry.second.waiters.empty();
            })) return {};
        for (std::size_t i = 0; i < receivers.size(); ++i) {
            const auto& receiver = receivers[i];
            const auto scope = scoped_host_request_scope(receiver.task, receiver.sequence);
            if (!scope || std::ranges::any_of(receivers.first(i), [&](const auto& preceding) {
                return receiver.task == preceding.task || receiver.sequence == preceding.sequence;
            })) return {};
            const auto& task = scheduler_->tasks.at(receiver.task);
            const auto parent = scheduler_->tasks.find(task.parent);
            if (task.pending.import != limits_.scoped_app_receive_import || task.deferred_fault ||
                parent == scheduler_->tasks.end() ||
                task.parent_scope >= parent->second.scopes.size()) return {};
            const auto& nursery = parent->second.scopes.at(task.parent_scope);
            if (nursery.id != scope || nursery.live_children != 1) return {};
        }
        for (const auto& [id, task] : scheduler_->tasks) {
            if (std::ranges::any_of(receivers, [id](const auto& receiver) { return receiver.task == id; }))
                continue;
            // Only join-bound ancestors may remain. No unrelated blocked
            // channels or tasks may get credits from this scoped App seam.
            if (task.state != TaskState::Joining || task.deferred_fault ||
                (task.context && cancelled(task.context))) return {};
            const auto child = scheduler_->tasks.find(task.plain_join_child());
            if (child == scheduler_->tasks.end() || child->second.parent != id) return {};
        }
        if (steps_ >= ceiling_steps_ || credit > ceiling_steps_ - steps_) return {};
        if (scoped_app_escrow_ && (credit < scoped_service_reserve_ ||
            credit - scoped_service_reserve_ < limits_.scoped_app_request_steps ||
            !scoped_app_escrow_->renew(steps_, credit, scoped_service_reserve_))) return {};
        scoped_credit_ceiling_ = steps_ + credit; // discard unused credit; retain all lifetime charges
        refresh_step_limit();
        return Execution::ScopedAppCredit{generation, steps_, *scoped_credit_ceiling_};
    }

    bool scoped_app_soft_budget_enabled() const { return limits_.scoped_app_cleanup_steps != 0; }

    bool cancel_scoped_app_at_budget_checkpoint(std::uint64_t task, std::uint64_t scope, std::uint64_t sequence) {
        if (!scoped_app_soft_budget_enabled() || !scope || scoped_host_request_scope(task, sequence) != scope)
            return false;
        const auto& owner = scheduler_->tasks.at(task);
        if (!owner.cancellable || owner.pending.import == limits_.scoped_app_receive_import) return false;
        const auto budget = inherited_scoped_budget(scope);
        if (!budget || budget->scope != scope || budget->cleanup_open ||
            budget->remaining - limits_.scoped_app_cleanup_steps > limits_.scoped_app_checkpoint_margin)
            return false;
        return cancel_scoped_host_task(task, scope);
    }

    bool scoped_host_run_failed() const {
        return limits_.host_scope_tracking && finished_ &&
               (finished_->kind == Event::Kind::Trapped || finished_->status != 0);
    }

    bool cancel_scoped_host_task(std::uint64_t task, std::uint64_t scope) {
        if (shadow_ || !scoped_host_task_live(task, scope) || scheduler_->scopes.at(scope).cancelled) return false;
        cancel_scope(scope);
        if (scoped_app_soft_budget_enabled()) {
            if (const auto budget = inherited_scoped_budget(scope); budget && budget->scope == scope) {
                budget->remaining = std::min(budget->remaining, limits_.scoped_app_cleanup_steps);
                budget->cleanup_open = true;
            }
        }
        return true;
    }

    // advance() that also stops at a block boundary once `budget` steps have
    // run, with nothing returned: the browser runtime's slices and, while a
    // provider has live background work, the native driver's
    // (docs/runtime/NVM.md, "Background work"). The stop is the region
    // allowance that fleet rounds and shadow sync points use too, so it
    // changes no VM state: not the steps, the polls, the ticks, or a pending
    // scheduling decision. A run with a shadow (NEURA_TIER_CHECK=2) keeps the
    // shadow's sync points and never stops early.
    std::optional<Event> advance_slice(std::uint64_t budget)
#ifdef NEURA_WASM_RUNTIME
    try
#endif
    {
        if ((resident_spawn_authority_ && resident_spawn_authority_->failed()) ||
            (resident_fifo_authority_ && resident_fifo_authority_->failed()))
            throw std::invalid_argument("a refused resident replay cannot advance");
#ifndef NEURA_WASM_RUNTIME
        require_resident_authority_thread();
#endif
        if (limits_.observable_stream && limits_.observable_stream->has_prepared_async_completion())
            unsupported_observable("deliver the exact prepared async completion before resuming");
        if (limits_.observable_stream && limits_.observable_stream->failed())
            throw std::invalid_argument("an abandoned observable run cannot resume");
        if (budget == 0) throw std::invalid_argument("a slice needs a positive step budget");
        if (shadow_) return shadowed_advance();
        if (finished_) return *finished_;
        if (pending_) throw std::logic_error("advance_slice() called while a host request is pending");
        serve_dump_request();
        const auto initial_steps = steps_;
        while (steps_ - initial_steps < budget) {
            if (tier2_) {
                run_regions(budget - (steps_ - initial_steps));
                if (finished_) {
                    time_as(TierTimes::Category::Other);
                    return *finished_;
                }
                if (steps_ - initial_steps >= budget) break;
            }
            if (auto event = step(wires_, budget - (steps_ - initial_steps))) {
                const bool ended = event->kind == Event::Kind::Completed || event->kind == Event::Kind::Trapped;
                time_as(ended ? TierTimes::Category::Other : TierTimes::Category::Host);
                return event;
            }
        }
        time_as(TierTimes::Category::Host);
        return std::nullopt;
    }
#ifdef NEURA_WASM_RUNTIME
    catch (const std::bad_alloc&) {
        try {
            fault(TrapKind::HeapLimit, "the wasm memory allocator could not grow");
        } catch (const Fault& failure) {
            return trap(failure);
        }
    }
#endif

    std::optional<Event> begin_step(GraphStep& step) {
        if (limits_.scheduler_execution != SchedulerExecution::Reference)
            throw std::logic_error("resident scope dispatcher requires advance or advance_slice");
        if (auto event = begin_active_step<false>()) return event;
        const auto& graph = image_.graphs[active_block_->graph];
        step = GraphStep{active_block_->graph, std::span(inputs_).first(graph.input_lanes), graph.outputs.size()};
        return std::nullopt;
    }

    std::optional<Event> finish_step(std::span<const std::int64_t> outputs) {
        if (!active_block_) throw std::logic_error("finish_step() called without a begun step");
        if (outputs.size() != image_.graphs[active_block_->graph].outputs.size()) {
            throw std::invalid_argument("finish_step() received the wrong number of output lanes");
        }
        std::ranges::copy(outputs, lanes(outputs_, outputs.size()).begin());
        return finish_active_step();
    }

    Event fail_step(std::size_t node) {
        if (!active_block_) throw std::logic_error("fail_step() called without a begun step");
        if (resident_fifo_authority_) resident_fifo_authority_->commit(UINT64_MAX, {}, node);
        const auto graph = std::exchange(active_block_, nullptr)->graph;
        try {
            fault(TrapKind::GraphOverflow, "graph " + std::to_string(graph) + " node " + std::to_string(node));
        } catch (const Fault& failure) {
            return trap(failure);
        }
    }

    std::optional<ResidentScopeStats> resident_scope_stats() const noexcept {
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_) return resident_scope_->stats;
#endif
        return std::nullopt;
    }

    void complete(const HostCompletion& completion) {
        if (!pending_) {
            throw std::logic_error("complete() called without a pending host request");
        }
        const bool started = std::exchange(pending_started_, false);
        if (finished_) {
            pending_.reset();
            return;
        }
        const auto pending = *pending_;
        pending_.reset();
        if (started) {
            // A started request whose service does not overlap: the answer is
            // kept for the task to take, as a delivery would keep it.
            deliver_started(scheduler_->started.find(sequence_ - 1), completion);
            return;
        }
        emit(TaskEvent::Kind::HostCompletion, scheduler_ ? scheduler_->current : 0, sequence_ - 1,
             [&] { return image_.imports[pending.import].name; });
        try {
            apply_completion(frames_, pending, completion);
        } catch (const Fault& fault) {
            trap(fault);
        }
    }

    std::optional<HostValue> invoke_callback(std::string_view name, std::uint32_t version,
                                             const std::vector<HostValue>& arguments,
                                             const Execution::HostHandler& host,
                                             std::optional<std::uint64_t> step_budget) {
        if (finished_) return std::nullopt;
        if (!pending_) {
            throw std::logic_error("invoke_callback() called without a pending host request");
        }
        // Limit execution before the first step so a callback cannot perform
        // an over-budget effect. Nested callbacks may only tighten the limit.
        // On exit the ceiling is restored first and the limit then recomputed
        // from it, so an open scope's budget stays in force across the
        // callback and the callback's own budget does not (refresh_step_limit).
        struct RestoreLimit {
            State& state;
            std::uint64_t saved;
            ~RestoreLimit() {
                state.ceiling_steps_ = saved;
                state.refresh_step_limit();
            }
        } restore_limit{*this, ceiling_steps_};
        if (step_budget && steps_ < ceiling_steps_)
            ceiling_steps_ = steps_ + std::min(*step_budget, ceiling_steps_ - steps_);
        refresh_step_limit();
        const auto saved = pending_;
        const auto restore = [&] { pending_ = saved; };
        // The callback's steps are timed as steps; the host's time resumes
        // when it returns.
        const TierTimes::Scope timing(times_, TierTimes::Category::Host);
        try {
            const auto found = std::ranges::find_if(image_.callbacks, [&](const nvr::Callback& callback) {
                return callback.name == name && callback.interface_version == version;
            });
            if (found == image_.callbacks.end()) {
                fault(TrapKind::InvalidCompletion, "no callback " + std::string(name) + " version " +
                                                       std::to_string(version));
            }
            const auto& function = image_.functions[found->function];
            if (arguments.size() != function.parameter_count) {
                fault(TrapKind::InvalidCompletion, "callback " + std::string(name) + " takes " +
                                                       std::to_string(function.parameter_count) + " argument(s)");
            }
            std::vector<std::uint64_t> values;
            std::vector<std::uint64_t> temporary_roots;
            auto remaining = limits_.max_heap_cells;
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                const auto parameter = function.frame_types[i];
                values.push_back(host_to_value(arguments[i], parameter, temporary_roots, remaining, 0));
                if (nvr::is_reference(type(parameter).kind)) temporary_roots.push_back(values.back());
            }
            pending_.reset();
            push_frame(found->function, values, nvr::absent, 0);
            frames_.back().boundary = true;
            std::vector<std::int64_t> scratch;
            for (;;) {
                auto event = step(scratch);
                if (!event) continue;
                if (event->kind == Event::Kind::Completed) {
                    auto budget = limits_.max_heap_cells;
                    std::optional<HostValue> result = HostValue{};
                    if (type(function.result_type).kind != nvr::TypeKind::Void) {
                        result = value_to_host(event->result, function.result_type, budget, 0);
                    }
                    restore();
                    return result;
                }
                if (event->kind == Event::Kind::Trapped) {
                    restore();
                    return std::nullopt;
                }
                if (event->kind == Event::Kind::HostRequest) {
                    time_as(TierTimes::Category::Host);
                    complete(host(event->request));
                    if (finished_) {
                        restore();
                        return std::nullopt;
                    }
                }
            }
        } catch (const Fault& fault) {
            trap(fault);
            restore();
            return std::nullopt;
        }
    }

    std::uint64_t steps() const { return steps_; }
    std::uint64_t live_heap_cells() const { return live_cells_; }
    // The peak heap cells --stats and the trace report: the heap's high-water
    // mark, or the most cells of answers held for the run at once if more,
    // since --max-held-answer-cells defaults to the heap limit and a run needs
    // a limit that holds both. The held mark is not in `peak_cells_`, which
    // the tier shadow compares: it replays completions after the run has taken
    // them, so its held count differs.
    std::uint64_t peak_heap_cells() const { return std::max(peak_cells_, peak_held_cells_); }
    std::uint64_t collections() const { return collections_; }
    std::uint64_t next_collection() const { return next_collection_; }
    std::uint64_t soft_evictions() const { return soft_evictions_; }
    std::uint64_t live_stack_cells() const { return live_stack_cells_; }
    std::uint64_t peak_stack_cells() const { return peak_stack_cells_; }
    std::uint64_t text_allocations() const { return heap_.text_counters().allocations - text_baseline_.allocations; }
    std::uint64_t text_bytes_copied() const { return heap_.text_counters().bytes_copied - text_baseline_.bytes_copied; }
    std::vector<HeapEntryWidth> heap_entry_widths() const {
        std::vector<HeapEntryWidth> entries;
        heap_.for_each([&](std::uint64_t handle, Heap::Ref item) {
            entries.push_back({handle, static_cast<std::uint8_t>(heap_.kind(item)), heap_.type(item),
                               static_cast<std::uint8_t>(heap_.declared_width(item))});
        });
        return entries;
    }
    const std::vector<std::uint64_t>& function_steps() const { return function_steps_; }
    std::string dump_tasks(TaskDumpFormat format) const;
    std::uint64_t peak_tasks() const { return scheduler_ ? scheduler_->peak_live : 0; }
    std::uint64_t tick() const { return scheduler_ ? scheduler_->ticks : 0; }
    std::uint64_t peak_queued_messages() const { return scheduler_ ? scheduler_->peak_queued : 0; }
    std::uint64_t peak_pending_requests() const { return scheduler_ ? scheduler_->peak_requests : 0; }
    std::vector<TaskSiteProfile> task_profile() const {
        if (!scheduler_ || !limits_.profile) return {};
        // The root comes first. Released tasks were summed as they went;
        // add the ones still held.
        std::vector<TaskSiteProfile> sites{{nvr::absent, nvr::absent, 0, 0, 0, 0, 0}};
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t> index{{{nvr::absent, nvr::absent}, 0}};
        for (const auto& released : scheduler_->sites) {
            Task at;
            at.spawn_function = released.function;
            at.spawn_block = released.block;
            auto& site = site_of(sites, index, at);
            site.tasks += released.tasks;
            site.steps += released.steps;
            site.runnable_ticks += released.runnable_ticks;
            site.channel_ticks += released.channel_ticks;
            site.host_ticks += released.host_ticks;
        }
        for (const auto& [id, task] : scheduler_->tasks) add_to_site(site_of(sites, index, task), task);
        return sites;
    }
    std::string location(std::uint32_t function, std::uint32_t block) const {
        return function == nvr::absent ? std::string("root") : task_location(function, block);
    }
    DebugPosition debug_position() const;
    DebugSnapshot debug_snapshot() const;
    DebugValue debug_value(std::uint32_t type, std::uint64_t bits, bool initialized) const;
    std::vector<DebugValue> debug_children(std::uint32_t type, std::uint64_t handle,
                                           std::size_t start, std::size_t count) const;


private:
    friend class Execution;

    struct FrameHeader {
        std::uint32_t function = 0;
        std::uint32_t block = 0;
        // Where the caller receives the result.
        std::uint32_t return_slot = nvr::absent;
        std::uint32_t return_block = 0;
        // The frame's first slot in its stack's slot arena.
        std::size_t base = 0;
        // The first frame of a callback: its return ends invoke_callback.
        bool boundary = false;
        // Tier machinery (tier2_steps.inc): the function program (a
        // tier2::Region) whose Call pushed this frame, where the caller goes
        // on when the frame returns inside a program; null when tier 1 or the
        // dispatcher pushed it. Nothing but run_program reads it: it is not
        // compared by the shadow oracle, dumped, traced, or shown.
        const void* called_from = nullptr;
    };

    // One frame of a FrameStack: its header and its slots. Valid until a
    // frame is pushed onto or popped from that stack. Moving the stack
    // keeps it valid, as moving a vector keeps its elements in place.
    struct Frame {
        std::uint32_t& function;
        std::uint32_t& block;
        const std::uint32_t& return_slot;
        const std::uint32_t& return_block;
        bool& boundary;
        std::uint64_t* slots;
        std::uint8_t* initialized;
    };

    // A storage region of a task (NVR 1.7, docs/runtime/NVM.md, "Storage
    // regions"): its token, the number of frames the task had when it entered
    // it (the frame that owns it is the one at that depth), and the handles of
    // the entries it owns, ascending, which is creation order.
    struct StorageRegion {
        std::uint64_t token = 0;
        std::size_t depth = 0;
        std::vector<std::uint64_t> handles;
    };

    // One open class hook event: its kind, policy word and reference, and the
    // depth of the frame that opened it.
    struct HookEvent {
        std::uint32_t kind = 0;
        std::uint32_t policy = 0;
        std::uint64_t handle = 0;
        std::size_t depth = 0;
        bool operator==(const HookEvent&) const = default;
    };

    // The frames of one task, outermost first. Every frame's slots and
    // initialized flags live in two arenas, one frame after another, so a
    // call or return only moves the end of the arenas. The headers and the
    // arenas are arrays the stack grows itself, by doubling; its record
    // (tier3::FrameRecord) publishes them, so that native code of tier 3
    // pushes and pops frames in them exactly as push and pop_back do.
    class FrameStack {
    public:
        FrameStack() = default;
        FrameStack(FrameStack&& other) noexcept { *this = std::move(other); }
        FrameStack& operator=(FrameStack&& other) noexcept {
            headers_ = std::move(other.headers_);
            slots_ = std::move(other.slots_);
            initialized_ = std::move(other.initialized_);
            record_ = std::exchange(other.record_, tier3::FrameRecord{});
            regions = std::exchange(other.regions, {});
            hooks = std::exchange(other.hooks, {});
            budgets = std::exchange(other.budgets, {});
            charged = std::exchange(other.charged, 0);
            return *this;
        }
        FrameStack(const FrameStack&) = delete;
        FrameStack& operator=(const FrameStack&) = delete;

        std::size_t size() const { return record_.size; }
        bool empty() const { return record_.size == 0; }
        const FrameHeader& header(std::size_t index) const { return headers_[index]; }
        // The innermost frame's FrameHeader::called_from.
        void set_called_from(const void* program) { headers_[record_.size - 1].called_from = program; }

        Frame operator[](std::size_t index) {
            auto& header = headers_[index];
            return Frame{header.function, header.block, header.return_slot, header.return_block, header.boundary,
                         slots_.get() + header.base, initialized_.get() + header.base};
        }
        Frame back() { return (*this)[record_.size - 1]; }
        // Slot values and flags of a frame, for reading in const contexts.
        const std::uint64_t* slots(std::size_t index) const { return slots_.get() + headers_[index].base; }
        const std::uint8_t* initialized(std::size_t index) const { return initialized_.get() + headers_[index].base; }

        // Pushes a frame of `slot_count` slots whose first slots hold the
        // arguments. The other slots are zero and uninitialized.
        void push(std::uint32_t function, std::size_t slot_count, std::span<const std::uint64_t> arguments,
                  std::uint32_t return_slot, std::uint32_t return_block,
                  std::size_t frame_limit = detail::addressable_bytes / sizeof(FrameHeader)) {
            const auto base = record_.slot_size;
            const auto frames = detail::add_elements(record_.size, 1, frame_limit);
            const auto slots = detail::add_elements(base, slot_count, max_slots);
            reserve(frames, slots, frame_limit);
            headers_[record_.size] = FrameHeader{function, 0, return_slot, return_block, base, false, nullptr};
            std::fill_n(slots_.get() + base, slot_count, std::uint64_t{0});
            std::fill_n(initialized_.get() + base, slot_count, std::uint8_t{0});
            std::ranges::copy(arguments, slots_.get() + base);
            std::fill_n(initialized_.get() + base, arguments.size(), std::uint8_t{1});
            record_.size = frames;
            record_.slot_size = slots;
        }

        void pop_back() {
            if (!budgets.empty() && budgets.back().depth == record_.size) budgets.pop_back();
            --record_.size;
            record_.slot_size = headers_[record_.size].base;
        }

        void clear() {
            record_.size = 0;
            record_.slot_size = 0;
            hooks.clear();
            budgets.clear();
            charged = 0;
        }

        // Only a tighter deadline needs an entry. The task's own clock moves
        // with its stack across a suspension, so a sibling never spends it.
        struct Budget {
            std::size_t depth;
            std::uint64_t limit;
            std::uint64_t deadline;
        };
        std::vector<Budget> budgets;
        std::uint64_t charged = 0;
        void begin_budget(std::uint64_t steps) {
            if (!steps) return;
            if (budgets.empty()) charged = 0;
            else if (steps >= budgets.back().deadline - charged) return;
            budgets.push_back({size(), steps, charged + steps});
        }
        std::uint64_t remaining_steps() const {
            return budgets.empty() ? std::numeric_limits<std::uint64_t>::max() : budgets.back().deadline - charged;
        }

        // What native code reads and writes (tier3::FrameRecord).
        tier3::FrameRecord* record() { return &record_; }

        // The task's open storage regions, outermost first (NVR 1.7). They
        // live beside the frames, not in a frame's header, which native code
        // indexes; they move with the stack when the task parks, and native
        // code never touches them: it pops a frame in place only for a
        // function without EnterRegion (tier3::Function::enters_region), and
        // every other return goes through the return helper, which releases
        // them as commit_exit does.
        std::vector<StorageRegion> regions;
        // The task's open class hook events, oldest first
        // (docs/design/Hooks030.md, Recursion). Native code never touches
        // them: a block that opens or closes one runs at tier 1.
        std::vector<HookEvent> hooks;

    private:
        static constexpr std::size_t max_slots = detail::addressable_bytes / sizeof(std::uint64_t);

        // Room for `frames` headers and `slots` slots, keeping what is there.
        void reserve(std::size_t frames, std::size_t slots, std::size_t frame_limit) {
            if (frames > record_.capacity) {
                const auto capacity = detail::grow_capacity(record_.capacity, frames, 16, frame_limit);
                auto grown = std::make_unique<FrameHeader[]>(capacity);
                std::copy_n(headers_.get(), record_.size, grown.get());
                headers_ = std::move(grown);
                record_.headers = headers_.get();
                record_.capacity = capacity;
            }
            if (slots > record_.slot_capacity) {
                const auto capacity = detail::grow_capacity(record_.slot_capacity, slots, 256, max_slots);
                auto grown_slots = std::make_unique_for_overwrite<std::uint64_t[]>(capacity);
                auto grown_flags = std::make_unique_for_overwrite<std::uint8_t[]>(capacity);
                std::copy_n(slots_.get(), record_.slot_size, grown_slots.get());
                std::copy_n(initialized_.get(), record_.slot_size, grown_flags.get());
                slots_ = std::move(grown_slots);
                initialized_ = std::move(grown_flags);
                record_.slots = slots_.get();
                record_.initialized = initialized_.get();
                record_.slot_capacity = capacity;
            }
        }

        std::unique_ptr<FrameHeader[]> headers_;
        std::unique_ptr<std::uint64_t[]> slots_;
        std::unique_ptr<std::uint8_t[]> initialized_;
        tier3::FrameRecord record_;
    };

    static_assert(std::is_standard_layout_v<FrameHeader>);
#ifndef NEURA_WASM_RUNTIME
    static_assert(sizeof(FrameHeader) == tier3::frame_offsets::header_bytes);
    static_assert(offsetof(FrameHeader, function) == tier3::frame_offsets::function &&
                  offsetof(FrameHeader, block) == tier3::frame_offsets::block &&
                  offsetof(FrameHeader, return_slot) == tier3::frame_offsets::return_slot &&
                  offsetof(FrameHeader, return_block) == tier3::frame_offsets::return_block &&
                  offsetof(FrameHeader, base) == tier3::frame_offsets::base &&
                  offsetof(FrameHeader, boundary) == tier3::frame_offsets::boundary &&
                  offsetof(FrameHeader, called_from) == tier3::frame_offsets::called_from);
    static_assert(sizeof(std::size_t) == 8);
#endif

    enum class TaskState {
        Running, Runnable, Joining, LeavingScope, Finished,
        // Parked on a channel, a timer, several operations at once, or an
        // overlapping host request.
        Sending, Receiving, TimerWait, Selecting, HostWait,
        // Parked until another task leaves a guard.
        GuardWait,
    };

    struct TaskScope {
        std::uint64_t id = 0;
        std::size_t frame_depth = 0;
        std::size_t live_children = 0;
        std::vector<std::uint64_t> children;
    };

    // The cancellation state of an open scope, by scope identity. Scopes
    // are numbered in creation order.
    struct ScopeRecord {
        std::uint64_t owner = 0;
        // The context the owner inherited: the scope that spawned it.
        std::uint64_t parent = 0;
        bool cancelled = false;
        bool deadline_passed = false;
        std::uint64_t cancelled_tick = 0;
        std::int64_t deadline = nvr::no_deadline;
    };

    struct SelectEntry {
        nvr::SelectArm kind = nvr::SelectArm::Receive;
        // The channel or timer object, or the task of a join.
        std::uint64_t handle = 0;
        std::uint64_t value = 0;
        std::uint32_t value_type = nvr::absent;
    };

    struct Pending {
        std::uint32_t import = 0;
        std::uint32_t success_slot = nvr::absent;
        std::uint32_t success_block = 0;
        std::uint32_t error_slot = nvr::absent;
        std::uint32_t error_block = 0;
    };

    // The heap cells charged for scheduler records. A task record with its
    // place in the task table measured about 160 bytes (Concurrency.md
    // section 10.3); a channel and a timer are charged in proportion, and
    // each buffered message one cell more.
    static constexpr std::uint64_t task_record_cells = 20;
    static constexpr std::uint64_t channel_record_cells = 16;
    static constexpr std::uint64_t timer_record_cells = 8;
    static constexpr std::uint64_t guard_record_cells = 8;
    static constexpr std::uint64_t parallel_item_cells = 8;
    // A started host request (NVR 1.14), from its start until it is taken or
    // dropped (Concurrency.md section 10.3). Its answer is host data outside
    // the heap until the take converts it.
    static constexpr std::uint64_t started_request_cells = 8;

    // A plain join parks at most once for a given child: after the child
    // finishes, any later join is immediate. IDs are not recycled in a run.
    // The parent record supplies the wait owner. This short-lived typed
    // view uses that task's wait fields; it is never stored or queued.
    struct JoinWait {
        std::uint64_t& child;
        std::uint32_t& destination;

        void register_child(std::uint64_t child_id, std::uint32_t slot) {
            child = child_id;
            destination = slot;
        }

        struct Result {
            std::uint32_t destination;
            std::uint64_t value;
        };

        std::optional<Result> complete(std::uint64_t child_id, std::uint64_t value) {
            if (child == 0 || child != child_id) return std::nullopt;
            child = 0;
            return Result{std::exchange(destination, nvr::absent), value};
        }
    };

    // Task-owned frames between dispatches. The reference turn temporarily
    // leases the frame arenas, regions and call budgets. This preserves
    // FrameStack's existing move/clear rules for in-flight hook events.
    // A future worker handoff must synchronize these two transfer points.
    class TaskContinuation {
    public:
        void publish_from(FrameStack& active) noexcept {
            suspended_ = std::move(active);
            active.clear();
        }

        void restore_to(FrameStack& active) noexcept {
            active = std::move(suspended_);
        }

        FrameStack& suspended() { return suspended_; }
        const FrameStack& suspended() const { return suspended_; }

    private:
        FrameStack suspended_;
    };

    struct Task {
        std::uint64_t parent = 0;
        std::size_t parent_scope = 0;
        // The scope that spawned the task: its cancellation context.
        std::uint64_t context = 0;
        // Spawned without a result slot: nothing can join it, so its record
        // is released when it finishes instead of when its scope closes.
        bool unjoinable = false;
        std::uint32_t spawn_function = nvr::absent;
        std::uint32_t spawn_block = nvr::absent;
        std::uint32_t result_type = nvr::absent;
        std::uint64_t result = 0;
        TaskState state = TaskState::Running;
        TaskContinuation continuation;
        std::vector<TaskScope> scopes;
        // Mutually exclusive parked operations share this storage: a
        // child ID, channel, timer, guard, or host request sequence.
        std::uint64_t waiting_for = 0;
        std::uint32_t join_slot = nvr::absent;

        JoinWait plain_join_wait() { return {waiting_for, join_slot}; }
        std::uint64_t plain_join_child() const { return waiting_for; }
        bool close_on_wake = false;
        // Sending: the value in flight.
        std::uint64_t wait_value = 0;
        std::uint32_t wait_value_type = nvr::absent;
        // Selecting: the arms in source order.
        std::vector<SelectEntry> select;
        // Selects this task has committed. A scan starts at this count
        // modulo the number of arms, so no ready arm starves another.
        std::uint64_t selects = 0;
        // Timers this task's selects armed by taking `_`; released when the
        // task finishes, unless another task waits on one. Entries of timers
        // that fired are pruned when the list doubles, so it stays within
        // twice the armed timers, which the heap limit bounds.
        // Each entry is the timer's handle and its number, which no later
        // timer shares, so a reused handle never names another timer.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> armed_timers;
        std::size_t armed_timers_pruned = 0;
        // A received value or a selected join's result, until Take.
        bool stashed = false;
        std::uint64_t stash = 0;
        std::uint32_t stash_type = nvr::absent;
        // HostWait: where the response goes.
        Pending pending;
        bool cancellable = false;
        bool cancel_sent = false;
        // HostWait in request-wait on a started host request (NVR 1.14):
        // `waiting_for` is its sequence number, `join_slot` the outcome's
        // slot, and the cancel flags are the request's own, in its record.
        bool started_wait = false;
        // Parked in request-wait or a select, the task was woken by a started
        // request's answer that is not valid: when it next runs, it traps
        // InvalidCompletion with this detail at the block of the operation
        // that waited (`fault_block`), its own trap and not the delivery's.
        bool deferred_fault = false;
        TrapKind deferred_kind = TrapKind::InvalidCompletion;
        std::string deferred_detail;
        std::uint32_t fault_block = nvr::absent;
        // For --profile: the steps the task executed, and the scheduling
        // decisions that passed while it was in its current state.
        bool started = false;
        std::uint64_t steps = 0;
        std::uint64_t since_tick = 0;
        std::uint64_t runnable_ticks = 0;
        std::uint64_t channel_ticks = 0;
        std::uint64_t host_ticks = 0;
    };

    // A parked select arm's generation is the owner's commit count at
    // registration. Other wait kinds leave the arm absent. The isolated
    // resident channel profile stamps an ordinary wait with its park turn.
    struct Waiter {
        std::uint64_t task = 0;
        std::uint32_t arm = nvr::absent;
        std::uint64_t generation = 0;

        bool select_arm() const { return arm != nvr::absent; }
    };

    // Scheduler state of an object the image opened as a channel, keyed by
    // the object's handle and released when the object is collected.
    struct Channel {
        // Creation order, for dumps: the handle is not stable across builds.
        std::uint64_t number = 0;
        std::uint32_t type = 0;
        std::uint64_t capacity = 0;
        bool closed = false;
        std::deque<std::uint64_t> buffer;
        std::deque<Waiter> senders;
        std::deque<Waiter> receivers;
    };

    struct Timer {
        std::uint64_t number = 0;
        std::int64_t deadline = 0;
        bool fired = false;
        bool armed = false;
        std::deque<Waiter> waiters;
    };

    // A guard owns one value, which never leaves it except to the one task
    // that has entered. Keyed by the guard object's handle.
    struct Guard {
        std::uint64_t number = 0;
        std::uint64_t value = 0;
        std::uint32_t type = 0;
        bool held = false;
        std::uint64_t holder = 0;
        std::deque<Waiter> waiters;
    };

    // A transferable value detached from any heap: scalars as their bits,
    // and the objects and texts a reference reaches as numbered nodes. A
    // parallel item receives its argument and returns its result in this
    // form, so it shares no heap with the run that started it.
    struct PortableGraph {
        struct Node {
            EntryKind kind = EntryKind::Object;
            std::uint32_t type = 0;
            std::string bytes;
            // A scalar field's bits, or for a reference field the number of
            // the node it names plus one; zero is nil.
            std::vector<std::uint64_t> cells;
            std::vector<std::uint8_t> initialized;
            std::vector<std::uint8_t> reference;
        };
        std::vector<Node> nodes;
        std::uint64_t root = 0;
        bool reference = false;

        std::uint64_t cells() const {
            std::uint64_t total = 1;
            for (const auto& node : nodes) total += 1 + node.cells.size() + node.bytes.size();
            return total;
        }
    };

    using GlobalsSnapshot = std::vector<std::pair<std::uint32_t, PortableGraph>>;

    // One isolated item of a parallel map (Concurrency.md section 12).
    struct ParallelItem {
        std::uint64_t id = 0;
        // The item's position in its map, for diagnostics.
        std::uint64_t index = 0;
        std::uint32_t function = 0;
        PortableGraph argument;
        std::shared_ptr<const GlobalsSnapshot> globals;
        // The steps the item may take: its declared limit, or the steps the run
        // had left when it started if that is fewer (`clamped`).
        std::uint64_t max_steps = 0;
        bool clamped = false;
        // The heap cells the item may hold: its declared limit, or the cells the
        // run had left when it started if that is fewer (`clamped_cells`).
        std::uint64_t max_cells = 0;
        bool clamped_cells = false;
        std::uint64_t charged_cells = 0;
        // The run's live cells when the item started (after the collection
        // that bounds its budget, if one ran), with the item's charged cells
        // counted, and the peak of the item's own heap, set when it ends by
        // any path. Their sum, at the join, is a bound on the limit the item
        // needs, and goes into the run's peak (docs/runtime/NVM.md, "Heap").
        std::uint64_t start_live_cells = 0;
        std::uint64_t own_peak_cells = 0;
        bool started = false;
        bool done = false;
        bool trapped = false;
        bool call_limit_trap = false;
        Trap trap;
        PortableGraph result;
        std::uint64_t steps = 0;
    };

    struct Parallel {
        // In order of their identities. An item leaves when it is finished.
        std::deque<std::unique_ptr<ParallelItem>> items;
        std::uint64_t next_id = 1;
        // Items started since the last time none was outstanding: one map.
        std::uint64_t batch = 0;
        std::shared_ptr<const GlobalsSnapshot> globals;
#ifndef NEURA_WASM_RUNTIME
        // Worker threads take the lowest unstarted item. Everything below
        // is guarded by the mutex.
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<ParallelItem*> unstarted;
        std::vector<std::thread> workers;
        bool stopping = false;
#endif
    };

    // A host request a task started without parking (NVR 1.14
    // request-start), by sequence number in Scheduler::started. It belongs
    // to the task that started it. Its completion is kept as the provider's
    // host data, unconverted, until that task takes it (request-take) or
    // the record is dropped, so a delivery never faults.
    struct Started {
        std::uint64_t task = 0;
        std::uint32_t import = 0;
        bool delivered = false;
        bool cancellable = false;
        bool cancel_sent = false;
        // The task finished first: the answer is dropped when it arrives.
        bool orphaned = false;
        // The task is parked on it: in request-wait when `arm` is absent,
        // otherwise in that select arm.
        bool waited = false;
        std::uint32_t arm = nvr::absent;
        std::uint64_t selection_generation = 0;
        HostCompletion completion;
        // The cells the answer counts toward --max-held-answer-cells, or, for
        // an answer that would have passed it, `over_limit` (its host data is
        // dropped at delivery and observing it traps HeapLimit).
        std::uint64_t answer_cells = 0;
        bool over_limit = false;
        // Why the delivered answer is not a valid answer of the import (a
        // process exit where the plain path would trap, or an error value
        // wider than uint32), or empty. Set at delivery without faulting; the
        // first request-wait, select commit or request-take that observes it
        // traps InvalidCompletion with this detail.
        std::string problem;
    };

    // An armed deadline: a scope's, or a timer some task waits for.
    struct Deadline {
        bool scope = false;
        std::uint64_t id = 0;
    };

    struct Scheduler {
        std::map<std::uint64_t, Task> tasks;
        std::deque<std::uint64_t> runnable;
        std::uint64_t current = 0;
        std::uint64_t next_id = 1;
        std::uint64_t live = 1;
        std::uint64_t peak_live = 1;
        std::uint64_t polls = 0;
        // Scheduling decisions made so far.
        std::uint64_t ticks = 0;
        // No task is running: the next step begins by choosing one.
        bool deciding = false;
        // The driver has been offered this decision's Poll event.
        bool polled = false;
        std::uint64_t next_scope = 1;
        std::map<std::uint64_t, ScopeRecord> scopes;
        // Absolute step ceilings. Scopes owned by different tasks may
        // finish out of order, so a single saved limit would be unsound.
        // The limit without them is the machine's ceiling_steps_.
        struct Budget {
            std::uint64_t limit, steps;
        };
        std::map<std::uint64_t, Budget> budgets;
        // Looked up by handle only, so their order never affects a run.
        std::unordered_map<std::uint64_t, Channel> channels;
        std::unordered_map<std::uint64_t, Timer> timers;
        std::unordered_map<std::uint64_t, Guard> guards;
        std::uint64_t next_channel = 1;
        std::uint64_t next_timer = 1;
        std::uint64_t next_guard = 1;
        std::uint64_t queued = 0;
        std::uint64_t peak_queued = 0;
        // Overlapping host requests by sequence number, with their tasks.
        // A started request is here until it is delivered.
        std::map<std::uint64_t, std::uint64_t> requests;
        std::uint64_t peak_requests = 0;
        // Started host requests (NVR 1.14) by sequence number, from their
        // start until they are taken or dropped, and how many of them are
        // delivered and not yet taken or dropped.
        std::map<std::uint64_t, Started> started;
        std::uint64_t held = 0;
        // Cells of held answers (--max-held-answer-cells), and how many
        // unreleased records hold an answer that would have passed it.
        std::uint64_t held_answer_cells = 0;
        std::uint64_t over_limit_records = 0;
        // Equal deadlines expire in the order they were armed.
        std::multimap<std::int64_t, Deadline> deadlines;
        // Requests whose cancellation the driver has yet to be told.
        std::deque<std::uint64_t> cancellations;
        // What released tasks did, by spawn site in order of first spawn.
        std::vector<TaskSiteProfile> sites;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t> site_index;
    };

    // Whether `completion`, a process exit, is a valid answer of `import`: the
    // rule under which the plain path ends the run with its status.
    bool valid_process_exit(const nvr::Import& import, const HostCompletion& completion) const {
        using Kind = nvr::TypeKind;
        const auto status = *completion.exit_status;
        return completion.success && import.name == "neura.process.exit" && import.interface_version == 1 &&
               import.parameter_types.size() == 1 && type(import.parameter_types.front()) == nvr::Type{Kind::Signed, 32} &&
               type(import.success_type).kind == Kind::Void && type(import.error_type) == nvr::Type{Kind::Unsigned, 32} &&
               status >= 0 && status <= 255;
    }

    void finish_with_exit(std::int32_t status) {
        Event event;
        event.kind = Event::Kind::Completed;
        event.status = status;
        event.result = static_cast<std::uint64_t>(status);
        set_finished(std::move(event));
    }

    // Writes a host response into the frame that waits for it and moves that
    // frame to the continuation the response selects.
    void apply_completion(FrameStack& frames, const Pending& pending, const HostCompletion& completion) {
        const auto& import = image_.imports[pending.import];
        if (completion.exit_status) {
            if (!valid_process_exit(import, completion)) {
                fault(TrapKind::InvalidCompletion, "invalid process exit completion");
            }
            finish_with_exit(*completion.exit_status);
            return;
        }
        const auto type = completion.success ? import.success_type : import.error_type;
        const auto slot = completion.success ? pending.success_slot : pending.error_slot;
        if (image_.types[type].kind == nvr::TypeKind::Void) {
            // A void result is the empty value, so a replayed trace cannot
            // pass a value where the program receives none.
            if (const auto held = host_value_holds(completion.value); !held.empty())
                fault(TrapKind::InvalidCompletion, "host completion for void holds " + held);
        } else {
            std::vector<std::uint64_t> temporary_roots;
            auto remaining = limits_.max_heap_cells;
            const auto value = host_to_value(completion.value, type, temporary_roots, remaining, 0);
            auto frame = frames.back();
            frame.slots[slot] = value;
            frame.initialized[slot] = 1;
        }
        frames.back().block = completion.success ? pending.success_block : pending.error_block;
    }

    ObservableStream* authorize_observable_async_delivery(std::uint64_t sequence, const HostCompletion& completion) {
        auto* stream = limits_.observable_stream;
        if (!stream || !stream->allows_async_checkpoint()) return nullptr;
        if (!scheduler_ || finished_ || stream->failed())
            unsupported_observable("unsupported mixed ordinary async completion");
        const bool cancel_result = stream->prepared_async_cancelled();
        if (completion.exit_status || (cancel_result
                ? completion.success || completion.value != HostValue{host_error::cancelled, {}, {}}
                : !completion.success || completion.value != HostValue{}))
            unsupported_observable("ordinary async completion disagrees with its authorized result");
        const auto pending = scheduler_->requests.find(sequence);
        if (pending == scheduler_->requests.end())
            unsupported_observable("mixed async completion lacks exact pending authority");
        auto scope = scoped_host_request_scope(pending->second, sequence);
        if (stream->allows_cancellable_async_checkpoint()) {
            const auto parked = observable_host_wait_debug(pending->second, sequence);
            if (!parked || !parked->scope_cancelled || !parked->cancel_sent || parked->cancellation_queued)
                unsupported_observable("cancellable host completion preceded its exact VM notice");
            scope = parked->scope;
        }
        if (!stream->checks_async_completion(pending->second, scope, sequence, scheduler_->ticks))
            unsupported_observable("mixed async completion lacks exact pending authority");
        // Do not let a future-sample answer outrun an independently armed
        // scope expiry, even when a malformed archive's host pair matches.
        // This strict profile defines deadline-first at a time tie.
        const auto sample = stream->prepared_async_sample();
        if (!sample || sample > INT64_MAX)
            unsupported_observable("mixed async completion has an invalid virtual sample");
        if (!scheduler_->deadlines.empty() &&
            scheduler_->deadlines.begin()->first <= static_cast<std::int64_t>(sample))
            unsupported_observable("mixed async completion attempted to overtake an earlier scope deadline");
        return stream;
    }

    void deliver(std::uint64_t sequence, const HostCompletion& completion) {
        const auto found = scheduler_ ? scheduler_->requests.find(sequence) : decltype(scheduler_->requests.end()){};
        if (!scheduler_ || found == scheduler_->requests.end()) {
            throw std::logic_error("deliver() called for a host request that is not pending");
        }
        const auto id = found->second;
        scheduler_->requests.erase(found);
        if (finished_) return;
        if (const auto record = scheduler_->started.find(sequence); record != scheduler_->started.end()) {
            deliver_started(record, completion);
            return;
        }
        auto& task = scheduler_->tasks.at(id);
#ifndef NEURA_WASM_RUNTIME
        if (persistent_host_frames_) [[unlikely]] restore_persistent_host(id, sequence, task, false);
#endif
        // A fault while the response is copied in belongs to the waiting
        // task. The task that is running, if one is, stays the current one.
        const auto running = scheduler_->current;
        scheduler_->current = id;
        emit(TaskEvent::Kind::HostCompletion, id, sequence,
             [&] { return image_.imports[task.pending.import].name; });
        try {
            {
#ifndef NEURA_WASM_RUNTIME
                ScopedConversionRootOrigin conversion(*this, id, sequence, task);
#endif
                apply_completion(task.continuation.suspended(), task.pending, completion);
            } // The destination frame now owns the value, or conversion unwound.
            if (!finished_) make_runnable(id, task);
            scheduler_->current = running;
        } catch (const Fault& fault) {
            trap(fault);
        }
    }

    // The delivery of a started host request (NVR 1.14). Nothing is
    // converted, so it cannot fault, whatever its task is doing. An orphaned
    // request's answer is dropped; otherwise the record keeps it and wakes
    // its task if the task waits for it.
    void deliver_started(std::map<std::uint64_t, Started>::iterator found, const HostCompletion& completion) {
        const auto sequence = found->first;
        auto& record = found->second;
        const auto& import = image_.imports[record.import];
        emit(TaskEvent::Kind::HostCompletion, record.task, sequence, [&] { return import.name; });
        // A process exit is the service's effect, not a value: where the plain
        // path would end the run with its status, so does this delivery,
        // whatever became of the record.
        if (completion.exit_status && valid_process_exit(import, completion)) {
            finish_with_exit(*completion.exit_status);
            return;
        }
        if (record.orphaned) {
            drop_started(found);
            return;
        }
        record.delivered = true;
        record.completion = completion;
        record.problem = completion_problem(completion);
        if (record.problem.empty() && completion.success) {
            // Counted from the answer alone, so the same for a given trace in
            // every run; an answer that would pass the limit is not held.
            const auto cells = answer_cells(completion.value, import.success_type, 0);
            if (cells > held_answer_limit() - std::min(held_answer_limit(), scheduler_->held_answer_cells)) {
                record.over_limit = true;
                record.completion.value = HostValue{};
                ++scheduler_->over_limit_records;
            } else {
                record.answer_cells = cells;
                scheduler_->held_answer_cells += cells;
                peak_held_cells_ = std::max(peak_held_cells_, scheduler_->held_answer_cells);
            }
        }
        ++scheduler_->held;
        scheduler_->peak_requests = std::max(scheduler_->peak_requests, pending_request_count());
        if (!record.waited) return;
        record.waited = false;
        const auto owner = record.task;
        const Waiter wait{owner, record.arm, record.selection_generation};
        if (wait.select_arm() && !registered_selection(wait)) return;
        auto& task = scheduler_->tasks.at(owner);
        const bool observable = record.problem.empty() && !record.over_limit;
        if (!observable) {
            // The task that waits traps when it runs, at its operation.
            const auto [kind, detail] = observation_fault(record);
            task.deferred_fault = true;
            task.deferred_kind = kind;
            task.deferred_detail = detail;
        }
        if (record.arm == nvr::absent) {
            task.started_wait = false;
            if (observable) {
                const auto outcome = request_outcome(record);
                write_result(task.continuation.suspended().back(), task.join_slot, outcome);
                // The outcome of an error carries the whole answer: the record goes.
                if (!record.completion.success) drop_started(found);
            }
            make_runnable(owner, task);
        } else {
            complete_waiter(wait, nvr::SchedulerOutcome::Done);
        }
    }

    std::uint64_t held_answer_limit() const {
        return limits_.max_held_answer_cells != 0 ? limits_.max_held_answer_cells : limits_.max_heap_cells;
    }

    std::string held_answer_text() const {
        return "held host answers exceed " + std::to_string(held_answer_limit()) + " cells";
    }

    // The heap cells host_to_value would charge to convert `value` to
    // `type_index`: one per entry plus one per field, element or byte.
    std::uint64_t answer_cells(const HostValue& value, std::uint32_t type_index, unsigned depth) const {
        if (depth > 128) return 0; // the take traps on such nesting
        const auto& t = type(type_index);
        switch (t.kind) {
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes:
            return 1 + value.bytes.size();
        case nvr::TypeKind::Object:
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const bool tuple = t.kind == nvr::TypeKind::Object;
            if (!tuple && byte_element(t.reference)) return 1 + value.bytes.size();
            std::uint64_t cells = 1 + value.elements.size();
            for (std::size_t i = 0; i < value.elements.size(); ++i) {
                std::uint32_t element = t.reference;
                if (tuple) {
                    const auto& fields = image_.layouts[t.reference].fields;
                    if (i >= fields.size()) break;
                    element = fields[i];
                }
                if (nvr::is_reference(type(element).kind)) cells += answer_cells(value.elements[i], element, depth + 1);
            }
            return cells;
        }
        default:
            return 0;
        }
    }

    // The trap of the operation that observes a delivered answer it cannot
    // have: an invalid one, or one over --max-held-answer-cells.
    std::pair<TrapKind, std::string> observation_fault(const Started& record) const {
        if (!record.problem.empty()) return {TrapKind::InvalidCompletion, record.problem};
        return {TrapKind::HeapLimit, held_answer_text()};
    }

    void observe(const Started& record) const {
        if (!record.problem.empty() || record.over_limit) {
            const auto [kind, detail] = observation_fault(record);
            fault(kind, detail);
        }
    }

    // Why a started request's delivered answer cannot be observed, or empty
    // (see Started::problem). A success value is checked when it is taken.
    std::string completion_problem(const HostCompletion& completion) const {
        if (completion.exit_status) return "invalid process exit completion";
        if (!completion.success && (completion.value.bits & ~std::uint64_t{0xffffffffU}) != 0) {
            return "numeric completion exceeds its width";
        }
        return {};
    }

    // What request-wait reports for a delivered request with a valid answer:
    // 0 for success, or 1 | code << 32 for the uint32 error code.
    static std::uint64_t request_outcome(const Started& record) {
        if (record.completion.success) return 0;
        return 1 | (record.completion.value.bits << 32);
    }

    // Releases a started request's record: it is taken, or dropped.
    void drop_started(std::map<std::uint64_t, Started>::iterator found) {
        if (found->second.delivered) --scheduler_->held;
        scheduler_->held_answer_cells -= found->second.answer_cells;
        if (found->second.over_limit) --scheduler_->over_limit_records;
        scheduler_->started.erase(found);
        remove_live_cells(started_request_cells);
    }

    // What counts toward --max-pending-requests: the overlapping requests in
    // flight, started ones included, and the started requests delivered and
    // not yet taken or dropped.
    std::uint64_t pending_request_count() const { return scheduler_->requests.size() + scheduler_->held; }

    std::uint8_t host_mode(std::uint32_t import) const {
        return limits_.host_modes && import < limits_.host_modes->size() ? (*limits_.host_modes)[import] : 0;
    }

    void check_device() const {
#ifdef NEURA_WASM_RUNTIME
        if (limits_.graph_device) throw std::invalid_argument("the browser runtime has no graph device");
#else
        if (limits_.graph_device && &limits_.graph_device->image() != &image_) {
            throw std::invalid_argument("graph device was created for another image");
        }
#endif
    }

    void stop_tracking_heap() {
        if (auto* heap = std::exchange(fleet_heap_, nullptr)) heap->subtract(live_cells_);
    }

    void set_finished(Event event) {
        if (resident_spawn_authority_ && (event.kind != Event::Kind::Completed || event.status != 0))
            resident_spawn_authority_->abandon();
#ifndef NEURA_WASM_RUNTIME
        stop_resident_scope();
        discard_future_heap_read();
        restore_all_persistent_hosts();
#endif
#ifndef NEURA_WASM_RUNTIME
        pending_worker_join_.reset();
        stop_reference_native_workers();
        stop_exclusive_scalar_pool();
        stop_queued_scalars();
        stop_scalar_pool();
#endif
        // Whatever the run leaves open (a trap, or an image that did not
        // release) is released with it, so no region cell outlives the run.
        if (!limits_.keep_regions_at_end) release_all_regions();
        finished_ = std::move(event);
        if (resident_fifo_authority_) resident_fifo_authority_->finished();
        stop_tracking_heap();
#ifndef NEURA_WASM_RUNTIME
        if (resident_spawn_authority_ && !resident_spawn_authority_->failed()) {
            const auto& stats = resident_scope_->stats;
            const auto total = resident_spawn_authority_->children() + 1;
            if (scheduler_->live != 1 || !scheduler_->runnable.empty() || stats.submitted != total ||
                stats.completed != total || stats.stopped_claims ||
                stats.workers_joined != (resident_spawn_authority_->recording_cohort() ? 2u : 1u) ||
                (resident_spawn_authority_->close_cohort() && (stats.channel_closed != 2 ||
                 stats.rooted_worker_blocks != stats.returned_frame_packets ||
                 (resident_spawn_authority_->recording_cohort() &&
                  (!stats.channel_pair_overlaps || stats.channel_pair_peer_revoked ||
                   stats.channel_pair_overlaps != stats.channel_pair_peer_retired)))) ||
                resident_spawn_joined_ != (std::uint32_t{1} << total) - 2)
                refuse_resident_spawn("resident replay VM did not drain its exact child and root");
            resident_spawn_authority_->finish(static_cast<std::uint32_t>(finished_->status));
        }
#endif
        if (auto* stream = limits_.observable_stream) {
            if (finished_->kind == Event::Kind::Completed && observable_waits_->empty() && !observable_deadline_)
                stream->complete(static_cast<std::uint32_t>(finished_->status));
            else stream->abandon(); // Trap/effect virtualization is outside this first profile.
        }
    }

    // A fault becomes the run's trap: the event, and the task dump that
    // --task-dump asks for on a trap.
    Event trap(const Fault& failure) {
        if (failure.dump && limits_.task_dump && limits_.task_dump->on_trap && limits_.task_dump->write) {
            limits_.task_dump->write(dump_tasks(limits_.task_dump->format));
        }
        Event event;
        event.kind = Event::Kind::Trapped;
        event.trap = failure.trap;
        if (resident_fifo_authority_) resident_fifo_authority_->terminal(
            {scheduler_ ? scheduler_->current : 0, scheduler_ ? scheduler_->ticks : 0, steps_,
             event.trap.function, event.trap.block}, true,
            (std::uint64_t(event.trap.kind) << 32) | event.trap.reason, 0, event.trap.detail);
        set_finished(event);
        return event;
    }

    [[noreturn]] void fault(TrapKind kind, std::string detail = {}, std::uint32_t reason = 0) const {
        Trap trap;
        trap.kind = kind;
        trap.reason = reason;
        trap.detail = std::move(detail);
        const bool dump = scheduler_ && kind != TrapKind::Deadlock;
        if (dump) {
            // The trapping task and its spawn chain. A long chain keeps its
            // ends: the task itself and the tasks nearest the root.
            constexpr std::size_t shown = 4;
            // Between tasks, as when a deadline expires, the last task that
            // ran may already be released; the chain then starts nowhere.
            std::vector<std::uint64_t> chain;
            for (auto id = scheduler_->current; id != 0;) {
                const auto found = scheduler_->tasks.find(id);
                if (found == scheduler_->tasks.end()) {
                    chain.clear();
                    break;
                }
                chain.push_back(id);
                id = found->second.parent;
            }
            if (!trap.detail.empty()) trap.detail += " ";
            trap.detail += "(task " + std::to_string(scheduler_->current);
            for (std::size_t i = 0; i < chain.size(); ++i) {
                if (chain.size() > 2 * shown && i == shown) {
                    trap.detail += " ... " + std::to_string(chain.size() - 2 * shown) + " more spawns ...";
                    i = chain.size() - shown;
                }
                const auto& task = scheduler_->tasks.at(chain[i]);
                trap.detail += " spawned at " + task_location(task.spawn_function, task.spawn_block) +
                               " by task " + std::to_string(task.parent);
            }
            trap.detail += ")";
        }
        if (!frames_.empty()) {
            const auto top = frames_.size() - 1;
            trap.function = frames_.header(top).function;
            trap.block = frames_.header(top).block;
            for (auto index = top; index-- > 0;) {
                trap.callers.emplace_back(frames_.header(index).function, frames_.header(index).block);
            }
        }
        throw Fault{std::move(trap), dump};
    }

    const nvr::Type& type(std::uint32_t index) const { return image_.types[index]; }

    // The declared element width of array or list type `collection`.
    ElementWidth collection_width(std::uint32_t collection) const {
        return element_width(type(type(collection).reference));
    }

    // The component types of the elements of collection type `collection`
    // when they are aggregates, or null (NVR 1.7).
    const std::vector<std::uint32_t>* components_of(std::uint32_t collection) const {
        return aggregates_ ? nvr::collection_components(image_, collection) : nullptr;
    }

    // The component positions that hold references, as a trace plan of the
    // aggregate's layout, for the collection type `collection`.
    const std::vector<std::size_t>& component_plan(std::uint32_t collection, const std::vector<std::uint32_t>& fields) {
        return trace_plan(layout_traces_, type(type(collection).reference).reference, image_.layouts.size(), fields);
    }

    // --- Storage regions (NVR 1.7) ---------------------------------------

    bool region_released(std::uint64_t handle) const {
        if (released_handles_.empty()) return false;
        auto at = released_handles_.upper_bound(handle);
        if (at == released_handles_.begin()) return false;
        --at;
        return handle <= at->second;
    }

    void note_released(std::uint64_t handle) {
        auto next = released_handles_.lower_bound(handle);
        if (next != released_handles_.end() && next->first == handle + 1) {
            const auto last = next->second;
            next = released_handles_.erase(next);
            next = released_handles_.emplace_hint(next, handle, last);
        } else {
            next = released_handles_.emplace_hint(next, handle, handle);
        }
        if (next != released_handles_.begin()) {
            auto before = std::prev(next);
            if (before->second + 1 == next->first) {
                before->second = next->second;
                released_handles_.erase(next);
            }
        }
    }

    void ensure_stack_cells(std::uint64_t cells, std::string_view action) const {
        if (cells > limits_.max_stack_cells || live_stack_cells_ > limits_.max_stack_cells - cells) {
            fault(TrapKind::StackLimit, std::string(action) + std::to_string(cells) + " cells");
        }
    }

    void record_stack_cells(std::uint64_t cells) {
        live_stack_cells_ += cells;
        peak_stack_cells_ = std::max(peak_stack_cells_, live_stack_cells_);
    }

    void add_stack_cells(std::uint64_t cells, std::string_view action) {
        ensure_stack_cells(cells, action);
        record_stack_cells(cells);
    }

    void remove_stack_cells(std::uint64_t cells) { live_stack_cells_ -= cells; }

    // Frees the entries of the region at `index` of `frames`, in creation
    // order, and closes it. Handles are not reused: an access finds no entry.
    void release_region(FrameStack& frames, std::size_t index) {
        auto handles = std::move(frames.regions[index].handles);
        frames.regions.erase(frames.regions.begin() + static_cast<std::ptrdiff_t>(index));
        release_region_entries(handles);
    }

    void release_region_entries(const std::vector<std::uint64_t>& handles) {
        if (!handles.empty()) reject_gc_journal_epoch();
        for (const auto handle : handles) {
            const auto item = heap_.find(handle);
            if (!item) continue;
            remove_stack_cells(heap_.cells(item));
            heap_.free(handle);
            note_released(handle);
        }
    }

    // Releases every region of `frames` entered at frame depth `depth` or
    // deeper, the innermost first: what a frame's return, a trap or a task's
    // end leaves open.
    void release_regions_from(FrameStack& frames, std::size_t depth) {
        while (!frames.regions.empty() && frames.regions.back().depth >= depth) {
            release_region(frames, frames.regions.size() - 1);
        }
        // A trap or the end of a run also ends the class hook events it had
        // open; a frame's return checks its own after this.
        if (depth == 0) frames.hooks.clear();
    }

    void release_all_regions() {
        release_regions_from(frames_, 0);
        if (scheduler_) {
            for (auto& [id, task] : scheduler_->tasks) release_regions_from(task.continuation.suspended(), 0);
        }
        release_region_entries(static_handles_);
        static_handles_.clear();
    }

    std::size_t region_index(std::uint64_t token) {
        const auto& regions = frames_.regions;
        const auto at = std::lower_bound(regions.begin(), regions.end(), token,
                                         [](const StorageRegion& r, std::uint64_t t) { return r.token < t; });
        if (at == regions.end() || at->token != token) {
            fault(TrapKind::InvalidRegion, "token " + std::to_string(token) + " is not a live region of this task");
        }
        return static_cast<std::size_t>(at - regions.begin());
    }

    // The region of the running task that owns `handle`, or its count.
    std::size_t owning_region(std::uint64_t handle) const {
        const auto& regions = frames_.regions;
        for (std::size_t i = 0; i < regions.size(); ++i) {
            if (std::ranges::binary_search(regions[i].handles, handle)) return i;
        }
        return regions.size();
    }

    // Makes the entry just created under `handle` an entry of region `index`.
    template<bool Transferred = false, typename Allocate>
    std::uint64_t materialize_region_collection(std::uint64_t token, std::uint64_t words, Allocate&& allocate_region) {
        auto& handles = region_handles(token);
        if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
        const auto cells = words + 1;
        ensure_stack_cells(cells, "region allocation of ");
        // Reserve both authority metadata and the heap header before
        // consuming external storage. A failed reserve leaves no handle or
        // region ownership published, and the parcel remains owned by RAII.
        if constexpr (Transferred) handles.reserve(handles.size() + 1);
        const auto handle = allocate_region();
        adopt(handles, handle);
        record_stack_cells(cells);
        return handle;
    }

    std::vector<std::uint64_t>& region_handles(std::uint64_t token) {
        return token == nvr::static_region_token ? static_handles_ : frames_.regions[region_index(token)].handles;
    }

    void adopt(std::vector<std::uint64_t>& handles, std::uint64_t handle) {
        handles.push_back(handle);
        heap_.set_region(heap_.find(handle));
    }

    // Calls `visit(handle)` for each reference an entry holds.
    template <typename Visit>
    void visit_references(Heap::Ref item, Visit&& visit) {
        const auto kind = heap_.kind(item);
        if (kind == EntryKind::Object) {
            const auto layout = heap_.type(item);
            const auto& fields = image_.layouts[layout].fields;
            heap_.visit_fields(item, trace_plan(layout_traces_, layout, image_.layouts.size(), fields), visit);
        } else if (kind == EntryKind::Array || kind == EntryKind::List) {
            if (const auto* fields = components_of(heap_.type(item))) {
                heap_.visit_components_reverse(item, fields->size(), component_plan(heap_.type(item), *fields), visit);
            } else if (nvr::is_reference(type(type(heap_.type(item)).reference).kind)) {
                heap_.visit_elements(item, visit);
            }
        }
    }

    // MoveToRegion: the entry and every entry reachable from it that the
    // region that owns it also owns go to region `target`, an enclosing (or
    // the same) region.
    void move_to_region(std::uint64_t handle, std::uint64_t token) {
        const auto source = owning_region(handle);
        if (source == frames_.regions.size()) {
            fault(TrapKind::InvalidRegion, "handle " + std::to_string(handle) + " is not owned by a live region");
        }
        const auto target = region_index(token);
        if (target > source) {
            fault(TrapKind::InvalidRegion, "region " + std::to_string(token) + " does not enclose the region of handle " +
                                               std::to_string(handle));
        }
        if (target == source) return;
        const auto& owned = frames_.regions[source].handles;
        std::set<std::uint64_t> moved;
        std::vector<std::uint64_t> work{handle};
        while (!work.empty()) {
            const auto next = work.back();
            work.pop_back();
            if (!moved.insert(next).second) continue;
            visit_references(heap_.find(next), [&](std::uint64_t child) {
                if (child != 0 && !moved.contains(child) && std::ranges::binary_search(owned, child)) {
                    work.push_back(child);
                }
            });
        }
        auto& from = frames_.regions[source].handles;
        std::erase_if(from, [&](std::uint64_t h) { return moved.contains(h); });
        auto& to = frames_.regions[target].handles;
        const auto old = to.size();
        to.insert(to.end(), moved.begin(), moved.end());
        std::inplace_merge(to.begin(), to.begin() + static_cast<std::ptrdiff_t>(old), to.end());
    }

    // An owned return transfers all array entries reached through array
    // components. They can be owned by different blocks of this frame.
    void move_return_array(std::uint64_t handle, std::uint64_t token) {
        // A fixed array retained by ListPointer was allocated on the managed
        // heap. It remains live through its handles and has no region to move.
        const auto is_managed = [&](std::uint64_t item) {
            return image_.minor_version >= nvr::pointer_minor_version && !heap_.in_region(entry(item));
        };
        if (is_managed(handle)) return;
        auto& destination = region_handles(token);
        const auto depth = frames_.size();
        if (token != nvr::static_region_token && frames_.regions[region_index(token)].depth >= depth) {
            fault(TrapKind::InvalidRegion, "a result region must belong to a caller");
        }
        const auto in_destination = [&](std::uint64_t item) { return std::ranges::binary_search(destination, item); };
        const auto returning_region = [&](std::uint64_t item) {
            const auto source = owning_region(item);
            if (source == frames_.regions.size() || frames_.regions[source].depth != depth)
                fault(TrapKind::InvalidRegion, "returned array is not owned by the returning frame");
            return source;
        };
        const auto contains_arrays = [&](Heap::Ref item) {
            const auto array = heap_.type(item);
            const auto is_array = [&](std::uint32_t type_id) { return type(type_id).kind == nvr::TypeKind::Array; };
            if (const auto* fields = components_of(array)) return std::ranges::any_of(*fields, is_array);
            return is_array(type(array).reference);
        };
        if (in_destination(handle)) return;
        if (!contains_arrays(entry(handle))) {
            auto& source = frames_.regions[returning_region(handle)].handles;
            source.erase(std::ranges::lower_bound(source, handle));
            destination.insert(std::ranges::lower_bound(destination, handle), handle);
            return;
        }
        std::map<std::size_t, std::set<std::uint64_t>> by_region;
        std::set<std::uint64_t> moved;
        std::vector<std::uint64_t> work{handle};
        while (!work.empty()) {
            const auto next = work.back();
            work.pop_back();
            if (moved.contains(next) || in_destination(next) || is_managed(next)) continue;
            moved.insert(next);
            by_region[returning_region(next)].insert(next);
            const auto array = entry(next);
            if (contains_arrays(array)) {
                visit_references(array, [&](std::uint64_t child) {
                    const auto item = heap_.find(child);
                    if (item && heap_.kind(item) == EntryKind::Array) work.push_back(child);
                });
            }
        }
        for (const auto& [source, handles] : by_region) {
            std::erase_if(frames_.regions[source].handles, [&](std::uint64_t item) { return handles.contains(item); });
        }
        const auto old = destination.size();
        destination.insert(destination.end(), moved.begin(), moved.end());
        std::inplace_merge(destination.begin(), destination.begin() + static_cast<std::ptrdiff_t>(old), destination.end());
    }

    void add_live_cells(std::uint64_t cells) {
        live_cells_ += cells;
        if (fleet_heap_) fleet_heap_->add(cells);
        peak_cells_ = std::max(peak_cells_, live_cells_);
    }

    void remove_live_cells(std::uint64_t cells) {
        live_cells_ -= cells;
        if (fleet_heap_) fleet_heap_->subtract(cells);
    }

    // The ascending positions of the reference types among `types`, per
    // layout id or function id. A plan is built the first time it is asked
    // for (only the ids a program reaches pay for it) and `built` marks it.
    struct TracePlans {
        std::vector<std::vector<std::size_t>> plans;
        std::vector<std::uint8_t> built;
    };

    const std::vector<std::size_t>& trace_plan(TracePlans& plans, std::uint32_t id, std::size_t ids,
                                               const std::vector<std::uint32_t>& types) {
        if (plans.built.empty() || !plans.built[id]) build_trace_plan(plans, id, ids, types);
        return plans.plans[id];
    }

    // Keep allocation and type inspection off the per-object lookup path.
    NEURA_HEAP_OUT_OF_LINE void build_trace_plan(TracePlans& plans, std::uint32_t id, std::size_t ids,
                                                 const std::vector<std::uint32_t>& types) {
        if (plans.built.empty()) {
            TracePlans fresh;
            fresh.plans.resize(ids);
            fresh.built.assign(ids, 0);
            plans = std::move(fresh);
        }
        // Publish only a complete plan: an optional snapshot can run
        // out of memory and leave serial collection to try again.
        std::vector<std::size_t> plan;
        for (std::size_t i = 0; i < types.size(); ++i) {
            if (nvr::is_reference(type(types[i]).kind)) plan.push_back(i);
        }
        plans.plans[id] = std::move(plan);
        plans.built[id] = 1;
    }

    void mark(std::uint64_t handle) {
        if (handle == 0) {
            return;
        }
        const auto found = heap_.find(handle);
        // Explicit destruction can leave stale aliases in typed roots and
        // fields. They keep their invalid-handle behavior when used.
        if (found && heap_.mark(handle, found)) {
            if (!heap_.leaf(found)) {
                mark_work_.push_back(found);
            }
            // A reachable channel keeps the values buffered in it, and a
            // reachable guard the value it owns.
            if (scheduler_ && (scheduler_->channels.contains(handle) || scheduler_->guards.contains(handle))) {
                channel_work_.push_back(handle);
            }
        }
    }

    template <class Visit>
    void visit_scheduler_edges(std::uint64_t handle, const Visit& visit) const {
        if (!scheduler_) return;
        if (const auto found = scheduler_->guards.find(handle); found != scheduler_->guards.end()) {
            if (nvr::is_reference(type(found->second.type).kind)) visit(found->second.value);
            return;
        }
        const auto found = scheduler_->channels.find(handle);
        if (found == scheduler_->channels.end() || !nvr::is_reference(type(found->second.type).kind)) return;
        for (const auto value : found->second.buffer) visit(value);
    }

    // Children are visited last to first so the serial worklist pops the
    // first child first. All visitors see the same typed edges: no scalar
    // slot keeps a coincidentally equal handle alive.
    template <class Visit>
    void visit_heap_edges(Heap::Ref item, const Visit& visit) {
        const auto kind = heap_.kind(item);
        if (kind == EntryKind::Object) {
            const auto layout = heap_.type(item);
            const auto& fields = image_.layouts[layout].fields;
            heap_.visit_fields_reverse(item, trace_plan(layout_traces_, layout, image_.layouts.size(), fields), visit);
        } else if (kind == EntryKind::Array || kind == EntryKind::List) {
            if (const auto* fields = components_of(heap_.type(item))) {
                // An aggregate collection traces the reference components of
                // every element, by the aggregate layout's plan.
                heap_.visit_components_reverse(item, fields->size(), component_plan(heap_.type(item), *fields), visit);
            } else if (nvr::is_reference(type(type(heap_.type(item)).reference).kind)) {
                heap_.visit_elements_reverse(item, visit);
            }
        }
    }

    // Edges of an allocation in flight, before it has a heap handle.
    template <class Visit>
    void visit_heap_edges(const Heap::Builder& item, const Visit& visit) {
        const auto kind = item.kind();
        if (kind == EntryKind::Object) {
            const auto& fields = image_.layouts[item.type()].fields;
            item.visit_fields_reverse(trace_plan(layout_traces_, item.type(), image_.layouts.size(), fields), visit);
        } else if (kind == EntryKind::Array || kind == EntryKind::List) {
            if (const auto* fields = components_of(item.type())) {
                item.visit_components_reverse(fields->size(), component_plan(item.type(), *fields), visit);
            } else if (nvr::is_reference(type(type(item.type()).reference).kind)) {
                item.visit_elements_reverse(visit);
            }
        }
    }

    template <class Visit>
    void visit_frame_roots(const FrameStack& frames, const Visit& visit) {
        for (std::size_t index = 0; index < frames.size(); ++index) {
            const auto function = frames.header(index).function;
            const auto* values = frames.slots(index);
            const auto* initialized = frames.initialized(index);
            const auto& slots = image_.functions[function].frame_types;
            for (const auto slot : trace_plan(frame_traces_, function, image_.functions.size(), slots)) {
                if (initialized[slot]) visit(values[slot]);
            }
        }
    }

    enum class WorkerRootSource { Frame, Region, Temporary, Builder, Escrow };
    enum class TaskRootSource { Frame, Region, WaitValue, WaitTarget, Outcome, Select, Stash };

    template <class Visit, class WorkerVisit, class TaskVisit>
    void visit_roots(std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation,
                     const Visit& visit, const WorkerVisit& visit_worker, const TaskVisit& visit_task) {
        for (std::size_t i = 0; i < const_values_.size(); ++i) {
            if (nvr::is_reference(type(image_.constants[i].type).kind)) {
                visit(const_values_[i]);
            }
        }
        for (std::size_t i = 0; i < globals_.size(); ++i) {
            if (global_initialized_[i] && nvr::is_reference(type(image_.globals[i].type).kind)) {
                visit(globals_[i]);
            }
        }
        visit_frame_roots(frames_, [&](auto handle) { visit_worker(handle, WorkerRootSource::Frame); });
        // Regions are roots: the entries they own are never swept, and the
        // references they hold keep their referents alive.
        for (const auto& region : frames_.regions) {
            for (const auto handle : region.handles) visit_worker(handle, WorkerRootSource::Region);
        }
#ifndef NEURA_WASM_RUNTIME
        // Published before the real continuation is moved; retired only after
        // authority restoration. The scalar workers cannot see this registry.
        if (escrow_root_table_) {
            for (const auto& slot : *escrow_root_table_) {
                if (slot) for (const auto& root : std::span(slot->roots).first(slot->count))
                    visit_worker(root.handle, WorkerRootSource::Escrow);
            }
        }
#endif
        for (const auto handle : static_handles_) visit(handle);
        if (scheduler_) {
            for (const auto& [id, task] : scheduler_->tasks) {
                const auto mark_typed = [&](std::uint64_t value, std::uint32_t value_type, TaskRootSource source) {
                    if (value_type != nvr::absent && nvr::is_reference(type(value_type).kind))
                        visit_task(id, value, source);
                };
                visit_frame_roots(task.continuation.suspended(),
                                  [&](auto handle) { visit_task(id, handle, TaskRootSource::Frame); });
                for (const auto& region : task.continuation.suspended().regions) {
                    for (const auto handle : region.handles) visit_task(id, handle, TaskRootSource::Region);
                }
                if (task.state == TaskState::Finished) mark_typed(task.result, task.result_type, TaskRootSource::Outcome);
                // A parked operation owns its payload/target until it
                // commits or is cancelled, independently of operand slots.
                switch (task.state) {
                case TaskState::Sending:
                    mark_typed(task.wait_value, task.wait_value_type, TaskRootSource::WaitValue);
                    [[fallthrough]];
                case TaskState::Receiving:
                case TaskState::GuardWait:
                case TaskState::TimerWait:
                    visit_task(id, task.waiting_for, TaskRootSource::WaitTarget);
                    break;
                default:
                    break;
                }
                for (const auto& arm : task.select) {
                    // A join's task and a request's handle are numbers, not heap handles.
                    if (arm.kind != nvr::SelectArm::Join && arm.kind != nvr::SelectArm::Request)
                        visit_task(id, arm.handle, TaskRootSource::Select);
                    if (arm.kind == nvr::SelectArm::Send) mark_typed(arm.value, arm.value_type, TaskRootSource::Select);
                }
                if (task.stashed) mark_typed(task.stash, task.stash_type, TaskRootSource::Stash);
            }
            // An armed timer is reachable through the deadline set until it
            // fires: collection then never removes a deadline, so it cannot
            // change the schedule, and the timer's cells count against the
            // heap limit while it is armed.
            for (const auto& [deadline, entry] : scheduler_->deadlines) {
                if (!entry.scope) visit(entry.id);
            }
        }
        for (const auto handle : temporary_roots) {
            visit_worker(handle, WorkerRootSource::Temporary);
        }
        if (allocation != nullptr) {
            visit_heap_edges(*allocation, [&](auto handle) { visit_worker(handle, WorkerRootSource::Builder); });
        }
    }

    // A serial, unaliased heap needs only the entry's own mark bit. Keep
    // nil, stale handles and already marked children out of the worklist
    // without a call and without a map lookup for each edge.
    struct PlainMark {
        State& state;

        NEURA_HEAP_INLINE void operator()(std::uint64_t handle) const {
            if (handle == 0) return;
            const auto child = state.heap_.find(handle);
            if (child && state.heap_.mark(child) && !state.heap_.leaf(child)) {
                state.mark_work_.push_back(child);
            }
        }
    };

    struct PublishedRoots {
        std::span<const ManagedRoot> worker;
        std::span<const ManagedRoot> other;
    };

    void mark_reachable(std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation,
                        const PublishedRoots* published = nullptr) {
        const auto mark_root = [&](std::uint64_t handle) { mark(handle); };
        if (published) {
            for (const auto& root : published->worker) mark_root(root.handle);
            for (const auto& root : published->other) mark_root(root.handle);
        } else {
            visit_roots(temporary_roots, allocation, mark_root,
                        [&](auto handle, WorkerRootSource) { mark_root(handle); },
                        [&](auto, auto handle, TaskRootSource) { mark_root(handle); });
        }
        // Entries are drained so that the first child of an entry is
        // processed first. The marked set is what the roots reach, in any
        // order, and marking has no other effect, so only memory locality
        // depends on the order.

        // Tracing cannot create a storage alias or scheduler. Select the
        // visitor once, after the common root scan; both use the same edges.
        if (!scheduler_ && !heap_.has_storage_aliases()) {
            const PlainMark mark_child{*this};
            while (!mark_work_.empty()) {
                const auto item = mark_work_.back();
                mark_work_.pop_back();
                visit_heap_edges(item, mark_child);
            }
            return;
        }
        while (!mark_work_.empty() || !channel_work_.empty()) {
            if (!channel_work_.empty()) {
                const auto handle = channel_work_.back();
                channel_work_.pop_back();
                visit_scheduler_edges(handle, mark_root);
                continue;
            }
            const auto item = mark_work_.back();
            mark_work_.pop_back();
            visit_heap_edges(item, mark_root);
        }
    }

#ifndef NEURA_WASM_RUNTIME
    struct ConversionRootOrigin {
        std::uint64_t task, context, sequence;
        std::uint32_t import;
        bool operator==(const ConversionRootOrigin&) const = default;
    };
    struct PersistentHostFrames {
        static constexpr std::size_t max_packets = 4, max_roots = 256;
        struct Held {
            ConversionRootOrigin origin;
            RendezvousRoots::ContinuationKey ticket;
            FrameStack frames;
        };
        struct Retired {
            std::uint64_t request;
            RendezvousRoots::ContinuationKey ticket;
        };
        RendezvousRoots world{1, max_roots, max_packets};
        std::array<std::optional<Held>, max_packets> held;
        std::array<std::optional<Retired>, max_packets> retired;
        std::size_t active = 0;
    };
    struct PersistentHostPacket {
        std::array<ManagedRoot, PersistentHostFrames::max_roots> roots;
        std::size_t count = 0;
        std::span<const ManagedRoot> view() const { return {roots.data(), count}; }
    };

    // The roots belong to fixed typed frame storage. The collection oracle
    // can scan the parked frame separately; the actual collector may only
    // use its published numeric root packet while parked custody is active.
    std::optional<PersistentHostPacket> persistent_frame_roots(const FrameStack& frames) {
        if (!frames.regions.empty()) return std::nullopt;
        PersistentHostPacket packet{};
        bool complete = true;
        visit_frame_roots(frames, [&](std::uint64_t handle) {
            if (!handle || !complete) return;
            const auto ref = heap_.find(handle);
            if (!ref || packet.count == packet.roots.size()) { complete = false; return; }
            packet.roots[packet.count++] = {handle, heap_.type(ref), heap_.kind(ref)};
        });
        if (!complete) return std::nullopt;
        return packet;
    }

    void park_persistent_host(std::uint64_t id, std::uint64_t sequence, Task& task) {
        auto& owner = *persistent_host_frames_;
        auto slot = std::ranges::find_if(owner.held, [](const auto& entry) { return !entry; });
        if (slot == owner.held.end()) {
            // Do not displace an earlier parked frame or publish a truncated
            // packet. This request's canonical continuation keeps custody.
            std::fprintf(stderr, "VM H1 persistent HostWait capacity: task=%llu sequence=%llu canonical=1\n",
                static_cast<unsigned long long>(id), static_cast<unsigned long long>(sequence));
            return;
        }
        const auto request = scheduler_->requests.find(sequence);
        if (request == scheduler_->requests.end() || request->second != id ||
            task.state != TaskState::HostWait || task.waiting_for != sequence ||
            task.started_wait || task.continuation.suspended().empty())
            throw std::logic_error("persistent HostWait: publication did not match the real parked request");
        auto roots = persistent_frame_roots(task.continuation.suspended());
        if (!roots) return;
        if (!owner.world.enter(0)) throw std::logic_error("persistent HostWait: collector blocks serial publication");
        const auto task_key = owner.world.bind_task(0);
        const auto ticket = task_key ? owner.world.park_task(0, *task_key, roots->view()) : std::nullopt;
        if (!ticket) { owner.world.finish(0); return; }
        if (const auto& retired = owner.retired.at(ticket->task.slot)) {
            if (retired->ticket.task.task == ticket->task.task || owner.world.claim_task(0, retired->ticket))
                throw std::logic_error("persistent HostWait: an old ticket named a fresh slot occupant");
            std::fprintf(stderr, "VM H1 persistent HostWait reuse: slot=%zu previous=%llu current=%llu old_rejected=1\n",
                ticket->task.slot, static_cast<unsigned long long>(retired->request),
                static_cast<unsigned long long>(sequence));
        }

        // No VM safepoint or scheduler callback between paired ownership
        // operations. The provider sees its event only after the raw task
        // continuation is empty and its complete typed packet is published.
        auto& held = slot->emplace(PersistentHostFrames::Held{{id, task.context, sequence, task.pending.import}, *ticket, {}});
        task.continuation.restore_to(held.frames);
        task.continuation.suspended().clear();
        ++owner.active;
        std::fprintf(stderr, "VM H1 persistent HostWait publish: task=%llu sequence=%llu roots=%zu\n",
            static_cast<unsigned long long>(id), static_cast<unsigned long long>(sequence), roots->count);
    }

    void restore_persistent_host(std::uint64_t id, std::uint64_t sequence, Task& task, bool terminal) {
        auto& owner = *persistent_host_frames_;
        auto slot = std::ranges::find_if(owner.held, [&](const auto& entry) { return entry && entry->origin.task == id; });
        if (slot == owner.held.end()) return;
        auto& held = **slot;
        if (held.origin != ConversionRootOrigin{id, task.context, sequence, task.pending.import} ||
            task.state != TaskState::HostWait || task.waiting_for != sequence ||
            task.started_wait || !task.continuation.suspended().empty())
            throw std::logic_error("persistent HostWait: claim attempted with the wrong origin");
        auto stale = held.ticket;
        --stale.version;
        if (owner.world.claim_task(0, stale) || !owner.world.claim_task(0, held.ticket))
            throw std::logic_error("persistent HostWait: invalid generation claim");

        // Restore first. The authority can now root the true frame at
        // recursive conversion allocations; only then retire the parked
        // numeric packet. Neither step can run application code.
        task.continuation.publish_from(held.frames);
        const auto ticket = held.ticket;
        owner.world.confirm_claim(0, ticket);
        owner.world.finish(0);
        slot->reset();
        --owner.active;
        owner.retired.at(ticket.task.slot) = PersistentHostFrames::Retired{sequence, ticket};
        if (owner.world.claim_task(0, ticket))
            throw std::logic_error("persistent HostWait: retired ownership was reclaimed");
        std::fprintf(stderr, "VM H1 persistent HostWait retire: task=%llu sequence=%llu terminal=%d stale_rejected=1 cancelled=%d\n",
            static_cast<unsigned long long>(id), static_cast<unsigned long long>(sequence), terminal ? 1 : 0,
            task.cancel_sent ? 1 : 0);
    }

    void restore_all_persistent_hosts() {
        if (!persistent_host_frames_ || !persistent_host_frames_->active) return;
        for (auto& entry : persistent_host_frames_->held) {
            if (!entry) continue;
            const auto origin = entry->origin;
            restore_persistent_host(origin.task, origin.sequence, scheduler_->tasks.at(origin.task), true);
        }
    }

    // This authority exists only while deliver() converts copied HostValue
    // data into the actual waiting frame. It never owns provider memory and
    // never outlives frame publication or trap unwinding.
    struct ScopedConversionRootOrigin {
        ScopedConversionRootOrigin(State& state, std::uint64_t id, std::uint64_t sequence, const Task& task)
            : state(state), registered(state.verify_h1_host_roots_) {
            if (!registered) return;
            if (state.conversion_root_origin_ || task.state != TaskState::HostWait || task.started_wait ||
                task.waiting_for != sequence || state.scheduler_->current != id)
                throw std::logic_error("H1 host roots: no exact ordinary waiting authority");
            state.conversion_root_origin_ = {id, task.context, sequence, task.pending.import};
            exceptions = std::uncaught_exceptions();
        }
        ScopedConversionRootOrigin(const ScopedConversionRootOrigin&) = delete;
        ~ScopedConversionRootOrigin() {
            if (!registered) return;
            const auto origin = *state.conversion_root_origin_;
            state.conversion_root_origin_.reset();
            if (state.h1_conversion_witnessed_) {
                state.h1_conversion_witnessed_ = false;
                std::fprintf(stderr, "VM H1 host conversion released: task=%llu sequence=%llu unwind=%d\n",
                    static_cast<unsigned long long>(origin.task), static_cast<unsigned long long>(origin.sequence),
                    std::uncaught_exceptions() > exceptions ? 1 : 0);
            }
        }
        State& state;
        bool registered;
        int exceptions = 0;
    };
    bool live_conversion_origin(const ConversionRootOrigin& key) const {
        if (!conversion_root_origin_ || *conversion_root_origin_ != key || !scheduler_ ||
            scheduler_->current != key.task || scheduler_->requests.contains(key.sequence)) return false;
        const auto found = scheduler_->tasks.find(key.task);
        return found != scheduler_->tasks.end() && found->second.context == key.context &&
               found->second.state == TaskState::HostWait && !found->second.started_wait &&
               found->second.waiting_for == key.sequence && found->second.pending.import == key.import;
    }

    // Diagnostic-only root publication. The ordinary root walk remains
    // authoritative; the check compares its frame TracePlans to a direct
    // scan, then compares an immutable reachability walk against real sweep.
    // Never retain Heap::Ref, region slots, or frame addresses in the packet.
    // This assumes materialized interpreter frames and serial heap ownership.
    // Native/JIT/AOT participation needs per-safepoint stack/register maps,
    // materialized inlined/temporary roots and pending return/exception state,
    // plus a release/acquire handoff for runtime-owned continuations. Pending
    // host results remain host data until conversion; any future provider that
    // retains managed handles must publish and retire them independently.
    struct RootAudit {
        struct Relay {
            std::uint64_t logical_task;
            std::uint64_t scheduling_tick;
            std::vector<ManagedRoot> roots;
            std::array<std::size_t, 7> sources{};
        };
        std::optional<Relay> relay;
        std::optional<ConversionRootOrigin> conversion;
        std::vector<ManagedRoot> conversion_roots;
        std::vector<ManagedRoot> detached_escrow;
        std::vector<std::uint64_t> escrow_only_sweepable;
        std::vector<ManagedRoot> worker;
        std::vector<ManagedRoot> other;
        std::array<std::size_t, 5> worker_sources{};
        std::vector<std::uint64_t> expired;
        std::vector<std::uint64_t> expected_survivors;
        std::size_t parked_frames = 0;
        std::size_t live_before = 0;
    };

    void verify_frame_root_plan(const FrameStack& frames) {
        // Independent direct scan of initialized typed slots. Traverse
        // without allocating a second root array for large sparse frames.
        std::size_t frame = 0;
        std::size_t slot = 0;
        const auto direct_root = [&]() -> std::optional<std::uint64_t> {
            for (; frame < frames.size(); ++frame, slot = 0) {
                const auto& types = image_.functions[frames.header(frame).function].frame_types;
                for (; slot < types.size(); ++slot) {
                    if (frames.initialized(frame)[slot] && nvr::is_reference(type(types[slot]).kind))
                        return frames.slots(frame)[slot++];
                }
            }
            return std::nullopt;
        };
        visit_frame_roots(frames, [&](std::uint64_t handle) {
            if (direct_root() != handle) throw std::logic_error("VM root audit: frame TracePlan mismatch");
        });
        if (direct_root()) throw std::logic_error("VM root audit: initialized reference missing from TracePlan");
    }

    // Copy a bounded epoch, never lend mutable heap storage to the helper.
    // Limits bound copied data and visitor calls, not the time spent scanning
    // tables of scalar slots that the typed visitor skips.
    std::shared_ptr<const detail::MarkSnapshot> capture_mark_snapshot(
        std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation,
        RootAudit* audit = nullptr, std::span<const ManagedRoot> detached_oracle = {},
        bool escrow_elsewhere = false) {
        using Snapshot = detail::MarkSnapshot;
        struct BudgetExhausted {};
        auto snapshot = std::make_shared<Snapshot>();
        std::size_t root_visits = 0;
        std::size_t edge_visits = 0;
        try {
            const auto capture_root = [&](std::uint64_t handle, std::vector<ManagedRoot>* dest,
                                          std::size_t* source_count = nullptr) {
                if (++root_visits > Snapshot::max_roots) throw BudgetExhausted{};
                if (handle != 0) snapshot->roots.push_back(handle);
                // Root IDs are immutable, monotonically minted handles.
                // Legal expired aliases are recorded as absent, never
                // upgraded to published roots or expected survivors.
                if (audit && dest && handle != 0) {
                    if (const auto ref = heap_.find(handle)) {
                        dest->push_back({handle, heap_.type(ref), heap_.kind(ref)});
                        if (source_count) ++*source_count;
                    } else if (handle <= heap_.last_handle()) {
                        audit->expired.push_back(handle);
                    } else {
                        throw std::logic_error("VM root audit: root metadata names an unissued heap handle");
                    }
                }
            };
            const auto other = [&](auto handle) { capture_root(handle, audit ? &audit->other : nullptr); };
            visit_roots(temporary_roots, allocation, other,
                [&](auto handle, WorkerRootSource source) {
                    const auto index = static_cast<std::size_t>(source);
                    if (audit && audit->conversion && source == WorkerRootSource::Temporary)
                        capture_root(handle, &audit->conversion_roots);
                    else if (audit && escrow_elsewhere && source == WorkerRootSource::Escrow)
                        capture_root(handle, &audit->detached_escrow);
                    else capture_root(handle, audit ? &audit->worker : nullptr,
                                      audit ? &audit->worker_sources[index] : nullptr);
                }, [&](auto id, auto handle, TaskRootSource source) {
                    if (audit && audit->relay && audit->relay->logical_task == id)
                        capture_root(handle, &audit->relay->roots, &audit->relay->sources[static_cast<std::size_t>(source)]);
                    else other(handle);
                });
            for (const auto& root : detached_oracle) capture_root(root.handle, nullptr);
            for (std::uint64_t h = heap_.next_live(0); h; h = heap_.next_live(h)) {
                if (snapshot->nodes.size() == Snapshot::max_handles) return nullptr;
                const auto ref = heap_.find(h);
                const auto start = static_cast<std::uint32_t>(snapshot->edges.size());
                const auto edge = [&](std::uint64_t child) {
                    if (++edge_visits > Snapshot::max_edges) throw BudgetExhausted{};
                    if (child != 0) snapshot->edges.push_back(child);
                };
                // Avoid copying a huge collection into a diagnostic snapshot.
                if (!heap_.leaf(ref)) {
                    if (heap_.cells(ref) > Snapshot::max_edges) return nullptr;
                    visit_heap_edges(ref, edge);
                }
                visit_scheduler_edges(h, edge);
                snapshot->nodes.push_back({h, start, static_cast<std::uint32_t>(snapshot->edges.size())});
            }
        } catch (const BudgetExhausted&) {
            return nullptr;
        }
        return snapshot;
    }

    RootAudit gather_root_audit(std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation,
                                std::optional<std::uint64_t> joining_parent = {},
                                std::span<const ManagedRoot> detached_oracle = {}, bool allow_relay = true,
                                bool escrow_elsewhere = false) {
        RootAudit audit;
        if (joining_parent) {
            audit.conversion = conversion_root_origin_;
            audit.relay = RootAudit::Relay{*joining_parent, scheduler_->ticks, {}, {}};
        }
        verify_frame_root_plan(frames_);
        if (scheduler_) {
            for (const auto& [id, task] : scheduler_->tasks) {
                const auto& frames = task.continuation.suspended();
                verify_frame_root_plan(frames);
                if (allow_relay && verify_vm_roots_ && !verify_parked_relay_ && !audit.relay && task.state == TaskState::Sending && frames.size() &&
                    task.wait_value_type != nvr::absent && nvr::is_reference(type(task.wait_value_type).kind) &&
                    heap_.find(task.wait_value)) {
                    audit.relay = RootAudit::Relay{id, scheduler_->ticks, {}, {}};
                }
                if (task.state != TaskState::Runnable && task.state != TaskState::Running &&
                    task.state != TaskState::Finished)
                    audit.parked_frames += frames.size();
            }
        }
        // Root source selection (constants, initialized globals/frames,
        // regions/static handles, task results/waits/select/stashes, timers,
        // caller temporaries and unpublished Builder edges) is shared with
        // mark_reachable(). Heap/layout and scheduler-object edges are shared
        // too. Only the frame-slot scan and reachability algorithm are
        // independent: this cannot detect a missing non-frame source or edge
        // in both collectors. Pending host results remain unmanaged data.
        const auto snapshot = capture_mark_snapshot(temporary_roots, allocation, &audit, detached_oracle, escrow_elsewhere);
        if (!snapshot) throw std::runtime_error("VM root audit: root/graph verification capacity exceeded");
        audit.expected_survivors = snapshot->reachable();
        if (escrow_elsewhere) {
            std::vector<std::uint64_t> ordinary;
            for (const auto& root : audit.worker) ordinary.push_back(root.handle);
            for (const auto& root : audit.other) ordinary.push_back(root.handle);
            const auto unescrowed = snapshot->reachable_from(ordinary);
            for (const auto& root : audit.detached_escrow) {
                const auto ref = heap_.find(root.handle);
                if (ref && !heap_.in_region(ref) &&
                    !std::ranges::binary_search(unescrowed, root.handle))
                    audit.escrow_only_sweepable.push_back(root.handle);
            }
            std::ranges::sort(audit.escrow_only_sweepable);
            const auto duplicate = std::ranges::unique(audit.escrow_only_sweepable);
            audit.escrow_only_sweepable.erase(duplicate.begin(), duplicate.end());
        }
        audit.live_before = snapshot->nodes.size();
        return audit;
    }

    void check_root_audit(const RootAudit& audit, bool report = true) {
        const auto survived = [&](const auto& root) { return root.matches_live(heap_); };
        if (!std::ranges::all_of(audit.worker, survived) || !std::ranges::all_of(audit.other, survived) ||
            !std::ranges::all_of(audit.conversion_roots, survived) ||
            !std::ranges::all_of(audit.detached_escrow, survived) ||
            (audit.relay && !std::ranges::all_of(audit.relay->roots, survived)))
            throw std::logic_error("VM root audit: published typed root changed or disappeared during collection");
        for (const auto handle : audit.expired) {
            if (heap_.find(handle))
                throw std::logic_error("VM root audit: a previously expired root reappeared after sweep");
        }
        auto expected = audit.expected_survivors.begin();
        for (auto live = heap_.next_live(0); live; live = heap_.next_live(live)) {
            if (expected == audit.expected_survivors.end() || *expected++ != live)
                throw std::logic_error("VM root audit: sweep survivors disagree with independent reachability");
        }
        if (expected != audit.expected_survivors.end())
            throw std::logic_error("VM root audit: sweep reclaimed a reachable object");
        if (!report) return;
        std::fprintf(stderr,
            "VM root audit: roots=%zu survivors=%zu parked_frames=%zu expired_roots=%zu "
            "packet_mark=1 frame_roots=%zu region_roots=%zu temporary_roots=%zu builder_roots=%zu nonworker_roots=%zu frames_present=%d\n",
            audit.worker.size() + audit.other.size() + (audit.relay ? audit.relay->roots.size() : 0),
            audit.expected_survivors.size(), audit.parked_frames,
            audit.expired.size(), audit.worker_sources[0], audit.worker_sources[1], audit.worker_sources[2],
            audit.worker_sources[3], audit.other.size(), frames_.size() != 0 ? 1 : 0);
        if (audit.relay) {
            const auto& relay = *audit.relay;
            std::fprintf(stderr, "VM parked root relay: task=%llu tick=%llu frame=%zu region=%zu payload=%zu target=%zu stale_rejected=1\n",
                static_cast<unsigned long long>(relay.logical_task), static_cast<unsigned long long>(relay.scheduling_tick),
                relay.sources[0], relay.sources[1], relay.sources[2], relay.sources[3]);
        }
    }

    using ObjectMark = detail::ConcurrentObjectMarkProbe;

    void update_concurrent_object_card(std::uint64_t handle, bool new_entry, bool typed_mutation = false) {
        auto& proof = *concurrent_object_probe_;
        if (!proof.active()) return;
        try {
            const auto ref = heap_.find(handle);
            if (!ref || heap_.has_storage_aliases() || !soft_cells_.empty()) { proof.fallback(); return; }
            std::array<ObjectMark::Id, ObjectMark::max_edges> row{};
            std::size_t used = 0;
            const auto kind = heap_.kind(ref);
            if (kind == EntryKind::Object || kind == EntryKind::Array) {
                // The only collection admitted here is the read-only startup
                // argument array; there is no mutation path for it in the profile.
                if ((kind == EntryKind::Array && !new_entry) || heap_.length(ref) > row.size()) {
                    proof.fallback();
                    return;
                }
                bool valid = true;
                visit_heap_edges(ref, [&](std::uint64_t id) {
                    if (!id) return;
                    if (id > UINT32_MAX || used == row.size()) valid = false;
                    else row[used++] = static_cast<ObjectMark::Id>(id);
                });
                if (!valid) { proof.fallback(); return; }
            } else if (kind != EntryKind::Text && kind != EntryKind::Bytes) {
                proof.fallback();
                return;
            }
            const auto edges = std::span(row).first(used);
            if (new_entry) proof.publish(handle, edges);
            else proof.write(handle, edges, typed_mutation, scheduler_ && scheduler_->current != 0);
        } catch (const std::bad_alloc&) { proof.fallback(); }
    }

    void start_concurrent_object_probe(std::span<const std::uint64_t> temporary, const Heap::Builder* allocation) {
        auto& proof = *concurrent_object_probe_;
        if (!proof.active()) return;
        struct Limit {};
        try {
            std::array<ObjectMark::Id, ObjectMark::max_roots> roots;
            std::size_t used = 0, suspended = 0;
            const auto save = [&](std::uint64_t handle) {
                if (!handle) return;
                if (used == roots.size() || handle > UINT32_MAX) throw Limit{};
                roots[used++] = static_cast<ObjectMark::Id>(handle);
            };
            visit_roots(temporary, allocation, save,
                [&](auto handle, WorkerRootSource) { save(handle); },
                [&](auto task, auto handle, TaskRootSource source) {
                    save(handle);
                    if (handle && source == TaskRootSource::Frame && scheduler_ && task != scheduler_->current)
                        ++suspended;
                });
            // These are the exact marks of the real serial collector at
            // the cut, before sweep clears them. Only IDs are copied.
            std::vector<ObjectMark::Id> expected;
            for (auto h = heap_.next_live(0); h; h = heap_.next_live(h))
                if (heap_.marked(h, heap_.find(h))) expected.push_back(static_cast<ObjectMark::Id>(h));
            proof.start(std::span(roots).first(used), std::move(expected), suspended);
        } catch (const Limit&) { proof.fallback(); }
          catch (const std::bad_alloc&) { proof.fallback(); }
    }

    void finish_mark_probe(bool wait) {
        using Result = detail::MarkProbe::Result;
        const auto result = mark_probe_->finish(wait);
        if (result == Result::Mismatch) {
            std::fputs("neura: background mark verifier disagreed with the serial collector\n", stderr);
            std::abort();
        }
        if (times_ && result == Result::Match) times_->verified_gc_epoch();
    }

    std::shared_ptr<const detail::MarkSnapshot> prepare_mark_probe(
        std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation) {
        if (!limits_.verify_background_mark || item_ || fleet_heap_ || shadow_role_) return nullptr;
        try {
            if (!mark_probe_) mark_probe_ = std::make_unique<detail::MarkProbe>();
            if (mark_probe_->pending()) finish_mark_probe(false);
            if (mark_probe_->pending() || !mark_probe_->available()) return nullptr;
            // Check several early epochs, then sample at increasing
            // intervals. This is a verifier, not an allocation hot path.
            if (collections_ > 8 && !std::has_single_bit(collections_)) return nullptr;
            return capture_mark_snapshot(temporary_roots, allocation);
        } catch (const std::bad_alloc&) {
            return nullptr; // Verification must not consume the program's heap budget.
        }
    }
#endif

    void collect_live(std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation,
                      const PublishedRoots* published = nullptr) {
        const TierTimes::Scope timing(times_, TierTimes::Category::Collection);
#ifndef NEURA_WASM_RUNTIME
        // A normal allocation in the authority task may collect while
        // other detached workers evaluate scalar copies. Their packets
        // are the only representation of those continuations' frame roots.
        const auto escrow_probe = (!published && escrow_root_table_)
            ? before_ordinary_escrow_collection() : std::nullopt;
#endif
        ++collections_;
#ifndef NEURA_WASM_RUNTIME
        auto snapshot = prepare_mark_probe(temporary_roots, allocation);
        if (concurrent_object_probe_) concurrent_object_probe_->finish();
#endif
        TierTimes::Clock::time_point phase_start{};
        if (times_) phase_start = TierTimes::Clock::now();
        mark_reachable(temporary_roots, allocation, published);
        if (times_) times_->collection_mark(TierTimes::Clock::now() - phase_start);
#ifndef NEURA_WASM_RUNTIME
        if (concurrent_object_probe_) start_concurrent_object_probe(temporary_roots, allocation);
        if (snapshot) {
            try {
                std::vector<std::uint64_t> expected;
                expected.reserve(snapshot->nodes.size());
                for (const auto& node : snapshot->nodes) {
                    if (heap_.marked(node.handle, heap_.find(node.handle))) expected.push_back(node.handle);
                }
                static_cast<void>(mark_probe_->start(std::move(snapshot), std::move(expected)));
            } catch (const std::bad_alloc&) {
                // The diagnostic job is optional, not part of language collection.
            }
        }
#endif
        const bool resources = scheduler_ && (!scheduler_->channels.empty() || !scheduler_->timers.empty() ||
                                             !scheduler_->guards.empty());
        // The sweep runs in handle order. Nothing it does depends on the
        // order: releasing scheduler records and subtracting cells commute.
        bool background_release = false;
#ifndef NEURA_WASM_RUNTIME
        background_release = limits_.background_heap_release && !limits_.verify_background_mark && !item_ && !fleet_heap_ && !shadow_role_;
#endif
        if (times_) phase_start = TierTimes::Clock::now();
        const auto retired = heap_.sweep([&](std::uint64_t handle, std::uint64_t cells) {
#ifndef NEURA_WASM_RUNTIME
            if (concurrent_object_probe_) [[unlikely]] concurrent_object_probe_->retire(handle, false);
#endif
            if (resources) release_scheduler_object(handle);
            remove_live_cells(cells);
        }, background_release);
        if (times_) times_->collection_sweep(TierTimes::Clock::now() - phase_start);
#ifndef NEURA_WASM_RUNTIME
        if (escrow_probe) after_ordinary_escrow_collection(*escrow_probe);
#endif
        if (times_ && retired != 0) times_->retired_bytes(retired);
        // A soft cell is not a root: one that nothing reaches is swept, and
        // its registration goes with it. Handles are never reused.
        std::erase_if(soft_cells_, [&](std::uint64_t handle) { return !heap_.find(handle); });
        const auto headroom = limits_.max_heap_cells - live_cells_;
        next_collection_ = live_cells_ + std::min(headroom, std::max<std::uint64_t>(256, live_cells_ / 2));
    }

#ifndef NEURA_WASM_RUNTIME
    static bool same_published_root(const ManagedRoot& a, const ManagedRoot& b) {
        return a.handle == b.handle && a.heap_type == b.heap_type && a.kind == b.kind;
    }

    static RendezvousRoots::ContinuationKey publish_root_packet(RendezvousRoots& world,
                                                                 std::span<const ManagedRoot> roots) {
        if (!world.enter(0)) throw std::logic_error("VM root audit: root worker unavailable");
        const auto task = world.bind_task(0);
        if (!task) throw std::logic_error("VM root audit: cannot reserve handoff");
        const auto packet = world.park_task(0, *task, roots);
        if (!packet) throw std::logic_error("VM root audit: incomplete worker packet");
        return *packet;
    }

    static void release_root_packet(RendezvousRoots& world, RendezvousRoots::ContinuationKey key) {
        if (!world.claim_task(0, key))
            throw std::logic_error("VM root audit: expired safepoint handoff");
        world.confirm_claim(0, key);
        world.finish(0);
    }

    static void relay_parked_roots(RendezvousRoots& world, RendezvousRoots::ContinuationKey key,
                                   std::span<const ManagedRoot> expected) {
        // Captures only coordinator and scalar key/capacity. The other
        // worker cannot access State, Heap, frames, provider data or task
        // records. Its claim owns the copied packet, not the NVM task.
        auto copied = std::async(std::launch::async, [&world, key, capacity = expected.size()] {
            std::vector<ManagedRoot> packet(capacity);
            auto stale = key;
            --stale.version; // park versions begin at one
            if (world.claim_task(1, stale))
                throw std::logic_error("VM root audit: accepted a stale parked handoff");
            if (!world.claim_task(1, key))
                throw std::logic_error("VM root audit: parked root worker could not claim packet");
            const auto written = world.snapshot_claim(1, key, packet);
            // No NVM frames were restored. Return the packet unchanged
            // to the parked registry so it remains rooted during sweep.
            world.abort_claim(1, key);
            if (!written || *written != packet.size())
                throw std::logic_error("VM root audit: truncated parked relay");
            return packet;
        }).get();
        if (!std::ranges::equal(copied, expected, same_published_root))
            throw std::logic_error("VM root audit: parked relay changed its immutable packet");
    }

    void collect_persistent_host_roots(std::span<const std::uint64_t> temporaries, const Heap::Builder* allocation) {
        auto& owner = *persistent_host_frames_;
        // Shadow oracle only: independently read the actual frame under
        // reference ownership. The real trace does not use these copies.
        std::array<const PersistentHostFrames::Held*, PersistentHostFrames::max_packets> ordered{};
        for (const auto& held : owner.held)
            if (held) ordered[held->ticket.task.slot] = &*held;
        std::vector<ManagedRoot> oracle;
        std::size_t closing = 0;
        for (const auto* held : ordered) {
            if (!held) continue;
            const auto& key = held->origin;
            const auto request = scheduler_->requests.find(key.sequence);
            const auto& task = scheduler_->tasks.at(key.task);
            if (request == scheduler_->requests.end() || request->second != key.task ||
                task.state != TaskState::HostWait || !task.continuation.suspended().empty() || task.started_wait ||
                task.waiting_for != key.sequence || task.context != key.context || task.pending.import != key.import)
                throw std::logic_error("persistent HostWait: collection met the wrong or doubly rooted owner");
            if (task.cancel_sent) {
                // A revoked App scope no longer admits provider effects, but
                // the canonical parked frame is needed to commit its one
                // legitimate answer (including a raced ready result).
                if (!task.cancellable || !cancelled(key.context))
                    throw std::logic_error("persistent HostWait: unowned cancelled receipt");
                ++closing;
            }
            verify_frame_root_plan(held->frames);
            auto exact = persistent_frame_roots(held->frames);
            if (!exact) throw std::logic_error("persistent HostWait: canonical oracle lost its parked roots");
            const auto view = exact->view();
            oracle.insert(oracle.end(), view.begin(), view.end());
        }
        auto audit = gather_root_audit(temporaries, allocation, {}, oracle, false);
        auto ordinary = audit.worker;
        ordinary.insert(ordinary.end(), audit.other.begin(), audit.other.end());
        const auto epoch = owner.world.request();
        if (!epoch) throw std::logic_error("persistent HostWait: no serial collection lease");
        const auto result = owner.world.collect(*epoch, heap_, [&] { return std::span<const ManagedRoot>(ordinary); },
            [&](Heap&, auto published, auto rest) {
                if (!std::ranges::equal(published, oracle, same_published_root))
                    throw std::logic_error("persistent HostWait: published roots disagreed with frame oracle");
                const PublishedRoots packet{published, rest};
                collect_live({}, nullptr, &packet); // Never re-scan the parked frame.
            });
        if (result != RendezvousRoots::Collect::Completed)
            throw std::logic_error("persistent HostWait: serial trace refused root ownership");
        const auto exclusive = std::ranges::count_if(oracle, [&](const auto& root) {
            if (!root.matches_live(heap_)) throw std::logic_error("persistent HostWait: lost managed root");
            return std::ranges::none_of(ordinary, [&](const auto& rest) { return root.handle == rest.handle; });
        });
        check_root_audit(audit, false);
        std::fprintf(stderr, "VM H1 persistent HostWait collect: packets=%zu exclusive=%zu survivors=%zu closing=%zu\n",
            owner.active, static_cast<std::size_t>(exclusive), audit.expected_survivors.size(), closing);
    }

    bool collect_h1_host_join_roots(std::span<const std::uint64_t> temporaries) {
        const auto origin = *conversion_root_origin_;
        if (!live_conversion_origin(origin) || heap_.has_storage_aliases() || !soft_cells_.empty())
            throw std::logic_error("H1 host roots: stale or unsupported conversion authority");
        const auto parent_id = scheduler_->tasks.at(origin.task).parent;
        const auto parent = scheduler_->tasks.find(parent_id);
        if (origin.task == 0 || parent == scheduler_->tasks.end() ||
            parent->second.state != TaskState::Joining || parent->second.plain_join_child() != origin.task)
            return false; // No matching plain Join; retain existing serial oracle.
        auto audit = gather_root_audit(temporaries, nullptr, parent_id);
        const auto& waiting = *audit.relay;
        if (!audit.conversion || *audit.conversion != origin ||
            (waiting.sources[static_cast<std::size_t>(TaskRootSource::Frame)] == 0) ||
            waiting.sources[static_cast<std::size_t>(TaskRootSource::WaitTarget)] != 0 ||
            audit.conversion_roots.size() != temporaries.size())
            throw std::logic_error("H1 host roots: incomplete or mistyped owner packet");

        const auto has = [](const auto& roots, auto id) {
            return std::ranges::any_of(roots, [&](const auto& root) { return root.handle == id; });
        };
        const auto parent_only = std::ranges::count_if(waiting.roots, [&](const auto& root) {
            return !has(audit.worker, root.handle) && !has(audit.other, root.handle) &&
                   !has(audit.conversion_roots, root.handle);
        });
        const auto provider_only = std::ranges::count_if(audit.conversion_roots, [&](const auto& root) {
            return !has(audit.worker, root.handle) && !has(audit.other, root.handle) &&
                   !has(waiting.roots, root.handle);
        });
        if (parent_only == 0 || provider_only == 0) return false;

        // Refuse independent stale fields before accepting any packet.
        auto stale_sequence = origin;
        stale_sequence.sequence ^= 1;
        auto stale_context = origin;
        stale_context.context ^= 1;
        auto stale_task = origin;
        stale_task.task ^= 1;
        if (live_conversion_origin(stale_sequence) || live_conversion_origin(stale_context) ||
            live_conversion_origin(stale_task))
            throw std::logic_error("H1 host roots: borrowed a stale task, scope or request sequence");

        RendezvousRoots world(2, detail::MarkSnapshot::max_roots, 3);
        const auto parent_key = publish_root_packet(world, waiting.roots);
        const auto conversion_key = publish_root_packet(world, audit.conversion_roots);
        const auto running_key = publish_root_packet(world, audit.worker);
        // This helper only copies immutable IDs. It never restores a frame,
        // owns a provider callback or sees any managed pointer or payload.
        relay_parked_roots(world, parent_key, waiting.roots);
        relay_parked_roots(world, conversion_key, audit.conversion_roots);
        const auto epoch = world.request();
        if (!epoch) throw std::logic_error("H1 host roots: no collection epoch");
        using View = std::pair<std::size_t, std::span<const ManagedRoot>>;
        std::array<View, 3> views{View{parent_key.task.slot, waiting.roots},
                                  View{conversion_key.task.slot, audit.conversion_roots},
                                  View{running_key.task.slot, audit.worker}};
        std::ranges::sort(views, {}, &View::first);
        const auto result = world.collect(*epoch, heap_, [&] { return std::span<const ManagedRoot>(audit.other); },
            [&](Heap&, auto published, auto other) {
                if (!live_conversion_origin(origin) || scheduler_->ticks != waiting.scheduling_tick ||
                    parent->second.state != TaskState::Joining || parent->second.plain_join_child() != origin.task)
                    throw std::logic_error("H1 host roots: authority changed during collection");
                const auto full = published;
                for (const auto& [slot, expected] : views) {
                    (void)slot;
                    if (published.size() < expected.size() ||
                        !std::ranges::equal(published.first(expected.size()), expected, same_published_root))
                        throw std::logic_error("H1 host roots: root packet changed or truncated");
                    published = published.subspan(expected.size());
                }
                if (!published.empty() || !std::ranges::equal(other, audit.other, same_published_root))
                    throw std::logic_error("H1 host roots: unrelated roots reached this packet");
                // Use the original registry span, without rescanning any
                // frame, temporary vector, or heap root source.
                const PublishedRoots roots{full, other};
                collect_live({}, nullptr, &roots);
            });
        if (result != RendezvousRoots::Collect::Completed)
            throw std::logic_error("H1 host roots: collector refused published roots");
        release_root_packet(world, running_key);
        release_root_packet(world, conversion_key);
        release_root_packet(world, parent_key);
        if (world.claim_task(0, conversion_key) || world.claim_task(0, parent_key))
            throw std::logic_error("H1 host roots: retired packet accepted as a live claim");
        check_root_audit(audit, false);
        verified_h1_host_roots_ = true;
        h1_conversion_witnessed_ = true;
        std::fprintf(stderr, "VM H1 host/join roots: parent=%llu child=%llu sequence=%llu "
            "parent_only=%zu provider_only=%zu survivors=%zu stale_origins=3 retired_packets=2\n",
            static_cast<unsigned long long>(parent_id), static_cast<unsigned long long>(origin.task),
            static_cast<unsigned long long>(origin.sequence), static_cast<std::size_t>(parent_only),
            static_cast<std::size_t>(provider_only), audit.expected_survivors.size());
        return true;
    }

#endif

    void collect(std::span<const std::uint64_t> temporary_roots, const Heap::Builder* allocation) {
#ifndef NEURA_WASM_RUNTIME
        // Check before tracing, starting a collection epoch or releasing
        // anything. A canonical AllocateObject may already hold a lease.
        const auto resident_heap = require_resident_heap("serial collection");
        if (persistent_host_frames_ && persistent_host_frames_->active) {
            collect_persistent_host_roots(temporary_roots, allocation);
            return;
        }
        if (!verified_h1_host_roots_ && conversion_root_origin_ && !temporary_roots.empty() && !allocation &&
            collect_h1_host_join_roots(temporary_roots)) return;
        if (verify_vm_roots_) {
            // Only reached at the real serial allocation safepoint. The
            // optional relay is one real *suspended* sender's root packet.
            // The sender and its frames never leave the serial scheduler.
            if (fleet_heap_ || shadow_role_ || item_)
                throw std::logic_error("VM root audit: unsupported collection context");
            auto audit = gather_root_audit(temporary_roots, allocation);
            if (!verify_root_world_)
                verify_root_world_ = std::make_unique<RendezvousRoots>(2, detail::MarkSnapshot::max_roots, 2);
            auto& world = *verify_root_world_;
            try {
                std::optional<RendezvousRoots::ContinuationKey> relay;
                if (audit.relay) {
                    relay = publish_root_packet(world, audit.relay->roots);
                    relay_parked_roots(world, *relay, audit.relay->roots);
                    const auto task = scheduler_->tasks.find(audit.relay->logical_task);
                    if (task == scheduler_->tasks.end() || task->second.state != TaskState::Sending ||
                        scheduler_->ticks != audit.relay->scheduling_tick)
                        throw std::logic_error("VM root audit: parked logical sender changed during relay");
                }
                const auto parked = publish_root_packet(world, audit.worker);
                const auto epoch = world.request();
                if (!epoch) throw std::logic_error("VM root audit: cannot reserve collection epoch");
                const auto status = world.collect(*epoch, heap_, [&] {
                    return std::span<const ManagedRoot>(audit.other);
                }, [&](Heap&, auto worker, auto other) {
                    // The root table packs its immutable continuations in
                    // slot order, independently of their publication order.
                    const std::span<const ManagedRoot> suspended = audit.relay
                        ? std::span<const ManagedRoot>(audit.relay->roots) : std::span<const ManagedRoot>{};
                    const auto live = std::span<const ManagedRoot>(audit.worker);
                    const bool relay_first = relay && relay->task.slot < parked.task.slot;
                    const auto first = relay_first ? suspended : live;
                    const auto second = relay_first ? live : suspended;
                    if (worker.size() != first.size() + second.size() ||
                        !std::ranges::equal(worker.first(first.size()), first, same_published_root) ||
                        !std::ranges::equal(worker.subspan(first.size()), second, same_published_root) ||
                        !std::ranges::equal(other, audit.other, same_published_root))
                        throw std::logic_error("VM root audit: changed or incomplete collector packet");
                    // Both packets feed the production mark/sweep; no root
                    // rescan can hide a dropped parked root or wait payload.
                    const PublishedRoots packet{worker, other};
                    collect_live({}, nullptr, &packet);
                });
                if (status != RendezvousRoots::Collect::Completed)
                    throw std::logic_error("VM root audit: rejected safepoint root publication");
                release_root_packet(world, parked);
                if (relay) {
                    release_root_packet(world, *relay);
                    if (world.claim_task(0, *relay))
                        throw std::logic_error("VM root audit: retired parked handoff was reused");
                    verify_parked_relay_ = true;
                }
            } catch (...) {
                // Relay joins before leaving its helper. No concurrent caller
                // can see this diagnostic registry as it is destroyed.
                verify_root_world_.reset();
                throw;
            }
            check_root_audit(audit);
            return;
        }
        if (overlapping_escrows_ && limits_.scalar_pair_evidence &&
            limits_.scalar_pair_evidence->verify_resident_root_safepoint &&
            collect_resident_root_safepoint(temporary_roots, allocation)) return;
#endif
        collect_live(temporary_roots, allocation);
    }

    void collect_checkpoint(std::span<const std::uint64_t> roots, const Heap::Builder* allocation) {
#ifndef NEURA_WASM_RUNTIME
        if (gc_journal_) gc_journal_->finish_epoch();
#endif
        collect(roots, allocation);
        begin_gc_journal_epoch();
    }

    void begin_gc_journal_epoch() {
#ifndef NEURA_WASM_RUNTIME
        if (!gc_journal_) return;
        gc_journal_->begin_epoch();
        // Scheduler transfer and host callback ownership still need their own
        // audit. Never report an eligible epoch for an image using those paths.
        if (image_.transferable_layouts || !image_.callbacks.empty() || fleet_heap_) gc_journal_->reject();
#endif
    }

    void reject_gc_journal_epoch() {
#ifndef NEURA_WASM_RUNTIME
        if (gc_journal_) gc_journal_->reject();
#endif
    }

    bool gc_journal_active() const {
#ifndef NEURA_WASM_RUNTIME
        return gc_journal_ && gc_journal_->active();
#else
        return false;
#endif
    }

    void journal_old_handle(std::uint64_t handle) {
#ifndef NEURA_WASM_RUNTIME
        gc_journal_->record(handle); // Called only for a typed reference during an active epoch.
#else
        static_cast<void>(handle);
#endif
    }

    void ensure_heap_cells(std::uint64_t cells, std::string_view action,
                           std::span<const std::uint64_t> temporary_roots = {},
                           const Heap::Builder* allocation = nullptr) {
        if (cells > limits_.max_heap_cells) {
            fault(TrapKind::HeapLimit, std::string(action) + std::to_string(cells) + " cells");
        }
        if (cells > next_collection_ - std::min(live_cells_, next_collection_)) {
            collect_checkpoint(temporary_roots, allocation);
        }
        // The request does not fit after a collection (next_collection_ never
        // exceeds the limit, so one ran). The heap-limit trap is the only
        // point that clears soft cells: an armed cell holds a target that no
        // owner claim holds, and clearing every one of them, then collecting,
        // is the last thing tried before the trap.
        if (cells > limits_.max_heap_cells - live_cells_ && evict_soft_cells()) {
            collect_checkpoint(temporary_roots, allocation);
        }
        if (cells > limits_.max_heap_cells - live_cells_) {
            fault(TrapKind::HeapLimit, std::string(action) + std::to_string(cells) + " cells");
        }
        // An individual large request can cross the soft limit even after
        // collection. Give the next allocation a new growth window.
        if (cells > next_collection_ - live_cells_) {
            const auto projected = live_cells_ + cells;
            next_collection_ = projected + std::min(limits_.max_heap_cells - projected,
                                                    std::max<std::uint64_t>(256, projected / 2));
        }
    }

    // Clears every registered soft cell that is armed: its target (field 0),
    // an object reference by RegisterSoftCell's check, becomes nil, and
    // `armed` (field 1) and `present` (field 2) become false. Reports whether it cleared any. The cells are
    // visited in registration order, and every armed one is cleared, so the
    // result depends only on the program's state. The writes are the
    // runtime's, as collection is, and are not in a tier-check heap log: a
    // region that NEURA_TIER_CHECK=1 replays takes only inline state exits
    // (tier2.cpp, checkable), so no allocation, and no eviction, is in one.
    bool evict_soft_cells() {
        bool cleared = false;
        for (const auto handle : soft_cells_) {
            const auto item = heap_.find(handle);
            if (!item || heap_.field(item, 1) == 0) continue;
            if (gc_journal_active()) journal_old_handle(heap_.field(item, 0));
            heap_.set_field(item, 0, 0);
            heap_.set_field(item, 1, 0);
            heap_.set_field(item, 2, 0);
            ++soft_evictions_;
            cleared = true;
        }
        return cleared;
    }

    // Allocates the entry `entry` holds. If the allocation collects, the
    // references the entry holds are marked (visit_heap_edges).
    std::uint64_t allocate(Heap::Builder&& entry, std::span<const std::uint64_t> temporary_roots = {}) {
        if (entry.kind() == EntryKind::Text && entry.size() > max_text_bytes) {
            fault(TrapKind::InvalidText, "text exceeds the int32 byte length limit");
        }
        if (heap_.last_handle() >= limits_.max_handles) {
            fault(TrapKind::HandleLimit);
        }
        const auto cells = entry.cells();
        ensure_heap_cells(cells, "allocation of ", temporary_roots, &entry);
        return insert_allocation(heap_.create(std::move(entry)), cells);
    }

    // As allocate(), for a text or bytes entry whose bytes are known: it
    // holds no reference.
    std::uint64_t allocate_text(EntryKind kind, std::uint32_t type_index, std::string_view bytes,
                                std::span<const std::uint64_t> temporary_roots = {}) {
        if (kind == EntryKind::Text && bytes.size() > max_text_bytes) {
            fault(TrapKind::InvalidText, "text exceeds the int32 byte length limit");
        }
        if (heap_.last_handle() >= limits_.max_handles) {
            fault(TrapKind::HandleLimit);
        }
        const auto cells = Heap::text_cells(bytes.size());
        ensure_heap_cells(cells, "allocation of ", temporary_roots);
        return insert_allocation(heap_.create_text(kind, type_index, bytes), cells);
    }

    // Counts the cells of the entry just stored under `handle` as live.
    std::uint64_t insert_allocation(std::uint64_t handle, std::uint64_t cells) {
#ifndef NEURA_WASM_RUNTIME
        if (concurrent_object_probe_) [[unlikely]] update_concurrent_object_card(handle, true);
#endif
        add_live_cells(cells);
        return handle;
    }

    Heap::Ref entry(std::uint64_t handle) {
        const auto found = heap_.find(handle);
        if (!found) {
            if (region_released(handle)) fault(TrapKind::ReleasedStorage, "handle " + std::to_string(handle));
            fault(TrapKind::InvalidHandle, "handle " + std::to_string(handle));
        }
        return found;
    }

    // The entry for a reference whose static type is `type_index`.
    Heap::Ref typed_entry(std::uint64_t handle, std::uint32_t type_index) {
        if (handle == 0 && type(type_index).kind == nvr::TypeKind::Object &&
            image_.minor_version >= 2) {
            fault(TrapKind::NilReference, {});
        }
        const auto result = entry(handle);
        if (!compatible(result, type_index)) {
            fault(TrapKind::ReferenceType, "handle " + std::to_string(handle));
        }
        return result;
    }

    Heap::Ref state_receiver(const nvr::Exit& exit, std::uint64_t handle) {
        const auto type_index = exit.arguments.front().type;
        if (exit.receiver_non_nil) {
            // Slot zero has no heap entry. Failed lookups retain the original
            // nil, released-storage, invalid-handle and type diagnostics.
            const auto found = heap_.find(handle);
            if (found && compatible(found, type_index)) return found;
        }
        return typed_entry(handle, type_index);
    }

    bool compatible(Heap::Ref item, std::uint32_t type_index) const {
        const auto& t = type(type_index);
        const auto kind = heap_.kind(item);
        switch (t.kind) {
        case nvr::TypeKind::Object:
            return kind == EntryKind::Object &&
                   (heap_.type(item) == t.reference || types_.derives(heap_.type(item), t.reference));
        case nvr::TypeKind::Array:
            return kind == EntryKind::Array && types_.same(heap_.type(item), type_index);
        case nvr::TypeKind::List:
            return kind == EntryKind::List && types_.same(heap_.type(item), type_index);
        case nvr::TypeKind::Text:
            return kind == EntryKind::Text;
        case nvr::TypeKind::Bytes:
            return kind == EntryKind::Bytes;
        default:
            return false;
        }
    }

    void start() {
        started_ = true;
        if (image_.transferable_layouts && !item_) {
            if (limits_.max_tasks == 0) fault(TrapKind::TaskLimit, "starting the root task");
            scheduler_ = std::make_unique<Scheduler>();
            scheduler_->tasks.try_emplace(0);
            names_ = nvr::decode_names(image_);
#ifndef NEURA_WASM_RUNTIME
            if (limits_.scheduler_execution != SchedulerExecution::Reference) {
                const unsigned width = resident_cohort_mode() ? 3 : resident_pair_mode() ? 2 : 1;
                resident_scope_ = std::make_unique<ResidentScopeDispatcher>(static_cast<std::size_t>(limits_.max_tasks), width);
                const auto started = resident_scope_->workers.start(width);
                resident_scope_->stats.workers_started = resident_scope_->workers.starts();
                if (!started) fault(TrapKind::TaskLimit, "starting resident scope workers");
                if (!resident_scope_->enroll_heap_workers())
                    fault(TrapKind::TaskLimit, "enrolling resident heap workers");
                const auto root = resident_scope_->publish(0);
                if (resident_fifo_authority_) resident_fifo_authority_->start(root.incarnation);
                if (resident_spawn_authority_) {
                    try { resident_spawn_authority_->start(root.incarnation); }
                    catch (...) { resident_spawn_authority_->abandon(); throw; }
                }
                resident_scope_->take(0);
            }
#endif
        }
        const_values_.resize(image_.constants.size());
        for (std::size_t i = 0; i < image_.constants.size(); ++i) {
            const auto& constant = image_.constants[i];
            const auto kind = type(constant.type).kind;
            if (kind == nvr::TypeKind::Text || kind == nvr::TypeKind::Bytes) {
                const_values_[i] = allocate_text(
                    kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes, constant.type,
                    std::string_view(reinterpret_cast<const char*>(constant.payload.data()), constant.payload.size()));
            } else if (nvr::is_static_object_constant(type(constant.type), constant)) {
                if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
                add_stack_cells(Heap::object_cells(0), "static object constant of ");
                const_values_[i] = heap_.create_object(type(constant.type).reference, 0);
#ifndef NEURA_WASM_RUNTIME
                if (concurrent_object_probe_) [[unlikely]] update_concurrent_object_card(const_values_[i], true);
#endif
                adopt(static_handles_, const_values_[i]);
            } else {
                std::uint64_t bits = 0;
                for (std::size_t b = 0; b < constant.payload.size(); ++b) {
                    bits |= std::uint64_t{constant.payload[b]} << (8 * b);
                }
                const_values_[i] = bits;
            }
        }
        text_baseline_ = heap_.text_counters();

        if (item_) {
            initialize_globals();
            for (const auto& [global, graph] : *item_->globals) {
                globals_[global] = import_value(graph);
                global_initialized_[global] = 1;
            }
            const std::vector<std::uint64_t> argument{import_value(item_->argument)};
            push_frame(item_->function, argument, nvr::absent, 0);
            return;
        }
        if (start_function_) {
            push_frame(*start_function_, start_arguments_, nvr::absent, 0);
            initialize_globals();
            return;
        }
        const auto entry = entry_.value_or(image_.entry);
        const auto& entry_function = image_.functions[entry];
        const auto array_type = entry_function.frame_types[0];
        auto array = Heap::Builder::collection(EntryKind::Array, array_type, collection_width(array_type));
        for (const auto& argument : arguments_) {
            array.push(allocate_text(EntryKind::Text, type(array_type).reference, argument, array.references()));
        }
        const auto arguments = allocate(std::move(array));
        initialize_globals();
        initial_handles_ = heap_.last_handle();
        push_frame(entry, std::vector<std::uint64_t>{arguments}, nvr::absent, 0);
    }

    void initialize_globals() {
        globals_.assign(image_.globals.size(), 0);
        global_initialized_.assign(image_.globals.size(), 0);
        for (std::size_t i = 0; i < image_.globals.size(); ++i) {
            if (image_.globals[i].initializer != nvr::absent) {
                globals_[i] = const_values_[image_.globals[i].initializer];
                global_initialized_[i] = 1;
            }
        }
    }

    void make_frame(FrameStack& frames, std::uint32_t function, std::span<const std::uint64_t> arguments,
                    std::uint32_t return_slot, std::uint32_t return_block) const {
        constexpr auto addressable_frames = detail::addressable_bytes / sizeof(FrameHeader);
#ifdef NEURA_WASM_RUNTIME
        try {
            frames.push(function, image_.functions[function].frame_types.size(), arguments, return_slot, return_block,
                        std::min<std::size_t>(addressable_frames, limits_.max_frames));
        } catch (const std::bad_alloc&) {
            fault(TrapKind::StackLimit, "frame arena exceeds addressable storage");
        }
#else
        frames.push(function, image_.functions[function].frame_types.size(), arguments, return_slot, return_block,
                    addressable_frames);
#endif
        frames.begin_budget(image_.functions[function].max_steps);
    }

    // Derive the charged limit from the whole-run ceiling, an explicitly
    // configured scoped App credit window, and any open scope ceilings.
    void refresh_step_limit() {
        limits_.max_steps = std::min(ceiling_steps_, scoped_credit_ceiling_.value_or(ceiling_steps_));
        if (scheduler_)
            for (const auto& entry : scheduler_->budgets)
                limits_.max_steps = std::min(limits_.max_steps, entry.second.limit);
#ifndef NEURA_WASM_RUNTIME
        // Scope/callback ceilings can tighten between detached issuance and
        // handback. Revoke before any operation could spend both credits.
        if (overlapping_escrows_ &&
            overlapping_escrows_->reserved > limits_.max_steps - std::min(steps_, limits_.max_steps)) {
            ++limits_.scalar_pair_evidence->overlap_budget_revocations;
            stop_overlapping_escrows();
        }
#endif
    }

    // What a StepLimit trap at limits_.max_steps names: an open scope's
    // budget when that is lower than the run's (or a callback's) ceiling,
    // otherwise the absolute limit, as before scope budgets.
    std::string step_limit_detail() const {
        if (scheduler_ && limits_.max_steps < ceiling_steps_)
            for (const auto& entry : scheduler_->budgets)
                if (entry.second.limit == limits_.max_steps)
                    return std::to_string(entry.second.steps) + " steps of a scope budget";
        if (scoped_credit_ceiling_ && limits_.max_steps == *scoped_credit_ceiling_)
            return std::to_string(limits_.max_steps) + " cumulative steps under the current scoped App credit";
        return std::to_string(limits_.max_steps) + " steps";
    }

    [[noreturn]] void call_limit_exceeded() {
        call_limit_trap_ = true;
        fault(TrapKind::StepLimit, std::to_string(frames_.budgets.back().limit) + " steps per call");
    }

    void charge_call_steps(std::uint64_t cost) {
        if (frames_.budgets.empty()) return;
        if (cost > frames_.remaining_steps()) call_limit_exceeded();
        frames_.charged += cost;
    }

    ScopedStepBudget* inherited_scoped_budget(std::uint64_t scope) {
        while (scope) {
            const auto found = std::ranges::find(*scoped_step_budgets_, scope, &ScopedStepBudget::scope);
            if (found != scoped_step_budgets_->end()) return &*found;
            // The creation-ordered parent is the authoritative task
            // context, also used by cooperative cancellation.
            scope = scheduler_->scopes.at(scope).parent;
        }
        return nullptr;
    }

    void charge_scoped_app_steps(std::uint64_t cost) {
        const auto budget = inherited_scoped_budget(current_task().context);
        if (budget) {
            if (cost > budget->remaining) {
                if (budget->cleanup_open)
                    fault(TrapKind::StepLimit, "scoped App cleanup exhausted its " +
                        std::to_string(limits_.scoped_app_cleanup_steps) + " logical-step reserve");
                fault(TrapKind::StepLimit, std::to_string(limits_.scoped_app_request_steps) +
                                           " logical steps of a scoped App request");
            }
            if (!budget->cleanup_open && cost > budget->remaining - limits_.scoped_app_cleanup_steps)
                fault(TrapKind::StepLimit, "scoped App ordinary work reached the reserved cleanup allowance");
        }
        if (scoped_app_escrow_ && !scoped_app_escrow_->consume(steps_, budget ? budget->scope : 0, cost))
            fault(TrapKind::StepLimit, budget ? "scoped App request escrow exhausted" : "scoped App service reserve exhausted");
        if (budget) budget->remaining -= cost;
    }

    std::uint64_t frame_cells(std::uint32_t function) const {
        return 1 + std::uint64_t{image_.functions[function].frame_types.size()};
    }

    std::vector<std::uint64_t> argument_roots(std::uint32_t function,
                                             std::span<const std::uint64_t> arguments) const {
        std::vector<std::uint64_t> roots;
        const auto& types = image_.functions[function].frame_types;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (nvr::is_reference(type(types[i]).kind)) roots.push_back(arguments[i]);
        }
        return roots;
    }

    void push_frame(std::uint32_t function, const std::vector<std::uint64_t>& arguments,
                    std::uint32_t return_slot, std::uint32_t return_block) {
        if (frames_.size() >= limits_.max_frames) {
            fault(TrapKind::FrameLimit, "calling function " + std::to_string(function));
        }
        // Arguments need an extra root set only across a collection. Most
        // calls fit in the current allocation window, including recursive
        // calls and the portable interpreter's calls from a program.
        if (scheduler_ && frame_cells(function) > next_collection_ - std::min(live_cells_, next_collection_)) {
            ensure_heap_cells(frame_cells(function), "task frame of ", argument_roots(function, arguments));
        }
        make_frame(frames_, function, arguments, return_slot, return_block);
        if (scheduler_) add_live_cells(frame_cells(function));
    }

    Task& current_task() { return scheduler_->tasks.at(scheduler_->current); }

    // An authority-only borrow for one reference turn. Capture the task
    // record and its active frame custody together at the effect boundary.
    // The borrow never crosses a dispatch, host return, or native handoff.
    struct ReferenceTurn {
        std::uint64_t id;
        Task& task;
        FrameStack& frames;
    };

    ReferenceTurn reference_turn() {
        const auto id = scheduler_->current;
        return {id, scheduler_->tasks.at(id), frames_};
    }

    // A spawn site or a spawning frame: always user code, so the block's own
    // location (frame_location over the one frame).
    std::string task_location(std::uint32_t function, std::uint32_t block) const {
        const std::pair<std::uint32_t, std::uint32_t> frame{function, block};
        if (const auto location = frame_location(image_, std::span(&frame, 1)); location.at) {
            const auto& found = *location.at;
            return found.path + ':' + std::to_string(found.line) + ':' + std::to_string(found.column);
        }
        return "function " + std::to_string(function) + " block " + std::to_string(block);
    }

    static void write_result(const Frame& frame, std::uint32_t slot, std::uint64_t value) {
        if (slot != nvr::absent) {
            frame.slots[slot] = value;
            frame.initialized[slot] = 1;
        }
    }

    // Scheduler events for an observer (Concurrency.md section 14.2). The
    // detail is built only when someone listens.
    template <typename Detail>
    void emit(TaskEvent::Kind kind, std::uint64_t task, std::uint64_t other, const Detail& detail,
              std::string where = {}) const {
        if (!limits_.observer) return;
        TaskEvent event;
        event.kind = kind;
        event.tick = scheduler_ ? scheduler_->ticks : 0;
        event.task = task;
        event.other = other;
        event.detail = detail();
        event.where = std::move(where);
        limits_.observer->event(event);
    }

    void emit(TaskEvent::Kind kind, std::uint64_t task, std::uint64_t other = 0) const {
        emit(kind, task, other, [] { return std::string(); });
    }

    // Every change of a task's state goes through here, so the decisions
    // that passed in the state it leaves are counted once.
    void set_state(Task& task, TaskState state) noexcept {
        const auto elapsed = scheduler_->ticks - task.since_tick;
        switch (task.state) {
        case TaskState::Runnable: task.runnable_ticks += elapsed; break;
        case TaskState::Sending:
        case TaskState::Receiving:
        case TaskState::Selecting:
        case TaskState::TimerWait: task.channel_ticks += elapsed; break;
        case TaskState::HostWait: task.host_ticks += elapsed; break;
        default: break;
        }
        task.since_tick = scheduler_->ticks;
        task.state = state;
    }

    static void add_to_site(TaskSiteProfile& site, const Task& task) {
        ++site.tasks;
        site.steps += task.steps;
        site.runnable_ticks += task.runnable_ticks;
        site.channel_ticks += task.channel_ticks;
        site.host_ticks += task.host_ticks;
    }

    TaskSiteProfile& site_of(std::vector<TaskSiteProfile>& sites,
                             std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t>& index,
                             const Task& task) const {
        const auto [found, inserted] = index.try_emplace({task.spawn_function, task.spawn_block}, sites.size());
        if (inserted) sites.push_back({task.spawn_function, task.spawn_block, 0, 0, 0, 0, 0});
        return sites[found->second];
    }

    // A task record is about to be released: keep what it did.
    void retire_task(const Task& task) {
        if (limits_.profile) add_to_site(site_of(scheduler_->sites, scheduler_->site_index, task), task);
    }

    // The frames of a task: the machine's own while the task runs.
    FrameStack& frames_of(std::uint64_t id, Task& task) {
        return task.state == TaskState::Running && id == scheduler_->current ? frames_ : task.continuation.suspended();
    }

    void make_runnable(std::uint64_t id, Task& task) {
        set_state(task, TaskState::Runnable);
        if (resident_spawn_wake_queue_) {
            if (id != 0) std::terminate();
            scheduler_->runnable.swap(*resident_spawn_wake_queue_);
            resident_spawn_wake_queue_.reset();
        } else if (!resident_close_ready_) scheduler_->runnable.push_back(id);
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_) resident_scope_->wake(id);
#endif
        emit(TaskEvent::Kind::Wake, id);
    }

    void disarm(std::int64_t deadline, bool scope, std::uint64_t id) {
        const auto [first, last] = scheduler_->deadlines.equal_range(deadline);
        for (auto entry = first; entry != last; ++entry) {
            if (entry->second.scope == scope && entry->second.id == id) {
                scheduler_->deadlines.erase(entry);
                return;
            }
        }
    }

    void close_scope(Task& task) {
        const auto& scope = task.scopes.back();
        if (observable_deadline_ && observable_deadline_->scope == scope.id)
            unsupported_observable("closing an armed scope is not represented");
        if (scoped_step_budgets_) {
            const auto found = std::ranges::find(*scoped_step_budgets_, scope.id, &ScopedStepBudget::scope);
            if (found != scoped_step_budgets_->end()) {
                if (scoped_app_escrow_ && !scoped_app_escrow_->release(scope.id))
                    throw std::logic_error("scoped App request closed without its reserved credit");
                *found = {};
            }
        }
        if (scheduler_->budgets.erase(scope.id)) refresh_step_limit();
        for (const auto child : scope.children) {
            const auto found = scheduler_->tasks.find(child);
            if (found == scheduler_->tasks.end()) continue;
            retire_task(found->second);
            scheduler_->tasks.erase(found);
        }
        remove_live_cells(1 + task_record_cells * scope.children.size());
        if (const auto record = scheduler_->scopes.find(scope.id); record != scheduler_->scopes.end()) {
            if (record->second.deadline != nvr::no_deadline && !record->second.deadline_passed) {
                disarm(record->second.deadline, true, scope.id);
            }
            scheduler_->scopes.erase(record);
        }
        task.scopes.pop_back();
    }

    void publish_suspended_turn(const ReferenceTurn& turn, TaskState state) noexcept {
        set_state(turn.task, state);
        turn.task.continuation.publish_from(turn.frames);
    }

    void record_selected_turn(Task& task) {
        scheduler_->polls = 0;
        set_state(task, TaskState::Running);
        ++scheduler_->ticks;
        if (limits_.schedule) limits_.schedule->push_back(scheduler_->current);
    }

    // The running task stops here. The next step begins with a scheduling
    // decision, which the driver can precede with deliveries and time.
    void park(TaskState state) { park(reference_turn(), state); }

#ifndef NEURA_WASM_RUNTIME
    struct PreparedResidentRequeue {
        std::uint64_t task, tick, step;
        std::deque<std::uint64_t> successor;
        std::optional<ParallelWorkers::Claim> owner;

        bool matches_queue(const std::deque<std::uint64_t>& prior, bool skip_head = false) const noexcept {
            if (prior.size() < skip_head || successor.empty() ||
                prior.size() - skip_head != successor.size() - 1 || successor.back() != task)
                return false;
            return std::equal(prior.begin() + skip_head, prior.end(), successor.begin());
        }
    };

    // Only actual pair retirement lends a recipe to the canonical park.
    // The view is lexical and never reaches a worker or another decision.
    PreparedResidentRequeue* prepared_resident_requeue_ = nullptr;
    ResidentRequeueProbe* resident_requeue_probe_ = nullptr;

    void attach_resident_requeue_probe(ResidentRequeueProbe& probe) {
        if (started_ || resident_requeue_probe_ || (!resident_pair_mode() && !resident_cohort_mode()))
            throw std::invalid_argument("resident requeue probe requires an unstarted private pair execution");
        resident_requeue_probe_ = &probe;
    }
#endif

    void park(const ReferenceTurn& turn, TaskState state) {
#ifndef NEURA_WASM_RUNTIME
        if (auto* recipe = prepared_resident_requeue_) {
            if (state != TaskState::Runnable || !recipe->owner || recipe->task != turn.id ||
                recipe->tick != scheduler_->ticks || recipe->step != steps_ ||
                scheduler_->polls != limits_.task_quantum || scheduler_->deciding ||
                turn.task.state != TaskState::Running || turn.frames.empty() ||
                !recipe->matches_queue(scheduler_->runnable) || resident_scope_->live(turn.id) != *recipe->owner)
                fault(TrapKind::InvalidTaskOperation, "resident poll requeue: stale canonical receipt");
            std::atomic<bool>* fence = resident_requeue_probe_ ? resident_requeue_probe_->allocation_fence : nullptr;
            if (fence) {
                if (fence->exchange(true, std::memory_order_release)) std::terminate();
                ++resident_requeue_probe_->entered_fence;
            }
            // All validation and allocation preceded this cut. The normal
            // suspension/root publication precedes native injection-tail
            // readiness; wakeups and no chooser state are changed here.
            publish_suspended_turn(turn, TaskState::Runnable);
            static_assert(noexcept(scheduler_->runnable.swap(recipe->successor)));
            scheduler_->runnable.swap(recipe->successor);
            resident_scope_->yield(turn.id);
            scheduler_->deciding = true;
            prepared_resident_requeue_ = nullptr;
            ++resident_scope_->stats.prepared_poll_requeues;
            if (fence) {
                fence->store(false, std::memory_order_release);
                ++resident_requeue_probe_->left_fence;
            }
            // An external observer is expressly not part of the bounded
            // no-allocation interval. Its original event/order is retained.
            emit(TaskEvent::Kind::Park, turn.id, 0, [] { return std::string("quantum spent"); });
            return;
        }
#endif
        publish_suspended_turn(turn, state);
        if (state == TaskState::Runnable) scheduler_->runnable.push_back(turn.id);
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_) {
            if (state == TaskState::Runnable) resident_scope_->yield(turn.id);
            else if (state == TaskState::Joining || state == TaskState::LeavingScope ||
                     (resident_channel_mode() && (state == TaskState::Sending || state == TaskState::Receiving))) {
                std::optional<ResidentScopeStats::ChannelWake> stamp;
                if (resident_pair_channel_mode() && (state == TaskState::Sending || state == TaskState::Receiving))
                    stamp = ResidentScopeStats::ChannelWake{turn.id, scheduler_->ticks, channel(turn.task.waiting_for).number};
                resident_scope_->park(turn.id, state, stamp);
            }
            else std::terminate(); // Rejected by resident profile validation.
        }
#endif
        scheduler_->deciding = true;
        emit(TaskEvent::Kind::Park, turn.id, 0, [&] {
            return state == TaskState::Runnable ? std::string("quantum spent")
                                                : wait_text(turn.id, turn.task).substr(8);
        });
    }

    // A requested task dump is written at a scheduling point and leaves the
    // run as it was.
    void serve_dump_request() const {
        auto* request = limits_.task_dump;
        if (!request || !request->take_requested()) return;
        if (request->write) request->write(dump_tasks(request->format));
    }

    void poll() {
        serve_dump_request();
        if (++scheduler_->polls >= limits_.task_quantum) {
            // A task that is alone keeps running, unless a deadline, a timer,
            // or a host request is outstanding: then the turn ends so that
            // the driver can read the clock and deliver completions. Without
            // that, a deadline could never stop a task that does not park.
            const bool external = !scheduler_->deadlines.empty() || !scheduler_->requests.empty();
            if (scheduler_->runnable.empty() && !external) scheduler_->polls = 0;
            else park(TaskState::Runnable);
        }
    }

    // What the root waits for, followed through joins and scope exits to
    // the first task that waits for something other than a task.
    std::string wait_chain() const {
        std::string text = "wait chain:";
        std::unordered_set<std::uint64_t> seen;
        for (std::uint64_t id = 0; seen.insert(id).second;) {
            const auto found = scheduler_->tasks.find(id);
            if (found == scheduler_->tasks.end()) break;
            const auto& task = found->second;
            text += (id == 0 ? " task " : " -> task ") + std::to_string(id) + " (" + wait_text(id, task) + ")";
            if (task.state == TaskState::Joining) {
                id = task.plain_join_child();
            } else if (task.state == TaskState::GuardWait && scheduler_->guards.contains(task.waiting_for)) {
                id = scheduler_->guards.at(task.waiting_for).holder;
            } else if (task.state == TaskState::LeavingScope && !task.scopes.empty()) {
                // The lowest-numbered task the scope still waits for.
                std::uint64_t next = 0;
                for (const auto& [child_id, child] : scheduler_->tasks) {
                    if (child_id != 0 && child.parent == id && child.parent_scope + 1 == task.scopes.size() &&
                        child.state != TaskState::Finished) {
                        next = child_id;
                        break;
                    }
                }
                if (next == 0) break;
                id = next;
            } else {
                break;
            }
        }
        return text + '\n';
    }

    // Chooses the task that runs next, or reports why none can yet.
    std::optional<Event> decide() {
        auto& scheduler = *scheduler_;
        serve_dump_request();
        if (!scheduler.cancellations.empty()) {
            Event event;
            event.kind = Event::Kind::Cancel;
            event.sequence = scheduler.cancellations.front();
            event.tick = scheduler.ticks;
            if (limits_.observable_stream && limits_.observable_stream->allows_cancellable_async_checkpoint())
                limits_.observable_stream->route_observable_host_cancel(event.sequence, event.tick);
            scheduler.cancellations.pop_front();
            return event;
        }
        const bool timers = !scheduler.deadlines.empty();
        const bool external = timers || !scheduler.requests.empty();
        const auto external_event = [&](Event::Kind kind) {
            Event event;
            event.kind = kind;
            event.timer = timers;
            event.deadline = timers ? scheduler.deadlines.begin()->first : nvr::no_deadline;
            event.tick = scheduler.ticks;
            return event;
        };
        if (scheduler.runnable.empty()) {
            // A pending request or an armed timer can still wake a task: the
            // run is waiting, not deadlocked.
            if (external) return external_event(Event::Kind::Waiting);
            fault(TrapKind::Deadlock, "all tasks are parked\n" + wait_chain() + dump_tasks(TaskDumpFormat::Text));
        }
        if (external && !scheduler.polled) {
            scheduler.polled = true;
            return external_event(Event::Kind::Poll);
        }
        scheduler.polled = false;
        // The reference scheduler takes the first runnable task. A chooser
        // may take any: every choice is a legal schedule.
        std::size_t position = 0;
        if (limits_.chooser) {
            position = limits_.chooser->choose(scheduler.ticks, scheduler.runnable.size());
            if (position >= scheduler.runnable.size()) position = 0;
        }
        if (resident_fifo_authority_) {
            const auto next = scheduler.runnable[position];
            const auto& task = scheduler.tasks.at(next);
            const auto& suspended = task.continuation.suspended();
            if (suspended.empty()) {
                resident_fifo_authority_->abandon();
                throw std::logic_error("resident FIFO choice lacks a suspended continuation");
            }
            const auto& frame = suspended.header(suspended.size() - 1);
            resident_fifo_authority_->select({next, scheduler.ticks + 1, steps_, frame.function, frame.block},
                                             task.context, scheduler.runnable.size());
        }
        scheduler.current = scheduler.runnable[position];
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_) resident_scope_->take(scheduler.current);
        if (future_heap_read_ && (future_heap_read_->task != scheduler.current ||
                                  future_heap_read_->tick != scheduler.ticks + 1))
            discard_future_heap_read();
#endif
#ifndef NEURA_WASM_RUNTIME
        if (limits_.scalar_pair_evidence && !limits_.scalar_pair_evidence->exclusive_scalar_lease) {
            if (limits_.scalar_pair_evidence->queued_workers != 0) prepare_queued_scalars(position);
            else prepare_scalar_pair(position);
        }
        if (overlapping_escrows_) restore_dispatched_escrow(scheduler.current, scheduler.ticks + 1);
#endif
        scheduler.runnable.erase(scheduler.runnable.begin() + static_cast<std::ptrdiff_t>(position));
        auto& task = current_task();
        record_selected_turn(task);
        if (!task.started) {
            task.started = true;
            emit(TaskEvent::Kind::Start, scheduler.current);
        }
        task.continuation.restore_to(frames_);
#ifndef NEURA_WASM_RUNTIME
        if (native_join_parks_) [[unlikely]] note_native_join_resume(scheduler.current, task);
#endif
#ifndef NEURA_WASM_RUNTIME
        const bool selected_has_teardown = task.close_on_wake || task.deferred_fault;
#endif
        if (task.close_on_wake) {
            task.close_on_wake = false;
            close_scope(task);
        }
        scheduler.deciding = false;
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_ && (resident_cohort_mode() ||
            (limits_.scheduler_execution == SchedulerExecution::ResidentScopeReduction && limits_.task_quantum == 1)) &&
            !selected_has_teardown && !frames_.empty()) {
            const auto& selected = frames_.header(frames_.size() - 1);
            resident_scope_->selected_anchor = {resident_scope_->live(scheduler.current), task.context,
                scheduler.ticks, steps_, frames_.size(), selected.function, selected.block};
        }
#endif
        if (task.deferred_fault) {
            // A started request's answer woke the task and is not valid: the
            // trap is the task's, at the operation that waited for it.
            task.deferred_fault = false;
            auto frame = frames_.back();
            frame.block = task.fault_block;
            fault(task.deferred_kind, std::exchange(task.deferred_detail, std::string()));
        }
        return std::nullopt;
    }

    // Every object reachable from a value given to another task must have a
    // marked layout (docs/runtime/NVR.md, "Scheduler operations").
    void check_transferred(std::vector<std::pair<std::uint64_t, std::uint32_t>> references) {
        std::unordered_set<std::uint64_t> visited;
        while (!references.empty()) {
            const auto [handle, expected] = references.back();
            references.pop_back();
            if (handle == 0 && type(expected).kind == nvr::TypeKind::Object) continue;
            const auto value = typed_entry(handle, expected);
            if (heap_.kind(value) != EntryKind::Object || !visited.insert(handle).second) continue;
            const auto& layouts = *image_.transferable_layouts;
            // ConstPointer can retain a Cell without giving its mutable
            // handle to another task. Validate the retained value word by
            // word instead of treating that internal handle as a Cell.
            const auto layout = heap_.type(value);
            const auto& cell_layouts = image_.transferable_cell_layouts;
            const auto retained = std::ranges::lower_bound(cell_layouts, layout, {},
                                                           &nvr::TransferableCellLayout::cell_layout);
            const bool storage = heap_.is_storage_handle(handle) && retained != cell_layouts.end() &&
                retained->cell_layout == layout;
            if (!storage && !std::ranges::binary_search(layouts, layout)) {
                fault(TrapKind::InvalidTaskOperation, "transferred handle has an unmarked layout");
            }
            const auto& fields = image_.layouts[layout].fields;
            if (storage && retained->box_layout != nvr::absent) {
                if (!heap_.initialized(value, 0)) continue;
                const auto box = typed_entry(heap_.field(value, 0), fields[0]);
                if (heap_.type(box) != retained->box_layout || heap_.in_region(box))
                    fault(TrapKind::InvalidTaskOperation, "retained cell has an incompatible primitive borrow box");
                const auto payload = image_.layouts[retained->box_layout].fields[0];
                if (heap_.initialized(box, 0) && nvr::is_reference(type(payload).kind))
                    references.emplace_back(heap_.field(box, 0), payload);
                continue;
            }
            for (std::uint32_t field = 0; field < fields.size(); ++field) {
                // An unset field is not transferred data; reading it later traps as usual.
                if (!heap_.initialized(value, field)) continue;
                const auto kind = type(fields[field]).kind;
                if (storage && (kind == nvr::TypeKind::Array || kind == nvr::TypeKind::List)) {
                    fault(TrapKind::InvalidTaskOperation, "transferred cell storage contains a mutable collection");
                }
                if (nvr::is_reference(kind)) references.emplace_back(heap_.field(value, field), fields[field]);
            }
        }
    }

    void check_transfer(std::uint32_t function, std::span<const std::uint64_t> arguments) {
        const auto& types = image_.functions[function].frame_types;
        std::vector<std::pair<std::uint64_t, std::uint32_t>> references;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (nvr::is_reference(type(types[i]).kind)) references.emplace_back(arguments[i], types[i]);
        }
        check_transferred(std::move(references));
    }

    void check_sent(std::uint64_t value, std::uint32_t value_type) {
        if (nvr::is_reference(type(value_type).kind)) check_transferred({{value, value_type}});
    }

    Task& child_task(std::uint64_t id) {
        const auto found = scheduler_->tasks.find(id);
        if (id == 0 || found == scheduler_->tasks.end() || found->second.parent != scheduler_->current) {
            fault(TrapKind::InvalidTaskOperation, "task handle is outside its owning scope");
        }
        return found->second;
    }

    Channel& channel(std::uint64_t object) {
        const auto found = scheduler_->channels.find(object);
        if (found == scheduler_->channels.end()) {
            fault(TrapKind::InvalidTaskOperation, "the object is not an open channel");
        }
        return found->second;
    }

    Timer& timer(std::uint64_t object) {
        const auto found = scheduler_->timers.find(object);
        if (found == scheduler_->timers.end()) {
            fault(TrapKind::InvalidTaskOperation, "the object is not an open timer");
        }
        return found->second;
    }

    // A scope handle is used by the task that executes the scope.
    ScopeRecord& owned_scope(std::uint64_t id) {
        const auto found = scheduler_->scopes.find(id);
        if (found == scheduler_->scopes.end() || found->second.owner != scheduler_->current) {
            fault(TrapKind::InvalidTaskOperation, "scope handle is outside its scope");
        }
        return found->second;
    }

    // A context is the scope that spawned a task, joined with everything
    // that scope's own task inherited.
    bool cancelled(std::uint64_t context) const {
        for (auto id = context; id != 0;) {
            const auto& scope = scheduler_->scopes.at(id);
            if (scope.cancelled) return true;
            id = scope.parent;
        }
        return false;
    }

    std::int64_t deadline_of(std::uint64_t context) const {
        auto earliest = nvr::no_deadline;
        for (auto id = context; id != 0;) {
            const auto& scope = scheduler_->scopes.at(id);
            earliest = std::min(earliest, scope.deadline);
            id = scope.parent;
        }
        return earliest;
    }

    bool within(std::uint64_t context, std::uint64_t scope) const {
        for (auto id = context; id != 0; id = scheduler_->scopes.at(id).parent) {
            if (id == scope) return true;
        }
        return false;
    }

    static void unregister(std::deque<Waiter>& queue, std::uint64_t task) {
        std::erase_if(queue, [task](const Waiter& waiter) { return waiter.task == task; });
    }

    static void unregister_selection(std::deque<Waiter>& queue, std::uint64_t task,
                                     std::uint64_t generation) {
        std::erase_if(queue, [&](const Waiter& wait) {
            return wait.select_arm() && wait.task == task && wait.generation == generation;
        });
    }

    bool registered_selection(const Waiter& wait) const {
        const auto found = scheduler_->tasks.find(wait.task);
        if (found == scheduler_->tasks.end()) return false;
        const auto& task = found->second;
        return task.state == TaskState::Selecting && task.selects == wait.generation &&
               wait.arm < task.select.size();
    }

    void discard_stale_selections(std::deque<Waiter>& queue) const {
        while (!queue.empty() && queue.front().select_arm() && !registered_selection(queue.front()))
            queue.pop_front();
    }

    void stash(Task& task, std::uint64_t value, std::uint32_t value_type) {
        task.stashed = true;
        task.stash = value;
        task.stash_type = value_type;
    }

    // Commits one arm of the select `task` is evaluating or parked in.
    // Exactly one arm commits; the task's place in every other arm's queue
    // is given up first.
    void commit_select(std::uint64_t id, Task& task, std::uint32_t arm, nvr::SchedulerOutcome outcome) {
        const bool parked = task.state == TaskState::Selecting;
        auto* const observer = limits_.channel_commit_observer;
        std::optional<ParkedSelectCommit> archived;
        if (parked && observer) {
            using Stage = ParkedSelectCommit::Stage;
            const bool cancelled = outcome == nvr::SchedulerOutcome::Cancelled;
            if (!observer->allows_parked_select() || task.select.size() != 2 || arm > 1 ||
                (!cancelled && outcome != nvr::SchedulerOutcome::Done) ||
                task.select[0].kind != nvr::SelectArm::Receive || task.select[1].kind != nvr::SelectArm::Receive ||
                task.select[0].handle == task.select[1].handle) {
                require_no_channel_observer("unrepresented parked select outcome");
            }
            for (std::size_t index = 0; index < 2; ++index) {
                const auto& source = channel(task.select[index].handle);
                const auto registered = std::ranges::count_if(source.receivers, [&](const Waiter& waiter) {
                    return waiter.task == id && waiter.generation == task.selects && waiter.arm == index;
                });
                // A direct sender has already taken the winning queue
                // entry. A pure cancellation takes neither before this point.
                if (registered != (cancelled || index != arm ? 1 : 0)) {
                    require_no_channel_observer("incomplete parked select registration");
                }
            }
            archived = ParkedSelectCommit{cancelled ? Stage::Cancelled : Stage::Delivered, scheduler_->ticks,
                id, task.selects, channel(task.select[0].handle).number, channel(task.select[1].handle).number, arm};
        }
        if (parked) {
            for (const auto& entry : task.select) {
                if (entry.kind == nvr::SelectArm::Receive) {
                    if (const auto found = scheduler_->channels.find(entry.handle); found != scheduler_->channels.end()) {
                        unregister_selection(found->second.receivers, id, task.selects);
                    }
                } else if (entry.kind == nvr::SelectArm::Send) {
                    if (const auto found = scheduler_->channels.find(entry.handle); found != scheduler_->channels.end()) {
                        unregister_selection(found->second.senders, id, task.selects);
                    }
                } else if (entry.kind == nvr::SelectArm::Timer) {
                    if (const auto found = scheduler_->timers.find(entry.handle); found != scheduler_->timers.end()) {
                        unregister_selection(found->second.waiters, id, task.selects);
                    }
                } else if (entry.kind == nvr::SelectArm::Request && entry.handle != 0) {
                    if (const auto found = scheduler_->started.find(entry.handle - 1);
                        found != scheduler_->started.end() && found->second.task == id &&
                        found->second.selection_generation == task.selects) {
                        found->second.waited = false;
                    }
                }
            }
        }
        if (archived) {
            for (const auto& entry : task.select) {
                const auto& receivers = channel(entry.handle).receivers;
                if (std::ranges::any_of(receivers, [&](const Waiter& waiter) {
                    return waiter.select_arm() && waiter.task == id && waiter.generation == archived->generation;
                })) throw std::logic_error("parked select loser remained registered");
            }
        }
        write_result(frames_of(id, task).back(), task.join_slot,
                     std::uint64_t{arm} | (static_cast<std::uint64_t>(outcome) << 32));
        ++task.selects;
        task.select.clear();
        if (parked) make_runnable(id, task);
        if (archived) observer->parked_select(*archived);
    }

    // Channel registration ends its turn, so (task, direction, channel,
    // park tick) names exactly one canonical wait. Check before unlinking,
    // writing its result, or letting any other task consume its value.
    void check_resident_channel_wait(const Waiter& waiter, std::uint64_t handle, TaskState expected) const {
        if (!resident_channel_mode()) return;
        const auto task = scheduler_->tasks.find(waiter.task);
        if (waiter.select_arm() || !waiter.generation || task == scheduler_->tasks.end() ||
            task->second.state != expected || task->second.since_tick != waiter.generation ||
            task->second.waiting_for != handle || task->second.continuation.suspended().empty())
            std::terminate(); // Impossible for a verified ordinary channel queue.
    }

    void check_resident_channel_cancel(const std::deque<Waiter>& queue, std::uint64_t id,
                                       std::uint64_t handle, TaskState expected) const {
        if (!resident_channel_mode()) return;
        const auto wait = std::ranges::find(queue, id, &Waiter::task);
        if (wait == queue.end() || std::ranges::find(std::next(wait), queue.end(), id, &Waiter::task) != queue.end())
            std::terminate();
        check_resident_channel_wait(*wait, handle, expected);
    }

    // Ends a parked operation with its uint32 outcome.
    void complete_parked(std::uint64_t id, Task& task, nvr::SchedulerOutcome outcome) {
        if (limits_.observable_stream && task.state == TaskState::Receiving && observable_waits_->erase(id) != 1)
            unsupported_observable("observable receiver lifetime was not registered");
        write_result(task.continuation.suspended().back(), task.join_slot, static_cast<std::uint64_t>(outcome));
        task.wait_value_type = nvr::absent;
#ifndef NEURA_WASM_RUNTIME
        if (resident_channel_mode() && (task.state == TaskState::Sending || task.state == TaskState::Receiving))
            resident_scope_->channel_result(id, outcome);
#endif
        make_runnable(id, task);
    }

    void complete_waiter(const Waiter& waiter, nvr::SchedulerOutcome outcome) {
        // Revalidate before writing a continuation or consuming another
        // arm. Channel transfer paths also check before moving a value.
        if (waiter.select_arm() && !registered_selection(waiter)) return;
        auto& task = scheduler_->tasks.at(waiter.task);
        if (waiter.select_arm()) commit_select(waiter.task, task, waiter.arm, outcome);
        else complete_parked(waiter.task, task, outcome);
    }

    std::uint64_t offered_value(const Waiter& waiter) const {
        const auto& task = scheduler_->tasks.at(waiter.task);
        return waiter.arm == nvr::absent ? task.wait_value : task.select[waiter.arm].value;
    }

    using ChannelCommitKind = ChannelCommit::Kind;
    static constexpr auto no_channel_peer = std::numeric_limits<std::uint64_t>::max();

    void channel_commit(ChannelCommitKind kind, const Channel& channel, std::uint64_t task,
                        std::uint64_t value = 0, std::uint64_t peer = no_channel_peer) const {
        if (!limits_.channel_commit_observer) return;
        const auto& element = type(channel.type);
        // Expose copied scalar slot bits only; never hand out managed handles.
        if (element.kind != nvr::TypeKind::Signed || element.width != 32 ||
            value > std::numeric_limits<std::uint32_t>::max()) {
            kind = ChannelCommitKind::Unsupported;
            value = 0;
        }
        limits_.channel_commit_observer->committed({kind, scheduler_->ticks, task, channel.number, peer, value});
    }

    void require_no_channel_observer(const char* message) const {
        if (limits_.channel_commit_observer) throw std::invalid_argument(message);
    }

    class ObservableTransaction {
    public:
        ObservableTransaction(ObservableStream* stream, const ObservableEvent& event) : stream_(stream) {
            if (stream_) stream_->prepare(event);
        }
        ObservableTransaction(ObservableStream* stream, std::span<const ObservableEvent> events) : stream_(stream) {
            if (stream_) stream_->prepare_batch(events);
        }
        ObservableTransaction(const ObservableTransaction&) = delete;
        ~ObservableTransaction() { if (stream_) stream_->abandon(); }
        void publish() {
            if (stream_) stream_->published();
            stream_ = nullptr;
        }
    private:
        ObservableStream* stream_;
    };

    [[noreturn]] void unsupported_observable(const char* reason) const {
        limits_.observable_stream->abandon();
        throw std::invalid_argument(reason);
    }

    bool observable_rendezvous(const Channel& channel) const {
        const auto& element = type(channel.type);
        return !channel.closed && channel.capacity == 0 && channel.buffer.empty() && channel.senders.empty() &&
               element.kind == nvr::TypeKind::Signed && element.width == 32;
    }

    enum class Attempt { Done, Closed, Blocked };

    // Sends without parking. A parked receiver takes the value directly;
    // otherwise it is buffered if there is room.
    Attempt try_send(const ReferenceTurn& turn, std::uint64_t handle, Channel& target, std::uint64_t value) {
        auto* const stream = limits_.observable_stream;
        if (stream && (!observable_rendezvous(target) || target.receivers.empty() || value > UINT32_MAX))
            unsupported_observable("the observable profile requires a ready unbuffered receiver");
        if (target.closed) return Attempt::Closed;
        auto* const observer = limits_.channel_commit_observer;
        const bool checked_handoff = observer && observer->checks_plain_handoff(target.number);
        if (checked_handoff && (target.capacity != 0 || !target.buffer.empty()))
            require_no_channel_observer("checked channel must be an ordinary unbuffered rendezvous");
        // This strict profile does not remove stale select registrations
        // as a side effect while validating ordinary FIFO eligibility.
        if (!checked_handoff && !stream) discard_stale_selections(target.receivers);
        if (!target.receivers.empty()) {
            const auto waiter = target.receivers.front();
            check_resident_channel_wait(waiter, handle, TaskState::Receiving);
            if (checked_handoff) {
                const auto& receiver = scheduler_->tasks.at(waiter.task);
                const auto& element = type(target.type);
                if (waiter.select_arm() || !target.senders.empty() || receiver.state != TaskState::Receiving ||
                    receiver.waiting_for != handle || receiver.since_tick > scheduler_->ticks ||
                    cancelled(receiver.context) || waiter.task == turn.id || element.kind != nvr::TypeKind::Signed ||
                    element.width != 32 || value > UINT32_MAX) {
                    require_no_channel_observer("unrepresented checked plain channel handoff");
                }
                observer->before_plain_handoff({scheduler_->ticks, turn.id, waiter.task, target.number,
                                               receiver.since_tick, static_cast<std::uint32_t>(value)});
            }
            if (stream) {
                const auto found = scheduler_->tasks.find(waiter.task);
                const auto registered = observable_waits_->find(waiter.task);
                if (waiter.select_arm() || !waiter.generation || waiter.task == turn.id ||
                    found == scheduler_->tasks.end() || registered == observable_waits_->end() ||
                    registered->second != waiter.generation || found->second.state != TaskState::Receiving ||
                    found->second.waiting_for != handle || cancelled(found->second.context))
                    unsupported_observable("stale observable receiver generation");
            }
            ObservableTransaction evidence(stream, {ObservableEvent::Kind::HandoffSend, turn.id, scheduler_->ticks,
                                                     target.number, waiter.task, waiter.generation, value});
            target.receivers.pop_front();
            stash(scheduler_->tasks.at(waiter.task), value, target.type);
            emit(TaskEvent::Kind::Send, turn.id, target.number);
            emit(TaskEvent::Kind::Receive, waiter.task, target.number);
            complete_waiter(waiter, nvr::SchedulerOutcome::Done);
            channel_commit(ChannelCommitKind::HandOffSend, target, turn.id, value, waiter.task);
            evidence.publish();
            return Attempt::Done;
        }
        if (target.buffer.size() < target.capacity) {
            if (scheduler_->queued >= limits_.max_queued_messages) {
                fault(TrapKind::MessageLimit, "buffering another message");
            }
            const std::array<std::uint64_t, 2> roots{handle, value};
            const auto count = nvr::is_reference(type(target.type).kind) ? 2U : 1U;
            ensure_heap_cells(1, "channel message of ", std::span(roots).first(count));
            target.buffer.push_back(value);
            add_live_cells(1);
            scheduler_->peak_queued = std::max(scheduler_->peak_queued, ++scheduler_->queued);
            emit(TaskEvent::Kind::Send, turn.id, target.number);
            channel_commit(ChannelCommitKind::BufferedSend, target, turn.id, value);
            return Attempt::Done;
        }
        return Attempt::Blocked;
    }

    // Receives without parking; on Done the value is stashed for the active receiver.
    // Buffered values come first, in order, and the longest-parked sender's
    // value takes the place a receive frees.
    Attempt try_receive(const ReferenceTurn& turn, std::uint64_t handle, Channel& source) {
        if (limits_.observable_stream && !observable_rendezvous(source))
            unsupported_observable("observable receiver cannot complete reverse or buffered delivery");
        if (limits_.channel_commit_observer && limits_.channel_commit_observer->checks_plain_handoff(source.number) &&
            (source.capacity != 0 || !source.buffer.empty() || !source.senders.empty()))
            require_no_channel_observer("checked channel does not represent reverse or buffered delivery");
        discard_stale_selections(source.senders);
        if (!source.buffer.empty()) {
            if (!source.senders.empty()) require_no_channel_observer("unrepresented receive/refill transaction");
            const auto value = source.buffer.front();
            source.buffer.pop_front();
            if (!source.senders.empty()) {
                const auto waiter = source.senders.front();
                source.senders.pop_front();
                source.buffer.push_back(offered_value(waiter));
                emit(TaskEvent::Kind::Send, waiter.task, source.number);
                complete_waiter(waiter, nvr::SchedulerOutcome::Done);
            } else {
                --scheduler_->queued;
                remove_live_cells(1);
            }
            stash(turn.task, value, source.type);
            emit(TaskEvent::Kind::Receive, turn.id, source.number);
            channel_commit(ChannelCommitKind::BufferedReceive, source, turn.id, value);
            return Attempt::Done;
        }
        if (!source.senders.empty()) {
            // A rendezvous: the sender has been waiting for this receive.
            const auto waiter = source.senders.front();
            check_resident_channel_wait(waiter, handle, TaskState::Sending);
            source.senders.pop_front();
            const auto value = offered_value(waiter);
            emit(TaskEvent::Kind::Send, waiter.task, source.number);
            complete_waiter(waiter, nvr::SchedulerOutcome::Done);
            stash(turn.task, value, source.type);
            emit(TaskEvent::Kind::Receive, turn.id, source.number);
            channel_commit(ChannelCommitKind::HandOffReceive, source, turn.id, value, waiter.task);
            return Attempt::Done;
        }
        return source.closed ? Attempt::Closed : Attempt::Blocked;
    }

    void close_channel(const ReferenceTurn& turn, std::uint64_t handle, Channel& target) {
        if (target.closed) return;
        if (resident_channel_mode()) {
            for (const auto& waiter : target.senders)
                check_resident_channel_wait(waiter, handle, TaskState::Sending);
            for (const auto& waiter : target.receivers)
                check_resident_channel_wait(waiter, handle, TaskState::Receiving);
        }
        target.closed = true;
        emit(TaskEvent::Kind::Close, turn.id, target.number);
        // Parked senders learn the channel closed; their values are not
        // delivered. Receivers are parked only when nothing is buffered.
        while (!target.senders.empty()) {
            const auto waiter = target.senders.front();
            target.senders.pop_front();
            complete_waiter(waiter, nvr::SchedulerOutcome::Closed);
        }
        while (!target.receivers.empty()) {
            const auto waiter = target.receivers.front();
            target.receivers.pop_front();
            complete_waiter(waiter, nvr::SchedulerOutcome::Closed);
        }
    }

    void arm_timer(std::uint64_t object, Timer& target) {
        if (target.armed || target.fired) return;
        target.armed = true;
        scheduler_->deadlines.emplace(target.deadline, Deadline{false, object});
    }

    // Ends the wait of a parked task whose context was cancelled, where the
    // operation can be cancelled. A join and a scope exit never are.
    void cancel_wait(std::uint64_t id, Task& task, std::deque<std::uint64_t>* host_notice = nullptr) {
        switch (task.state) {
        case TaskState::Sending: {
            auto& target = channel(task.waiting_for);
            check_resident_channel_cancel(target.senders, id, task.waiting_for, TaskState::Sending);
            unregister(target.senders, id);
            complete_parked(id, task, nvr::SchedulerOutcome::Cancelled);
            channel_commit(ChannelCommitKind::CancelledSend, target, id);
            break;
        }
        case TaskState::Receiving: {
            auto& source = channel(task.waiting_for);
            check_resident_channel_cancel(source.receivers, id, task.waiting_for, TaskState::Receiving);
            unregister(source.receivers, id);
            complete_parked(id, task, nvr::SchedulerOutcome::Cancelled);
            channel_commit(ChannelCommitKind::CancelledReceive, source, id);
            break;
        }
        case TaskState::TimerWait:
            unregister(timer(task.waiting_for).waiters, id);
            complete_parked(id, task, nvr::SchedulerOutcome::Cancelled);
            break;
        case TaskState::Selecting: {
            // No arm was ready, or the task would not be parked. Each
            // channel or timer arm can report the cancellation; the
            // rotation chooses which. A join or request arm never does: a
            // request is cancelled instead, and its answer commits its arm.
            const auto count = task.select.size();
            for (std::size_t offset = 0; offset < count; ++offset) {
                const auto arm = (task.selects + offset) % count;
                const auto kind = task.select[arm].kind;
                if (kind != nvr::SelectArm::Join && kind != nvr::SelectArm::Request) {
                    complete_waiter({id, static_cast<std::uint32_t>(arm), task.selects},
                                    nvr::SchedulerOutcome::Cancelled);
                    break;
                }
            }
            break;
        }
        case TaskState::HostWait:
            if (task.cancellable && !task.cancel_sent) {
                task.cancel_sent = true;
                if (host_notice) scheduler_->cancellations.swap(*host_notice);
                else scheduler_->cancellations.push_back(task.waiting_for);
            }
            break;
        default:
            break;
        }
    }

    std::size_t observable_cancel(std::uint64_t id, std::span<ObservableEvent> members) {
        // The scheduler's ordered task map is also the canonical wake
        // order in commit_scope_cancellation. No guest state is touched.
        constexpr auto no_waiter = std::numeric_limits<std::uint64_t>::max();
        ObservableEvent event{ObservableEvent::Kind::ScopeCancel, scheduler_->current, scheduler_->ticks,
                              0, no_waiter, 0, id};
        std::size_t count = 0;
        for (const auto& [task_id, task] : scheduler_->tasks) {
            if (!task_id || task.state == TaskState::Finished || !within(task.context, id)) continue;
            if (task.state == TaskState::Receiving) {
                auto& target = channel(task.waiting_for);
                const auto queued = [&](const Waiter& wait) { return wait.task == task_id; };
                const auto found = std::ranges::find_if(target.receivers, queued);
                const auto registered = observable_waits_->find(task_id);
                if (count == members.size() || !observable_rendezvous(target) || found == target.receivers.end() ||
                    std::ranges::count_if(target.receivers, queued) != 1 || registered == observable_waits_->end() ||
                    found->select_arm() || !found->generation || found->generation != registered->second ||
                    cancelled(task.context))
                    unsupported_observable("scope cancellation exceeds its bound or has an invalid observable wait");
                event.channel = target.number;
                event.waiter = task_id;
                event.generation = found->generation;
                members[count++] = event;
            } else if (task.state == TaskState::Sending || task.state == TaskState::Selecting ||
                       task.state == TaskState::HostWait || task.state == TaskState::TimerWait ||
                       task.state == TaskState::GuardWait) {
                unsupported_observable("unrepresented scope cancellation wake-up");
            }
        }
        if (!count) members[count++] = event;
        return count;
    }

    // Requests cancellation of a scope's tasks and all their descendants.
    // Idempotent. A running task is not interrupted; it asks.
    void cancel_scope(std::uint64_t id) {
        auto& scope = scheduler_->scopes.at(id);
        if (scope.cancelled) return;
        if (observable_deadline_ && within(observable_deadline_->scope, id))
            unsupported_observable("explicit cancel of an armed scope is outside this profile");
        auto* stream = limits_.observable_stream;
        if (!stream) {
            commit_scope_cancellation(id, scope);
            return;
        }
        constexpr auto no_waiter = std::numeric_limits<std::uint64_t>::max();
        std::array<ObservableEvent, observable_scope_wait_limit + 1> events{};
        const auto count = observable_cancel(id, std::span(events).subspan(1).first(
            stream->allows_scope_cancel_batch() ? observable_scope_wait_limit : 1));
        auto batch = std::span(events).subspan(1, count);
        if (count > 1) {
            events[0] = {ObservableEvent::Kind::ScopeCancelBatch, scheduler_->current, scheduler_->ticks,
                         count, no_waiter, 0, id};
            batch = std::span(events).first(count + 1);
        }
        ObservableTransaction evidence(stream, batch);
        commit_scope_cancellation(id, scope);
        evidence.publish();
    }

    // Already authorized and not idempotently cancelled. The scope deadline
    // path uses this same publication after its compound preflight.
    void commit_scope_cancellation(std::uint64_t id, ScopeRecord& scope, std::deque<std::uint64_t>* host_notice = nullptr) {
        scope.cancelled = true;
        scope.cancelled_tick = scheduler_->ticks;
        emit(TaskEvent::Kind::Cancel, scope.owner, id, [&] {
            return std::string(scope.deadline_passed ? "deadline passed" : "requested");
        });
        for (auto& [task_id, task] : scheduler_->tasks) {
            if (task_id != 0 && task.state != TaskState::Finished && within(task.context, id)) {
                // The task's cancels, of a parked request and of its started
                // ones (whatever it is doing), go to the driver in sequence order.
                const auto queued = scheduler_->cancellations.size();
                cancel_wait(task_id, task, host_notice);
                cancel_started(task_id);
                std::sort(scheduler_->cancellations.begin() + static_cast<std::ptrdiff_t>(queued),
                          scheduler_->cancellations.end());
            }
        }
    }

    // Reads the arms of a select from its exit: a kind, then its operands.
    std::vector<SelectEntry> select_arms(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments) {
        std::vector<SelectEntry> arms;
        for (std::size_t i = 0; i < arguments.size();) {
            SelectEntry arm;
            arm.kind = static_cast<nvr::SelectArm>(arguments[i]);
            arm.handle = arguments[i + 1];
            if (arm.kind == nvr::SelectArm::Send) {
                arm.value = arguments[i + 2];
                arm.value_type = exit.arguments[i + 2].type;
                i += 3;
            } else {
                i += 2;
            }
            arms.push_back(arm);
        }
        return arms;
    }

    Guard& guard(std::uint64_t object) {
        const auto found = scheduler_->guards.find(object);
        if (found == scheduler_->guards.end()) {
            fault(TrapKind::InvalidTaskOperation, "the object is not an open guard");
        }
        return found->second;
    }

    bool scheduler_object(std::uint64_t handle) const {
        return scheduler_ && (scheduler_->channels.contains(handle) || scheduler_->timers.contains(handle) ||
                              scheduler_->guards.contains(handle));
    }

    // Detaches a transferable value from this heap. Every object it reaches
    // must have a marked layout, as for a spawn, and none may be a channel,
    // timer, or guard: those are identities of this run's scheduler.
    PortableGraph export_value(std::uint64_t value, std::uint32_t value_type) {
        PortableGraph graph;
        if (!nvr::is_reference(type(value_type).kind)) {
            graph.root = value;
            return graph;
        }
        graph.reference = true;
        std::unordered_map<std::uint64_t, std::uint64_t> numbers;
        std::vector<std::uint64_t> handles;
        const auto visit = [&](std::uint64_t handle, std::uint32_t static_type) -> std::uint64_t {
            if (handle == 0 && type(static_type).kind == nvr::TypeKind::Object) return 0;
            if (const auto found = numbers.find(handle); found != numbers.end()) return found->second;
            typed_entry(handle, static_type);
            handles.push_back(handle);
            numbers.emplace(handle, handles.size());
            return handles.size();
        };
        graph.root = visit(value, value_type);
        for (std::size_t i = 0; i < handles.size(); ++i) {
            const auto item = entry(handles[i]);
            PortableGraph::Node node;
            node.kind = heap_.kind(item);
            node.type = heap_.type(item);
            switch (heap_.kind(item)) {
            case EntryKind::Text:
            case EntryKind::Bytes:
                node.bytes = heap_.text(item);
                break;
            case EntryKind::Object: {
                if (!std::ranges::binary_search(*image_.transferable_layouts, heap_.type(item)) ||
                    scheduler_object(handles[i]) || heap_.is_storage_handle(handles[i])) {
                    fault(TrapKind::InvalidTaskOperation, "a value that enters or leaves a parallel item is not transferable");
                }
                const auto& fields = image_.layouts[heap_.type(item)].fields;
                node.cells.assign(fields.size(), 0);
                node.initialized.assign(fields.size(), 0);
                node.reference.assign(fields.size(), 0);
                for (std::uint32_t field = 0; field < fields.size(); ++field) {
                    if (!heap_.initialized(item, field)) continue;
                    node.initialized[field] = 1;
                    if (nvr::is_reference(type(fields[field]).kind)) {
                        node.reference[field] = 1;
                        node.cells[field] = visit(heap_.field(item, field), fields[field]);
                    } else {
                        node.cells[field] = heap_.field(item, field);
                    }
                }
                break;
            }
            default:
                fault(TrapKind::InvalidTaskOperation, "a value that enters or leaves a parallel item is not transferable");
            }
            graph.nodes.push_back(std::move(node));
        }
        return graph;
    }

    // Builds a detached value in this heap. Nodes are allocated in their
    // order, so the handles they receive are the same on every run.
    std::uint64_t import_value(const PortableGraph& graph, std::span<const std::uint64_t> roots = {}) {
        if (!graph.reference) return graph.root;
        // Values the caller holds outside any frame survive a collection
        // that these allocations start.
        std::vector<std::uint64_t> handles(roots.begin(), roots.end());
        const auto first = handles.size();
        handles.reserve(first + graph.nodes.size());
        for (const auto& node : graph.nodes) {
            if (node.kind != EntryKind::Object) {
                handles.push_back(allocate_text(node.kind, node.type, node.bytes, handles));
                continue;
            }
            auto item = Heap::Builder::object(node.type, node.cells.size());
            // References are filled in once every node has its handle.
            for (std::uint32_t field = 0; field < node.cells.size(); ++field) {
                if (node.initialized[field]) item.set_field(field, node.reference[field] ? 0 : node.cells[field]);
            }
            handles.push_back(allocate(std::move(item), handles));
        }
        for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
            const auto& node = graph.nodes[i];
            for (std::uint32_t field = 0; field < node.cells.size(); ++field) {
                if (node.reference[field] && node.cells[field] != 0) {
                    heap_.set_field(entry(handles[first + i]), field, handles[first + node.cells[field] - 1]);
                }
            }
        }
        return graph.root == 0 ? 0 : handles[first + graph.root - 1];
    }

    // The constants a parallel item may read: every initialized global whose
    // type is transferable and whose value is. An item cannot reach any
    // other binding (Concurrency.md section 5.2).
    std::shared_ptr<const GlobalsSnapshot> snapshot_globals() {
        auto snapshot = std::make_shared<GlobalsSnapshot>();
        for (std::uint32_t i = 0; i < globals_.size(); ++i) {
            if (!global_initialized_[i] || !nvr::is_transferable(image_, image_.globals[i].type)) continue;
            try {
                snapshot->emplace_back(i, export_value(globals_[i], image_.globals[i].type));
            } catch (const Fault&) {
                // The binding holds an object of another class; an item that
                // read it would have been rejected when it was compiled.
            }
        }
        return snapshot;
    }

    // Evaluates one item to its end in a state of its own. It touches
    // nothing of the run that started it, so any number can run at once.
    // `shadowed`: the run has a shadow (NEURA_TIER_CHECK=2); the item then
    // gets one of its own.
    static void run_item(const nvr::Image& image, const RunLimits& parent, ParallelItem& item, bool shadowed) {
        RunLimits limits;
        limits.max_steps = item.max_steps;
        limits.max_heap_cells = item.max_cells;
        limits.max_stack_cells = parent.max_stack_cells;
        limits.max_frames = parent.max_frames;
        limits.max_handles = parent.max_handles;
        // Items share the starting run's lifted blocks. With a graph device
        // the run has no cache, and its items stay on the reference tier.
        limits.tier = parent.tier_cache ? parent.tier : 0;
        limits.tier_cache = parent.tier_cache;
        // Items evaluated in order on the run's thread continue its
        // timeline, which returns to the step that finished them; worker
        // threads are not timed.
        limits.tier_times = parent.parallel_workers <= 1 ? parent.tier_times : nullptr;
        limits.tier_shadow = shadowed ? parent.tier_shadow : nullptr;
        const TierTimes::Scope timing(limits.tier_times,
                                      limits.tier_times ? limits.tier_times->current() : TierTimes::Category::Other);
        const auto refuse = [&](std::string detail) {
            item.trapped = true;
            item.trap = {};
            item.trap.kind = TrapKind::InvalidTaskOperation;
            item.trap.detail = std::move(detail);
        };
        try {
            State child(image, limits, item, shadowed);
            // Whatever way the item ends (result, trap, a fault out of the
            // step), its own peak is recorded for the join.
            struct RecordPeak {
                ParallelItem& item;
                const State& state;
                ~RecordPeak() { item.own_peak_cells = state.peak_heap_cells(); }
            } record_peak{item, child};
            const auto event = child.advance();
            if (event.kind == Event::Kind::Completed) {
                item.result = child.export_value(event.result, image.functions[item.function].result_type);
            } else if (event.kind == Event::Kind::Trapped) {
                item.trapped = true;
                item.call_limit_trap = child.call_limit_trap_;
                item.trap = event.trap;
            } else {
                refuse("a parallel item issued a host request");
            }
            item.steps = child.steps();
        } catch (const Fault& failure) {
            item.trapped = true;
            item.trap = failure.trap;
#ifndef NEURA_WASM_RUNTIME
        } catch (const std::bad_array_new_length& error) {
            // Not an item's trap: the process ends (docs/runtime/NVM.md,
            // "Host memory"). A size refused before it was asked for is a
            // bug (status 70); only a failed allocation is exhaustion (71).
            platform::exit_on_internal_error(error.what());
        } catch (const std::bad_alloc&) {
            platform::exit_out_of_host_memory();
        } catch (const std::length_error& error) {
            platform::exit_on_internal_error(error.what());
#endif
        } catch (const std::exception& error) {
            refuse(std::string("a parallel item could not run: ") + error.what());
        }
    }

#ifndef NEURA_WASM_RUNTIME
    void start_parallel_workers() {
        if (limits_.parallel_workers <= 1 || !parallel_->workers.empty()) return;
        for (std::uint32_t i = 0; i < limits_.parallel_workers; ++i) {
            parallel_->workers.emplace_back([this] {
                auto& pool = *parallel_;
                std::unique_lock lock(pool.mutex);
                for (;;) {
                    pool.changed.wait(lock, [&] { return pool.stopping || !pool.unstarted.empty(); });
                    if (pool.stopping) return;
                    auto* item = pool.unstarted.front();
                    pool.unstarted.pop_front();
                    item->started = true;
                    lock.unlock();
                    run_item(image_, limits_, *item, false);
                    lock.lock();
                    item->done = true;
                    pool.changed.notify_all();
                }
            });
        }
    }

    void stop_parallel_workers() {
        if (!parallel_ || parallel_->workers.empty()) return;
        {
            const std::lock_guard lock(parallel_->mutex);
            parallel_->stopping = true;
        }
        parallel_->changed.notify_all();
        for (auto& worker : parallel_->workers) worker.join();
        parallel_->workers.clear();
    }
#endif

    std::uint64_t start_parallel_item(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments) {
#ifndef NEURA_WASM_RUNTIME
        // A nested map admits work from the same run budget. Settle any
        // detached reservations before its existing clamp is evaluated.
        if (overlapping_escrows_ && overlapping_escrows_->reserved != 0) stop_overlapping_escrows();
#endif
        const auto max_steps = static_cast<std::int64_t>(arguments[1]);
        const auto max_cells = static_cast<std::int64_t>(arguments[2]);
        if (max_steps <= 0 || max_cells <= 0) {
            fault(TrapKind::InvalidTaskOperation, "a parallel item's limits are positive");
        }
        if (!parallel_) parallel_ = std::make_unique<Parallel>();
        auto item = std::make_unique<ParallelItem>();
        item->function = exit.target;
        item->argument = export_value(arguments[0], exit.arguments[0].type);
        // The run's step limit bounds the run, whatever the program declares
        // for an item (docs/lang/Concurrency.md section 12): an item gets the
        // fewer of its declared steps and the steps the run has left now. The
        // run's count at this point does not depend on the number of workers.
        // An item inside the run's own limit, started with nothing left, would
        // run with no budget: the run is at its limit, so it ends here. An item
        // that uses up a clamped budget ends the run with the run's trap, at
        // the join (finish_parallel_item). Nothing nested needs the clamp: an
        // item's state has no scheduler, so an item can start neither an item
        // nor a task (a scheduler operation in one traps "a parallel item
        // cannot use tasks", and the compiler refuses a map in a worker).
        const auto run_left = limits_.max_steps - std::min(steps_, limits_.max_steps);
        if (!run_left) fault(TrapKind::StepLimit, step_limit_detail());
        const auto remaining = std::min(frames_.remaining_steps(), run_left);
        if (!remaining) call_limit_exceeded();
        item->clamped = static_cast<std::uint64_t>(max_steps) > remaining;
        item->max_steps = std::min(static_cast<std::uint64_t>(max_steps), remaining);
        item->charged_cells = parallel_item_cells + item->argument.cells();
        const std::vector<std::uint64_t> roots{arguments[0]};
        ensure_heap_cells(item->charged_cells, "parallel item of ", roots);
        // The same for the heap: an item gets the fewer of its declared cells
        // and the cells the run has left, which are the run's limit less its
        // live cells with this item's own fixed cost counted, the quantity
        // ensure_heap_cells compares with. That count includes entries that a
        // collection would reclaim, so it depends on when collections ran. When
        // the declared cells fit in what is left even so, the clamp cannot
        // bind and the count is not needed. Otherwise the run collects first,
        // and the cells left are those of what is reachable, which does not
        // depend on collection timing, the tier or the number of workers (what
        // is reachable is the program's; collection timing is not observable).
        // No reservation: items in flight each get the same count, as for
        // steps. An item that uses up a clamped budget ends the run with the
        // run's heap-limit trap at the join.
        const auto declared_cells = static_cast<std::uint64_t>(max_cells);
        const auto cells_left = [&] {
            const auto live = live_cells_ + item->charged_cells;
            return limits_.max_heap_cells - std::min(live, limits_.max_heap_cells);
        };
        auto remaining_cells = cells_left();
        if (declared_cells > remaining_cells) {
            collect_checkpoint(roots, nullptr);
            remaining_cells = cells_left();
        }
        if (remaining_cells == 0) {
            fault(TrapKind::HeapLimit, "no heap cells of the run's " + std::to_string(limits_.max_heap_cells) +
                                           " are left for a parallel item");
        }
        // `live_cells_` here is after the collection above if one ran, so it
        // is the reachable cells then; otherwise it is at least those, as the
        // clamp's own count is.
        item->start_live_cells = live_cells_ + item->charged_cells;
        item->clamped_cells = declared_cells > remaining_cells;
        item->max_cells = std::min(declared_cells, remaining_cells);
        {
#ifndef NEURA_WASM_RUNTIME
            const std::lock_guard lock(parallel_->mutex);
#endif
            // The items of one map see the globals as they were when its
            // first item started.
            if (parallel_->items.empty() || !parallel_->globals) {
                parallel_->globals = snapshot_globals();
                parallel_->batch = 0;
            }
            item->globals = parallel_->globals;
            item->id = parallel_->next_id++;
            item->index = parallel_->batch++;
#ifndef NEURA_WASM_RUNTIME
            parallel_->unstarted.push_back(item.get());
#endif
            parallel_->items.push_back(std::move(item));
        }
        add_live_cells(parallel_->items.back()->charged_cells);
#ifndef NEURA_WASM_RUNTIME
        start_parallel_workers();
        parallel_->changed.notify_one();
#endif
        return parallel_->items.back()->id;
    }

    // Finishes item `id`: its result enters this heap, its steps join the
    // run's, and a trap in it becomes the run's trap. The library finishes
    // items in index order, so the lowest trapping index is the one reported
    // and totals grow in the same order under any number of workers.
    std::uint64_t finish_parallel_item(std::uint64_t id, std::uint32_t slot_type,
                                       std::span<const std::uint64_t> roots) {
#ifndef NEURA_WASM_RUNTIME
        if (overlapping_escrows_ && overlapping_escrows_->reserved != 0) stop_overlapping_escrows();
#endif
        if (!parallel_) fault(TrapKind::InvalidTaskOperation, "no such parallel item");
#ifndef NEURA_WASM_RUNTIME
        std::unique_lock lock(parallel_->mutex);
#endif
        const auto found = std::ranges::find(parallel_->items, id, [](const auto& item) { return item->id; });
        if (found == parallel_->items.end()) fault(TrapKind::InvalidTaskOperation, "no such parallel item");
#ifndef NEURA_WASM_RUNTIME
        auto& item = **found;
        if (parallel_->workers.empty()) {
#endif
            // The reference executor: items run one after another, in order,
            // on this thread.
            for (auto& earlier : parallel_->items) {
                if (!earlier->done) {
                    earlier->started = true;
#ifndef NEURA_WASM_RUNTIME
                    std::erase(parallel_->unstarted, earlier.get());
#endif
                    run_item(image_, limits_, *earlier, shadow_ != nullptr);
                    earlier->done = true;
                }
                if (earlier->id == id) break;
            }
#ifndef NEURA_WASM_RUNTIME
        } else {
            parallel_->changed.wait(lock, [&] { return item.done; });
        }
#endif
        const auto finished = std::move(*found);
        parallel_->items.erase(found);
#ifndef NEURA_WASM_RUNTIME
        lock.unlock();
#endif
        // The item's heap is its own and is not in `live_cells_`, yet the
        // run's limit bounds it (its budget is the limit less what the run
        // held at its start). The run's peak covers it: with a limit of at
        // least this sum the item's budget is at least its own peak. Both
        // terms are fixed by the run before and by the item alone, so the
        // value does not depend on the workers.
        peak_cells_ = std::max(peak_cells_, finished->start_live_cells + finished->own_peak_cells);
        remove_live_cells(finished->charged_cells);
        // An item that used up the budget the run's limit clamped it to ended
        // the run, not the item: the run's own trap, as --max-steps gives
        // anywhere else.
        if (finished->trapped && finished->clamped && !finished->call_limit_trap &&
            finished->trap.kind == TrapKind::StepLimit) {
            if (frames_.remaining_steps() < limits_.max_steps - std::min(steps_, limits_.max_steps))
                call_limit_exceeded();
            fault(TrapKind::StepLimit, step_limit_detail());
        }
        if (finished->trapped && finished->clamped_cells && finished->trap.kind == TrapKind::HeapLimit) {
            fault(TrapKind::HeapLimit, "a parallel item passed the cells the run had left of its " +
                                           std::to_string(limits_.max_heap_cells) + "-cell limit");
        }
        if (finished->trapped) {
            auto trap = finished->trap;
            trap.detail += (trap.detail.empty() ? "" : " ") + std::string("(item ") +
                           std::to_string(finished->index) + " of a parallel map)";
            throw Fault{std::move(trap)};
        }
        if (finished->steps > limits_.max_steps - std::min(steps_, limits_.max_steps)) {
            fault(TrapKind::StepLimit, step_limit_detail());
        }
        charge_call_steps(finished->steps);
        steps_ += finished->steps;
        if (!types_.assignable(image_.functions[finished->function].result_type, slot_type)) {
            fault(TrapKind::InvalidTaskOperation, "a parallel item's result does not match its slot");
        }
        return import_value(finished->result, roots);
    }

    // Finishes every item `list` names, in order, into a new array.
    std::uint64_t finish_parallel_items(std::uint64_t list, std::uint32_t list_type, std::uint32_t array_type,
                                        const std::uint64_t* region_token) {
        const auto source = typed_entry(list, list_type);
        std::vector<std::uint64_t> ids(heap_.length(source));
        heap_.copy_out(source, ids.data(), ElementWidth::W8);
        const auto element = type(array_type).reference;
        const bool references = nvr::is_reference(type(element).kind);
        auto results = Heap::Builder::collection(EntryKind::Array, array_type, collection_width(array_type));
        results.reserve(ids.size());
        std::vector<std::uint64_t> roots{list};
        for (const auto id : ids) {
            const auto value = finish_parallel_item(id, element, roots);
            results.push(value);
            if (references) roots.push_back(value);
        }
        if (!region_token) return allocate(std::move(results), roots);
        auto& handles = region_handles(*region_token);
        if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
        add_stack_cells(ids.size() + 1, "region allocation of ");
        const auto handle = heap_.create(std::move(results));
        adopt(handles, handle);
        return handle;
    }

    void check_scheduler_exit(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments,
                              const std::vector<std::pair<std::uint32_t, std::uint64_t>>& assignments) {
        using Op = nvr::SchedulerOp;
        const auto& task = current_task();
        if ((exit.scheduler == Op::Spawn || exit.scheduler == Op::ScopeExit) &&
            (task.scopes.empty() || task.scopes.back().frame_depth != frames_.size())) {
            fault(TrapKind::InvalidTaskOperation, "no enclosing scope in the current function");
        }
        if (exit.scheduler == Op::Join || exit.scheduler == Op::IsFinished) {
            const auto& child = child_task(arguments.front());
            if (exit.scheduler == Op::Join) {
                const auto& function = image_.functions[frames_.back().function];
                const bool returns_void = type(child.result_type).kind == nvr::TypeKind::Void;
                if ((exit.result_slot == nvr::absent) != returns_void ||
                    (!returns_void && !types_.assignable(child.result_type, function.frame_types[exit.result_slot]))) {
                    fault(TrapKind::InvalidTaskOperation, "join result does not match the task");
                }
            }
        }
        // Operations that take heap cells check the limit, and so may
        // collect, before anything changes. Values this exit assigns are
        // roots during that collection.
        std::uint64_t cells = 0;
        std::vector<std::uint64_t> roots;
        switch (exit.scheduler) {
        case Op::ScopeEnter:
            if (limits_.host_scope_tracking && scheduler_->next_scope == UINT64_MAX)
                fault(TrapKind::TaskLimit, "exhausted host-tracked scope identities");
            cells = 1;
            break;
        case Op::Spawn:
            if (scheduler_->live >= limits_.max_tasks || scheduler_->next_id == std::numeric_limits<std::uint64_t>::max()) {
                if (auto* proof = limits_.prepared_spawn_evidence) ++proof->canonical_task_traps;
                fault(TrapKind::TaskLimit, "spawning another task");
            }
            if (limits_.max_frames == 0) fault(TrapKind::FrameLimit, "starting a task frame");
            check_transfer(exit.target, arguments);
            roots = argument_roots(exit.target, arguments);
            cells = task_record_cells + frame_cells(exit.target);
            break;
        case Op::ChannelOpen:
            if (heap_.kind(entry(arguments[0])) != EntryKind::Object || scheduler_object(arguments[0])) {
                fault(TrapKind::InvalidTaskOperation, "the object cannot be opened as a channel");
            }
            if (static_cast<std::int64_t>(arguments[1]) < 0) {
                fault(TrapKind::InvalidTaskOperation, "a channel capacity is not negative");
            }
            if (resident_channel_mode() && arguments[1] != 0)
                fault(TrapKind::InvalidTaskOperation, "resident channel admission: capacity must be zero");
            roots.push_back(arguments[0]);
            cells = channel_record_cells;
            break;
        case Op::TimerOpen:
            if (heap_.kind(entry(arguments[0])) != EntryKind::Object || scheduler_object(arguments[0])) {
                fault(TrapKind::InvalidTaskOperation, "the object cannot be opened as a timer");
            }
            roots.push_back(arguments[0]);
            cells = timer_record_cells;
            break;
        case Op::GuardOpen:
            if (heap_.kind(entry(arguments[0])) != EntryKind::Object || scheduler_object(arguments[0])) {
                fault(TrapKind::InvalidTaskOperation, "the object cannot be opened as a guard");
            }
            roots.push_back(arguments[0]);
            if (nvr::is_reference(type(exit.arguments[1].type).kind)) roots.push_back(arguments[1]);
            cells = guard_record_cells;
            break;
        case Op::RequestStart:
            // The request limit first, as a host exit checks it, then the
            // record's cells. A started request counts until it is taken or
            // dropped, whether or not its service overlaps.
            if (pending_request_count() >= limits_.max_pending_requests) {
                fault(TrapKind::RequestLimit, "starting another host request");
            }
            // While an answer over --max-held-answer-cells is unreleased, the
            // run is over that limit and starts no more requests.
            if (scheduler_->over_limit_records != 0) fault(TrapKind::HeapLimit, "starting a host request: " + held_answer_text());
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                if (nvr::is_reference(type(exit.arguments[i].type).kind)) roots.push_back(arguments[i]);
            }
            cells = started_request_cells;
            break;
        default:
            break;
        }
        if (cells != 0) {
            const auto& types = image_.functions[frames_.back().function].frame_types;
            for (const auto& [slot, value] : assignments) {
                if (nvr::is_reference(type(types[slot]).kind)) roots.push_back(value);
            }
            if (auto* proof = limits_.prepared_spawn_evidence; proof && exit.scheduler == Op::Spawn) {
                const auto before = collections_;
                try {
                    ensure_heap_cells(cells, "task allocation of ", roots);
                } catch (const Fault& failure) {
                    if (failure.trap.kind == TrapKind::HeapLimit) ++proof->canonical_heap_traps;
                    proof->canonical_capacity_collections += static_cast<unsigned>(collections_ - before);
                    throw;
                }
                proof->canonical_capacity_collections += static_cast<unsigned>(collections_ - before);
            } else ensure_heap_cells(cells, "task allocation of ", roots);
        }
    }

    // The class name of a policy word, from the image's names when it has
    // them: the word is the layout identifier plus 1.
    const std::vector<std::string>& layout_names() const {
        if (!policy_names_) {
            policy_names_.emplace();
            if (const auto names = nvr::decode_names(image_)) *policy_names_ = names->layouts;
        }
        return *policy_names_;
    }

    std::string policy_name(std::uint32_t policy) const {
        const auto layout = policy == 0 ? nvr::absent : policy - 1;
        const auto& names = layout_names();
        if (layout < names.size() && !names[layout].empty()) return names[layout];
        return policy == 0 ? std::string("no policy") : "layout " + std::to_string(layout);
    }

    [[noreturn]] void refuse_resident_spawn(const char* reason) {
        resident_spawn_authority_->abandon();
        throw std::invalid_argument(reason);
    }

    ResidentSpawnCut resident_spawn_cut() const {
#ifndef NEURA_WASM_RUNTIME
        if (resident_spawn_authority_ && scheduler_ && resident_scope_) {
            const auto& queue = scheduler_->runnable;
            const auto& tasks = scheduler_->tasks;
            const auto& parent = tasks.at(0);
            const auto& root = resident_scope_->tasks;
            const auto strict = std::ranges::any_of(root, [](const auto& ticket) {
                return ticket.task && !ticket.task->payload && ticket.wait.has_value();
            });
            const auto child = tasks.find(1);
            std::uint64_t parent_value = 0;
            bool initialized = false;
            if (parent.state == TaskState::Joining && !parent.continuation.suspended().empty() &&
                parent.join_slot != nvr::absent) {
                const auto& parked = parent.continuation.suspended();
                const auto depth = parked.size() - 1;
                initialized = parked.initialized(depth)[parent.join_slot];
                if (initialized) parent_value = parked.slots(depth)[parent.join_slot];
            }
            ResidentSpawnCut cut{scheduler_->next_id, scheduler_->live,
                parent.scopes.empty() ? 0 : parent.scopes.back().live_children,
                parent.state == TaskState::Joining ? parent.waiting_for : 0, frames_.size(),
                frames_.regions.size(), live_cells_, resident_scope_->stats.submitted, resident_scope_->stats.completed,
                resident_scope_->stats.woken,
                resident_scope_->current ? resident_scope_->current->task().payload : UINT64_MAX,
                strict, scheduler_->ticks, steps_, child == tasks.end() ? 0 : child->second.result,
                parent.state == TaskState::Joining ? parent.join_slot : nvr::absent, parent_value, resident_spawn_joined_, initialized,
                {UINT64_MAX, UINT64_MAX, UINT64_MAX}, {UINT64_MAX, UINT64_MAX, UINT64_MAX}, {}, {},
                frames_.empty() ? nvr::absent : frames_.header(frames_.size() - 1).block, 0, 0, 0, {}, {}, {}, {}};
            if (queue.size() > cut.queued.size() || tasks.size() > cut.tasks.size()) std::terminate();
            std::ranges::copy(queue, cut.queued.begin());
            std::size_t i = 0;
            for (const auto& [id, task] : tasks) {
                cut.tasks[i] = id;
                cut.results[i] = task.result;
                cut.continuations[i++] = task.state == TaskState::Running ? frames_.size() : task.continuation.suspended().size();
            }
            if (resident_spawn_authority_->close_cohort() && !scheduler_->channels.empty()) {
                const auto& channel = scheduler_->channels.begin()->second;
                cut.channel = channel.number;
                cut.receivers = channel.receivers.size();
                cut.channel_closed = channel.closed;
                if (cut.receivers > 2) std::terminate();
                i = 0;
                for (const auto& wait : channel.receivers) {
                    const auto& task = tasks.at(wait.task);
                    const auto& stack = task.continuation.suspended();
                    cut.receiver_tasks[i] = wait.task;
                    cut.receiver_ticks[i] = wait.generation;
                    cut.receiver_slots[i] = task.join_slot;
                    const auto depth = stack.size() - 1;
                    cut.receiver_values[i++] = stack.initialized(depth)[task.join_slot] ?
                        stack.slots(depth)[task.join_slot] : UINT64_MAX;
                }
            }
            return cut;
        }
#endif
        throw std::invalid_argument("no resident spawn replay cut");
    }

#ifndef NEURA_WASM_RUNTIME
    bool resident_spawn_i32(std::uint32_t id) const {
        return id != nvr::absent && type(id).kind == nvr::TypeKind::Signed && type(id).width == 32;
    }

    void replay_resident_spawn(const ReferenceTurn& turn, const nvr::Exit& exit,
                               std::span<const std::uint64_t> args, std::uint32_t block) {
        try {
            auto& scope = turn.task.scopes.back();
            auto frame = turn.frames.back();
            const auto id = scheduler_->next_id;
            if (turn.id != 0 || id == 0 || id > resident_spawn_authority_->children() || !scope.id ||
                scheduler_->scopes.at(scope.id).owner != 0 || cancelled(scope.id) ||
                exit.result_slot == nvr::absent || args.size() != 1 || !resident_spawn_i32(image_.functions[exit.target].result_type))
                refuse_resident_spawn("unsupported resident spawn candidate");
            const auto heap_access = require_resident_heap("reading the replay Spawn operand");
            const auto& arg = type(exit.arguments[0].type);
            if (arg.kind != nvr::TypeKind::Object) refuse_resident_spawn("resident spawn requires the scalar envelope");
            const auto box = heap_.find(args.front());
            auto layout = arg.reference;
            const bool cohort = resident_spawn_authority_->close_cohort();
            const auto field = cohort ? 1u : 0u;
            if (!box || heap_.kind(box) != EntryKind::Object || heap_.type(box) != layout || heap_.in_region(box) ||
                heap_.is_storage_handle(args.front()) || heap_.field_count(box) != field + 1 ||
                !heap_.initialized(box, field) || !image_.transferable_layouts ||
                !std::ranges::binary_search(*image_.transferable_layouts, layout) ||
                image_.layouts[layout].fields.size() != field + 1 ||
                !resident_spawn_i32(image_.layouts[layout].fields[field]) || heap_.field(box, field) > UINT32_MAX)
                refuse_resident_spawn("unverified resident spawn envelope or scalar");
            if (cohort) {
                // Bind the SDK receiver envelope to the one actual open channel;
                // neither its managed object number nor a worker ID enters the wire.
                const auto& receiver_type = type(image_.layouts[layout].fields[0]);
                if (receiver_type.kind != nvr::TypeKind::Object || !heap_.initialized(box, 0))
                    refuse_resident_spawn("unverified resident close receiver type");
                const auto wrapped = heap_.field(box, 0);
                const auto receiver = heap_.find(wrapped);
                if (!receiver || heap_.kind(receiver) != EntryKind::Object ||
                    heap_.type(receiver) != receiver_type.reference || heap_.in_region(receiver) ||
                    heap_.is_storage_handle(wrapped) || heap_.field_count(receiver) != 1 ||
                    image_.layouts[receiver_type.reference].fields.size() != 1 || !heap_.initialized(receiver, 0) ||
                    scheduler_->channels.size() != 1 ||
                    heap_.field(receiver, 0) != scheduler_->channels.begin()->first)
                    refuse_resident_spawn("resident close spawn did not carry the exact receiver");
            }
            for (unsigned depth = 0; (layout = image_.layouts[layout].parent) != nvr::absent; ++depth)
                if (depth == 8 || !image_.layouts[layout].fields.empty())
                    refuse_resident_spawn("unverified resident spawn envelope ancestry");

            // Canonical resource/transfer checks already ran. All further
            // allocating work is prepared off the actual scheduler queues.
            auto& s = *scheduler_;
            decltype(s.tasks) staging;
            initialize_spawn_child(staging.try_emplace(id).first->second, turn, exit, args, frame.function, block);
            auto queue = s.runnable;
            queue.push_back(id);
            auto children = scope.children;
            children.push_back(id);
            resident_spawn_authority_->prepare_spawn(scope.id, s.ticks, frame.function, block, exit.target,
                                                       static_cast<std::uint32_t>(heap_.field(box, field)), resident_spawn_cut());

            if (!resident_spawn_authority_->grant_native_issue())
                refuse_resident_spawn("resident native issue authorization refused");
            const auto accepted = resident_scope_->try_publish(id);
            if (!accepted) refuse_resident_spawn("resident native issue capacity refused");
            if (!s.tasks.insert(staging.extract(staging.begin())).inserted) std::terminate();
            ++s.next_id;
            ++scope.live_children;
            scope.children.swap(children);
            s.peak_live = std::max(s.peak_live, ++s.live);
            s.runnable.swap(queue);
            add_live_cells(task_record_cells + frame_cells(exit.target));
            write_result(frame, exit.result_slot, id);
            resident_spawn_authority_->publish_spawn(*accepted);
        } catch (...) {
            resident_spawn_authority_->abandon();
            throw;
        }
    }

    void prepare_resident_return(std::span<const std::uint64_t> args, std::uint32_t function) {
        try {
            const auto& child = current_task();
            const auto& parent = scheduler_->tasks.at(0);
            const auto id = scheduler_->current;
            const auto& root_ticket = resident_scope_->find(0);
            const bool joining = parent.state == TaskState::Joining;
            const bool waiting = joining && root_ticket.wait && parent.waiting_for &&
                                 parent.join_slot != nvr::absent &&
                                 !parent.continuation.suspended().empty();
            const bool runnable = parent.state == TaskState::Runnable && !root_ticket.wait &&
                                  std::ranges::count(scheduler_->runnable, std::uint64_t{0}) == 1;
            if (!id || id > resident_spawn_authority_->children() || child.parent || child.unjoinable ||
                child.state != TaskState::Running || (!waiting && !runnable) ||
                child.parent_scope >= parent.scopes.size() ||
                parent.scopes[child.parent_scope].id != child.context ||
                !parent.scopes[child.parent_scope].live_children ||
                std::ranges::count(parent.scopes[child.parent_scope].children, id) != 1 ||
                !frames_.regions.empty() || !frames_.hooks.empty() || args.size() != 1 ||
                !resident_spawn_i32(child.result_type) || !resident_spawn_i32(image_.functions[function].result_type) ||
                args.front() > UINT32_MAX || (!resident_spawn_authority_->close_cohort() &&
                 (resident_scope_->width != 1 || resident_scope_->current_worker != 0)) ||
                resident_scope_->stats.rooted_worker_blocks != resident_scope_->stats.returned_frame_packets)
                refuse_resident_spawn("unsupported resident terminal authority");

            const auto heap_access = require_resident_heap("preparing the replay child terminal");
            // A sibling ending while the root waits for a different child
            // must not wake the root or disturb its original exact wait.
            std::unique_ptr<std::deque<std::uint64_t>> queue;
            if (waiting && parent.waiting_for == id) {
                queue = std::make_unique<std::deque<std::uint64_t>>(scheduler_->runnable);
                queue->push_back(0);
            }
            resident_spawn_authority_->prepare_return(id, scheduler_->ticks, static_cast<std::uint32_t>(args.front()),
                resident_scope_->coordinator, resident_scope_->current_worker, resident_scope_->live(id),
                resident_scope_->find(id).previous, resident_spawn_cut());
            resident_spawn_wake_queue_ = std::move(queue);
        } catch (...) {
            resident_spawn_authority_->abandon();
            throw;
        }
    }
    bool prepare_resident_close_exit(const nvr::Exit& exit, std::span<const std::uint64_t> args) {
        using S = nvr::SchedulerOp;
        using K = ResidentCloseEvent::Kind;
        if (exit.scheduler == S::ScopeEnter || exit.scheduler == S::ScopeExit ||
            exit.scheduler == S::Spawn || exit.scheduler == S::Join) return false;
        const auto turn = reference_turn();
        const auto tick = scheduler_->ticks;
        const auto heap_access = require_resident_heap("preparing a resident close commitment");
        std::array<ResidentCloseEvent, 3> batch{};
        std::optional<std::deque<Waiter>> parked;
        std::optional<std::deque<std::uint64_t>> ready;
        std::size_t count = 1;
        if (exit.scheduler == S::ChannelOpen && !turn.id && args.size() == 2 && !args[1] &&
            scheduler_->channels.empty() && resident_spawn_i32(exit.target)) {
            batch[0] = {K::Open, 0, tick, scheduler_->next_channel, 0, 0, 0};
        } else if ((exit.scheduler == S::ChannelReceive || exit.scheduler == S::ChannelClose) && args.size() == 1) {
            auto& gate = channel(args[0]);
            if (gate.closed || gate.capacity || !gate.senders.empty() || !gate.buffer.empty() ||
                !resident_spawn_i32(gate.type) || scheduler_->channels.size() != 1)
                refuse_resident_spawn("resident close gate is not the registered unbuffered i32 channel");
            if (exit.scheduler == S::ChannelReceive && turn.id && !cancelled(turn.task.context) &&
                turn.task.context && gate.receivers.size() < 2 && exit.result_slot != nvr::absent) {
                batch[0] = {K::Park, turn.id, tick, gate.number, turn.id, tick, turn.task.context};
                parked.emplace(gate.receivers);
                parked->push_back({turn.id, nvr::absent, tick});
            } else if (exit.scheduler == S::ChannelClose && !turn.id && gate.receivers.size() == 2) {
                batch[0] = {K::Close, 0, tick, gate.number, 0, 0, gate.receivers.size()};
                ready.emplace(scheduler_->runnable);
                for (const auto& wait : gate.receivers) {
                    check_resident_channel_wait(wait, args[0], TaskState::Receiving);
                    const auto& child = scheduler_->tasks.at(wait.task);
                    auto& ticket = resident_scope_->find(wait.task);
                    if (cancelled(child.context) || !ticket.wait || !ticket.channel_wait ||
                        ticket.wait->task().payload != wait.task ||
                        !resident_scope_->coordinator.can_notify_parked_claim(*ticket.wait) ||
                        std::ranges::find(*ready, wait.task) != ready->end())
                        refuse_resident_spawn("resident close lost an exact FIFO wake capability");
                    batch[count++] = {K::Wake, 0, tick, gate.number, wait.task, wait.generation, child.context};
                    ready->push_back(wait.task);
                }
            } else refuse_resident_spawn("unsupported resident close gate action");
        } else refuse_resident_spawn("unrepresented resident close gate operation");
        // Authorize the entire suffix before assigning slots or advancing PC.
        resident_spawn_authority_->prepare_channel(std::span(batch).first(count), resident_spawn_cut());
        resident_close_park_ = std::move(parked);
        resident_close_ready_ = std::move(ready);
        return true;
    }
#endif

    void initialize_spawn_child(Task& child, const ReferenceTurn& turn, const nvr::Exit& exit,
                                std::span<const std::uint64_t> arguments,
                                std::uint32_t function, std::uint32_t block) {
        child.parent = turn.id;
        child.parent_scope = turn.task.scopes.size() - 1;
        child.context = turn.task.scopes.back().id;
        child.spawn_function = function;
        child.spawn_block = block;
        child.result_type = image_.functions[exit.target].result_type;
        make_frame(child.continuation.suspended(), exit.target, arguments, nvr::absent, 0);
        child.state = TaskState::Runnable;
        child.since_tick = scheduler_->ticks;
        child.unjoinable = exit.result_slot == nvr::absent;
    }

#ifndef NEURA_WASM_RUNTIME
    struct PreparedChildStamp {
        std::uint64_t child = 0, parent = 0, scope = 0, tick = 0;
    };
    // Keys are monotonically issued task IDs, never recycled. Replacing
    // one bounded stamp can deny the old proof, never authorize another.
    using PreparedChildStamps = std::array<PreparedChildStamp, 32>;

    bool prepared_child_committed(std::uint64_t child, std::uint64_t parent, std::uint64_t scope) const noexcept {
        if (!child || !prepared_child_stamps_) return false;
        const auto& stamp = (*prepared_child_stamps_)[child % prepared_child_stamps_->size()];
        return stamp.child == child && stamp.parent == parent && stamp.scope == scope &&
            stamp.tick <= scheduler_->ticks;
    }

    bool exact_empty_spawn_envelope(std::uint32_t type_id, std::uint64_t handle) const {
        const auto& declared = type(type_id);
        if (!handle || declared.kind != nvr::TypeKind::Object) return false;
        const auto layout = declared.reference;
        if (!std::ranges::binary_search(*image_.transferable_layouts, layout)) return false;
        // The compiler's invocation layout can derive from a fieldless
        // function base. Reject a field on *any* ancestor and do not walk
        // unbounded ancestry. Nothing from the envelope is read by staging.
        auto cursor = layout;
        for (unsigned depth = 0; cursor != nvr::absent; ++depth) {
            if (depth == 8 || cursor >= image_.layouts.size()) return false;
            const auto& shape = image_.layouts[cursor];
            if (!shape.fields.empty()) return false;
            cursor = shape.parent;
        }
        const auto ref = heap_.find(handle);
        return ref && heap_.kind(ref) == EntryKind::Object && heap_.type(ref) == layout &&
            !heap_.in_region(ref) && !heap_.is_storage_handle(handle) && heap_.field_count(ref) == 0;
    }

    // Within the original Spawn operation, after all canonical checks and
    // before any child exists. A source Spawn passes one compiler-created
    // function envelope; admit only an exact fieldless object as an
    // authority bound argument. No reference enters staging storage. The
    // ordinary scalar NVR path can prepare its actual words directly.
    // There is never a foreign callback, collector, or second worker here.
    std::optional<std::uint64_t> try_prepared_spawn(const ReferenceTurn& turn, const nvr::Exit& exit,
                                                     std::span<const std::uint64_t> arguments,
                                                     std::uint32_t function, std::uint32_t block,
                                                     PreparedSpawnEvidence& proof) {
        constexpr std::size_t max_parameters = 8, max_frame_slots = 64, max_queue = 32;
        const auto& target = image_.functions[exit.target];
        const auto word = [&](std::uint32_t id) {
            const auto& scalar = type(id);
            return scalar.kind == nvr::TypeKind::Bool ||
                ((scalar.kind == nvr::TypeKind::Signed || scalar.kind == nvr::TypeKind::Unsigned) &&
                 scalar.width <= 64);
        };
        if (arguments.size() != target.parameter_count || !target.more_results.empty() ||
            !word(target.result_type)) {
            ++proof.scalar_refusals;
            return std::nullopt;
        }
        const auto envelope_handle = arguments.size() == 1 && exit.arguments[0].type == target.frame_types[0] &&
            exact_empty_spawn_envelope(target.frame_types[0], arguments[0]) ? arguments[0] : 0;
        const bool envelope = envelope_handle != 0;
        for (std::size_t i = 0; i < arguments.size(); ++i)
            if (!envelope && (!word(target.frame_types[i]) || exit.arguments[i].type != target.frame_types[i])) {
                ++proof.scalar_refusals;
                return std::nullopt;
            }
        auto& schedule = *scheduler_;
        auto& scope = turn.task.scopes.back();
        if (arguments.size() > max_parameters || target.frame_types.size() > max_frame_slots ||
            schedule.runnable.size() >= max_queue || scope.children.size() >= max_queue ||
            schedule.tasks.size() >= max_queue || proof.prepared >= 1024) {
            ++proof.size_refusals;
            return std::nullopt;
        }
        const auto cells = task_record_cells + frame_cells(exit.target);
        const auto id = schedule.next_id, tick = schedule.ticks, scope_id = scope.id;
        const auto live = schedule.live, peak = schedule.peak_live, heap_cells = live_cells_;
        const auto live_children = scope.live_children;
        const auto child_count = scope.children.size(), queue_count = schedule.runnable.size();
        const auto step = steps_, collection = collections_;
        const bool joinable = exit.result_slot != nvr::absent;
        struct Prepared {
            decltype(schedule.tasks)::node_type node;
            std::deque<std::uint64_t> queue;
            std::vector<std::uint64_t> children;
        };
        std::optional<Prepared> stage;
        try {
            if (proof.compose_join_reissue && !prepared_child_stamps_)
                prepared_child_stamps_ = std::make_unique<PreparedChildStamps>();
            decltype(schedule.tasks) staging;
            auto& child = staging.try_emplace(id).first->second;
            initialize_spawn_child(child, turn, exit, envelope ? std::span<const std::uint64_t>{} : arguments,
                                   function, block);
            stage.emplace(Prepared{staging.extract(staging.begin()), schedule.runnable,
                                   joinable ? scope.children : std::vector<std::uint64_t>{}});
            stage->queue.push_back(id);
            if (joinable) stage->children.push_back(id);
        } catch (const std::bad_alloc&) {
            ++proof.preparation_refusals;
            return std::nullopt;
        }
        ++proof.prepared;
        const auto authority_matches = [&] {
            return !stage->node.empty() && stage->node.key() == id &&
                schedule.next_id == id && schedule.ticks == tick && schedule.current == turn.id &&
                !schedule.deciding && &current_task() == &turn.task && turn.task.state == TaskState::Running &&
                turn.frames.back().function == function && turn.frames.back().block == exit.resume &&
                scope.id == scope_id && scope.frame_depth == turn.frames.size();
        };
        const auto unchanged = [&] {
            return schedule.live == live && schedule.peak_live == peak && live_cells_ == heap_cells &&
                scope.live_children == live_children && step == steps_ && collection == collections_ &&
                child_count == scope.children.size() && queue_count == schedule.runnable.size() &&
                !schedule.tasks.contains(id) &&
                std::equal(schedule.runnable.begin(), schedule.runnable.end(), stage->queue.begin()) &&
                (!joinable || std::equal(scope.children.begin(), scope.children.end(), stage->children.begin()));
        };
        if (!authority_matches() || !unchanged()) std::terminate();
        if (proof.reject_first_after_preparation && !proof.preparation_refusals &&
            proof.committed >= proof.reject_after_prepared_commits &&
            (!proof.compose_join_reissue || joinable)) {
            ++proof.preparation_refusals;
            proof.injected_rejected_child = id;
            return std::nullopt;
        }
        auto entry_frame = stage->node.mapped().continuation.suspended().back();
        if (envelope && (entry_frame.initialized[0] || entry_frame.slots[0] ||
                         arguments[0] != envelope_handle ||
                         !exact_empty_spawn_envelope(target.frame_types[0], envelope_handle)))
            std::terminate();
        const auto commit = [&]() noexcept {
            if (proof.allocation_fence) proof.allocation_fence->store(true, std::memory_order_release);
            // Only the authoritative publisher binds the real fieldless
            // argument. No collector/callback/worker sees this in transit.
            if (envelope) write_result(entry_frame, 0, envelope_handle);
            // Same-allocator node insert and container swaps do not grow
            // storage. No fallback is legal after the grant.
            const auto inserted = schedule.tasks.insert(std::move(stage->node));
            if (!inserted.inserted) std::terminate();
            ++schedule.next_id;
            ++scope.live_children;
            if (joinable) scope.children.swap(stage->children);
            schedule.peak_live = std::max(schedule.peak_live, ++schedule.live);
            schedule.runnable.swap(stage->queue);
            add_live_cells(cells);
            if (proof.compose_join_reissue && joinable) {
                auto& stamp = (*prepared_child_stamps_)[id % prepared_child_stamps_->size()];
                stamp = {id, turn.id, scope_id, tick};
                ++proof.composed_child_receipts;
            }
            if (proof.allocation_fence) proof.allocation_fence->store(false, std::memory_order_release);
        };
        commit();
        if (authority_matches() || schedule.runnable.back() != id ||
            scope.children.size() != child_count + static_cast<unsigned>(joinable) ||
            (joinable && scope.children.back() != id) || live_cells_ != heap_cells + cells)
            std::terminate();
        ++proof.spent_refusals;
        ++proof.committed;
        if (envelope) ++proof.fieldless_authority_bindings;
        if (!joinable) ++proof.unjoinable_commits;
        return id;
    }
#endif

    void scheduler_exit(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments) {
        if (!nvr::is_request_operation(exit.scheduler)) {
            scheduler_exit(reference_turn(), exit, arguments);
            return;
        }
        // Host request operations still use their existing authority path,
        // without another lookup of the active scheduler task.
        if (!frames_.hooks.empty()) fault(TrapKind::InvalidHook, "a scheduler operation with a class hook event open");
        request_exit(exit, arguments);
    }

    void scheduler_exit(const ReferenceTurn& turn, const nvr::Exit& exit,
                        const std::vector<std::uint64_t>& arguments) {
        // A class hook event of an image before NVR 1.16 never spans a
        // suspension.
        if (!turn.frames.hooks.empty()) fault(TrapKind::InvalidHook, "a scheduler operation with a class hook event open");
        using Op = nvr::SchedulerOp;
        using Outcome = nvr::SchedulerOutcome;
        const auto self = turn.id;
        auto& task = turn.task;
        auto frame = turn.frames.back();
        const auto block = frame.block;
        frame.block = exit.resume;
        const auto outcome = [&](Outcome value) {
            write_result(frame, exit.result_slot, static_cast<std::uint64_t>(value));
        };
        // Parks the task on an object's queue, unless its context is
        // already cancelled: then the operation reports that instead.
        const auto wait_on = [&](TaskState state, std::deque<Waiter>& queue) {
            if (auto* stream = limits_.observable_stream) {
                if (state != TaskState::Receiving || !self || !task.context || cancelled(task.context) ||
                    observable_wait_generation_ == std::numeric_limits<std::uint64_t>::max())
                    unsupported_observable("unrepresented observable wait registration");
                const auto generation = observable_wait_generation_ + 1;
                const auto& source = channel(arguments.front());
                if (observable_waits_->size() >= 8192 || observable_waits_->contains(self) ||
                    std::ranges::any_of(queue, [&](const Waiter& waiter) { return waiter.task == self; }))
                    unsupported_observable("observable VM wait capacity or registration invalid");
                ObservableTransaction evidence(stream, {ObservableEvent::Kind::ReceiveWait, self, scheduler_->ticks,
                                                         source.number, self, generation, task.context});
                observable_waits_->emplace(self, generation);
                queue.push_back({self, nvr::absent, generation});
                task.waiting_for = arguments.front();
                task.join_slot = exit.result_slot;
                park(turn, state);
                observable_wait_generation_ = generation;
                evidence.publish();
                return;
            }
            if (cancelled(task.context)) {
                if (state == TaskState::Sending || state == TaskState::Receiving)
                    require_no_channel_observer("unrepresented immediate channel cancellation");
                outcome(Outcome::Cancelled);
                return;
            }
            task.waiting_for = arguments.front();
            task.join_slot = exit.result_slot;
            const auto generation = resident_channel_mode() ? scheduler_->ticks : 0;
            if (resident_close_park_) {
                if (state != TaskState::Receiving) std::terminate();
                queue.swap(*resident_close_park_);
                resident_close_park_.reset();
            } else queue.push_back({self, nvr::absent, generation});
            park(turn, state);
        };
        switch (exit.scheduler) {
        case Op::ScopeEnter: {
            if (scoped_app_escrow_ && !arguments.empty())
                fault(TrapKind::InvalidTaskOperation, "scope ceiling is incompatible with scoped App request escrow");
            const auto id = scheduler_->next_scope++;
            scheduler_->scopes.emplace(id, ScopeRecord{self, task.context});
            if (!arguments.empty()) {
                // An absolute ceiling, at most the current limit: a nested
                // scope or the run's limit is never raised by a budget.
                const auto remaining = limits_.max_steps - std::min(steps_, limits_.max_steps);
                const auto limit = steps_ + std::min(remaining, arguments.front());
                scheduler_->budgets.emplace(id, Scheduler::Budget{limit, arguments.front()});
                refresh_step_limit();
            }
            task.scopes.push_back({id, frames_.size(), 0, {}});
            add_live_cells(1);
            write_result(frame, exit.result_slot, id);
            break;
        }
        case Op::ScopeExit:
            if (task.scopes.back().live_children == 0) close_scope(task);
            else park(TaskState::LeavingScope);
            break;
        case Op::Spawn: {
#ifndef NEURA_WASM_RUNTIME
            if (resident_spawn_authority_) {
                replay_resident_spawn(turn, exit, arguments, block);
                break;
            }
#endif
            std::optional<std::uint64_t> prepared;
#ifndef NEURA_WASM_RUNTIME
            if (auto* proof = limits_.prepared_spawn_evidence) [[unlikely]]
                prepared = try_prepared_spawn(turn, exit, arguments, frame.function, block, *proof);
#endif
            std::uint64_t id;
            if (prepared) {
                id = *prepared;
            } else {
                id = scheduler_->next_id++;
                auto& child = scheduler_->tasks.try_emplace(id).first->second;
                initialize_spawn_child(child, turn, exit, arguments, frame.function, block);
                ++task.scopes.back().live_children;
                if (!child.unjoinable) task.scopes.back().children.push_back(id);
                scheduler_->peak_live = std::max(scheduler_->peak_live, ++scheduler_->live);
                scheduler_->runnable.push_back(id);
                add_live_cells(task_record_cells + frame_cells(exit.target));
            }
#ifndef NEURA_WASM_RUNTIME
            if (resident_scope_) resident_scope_->publish(id);
#endif
            write_result(frame, exit.result_slot, id);
            emit(TaskEvent::Kind::Spawn, self, id, [] { return std::string(); },
                 limits_.observer ? task_location(frame.function, block) : std::string());
            break;
        }
        case Op::Join: {
            const auto& child = child_task(arguments.front());
#ifndef NEURA_WASM_RUNTIME
            if (resident_spawn_authority_) [[unlikely]] {
                const auto id = arguments.front();
                if (self || !id || id > resident_spawn_authority_->children() ||
                    (resident_spawn_joined_ & (std::uint32_t{1} << id)))
                    refuse_resident_spawn("resident replay requires one ordinary Join per sibling");
                resident_spawn_joined_ |= std::uint32_t{1} << id;
            }
#endif
            if (child.state == TaskState::Finished) {
                write_result(frame, exit.result_slot, child.result);
                if (limits_.join_commit_observer)
                    observe_join(JoinCommit::Kind::Immediate, self, arguments.front(), child.context, child.result_type,
                                 child.result);
            } else {
                task.plain_join_wait().register_child(arguments.front(), exit.result_slot);
                park(TaskState::Joining);
            }
            break;
        }
        case Op::IsFinished:
            write_result(frame, exit.result_slot, child_task(arguments.front()).state == TaskState::Finished);
            break;
        case Op::ScopeCancel:
            owned_scope(arguments[0]);
            cancel_scope(arguments[0]);
            break;
        case Op::ScopeIsCancelled:
            write_result(frame, exit.result_slot, owned_scope(arguments[0]).cancelled);
            break;
        case Op::ScopeSetDeadline: {
            auto& scope = owned_scope(arguments[0]);
            const auto deadline = static_cast<std::int64_t>(arguments[1]);
            if (auto* stream = limits_.observable_stream) {
                if (!stream->allows_scope_deadline() || observable_deadline_ || !scheduler_->deadlines.empty() ||
                    deadline < 0 || deadline == nvr::no_deadline || scope.cancelled || scope.deadline_passed ||
                    scope.deadline != nvr::no_deadline || observable_deadline_generation_ == UINT64_MAX)
                    unsupported_observable("unrepresented observable scope deadline arm");
                const auto gen = observable_deadline_generation_ + 1;
                ObservableTransaction reservation(stream, {ObservableEvent::Kind::ScopeDeadlineArm, self,
                    scheduler_->ticks, arguments[0], UINT64_MAX, gen, static_cast<std::uint64_t>(deadline)});
                scheduler_->deadlines.emplace(deadline, Deadline{true, arguments[0]});
                scope.deadline = deadline;
                observable_deadline_ = ObservableDeadline{arguments[0], gen, deadline};
                observable_deadline_generation_ = gen;
                reservation.publish();
                break;
            }
            // A later call replaces the scope's own deadline. What its tasks
            // observe is still the earlier of it and the inherited one.
            if (scope.deadline != nvr::no_deadline && !scope.deadline_passed) disarm(scope.deadline, true, arguments[0]);
            scope.deadline = deadline;
            if (deadline != nvr::no_deadline && !scope.cancelled) {
                scope.deadline_passed = false;
                scheduler_->deadlines.emplace(deadline, Deadline{true, arguments[0]});
            }
            break;
        }
        case Op::ScopeDeadline: {
            const auto& scope = owned_scope(arguments[0]);
            const auto earliest = std::min(scope.deadline, deadline_of(scope.parent));
            write_result(frame, exit.result_slot, static_cast<std::uint64_t>(earliest));
            break;
        }
        case Op::TaskCancelled:
            write_result(frame, exit.result_slot, cancelled(task.context));
            break;
        case Op::TaskDeadline:
            write_result(frame, exit.result_slot, static_cast<std::uint64_t>(deadline_of(task.context)));
            break;
        case Op::Take: {
            const auto& types = image_.functions[frame.function].frame_types;
            if (!task.stashed || !types_.assignable(task.stash_type, types[exit.result_slot])) {
                fault(TrapKind::InvalidTaskOperation, "no received value of the slot's type to take");
            }
            write_result(frame, exit.result_slot, task.stash);
            task.stashed = false;
            break;
        }
        case Op::ChannelOpen: {
            if (limits_.observable_stream &&
                (arguments[1] != 0 || type(exit.target).kind != nvr::TypeKind::Signed || type(exit.target).width != 32))
                unsupported_observable("observable profile requires signed i32 unbuffered channels");
            auto& opened = scheduler_->channels[arguments[0]];
            opened.number = scheduler_->next_channel++;
            opened.type = exit.target;
            opened.capacity = arguments[1];
            add_live_cells(channel_record_cells);
            break;
        }
        case Op::ChannelSend:
        case Op::ChannelTrySend: {
            auto& target = channel(arguments[0]);
            if (!types_.assignable(exit.arguments[1].type, target.type)) {
                fault(TrapKind::InvalidTaskOperation, "the value does not have the channel's element type");
            }
            check_sent(arguments[1], exit.arguments[1].type);
            switch (try_send(turn, arguments[0], target, arguments[1])) {
            case Attempt::Done: outcome(Outcome::Done); break;
            case Attempt::Closed: outcome(Outcome::Closed); break;
            case Attempt::Blocked:
                if (exit.scheduler == Op::ChannelTrySend) {
                    require_no_channel_observer("unrepresented full try_send outcome");
                    outcome(Outcome::Full);
                } else {
                    task.wait_value = arguments[1];
                    task.wait_value_type = exit.arguments[1].type;
                    wait_on(TaskState::Sending, target.senders);
                }
                break;
            }
            break;
        }
        case Op::ChannelReceive:
        case Op::ChannelTryReceive: {
            auto& source = channel(arguments[0]);
            switch (try_receive(turn, arguments[0], source)) {
            case Attempt::Done: outcome(Outcome::Done); break;
            case Attempt::Closed: outcome(Outcome::Closed); break;
            case Attempt::Blocked:
                if (exit.scheduler == Op::ChannelTryReceive) {
                    require_no_channel_observer("unrepresented empty try_receive outcome");
                    outcome(Outcome::Empty);
                } else wait_on(TaskState::Receiving, source.receivers);
                break;
            }
            break;
        }
        case Op::ChannelClose:
            require_no_channel_observer("unrepresented channel close transaction");
            close_channel(turn, arguments[0], channel(arguments[0]));
            break;
        case Op::TimerOpen: {
            auto& opened = scheduler_->timers[arguments[0]];
            opened.number = scheduler_->next_timer++;
            opened.deadline = static_cast<std::int64_t>(arguments[1]);
            add_live_cells(timer_record_cells);
            break;
        }
        case Op::TimerWait: {
            auto& target = timer(arguments[0]);
            if (target.fired) {
                outcome(Outcome::Done);
            } else {
                wait_on(TaskState::TimerWait, target.waiters);
                if (task.state == TaskState::TimerWait) arm_timer(arguments[0], target);
            }
            break;
        }
        case Op::GuardOpen: {
            auto& opened = scheduler_->guards[arguments[0]];
            opened.number = scheduler_->next_guard++;
            opened.value = arguments[1];
            opened.type = exit.arguments[1].type;
            add_live_cells(guard_record_cells);
            break;
        }
        case Op::GuardEnter: {
            auto& target = guard(arguments[0]);
            const auto& types = image_.functions[frame.function].frame_types;
            if (!types_.assignable(target.type, types[exit.result_slot])) {
                fault(TrapKind::InvalidTaskOperation, "the guarded value does not match its slot");
            }
            if (!target.held) {
                target.held = true;
                target.holder = self;
                write_result(frame, exit.result_slot, target.value);
            } else if (target.holder == self) {
                fault(TrapKind::Program, "invalid state: guard already held",
                      static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure));
            } else {
                // Not cancellable: `with` has no outcome for it. The task
                // waits its turn, first come, first served.
                task.waiting_for = arguments[0];
                task.join_slot = exit.result_slot;
                target.waiters.push_back({self, nvr::absent});
                park(TaskState::GuardWait);
            }
            break;
        }
        case Op::GuardExit: {
            auto& target = guard(arguments[0]);
            if (!target.held || target.holder != self) {
                fault(TrapKind::InvalidTaskOperation, "the task does not hold the guard");
            }
            if (target.waiters.empty()) {
                target.held = false;
            } else {
                const auto next = target.waiters.front();
                target.waiters.pop_front();
                target.holder = next.task;
                auto& waiting = scheduler_->tasks.at(next.task);
                write_result(waiting.continuation.suspended().back(), waiting.join_slot, target.value);
                make_runnable(next.task, waiting);
            }
            break;
        }
        case Op::ParallelStart:
            write_result(frame, exit.result_slot, start_parallel_item(exit, arguments));
            break;
        case Op::ParallelFinish: {
            const auto slot_type = image_.functions[frame.function].frame_types[exit.result_slot];
            // The region token, or null. A pointer, not a std::optional:
            // GCC 14 warns -Wmaybe-uninitialized on the optional's storage
            // here once machine.cpp's inlining changes.
            const std::uint64_t token_value = arguments.size() == 2 ? arguments[1] : 0;
            const std::uint64_t* token = arguments.size() == 2 ? &token_value : nullptr;
            const auto value = finish_parallel_items(arguments[0], exit.arguments[0].type, slot_type, token);
            write_result(frames_.back(), exit.result_slot, value);
            break;
        }
        case Op::Select: {
            auto* const select_observer = limits_.channel_commit_observer;
            if (select_observer && !select_observer->allows_immediate_select() &&
                !select_observer->allows_parked_select()) {
                require_no_channel_observer("unrepresented select transaction");
            }
            if (task.selects == std::numeric_limits<std::uint64_t>::max())
                fault(TrapKind::StepLimit, "select registration generations exhausted");
            auto arms = select_arms(exit, arguments);
            const auto count = arms.size();
            task.join_slot = exit.result_slot;
            // Validate every arm before any of them can commit.
            for (const auto& arm : arms) {
                switch (arm.kind) {
                case nvr::SelectArm::Receive:
                    channel(arm.handle);
                    break;
                case nvr::SelectArm::Send:
                    if (!types_.assignable(arm.value_type, channel(arm.handle).type)) {
                        fault(TrapKind::InvalidTaskOperation, "the value does not have the channel's element type");
                    }
                    check_sent(arm.value, arm.value_type);
                    break;
                case nvr::SelectArm::Join:
                    child_task(arm.handle);
                    break;
                case nvr::SelectArm::Timer:
                    timer(arm.handle);
                    break;
                case nvr::SelectArm::Request:
                    if (arm.handle != 0) owned_request(arm.handle);
                    break;
                }
            }
            // Validate the restricted diagnostic profile before dequeuing
            // anything. Cancellation and timers retain their default path
            // when this observer is absent; this profile won't approximate them.
            if (select_observer) {
                if (arms.size() != 2 || (exit.target & 1U) != 0 ||
                    arms[0].kind != nvr::SelectArm::Receive || arms[1].kind != nvr::SelectArm::Receive ||
                    arms[0].handle == arms[1].handle || cancelled(task.context)) {
                    require_no_channel_observer("unrepresented select arm combination");
                }
                const bool will_park = channel(arms[0].handle).buffer.empty();
                if ((will_park && !select_observer->allows_parked_select()) ||
                    (!will_park && !select_observer->allows_immediate_select())) {
                    require_no_channel_observer("unrepresented select readiness class");
                }
                for (const auto& arm : arms) {
                    const auto& source = channel(arm.handle);
                    const auto& element = type(source.type);
                    if (source.closed || source.buffer.empty() != will_park || !source.senders.empty() ||
                        (will_park && !source.receivers.empty()) ||
                        element.kind != nvr::TypeKind::Signed || element.width != 32) {
                        require_no_channel_observer("unrepresented select readiness or payload");
                    }
                }
            }
            // The first ready arm in rotation order commits.
            std::optional<std::pair<std::size_t, Outcome>> committed;
            for (std::size_t offset = 0; offset < count && !committed; ++offset) {
                const auto index = (task.selects + offset) % count;
                const auto& arm = arms[index];
                Attempt attempt = Attempt::Blocked;
                switch (arm.kind) {
                case nvr::SelectArm::Receive:
                    attempt = try_receive(turn, arm.handle, channel(arm.handle));
                    break;
                case nvr::SelectArm::Send:
                    attempt = try_send(turn, arm.handle, channel(arm.handle), arm.value);
                    break;
                case nvr::SelectArm::Join: {
                    const auto& child = child_task(arm.handle);
                    if (child.state == TaskState::Finished) {
                        if (type(child.result_type).kind != nvr::TypeKind::Void) stash(task, child.result, child.result_type);
                        attempt = Attempt::Done;
                    }
                    break;
                }
                case nvr::SelectArm::Timer:
                    if (timer(arm.handle).fired) attempt = Attempt::Done;
                    break;
                case nvr::SelectArm::Request: {
                    // Handle 0 is a request already taken: always ready. A
                    // delivered answer that is not valid traps here, at the select.
                    if (arm.handle == 0) {
                        attempt = Attempt::Done;
                        break;
                    }
                    const auto& record = scheduler_->started.at(arm.handle - 1);
                    if (!record.delivered) break;
                    if (!record.problem.empty() || record.over_limit) {
                        frame.block = block;
                        observe(record);
                    }
                    attempt = Attempt::Done;
                    break;
                }
                }
                if (attempt != Attempt::Blocked) {
                    committed = {index, attempt == Attempt::Done ? Outcome::Done : Outcome::Closed};
                }
            }
            if (!committed && (exit.target & 1U) != 0) {
                // Nothing was ready and the select has a default arm, whose
                // index follows the listed ones. Its timer arms are armed as
                // parking would arm them, once each (arm_timer does nothing
                // for an armed or fired timer): the deadline is then
                // outstanding, a later poll can read the clock, and the arm
                // becomes ready in a select that keeps taking `_`.
                committed = {count, Outcome::Done};
                for (const auto& arm : arms) {
                    if (arm.kind != nvr::SelectArm::Timer) continue;
                    auto& target = timer(arm.handle);
                    if (target.armed || target.fired) continue;
                    arm_timer(arm.handle, target);
                    if (task.armed_timers.size() >= std::max<std::size_t>(16, 2 * task.armed_timers_pruned)) {
                        std::erase_if(task.armed_timers, [&](const auto& entry) {
                            const auto found = scheduler_->timers.find(entry.first);
                            return found == scheduler_->timers.end() || found->second.number != entry.second ||
                                   !found->second.armed;
                        });
                        task.armed_timers_pruned = task.armed_timers.size();
                    }
                    task.armed_timers.emplace_back(arm.handle, target.number);
                }
            }
            if (!committed && cancelled(task.context)) {
                for (std::size_t offset = 0; offset < count && !committed; ++offset) {
                    const auto index = (task.selects + offset) % count;
                    const auto kind = arms[index].kind;
                    if (kind != nvr::SelectArm::Join && kind != nvr::SelectArm::Request) {
                        committed = {index, Outcome::Cancelled};
                    }
                }
            }
            if (committed) {
                const auto winner = static_cast<std::uint32_t>(committed->first);
                commit_select(self, task, winner, committed->second);
                if (select_observer) {
                    if (winner > 1 || committed->second != Outcome::Done)
                        require_no_channel_observer("unrepresented select outcome");
                    select_observer->selected(scheduler_->ticks, self, winner,
                        channel(arms[winner].handle).number, channel(arms[1 - winner].handle).number);
                }
                break;
            }
            // Park on every arm. The first operation another task or the
            // runtime completes for this task is the one that commits.
            for (std::size_t index = 0; index < count; ++index) {
                const auto& arm = arms[index];
                const Waiter waiter{self, static_cast<std::uint32_t>(index), task.selects};
                switch (arm.kind) {
                case nvr::SelectArm::Receive: channel(arm.handle).receivers.push_back(waiter); break;
                case nvr::SelectArm::Send: channel(arm.handle).senders.push_back(waiter); break;
                case nvr::SelectArm::Timer: {
                    auto& target = timer(arm.handle);
                    target.waiters.push_back(waiter);
                    arm_timer(arm.handle, target);
                    break;
                }
                case nvr::SelectArm::Join: break;
                case nvr::SelectArm::Request: {
                    // Not ready, so the handle names a pending request. With
                    // several arms on one request, the first commits, as the
                    // first of several timer or receive arms on one object does.
                    auto& record = scheduler_->started.at(arm.handle - 1);
                    if (!record.waited) {
                        record.waited = true;
                        record.arm = static_cast<std::uint32_t>(index);
                        record.selection_generation = task.selects;
                    }
                    break;
                }
                }
            }
            task.select = std::move(arms);
            task.fault_block = block;
            park(TaskState::Selecting);
            if (select_observer) {
                select_observer->parked_select({ParkedSelectCommit::Stage::Registered, scheduler_->ticks,
                    self, task.selects, channel(task.select[0].handle).number,
                    channel(task.select[1].handle).number, 0});
            }
            break;
        }
        case Op::RequestStart:
        case Op::RequestWait:
        case Op::RequestTake:
        case Op::RequestCancel:
        case Op::RequestDrop:
            // commit_exit and request_exit take these.
            throw std::logic_error("scheduler_exit() called for a request operation");
        }
    }

    // The record a non-zero handle names, which must belong to the running
    // task. Handle 0 names no request.
    std::map<std::uint64_t, Started>::iterator owned_request(std::uint64_t handle) {
        const auto found = handle == 0 ? scheduler_->started.end() : scheduler_->started.find(handle - 1);
        // A dropped request whose answer is still to come is no longer the program's.
        if (found == scheduler_->started.end() || found->second.orphaned) {
            fault(TrapKind::InvalidTaskOperation, "not a started host request");
        }
        if (found->second.task != scheduler_->current) {
            fault(TrapKind::InvalidTaskOperation, "a started host request belongs to the task that started it");
        }
        return found;
    }

    // request-wait, request-take and request-cancel (NVR 1.14). Every check,
    // and a take's conversion, runs while the frame is still at the exit's
    // block, so a trap names the operation.
    void request_exit(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments) {
        using Op = nvr::SchedulerOp;
        const auto handle = arguments.front();
        auto frame = frames_.back();
        switch (exit.scheduler) {
        case Op::RequestWait: {
            if (handle == 0) {
                write_result(frame, exit.result_slot, 0);
                break;
            }
            const auto found = owned_request(handle);
            auto& record = found->second;
            if (record.delivered) {
                observe(record);
                write_result(frame, exit.result_slot, request_outcome(record));
                // An error's outcome carries the whole answer: the record goes,
                // and the handle names no request any more.
                if (!record.completion.success) drop_started(found);
                break;
            }
            // Not cancellable itself: the cancellation of the task's context
            // cancels the request (cancel_started), whose answer ends the wait.
            auto& task = current_task();
            task.waiting_for = found->first;
            task.join_slot = exit.result_slot;
            task.started_wait = true;
            task.cancellable = false;
            task.cancel_sent = false;
            record.waited = true;
            record.arm = nvr::absent;
            record.selection_generation = 0;
            task.fault_block = frame.block;
            frame.block = exit.resume;
            park(TaskState::HostWait);
            return;
        }
        case Op::RequestTake: {
            const auto found = owned_request(handle);
            const auto& record = found->second;
            const auto& import = image_.imports[record.import];
            if (!types_.same(exit.target, import.success_type)) {
                fault(TrapKind::InvalidTaskOperation, "started host request taken as another type");
            }
            if (!record.delivered) fault(TrapKind::InvalidTaskOperation, "started host request taken before it completed");
            observe(record);
            if (!record.completion.success) {
                fault(TrapKind::InvalidTaskOperation, "started host request taken after it failed");
            }
            // The answer becomes heap data here, charged to the heap now, and
            // a fault here belongs to the running task at this operation.
            if (type(import.success_type).kind != nvr::TypeKind::Void) {
                std::vector<std::uint64_t> temporary_roots;
                auto remaining = limits_.max_heap_cells;
                const auto value = host_to_value(record.completion.value, import.success_type, temporary_roots,
                                                 remaining, 0);
                write_result(frame, exit.result_slot, value);
            }
            drop_started(found);
            break;
        }
        case Op::RequestCancel: {
            if (handle == 0) break;
            const auto found = owned_request(handle);
            auto& record = found->second;
            if (!record.delivered && record.cancellable && !record.cancel_sent) {
                record.cancel_sent = true;
                scheduler_->cancellations.push_back(found->first);
            }
            break;
        }
        case Op::RequestDrop: {
            // The task gives the request up. A delivered answer goes now; a
            // pending request is cancelled if its service can be, and its
            // answer is dropped when it arrives, as at the end of a task.
            if (handle == 0) break;
            const auto found = owned_request(handle);
            auto& record = found->second;
            if (record.delivered) {
                drop_started(found);
                break;
            }
            if (record.cancellable && !record.cancel_sent) {
                record.cancel_sent = true;
                scheduler_->cancellations.push_back(found->first);
            }
            record.orphaned = true;
            break;
        }
        default:
            throw std::logic_error("request_exit() called for another scheduler operation");
        }
        frame.block = exit.resume;
    }

    // Queues a cancel, in sequence order, for every started request of task
    // `id` that has not completed and whose service is cancellable
    // (Concurrency.md section 7).
    void cancel_started(std::uint64_t id) {
        for (auto& [sequence, record] : scheduler_->started) {
            if (record.task != id || record.delivered || record.orphaned || !record.cancellable || record.cancel_sent) {
                continue;
            }
            record.cancel_sent = true;
            scheduler_->cancellations.push_back(sequence);
        }
    }

    void observe_join(JoinCommit::Kind kind, std::uint64_t parent, std::uint64_t child, std::uint64_t scope,
                      std::uint32_t result_type, std::uint64_t value) {
        const bool supported = result_type != nvr::absent && type(result_type).kind == nvr::TypeKind::Signed &&
                               type(result_type).width == 32;
        limits_.join_commit_observer->committed({supported ? kind : JoinCommit::Kind::Unsupported,
            scheduler_->ticks, parent, child, scope, supported ? static_cast<std::uint32_t>(value) : 0});
    }

    void finish_task(std::uint64_t result) {
        const auto id = scheduler_->current;
#ifndef NEURA_WASM_RUNTIME
        bool leased_join = false;
        if (pending_worker_join_ && pending_worker_join_->permit.child == id) {
            leased_join = result == pending_worker_join_->value &&
                          worker_join_matches(pending_worker_join_->permit);
            if (!leased_join) ++limits_.scalar_pair_evidence->worker_join_stale_permits;
            pending_worker_join_.reset();
        }
#endif
        auto& child = current_task();
#ifndef NEURA_WASM_RUNTIME
        if (resident_scope_) resident_scope_->complete(id);
#endif
        child.result = result;
        set_state(child, TaskState::Finished);
        emit(TaskEvent::Kind::Finish, id);
        // A finished task keeps only what a join needs.
        release_regions_from(frames_, 0);
        release_regions_from(child.continuation.suspended(), 0);
        child.continuation.suspended() = FrameStack{};
        std::vector<TaskScope>().swap(child.scopes);
        child.stashed = false;
        // The deadlines this task armed by taking `_` end with it: a timer no
        // task waits on is disarmed, and parking on it later arms it again.
        for (const auto& [handle, number] : child.armed_timers) {
            const auto found = scheduler_->timers.find(handle);
            if (found == scheduler_->timers.end() || found->second.number != number) continue;
            auto& armed = found->second;
            if (armed.armed && !armed.fired && armed.waiters.empty()) {
                disarm(armed.deadline, false, handle);
                armed.armed = false;
            }
        }
        decltype(child.armed_timers)().swap(child.armed_timers);
        child.armed_timers_pruned = 0;
        // Its started requests end with it, in sequence order, whatever the
        // collector does: one not yet delivered is cancelled if its service
        // can be and its answer is dropped when it arrives; a delivered one
        // is dropped now.
        cancel_started(id);
        for (auto found = scheduler_->started.begin(); found != scheduler_->started.end();) {
            const auto next = std::next(found);
            if (found->second.task == id) {
                if (found->second.delivered) drop_started(found);
                else found->second.orphaned = true;
            }
            found = next;
        }
        --scheduler_->live;
        const auto result_type = child.result_type;
        const auto parent_id = child.parent;
        auto& parent = scheduler_->tasks.at(parent_id);
        auto& scope = parent.scopes[child.parent_scope];
        --scope.live_children;
        const bool last_of_scope = child.parent_scope + 1 == parent.scopes.size() && scope.live_children == 0;
        if (child.unjoinable) {
            retire_task(child);
            scheduler_->tasks.erase(id);
            remove_live_cells(task_record_cells);
        }
        if (parent.state == TaskState::Joining) {
            if (auto ready = parent.plain_join_wait().complete(id, result)) {
                // The single reference owner can deliver to the suspended
                // frame at commit. Preserve roots and the Wake event at the
                // same boundary; a parallel worker must not write this frame.
                write_result(parent.continuation.suspended().back(), ready->destination, ready->value);
                if (limits_.join_commit_observer)
                    observe_join(JoinCommit::Kind::Parked, parent_id, id, scope.id, result_type, ready->value);
                make_runnable(parent_id, parent);
#ifndef NEURA_WASM_RUNTIME
                if (native_join_parks_) [[unlikely]]
                    note_native_join_wake(parent_id, parent, id, scope.id, ready->destination, ready->value);
                if (leased_join) ++limits_.scalar_pair_evidence->worker_join_wakes;
#endif
            }
        } else if (parent.state == TaskState::Selecting) {
            for (std::size_t arm = 0; arm < parent.select.size(); ++arm) {
                if (parent.select[arm].kind == nvr::SelectArm::Join && parent.select[arm].handle == id) {
                    if (type(result_type).kind != nvr::TypeKind::Void) stash(parent, result, result_type);
                    complete_waiter({parent_id, static_cast<std::uint32_t>(arm), parent.selects},
                                    nvr::SchedulerOutcome::Done);
                    break;
                }
            }
        } else if (parent.state == TaskState::LeavingScope && last_of_scope) {
            parent.close_on_wake = true;
            make_runnable(parent_id, parent);
        }
        scheduler_->deciding = true;
    }

    ObservableEvent observable_host_cancel(std::uint64_t id, std::int64_t now) {
        std::optional<ObservableEvent> observed;
        if (!scheduler_->cancellations.empty() || !scheduler_->started.empty())
            unsupported_observable("another host cancellation is already pending");
        for (const auto& [task_id, task] : scheduler_->tasks) {
            if (!task_id || task.state == TaskState::Finished || !within(task.context, id)) continue;
            if (task.state == TaskState::HostWait) {
                ObservableEvent event{};
                const auto wait = observable_host_wait_debug(task_id, task.waiting_for);
                if (observed || !wait || wait->scope != id || wait->scope_cancelled || wait->cancel_sent ||
                    wait->cancellation_queued || !limits_.observable_stream->describe_host_cancel_choice(
                        task_id, id, task.waiting_for, scheduler_->ticks, static_cast<std::uint64_t>(now), event))
                    unsupported_observable("scope expiry did not identify one exact ordinary cancellable host wait");
                observed = event;
            } else if (task.state == TaskState::Sending || task.state == TaskState::Receiving ||
                       task.state == TaskState::Selecting || task.state == TaskState::TimerWait ||
                       task.state == TaskState::GuardWait) {
                unsupported_observable("cancellable host expiry does not represent additional affected waiters");
            }
        }
        if (!observed) unsupported_observable("cancellable host expiry requires one ordinary pending receipt");
        return *observed;
    }

    std::size_t advance_observable_clock(std::int64_t now) {
        auto& deadlines = scheduler_->deadlines;
        if (deadlines.empty() || deadlines.begin()->first > now) return 0;
        const auto first = deadlines.begin();
        const auto found = scheduler_->scopes.find(first->second.id);
        if (!limits_.observable_stream->allows_scope_deadline() || deadlines.size() != 1 || !first->second.scope ||
            !observable_deadline_ || first->first != observable_deadline_->deadline ||
            first->second.id != observable_deadline_->scope || found == scheduler_->scopes.end() ||
            found->second.deadline != first->first || found->second.cancelled || found->second.deadline_passed)
            unsupported_observable("stale or unsupported observable deadline expiry");
        const auto target = observable_deadline_->scope;
        ObservableEvent cancel{};
        std::optional<std::deque<std::uint64_t>> host_notice;
        if (limits_.observable_stream->allows_cancellable_async_checkpoint()) {
            cancel = observable_host_cancel(target, now);
            // Prepare queue storage before either journal authorization or
            // scheduler mutation. The exact one notice then swaps into the
            // canonical queue without allocation at commit.
            try {
                host_notice.emplace(1, cancel.waiter);
            } catch (...) {
                limits_.observable_stream->abandon();
                throw;
            }
        } else {
            observable_cancel(target, std::span(&cancel, 1));
            if (cancel.waiter == UINT64_MAX) unsupported_observable("observable expiry requires one live receiver");
            cancel.actor = found->second.owner;
        }
        const std::array events{ObservableEvent{ObservableEvent::Kind::ScopeDeadlineExpire, found->second.owner,
            scheduler_->ticks, target, static_cast<std::uint64_t>(first->first), observable_deadline_->generation,
            static_cast<std::uint64_t>(now)}, cancel};
        // Both reservations/matches must complete before touching either
        // the deadline map or the affected channel/scope. The canonical
        // cancellation itself is not another independent authorization.
        ObservableTransaction commitment(limits_.observable_stream, events);
        deadlines.erase(first);
        found->second.deadline_passed = true;
        emit(TaskEvent::Kind::DeadlineExpired, found->second.owner, target, [] { return std::string("scope"); });
        commit_scope_cancellation(target, found->second, host_notice ? &*host_notice : nullptr);
        observable_deadline_.reset();
        commitment.publish();
        return 1;
    }

    std::optional<Execution::ObservableDeadlineDebug> observable_deadline_debug() const {
        if (!observable_deadline_ || !scheduler_) return {};
        const auto& value = *observable_deadline_;
        const auto found = scheduler_->scopes.find(value.scope);
        if (found == scheduler_->scopes.end()) return {};
        const auto [first, last] = scheduler_->deadlines.equal_range(value.deadline);
        const bool linked = std::any_of(first, last, [&](const auto& entry) {
            return entry.second.scope && entry.second.id == value.scope;
        });
        return Execution::ObservableDeadlineDebug{value.scope, value.generation, value.deadline,
            linked, found->second.deadline_passed, found->second.cancelled};
    }

    std::optional<Execution::ObservableReceiverDebug> observable_receiver_debug(std::uint64_t id) const {
        if (!observable_waits_ || !scheduler_) return {};
        const auto task = scheduler_->tasks.find(id);
        if (task == scheduler_->tasks.end() || task->second.state != TaskState::Receiving) return {};
        const auto chan = scheduler_->channels.find(task->second.waiting_for);
        if (chan == scheduler_->channels.end()) return {};
        const auto& queue = chan->second.receivers;
        const auto has_id = [id](const Waiter& waiter) { return waiter.task == id; };
        const auto head = std::ranges::find_if(queue, has_id);
        const auto registered = observable_waits_->find(id);
        return Execution::ObservableReceiverDebug{task->second.context, chan->second.number,
            head == queue.end() ? 0 : head->generation, registered == observable_waits_->end() ? 0 : registered->second,
            static_cast<std::size_t>(std::distance(queue.begin(), head)), queue.size(),
            static_cast<std::size_t>(std::ranges::count_if(queue, has_id)), cancelled(task->second.context)};
    }

    std::optional<Execution::ObservableHostWaitDebug> observable_host_wait_debug(std::uint64_t id,
                                                                                  std::uint64_t sequence) const {
        if (!limits_.observable_stream || !limits_.observable_stream->allows_cancellable_async_checkpoint() ||
            !scheduler_ || finished_ || !id) return {};
        const auto pending = scheduler_->requests.find(sequence);
        const auto task = scheduler_->tasks.find(id);
        if (pending == scheduler_->requests.end() || pending->second != id || task == scheduler_->tasks.end()) return {};
        const auto& waiting = task->second;
        if (!waiting.cancellable || waiting.started_wait || waiting.state != TaskState::HostWait ||
            waiting.waiting_for != sequence || waiting.pending.import != 0 || !scheduler_->scopes.contains(waiting.context))
            return {};
        return Execution::ObservableHostWaitDebug{waiting.context, cancelled(waiting.context), waiting.cancel_sent,
            std::ranges::find(scheduler_->cancellations, sequence) != scheduler_->cancellations.end()};
    }

    // Expires every timer and scope deadline at or before `now`.
    std::size_t advance_clock(std::int64_t now) {
        if (limits_.observable_stream && limits_.observable_stream->has_prepared_async_completion())
            unsupported_observable("deliver the exact prepared async completion before advancing");
        if (limits_.observable_stream && limits_.observable_stream->failed())
            throw std::invalid_argument("an abandoned observable run cannot advance its clock");
        if (!scheduler_ || finished_) return 0;
        std::size_t expired = 0;
        try {
            if (limits_.observable_stream) return advance_observable_clock(now);
            auto& deadlines = scheduler_->deadlines;
            while (!deadlines.empty() && deadlines.begin()->first <= now) {
                const auto entry = deadlines.begin()->second;
                deadlines.erase(deadlines.begin());
                ++expired;
                if (entry.scope) {
                    if (const auto found = scheduler_->scopes.find(entry.id); found != scheduler_->scopes.end()) {
                        found->second.deadline_passed = true;
                        emit(TaskEvent::Kind::DeadlineExpired, found->second.owner, entry.id,
                             [] { return std::string("scope"); });
                        cancel_scope(entry.id);
                    }
                } else if (const auto found = scheduler_->timers.find(entry.id); found != scheduler_->timers.end()) {
                    auto& fired = found->second;
                    fired.fired = true;
                    fired.armed = false;
                    emit(TaskEvent::Kind::DeadlineExpired, 0, fired.number, [] { return std::string("timer"); });
                    while (!fired.waiters.empty()) {
                        const auto waiter = fired.waiters.front();
                        fired.waiters.pop_front();
                        complete_waiter(waiter, nvr::SchedulerOutcome::Done);
                    }
                }
            }
        } catch (const Fault& failure) {
            trap(failure);
        }
        return expired;
    }

    // Scheduler records of a collected or freed object go with it.
    void release_scheduler_object(std::uint64_t handle) {
        if (const auto found = scheduler_->channels.find(handle); found != scheduler_->channels.end()) {
            scheduler_->queued -= found->second.buffer.size();
            remove_live_cells(channel_record_cells + found->second.buffer.size());
            scheduler_->channels.erase(found);
        } else if (const auto timed = scheduler_->timers.find(handle); timed != scheduler_->timers.end()) {
            // An armed timer is a root (collect), so only an unarmed one is
            // swept; the disarm is kept for safety.
            if (timed->second.armed) disarm(timed->second.deadline, false, handle);
            remove_live_cells(timer_record_cells);
            scheduler_->timers.erase(timed);
        } else if (const auto guarded = scheduler_->guards.find(handle); guarded != scheduler_->guards.end()) {
            remove_live_cells(guard_record_cells);
            scheduler_->guards.erase(guarded);
        }
    }

    // What a step needs from a block beyond the image's own fields, decoded
    // the first time the block runs: the selector width and each graph
    // input's lane count, which starts at `first_input` in input_lanes_.
    struct BlockPlan {
        bool decoded = false;
        std::uint32_t selector_lanes = 0;
        std::size_t first_input = 0;
        // How tier 1 evaluates the block (src/nvm/tier1.hpp). Empty and
        // Wired graphs have no neurons: no outputs, or outputs that are
        // input lanes, starting at `first_wire` in wire_sources_. Lifted
        // runs `lifted`. Counting blocks run by reference until the image's
        // count of their executions (TierCache::count) reaches `threshold`;
        // Reference blocks stay there.
        enum class Tier : std::uint8_t { Reference, Counting, Lifted, Wired, Empty };
        Tier tier = Tier::Reference;
        // Tier 2: the region entered here (tier2_steps.inc), once settled;
        // until then, arrivals are counted toward `region_threshold`.
        enum class RegionState : std::uint8_t { Unknown, Counting, Settled };
        RegionState region_state = RegionState::Unknown;
        std::uint64_t region_threshold = 0;
        const tier2::Region* region = nullptr;
        // For a function program (region->program): the entry at this block.
        std::uint32_t program_entry = 0;
#ifndef NEURA_WASM_RUNTIME
        // Its native code (src/jit), or null, for `native_region`.
        const tier2::Region* native_region = nullptr;
        const jit::Program* native = nullptr;
#endif
        // --tier-stats: steps of the region entered here, and regions that
        // deoptimized at or left to this block.
        std::uint64_t region_steps = 0;
        std::uint64_t region_deopts = 0;
        std::uint64_t region_leaves = 0;
        std::uint64_t threshold = 0;
        std::size_t first_wire = 0;
        const lift::LoweredBlock* lifted = nullptr;
        std::uint64_t reference_steps = 0;
    };

    BlockPlan& block_plan(std::uint32_t function, std::uint32_t block) {
        if (function_plans_.empty()) {
            function_plans_.reserve(image_.functions.size() + 1);
            std::size_t total = 0;
            for (const auto& each : image_.functions) {
                function_plans_.push_back(total);
                total += each.blocks.size();
            }
            function_plans_.push_back(total);
            block_plans_.resize(total);
        }
        auto& plan = block_plans_[function_plans_[function] + block];
        if (!plan.decoded) {
            const auto& decoded = image_.functions[function].blocks[block];
            plan.selector_lanes = decoded.exits.size() == 1 ? 0 : nvr::selector_lanes(decoded.exits.size());
            plan.first_input = input_lanes_.size();
            for (const auto& input : decoded.inputs) {
                input_lanes_.push_back(static_cast<std::uint8_t>(nvr::lane_count(type(input.type))));
            }
            // commit_step resolves an exit's values into fixed buffers.
            for (const auto& exit : decoded.exits) {
                if (assignment_scratch_.capacity() < exit.assignments.size()) {
                    assignment_scratch_.reserve(exit.assignments.size());
                }
                if (argument_scratch_.capacity() < exit.arguments.size()) {
                    argument_scratch_.reserve(exit.arguments.size());
                }
            }
            if (tier_) plan_tier(function, block, decoded, plan);
            plan.decoded = true;
        }
        return plan;
    }

    // Runs the reference evaluator on graph `index`. Its first evaluations
    // use the sparse kernel and count zero wires; from then on the graph
    // keeps the kernel that suits the share of zero wires seen. Either
    // kernel gives the same wires and the same failing node, so the choice
    // affects only the time taken.
    std::optional<std::size_t> evaluate_reference(std::uint32_t index, std::span<std::int64_t> wires) {
        constexpr std::uint32_t probes = 8;
        if (graph_kernels_.empty()) graph_kernels_.resize(image_.graphs.size());
        auto& kernel = graph_kernels_[index];
        const auto& graph = image_.graphs[index];
        if (kernel.probes == probes) {
            return kernel.dense ? evaluate_kernel<false, false>(graph, wires) : evaluate_kernel<true, false>(graph, wires);
        }
        if (kernel.probes++ == 0) {
            for (const auto& node : graph.nodes) kernel.edges += node.edges.size();
        }
        const auto failed = evaluate_kernel<true, true>(graph, wires, &kernel.zeros);
        // Sparse wins when at least nine wires in ten are zero.
        if (kernel.probes == probes) kernel.dense = kernel.zeros * 10 < kernel.edges * probes * 9;
        return failed;
    }

    void require_initialized(const Frame& frame, std::uint32_t slot) const {
        if (!frame.initialized[slot]) fault(TrapKind::UninitializedSlot, "slot " + std::to_string(slot));
    }

    std::uint64_t read(const nvr::Value& value, const Frame& frame) {
        switch (value.kind) {
        case nvr::ValueKind::Slot:
            require_initialized(frame, value.index);
            return frame.slots[value.index];
        case nvr::ValueKind::Constant:
            return const_values_[value.index];
        case nvr::ValueKind::Lanes: {
            std::uint64_t bits = 0;
            if (tier_lanes_ != TierLanes::None) {
                bits = tier_value(value);
            } else {
                const auto lanes = nvr::lane_count(type(value.type));
                for (unsigned i = 0; i < lanes; ++i) {
                    const auto lane = outputs_[value.index + i];
                    if (lane != 0 && lane != 1) {
                        fault(TrapKind::NonBinaryLane, "output lane " + std::to_string(value.index + i) +
                                                           " holds " + std::to_string(lane));
                    }
                    bits |= static_cast<std::uint64_t>(lane) << i;
                }
            }
            const auto kind = type(value.type).kind;
            if (nvr::is_reference(kind) &&
                !(kind == nvr::TypeKind::Object && bits == 0 && image_.minor_version >= 2)) {
                typed_entry(bits, value.type);
            }
            return bits;
        }
        }
        return 0;
    }

    std::uint32_t select(const nvr::Block& block, const BlockPlan& plan) {
        if (block.exits.size() == 1) {
            return 0;
        }
        const auto lanes = plan.selector_lanes;
        std::uint32_t index = 0;
        for (unsigned i = 0; i < lanes; ++i) {
            const auto lane = outputs_[block.selector_start + i];
            if (lane != 0 && lane != 1) {
                fault(TrapKind::NonBinaryLane, "selector lane " + std::to_string(i) + " holds " + std::to_string(lane));
            }
            index |= static_cast<std::uint32_t>(lane) << i;
        }
        if (index >= block.exits.size()) {
            fault(TrapKind::InvalidSelector, "selector " + std::to_string(index) + " for " +
                                                 std::to_string(block.exits.size()) + " exits");
        }
        return index;
    }

    template <bool Prepared, bool Defer = Prepared>
    std::optional<Event> begin_active_step() {
        if (finished_) return *finished_;
        if constexpr (Prepared) {
            if (limits_.scheduler_execution != SchedulerExecution::Reference)
                throw std::logic_error("resident scope dispatcher has no external prepared-step path");
            // One branch guards the fleet's path. A caller that advanced again
            // after a device threw would otherwise charge the step twice.
            if (!started_ || pending_ || active_block_) {
                throw std::logic_error("begin_prepared_step() called before the run started, while a host request is "
                                       "pending, or while a step is already begun");
            }
        } else {
            if (pending_) throw std::logic_error("begin_step() called while a host request is pending");
            if (active_block_) throw std::logic_error("begin_step() called while a step is already begun");
        }
        try {
            if constexpr (!Prepared) {
                if (!started_) start();
            }
            if (scheduler_ && scheduler_->deciding) {
                time_as(TierTimes::Category::Other);
                if (auto event = decide()) return event;
            }
            prepare_step(Defer);
            return std::nullopt;
        } catch (const Fault& failure) {
            return trap(failure);
        }
    }

    template <bool Prepared = false>
    void write_inputs(const nvr::Block& block, const BlockPlan& plan, const Frame& frame,
                      std::span<std::int64_t> inputs) {
        std::size_t lane = 0;
        const auto* counts = input_lanes_.data() + plan.first_input;
        for (const auto& input : block.inputs) {
            std::uint64_t value;
            if constexpr (Prepared) {
                // A fleet has already checked each read. Its validated input
                // descriptors address only slots and constants, both frozen.
                value = input.kind == nvr::ValueKind::Slot ? frame.slots[input.index] : const_values_[input.index];
            } else {
                value = read(input, frame);
            }
            const unsigned count = *counts++;
            for (unsigned bit = 0; bit < count; ++bit) {
                inputs[lane++] = static_cast<std::int64_t>((value >> bit) & 1U);
            }
        }
    }

    void prepare_step(bool defer_inputs) {
        if (steps_ >= limits_.max_steps) {
            fault(TrapKind::StepLimit, step_limit_detail());
        }
        if (scoped_app_escrow_ && !frames_.budgets.empty() && frames_.remaining_steps() < 1)
            call_limit_exceeded();
        if (resident_fifo_authority_) {
            const auto frame = frames_.back();
            resident_fifo_authority_->begin({scheduler_->current, scheduler_->ticks, steps_ + 1, frame.function, frame.block});
        }
        if (scoped_app_escrow_) charge_scoped_app_steps(1);
        charge_call_steps(1);
        if (scoped_step_budgets_ && !scoped_app_escrow_) charge_scoped_app_steps(1);
        ++steps_;
        const auto frame = frames_.back();
        if (limits_.block_observer) limits_.block_observer(frame.function, frame.block);
        if (scheduler_ && limits_.profile) ++current_task().steps;
        if (limits_.profile) {
            if (function_steps_.size() != image_.functions.size()) function_steps_.resize(image_.functions.size());
            ++function_steps_[frame.function];
        }
        const auto& function = image_.functions[frame.function];
        const auto& block = function.blocks[frame.block];
        auto& plan = block_plan(frame.function, frame.block);
        if (defer_inputs) {
            // Validated graph inputs can only read constants or slots. Check
            // every read that can trap before offering this step to a device.
            // The begun block's frame and constants stay unchanged until it
            // settles, so packing their bits can wait.
            for (const auto& input : block.inputs) {
                if (input.kind == nvr::ValueKind::Slot) require_initialized(frame, input.index);
            }
        } else {
            const auto count = image_.graphs[block.graph].input_lanes;
            write_inputs(block, plan, frame, lanes(inputs_, count));
        }
        active_block_ = &block;
        active_plan_ = &plan;
    }

    std::span<const std::int64_t> materialize_inputs() {
        const auto count = image_.graphs[active_block_->graph].input_lanes;
        auto inputs = lanes(inputs_, count);
        write_inputs<true>(*active_block_, *active_plan_, frames_.back(), inputs);
        return inputs;
    }

    std::optional<Event> finish_active_step() {
        const auto& block = *std::exchange(active_block_, nullptr);
        const auto& plan = *active_plan_;
        try {
            auto event = commit_step(block, plan);
            // A callback's return leaves its suspended caller's frames in
            // place and only completes the callback, not the enclosing run.
            if (event && event->kind == Event::Kind::Completed && frames_.empty()) set_finished(*event);
            return event;
        } catch (const Fault& failure) {
            return trap(failure);
        }
    }

#ifndef NEURA_WASM_RUNTIME
    bool detached_scalar(std::uint32_t index) const {
        if (index >= image_.types.size()) return false;
        const auto& t = type(index);
        return t.kind == nvr::TypeKind::Bool ||
               ((t.kind == nvr::TypeKind::Signed || t.kind == nvr::TypeKind::Unsigned) &&
                t.width != 0 && t.width <= 64);
    }

    std::optional<ScalarOperand> scalar_operand(const nvr::Function& fn, const nvr::Value& value,
                                                  std::size_t output_width) const {
        if (!detached_scalar(value.type)) return std::nullopt;
        const auto width = nvr::lane_count(type(value.type));
        switch (value.kind) {
        case nvr::ValueKind::Slot:
            if (value.index < fn.frame_types.size() && fn.frame_types[value.index] == value.type)
                return ScalarOperand{value.kind, value.index, width};
            break;
        case nvr::ValueKind::Constant:
            if (value.index < const_values_.size() && image_.constants[value.index].type == value.type)
                return ScalarOperand{value.kind, 0, width, const_values_[value.index]};
            break;
        case nvr::ValueKind::Lanes:
            if (value.index <= output_width && width <= output_width - value.index)
                return ScalarOperand{value.kind, value.index, width};
            break;
        }
        return std::nullopt;
    }

    // The authority builds a checked profile before any worker gains
    // ownership. Bounded scalar branches may lead to another verified
    // block; a poll or trap can only end the copied slice.
    bool prepare_scalar_block(const nvr::Function& fn, std::uint32_t cursor, ScalarGraphBlock& plan,
                              bool terminal_wake = false, bool terminal_join = false, bool traverse_poll = false) {
        if (cursor >= fn.blocks.size()) return false;
        plan = {};
        const auto& block = fn.blocks[cursor];
        if (block.graph >= image_.graphs.size() || block.exits.empty() || block.exits.size() > 8) return false;
        const auto& graph = image_.graphs[block.graph];
        if (graph.input_lanes > 1024 || (!terminal_wake && !terminal_join && graph.nodes.empty()) || graph.nodes.size() > 4096 ||
            graph.outputs.size() > 1024 || block.inputs.size() > ScalarSliceJob::max_slots) return false;
        std::size_t edges = 0, high_water = graph.input_lanes;
        for (const auto& node : graph.nodes) {
            if (node.edges.size() > 16'384 - edges ||
                (node.activation != nvr::Activation::Identity && node.activation != nvr::Activation::Relu)) return false;
            edges += node.edges.size();
            for (const auto& edge : node.edges)
                if (edge.source >= high_water) return false;
            ++high_water;
        }
        for (auto output : graph.outputs)
            if (output >= high_water) return false;

        const auto selector_width = block.exits.size() == 1 ? 0U : nvr::selector_lanes(block.exits.size());
        if (selector_width != 0 &&
            (block.selector_start > graph.outputs.size() || selector_width > graph.outputs.size() - block.selector_start))
            return false;
        plan.exit_count = block.exits.size();
        for (std::size_t index = 0; index < block.exits.size(); ++index) {
            const auto& exit = block.exits[index];
            plan.contains_poll |= exit.poll;
            if (terminal_wake) {
                if (block.exits.size() != 1 || exit.kind != nvr::ExitKind::Scheduler ||
                    exit.scheduler != nvr::SchedulerOp::ChannelSend || exit.poll || !exit.assignments.empty())
                    return false;
                continue;
            }
            if (terminal_join && exit.kind == nvr::ExitKind::Return) {
                if (exit.poll || !exit.assignments.empty() || exit.arguments.size() != 1) return false;
                continue;
            }
            if ((exit.kind != nvr::ExitKind::Continue && exit.kind != nvr::ExitKind::Trap) ||
                !exit.arguments.empty() || exit.assignments.size() > ScalarSliceJob::max_slots) return false;
            auto& target = plan.exits[index];
            if (exit.kind == nvr::ExitKind::Continue) {
                if (exit.resume >= fn.blocks.size()) return false;
                if (!exit.poll || traverse_poll) target.resume = exit.resume;
            }
            for (const auto& assignment : exit.assignments) {
                if (assignment.slot >= fn.frame_types.size() || !detached_scalar(fn.frame_types[assignment.slot]))
                    return false;
                const auto value = scalar_operand(fn, assignment.value, graph.outputs.size());
                if (!value) return false;
                if (target.resume != nvr::absent) target.assignments.emplace_back(assignment.slot, *value);
            }
        }

        std::size_t lane = 0;
        for (const auto& input : block.inputs) {
            const auto value = scalar_operand(fn, input, 0);
            if (!value || value->kind == nvr::ValueKind::Lanes ||
                value->width > graph.input_lanes - lane) return false;
            lane += value->width;
            plan.inputs.push_back(*value);
        }
        if (lane != graph.input_lanes) return false;
        plan.wires.resize(high_water);
        plan.graph = &graph;
        plan.block = cursor;
        plan.selector = block.selector_start;
        plan.selector_width = selector_width;
        return true;
    }

    // Authority-only sidecar for one queued scalar slice. These integers do
    // not grant heap access or create independent roots: the registered
    // suspended/active frame and region lists retain the actual roots.
    // Candidate results are discarded after a collection or if any handle,
    // region, ownership or nonaliasing fact no longer holds at commit.
    struct TaskHeapPermit {
        struct Root {
            ManagedRoot cell;
            std::uint64_t region;
        };
        static constexpr std::size_t max_roots = 16;
        std::array<Root, max_roots> roots{};
        std::size_t count = 0;
        std::uint64_t collection = 0;
        std::uint64_t task = 0;
    };

    static bool same_task_root(const TaskHeapPermit::Root& a, const TaskHeapPermit::Root& b) {
        return a.region == b.region && a.cell.handle == b.cell.handle &&
               a.cell.heap_type == b.cell.heap_type && a.cell.kind == b.cell.kind;
    }

    std::optional<TaskHeapPermit> task_heap_permit(std::uint64_t id, const FrameStack& frames, bool active) {
        if (id == 0 || frames.size() > 16 || frames.regions.size() > 16 ||
            (active && scheduler_->current != id)) return std::nullopt;
        constexpr std::size_t max_visits = 4096;
        constexpr std::size_t max_frame_slots = 256;
        struct Refused {};
        TaskHeapPermit permit;
        permit.task = id;
        permit.collection = collections_;
        std::size_t visits = 0;
        bool nonregion_roots = false;
        const auto add = [&](std::uint64_t handle) {
            if (++visits > max_visits) throw Refused{};
            if (handle == 0) return;
            const auto roots = std::span(permit.roots).first(permit.count);
            if (std::ranges::any_of(roots, [&](const auto& root) { return root.cell.handle == handle; })) return;
            if (permit.count == TaskHeapPermit::max_roots) throw Refused{};
            const auto ref = heap_.find(handle);
            if (!ref) throw Refused{};
            if (!heap_.in_region(ref)) {
                // Task trampolines may retain an ordinary managed value.
                // This permit never exposes it; the inbound scan below
                // rejects any such value that can reach an admitted cell.
                nonregion_roots = true;
                return;
            }
            const auto kind = heap_.kind(ref);
            const auto index = heap_.type(ref);
            // Only exact scalar storage. Graphs, lists, borrow boxes with
            // references, pointer/resource/kernel backing and native layouts
            // need separate ownership contracts. No outbound edges accepted.
            if (kind == EntryKind::Object) {
                if (index >= image_.layouts.size()) throw Refused{};
                const auto& layout = image_.layouts[index];
                if (layout.parent != nvr::absent || !layout.interfaces.empty() ||
                    layout.fields.size() != heap_.field_count(ref) || layout.fields.size() > max_frame_slots ||
                    !std::ranges::all_of(layout.fields, [&](auto field) { return detached_scalar(field); }))
                    throw Refused{};
            } else if (kind != EntryKind::Array || index >= image_.types.size() ||
                       type(index).kind != nvr::TypeKind::Array || !detached_scalar(type(index).reference)) {
                throw Refused{};
            }
            std::uint64_t owner = 0;
            for (const auto& region : frames.regions) {
                if (!std::ranges::binary_search(region.handles, handle)) continue;
                if (owner != 0 || region.token == nvr::static_region_token || region.token == 0 ||
                    region.depth == 0 || region.depth > frames.size()) throw Refused{};
                owner = region.token;
            }
            if (owner == 0) throw Refused{};
            permit.roots[permit.count++] = {{handle, index, kind}, owner};
        };
        try {
            std::size_t slots = 0;
            for (std::size_t i = 0; i < frames.size(); ++i) {
                const auto& frame_types = image_.functions[frames.header(i).function].frame_types;
                if (frame_types.size() > max_frame_slots - slots) return std::nullopt;
                slots += frame_types.size();
                for (std::size_t slot = 0; slot < frame_types.size(); ++slot) {
                    const auto value_type = frame_types[slot];
                    if (!frames.initialized(i)[slot] || !nvr::is_reference(type(value_type).kind)) continue;
                    const auto handle = frames.slots(i)[slot];
                    const auto ref = heap_.find(handle);
                    // Check the actual initialized, typed source as well
                    // as the physical Heap layout/region registry entry.
                    if (ref && heap_.in_region(ref) && !compatible(ref, value_type)) return std::nullopt;
                    add(handle);
                }
            }
            for (const auto& region : frames.regions)
                for (const auto handle : region.handles) add(handle);
            if (permit.count == 0)
                return nonregion_roots ? std::nullopt : std::optional{permit};
            if (heap_.has_storage_aliases()) return std::nullopt;

            // An exact typed inbound scan disallows all non-owner roots
            // and all heap/scheduler-object edges into the admitted cells,
            // even if the inbound object's task appears to be the same.
            // Bound higher-level scans and edge work before any publication.
            if (scheduler_->tasks.size() > 32 || image_.constants.size() > max_visits ||
                globals_.size() > max_visits) return std::nullopt;
            std::size_t all_slots = 0;
            std::size_t all_frames = 0;
            const auto count_frames = [&](const FrameStack& stack) {
                if (stack.size() > max_frame_slots - all_frames) throw Refused{};
                all_frames += stack.size();
                for (std::size_t i = 0; i < stack.size(); ++i) {
                    const auto count = image_.functions[stack.header(i).function].frame_types.size();
                    if (count > max_visits - all_slots) throw Refused{};
                    all_slots += count;
                }
            };
            count_frames(frames_);
            for (const auto& [task_id, task] : scheduler_->tasks) {
                (void)task_id;
                count_frames(task.continuation.suspended());
            }
            const auto reject_alias = [&](std::uint64_t handle) {
                if (++visits > max_visits) throw Refused{};
                if (std::ranges::any_of(std::span(permit.roots).first(permit.count),
                                       [&](const auto& root) { return root.cell.handle == handle; }))
                    throw Refused{};
            };
            visit_roots({}, nullptr, reject_alias, [&](auto handle, WorkerRootSource) {
                if (!active) reject_alias(handle);
            }, [&](auto task, auto handle, TaskRootSource source) {
                if (task != id || (source != TaskRootSource::Frame && source != TaskRootSource::Region))
                    reject_alias(handle);
            });
            for (auto handle = heap_.next_live(0); handle; handle = heap_.next_live(handle)) {
                const auto ref = heap_.find(handle);
                const auto size = heap_.cells(ref);
                if (size > max_visits - visits) throw Refused{};
                visits += size;
                visit_heap_edges(ref, reject_alias);
                visit_scheduler_edges(handle, reject_alias);
            }
        } catch (const Refused&) {
            return std::nullopt;
        }
        return permit;
    }

    struct PrivateArrayRead {
        TaskHeapPermit::Root owner;
        std::uint32_t block;
        std::uint32_t source_slot;
        std::uint32_t result_slot;
        std::uint32_t resume;
        ElementWidth storage_width;
        bool write;
    };

    struct PrivateScalars {
        std::array<ScalarOperand, 2> inputs{};
        std::size_t input_count = 0;
        ScalarOperand index{};
        std::optional<ScalarOperand> replacement;
    };

    std::optional<PrivateScalars> private_read_operands(const nvr::Function& fn, const nvr::Block& block,
                                                       const nvr::Exit& exit) const {
        const auto& graph = image_.graphs[block.graph];
        if (!graph.nodes.empty() || block.inputs.size() > 2 || graph.outputs.size() != graph.input_lanes)
            return std::nullopt;
        PrivateScalars result;
        std::array<std::size_t, 2> begins{};
        std::array<bool, 2> used{};
        std::size_t lanes = 0;
        for (const auto& input : block.inputs) {
            const auto operand = scalar_operand(fn, input, 0);
            if (!operand || operand->kind == nvr::ValueKind::Lanes) return std::nullopt;
            begins[result.input_count] = lanes;
            lanes += operand->width;
            result.inputs[result.input_count++] = *operand;
        }
        if (lanes != graph.input_lanes) return std::nullopt;
        for (std::size_t i = 0; i < lanes; ++i) if (graph.outputs[i] != i) return std::nullopt;
        const auto scalar = [&](const nvr::Value& arg) -> std::optional<ScalarOperand> {
            if (arg.kind != nvr::ValueKind::Lanes) return scalar_operand(fn, arg, 0);
            for (std::size_t i = 0; i < result.input_count; ++i) {
                if (arg.index == begins[i] && arg.type == block.inputs[i].type) {
                    used[i] = true;
                    return result.inputs[i];
                }
            }
            return std::nullopt;
        };
        const auto index = scalar(exit.arguments[1]);
        if (!index) return std::nullopt;
        result.index = *index;
        if (exit.operation == nvr::StateOp::WriteElement) {
            result.replacement = scalar(exit.arguments[2]);
            if (!result.replacement) return std::nullopt;
        }
        for (std::size_t i = 0; i < result.input_count; ++i) if (!used[i]) return std::nullopt;
        return result;
    }

    const nvr::Exit* private_read_exit(const nvr::Function& fn, std::uint32_t cursor) const {
        if (cursor >= fn.blocks.size()) return nullptr;
        const auto& block = fn.blocks[cursor];
        if (block.graph >= image_.graphs.size() || block.exits.size() != 1) return nullptr;
        const auto& exit = block.exits.front();
        const bool write = exit.operation == nvr::StateOp::WriteElement;
        if (exit.kind != nvr::ExitKind::State || (!write && exit.operation != nvr::StateOp::ReadElement) ||
            exit.poll || !exit.assignments.empty() || exit.arguments.size() != (write ? 3 : 2) ||
            exit.resume >= fn.blocks.size() ||
            (write ? exit.result_slot != nvr::absent : exit.result_slot >= fn.frame_types.size())) return nullptr;
        const auto& source = exit.arguments.front();
        if (source.kind != nvr::ValueKind::Slot || source.index >= fn.frame_types.size() ||
            fn.frame_types[source.index] != source.type || source.type >= image_.types.size()) return nullptr;
        const auto& array = type(source.type);
        if (array.kind != nvr::TypeKind::Array || !detached_scalar(array.reference) ||
            array.reference != (write ? exit.arguments[2].type : fn.frame_types[exit.result_slot]) ||
            !private_read_operands(fn, block, exit)) return nullptr;
        return &exit;
    }

    bool prepare_private_array_read(const nvr::Function& fn, std::uint32_t cursor,
                                    const FrameStack& frames, ScalarCandidate& candidate,
                                    ScalarGraphBlock& plan) {
        // A single bounded read per slice. No region/object ID is a member
        // of the worker job: the authority retains the reservation sidecar.
        if (!candidate.heap_permit || candidate.private_read) return false;
        const auto* exit = private_read_exit(fn, cursor);
        if (!exit) return false;
        const bool write = exit->operation == nvr::StateOp::WriteElement;
        auto& evidence = *limits_.scalar_pair_evidence;
        if (write ? !evidence.verify_copied_private_writes : !evidence.verify_copied_private_reads) return false;
        const auto& source = exit->arguments.front();
        const auto frame_index = frames.size() - 1;
        if (!frames.initialized(frame_index)[source.index]) return false;
        const auto handle = frames.slots(frame_index)[source.index];
        const auto roots = std::span(candidate.heap_permit->roots).first(candidate.heap_permit->count);
        const auto root = std::ranges::find_if(roots, [&](const auto& root) {
            return root.cell.handle == handle && root.cell.kind == EntryKind::Array &&
                   root.cell.heap_type == source.type;
        });
        if (root == roots.end() || !root->cell.matches_live(heap_)) return false;
        const auto ref = heap_.find(handle);
        const auto size = heap_.length(ref);
        if (size == 0 || size > ScalarGraphBlock::CopiedScalarArray::max_cells) return false;
        auto copied = std::make_unique<ScalarGraphBlock::CopiedScalarArray>();
        const auto operands = *private_read_operands(fn, fn.blocks[cursor], *exit);
        copied->index = operands.index;
        copied->replacement = operands.replacement;
        copied->size = size;
        for (std::size_t i = 0; i < size; ++i) copied->cells[i] = heap_.element(ref, i);
        if (write) copied->transaction.emplace(std::span(copied->cells).first(size));
        // Fully initialized before enqueue; plain integer words only.
        candidate.private_read = PrivateArrayRead{*root, cursor, source.index, exit->result_slot, exit->resume,
                                               heap_.elements(ref).width, write};
        plan.graph = &image_.graphs[fn.blocks[cursor].graph];
        plan.block = cursor;
        plan.wires.resize(plan.graph->input_lanes);
        plan.inputs.assign(operands.inputs.begin(), operands.inputs.begin() + operands.input_count);
        plan.copied_read = std::move(copied);
        if (write) ++evidence.copied_private_write_packets;
        else ++evidence.copied_private_read_packets;
        return true;
    }

    struct PrivateArenaRegion {
        std::uint64_t token;
        std::uint64_t collection;
        std::size_t owner_depth;
        std::uint32_t allocation;
        bool entering;
    };

    const nvr::Exit* private_region_array_exit(const nvr::Function& fn, std::uint32_t cursor) const {
        if (cursor >= fn.blocks.size()) return nullptr;
        const auto& block = fn.blocks[cursor];
        if (block.graph >= image_.graphs.size() || block.exits.size() != 1 || !block.inputs.empty() ||
            image_.graphs[block.graph].input_lanes || !image_.graphs[block.graph].nodes.empty() ||
            !image_.graphs[block.graph].outputs.empty()) return nullptr;
        const auto& exit = block.exits.front();
        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::RegionCollection ||
            exit.poll || !exit.assignments.empty() || exit.arguments.size() < 2 ||
            exit.arguments.size() > WorkerArrayArena::max_cells + 1 || exit.resume >= fn.blocks.size() ||
            exit.result_slot >= fn.frame_types.size() || fn.frame_types[exit.result_slot] != exit.immediate ||
            exit.immediate >= image_.types.size()) return nullptr;
        const auto& array = type(exit.immediate);
        if (array.kind != nvr::TypeKind::Array || !detached_scalar(array.reference) ||
            type(array.reference).kind == nvr::TypeKind::Bool) return nullptr;
        const auto& token = exit.arguments.front();
        if (token.kind != nvr::ValueKind::Slot || token.index >= fn.frame_types.size() ||
            fn.frame_types[token.index] != token.type) return nullptr;
        for (const auto& argument : std::span(exit.arguments).subspan(1)) {
            if (argument.kind == nvr::ValueKind::Lanes || argument.type != array.reference ||
                !scalar_operand(fn, argument, 0)) return nullptr;
        }
        return &exit;
    }

    bool prepare_worker_region_array(const nvr::Function& fn, std::uint32_t cursor,
                                     const FrameStack& frames, ScalarCandidate& candidate,
                                     ScalarGraphBlock& plan) {
        if (candidate.arena_region || cursor >= fn.blocks.size()) return false;
        auto allocation = cursor;
        const auto* exit = private_region_array_exit(fn, cursor);
        const nvr::Exit* enter = nullptr;
        if (!exit) {
            // Lowering often emits a RegionCollection directly after
            // EnterRegion, with no scheduling poll between them. Allow the
            // worker to prepare bytes before the reference EnterRegion, but
            // never let it create, read, or predict a managed region token.
            const auto& entry = fn.blocks[cursor];
            if (entry.graph >= image_.graphs.size() || entry.exits.size() != 1 || !entry.inputs.empty())
                return false;
            const auto& graph = image_.graphs[entry.graph];
            if (graph.input_lanes || !graph.nodes.empty() || !graph.outputs.empty()) return false;
            enter = &entry.exits.front();
            if (enter->kind != nvr::ExitKind::State || enter->operation != nvr::StateOp::EnterRegion ||
                enter->poll || !enter->arguments.empty() || !enter->assignments.empty()) return false;
            allocation = enter->resume;
            exit = private_region_array_exit(fn, allocation);
            if (!exit || enter->result_slot != exit->arguments.front().index) return false;
            for (const auto& operand : std::span(exit->arguments).subspan(1))
                if (operand.kind == nvr::ValueKind::Slot && operand.index == enter->result_slot) return false;
        }

        std::uint64_t token = 0;
        if (!enter) {
            const auto slot = exit->arguments.front().index;
            const auto frame = frames.size() - 1;
            if (!frames.initialized(frame)[slot]) return false;
            token = frames.slots(frame)[slot];
            const auto region = std::ranges::find_if(frames.regions, [=](const auto& region) {
                return region.token == token;
            });
            if (token == 0 || token == nvr::static_region_token ||
                region == frames.regions.end() || region->depth != frames.size()) return false;
        }
        auto build = std::make_unique<ScalarGraphBlock::RegionArrayBuild>();
        build->type = exit->immediate;
        build->width = collection_width(exit->immediate);
        build->size = exit->arguments.size() - 1;
        for (std::size_t i = 0; i < build->size; ++i)
            build->words[i] = *scalar_operand(fn, exit->arguments[i + 1], 0);
        candidate.arena_region = PrivateArenaRegion{token, collections_, frames.size(), allocation, enter != nullptr};
        plan.graph = &image_.graphs[fn.blocks[cursor].graph];
        plan.block = cursor;
        plan.region_array = std::move(build);
        ++limits_.scalar_pair_evidence->worker_region_arrays_issued;
        return true;
    }

    bool capture_scalar_candidate(std::uint64_t id, ScalarCandidate& candidate, unsigned budget_share = 2) {
        const auto& task = scheduler_->tasks.at(id);
        const auto& frames = task.continuation.suspended();
        if (id == 0 || task.state != TaskState::Runnable || frames.empty() ||
            task.close_on_wake || task.deferred_fault || !frames.hooks.empty()) return false;
        const auto depth = frames.size();
        const auto& frame = frames.header(depth - 1);
        if (frame.function >= image_.functions.size()) return false;
        const auto& fn = image_.functions[frame.function];
        if (fn.frame_types.size() > ScalarSliceJob::max_slots) return false;
        auto& job = candidate.job;
        job.prepared = 0;
        const auto budget = std::min({static_cast<std::uint64_t>(ScalarSliceJob::max_blocks),
                                      frames.remaining_steps(), (limits_.max_steps - steps_) / budget_share});
        if (budget == 0) return false;
        auto& evidence = *limits_.scalar_pair_evidence;
        const bool verify_roots = evidence.queued_workers != 0 && evidence.verify_task_heap_permits;
        const auto capture_permit = [&] {
            candidate.heap_permit = task_heap_permit(id, frames, false);
            if (!candidate.heap_permit) {
                ++evidence.private_root_refusals;
                return false;
            }
            if (candidate.heap_permit->count) ++evidence.private_root_packets;
            return true;
        };
        const bool copied_access = verify_roots &&
            (evidence.verify_copied_private_reads || evidence.verify_copied_private_writes);
        const bool region_arenas = verify_roots && evidence.verify_worker_region_arenas;
        if (copied_access && !capture_permit()) return false;
        const auto prepare = [&](std::uint32_t cursor, ScalarGraphBlock& plan) {
            return prepare_scalar_block(fn, cursor, plan) ||
                   (copied_access && prepare_private_array_read(fn, cursor, frames, candidate, plan)) ||
                   (region_arenas && prepare_worker_region_array(fn, cursor, frames, candidate, plan));
        };
        if (!prepare(frame.block, job.blocks[0])) return false;
        job.prepared = 1;
        // A small breadth-first bound keeps budget and packet size finite
        // even when the image loops or has several eligible branches.
        for (std::size_t i = 0; i < job.prepared && job.prepared < budget; ++i) {
            const auto& plan = job.blocks[i];
            for (std::size_t e = 0; e < plan.exit_count && job.prepared < budget; ++e) {
                const auto resume = plan.exits[e].resume;
                if (resume == nvr::absent || job.included(resume)) continue;
                if (prepare(resume, job.blocks[job.prepared])) ++job.prepared;
            }
        }
        for (std::size_t i = 0; i < fn.frame_types.size(); ++i) {
            job.initialized[i] = detached_scalar(fn.frame_types[i]) && frames.initialized(depth - 1)[i];
            job.slots[i] = job.initialized[i] ? frames.slots(depth - 1)[i] : 0;
        }
        // An arena allocation does not consume any pre-existing managed
        // value. Its authority-only region proof and epoch are independent of
        // the copied read/write profile's proof of an existing cell's aliases.
        if (verify_roots && !candidate.heap_permit && !candidate.arena_region && !capture_permit()) return false;
        job.cursor = frame.block;
        candidate.task = id;
        candidate.depth = depth;
        candidate.function = frame.function;
        return true;
    }

    void prepare_scalar_pair(std::size_t position) {
        const auto& ready = scheduler_->runnable;
        const auto claimed = ready[position];
        if (scalar_pair_) {
            for (auto& candidate : scalar_pair_->candidates) {
                if (candidate.tick != 0 && !candidate.consumed) candidate.consumed = true;
                if (!candidate.consumed && candidate.task == claimed) {
                    candidate.tick = scheduler_->ticks + 1;
                    return;
                }
            }
            if (std::ranges::any_of(scalar_pair_->candidates, [](const auto& c) { return !c.consumed; })) return;
            scalar_pair_.reset();
        }
        constexpr unsigned max_attempts = 64;
        constexpr unsigned max_pairs = 8;
        if (scalar_pool_retired_ || scalar_pair_attempts_ == max_attempts || scalar_pair_evaluations_ == max_pairs ||
            ready.size() < 2 || claimed == 0 ||
            steps_ >= limits_.max_steps || limits_.max_steps - steps_ < 2) return;
        ++scalar_pair_attempts_;
        try {
            auto pair = std::make_unique<ScalarPair>();
            if (!capture_scalar_candidate(claimed, pair->candidates[0])) return;
            bool captured = false;
            // A bounded scan of the existing runnable queue, never a
            // change to scheduling order or a claim on another task.
            for (std::size_t i = 0; i < std::min<std::size_t>(ready.size(), 8); ++i) {
                if (i != position && capture_scalar_candidate(ready[i], pair->candidates[1])) {
                    captured = true;
                    break;
                }
            }
            if (!captured) return;
            ++scalar_pair_evaluations_;
            if (!start_scalar_pool() ||
                !scalar_pool_->evaluate(pair->candidates[0].job, pair->candidates[1].job)) {
                stop_scalar_pool();
                return;
            }
            pair->candidates[0].tick = scheduler_->ticks + 1;
            ++limits_.scalar_pair_evidence->pairs;
            for (const auto& candidate : pair->candidates)
                limits_.scalar_pair_evidence->blocks_evaluated += static_cast<unsigned>(candidate.job.evaluated);
            scalar_pair_ = std::move(pair);
        } catch (const std::bad_alloc&) {
            // Optional detached evaluation consumed no language budget and
            // changed no task. Fall back to the reference evaluator.
        }
    }

    bool start_scalar_pool() {
        if (scalar_pool_) return true;
        if (scalar_pool_retired_) return false;
        scalar_pool_ = std::make_unique<ScalarGraphPool>();
        const auto started = scalar_pool_->start(limits_.scalar_pair_evidence->simulate_startup_failure_after);
        limits_.scalar_pair_evidence->workers_started += scalar_pool_->starts();
        return started;
    }

    void stop_scalar_pool() {
        if (!scalar_pool_) return;
        scalar_pool_->stop();
        limits_.scalar_pair_evidence->workers_stopped += scalar_pool_->stops();
        scalar_pool_.reset();
        scalar_pool_retired_ = true;
    }

    void prepare_queued_scalars(std::size_t position) {
        auto& evidence = *limits_.scalar_pair_evidence;
        if (!queued_scalars_) {
            try {
                queued_scalars_ = std::make_unique<QueuedScalarState>();
            } catch (const std::bad_alloc&) {
                return;
            }
        }
        auto& queued = *queued_scalars_;
        const auto& ready = scheduler_->runnable;
        const auto id = ready[position];
        queued.claim.reset();
        for (auto& pending : queued.pending) {
            if (!pending || pending->candidate.task != id) continue;
            const auto& task = scheduler_->tasks.at(id);
            auto job = queued.pool->claim(pending->ticket, !cancelled(task.context));
            if (job) {
                auto& claim = queued.claim.emplace(std::move(pending->candidate));
                claim.job = std::move(*job);
                claim.tick = scheduler_->ticks + 1;
            }
            pending.reset();
            break;
        }
        constexpr unsigned max_attempts = 64;
        constexpr unsigned max_jobs = 32;
        if (queued.retired || ready.size() < 2 || steps_ >= limits_.max_steps ||
            scalar_pair_attempts_ == max_attempts || queued.admitted == max_jobs) return;

        // Submit ahead of other ordinary runnable tasks. Do not dispatch
        // them or change their queue positions. The selected task can run
        // immediately after publication without waiting for these jobs.
        for (std::size_t i = 0; i < std::min<std::size_t>(ready.size(), 16) &&
             queued.admitted < max_jobs && scalar_pair_attempts_ < max_attempts; ++i) {
            if (i == position || ready[i] == 0 || cancelled(scheduler_->tasks.at(ready[i]).context)) continue;
            if (std::ranges::any_of(queued.pending, [&](const auto& pending) {
                    return pending && pending->candidate.task == ready[i];
                })) continue;
            auto available = std::ranges::find_if(queued.pending, [](const auto& p) { return !p; });
            if (available == queued.pending.end()) break;
            ++scalar_pair_attempts_;
            try {
                ScalarCandidate candidate;
                if (!capture_scalar_candidate(ready[i], candidate, evidence.queued_workers)) continue;
                if (!queued.pool) {
                    queued.pool = std::make_unique<QueuedScalarPool>(evidence);
                    const auto ok = queued.pool->start(evidence.simulate_startup_failure_after);
                    evidence.workers_started += queued.pool->starts();
                    if (!ok) {
                        stop_queued_scalars();
                        return;
                    }
                }
                auto job = std::make_unique<ScalarSliceJob>(std::move(candidate.job));
                if (auto ticket = queued.pool->submit(std::move(job))) {
                    available->emplace(QueuedScalarClaim{*ticket, std::move(candidate)});
                    ++queued.admitted;
                    ++evidence.queued_jobs;
                } else {
                    break;
                }
            } catch (const std::bad_alloc&) {
                // The existing queued jobs remain independently owned.
                break;
            }
        }
        if (queued.pool) queued.pool->release_initial_wave();
    }

    void stop_queued_scalars() {
        if (!queued_scalars_ || !queued_scalars_->pool) return;
        auto& queued = *queued_scalars_;
        queued.pool->stop();
        auto& evidence = *limits_.scalar_pair_evidence;
        evidence.workers_stopped += queued.pool->stops();
        evidence.blocks_evaluated += queued.pool->evaluated();
        evidence.acquired_jobs += queued.pool->acquired();
        evidence.late_jobs += queued.pool->late();
        evidence.peak_worker_leases = std::max(evidence.peak_worker_leases, queued.pool->peak());
        queued.pool.reset();
        queued.retired = true;
        for (auto& pending : queued.pending) pending.reset();
    }

    ScalarCandidate* claimed_scalar_candidate() {
        if (queued_scalars_ && queued_scalars_->claim) {
            auto& claim = *queued_scalars_->claim;
            if (!claim.consumed && claim.task == scheduler_->current && claim.tick == scheduler_->ticks)
                return &claim;
        }
        if (!scalar_pair_) return nullptr;
        for (auto& candidate : scalar_pair_->candidates)
            if (!candidate.consumed && candidate.task == scheduler_->current &&
                candidate.tick == scheduler_->ticks) return &candidate;
        return nullptr;
    }

    bool scalar_candidate_matches(const ScalarCandidate& candidate, const ScalarGraphBlock& block,
                                  const nvr::Graph& graph) {
        const auto frame = frames_.back();
        if (&graph != block.graph || frames_.size() != candidate.depth || frame.function != candidate.function ||
            frame.block != block.block ||
            !std::equal(inputs_.begin(), inputs_.begin() + graph.input_lanes, block.wires.begin())) return false;
        if (candidate.arena_region && candidate.arena_region->collection != collections_) return false;
        if (candidate.heap_permit) {
            const auto& prior = *candidate.heap_permit;
            auto& evidence = *limits_.scalar_pair_evidence;
            std::optional<TaskHeapPermit> current;
            if (prior.collection == collections_ && prior.task == scheduler_->current) {
                try { current = task_heap_permit(prior.task, frames_, true); }
                catch (const std::bad_alloc&) { /* decline, keep the reference step authoritative */ }
            }
            if (!current || !std::ranges::equal(std::span(prior.roots).first(prior.count),
                    std::span(current->roots).first(current->count), same_task_root)) {
                if (prior.count) {
                    ++evidence.private_root_expirations;
                    if (prior.collection != collections_) ++evidence.private_root_gc_expirations;
                }
                return false;
            }
            if (prior.count) ++evidence.private_root_matches;
        }
        return true;
    }

    void bind_entered_arena(ScalarCandidate& candidate, ScalarGraphBlock& plan) {
        // The reference EnterRegion has just committed on this task. No
        // state effect was performed by a worker. Bind the only newly-created
        // authority-owned region to the arena before the following VM step.
        auto& owner = *candidate.arena_region;
        const auto frame = frames_.back();
        if (owner.owner_depth != frames_.size() || owner.allocation != frame.block ||
            candidate.tick != scheduler_->ticks || candidate.task != scheduler_->current) return;
        const auto& fn = image_.functions[frame.function];
        const auto* exit = private_region_array_exit(fn, frame.block);
        if (!exit || !frame.initialized[exit->arguments.front().index] || frames_.regions.empty()) return;
        const auto token = frame.slots[exit->arguments.front().index];
        const auto& region = frames_.regions.back();
        if (!token || token == nvr::static_region_token || token != region.token ||
            region.depth != owner.owner_depth || !region.handles.empty()) return;
        owner.token = token;
        owner.entering = false;
        plan.block = owner.allocation;
        plan.graph = &image_.graphs[fn.blocks[owner.allocation].graph];
        candidate.consumed = false;
    }

    bool apply_worker_region_array(const ScalarCandidate& candidate, const ScalarGraphBlock& plan) {
        if (!candidate.arena_region || !plan.region_array) return false;
        auto frame = frames_.back();
        const auto& fn = image_.functions[frame.function];
        const auto* exit = private_region_array_exit(fn, frame.block);
        if (!exit) return false;
        const auto& owner = *candidate.arena_region;
        if (owner.entering || owner.allocation != frame.block ||
            plan.region_array->size != exit->arguments.size() - 1) return false;
        const auto token_slot = exit->arguments.front().index;
        if (!frame.initialized[token_slot] || frame.slots[token_slot] != owner.token ||
            owner.owner_depth != frames_.size() || !std::ranges::any_of(frames_.regions, [&](const auto& region) {
                return region.token == owner.token && region.depth == owner.owner_depth;
            })) return false;

        auto& build = *plan.region_array;
        std::array<std::uint64_t, WorkerArrayArena::max_cells> expected;
        for (std::size_t i = 0; i < build.size; ++i) {
            const auto operand = *scalar_operand(fn, exit->arguments[i + 1], 0);
            if (operand.kind == nvr::ValueKind::Slot && !frame.initialized[operand.index]) return false;
            expected[i] = operand.kind == nvr::ValueKind::Slot ? frame.slots[operand.index] : operand.constant;
        }
        const auto values = std::span(expected).first(build.size);
        const auto width = collection_width(exit->immediate);
        std::uint64_t handle = 0;
        if (width == ElementWidth::W8) {
            auto parcel = build.arena.take_wide(exit->immediate, values);
            if (!parcel) return false;
            active_block_ = nullptr;
            handle = materialize_region_collection<true>(owner.token, build.size, [&] {
                return heap_.adopt_wide_array(std::move(*parcel));
            });
            ++limits_.scalar_pair_evidence->worker_region_arrays_adopted;
            if (build.arena.resumed_wide()) ++limits_.scalar_pair_evidence->worker_region_arrays_resumed;
        } else {
            auto item = build.arena.take(exit->immediate, width, values);
            if (!item) return false;
            active_block_ = nullptr;
            handle = materialize_region_collection(owner.token, build.size, [&] {
                return heap_.create(std::move(*item));
            });
        }
        write_result(frame, exit->result_slot, handle);
        frame.block = exit->resume;
        ++limits_.scalar_pair_evidence->worker_region_arrays_committed;
        return true;
    }

    bool apply_private_array_read(const ScalarCandidate& candidate, const ScalarGraphBlock& plan) {
        if (!candidate.heap_permit || !candidate.private_read || !plan.copied_read ||
            !plan.copied_read->selected_value) return false;
        const auto& reservation = *candidate.private_read;
        auto& copied = *plan.copied_read;
        auto frame = frames_.back();
        const auto& fn = image_.functions[frame.function];
        const auto* exit = private_read_exit(fn, frame.block);
        if (!exit || frame.block != reservation.block || exit->arguments[0].index != reservation.source_slot ||
            exit->result_slot != reservation.result_slot || exit->resume != reservation.resume ||
            !frame.initialized[reservation.source_slot] ||
            frame.slots[reservation.source_slot] != reservation.owner.cell.handle ||
            !reservation.owner.cell.matches_live(heap_)) return false;
        // scalar_candidate_matches already revalidated ownership, all roots,
        // aliases, task identity and collection epoch on this serial owner.
        const auto ref = heap_.find(reservation.owner.cell.handle);
        const auto descriptors = private_read_operands(fn, fn.blocks[frame.block], *exit);
        if (!descriptors || reservation.write != (exit->operation == nvr::StateOp::WriteElement)) return false;
        const auto read_scalar = [&](const ScalarOperand& operand) -> std::optional<std::uint64_t> {
            if (operand.kind == nvr::ValueKind::Slot) {
                if (!frame.initialized[operand.index]) return std::nullopt;
                return frame.slots[operand.index];
            }
            if (operand.kind == nvr::ValueKind::Constant) return operand.constant;
            return std::nullopt;
        };
        const auto index = read_scalar(descriptors->index);
        if (!index || *index != copied.selected_index || heap_.length(ref) != copied.size ||
            heap_.elements(ref).width != reservation.storage_width || *index >= copied.size ||
            heap_.element(ref, static_cast<std::size_t>(*index)) != *copied.selected_value)
            return false;

        if (reservation.write) {
            if (!descriptors->replacement || !copied.transaction || argument_scratch_.capacity() < 3) return false;
            const auto expected = read_scalar(*descriptors->replacement);
            if (!expected) return false;
            auto& transaction = *copied.transaction;
            auto& evidence = *limits_.scalar_pair_evidence;
            const bool corrupted = evidence.verify_reject_first_private_transaction &&
                !evidence.private_transaction_rejections && transaction.verify_corrupt_unwritten_word();
            // No authority yield and no allocation before execution of the
            // reference write. The worker-owned scratch and the live heap
            // cannot alias, even if the reference write later widens storage.
            std::array<std::uint64_t, PrivateArrayTransaction::max_cells> current;
            for (std::size_t i = 0; i < copied.size; ++i) current[i] = heap_.element(ref, i);
            const auto replacement = transaction.consume(std::span(current).first(copied.size),
                static_cast<std::size_t>(*index), *expected);
            if (!replacement) {
                if (corrupted) ++evidence.private_transaction_rejections;
                return false;
            }
            // Publish using the canonical effect only at the recorded
            // serial turn. Heap metadata, widening and logging remain here.
            argument_scratch_.resize(3);
            argument_scratch_[0] = reservation.owner.cell.handle;
            argument_scratch_[1] = *index;
            argument_scratch_[2] = *replacement;
            active_block_ = nullptr;
            static_cast<void>(state(*exit, argument_scratch_));
            ++limits_.scalar_pair_evidence->copied_private_writes_committed;
        } else {
            active_block_ = nullptr;
            write_result(frame, reservation.result_slot, *copied.selected_value);
            ++limits_.scalar_pair_evidence->copied_private_reads_committed;
        }
        frame.block = reservation.resume;
        return true;
    }

    // A worker-prepared pure transition can be installed by the reference
    // owner instead of evaluating its exit again. No observable operation
    // (including a poll) is represented by this path.
    bool apply_scalar_transition(const ScalarGraphBlock& block) {
        if (block.proposed_exit == nvr::absent || block.proposed_exit >= active_block_->exits.size())
            return false;
        const auto& exit = active_block_->exits[block.proposed_exit];
        const auto& prepared = block.exits[block.proposed_exit];
        auto& evidence = *limits_.scalar_pair_evidence;
        auto resume = block.proposed_resume;
        if (evidence.verify_reject_first_transition && !evidence.rejected_transitions) {
            // Test the real validation boundary, not an unconditional
            // decline. The normal interpreter must then commit this block.
            resume ^= 1U;
        }
        if (exit.kind != nvr::ExitKind::Continue || exit.poll || !exit.arguments.empty() ||
            exit.resume != resume || exit.assignments.size() != prepared.assignments.size()) {
            ++evidence.rejected_transitions;
            return false;
        }
        auto frame = frames_.back();
        for (std::size_t i = 0; i < prepared.assignments.size(); ++i) {
            const auto& source = exit.assignments[i].value;
            if (prepared.assignments[i].first != exit.assignments[i].slot ||
                (source.kind == nvr::ValueKind::Slot &&
                 (!frame.initialized[source.index] || frame.slots[source.index] != block.writes[i].prior))) {
                ++evidence.rejected_transitions;
                return false;
            }
        }
        // All input and exit reads were checked against the same pre-state.
        // These scalar assignments cannot allocate, poll, trap, or touch the
        // heap. The caller already charged the ordinary step and call limit.
        active_block_ = nullptr;
        for (std::size_t i = 0; i < prepared.assignments.size(); ++i)
            write_result(frame, prepared.assignments[i].first, block.writes[i].value);
        frame.block = resume;
        ++evidence.worker_transitions;
        evidence.worker_writes += static_cast<unsigned>(prepared.assignments.size());
        return true;
    }

    // Run-local, authority-only permit. The receiver arrival tick is
    // unique across re-parks of this task; select adds its own exact generation.
    struct WorkerWakePermit {
        std::uint64_t handle, channel_number, arrival_tick;
        Waiter waiter;
        std::uint32_t block;
    };

    std::optional<std::uint64_t> wake_receiver_arrival(std::uint64_t handle, const Waiter& waiter) const {
        const auto found = scheduler_->tasks.find(waiter.task);
        if (found == scheduler_->tasks.end()) return std::nullopt;
        const auto& task = found->second;
        if (cancelled(task.context)) return std::nullopt;
        if (waiter.select_arm()) {
            if (!registered_selection(waiter)) return std::nullopt;
            const auto& arm = task.select[waiter.arm];
            if (arm.kind != nvr::SelectArm::Receive || arm.handle != handle) return std::nullopt;
        } else if (task.state != TaskState::Receiving || task.waiting_for != handle) {
            return std::nullopt;
        }
        return task.since_tick;
    }

    bool prepare_worker_channel_wake(const nvr::Function& fn, const FrameStack& frames, std::uint32_t cursor,
                                     ScalarGraphBlock& block, std::optional<WorkerWakePermit>& permit,
                                     std::optional<std::uint64_t> peeked_handle = {}) {
        if (cursor >= fn.blocks.size() || fn.blocks[cursor].exits.size() != 1) return false;
        const auto& exit = fn.blocks[cursor].exits[0];
        if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::ChannelSend ||
            exit.arguments.size() != 2 || exit.arguments[0].kind != nvr::ValueKind::Slot ||
            exit.result_slot == nvr::absent) return false;
        const auto& handle_source = exit.arguments[0];
        const auto depth = frames.size() - 1;
        if (handle_source.index >= fn.frame_types.size() ||
            !nvr::is_reference(type(fn.frame_types[handle_source.index]).kind) ||
            (!peeked_handle && !frames.initialized(depth)[handle_source.index])) return false;
        const auto handle = peeked_handle ? *peeked_handle : frames.slots(depth)[handle_source.index];
        const auto found = scheduler_->channels.find(handle);
        if (found == scheduler_->channels.end()) return false;
        const auto& channel = found->second;
        const auto& element = type(channel.type);
        if (channel.closed || channel.capacity != 0 || !channel.buffer.empty() ||
            !channel.senders.empty() || channel.receivers.empty() || element.kind != nvr::TypeKind::Signed ||
            element.width != 32 || exit.arguments[1].type != channel.type) return false;
        const auto& waiter = channel.receivers.front();
        const auto arrival = wake_receiver_arrival(handle, waiter);
        if (!arrival || !prepare_scalar_block(fn, cursor, block, true)) return false;
        const auto payload = scalar_operand(fn, exit.arguments[1], block.graph->outputs.size());
        if (!payload || payload->width != 32) return false;
        block.wake_payload = *payload;
        permit = WorkerWakePermit{handle, channel.number, *arrival, waiter, cursor};
        return true;
    }

    // A normal source-level send enters the standard-library wrapper at
    // a call poll. It loads its managed handle in a separate ReadField step.
    // Peek that field under the authority only to issue the waiter permit.
    // The detached prefix represents this empty graph without the handle;
    // the real ReadField still executes authoritatively at its normal step.
    bool prepare_worker_wake_wrapper(const nvr::Function& fn, const FrameStack& frames, std::uint32_t cursor,
                                     ScalarGraphBlock& prefix, ScalarGraphBlock& send,
                                     std::optional<WorkerWakePermit>& permit) {
        if (cursor >= fn.blocks.size()) return false;
        const auto& block = fn.blocks[cursor];
        if (!block.inputs.empty() || block.exits.size() != 1 || block.graph >= image_.graphs.size()) return false;
        const auto& graph = image_.graphs[block.graph];
        if (graph.input_lanes || !graph.outputs.empty() || !graph.nodes.empty()) return false;
        const auto& field = block.exits[0];
        if (field.kind != nvr::ExitKind::State || field.operation != nvr::StateOp::ReadField ||
            field.poll || !field.assignments.empty() || field.arguments.size() != 1 ||
            field.arguments[0].kind != nvr::ValueKind::Slot || field.resume >= fn.blocks.size() ||
            field.resume == cursor || field.result_slot == nvr::absent) return false;
        const auto& next = fn.blocks[field.resume];
        if (next.exits.size() != 1 || next.exits[0].arguments.size() != 2 ||
            next.exits[0].arguments[0].kind != nvr::ValueKind::Slot ||
            next.exits[0].arguments[0].index != field.result_slot) return false;
        const auto& source = field.arguments[0];
        const auto depth = frames.size() - 1;
        if (source.index >= fn.frame_types.size() || !frames.initialized(depth)[source.index] ||
            type(source.type).kind != nvr::TypeKind::Object) return false;
        const auto owner = heap_.find(frames.slots(depth)[source.index]);
        if (!owner || heap_.kind(owner) != EntryKind::Object || !compatible(owner, source.type) ||
            field.immediate >= heap_.field_count(owner) || !heap_.initialized(owner, field.immediate)) return false;
        if (!prepare_worker_channel_wake(fn, frames, field.resume, send, permit, heap_.field(owner, field.immediate)))
            return false;
        prefix.graph = &graph;
        prefix.block = cursor;
        prefix.exit_count = 1;
        prefix.exits[0].resume = field.resume;
        prefix.wake_read_prefix = true;
        return true;
    }

    bool commit_worker_channel_wake(const WorkerWakePermit& permit, const ScalarGraphBlock& block) {
        auto& evidence = *limits_.scalar_pair_evidence;
        if (!block.wake_value || *block.wake_value > UINT32_MAX || permit.block != block.block)
            return false;
        const auto fail = [&] {
            ++evidence.worker_channel_stale_permits;
            return false;
        };
        const auto& exit = active_block_->exits[0];
        const auto turn = reference_turn();
        auto frame = turn.frames.back();
        const auto handle_slot = exit.arguments[0].index;
        if (!frame.initialized[handle_slot] || frame.slots[handle_slot] != permit.handle ||
            cancelled(turn.task.context)) return fail();
        const auto found = scheduler_->channels.find(permit.handle);
        if (found == scheduler_->channels.end()) return fail();
        const auto& channel = found->second;
        if (channel.number != permit.channel_number || channel.closed || channel.capacity != 0 ||
            !channel.buffer.empty() || !channel.senders.empty() || channel.receivers.empty()) return fail();
        const auto& head = channel.receivers.front();
        const auto arrival = wake_receiver_arrival(permit.handle, head);
        if (head.task != permit.waiter.task || head.arm != permit.waiter.arm ||
            head.generation != permit.waiter.generation || arrival != permit.arrival_tick) return fail();
        const auto& value = *block.wake_payload;
        if (value.kind == nvr::ValueKind::Slot &&
            (!frame.initialized[value.index] || frame.slots[value.index] != *block.wake_value)) return fail();
        // The same authoritative turn owns both validation and the existing
        // Send/Receive/Wake/observe transaction. The optional replay check
        // at that FIFO boundary may reject, but cannot re-enter or mutate the VM.
        argument_scratch_.clear();
        argument_scratch_.push_back(permit.handle);
        argument_scratch_.push_back(*block.wake_value);
        assignment_scratch_.clear();
        check_scheduler_exit(exit, argument_scratch_, assignment_scratch_);
        active_block_ = nullptr;
        scheduler_exit(turn, exit, argument_scratch_);
        ++evidence.worker_channel_wakes;
        if (permit.waiter.select_arm()) ++evidence.worker_select_wakes;
        return true;
    }

    struct WorkerJoinPermit {
        std::uint64_t child, parent, scope, arrival_tick;
        std::size_t parent_scope;
        std::uint32_t destination;
    };
    struct PendingWorkerJoin {
        WorkerJoinPermit permit;
        std::uint64_t value;  // Detached signed-int32 bits, never a managed reference.
    };

    bool worker_join_matches(const WorkerJoinPermit& permit) const {
        const auto child = scheduler_->tasks.find(permit.child);
        const auto parent = scheduler_->tasks.find(permit.parent);
        if (child == scheduler_->tasks.end() || parent == scheduler_->tasks.end()) return false;
        const auto& sender = child->second;
        const auto& waiter = parent->second;
        return !sender.unjoinable && (sender.state == TaskState::Runnable || sender.state == TaskState::Running) &&
            sender.parent == permit.parent && sender.context == permit.scope && sender.parent_scope == permit.parent_scope && permit.parent_scope < waiter.scopes.size() &&
            waiter.scopes[permit.parent_scope].id == permit.scope && waiter.state == TaskState::Joining &&
            waiter.waiting_for == permit.child && waiter.since_tick == permit.arrival_tick &&
            waiter.join_slot == permit.destination && !waiter.continuation.suspended().empty();
    }

    std::optional<WorkerJoinPermit> prepare_worker_join(std::uint64_t id, const FrameStack& frames) {
        const auto& child = scheduler_->tasks.at(id);
        const auto& waiter = scheduler_->tasks.at(child.parent);
        if (frames.empty() || frames.size() > 2 || child.result_type == nvr::absent) return std::nullopt;
        const auto& result = type(child.result_type);
        if (result.kind != nvr::TypeKind::Signed || result.width != 32) return std::nullopt;
        const auto& top = frames.header(frames.size() - 1);
        if (top.boundary || image_.functions[top.function].result_type != child.result_type) return std::nullopt;
        if (frames.size() == 2) {
            // Recognize the actual compiler-generated child trampoline:
            // the inner scalar return's slot becomes the outer task result.
            // No poll, callback, heap, or other effect fits between them.
            const auto& caller = frames.header(0);
            const auto& fn = image_.functions[caller.function];
            if (caller.boundary || top.return_slot == nvr::absent || top.return_block >= fn.blocks.size() ||
                fn.result_type != child.result_type) return std::nullopt;
            const auto& block = fn.blocks[top.return_block];
            if (!block.inputs.empty() || block.exits.size() != 1 || block.graph >= image_.graphs.size())
                return std::nullopt;
            const auto& graph = image_.graphs[block.graph];
            const auto& exit = block.exits[0];
            if (graph.input_lanes || !graph.nodes.empty() || !graph.outputs.empty() ||
                exit.kind != nvr::ExitKind::Return || exit.poll || !exit.assignments.empty() ||
                exit.arguments.size() != 1 || exit.arguments[0].kind != nvr::ValueKind::Slot ||
                exit.arguments[0].index != top.return_slot || exit.arguments[0].type != child.result_type)
                return std::nullopt;
        }
        const WorkerJoinPermit permit{id, child.parent, child.context, waiter.since_tick,
                                      child.parent_scope, waiter.join_slot};
        if (!worker_join_matches(permit)) return std::nullopt;
        return permit;
    }

    bool prepare_worker_join_return(const nvr::Function& fn, std::uint32_t cursor, ScalarGraphBlock& plan) {
        if (cursor >= fn.blocks.size()) return false;
        const auto& block = fn.blocks[cursor];
        std::uint32_t result_exit = nvr::absent;
        for (std::uint32_t i = 0; i < block.exits.size(); ++i) {
            const auto& exit = block.exits[i];
            if (exit.poll) return false;
            if (exit.kind == nvr::ExitKind::Trap) continue;
            if (result_exit != nvr::absent || exit.kind != nvr::ExitKind::Return) return false;
            result_exit = i;
        }
        if (result_exit == nvr::absent || !prepare_scalar_block(fn, cursor, plan, false, true)) return false;
        const auto& argument = block.exits[result_exit].arguments[0];
        const auto value = scalar_operand(fn, argument, plan.graph->outputs.size());
        if (!value || argument.type != fn.result_type || value->width != 32) return false;
        plan.join_payload = *value;
        plan.join_exit = result_exit;
        return true;
    }

    bool can_install_worker_join(const WorkerJoinPermit& permit, const ScalarGraphBlock& block) {
        if (pending_worker_join_ || !block.join_value || *block.join_value > UINT32_MAX) return false;
        auto& evidence = *limits_.scalar_pair_evidence;
        auto validated = permit;
        if (evidence.verify_reject_first_worker_join && !evidence.worker_join_stale_permits)
            validated.arrival_tick ^= 1U;
        const auto frame = frames_.back();
        const auto& operand = *block.join_payload;
        if (!worker_join_matches(validated) ||
            (operand.kind == nvr::ValueKind::Slot &&
             (!frame.initialized[operand.index] || frame.slots[operand.index] != *block.join_value))) {
            ++evidence.worker_join_stale_permits;
            return false;
        }
        pending_worker_join_ = PendingWorkerJoin{validated, *block.join_value};
        ++evidence.worker_join_returns;
        return true;
    }

    // Extract only current-frame scalar data. The full frame stack goes
    // into authority-only escrow; the worker gets no references to it.
    bool capture_scalar_lease(std::uint64_t task, const FrameStack& frames, ScalarCandidate& candidate,
                              std::uint64_t allowance) {
        if (frames.empty() || !frames.hooks.empty() || task == 0 ||
            cancelled(scheduler_->tasks.at(task).context)) return false;
        const auto depth = frames.size();
        const auto& frame = frames.header(depth - 1);
        if (frame.function >= image_.functions.size()) return false;
        const auto& fn = image_.functions[frame.function];
        if (fn.frame_types.size() > ScalarSliceJob::max_slots) return false;
        bool non_scalar = false;
        for (std::size_t i = 0; i < fn.frame_types.size(); ++i)
            non_scalar |= frames.initialized(depth - 1)[i] && !detached_scalar(fn.frame_types[i]);
        const bool allow_wake = limits_.scalar_pair_evidence->worker_channel_wake;
        const bool allow_join = limits_.scalar_pair_evidence->worker_join_completion;
        if (allow_join && pending_worker_join_ && pending_worker_join_->permit.child == task) return false;
        if (non_scalar && !allow_wake && !allow_join) return false;
        auto join = allow_join ? prepare_worker_join(task, frames) : std::nullopt;
        if (allow_join && !join) return false;
        auto& job = candidate.job;
        const auto budget = std::min({static_cast<std::uint64_t>(ScalarSliceJob::max_blocks),
                                      frames.remaining_steps(), limits_.max_steps - steps_, allowance});
        if (!budget) return false;
        if (allow_wake) {
            if (budget >= 2 &&
                prepare_worker_wake_wrapper(fn, frames, frame.block, job.blocks[0], job.blocks[1], candidate.channel_wake)) {
                job.prepared = 2;
            } else if (prepare_worker_channel_wake(fn, frames, frame.block, job.blocks[0], candidate.channel_wake)) {
                job.prepared = 1;
            } else {
                return false;
            }
        } else {
            const auto prepare = [&](std::uint32_t block, ScalarGraphBlock& plan) {
                if (join && !candidate.worker_join && prepare_worker_join_return(fn, block, plan)) {
                    candidate.worker_join = join;
                    return true;
                }
                return prepare_scalar_block(fn, block, plan) && !plan.contains_poll;
            };
            if (!prepare(frame.block, job.blocks[0])) return false;
            job.prepared = 1;
            for (std::size_t i = 0; i < job.prepared && job.prepared < budget; ++i) {
                const auto& plan = job.blocks[i];
                for (std::size_t e = 0; e < plan.exit_count && job.prepared < budget; ++e) {
                    const auto resume = plan.exits[e].resume;
                    if (resume == nvr::absent || job.included(resume)) continue;
                    if (prepare(resume, job.blocks[job.prepared])) ++job.prepared;
                }
            }
        }
        if (allow_join && !candidate.worker_join) return false;
        // The worker sees only the scalar operand. Actual wrapper/channel
        // references are retained by the authority's original frame roots.
        for (std::size_t i = 0; i < fn.frame_types.size(); ++i) {
            job.initialized[i] = detached_scalar(fn.frame_types[i]) && frames.initialized(depth - 1)[i];
            job.slots[i] = job.initialized[i] ? frames.slots(depth - 1)[i] : 0;
        }
        job.cursor = frame.block;
        candidate.task = task;
        candidate.tick = scheduler_->ticks;
        candidate.depth = depth;
        candidate.function = frame.function;
        return true;
    }

    bool start_exclusive_scalar_pool() {
        if (exclusive_scalar_pool_) return true;
        if (exclusive_scalar_retired_) return false;
        auto& observed = *limits_.scalar_pair_evidence;
        ScalarPairEvidence options;
        options.queued_workers = 1;
        options.verify_wait_for_result = true;
        options.verify_scalar_claim_isolation = observed.verify_scalar_claim_isolation;
        options.yield_overlapping_scalar_prefixes = options.verify_scalar_claim_isolation;
        exclusive_scalar_pool_ = std::make_unique<QueuedScalarPool>(options);
        const auto ok = exclusive_scalar_pool_->start(observed.simulate_startup_failure_after);
        observed.workers_started += exclusive_scalar_pool_->starts();
        if (!ok) stop_exclusive_scalar_pool();
        return ok;
    }

    void stop_exclusive_scalar_pool() {
        if (overlapping_escrows_) stop_overlapping_escrows();
        auto* evidence = limits_.scalar_pair_evidence;
        if (dual_escrow_) {
            if (dual_escrow_->pool) {
                dual_escrow_->pool->stop();
                evidence->workers_stopped += dual_escrow_->pool->stops();
            }
            if (dual_escrow_->awaiting) {
                ++evidence->leases_settled;
                ++evidence->secondary_frames_discarded;
                evidence->steps_returned += static_cast<unsigned>(dual_escrow_->awaiting->candidate.job.prepared);
            }
            dual_escrow_.reset();
            exclusive_scalar_retired_ = true;
        }
        if (!exclusive_scalar_pool_) return;
        exclusive_scalar_pool_->stop();
        evidence->workers_stopped += exclusive_scalar_pool_->stops();
        evidence->scalar_legacy_attempts_rejected += exclusive_scalar_pool_->rejected_legacy();
        evidence->scalar_old_same_worker_claims_rejected += exclusive_scalar_pool_->rejected_stale_same_worker();
        exclusive_scalar_pool_.reset();
        exclusive_scalar_retired_ = true;
    }

    std::optional<Event> run_exclusive_scalar_lease(std::vector<std::int64_t>& scratch,
                                                    std::uint64_t allowance, bool& progressed) {
        constexpr unsigned max_leases = 16;
        const auto& profile = *limits_.scalar_pair_evidence;
        const auto max_attempts = (profile.worker_channel_wake || profile.worker_join_completion) ? 16'384U : 64U;
        if (exclusive_scalar_retired_ || exclusive_leases_ == max_leases ||
            exclusive_attempts_ == max_attempts || !scheduler_ || scheduler_->current == 0 ||
            steps_ >= limits_.max_steps) return std::nullopt;
        ++exclusive_attempts_;
        ScalarCandidate candidate;
        std::unique_ptr<ScalarSliceJob> job;
        try {
            if (!capture_scalar_lease(scheduler_->current, frames_, candidate, allowance) ||
                !start_exclusive_scalar_pool())
                return std::nullopt;
            job = std::make_unique<ScalarSliceJob>(std::move(candidate.job));
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        const auto reserved = static_cast<unsigned>(job->prepared);
        auto& observed = *limits_.scalar_pair_evidence;
        // While escrow owns the real stack, the authority has no active
        // frames. There are no observer, interpreter, GC or provider entries
        // until the matching coordinator ticket has returned ownership.
        {
            ScalarFrameEscrow fence(frames_);
            bool issued = false;
            try {
                const auto ticket = exclusive_scalar_pool_->submit(std::move(job));
                if (!ticket) {
                    stop_exclusive_scalar_pool();
                    return std::nullopt;
                }
                ++exclusive_leases_;
                ++observed.leases_issued;
                observed.steps_reserved += reserved;
                issued = true;
                job = exclusive_scalar_pool_->claim(*ticket, true);
                if (!job) stop_exclusive_scalar_pool();
            } catch (const std::system_error&) {
                // Settle any in-flight ticket before returning the stack,
                // even on a native synchronization failure.
                stop_exclusive_scalar_pool();
                if (issued) {
                    ++observed.leases_settled;
                    observed.steps_returned += reserved;
                }
                return std::nullopt;
            }
        }
        if (!job) {
            ++observed.leases_settled;
            observed.steps_returned += reserved;
            return std::nullopt;
        }
        return settle_exclusive_prefix(candidate, *job, scratch, allowance, progressed);
    }

    std::optional<Event> settle_exclusive_prefix(ScalarCandidate& candidate, ScalarSliceJob& job,
                                                std::vector<std::int64_t>& scratch, std::uint64_t allowance,
                                                bool& progressed, bool secondary = false) {
        auto& observed = *limits_.scalar_pair_evidence;
        const auto reserved = static_cast<unsigned>(job.prepared);
        const auto start_steps = steps_;
        ++observed.leases_settled;
        const auto settle_credits = [&] {
            const auto charged = static_cast<unsigned>(steps_ - start_steps);
            observed.steps_retired += charged;
            observed.steps_returned += reserved - charged;
            if (secondary) {
                observed.secondary_steps_retired += charged;
                if (!charged) ++observed.secondary_frames_discarded;
            }
        };
        const auto available = std::min({static_cast<std::uint64_t>(job.evaluated), allowance,
                                         frames_.remaining_steps(),
                                         limits_.max_steps - std::min(steps_, limits_.max_steps)});
        if (available == 0 || (secondary && cancelled(current_task().context))) {
            if (secondary && cancelled(current_task().context)) {
                if (candidate.channel_wake) ++observed.worker_channel_cancelled_leases;
                if (candidate.worker_join) ++observed.worker_join_cancelled_leases;
            }
            settle_credits();
            return std::nullopt;
        }
        progressed = true;
        observed.blocks_evaluated += static_cast<unsigned>(job.evaluated);
        time_as(TierTimes::Category::Tier0);
        try {
            for (std::size_t i = 0; i < available; ++i) {
                prepare_step(false);  // Retire a reserved credit at the same logical boundary.
                const auto& graph = image_.graphs[active_block_->graph];
                const auto& block = job.blocks[job.execution_order[i]];
                std::optional<Event> event;
                const auto frame = frames_.back();
                if (candidate.task != scheduler_->current || candidate.tick != scheduler_->ticks ||
                    candidate.depth != frames_.size() || candidate.function != frame.function ||
                    block.block != frame.block || block.graph != &graph ||
                    !std::equal(inputs_.begin(), inputs_.begin() + graph.input_lanes, block.wires.begin())) {
                    // Settle the current real step through the ordinary
                    // evaluator and discard the rest of the returned lease.
                    event = finish_reference_step(scratch, false);
                    if (event && event->kind == Event::Kind::Trapped) ++observed.terminal_lease_traps;
                    settle_credits();
                    return event;
                }
                ++observed.blocks_committed;
                if (block.failed) {
                    event = fail_step(*block.failed);
                } else if (block.join_value && candidate.worker_join &&
                           can_install_worker_join(*candidate.worker_join, block)) {
                    const std::array value{*block.join_value};
                    active_block_ = nullptr;
                    event = return_from_frame(value);
                } else if (block.wake_payload && candidate.channel_wake &&
                           commit_worker_channel_wake(*candidate.channel_wake, block)) {
                    // Exactly one ordinary channel wake retired at this step.
                } else if (block.wake_read_prefix || !apply_scalar_transition(block)) {
                    auto outputs = lanes(outputs_, graph.outputs.size());
                    for (std::size_t k = 0; k < graph.outputs.size(); ++k)
                        outputs[k] = block.wires[graph.outputs[k]];
                    event = finish_active_step();
                }
                if (event) {
                    if (event->kind == Event::Kind::Trapped) ++observed.terminal_lease_traps;
                    settle_credits();
                    return event;
                }
            }
        } catch (const Fault& failure) {
            ++observed.terminal_lease_traps;
            settle_credits();
            return trap(failure);
        }
        settle_credits();
        return std::nullopt;
    }

    // Immutable authority-owned IDs, not frames or Heap::Ref. Kept in
    // stable slots until the exact sender's authority frame is restored.
    // A ticket is run-local and nonreused even when a slot is reused.
    static constexpr std::size_t max_escrow_root_packets = 8;
    static constexpr unsigned max_resident_graph_hold_steps = 32;
    static constexpr std::size_t max_escrow_frames = 16;
    static constexpr std::size_t max_escrow_slots = 512;
    struct EscrowRootKey {
        std::uint64_t task;
        std::uint64_t generation;
        std::uint64_t serial;
        std::size_t slot;
        bool operator==(const EscrowRootKey&) const = default;
    };

    struct EscrowRootPacket {
        static constexpr std::size_t max_roots = 128;
        EscrowRootKey key{};
        std::uint64_t registered_collection = 0;
        std::size_t frame_depth = 0;
        std::uint32_t function = 0;
        std::uint32_t block = 0;
        std::array<ManagedRoot, max_roots> roots{};
        std::array<bool, max_roots> region_owned{};
        std::size_t count = 0;
    };

    std::optional<EscrowRootPacket> capture_escrow_roots(EscrowRootKey key, const FrameStack& frames) {
        if (frames.empty() || frames.size() > max_escrow_frames || frames.regions.size() > max_escrow_frames)
            return std::nullopt;
        std::size_t slots = 0;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto size = image_.functions[frames.header(i).function].frame_types.size();
            if (size > max_escrow_slots - slots) return std::nullopt;
            slots += size;
        }
        EscrowRootPacket packet;
        packet.key = key;
        packet.registered_collection = collections_;
        packet.frame_depth = frames.size();
        packet.function = frames.header(frames.size() - 1).function;
        packet.block = frames.header(frames.size() - 1).block;
        struct Invalid {};
        const auto add = [&](std::uint64_t handle, bool region_owned) {
            if (handle == 0) return;
            if (packet.count == packet.max_roots) throw Invalid{};
            const auto ref = heap_.find(handle);
            if (!ref) {
                // Ordinary destroyed aliases remain stale; never pin or
                // resurrect them. Region records themselves must be live.
                if (region_owned || handle > heap_.last_handle()) throw Invalid{};
                return;
            }
            if (region_owned && !heap_.in_region(ref)) throw Invalid{};
            packet.roots[packet.count] = {handle, heap_.type(ref), heap_.kind(ref)};
            packet.region_owned[packet.count++] = region_owned;
        };
        try {
            verify_frame_root_plan(frames);
            visit_frame_roots(frames, [&](auto handle) { add(handle, false); });
            for (const auto& region : frames.regions)
                for (const auto handle : region.handles) add(handle, true);
        } catch (const Invalid&) {
            return std::nullopt;
        }
        return packet;
    }

    struct ReadOperandPlan {
        std::uint32_t source;
        std::uint32_t type;
        ScalarOperand index;
    };

    static std::optional<std::uint64_t> resolve_scalar_slot(const FrameStack& frames, ScalarOperand operand) {
        if (operand.kind == nvr::ValueKind::Constant) return operand.constant;
        const auto top = frames.size() - 1;
        if (operand.kind != nvr::ValueKind::Slot || !frames.initialized(top)[operand.index])
            return std::nullopt;
        return frames.slots(top)[operand.index];
    }

    static std::optional<std::array<std::uint64_t, 2>> resolve_frame_read(
            const FrameStack& frames, ReadOperandPlan plan) {
        const auto top = frames.size() - 1;
        if (!frames.initialized(top)[plan.source]) return std::nullopt;
        if (const auto index = resolve_scalar_slot(frames, plan.index))
            return std::array{frames.slots(top)[plan.source], *index};
        return std::nullopt;
    }

    struct DualLiveReadBarrier {
        std::mutex mutex;
        std::condition_variable ready;
        unsigned entered = 0;
        unsigned released = 0;
        bool stop_epoch_announced = false;
        bool stopped = false;

        bool rendezvous() {
            std::unique_lock lock(mutex);
            if (stopped) return false;
            if (++entered == 2) ready.notify_all();
            else ready.wait(lock, [&] { return entered == 2 || stopped; });
            return !stopped;
        }

        bool await_collection_epoch() {
            std::unique_lock lock(mutex);
            if (stopped) return false;
            if (++released == 2) ready.notify_all();
            ready.wait(lock, [&] { return stop_epoch_announced || stopped; });
            return !stopped;
        }

        bool await_released_borrows() {
            std::unique_lock lock(mutex);
            ready.wait(lock, [&] { return released == 2 || stopped; });
            return !stopped;
        }

        void announce_stop_epoch() {
            std::lock_guard lock(mutex);
            stop_epoch_announced = true;
            ready.notify_all();
        }

        void abort() {
            std::lock_guard lock(mutex);
            stopped = true;
            ready.notify_all();
        }
    };

    struct FutureHeapRead {
        std::uint64_t task;
        std::uint64_t tick; // The immediately following ordinary choice.
        std::uint64_t collection;
        std::size_t depth;
        std::uint32_t function;
        std::uint32_t block;
        std::uint32_t array_type;
        std::array<std::uint64_t, 2> args;
        std::uint64_t value;
    };

    void discard_future_heap_read() {
        if (!future_heap_read_) return;
        future_heap_read_.reset();
        ++limits_.worker_heap_read_evidence->paired_secondary_discarded;
    }

    std::optional<std::uint64_t> consume_future_heap_read(const ReferenceTurn& turn,
                const nvr::Exit& exit, std::span<const std::uint64_t> args) {
        if (!future_heap_read_) return std::nullopt;
        const auto& pending = *future_heap_read_;
        const auto frame = turn.frames.back();
        if (pending.task != turn.id || pending.tick != scheduler_->ticks ||
            pending.collection != collections_ || pending.depth != turn.frames.size() ||
            pending.function != frame.function || pending.block != frame.block ||
            pending.array_type != exit.arguments[0].type ||
            pending.args != std::array{args[0], args[1]}) {
            discard_future_heap_read();
            return std::nullopt;
        }
        const auto value = pending.value;
        future_heap_read_.reset();
        ++limits_.worker_heap_read_evidence->paired_secondary_commits;
        return value;
    }

    static bool permits_heap_read(const TaskHeapPermit& permit, ReadOperandPlan plan, std::uint64_t handle) {
        return std::ranges::any_of(std::span(permit.roots).first(permit.count), [&](const auto& root) {
            return root.cell.handle == handle && root.cell.heap_type == plan.type &&
                   root.cell.kind == EntryKind::Array;
        });
    }

    // At this proof-only boundary there is no unfinished allocation, host
    // transaction or non-worker mutator. Derive the complete ordinary root
    // set from the serial collector's canonical sources, with the two real
    // frame stacks absent from their authority locations.
    std::optional<RootAudit> preflight_dual_read_collection(const EscrowRootPacket& a,
                                                             const EscrowRootPacket& b) {
        if (gc_journal_ || !soft_cells_.empty()) return std::nullopt;
        auto audit = gather_root_audit({}, nullptr);
        const auto& lo = a.key.slot < b.key.slot ? a : b;
        const auto& hi = a.key.slot < b.key.slot ? b : a;
        const auto roots = std::span(audit.worker);
        if (!frames_.empty() || a.key.task != scheduler_->current ||
            !scheduler_->tasks.at(b.key.task).continuation.suspended().empty() || audit.relay ||
            roots.size() != lo.count + hi.count ||
            !std::ranges::equal(roots.first(lo.count), std::span(lo.roots).first(lo.count), same_published_root) ||
            !std::ranges::equal(roots.subspan(lo.count), std::span(hi.roots).first(hi.count), same_published_root))
            throw std::logic_error("paired read collection: canonical worker roots disagree with escrow");
        // A diagnostic stop may exercise the real mark/sweep but must not
        // obtain an early reclamation benefit or change weak-reference
        // behavior. Ordinary allocation-triggered policy remains separate.
        if (audit.expected_survivors.size() != audit.live_before) return std::nullopt;
        return audit;
    }

    void collect_dual_read(PrivateHeapReadGate& gate, PrivateHeapReadGate::Epoch epoch,
                           const RootAudit& audit, const EscrowRootPacket& a, const EscrowRootPacket& b) {
        const auto threshold = next_collection_;
        const auto before = collections_;
        const auto outcome = gate.collect(epoch, [&] { return std::span<const ManagedRoot>(audit.other); },
            [&](Heap&, auto worker, auto other) {
                const auto exact = [&](const auto& left, const auto& right) {
                    return worker.size() == left.count + right.count &&
                        std::ranges::equal(worker.first(left.count), std::span(left.roots).first(left.count),
                                           same_published_root) &&
                        std::ranges::equal(worker.subspan(left.count), std::span(right.roots).first(right.count),
                                           same_published_root);
                };
                // Independent strict worker registrations can take either
                // task; neither whole packet may be omitted or duplicated.
                if ((!exact(a, b) && !exact(b, a)) ||
                    !std::ranges::equal(other, audit.other, same_published_root))
                    throw std::logic_error("paired read collection: wrong acknowledged root packet");
                const PublishedRoots published{worker, other};
                collect_live({}, nullptr, &published);
                next_collection_ = threshold;
                check_root_audit(audit, false);
            });
        if (outcome != PrivateHeapReadGate::Collect::Completed || collections_ != before + 1)
            throw std::logic_error("paired read collection: stop or sweep did not complete");
        auto& evidence = *limits_.worker_heap_read_evidence;
        ++evidence.paired_collections;
        evidence.paired_collector_roots += static_cast<unsigned>(audit.worker.size());
        evidence.paired_collector_other_roots += static_cast<unsigned>(audit.other.size());
        // Report a non-vacuous mixed root fixture only if the canonical
        // sweep ran while all three scheduler-managed sources were live.
        const auto buffered = std::ranges::any_of(scheduler_->channels, [&](const auto& item) {
            const auto& channel = item.second;
            return !channel.buffer.empty() && nvr::is_reference(type(channel.type).kind);
        });
        const auto waiting = std::ranges::any_of(scheduler_->tasks, [&](const auto& item) {
            const auto& task = item.second;
            return task.state == TaskState::Sending && task.wait_value_type != nvr::absent &&
                   nvr::is_reference(type(task.wait_value_type).kind);
        });
        const auto guarded = std::ranges::any_of(scheduler_->guards, [&](const auto& item) {
            return item.second.value && nvr::is_reference(type(item.second.type).kind);
        });
        if (buffered && waiting && guarded) ++evidence.paired_collection_scheduler_resources;
    }

    std::optional<std::uint64_t> try_dual_live_read(const ReferenceTurn& primary, ReadOperandPlan plan,
                const TaskHeapPermit& permit, std::array<std::uint64_t, 2> args) {
        auto& evidence = *limits_.worker_heap_read_evidence;
        if (future_heap_read_ || scheduler_->runnable.empty() || steps_ >= limits_.max_steps ||
            worker_heap_read_attempts_ == WorkerHeapReadEvidence::max_reads ||
            scheduler_->ticks == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
        // Find an already runnable ordinary child precisely at a validated
        // read. There is no hidden execution to seek an eligible operation.
        // Limit queue inspection and preserve the chooser's future decision.
        for (auto id : std::views::take(scheduler_->runnable, 4)) {
            auto& task = scheduler_->tasks.at(id);
            auto& frames = task.continuation.suspended();
            if (id == 0 || id == primary.id || task.state != TaskState::Runnable ||
                task.close_on_wake || task.deferred_fault || cancelled(task.context) ||
                frames.empty() || !frames.remaining_steps() || !frames.hooks.empty()) continue;
            const auto frame = frames.back();
            const auto& fn = image_.functions[frame.function];
            const auto* op = private_read_exit(fn, frame.block);
            if (!op || op->operation != nvr::StateOp::ReadElement) continue;
            const auto other_type = op->arguments[0].type;
            const auto& element = type(type(other_type).reference);
            if (element.width != 64 || (element.kind != nvr::TypeKind::Signed &&
                                        element.kind != nvr::TypeKind::Unsigned)) continue;
            const ReadOperandPlan other{op->arguments[0].index, other_type,
                private_read_operands(fn, fn.blocks[frame.block], *op)->index};
            const auto other_args = resolve_frame_read(frames, other);
            if (!other_args || (*other_args)[0] == args[0]) continue;
            const auto other_permit = task_heap_permit(id, frames, false);
            if (!other_permit || !permits_heap_read(*other_permit, other, (*other_args)[0])) continue;

            const auto secondary = FutureHeapRead{id, scheduler_->ticks + 1, collections_, frames.size(),
                frame.function, frame.block, other.type, *other_args, 0};
            ScopedEscrowRoots publication(*this);
            publication.first = register_escrow_roots(primary.id, worker_heap_read_attempts_, primary.frames);
            if (!publication.first) return std::nullopt;
            publication.second = register_escrow_roots(id, worker_heap_read_attempts_, frames);
            if (!publication.second) return std::nullopt;
            const auto* first = find_escrow_roots(*publication.first);
            const auto* second = find_escrow_roots(*publication.second);
            if (!first || !second) throw std::logic_error("dual live read lost a registered frame");
            ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
            PrivateHeapReadGate gate(heap_, native, image_, 2, 2, PrivateHeapReadGate::ReaderMode::Shared);
            DualLiveReadBarrier barrier;
            struct Lane {
                std::uint64_t id;
                std::span<const ManagedRoot> roots;
                ReadOperandPlan operand;
                std::optional<std::array<std::uint64_t, 2>> actual;
                PrivateHeapReadGate::Word word;
                std::thread::id worker;
                bool settled = false;
            };
            std::array<Lane, 2> lane{{
                {primary.id, std::span(first->roots).first(first->count), plan, {}, {}, {}},
                {id, std::span(second->roots).first(second->count), other, {}, {}, {}}
            }};
            std::array<std::exception_ptr, 2> errors;
            std::exception_ptr launch_failure;
            std::optional<RootAudit> audit;
            bool started = false;
            const auto original_charge = primary.frames.charged;
            const auto sibling_charge = frames.charged;
            {
                ScalarFrameEscrow hold_first(primary.frames);
                ScalarFrameEscrow hold_second(frames);
                const std::array<const FrameStack*, 2> real_frames{&hold_first.held, &hold_second.held};
                if (evidence.verify_paired_read_collection) {
                    audit = preflight_dual_read_collection(*first, *second);
                    if (!audit) {
                        ++evidence.paired_collection_admission_refusals;
                        return std::nullopt;
                    }
                }
                std::array<std::jthread, 2> workers;
                const auto work = [&](std::size_t worker) {
                    try {
                        const auto claim = native.take_claim(worker);
                        if (!claim) { barrier.abort(); return; }
                        const auto i = claim->task().payload == lane[0].id ? 0U : 1U;
                        auto* job = &lane[i];
                        if (claim->task().payload != job->id)
                            throw std::logic_error("dual live read took invalid task ticket");
                        job->worker = std::this_thread::get_id();
                        if (gate.begin(worker, *claim, job->roots)) {
                            job->actual = resolve_frame_read(*real_frames[i], job->operand);
                            {
                                auto borrow = gate.borrow(worker, *claim);
                                if (borrow && job->actual) {
                                    // Both real frames must be held by different workers,
                                    // each holding its real heap read lease simultaneously.
                                    if (barrier.rendezvous()) {
                                        const auto& value = *job->actual;
                                        job->word = borrow->load(value[0], job->operand.type, value[1]);
                                    }
                                } else barrier.abort();
                            }
                            // Own no raw borrow while acknowledging. If a
                            // collector was admitted, it owns the world
                            // until the two complete packets are checked.
                            const bool active = !audit || !barrier.await_collection_epoch() ||
                                                gate.poll(worker, *claim);
                            if (active && !gate.finish(worker, *claim))
                                throw std::logic_error("dual live read lost root custody");
                        } else barrier.abort();
                        job->settled = native.complete_claim(worker, *claim);
                    } catch (...) {
                        errors[worker] = std::current_exception();
                        barrier.abort();
                        if (audit) gate.stop();
                    }
                };
                try {
                    workers[0] = std::jthread(work, 0);
                    workers[1] = std::jthread(work, 1);
                    started = native.submit(lane[0].id).has_value() && native.submit(lane[1].id).has_value();
                } catch (const std::system_error&) {
                    // Wake any successfully started thread before joining it.
                } catch (...) {
                    launch_failure = std::current_exception();
                }
                if (!started) {
                    native.stop();
                    barrier.abort();
                } else if (audit) {
                    try {
                        if (!barrier.await_released_borrows())
                            throw std::logic_error("paired read collection: failed to release both borrows");
                        const auto epoch = gate.request();
                        if (!epoch) throw std::logic_error("paired read collection: world stop refused");
                        barrier.announce_stop_epoch();
                        collect_dual_read(gate, *epoch, *audit, *first, *second);
                    } catch (...) {
                        launch_failure = std::current_exception();
                        barrier.abort();
                        gate.stop();
                    }
                }
            }
            if (launch_failure) std::rethrow_exception(launch_failure);
            if (!started) return std::nullopt;
            ++worker_heap_read_attempts_;
            for (const auto& error : errors) if (error) std::rethrow_exception(error);
            if (!lane[0].settled || !lane[1].settled || !lane[0].actual || !lane[1].actual ||
                lane[0].worker == lane[1].worker || barrier.entered != 2) return std::nullopt;
            const auto expected_epoch = permit.collection + static_cast<unsigned>(audit.has_value());
            if (*lane[0].actual != args || *lane[1].actual != *other_args ||
                collections_ != expected_epoch || permit.collection != other_permit->collection ||
                primary.frames.charged != original_charge || frames.charged != sibling_charge ||
                scheduler_->current != primary.id)
                throw std::logic_error("dual live read changed the authoritative continuations");
            unregister_escrow_roots(*publication.second);
            publication.second.reset();
            unregister_escrow_roots(*publication.first);
            publication.first.reset();
            ++evidence.paired_waves;
            ++evidence.simultaneous_borrows;
            evidence.handoffs += 2;
            evidence.settled += 2;
            evidence.frame_migrations += 2;
            for (const auto& job : lane) {
                if (job.word.status == PrivateHeapReadGate::Status::Read) ++evidence.reads;
                else if (job.word.status == PrivateHeapReadGate::Status::Bounds) ++evidence.bounds;
                else ++evidence.refused;
            }
            // Publish only a plain scalar receipt. No early slot/cursor write
            // and no sibling trap/effect until that precise step is charged.
            if (lane[1].word.status == PrivateHeapReadGate::Status::Read) {
                future_heap_read_ = secondary;
                future_heap_read_->collection = collections_;
                future_heap_read_->value = lane[1].word.bits;
            }
            if (lane[0].word.status == PrivateHeapReadGate::Status::Read) return lane[0].word.bits;
            return std::nullopt;
        }
        return std::nullopt;
    }

    static constexpr unsigned fifo_max_proof_quantum = 4;

    struct ReservedReferenceTurn {
        std::uint64_t task;
        std::uint32_t function;
        std::uint32_t store;
        std::array<std::uint32_t, fifo_max_proof_quantum> polls;
        std::uint32_t resume;
        Task* owner;
        ReadOperandPlan input;
        ScalarOperand value;
        std::uint64_t call_steps;
        std::uint64_t handle;
        std::uint64_t index;
        std::uint64_t replacement;
        std::uintptr_t backing_begin;
        std::uintptr_t backing_end;
    };

    std::optional<ReservedReferenceTurn> admit_reference_store_turn(std::uint64_t id) {
        auto& task = scheduler_->tasks.at(id);
        const auto& frames = task.continuation.suspended();
        if (id == 0 || !task.started || task.state != TaskState::Runnable ||
            task.deferred_fault || task.close_on_wake || cancelled(task.context) ||
            frames.empty() || !frames.hooks.empty()) return std::nullopt;
        const auto& frame = frames.header(frames.size() - 1);
        const auto& fn = image_.functions[frame.function];
        const auto* store = private_read_exit(fn, frame.block);
        if (!store || store->operation != nvr::StateOp::WriteElement) return std::nullopt;
        std::array<std::uint32_t, fifo_max_proof_quantum> polls{};
        auto resume = store->resume;
        for (unsigned i = 0; i < limits_.task_quantum; ++i) {
            const auto& next = fn.blocks[resume];
            const auto& zero = image_.graphs[next.graph];
            if (next.exits.size() != 1 || !next.inputs.empty() || zero.input_lanes ||
                !zero.nodes.empty() || !zero.outputs.empty()) return std::nullopt;
            const auto& poll = next.exits.front();
            if (poll.kind != nvr::ExitKind::Continue || !poll.poll || !poll.assignments.empty() ||
                !poll.arguments.empty() || poll.resume >= fn.blocks.size()) return std::nullopt;
            polls[i] = resume;
            resume = poll.resume;
        }
        const auto type_index = store->arguments[0].type;
        const auto& element = type(type(type_index).reference);
        if (element.width != 64 || (element.kind != nvr::TypeKind::Unsigned &&
                                    element.kind != nvr::TypeKind::Signed)) return std::nullopt;
        const auto inputs = *private_read_operands(fn, fn.blocks[frame.block], *store);
        const ReadOperandPlan plan{store->arguments[0].index, type_index, inputs.index};
        const auto resolved = resolve_frame_read(frames, plan);
        const auto replacement = inputs.replacement ? resolve_scalar_slot(frames, *inputs.replacement) : std::nullopt;
        if (!resolved || !replacement) return std::nullopt;
        // Graph lane transport truncates a typed input to its declared
        // width; a slot read does not. Refuse if that distinction matters.
        if ((store->arguments[1].kind == nvr::ValueKind::Lanes &&
             ((*resolved)[1] & mask(inputs.index.width)) != (*resolved)[1]) ||
            (store->arguments[2].kind == nvr::ValueKind::Lanes &&
             (*replacement & mask(inputs.replacement->width)) != *replacement)) return std::nullopt;
        const auto owner = task_heap_permit(id, frames, false);
        if (!owner || !permits_heap_read(*owner, plan, (*resolved)[0])) return std::nullopt;
        const auto entry = heap_.find((*resolved)[0]);
        if (!entry || !compatible(entry, type_index) || !heap_.in_region(entry) ||
            heap_.declared_width(entry) != ElementWidth::W8) return std::nullopt;
        const auto backing = heap_.elements(entry);
        const auto start = reinterpret_cast<std::uintptr_t>(backing.data);
        if (backing.width != ElementWidth::W8 || (*resolved)[1] >= backing.length ||
            backing.length > (std::numeric_limits<std::uintptr_t>::max() - start) / 8) return std::nullopt;
        return ReservedReferenceTurn{id, frame.function, frame.block, polls, resume, &task,
            plan, *inputs.replacement, frames.remaining_steps(), (*resolved)[0], (*resolved)[1], *replacement,
            start, start + backing.length * 8};
    }

    // Bounded resident worker indices and one fixed-capacity mailbox. A submitted
    // stack payload remains pinned until both exact generation receipts
    // have drained and the workers returned to their wait predicate.
    class NativeFifoWorkers {
    public:
        using OldClaim = std::optional<ParallelWorkers::Claim>;
        struct Wave { std::uint64_t generation; };
        static constexpr unsigned maximum = 8;

        explicit NativeFifoWorkers(unsigned width) : width_(width), all_((1U << width) - 1U) {}

        ~NativeFifoWorkers() { stop(); }

        bool start(unsigned start_limit) {
            try {
                while (starts_ < width_ && starts_ < start_limit) {
                    const auto worker = starts_;
                    workers_[worker] = std::jthread([this, worker] { resident(worker); });
                    ++starts_;
                }
            } catch (const std::system_error&) {
                // Join the successfully started subset, without any payload.
            } catch (const std::bad_alloc&) {
                // Same bounded startup rollback as an OS refusal.
            }
            if (starts_ != width_) {
                stop();
                return false;
            }
            std::unique_lock lock(mutex_);
            parked_ready_.wait(lock, [&] { return parked_ == all_; });
            return true;
        }

        template<class Work>
        std::optional<Wave> submit(const Work& work) {
            std::lock_guard lock(mutex_);
            if (stopping_ || payload_ || parked_ != all_ ||
                generation_ == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
            claimed_ = completed_ = 0;
            payload_ = &work;
            invoke_ = [](const void* payload, std::size_t worker, OldClaim& previous) noexcept {
                (*static_cast<const Work*>(payload))(worker, previous);
            };
            const Wave wave{++generation_};
            ready_.notify_all();
            return wave;
        }

        bool drain(Wave wave) noexcept {
            std::unique_lock lock(mutex_);
            if (!payload_ || generation_ != wave.generation) return false;
            parked_ready_.wait(lock, [&] { return completed_ == all_ && parked_ == all_; });
            payload_ = nullptr;
            invoke_ = nullptr;
            return true;
        }

        void stop() noexcept {
            {
                std::lock_guard lock(mutex_);
                if (payload_) std::terminate();
                stopping_ = true;
                ready_.notify_all();
            }
            for (auto& thread : workers_) {
                if (!thread.joinable()) continue;
                thread.join();
                ++joins_;
            }
        }

        unsigned starts() const noexcept { return starts_; }
        unsigned joins() const noexcept { return joins_; }
        unsigned width() const noexcept { return width_; }

        // A real old wave presented while a newer stack payload is still
        // selected must not acknowledge either resident worker.
        bool refuse_stale_completion(Wave older) noexcept {
            std::lock_guard lock(mutex_);
            if (!payload_ || older.generation >= generation_) std::terminate();
            return !complete_locked(older, 1U);
        }

    private:
        bool complete_locked(Wave wave, unsigned bit) noexcept {
            if (!payload_ || generation_ != wave.generation || !(claimed_ & bit) || (completed_ & bit))
                return false;
            completed_ |= bit;
            return true;
        }

        void resident(std::size_t worker) noexcept {
            const auto bit = 1U << worker;
            std::uint64_t seen = 0;
            OldClaim previous; // Owned only by this resident native thread.
            std::unique_lock lock(mutex_);
            for (;;) {
                parked_ |= bit;
                if (parked_ == all_) parked_ready_.notify_one();
                ready_.wait(lock, [&] { return stopping_ || (payload_ && generation_ != seen); });
                if (stopping_) return;
                parked_ &= ~bit;
                if (claimed_ & bit) std::terminate();
                claimed_ |= bit;
                seen = generation_;
                const auto* payload = payload_;
                const auto invoke = invoke_;
                lock.unlock();
                invoke(payload, worker, previous);
                lock.lock();
                if (!complete_locked(Wave{seen}, bit)) std::terminate();
            }
        }

        const unsigned width_;
        const unsigned all_;
        std::mutex mutex_;
        std::condition_variable ready_;
        std::condition_variable parked_ready_;
        std::array<std::jthread, maximum> workers_;
        const void* payload_ = nullptr;
        void (*invoke_)(const void*, std::size_t, OldClaim&) noexcept = nullptr;
        std::uint64_t generation_ = 0;
        unsigned parked_ = 0;
        unsigned claimed_ = 0;
        unsigned completed_ = 0;
        unsigned starts_ = 0;
        unsigned joins_ = 0;
        bool stopping_ = false;
    };

    // One physical worker and one strict Task ticket per live language task.
    // The single canonical scheduler still owns queue order and shared
    // effects. Every worker operation is a bounded mailbox rendezvous;
    // returning from it relinquishes physical frame custody, not the
    // logical claim for the current turn.
    struct ResidentScopeDispatcher {
        static constexpr std::size_t capacity = 32;

        struct Ticket {
            std::optional<ParallelWorkers::Task> task;
            std::optional<ParallelWorkers::Claim> previous;
            std::optional<ParallelWorkers::ClaimWait> wait;
            std::optional<ParallelWorkers::ClaimWait> spent_wait;
            bool channel_wait = false;
            bool capsule_seen_rooted = false;
            struct Provenance {
                ResidentScopeStats::ChannelWake wake;
                bool resolved = false;
                bool reclaimed = false;
            };
            std::optional<Provenance> provenance;
        };
        std::array<Ticket, capacity> tasks{};
        const unsigned width;
        NativeFifoWorkers workers;
        ParallelWorkers coordinator;
        std::optional<ParallelWorkers::Claim> current, prepared_peer;
        using InjectionGrant = ParallelWorkers::InjectionGrant;
        std::optional<ParallelWorkers::InjectionBatch> cohort_batch;
        std::array<std::optional<InjectionGrant>, 2> cohort_grants;
        bool cohort_select_next = false;
        struct SelectedAnchor {
            std::optional<ParallelWorkers::Claim> claim;
            std::uint64_t scope = 0, tick = 0, before_steps = 0;
            std::size_t depth = 0;
            std::uint32_t function = nvr::absent, block = nvr::absent;
        };
        SelectedAnchor selected_anchor;
        unsigned current_worker = 0;
        ResidentHeapAccess heap_access;
        std::array<std::optional<ResidentHeapAccess::Enrollment>, 3> heap_workers;
        ResidentScopeStats stats;
        std::array<std::vector<std::int64_t>, 3> wires;
        std::uint64_t root_generation = 0;
        bool stopped = false;
        bool exercised_result_refusal = false, exercised_head_refusal = false;

        ResidentScopeDispatcher(std::size_t limit, unsigned count)
            : width(count), workers(count), coordinator(count, limit, ParallelWorkers::Ownership::StrictClaims),
              heap_access(count) {}

        template<class Work>
        void on_workers(const Work& work) noexcept {
            const auto call = [&](std::size_t worker, NativeFifoWorkers::OldClaim&) noexcept { work(worker); };
            const auto wave = workers.submit(call);
            if (!wave || !workers.drain(*wave)) std::terminate();
        }

        template<class Work>
        void on_worker_at(unsigned index, const Work& work) noexcept {
            on_workers([&](std::size_t worker) { if (worker == index) work(); });
        }

        bool enroll_heap_workers() noexcept {
            on_workers([&](std::size_t worker) {
                auto enrolled = heap_access.enroll_worker(worker);
                if (enrolled) heap_workers[worker].emplace(std::move(*enrolled));
            });
            return std::ranges::all_of(std::span(heap_workers).first(width), [](const auto& worker) {
                return worker.has_value();
            });
        }

        Ticket& find(std::uint64_t id) noexcept {
            for (auto& task : tasks) if (task.task && task.task->payload == id) return task;
            std::terminate();
        }

        std::optional<ParallelWorkers::Task> try_publish(std::uint64_t id) {
            // check_scheduler_exit reserves the real live-task count first.
            // The capacity of this mirror is exactly that same limit; no
            // slot, queue operation or side effect can allocate here.
            const auto admitted = coordinator.submit(id);
            if (!admitted) return {};
            if (admitted->slot >= tasks.size()) std::terminate();
            auto& cell = tasks[admitted->slot];
            if (cell.task) std::terminate();
            cell.task = admitted;
            ++stats.submitted;
            return admitted;
        }

        ParallelWorkers::Task publish(std::uint64_t id) {
            const auto accepted = try_publish(id);
            if (!accepted) std::terminate();
            return *accepted;
        }

        void verify_native_claim(unsigned index, Ticket& cell, const ParallelWorkers::Claim& claim) {
            if (cell.previous) {
                if (!claim.immediately_after(*cell.previous) ||
                    coordinator.owns_claim(index, *cell.previous) ||
                    coordinator.complete_claim(index, *cell.previous)) std::terminate();
                ++stats.stale_claims_refused;
            }
            if (cell.spent_wait) {
                if (coordinator.notify_claim(*cell.spent_wait)) std::terminate();
                cell.spent_wait.reset();
                ++stats.late_wakes_refused;
                if (std::exchange(cell.channel_wait, false)) ++stats.late_channel_wakes_refused;
                if (cell.provenance) {
                    if (!cell.provenance->resolved || cell.provenance->reclaimed ||
                        claim.task().payload != cell.provenance->wake.task) std::terminate();
                    cell.provenance->reclaimed = true;
                }
            }
        }

        std::optional<ResidentScopeStats::ChannelWake> channel_origin(std::uint64_t id, bool claimed) noexcept {
            const auto& cell = find(id);
            if (!cell.provenance || !cell.provenance->resolved || cell.wait ||
                cell.provenance->wake.task != id) return {};
            // Before preclaim, the exact notified head can still own its
            // spent wait receipt. First-frame evidence requires fresh strict
            // acquisition, including rejection of that spent receipt.
            if (!cell.provenance->reclaimed && (claimed || !cell.spent_wait)) return {};
            return cell.provenance->wake;
        }

        bool preclaim_peer(std::uint64_t id, bool refuse_head) {
            if (width != 2 || !current || current_worker != 0 || prepared_peer) std::terminate();
            auto& cell = find(id);
            if (cell.wait) std::terminate();
            auto expected = *cell.task;
            // A wrong expected identity must leave both real queues intact.
            if (refuse_head) ++expected.generation;
            on_worker_at(1, [&] {
                const ParallelWorkers::InjectionRequest exact{1, expected, cell.previous};
                std::optional<ParallelWorkers::Claim> claim;
                if (!coordinator.try_take_exact_injection_prefix(std::span(&exact, 1), std::span(&claim, 1))) return;
                if (!claim || refuse_head || claim->task() != *cell.task) std::terminate();
                verify_native_claim(1, cell, *claim);
                prepared_peer = claim;
            });
            return prepared_peer.has_value();
        }

        bool reserve_cohort(std::array<std::uint64_t, 2> peers, bool deny_head) {
            if (width != 3 || !current || current_worker != 0 || cohort_batch || prepared_peer)
                std::terminate();
            auto& first = find(peers[0]);
            auto& second = find(peers[1]);
            if (first.wait || second.wait) std::terminate();
            auto last = *second.task;
            if (deny_head) ++last.payload;
            const std::array requests{
                ParallelWorkers::InjectionRequest{1, *first.task, first.previous},
                ParallelWorkers::InjectionRequest{2, last, second.previous}};
            cohort_batch = coordinator.reserve_exact_injection_prefix(requests, cohort_grants, InjectionGrant{0, *current});
            return cohort_batch.has_value();
        }

        void restore_cohort() noexcept {
            if (!cohort_batch || cohort_select_next) std::terminate();
            std::array<std::optional<InjectionGrant>, 2> unused = cohort_grants;
            if (!unused[1]) std::terminate();
            const std::array suffix{unused[0].value_or(*unused[1]), *unused[1]};
            for (const auto& grant : unused) if (grant) {
                auto& cell = find(grant->claim.task().payload);
                // This native tenure is consumed even without a canonical
                // selection. The original wait/provenance stays pending.
                cell.previous = grant->claim;
            }
            if (!coordinator.restore_exact_injection_suffix(*cohort_batch,
                    std::span(suffix).subspan(unused[0] ? 0 : 1))) std::terminate();
            cohort_batch.reset();
            for (auto& grant : cohort_grants) grant.reset();
            ++stats.cohort_suffix_restores;
        }

        void take(std::uint64_t id) {
            if (current) std::terminate();
            auto& cell = find(id);
            if (cell.wait) std::terminate();
            if (cohort_batch) {
                if (!std::exchange(cohort_select_next, false)) std::terminate();
                auto& grant = cohort_grants[cohort_grants[0] ? 0 : 1];
                if (!grant || grant->claim.task() != *cell.task ||
                    !coordinator.authorize_exact_injection_front(*cohort_batch, *grant))
                    std::terminate();
                current_worker = grant->worker;
                verify_native_claim(current_worker, cell, grant->claim);
                current = grant->claim;
                grant.reset();
                if (!cohort_grants[1]) cohort_batch.reset();
            } else if (prepared_peer) {
                if (prepared_peer->task() != *cell.task || !coordinator.owns_claim(1, *prepared_peer))
                    std::terminate();
                current_worker = 1;
                current = std::exchange(prepared_peer, std::nullopt);
            } else {
                current_worker = 0;
                on_worker_at(0, [&] {
                    const auto claim = width == 1 ? coordinator.try_take_claim(0) :
                        coordinator.try_take_exact_injection_claim(0, *cell.task);
                    if (!claim || claim->task() != *cell.task) std::terminate();
                    verify_native_claim(0, cell, *claim);
                    current = claim;
                });
            }
            ++stats.claimed;
        }

        ParallelWorkers::Claim live(std::uint64_t id) const noexcept {
            if (!current || current->task().payload != id) std::terminate();
            return *current;
        }

        void yield(std::uint64_t id) noexcept {
            const auto owner = live(id);
            auto& cell = find(id);
            on_worker_at(current_worker, [&] {
                if (!coordinator.yield_global(current_worker, owner)) std::terminate();
            });
            cell.previous = owner;
            current.reset();
            ++stats.yielded;
        }

        void park(std::uint64_t id, TaskState state,
                  std::optional<ResidentScopeStats::ChannelWake> stamp) noexcept {
            const auto owner = live(id);
            auto& cell = find(id);
            on_worker_at(current_worker, [&] {
                cell.wait = coordinator.arm_claim_wait(current_worker, owner, ParallelWorkers::WaitQueue::Injection);
                if (!cell.wait || !coordinator.commit_claim_park(current_worker, owner, *cell.wait)) std::terminate();
            });
            cell.previous = owner;
            current.reset();
            ++stats.parked;
            cell.channel_wait = state == TaskState::Sending || state == TaskState::Receiving;
            cell.provenance.reset();
            if (stamp) {
                if (!cell.channel_wait || stamp->task != id || !stamp->park_tick) std::terminate();
                cell.provenance = Ticket::Provenance{*stamp};
            }
            switch (state) {
            case TaskState::Joining: ++stats.join_parks; break;
            case TaskState::LeavingScope: ++stats.scope_parks; break;
            case TaskState::Sending: ++stats.send_parks; break;
            case TaskState::Receiving: ++stats.receive_parks; break;
            default: std::terminate();
            }
        }

        void note_rooted_capsule(std::uint64_t id, bool rooted) noexcept {
            if (id && rooted && !std::exchange(find(id).capsule_seen_rooted, true))
                ++stats.capsule_rooted_children;
        }

        void channel_result(std::uint64_t id, nvr::SchedulerOutcome result) noexcept {
            auto& cell = find(id);
            if (!cell.wait || !cell.channel_wait) std::terminate();
            if (cell.provenance) {
                if (cell.provenance->resolved) std::terminate();
                cell.provenance->wake.outcome = result;
                cell.provenance->resolved = true;
            }
            switch (result) {
            case nvr::SchedulerOutcome::Done: ++stats.channel_delivered; break;
            case nvr::SchedulerOutcome::Closed: ++stats.channel_closed; break;
            case nvr::SchedulerOutcome::Cancelled: ++stats.channel_cancelled; break;
            default: std::terminate();
            }
        }

        void wake(std::uint64_t id) noexcept {
            auto& cell = find(id);
            // The authority already committed the real wake result into
            // the suspended VM frame. Only then publish native readiness.
            if (!cell.wait || !coordinator.notify_claim(*cell.wait)) std::terminate();
            if (!stats.stale_wakes_refused) {
                if (coordinator.notify_claim(*cell.wait)) std::terminate();
                ++stats.stale_wakes_refused;
            }
            cell.spent_wait = std::exchange(cell.wait, std::nullopt);
            ++stats.woken;
        }

        void complete(std::uint64_t id) noexcept {
            const auto owner = live(id);
            auto& cell = find(id);
            on_worker_at(current_worker, [&] {
                if (!coordinator.complete_claim(current_worker, owner)) std::terminate();
            });
            cell = {};
            current.reset();
            ++stats.completed;
        }

        void stop() noexcept {
            if (stopped) return;
            const auto unused = static_cast<unsigned>(cohort_grants[0].has_value()) +
                static_cast<unsigned>(cohort_grants[1].has_value());
            // A terminal outcome may retain unspent strict grants; stop
            // first invalidates the batch so exact owners can drain.
            if (cohort_batch) coordinator.stop();
            const auto abandoned = static_cast<unsigned>(current.has_value()) +
                static_cast<unsigned>(prepared_peer.has_value()) + unused;
            if (abandoned || std::ranges::any_of(heap_workers, [](const auto& worker) { return worker.has_value(); })) {
                on_workers([&](std::size_t worker) {
                    if (current && worker == current_worker && !coordinator.complete_claim(worker, *current))
                        std::terminate();
                    if (prepared_peer && worker == 1 && !coordinator.complete_claim(1, *prepared_peer))
                        std::terminate();
                    for (const auto& grant : cohort_grants) if (grant && worker == grant->worker &&
                        !coordinator.complete_claim(worker, grant->claim)) std::terminate();
                    heap_workers[worker].reset();
                });
                current.reset();
                prepared_peer.reset();
                for (auto& grant : cohort_grants) grant.reset();
                cohort_batch.reset();
                cohort_select_next = false;
                stats.stopped_claims += abandoned;
            }
            for (const auto& ticket : tasks)
                if (ticket.channel_wait && ticket.wait) ++stats.stopped_channel_waits;
            coordinator.stop();
            workers.stop();
            if (!heap_access.quiescent_after_worker_exit() ||
                (heap_access.owns_authority_thread() && !heap_access.close())) std::terminate();
            stats.workers_joined = workers.joins();
            stopped = true;
        }

        ~ResidentScopeDispatcher() { stop(); }
    };

    void stop_resident_scope() noexcept {
        if (resident_scope_) resident_scope_->stop();
    }

    void require_resident_authority_thread() const {
        if (resident_scope_ && !finished_ && !resident_scope_->heap_access.owns_authority_thread())
            throw std::logic_error("resident scope dispatcher requires its original authority thread");
    }

    std::optional<ResidentHeapAccess::HeapAccess> require_resident_heap(std::string_view operation) {
        if (!resident_scope_) return std::nullopt;
        auto access = resident_scope_->heap_access.try_heap();
        if (!access)
            fault(TrapKind::InvalidTaskOperation, "resident scope authority denied " + std::string(operation));
        return access;
    }

    void check_resident_scope_settings() const {
        using Exit = nvr::ExitKind;
        using StateOp = nvr::StateOp;
        using Schedule = nvr::SchedulerOp;
        if (entry_ || start_function_ || !image_.transferable_layouts || !image_.imports.empty() ||
            !image_.callbacks.empty() || image_.native_library || limits_.tier != 0 ||
            limits_.graph_device || limits_.jit == jit::Mode::On || limits_.parallel_workers != 1 ||
            limits_.tier_shadow || tier_shadow_enabled() || limits_.chooser || limits_.task_dump ||
            limits_.scalar_pair_evidence || limits_.worker_heap_read_evidence ||
            limits_.prepared_spawn_evidence || limits_.reference_pair_reservation ||
            limits_.background_heap_release || limits_.verify_background_mark || limits_.verify_concurrent_object_mark ||
            limits_.observable_stream || limits_.host_scope_tracking || limits_.scoped_app_request_steps ||
            limits_.scoped_app_credit_lanes || limits_.channel_commit_observer ||
            std::getenv("NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT") || std::getenv("NEURA_VERIFY_H1_HOST_ROOTS") ||
            std::getenv("NEURA_VERIFY_VM_ROOTS") || std::getenv("NEURA_EXPERIMENT_GC_JOURNAL"))
            throw std::invalid_argument("resident scope admission: requires an isolated host-free tier-0 root execution");
        if (limits_.max_tasks > ResidentScopeDispatcher::capacity)
            throw std::invalid_argument("resident scope admission: max_tasks exceeds 32 live tickets");
        const bool pair = resident_pair_mode(), cohort = resident_cohort_mode();
        if (cohort && (limits_.task_quantum != (resident_cohort_q2_mode() ? 2u : 1u) || limits_.observer ||
            limits_.block_observer || limits_.join_commit_observer || limits_.task_dump || limits_.keep_regions_at_end))
            throw std::invalid_argument(resident_cohort_q2_mode() ?
                "resident cohort admission: requires observer-free q2 authority" :
                "resident cohort admission: requires observer-free q1 authority");
        const auto signed_i32 = [&](auto id) {
            const auto& word = type(id);
            return word.kind == nvr::TypeKind::Signed && word.width == 32;
        };
        if ((pair && limits_.task_quantum > 2) ||
            (!pair && !cohort && (limits_.reject_first_resident_peer_result || limits_.reject_first_resident_peer_head)))
            throw std::invalid_argument("resident scope admission: pair profile requires task quantum 1 or 2");
        for (const auto& fn : image_.functions) for (const auto& block : fn.blocks) {
            const auto& graph = image_.graphs[block.graph];
            if (graph.input_lanes > 2048 || graph.nodes.size() > 32768 || graph.outputs.size() > 2048 ||
                block.inputs.size() > 128)
                throw std::invalid_argument("resident scope admission: unbounded graph or operand packet");
            std::size_t edges = 0;
            for (const auto& node : graph.nodes) {
                if (node.edges.size() > 262144 - edges)
                    throw std::invalid_argument("resident scope admission: unbounded graph edge count");
                edges += node.edges.size();
            }
            for (const auto& input : block.inputs) {
                if (!detached_scalar(input.type) && !nvr::is_reference(type(input.type).kind))
                    throw std::invalid_argument("resident scope admission: unsupported graph operand type");
                if ((input.kind == nvr::ValueKind::Slot && input.index < fn.frame_types.size() &&
                     types_.same(input.type, fn.frame_types[input.index])) ||
                    (input.kind == nvr::ValueKind::Constant && input.index < image_.constants.size() &&
                     types_.same(input.type, image_.constants[input.index].type)))
                    continue;
                throw std::invalid_argument("resident scope admission: invalid typed graph operand");
            }
            for (const auto& exit : block.exits) {
                switch (exit.kind) {
                case Exit::Continue: case Exit::Call: case Exit::Return: case Exit::Trap: case Exit::MessageTrap:
                    continue;
                case Exit::State:
                    switch (exit.operation) {
                    case StateOp::AllocateObject: case StateOp::ReadTag: case StateOp::ReadField:
                    case StateOp::WriteField: case StateOp::ReadGlobal: case StateOp::ReadLength:
                        continue; // Canonical authority; never exposed to the worker.
                    case StateOp::WriteGlobal:
                        if (&fn == &image_.functions[image_.entry]) continue;
                        throw std::invalid_argument("resident scope admission: global write outside the root initializer");
                    default:
                        throw std::invalid_argument("resident scope admission: unsupported state operation");
                    }
                case Exit::Scheduler:
                    switch (exit.scheduler) {
                    case Schedule::ScopeEnter: case Schedule::ScopeExit: case Schedule::Spawn: case Schedule::Join:
                    case Schedule::IsFinished: case Schedule::ScopeCancel: case Schedule::ScopeIsCancelled:
                    case Schedule::TaskCancelled:
                        continue; // Scope identity and scheduler effects are authoritative.
                    case Schedule::ChannelOpen:
                        if (!resident_channel_mode()) break;
                        if (signed_i32(exit.target)) continue; // Capacity is checked on the decoded exit.
                        throw std::invalid_argument("resident channel admission: requires signed i32 elements");
                    case Schedule::ChannelSend:
                        if (!resident_channel_mode()) break;
                        if (signed_i32(exit.arguments[1].type)) continue;
                        throw std::invalid_argument("resident channel admission: requires signed i32 sends");
                    case Schedule::Take:
                        if (!resident_channel_mode()) break;
                        if (signed_i32(fn.frame_types[exit.result_slot])) continue;
                        throw std::invalid_argument("resident channel admission: requires a signed i32 take");
                    case Schedule::ChannelReceive: case Schedule::ChannelClose:
                        if (resident_channel_mode()) continue;
                        break;
                    default:
                        break;
                    }
                    throw std::invalid_argument("resident scope admission: unsupported scheduling operation");
                default:
                    throw std::invalid_argument("resident scope admission: unsupported effect");
                }
            }
        }

        // The existing immutable root transport has deliberate limits.
        // Prove the entire direct-call stack fits them before creating an
        // execution. Each Spawn starts a new stack, not a deeper caller.
        // The admitted StateOp set cannot introduce regions or hooks.
        struct Chain { std::size_t frames = 0, slots = 0, roots = 0; };
        std::vector<Chain> bounds(image_.functions.size());
        std::vector<bool> exploring(image_.functions.size(), false);
        const auto checked_chain = [&](auto&& self, std::uint32_t id, unsigned dfs_depth) -> Chain {
            if (exploring[id])
                throw std::invalid_argument("resident scope admission: recursive call chain is not supported");
            if (dfs_depth > max_escrow_frames)
                throw std::invalid_argument("resident scope admission: call chain exceeds rooted frame capacity");
            if (bounds[id].frames) return bounds[id];
            exploring[id] = true;
            const auto& fn = image_.functions[id];
            Chain desc;
            for (const auto& block : fn.blocks) for (const auto& exit : block.exits) {
                if (exit.kind != Exit::Call) continue;
                const auto callee = self(self, exit.target, dfs_depth + 1);
                desc.frames = std::max(desc.frames, callee.frames);
                desc.slots = std::max(desc.slots, callee.slots);
                desc.roots = std::max(desc.roots, callee.roots);
            }
            const auto root_slots = static_cast<std::size_t>(std::ranges::count_if(fn.frame_types, [&](auto slot) {
                return nvr::is_reference(type(slot).kind);
            }));
            if (desc.frames >= max_escrow_frames || fn.frame_types.size() > max_escrow_slots - desc.slots ||
                root_slots > EscrowRootPacket::max_roots - desc.roots)
                throw std::invalid_argument("resident scope admission: call chain exceeds rooted frame capacity");
            exploring[id] = false;
            return bounds[id] = {desc.frames + 1, desc.slots + fn.frame_types.size(), desc.roots + root_slots};
        };
        for (std::uint32_t i = 0; i < image_.functions.size(); ++i) checked_chain(checked_chain, i, 1);
    }

    // The canonical State retains the source handle, root registry, costs,
    // scheduler and exit plans; a worker receives only its own moved arena.
    struct TaskFrameLoan {
        explicit TaskFrameLoan(FrameStack& source) noexcept : source_(&source), held_(std::move(source)) {
            if (!source.empty()) std::terminate();
        }
        TaskFrameLoan(TaskFrameLoan&& other) noexcept
            : source_(std::exchange(other.source_, nullptr)), held_(std::move(other.held_)) {}
        ~TaskFrameLoan() { if (source_) *source_ = std::move(held_); }
        TaskFrameLoan(const TaskFrameLoan&) = delete;
        TaskFrameLoan& operator=(const TaskFrameLoan&) = delete;
        const FrameStack& held() const noexcept { return held_; }
    private:
        FrameStack* source_;
        FrameStack held_;
    };

    class ResidentFrameBatchEscrow {
    public:
        struct Request {
            FrameStack* source;
            ResidentHeapAccess::FrameOffer offer;
        };

        ResidentFrameBatchEscrow(State& authority, ResidentHeapAccess& heap) noexcept
            : authority_(authority), heap_(heap) {}
        ResidentFrameBatchEscrow(const ResidentFrameBatchEscrow&) = delete;
        ResidentFrameBatchEscrow& operator=(const ResidentFrameBatchEscrow&) = delete;
        ~ResidentFrameBatchEscrow() { restore(); }

        bool prepare(std::span<const Request> requests) {
            if (count_ || requests.size() < 2 || requests.size() > slots_.size()) return false;
            count_ = requests.size();
            std::array<ResidentHeapAccess::FrameOffer, ResidentHeapAccess::max_workers> offers{};
            for (std::size_t i = 0; i < count_; ++i) {
                auto& own = slots_[i];
                const auto& request = requests[i];
                if (!request.source) return false;
                for (std::size_t j = 0; j < i; ++j)
                    if (slots_[j].source == request.source) return false;
                own.source = request.source;
                offers[i] = request.offer;
                const auto& source = request.offer.source;
                const auto& frame = *request.source;
                if (frame.empty() || frame.header(frame.size() - 1).function != source.function ||
                    frame.header(frame.size() - 1).block != source.block) return false;
                own.root = authority_.register_escrow_roots(source.task, source.frame_epoch, frame);
                if (!own.root) return false;
            }
            batch_ = heap_.offer_frame_batch(std::span(offers).first(count_));
            return batch_.has_value();
        }

        // Called only after native claims are atomically reserved. No further
        // frame, root, or coordinator storage is needed to publish the wave.
        void detach() noexcept {
            if (!batch_) std::terminate();
            for (std::size_t i = 0; i < count_; ++i) {
                if (slots_[i].custody || !slots_[i].root) std::terminate();
                slots_[i].custody.emplace(*slots_[i].source);
            }
        }

        bool rooted(std::size_t i) const noexcept {
            if (!batch_ || i >= count_ || !slots_[i].root) std::terminate();
            return authority_.find_escrow_roots(*slots_[i].root)->count != 0;
        }

        ResidentHeapAccess::FrameTicket ticket(std::size_t i) const noexcept {
            if (!batch_) std::terminate();
            return batch_->at(i);
        }

        const FrameStack& held(std::size_t i) const noexcept {
            if (!batch_ || i >= count_ || !slots_[i].custody) std::terminate();
            return slots_[i].custody->held();
        }

        // At pre-grant rollback or after the wave physically drains. The
        // arbiter still denies heap entry after individual returns and
        // after revocation; restore real frames before removing their roots.
        void restore() noexcept {
            if (batch_ && !heap_.revoke_unclaimed_frame_batch(*batch_)) std::terminate();
            for (std::size_t i = 0; i < count_; ++i) slots_[i].custody.reset();
            for (std::size_t i = 0; i < count_; ++i) {
                auto& slot = slots_[i];
                if (slot.root) authority_.unregister_escrow_roots(*std::exchange(slot.root, std::nullopt));
                slot.source = nullptr;
            }
            if (batch_ && !heap_.retire_frame_batch(*std::exchange(batch_, std::nullopt))) std::terminate();
            count_ = 0;
        }

    private:
        struct Lane {
            FrameStack* source = nullptr; // Authority only.
            std::optional<EscrowRootKey> root;
            std::optional<TaskFrameLoan> custody;
        };
        State& authority_;
        ResidentHeapAccess& heap_;
        std::array<Lane, ResidentHeapAccess::max_workers> slots_{};
        std::optional<ResidentHeapAccess::FrameBatch> batch_;
        std::size_t count_ = 0;
    };

    struct TurnWorkspace {
        std::span<std::int64_t> wires;
    };

    struct TurnReceipt {
        ResidentHeapAccess::FrameTicket ticket;
        ParallelWorkers::Claim claim;
        std::optional<std::size_t> failed_node;

        bool matches(const ResidentHeapAccess::FrameTicket& exact,
                     const ParallelWorkers::Claim& owner, std::size_t node_count) const noexcept {
            return ticket == exact && claim == owner && (!failed_node || *failed_node < node_count);
        }
    };

    struct TurnJob {
        const nvr::Graph& graph;
        std::span<const ScalarOperand> operands;
        std::size_t depth;
        ResidentHeapAccess::FrameTicket ticket;
        ParallelWorkers::Claim claim;
    };

    // One claim/ticket validation and lifetime fence for all resident
    // evaluations. The callback can see only the const rooted arena.
    template<typename Evaluate>
    static std::optional<TurnReceipt> evaluate_frame_loan(const FrameStack& frame,
            const ResidentHeapAccess::FrameTicket& ticket, const ParallelWorkers::Claim& owner,
            std::size_t depth, ParallelWorkers& coordinator, ResidentHeapAccess::Enrollment& enrollment,
            unsigned index, bool& accessed, std::thread::id authority, const Evaluate& evaluate) noexcept {
        const auto source = ticket.source();
        if (std::this_thread::get_id() == authority || source.task != owner.task().payload ||
            source.queue_generation != owner.task().generation || !coordinator.owns_claim(index, owner))
            return {};
        const auto access = enrollment.claim(ticket);
        accessed = access.has_value();
        if (!access || !depth || frame.size() != depth || frame.header(depth - 1).function != source.function ||
            frame.header(depth - 1).block != source.block)
            return {};
        const auto failure = evaluate(frame);
        if (!coordinator.owns_claim(index, owner)) return {};
        return TurnReceipt{ticket, owner, failure};
    }

    // No authority State, native heap, mutable plan, application effect,
    // queue publication or caller-owned output scratch reaches this kernel.
    static std::optional<TurnReceipt> run_task_frame(const FrameStack& frame,
            const TurnJob& job, TurnWorkspace workspace, ParallelWorkers& coordinator,
            ResidentHeapAccess::Enrollment& enrollment, unsigned index, bool& accessed,
            std::thread::id authority, void (*checkpoint)(void*) noexcept = nullptr,
            void* checkpoint_context = nullptr) noexcept {
        if (workspace.wires.size() != std::size_t{job.graph.input_lanes} + job.graph.nodes.size()) return {};
        bool valid_inputs = true;
        auto result = evaluate_frame_loan(frame, job.ticket, job.claim, job.depth, coordinator, enrollment,
            index, accessed, authority, [&](const FrameStack& held) -> std::optional<std::size_t> {
                const auto* slots = held.slots(job.depth - 1);
                const auto* initialized = held.initialized(job.depth - 1);
                std::size_t lane = 0;
                for (const auto& operand : job.operands) {
                    if (operand.kind == nvr::ValueKind::Slot && !initialized[operand.index]) {
                        valid_inputs = false;
                        return {};
                    }
                    const auto value = operand.kind == nvr::ValueKind::Slot ? slots[operand.index] : operand.constant;
                    for (unsigned bit = 0; bit < operand.width; ++bit)
                        workspace.wires[lane++] = static_cast<std::int64_t>((value >> bit) & 1U);
                }
                if (lane != job.graph.input_lanes) std::terminate();
                return checkpoint
                    ? detail::evaluate_resident_graph(job.graph, workspace.wires, checkpoint, checkpoint_context)
                    : evaluate_nodes(job.graph, workspace.wires);
            });
        return valid_inputs ? std::move(result) : std::nullopt;
    }

    // A real two-owner cut inside advance/advance_slice. The primary block
    // already owns its ordinary charge. The peer is read-only until a
    // successful primary poll irrevocably identifies the next FIFO turn.
    std::optional<std::optional<Event>> try_resident_scope_pair(std::uint64_t allowance) {
        auto& resident = *resident_scope_;
        auto& schedule = *scheduler_;
        if (resident.current_worker != 0 || resident.prepared_peer || !schedule.current ||
            schedule.runnable.empty() || !schedule.runnable.front()) return std::nullopt;
        const auto primary_id = schedule.current;
        const auto peer_id = schedule.runnable.front();
        if (primary_id == peer_id || frames_.empty()) return std::nullopt;
        auto& primary = current_task();
        auto& peer = schedule.tasks.at(peer_id);
        auto& suspended = peer.continuation.suspended();
        if (!peer.started || peer.state != TaskState::Runnable || peer.deferred_fault ||
            peer.close_on_wake || suspended.empty() || !frames_.hooks.empty() ||
            !suspended.hooks.empty() || &frames_ == &suspended) return std::nullopt;
        const auto& a = frames_.header(frames_.size() - 1);
        const auto& b = suspended.header(suspended.size() - 1);
        const auto first_plan = ResidentTurnPlan::inspect(image_, types_, a.function, a.block);
        if (!first_plan || !first_plan->guarantees_yield_if_successful(schedule.polls, limits_.task_quantum))
            return std::nullopt;
        const auto second_plan = ResidentTurnPlan::inspect(image_, types_, b.function, b.block);
        if (!second_plan) return std::nullopt;
        const auto primary_wake = resident.channel_origin(primary_id, true);
        const auto peer_wake = resident.channel_origin(peer_id, false);
        const bool channel_pair = primary_wake.has_value() && peer_wake.has_value();
        if (cancelled(primary.context) || cancelled(peer.context)) {
            ++resident.stats.pair_cancel_refusals;
            if (channel_pair) ++resident.stats.channel_pair_cancel_refusals;
            return std::nullopt;
        }
        if (allowance < 2 || steps_ >= limits_.max_steps || suspended.remaining_steps() == 0) {
            ++resident.stats.pair_budget_refusals;
            if (channel_pair) ++resident.stats.channel_pair_budget_refusals;
            return std::nullopt;
        }
        if (resident.root_generation > UINT64_MAX - 2 || schedule.ticks > UINT64_MAX - 2 || steps_ == UINT64_MAX)
            return std::nullopt;

        struct Packet {
            ResidentTurnIdentity id;
            const nvr::Block* block;
            const nvr::Graph* graph;
            std::array<ScalarOperand, 128> operands{};
            TurnWorkspace workspace;
            std::optional<ParallelWorkers::Claim> owner;
            std::optional<TurnReceipt> receipt;
            bool accessed = false;
            bool rooted = false;
        };
        const auto make_packet = [&](std::uint64_t task, std::uint64_t context, FrameStack& stack,
                                     const ResidentTurnPlan& chosen, unsigned worker) {
            const auto& block = image_.functions[chosen.function()].blocks[chosen.cursor()];
            const auto& graph = image_.graphs[chosen.graph()];
            auto remaining = stack.remaining_steps();
            if (worker == 0 && remaining != UINT64_MAX) ++remaining; // First charge already took place.
            Packet packet{{task, context, resident.find(task).task->generation, 0, remaining,
                           chosen.function(), chosen.cursor(), stack.size()}, &block, &graph, {},
                          {lanes(resident.wires[worker], std::size_t{graph.input_lanes} + graph.nodes.size())},
                          {}, {}, false, false};
            for (std::size_t i = 0; i < block.inputs.size(); ++i) {
                const auto& input = block.inputs[i];
                packet.operands[i] = {input.kind, input.index, nvr::lane_count(type(input.type)),
                                       input.kind == nvr::ValueKind::Constant ? const_values_[input.index] : 0};
            }
            return packet;
        };
        std::array packets{make_packet(primary_id, primary.context, frames_, *first_plan, 0),
                           make_packet(peer_id, peer.context, suspended, *second_plan, 1)};
        // Authority-only source addresses are never carried by a worker packet.
        const std::array origins{&frames_, &suspended};
        for (const auto& input : std::span(packets[1].operands).first(packets[1].block->inputs.size()))
            if (input.kind == nvr::ValueKind::Slot && !suspended.initialized(suspended.size() - 1)[input.index])
                return std::nullopt; // Preserve the peer's own checked fault boundary.

        // Pre-size both eventual authority graph outputs and the peer's
        // decoded exit scratch before acquiring the strict FIFO head.
        // block_plan initialization does not spend a language step.
        auto outputs = lanes(outputs_, std::max(packets[0].graph->outputs.size(), packets[1].graph->outputs.size()));
        (void)block_plan(second_plan->function(), second_plan->cursor());
        if (limits_.schedule && limits_.schedule->size() == limits_.schedule->capacity()) {
            auto& trace = *limits_.schedule;
            if (trace.size() == trace.max_size()) return std::nullopt;
            trace.reserve(trace.size() + std::min(trace.max_size() - trace.size(),
                                                 std::max(std::size_t{1}, trace.size() / 2)));
        }
        // A wrong exact expected head cannot disturb either queue.
        for (auto& packet : packets)
            packet.id.root_generation = ++resident.root_generation;
        const auto before = steps_ - 1;
        const auto tick = schedule.ticks;
        // The active primary is already absent from the canonical ready
        // deque; only the exact FIFO peer is removed before the second
        // retired turn. Both successor deques are allocated pre-grant.
        std::array<std::optional<PreparedResidentRequeue>, 2> requeues;
        const auto primary_owner = resident.live(primary_id);
        try {
            requeues[0].emplace(PreparedResidentRequeue{primary_id, tick, steps_, schedule.runnable, primary_owner});
            requeues[0]->successor.push_back(primary_id);
            requeues[1].emplace(PreparedResidentRequeue{peer_id, tick + 1, steps_ + 1,
                                                       requeues[0]->successor, {}});
            if (requeues[1]->successor.empty() || requeues[1]->successor.front() != peer_id)
                return std::nullopt;
            requeues[1]->successor.pop_front();
            requeues[1]->successor.push_back(peer_id);
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        if (resident_requeue_probe_ && resident_requeue_probe_->reject_first_staged_successor &&
            !resident_requeue_probe_->rejected_successors)
            requeues[1]->successor.back() = primary_id;
        if (!requeues[0]->matches_queue(schedule.runnable) ||
            !requeues[1]->matches_queue(requeues[0]->successor, true) || resident.live(primary_id) != primary_owner) {
            ++resident.stats.staged_poll_requeue_refusals;
            if (resident_requeue_probe_) ++resident_requeue_probe_->rejected_successors;
            return std::nullopt; // No strict FIFO take or frame movement took place.
        }
        auto retirement = ResidentPairRetirement::admit(
            packets[0].id, packets[1].id, tick, before, allowance, limits_.max_steps - before);
        if (!retirement) return std::nullopt;
        const std::array requests{
            ResidentFrameBatchEscrow::Request{origins[0], {0, {primary_id, packets[0].id.claim_generation,
                packets[0].id.root_generation, packets[0].id.function, packets[0].id.cursor}}},
            ResidentFrameBatchEscrow::Request{origins[1], {1, {peer_id, packets[1].id.claim_generation,
                packets[1].id.root_generation, packets[1].id.function, packets[1].id.cursor}}},
        };
        ResidentFrameBatchEscrow escrow(*this, resident.heap_access);
        if (!escrow.prepare(requests)) return std::nullopt;
        const std::array tickets{escrow.ticket(0), escrow.ticket(1)};
        for (unsigned i = 0; i < packets.size(); ++i) packets[i].rooted = escrow.rooted(i);
        const bool controls_this_pair = !resident_pair_channel_mode() || channel_pair;
        const bool wrong = controls_this_pair && limits_.reject_first_resident_peer_head && !resident.exercised_head_refusal;
        if (wrong) resident.exercised_head_refusal = true;
        if (!resident.preclaim_peer(peer_id, wrong)) {
            escrow.restore();
            ++resident.stats.pair_head_refusals;
            if (channel_pair) ++resident.stats.channel_pair_head_refusals;
            return std::nullopt;
        }
        packets[0].owner = primary_owner;
        packets[1].owner = resident.prepared_peer;
        requeues[1]->owner = packets[1].owner;
        if (channel_pair && resident.channel_origin(peer_id, true) != peer_wake) std::terminate();
        ++resident.stats.pairs_issued;
        struct Checkpoint {
            std::atomic<unsigned>& arrivals;
            std::atomic<unsigned>& positive;
            unsigned bit;
            bool seen = false;
            void arrive(bool first_node) noexcept {
                if (seen) return;
                seen = true;
                if (first_node) positive.fetch_or(bit, std::memory_order_release);
                arrivals.fetch_or(bit, std::memory_order_acq_rel);
                arrivals.notify_all();
                for (auto ready = arrivals.load(std::memory_order_acquire); ready != 3;
                     ready = arrivals.load(std::memory_order_acquire))
                    arrivals.wait(ready, std::memory_order_acquire);
            }
        };
        std::atomic<unsigned> arrived{0}, positive{0};
        const auto authority = std::this_thread::get_id();
        {
            escrow.detach();
            const std::array held{&escrow.held(0), &escrow.held(1)};
            resident.on_workers([&resident, &packets, &tickets, &held, &arrived, &positive, authority](std::size_t worker) {
                auto& packet = packets[worker];
                Checkpoint sync{arrived, positive, 1U << worker};
                const TurnJob job{*packet.graph, std::span(packet.operands).first(packet.block->inputs.size()),
                                  packet.id.frame_depth, tickets[worker], *packet.owner};
                packet.receipt = run_task_frame(*held[worker], job, packet.workspace, resident.coordinator,
                    *resident.heap_workers[worker], worker, packet.accessed, authority,
                    [](void* raw) noexcept { static_cast<Checkpoint*>(raw)->arrive(true); }, &sync);
                sync.arrive(false); // Even an untouched lane must release its peer.
            });
        }
        escrow.restore(); // Actual frames restored before roots, batch, then canonical effects.
        const auto receipt_ok = [&](unsigned index) {
            const auto& packet = packets[index];
            if (!packet.receipt || !packet.receipt->matches(tickets[index], *packet.owner, packet.graph->nodes.size()))
                return false;
            if (packet.receipt->matches(tickets[1U - index], *packet.owner, packet.graph->nodes.size()))
                std::terminate();
            ++resident.stats.stale_capsule_receipts_refused;
            const auto& previous = resident.find(packet.id.task).previous;
            if (previous) {
                if (packet.receipt->matches(tickets[index], *previous, packet.graph->nodes.size())) std::terminate();
                ++resident.stats.stale_capsule_receipts_refused;
            }
            resident.note_rooted_capsule(packet.id.task, packet.rooted);
            return true;
        };
        if (!receipt_ok(0) || !receipt_ok(1)) {
            ++resident.stats.peer_steps_revoked;
            if (channel_pair) ++resident.stats.channel_pair_peer_revoked;
            fault(TrapKind::InvalidTaskOperation, "resident scope pair dispatch: lost exact worker or frame custody");
        }
        resident.stats.rooted_worker_blocks += 2;
        resident.stats.returned_frame_packets += 2;
        resident.stats.worker_child_graphs += 2;
        const bool overlapped = positive.load(std::memory_order_acquire) == 3;
        if (overlapped) {
            ++resident.stats.paired_graph_overlaps;
            if (packets[0].rooted && packets[1].rooted && packets[0].id.function != packets[1].id.function)
                ++resident.stats.capsule_cross_function_overlaps;
            if (channel_pair && ++resident.stats.channel_pair_overlaps == 1)
                resident.stats.first_channel_pair = {*primary_wake, *peer_wake};
        }

        const auto commit = [&](const Packet& packet, PreparedResidentRequeue& recipe) -> std::optional<Event> {
            if (active_block_ != packet.block || &image_.graphs[active_block_->graph] != packet.graph)
                std::terminate();
            if (packet.receipt->failed_node) return fail_step(*packet.receipt->failed_node);
            auto result = outputs.first(packet.graph->outputs.size());
            for (std::size_t i = 0; i < result.size(); ++i) result[i] = packet.workspace.wires[packet.graph->outputs[i]];
            if (prepared_resident_requeue_) std::terminate();
            struct ClearRecipe {
                PreparedResidentRequeue*& current;
                ~ClearRecipe() { current = nullptr; }
            } clear{prepared_resident_requeue_};
            prepared_resident_requeue_ = &recipe;
            return finish_active_step();
        };
        auto event = commit(packets[0], *requeues[0]); // Includes choosing Trap instead of Poll and stopping both claims.
        if (event) {
            retirement->revoke();
            ++resident.stats.peer_steps_revoked;
            if (channel_pair) {
                ++resident.stats.channel_pair_peer_revoked;
                if (overlapped && event->kind == Event::Kind::Trapped)
                    ++resident.stats.channel_pair_overlapping_primary_traps;
            }
            return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
        }
        const bool injected = controls_this_pair && limits_.reject_first_resident_peer_result && !resident.exercised_result_refusal;
        if (injected) resident.exercised_result_refusal = true;
        auto actual_peer = packets[1].id;
        const bool matching = !suspended.empty() && suspended.size() == actual_peer.frame_depth &&
            suspended.header(suspended.size() - 1).function == actual_peer.function &&
            suspended.header(suspended.size() - 1).block == actual_peer.cursor &&
            suspended.remaining_steps() == actual_peer.call_steps_remaining &&
            peer.context == actual_peer.scope && peer.state == TaskState::Runnable &&
            requeues[1]->matches_queue(schedule.runnable, true) &&
            resident.prepared_peer && *resident.prepared_peer == *packets[1].owner &&
            resident.coordinator.owns_claim(1, *packets[1].owner);
        if (injected) ++actual_peer.root_generation; // Exercise the actual stale-receipt check, not the queue.
        const auto ready_head = schedule.runnable.empty() ? UINT64_MAX : schedule.runnable.front();
        if (!retirement->settle_peer(packets[0].id, actual_peer, schedule.ticks, steps_, ready_head,
                                     schedule.deciding && frames_.empty(),
                                     !matching || cancelled(peer.context) || steps_ >= limits_.max_steps)) {
            // Keep the exact peer claim for the ordinary next canonical
            // dispatch; its rejected result and reserved step are unspent.
            ++resident.stats.peer_steps_revoked;
            if (channel_pair) ++resident.stats.channel_pair_peer_revoked;
            return std::optional<std::optional<Event>>{std::in_place, std::nullopt};
        }
        if (auto next = begin_active_step<false, true>()) {
            ++resident.stats.peer_steps_revoked;
            if (channel_pair) ++resident.stats.channel_pair_peer_revoked;
            return std::optional<std::optional<Event>>{std::in_place, std::move(next)};
        }
        if (steps_ != before + 2 || scheduler_->current != peer_id || resident.current_worker != 1 ||
            resident.live(peer_id) != *packets[1].owner) std::terminate();
        ++resident.stats.peer_steps_retired;
        if (channel_pair) ++resident.stats.channel_pair_peer_retired;
        return std::optional<std::optional<Event>>{std::in_place, commit(packets[1], *requeues[1])};
    }

    static constexpr std::size_t reduction_blocks = ScalarSliceJob::max_blocks;
    static constexpr std::size_t q2_cohort_blocks = 12;

    enum class ReductionStop : std::uint8_t {
        Missing, Poll, Trap, GraphOverflow, InvalidOutput, Uninitialized, Unprepared, Credit, Cycle
    };

    struct ReducedBlock {
        const nvr::Graph* graph = nullptr;
        std::uint32_t cursor = nvr::absent;
        std::uint32_t selector = 0;
        unsigned selector_width = 0;
        std::vector<ScalarOperand> inputs;
        std::array<ScalarGraphExit, 8> exits; // No effect arguments or managed data.
        std::size_t exit_count = 0;
        std::array<ReductionStop, 8> terminals{};
    };

    template<std::size_t Capacity>
    struct ReductionPlanFor {
        std::array<ReducedBlock, Capacity> blocks;
        std::uint32_t function = nvr::absent;
        std::uint32_t initial_cursor = nvr::absent;
        std::size_t depth = 0;
        std::size_t count = 0, credit = 0;
        unsigned quantum = 1;
    };

    template<std::size_t Capacity>
    struct ReductionWorkspaceFor {
        struct Row {
            std::vector<std::int64_t> wires;
            std::optional<std::size_t> failed_node;
            std::uint32_t selected = nvr::absent;
        };
        std::array<Row, Capacity> rows;
        std::array<std::size_t, Capacity> order{};
        std::size_t executed = 0;
        ReductionStop stop = ReductionStop::Missing;
        std::uint32_t endpoint = nvr::absent;

        // q1 has at most one evaluation per frozen graph descriptor.
        // q2 may revisit a PC; each ordinal owns separate input/output bits.
        const Row& row_at(std::size_t step, unsigned quantum) const noexcept {
            return rows[quantum == 1 ? order[step] : step];
        }
    };
    using ReductionPlan = ReductionPlanFor<reduction_blocks>;
    using ReductionWorkspace = ReductionWorkspaceFor<reduction_blocks>;

    template<std::size_t Capacity>
    static void reduce_native(const FrameStack& held, const ReductionPlanFor<Capacity>& plan,
                              ReductionWorkspaceFor<Capacity>& output, void (*checkpoint)(void*) noexcept = nullptr,
                              void* checkpoint_context = nullptr) noexcept {
        // Only slots in immutable scalar descriptors may be loaded. Reads
        // consult this local overlay first; the actual continuation is const.
        std::array<std::optional<std::uint64_t>, ScalarSliceJob::max_slots> delta{};
        std::array<bool, Capacity> visited{};
        std::array<std::uint64_t, ScalarSliceJob::max_slots> writes{};
        unsigned polls = 0;
        const auto* slots = held.slots(plan.depth - 1);
        const auto* initialized = held.initialized(plan.depth - 1);
        const auto read = [&](const ScalarOperand& value, const ReducedBlock& block, const auto& row)
                -> std::optional<std::uint64_t> {
            if (value.kind == nvr::ValueKind::Slot) {
                if (delta[value.index]) return delta[value.index];
                if (initialized[value.index]) return slots[value.index];
                return {};
            }
            if (value.kind == nvr::ValueKind::Constant) return value.constant;
            std::uint64_t word = 0;
            for (unsigned bit = 0; bit < value.width; ++bit) {
                const auto value_lane = row.wires[block.graph->outputs[value.index + bit]];
                if (value_lane != 0 && value_lane != 1) return {};
                word |= static_cast<std::uint64_t>(value_lane) << bit;
            }
            return word;
        };
        auto cursor = plan.initial_cursor;
        for (;;) {
            output.endpoint = cursor;
            if (output.executed == plan.credit) {
                output.stop = ReductionStop::Credit;
                return;
            }
            std::size_t n = 0;
            while (n < plan.count && plan.blocks[n].cursor != cursor) ++n;
            if (n == plan.count || (plan.quantum == 1 && visited[n])) {
                output.stop = n == plan.count ? ReductionStop::Unprepared : ReductionStop::Cycle;
                return;
            }
            const auto& block = plan.blocks[n];
            auto& row = output.rows[plan.quantum == 1 ? n : output.executed];
            std::size_t lane = 0;
            for (const auto& operand : block.inputs) {
                const auto word = read(operand, block, row);
                if (!word) {
                    output.stop = ReductionStop::Uninitialized;
                    return; // Canonical next block owns uninitialized-slot ordering.
                }
                for (unsigned bit = 0; bit < operand.width; ++bit)
                    row.wires[lane++] = static_cast<std::int64_t>((*word >> bit) & 1U);
            }
            if (lane != block.graph->input_lanes) std::terminate();
            output.order[output.executed++] = n;
            visited[n] = true;
            row.failed_node = checkpoint && output.executed == 1 ?
                evaluate_kernel<true, false, true>(*block.graph, row.wires, nullptr, checkpoint, checkpoint_context) :
                evaluate_nodes(*block.graph, row.wires);
            if (row.failed_node) { output.stop = ReductionStop::GraphOverflow; return; }
            std::uint32_t selector = 0;
            for (unsigned bit = 0; bit < block.selector_width; ++bit) {
                const auto value = row.wires[block.graph->outputs[block.selector + bit]];
                if (value != 0 && value != 1) { output.stop = ReductionStop::InvalidOutput; return; }
                selector |= static_cast<std::uint32_t>(value) << bit;
            }
            if (selector >= block.exit_count) { output.stop = ReductionStop::InvalidOutput; return; }
            row.selected = selector;
            const auto& exit = block.exits[selector];
            const auto terminal = block.terminals[selector];
            const bool exhausts = terminal == ReductionStop::Poll && ++polls == plan.quantum;
            if (exit.resume == nvr::absent || exhausts) {
                output.stop = terminal;
                return;
            }
            // Resolve simultaneous assignments against the pre-step overlay.
            for (std::size_t i = 0; i < exit.assignments.size(); ++i) {
                const auto word = read(exit.assignments[i].second, block, row);
                if (!word) {
                    output.stop = exit.assignments[i].second.kind == nvr::ValueKind::Slot
                        ? ReductionStop::Uninitialized : ReductionStop::InvalidOutput;
                    return; // Canonical commit reports the precise assignment error.
                }
                writes[i] = *word;
            }
            for (std::size_t i = 0; i < exit.assignments.size(); ++i)
                delta[exit.assignments[i].first] = writes[i];
            cursor = exit.resume;
        }
    }

    template<std::size_t Capacity>
    bool prepare_reduction_plan(const FrameStack& stack, std::size_t allowed,
                                ReductionPlanFor<Capacity>& plan, ReductionWorkspaceFor<Capacity>& output,
                                unsigned quantum = 1) {
        if (stack.empty() || !allowed || allowed > Capacity || !quantum || quantum > 2) return false;
        plan.depth = stack.size();
        plan.credit = allowed;
        plan.quantum = quantum;
        const auto& header = stack.header(plan.depth - 1);
        plan.function = header.function;
        plan.initial_cursor = header.block;
        const auto& fn = image_.functions[plan.function];
        if (fn.frame_types.size() > ScalarSliceJob::max_slots || !stack.hooks.empty()) return false;
        std::size_t max_wires = 0;
        const auto prepare = [&](std::uint32_t cursor, std::size_t slot) {
            ScalarGraphBlock verified;
            if (!prepare_scalar_block(fn, cursor, verified, false, false, quantum == 2)) return false;
            max_wires = std::max(max_wires, verified.wires.size());
            if (quantum == 1) output.rows[slot].wires = std::move(verified.wires);
            plan.blocks[slot] = {verified.graph, cursor, verified.selector, verified.selector_width,
                                 std::move(verified.inputs), std::move(verified.exits), verified.exit_count, {}};
            for (std::size_t i = 0; i < verified.exit_count; ++i) {
                const auto& exit = fn.blocks[cursor].exits[i];
                if (exit.kind == nvr::ExitKind::Trap) plan.blocks[slot].terminals[i] = ReductionStop::Trap;
                else if (exit.kind == nvr::ExitKind::Continue && exit.poll)
                    plan.blocks[slot].terminals[i] = ReductionStop::Poll;
            }
            return true;
        };
        if (!prepare(plan.initial_cursor, 0)) return false;
        plan.count = 1;
        for (std::size_t i = 0; i < plan.count && plan.count < allowed; ++i) {
            const auto& current = plan.blocks[i];
            for (std::size_t n = 0; n < current.exit_count && plan.count < allowed; ++n) {
                const auto next = current.exits[n].resume;
                auto prepared = std::span(plan.blocks).first(plan.count);
                if (next != nvr::absent && std::ranges::find(prepared, next, &ReducedBlock::cursor) == prepared.end() &&
                    prepare(next, plan.count)) ++plan.count;
            }
        }
        if (quantum == 2)
            for (auto& row : std::span(output.rows).first(allowed)) row.wires.resize(max_wires);
        // Resize, not just reserve: subsequent retirement uses spans and
        // previously prepared plans, including assignment result scratch.
        for (auto& prepared : std::span(plan.blocks).first(plan.count)) {
            if (outputs_.size() < prepared.graph->outputs.size()) outputs_.resize(prepared.graph->outputs.size());
            if (inputs_.size() < prepared.graph->input_lanes) inputs_.resize(prepared.graph->input_lanes);
            (void)block_plan(plan.function, prepared.cursor);
        }
        return true;
    }

    std::optional<std::optional<Event>> try_resident_reduction(std::uint64_t allowance) {
        auto& resident = *resident_scope_;
        if (limits_.scheduler_execution != SchedulerExecution::ResidentScopeReduction || !scheduler_->current)
            return std::nullopt;
        const auto task = scheduler_->current, tick = scheduler_->ticks, initial_step = steps_;
        const auto context = current_task().context;
        const auto anchor = resident.selected_anchor;
        const auto owner = resident.live(task);
        const auto depth = frames_.size();
        const bool q1 = limits_.task_quantum == 1;
        const bool selected_start = q1 && anchor.claim && *anchor.claim == owner && anchor.scope == context &&
            anchor.tick == tick && anchor.before_steps < initial_step && initial_step - anchor.before_steps == 1 &&
            anchor.depth == depth && anchor.function == frames_.header(depth - 1).function &&
            anchor.block == frames_.header(depth - 1).block && !scheduler_->polls && !scheduler_->deciding;
        // A selected certificate owns a bounded immutable FIFO witness.
        // Neither native graph execution nor the receipt can choose work.
        std::array<std::uint64_t, ResidentScopeDispatcher::capacity> ready_before;
        const auto ready_count = selected_start ? scheduler_->runnable.size() : 0;
        if (ready_count > ready_before.size()) return std::nullopt;
        if (ready_count) std::ranges::copy(scheduler_->runnable, ready_before.begin());
        const bool had_competitor = ready_count != 0;
        if (cancelled(context)) {
            ++resident.stats.reduction_cancel_refusals;
            if (selected_start) ++resident.stats.whole_turn_cancel_refusals;
            return std::nullopt;
        }
        // Canonical begin_active_step has already charged the first block.
        const auto allowed = std::min({static_cast<std::uint64_t>(reduction_blocks), allowance,
            limits_.max_steps - steps_ + 1, frames_.remaining_steps() == UINT64_MAX ? UINT64_MAX :
                                             frames_.remaining_steps() + 1});
        ReductionPlan plan;
        ReductionWorkspace output;
        if (allowed < 2) {
            const auto& header = frames_.header(depth - 1);
            if (ResidentTurnPlan::inspect(image_, types_, header.function, header.block)) {
                ++resident.stats.reduction_budget_refusals;
                if (selected_start) ++resident.stats.whole_turn_credit_refusals;
            }
            return std::nullopt;
        }
        try {
            if (!prepare_reduction_plan(frames_, allowed, plan, output) || plan.count < 2) return std::nullopt;
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        const auto& fn = image_.functions[plan.function];
        if (resident.root_generation == UINT64_MAX) return std::nullopt;
        const auto root = register_escrow_roots(task, ++resident.root_generation, frames_);
        if (!root) return std::nullopt;
        const bool rooted = find_escrow_roots(*root)->count != 0;
        const auto loan = resident.heap_access.offer_frame({task, owner.task().generation, resident.root_generation,
                                                            plan.function, plan.initial_cursor});
        if (!loan) {
            unregister_escrow_roots(*root);
            return std::nullopt;
        }
        const auto authority = std::this_thread::get_id();
        std::optional<TurnReceipt> receipt;
        bool accessed = false;
        {
            TaskFrameLoan custody(frames_);
            const auto& held = custody.held();
            resident.on_worker_at(0, [&resident, &held, &plan, &output, &receipt, &accessed, &loan, &owner, authority] {
                receipt = evaluate_frame_loan(held, *loan, owner, plan.depth, resident.coordinator,
                    *resident.heap_workers[0], 0, accessed, authority,
                    [&](const FrameStack& exact) -> std::optional<std::size_t> {
                        reduce_native(exact, plan, output);
                        return {}; // Individual checked faults are indexed in the private rows.
                    });
            });
        }
        if (!accessed && !resident.heap_access.revoke_offered_frame(*loan)) std::terminate();
        unregister_escrow_roots(*root);
        if (!resident.heap_access.retire_frame(*loan)) std::terminate();
        if (!receipt || !receipt->matches(*loan, owner, 0) || current_task().context != context ||
            scheduler_->current != task || scheduler_->ticks != tick || steps_ != initial_step ||
            resident.live(task) != owner || frames_.size() != plan.depth ||
            frames_.header(plan.depth - 1).function != plan.function ||
            frames_.header(plan.depth - 1).block != plan.initial_cursor || output.executed > plan.count ||
            output.executed > plan.credit || output.stop == ReductionStop::Missing ||
            output.endpoint >= fn.blocks.size())
            fault(TrapKind::InvalidTaskOperation, "resident reduction: lost exact frame or result custody");
        if (!output.executed) {
            if (output.stop != ReductionStop::Uninitialized || output.endpoint != plan.initial_cursor)
                fault(TrapKind::InvalidTaskOperation, "resident reduction: empty endpoint receipt mismatch");
            if (selected_start) ++resident.stats.whole_turn_uninitialized;
            return std::nullopt; // Exact ordinary block remains begun; the certificate grants nothing.
        }
        ++resident.stats.reductions_issued;
        resident.note_rooted_capsule(task, rooted);
        ++resident.stats.rooted_worker_blocks;
        ++resident.stats.returned_frame_packets;
        std::array<bool, reduction_blocks> retired{};
        for (std::size_t i = 0; i < output.executed; ++i) {
            const auto index = output.order[i];
            if (index >= plan.count || std::exchange(retired[index], true) || scheduler_->deciding ||
                cancelled(context) || steps_ != initial_step + (i ? i - 1 : 0) ||
                frames_.size() != plan.depth || scheduler_->current != task || scheduler_->ticks != tick ||
                frames_.header(plan.depth - 1).function != plan.function ||
                frames_.header(plan.depth - 1).block != plan.blocks[index].cursor)
                fault(TrapKind::InvalidTaskOperation, "resident reduction: stale or reordered block receipt");
            if (i != 0) {
                if (auto event = begin_active_step<false, true>()) return std::optional<std::optional<Event>>{std::in_place, *event};
            }
            const auto& block = plan.blocks[index];
            const auto& row = output.rows[index];
            if (active_block_ != &fn.blocks[block.cursor] || &image_.graphs[active_block_->graph] != block.graph ||
                !std::ranges::equal(materialize_inputs(), std::span(row.wires).first(block.graph->input_lanes)) ||
                (row.failed_node && *row.failed_node >= block.graph->nodes.size()))
                fault(TrapKind::InvalidTaskOperation, "resident reduction: stale graph inputs or result");
            ++resident.stats.reduction_blocks;
            if (i == 1) ++resident.stats.multi_block_reductions;
            ++resident.stats.worker_child_graphs;
            const bool last = i + 1 == output.executed;
            if (row.failed_node) {
                if (!last || output.stop != ReductionStop::GraphOverflow || output.endpoint != block.cursor)
                    fault(TrapKind::InvalidTaskOperation, "resident reduction: stale graph-trap endpoint");
                ++resident.stats.reduction_overflows;
                if (selected_start) ++resident.stats.whole_turn_traps;
                return std::optional<std::optional<Event>>{std::in_place, fail_step(*row.failed_node)};
            }
            auto values = std::span(outputs_).first(block.graph->outputs.size());
            for (std::size_t n = 0; n < values.size(); ++n) values[n] = row.wires[block.graph->outputs[n]];
            const auto selected = select(*active_block_, *active_plan_); // Canonical nonbinary/selector trap.
            if (row.selected != selected)
                fault(TrapKind::InvalidTaskOperation, "resident reduction: result selector mismatch");
            const auto& exit = active_block_->exits[selected];
            if (!last && (exit.kind != nvr::ExitKind::Continue || exit.poll))
                fault(TrapKind::InvalidTaskOperation, "resident reduction: result crosses an authority boundary");
            if (last && exit.poll && (output.stop != ReductionStop::Poll || output.endpoint != block.cursor))
                fault(TrapKind::InvalidTaskOperation, "resident reduction: stale poll endpoint");
            if (last && exit.kind == nvr::ExitKind::Trap &&
                (output.stop != ReductionStop::Trap || output.endpoint != block.cursor))
                fault(TrapKind::InvalidTaskOperation, "resident reduction: stale language-trap endpoint");
            if (block.exit_count > 1) ++resident.stats.reduction_branch_steps;
            if (exit.poll) ++resident.stats.reduction_poll_stops;
            auto event = finish_active_step();
            if (event) {
                if (event->kind == Event::Kind::Trapped) {
                    ++resident.stats.reduction_traps;
                    if (selected_start) {
                        if (event->trap.kind == TrapKind::UninitializedSlot) ++resident.stats.whole_turn_uninitialized;
                        else ++resident.stats.whole_turn_traps;
                    }
                }
                return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
            }
            if (last && q1 && exit.poll) {
                if (!selected_start) {
                    ++resident.stats.whole_turn_midturn_poll_refusals;
                } else if (!had_competitor) {
                    if (scheduler_->deciding || frames_.empty())
                        fault(TrapKind::InvalidTaskOperation, "resident reduction: uncontended poll changed task ownership");
                    ++resident.stats.whole_turn_uncontended_polls;
                } else {
                    const auto& suspended = current_task().continuation.suspended();
                    if (!scheduler_->deciding || !frames_.empty() || scheduler_->runnable.size() != ready_count + 1 ||
                        scheduler_->runnable.back() != task ||
                        !std::equal(ready_before.begin(), ready_before.begin() + ready_count, scheduler_->runnable.begin()) ||
                        scheduler_->ticks != anchor.tick || current_task().state != TaskState::Runnable ||
                        current_task().since_tick != tick || resident.current ||
                        resident.find(task).previous != anchor.claim || suspended.size() != plan.depth ||
                        suspended.header(plan.depth - 1).function != plan.function ||
                        suspended.header(plan.depth - 1).block != exit.resume)
                        fault(TrapKind::InvalidTaskOperation, "resident reduction: canonical whole-turn retirement mismatch");
                    ++resident.stats.whole_turn_yields;
                    if (output.executed > 1 && ++resident.stats.whole_turn_multi_block == 1)
                        resident.stats.first_whole_turn = {task, tick, initial_step, steps_, plan.function,
                                                          plan.initial_cursor, block.cursor};
                }
            } else if (last && !exit.poll && exit.kind == nvr::ExitKind::Continue) {
                // Any surviving prefix stops at the real unchanged next
                // cursor. No subsequent effect has executed or been granted.
                if (scheduler_->deciding || frames_.size() != plan.depth ||
                    frames_.header(plan.depth - 1).block != output.endpoint)
                    fault(TrapKind::InvalidTaskOperation, "resident reduction: stale unfinished endpoint");
                if (selected_start) {
                    if (output.stop == ReductionStop::Credit) ++resident.stats.whole_turn_credit_refusals;
                    else if (output.stop == ReductionStop::Uninitialized) ++resident.stats.whole_turn_uninitialized;
                    else if (output.stop == ReductionStop::Unprepared) {
                        const auto& next = fn.blocks[output.endpoint];
                        using Kind = nvr::ExitKind;
                        const auto has = [&](Kind kind) {
                            return std::ranges::any_of(next.exits, [kind](const auto& end) { return end.kind == kind; });
                        };
                        if (has(Kind::Call)) ++resident.stats.whole_turn_call_boundaries;
                        else if (has(Kind::Return)) ++resident.stats.whole_turn_return_boundaries;
                        else if (has(Kind::Scheduler)) ++resident.stats.whole_turn_scheduler_boundaries;
                        else ++resident.stats.whole_turn_other_boundaries;
                    } else if (output.stop == ReductionStop::Cycle) ++resident.stats.whole_turn_other_boundaries;
                }
            }
        }
        return std::optional<std::optional<Event>>{std::in_place, std::nullopt};
    }

    // Inspect only the opaque result's structural path. Canonical retirement
    // below still validates graph inputs and derives each selected exit from
    // its native graph wires before applying it to the actual continuation.
    template<std::size_t Capacity>
    bool full_cohort_turn(const ReductionPlanFor<Capacity>& plan,
                          const ReductionWorkspaceFor<Capacity>& result) const noexcept {
        if (result.executed == 0 || result.executed > plan.credit || result.executed > Capacity ||
            (plan.quantum == 1 && result.executed > plan.count)) return false;
        auto cursor = plan.initial_cursor;
        unsigned polls = 0;
        std::array<bool, Capacity> visited{};
        for (std::size_t i = 0; i < result.executed; ++i) {
            const auto row = result.order[i];
            if (row >= plan.count || (std::exchange(visited[row], true) && plan.quantum == 1)) return false;
            const auto& block = plan.blocks[row];
            if (block.cursor != cursor) return false;
            const auto& evaluated = result.row_at(i, plan.quantum);
            const bool last = i + 1 == result.executed;
            if (evaluated.failed_node)
                return last && result.stop == ReductionStop::GraphOverflow && result.endpoint == cursor &&
                    *evaluated.failed_node < block.graph->nodes.size();
            if (evaluated.selected >= block.exit_count) return false;
            const auto& exit = image_.functions[plan.function].blocks[cursor].exits[evaluated.selected];
            const bool exhausts = exit.kind == nvr::ExitKind::Continue && exit.poll && ++polls == plan.quantum;
            if (last) {
                if (result.endpoint != cursor) return false;
                return (exhausts && result.stop == ReductionStop::Poll) ||
                    (exit.kind == nvr::ExitKind::Trap && result.stop == ReductionStop::Trap);
            }
            if (exit.kind != nvr::ExitKind::Continue || exhausts) return false;
            cursor = exit.resume;
        }
        return false;
    }

    template<std::size_t Capacity>
    std::optional<std::optional<Event>> try_resident_cohort(std::uint64_t allowance) {
        const auto quantum = limits_.task_quantum;
        auto& resident = *resident_scope_;
        auto& schedule = *scheduler_;
        const auto& anchor = resident.selected_anchor;
        const auto task = schedule.current, tick = schedule.ticks;
        if (!task || frames_.empty() || schedule.runnable.size() < 2 || resident.current_worker != 0 ||
            !schedule.requests.empty() || !schedule.deadlines.empty() || !schedule.cancellations.empty() ||
            resident.cohort_batch || !anchor.claim || *anchor.claim != resident.live(task) ||
            anchor.scope != current_task().context || anchor.tick != tick || schedule.polls || schedule.deciding ||
            anchor.before_steps >= steps_ || steps_ - anchor.before_steps != 1 || anchor.depth != frames_.size() ||
            anchor.function != frames_.back().function || anchor.block != frames_.back().block)
            return std::nullopt;
        if (tick > UINT64_MAX - 2 || resident.root_generation > UINT64_MAX - 3) return std::nullopt;
        const auto peer_a = schedule.runnable[0], peer_b = schedule.runnable[1];
        if (!peer_a || !peer_b || task == peer_a || task == peer_b || peer_a == peer_b) return std::nullopt;
        const std::array ids{task, peer_a, peer_b};
        const std::array tasks{&current_task(), &schedule.tasks.at(peer_a), &schedule.tasks.at(peer_b)};
        const std::array origins{&frames_, &tasks[1]->continuation.suspended(), &tasks[2]->continuation.suspended()};
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            const auto& child = *tasks[i];
            if (!child.started || child.deferred_fault || child.close_on_wake || origins[i]->empty() ||
                cancelled(child.context) || child.state != (i ? TaskState::Runnable : TaskState::Running))
                return std::nullopt;
        }
        const auto initial_steps = steps_;
        // Cap all precomputed work to the real slice/global allowance.
        // A's first block is already charged, but still counts in allowance.
        const auto max_per_turn = std::min({static_cast<std::uint64_t>(Capacity),
            allowance / ids.size(), (limits_.max_steps - initial_steps + 1) / ids.size()});
        if (max_per_turn < quantum) {
            ++resident.stats.cohort_budget_refusals;
            return std::nullopt;
        }
        struct Lane {
            ReductionPlanFor<Capacity> plan;
            ReductionWorkspaceFor<Capacity> result;
            std::uint64_t scope = 0, call_credit = 0;
            std::optional<ParallelWorkers::Claim> claim;
            std::optional<TurnReceipt> receipt;
            bool rooted = false, accessed = false;
        };
        std::array<Lane, 3> lanes;
        std::array<std::optional<PreparedResidentRequeue>, 3> requeues;
        ResidentFrameBatchEscrow escrow(*this, resident.heap_access);
        try {
            for (std::size_t i = 0; i < lanes.size(); ++i) {
                auto& lane = lanes[i];
                lane.scope = tasks[i]->context;
                lane.call_credit = origins[i]->remaining_steps();
                const auto charged = !i && lane.call_credit != UINT64_MAX ? 1U : 0U;
                const auto available = std::min(max_per_turn, lane.call_credit + charged);
                if (available < quantum) {
                    ++resident.stats.cohort_budget_refusals;
                    return std::nullopt;
                }
                if (!prepare_reduction_plan(*origins[i], static_cast<std::size_t>(available), lane.plan, lane.result, quantum))
                    return std::nullopt;
            }
            if (limits_.schedule) {
                auto& trace = *limits_.schedule;
                if (trace.max_size() - trace.size() < 2) return std::nullopt;
                if (trace.capacity() - trace.size() < 2)
                    trace.reserve(trace.size() + std::min(trace.max_size() - trace.size(),
                                                          std::max(std::size_t{2}, trace.size() / 2)));
            }
            for (std::size_t i = 0; i < lanes.size(); ++i) {
                const auto& prior = i ? requeues[i - 1]->successor : schedule.runnable;
                requeues[i].emplace(PreparedResidentRequeue{ids[i], tick + i, 0, prior, {}});
                if (i) {
                    if (prior.empty() || prior.front() != ids[i]) return std::nullopt;
                    requeues[i]->successor.pop_front();
                }
                requeues[i]->successor.push_back(ids[i]);
                if (!requeues[i]->matches_queue(prior, i != 0)) return std::nullopt;
            }
            std::array<ResidentFrameBatchEscrow::Request, 3> requests{};
            for (std::size_t i = 0; i < lanes.size(); ++i) {
                const auto& plan = lanes[i].plan;
                requests[i] = {origins[i], {i, {ids[i], resident.find(ids[i]).task->generation,
                    ++resident.root_generation, plan.function, plan.initial_cursor}}};
            }
            if (!escrow.prepare(requests)) return std::nullopt;
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        const bool reject_head = limits_.reject_first_resident_peer_head && !resident.exercised_head_refusal;
        if (reject_head) resident.exercised_head_refusal = true;
        if (!resident.reserve_cohort({peer_a, peer_b}, reject_head)) {
            ++resident.stats.cohort_head_refusals;
            return std::nullopt;
        }
        struct UnwindCohort {
            ResidentFrameBatchEscrow& frames;
            ResidentScopeDispatcher& resident;
            ResidentFifoAuthority* transcript;
            ResidentFifoAbortedWave pulse;
            ~UnwindCohort() {
                frames.restore();
                if (resident.cohort_batch) {
                    for (auto i = 0U; i < resident.cohort_grants.size(); ++i)
                        if (resident.cohort_grants[i]) {
                            if (resident.cohort_grants[i]->claim.task().payload != pulse.unselected[i].task)
                                std::terminate();
                            ++pulse.restored;
                        }
                    resident.cohort_select_next = false;
                    resident.restore_cohort();
                    if (transcript && transcript->failed()) transcript->restored_unspent(pulse);
                }
            }
        } unwind{escrow, resident, resident_fifo_authority_, {}};
        unwind.pulse.selector_tick = tick;
        for (auto i = 0U; i < unwind.pulse.unselected.size(); ++i)
            unwind.pulse.unselected[i] = {ids[i + 1], tick + i + 1, lanes[i + 1].plan.function,
                                         lanes[i + 1].plan.initial_cursor};
        lanes[0].claim = anchor.claim;
        lanes[1].claim = resident.cohort_grants[0]->claim;
        lanes[2].claim = resident.cohort_grants[1]->claim;
        for (std::size_t i = 0; i < lanes.size(); ++i) {
            lanes[i].rooted = escrow.rooted(i);
            requeues[i]->owner = lanes[i].claim;
        }
        const std::array tickets{escrow.ticket(0), escrow.ticket(1), escrow.ticket(2)};
        const auto authority = std::this_thread::get_id();
        std::atomic<unsigned> reached{0}, graph_work{0};
        struct Checkpoint {
            std::atomic<unsigned>& reached;
            std::atomic<unsigned>& graph_work;
            unsigned bit;
            bool seen = false;
            void arrive(bool checked_node) noexcept {
                if (std::exchange(seen, true)) return;
                if (checked_node) graph_work.fetch_or(bit, std::memory_order_release);
                reached.fetch_or(bit, std::memory_order_acq_rel);
                reached.notify_all();
                for (auto arrived = reached.load(std::memory_order_acquire); arrived != 7;
                     arrived = reached.load(std::memory_order_acquire)) reached.wait(arrived, std::memory_order_acquire);
            }
        };
        escrow.detach();
        const std::array held{&escrow.held(0), &escrow.held(1), &escrow.held(2)};
        resident.on_workers([&](std::size_t worker) {
            auto& lane = lanes[worker];
            Checkpoint sync{reached, graph_work, 1U << worker};
            lane.receipt = evaluate_frame_loan(*held[worker], tickets[worker], *lane.claim, lane.plan.depth,
                resident.coordinator, *resident.heap_workers[worker], worker, lane.accessed, authority,
                [&](const FrameStack& stack) -> std::optional<std::size_t> {
                    reduce_native(stack, lane.plan, lane.result, [](void* raw) noexcept {
                        static_cast<Checkpoint*>(raw)->arrive(true);
                    }, &sync);
                    return {};
                });
            sync.arrive(false); // Malformed/refused lane must release the others.
        });
        escrow.restore();

        ++resident.stats.cohorts_issued;
        const bool overlap = graph_work.load(std::memory_order_acquire) == 7;
        unwind.pulse.overlapped = overlap;
        const bool distinct = overlap && lanes[0].rooted && lanes[1].rooted && lanes[2].rooted &&
            lanes[0].plan.function != lanes[1].plan.function && lanes[0].plan.function != lanes[2].plan.function &&
            lanes[1].plan.function != lanes[2].plan.function;
        if (overlap) ++resident.stats.cohorts_overlapped;
        if (distinct) ++resident.stats.cohorts_distinct_functions;
        bool full = true, terminal_prefix = false;
        for (std::size_t i = 0; i < lanes.size(); ++i) {
            const auto& lane = lanes[i];
            if (!lane.receipt || !lane.receipt->matches(tickets[i], *lane.claim, 0) ||
                !resident.coordinator.owns_claim(i, *lane.claim) || origins[i]->size() != lane.plan.depth ||
                origins[i]->back().function != lane.plan.function || origins[i]->back().block != lane.plan.initial_cursor ||
                origins[i]->remaining_steps() != lane.call_credit || tasks[i]->context != lane.scope)
                fault(TrapKind::InvalidTaskOperation, "resident cohort: lost exact frame receipt");
            if (!terminal_prefix && full) {
                full = full_cohort_turn(lane.plan, lane.result);
                if (full) terminal_prefix = lane.result.stop != ReductionStop::Poll;
                else if (lane.result.stop == ReductionStop::Credit) ++resident.stats.cohort_credit_rollbacks;
                else if (lane.result.stop == ReductionStop::Unprepared) {
                    const auto& fn = image_.functions[lane.plan.function];
                    if (lane.result.endpoint < fn.blocks.size() &&
                        std::ranges::any_of(fn.blocks[lane.result.endpoint].exits, [](const auto& exit) {
                            return exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::Return ||
                                   exit.kind == nvr::ExitKind::Scheduler || exit.kind == nvr::ExitKind::State;
                        })) ++resident.stats.cohort_effect_rollbacks;
                }
            }
        }
        if (limits_.reject_first_resident_peer_result && !resident.exercised_result_refusal) {
            resident.exercised_result_refusal = true;
            if (lanes[1].receipt->matches(tickets[2], *lanes[1].claim, 0)) std::terminate();
            ++resident.stats.cohort_stale_result_refusals;
            resident.restore_cohort();
            return std::nullopt;
        }
        if (!full) {
            ++resident.stats.cohort_endpoint_refusals;
            resident.restore_cohort();
            return std::nullopt; // A's first canonical block remains begun; no returned data applied.
        }

        const auto verify_current = [&](std::size_t i, std::uint32_t cursor, unsigned polls) {
            const auto& lane = lanes[i];
            if (schedule.deciding || schedule.current != ids[i] || schedule.ticks != tick + i || schedule.polls != polls ||
                frames_.size() != lane.plan.depth || frames_.back().function != lane.plan.function ||
                frames_.back().block != cursor || current_task().context != lane.scope ||
                resident.current_worker != i || resident.live(ids[i]) != *lane.claim)
                fault(TrapKind::InvalidTaskOperation, "resident cohort: stale canonical turn");
        };
        const bool publish_witness = distinct && !terminal_prefix && !resident.stats.first_cohort[0].task;
        for (std::size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            auto& recipe = *requeues[i];
            if (i) {
                if (!schedule.deciding || !frames_.empty() || schedule.ticks != tick + i - 1 ||
                    schedule.runnable.empty() || schedule.runnable.front() != ids[i] ||
                    !recipe.matches_queue(schedule.runnable, true) || cancelled(tasks[i]->context)) {
                    resident.restore_cohort();
                    return std::optional<std::optional<Event>>{std::in_place, std::nullopt};
                }
                resident.cohort_select_next = true;
            }
            const auto first_step = steps_ + static_cast<unsigned>(i != 0);
            std::array<bool, Capacity> retired{};
            unsigned polls = 0;
            for (std::size_t j = 0; j < lane.result.executed; ++j) {
                const auto row_index = lane.result.order[j];
                const auto& chosen = lane.plan.blocks[row_index];
                const auto& row = lane.result.row_at(j, quantum);
                const bool repeated_after_poll = std::exchange(retired[row_index], true) && polls != 0;
                if (i || j) {
                    if (steps_ + 1 != first_step + j) std::terminate();
                    if (auto event = begin_active_step<false, true>())
                        return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
                }
                verify_current(i, chosen.cursor, polls);
                if (steps_ != first_step + j || active_block_ != &image_.functions[lane.plan.function].blocks[chosen.cursor] ||
                    &image_.graphs[active_block_->graph] != chosen.graph ||
                    !std::ranges::equal(materialize_inputs(), std::span(row.wires).first(chosen.graph->input_lanes)))
                    fault(TrapKind::InvalidTaskOperation, "resident cohort: stale graph inputs");
                const bool last = j + 1 == lane.result.executed;
                if (publish_witness && last)
                    resident.stats.first_cohort[i] = {ids[i], tick + i, first_step, steps_,
                                                     lane.plan.function, lane.plan.initial_cursor, chosen.cursor};
                if (resident_fifo_authority_ && last) {
                    const ResidentFifoSite site{ids[i], tick + i, steps_, lane.plan.function, chosen.cursor};
                    if (i == 2 && distinct && lane.result.stop == ReductionStop::Poll)
                        resident_fifo_authority_->native_proof(site, ResidentFifoAuthority::NativeProof::third_poll);
                    if (i == 1 && overlap && (lane.result.stop == ReductionStop::Trap ||
                                             lane.result.stop == ReductionStop::GraphOverflow))
                        resident_fifo_authority_->native_proof(site, ResidentFifoAuthority::NativeProof::middle_trap);
                }
                std::optional<Event> event;
                bool is_poll = false;
                std::uint32_t resume = nvr::absent;
                if (row.failed_node) event = fail_step(*row.failed_node);
                else {
                    auto values = std::span(outputs_).first(chosen.graph->outputs.size());
                    for (std::size_t n = 0; n < values.size(); ++n) values[n] = row.wires[chosen.graph->outputs[n]];
                    if (select(*active_block_, *active_plan_) != row.selected)
                        fault(TrapKind::InvalidTaskOperation, "resident cohort: stale graph selector");
                    const auto& exit = active_block_->exits[row.selected];
                    is_poll = exit.kind == nvr::ExitKind::Continue && exit.poll;
                    resume = exit.resume;
                    if (is_poll && ((polls + 1 == quantum) != last))
                        fault(TrapKind::InvalidTaskOperation, "resident cohort: poll retirement ordinal mismatch");
                    recipe.step = steps_;
                    if (is_poll && last) prepared_resident_requeue_ = &recipe;
                    struct ResetRecipe {
                        PreparedResidentRequeue*& recipe;
                        ~ResetRecipe() { recipe = nullptr; }
                    } reset{prepared_resident_requeue_};
                    event = finish_active_step();
                }
                if (event) {
                    if (event->kind == Event::Kind::Trapped) {
                        resident.stats.cohort_unspent_on_trap += lanes.size() - i - 1;
                        if (i == 1 && overlap) ++resident.stats.cohort_middle_traps;
                    }
                    return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
                }
                if (repeated_after_poll) {
                    ++resident.stats.q2_cohort_repeated_after_poll;
                    if (publish_witness) ++resident.stats.first_q2_cohort[i].repeated_after_poll;
                }
                if (is_poll) ++polls;
                if (is_poll && !last) {
                    // Canonical q2's first poll is a real charged block,
                    // not an early publication. Both projected peers (or
                    // the remaining suffix) stay in exactly the same FIFO.
                    verify_current(i, resume, polls);
                    if (quantum != 2 || polls != 1 || !recipe.matches_queue(schedule.runnable))
                        fault(TrapKind::InvalidTaskOperation, "resident cohort: first poll changed the FIFO");
                    ++resident.stats.q2_cohort_retained_polls;
                    if (publish_witness) {
                        resident.stats.first_q2_cohort[i].first_poll_step = steps_;
                        resident.stats.first_q2_cohort[i].first_poll_cursor = chosen.cursor;
                    }
                }
                if (last) {
                    const auto& parked = current_task().continuation.suspended();
                    if (!is_poll || polls != quantum || !schedule.deciding || !frames_.empty() ||
                        resident.current || schedule.runnable.empty() || schedule.runnable.back() != ids[i] ||
                        resident.find(ids[i]).previous != lane.claim || parked.size() != lane.plan.depth ||
                        parked.header(lane.plan.depth - 1).function != lane.plan.function ||
                        parked.header(lane.plan.depth - 1).block != resume)
                        fault(TrapKind::InvalidTaskOperation, "resident cohort: poll failed to end exact turn");
                    unwind.pulse.accepted_poll = ResidentFifoSite{ids[i], tick + i, steps_, lane.plan.function, chosen.cursor};
                    if (i) ++resident.stats.cohort_peer_turns;
                }
            }
        }
        ++resident.stats.cohorts_retired;
        return std::optional<std::optional<Event>>{std::in_place, std::nullopt};
    }

    static constexpr unsigned helper_block_limit = 8;

    // Direct scalar leaves only. The ordinary tier-0 VM evaluates the
    // actual helper; this check budgets a bounded sidecar and proves it
    // cannot schedule, publish a shared effect, call again or hold a root.
    bool scalar_helper(const nvr::Function& fn) const {
        if (fn.blocks.empty() || fn.blocks.size() > helper_block_limit || !fn.more_results.empty() ||
            !detached_scalar(fn.result_type) || fn.frame_types.size() > ScalarSliceJob::max_slots ||
            !std::ranges::all_of(fn.frame_types, [&](auto id) { return detached_scalar(id); })) return false;
        std::array<std::uint8_t, helper_block_limit> visited{};
        const auto acyclic = [&](auto&& self, std::uint32_t pos) -> bool {
            if (pos >= fn.blocks.size() || visited[pos] == 1) return false;
            if (visited[pos] == 2) return true;
            visited[pos] = 1;
            const auto& block = fn.blocks[pos];
            if (!std::ranges::all_of(block.inputs, [&](const auto& input) { return detached_scalar(input.type); }))
                return false;
            for (const auto& exit : block.exits) {
                if (exit.poll) return false;
                switch (exit.kind) {
                case nvr::ExitKind::Continue:
                    if (!exit.arguments.empty() || !self(self, exit.resume)) return false;
                    break;
                case nvr::ExitKind::Return:
                    if (exit.arguments.size() != 1 || !types_.same(exit.arguments[0].type, fn.result_type)) return false;
                    break;
                case nvr::ExitKind::Trap:
                    if (!exit.arguments.empty()) return false;
                    break;
                default: return false;
                }
            }
            visited[pos] = 2;
            return true;
        };
        return acyclic(acyclic, 0);
    }

    std::optional<std::optional<Event>> try_resident_helper_bridge(std::vector<std::int64_t>& scratch,
                                                                   std::uint64_t allowance) {
        auto& resident = *resident_scope_;
        auto& schedule = *scheduler_;
        if (!schedule.current || schedule.deciding || frames_.empty() || resident.cohort_batch ||
            schedule.runnable.empty() || !schedule.deadlines.empty() || !schedule.requests.empty() ||
            !schedule.cancellations.empty() || active_block_->exits.size() != 1) return std::nullopt;
        const auto& call = active_block_->exits.front();
        if (call.kind != nvr::ExitKind::Call || !call.poll || call.result_slot == nvr::absent ||
            call.target >= image_.functions.size() || !scalar_helper(image_.functions[call.target]) ||
            !std::ranges::all_of(active_block_->inputs, [&](const auto& arg) { return detached_scalar(arg.type); }))
            return std::nullopt;
        const auto id = schedule.current, tick = schedule.ticks, scope = current_task().context;
        const auto claim = resident.live(id);
        const auto index = resident.current_worker;
        const auto depth = frames_.size();
        const auto entry = frames_.header(depth - 1); // Value, never a Frame proxy across push/pop.
        const auto& anchor = resident.selected_anchor;
        const auto& caller = image_.functions[entry.function];
        if (!anchor.claim || *anchor.claim != claim || anchor.tick != tick || anchor.scope != scope ||
            anchor.depth != depth || cancelled(scope) || !frames_.hooks.empty() || !frames_.regions.empty() ||
            call.resume >= caller.blocks.size() || call.result_slot >= caller.frame_types.size() ||
            !types_.same(caller.frame_types[call.result_slot], image_.functions[call.target].result_type) ||
            !std::ranges::all_of(call.assignments, [&](const auto& assignment) {
                return assignment.slot < caller.frame_types.size() && detached_scalar(caller.frame_types[assignment.slot]) &&
                       detached_scalar(assignment.value.type);
            })) return std::nullopt;
        // For the second poll, the ordinary Call path below pushes and
        // parks its real callee. It must not be fused with this turn.
        if (schedule.polls != 0) return std::nullopt;
        if (allowance < 2) {
            ++resident.stats.helper_credit_cuts;
            return std::nullopt; // The already begun Call remains ordinary.
        }
        const auto target = call.target, resume = call.resume, result_slot = call.result_slot;
        const auto call_step = steps_, before = call_step - 1, old_root_epoch = resident.root_generation;
        const auto before_collections = collections_;
        // Both phases are authority-only and use the existing graph,
        // checked argument, heap/GC, frame/return and charge paths. No
        // helper record or B/C preclaim is held across this transition.
        auto event = finish_reference_step(scratch, true);
        resident.stats.helper_call_collections += collections_ - before_collections;
        if (event) return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
        const auto valid_turn = [&] {
            return !schedule.deciding && schedule.current == id && schedule.ticks == tick && schedule.polls == 1 &&
                resident.current && resident.current_worker == index && resident.live(id) == claim &&
                current_task().context == scope &&
                !resident.cohort_batch;
        };
        if (!valid_turn() || frames_.size() != depth + 1 ||
            frames_.header(depth).function != target || frames_.header(depth).block != 0 ||
            frames_.header(depth).return_slot != result_slot || frames_.header(depth).return_block != resume ||
            frames_.header(depth).boundary)
            fault(TrapKind::InvalidTaskOperation, "resident helper: stale canonical call custody");
        ++resident.stats.helper_calls;
        auto returned = false;
        std::uint32_t return_cursor = nvr::absent;
        for (unsigned work = 0; frames_.size() == depth + 1 && work < helper_block_limit; ++work) {
            if (steps_ - before >= allowance) {
                ++resident.stats.helper_credit_cuts;
                return std::optional<std::optional<Event>>{std::in_place, std::nullopt};
            }
            if (!valid_turn() || frames_.header(depth).function != target)
                fault(TrapKind::InvalidTaskOperation, "resident helper: lost callee ownership");
            if ((event = begin_active_step<false, true>()))
                return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
            const auto frame = frames_.header(depth);
            event = finish_reference_step(scratch, true);
            if (event) return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
            returned = frames_.size() == depth;
            if (returned) {
                if (!std::ranges::any_of(image_.functions[target].blocks[frame.block].exits,
                        [](const auto& exit) { return exit.kind == nvr::ExitKind::Return; }))
                    fault(TrapKind::InvalidTaskOperation, "resident helper: lost interior return identity");
                return_cursor = frame.block;
            }
        }
        if (!returned || !valid_turn() || frames_.size() != depth || frames_.header(depth - 1).function != entry.function ||
            frames_.header(depth - 1).block != resume || !frames_.initialized(depth - 1)[result_slot])
            fault(TrapKind::InvalidTaskOperation, "resident helper: stale canonical caller return");
        ++resident.stats.helper_returns;
        const auto return_step = steps_;
        const auto returned_word = frames_.slots(depth - 1)[result_slot];
        const auto fallback = std::optional<std::optional<Event>>{std::in_place, std::nullopt};
        const auto left = std::min({static_cast<std::uint64_t>(reduction_blocks), allowance - (steps_ - before),
                                    limits_.max_steps - steps_, frames_.remaining_steps()});
        if (left < 2) {
            ++resident.stats.helper_credit_cuts;
            return fallback;
        }
        if (resident.root_generation == UINT64_MAX) return fallback;

        // One poll remains in the *existing* q2 turn. Rebuild every
        // descriptor/typed root packet around the returned caller, never
        // retaining a pointer or ticket issued for the pre-Call stack.
        ReductionPlan plan;
        ReductionWorkspace output;
        std::optional<PreparedResidentRequeue> recipe;
        std::optional<EscrowRootKey> roots;
        try {
            if (!prepare_reduction_plan(frames_, left, plan, output) || plan.count < 2 ||
                !std::ranges::any_of(plan.blocks[0].inputs, [&](const auto& operand) {
                    return operand.kind == nvr::ValueKind::Slot && operand.index == result_slot;
                })) return fallback;
            recipe.emplace(PreparedResidentRequeue{id, tick, 0, schedule.runnable, claim});
            recipe->successor.push_back(id);
            roots = register_escrow_roots(id, ++resident.root_generation, frames_);
        } catch (const std::bad_alloc&) {
            return fallback;
        }
        if (!roots) return fallback;
        const ResidentHeapAccess::Source source{id, claim.task().generation, resident.root_generation, entry.function, resume};
        const auto ticket = resident.heap_access.offer_solo_frame(index, source);
        if (!ticket) {
            unregister_escrow_roots(*roots);
            return fallback;
        }
        const auto rooted = find_escrow_roots(*roots)->count != 0;
        const auto authority = std::this_thread::get_id();
        std::optional<TurnReceipt> receipt;
        bool accessed = false;
        {
            TaskFrameLoan loan(frames_);
            const auto& held = loan.held();
            resident.on_worker_at(index, [&] {
                receipt = evaluate_frame_loan(held, *ticket, claim, depth, resident.coordinator,
                    *resident.heap_workers[index], index, accessed, authority,
                    [&](const FrameStack& exact) -> std::optional<std::size_t> {
                        reduce_native(exact, plan, output);
                        return {};
                    });
            });
        }
        if (!accessed && !resident.heap_access.revoke_offered_frame(*ticket)) std::terminate();
        unregister_escrow_roots(*roots);
        if (!resident.heap_access.retire_solo_frame(*ticket)) std::terminate();
        if (!receipt || !receipt->matches(*ticket, claim, 0) || !valid_turn() ||
            frames_.size() != depth || frames_.header(depth - 1).block != resume ||
            frames_.slots(depth - 1)[result_slot] != returned_word || !recipe->matches_queue(schedule.runnable))
            fault(TrapKind::InvalidTaskOperation, "resident helper: stale rooted suffix receipt");
        if (output.executed < 2 || output.stop != ReductionStop::Poll || !full_cohort_turn(plan, output))
            return fallback; // The real Call/Return remain committed; no suffix applied.

        for (std::size_t i = 0; i < output.executed; ++i) {
            const auto& chosen = plan.blocks[output.order[i]];
            const auto& row = output.row_at(i, 1);
            if (!valid_turn() || steps_ != return_step + i || frames_.size() != depth ||
                frames_.header(depth - 1).function != entry.function || frames_.header(depth - 1).block != chosen.cursor)
                fault(TrapKind::InvalidTaskOperation, "resident helper: reordered caller suffix");
            if ((event = begin_active_step<false, true>()))
                return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
            if (active_block_ != &caller.blocks[chosen.cursor] || &image_.graphs[active_block_->graph] != chosen.graph ||
                !std::ranges::equal(materialize_inputs(), std::span(row.wires).first(chosen.graph->input_lanes)))
                fault(TrapKind::InvalidTaskOperation, "resident helper: stale caller suffix input");
            auto values = std::span(outputs_).first(chosen.graph->outputs.size());
            for (std::size_t j = 0; j < values.size(); ++j) values[j] = row.wires[chosen.graph->outputs[j]];
            if (select(*active_block_, *active_plan_) != row.selected)
                fault(TrapKind::InvalidTaskOperation, "resident helper: stale caller suffix selector");
            if (i + 1 == output.executed) {
                const auto& poll = active_block_->exits[row.selected];
                if (poll.kind != nvr::ExitKind::Continue || !poll.poll || !recipe->matches_queue(schedule.runnable))
                    fault(TrapKind::InvalidTaskOperation, "resident helper: stale exhausted poll boundary");
                recipe->step = steps_;
                prepared_resident_requeue_ = &*recipe;
            }
            struct ClearRecipe {
                PreparedResidentRequeue*& current;
                ~ClearRecipe() { current = nullptr; }
            } clear{prepared_resident_requeue_};
            event = finish_active_step();
            if (event) return std::optional<std::optional<Event>>{std::in_place, std::move(event)};
        }
        if (!schedule.deciding || !frames_.empty() || resident.current ||
            resident.find(id).previous != claim || schedule.runnable.empty() || schedule.runnable.back() != id)
            fault(TrapKind::InvalidTaskOperation, "resident helper: caller suffix did not publish its original turn");
        resident.note_rooted_capsule(id, rooted);
        ++resident.stats.returned_frame_packets;
        ++resident.stats.rooted_worker_blocks;
        resident.stats.worker_child_graphs += output.executed;
        if (++resident.stats.helper_suffixes == 1)
            resident.stats.first_helper_bridge = {id, tick, call_step, return_step, return_step + 1, steps_,
                old_root_epoch, resident.root_generation, returned_word, entry.function, entry.block, target,
                return_cursor, resume, output.endpoint, rooted};
        return fallback;
    }

    std::optional<Event> resident_scope_step(std::vector<std::int64_t>& scratch, std::uint64_t allowance) {
        if (auto event = begin_active_step<false, true>()) return event;
        auto& resident = *resident_scope_;
        try {
            if (resident_helper_mode()) {
                if (auto helper = try_resident_helper_bridge(scratch, allowance)) return std::move(*helper);
            }
            if (resident_cohort_q2_mode()) {
                if (auto cohort = try_resident_cohort<q2_cohort_blocks>(allowance)) return std::move(*cohort);
            } else if (resident_cohort_mode()) {
                if (auto cohort = try_resident_cohort<reduction_blocks>(allowance)) return std::move(*cohort);
            } else if (auto reduced = try_resident_reduction(allowance)) return std::move(*reduced);
        } catch (const Fault& failure) {
            active_block_ = nullptr;
            return trap(failure);
        }
        if (resident.width == 2) {
            try {
                if (auto paired = try_resident_scope_pair(allowance)) return std::move(*paired);
            } catch (const Fault& failure) {
                active_block_ = nullptr;
                return trap(failure);
            }
        }
        const auto& block = *active_block_;
        // Opaque reference lanes are not scalar values. Their graphs run
        // on the canonical authority as an explicit part of this profile;
        // no arbitrary operation or rejected worker job falls back to it.
        if (std::ranges::any_of(block.inputs, [&](const auto& input) { return !detached_scalar(input.type); })) {
            ++resident.stats.reference_operand_blocks;
            return finish_reference_step(scratch, true);
        }
        try {
            const auto id = scheduler_->current;
            const auto claim = resident.live(id);
            const auto depth = frames_.size() - 1;
            const auto& header = frames_.header(depth);
            const auto function = header.function, cursor = header.block;
            std::array<ScalarOperand, 128> operands{};
            for (std::size_t i = 0; i < block.inputs.size(); ++i) {
                const auto& input = block.inputs[i];
                // Structural type identity was validated at admission,
                // including distinct but equivalent NVR scalar indices.
                operands[i] = {input.kind, input.index, nvr::lane_count(type(input.type)),
                               input.kind == nvr::ValueKind::Constant ? const_values_[input.index] : 0};
            }
            const auto& graph = image_.graphs[block.graph];
            const auto index = resident.current_worker;
            auto wires = lanes(resident.wires[index], std::size_t{graph.input_lanes} + graph.nodes.size());
            auto outputs = lanes(outputs_, graph.outputs.size());
            if (resident.root_generation == UINT64_MAX)
                fault(TrapKind::TaskLimit, "resident scope dispatch: frame publication identity exhausted");
            const auto roots = register_escrow_roots(id, ++resident.root_generation, frames_, true);
            if (!roots)
                fault(TrapKind::TaskLimit, "resident scope dispatch: complete rooted frame packet unavailable");
            const bool rooted = find_escrow_roots(*roots)->count != 0;
            const ResidentHeapAccess::Source source{id, claim.task().generation, resident.root_generation, function, cursor};
            const auto loan = resident.width == 1 ? resident.heap_access.offer_frame(source) :
                resident.heap_access.offer_solo_frame(index, source);
            if (!loan) {
                unregister_escrow_roots(*roots);
                fault(TrapKind::InvalidTaskOperation, "resident scope dispatch: frame custody unavailable");
            }
            std::optional<TurnReceipt> receipt;
            bool accessed = false;
            const TurnJob job{graph, std::span(operands).first(block.inputs.size()),
                              depth + 1, *loan, claim};
            const auto authority_thread = std::this_thread::get_id();
            {
                TaskFrameLoan custody(frames_);
                const auto& held = custody.held();
                resident.on_worker_at(index, [&resident, &held, &receipt, &job, wires, &accessed, authority_thread, index] {
                    receipt = run_task_frame(held, job, {wires}, resident.coordinator, *resident.heap_workers[index],
                                             index, accessed, authority_thread);
                });
            }
            if (!accessed && !resident.heap_access.revoke_offered_frame(*loan)) std::terminate();
            // The authority must again own the exact original frame
            // before commit, trap, collection or any task transition.
            unregister_escrow_roots(*roots);
            if (!(resident.width == 1 ? resident.heap_access.retire_frame(*loan) :
                  resident.heap_access.retire_solo_frame(*loan))) std::terminate();
            if (!receipt || !receipt->matches(*loan, claim, graph.nodes.size()))
                fault(TrapKind::InvalidTaskOperation, "resident scope dispatch: lost exact frame receipt");
            const auto& previous = resident.find(id).previous;
            if (previous) {
                if (receipt->matches(*loan, *previous, graph.nodes.size())) std::terminate();
                ++resident.stats.stale_capsule_receipts_refused;
            }
            resident.note_rooted_capsule(id, rooted);
            ++resident.stats.returned_frame_packets;
            ++resident.stats.rooted_worker_blocks;
            if (id != 0 && !graph.nodes.empty()) ++resident.stats.worker_child_graphs;
            if (receipt->failed_node) return fail_step(*receipt->failed_node);
            for (std::size_t i = 0; i < graph.outputs.size(); ++i) outputs[i] = wires[graph.outputs[i]];
            return finish_active_step();
        } catch (const Fault& failure) {
            active_block_ = nullptr;
            return trap(failure);
        }
    }

    NativeFifoWorkers* reference_native_workers(ReferencePairReservationEvidence& evidence, unsigned width = 2) {
        if (reference_native_start_refused_) return nullptr;
        if (reference_native_workers_)
            return reference_native_workers_->width() == width ? reference_native_workers_.get() : nullptr;
        auto pool = std::make_unique<NativeFifoWorkers>(width);
        const bool ready = pool->start(evidence.native_worker_start_limit);
        evidence.native_worker_starts += pool->starts();
        if (!ready) {
            evidence.native_worker_joins += pool->joins();
            reference_native_start_refused_ = true;
            return nullptr;
        }
        evidence.native_worker_park_cycles += width;
        reference_native_workers_ = std::move(pool);
        return reference_native_workers_.get();
    }

    void stop_reference_native_workers() noexcept {
        if (!reference_native_workers_) return;
        reference_native_workers_->stop();
        if (auto* evidence = limits_.reference_pair_reservation)
            evidence->native_worker_joins += reference_native_workers_->joins();
        reference_native_workers_.reset();
    }

    static void pair_publication(ReferencePairReservationEvidence& evidence, bool active) noexcept {
        evidence.publication_in_progress = active;
        if (evidence.allocation_fence) evidence.allocation_fence->store(active, std::memory_order_release);
    }

    // All throwing setup precedes the irrevocable grant. Workers can only
    // read their own detached frame operands and then write one proven
    // physical W8 word. Neither they nor the authority can run the VM,
    // allocate in the Heap, operate a provider, or collect in this window.
    bool execute_reserved_native_stores(const ReservedReferenceTurn& first,
                                        const ReservedReferenceTurn& second,
                                        ReferencePairReservationEvidence& evidence) {
        if (heap_.has_storage_aliases()) return false;
        auto* pool = reference_native_workers(evidence);
        if (!pool) return false;
        const auto epoch = collections_;
        const auto tick = scheduler_->ticks;
        const auto steps_before = steps_;
        const std::array turns{&first, &second};
        struct Lane {
            std::span<const ManagedRoot> roots;
            std::uint64_t old_word = 0;
            bool has_left = false;
            bool has_right = false;
            std::uint64_t left = 0;
            std::uint64_t right = 0;
            std::uint64_t charged = 0;
            std::thread::id thread;
        };
        std::array<Lane, 2> lanes;
        ScopedEscrowRoots publication(*this);
        auto& one = first.owner->continuation.suspended();
        auto& two = second.owner->continuation.suspended();
        publication.first = register_escrow_roots(first.task, reference_pair_attempts_, one);
        if (!publication.first) return false;
        publication.second = register_escrow_roots(second.task, reference_pair_attempts_, two);
        if (!publication.second) return false;
        const std::array packets{find_escrow_roots(*publication.first), find_escrow_roots(*publication.second)};
        if (!packets[0] || !packets[1]) std::terminate();
        const auto fill = [&](std::size_t i, const FrameStack& frames) {
            auto& lane = lanes[i];
            const auto& turn = *turns[i];
            const auto* packet = packets[i];
            lane.roots = std::span(packet->roots).first(packet->count);
            const auto ref = heap_.find(turn.handle);
            lane.charged = frames.charged;
            lane.old_word = heap_.element(ref, static_cast<std::size_t>(turn.index));
            lane.has_left = turn.index != 0;
            lane.has_right = turn.index + 1 < heap_.length(ref);
            if (lane.has_left) lane.left = heap_.element(ref, static_cast<std::size_t>(turn.index - 1));
            if (lane.has_right) lane.right = heap_.element(ref, static_cast<std::size_t>(turn.index + 1));
        };
        fill(0, one);
        fill(1, two);
        ParallelWorkers native(2, 2, ParallelWorkers::Ownership::StrictClaims);
        const auto ticket_a = native.submit(first.task);
        const auto ticket_b = native.submit(second.task);
        if (!ticket_a || !ticket_b) return false;
        const std::array tickets{*ticket_a, *ticket_b};
        std::array permits{
            PrivateHeapReadGate::WideStorePermit{tickets[0], {first.handle, first.input.type, EntryKind::Array},
                                                 first.index, first.replacement},
            PrivateHeapReadGate::WideStorePermit{tickets[1], {second.handle, second.input.type, EntryKind::Array},
                                                 second.index, second.replacement}};
        const bool migrate = evidence.verify_native_writer_handoff;
        std::optional<PrivateHeapReadGate> gate;
        if (!migrate) gate.emplace(heap_, native, image_, permits);
        struct Transfer {
            std::optional<ParallelWorkers::Claim> old;
            std::optional<ParallelWorkers::Claim> fresh;
            std::size_t from = 0;
            std::size_t to = 0;
            const FrameStack* frame = nullptr;
            std::thread::id previous_thread;
        };
        std::array<Transfer, 2> handoffs{};

        enum Command : unsigned { Await, Withdraw, Abort, Commit };
        enum ArmPermission : unsigned { Unsealed, WithdrawPreArm, PermitArm, DeclineArm };
        std::atomic<unsigned> command{Await}, permission{Unsealed};
        std::atomic<unsigned> arrivals{0}, armed{0}, stored{0}, finished{0}, settled{0}, stale_claims{0};
        std::atomic<unsigned> yielded{0}, migrated{0}, stale_migration{0}, returned_prearm{0};
        const auto signal = [](std::atomic<unsigned>& value, unsigned bit) noexcept {
            value.fetch_or(bit, std::memory_order_acq_rel);
            value.notify_all();
        };
        const auto await = [](const std::atomic<unsigned>& value, unsigned mask) noexcept {
            auto state = value.load(std::memory_order_acquire);
            while ((state & mask) != mask) {
                value.wait(state, std::memory_order_acquire);
                state = value.load(std::memory_order_acquire);
            }
        };
        const auto send = [&](Command next) noexcept {
            command.store(next, std::memory_order_release);
            command.notify_all();
        };
        const bool withdraw = evidence.withdraw_first_native_owner && !evidence.lost_owner_aborts;
        const bool decline_prearm = migrate && evidence.reject_first_native_writer_handoff &&
                                    !evidence.native_writer_prearm_aborts;
        bool granted = false;
        bool injected = false;
        bool injected_prearm = false;
        {
            ScalarFrameEscrow hold_a(one), hold_b(two);
            const std::array<const FrameStack*, 2> detached{&hold_a.held, &hold_b.held};
            const auto logical = [&](const ParallelWorkers::Claim& claim) noexcept {
                const unsigned i = claim.task() == tickets[0] ? 0 : 1;
                if (claim.task() != tickets[i]) std::terminate();
                return i;
            };
            const auto exact = [&](unsigned i) noexcept {
                const auto& held = *detached[i];
                const auto* packet = packets[i];
                const auto& turn = *turns[i];
                return !held.empty() && held.size() == packet->frame_depth && packet->key.task == turn.task &&
                    packet->registered_collection == epoch && held.header(held.size() - 1).function == turn.function &&
                    held.header(held.size() - 1).block == turn.store && held.charged == lanes[i].charged &&
                    held.remaining_steps() == turn.call_steps && held.hooks.empty();
            };
            const auto work = [&](std::size_t worker, NativeFifoWorkers::OldClaim& previous) noexcept {
                unsigned bit = 0;
                try {
                    auto claim = native.take_claim(worker);
                    if (!claim || !claim->initial_tenure()) std::terminate();
                    auto i = logical(*claim);
                    bit = 1U << i;
                    const auto previous_wave = previous;
                    if (previous_wave) {
                        if (native.owns_claim(worker, *previous_wave) || native.complete_claim(worker, *previous_wave))
                            std::terminate();
                        stale_claims.fetch_or(1U << worker, std::memory_order_release);
                    }
                    if (migrate) {
                        if (!exact(i)) std::terminate();
                        auto& out = handoffs[i];
                        const auto& turn = *turns[i];
                        const auto source = resolve_frame_read(*detached[i], turn.input);
                        const auto bits = resolve_scalar_slot(*detached[i], turn.value);
                        if (source != std::optional{std::array{turn.handle, turn.index}} ||
                            bits != turn.replacement) std::terminate();
                        out.old = *claim;
                        out.from = worker;
                        out.frame = detached[i];
                        out.previous_thread = std::this_thread::get_id();
                        // No gate exists yet, so not even a borrow to drop:
                        // this transfers only the rooted frame and strict ownership.
                        if (!native.yield_local(worker, *claim)) std::terminate();
                        signal(yielded, 1U << worker);
                        await(yielded, 3);
                        claim = native.try_steal_claim(worker, 1 - worker);
                        if (!claim) std::terminate();
                        i = logical(*claim);
                        bit = 1U << i;
                        auto& in = handoffs[i];
                        if (!in.old || !claim->immediately_after(*in.old) || in.from == worker ||
                            in.previous_thread == std::this_thread::get_id() || in.frame != detached[i] ||
                            native.owns_claim(worker, *in.old) || native.complete_claim(in.from, *in.old) ||
                            !exact(i)) std::terminate();
                        in.fresh = *claim;
                        in.to = worker;
                        previous = *claim;
                        signal(migrated, bit);
                        permission.wait(Unsealed, std::memory_order_acquire);
                        if (permission.load(std::memory_order_acquire) == WithdrawPreArm) {
                            if (i == 0) {
                                if (!native.complete_claim(worker, *claim)) std::terminate();
                                signal(returned_prearm, bit);
                                return;
                            }
                            permission.wait(WithdrawPreArm, std::memory_order_acquire);
                        }
                        if (permission.load(std::memory_order_acquire) != PermitArm) {
                            if (!native.complete_claim(worker, *claim)) std::terminate();
                            return;
                        }
                        if (!gate || gate->begin(worker, *in.old, lanes[i].roots)) std::terminate();
                        stale_migration.fetch_or(bit, std::memory_order_release);
                    }
                    previous = *claim;
                    auto& lane = lanes[i];
                    lane.thread = std::this_thread::get_id();
                    if (previous_wave && gate->begin(worker, *previous_wave, lane.roots)) std::terminate();
                    const auto& turn = *turns[i];
                    if (gate->begin(worker, *claim, lane.roots)) {
                        const auto& held = *detached[i];
                        const auto operands = exact(i) ? resolve_frame_read(held, turn.input) : std::nullopt;
                        const auto replacement = operands ? resolve_scalar_slot(held, turn.value) : std::nullopt;
                        if (operands && replacement) {
                            if (auto loan = gate->borrow(worker, *claim)) {
                                if (loan->prepare_wide_store((*operands)[0], turn.input.type,
                                                              (*operands)[1], *replacement) ==
                                    PrivateHeapReadGate::Store::Prepared) {
                                    armed.fetch_or(bit, std::memory_order_release);
                                    signal(arrivals, bit);
                                    auto state = command.load(std::memory_order_acquire);
                                    while (state == Await || (state == Withdraw && i == 1)) {
                                        command.wait(state, std::memory_order_acquire);
                                        state = command.load(std::memory_order_acquire);
                                    }
                                    if (state == Commit) {
                                        if (loan->commit_wide_store() != PrivateHeapReadGate::Store::Written)
                                            std::terminate();
                                        signal(stored, bit);
                                        // Both physical writes happen before either loan ends.
                                        await(stored, 3);
                                    }
                                }
                            }
                        }
                        if (!gate->finish(worker, *claim) && command.load(std::memory_order_acquire) == Commit)
                            std::terminate();
                    }
                    if (native.complete_claim(worker, *claim)) settled.fetch_or(bit, std::memory_order_release);
                } catch (...) {
                    if (!bit || (migrate && permission.load(std::memory_order_acquire) == Unsealed) ||
                        command.load(std::memory_order_acquire) == Commit) std::terminate();
                }
                signal(arrivals, bit);
                signal(finished, bit);
            };
            const auto wave = pool->submit(work);
            if (!wave) return false;
            if (wave->generation > 1) {
                if (!pool->refuse_stale_completion({wave->generation - 1})) std::terminate();
                ++evidence.stale_wave_refusals;
            }
            if (migrate) {
                await(migrated, 3);
                if (!one.empty() || !two.empty()) std::terminate();
                for (unsigned i = 0; i < 2; ++i) {
                    const auto& transit = handoffs[i];
                    if (!transit.old || !transit.fresh || transit.frame != detached[i] || !exact(i))
                        std::terminate();
                    permits[i].handoff = PrivateHeapReadGate::PreArmHandoff{
                        *transit.old, *transit.fresh, transit.from, transit.to};
                }
                if (decline_prearm) {
                    permission.store(WithdrawPreArm, std::memory_order_release);
                    permission.notify_all();
                    await(returned_prearm, 1);
                    if (native.owns_claim(handoffs[0].to, *handoffs[0].fresh) ||
                        !native.owns_claim(handoffs[1].to, *handoffs[1].fresh)) std::terminate();
                    injected_prearm = true;
                }
                try {
                    gate.emplace(heap_, native, image_, permits);
                    if (injected_prearm) std::terminate(); // The lost exact owner cannot be sealed.
                } catch (const std::bad_alloc&) {
                    // No gate was published; drain all surviving claims.
                } catch (const std::invalid_argument&) {
                    // The fresh owner/physical region seal refused before arming.
                }
                permission.store(gate ? PermitArm : DeclineArm, std::memory_order_release);
                permission.notify_all();
            }
            if (gate) {
                await(arrivals, 3);
                if (armed.load(std::memory_order_acquire) != 3) {
                    gate->abort_prepared_pair();
                    send(Abort);
                } else if (withdraw) {
                    send(Withdraw);
                    await(finished, 1);
                    // The first owner's loan was abandoned while the
                    // peer still holds its own already-armed loan.
                    if (gate->grant_prepared_pair()) std::terminate();
                    injected = true;
                    send(Abort);
                } else {
                    if (!one.empty() || !two.empty() || lanes[0].thread == lanes[1].thread) std::terminate();
                    granted = gate->grant_prepared_pair();
                    if (granted) {
                        // Both full turns' reserved logical credits are
                        // irrevocable. The authority retires them in
                        // reference order after both stores return.
                        pair_publication(evidence, true);
                        send(Commit);
                    } else send(Abort);
                }
            }
            // Both callbacks have returned and released their own claims
            // before this scope destroys the detached frame payload.
            if (!pool->drain(*wave)) std::terminate();
            evidence.native_worker_park_cycles += 2;
            if (wave->generation > 1) {
                if (stale_claims.load(std::memory_order_acquire) != 3) std::terminate();
                ++evidence.native_reused_waves;
                evidence.stale_native_claim_refusals += 2;
            }
        }
        if (steps_ != steps_before || collections_ != epoch || scheduler_->ticks != tick ||
            (granted && (stored.load() != 3 || settled.load() != 3))) std::terminate();
        for (std::size_t i = 0; i < turns.size(); ++i) {
            const auto& lane = lanes[i];
            const auto& turn = *turns[i];
            const auto& frames = turn.owner->continuation.suspended();
            if (frames.empty() || frames.charged != lane.charged ||
                frames.remaining_steps() != turn.call_steps) std::terminate();
            const auto ref = heap_.find(turn.handle);
            if (!ref || heap_.element(ref, static_cast<std::size_t>(turn.index)) !=
                            (granted ? turn.replacement : lane.old_word) ||
                (lane.has_left && heap_.element(ref, static_cast<std::size_t>(turn.index - 1)) != lane.left) ||
                (lane.has_right && heap_.element(ref, static_cast<std::size_t>(turn.index + 1)) != lane.right))
                std::terminate();
            if (granted) {
                evidence.verified_untouched_neighbors += static_cast<unsigned>(lane.has_left) +
                                                         static_cast<unsigned>(lane.has_right);
                if (!turn.replacement) ++evidence.zero_words;
                if (turn.replacement > std::numeric_limits<std::uint32_t>::max()) ++evidence.high_words;
            }
        }
        if (injected) ++evidence.lost_owner_aborts;
        if (injected_prearm) ++evidence.native_writer_prearm_aborts;
        if (granted) {
            if (migrate) {
                if (stale_migration.load(std::memory_order_acquire) != 3) std::terminate();
                evidence.native_writer_migrations += 2;
                evidence.native_writer_stale_refusals += 2;
            }
            ++evidence.both_live_borrows;
            ++evidence.native_grants;
            evidence.native_writes += 2;
        }
        return granted;
    }

    struct NativeJoinWakeKey {
        std::uint64_t parent, child, scope, park_tick, wake_tick;
        bool operator==(const NativeJoinWakeKey&) const = default;
    };

    void enter_reserved_fifo_turn(std::uint64_t id, Task& task, std::uint32_t function,
                                  std::uint32_t pc, std::uint64_t call_steps, bool remove_head = false,
                                  const NativeJoinWakeKey* reissue = nullptr) noexcept {
        auto& schedule = *scheduler_;
        auto& ready = schedule.runnable;
        if (ready.size() < 2 || ready.front() != id || !schedule.deciding || !frames_.empty() ||
            task.state != TaskState::Runnable) std::terminate();
        schedule.polled = false;
        schedule.current = id;
        if (remove_head) ready.pop_front(); // Actual blocking operation, not a rotating quantum poll.
        record_selected_turn(task);
        task.continuation.restore_to(frames_);
        if (native_join_parks_) note_native_join_resume(id, task, reissue);
        schedule.deciding = false;
        if (frames_.back().function != function || frames_.back().block != pc ||
            frames_.remaining_steps() != call_steps) std::terminate();
    }

    void charge_reserved_fifo_step(Task& task, std::uint32_t function) noexcept {
        charge_call_steps(1);
        ++steps_;
        if (limits_.profile) {
            ++task.steps;
            ++function_steps_[function];
        }
    }

    void retire_reserved_fifo_poll(std::uint64_t id, Task& task, std::uint32_t function,
                                   std::uint32_t poll, std::uint32_t resume) noexcept {
        auto& schedule = *scheduler_;
        auto& ready = schedule.runnable;
        auto frame = frames_.back();
        if (frame.block != poll) std::terminate();
        charge_reserved_fifo_step(task, function);
        frame.block = resume;
        // Preflight excludes external interactions and proves at least
        // one other ready task even while this head slot is borrowed.
        if (++schedule.polls < limits_.task_quantum) return;
        if (schedule.polls != limits_.task_quantum) std::terminate();
        publish_suspended_turn({id, task, frames_}, TaskState::Runnable);
        // Consume this parked head slot without allocating deque storage.
        std::rotate(ready.begin(), std::next(ready.begin()), ready.end());
        schedule.deciding = true;
    }

    // No dynamic scratch or application effects are allowed in retirement.
    void retire_reserved_fifo_turn(const ReservedReferenceTurn& admitted, bool native_wrote) noexcept {
        auto& task = *admitted.owner;
        enter_reserved_fifo_turn(admitted.task, task, admitted.function, admitted.store, admitted.call_steps);
        charge_reserved_fifo_step(task, admitted.function);
        if (!native_wrote &&
            !heap_.store_existing_wide_region_word(heap_.find(admitted.handle), admitted.index, admitted.replacement))
            std::terminate();
        frames_.back().block = admitted.polls.front();
        for (unsigned i = 0; i < limits_.task_quantum; ++i) {
            const auto next = i + 1 == limits_.task_quantum ? admitted.resume : admitted.polls[i + 1];
            retire_reserved_fifo_poll(admitted.task, task, admitted.function, admitted.polls[i], next);
        }
    }

    bool reserve_fifo_publication(ReferencePairReservationEvidence& evidence, unsigned decisions = 2) {
        try {
            if (evidence.reject_capacity_first && !evidence.capacity_refusals) throw std::bad_alloc{};
            if (auto* history = limits_.schedule) {
                const auto size = history->size();
                if (history->max_size() - size < decisions) throw std::bad_alloc{};
                const auto needed = size + decisions;
                if (history->capacity() < needed) {
                    const auto grow = std::min(history->capacity() / 2, history->max_size() - needed);
                    history->reserve(needed + grow);
                }
            }
            if (limits_.profile && function_steps_.size() != image_.functions.size())
                function_steps_.resize(image_.functions.size());
            return true;
        } catch (const std::bad_alloc&) {
            ++evidence.capacity_refusals;
            return false;
        }
    }

    struct FifoJoinPark {
        std::uint64_t parent, child, scope;
        std::size_t scope_index;
        std::uint32_t function, resume, handle_slot, result_slot, result_type;
    };

    struct NativeJoinReceipt {
        FifoJoinPark permit;
        std::uint64_t registered_tick;
        std::optional<std::uint64_t> wake_value;
        std::uint64_t wake_tick = 0;
        bool native_admission_refused = false;

        NativeJoinWakeKey wake_key() const noexcept {
            return {permit.parent, permit.child, permit.scope, registered_tick, wake_tick};
        }
    };
    using NativeJoinTable = std::array<std::optional<NativeJoinReceipt>, 32>;

    void note_native_join_wake(std::uint64_t id, const Task& parent, std::uint64_t child,
                               std::uint64_t scope, std::uint32_t slot, std::uint64_t value) noexcept {
        for (auto& receipt : *native_join_parks_) {
            if (!receipt || receipt->permit.parent != id) continue;
            const auto& permit = receipt->permit;
            const auto& frames = parent.continuation.suspended();
            if (permit.child != child || permit.scope != scope || permit.result_slot != slot ||
                receipt->wake_value || receipt->registered_tick >= scheduler_->ticks ||
                parent.state != TaskState::Runnable || frames.empty()) std::terminate();
            const auto depth = frames.size() - 1;
            if (frames.header(depth).function != permit.function || frames.header(depth).block != permit.resume ||
                !frames.initialized(depth)[slot] || frames.slots(depth)[slot] != value) std::terminate();
            receipt->wake_value = value;
            receipt->wake_tick = scheduler_->ticks;
            ++limits_.reference_pair_reservation->native_join_wakes;
            return;
        }
    }

    NativeJoinReceipt* lookup_native_join_wake(const NativeJoinWakeKey& key) noexcept {
        if (!native_join_parks_ || !key.wake_tick || key.park_tick >= key.wake_tick) return nullptr;
        for (auto& receipt : *native_join_parks_)
            if (receipt && receipt->wake_value && receipt->wake_key() == key) return &*receipt;
        return nullptr;
    }

    NativeJoinReceipt* ready_native_join_wake(std::uint64_t id, const Task& task) noexcept {
        if (!native_join_parks_ || !limits_.reference_pair_reservation->verify_native_join_reissue ||
            task.state != TaskState::Runnable) return nullptr;
        for (auto& receipt : *native_join_parks_) {
            if (!receipt || receipt->permit.parent != id || !receipt->wake_value ||
                receipt->native_admission_refused) continue;
            const auto& permit = receipt->permit;
            const auto& frames = task.continuation.suspended();
            if (const auto* proof = limits_.prepared_spawn_evidence; proof && proof->compose_join_reissue &&
                !prepared_child_committed(permit.child, permit.parent, permit.scope)) return nullptr;
            if (task.since_tick != receipt->wake_tick || frames.empty() ||
                permit.scope_index >= task.scopes.size() || task.scopes[permit.scope_index].id != permit.scope ||
                cancelled(permit.scope)) return nullptr;
            const auto depth = frames.size() - 1;
            if (frames.header(depth).function != permit.function || frames.header(depth).block != permit.resume ||
                !frames.initialized(depth)[permit.result_slot] ||
                frames.slots(depth)[permit.result_slot] != *receipt->wake_value)
                return nullptr;
            return &*receipt;
        }
        return nullptr;
    }

    void note_native_join_resume(std::uint64_t id, const Task& task,
                                 const NativeJoinWakeKey* reissue = nullptr) noexcept {
        for (auto& receipt : *native_join_parks_) {
            if (!receipt || receipt->permit.parent != id) continue;
            const auto& permit = receipt->permit;
            if (!receipt->wake_value || frames_.empty() || scheduler_->current != id ||
                task.state != TaskState::Running) std::terminate();
            const auto frame = frames_.back();
            if (frame.function != permit.function || frame.block != permit.resume ||
                !frame.initialized[permit.result_slot] || frame.slots[permit.result_slot] != *receipt->wake_value)
                std::terminate();
            const auto key = receipt->wake_key();
            auto& evidence = *limits_.reference_pair_reservation;
            if (reissue) {
                if (*reissue != key || receipt->native_admission_refused ||
                    lookup_native_join_wake(*reissue) != &*receipt) std::terminate();
                ++evidence.native_join_reissues;
            } else if (receipt->native_admission_refused) {
                ++evidence.native_join_reissue_reference_dispatches;
            }
            ++evidence.native_join_resumes;
            receipt.reset();
            if (evidence.verify_native_join_reissue) {
                if (lookup_native_join_wake(key)) std::terminate();
                ++evidence.native_join_reissue_spent_refusals;
            }
            return;
        }
        if (reissue) std::terminate();
    }

    bool fifo_join_park_live(const FifoJoinPark& permit, const Task& parent) const {
        if (permit.scope_index >= parent.scopes.size() || parent.scopes[permit.scope_index].id != permit.scope ||
            !parent.scopes[permit.scope_index].live_children || cancelled(parent.context) ||
            cancelled(permit.scope)) return false;
        const auto child = scheduler_->tasks.find(permit.child);
        if (child == scheduler_->tasks.end()) return false;
        const auto& entry = child->second;
        return entry.parent == permit.parent && entry.parent_scope == permit.scope_index &&
            entry.context == permit.scope && entry.state == TaskState::Runnable && !entry.unjoinable &&
            !entry.deferred_fault && !entry.close_on_wake && entry.result_type == permit.result_type &&
            std::ranges::find(scheduler_->runnable, permit.child) != scheduler_->runnable.end();
    }

    struct FifoScalarFragment {
        struct Step {
            std::uint32_t block = 0;
            std::uint32_t resume = 0;
            bool poll = false;
            bool join = false;
        };
        static constexpr std::size_t max_steps = ScalarSliceJob::max_blocks - 1 + fifo_max_proof_quantum;
        ScalarSliceJob work;
        std::array<Step, max_steps> trail{};
        std::optional<FifoJoinPark> join;
        std::optional<NativeJoinWakeKey> reissue;
        std::array<bool, ScalarSliceJob::max_slots> scalar{};
        Task* owner = nullptr;
        std::uint64_t task = 0;
        std::uint64_t call_steps = 0;
        std::uint64_t charged = 0;
        std::uint32_t function = 0;
        std::uint32_t start = 0;
        std::uint32_t graph_start = 0;
        std::uint32_t terminal = 0;
        unsigned blocks = 0;
        unsigned steps = 0;
    };

    bool prepare_fifo_scalar(std::uint64_t id, FifoScalarFragment& out,
                             ReferencePairReservationEvidence& evidence) {
        auto& task = scheduler_->tasks.at(id);
        const auto& frames = task.continuation.suspended();
        if (!id || !task.started || task.state != TaskState::Runnable || task.deferred_fault ||
            task.close_on_wake || frames.empty() || !frames.hooks.empty()) return false;
        if (cancelled(task.context)) {
            ++evidence.scalar_cancel_refusals;
            return false;
        }
        const auto& top = frames.header(frames.size() - 1);
        const auto& fn = image_.functions[top.function];
        if (fn.frame_types.size() > out.scalar.size()) return false;
        for (std::size_t i = 0; i < fn.frame_types.size(); ++i) out.scalar[i] = detached_scalar(fn.frame_types[i]);
        if (const auto* receipt = ready_native_join_wake(id, task)) {
            out.reissue = receipt->wake_key();
            out.scalar[receipt->permit.handle_slot] = false;
            out.scalar[receipt->permit.result_slot] = false;
        }
        out.owner = &task;
        out.task = id;
        out.call_steps = frames.remaining_steps();
        out.charged = frames.charged;
        out.function = top.function;
        out.start = top.block;
        auto cursor = top.block;
        unsigned polls = 0;
        const auto seal_shadow = [&]() {
            if (out.blocks < 2) return false;
            out.terminal = cursor;
            out.work.blocks[out.blocks - 1].exits[0].resume = cursor;
            out.work.blocks[out.blocks].block = cursor;
            out.work.prepared = out.blocks + 1;
            return true;
        };
        while (out.steps < out.trail.size()) {
            const auto& block = fn.blocks[cursor];
            if (block.exits.size() != 1) return false;
            const auto& exit = block.exits.front();
            if (exit.resume >= fn.blocks.size()) return false;
            const auto& graph = image_.graphs[block.graph];
            if (evidence.verify_native_join_park && !out.reissue && exit.kind == nvr::ExitKind::Scheduler &&
                exit.scheduler == nvr::SchedulerOp::Join) {
                if (out.blocks < 2 || exit.poll || !exit.assignments.empty() || !block.inputs.empty() ||
                    graph.input_lanes || !graph.nodes.empty() || !graph.outputs.empty() ||
                    exit.arguments.size() != 1 || exit.result_slot >= fn.frame_types.size()) return false;
                const auto& operand = exit.arguments[0];
                const auto result_type = fn.frame_types[exit.result_slot];
                const auto& result = type(result_type);
                const auto depth = frames.size() - 1;
                if (result.kind != nvr::TypeKind::Signed || result.width != 32 ||
                    operand.kind != nvr::ValueKind::Slot || operand.index >= fn.frame_types.size() ||
                    type(operand.type).kind != nvr::TypeKind::Unsigned || type(operand.type).width != 64 ||
                    !frames.initialized(depth)[operand.index]) return false;
                const auto child_id = frames.slots(depth)[operand.index];
                const auto child = scheduler_->tasks.find(child_id);
                if (!child_id || child == scheduler_->tasks.end() || child->second.parent != id) return false;
                if (child->second.state == TaskState::Finished) {
                    ++evidence.native_join_immediate_refusals;
                    return false;
                }
                FifoJoinPark permit{id, child_id, child->second.context, child->second.parent_scope,
                                    top.function, exit.resume, operand.index, exit.result_slot, result_type};
                if (!fifo_join_park_live(permit, task)) return false;
                if (auto* proof = limits_.prepared_spawn_evidence; proof && proof->compose_join_reissue &&
                    !prepared_child_committed(permit.child, permit.parent, permit.scope)) {
                    ++proof->unstamped_join_refusals;
                    if (proof->injected_rejected_child == permit.child) ++proof->injected_child_join_refusals;
                    return false;
                }
                const auto uses_handle = [&](const ScalarOperand& value) {
                    return value.kind == nvr::ValueKind::Slot && value.index == operand.index;
                };
                for (const auto& prior : std::span(out.work.blocks).first(out.blocks)) {
                    if (std::ranges::any_of(prior.inputs, uses_handle) ||
                        std::ranges::any_of(prior.exits[0].assignments, [&](const auto& assignment) {
                            return assignment.first == operand.index || uses_handle(assignment.second);
                        })) return false;
                }
                // Even though NVR encodes it as uint64, the Task identity
                // remains authority-only and never enters the worker job.
                out.scalar[operand.index] = false;
                out.join = permit;
                out.trail[out.steps++] = {cursor, exit.resume, false, true};
                return seal_shadow();
            }
            if (exit.kind != nvr::ExitKind::Continue || !exit.arguments.empty()) return false;
            out.trail[out.steps++] = {cursor, exit.resume, exit.poll};
            if (exit.poll) {
                if (!exit.assignments.empty() || !block.inputs.empty() ||
                    graph.input_lanes || !graph.nodes.empty() || !graph.outputs.empty()) return false;
                if (++polls == limits_.task_quantum) {
                    // The Join-only profile must reach its real park
                    // before ordinary quantum exhaustion.
                    return (!evidence.verify_native_join_park || out.reissue.has_value()) && seal_shadow();
                }
            } else {
                if (out.blocks == ScalarSliceJob::max_blocks - 1 || out.work.included(cursor) ||
                    !prepare_scalar_block(fn, cursor, out.work.blocks[out.blocks])) return false;
                if (out.reissue) {
                    const auto& scalar = out.work.blocks[out.blocks];
                    const auto protected_operand = [&](const ScalarOperand& value) {
                        return value.kind == nvr::ValueKind::Slot && !out.scalar[value.index];
                    };
                    if (std::ranges::any_of(scalar.inputs, protected_operand) ||
                        std::ranges::any_of(scalar.exits[0].assignments, [&](const auto& assignment) {
                            return !out.scalar[assignment.first] || protected_operand(assignment.second);
                        })) return false;
                }
                if (out.blocks) out.work.blocks[out.blocks - 1].exits[0].resume = cursor;
                else out.graph_start = out.work.cursor = cursor;
                ++out.blocks;
                out.work.prepared = out.blocks;
            }
            cursor = exit.resume;
        }
        return false;
    }

    bool evaluate_fifo_scalars(std::span<FifoScalarFragment> wave_fragments,
                               ReferencePairReservationEvidence& evidence) {
        const auto width = static_cast<unsigned>(wave_fragments.size());
        auto* pool = reference_native_workers(evidence, width);
        if (!pool) return false;
        const auto all = (1U << width) - 1U;
        static_assert(NativeFifoWorkers::maximum <= max_escrow_root_packets);
        using Slots = std::array<std::optional<EscrowRootKey>, NativeFifoWorkers::maximum>;
        struct Roots {
            State& state;
            Slots tickets{};
            ~Roots() {
                for (auto& key : tickets)
                    if (key) state.unregister_escrow_roots(*key);
            }
        } roots{*this};
        std::array<FrameStack*, NativeFifoWorkers::maximum> source{};
        // Every root packet must be complete before moving any frame. Any
        // rejected publication leaves all original continuations in place.
        for (unsigned i = 0; i < width; ++i) {
            auto& fragment = wave_fragments[i];
            source[i] = &fragment.owner->continuation.suspended();
            roots.tickets[i] = register_escrow_roots(fragment.task, reference_pair_attempts_, *source[i]);
            if (!roots.tickets[i]) return false;
        }
        ParallelWorkers native(width, width, ParallelWorkers::Ownership::StrictClaims);
        std::array<ParallelWorkers::Task, NativeFifoWorkers::maximum> tickets{};
        for (unsigned i = 0; i < width; ++i) {
            const auto ticket = native.submit(wave_fragments[i].task);
            if (!ticket) return false;
            tickets[i] = *ticket;
        }
        const auto selected = std::span(tickets).first(width);
        std::array<std::thread::id, NativeFifoWorkers::maximum> ids{};
        const bool steal = evidence.verify_native_scalar_steal && width > 1;
        const auto root_generation = reference_pair_attempts_;
        const auto donor_workers = all & 0x55U; // Even residents donate; peers keep local continuation first.
        struct Handoff {
            const EscrowRootPacket* packet = nullptr;
            const FrameStack* frame_custody = nullptr;
            std::optional<ParallelWorkers::Claim> prior;
            std::size_t former_worker = 0;
            unsigned migrated_steps = 0;
            bool local_finished = false;
        };
        std::array<Handoff, NativeFifoWorkers::maximum> handoffs{};
        for (unsigned i = 0; i < width; ++i) {
            handoffs[i].packet = find_escrow_roots(*roots.tickets[i]);
            if (!handoffs[i].packet) std::terminate();
        }
        std::atomic<unsigned> checkpoint{0}, positives{0}, stale{0}, reported_donors{0};
        const auto mark = [](std::atomic<unsigned>& progress, unsigned bit) noexcept {
            progress.fetch_or(bit, std::memory_order_acq_rel);
            progress.notify_all();
        };
        const auto wait_for = [](std::atomic<unsigned>& progress, unsigned mask) noexcept {
            for (auto seen = progress.load(std::memory_order_acquire); (seen & mask) != mask;
                 seen = progress.load(std::memory_order_acquire))
                progress.wait(seen, std::memory_order_acquire);
        };
        const auto logical = [&](const ParallelWorkers::Claim& claim) noexcept {
            const auto found = std::ranges::find(selected, claim.task());
            if (found == selected.end()) std::terminate();
            return static_cast<unsigned>(found - selected.begin());
        };
        {
            std::array<std::optional<ScalarFrameEscrow>, NativeFifoWorkers::maximum> held;
            for (unsigned i = 0; i < width; ++i) held[i].emplace(*source[i]);
            const auto verify_custody = [&](unsigned i) noexcept {
                const auto& fragment = wave_fragments[i];
                const auto& frames = held[i]->held;
                const auto* packet = handoffs[i].packet;
                if (frames.empty() || frames.size() != packet->frame_depth ||
                    packet->key.task != fragment.task || packet->key.generation != root_generation ||
                    packet->function != fragment.function || packet->block != fragment.start ||
                    frames.header(frames.size() - 1).function != fragment.function ||
                    frames.header(frames.size() - 1).block != fragment.start ||
                    frames.charged != fragment.charged || frames.remaining_steps() != fragment.call_steps ||
                    !frames.hooks.empty()) std::terminate();
            };
            const auto work = [&](std::size_t worker, NativeFifoWorkers::OldClaim& previous) noexcept {
                const auto claim = native.take_claim(worker);
                if (!claim) std::terminate();
                const auto i = logical(*claim);
                const auto bit = 1U << i;
                if (previous) {
                    if (native.owns_claim(worker, *previous) || native.complete_claim(worker, *previous))
                        std::terminate();
                    stale.fetch_or(bit, std::memory_order_release);
                }
                previous = *claim;
                ids[i] = std::this_thread::get_id();
                auto& fragment = wave_fragments[i];
                auto& job = fragment.work;
                const auto& frames = held[i]->held;
                verify_custody(i);
                const auto top = frames.size() - 1;
                for (std::size_t slot = 0; slot < fragment.scalar.size(); ++slot) {
                    if (!fragment.scalar[slot] || !frames.initialized(top)[slot]) continue;
                    job.initialized[slot] = true;
                    job.slots[slot] = frames.slots(top)[slot];
                }
                const auto more = job.advance(steal ? 1 : fragment.blocks, [&]() noexcept {
                    positives.fetch_or(bit, std::memory_order_acq_rel);
                    mark(checkpoint, bit);
                    wait_for(checkpoint, all);
                });
                mark(checkpoint, bit); // Refusal before graph 1 must release successful peers.
                if (steal) wait_for(checkpoint, all); // Including refusals: injection must be empty before yielding.
                const auto physical = 1U << worker;
                if (steal && (donor_workers & physical)) {
                    if (more) {
                        handoffs[i].prior = *claim;
                        handoffs[i].frame_custody = &frames;
                        handoffs[i].former_worker = worker;
                        // This physical worker stops touching the real
                        // frame, roots and scalar cursor at publication.
                        if (!native.yield_local(worker, *claim)) std::terminate();
                    } else if (!native.complete_claim(worker, *claim)) std::terminate();
                    mark(reported_donors, physical);
                    return;
                }
                if (steal && more) {
                    const auto before = job.evaluated;
                    job.advance(fragment.blocks - before, [] {}); // Keep the local task first.
                    handoffs[i].local_finished = job.evaluated > before;
                }
                if (!native.complete_claim(worker, *claim)) std::terminate();
                if (!steal) return;

                // All first tenures have consumed injection. Every donor
                // has either published one bounded local item or declined.
                // No producer can enqueue again: a peer takes real local
                // work or leaves instead of polling an empty inbox.
                wait_for(reported_donors, donor_workers);
                while (const auto acquired = native.try_take_claim(worker)) {
                    const auto logical_task = logical(*acquired);
                    auto& handoff = handoffs[logical_task];
                    if (!handoff.prior || !acquired->immediately_after(*handoff.prior) ||
                        handoff.former_worker == worker || ids[logical_task] == std::this_thread::get_id() ||
                        native.owns_claim(worker, *handoff.prior) ||
                        native.owns_claim(handoff.former_worker, *handoff.prior) ||
                        native.complete_claim(worker, *handoff.prior) ||
                        native.complete_claim(handoff.former_worker, *handoff.prior)) std::terminate();
                    verify_custody(logical_task);
                    const auto& resumed_frame = held[logical_task]->held;
                    auto& resumed = wave_fragments[logical_task];
                    const auto before = resumed.work.evaluated;
                    if (before != 1 || handoff.frame_custody != &resumed_frame) std::terminate();
                    // Recheck the transferred scalar continuation against
                    // the actual rooted frame and first owner's sealed
                    // graph delta, without lifting any managed value.
                    const auto depth = resumed_frame.size() - 1;
                    const auto& first_block = resumed.work.blocks[resumed.work.execution_order[0]];
                    if (first_block.block != resumed.graph_start || first_block.proposed_exit != 0 ||
                        first_block.proposed_resume != resumed.work.cursor) std::terminate();
                    const auto& assignments = first_block.exits[0].assignments;
                    for (std::size_t slot = 0; slot < resumed.scalar.size(); ++slot) {
                        if (!resumed.scalar[slot]) continue;
                        bool defined = resumed_frame.initialized(depth)[slot] != 0;
                        auto bits = defined ? resumed_frame.slots(depth)[slot] : 0;
                        for (std::size_t word = 0; word < assignments.size(); ++word) {
                            if (assignments[word].first != slot) continue;
                            bits = first_block.writes[word].value;
                            defined = true;
                        }
                        if (defined != resumed.work.initialized[slot] ||
                            (defined && bits != resumed.work.slots[slot])) std::terminate();
                    }
                    resumed.work.advance(resumed.blocks - before, [] {});
                    handoff.migrated_steps = static_cast<unsigned>(resumed.work.evaluated - before);
                    previous = *acquired;
                    if (!native.complete_claim(worker, *acquired)) std::terminate();
                }
            };
            const auto wave = pool->submit(work);
            if (!wave) return false;
            if (wave->generation > 1) {
                if (!pool->refuse_stale_completion({wave->generation - 1})) std::terminate();
                ++evidence.stale_wave_refusals;
            }
            if (!pool->drain(*wave)) std::terminate();
            evidence.native_worker_park_cycles += width;
            if (wave->generation > 1) {
                if (stale.load() != all) std::terminate();
                ++evidence.native_reused_waves;
                evidence.stale_native_claim_refusals += width;
            }
        }
        for (const auto& fragment : wave_fragments) {
            const auto& job = fragment.work;
            if (job.evaluated != fragment.blocks || job.cursor != fragment.terminal) {
                ++evidence.scalar_trap_refusals;
                return false;
            }
            // Match exact physical PC trail to the graph-only cursor before
            // touching a live scalar slot or committing a quantum.
            std::uint32_t pc = fragment.start, shadow = fragment.graph_start;
            unsigned evaluated = 0, polls = 0;
            for (const auto& step : std::span(fragment.trail).first(fragment.steps)) {
                if (pc != step.block) std::terminate();
                pc = step.resume;
                if (step.poll || step.join) {
                    if (step.poll) ++polls;
                    continue;
                }
                const auto& block = job.blocks[job.execution_order[evaluated++]];
                if (block.block != step.block || block.block != shadow || block.failed ||
                    block.proposed_exit != 0 || block.proposed_resume == nvr::absent) std::terminate();
                shadow = block.proposed_resume;
            }
            const auto& last = fragment.trail[fragment.steps - 1];
            if (shadow != fragment.terminal || evaluated != fragment.blocks || last.block != fragment.terminal ||
                (fragment.join ? (!last.join || polls >= limits_.task_quantum)
                               : (!last.poll || polls != limits_.task_quantum))) std::terminate();
        }
        if (positives.load() != all) std::terminate();
        for (unsigned i = 0; i < width; ++i)
            for (unsigned j = 0; j < i; ++j)
                if (ids[i] == ids[j]) std::terminate();
        for (unsigned i = 0; i < width; ++i) {
            const auto* packet = find_escrow_roots(*roots.tickets[i]);
            if (!packet || packet != handoffs[i].packet) std::terminate();
            evidence.scalar_root_handles += static_cast<unsigned>(packet->count);
            const auto& handoff = handoffs[i];
            if (handoff.prior) {
                if (!handoff.migrated_steps) std::terminate();
                ++evidence.scalar_stolen_continuations;
                ++evidence.scalar_stale_steal_claim_refusals;
                if (wave_fragments[i].reissue) ++evidence.native_join_reissue_stolen_tenures;
                evidence.scalar_stolen_graph_steps += handoff.migrated_steps;
            } else if (handoff.local_finished) ++evidence.scalar_local_continuations;
        }
        evidence.scalar_root_packet_migrations += width;
        return true;
    }

    void retire_fifo_scalar(const FifoScalarFragment& fragment) noexcept {
        auto& task = *fragment.owner;
        if (fragment.reissue) {
            const auto* ready = ready_native_join_wake(fragment.task, task);
            if (!ready || ready->wake_key() != *fragment.reissue) std::terminate();
        }
        enter_reserved_fifo_turn(fragment.task, task, fragment.function, fragment.start,
                                  fragment.call_steps, fragment.join.has_value(),
                                  fragment.reissue ? &*fragment.reissue : nullptr);
        auto frame = frames_.back();
        const auto& job = fragment.work;
        unsigned graph = 0;
        for (const auto& step : std::span(fragment.trail).first(fragment.steps)) {
            if (frames_.empty() || frame.block != step.block) std::terminate();
            if (step.poll) {
                retire_reserved_fifo_poll(fragment.task, task, fragment.function, step.block, step.resume);
                continue;
            }
            if (step.join) {
                const auto& permit = *fragment.join;
                if (!frame.initialized[permit.handle_slot] || frame.slots[permit.handle_slot] != permit.child ||
                    !fifo_join_park_live(permit, task)) std::terminate();
                auto unused = std::ranges::find_if(*native_join_parks_, [](const auto& item) { return !item; });
                if (unused == native_join_parks_->end()) std::terminate();
                const auto& exit = image_.functions[fragment.function].blocks[step.block].exits.front();
                // One exactly pre-reserved argument; canonical Join checks
                // and the canonical waiter/continuation transition do all
                // the application-visible work.
                argument_scratch_.clear();
                argument_scratch_.push_back(permit.child);
                assignment_scratch_.clear();
                charge_reserved_fifo_step(task, fragment.function);
                check_scheduler_exit(exit, argument_scratch_, assignment_scratch_);
                scheduler_exit(reference_turn(), exit, argument_scratch_);
                if (task.state != TaskState::Joining || task.since_tick != scheduler_->ticks ||
                    task.plain_join_child() != permit.child || task.join_slot != permit.result_slot ||
                    !frames_.empty() || !scheduler_->deciding) std::terminate();
                unused->emplace(NativeJoinReceipt{permit, scheduler_->ticks, {}});
                ++limits_.reference_pair_reservation->native_join_parks;
                continue;
            }
            const auto& block = job.blocks[job.execution_order[graph++]];
            const auto& exit = block.exits[0];
            if (frame.block != block.block) std::terminate();
            charge_reserved_fifo_step(task, fragment.function);
            for (std::size_t word = 0; word < exit.assignments.size(); ++word) {
                const auto slot = exit.assignments[word].first;
                frame.slots[slot] = block.writes[word].value;
                frame.initialized[slot] = 1;
            }
            frame.block = step.resume;
        }
        if (!scheduler_->deciding || !frames_.empty()) std::terminate();
    }

    bool run_fifo_scalar_reservation(std::uint64_t allowance, ReferencePairReservationEvidence& evidence) {
        const auto width = evidence.native_scalar_width;
        if (width != 1 && width != 2 && width != 4 && width != 8) return false;
        auto& ready = scheduler_->runnable;
        if (width > ready.size() || scheduler_->ticks > std::numeric_limits<std::uint64_t>::max() - width)
            return false;
        std::array<FifoScalarFragment, NativeFifoWorkers::maximum> fragments;
        auto selected = std::span(fragments).first(width);
        unsigned credits = 0, graphs = 0;
        bool call_short = false;
        try {
            for (unsigned i = 0; i < width; ++i) {
                auto& fragment = selected[i];
                if (!prepare_fifo_scalar(ready[i], fragment, evidence) ||
                    std::ranges::any_of(selected.first(i), [&](const auto& prior) {
                        return prior.task == fragment.task;
                    })) return false;
                credits += fragment.steps;
                graphs += fragment.blocks;
                call_short |= fragment.call_steps < fragment.steps;
            }
        } catch (const std::bad_alloc&) {
            return false;
        }
        if (allowance < credits || limits_.max_steps - std::min(steps_, limits_.max_steps) < credits || call_short) {
            ++evidence.budget_refusals;
            return false;
        }
        const bool park = selected.front().join.has_value();
        const bool reissue = selected.front().reissue.has_value();
        if (std::ranges::any_of(selected, [&](const auto& fragment) {
            return fragment.join.has_value() != park || fragment.reissue.has_value() != reissue;
        })) return false;
        const auto reissue_choices_valid = [&] {
            if (width > ready.size()) return false;
            for (unsigned i = 0; i < width; ++i) {
                const auto& fragment = selected[i];
                if (ready[i] != fragment.task) return false;
                const auto* receipt = ready_native_join_wake(fragment.task, *fragment.owner);
                if (!receipt || receipt->wake_key() != *fragment.reissue) return false;
                if (limits_.prepared_spawn_evidence && limits_.prepared_spawn_evidence->compose_join_reissue) {
                    const auto& key = *fragment.reissue;
                    for (unsigned j = 0; j < i; ++j) {
                        const auto& peer = *selected[j].reissue;
                        if (key.parent == peer.parent || key.child == peer.child || key.scope == peer.scope ||
                            key.parent == peer.child || key.child == peer.parent ||
                            &fragment.owner->continuation.suspended() ==
                                &selected[j].owner->continuation.suspended()) return false;
                    }
                }
            }
            return true;
        };
        if (reissue && !reissue_choices_valid()) return false;
        const auto join_choices_valid = [&] {
            if (!scheduler_->requests.empty() || !scheduler_->started.empty() || pending_ ||
                !scheduler_->deadlines.empty() || !scheduler_->cancellations.empty() ||
                !scheduler_->budgets.empty() || width > ready.size()) return false;
            for (unsigned i = 0; i < width; ++i) {
                const auto& p = selected[i];
                if (!p.join || ready[i] != p.task || p.owner->state != TaskState::Runnable ||
                    !fifo_join_park_live(*p.join, *p.owner)) return false;
                if (const auto* proof = limits_.prepared_spawn_evidence; proof && proof->compose_join_reissue &&
                    !prepared_child_committed(p.join->child, p.join->parent, p.join->scope)) return false;
                for (unsigned j = 0; j < width; ++j) {
                    const auto& peer = selected[j];
                    if (!peer.join || p.join->child == peer.task ||
                        (i != j && p.join->child == peer.join->child)) return false;
                    if (i < j && limits_.prepared_spawn_evidence &&
                        limits_.prepared_spawn_evidence->compose_join_reissue &&
                        (p.join->scope == peer.join->scope ||
                         &p.owner->continuation.suspended() == &peer.owner->continuation.suspended())) return false;
                }
            }
            return true;
        };
        if (park) {
            if (!join_choices_valid()) return false;
            try {
                if (!native_join_parks_) native_join_parks_ = std::make_unique<NativeJoinTable>();
                if (static_cast<unsigned>(std::ranges::count_if(*native_join_parks_, [](const auto& item) {
                    return !item;
                })) < width)
                    return false;
                argument_scratch_.reserve(1);
            } catch (const std::bad_alloc&) {
                return false;
            }
        }
        if (!reserve_fifo_publication(evidence, width)) return false;
        ++evidence.reservations;
        evidence.reserved_steps += credits;
        const auto before = steps_, tick = scheduler_->ticks, collection = collections_;
        const auto size = ready.size();
        std::array<std::uint64_t, 32> original{};
        std::ranges::copy(ready, original.begin());
        bool evaluated = false;
        if (evidence.rollback_first && !evidence.forced_rollbacks) {
            ++evidence.forced_rollbacks;
        } else {
            try {
                evaluated = evaluate_fifo_scalars(selected, evidence);
            } catch (const std::bad_alloc&) {
                // Allocation belongs only to bounded preparation, not retirement.
            }
        }
        if (steps_ != before || scheduler_->ticks != tick || collections_ != collection ||
            !scheduler_->deciding || !frames_.empty() || ready.size() != size ||
            !std::equal(ready.begin(), ready.end(), original.begin())) std::terminate();
        if (evaluated && park && (!join_choices_valid() ||
            (evidence.reject_first_native_join_park && !evidence.native_join_commit_refusals))) {
            ++evidence.native_join_commit_refusals;
            evaluated = false;
        }
        // A finished physical worker never owns the logical receipt. A
        // changed authority-side receipt denies publication, without
        // mutating the live task or spending its reserved credits.
        if (evaluated && reissue && !reissue_choices_valid()) evaluated = false;
        if (evaluated && reissue && evidence.reject_first_native_join_reissue &&
            !evidence.native_join_reissue_refusals) {
            for (const auto& fragment : selected) {
                auto* receipt = lookup_native_join_wake(*fragment.reissue);
                if (!receipt || receipt->native_admission_refused) std::terminate();
                // Fault injection revokes proof admission only: the actual
                // runnable authority turn and unspent wake are unchanged.
                receipt->native_admission_refused = true;
                if (ready_native_join_wake(fragment.task, *fragment.owner)) std::terminate();
                ++evidence.native_join_reissue_refusals;
            }
            evaluated = false;
        }
        if (!evaluated) {
            evidence.returned_steps += credits;
            return false;
        }
        pair_publication(evidence, true);
        for (const auto& fragment : selected) retire_fifo_scalar(fragment);
        pair_publication(evidence, false);
        const auto remaining = park ? size - width : size;
        if (steps_ != before + credits || scheduler_->ticks != tick + width ||
            collections_ != collection || ready.size() != remaining) std::terminate();
        for (std::size_t i = 0; i < remaining; ++i)
            if (ready[i] != original[(i + width) % size]) std::terminate();
        evidence.retired_steps += credits;
        evidence.scalar_graph_steps += graphs;
        evidence.scalar_poll_steps += credits - graphs - (park ? width : 0U);
        evidence.scalar_interior_polls += credits - graphs - width;
        if (width > 1) evidence.scalar_fragments_overlapped += width;
        evidence.scalar_peak_wave = std::max(evidence.scalar_peak_wave, width);
        ++evidence.scalar_fragment_grants;
        ++evidence.completed;
        return true;
    }

    bool run_reference_pair_reservation(std::uint64_t allowance) {
        auto& evidence = *limits_.reference_pair_reservation;
        const bool scalar = evidence.verify_native_scalar_fragments;
        if (limits_.observable_stream && !compatible_observable_resident())
            unsupported_observable("unsupported resident observable reservation");
        if (!scheduler_ || !scheduler_->deciding || !frames_.empty() || limits_.task_quantum > fifo_max_proof_quantum ||
            reference_pair_attempts_ == 1024 || limits_.chooser || limits_.observer || limits_.block_observer || limits_.task_dump ||
            times_ || scoped_step_budgets_ || gc_journal_ || heap_log_ ||
            (limits_.join_commit_observer && !evidence.verify_native_join_park) ||
            (limits_.channel_commit_observer && evidence.verify_native_join_park) ||
            pending_ || scheduler_->runnable.size() < 2 || scheduler_->runnable.size() > 32 ||
            !scheduler_->deadlines.empty() || !scheduler_->requests.empty() ||
            !scheduler_->started.empty() || !scheduler_->cancellations.empty() || !scheduler_->budgets.empty() ||
            scheduler_->ticks > std::numeric_limits<std::uint64_t>::max() - 2) return false;
        ++reference_pair_attempts_;
        // Pure graph fragments and their final eligible poll cannot publish
        // a channel effect. A later authoritative reference turn still
        // authorizes its channel effect at the normal reference boundary.
        if (scalar) return run_fifo_scalar_reservation(allowance, evidence);
        if (limits_.channel_commit_observer) return false;
        const auto credits = 2U * (1U + static_cast<unsigned>(limits_.task_quantum)); // Two store-and-poll turns.
        auto& ready = scheduler_->runnable;
        std::optional<ReservedReferenceTurn> one, two;
        try {
            one = admit_reference_store_turn(ready[0]);
            if (!one) return false;
            two = admit_reference_store_turn(ready[1]);
        } catch (const std::bad_alloc&) {
            // Do not consume or change authority uses on a failed preflight.
            return false;
        }
        if (!two || one->task == two->task || one->handle == two->handle ||
            (one->backing_end > two->backing_begin && two->backing_end > one->backing_begin))
            return false;
        if (allowance < credits || steps_ > limits_.max_steps || limits_.max_steps - steps_ < credits ||
            one->call_steps < credits / 2 || two->call_steps < credits / 2) {
            ++evidence.budget_refusals;
            return false;
        }

        const auto before = steps_;
        const auto tick = scheduler_->ticks;
        const auto epoch = collections_;
        const auto count = ready.size();
        std::array<std::uint64_t, 32> original{};
        std::ranges::copy(ready, original.begin());
        const auto schedule_size = limits_.schedule ? limits_.schedule->size() : 0;
        const auto unchanged = [&]() {
            return steps_ == before && scheduler_->ticks == tick && collections_ == epoch &&
                ready.size() == count && std::equal(ready.begin(), ready.end(), original.begin()) &&
                scheduler_->deciding && frames_.empty() &&
                (!limits_.schedule || limits_.schedule->size() == schedule_size) &&
                one->owner->continuation.suspended().remaining_steps() == one->call_steps &&
                two->owner->continuation.suspended().remaining_steps() == two->call_steps;
        };
        if (!reserve_fifo_publication(evidence)) {
            if (!unchanged()) std::terminate();
            return false;
        }

        ++evidence.reservations;
        evidence.reserved_steps += credits;
        if (evidence.rollback_first && !evidence.forced_rollbacks) {
            ++evidence.forced_rollbacks;
            evidence.returned_steps += credits;
            if (!unchanged()) std::terminate();
            return false;
        }

        bool native_wrote = false;
        if (evidence.verify_native_stores) {
            try {
                native_wrote = execute_reserved_native_stores(*one, *two, evidence);
            } catch (const std::bad_alloc&) {
                // No throwing allocator operation follows a successful grant.
                if (evidence.publication_in_progress) std::terminate();
            }
            if (!native_wrote) {
                ++evidence.native_refusals;
                evidence.returned_steps += credits;
                if (!unchanged()) std::terminate();
                return false;
            }
        }
        pair_publication(evidence, true);
        retire_reserved_fifo_turn(*one, native_wrote);
        retire_reserved_fifo_turn(*two, native_wrote);
        pair_publication(evidence, false);
        if (collections_ != epoch || ready.size() != count || steps_ != before + credits ||
            scheduler_->ticks != tick + 2 ||
            (limits_.schedule && limits_.schedule->size() != schedule_size + 2)) std::terminate();
        for (std::size_t i = 0; i < count; ++i)
            if (ready[i] != original[(i + 2) % count]) std::terminate();
        evidence.retired_steps += credits;
        evidence.wide_store_poll_steps += credits - 2;
        evidence.wide_store_interior_polls += credits - 4;
        ++evidence.completed;
        return true;
    }

    std::optional<std::uint64_t> try_worker_heap_access(const nvr::Exit& exit,
                                                    std::span<const std::uint64_t> args) {
        auto& evidence = *limits_.worker_heap_read_evidence;
        const bool writing = exit.operation == nvr::StateOp::WriteElement;
        if (writing && (!evidence.verify_private_writes || heap_log_ || gc_journal_)) return std::nullopt;
        if (!scheduler_ || scheduler_->current == 0 || frames_.empty() ||
            !scheduler_->deadlines.empty() || pending_request_count() || gc_journal_active()) {
            discard_future_heap_read();
            return std::nullopt;
        }
        const auto turn = reference_turn();
        if (cancelled(turn.task.context) || (writing && !turn.frames.hooks.empty())) {
            discard_future_heap_read();
            return std::nullopt;
        }
        if (future_heap_read_) {
            if (auto observed = consume_future_heap_read(turn, exit, args)) return observed;
        }
        if (worker_heap_read_attempts_ == WorkerHeapReadEvidence::max_reads) return std::nullopt;
        const auto frame = turn.frames.back();
        const auto& fn = image_.functions[frame.function];
        // Reuse the checked identity graph/read shape, but do not capture
        // values for native evaluation. All operands have already passed
        // the ordinary Tier-0 read/initialization checks.
        if (private_read_exit(fn, frame.block) != &exit) return std::nullopt;
        const auto operands = *private_read_operands(fn, fn.blocks[frame.block], exit);
        const auto handle = args[0];
        const auto index = args[1];
        const auto type_index = exit.arguments[0].type;
        const auto& element = type(type(type_index).reference);
        if (element.width != 64 || (element.kind != nvr::TypeKind::Signed &&
                                    element.kind != nvr::TypeKind::Unsigned)) return std::nullopt;
        ++worker_heap_read_attempts_;
        const auto permit = task_heap_permit(turn.id, turn.frames, true);
        if (!permit) return std::nullopt;
        const ReadOperandPlan plan{exit.arguments[0].index, type_index, operands.index};
        if (!permits_heap_read(*permit, plan, handle)) return std::nullopt;
        if (!writing && evidence.verify_paired_reads && turn.frames.hooks.empty()) {
            const auto waves = evidence.paired_waves;
            const auto observed = try_dual_live_read(turn, plan, *permit, {handle, index});
            if (observed || evidence.paired_waves != waves) return observed;
        }
        if (writing) {
            const auto entry = heap_.find(handle);
            if (!entry || heap_.elements(entry).width != ElementWidth::W8) {
                ++evidence.private_write_refused;
                return std::nullopt;
            }
        }
        // Publish every live frame/region root before moving the actual
        // continuation. While it is fenced there is no VM turn/GC work.
        ScopedEscrowRoots publication(*this);
        publication.first = register_escrow_roots(turn.id, worker_heap_read_attempts_, turn.frames);
        if (!publication.first) return std::nullopt;
        const auto* packet = find_escrow_roots(*publication.first);
        if (!packet) throw std::logic_error("worker heap access proof lost its root packet");
        const auto roots = std::span(packet->roots).first(packet->count);

        ParallelWorkers native(1, 1, ParallelWorkers::Ownership::StrictClaims);
        const auto ticket = native.submit(turn.id);
        if (!ticket) throw std::logic_error("worker heap access proof lost its reservation");
        std::optional<PrivateHeapReadGate::WideStorePermit> write;
        if (writing) write = PrivateHeapReadGate::WideStorePermit{*ticket,
            {handle, type_index, EntryKind::Array}, index, args[2]};
        PrivateHeapReadGate gate(heap_, native, image_, 1, 1, PrivateHeapReadGate::ReaderMode::Exclusive, write);

        PrivateHeapReadGate::Word receipt;
        auto stored = PrivateHeapReadGate::Store::Refused;
        std::optional<std::array<std::uint64_t, 2>> resolved;
        std::optional<std::uint64_t> replacement;
        const auto charged = turn.frames.charged;
        const auto granted = turn.frames.remaining_steps();
        const auto hooks = turn.frames.hooks;
        std::size_t worker_hooks = 0;
        bool settled = false;
        std::exception_ptr worker_error;
        {
            ScalarFrameEscrow fence(turn.frames);
            if (!turn.frames.hooks.empty()) throw std::logic_error("authority retained open hooks");
            // Only the owner thread sees the held stack and its frame slots.
            // It resolves the statically verified slot/constant descriptors
            // into operation-local scratch, not State's argument buffer.
            try {
                std::jthread worker([&gate, &native, &receipt, &stored, &settled, &worker_error, &resolved,
                                     &replacement, &worker_hooks, &held = fence.held, expected = *ticket,
                                     roots, plan, value_operand = operands.replacement] {
                    try {
                        const auto claim = native.take_claim(0);
                        if (!claim || claim->task() != expected)
                            throw std::logic_error("worker heap access proof acquired the wrong task");
                        if (gate.begin(0, *claim, roots)) {
                            worker_hooks = held.hooks.size();
                            resolved = resolve_frame_read(held, plan);
                            if (value_operand) replacement = resolve_scalar_slot(held, *value_operand);
                            if (resolved) {
                                if (auto borrow = gate.borrow(0, *claim)) {
                                    const auto& actual = *resolved;
                                    if (!value_operand) receipt = borrow->load(actual[0], plan.type, actual[1]);
                                    else if (replacement)
                                        stored = borrow->store_wide(actual[0], plan.type, actual[1], *replacement);
                                }
                            }
                            if (!gate.finish(0, *claim))
                                throw std::logic_error("worker heap access proof lost root ownership");
                        }
                        settled = native.complete_claim(0, *claim);
                    } catch (...) {
                        worker_error = std::current_exception();
                    }
                });
            } catch (const std::system_error&) {
                if (writing) ++evidence.private_write_refused;
                else ++evidence.refused;
                return std::nullopt;
            }
        }
        ++evidence.handoffs;
        if (worker_error) std::rethrow_exception(worker_error);
        if (!settled || collections_ != permit->collection || scheduler_->current != turn.id ||
            turn.frames.back().block != packet->block || turn.frames.back().function != packet->function ||
            turn.frames.size() != packet->frame_depth || turn.frames.charged != charged ||
            turn.frames.remaining_steps() != granted || turn.frames.hooks != hooks ||
            (resolved && (worker_hooks != hooks.size() || *resolved != std::array{handle, index})) ||
            (writing && replacement && *replacement != args[2]))
            throw std::logic_error("worker heap access proof did not return to the same authority continuation");
        // Resume authority only after the worker released its root/heap
        // claim and the original frame (including open hooks) returned.
        unregister_escrow_roots(*publication.first);
        publication.first.reset();
        ++evidence.settled;
        if (resolved) ++evidence.frame_migrations;
        if (resolved && worker_hooks >= 2) ++evidence.nested_hook_migrations;
        if (writing) {
            // Once the unique borrower makes this irreversible store, the
            // authority must not retry the canonical setter.
            if (stored == PrivateHeapReadGate::Store::Written) {
                ++evidence.private_writes;
                return 0;
            }
            if (stored == PrivateHeapReadGate::Store::Bounds) ++evidence.private_write_bounds;
            else ++evidence.private_write_refused;
            return std::nullopt;
        }
        if (receipt.status == PrivateHeapReadGate::Status::Read) {
            ++evidence.reads;
            return receipt.bits;
        }
        // Out-of-bounds and all refused profiles use the existing checked
        // interpreter path. Only the authority reports canonical faults.
        if (receipt.status == PrivateHeapReadGate::Status::Bounds) ++evidence.bounds;
        else ++evidence.refused;
        return std::nullopt;
    }

    const EscrowRootPacket* find_escrow_roots(EscrowRootKey key) const {
        if (!escrow_root_table_ || key.slot >= escrow_root_table_->size()) return nullptr;
        const auto& slot = escrow_root_table_->at(key.slot);
        return slot && slot->key == key ? &*slot : nullptr;
    }

    const FrameStack* escrow_authority_frames(std::uint64_t id) const {
        if (!scheduler_) return nullptr;
        const auto found = scheduler_->tasks.find(id);
        if (found == scheduler_->tasks.end()) return nullptr;
        if (id == scheduler_->current && found->second.state == TaskState::Running) return &frames_;
        return &found->second.continuation.suspended();
    }

    std::optional<EscrowRootKey> register_escrow_roots(std::uint64_t task, std::uint64_t generation,
                                                     const FrameStack& frames, bool resident_root = false) {
        if ((!task && !resident_root) || !generation || &frames != escrow_authority_frames(task) ||
            escrow_root_serial_ == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        if (!escrow_root_table_) escrow_root_table_ = std::make_unique<EscrowRootTable>();
        auto& table = *escrow_root_table_;
        std::size_t slot = table.size();
        for (std::size_t i = 0; i < table.size(); ++i) {
            if (table[i] && table[i]->key.task == task) return std::nullopt;
            if (!table[i]) slot = i;
        }
        if (slot == table.size()) return std::nullopt;
        const EscrowRootKey key{task, generation, ++escrow_root_serial_, slot};
        auto packet = capture_escrow_roots(key, frames);
        if (!packet) return std::nullopt;
        // Ordinary shared handles may be rooted by multiple tasks. A cell
        // owned by either leased storage region may not appear in the other
        // packet. No authority is inferred for any shared handle.
        for (const auto& prior : table) {
            if (!prior) continue;
            for (std::size_t i = 0; i < prior->count; ++i)
                for (std::size_t j = 0; j < packet->count; ++j)
                    if (prior->roots[i].handle == packet->roots[j].handle &&
                        (prior->region_owned[i] || packet->region_owned[j])) return std::nullopt;
        }
        table[slot] = std::move(packet);
        if (limits_.scalar_pair_evidence) ++limits_.scalar_pair_evidence->escrow_packets_registered;
        return key;
    }

    void unregister_escrow_roots(EscrowRootKey key) noexcept {
        const auto* packet = find_escrow_roots(key);
        const auto* frames = escrow_authority_frames(key.task);
        // Unpin only after the original authority has its real frame again.
        if (!packet || !frames || frames->empty() || frames->size() != packet->frame_depth ||
            frames->header(frames->size() - 1).function != packet->function ||
            frames->header(frames->size() - 1).block != packet->block) std::terminate();
        (*escrow_root_table_)[key.slot].reset();
        if (limits_.scalar_pair_evidence) ++limits_.scalar_pair_evidence->escrow_packets_unpinned;
    }

    struct EscrowCollectionProbe {
        struct Slot {
            EscrowRootKey key{};
            std::array<bool, EscrowRootPacket::max_roots> live{};
            std::size_t count = 0;
        };
        std::array<std::optional<Slot>, max_escrow_root_packets> packets;
        std::uint64_t before = 0;
    };

    std::optional<EscrowCollectionProbe> before_ordinary_escrow_collection() const {
        EscrowCollectionProbe proof;
        proof.before = collections_;
        std::size_t packets = 0;
        for (std::size_t i = 0; i < escrow_root_table_->size(); ++i) {
            const auto& slot = (*escrow_root_table_)[i];
            if (!slot) continue;
            const auto& packet = *slot;
            if (proof.before == std::numeric_limits<std::uint64_t>::max() ||
                packet.key.slot != i || find_escrow_roots(packet.key) != &packet ||
                packet.registered_collection > proof.before || packet.count > packet.roots.size())
                throw std::logic_error("ordinary escrow collection: invalid root packet epoch or ticket");
            const auto* authority = escrow_authority_frames(packet.key.task);
            if (!authority || !authority->empty() || packet.key.task == scheduler_->current)
                throw std::logic_error("ordinary escrow collection: detached task still has authority frames");
            auto& saved = proof.packets[i].emplace();
            saved.key = packet.key;
            saved.count = packet.count;
            for (std::size_t j = 0; j < packet.count; ++j) {
                const auto& root = packet.roots[j];
                if (root.handle == 0 || root.handle > heap_.last_handle())
                    throw std::logic_error("ordinary escrow collection: unissued escrow root");
                const auto ref = heap_.find(root.handle);
                if (!ref && !packet.region_owned[j]) {
                    // An already explicitly destroyed alias is not made live
                    // by a stack release. Match ordinary root semantics.
                    continue;
                }
                if (!root.matches_live(heap_) || (packet.region_owned[j] && !heap_.in_region(ref)))
                    throw std::logic_error("ordinary escrow collection: invalid typed or region-owned root");
                saved.live[j] = true;
            }
            ++packets;
        }
        if (packets == 0) return std::nullopt;
        return proof;
    }

    void after_ordinary_escrow_collection(const EscrowCollectionProbe& proof) {
        if (collections_ != proof.before + 1)
            throw std::logic_error("ordinary escrow collection: reentrant collection epoch");
        unsigned rooted = 0, surviving = 0;
        for (const auto& saved : proof.packets) {
            if (!saved) continue;
            const auto* packet = find_escrow_roots(saved->key);
            if (!packet || packet->count != saved->count)
                throw std::logic_error("ordinary escrow collection: packet revoked during collection");
            bool live = false;
            for (std::size_t i = 0; i < saved->count; ++i) {
                if (!saved->live[i]) continue;
                if (!packet->roots[i].matches_live(heap_))
                    throw std::logic_error("ordinary escrow collection: sweep lost an escrow root");
                ++surviving;
                live = true;
            }
            rooted += live;
        }
        if (auto* evidence = limits_.scalar_pair_evidence) {
            ++evidence->escrow_ordinary_collections;
            if (rooted >= 2) ++evidence->escrow_ordinary_both_rooted;
            evidence->escrow_ordinary_surviving_roots += surviving;
            evidence->escrow_ordinary_max_rooted_packets = std::max(evidence->escrow_ordinary_max_rooted_packets, rooted);
        }
    }

    bool collect_resident_root_safepoint(std::span<const std::uint64_t> temporaries, const Heap::Builder* allocation) {
        auto& state = *overlapping_escrows_;
        if (!state.pool_held || state.resident_cut || !state.pool ||
            heap_.has_storage_aliases() || !soft_cells_.empty()) return false;
        const auto fence = state.pool->root_fence();
        if (!fence) return false; // A declined initial graph is not a positive cut.
        const auto pre = before_ordinary_escrow_collection();
        if (!pre || fence->width != state.active) throw std::logic_error("resident root cut has no exact active escrow");
        std::vector<ManagedRoot> raw_oracle;
        std::array<std::uint64_t, QueuedScalarPool::max_workers> root_serials{};
        std::size_t examined = 0;
        for (const auto& ack : std::span(fence->ordered).first(fence->width)) {
            const auto owner = std::ranges::find_if(state.slots, [&](const auto& slot) {
                return slot.ticket == ack->ticket && slot.roots && slot.roots->serial == ack->serial;
            });
            if (owner == state.slots.end() || owner->owner != OverlappingEscrowSlot::Owner::WorkerTicket ||
                std::ranges::find(std::span(root_serials).first(examined), ack->serial) !=
                    std::span(root_serials).first(examined).end() || !find_escrow_roots(*owner->roots))
                throw std::logic_error("resident root cut accepted a stale owner");
            root_serials[examined++] = ack->serial;
            verify_frame_root_plan(owner->held);
            const auto packet = capture_escrow_roots(*owner->roots, owner->held);
            if (!packet) throw std::logic_error("resident root oracle lost real escrow frames");
            const auto ids = std::span(packet->roots).first(packet->count);
            raw_oracle.insert(raw_oracle.end(), ids.begin(), ids.end());
        }
        auto audit = gather_root_audit(temporaries, allocation, {}, {}, false, true);
        auto ordinary = audit.worker;
        ordinary.insert(ordinary.end(), audit.other.begin(), audit.other.end());
        const auto exclusive = audit.escrow_only_sweepable.size();
        const auto epoch = fence->world->request();
        if (!epoch) throw std::logic_error("resident root collector refused its epoch");
        const auto result = fence->world->collect(*epoch, heap_, [&] { return std::span<const ManagedRoot>(ordinary); },
            [&](Heap&, auto resident, auto rest) {
                if (!std::ranges::equal(resident, raw_oracle, same_published_root))
                    throw std::logic_error("resident root cut diverged from real held frame roots");
                const PublishedRoots packet{resident, rest};
                collect_live({}, nullptr, &packet);
            });
        if (result != RendezvousRoots::Collect::Completed)
            throw std::logic_error("resident root cut refused serial marking");
        check_root_audit(audit, false);
        after_ordinary_escrow_collection(*pre);
        if (fence->world->cancel(*epoch)) throw std::logic_error("resident root epoch did not retire");
        state.pool->witnessed_root_cut();
        state.resident_cut = true;
        auto& evidence = *limits_.scalar_pair_evidence;
        ++evidence.resident_root_collections;
        evidence.resident_root_workers += static_cast<unsigned>(fence->width);
        evidence.resident_root_exclusive += static_cast<unsigned>(exclusive);
        return true;
    }

    struct ScopedEscrowRoots {
        explicit ScopedEscrowRoots(State& state) : state(state) {}
        ScopedEscrowRoots(const ScopedEscrowRoots&) = delete;
        ScopedEscrowRoots& operator=(const ScopedEscrowRoots&) = delete;
        ~ScopedEscrowRoots() {
            if (second) state.unregister_escrow_roots(*second);
            if (first) state.unregister_escrow_roots(*first);
        }
        State& state;
        std::optional<EscrowRootKey> first;
        std::optional<EscrowRootKey> second;
    };

    void collect_escrow_roots(EscrowRootKey first, const FrameStack& first_held,
                              EscrowRootKey second, const FrameStack& second_held) {
        const auto validate = [&](EscrowRootKey key, const FrameStack& frames) -> const EscrowRootPacket& {
            const auto* registered = find_escrow_roots(key);
            const auto actual = capture_escrow_roots(key, frames);
            if (!registered || !actual || registered->registered_collection != collections_ ||
                registered->frame_depth != actual->frame_depth || registered->function != actual->function ||
                registered->block != actual->block ||
                !std::ranges::equal(std::span(registered->roots).first(registered->count),
                                    std::span(actual->roots).first(actual->count), same_published_root))
                throw std::logic_error("escrow root proof: stale or incomplete continuation packet");
            return *registered;
        };
        const auto& a = validate(first, first_held);
        const auto& b = validate(second, second_held);
        if (!frames_.empty() || first.task != scheduler_->current || first.generation != second.generation ||
            !scheduler_->tasks.at(second.task).continuation.suspended().empty())
            throw std::logic_error("escrow root proof: original VM frames still present or task identity changed");
        auto audit = gather_root_audit({}, nullptr);
        if (audit.worker.size() != a.count + b.count || audit.relay)
            throw std::logic_error("escrow root proof: actual collector did not find both registrations");
        // The optional verification may add a safepoint, not introduce early
        // weak expiry or reclamation. Do not move the ordinary GC threshold.
        // Real overlap callers use the same root table with ordinary GC.
        if (audit.expected_survivors.size() != audit.live_before || gc_journal_) return;
        const auto ordinary_threshold = next_collection_;
        RendezvousRoots world(1, EscrowRootPacket::max_roots, 2);
        const auto x = publish_root_packet(world, std::span(a.roots).first(a.count));
        const auto y = publish_root_packet(world, std::span(b.roots).first(b.count));
        const auto epoch = world.request();
        if (!epoch) throw std::logic_error("escrow root proof: collection epoch unavailable");
        const auto status = world.collect(*epoch, heap_, [&] { return std::span<const ManagedRoot>(audit.other); },
            [&](Heap&, auto worker, auto other) {
                // The collector requires the exact table packet roots. It
                // cannot read either escrowed FrameStack/root storage.
                const auto& lo = first.slot < second.slot ? a : b;
                const auto& hi = first.slot < second.slot ? b : a;
                if (worker.size() != lo.count + hi.count ||
                    !std::ranges::equal(worker.first(a.count), std::span(a.roots).first(a.count), same_published_root) ||
                    !std::ranges::equal(worker.subspan(a.count), std::span(b.roots).first(b.count), same_published_root) ||
                    !std::ranges::equal(std::span(audit.worker).first(lo.count),
                                        std::span(lo.roots).first(lo.count), same_published_root) ||
                    !std::ranges::equal(std::span(audit.worker).subspan(lo.count),
                                        std::span(hi.roots).first(hi.count), same_published_root))
                    throw std::logic_error("escrow root proof: collector packet changed");
                const PublishedRoots packet{worker, other};
                collect_live({}, nullptr, &packet);
            });
        next_collection_ = ordinary_threshold;
        if (status != RendezvousRoots::Collect::Completed)
            throw std::logic_error("escrow root proof: real collector refused escrow roots");
        release_root_packet(world, y);
        release_root_packet(world, x);
        check_root_audit(audit, false);
        auto& evidence = *limits_.scalar_pair_evidence;
        ++evidence.escrow_packet_collections;
        if (a.count && b.count) ++evidence.escrow_pairs_with_live_roots;
        evidence.escrow_packet_roots += static_cast<unsigned>(a.count + b.count);
    }

    std::optional<Event> run_dual_scalar_escrow(std::vector<std::int64_t>& scratch,
                                               std::uint64_t allowance, bool& progressed) {
        constexpr unsigned max_leases = 16, max_attempts = 64;
        if (!scheduler_ || scheduler_->current == 0 || exclusive_scalar_retired_) return std::nullopt;
        auto& observed = *limits_.scalar_pair_evidence;
        if (dual_escrow_ && dual_escrow_->awaiting) {
            if (dual_escrow_->awaiting->candidate.task != scheduler_->current) return std::nullopt;
            auto pending = std::move(dual_escrow_->awaiting);
            if (pending->generation != dual_escrow_->generation || scheduler_->ticks <= pending->origin_tick)
                std::terminate();
            pending->candidate.tick = scheduler_->ticks;  // A single actual reference dispatch.
            ++observed.secondary_frames_dispatched;
            return settle_exclusive_prefix(pending->candidate, pending->candidate.job, scratch,
                                           allowance, progressed, true);
        }
        const auto& runnable = scheduler_->runnable;
        if (runnable.empty() || exclusive_leases_ == max_leases || exclusive_attempts_ == max_attempts ||
            steps_ >= limits_.max_steps || limits_.max_steps - steps_ < 2) return std::nullopt;
        ++exclusive_attempts_;
        ScalarCandidate first;
        std::unique_ptr<DualEscrowReturn> second;
        FrameStack* other_frame = nullptr;
        const auto half = (limits_.max_steps - steps_) / 2;
        try {
            if (!capture_scalar_lease(scheduler_->current, frames_, first, std::min(allowance, half)))
                return std::nullopt;
            second = std::make_unique<DualEscrowReturn>();
            for (std::size_t i = 0; i < std::min<std::size_t>(runnable.size(), 8); ++i) {
                auto& task = scheduler_->tasks.at(runnable[i]);
                if (task.state != TaskState::Runnable || task.close_on_wake || task.deferred_fault) continue;
                auto& suspended = task.continuation.suspended();
                if (!capture_scalar_lease(runnable[i], suspended, second->candidate, half)) continue;
                other_frame = &suspended;
                break;
            }
            if (!other_frame) return std::nullopt;
            if (!dual_escrow_) dual_escrow_ = std::make_unique<DualEscrowState>();
            if (!dual_escrow_->pool) {
                dual_escrow_->pool = std::make_unique<ScalarGraphPool>();
                const auto ok = dual_escrow_->pool->start(observed.simulate_startup_failure_after);
                observed.workers_started += dual_escrow_->pool->starts();
                if (!ok) {
                    stop_exclusive_scalar_pool();
                    return std::nullopt;
                }
            }
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        second->origin_tick = scheduler_->ticks;
        second->generation = ++dual_escrow_->generation;
        ScopedEscrowRoots roots(*this);
        if (observed.verify_dual_escrow_roots) {
            roots.first = register_escrow_roots(first.task, second->generation, frames_);
            if (!roots.first) return std::nullopt;
            roots.second = register_escrow_roots(second->candidate.task, second->generation, *other_frame);
            if (!roots.second) return std::nullopt;
        }
        const auto reserved = static_cast<unsigned>(first.job.prepared + second->candidate.job.prepared);
        exclusive_leases_ += 2;
        observed.leases_issued += 2;
        observed.steps_reserved += reserved;
        {
            ScalarFrameEscrow primary(frames_);
            ScalarFrameEscrow secondary(*other_frame);
            if (roots.first) collect_escrow_roots(*roots.first, primary.held, *roots.second, secondary.held);
            bool handed_back = false;
            try {
                handed_back = dual_escrow_->pool->evaluate(first.job, second->candidate.job);
            } catch (const std::system_error&) {
                // Failure must stop and settle the pool before either
                // live frame leaves escrow.
            }
            if (!handed_back) {
                stop_exclusive_scalar_pool();
                observed.leases_settled += 2;
                observed.steps_returned += reserved;
                return std::nullopt;
            }
        }
        if (roots.second) { unregister_escrow_roots(*roots.second); roots.second.reset(); }
        if (roots.first) { unregister_escrow_roots(*roots.first); roots.first.reset(); }
        ++observed.dual_waves;
        dual_escrow_->awaiting = std::move(second);
        // Re-entrant GC and host/provider activity still occur only at
        // reference boundaries, with both real stacks back in custody.
        return settle_exclusive_prefix(first, first.job, scratch, allowance, progressed);
    }

    void restore_escrow_frames(OverlappingEscrowSlot& slot) {
        auto& task = scheduler_->tasks.at(slot.task);
        auto& suspended = task.continuation.suspended();
        if (!suspended.empty() || task.state != TaskState::Runnable || !slot.roots ||
            slot.owner == OverlappingEscrowSlot::Owner::Vacant || !slot.generation) std::terminate();
        suspended = std::move(slot.held);
        unregister_escrow_roots(*slot.roots);
        slot.roots.reset();
    }

    void stop_overlapping_escrows() {
        auto& state = *overlapping_escrows_;
        auto& observed = *limits_.scalar_pair_evidence;
        if (state.pool) {
            state.pool->stop();
            observed.workers_stopped += state.pool->stops();
            observed.resident_root_resumptions += state.pool->root_resumptions();
            observed.overlap_native_yields += state.pool->native_yields();
            observed.overlap_native_steals += state.pool->native_steals();
            observed.overlap_verified_steals += state.pool->verified_steals();
        }
        for (auto& slot : state.slots) {
            if (slot.owner == OverlappingEscrowSlot::Owner::Vacant) continue;
            restore_escrow_frames(slot);
            ++observed.leases_settled;
            observed.steps_returned += slot.credits;
        }
        if (state.ready) {
            ++observed.leases_settled;
            observed.steps_returned += static_cast<unsigned>(state.ready->candidate.job.prepared);
        }
        overlapping_escrows_.reset();
        exclusive_scalar_retired_ = true;
    }

    void release_overlapping_graph_checkpoint(OverlappingEscrowState& state) {
        if (!state.pool_held) return;
        state.pool->release_initial_wave();
        state.pool_held = false;
        auto& observed = *limits_.scalar_pair_evidence;
        observed.peak_overlap_graphs = std::max(observed.peak_overlap_graphs, state.graph_checkpoint);
        if (state.graph_checkpoint == observed.overlap_worker_count) ++observed.overlap_verified;
    }

    void restore_dispatched_escrow(std::uint64_t id, std::uint64_t dispatch_tick) {
        auto& state = *overlapping_escrows_;
        for (auto& slot : state.slots) {
            if (!slot.owns(id)) continue;
            if (slot.owner != OverlappingEscrowSlot::Owner::WorkerTicket || !slot.ticket ||
                state.ready || slot.origin_tick >= dispatch_tick ||
                slot.result->generation != slot.generation || slot.result->candidate.task != id)
                std::terminate();
            // This task has already been chosen by the reference scheduler.
            // Do not substitute a ready worker or skip to a later FIFO entry.
            std::unique_ptr<ScalarSliceJob> job;
            try {
                if (limits_.scalar_pair_evidence->verify_resident_root_safepoint)
                    release_overlapping_graph_checkpoint(state);
                job = state.pool->claim(*slot.ticket, true);
            } catch (const std::system_error&) {
                stop_overlapping_escrows();
                return;
            }
            if (!job) {
                stop_overlapping_escrows();
                return;
            }
            if (job->prepared != slot.credits || job->evaluated > job->prepared ||
                state.reserved < slot.credits || state.active == 0) std::terminate();
            restore_escrow_frames(slot);
            state.reserved -= slot.credits;
            slot.result->candidate.job = std::move(*job);
            slot.result->candidate.tick = dispatch_tick;
            state.ready = std::move(slot.result);
            slot = {};
            --state.active;
            ++limits_.scalar_pair_evidence->overlap_frames_dispatched;
            return;
        }
    }

    std::optional<Event> run_overlapping_escrows(std::vector<std::int64_t>& scratch,
                                               std::uint64_t allowance, bool& progressed) {
        constexpr unsigned max_leases = 16;
        const auto& profile = *limits_.scalar_pair_evidence;
        const auto max_attempts = (profile.worker_channel_wake || profile.worker_join_completion) ? 4'096U : 64U;
        if (exclusive_scalar_retired_ || !scheduler_ || frames_.empty() || steps_ >= limits_.max_steps)
            return std::nullopt;
        const auto remaining = limits_.max_steps - steps_;
        const auto active = overlapping_escrows_ ? overlapping_escrows_->active : 0;
        const auto reserved = overlapping_escrows_ ? overlapping_escrows_->reserved : 0;
        if (overlapping_escrows_) {
            auto& state = *overlapping_escrows_;
            if (remaining < reserved) std::terminate();
            if (auto ready = std::move(state.ready)) {
                return settle_exclusive_prefix(ready->candidate, ready->candidate.job, scratch,
                                               std::min(allowance, remaining - reserved), progressed, true);
            }
            state.independent_mark = active != 0;
        }
        auto& observed = *limits_.scalar_pair_evidence;
        const auto width = observed.overlap_worker_count;
        const auto& runnable = scheduler_->runnable;
        const auto minimum = active == 0 ? width : 1U;
        if (runnable.size() < minimum || exclusive_attempts_ == max_attempts || remaining <= reserved + 1U)
            return std::nullopt;
        const auto capacity = static_cast<unsigned>(std::min<std::uint64_t>(
            std::min(width - active, max_leases - exclusive_leases_), remaining - reserved - 1));
        if (capacity < minimum) return std::nullopt;
        std::array<std::unique_ptr<DualEscrowReturn>, QueuedScalarPool::max_workers> returned;
        std::array<std::unique_ptr<ScalarSliceJob>, QueuedScalarPool::max_workers> jobs;
        std::array<FrameStack*, QueuedScalarPool::max_workers> sources{};
        std::array<std::optional<EscrowRootKey>, QueuedScalarPool::max_workers> roots;
        const auto release_unmoved_roots = [&] {
            for (auto& entry : roots) {
                if (entry) unregister_escrow_roots(*entry);
                entry.reset();
            }
        };
        // Leave an unreserved credit for the current controller task.
        const auto grant = (remaining - reserved - 1) / capacity;
        try {
            if (!overlapping_escrows_) overlapping_escrows_ = std::make_unique<OverlappingEscrowState>();
            auto& state = *overlapping_escrows_;
            // A suspended scalar PC cannot advance twice in one reference
            // turn. Skip repeated scans of the same dormant spawn thunks.
            if (exclusive_attempts_ && state.last_attempt_tick == scheduler_->ticks) return std::nullopt;
            state.last_attempt_tick = scheduler_->ticks;
            ++exclusive_attempts_;
            unsigned fresh = 0;
            for (std::size_t i = 0, scan = std::min<std::size_t>(runnable.size(), 2 * width);
                 i < scan && fresh < capacity; ++i) {
                const auto id = runnable[i];
                auto& task = scheduler_->tasks.at(id);
                if (task.state != TaskState::Runnable || task.close_on_wake || task.deferred_fault) continue;
                if (std::ranges::any_of(state.slots, [id](const auto& slot) { return slot.owns(id); })) continue;
                if (!returned[fresh]) returned[fresh] = std::make_unique<DualEscrowReturn>();
                auto& result = *returned[fresh];
                result.candidate = {};
                auto& frames = task.continuation.suspended();
                if (!capture_scalar_lease(id, frames, result.candidate, grant)) continue;
                sources[fresh++] = &frames;
            }
            if (fresh < minimum) return std::nullopt;
            if (!state.pool) {
                ScalarPairEvidence options;
                options.queued_workers = width;
                options.verify_wait_for_result = true;
                options.verify_initial_worker_barrier = observed.verify_escrow_overlap;
                options.yield_overlapping_scalar_prefixes = observed.yield_overlapping_scalar_prefixes;
                options.verify_scalar_steal = observed.verify_scalar_steal;
                state.pool_held = options.verify_initial_worker_barrier;
                state.pool = std::make_unique<QueuedScalarPool>(options, state.pool_held,
                    observed.verify_resident_root_safepoint ? EscrowRootPacket::max_roots : 0);
                const auto ok = state.pool->start(observed.simulate_startup_failure_after);
                observed.workers_started += state.pool->starts();
                if (!ok) {
                    stop_overlapping_escrows();
                    return std::nullopt;
                }
            }
            for (std::size_t i = 0; i < fresh; ++i) {
                auto& result = *returned[i];
                result.generation = ++state.generation;
                result.origin_tick = scheduler_->ticks;
                jobs[i] = std::make_unique<ScalarSliceJob>(std::move(result.candidate.job));
                roots[i] = register_escrow_roots(result.candidate.task, result.generation, *sources[i]);
                if (!roots[i]) {
                    release_unmoved_roots();
                    return std::nullopt;
                }
            }
            std::size_t next = 0;
            for (std::size_t i = 0; i < fresh; ++i) {
                while (state.slots[next].owner != OverlappingEscrowSlot::Owner::Vacant) {
                    if (++next >= width) std::terminate();
                }
                auto& slot = state.slots[next];
                slot.held = std::move(*sources[i]);
                slot.task = returned[i]->candidate.task;
                slot.generation = returned[i]->generation;
                slot.origin_tick = returned[i]->origin_tick;
                slot.credits = static_cast<unsigned>(jobs[i]->prepared);
                slot.roots = std::exchange(roots[i], std::nullopt);
                slot.result = std::move(returned[i]);
                slot.owner = OverlappingEscrowSlot::Owner::AuthorityFenced;
                ++exclusive_leases_;
                ++observed.leases_issued;
                observed.steps_reserved += slot.credits;
                state.reserved += slot.credits;
                ++state.active;
                const auto* escrow = observed.verify_resident_root_safepoint ? find_escrow_roots(*slot.roots) : nullptr;
                const auto offer = escrow ? std::optional(QueuedScalarPool::RootOffer{escrow->key.serial,
                    std::span(escrow->roots).first(escrow->count)}) : std::nullopt;
                slot.ticket = state.pool->submit(std::move(jobs[i]), offer);
                if (!slot.ticket) {
                    release_unmoved_roots();
                    stop_overlapping_escrows();
                    return std::nullopt;
                }
                slot.owner = OverlappingEscrowSlot::Owner::WorkerTicket;
                if (active) ++observed.refilled_escrow_slots;
            }
            observed.peak_overlapping_escrows = std::max(observed.peak_overlapping_escrows, state.active);
            if (state.pool_held) state.graph_checkpoint = state.pool->await_first_graphs();
            state.independent_mark = true;
        } catch (const std::bad_alloc&) {
            release_unmoved_roots();
            if (overlapping_escrows_) stop_overlapping_escrows();
            exclusive_scalar_retired_ = true;
        } catch (const std::system_error&) {
            release_unmoved_roots();
            if (overlapping_escrows_) stop_overlapping_escrows();
        } catch (...) {
            release_unmoved_roots();
            if (overlapping_escrows_) stop_overlapping_escrows();
            throw;
        }
        return std::nullopt;
    }

#endif

    const FrameStack& visible_suspended_frames([[maybe_unused]] std::uint64_t id, const Task& task) const {
#ifndef NEURA_WASM_RUNTIME
        if (overlapping_escrows_)
            for (const auto& slot : overlapping_escrows_->slots)
                if (slot.owns(id)) return slot.held;
#endif
        return task.continuation.suspended();
    }

    std::optional<Event> finish_reference_step(std::vector<std::int64_t>& scratch, bool deferred_inputs) {
        const auto& graph = image_.graphs[active_block_->graph];
        auto outputs = lanes(outputs_, graph.outputs.size());
#ifndef NEURA_WASM_RUNTIME
        if (scalar_pair_ || (queued_scalars_ && queued_scalars_->claim)) {
            if (auto* candidate = claimed_scalar_candidate()) {
                if (!deferred_inputs && candidate->used < candidate->job.evaluated) {
                    auto& block = candidate->job.blocks[candidate->job.execution_order[candidate->used]];
                    const bool matches = scalar_candidate_matches(*candidate, block, graph);
                    if (block.region_array) {
                        candidate->consumed = true;
                        auto& evidence = *limits_.scalar_pair_evidence;
                        if (matches && candidate->arena_region && candidate->arena_region->entering) {
                            // Graph is verified to have no outputs. Execute
                            // the normal region entry at its own step/tick.
                            auto event = finish_active_step();
                            if (!event) bind_entered_arena(*candidate, block);
                            return event;
                        }
                        try {
                            if (matches && apply_worker_region_array(*candidate, block)) {
                                ++evidence.blocks_committed;
                                if (++candidate->used == 1) ++evidence.commits;
                                else if (candidate->used == 2) ++evidence.multi_block_slices;
                                return std::nullopt;
                            }
                        } catch (const Fault& failure) {
                            ++evidence.worker_region_array_limits;
                            return trap(failure);
                        }
                        ++evidence.worker_region_arrays_declined;
                    } else if (block.copied_read) {
                        candidate->consumed = true;
                        auto& evidence = *limits_.scalar_pair_evidence;
                        if (matches && apply_private_array_read(*candidate, block)) {
                            ++evidence.blocks_committed;
                            if (++candidate->used == 1) ++evidence.commits;
                            else if (candidate->used == 2) ++evidence.multi_block_slices;
                            return std::nullopt;
                        }
                        if (block.copied_read->replacement) ++evidence.copied_private_writes_declined;
                        else ++evidence.copied_private_reads_declined;
                    } else if (matches) {
                        auto& evidence = *limits_.scalar_pair_evidence;
                        ++evidence.blocks_committed;
                        if (++candidate->used == 1) {
                            ++evidence.commits;
                            if (scalar_pair_ && ++scalar_pair_->commits == 2) ++evidence.both_committed_pairs;
                        } else if (candidate->used == 2) {
                            ++evidence.multi_block_slices;
                        }
                        candidate->consumed = candidate->used == candidate->job.evaluated;
                        if (block.failed) return fail_step(*block.failed);
                        if (apply_scalar_transition(block)) return std::nullopt;
                        for (std::size_t i = 0; i < graph.outputs.size(); ++i)
                            outputs[i] = block.wires[graph.outputs[i]];
                        return finish_active_step();
                    }
                }
                candidate->consumed = true;
            }
        }
#endif
        // Every graph wire is overwritten before it is read. Keep the scratch
        // at its largest size when alternating between different graphs.
        auto wires = lanes(scratch, std::size_t{graph.input_lanes} + graph.nodes.size());
        if (deferred_inputs) {
            write_inputs<true>(*active_block_, *active_plan_, frames_.back(), wires.first(graph.input_lanes));
        } else {
            std::ranges::copy(std::span(inputs_).first(graph.input_lanes), wires.begin());
        }
        if (const auto failed = evaluate_reference(active_block_->graph, wires)) return fail_step(*failed);
        for (std::size_t i = 0; i < graph.outputs.size(); ++i) {
            outputs[i] = wires[graph.outputs[i]];
        }
        return finish_active_step();
    }

    std::optional<Event> reference_step(std::vector<std::int64_t>& scratch) {
        GraphStep current;
        if (auto event = begin_step(current)) return event;
        time_as(TierTimes::Category::Tier0);
        const auto& graph = image_.graphs[current.graph];
        if (limits_.graph_device && !graph.nodes.empty()) {
            GraphJob job{current.graph, current.inputs, lanes(outputs_, current.output_count)};
            limits_.graph_device->evaluate(std::span{&job, 1});
            if (job.evaluated) return finish_active_step();
        }
        return finish_reference_step(scratch, false);
    }

    std::optional<Event> step(std::vector<std::int64_t>& scratch,
                              [[maybe_unused]] std::uint64_t allowance = std::numeric_limits<std::uint64_t>::max()) {
        if (tier_) return tier_step(scratch);
#ifndef NEURA_WASM_RUNTIME
        if (limits_.scheduler_execution != SchedulerExecution::Reference)
            return resident_scope_step(scratch, allowance);
        if (limits_.reference_pair_reservation) [[unlikely]] {
            if (run_reference_pair_reservation(allowance)) return std::nullopt;
        }
        if (limits_.scalar_pair_evidence && limits_.scalar_pair_evidence->exclusive_scalar_lease) {
            try {
                if (!started_) start();
                if (scheduler_ && scheduler_->deciding) {
                    if (auto event = decide()) return event;
                }
            } catch (const Fault& failure) {
                return trap(failure);
            }
            bool progressed = false;
            const auto& evidence = *limits_.scalar_pair_evidence;
            const auto event = evidence.overlapping_scalar_escrows
                ? run_overlapping_escrows(scratch, allowance, progressed)
                : evidence.dual_scalar_escrow
                    ? run_dual_scalar_escrow(scratch, allowance, progressed)
                    : run_exclusive_scalar_lease(scratch, allowance, progressed);
            if (event) return event;
            if (progressed) return std::nullopt;
            if (overlapping_escrows_ && overlapping_escrows_->reserved != 0 &&
                limits_.max_steps - steps_ <= overlapping_escrows_->reserved) {
                ++limits_.scalar_pair_evidence->overlap_budget_revocations;
                stop_overlapping_escrows();
            }
            if (overlapping_escrows_ && overlapping_escrows_->independent_mark) {
                const auto start = steps_;
                auto event = reference_step(scratch);
                if (overlapping_escrows_ && steps_ != start) {
                    ++limits_.scalar_pair_evidence->independent_turns;
                    auto& state = *overlapping_escrows_;
                    if (state.pool_held && (!evidence.verify_resident_root_safepoint || state.resident_cut ||
                                           ++state.graph_hold_steps == max_resident_graph_hold_steps))
                        release_overlapping_graph_checkpoint(state);
                    overlapping_escrows_->independent_mark = false;
                }
                return event;
            }
        }
#endif
        return reference_step(scratch);
    }

#include "tier1_steps.inc"
#include "tier2_steps.inc"
#ifndef NEURA_WASM_RUNTIME
#include "tier3_steps.inc"
#endif
#include "tier_shadow.inc"

    std::optional<Event> commit_step(const nvr::Block& block, const BlockPlan& plan) {
        const auto selected = select(block, plan);
        if (resident_fifo_authority_) resident_fifo_authority_->commit(
            (std::uint64_t(block.exits[selected].kind) << 32) | selected,
            std::span(outputs_).first(image_.graphs[block.graph].outputs.size()));
        return commit_exit(block.exits[selected]);
    }

    std::optional<Event> return_from_frame(std::span<const std::uint64_t> arguments) {
        const auto frame = frames_.back();
        const auto result = arguments.empty() ? 0 : arguments.front();
        const auto function = frame.function;
        const auto return_slot = frame.return_slot;
        const auto return_block = frame.return_block;
        const auto boundary = frame.boundary;
        if (scheduler_) {
            const auto& scopes = current_task().scopes;
            if (!scopes.empty() && scopes.back().frame_depth == frames_.size()) {
                fault(TrapKind::InvalidTaskOperation, "return leaves an open scope");
            }
            if (resident_fifo_authority_ && frames_.size() == 1 && !scheduler_->current)
                resident_fifo_authority_->terminal({0, scheduler_->ticks, steps_, function, frame.block},
                                                   false, 0, result, {});
#ifndef NEURA_WASM_RUNTIME
            if (resident_spawn_authority_ && frames_.size() == 1 && scheduler_->current)
                prepare_resident_return(arguments, function);
#endif
            remove_live_cells(frame_cells(frame.function));
        }
        // The regions the frame entered and did not release (NVR 1.7).
        if (!frames_.regions.empty()) release_regions_from(frames_, frames_.size());
        // A hook function closes the event it opened before it returns.
        if (!frames_.hooks.empty() && frames_.hooks.back().depth >= frames_.size())
            fault(TrapKind::InvalidHook, "a frame returns with a class hook event open");
        frames_.pop_back();
        if (scheduler_ && frames_.empty() && scheduler_->current != 0) {
            if (resident_spawn_authority_) {
                try {
                    finish_task(result);
                    if (resident_spawn_wake_queue_) std::terminate();
                    resident_spawn_authority_->publish_return();
                } catch (...) {
                    resident_spawn_authority_->abandon();
                    throw;
                }
            } else finish_task(result);
            return std::nullopt;
        }
        if (frames_.empty() || boundary) {
            if (scheduler_ && frames_.empty()) {
                auto& root = current_task();
#ifndef NEURA_WASM_RUNTIME
                if (resident_scope_) resident_scope_->complete(0);
#endif
                root.result_type = image_.functions[function].result_type;
                root.result = result;
                root.state = TaskState::Finished;
            }
            Event event;
            event.kind = Event::Kind::Completed;
            event.status = static_cast<std::int32_t>(static_cast<std::uint32_t>(result & mask(32)));
            event.result = result;
            return event;
        }
        auto caller = frames_.back();
        if (return_slot != nvr::absent) {
            // A multi-word callee (NVR 1.7) writes its words to the
            // consecutive slots from the result slot; the loader checked
            // that they fit and take each word's type. The frame header
            // is unchanged: the count is the number of return values.
            for (std::size_t word = 0; word < std::max<std::size_t>(arguments.size(), 1); ++word) {
                caller.slots[return_slot + word] = word < arguments.size() ? arguments[word] : 0;
                caller.initialized[return_slot + word] = 1;
            }
        }
        caller.block = return_block;
        return std::nullopt;
    }

    // Takes `exit` of the active block. Lanes values come from the graph's
    // output lanes, or from tier 1's values while a tier step commits.
    std::optional<Event> commit_exit(const nvr::Exit& exit) {
#ifndef NEURA_WASM_RUNTIME
        if (future_heap_read_ &&
            exit.kind != nvr::ExitKind::Continue &&
            !(exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::ReadElement &&
              scheduler_->current == future_heap_read_->task)) [[unlikely]]
            discard_future_heap_read();
#endif
        auto frame = frames_.back();

        // Resolve every value against the pre-transition state, then commit.
        // The buffers are reused: nothing a step does starts another step
        // of this state before the step ends, and block_plan has reserved
        // room for the block's widest exit.
        auto& assignments = assignment_scratch_;
        assignments.clear();
        for (const auto& assignment : exit.assignments) {
            assignments.emplace_back(assignment.slot, read(assignment.value, frame));
        }
        auto& arguments = argument_scratch_;
        arguments.clear();
        for (const auto& argument : exit.arguments) {
            arguments.push_back(read(argument, frame));
        }
        if (exit.kind == nvr::ExitKind::Scheduler) {
            if (!scheduler_) fault(TrapKind::InvalidTaskOperation, "a parallel item cannot use tasks");
            check_scheduler_exit(exit, arguments, assignments);
        }
        bool close_commit = false;
#ifndef NEURA_WASM_RUNTIME
        if (resident_spawn_authority_ && resident_spawn_authority_->close_cohort() && exit.kind == nvr::ExitKind::Scheduler) {
            try { close_commit = prepare_resident_close_exit(exit, arguments); }
            catch (...) { resident_spawn_authority_->abandon(); throw; }
        }
#endif
        for (const auto& [slot, value] : assignments) {
            frame.slots[slot] = value;
            frame.initialized[slot] = 1;
        }

        switch (exit.kind) {
        case nvr::ExitKind::Continue:
            frame.block = exit.resume;
            if (exit.poll && scheduler_) poll();
            return std::nullopt;
        case nvr::ExitKind::Call: {
#ifndef NEURA_WASM_RUNTIME
            const bool second_helper = resident_helper_mode() && resident_scope_ && scheduler_ &&
                scheduler_->current && scheduler_->polls == 1 && !scheduler_->runnable.empty() &&
                exit.poll && scalar_helper(image_.functions[exit.target]);
            std::optional<ParallelWorkers::Claim> caller_owner;
            std::uint64_t task = 0, tick = 0;
            std::size_t depth = 0;
            if (second_helper) {
                task = scheduler_->current;
                tick = scheduler_->ticks;
                depth = frames_.size();
                caller_owner = resident_scope_->live(task);
            }
#endif
            push_frame(exit.target, arguments, exit.result_slot, exit.resume);
            if (exit.poll && scheduler_) poll();
#ifndef NEURA_WASM_RUNTIME
            if (second_helper) {
                const auto& parked = current_task().continuation.suspended();
                if (!scheduler_->deciding || !frames_.empty() || resident_scope_->current ||
                    scheduler_->ticks != tick || scheduler_->current != task || scheduler_->runnable.empty() ||
                    scheduler_->runnable.back() != task || resident_scope_->find(task).previous != caller_owner ||
                    parked.size() != depth + 1 || parked.header(depth).function != exit.target ||
                    parked.header(depth).block != 0)
                    fault(TrapKind::InvalidTaskOperation, "resident helper: exhausted Call failed to park its callee");
                ++resident_scope_->stats.helper_second_poll_refusals;
            }
#endif
            return std::nullopt;
        }
        case nvr::ExitKind::Return:
            return return_from_frame(arguments);
        case nvr::ExitKind::State: {
#ifndef NEURA_WASM_RUNTIME
            if (resident_scope_ && exit.operation == nvr::StateOp::WriteGlobal &&
                (scheduler_->current || scheduler_->next_id != 1 || frames_.size() != 1))
                fault(TrapKind::InvalidTaskOperation, "resident scope authority: global write beyond root initialization");
#endif
            const auto result = state(exit, arguments);
            if (exit.result_slot != nvr::absent) {
                frame.slots[exit.result_slot] = result;
                frame.initialized[exit.result_slot] = 1;
            }
            frame.block = exit.resume;
            return std::nullopt;
        }
        case nvr::ExitKind::Host: {
            reject_gc_journal_epoch();
            const auto& import = image_.imports[exit.target];
            if (scheduler_ && host_mode(exit.target) != 0 && pending_request_count() >= limits_.max_pending_requests) {
                fault(TrapKind::RequestLimit, "issuing another overlapping host request");
            }
            Event event;
            event.kind = Event::Kind::HostRequest;
            auto* const observable = limits_.observable_stream && !limits_.observable_stream->allows_async_checkpoint()
                ? limits_.observable_stream : nullptr;
            event.request.sequence = observable ? sequence_ : sequence_++;
            event.request.import = exit.target;
            auto remaining = limits_.max_heap_cells;
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                event.request.arguments.push_back(value_to_host(arguments[i], import.parameter_types[i], remaining, 0));
            }
            const Pending pending{exit.target, exit.result_slot, exit.resume, exit.error_slot, exit.error_resume};
            const auto mode = host_mode(exit.target);
            if (scheduler_) {
                event.task = scheduler_->current;
                event.tick = scheduler_->ticks;
            }
            if (observable) {
                // This exact copied request comes from the ordinary Host exit.
                // Reserve both records before accessing the capture service;
                // on replay obtain only the checked virtual response. The
                // normal pending/complete path still converts it into the VM.
                const auto value = observable->prepare_clock(event.request, event.task, event.tick);
                ++sequence_;
                pending_ = pending;
                complete(HostCompletion::ok({value, {}, {}}));
                if (finished_) return finished_;
                observable->published();
                return std::nullopt;
            }
            emit(TaskEvent::Kind::HostRequest, event.task, event.request.sequence, [&] { return import.name; });
            if (scheduler_ && mode != 0) {
                // The service overlaps: this task parks and others run. The
                // driver supplies the response through deliver().
                auto& task = current_task();
                task.pending = pending;
                task.started_wait = false;
                task.waiting_for = event.request.sequence;
                task.cancellable = mode == 2;
                task.cancel_sent = task.cancellable && cancelled(task.context);
                task.waiting_for = event.request.sequence;
                scheduler_->requests.emplace(event.request.sequence, scheduler_->current);
                scheduler_->peak_requests = std::max(scheduler_->peak_requests, pending_request_count());
                if (task.cancel_sent) scheduler_->cancellations.push_back(event.request.sequence);
                park(TaskState::HostWait);
#ifndef NEURA_WASM_RUNTIME
                if (persistent_host_frames_) [[unlikely]] park_persistent_host(event.task, event.request.sequence, task);
#endif
                event.overlapping = true;
                return event;
            }
            pending_ = pending;
            return event;
        }
        case nvr::ExitKind::Trap:
            if (exit.reason == static_cast<std::uint32_t>(nvr::TrapReason::StaleCollectionView))
                fault(TrapKind::IndexOutOfBounds, "stale ListPointer view");
            if (exit.reason == static_cast<std::uint32_t>(nvr::TrapReason::NilReference)) fault(TrapKind::NilReference);
            fault(TrapKind::Program, {}, exit.reason);
        case nvr::ExitKind::MessageTrap:
            fault(TrapKind::Program, std::string(heap_.text(typed_entry(arguments.front(), exit.arguments.front().type))),
                  static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure));
        case nvr::ExitKind::Scheduler:
            if (exit.scheduler == nvr::SchedulerOp::RequestStart) return start_request(exit, arguments);
            if (close_commit) {
                try {
                    scheduler_exit(exit, arguments);
                    if (resident_close_park_) std::terminate();
                    if (resident_close_ready_) {
                        scheduler_->runnable.swap(*resident_close_ready_);
                        resident_close_ready_.reset();
                    }
                    resident_spawn_authority_->publish_channel();
                } catch (...) {
                    resident_spawn_authority_->abandon();
                    throw;
                }
            } else scheduler_exit(exit, arguments);
            return std::nullopt;
        }
        return std::nullopt;
    }

    // request-start (NVR 1.14): issues the import's request as a host exit
    // does, but the task does not park. Its handle, the sequence number plus
    // 1, is in the result slot when the run resumes. The driver begins a
    // service that overlaps and delivers its answer later; one that does not
    // is answered at once through complete(), which fills the record. The
    // limits were checked before anything changed (check_scheduler_exit).
    Event start_request(const nvr::Exit& exit, const std::vector<std::uint64_t>& arguments) {
        if (!frames_.hooks.empty()) fault(TrapKind::InvalidHook, "a scheduler operation with a class hook event open");
        const auto& import = image_.imports[exit.target];
        Event event;
        event.kind = Event::Kind::HostRequest;
        event.started = true;
        event.request.sequence = sequence_++;
        event.request.import = exit.target;
        auto remaining = limits_.max_heap_cells;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            event.request.arguments.push_back(value_to_host(arguments[i], import.parameter_types[i], remaining, 0));
        }
        event.task = scheduler_->current;
        event.tick = scheduler_->ticks;
        emit(TaskEvent::Kind::HostRequest, event.task, event.request.sequence, [&] { return import.name; });
        const auto sequence = event.request.sequence;
        const auto mode = host_mode(exit.target);
        auto& record = scheduler_->started[sequence];
        record.task = scheduler_->current;
        record.import = exit.target;
        record.cancellable = mode == 2;
        record.cancel_sent = record.cancellable && cancelled(current_task().context);
        add_live_cells(started_request_cells);
        auto frame = frames_.back();
        write_result(frame, exit.result_slot, sequence + 1);
        frame.block = exit.resume;
        if (mode != 0) {
            scheduler_->requests.emplace(sequence, scheduler_->current);
            scheduler_->peak_requests = std::max(scheduler_->peak_requests, pending_request_count());
            if (record.cancel_sent) scheduler_->cancellations.push_back(sequence);
            event.overlapping = true;
            return event;
        }
        pending_ = Pending{exit.target, nvr::absent, exit.resume, nvr::absent, exit.resume};
        pending_started_ = true;
        return event;
    }

    void consume_host_cells(std::size_t cells, std::uint64_t& remaining) {
        if (cells > remaining) fault(TrapKind::HeapLimit, "host value exceeds the copy budget");
        remaining -= cells;
    }

    bool byte_element(std::uint32_t type_index) const {
        const auto& element = type(type_index);
        return element.kind == nvr::TypeKind::Unsigned && element.width == 8;
    }

    HostValue value_to_host(std::uint64_t bits, std::uint32_t type_index, std::uint64_t& remaining, unsigned depth) {
        if (depth > 128) fault(TrapKind::ReferenceType, "host value nesting exceeds 128");
        HostValue value;
        const auto& t = type(type_index);
        switch (t.kind) {
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes: {
            const auto bytes = heap_.text(typed_entry(bits, type_index));
            consume_host_cells(bytes.size(), remaining);
            value.bytes = bytes;
            break;
        }
        case nvr::TypeKind::Object: {
            const auto item = typed_entry(bits, type_index);
            const auto& fields = image_.layouts[t.reference].fields;
            consume_host_cells(fields.size(), remaining);
            value.elements.reserve(fields.size());
            for (std::uint32_t i = 0; i < fields.size(); ++i) {
                if (!heap_.initialized(item, i)) fault(TrapKind::UninitializedField, "host tuple field " + std::to_string(i));
                value.elements.push_back(value_to_host(heap_.field(item, i), fields[i], remaining, depth + 1));
            }
            break;
        }
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const auto item = typed_entry(bits, type_index);
            const auto count = heap_.length(item);
            consume_host_cells(count, remaining);
            if (byte_element(t.reference)) {
                value.bytes.resize(count);
                heap_.copy_out(item, value.bytes.data(), ElementWidth::W1);
            } else {
                value.elements.reserve(count);
                for (std::size_t i = 0; i < count; ++i) {
                    value.elements.push_back(value_to_host(heap_.element(item, i), t.reference, remaining, depth + 1));
                }
            }
            break;
        }
        default:
            value.bits = bits;
            break;
        }
        return value;
    }

    // What a host value holds besides the empty value: "a number", "text"
    // (bytes) or "a list" (elements), the first that is present; empty for
    // the empty value (a trace writes it as `0`), which every type but a
    // tuple accepts.
    static std::string host_value_holds(const HostValue& value) {
        if (value.bits != 0) return "a number";
        if (!value.bytes.empty()) return "text";
        if (!value.elements.empty()) return "a list";
        return {};
    }

    // The name of a host value's type in a completion's message.
    std::string host_type_name(std::uint32_t type_index) const {
        const auto& t = type(type_index);
        switch (t.kind) {
        case nvr::TypeKind::Void: return "void";
        case nvr::TypeKind::Bool: return "bool";
        case nvr::TypeKind::Unsigned: return "uint" + std::to_string(t.width);
        case nvr::TypeKind::Signed: return "int" + std::to_string(t.width);
        case nvr::TypeKind::Float: return "float" + std::to_string(t.width);
        case nvr::TypeKind::BFloat: return "bfloat16";
        case nvr::TypeKind::Text: return "text";
        case nvr::TypeKind::Bytes: return "bytes";
        case nvr::TypeKind::Object: return "a tuple";
        case nvr::TypeKind::Array: return host_type_name(t.reference) + "[]";
        case nvr::TypeKind::List: return "List<" + host_type_name(t.reference) + ">";
        default: return "type " + std::to_string(type_index);
        }
    }

    // Converts a host value to a value of the image's type `type_index`. The
    // value must use exactly the representation of its type (NVM.md, Host
    // services): bits for a Boolean or a number, bytes for text and a byte
    // list, elements for a tuple and any other list or array. The empty
    // value is valid for every type but a tuple, which holds one element per
    // field.
    std::uint64_t host_to_value(const HostValue& value, std::uint32_t type_index,
                                std::vector<std::uint64_t>& temporary_roots, std::uint64_t& remaining,
                                unsigned depth) {
        if (depth > 128) fault(TrapKind::InvalidCompletion, "host value nesting exceeds 128");
        const auto& t = type(type_index);
        // Refuses the parts of the value that the type does not use.
        const auto refuse = [&](bool bits, bool bytes, bool elements) {
            const char* held = bits && value.bits != 0             ? "a number"
                               : bytes && !value.bytes.empty()       ? "text"
                               : elements && !value.elements.empty() ? "a list"
                                                                     : nullptr;
            if (held)
                fault(TrapKind::InvalidCompletion, "host completion for " + host_type_name(type_index) + " holds " + held);
        };
        switch (t.kind) {
        case nvr::TypeKind::Bool:
        case nvr::TypeKind::Unsigned:
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Float:
        case nvr::TypeKind::BFloat:
            refuse(false, true, true);
            break;
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes:
            refuse(true, false, true);
            break;
        case nvr::TypeKind::Object:
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List:
            // The collection checks below refuse bytes where elements belong
            // and elements where bytes belong.
            refuse(true, false, false);
            break;
        default:
            break;
        }
        switch (t.kind) {
        case nvr::TypeKind::Bool:
            if (value.bits > 1) {
                fault(TrapKind::InvalidCompletion, "Boolean completion is not zero or one");
            }
            return value.bits;
        case nvr::TypeKind::Unsigned:
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Float:
        case nvr::TypeKind::BFloat:
            if ((value.bits & ~mask(t.width)) != 0) {
                fault(TrapKind::InvalidCompletion, "numeric completion exceeds its width");
            }
            return value.bits;
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes: {
            if (t.kind == nvr::TypeKind::Text && !nvr::valid_utf8(value.bytes)) {
                fault(TrapKind::InvalidCompletion, "text completion is not valid UTF-8");
            }
            consume_host_cells(value.bytes.size(), remaining);
            return allocate_text(t.kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes, type_index,
                                 value.bytes, temporary_roots);
        }
        case nvr::TypeKind::Object:
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List: {
            const bool tuple = t.kind == nvr::TypeKind::Object;
            const bool bytes = !tuple && byte_element(t.reference);
            const auto count = bytes ? value.bytes.size() : value.elements.size();
            consume_host_cells(count, remaining);
            if (tuple && image_.layouts[t.reference].fields.size() != count)
                fault(TrapKind::InvalidCompletion, "host tuple completion has the wrong number of elements");
            if ((bytes && !value.elements.empty()) || (!bytes && !value.bytes.empty()))
                fault(TrapKind::InvalidCompletion, "host completion uses the wrong collection representation");
            auto item = tuple ? Heap::Builder::object(t.reference, count)
                              : Heap::Builder::collection(t.kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List,
                                                          type_index, collection_width(type_index));
            if (!tuple) item.reserve(count);
            const auto root_start = temporary_roots.size();
            for (std::size_t i = 0; i < count; ++i) {
                if (bytes) {
                    item.push(static_cast<unsigned char>(value.bytes[i]));
                    continue;
                }
                const auto element_type = tuple ? image_.layouts[t.reference].fields[i] : t.reference;
                const auto cell = host_to_value(value.elements[i], element_type, temporary_roots, remaining, depth + 1);
                if (tuple) item.set_field(static_cast<std::uint32_t>(i), cell);
                else item.push(cell);
                if (nvr::is_reference(type(element_type).kind)) temporary_roots.push_back(cell);
            }
            const auto result = allocate(std::move(item), temporary_roots);
            temporary_roots.resize(root_start);
            return result;
        }
        default:
            fault(TrapKind::InvalidCompletion, "host results cannot have this type");
        }
    }

    std::size_t length(Heap::Ref item) const {
        return heap_.length(item);
    }

    std::size_t checked_index(Heap::Ref item, std::uint64_t index) {
        if (index >= length(item)) {
            fault(TrapKind::IndexOutOfBounds, "index " + std::to_string(index) + " for length " +
                                                  std::to_string(length(item)));
        }
        return static_cast<std::size_t>(index);
    }

    // The element index checked against a collection of aggregates, whose
    // length is its words divided by the components per element.
    std::size_t checked_aggregate_index(Heap::Ref item, std::uint64_t index, std::size_t width) {
        const auto elements = length(item) / width;
        if (index >= elements) {
            fault(TrapKind::IndexOutOfBounds, "index " + std::to_string(index) + " for length " +
                                                  std::to_string(elements));
        }
        return static_cast<std::size_t>(index);
    }

    // The references among the components of one element, which a collection
    // started by the allocation must keep alive.
    std::vector<std::uint64_t> component_roots(const std::vector<std::uint32_t>& fields,
                                               std::span<const std::uint64_t> words) const {
        std::vector<std::uint64_t> roots;
        for (std::size_t i = 0; i < fields.size() && i < words.size(); ++i) {
            if (nvr::is_reference(type(fields[i]).kind) && words[i] != 0) roots.push_back(words[i]);
        }
        return roots;
    }

    void append_element(Heap::Ref item, std::uint64_t handle, std::uint32_t list_type,
                        std::span<const std::uint64_t> words) {
        const auto* fields = components_of(list_type);
        const auto cells = words.size();
        const auto store = [&] {
            if (fields) heap_.append_words(item, words);
            else heap_.append(item, words.front());
        };
        if (heap_.in_region(item)) {
            ensure_stack_cells(cells, "growth by ");
            store();
            record_stack_cells(cells);
            return;
        }
        if (cells <= next_collection_ - std::min(live_cells_, next_collection_)) {
            store();
            add_live_cells(cells);
            return;
        }
        if (fields) {
            auto roots = component_roots(*fields, words);
            roots.push_back(handle);
            ensure_heap_cells(cells, "growth by ", roots);
        } else {
            const auto element_type = type(heap_.type(item)).reference;
            const std::array roots{handle, nvr::is_reference(type(element_type).kind) ? words.front() : std::uint64_t{0}};
            ensure_heap_cells(1, "growth by ", roots);
        }
        store();
        add_live_cells(cells);
    }

    std::uint64_t append_run(const nvr::Exit& exit, std::span<const std::uint64_t> args) {
        const auto list_type = exit.arguments[0].type;
        const auto item = typed_entry(args[0], list_type);
        const auto kind = static_cast<nvr::AppendRunKind>(exit.immediate);
        const bool copy = kind != nvr::AppendRunKind::Repeat;
        const auto words = copy ? args.subspan(3, 1) : args.subspan(3);
        const auto single = [&] {
            append_element(item, args[0], list_type, words);
            return args[1];
        };
#ifdef NEURA_WASM_RUNTIME
        // Leave every iteration visible to the browser's cooperative slices.
        return single();
#else
        const auto index = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[1]));
        const auto end = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[2]));
        if (index < 0 || index >= end || scheduler_ || fleet_heap_ || limits_.block_observer || heap_.in_region(item)) {
            return single();
        }

        // The append block is already charged. Each additional iteration
        // includes the increment and test, then its reads and appends.
        std::uint64_t iteration_steps = copy ? 4 : 3;
        if (kind == nvr::AppendRunKind::TextFieldRange) iteration_steps = 5;
        if (kind == nvr::AppendRunKind::TextQuadRange) iteration_steps = 10;
        const std::uint64_t group = kind == nvr::AppendRunKind::TextQuadRange ? 4 : 1;
        const auto start = static_cast<std::uint64_t>(index) + group - 1;
        if (start >= static_cast<std::uint64_t>(end)) return single();
        const auto remaining_steps = std::min(frames_.remaining_steps(),
                                              limits_.max_steps - std::min(steps_, limits_.max_steps));
        const auto threshold = std::min(next_collection_, limits_.max_heap_cells);
        const auto heap_room = threshold - std::min(live_cells_, threshold);
        const auto storage_limit = Heap::max_elements();
        const auto storage_room = storage_limit - std::min(length(item), storage_limit);
        auto count = std::min({static_cast<std::uint64_t>(end) - start, remaining_steps / iteration_steps * group + 1,
                               heap_room / words.size(), static_cast<std::uint64_t>(storage_room / words.size())});
        if (count <= group) return single();

        Heap::Ref source;
        if (copy) {
            source = heap_.find(args[4]);
            if (!source || heap_.type(source) != exit.arguments[4].type || !heap_.bytes_are_packed(item) ||
                (kind == nvr::AppendRunKind::ByteRange && !heap_.bytes_are_packed(source)) ||
                words.front() > 255) return single();
            const auto source_length = static_cast<std::uint64_t>(length(source));
            count = std::min(count, source_length - std::min(source_length, start));
            if (count <= group) return single();
        }
        const auto iterations = (count - 1) / group;
        count = iterations * group + 1;
        if (copy) {
            heap_.append_byte_run(item, source, static_cast<std::size_t>(start), static_cast<std::uint8_t>(words.front()),
                                  static_cast<std::size_t>(count));
        } else {
            heap_.append_repeated(item, words, static_cast<std::size_t>(count));
        }
        add_live_cells(count * words.size());
        const auto cost = iterations * iteration_steps;
        charge_auxiliary_steps(cost);
        tier_steps_.list_run += cost;
        return static_cast<std::uint64_t>(index) + count - 1;
#endif
    }

    std::uint64_t state(const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        const auto& types = exit.arguments;
        switch (exit.operation) {
        case nvr::StateOp::ReadComponent:
        case nvr::StateOp::WriteComponent: {
            const auto item = typed_entry(args[0], types[0].type);
            const auto& components = *components_of(types[0].type);
            const auto width = components.size();
            const auto word = checked_aggregate_index(item, args[1], width) * width + exit.immediate;
            if (exit.operation == nvr::StateOp::ReadComponent) return heap_.element(item, word);
            for (std::size_t i = 2; i < args.size(); ++i) {
                const auto at = static_cast<std::uint32_t>(word + i - 2);
                if (gc_journal_active() && nvr::is_reference(type(components[exit.immediate + i - 2]).kind))
                    journal_old_handle(heap_.element(item, at));
                if (heap_log_) heap_log_->push_back({false, false, args[0], at, heap_.element(item, at), 0, args[i]});
                heap_.set_element(item, at, args[i]);
            }
            return 0;
        }
        case nvr::StateOp::ClassHash:
        case nvr::StateOp::ClassText: {
            const auto identity = heap_.ensure_identity(typed_entry(args[0], types[0].type));
            if (exit.operation == nvr::StateOp::ClassHash)
                return static_cast<std::uint32_t>(identity) * std::uint32_t{2654435761U};
            auto text = Heap::Builder::text(EntryKind::Text, types[1].type);
            text.append(heap_.text(typed_entry(args[1], types[1].type)));
            text.append("#");
            text.append(std::to_string(identity));
            return allocate(std::move(text));
        }
        case nvr::StateOp::ClassIs:
        case nvr::StateOp::ClassCast: {
            const bool test = exit.operation == nvr::StateOp::ClassIs;
            if (args[0] == 0) {
                if (args.size() == 2 && args[1] != 0 &&
                    (args[1] > image_.layouts.size() || !types_.derives(args[1] - 1, exit.immediate)))
                    fault(TrapKind::InvalidCast, {});
                return 0;
            }
            const bool matches = types_.derives(heap_.type(typed_entry(args[0], types[0].type)), exit.immediate);
            if (test) return matches;
            if (!matches) fault(TrapKind::InvalidCast, {});
            return args[0];
        }
        case nvr::StateOp::AllocateObject: {
#ifndef NEURA_WASM_RUNTIME
            const auto resident_heap = require_resident_heap("object allocation");
#endif
            // No field is initialized, so a collection here marks nothing
            // through the new object.
            const auto fields = image_.layouts[exit.immediate].fields.size();
            if (heap_.last_handle() >= limits_.max_handles) {
                fault(TrapKind::HandleLimit);
            }
            const auto cells = Heap::object_cells(fields);
            ensure_heap_cells(cells, "allocation of ");
            return insert_allocation(heap_.create_object(exit.immediate, fields), cells);
        }
        case nvr::StateOp::RetainCellStorage: {
            const auto item = typed_entry(args[0], types[0].type);
            if (heap_.in_region(item))
                fault(TrapKind::InvalidRegion, "cannot retain cell storage owned by a region");
            if (scheduler_object(args[0]))
                fault(TrapKind::InvalidTaskOperation, "cannot retain a scheduler object's storage");
            if (const auto handle = heap_.retained_storage(args[0])) return handle;
            if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
            return heap_.retain_storage(args[0], item);
        }
        case nvr::StateOp::RegisterSoftCell: {
            const auto item = typed_entry(args[0], types[0].type);
            const auto& fields = image_.layouts[heap_.type(item)].fields;
            // The loader refuses an operand whose layout is not of this shape;
            // an object of a derived layout, with more fields, still reaches
            // here and is refused, as is any cell the loader did not see.
            if (heap_.kind(item) != EntryKind::Object || fields.size() != 3 ||
                type(fields[0]).kind != nvr::TypeKind::Object || type(fields[1]).kind != nvr::TypeKind::Bool ||
                type(fields[2]).kind != nvr::TypeKind::Bool)
                fault(TrapKind::InvalidHandle, "a soft cell is an object of a reference and two bool fields");
            if (heap_.in_region(item))
                fault(TrapKind::InvalidRegion, "cannot register a soft cell owned by a region");
            soft_cells_.push_back(args[0]);
            return args[0];
        }
        case nvr::StateOp::RetainObjectStorage: {
            const auto item = typed_entry(args[0], types[0].type);
            if (heap_.kind(item) != EntryKind::Object)
                fault(TrapKind::InvalidHandle, "object storage retention needs an object");
            if (heap_.in_region(item))
                fault(TrapKind::InvalidRegion, "cannot retain object storage owned by a region");
            if (scheduler_object(args[0]))
                fault(TrapKind::InvalidTaskOperation, "cannot retain a scheduler object's storage");
            if (const auto handle = heap_.retained_storage(args[0])) return handle;
            if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
            return heap_.retain_storage(args[0], item);
        }
        case nvr::StateOp::ReadTag:
            return heap_.type(state_receiver(exit, args[0]));
        case nvr::StateOp::ReadField: {
            const auto item = state_receiver(exit, args[0]);
            if (!heap_.initialized(item, exit.immediate)) {
                if (args.size() == 2) return args[1];
                fault(TrapKind::UninitializedField, "field " + std::to_string(exit.immediate));
            }
            return heap_.field(item, exit.immediate);
        }
        case nvr::StateOp::WriteField: {
            const auto item = state_receiver(exit, args[0]);
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto at = exit.immediate + static_cast<std::uint32_t>(i - 1);
                if (gc_journal_active() && heap_.initialized(item, at) &&
                    nvr::is_reference(type(image_.layouts[heap_.type(item)].fields[at]).kind))
                    journal_old_handle(heap_.field(item, at));
                if (heap_log_) heap_log_->push_back({false, true, args[0], at, heap_.field(item, at),
                                                     heap_.initialized(item, at), args[i]});
                heap_.set_field(item, at, args[i]);
            }
#ifndef NEURA_WASM_RUNTIME
            if (concurrent_object_probe_ && concurrent_object_probe_->active()) [[unlikely]] {
                const auto& fields = image_.layouts[heap_.type(item)].fields;
                const auto changed = std::span(fields).subspan(exit.immediate, args.size() - 1);
                if (std::ranges::any_of(changed, [&](auto slot) { return nvr::is_reference(type(slot).kind); }))
                    update_concurrent_object_card(args[0], false, true);
            }
#endif
            return 0;
        }
        case nvr::StateOp::HookEnter: {
            auto& events = frames_.hooks;
            const HookEvent event{exit.immediate, static_cast<std::uint32_t>(args[0]), args[1], frames_.size()};
            for (const auto& open : events) {
                if (open.kind == event.kind && open.policy == event.policy && open.handle == event.handle)
                    fault(TrapKind::HookRecursion, std::string(event.kind == 0 ? "get" : "set") + " of " +
                                                       (args.size() == 3 ? std::string(heap_.text(typed_entry(args[2], types[2].type))) :
                                                                           policy_name(event.policy)));
            }
            if (events.size() >= nvr::max_hook_events)
                fault(TrapKind::HookLimit, std::to_string(nvr::max_hook_events) + " events are open");
            events.push_back(event);
            return 0;
        }
        case nvr::StateOp::ConcatText: {
            // A string chain (docs/design/Expressions030.md): the total is
            // checked first, then one block of the final length is reserved
            // with the operands as roots, and only after any collection that
            // causes are the operands' bytes read and copied into place.
            std::uint64_t total = 0;
            for (std::size_t i = 0; i < args.size(); ++i) {
                total += heap_.length(typed_entry(args[i], types[i].type));
                if (total > max_text_bytes) fault(TrapKind::InvalidText, "text exceeds the int32 byte length limit");
            }
            if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
            const auto cells = Heap::text_cells(static_cast<std::size_t>(total));
            ensure_heap_cells(cells, "allocation of ", args);
            std::array<std::string_view, 8> local;
            std::vector<std::string_view> extended;
            std::span<std::string_view> parts;
            if (args.size() <= local.size()) {
                parts = std::span(local).first(args.size());
            } else {
                extended.resize(args.size());
                parts = extended;
            }
            for (std::size_t i = 0; i < args.size(); ++i)
                parts[i] = heap_.text(typed_entry(args[i], types[i].type));
            const auto result_type = image_.functions[frames_.back().function].frame_types[exit.result_slot];
            return insert_allocation(heap_.create_text_parts(result_type, static_cast<std::size_t>(total), parts), cells);
        }
        case nvr::StateOp::HookLeave: {
            auto& events = frames_.hooks;
            if (events.empty() || events.back().depth != frames_.size())
                fault(TrapKind::InvalidHook, "no event of this frame is open");
            events.pop_back();
            return 0;
        }
        case nvr::StateOp::EnterRegion: {
            if (region_serial_ == nvr::static_region_token - 1)
                fault(TrapKind::InvalidRegion, "region token limit exceeded");
            const auto token = ++region_serial_;
            frames_.regions.push_back({token, frames_.size(), {}});
            return token;
        }
        case nvr::StateOp::ReleaseRegion: {
            const auto index = region_index(args[0]);
            if (frames_.regions[index].depth != frames_.size()) {
                fault(TrapKind::InvalidRegion, "region " + std::to_string(args[0]) +
                                                   " is released by the frame that entered it");
            }
            // Regions entered after it, in the same frame, end with it.
            while (frames_.regions.size() > index) release_region(frames_, frames_.regions.size() - 1);
            return 0;
        }
        case nvr::StateOp::RegionObject: {
            auto& handles = region_handles(args[0]);
            if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
            const auto fields = image_.layouts[exit.immediate].fields.size();
            const auto cells = Heap::object_cells(fields);
            ensure_stack_cells(cells, "region allocation of ");
            const auto handle = heap_.create_object(exit.immediate, fields);
            adopt(handles, handle);
            record_stack_cells(cells);
            return handle;
        }
        case nvr::StateOp::RegionCollection: {
            const auto kind = type(exit.immediate).kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto width = collection_width(exit.immediate);
            const auto words = args.size() - 1;
            return materialize_region_collection(args[0], words, [&] {
                auto item = Heap::Builder::collection(kind, exit.immediate, width);
                item.reserve(words);
                for (std::size_t i = 1; i < args.size(); ++i) item.push(args[i]);
                return heap_.create(std::move(item));
            });
        }
        case nvr::StateOp::RegionRepeat: {
            auto& handles = region_handles(args[0]);
            if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
            const auto kind = type(exit.immediate).kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto width = collection_width(exit.immediate);
            const auto* fields = components_of(exit.immediate);
            const auto count = args[1];
            const auto stride = fields ? fields->size() : 1;
            if (count > Heap::max_elements() / stride || count == std::numeric_limits<std::uint64_t>::max())
                fault(TrapKind::HeapLimit, "collection length exceeds storage limits");
            const auto cells = count * stride + 1;
            ensure_stack_cells(cells, "region allocation of ");
            const auto handle = fields ? heap_.create_repeated(kind, exit.immediate, static_cast<std::size_t>(count),
                                                               std::span<const std::uint64_t>(args).subspan(2, stride))
                                       : heap_.create_filled(kind, exit.immediate, width, static_cast<std::size_t>(count), args[2]);
            adopt(handles, handle);
            record_stack_cells(cells);
            return handle;
        }
        case nvr::StateOp::MoveToRegion:
            // A pooled enum word can be the nil collection when inactive.
            if (exit.immediate == 1 && args[0] == 0) return 0;
            typed_entry(args[0], types[0].type);
            if (exit.immediate == 1) move_return_array(args[0], args[1]);
            else move_to_region(args[0], args[1]);
            return 0;
        case nvr::StateOp::FreeObject: {
            const auto item = typed_entry(args[0], types[0].type);
            if (heap_.is_storage_handle(args[0]))
                fault(TrapKind::InvalidHandle, "pointer-owned storage is released by collection");
            if (heap_.in_region(item)) {
                fault(TrapKind::InvalidRegion, "handle " + std::to_string(args[0]) + " belongs to a region and is freed by its release");
            }
            if (scheduler_) release_scheduler_object(args[0]);
            reject_gc_journal_epoch();
#ifndef NEURA_WASM_RUNTIME
            if (concurrent_object_probe_) [[unlikely]] concurrent_object_probe_->retire(args[0], true, scheduler_ && scheduler_->current != 0);
#endif
            remove_live_cells(heap_.cells_released_by(args[0], item));
            heap_.free(args[0]);
            return 0;
        }
        case nvr::StateOp::ReadGlobal:
            if (!global_initialized_[exit.immediate]) {
                if (!args.empty()) return args[0];
                fault(TrapKind::UninitializedGlobal, "global " + std::to_string(exit.immediate));
            }
            return globals_[exit.immediate];
        case nvr::StateOp::WriteGlobal:
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto at = exit.immediate + static_cast<std::uint32_t>(i);
                if (gc_journal_active() && global_initialized_[at] &&
                    nvr::is_reference(type(image_.globals[at].type).kind))
                    journal_old_handle(globals_[at]);
                if (heap_log_) heap_log_->push_back({true, false, 0, at, globals_[at], global_initialized_[at], args[i]});
                globals_[at] = args[i];
                global_initialized_[at] = 1;
            }
            return 0;
        case nvr::StateOp::RepeatCollection:
        case nvr::StateOp::AllocateCollection: {
            const auto kind = type(exit.immediate).kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List;
            const auto width = collection_width(exit.immediate);
            if (const auto* fields = components_of(exit.immediate);
                fields && exit.operation == nvr::StateOp::RepeatCollection) {
                // One element's words follow the length; the entry holds that
                // run `count` times and costs one cell per word.
                if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
                const auto count = args[0];
                if (count > Heap::max_elements() / fields->size())
                    fault(TrapKind::HeapLimit, "collection length exceeds storage limits");
                const auto cells = count * fields->size() + 1;
                const std::span<const std::uint64_t> words(args.data() + 1, fields->size());
                const auto roots = count != 0 ? component_roots(*fields, words) : std::vector<std::uint64_t>{};
                ensure_heap_cells(cells, "allocation of ", roots);
                return insert_allocation(
                    heap_.create_repeated(kind, exit.immediate, static_cast<std::size_t>(count), words), cells);
            }
            if (exit.operation == nvr::StateOp::RepeatCollection) {
                if (heap_.last_handle() >= limits_.max_handles) fault(TrapKind::HandleLimit);
                const auto count = args[0];
                if (count > Heap::max_elements() || count == std::numeric_limits<std::uint64_t>::max())
                    fault(TrapKind::HeapLimit, "collection length exceeds storage limits");
                const auto cells = count + 1;
                const bool reference = nvr::is_reference(type(type(exit.immediate).reference).kind);
                const std::array roots{reference && count != 0 ? args[1] : std::uint64_t{0}};
                ensure_heap_cells(cells, "allocation of ", roots);
                return insert_allocation(
                    heap_.create_filled(kind, exit.immediate, width, static_cast<std::size_t>(count), args[1]), cells);
            }
            // The elements are marked through the allocation in flight, and
            // only when they are references (visit_heap_edges).
            auto item = Heap::Builder::collection(kind, exit.immediate, width);
            item.reserve(args.size());
            for (const auto element : args) item.push(element);
            return allocate(std::move(item));
        }
        case nvr::StateOp::ReadLength: {
            const auto item = typed_entry(args[0], types[0].type);
            if (const auto* fields = components_of(types[0].type)) return length(item) / fields->size();
            return length(item);
        }
        case nvr::StateOp::ReadElement: {
#ifndef NEURA_WASM_RUNTIME
            if (limits_.worker_heap_read_evidence) [[unlikely]] {
                if (const auto observed = try_worker_heap_access(exit, args)) return *observed;
            }
#endif
            const auto item = typed_entry(args[0], types[0].type);
            const auto index = checked_index(item, args[1]);
            return heap_.element(item, index);
        }
        case nvr::StateOp::WriteElement: {
#ifndef NEURA_WASM_RUNTIME
            if (limits_.worker_heap_read_evidence && limits_.worker_heap_read_evidence->verify_private_writes) [[unlikely]] {
                if (try_worker_heap_access(exit, args)) return 0;
            }
#endif
            const auto item = typed_entry(args[0], types[0].type);
            const auto index = checked_index(item, args[1]);
            if (gc_journal_active() && nvr::is_reference(type(type(types[0].type).reference).kind))
                journal_old_handle(heap_.element(item, index));
            if (heap_log_) {
                heap_log_->push_back({false, false, args[0], static_cast<std::uint32_t>(index), heap_.element(item, index), 0,
                                      args[2]});
            }
            heap_.set_element(item, index, args[2]);
            return 0;
        }
        case nvr::StateOp::AppendElement: {
            const auto item = typed_entry(args[0], types[0].type);
            append_element(item, args[0], types[0].type, std::span<const std::uint64_t>(args).subspan(1));
            return 0;
        }
        case nvr::StateOp::AppendRun:
            return append_run(exit, args);
        case nvr::StateOp::RemoveElement: {
            const auto item = typed_entry(args[0], types[0].type);
            const bool in_region = heap_.in_region(item);
            if (const auto* fields = components_of(types[0].type)) {
                const auto index = checked_aggregate_index(item, args[1], fields->size());
                if (gc_journal_active()) {
                    for (std::size_t lane = 0; lane < fields->size(); ++lane) {
                        if (nvr::is_reference(type((*fields)[lane]).kind))
                            journal_old_handle(heap_.element(item, index * fields->size() + lane));
                    }
                }
                heap_.remove_words(item, index * fields->size(), fields->size());
                if (in_region) remove_stack_cells(fields->size());
                else remove_live_cells(fields->size());
                return 0;
            }
            const auto index = checked_index(item, args[1]);
            if (gc_journal_active() && nvr::is_reference(type(type(types[0].type).reference).kind))
                journal_old_handle(heap_.element(item, index));
            heap_.remove(item, index);
            if (in_region) remove_stack_cells(1);
            else remove_live_cells(1);
            return 0;
        }
        case nvr::StateOp::ReadVersion:
            return heap_.version(typed_entry(args[0], types[0].type));
        case nvr::StateOp::ConstructText: {
            const auto source = typed_entry(args[0], types[0].type);
            auto item = Heap::Builder::text(
                type(exit.immediate).kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes, exit.immediate);
            item.append_elements(heap_, source);
            if (item.kind() == EntryKind::Text && !nvr::valid_utf8(item.bytes())) {
                fault(TrapKind::InvalidText);
            }
            return allocate(std::move(item));
        }
        case nvr::StateOp::TextSlice: {
            const auto source = heap_.text(typed_entry(args[0], types[0].type));
            const auto start = args[1];
            const auto end = args[2];
            if (start > end || end > source.size()) {
                fault(TrapKind::IndexOutOfBounds, "text range [" + std::to_string(start) + ", " +
                      std::to_string(end) + ") for length " + std::to_string(source.size()));
            }
            const auto boundary = [&](std::uint64_t offset) {
                return offset == source.size() || (static_cast<unsigned char>(source[offset]) & 0xc0U) != 0x80U;
            };
            if (!boundary(start) || !boundary(end)) {
                fault(TrapKind::InvalidText, "text slice endpoints must be on UTF-8 boundaries");
            }
            const auto bytes = source.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(end - start));
            // If this fits before the next collection, copy straight into
            // the result. Otherwise keep the original collector roots and
            // accounting: the source need not survive this exit.
            const auto cells = Heap::text_cells(bytes.size());
            if (live_cells_ <= next_collection_ && cells <= next_collection_ - live_cells_)
                return allocate_text(EntryKind::Text, types[0].type, bytes);
            auto text = Heap::Builder::text(EntryKind::Text, types[0].type);
            text.append(bytes);
            return allocate(std::move(text));
        }
        case nvr::StateOp::TextFromUtf8: {
            const auto source = typed_entry(args[0], types[0].type);
            auto text = Heap::Builder::text(EntryKind::Text, image_.layouts[exit.immediate].fields[1]);
            bool valid = heap_.length(source) <= max_text_bytes;
            if (valid) {
                text.append_elements(heap_, source);
                valid = nvr::valid_utf8(text.bytes());
                if (!valid) text.clear_bytes();
            }
            const auto handle = allocate(std::move(text));
            auto result = Heap::Builder::object(exit.immediate, 2);
            result.set_field(0, static_cast<std::uint64_t>(valid));
            result.set_field(1, handle);
            return allocate(std::move(result));
        }
        case nvr::StateOp::TextEqual: {
            const auto left = heap_.text(typed_entry(args[0], types[0].type));
            const auto right = heap_.text(typed_entry(args[1], types[1].type));
            return left == right;
        }
        case nvr::StateOp::Kernel:
            return run_kernel(exit, args);
        case nvr::StateOp::ScalarText: {
            if (args.size() > 1) {
                const auto ordinal = args[0];
                if (ordinal >= args.size() - 1) {
                    fault(TrapKind::IndexOutOfBounds, "enum ordinal " + std::to_string(ordinal));
                }
                return args[static_cast<std::size_t>(ordinal) + 1];
            }
            return allocate_text(EntryKind::Text, image_.functions[frames_.back().function].frame_types[exit.result_slot],
                                 scalar_text(type(types[0].type), args[0]));
        }
        }
        return 0;
    }


    // --- Kernel exits (docs/runtime/Kernels.md, NVM.md "Kernel calls") ---
    //
    // A kernel exit is a state operation, not a host request: it issues no
    // request, writes nothing to a trace, needs no capability, and runs the
    // same way in a task, a parallel item, a fleet member, and the static
    // launcher. Its observable effects are the steps it charges, the heap
    // storage it writes or allocates, and its result or trap.

    // The binding of KERN entry `index`, worked out on first use. The loader
    // has checked the entry against the kernel table.
    const kernels::Binding& kernel_binding(std::uint32_t index) {
        if (kernel_bindings_.size() != image_.kernels.size()) kernel_bindings_.resize(image_.kernels.size());
        auto& slot = kernel_bindings_[index];
        if (!slot.info) {
            const auto& entry = image_.kernels[index];
            const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
            if (!info) fault(TrapKind::InvalidCompletion, "no kernel " + entry.name);
            slot = kernels::plan_binding(*info);
            if (slot.problem || info->param_count > max_kernel_params) {
                fault(TrapKind::InvalidCompletion, "kernel " + entry.name + " has no binding");
            }
        }
        return slot;
    }

    // The value a formula sees for a scalar argument: a negative or NaN
    // value counts as 0 (neura_kernel.h, "Formulas").
    static std::uint64_t formula_scalar(kernels::Kind kind, std::uint64_t bits) {
        const auto width = kernels::scalar_width(kind);
        if (kernels::float_kind(kind)) {
            double value = 0;
            if (kind == kernels::Kind::F32) {
                float single = 0;
                const auto low = static_cast<std::uint32_t>(bits);
                std::memcpy(&single, &low, sizeof single);
                value = single;
            } else {
                std::memcpy(&value, &bits, sizeof value);
            }
            if (!(value > 0)) return 0;
            return value >= 18446744073709551615.0 ? std::numeric_limits<std::uint64_t>::max()
                                                   : static_cast<std::uint64_t>(value);
        }
        if (kernels::signed_kind(kind) && ((bits >> (width - 1)) & 1U) != 0) return 0;
        return bits & mask(width);
    }

    // Stores slot bits as the C scalar of `kind` at `out`.
    static void store_scalar(kernels::Kind kind, std::uint64_t bits, void* out) {
        using kernels::Kind;
        switch (kind) {
        case Kind::I8: case Kind::U8: { const auto v = static_cast<std::uint8_t>(bits); std::memcpy(out, &v, 1); break; }
        case Kind::Bool: { const std::uint8_t v = bits != 0; std::memcpy(out, &v, 1); break; }
        case Kind::I16: case Kind::U16: { const auto v = static_cast<std::uint16_t>(bits); std::memcpy(out, &v, 2); break; }
        case Kind::I32: case Kind::U32: case Kind::F32: {
            const auto v = static_cast<std::uint32_t>(bits);
            std::memcpy(out, &v, 4);
            break;
        }
        default: std::memcpy(out, &bits, 8); break;
        }
    }

    // The slot bits of the C scalar of `kind` at `in`.
    static std::uint64_t load_scalar(kernels::Kind kind, const void* in) {
        using kernels::Kind;
        switch (kind) {
        case Kind::I8: case Kind::U8: { std::uint8_t v = 0; std::memcpy(&v, in, 1); return v; }
        case Kind::Bool: { std::uint8_t v = 0; std::memcpy(&v, in, 1); return v != 0; }
        case Kind::I16: case Kind::U16: { std::uint16_t v = 0; std::memcpy(&v, in, 2); return v; }
        case Kind::I32: case Kind::U32: case Kind::F32: { std::uint32_t v = 0; std::memcpy(&v, in, 4); return v; }
        default: { std::uint64_t v = 0; std::memcpy(&v, in, 8); return v; }
        }
    }

    static std::size_t element_bytes(kernels::Kind element) { return kernels::scalar_width(element) / 8; }

    // Charges a kernel's declared steps before it runs, with the limit check
    // of a block step, to the running task and, under --profile, to the
    // calling function.
    void charge_kernel_steps(std::uint64_t cost) {
        const auto left = limits_.max_steps - std::min(steps_, limits_.max_steps);
        if (cost > left) {
            fault(TrapKind::StepLimit, step_limit_detail());
        }
#ifndef NEURA_WASM_RUNTIME
        if (overlapping_escrows_ && overlapping_escrows_->reserved > left - cost) {
            ++limits_.scalar_pair_evidence->overlap_budget_revocations;
            stop_overlapping_escrows();
        }
#endif
        if (scoped_app_escrow_ && !frames_.budgets.empty() && cost > frames_.remaining_steps())
            call_limit_exceeded();
        if (scoped_step_budgets_) charge_scoped_app_steps(cost);
        charge_auxiliary_steps(cost);
        tier_steps_.kernel += cost;
    }

    void charge_auxiliary_steps(std::uint64_t cost) {
        charge_call_steps(cost);
        steps_ += cost;
        if (scheduler_ && limits_.profile) current_task().steps += cost;
        if (limits_.profile) {
            if (function_steps_.size() != image_.functions.size()) function_steps_.resize(image_.functions.size());
            function_steps_[frames_.back().function] += cost;
        }
    }

    std::uint64_t run_kernel(const nvr::Exit& exit, const std::vector<std::uint64_t>& args) {
        using kernels::Kind;
        using kernels::Role;
        const auto& binding = kernel_binding(exit.immediate);
        const auto& info = *binding.info;
        const auto& entry = image_.kernels[exit.immediate];
        const auto count = info.param_count;

        // Resolve the arguments and the lengths and values the formulas see.
        std::array<std::uint64_t, max_kernel_params> values{};
        std::array<Heap::Ref, max_kernel_params> items{};
        for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
            const auto p = binding.arguments[a];
            const auto kind = info.params[p];
            if (kernels::scalar_kind(kind)) {
                values[p] = formula_scalar(kind, args[a]);
            } else {
                items[p] = typed_entry(args[a], exit.arguments[a].type);
                values[p] = length(items[p]);
            }
        }
        charge_kernel_steps(kernels::evaluate(info.cost, values.data()));

        // Lay out the C arguments. Read-only text, bytes, and views point
        // into the heap entry when its storage width is the width the
        // parameter reads; other views (a collection whose storage widened),
        // writable views, and states are copied into buffers this state
        // reuses, and writable ones are copied back only when the kernel
        // succeeds.
        std::array<std::uint64_t, max_kernel_params> sizes{};
        for (std::size_t i = 0; i < info.buffer_count; ++i) {
            sizes[info.buffers[i].param] = kernels::evaluate(info.buffers[i].size, values.data());
        }
        if (kernel_buffers_.size() < count) kernel_buffers_.resize(count);
        struct alignas(16) Cell {
            unsigned char bytes[32];
        };
        std::array<Cell, max_kernel_params> cells{};
        std::array<std::uint64_t, max_kernel_params> results{};
        std::array<void*, max_kernel_params> pointers{};
        // The C ABI can pad between a pointer and a uint64_t, as on wasm32.
        // The view declarations all use the same pointer/length layout.
        const auto view = [](Cell& cell, const void* data, std::uint64_t length) {
            const neura_bytes record{static_cast<const std::uint8_t*>(data), length};
            std::memcpy(cell.bytes, &record, sizeof record);
        };
        constexpr auto output_offset = alignof(neura_out_bytes);
        constexpr auto state_offset = alignof(neura_state);
        static_assert(sizeof(neura_bytes) <= sizeof(Cell));
        static_assert(output_offset >= sizeof(void*) && output_offset + sizeof(neura_out_bytes) <= sizeof(Cell));
        static_assert(state_offset >= sizeof(void*) && state_offset + sizeof(neura_state) <= sizeof(Cell));
        static_assert(sizeof(neura_out_bytes) == sizeof(neura_out_text) &&
                      alignof(neura_out_bytes) == alignof(neura_out_text) &&
                      offsetof(neura_out_bytes, len) == offsetof(neura_out_text, len) &&
                      offsetof(neura_out_bytes, cap) == offsetof(neura_out_text, cap));
        const auto buffer_bytes = [](std::uint64_t count, std::size_t width = 1) {
            if (count > detail::addressable_bytes) throw std::bad_array_new_length();
            return detail::allocation_bytes(static_cast<std::size_t>(count), width);
        };
        const auto pack = [&](std::size_t p, Heap::Ref item, Kind element) {
            auto& buffer = kernel_buffers_[p];
            const auto width = element_bytes(element);
            if (heap_.kind(item) == EntryKind::Text || heap_.kind(item) == EntryKind::Bytes) {
                const auto bytes = heap_.text(item);
                buffer.assign(bytes.begin(), bytes.end());
                return;
            }
            buffer.resize(detail::allocation_bytes(heap_.length(item), width));
            heap_.copy_out(item, buffer.data(), static_cast<ElementWidth>(width));
        };
        for (std::size_t p = 0; p < count; ++p) {
            const auto kind = info.params[p];
            auto& cell = cells[p];
            pointers[p] = cell.bytes;
            switch (binding.roles[p]) {
            case Role::Argument: {
                if (kernels::scalar_kind(kind)) {
                    const auto a = static_cast<std::size_t>(
                        std::ranges::find(binding.arguments, p) - binding.arguments.begin());
                    store_scalar(kind, args[a], cell.bytes);
                    break;
                }
                const auto item = items[p];
                const auto element = kernels::element_kind(kind);
                const bool read_only = kind == Kind::Text || kind == Kind::Bytes || kernels::view_kind(kind);
                if (read_only) {
                    // A read-only view whose storage holds each element at
                    // the width the parameter reads is passed in place.
                    // Valid while the kernel runs: nothing between here and
                    // the copy-back changes the heap.
                    const auto elements = heap_.elements(item);
                    const auto needed = kind == Kind::Text || kind == Kind::Bytes ? std::size_t{1} : element_bytes(element);
                    if (static_cast<std::size_t>(elements.width) == needed) {
                        kernel_views_in_place.fetch_add(1, std::memory_order_relaxed);
                        view(cell, elements.data, elements.length);
                        break;
                    }
                }
                pack(p, item, element);
                auto& buffer = kernel_buffers_[p];
                if (kind == Kind::State) {
                    const neura_state record{buffer.data(), buffer.size()};
                    void* state = cell.bytes + state_offset;
                    std::memcpy(state, &record, sizeof record);
                    std::memcpy(cell.bytes, &state, sizeof state);
                } else {
                    view(cell, buffer.data(), buffer.size() / element_bytes(element));
                }
                break;
            }
            case Role::Scratch: {
                const auto element = kernels::element_kind(kind);
                auto& buffer = kernel_buffers_[p];
                buffer.assign(buffer_bytes(sizes[p], element_bytes(element)), 0);
                view(cell, buffer.data(), sizes[p]);
                break;
            }
            case Role::Output:
            case Role::ErrorOffset:
                if (kind == Kind::OutText || kind == Kind::OutBytes) {
                    auto& buffer = kernel_buffers_[p];
                    buffer.assign(buffer_bytes(sizes[p]), 0);
                    const neura_out_bytes record{buffer.data(), 0, sizes[p]};
                    void* out = cell.bytes + output_offset;
                    std::memcpy(out, &record, sizeof record);
                    std::memcpy(cell.bytes, &out, sizeof out);
                } else {
                    void* result = &results[p];
                    std::memcpy(cell.bytes, &result, sizeof result);
                }
                break;
            }
        }

        // Run it. An output that turned out too small (which a correct
        // capacity formula rules out) is grown and the call repeated without
        // a second charge.
        alignas(8) unsigned char returned[8]{};
        neura_status status = NEURA_OK;
        for (int attempt = 0;; ++attempt) {
            info.thunk(pointers.data(), returned);
            if (info.result != Kind::Status) break;
            std::memcpy(&status, returned, sizeof status);
            if (status != NEURA_NEED_CAPACITY || attempt == 1 || binding.value_param == kernels::Binding::none) break;
            auto& cell = cells[binding.value_param];
            neura_out_bytes out{};
            std::memcpy(&out, cell.bytes + output_offset, sizeof out);
            if (out.len <= out.cap) break;
            auto& buffer = kernel_buffers_[binding.value_param];
            buffer.assign(buffer_bytes(out.len), 0);
            out.data = buffer.data();
            out.cap = out.len;
            out.len = 0;
            std::memcpy(cell.bytes + output_offset, &out, sizeof out);
        }
        const bool error = status >= NEURA_ERR_INVALID_START_BYTE && status < NEURA_TRAP_OFFSET_OUT_OF_RANGE;
        if (status != NEURA_OK && !(error && binding.result == kernels::ResultShape::Outcome)) {
            // A trap status is the program trap the Neura implementation
            // raises, with the same message (reason 3).
            fault(TrapKind::Program, neura_kernel_status_message(status),
                  static_cast<std::uint32_t>(nvr::TrapReason::ProgramFailure));
        }

        // Copy writable arguments back.
        for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
            const auto p = binding.arguments[a];
            const auto kind = info.params[p];
            if (kind != Kind::State && !kernels::mut_kind(kind)) continue;
            const auto element = kernels::element_kind(kind);
            const auto& buffer = kernel_buffers_[p];
            const auto width = element_bytes(element);
            heap_.copy_in(items[p], buffer.data(), buffer.size() / width, static_cast<ElementWidth>(width));
        }

        // The result, allocated as ConstructText and collection allocation
        // allocate: the same cell accounting, safepoint, and handle order.
        const auto value_bits = [&]() -> std::uint64_t {
            if (binding.value_param == kernels::Binding::none) return load_scalar(binding.value_kind, returned);
            return load_scalar(binding.value_kind, &results[binding.value_param]);
        };
        const auto allocate_value = [&](std::uint32_t value_type, bool empty,
                                        std::span<const std::uint64_t> roots) -> std::uint64_t {
            const auto kind = binding.value_kind;
            if (kind != Kind::OutText && kind != Kind::OutBytes) {
                if (empty) return 0;
                return value_bits() & mask(kernels::scalar_width(kind));
            }
            neura_out_bytes out{};
            std::memcpy(&out, cells[binding.value_param].bytes + output_offset, sizeof out);
            const auto length = empty ? 0 : static_cast<std::size_t>(std::min(out.len, out.cap));
            if (kind == Kind::OutText) {
                const std::string_view bytes(reinterpret_cast<const char*>(out.data), length);
                if (!nvr::valid_utf8(bytes)) fault(TrapKind::InvalidText);
                return allocate_text(EntryKind::Text, value_type, bytes, roots);
            }
            auto item = Heap::Builder::collection(EntryKind::List, value_type, collection_width(value_type));
            item.push_bytes(out.data, length);
            return allocate(std::move(item), roots);
        };
        switch (binding.result) {
        case kernels::ResultShape::Void:
            return 0;
        case kernels::ResultShape::Scalar:
        case kernels::ResultShape::Text:
        case kernels::ResultShape::Bytes:
            return allocate_value(entry.result_type, false, {});
        case kernels::ResultShape::Outcome: {
            const auto layout = type(entry.result_type).reference;
            const auto& fields = image_.layouts[layout].fields;
            auto outcome = Heap::Builder::object(layout, fields.size() == 3 ? 3 : 2);
            outcome.set_field(0, static_cast<std::uint64_t>(status));
            outcome.set_field(1, error ? results[binding.error_param] : 0);
            std::array<std::uint64_t, 1> roots{};
            if (fields.size() == 3) {
                const auto value = allocate_value(fields[2], error, {});
                outcome.set_field(2, value);
                if (nvr::is_reference(type(fields[2]).kind)) roots[0] = value;
            }
            return allocate(std::move(outcome), roots);
        }
        }
        return 0;
    }

    const nvr::Image& image_;
    nvr::TypeSystem types_;
    // Whether any type is an aggregate (NVR 1.7), so that an image without
    // one pays nothing for the checks on its collections.
    bool aggregates_ = std::ranges::any_of(image_.types, [](const nvr::Type& t) {
        return t.kind == nvr::TypeKind::Aggregate;
    });
    RunLimits limits_;
    std::uint64_t observable_wait_generation_ = 0;
    struct ObservableDeadline {
        std::uint64_t scope, generation;
        std::int64_t deadline;
    };
    std::optional<ObservableDeadline> observable_deadline_;
    std::uint64_t observable_deadline_generation_ = 0;
    // Charged only to the explicitly enabled stream, never every VM task.
    std::unique_ptr<std::map<std::uint64_t, std::uint64_t>> observable_waits_;
    // The step ceiling without scope budgets (docs/runtime/NVR.md, "Scheduler
    // operations"): the whole-run limit, lowered while a host callback runs
    // under its own budget. limits_.max_steps is the least of this, any
    // explicitly configured scoped App credit window, and every open scope
    // budget. The per-call budgets of .MaxSteps (frames_)
    // are separate and never change either.
    std::uint64_t ceiling_steps_ = 0;
    std::unique_ptr<ScopedStepBudgets> scoped_step_budgets_;
    std::unique_ptr<ScopedRequestEscrow> scoped_app_escrow_;
    std::uint64_t scoped_service_reserve_ = 0;
    bool scoped_app_request_started_ = false;
    std::optional<std::uint64_t> scoped_credit_ceiling_{};
    std::uint64_t scoped_credit_generation_ = 0;
    ResidentSpawnAuthority* resident_spawn_authority_ = nullptr;
    ResidentFifoAuthority* resident_fifo_authority_ = nullptr;
    std::uint32_t resident_spawn_joined_ = 0;
    std::unique_ptr<std::deque<std::uint64_t>> resident_spawn_wake_queue_;
    std::optional<std::deque<Waiter>> resident_close_park_;
    std::optional<std::deque<std::uint64_t>> resident_close_ready_;
    std::optional<std::uint32_t> entry_;
    std::vector<std::string> arguments_;
    std::optional<std::uint32_t> start_function_;
    std::vector<std::uint64_t> start_arguments_;
    bool started_ = false;
    // Handles are monotonically assigned even as storage for dead entries
    // is reclaimed. The table only holds entries that have not been freed.
    Heap heap_;
#ifndef NEURA_WASM_RUNTIME
    unsigned worker_heap_read_attempts_ = 0;
    unsigned reference_pair_attempts_ = 0;
    bool reference_native_start_refused_ = false;
    std::unique_ptr<NativeFifoWorkers> reference_native_workers_;
    std::unique_ptr<ResidentScopeDispatcher> resident_scope_;
    std::unique_ptr<NativeJoinTable> native_join_parks_;
    std::unique_ptr<PreparedChildStamps> prepared_child_stamps_;
    std::optional<FutureHeapRead> future_heap_read_;
    std::unique_ptr<detail::MarkProbe> mark_probe_;
    std::unique_ptr<detail::ConcurrentObjectMarkProbe> concurrent_object_probe_;
    bool verify_vm_roots_ = false;
    bool verify_parked_relay_ = false;
    bool verify_h1_host_roots_ = false, verified_h1_host_roots_ = false, h1_conversion_witnessed_ = false;
    std::optional<ConversionRootOrigin> conversion_root_origin_;
    std::unique_ptr<PersistentHostFrames> persistent_host_frames_;
    std::unique_ptr<RendezvousRoots> verify_root_world_;
    std::optional<detail::GcJournal> gc_journal_;
#endif
    std::uint64_t initial_handles_ = 0;
    // Build scanning plans only when a layout or frame participates in GC.
    TracePlans layout_traces_;
    TracePlans frame_traces_;
    std::vector<Heap::Ref> mark_work_;
    std::vector<std::uint64_t> channel_work_;
    std::uint64_t live_cells_ = 0;
    // Storage regions (NVR 1.7): the cells of region entries, which are stack
    // cells and not heap cells; the largest live number; the token counter,
    // never reused; and the handles of released region entries as ascending
    // disjoint closed intervals (first -> last), so that an access to one is
    // told from an access to a handle that never named an entry.
    std::uint64_t live_stack_cells_ = 0;
    std::uint64_t peak_stack_cells_ = 0;
    std::uint64_t region_serial_ = 0;
    std::vector<std::uint64_t> static_handles_;
    // The soft cells RegisterSoftCell registered and collection has not
    // swept, in registration order, and how many cells eviction cleared.
    std::vector<std::uint64_t> soft_cells_;
    std::uint64_t soft_evictions_ = 0;
    std::uint64_t collections_ = 0;
    mutable std::optional<std::vector<std::string>> policy_names_;
    std::map<std::uint64_t, std::uint64_t> released_handles_;
    FleetHeapCells* fleet_heap_ = nullptr;
    // The largest live heap size the run reached, in cells.
    std::uint64_t peak_cells_ = 0;
    std::uint64_t peak_held_cells_ = 0;
    Heap::TextCounters text_baseline_{};
    std::vector<std::uint64_t> function_steps_;
    std::uint64_t next_collection_ = std::min<std::uint64_t>(256, limits_.max_heap_cells);
    std::vector<std::uint64_t> const_values_;
    std::vector<std::uint64_t> globals_;
    std::vector<std::uint8_t> global_initialized_;
    FrameStack frames_;
#ifndef NEURA_WASM_RUNTIME
    struct ScalarCandidate {
        ScalarSliceJob job;
        std::optional<TaskHeapPermit> heap_permit;
        std::optional<WorkerWakePermit> channel_wake;
        std::optional<WorkerJoinPermit> worker_join;
        std::optional<PrivateArrayRead> private_read;
        std::optional<PrivateArenaRegion> arena_region;
        // Authority-only ticket, bound to one future reference dispatch.
        std::uint64_t task = 0;
        std::uint64_t tick = 0;
        std::size_t depth = 0;
        std::uint32_t function = 0;
        std::size_t used = 0;
        bool consumed = false;
    };
    struct ScalarPair {
        std::array<ScalarCandidate, 2> candidates;
        unsigned commits = 0;
    };
    struct QueuedScalarClaim {
        QueuedScalarPool::Ticket ticket;
        ScalarCandidate candidate;
    };
    struct QueuedScalarState {
        std::array<std::optional<QueuedScalarClaim>, QueuedScalarPool::max_workers> pending;
        std::optional<ScalarCandidate> claim;
        std::unique_ptr<QueuedScalarPool> pool;
        unsigned admitted = 0;
        bool retired = false;
    };
    std::unique_ptr<QueuedScalarState> queued_scalars_;
    struct ScalarFrameEscrow {
        FrameStack& authority;
        FrameStack held;
        explicit ScalarFrameEscrow(FrameStack& frames) : authority(frames), held(std::move(frames)) {
            if (!frames.empty()) std::terminate();
        }
        ~ScalarFrameEscrow() { authority = std::move(held); }
    };
    struct DualEscrowReturn {
        ScalarCandidate candidate;
        std::uint64_t origin_tick = 0;
        std::uint64_t generation = 0;
    };
    struct DualEscrowState {
        std::unique_ptr<ScalarGraphPool> pool;
        std::unique_ptr<DualEscrowReturn> awaiting;
        std::uint64_t generation = 0;
    };
    using EscrowRootTable = std::array<std::optional<EscrowRootPacket>, max_escrow_root_packets>;
    std::unique_ptr<EscrowRootTable> escrow_root_table_;
    std::uint64_t escrow_root_serial_ = 0;
    std::unique_ptr<DualEscrowState> dual_escrow_;
    struct OverlappingEscrowSlot {
        // Only the reference authority advances these owners. Worker ticket
        // commitment/return lives in the separately synchronized queue.
        enum class Owner : std::uint8_t { Vacant, AuthorityFenced, WorkerTicket };
        Owner owner = Owner::Vacant;

        bool owns(std::uint64_t id) const { return owner != Owner::Vacant && task == id; }

        // Only the VM authority owns these real frames. Workers see no
        // frame pointer or managed value, only the detached job.
        FrameStack held;
        std::optional<QueuedScalarPool::Ticket> ticket;
        std::optional<EscrowRootKey> roots;
        std::unique_ptr<DualEscrowReturn> result;
        std::uint64_t task = 0;
        std::uint64_t generation = 0;
        std::uint64_t origin_tick = 0;
        unsigned credits = 0;
    };
    struct OverlappingEscrowState {
        static_assert(max_escrow_root_packets == QueuedScalarPool::max_workers);
        std::array<OverlappingEscrowSlot, QueuedScalarPool::max_workers> slots;
        std::unique_ptr<DualEscrowReturn> ready;
        std::unique_ptr<QueuedScalarPool> pool;
        unsigned active = 0;
        unsigned reserved = 0;
        unsigned graph_checkpoint = 0;
        unsigned graph_hold_steps = 0;
        bool resident_cut = false;
        std::uint64_t last_attempt_tick = 0;
        std::uint64_t generation = 0;
        bool pool_held = false;
        bool independent_mark = false;
    };
    std::unique_ptr<OverlappingEscrowState> overlapping_escrows_;
    std::optional<PendingWorkerJoin> pending_worker_join_;
    std::unique_ptr<QueuedScalarPool> exclusive_scalar_pool_;
    unsigned exclusive_attempts_ = 0;
    unsigned exclusive_leases_ = 0;
    bool exclusive_scalar_retired_ = false;
    std::unique_ptr<ScalarPair> scalar_pair_;
    unsigned scalar_pair_attempts_ = 0;
    unsigned scalar_pair_evaluations_ = 0;
    std::unique_ptr<ScalarGraphPool> scalar_pool_;
    bool scalar_pool_retired_ = false;
#endif
    std::unique_ptr<Scheduler> scheduler_;
    std::unique_ptr<Parallel> parallel_;
    // Set in the state that evaluates one parallel item.
    const ParallelItem* item_ = nullptr;
    // Function names for task dumps, when the image carries them.
    std::optional<nvr::Names> names_;
    std::string frame_text(const FrameStack& stack, std::size_t index, std::uint32_t top_block = nvr::absent) const;
    std::uint32_t waiting_block(const Task& task) const;
    std::string wait_text(std::uint64_t id, const Task& task) const;
    std::string cancellation_text(const Task& task) const;
    const nvr::Block* active_block_ = nullptr;
    BlockPlan* active_plan_ = nullptr;
    // Decoded blocks: the first plan of each function's blocks, the plans,
    // and the input lane counts they index.
    std::vector<std::size_t> function_plans_;
    std::vector<BlockPlan> block_plans_;
    std::vector<std::uint8_t> input_lanes_;
    struct GraphKernel {
        std::uint32_t probes = 0;
        bool dense = false;
        std::uint64_t edges = 0;
        std::uint64_t zeros = 0;
    };
    std::vector<GraphKernel> graph_kernels_;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> assignment_scratch_;
    std::vector<std::uint64_t> argument_scratch_;
    // Kernel exits: each KERN entry's binding, and the argument and output
    // buffers they reuse, one per kernel parameter.
    static constexpr std::size_t max_kernel_params = 16;
    std::vector<kernels::Binding> kernel_bindings_;
    std::vector<std::vector<std::uint8_t>> kernel_buffers_;
    std::vector<std::int64_t> inputs_;
    std::vector<std::int64_t> outputs_;
    std::vector<std::int64_t> wires_;
    // Tier 1 (tier1_steps.inc): the cache, its owner when the run has its own, and
    // the buffers of a tier step: input values, lowered output values, the
    // lowered block's registers, and each wired output lane's source.
    std::unique_ptr<TierCache> own_tier_;
    TierCache* tier_ = nullptr;
    bool tier_check_ = false;
    TierSteps tier_steps_;
    // --tier-stats: the wall-time timeline, or null (time_as).
    TierTimes* times_ = limits_.tier_times;
    // Tier 2 (tier2_steps.inc): whether regions run, the registers and
    // initialized flags of the running region, the arguments of an inline
    // state operation, and the events for --tier-stats.
    bool tier2_ = false;
    std::vector<std::uint64_t> region_registers_;
    std::vector<std::uint8_t> region_initialized_;
    std::vector<std::uint64_t> region_arguments_;
    // Function programs (tier2_steps.inc): the run's register image of each
    // program the run has entered, by program number, and the program of
    // each function the run has been given.
    std::vector<std::vector<std::uint64_t>> program_images_;
    std::vector<const tier2::Region*> function_programs_;
    RegionCounts region_counts_;
#ifndef NEURA_WASM_RUNTIME
    // Tier 3 (tier3_steps.inc): whether function programs run as native
    // programs, the context they run in, and the events for --tier-stats.
    bool tier3_ = false;
#endif
    // Whether blocks form function programs: the cache's setting, less the
    // programs only a default tier 3 asked for when it is off for this run.
    bool programs_ = false;
#ifndef NEURA_WASM_RUNTIME
    // Whether they run their machine code (else the IR interpreter), and
    // the values a deoptimization stub stores, by SSA value.
    bool tier3_native_ = false;
    std::vector<std::uint64_t> tier3_values_;
    // The native callee cells (tier3::CalleeCell), by function, sized when a
    // native activation starts (tier3_publish).
    std::vector<tier3::CalleeCell> tier3_cells_;
    struct CheckedNativeLoops {
        std::vector<tier3::LoopSite> sites;
        std::size_t compiled_sites = 0;
        // Tier 2 keeps retired regions alive for callers that resume them.
        // Keep one checked build per region for the current exclusion set.
        // With deferred proofs off, Tier 2 forms one region plus at most four
        // refreshes. With deferred proofs on, its block count bounds refreshes.
        // No shipped preset enables both deferred proofs and Tier 3.
        std::map<const tier2::Region*, std::unique_ptr<tier3::Program>> versions;
    };
    std::map<std::pair<std::uint32_t, tier3::LoopSite>, unsigned> tier3_preflight_failures_;
    std::map<std::uint32_t, CheckedNativeLoops> tier3_checked_loops_;
    const tier2::Region* tier3_plan_region_ = nullptr;
    BlockPlan* tier3_plan_ = nullptr;
    tier3::Context tier3_context_;
    NativeCounts native_counts_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> native_deopts_;
    // Native code (src/jit): whether regions run it, the context it reads
    // and writes, and an exception a helper caught, rethrown when the code
    // returns.
    bool jit_ = false;
    jit::Context jit_context_;
    std::exception_ptr region_exception_;
#endif
    // NEURA_TIER_CHECK=1: the heap and global writes of state operations,
    // in order, while a region and its tier-1 replay run.
    std::vector<HeapWrite>* heap_log_ = nullptr;
    TierLanes tier_lanes_ = TierLanes::None;
    const BlockPlan* tier_plan_ = nullptr;
    std::vector<std::uint64_t> tier_inputs_;
    std::vector<std::uint64_t> tier_outputs_;
    std::vector<std::uint64_t> tier_registers_;
    std::vector<WireSource> wire_sources_;
    std::optional<Event> finished_;
    std::optional<Pending> pending_;
    // pending_ is a started host request (NVR 1.14) whose service does not
    // overlap: complete() fills its record, not a frame.
    bool pending_started_ = false;
    std::uint64_t sequence_ = 0;
    std::uint64_t steps_ = 0;
    // A parallel item that trips its own function's budget keeps its trap
    // location even when the parent also limited the item's total steps.
    bool call_limit_trap_ = false;
    // NEURA_TIER_CHECK=2 (tier_shadow.inc): the shadow and the oracle's
    // records, and whether this state is itself a shadow. The shadow is
    // destroyed before the tier cache it shares.
    bool shadow_role_ = false;
    std::unique_ptr<Shadow> shadow_;
#ifndef NEURA_WASM_RUNTIME
    bool tier3_full_frames_ = true;
#ifdef NEURA_TEST_FRAME_HOOKS
    bool frame_replay_ = false;
    unsigned frame_replay_reports_ = 0;
    unsigned frame_replay_entry_reports_ = 0;
    std::uint64_t frame_replay_events_ = 0;
    std::uint64_t frame_replay_omitted_ = 0;
#endif
#endif
};

// The frame at `index` and its callers; `top_block`, when given, is the
// block shown for that frame instead of the one it resumes at.
std::string Execution::State::frame_text(const FrameStack& stack, std::size_t index, std::uint32_t top_block) const {
    const auto& frame = stack.header(index);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> frames;
    for (auto at = index + 1; at-- > 0;) frames.emplace_back(stack.header(at).function, stack.header(at).block);
    if (top_block != nvr::absent) frames.front().second = top_block;
    const auto location = frame_location(image_, frames);
    std::string name;
    if (names_ && frame.function < names_->functions.size() && !names_->functions[frame.function].empty()) {
        name = names_->functions[frame.function];
    }
    if (!location.at) {
        return name + (name.empty() ? "" : " at ") + "function " + std::to_string(frame.function) + " block " +
               std::to_string(frames.front().second);
    }
    const auto suffix = location_suffix(location);
    // Without a name the location stands alone: "path:line:column", or
    // "called from path:line:column".
    return name.empty() ? suffix.substr(location.caller ? 1 : 4) : name + suffix;
}

// The block a parked task's innermost frame waits in, for a task parked in
// a select: its frame already names the block it resumes at, which binds
// the committed arm's result on the arm's line, and the block of the select
// is the statement's own. Absent for the other states, whose frame is shown
// where it resumes.
std::uint32_t Execution::State::waiting_block(const Task& task) const {
    return task.state == TaskState::Selecting ? task.fault_block : nvr::absent;
}

std::string Execution::State::wait_text(std::uint64_t id, const Task& task) const {
    const auto channel_text = [&](std::uint64_t object, bool sending) {
        const auto found = scheduler_->channels.find(object);
        if (found == scheduler_->channels.end()) return std::string("a closed channel");
        const auto& state = found->second;
        return "channel " + std::to_string(state.number) + " (" + std::to_string(state.buffer.size()) + " of " +
               std::to_string(state.capacity) + " queued, " +
               (sending ? std::to_string(state.receivers.size()) + " receivers waiting"
                        : std::to_string(state.senders.size()) + " senders waiting") +
               (state.closed ? ", closed)" : ")");
    };
    const auto timer_text = [&](std::uint64_t object) {
        const auto found = scheduler_->timers.find(object);
        return found == scheduler_->timers.end() ? std::string("a timer") : "timer " + std::to_string(found->second.number);
    };
    switch (task.state) {
    case TaskState::Running:
        return pending_ ? "parked: host request " + std::to_string(sequence_ - 1) : std::string("running");
    case TaskState::Runnable:
        return "runnable";
    case TaskState::Joining:
        return "parked: join of task " + std::to_string(task.plain_join_child());
    case TaskState::LeavingScope: {
        const auto live = task.scopes.empty() ? 0 : task.scopes.back().live_children;
        return "parked: scope exit, waiting for " + std::to_string(live) + (live == 1 ? " task" : " tasks");
    }
    case TaskState::Finished:
        return id == 0 ? "finished" : "finished, result not yet released";
    case TaskState::Sending:
        return "parked: send on " + channel_text(task.waiting_for, true);
    case TaskState::Receiving:
        return "parked: receive on " + channel_text(task.waiting_for, false);
    case TaskState::TimerWait:
        return "parked: " + timer_text(task.waiting_for);
    case TaskState::Selecting: {
        std::string text = "parked: select of";
        for (std::size_t arm = 0; arm < task.select.size(); ++arm) {
            const auto& entry = task.select[arm];
            text += arm == 0 ? " " : ", ";
            switch (entry.kind) {
            case nvr::SelectArm::Receive: text += "receive on " + channel_text(entry.handle, false); break;
            case nvr::SelectArm::Send: text += "send on " + channel_text(entry.handle, true); break;
            case nvr::SelectArm::Join: text += "join of task " + std::to_string(entry.handle); break;
            case nvr::SelectArm::Timer: text += timer_text(entry.handle); break;
            case nvr::SelectArm::Request:
                text += entry.handle == 0 ? std::string("a taken request")
                                          : "started host request " + std::to_string(entry.handle - 1);
                break;
            }
        }
        return text;
    }
    case TaskState::GuardWait: {
        const auto found = scheduler_->guards.find(task.waiting_for);
        if (found == scheduler_->guards.end()) return "parked: a guard";
        return "parked: guard " + std::to_string(found->second.number) + " (held by task " +
               std::to_string(found->second.holder) + ")";
    }
    case TaskState::HostWait: {
        if (task.started_wait) {
            const auto found = scheduler_->started.find(task.waiting_for);
            const auto cancel = found != scheduler_->started.end() && found->second.cancel_sent;
            const auto name = found != scheduler_->started.end() ? image_.imports[found->second.import].name
                                                                  : std::string();
            return "parked: started host request " + std::to_string(task.waiting_for) + " " + name +
                   (cancel ? ", cancel requested" : "");
        }
        const auto& import = image_.imports[task.pending.import];
        return "parked: host request " + std::to_string(task.waiting_for) + " " + import.name +
               (task.cancel_sent ? ", cancel requested" : "");
    }
    }
    return "unknown";
}

// The cancellation a task's context carries, or nothing.
std::string Execution::State::cancellation_text(const Task& task) const {
    for (auto id = task.context; id != 0;) {
        const auto found = scheduler_->scopes.find(id);
        if (found == scheduler_->scopes.end()) break;
        if (found->second.cancelled) {
            return "cancellation: requested at tick " + std::to_string(found->second.cancelled_tick) +
                   (found->second.deadline_passed ? ", deadline passed" : "");
        }
        id = found->second.parent;
    }
    return {};
}

DebugValue Execution::State::debug_value(std::uint32_t index, std::uint64_t bits,
                                               bool initialized) const {
    DebugValue value{index, bits, initialized, {}, 0};
    if (!initialized) { value.text = "<uninitialized>"; return value; }
    if (index >= image_.types.size()) { value.text = "<invalid type>"; return value; }
    const auto& value_type = image_.types[index];
    if (!nvr::is_reference(value_type.kind)) {
        value.text = value_type.kind == nvr::TypeKind::Void ? "void" : scalar_text(value_type, bits);
        return value;
    }
    if (bits == 0) { value.text = "nil"; return value; }
    const auto entry = heap_.find(bits);
    if (!entry) { value.text = "<released reference>"; return value; }
    switch (heap_.kind(entry)) {
    case EntryKind::Text: {
        // Keep large strings and binary bytes out of every stack snapshot.
        value.text = "\"";
        auto limit = std::min<std::size_t>(heap_.text(entry).size(), 512);
        while (limit != 0 && limit < heap_.text(entry).size() &&
               (static_cast<unsigned char>(heap_.text(entry)[limit]) & 0xc0U) == 0x80U) --limit;
        for (std::size_t i = 0; i < limit; ++i) {
            const auto c = static_cast<unsigned char>(heap_.text(entry)[i]);
            if (c == '\n') value.text += "\\n";
            else if (c == '\r') value.text += "\\r";
            else if (c == '\t') value.text += "\\t";
            else if (c == '"' || c == '\\') { value.text += '\\'; value.text += static_cast<char>(c); }
            else if (c >= 32) value.text += static_cast<char>(c);
            else {
                constexpr char digits[] = "0123456789abcdef";
                value.text += "\\u00";
                value.text += digits[c >> 4];
                value.text += digits[c & 15];
            }
        }
        value.shortened = limit < heap_.text(entry).size();
        if (value.shortened) value.text += "…";
        value.text += '"';
        break;
    }
    case EntryKind::Bytes:
        value.text = "bytes[" + std::to_string(heap_.text(entry).size()) + "]";
        value.children = heap_.text(entry).size();
        break;
    case EntryKind::Array:
    case EntryKind::List:
        {
            const auto* fields = aggregates_ ? nvr::collection_components(image_, heap_.type(entry)) : nullptr;
            const auto elements = fields ? heap_.length(entry) / fields->size() : heap_.length(entry);
            value.text = std::string(heap_.kind(entry) == EntryKind::Array ? "array[" : "list[") +
                         std::to_string(elements) + "]";
            value.children = elements;
        }
        break;
    case EntryKind::Object:
        value.layout = heap_.type(entry);
        value.text = "object @" + std::to_string(bits);
        value.children = heap_.field_count(entry);
        break;
    }
    // An entry of a storage region (NVR 1.7) shows as a heap entry does,
    // marked with its region's token while its task is the running one.
    if (heap_.in_region(entry)) {
        const auto owner = owning_region(bits);
        value.text += owner < frames_.regions.size()
                          ? " [region " + std::to_string(frames_.regions[owner].token) + "]"
                          : std::string(" [region]");
    }
    return value;
}

std::vector<DebugValue> Execution::State::debug_children(std::uint32_t index, std::uint64_t handle,
                                                         std::size_t start, std::size_t count) const {
    std::vector<DebugValue> values;
    if (index >= image_.types.size() || !nvr::is_reference(image_.types[index].kind) || handle == 0) return values;
    const auto entry = heap_.find(handle);
    if (!entry) return values;
    count = std::min<std::size_t>(count, 1000);
    if (heap_.kind(entry) == EntryKind::Object) {
        const auto& fields = image_.layouts[heap_.type(entry)].fields;
        const auto end = start + std::min(count, fields.size() - std::min(start, fields.size()));
        for (auto i = start; i < end; ++i) values.push_back(debug_value(fields[i], heap_.field(entry, static_cast<std::uint32_t>(i)), heap_.initialized(entry, static_cast<std::uint32_t>(i))));
    } else if (heap_.kind(entry) == EntryKind::Array || heap_.kind(entry) == EntryKind::List) {
        const auto element = image_.types[heap_.type(entry)].reference;
        if (const auto* fields = nvr::aggregate_components(image_, element)) {
            // Each element is one group of its components, shown as text.
            const auto elements = heap_.length(entry) / fields->size();
            const auto last = start + std::min(count, elements - std::min(start, elements));
            const auto layout = image_.types[element].reference;
            const auto& names = layout_names();
            const bool reference = layout < names.size() && names[layout] == "$reference" && fields->size() == 2 &&
                                   image_.types[fields->front()].kind == nvr::TypeKind::Object &&
                                   image_.types[fields->back()].kind == nvr::TypeKind::Unsigned &&
                                   image_.types[fields->back()].width == 32;
            for (auto i = start; i < last; ++i) {
                if (reference) {
                    auto value = debug_value(fields->front(), heap_.element(entry, 2 * i), true);
                    const auto policy = static_cast<std::uint32_t>(heap_.element(entry, 2 * i + 1));
                    if (value.bits == 0 && policy != 0) value.text += " (policy " + policy_name(policy) + ")";
                    values.push_back(std::move(value));
                    continue;
                }
                std::string text = "(";
                std::vector<DebugValue> components;
                for (std::size_t c = 0; c < fields->size(); ++c) {
                    components.push_back(debug_value((*fields)[c], heap_.element(entry, i * fields->size() + c), true));
                    text += (c == 0 ? "" : ", ") + components.back().text;
                }
                values.push_back(DebugValue{element, 0, true, text + ")", 0});
                values.back().components = std::move(components);
            }
            return values;
        }
        const auto end = start + std::min(count, heap_.length(entry) - std::min(start, heap_.length(entry)));
        // Collections are initialized atomically at allocation; only object
        // fields carry per-cell initialized flags.
        for (auto i = start; i < end; ++i) values.push_back(debug_value(element, heap_.element(entry, i), true));
    } else if (heap_.kind(entry) == EntryKind::Bytes) {
        std::uint32_t byte_type = nvr::absent;
        for (std::uint32_t i = 0; i < image_.types.size(); ++i)
            if (image_.types[i].kind == nvr::TypeKind::Unsigned && image_.types[i].width == 8) { byte_type = i; break; }
        const auto end = start + std::min(count, heap_.text(entry).size() - std::min(start, heap_.text(entry).size()));
        for (auto i = start; i < end; ++i) {
            const auto bits = static_cast<unsigned char>(heap_.text(entry)[i]);
            values.push_back(DebugValue{byte_type, bits, true, std::to_string(bits), 0});
        }
    }
    return values;
}

DebugPosition Execution::State::debug_position() const {
    if (frames_.empty()) return {};
    const auto& frame = frames_.header(frames_.size() - 1);
    return DebugPosition{scheduler_ ? scheduler_->current : 0, frame.function, frame.block, frames_.size()};
}

DebugSnapshot Execution::State::debug_snapshot() const {
    DebugSnapshot snapshot;
    snapshot.current_task = scheduler_ ? scheduler_->current : 0;
    const auto copy_frames = [&](const FrameStack& stack) {
        std::vector<DebugFrame> result;
        result.reserve(stack.size());
        for (auto depth = stack.size(); depth-- > 0;) {
            const auto& frame = stack.header(depth);
            DebugFrame copied{frame.function, frame.block, {}};
            const auto& types = image_.functions[frame.function].frame_types;
            for (std::size_t i = 0; i < types.size(); ++i)
                copied.slots.push_back(debug_value(types[i], stack.slots(depth)[i], stack.initialized(depth)[i] != 0));
            result.push_back(std::move(copied));
        }
        return result;
    };
    if (scheduler_) {
        for (const auto& [id, task] : scheduler_->tasks) {
            if (task.state == TaskState::Finished) continue;
            const auto& stack = id == scheduler_->current && task.state == TaskState::Running
                ? frames_ : visible_suspended_frames(id, task);
            snapshot.threads.push_back(DebugThread{id, wait_text(id, task), copy_frames(stack)});
        }
    } else {
        snapshot.threads.push_back(DebugThread{0, "running", copy_frames(frames_)});
    }
    for (std::size_t i = 0; i < globals_.size(); ++i)
        snapshot.globals.push_back(debug_value(image_.globals[i].type, globals_[i], global_initialized_[i] != 0));
    return snapshot;
}

std::string Execution::State::dump_tasks(TaskDumpFormat format) const {
    if (!scheduler_) return {};
    std::map<std::uint64_t, std::vector<std::uint64_t>> children;
    for (const auto& [id, task] : scheduler_->tasks) {
        if (id != 0) children[task.parent].push_back(id);
    }
    const auto stack_of = [&](std::uint64_t id, const Task& task) -> const FrameStack& {
        return id == scheduler_->current && task.state == TaskState::Running
            ? frames_ : visible_suspended_frames(id, task);
    };
    if (format == TaskDumpFormat::Json) {
        const auto quoted = [](const std::string& text) {
            std::string out = "\"";
            for (const char c : text) {
                if (c == '"' || c == '\\') {
                    out += '\\';
                    out += c;
                } else if (static_cast<unsigned char>(c) < 0x20) {
                    constexpr std::string_view hex = "0123456789abcdef";
                    out += "\\u00";
                    out += hex[(c >> 4) & 15];
                    out += hex[c & 15];
                } else {
                    out += c;
                }
            }
            return out + '"';
        };
        std::string out = "{\"tasks\":[";
        bool first = true;
        for (const auto& [id, task] : scheduler_->tasks) {
            if (!first) out += ',';
            first = false;
            out += "{\"id\":" + std::to_string(id);
            out += ",\"parent\":" + (id == 0 ? std::string("null") : std::to_string(task.parent));
            out += ",\"spawned_at\":" +
                   (id == 0 ? std::string("null") : quoted(task_location(task.spawn_function, task.spawn_block)));
            out += ",\"state\":" + quoted(wait_text(id, task));
            if (const auto cancellation = cancellation_text(task); !cancellation.empty()) {
                out += ",\"cancellation\":" + quoted(cancellation);
            }
            out += ",\"stack\":[";
            const auto& stack = stack_of(id, task);
            for (auto index = stack.size(); index-- > 0;) {
                if (index + 1 != stack.size()) out += ',';
                out += quoted(frame_text(stack, index, index + 1 == stack.size() ? waiting_block(task) : nvr::absent));
            }
            out += "]}";
        }
        return out + "]}\n";
    }
    std::string out;
    // The tree is written without recursion: a spawn chain can be as deep
    // as the task limit.
    std::vector<std::pair<std::uint64_t, std::size_t>> pending{{0, 0}};
    while (!pending.empty()) {
        const auto [id, depth] = pending.back();
        pending.pop_back();
        const auto& task = scheduler_->tasks.at(id);
        const std::string indent(2 * depth, ' ');
        out += indent + "task " + std::to_string(id) + "  ";
        out += id == 0 ? std::string("root")
                       : "spawned at " + task_location(task.spawn_function, task.spawn_block);
        out += "  " + wait_text(id, task) + '\n';
        const auto& stack = stack_of(id, task);
        for (auto index = stack.size(); index-- > 0;) {
            out += indent + "    " +
                   frame_text(stack, index, index + 1 == stack.size() ? waiting_block(task) : nvr::absent) + '\n';
        }
        if (const auto cancellation = cancellation_text(task); !cancellation.empty()) {
            out += indent + "    " + cancellation + '\n';
        }
        if (const auto found = children.find(id); found != children.end()) {
            for (auto child = found->second.rbegin(); child != found->second.rend(); ++child) {
                pending.emplace_back(*child, depth + 1);
            }
        }
    }
    return out;
}

#include "hydration.inc"

#ifdef NEURA_WASM_RUNTIME
Execution::Reachable Execution::inspect_reachable() {
    Reachable counts{};
    auto& heap = state_->heap_;
    state_->mark_reachable({}, nullptr);
    heap.inspect_marks([&](Heap::Ref ref, bool first) {
        ++counts.handles;
        if (!first) return;
        counts.cells += heap.cells(ref);
        if (heap.kind(ref) == EntryKind::Text) counts.text_bytes += heap.text(ref).size();
    });
    return counts;
}

void Execution::read_tier_counts(TierStatistics& stats) const {
    // The browser requests statistics while the run is live. Its cache
    // receives these counters only at destruction.
    stats.steps = state_->tier_steps_;
    stats.region_counts = state_->region_counts_;
}
#endif

Execution::Execution(const nvr::Image& image, std::span<const std::string> arguments, RunLimits limits)
    : state_(std::make_unique<State>(image, arguments, limits)) {}

Execution::Execution(const nvr::Image& image, std::span<const std::string> args, RunLimits limits,
                     ResidentSpawnAuthority& replay)
    : state_(std::make_unique<State>(image, args, limits, std::nullopt, &replay)) {}

Execution::Execution(const nvr::Image& image, std::span<const std::string> args, RunLimits limits,
                     ResidentFifoAuthority& replay)
    : state_(std::make_unique<State>(image, args, limits, std::nullopt, nullptr, &replay)) {}

ResidentSpawnCut Execution::resident_spawn_cut() const { return state_->resident_spawn_cut(); }

Execution::Execution(const nvr::Image& image, std::uint32_t entry, std::span<const std::string> arguments,
                     RunLimits limits)
    : state_(std::make_unique<State>(image, arguments, limits, entry)) {}

Execution::Execution(const nvr::Image& image, std::uint32_t function, std::span<const std::uint64_t> arguments,
                     RunLimits limits)
    : state_(std::make_unique<State>(image, function, arguments, limits)) {}

Execution::~Execution() = default;

void Execution::validate_entry_arguments(const nvr::Image& image, std::uint32_t entry,
                                          std::span<const std::string> arguments) {
    if (entry >= image.functions.size()) {
        throw std::invalid_argument("entry function " + std::to_string(entry) + " is out of range");
    }
    const auto& function = image.functions[entry];
    bool takes_arguments = function.parameter_count == 1;
    if (takes_arguments) {
        const auto& argument = image.types[function.frame_types[0]];
        takes_arguments = argument.kind == nvr::TypeKind::Array &&
                          image.types[argument.reference].kind == nvr::TypeKind::Text;
    }
    if (!takes_arguments || image.types[function.result_type] != nvr::Type{nvr::TypeKind::Signed, 32}) {
        throw std::invalid_argument("the entry function must take one UTF-8 text array and return int32");
    }
    validate_utf8_arguments(arguments);
}

void Execution::validate_call_arguments(const nvr::Image& image, std::uint32_t function,
                                         std::span<const std::uint64_t> arguments) {
    if (function >= image.functions.size()) {
        throw std::invalid_argument("function " + std::to_string(function) + " is out of range");
    }
    const auto& callee = image.functions[function];
    if (arguments.size() != callee.parameter_count) {
        throw std::invalid_argument("expected " + std::to_string(callee.parameter_count) + " argument(s)");
    }
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto& t = image.types[callee.frame_types[i]];
        const bool scalar = t.kind == nvr::TypeKind::Bool || t.kind == nvr::TypeKind::Signed ||
                            t.kind == nvr::TypeKind::Unsigned || t.kind == nvr::TypeKind::Float ||
                            t.kind == nvr::TypeKind::BFloat;
        const auto width = t.kind == nvr::TypeKind::Bool ? 1U : t.width;
        if (!scalar || (arguments[i] & ~mask(width)) != 0) {
            throw std::invalid_argument("argument " + std::to_string(i) + " does not match its parameter");
        }
    }
}

void Execution::initialize(FleetHeapCells& heap) { state_->initialize(heap); }

std::optional<Event> Execution::step_with_scratch(std::vector<std::int64_t>& scratch) {
    return state_->step(scratch);
}

std::optional<Event> Execution::begin_prepared_step(std::uint32_t& graph) {
    // The fleet calls only for an admitted, runnable member with no open step.
    if (auto event = state_->begin_active_step<true>()) return event;
    graph = state_->active_block_->graph;
    return std::nullopt;
}

std::optional<Event> Execution::finish_prepared_reference_step(std::vector<std::int64_t>& scratch) {
    return state_->finish_reference_step(scratch, true);
}

std::span<const std::int64_t> Execution::prepared_inputs() {
    return state_->materialize_inputs();
}

Execution::ReferenceRounds Execution::advance_reference_rounds(std::vector<std::int64_t>& scratch,
                                                               std::uint64_t limit) {
    // A round is a block: a region's blocks count one each, and the regions
    // stop at the limit, so the members of a fleet stay in step.
    for (std::uint64_t count = 0; count < limit;) {
        if (state_->tier2_) {
            count += state_->run_regions(limit - count);
            if (count >= limit) break;
        }
        ++count;
        if (auto event = state_->step(scratch)) return {std::move(event), count};
    }
    return {std::nullopt, limit};
}

Event Execution::advance() { return state_->advance(); }
std::optional<Event> Execution::advance_slice(std::uint64_t budget) { return state_->advance_slice(budget); }

std::optional<ResidentScopeStats> Execution::resident_scope_stats() const noexcept {
    return state_->resident_scope_stats();
}
void Execution::attach_resident_requeue_probe(ResidentRequeueProbe& probe) {
#ifdef NEURA_WASM_RUNTIME
    (void)probe;
    throw std::invalid_argument("resident requeue probe requires the native dispatcher");
#else
    state_->attach_resident_requeue_probe(probe);
#endif
}
bool Execution::scoped_host_task_live(std::uint64_t task, std::uint64_t scope) const {
    return state_->scoped_host_task_live(task, scope);
}
std::uint64_t Execution::scoped_host_request_scope(std::uint64_t task, std::uint64_t sequence) const {
    return state_->scoped_host_request_scope(task, sequence);
}
bool Execution::cancel_scoped_host_task(std::uint64_t task, std::uint64_t scope) {
    return state_->cancel_scoped_host_task(task, scope);
}
bool Execution::start_scoped_app_request_budget(std::uint64_t task, std::uint64_t sequence) {
    return reserve_scoped_app_request(task, sequence) == ScopedAppRequestBudget::Granted;
}

Execution::ScopedAppRequestBudget Execution::reserve_scoped_app_request(std::uint64_t task, std::uint64_t sequence) {
    return state_->reserve_scoped_app_request(task, sequence);
}

std::optional<Execution::ScopedAppCredit> Execution::enable_scoped_app_escrow(
        std::uint64_t generation, std::uint64_t credit, std::uint64_t service_reserve,
        std::span<const ScopedAppReceive> receivers) {
    return state_->enable_scoped_app_escrow(generation, credit, service_reserve, receivers);
}

std::optional<Execution::ScopedAppEscrowCut> Execution::scoped_app_escrow_cut() const {
    return state_->scoped_app_escrow_cut();
}
std::optional<Execution::ScopedAppCredit> Execution::renew_scoped_app_credit(
        std::uint64_t generation, std::uint64_t credit, std::span<const ScopedAppReceive> receivers) {
    return state_->renew_scoped_app_credit(generation, credit, receivers);
}

bool Execution::scoped_app_soft_budget_enabled() const { return state_->scoped_app_soft_budget_enabled(); }
bool Execution::cancel_scoped_app_at_budget_checkpoint(std::uint64_t task, std::uint64_t scope, std::uint64_t sequence) {
    return state_->cancel_scoped_app_at_budget_checkpoint(task, scope, sequence);
}
bool Execution::scoped_host_run_failed() const { return state_->scoped_host_run_failed(); }
std::string Execution::dump_tasks(TaskDumpFormat format) const { return state_->dump_tasks(format); }
DebugPosition Execution::debug_position() const { return state_->debug_position(); }
DebugSnapshot Execution::debug_snapshot() const { return state_->debug_snapshot(); }
std::vector<DebugValue> Execution::debug_children(std::uint32_t type, std::uint64_t handle,
                                                  std::size_t start, std::size_t count) const {
    return state_->debug_children(type, handle, start, count);
}

std::uint64_t Execution::peak_tasks() const { return state_->peak_tasks(); }
#ifndef NEURA_WASM_RUNTIME
std::vector<Execution::Tier3Frame> Execution::tier3_frames() const { return state_->tier3_frames(); }
Execution::Tier3Ending Execution::tier3_run(const tier3::Program& program, std::uint32_t entry) {
    return state_->tier3_run(program, entry);
}
std::vector<std::uint64_t> Execution::heap_snapshot() const { return state_->heap_snapshot(); }
#endif
std::uint64_t Execution::tick() const { return state_->tick(); }
std::uint64_t Execution::peak_queued_messages() const { return state_->peak_queued_messages(); }
std::uint64_t Execution::peak_pending_requests() const { return state_->peak_pending_requests(); }
// What enters a run from outside (completions, deliveries, clock readings,
// callbacks) reaches its shadow too (NEURA_TIER_CHECK=2, tier_shadow.inc).
void Execution::deliver(std::uint64_t sequence, const HostCompletion& completion) {
    if (auto* stream = state_->authorize_observable_async_delivery(sequence, completion)) {
        try {
            state_->deliver(sequence, completion);
            if (!stream->failed()) stream->publish_async_completion();
        } catch (...) {
            stream->abandon();
            throw;
        }
        return;
    }
    state_->deliver(sequence, completion);
    if (state_->shadow_) state_->shadow_deliver(sequence, completion);
}
std::size_t Execution::advance_clock(std::int64_t now) {
    const auto expired = state_->advance_clock(now);
    if (state_->shadow_) state_->shadow_advance_clock(now, expired);
    return expired;
}
std::optional<Execution::ObservableDeadlineDebug> Execution::observable_deadline_debug() const {
    return state_->observable_deadline_debug();
}
std::optional<Execution::ObservableReceiverDebug> Execution::observable_receiver_debug(std::uint64_t task) const {
    return state_->observable_receiver_debug(task);
}
std::optional<Execution::ObservableHostWaitDebug> Execution::observable_host_wait_debug(std::uint64_t id,
                                                                                         std::uint64_t sequence) const {
    return state_->observable_host_wait_debug(id, sequence);
}
std::vector<TaskSiteProfile> Execution::task_profile() const { return state_->task_profile(); }
std::string Execution::location(std::uint32_t function, std::uint32_t block) const {
    return state_->location(function, block);
}

std::optional<Event> Execution::begin_step(GraphStep& step) {
    if (state_->limits_.observable_stream && state_->limits_.observable_stream->allows_async_checkpoint())
        state_->unsupported_observable("mixed async checkpoint requires whole reference or slice advancement");
    auto event = state_->begin_step(step);
    if (event && state_->shadow_) state_->shadow_event(*event);
    return event;
}

std::optional<Event> Execution::finish_step(std::span<const std::int64_t> outputs) {
    auto event = state_->finish_step(outputs);
    if (event && state_->shadow_) state_->shadow_event(*event);
    return event;
}

Event Execution::fail_step(std::size_t node) {
    auto event = state_->fail_step(node);
    if (state_->shadow_) state_->shadow_event(event);
    return event;
}

void Execution::complete(const HostCompletion& completion) {
    state_->complete(completion);
    if (state_->shadow_) state_->shadow_complete(completion);
}

std::optional<HostValue> Execution::invoke_callback(std::string_view name, std::uint32_t version,
                                                    const std::vector<HostValue>& arguments,
                                                    const HostHandler& host, std::optional<std::uint64_t> step_budget) {
    if (state_->shadow_) return state_->shadow_invoke_callback(name, version, arguments, host, step_budget);
    return state_->invoke_callback(name, version, arguments, host, step_budget);
}

std::uint64_t Execution::steps() const { return state_->steps(); }
std::uint64_t Execution::live_heap_cells() const { return state_->live_heap_cells(); }
std::uint64_t Execution::peak_heap_cells() const { return state_->peak_heap_cells(); }
std::uint64_t Execution::collections() const { return state_->collections(); }
std::uint64_t Execution::next_collection() const { return state_->next_collection(); }
std::uint64_t Execution::soft_evictions() const { return state_->soft_evictions(); }
std::uint64_t Execution::text_allocations() const { return state_->text_allocations(); }
std::uint64_t Execution::text_bytes_copied() const { return state_->text_bytes_copied(); }
std::uint64_t Execution::live_stack_cells() const { return state_->live_stack_cells(); }
std::uint64_t Execution::peak_stack_cells() const { return state_->peak_stack_cells(); }
std::vector<Execution::HeapEntryWidth> Execution::heap_entry_widths() const { return state_->heap_entry_widths(); }
const std::vector<std::uint64_t>& Execution::function_steps() const { return state_->function_steps(); }

#ifndef NEURA_WASM_RUNTIME
std::int64_t SteadyTaskClock::now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void SteadyTaskClock::wait_until(std::int64_t deadline) {
    const auto remaining = deadline - now();
    if (remaining > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(remaining));
}

RunResult run(const nvr::Image& image, const Bindings& bindings, std::span<const std::string> arguments,
              RunLimits limits, TaskClock* clock) {
    std::uint64_t requests = 0;
    if (!image.transferable_layouts) {
        // An image without tasks answers every request before it continues.
        // One that imports a service with background work advances in
        // slices while that work is live and runs it between them
        // (docs/runtime/NVM.md, "Background work"). Its Tier 3 code keeps
        // full frames, the variant whose stops at a finite allowance the
        // shadow oracle already exercises; every other image runs as before.
        Execution execution(image, arguments, limits);
        const bool background = imports_background_work(bindings);
        if (!background) execution.state_->allow_sparse_frames();
        detail::ServiceCallbacks callbacks(execution, bindings, requests);
        SteadyTaskClock steady;
        PendingRequests servicing(clock ? *clock : steady);
        if (background) {
            for (const auto* service : bindings.services) {
                if (service) servicing.add_background(service->background());
            }
        }
        for (;;) {
            std::optional<Event> next;
            if (background && servicing.background_live()) {
                next = execution.advance_slice(service_steps);
                if (!next) {
                    servicing.service();
                    continue;
                }
            } else {
                next = execution.advance();
            }
            const auto event = std::move(*next);
            if (event.kind == Event::Kind::HostRequest) {
                execution.complete(callbacks.serve(event.request));
            } else {
                return detail::finished_result(execution, event, requests);
            }
        }
    }
    SteadyTaskClock steady;
    if (!clock) clock = &steady;
    const auto modes = host_modes_for(image, bindings);
    if (!limits.host_modes) limits.host_modes = &modes;
    Execution execution(image, arguments, limits);
    detail::ServiceCallbacks callbacks(execution, bindings, requests);
    DriveHooks hooks;
    hooks.serve = [&](const Event& event) { return callbacks.serve(event.request); };
    hooks.issued = [&](const Event&, bool) { ++requests; };
    const auto last = drive(execution, bindings, *clock, hooks);
    return detail::finished_result(execution, last, requests);
}
#endif

} // namespace neura::nvm
