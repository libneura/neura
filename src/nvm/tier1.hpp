#pragma once

#include "jit/jit.hpp"
#include "lift/hints.hpp"
#include "lift/lift.hpp"
#include "lift/lowered_block.hpp"
#include "nvr/format.hpp"
#include "nvr/image.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace neura::nvm {

namespace tier2 {
struct Region;
}
namespace tier3 {
struct Program;
struct EntryWork;
struct WaitingGraphs;
struct DispatchRecord;
struct LoopSite;
enum class LeftOut : std::uint8_t;
enum class Variant : std::uint8_t;
}

// Tier 1 of the executor (docs/runtime/NVM.md, "Execution tiers"): blocks
// whose graphs are proven to compute typed operations run as native 64-bit
// code. Which blocks run lifted never changes what a run does, only how fast
// it runs, so the choices below (thresholds, the time budget, and races
// between threads lifting the same block) affect timing and the statistics
// alone.
struct TierOptions {
    // The browser uses the portable function programs without tier 3.
    // The browser runtime itself reads no tier settings from the environment.
    static TierOptions browser() {
        TierOptions options;
        options.programs = Programs::On;
        options.tier3 = Tier3::Off;
        options.defer_proofs = true;
        options.attempt_work = std::uint64_t{1} << 19;
        options.attempt_search = std::chrono::milliseconds(2);
        return options;
    }

    // Count and queue due blocks during execution. Only the embedder's
    // explicit idle callback may perform work on the queue.
    bool defer_proofs = false;
    // Threads that take the queued blocks and prove them while the run goes
    // on; 0 proves a block where it becomes due, on the thread that runs it.
    // With helpers a block that becomes due is queued, runs on tier 0 until a
    // helper has settled it, and several are proved at once; a function's
    // program is formed once the proofs of its blocks have ended, the
    // forming thread taking queued attempts itself meanwhile. Which
    // executions of a block run lifted then depends on the clock, as with a
    // cache that parallel workers share: that changes how fast a run is and
    // what the statistics of the tiers count, never what the run does. The
    // cache starts a helper when a block is queued and none is free, and its
    // destructor waits for the attempts under way. Not with defer_proofs,
    // and not in a process that forks while the cache lives.
    std::uint32_t proof_helpers = 0;

    // Executions of a block with a LIFT hint before the hint is proven, and
    // of a block without one before its form is searched for, counted over
    // every run that shares the cache (the tests of `neura test`, the
    // members of a fleet or of `run --each`, and parallel items). Proving a
    // hint (regenerating the block and the unrefined overflow analysis)
    // takes well under a millisecond for most graphs, so a hint is proven
    // early, while a block that runs only once or a few times, as start-up
    // code does, is not proven at all.
    std::uint32_t hint_after = 4;
    std::uint32_t search_after = 2000;
    // What lifting a block may cost: at least `minimum_proof_work` (about
    // 16 ms, which settles the refined analysis of a binary64 multiply or
    // divide graph at the first attempt), and beyond that in proportion to
    // the time the block has already spent on tier 0 (about 1.6 ns per
    // graph edge per step): the refined overflow analysis may spend about
    // twice that, and a search an eighth. When an attempt runs out, the
    // block is tried again once it has run eight times as often, with eight
    // times the allowance.
    //
    // The overflow analysis counts its work in units of about 15 ns
    // (lift/overflow.hpp): one unit per `steps_per_work` edge-steps. A
    // search is given `search_picoseconds` of wall time per edge-step.
    std::uint64_t steps_per_work = 4;
    std::uint64_t minimum_proof_work = std::uint64_t{1} << 20;
    std::uint64_t search_picoseconds = 200;
    // Wall time the searches of one image may take in total.
    std::chrono::milliseconds search_budget{250};
    // Bounds on one attempt, so that an idle proof stays a short task on a
    // browser's main thread (Apps030.md, budget B-W7): the overflow analysis
    // gets at most `attempt_work` units, and a search at most
    // `attempt_search` of wall time. A block whose proof needs more work
    // than one attempt allows is settled unlifted; a search cut short is
    // tried again while the image's search budget lasts. Zero: unbounded.
    std::uint64_t attempt_work = 0;
    std::chrono::milliseconds attempt_search{0};
    // Tier 2: arrivals of the dispatcher at a lifted block, counted over
    // every run sharing the cache, before a region is formed there. While
    // blocks the region would reach are still being lifted, formation waits
    // (twice the arrivals each time) until `region_patience` times this;
    // a region formed without them is formed again later.
    std::uint32_t region_after = 1000;
    std::uint32_t region_patience = 8;
    // Function programs (tier2.hpp, Region::program): formed in place of
    // regions when this is On, or when it is Environment (the default) and
    // NEURA_TIER_PROGRAMS=1 is set. Off keeps regions whatever the
    // environment says. When a function's program is formed, at most
    // `program_proofs` of its hinted blocks that were never tried are
    // proven then, so that blocks which have not run yet are not left out.
    enum class Programs : std::uint8_t { Environment, Off, On };
    Programs programs = Programs::Environment;
    std::uint32_t program_proofs = 32;
    // Programs are compiled for the region check of NEURA_TIER_CHECK=1:
    // calls and returns as deoptimizations (set from the environment).
    bool checkable = false;
    // Tier 3 (tier3.hpp): function programs are turned into native programs
    // once their checkpoints have been reached `native_after` times,
    // counted over every run sharing the cache. Interp runs the IR on the IR
    // interpreter; Native gives native programs machine code where tier 3
    // has a code generator (src/jit/tier3_native.hpp), which runs with native
    // code enabled (--jit not off), the IR interpreter elsewhere. Both form
    // function programs whatever NEURA_TIER_PROGRAMS says. Environment (the
    // default) reads NEURA_TIER3 ("interp", "native", else off).
    enum class Tier3 : std::uint8_t { Environment, Off, Interp, Native };
    Tier3 tier3 = Tier3::Environment;
    std::uint32_t native_after = 1000;
    // The most IR instructions the specialized loop graphs of a cache may
    // hold while they wait for their machine code (tier3::WaitingGraphs):
    // about 256 bytes each.
    std::uint64_t waiting_graph_instructions = std::uint64_t{1} << 15;
    // The most memory the machine code of a cache may map: its native
    // programs with the code of all their entries, and its regions. Once some
    // code does not fit, no more is made; what has none runs in the tiers below.
    std::uint64_t native_code_bytes = std::uint64_t{64} << 20;
    // Whether tier 3's passes (tier3_passes.cpp) run on a built program;
    // NEURA_TIER3_PASSES=0 turns them off whatever this says. A test turns
    // them off to compare a run with and without.
    bool native_passes = true;
    // Whether the standard variant of a native program inlines calls
    // (tier3_inline.cpp). A test turns it off to compare a run with and
    // without.
    bool native_inlining = true;
    // Whether a counted loop of a native program runs its turns against a
    // bound in place of its head's Budget (tier3_chunk.cpp);
    // NEURA_EXPERIMENT_LOOP_BOUNDS=1 turns it on whatever this says. Off: a
    // loop of a few turns is slower for it (docs/runtime/NVM.md).
    bool loop_bounds = false;
    // Whether runs aggregate per-run step/region/native counters into this
    // cache. False on shared high-concurrency server caches that never print
    // --tier-stats, eliminating cross-core mutex contention per request.
    bool record_statistics = true;
};

// Steps of one execution by how the block was evaluated. `lifted` ran a
// proven lowered block; `wired` and `empty` are blocks whose graphs have no
// neurons (outputs that are input lanes, or no outputs at all), which need
// no proof; `declined` were lowered blocks that left the step to the
// reference evaluator; `reference` is every other step.
struct TierSteps {
    std::uint64_t lifted = 0;
    std::uint64_t wired = 0;
    std::uint64_t empty = 0;
    std::uint64_t declined = 0;
    std::uint64_t reference = 0;
    // Steps run inside tier-2 regions (not counted above).
    std::uint64_t region = 0;
    // Steps a kernel call charged for itself (Machine::charge_kernel_steps),
    // which the block that called it does not count: they are in the run's
    // step count, and so here, whatever tier ran the call.
    std::uint64_t kernel = 0;
    // Original loop steps charged by managed-list runs.
    std::uint64_t list_run = 0;
};

// Tier 2 events of one execution, by kind. A region is entered, then ends
// by leaving (a continue exit to a block outside it) or by deoptimizing:
// tier 1 then runs the named block. The reasons of deoptimization are the
// budget (the step limit, the scheduler's quantum, or the caller's
// allowance would be reached before the next check), a failed check of a
// lifted operation, an invalid selector, a reference check, a trapping
// inline state operation, and an exit the region does not run (a call,
// return, host request, scheduler operation, trap, or a state operation
// that allocates). A refused entry is one where a slot the region reads
// before writing is not initialized, or the floating-point environment is
// not the default.
struct RegionCounts {
    std::uint64_t entries = 0;
    std::uint64_t leaves = 0;
    std::uint64_t refused = 0;
    std::uint64_t budget = 0;
    std::uint64_t checks = 0;
    std::uint64_t selectors = 0;
    std::uint64_t references = 0;
    std::uint64_t state_traps = 0;
    std::uint64_t exits = 0;
    // Entries that ran the region's native code (the rest ran the region
    // interpreter).
    std::uint64_t native = 0;
    // Function programs: calls and returns run inside a program, and faults
    // of a call that became the run's trap there.
    std::uint64_t calls = 0;
    std::uint64_t returns = 0;
    std::uint64_t helpers = 0;
    std::uint64_t traps = 0;
    // Steps run in programs (a part of the steps run in regions).
    std::uint64_t program_steps = 0;
};

// Tier 3 events of one execution (statistics only).
struct NativeCounts {
    std::uint64_t entered = 0;
    std::uint64_t left = 0;
    std::uint64_t refused = 0;
    std::uint64_t budget = 0;
    std::uint64_t checks = 0;
    std::uint64_t guards = 0;
    std::uint64_t loop_preflight_backoffs = 0;
    std::uint64_t osr_entries = 0;
    std::uint64_t selectors = 0;
    std::uint64_t references = 0;
    std::uint64_t state_traps = 0;
    std::uint64_t exits = 0;
    std::uint64_t traps = 0;
    std::uint64_t steps = 0;
    // Kernel exits that native programs ran through the helper (an inline
    // sqrt is no helper).
    std::uint64_t kernel_helpers = 0;
    // Allocations and appends native code made inline, and those it left to
    // the reference state operation (a helper).
    std::uint64_t fast_allocations = 0;
    std::uint64_t fast_appends = 0;
    // Lists that machine code grew into a block at hand
    // (tier3::Context::HeapFunctions::try_grow_list).
    std::uint64_t fast_growths = 0;
    std::uint64_t slow_allocations = 0;
    std::uint64_t slow_appends = 0;
    // Storage region operations made without the frames
    // (tier3::Context::HeapFunctions::region_op).
    std::uint64_t fast_regions = 0;
    // Calls native code made into native callees: entered by the enter
    // helper, and from the callee's cell (tier3::CalleeCell).
    std::uint64_t helper_entries = 0;
    std::uint64_t helper_returns = 0;
    std::uint64_t cell_entries = 0;
    // Of the calls from cells, those made with native frames
    // (on unless NEURA_TIER3_NATIVE_FRAMES=0).
    std::uint64_t native_calls = 0;
    // Host requests served from inside native code.
    std::uint64_t host_calls = 0;
    // Those of them whose request and answer were views (HostService::in_views).
    std::uint64_t host_views = 0;
    // Activations that went on in native code where one before them left,
    // without the dispatcher (State::tier3_go_on). `entered` and `left` do
    // not count them.
    std::uint64_t continued = 0;
    // Runs whose last return native code made.
    std::uint64_t finished = 0;
    // Clock reads of a request made at a Budget without leaving native code
    // (State::tier3_native_renew_room).
    std::uint64_t clock_reads = 0;
};

// The native activations that ended at a block, by a deoptimization or at a
// callee that could not be entered, and the callers each took with it: their
// frames were above the one the activation was entered with, and the
// run enters native code again for each when its callee returns.
struct NativeExit {
    std::uint64_t times = 0;
    std::uint64_t callers = 0;
};
using NativeExits = std::map<std::pair<std::uint32_t, std::uint32_t>, NativeExit>;

struct TierStatistics {
    // Blocks in the image, blocks with a LIFT hint, and blocks with neurons
    // whose lifting was attempted and accepted, by source.
    std::uint64_t blocks = 0;
    std::uint64_t hinted = 0;
    std::uint64_t attempted = 0;
    std::uint64_t lifted_by_hint = 0;
    std::uint64_t lifted_by_search = 0;
    // Hints that failed a proof, and why blocks stayed on tier 0.
    std::uint64_t hints_rejected = 0;
    // Proofs that ran out of work and wait for the block to run more.
    std::uint64_t deferred = 0;
    std::map<std::string, std::uint64_t> rejections;
    // Time spent proving hints and searching, in microseconds.
    std::uint64_t hint_microseconds = 0;
    std::uint64_t search_microseconds = 0;
    TierSteps steps;
    // Steps each block ran on tier 0, by (function, block), and why the
    // block was not lifted: its rejection, or that it was not tried.
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> reference_blocks;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> block_reasons;
    // Tier 2: regions formed (and formed again once more of their blocks
    // were lifted), and why entries did not get one.
    std::uint64_t regions = 0;
    std::uint64_t refreshed = 0;
    std::uint64_t region_blocks = 0;
    std::uint64_t checks_eliminated = 0;
    std::map<std::string, std::uint64_t> region_rejections;
    RegionCounts region_counts;
    // Steps each region ran, by (function, entry), and the exits that ended
    // regions most, by (function, block).
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> region_steps;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> region_deopts;
    // Blocks outside a region that regions left to most, by (function,
    // block).
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> region_leaves;
    // The native code generator (src/jit): the mode of the runs (empty when
    // none ran at tier 2), why it stayed off, the regions compiled and
    // their bytes of code, and the regions it could not compile, by reason:
    // those run on the region interpreter.
    std::string jit_mode;
    std::string jit_off;
    std::uint64_t jit_compiled = 0;
    std::uint64_t jit_bytes = 0;
    std::map<std::string, std::uint64_t> jit_failures;
    // Function programs formed, their blocks, stubs and entries, and why
    // functions got none.
    std::uint64_t programs = 0;
    std::uint64_t program_blocks = 0;
    std::uint64_t program_stubs = 0;
    std::uint64_t program_entries = 0;
    std::map<std::string, std::uint64_t> program_rejections;
    // Tier 3: empty when no run used it; else its back end ("interp", or
    // "native" once a run ran machine code), why a run asking for machine
    // code ran the IR interpreter, the native programs made, their bytes of
    // code, the calls inlined into them and the dispatch sites given class
    // tests, the function programs that got none, and what the runs did in
    // them. A program made in the first run whose start is refused when a run
    // enters there counts as made and as failed: the two do not add up to the
    // programs tried.
    std::string native_mode;
    std::string native_off;
    std::uint64_t native_programs = 0;
    std::uint64_t native_osr_programs = 0;
    std::uint64_t native_bytes = 0;
    std::uint64_t native_inlined = 0;
    std::uint64_t native_class_tests = 0;
    std::uint64_t native_failed = 0;
    std::map<std::string, std::uint64_t> native_rejections;
    // Failed inlining attempts and natural loops LICM left in place, each
    // grouped by the first reason the attempted transformation could not run.
    std::map<std::string, std::uint64_t> native_inline_refusals;
    std::map<std::string, std::uint64_t> native_loop_refusals;
    NativeCounts native;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> native_deopts;
    // By function and block; recorded also when only NEURA_TIER_EXITS asks.
    NativeExits native_exits;
    // The heap checks tier 3's passes removed from the native programs made,
    // by kind (nil, lookup, kind, init, bounds, global), and those they moved
    // out of loops.
    std::map<std::string, std::uint64_t> native_heap_checks;
    std::uint64_t native_heap_hoisted = 0;
    // The counted loops of those programs that got a bound in place of their
    // head's Budget (TierOptions::loop_bounds).
    std::uint64_t native_loop_bounds = 0;
};

class CompileObserver;
struct PreparedPlans;

struct CompileActivity {
    std::uint64_t lifted_attempts;
    std::uint64_t tier2_compiled;
    std::uint64_t tier3_programs;
    std::uint64_t tier3_failed;
    std::uint64_t tier3_lazy_entries;
    std::uint64_t tier3_osr_programs;
    std::uint64_t tier3_bytes;
};

// The lifted blocks of one validated image, shared by every execution of it:
// a run, the members of a fleet, and the worker threads of parallel items.
// Thread-safe. Lowered blocks are immutable once published and live as long
// as the cache.
class TierCache {
public:
    explicit TierCache(const nvr::Image& image, TierOptions options = {});
    // A fresh cache for the same image. Seed only the decoded hints and
    // immutable proven blocks, never counters, regions or dispatch records.
    TierCache(const TierCache& proofs, TierOptions options);
    ~TierCache();
    TierCache(const TierCache&) = delete;
    TierCache& operator=(const TierCache&) = delete;

    const nvr::Image& image() const { return image_; }
    // A number for a run that uses the cache, from 1.
    std::uint64_t next_run() { return runs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    // The steps of a run that ended. Used only for native compilation policy.
    void note_run_steps(std::uint64_t steps) { ended_run_steps_.fetch_add(steps, std::memory_order_relaxed); }
    // Whether a caller of `operations` operations can be compiled again before
    // all calls that it waits for have settled. How often a run makes those
    // calls is not counted. So such builds wait until all of them together
    // are small against the steps that the runs have already taken: about a
    // tenth of their time, whatever the program does afterwards.
    static constexpr std::uint64_t steps_per_rebuilt_operation = 65536;
    bool pays_for_early_rebuild(std::uint64_t operations) const {
        return early_rebuilt_operations_.load(std::memory_order_relaxed) + operations <=
               ended_run_steps_.load(std::memory_order_relaxed) / steps_per_rebuilt_operation;
    }
    const nvr::TypeSystem& type_system() const { return types_; }
    const std::vector<char>& proven_transfers() const { return proven_transfers_; }
    bool has_aggregates() const { return has_aggregates_; }
    const std::vector<std::size_t>& ref_const_indices() const { return ref_const_indices_; }
    const std::vector<std::size_t>& ref_global_indices() const { return ref_global_indices_; }
    const TierOptions& options() const { return options_; }
#ifndef NEURA_WASM_RUNTIME
    // What the machine code of the cache maps.
    const jit::CodeRoom& code_room() const { return *code_room_; }
    // As if other code had taken `bytes`, or had used the room up.
    bool take_code_room_for_testing(std::uint64_t bytes) { return code_room_->take(bytes); }
    void close_code_room_for_testing() { code_room_->take(~std::uint64_t{0}); }
    // What the bound on code that leaves targets out has counted.
    std::uint64_t replaceable_bytes_for_testing() const {
        const std::lock_guard lock(mutex_);
        return replaceable_bytes_;
    }
#endif
    bool hinted(std::uint32_t function, std::uint32_t block) const;
    // Executions of a block with neurons before it is first lifted.
    std::uint64_t threshold(std::uint32_t function, std::uint32_t block) const;

    struct Resolution {
        // The proven block, or null: the block stays on tier 0.
        const lift::LoweredBlock* block = nullptr;
        // False when nothing is decided yet: another thread is lifting the
        // block, or its proof needs more work than `runs` steps allow. Ask
        // again once the block has run `retry_after` times.
        bool settled = true;
        std::uint64_t retry_after = 0;
        // The time this call spent proving a hint (or a form whose proof
        // ran out of work before) and searching, as added to the
        // statistics' proving and searching times.
        std::chrono::steady_clock::duration proving{};
        std::chrono::steady_clock::duration searching{};
    };
    // The lowered form of a block with neurons that has run `runs` times,
    // lifting it now unless that was done or tried before. A failure is
    // remembered and never retried. Blocks that share a graph and a lift key
    // (lift::lift_key) share the result.
    Resolution resolve(std::uint32_t function, std::uint32_t block, std::uint64_t runs);
    // Proves the image's hinted blocks now, in the order of their function
    // and block, each as its first attempt in a run would (the work of a
    // block that has run hint_after times), until `deadline`. For a process
    // that will not run the image itself but hands the cache on, as the
    // server's zygote does to the workers it forks: what it proves depends
    // on the image alone, and how far it gets only on the time allowed,
    // which changes which blocks a later run finds lifted and never what
    // the run does. Returns the number of blocks it settled.
    std::size_t prove_hints(std::chrono::steady_clock::time_point deadline);
    // Decodes every block's plan ahead, for the same kind of process as
    // prove_hints and after it: one that hands the cache on by forking and
    // runs nothing itself. Call it before any run uses the cache, which must
    // not record statistics (those are taken from the plans a run decodes).
    // The plans depend on the image and the cache's options and settled
    // proofs alone. How fast a run is may change, never what it does. Once
    // per cache; a call that fails leaves the cache as it was.
    void prepare_plans();
    // The prepared plans, for the first caller in this process only, or
    // null. A run writes what it learns into its plans, so they serve one
    // run: every later one decodes its own, as without prepared plans. In a
    // forked child the writes stay in the child's copy-on-write pages. A
    // cache seeded from this one has none.
    PreparedPlans* take_prepared_plans() {
        return prepared_plans_ && !prepared_plans_taken_.exchange(true, std::memory_order_acq_rel)
                   ? prepared_plans_.get()
                   : nullptr;
    }
    // The same plans without taking them, for tests.
    const PreparedPlans* prepared_plans() const { return prepared_plans_.get(); }
    // Takes one queued attempt, if any, and returns its wall duration. The
    // embedder calls this between slices when no host work is waiting.
    std::optional<std::chrono::steady_clock::duration> prove_one_idle();
    bool proofs_pending() const;
    // The function and block of the last attempt prove_one_idle took, for
    // the embedder's measurements; nvr::absent twice before the first.
    std::pair<std::uint32_t, std::uint32_t> last_idle_proof() const { return last_idle_proof_; }
    // The settled result of a block, without lifting it.
    Resolution lookup(std::uint32_t function, std::uint32_t block) const;

    // Counts one more execution of a block that is not settled yet.
    std::uint64_t count(std::uint32_t function, std::uint32_t block) {
        return count_of(first_entry_[function] + block).fetch_add(1, std::memory_order_relaxed) + 1;
    }

    // Tier 2. The region entered at a block, formed from the lowered blocks
    // settled so far once the block has had `arrivals` dispatcher arrivals
    // (count_region), or null: no region starts there. Not settled while
    // another thread forms it or while blocks it would reach are still
    // being lifted; ask again after `retry_after` arrivals. A settled
    // region with `retry_after` set was formed while blocks it would reach
    // were still being lifted: asking again at that count may give one
    // formed anew. A published region is immutable and lives as long as
    // the cache.
    struct RegionResolution {
        const tier2::Region* region = nullptr;
        bool settled = true;
        std::uint64_t retry_after = 0;
    };
    RegionResolution region(std::uint32_t function, std::uint32_t block, std::uint64_t arrivals);
    // The function program of `function` (Region::program), formed now that
    // one of its blocks has had `arrivals` dispatcher arrivals, or null: the
    // function's blocks get regions. Settled and pending as for region().
    // Only when TierOptions::programs is set.
    RegionResolution program(std::uint32_t function, std::uint64_t arrivals);
    // The program of a function that has not run often enough for one, for a
    // caller that is compiled now (`form_open`), and whether it can have one:
    // each of its blocks is proved or has a hint, so that the program is
    // whole, and there are at most `max_open_blocks`. The answer is the
    // number of graph nodes still to be proved for it. Tried once. The
    // function stays open until its own code is compiled: callers that kept
    // a call of it are compiled again then, as they are when a function
    // settles by running, which takes fewer calls. One that stops running
    // before that keeps its calls.
    static constexpr std::size_t max_open_blocks = 32;
    std::optional<std::uint64_t> can_form_open(std::uint32_t function);
    const tier2::Region* form_open(std::uint32_t function);
    bool programs() const { return options_.programs == TierOptions::Programs::On; }
    // The program of `function` once it will not be formed again; null
    // before that, and for a function that has none. Takes no lock.
    const tier2::Region* final_program(std::uint32_t function) const {
        const auto* found = fast_programs_[function].load(std::memory_order_acquire);
        return found == no_program() ? nullptr : found;
    }

    // Tier 3 (tier3.hpp). The mode the cache was made with, and the
    // checkpoint arrivals of a program (Region::program_id) counted so far:
    // each Budget a run interprets counts one. The native program of a
    // function program is built, verified, and published the first time the
    // count has reached native_after and some run asks (compile_native); a
    // failure is remembered and never retried. Published programs are
    // immutable and live as long as the cache. There is one native program
    // per program version and variant (tier3::Variant).
    bool native_enabled() const { return options_.tier3 != TierOptions::Tier3::Off && programs(); }
    // Whether native programs get machine code (TierOptions::Tier3::Native
    // where tier 3 has a code generator and executable memory), and why not
    // when Native asked for it.
    bool machine_code() const { return machine_code_; }
    // Whether native tier 3 is on because NEURA_TIER3 is unset, not because
    // it was asked for. A run with native code off (--jit=off, NEURA_JIT=off)
    // then runs as it did before tier 3 (programs_without_tier3()).
    bool tier3_implicit() const { return tier3_implicit_; }
    // Whether function programs form without tier 3 (NEURA_TIER_PROGRAMS=1).
    bool programs_without_tier3() const { return programs_apart_from_tier3_; }
    const std::string& machine_code_off() const { return machine_code_off_; }
    std::uint64_t count_native(std::uint32_t program_id);
    // Whether `program`, at its `arrivals`-th checkpoint arrival (not below
    // native_after), is built now. A program is built once the functions it
    // calls have settled programs of their own, so that the inliner and the
    // class tests of its dispatch sites can use them. It waits for callees
    // that are still warming up, checked every native_after / 8 arrivals, up
    // to the 16 * native_after-th arrival, and stops waiting once none of the
    // unsettled callees has run for two checks in a row (a callee that does
    // not run delays the build by a quarter of native_after arrivals).
    bool native_ready(const tier2::Region& program, std::uint64_t arrivals);
    const tier3::Program* native_code(const tier2::Region& program, tier3::Variant variant) const;
    const tier3::Program* compile_native(const tier2::Region& program, tier3::Variant variant);
    // The code that replaces a program that is often left at one kind of what
    // it leaves out, for every run of this cache: it keeps that kind, and
    // goes on leaving out the other. Null when the program has no native code. Runs
    // in the replaced code go on in it.
    const tier3::Program* retire_call_exits(const tier2::Region& program, tier3::Variant variant, tier3::LeftOut kind);
    // Notes that a run left the code of `function` at something left out, and
    // returns whether all runs together did so too often for their steps, at
    // this kind. An
    // exit costs some hundred steps, and as many of them as here make up for
    // a build. Runs that seldom come to such a call keep the faster code.
    static constexpr std::uint64_t call_exits_for_rebuild = 2048;
    static constexpr std::uint64_t steps_per_call_exit = 4096;
    bool note_call_exit(std::uint32_t function, tier3::LeftOut kind);
    // Whether code built now for a target that a dispatch left out would be
    // worth it. Before the callee's program is settled its calls would stay
    // calls, for as long as a loop goes on in that code. Exits count as
    // arrivals of the callee, so that ends; where the callee has no program or
    // is not known, as many exits in all runs as turn a program native do.
    bool target_ready(const tier2::Region& program, std::uint32_t table, std::uint64_t tag) const;
    bool many_target_exits(std::uint32_t function) const;
    // The native code of `program` without the preflights of `failed`, which
    // failed too often in the calling run (at least one). The cache builds and
    // keeps it for every run, with the checks of all the sites that failed in
    // the function so far: a build has a site the one before it had not, or
    // follows a new build of the program itself, and past a limit of the former
    // one leaves out the preflights of every loop, so their number is bounded.
    // Null code: it could not be built.
    // `ready` is false while another thread builds it.
    struct CheckedCode {
        const tier3::Program* code = nullptr;
        bool ready = true;
    };
    CheckedCode checked_native(const tier2::Region& program, tier3::Variant variant,
                               std::span<const tier3::LoopSite> failed);
    // The slots of the small stack that a spawned task can start with.
    static constexpr std::size_t small_stack_slots = 64;
    // A run's preflights at `site` in `function` failed too often: the runs
    // after it start with the checked code of the function.
    void note_failed_loop(std::uint32_t function, tier3::LoopSite site);
#ifndef NEURA_WASM_RUNTIME
    // Whether every way from a task's entry function to its first wait, or to
    // its end, needs more slots than the small stack has: by the calls the
    // image names on it, each function counted once. How deep a recursion goes
    // is not known here, nor what a virtual call reaches. One way that needs no
    // more is enough to start small: while a task waits, and many may, it holds
    // its stack.
    bool calls_need_more_slots(std::uint32_t entry) const { return !wide_entries_.empty() && wide_entries_[entry]; }
    bool starts_checked(std::uint32_t function) const {
        return checked_starts_[function].load(std::memory_order_relaxed) != 0;
    }
#endif
    // The checked code of `program` for a run that starts with it, and the
    // loops it is for. Null while another thread builds it, and for one run in
    // `checked_start_runs`: it and those after it start with the preflights
    // again, until they fail too often in one of them.
    const tier3::Program* checked_start(const tier2::Region& program, tier3::Variant variant,
                                        std::vector<tier3::LoopSite>& sites);
    // The speculation record of dispatch table `table` of `program`
    // (tier3::DispatchRecord), or null: programs have them only while tier 3
    // is on.
    tier3::DispatchRecord* dispatch_record(const tier2::Region& program, std::uint32_t table) const;
    // A run uses tier 3: with machine code (`machine`), or on the IR
    // interpreter, for `off` when machine code was asked for.
    void note_native(bool machine, const std::string& off);
    // A run made the code of an entry made on first use (tier3::Program::
    // entry), or could not.
    void note_native_entry(const tier3::Program& program, const tier3::EntryWork& work, bool osr);
    // `program`'s start was refused, and with it the program. Where it is
    // still published, the code that it replaced is published again, and
    // without such code the function goes on without native code, as after a
    // build that fails. The statistics count it as failed then, and still as
    // made. Code published since stays, and nothing is counted.
    void withdraw_native(const tier3::Program& program);
    void add_native_events(const NativeCounts& counts,
                           const std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t>& deopts,
                           const NativeExits& exits);
    std::uint64_t count_region(std::uint32_t function, std::uint32_t block) {
        return region_count_of(first_entry_[function] + block).fetch_add(1, std::memory_order_relaxed) + 1;
    }
    std::uint64_t region_threshold(std::uint32_t function, std::uint32_t block) const;
    // A run opened a channel of this capacity. While all of them had none,
    // where each message has a task wait, no program tries a channel operation
    // in place: a refusal costs more than the helper does. A program formed
    // before the first channel is opened, or once one with a buffer is, does.
    // A program is formed once, so one that kept the helper keeps it when a
    // channel with a buffer is opened later. That costs time, never a result.
    void note_channel(std::uint64_t capacity) {
        channels_opened_.fetch_or(capacity == 0 ? unbuffered_channel : buffered_channel, std::memory_order_relaxed);
    }
    bool channels_wait() const { return channels_opened_.load(std::memory_order_relaxed) == unbuffered_channel; }
    // A call from native code found none of `function` and ended a deep chain,
    // whose activations then return one by one: for that loss the call counts
    // as `arrivals` more than its own (State::tier3_chain_lost).
    void credit_region(std::uint32_t function, std::uint64_t arrivals) {
        region_count_of(first_entry_[function]).fetch_add(arrivals, std::memory_order_relaxed);
    }
    // The same for a function whose program has no native code yet, up to the
    // next arrival native_ready looks at.
    void credit_native(std::uint32_t program_id, std::uint64_t arrivals);
    // One block's region steps, deoptimizations and leaves since the last
    // report, for the statistics.
    struct RegionEvents {
        std::pair<std::uint32_t, std::uint32_t> block;
        std::uint64_t steps = 0;
        std::uint64_t deopts = 0;
        std::uint64_t leaves = 0;
    };
    void add_region_events(const RegionCounts& counts, std::span<const RegionEvents> events);

    // The native code of a region (src/jit), compiled when first asked for,
    // or null when it could not be compiled (remembered, and the region
    // runs on the interpreter). Published code is immutable and lives as
    // long as the cache.
    const jit::Program* native(const tier2::Region& region);
    // Records the native-code mode of a run at tier 2, for the statistics.
    void note_jit(jit::Mode mode, const jit::Availability& availability);

    void add_steps(const TierSteps& steps);
    void add_reference_steps(std::uint32_t function, std::uint32_t block, std::uint64_t steps);
    TierStatistics statistics() const;
    CompileActivity compile_activity() const;
    // Set before the cache is used. Null leaves compilation untimed.
    void observe_compilation(CompileObserver* observer) { compile_observer_ = observer; }

private:
    TierCache(const nvr::Image& image, TierOptions options, lift::HintTable hints);
    struct Entry {
        enum class State : std::uint8_t { Unknown, Lifting, Settled };
        State state = State::Unknown;
        std::shared_ptr<const lift::LoweredBlock> lowered;
        // A form whose structural proof held while the overflow analysis ran
        // out of work, and whether it came from the hint.
        std::shared_ptr<const lift::LiftedForm> retry;
        // Bounded attempts (TierOptions::attempt_work): the share of the
        // graph the overflow analysis had settled when the last one ran out.
        double bounded_progress = 0;
        bool from_hint = false;
        // The hint failed a proof; the block may still be searched for.
        bool hint_failed = false;
        bool attempted = false;
        bool queued = false;
        // The count of executions at which to try again: every run sharing
        // the cache waits for it.
        std::uint64_t next_attempt = 0;
    };
    using Key = std::pair<std::uint32_t, std::string>;

    Entry& entry(std::uint32_t function, std::uint32_t block);
    const Entry& entry(std::uint32_t function, std::uint32_t block) const;
    Resolution resolve_now(std::uint32_t function, std::uint32_t block, std::uint64_t runs);

    const nvr::Image& image_;
    nvr::TypeSystem types_;
    std::vector<char> proven_transfers_;
    bool has_aggregates_ = false;
    std::vector<std::size_t> ref_const_indices_;
    std::vector<std::size_t> ref_global_indices_;
    TierOptions options_;
    bool tier3_implicit_ = false;
    bool programs_apart_from_tier3_ = false;
    lift::HintTable hints_;
    std::vector<std::size_t> first_entry_;
    std::shared_ptr<PreparedPlans> prepared_plans_;
    std::atomic<bool> prepared_plans_taken_{false};
    static constexpr std::uint8_t unbuffered_channel = 1, buffered_channel = 2;
    std::atomic<std::uint8_t> channels_opened_{0};
    std::vector<Entry> entries_;
    std::unique_ptr<std::atomic<const lift::LoweredBlock*>[]> fast_lowered_;
    // Counters by a block's entry: how often each block ran (count_of) and
    // how often its region was reached (region_count_of). A worker forked
    // from the server's zygote copies every page it counts in, so each table
    // starts at a page and lies in as few as it can.
    struct alignas(4096) CountPage {
        static constexpr std::size_t size = 4096 / sizeof(std::atomic<std::uint64_t>);
        std::atomic<std::uint64_t> counts[size];
    };
    std::unique_ptr<CountPage[]> counts_, region_counts_;
    std::atomic<std::uint64_t>& count_of(std::size_t entry) const {
        return counts_[entry / CountPage::size].counts[entry % CountPage::size];
    }
    std::atomic<std::uint64_t>& region_count_of(std::size_t entry) const {
        return region_counts_[entry / CountPage::size].counts[entry % CountPage::size];
    }
    mutable std::mutex mutex_;
    struct QueuedProof {
        std::uint32_t function;
        std::uint32_t block;
        std::uint64_t runs;
    };
    std::deque<QueuedProof> proof_queue_;
    // The helpers of TierOptions::proof_helpers: those started, how many of
    // them wait for a queued block, and the cache's end.
    std::vector<std::thread> helpers_;
    std::condition_variable proof_queued_, proof_settled_;
    // With helpers: returns once none of the function's blocks is queued or
    // with a helper, taking the function's queued attempts itself meanwhile.
    void await_proofs(std::uint32_t function);
    // The queue's first attempt, or the first of one function's.
    std::optional<std::chrono::steady_clock::duration> prove_queued(std::uint32_t function);
    // Per function, the attempts queued or taken and not yet ended.
    std::vector<std::uint32_t> pending_proofs_;
    std::size_t idle_helpers_ = 0;
    bool stopping_ = false;
    void proof_helper();
    std::pair<std::uint32_t, std::uint32_t> last_idle_proof_{nvr::absent, nvr::absent};
    // Accepted results by (graph, lift key), and keys whose search failed.
    std::map<Key, std::shared_ptr<const lift::LoweredBlock>> accepted_;
    std::map<Key, std::string> searched_;
    // The keys some thread is lifting now: another block with one of them
    // waits for that result and does not repeat the work beside it.
    std::set<Key> lifting_;
    lift::GraphProofs graph_proofs_;
    // Tier 2, per block: its region, and when to try forming it again.
    struct RegionEntry {
        enum class State : std::uint8_t { Unknown, Forming, Settled };
        State state = State::Unknown;
        std::shared_ptr<const tier2::Region> region;
        std::uint64_t next_attempt = 0;
        // Formed while blocks it would reach were not settled: form it
        // again at `refresh_at` arrivals (at most four times, unless proofs
        // are deferred: see settled_proofs_).
        std::uint64_t refresh_at = 0;
        std::uint32_t refreshes = 0;
        bool refreshing = false;
        // Deferred proofs: settled_proofs_ of the function when this
        // program was formed.
        std::uint64_t formed_after = 0;
        // Formed by form_open, and the function's own code was not compiled
        // since; and whether form_open was tried.
        bool open = false;
        bool open_tried = false;
        // Whether code of this function has left out a call, or targets of a
        // dispatch, that then ran often: no build of it leaves out that kind
        // again.
        bool keeps_rare_calls = false;
        bool keeps_targets = false;
        // The functions whose own code has this one inlined, while it is open.
        std::vector<std::uint32_t> inlined_in;
    };
    // Whether a run enters `function` only from calls that it makes a fixed
    // number of times: outside loops, in the image's entry function or in
    // another such function. Under the mutex.
    bool called_outside_loops(std::uint32_t function);
    std::vector<std::uint8_t> called_outside_loops_;
    RegionResolution program(std::uint32_t function, std::uint64_t arrivals, bool open);
    // The programs that wait for `function`, or for a callee of it, and now
    // have all they wait for.
    // Under the mutex.
    using WaitingCallers = std::vector<std::pair<const tier2::Region*, tier3::Variant>>;
    WaitingCallers waiting_callers(std::uint32_t function) const;
    // Whether the program of `callee` is settled for a call in the body of
    // `within`, in code of `root`: the callee ran often enough, or the own
    // code of `within` has it inlined, so that it may never run by itself.
    // (A call that `root` itself keeps does run it.) Under the mutex.
    bool settled_for(std::uint32_t callee, std::uint32_t within, std::uint32_t root) const {
        const auto& found = programs_[callee];
        return found.state == RegionEntry::State::Settled &&
               (!found.open || (within != root && std::find(found.inlined_in.begin(), found.inlined_in.end(), within) !=
                                                      found.inlined_in.end()));
    }
    bool nothing_to_wait_for(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pending, std::uint32_t root) const {
        return !pending.empty() && std::all_of(pending.begin(), pending.end(), [&](const auto& call) {
            return settled_for(call.first, call.second, root);
        });
    }
    std::vector<RegionEntry> regions_;
    std::unique_ptr<std::atomic<const tier2::Region*>[]> fast_regions_;
    // Function programs, by function, and the next program number.
    std::vector<RegionEntry> programs_;
    // The programs that will not be formed again, or no_program(); null
    // before that.
    static const tier2::Region* no_program() { return reinterpret_cast<const tier2::Region*>(std::uintptr_t{1}); }
    std::unique_ptr<std::atomic<const tier2::Region*>[]> fast_programs_;
    std::atomic<bool> native_noted_{false};
    std::atomic<bool> jit_noted_{false};
    // With deferred proofs, by function: how many of its blocks idle proofs
    // have settled. A program formed while blocks were pending is formed
    // again, without the cap of four, once this has grown since; it is
    // checked at arrivals that grow by an eighth, so the check stays cheap
    // and a late proof is still picked up (Providers.md, "Idle proofs").
    std::vector<std::uint64_t> settled_proofs_;
    std::uint32_t next_program_id_ = 0;
    // Regions replaced by a refresh, which runs may still hold.
    std::vector<std::shared_ptr<const tier2::Region>> retired_regions_;
#ifndef NEURA_WASM_RUNTIME
    // Native code by region; null where compilation failed.
    std::map<const tier2::Region*, std::unique_ptr<jit::Program>> native_;
    // Tier 3, by program number: arrivals at its checkpoints, and its state:
    // null (not tried), `forming`, `failed`, or the published program.
    std::unique_ptr<std::atomic<std::uint64_t>[]> native_arrivals_;
    // By program number and variant (number * tier3::variant_count +
    // variant).
    std::unique_ptr<std::atomic<const tier3::Program*>[]> native_programs_;
    std::size_t native_capacity_ = 0;
    // The activity of the unsettled callees of each program at its last
    // native_ready check, by program number (under mutex_).
    struct NativeWaiting {
        std::uint64_t activity = 0;
        std::uint32_t idle = 0;
    };
    std::vector<NativeWaiting> native_waiting_;
    // An approximate sum used only for native compilation policy. Under the mutex.
    std::uint64_t entry_activity(std::uint32_t function) const;
    // Whether a caller that kept calls of `pending` can be compiled again though
    // some of them have not settled. Under the mutex.
    bool settled_in_part(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pending, std::uint32_t root);
    std::vector<std::unique_ptr<tier3::Program>> native_owned_;
    // Under mutex_: by function, the loops whose preflights failed too often
    // in some run, in the order they did, and by program and variant the code
    // built for the first `sites` of them. Older code stays: runs may be in it.
    // It is built again when the program's own code, `beside`, was: callees that
    // had no program yet can be inlined then.
    // After `checked_build_limit` builds for further sites, the next one leaves
    // out the preflights of every loop, and no site asks for another.
    static constexpr unsigned checked_build_limit = 16;
    struct CheckedBuild {
        std::size_t sites = 0;
        unsigned for_sites = 0;
        const tier3::Program* beside = nullptr;
        bool building = false;
        std::vector<std::unique_ptr<tier3::Program>> versions;
    };
    std::map<std::uint32_t, std::vector<tier3::LoopSite>> checked_sites_;
    // By function, how many more runs start with its checked code. Written
    // under mutex_, read without it. A process that forks workers must not
    // run the program before: with 1 here, each worker would be the run that
    // starts with the preflights again.
    static constexpr std::uint32_t checked_start_runs = 32;
    std::unique_ptr<std::atomic<std::uint32_t>[]> checked_starts_;
    // By function and kind (LeftOut), the exits at what was left out, and the steps of ended runs
    // when the counting of the last `call_exits_for_rebuild` began.
    struct CallExits {
        std::atomic<std::uint64_t> count = 0;
        std::atomic<std::uint64_t> steps_before = 0;
    };
    std::unique_ptr<CallExits[]> call_exits_;
    // Code whose dispatches leave targets out has to be replaceable at any
    // time: until then a phase of new targets leaves it over and over. An
    // eighth of the room for native code is set aside for that when the first
    // such code is made, and code of at most a quarter of it leaves targets
    // out. Where that share is not to be had, or is too small to rely on, a
    // dispatch keeps all its targets.
    static constexpr std::uint64_t least_replacement_room = std::uint64_t{1} << 20;
    std::shared_ptr<jit::CodeRoom> replacement_room_;
    std::uint64_t replaceable_bytes_ = 0;
    bool may_leave_targets_out();
    // Counts such a program with the first code it gets, of `bytes`.
    void note_replaceable(const tier3::Program& program, std::uint64_t bytes);
    // By function (calls_need_more_slots). Empty when the image spawns no
    // task, and not written after the cache is made.
    std::vector<bool> wide_entries_;
    void find_wide_entries();
    std::map<std::pair<const tier2::Region*, tier3::Variant>, CheckedBuild> checked_builds_;
    const tier3::Program* compile_native(const tier2::Region& program, tier3::Variant variant,
                                         std::span<const tier3::LoopSite> checked_loops,
                                         std::unique_ptr<tier3::Program>* replacement);
    // One build of it, which adds the programs to compile again after it.
    const tier3::Program* compile_native(const tier2::Region& program, tier3::Variant variant,
                                         std::span<const tier3::LoopSite> checked_loops,
                                         std::unique_ptr<tier3::Program>* replacement, WaitingCallers& waiting);
    // The speculation records of each program's dispatch tables, by program
    // number, made when the program is published (with tier 3 on).
    std::unique_ptr<std::atomic<tier3::DispatchRecord*>[]> dispatch_records_;
    std::vector<std::unique_ptr<tier3::DispatchRecord[]>> dispatch_owned_;
    void make_dispatch_records(const tier2::Region& program);
    // Shared with the programs, which hold it as long as a graph waits.
    std::shared_ptr<tier3::WaitingGraphs> waiting_graphs_;
    std::shared_ptr<jit::CodeRoom> code_room_ = std::make_shared<jit::CodeRoom>(options_.native_code_bytes);
    // The stub that enters native code, for the programs whose entries are
    // all made later, with its offset. Under mutex_; null before the first.
    std::shared_ptr<jit::Program> native_stub_;
    std::uint32_t native_stub_offset_ = 0;
    std::pair<std::shared_ptr<jit::Program>, std::uint32_t> native_stub(const std::shared_ptr<jit::CodeRoom>& room,
                                                                       std::string& failure);
#endif
    CompileObserver* compile_observer_ = nullptr;
    std::uint64_t native_lazy_entries_ = 0;
    bool machine_code_ = false;
    std::string machine_code_off_;
    std::chrono::steady_clock::duration search_spent_{};
    std::chrono::steady_clock::duration hint_spent_{};
    TierStatistics statistics_;
    std::atomic<std::uint64_t> runs_ = 0;
    std::atomic<std::uint64_t> ended_run_steps_ = 0;
    // The operations of all callers compiled again early, or because a call
    // left out of their code ran often. Written under the mutex.
    std::atomic<std::uint64_t> early_rebuilt_operations_ = 0;
    void note_passes(const std::map<std::string, std::uint64_t>& pass_counts);
};

// The diagnostic lines of `neura run --tier-stats`: blocks lifted and steps
// per tier. Not one of the invariants of docs/runtime/NVM.md: the figures
// depend on thresholds, the time budget, and thread timing.
std::string describe(const TierStatistics& statistics);

// Single microseconds through 127 distinguish a 100 us pause from one
// that missed the latency target. Retain logarithmic buckets above that.
constexpr std::size_t pause_bucket(std::uint64_t us) {
    return us < 128 ? static_cast<std::size_t>(us) : 120 + std::bit_width(us);
}
constexpr std::uint64_t pause_upper_us(std::size_t bucket) {
    return bucket < 128 ? bucket : bucket < 184 ? (std::uint64_t{1} << (bucket - 120)) - 1 : UINT64_MAX;
}

// The wall time of a command's runs by what they were doing, for the last
// line of `neura run --tier-stats` (docs/runtime/NVM.md, "Controls"). It is
// one timeline: every moment from its start belongs to the category current
// then. Time category changes and collection phases, never individual
// steps. The executions that share a timeline (RunLimits::tier_times) run on
// one thread, one after another or nested (a parallel item evaluated in
// order, a callback). Nothing reads the times but the report: they change
// nothing a run does.
class TierTimes {
public:
    using Clock = std::chrono::steady_clock;
    enum class Category : std::uint8_t {
        // Reading and validating the image and setting up an execution, up
        // to its first step.
        Load,
        // Steps evaluated by reference, declined lifted steps included.
        Tier0,
        // Lifted, wired, and empty steps with their commits, and forming
        // regions and compiling them to native code.
        Tier1,
        // Inside tier 2 regions, interpreted or native.
        Regions,
        Collection,
        // From a host request, poll, or wait leaving the execution to the
        // execution's next step.
        Host,
        // Everything else: scheduling decisions, the runner's work between
        // and after runs, and the statistics.
        Other,
    };

    explicit TierTimes(Clock::time_point start) : start_(start), since_(start) {}

    Category current() const { return current_; }
    // Ends the current interval and starts one of `next`. Returns the
    // category of the interval it ended.
    Category enter(Category next) {
        if (next == current_) return next;
        const auto now = Clock::now();
        const auto elapsed = now - since_;
        spent_[static_cast<std::size_t>(current_)] += elapsed;
        if (next == Category::Collection) collection_cpu_start_ = thread_cpu_ns();
        if (current_ == Category::Collection) {
            const auto stop = thread_cpu_ns();
            if (collection_cpu_start_ < 0 || stop < collection_cpu_start_) collection_cpu_available_ = false;
            else collection_cpu_ns_ += static_cast<std::uint64_t>(stop - collection_cpu_start_);
            const auto us = static_cast<std::uint64_t>(std::chrono::ceil<std::chrono::microseconds>(elapsed).count());
            ++collection_intervals_;
            ++collection_us_[pause_bucket(us)];
            if (us > max_collection_us_) max_collection_us_ = us;
        }
        since_ = now;
        return std::exchange(current_, next);
    }
    // Moves time TierCache::resolve measured inside the current interval
    // to proving and searching.
    void lifted(Clock::duration proving, Clock::duration searching) {
        spent_[static_cast<std::size_t>(current_)] -= proving + searching;
        proving_ += proving;
        searching_ += searching;
    }

    // Enters a category for a scope and returns to the one before it at
    // the scope's end. A null timeline does nothing.
    class Scope {
    public:
        Scope(TierTimes* times, Category category)
            : times_(times), previous_(times ? times->enter(category) : category) {}
        ~Scope() {
            if (times_) times_->enter(previous_);
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        TierTimes* times_;
        Category previous_;
    };

    // Subsets of the collection pause on the run's thread, not additional
    // categories. Exclude probe setup, background work and post-sweep cleanup.
    void collection_mark(Clock::duration elapsed) { collection_mark_ += elapsed; }
    void collection_sweep(Clock::duration elapsed) { collection_sweep_ += elapsed; }
    struct ConcurrentStats {
        std::uint64_t started = 0, adopted = 0, reused = 0, fallback = 0, submitted = 0;
        std::uint64_t cached = 0, submitted_pages = 0, credited = 0;
        // Worker counters read only after shutdown.
        std::uint64_t released = 0, cpu_ns = 0, swept_pages = 0, reclaimed = 0;
    };
    // Accumulate after the helper has joined. No output from an SDK
    // execution until the caller asks for the timeline.
    void concurrent_gc(const ConcurrentStats& sample) noexcept;
    void auto_gc(bool promoted) noexcept { ++auto_runs_[promoted]; }
    void verified_gc_epoch() { ++verified_gc_epochs_; }
    void retired_bytes(std::uint64_t bytes) { retired_bytes_ += bytes; }

    // The lines, with the timeline ending at `end`: the total from the start
    // to `end` and each category in milliseconds. `other` is the total less
    // every other category, never below zero.
    std::string describe(Clock::time_point end) const;

private:
    Clock::time_point start_;
    Clock::time_point since_;
    Category current_ = Category::Load;
    std::array<Clock::duration, 7> spent_{};
    Clock::duration proving_{};
    Clock::duration searching_{};
    Clock::duration collection_mark_{};
    Clock::duration collection_sweep_{};
    std::array<std::uint64_t, pause_bucket(UINT64_MAX) + 1> collection_us_{};
    static std::int64_t thread_cpu_ns() noexcept;
    std::int64_t collection_cpu_start_ = 0;
    std::uint64_t collection_cpu_ns_ = 0;
    bool collection_cpu_available_ = true;
    std::uint64_t collection_intervals_ = 0;
    std::uint64_t max_collection_us_ = 0;
    std::uint64_t retired_bytes_ = 0;
    std::uint64_t verified_gc_epochs_ = 0;
    std::optional<ConcurrentStats> concurrent_;
    std::array<std::uint64_t, 2> auto_runs_{};
};

// The highest tier the process allows: NEURA_TIER=0, 1, or 2 lowers it for
// every execution (the test suite uses it), and nothing raises it.
std::uint8_t tier_ceiling();
// NEURA_TIER_CHECK=1: run every block that tier 1 evaluates on the
// reference evaluator too, and every region execution again block by block
// at tier 1 (tier2_steps.inc), and abort with a report on any difference.
bool tier_check_enabled();
// NEURA_TIER_CHECK=2: run every execution that would run above tier 1 with
// a shadow execution at tier 1, and compare the two at every point where
// compiled code returns to the dispatcher and at every event
// (src/nvm/tier_shadow.inc).
bool tier_shadow_enabled();
// NEURA_TIER_CHECK_HEAP=1: under NEURA_TIER_CHECK=2, compare the heaps at
// every such point, rather than at the end of the run and at points spaced
// by the steps run in proportion to the heap's size.
bool tier_shadow_heap_always();
// NEURA_TIER_EAGER=1: lift every block when it first runs, with ample proof
// work and search time, and form regions at the first arrival, so that
// short test runs exercise tiers 1 and 2. It changes only which blocks run
// lifted or in regions, and when.
bool tier_eager();

// NEURA_TIER_EXITS=1: every cache counts where native code ended and how many
// callers each end took with it (TierStatistics::native_exits), also one that
// records no other statistics, as a server's, and writes the blocks with the
// most callers to standard error when it is destroyed. A server writes those
// of its in-process requests when it stops.
bool tier_exits_enabled();
std::string describe_native_exits(const NativeExits& exits, std::size_t most);

// NEURA_TIER_PROGRAMS=1: caches form function programs (TierOptions::programs).
bool tier_programs_enabled();
// NEURA_TIER3: "interp" runs tier 3 on the IR interpreter, "native" runs it
// natively, unset is native where native code is available (the default,
// tier3_environment_implicit), anything else is off (TierOptions::tier3).
TierOptions::Tier3 tier3_environment();
// Whether tier3_environment() is the default (NEURA_TIER3 unset) rather than
// a setting.
bool tier3_environment_implicit();
// NEURA_TIER3_AFTER=N (a testing aid, read once): lift and form as
// NEURA_TIER_EAGER=1 does, but turn a program native at its Nth checkpoint
// arrival, so that a loop is handed to native code in its middle; 0 when
// unset.
std::uint32_t tier3_after();

} // namespace neura::nvm
