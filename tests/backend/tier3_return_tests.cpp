// Returns and calls between native activations (State::tier3_go_on;
// docs/runtime/NVM.md, "Execution tiers"): where an activation ends at a
// return into a caller that has none, or at a callee past the native stack,
// the run goes on in the native code there without a round of the
// dispatcher. It is observably the run at tier 0, wherever a limit is
// reached, a request's deadline passes or a check fails. Part of the `tier3`
// suite (backend-tier3).
#include "jit/tier3_native.hpp"
#include "graph_test_support.hpp"

#include "backend/converter.hpp"
#include "decompiler/assembly.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvr/names.hpp"
#include "util/stack_bounds.hpp"
#ifdef __linux__
#include "server/request_stack.hpp"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <utility>

namespace neura::testing {
namespace {

using Tier3 = nvm::TierOptions::Tier3;
using Arguments = std::vector<std::string>;
using Adjust = std::function<void(nvm::RunLimits&)>;

// Every program formed at the first arrival and native at its
// `native_after`th checkpoint.
nvm::TierOptions options_for(Tier3 tier3, std::uint32_t native_after = 1, bool statistics = true) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = tier3;
    options.native_after = native_after;
    options.record_statistics = statistics;
    return options;
}

nvm::RunLimits limits_at(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.soft_heap_window = 256;
    return limits;
}

// Whether machine code runs, and the run goes on in it: not under the
// region check, which looks at every activation's end. A run beside the shadow
// oracle goes on too, but the counts here are not checked for it.
bool goes_on() {
    return nvm::tier_ceiling() >= 2 && jit::native::supported() && !nvm::tier_check_enabled() &&
           !nvm::tier_shadow_enabled();
}

struct Pair {
    explicit Pair(const nvr::Image& source, std::uint32_t native_after = 1)
        : image(source), native(source, options_for(Tier3::Native, native_after)),
          interpreted(source, options_for(Tier3::Interp, native_after)),
          silent(source, options_for(Tier3::Native, native_after, false)) {}

    const nvr::Image& image;
    nvm::TierCache native;
    nvm::TierCache interpreted;
    nvm::TierCache silent;  // machine code without statistics, as a server runs it

    static void same(const Captured& actual, const Captured& expected, const std::string& label) {
        check_same_run(actual.result, expected.result, label);
        check_equal(actual.output, expected.output, label + " output");
    }

    // Tier 0 against machine code and the IR interpreter. Returns the run at
    // tier 0.
    Captured compare(const std::string& label, const Arguments& arguments, const Adjust& adjust = {}) {
        auto limits = limits_at(0);
        if (adjust) adjust(limits);
        auto reference = run_captured(image, limits, std::nullopt, arguments);
        against(reference, label, arguments, adjust);
        return reference;
    }

    // The same against a run at tier 0 made before, with the same arguments
    // and limits.
    void against(const Captured& reference, const std::string& label, const Arguments& arguments, const Adjust& adjust = {}) {
        const auto run = [&](nvm::TierCache* cache) {
            auto limits = limits_at(2, cache);
            if (adjust) adjust(limits);
            return run_captured(image, limits, std::nullopt, arguments);
        };
        same(run(&native), reference, label + ", native");
        same(run(&interpreted), reference, label + ", interpreted");
        same(run(&silent), reference, label + ", native without statistics");
    }

    nvm::NativeCounts counts() const { return native.statistics().native; }
};

std::string named(const Arguments& arguments) {
    std::string label;
    for (const auto& argument : arguments) label += (label.empty() ? "" : " ") + argument;
    return label;
}

// The steps between two clock readings of a request, and nearly as many: a
// stretch of blocks that does not fit ends one a little early.
constexpr std::uint64_t interval = nvm::tier3::clock_interval;
constexpr std::uint64_t most = interval - interval / 32;

// A clock that changes every vector register a call may change, which the clock
// of the host need not do.
std::int64_t destructive_clock() {
#if defined(__x86_64__) && defined(__GNUC__)
    __asm__ volatile("pcmpeqd %%xmm0, %%xmm0\n\t"
                     "pcmpeqd %%xmm1, %%xmm1\n\t"
                     "pcmpeqd %%xmm2, %%xmm2\n\t"
                     "pcmpeqd %%xmm3, %%xmm3\n\t"
                     "pcmpeqd %%xmm4, %%xmm4\n\t"
                     "pcmpeqd %%xmm5, %%xmm5\n\t"
                     "pcmpeqd %%xmm6, %%xmm6\n\t"
                     "pcmpeqd %%xmm7, %%xmm7\n\t"
                     "pcmpeqd %%xmm8, %%xmm8\n\t"
                     "pcmpeqd %%xmm9, %%xmm9\n\t"
                     "pcmpeqd %%xmm10, %%xmm10\n\t"
                     "pcmpeqd %%xmm11, %%xmm11\n\t"
                     "pcmpeqd %%xmm12, %%xmm12\n\t"
                     "pcmpeqd %%xmm13, %%xmm13\n\t"
                     "pcmpeqd %%xmm14, %%xmm14\n\t"
                     "pcmpeqd %%xmm15, %%xmm15\n\t"
                     : : : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
    return 0;
}

// A run as a request on a clock that shows the run's own steps, so that a
// test sees the step of every reading and sets a deadline or a cancellation
// at one.
struct Watched {
    std::vector<std::uint64_t> reads;
    std::uint64_t steps = 0;
    std::uint64_t cancelled_after = 0;  // the reading that cancels, from 1; 0: none
    std::string error;
    std::vector<std::uint64_t> slices;  // the steps after each slice
    bool finished = false;
    std::vector<nvm::Execution::Tier3Frame> frames;
    std::vector<std::uint64_t> heap;

    // The run stopped by a cancellation at the step `at`.
    void stop(const nvr::Image& image, nvm::RunLimits limits, const Arguments& arguments, std::uint64_t at) {
        std::atomic<bool> cancelled{false};
        limits.request_cancelled = &cancelled;
        nvm::Execution execution(image, arguments, limits);
        while (execution.steps() < at) {
            const auto event = execution.advance_slice(at - execution.steps());
            if (!event) continue;
            if (event->kind != nvm::Event::Kind::HostRequest) break;
            execution.complete(nvm::HostCompletion::ok());
        }
        cancelled = true;
        try {
            execution.advance();
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        end(execution);
    }

    void end(const nvm::Execution& execution) {
        steps = execution.steps();
        frames = execution.tier3_frames();
        heap = execution.heap_snapshot();
    }

    void run(const nvr::Image& image, nvm::RunLimits limits, const Arguments& arguments,
             std::int64_t deadline = std::numeric_limits<std::int64_t>::max(), std::uint64_t slice = 0) {
        std::atomic<bool> cancelled{false};
        nvm::Execution* running = nullptr;
        const std::function<std::int64_t()> clock = [&] {
            reads.push_back(running ? running->steps() : 0);
            if (cancelled_after != 0 && reads.size() == cancelled_after) cancelled = true;
            return static_cast<std::int64_t>(reads.back());
        };
        limits.request_cancelled = &cancelled;
        limits.request_deadline = deadline;
        limits.request_clock = &clock;
        nvm::Execution execution(image, arguments, limits);
        running = &execution;
        try {
            while (!finished) {
                const auto event = slice == 0 ? std::optional(execution.advance()) : execution.advance_slice(slice);
                slices.push_back(execution.steps());
                if (!event) continue;
                if (event->kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
                else finished = true;
            }
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        end(execution);
    }
};

nvr::Image returns_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "returns.nra"});
}

} // namespace

// How a chain ends early where the machine stack is spent: this much of it
// holds some 256 calls of `mutual`.
using util::stack_bounds::Narrow;
constexpr std::uintptr_t narrow_chain = std::uintptr_t{8} << 10;

NEURA_TEST(tier3, a_return_past_the_native_stack_goes_on_in_native_code) {
    const auto image = returns_image(environment);
    for (const auto& arguments : std::vector<Arguments>{
             {"mutual", "700", "3"}, {"nest", "700", "3"}, {"nest", "3", "40"}, {"mutual", "255", "3"},
             {"mutual", "256", "3"}, {"mutual", "257", "3"}, {"mutual", "258", "3"}, {"fall", "5", "9"},
             {"fall", "6", "9"}, {"hold", "4", "30"}, {"hold", "300", "3"}}) {
        for (const auto& [native_after, chain] : std::vector<std::pair<std::uint32_t, std::uintptr_t>>{
                 {1, narrow_chain}, {3, narrow_chain}, {40, narrow_chain}, {1, UINTPTR_MAX}, {3, UINTPTR_MAX}, {40, UINTPTR_MAX}}) {
            const Narrow narrow(chain);
            Pair pair(image, native_after);
            const auto label = named(arguments) + " native after " + std::to_string(native_after) +
                               (chain == narrow_chain ? " on a narrow stack" : "");
            pair.compare(label, arguments);
            pair.compare(label + " again", arguments);
            // The steps of each function too, which only --profile counts.
            pair.compare(label + " profiled", arguments, [](nvm::RunLimits& limits) { limits.profile = true; });
            // Collections whose marking another thread does, which native code
            // has a variant of its own for.
            for (int i = 0; i < 2; ++i) {
                pair.compare(label + " with concurrent collections", arguments,
                             [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; });
            }
        }
    }
    // With the thresholds and the native code of a run nobody configured, from
    // a cold cache to a warm one.
    nvm::TierCache usual(image, nvm::TierOptions{});
    for (const auto& arguments : std::vector<Arguments>{{"mutual", "700", "60"}, {"nest", "300", "20"},
                                                        {"hold", "300", "20"}, {"fall", "6", "9"}}) {
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        for (int i = 0; i < 4; ++i) {
            Pair::same(run_captured(image, limits_at(2, &usual), std::nullopt, arguments), reference,
                       named(arguments) + " as configured by default, run " + std::to_string(i));
        }
    }
    if (!goes_on()) return;
    // 700 calls deep, on a stack that holds some 256 of them. The caller of
    // each call past them has no activation when the callee returns.
    const Narrow narrow(narrow_chain);
    Pair pair(image);
    for (int i = 0; i < 3; ++i) pair.compare("mutual", {"mutual", "700", "3"});
    const auto before = pair.counts();
    pair.compare("mutual once more", {"mutual", "700", "3"});
    const auto after = pair.counts();
    const auto entered = after.entered - before.entered;
    const auto continued = after.continued - before.continued;
    check(continued > 3 * 400, "returns went on in native code: " + std::to_string(continued));
    // Each activation that goes on nests 256 calls again, so only a return into
    // a caller without an activation, and every 256th call, ends one.
    check(continued < 3 * 600, "calls stayed in native code: " + std::to_string(continued));
    check(entered < 60, "the dispatcher entered native code " + std::to_string(entered) + " times");
}

NEURA_TEST(tier3, a_functions_first_call_in_a_run_stays_in_native_code) {
    // A run that calls each function a time or two, as a request does, on a
    // cache other runs have warmed: its calls enter native code themselves
    // and do not leave for the dispatcher to look the callee up.
    const auto image = returns_image(environment);
    Pair pair(image);
    for (int i = 0; i < 3; ++i) pair.compare("warm", {"mutual", "40", "3"});
    const Arguments once{"mutual", "1", "1"};
    pair.compare(named(once), once);
    const auto before = pair.counts();
    pair.compare(named(once) + " again", once);
    const auto after = pair.counts();
    if (!goes_on()) return;
    const auto continued = after.continued - before.continued;
    check(after.entered > before.entered, "the run is in native code");
    check(continued < 10, "calls did not leave native code: " + std::to_string(continued));
}

NEURA_TEST(tier3, a_result_of_several_words_returns_in_native_code) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "wide-returns.nra"});
    // Each call returns from native code to native code, whether its frame is
    // native code's own or a helper had it written to the stack.
    for (const auto& arguments : std::vector<Arguments>{{"climb", "60", "40"}, {"gather", "60", "40"}, {"texts", "60", "40"},
                                                        {"drop", "60", "40"}}) {
        Pair pair(image);
        const auto label = named(arguments);
        for (int i = 0; i < 3; ++i) pair.compare(label, arguments);
        const auto before = pair.counts();
        pair.compare(label + " once more", arguments);
        const auto helped = pair.counts().helper_returns - before.helper_returns;
        if (goes_on()) check(helped < 240, label + ": returns through the helper: " + std::to_string(helped) + " of 2400");
        pair.compare(label + " profiled", arguments, [](nvm::RunLimits& limits) { limits.profile = true; });
        pair.compare(label + " with concurrent collections", arguments,
                     [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; });
    }
    // Beside a shadow at tier 1, which has the same slots, flags and cells
    // wherever native code ends.
    for (const auto& arguments : std::vector<Arguments>{{"climb", "20", "20"}, {"gather", "20", "20"}, {"texts", "20", "20"},
                                                        {"drop", "20", "20"}, {"fall", "7", "1"}}) {
        nvm::TierCache cache(image, options_for(Tier3::Native));
        const auto label = named(arguments) + " beside a shadow";
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        for (int i = 0; i < 3; ++i) {
            nvm::TierShadowHooks hooks;
            std::string report;
            hooks.report = [&](const std::string& text) { report += text; };
            hooks.every_heap = true;
            auto limits = limits_at(2, &cache);
            limits.tier_shadow = &hooks;
            Pair::same(run_captured(image, limits, std::nullopt, arguments), reference, label);
            check(report.empty(), label + ": no difference: " + report);
            if (nvm::tier_ceiling() >= 2) check(hooks.syncs > 0, label + ": the shadow was compared");
        }
    }
    // Every limit: a run stops where tier 0 stops, with its frames and counts.
    for (const auto& arguments : std::vector<Arguments>{{"climb", "5", "2"}, {"gather", "4", "2"}, {"texts", "9", "2"}, {"drop", "4", "3"},
                                                        {"fall", "5", "2"}, {"fall", "7", "1"}}) {
        Pair pair(image);
        const auto label = named(arguments);
        for (int i = 0; i < 3; ++i) pair.compare(label, arguments);
        const auto whole = pair.compare(label, arguments).result;
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; ++steps) {
            pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (std::uint64_t cells = 1; cells <= whole.peak_heap_cells + 1; ++cells) {
            pair.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
        for (std::size_t frames = 1; frames <= 12; ++frames) {
            pair.compare(label + " with " + std::to_string(frames) + " frames", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
    }
}

NEURA_TEST(tier3, a_result_returned_through_a_written_frame_is_the_callers_values) {
    // The frames of these calls are on the runtime's stack when they return to
    // native code, which leaves the caller's result slots as they were
    // (inline_pop). The caller then allocates, and by the third argument goes
    // on, makes a host request, traps, or takes a branch no run took before:
    // that ends the native code, and forms the function's program again while
    // later rounds call it.
    const auto image = build_program({backend_dir(environment) / "tier3" / "popped-returns.nra"});
    const auto concurrent = [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; };
    const std::vector<std::string> widths{"1", "3", "10"};
    for (const auto& words : widths) {
        for (const auto& [then, rare] : std::vector<std::pair<std::string, std::string>>{
                 {"0", "0"}, {"1", "0"}, {"2", "3904"}, {"3", "104"}, {"3", "2004"}}) {
            const Arguments arguments{words, "20", then, "40", rare};
            const auto label = named(arguments);
            Pair pair(image);
            pair.compare(label + " cold", arguments);
            for (int i = 0; i < 2; ++i) pair.compare(label, arguments);
            // The frames one run popped in place, and its returns through the
            // runtime.
            struct Returned {
                Captured reference;
                std::uint64_t popped, helped;
            };
            const auto once_more = [](Pair& of, const std::string& what, const Arguments& with) {
                const auto before = of.native.statistics();
                auto reference = of.compare(what + " once more", with);
                const auto after = of.native.statistics();
                const auto helped = after.native.helper_returns - before.native.helper_returns;
                const auto all = after.region_counts.returns - before.region_counts.returns;
                // The return that ends the run is the runtime's and not among
                // `all`: with every other there too, `helped` is the larger.
                return Returned{std::move(reference), all > helped ? all - helped : 0, helped};
            };
            const auto [reference, popped, helped] = once_more(pair, label, arguments);
            if (goes_on()) check(popped > 400, label + ": frames popped in place: " + std::to_string(popped) + " of 800");
            if (goes_on() && then == "1") {
                // Each of the 800 calls makes a request, which ends the native
                // code of all its callers: it returns through the runtime. The
                // frames popped in place are those of `beside`, which each
                // call also calls, and of the library that writes the text.
                // The same run without `beside` tells them apart.
                check(helped >= 800, label + ": returns through the runtime: " + std::to_string(helped) + " for 800 calls");
                const Arguments without{words, "20", "4", "40", rare};
                Pair other(image);
                for (int i = 0; i < 3; ++i) other.compare(named(without), without);
                const auto library = once_more(other, named(without), without).popped;
                check(popped > library + 400, label + ": frames popped in place: " + std::to_string(popped) + ", and " +
                                                  std::to_string(library) + " without the 800 calls beside the requests");
            }
            Pair::same(run_captured(image, limits_at(1, &pair.native), std::nullopt, arguments), reference, label + " at tier 1");
            pair.compare(label + " with concurrent collections", arguments, concurrent);
            // Beside a shadow at tier 1, which looks at the slots and flags of
            // every frame wherever native code ends.
            nvm::TierShadowHooks hooks;
            std::string report;
            hooks.report = [&](const std::string& text) { report += text; };
            hooks.every_heap = true;
            auto limits = limits_at(2, &pair.native);
            limits.tier_shadow = &hooks;
            Pair::same(run_captured(image, limits, std::nullopt, arguments), reference, label + " beside a shadow");
            check(report.empty(), label + ": no difference: " + report);
            if (nvm::tier_ceiling() >= 2) check(hooks.syncs > 0, label + ": the shadow was compared");
        }
        // A limit at every step and cell: native code ends at each checkpoint,
        // the ones right after a return included.
        const Arguments arguments{words, "4", "0", "3", "0"};
        const auto label = named(arguments);
        Pair pair(image);
        for (int i = 0; i < 3; ++i) pair.compare(label, arguments);
        const auto whole = pair.compare(label, arguments).result;
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; ++steps) {
            pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (std::uint64_t cells = 1; cells <= whole.peak_heap_cells + 1; ++cells) {
            pair.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
    }
}

NEURA_TEST(tier3, a_callers_program_formed_again_while_its_callee_runs_still_takes_the_result) {
    // The clock is read by native code, with callers of the function that
    // reads it on the machine stack. There another run of the image takes a
    // branch that none took before, and the function's program is formed again
    // and compiled: the callers then return into code that a call would no
    // longer enter.
    if (!goes_on()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "popped-returns.nra"});
    const auto names = nvr::decode_names(image);
    for (const auto& [words, name] : std::vector<std::pair<std::string, std::string>>{{"1", "one"}, {"3", "three"}, {"10", "ten"}}) {
        std::uint32_t function = 0;
        while (!names->functions.at(function).ends_with("." + name)) ++function;
        const Arguments arguments{words, "200", "0", "3", "0"};
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        const std::uint64_t readings = reference.result.steps / interval;
        std::uint64_t replaced = 0;
        std::uint64_t native = 0;
        std::int64_t popped = 0;
        for (std::uint64_t at = 1; at <= readings; ++at) {
            const auto label = named(arguments) + " formed again at reading " + std::to_string(at);
            auto options = options_for(Tier3::Native);
            options.program_proofs = 0;
            nvm::TierCache cache(image, options);
            run_captured(image, limits_at(2, &cache), std::nullopt, {words, "2", "0", "1", "0"});
            std::uint64_t reads = 0;
            const auto earlier = cache.statistics();
            const std::atomic<bool> cancelled{false};
            // Native code lets no exception through: a failure in the clock is
            // thrown after the run.
            std::exception_ptr failure;
            const std::function<std::int64_t()> clock = [&] {
                if (++reads != at) return std::int64_t{0};
                try {
                    const auto before = cache.statistics().refreshed;
                    const Arguments rare{words, "3", "3", "2", "102"};
                    Pair::same(run_captured(image, limits_at(2, &cache), std::nullopt, rare),
                               run_captured(image, limits_at(0), std::nullopt, rare), label + ", the other run");
                    auto next = cache.program(function, 1).retry_after;
                    while (next != 0) next = cache.program(function, next).retry_after;
                    run_captured(image, limits_at(2, &cache), std::nullopt, rare);
                    replaced += cache.statistics().refreshed > before ? 1 : 0;
                } catch (...) {
                    failure = std::current_exception();
                }
                return std::int64_t{0};
            };
            auto limits = limits_at(2, &cache);
            limits.request_cancelled = &cancelled;
            limits.request_deadline = std::numeric_limits<std::int64_t>::max();
            limits.request_clock = &clock;
            const auto run = run_captured(image, limits, std::nullopt, arguments);
            if (failure) std::rethrow_exception(failure);
            Pair::same(run, reference, label);
            const auto later = cache.statistics();
            native += later.native.clock_reads - earlier.native.clock_reads;
            // Below 0 when every return goes through the runtime: the one that
            // ends the run is not among region_counts.returns.
            popped += static_cast<std::int64_t>(later.region_counts.returns - earlier.region_counts.returns) -
                      static_cast<std::int64_t>(later.native.helper_returns - earlier.native.helper_returns);
        }
        // Native code read the clock for most of these; the dispatcher made the
        // other readings, between two activations.
        check(replaced > 0 && replaced == readings, name + ": formed again " + std::to_string(replaced) + " times in " +
                                                        std::to_string(readings) + " runs");
        check(native > readings * readings / 2, name + ": readings in native code: " + std::to_string(native));
        check(popped > static_cast<std::int64_t>(100 * readings), name + ": frames popped in place: " + std::to_string(popped));
    }
}

NEURA_TEST(tier3, a_slot_with_its_entry_value_again_after_a_write_to_the_frame_is_restored) {
    // A state leaves out a slot that has its entry value only while the frame
    // still holds that value. These functions change their first parameter,
    // take a step that may write the frame, and change it back. The frames
    // where a run is stopped are tier 0's at the step where native code, or
    // the interpreter of its IR, ended.
    const auto image = build_program({backend_dir(environment) / "tier3" / "restored-slots.nra"});
    const std::vector<std::string> functions{"appended", "written", "gathered", "removed"};
    for (std::size_t step = 0; step < functions.size(); ++step) {
        const auto& name = functions[step];
        Pair pair(image);
        const Arguments arguments{std::to_string(step), "30"};
        const auto whole = pair.compare(name, arguments).result;
        check(whole.completed, name + " completes");
        const auto stopped_at = [&](std::uint64_t steps, std::uint64_t cells) {
            for (auto* cache : {&pair.native, &pair.interpreted}) {
                auto limits = limits_at(2, cache);
                auto reference_limits = limits_at(0);
                if (cells != 0) limits.max_heap_cells = reference_limits.max_heap_cells = cells;
                Watched stopped;
                Watched reference;
                stopped.stop(image, limits, arguments, steps);
                reference.stop(image, reference_limits, arguments, stopped.steps);
                const auto at = name + (cache == &pair.native ? ", native," : ", interpreted,") + " stopped at step " +
                                std::to_string(stopped.steps) + " with heap-cell limit " + std::to_string(cells);
                check_equal(stopped.error, reference.error, at);
                check_equal(stopped.steps, reference.steps, at + ": steps");
                check_same_frames(stopped.frames, reference.frames, at);
            }
        };
        for (std::uint64_t steps = 1; steps <= whole.steps; ++steps) stopped_at(steps, 0);
        // An append writes the frame only when it goes to the runtime, as it
        // does when a collection is due: the heap limits make that every
        // append in turn.
        if (name != "appended") continue;
        const auto before = pair.counts().slow_appends;
        for (std::uint64_t cells = 1; cells <= whole.peak_heap_cells + 2; ++cells) {
            for (std::uint64_t part = 1; part < 8; ++part) stopped_at(whole.steps * part / 8, cells);
        }
        if (goes_on()) check(pair.counts().slow_appends > before, name + ": slow paths ran");
    }
}

NEURA_TEST(tier3, the_statistics_say_how_many_callers_an_end_of_native_code_took) {
    if (!goes_on()) return;
    const auto image = build_program({backend_dir(environment) / "reuse" / "deep.nra"});
    nvm::TierCache cache(image, options_for(Tier3::Native));
    const auto run = [&] {
        run_captured(image, limits_at(2, &cache), std::nullopt, {});
        return cache.statistics().native_exits;
    };
    auto before = run();
    for (int i = 0; i < 3; ++i) before = run();
    // On a new state native code starts in the first call of the chain, and the
    // call at its bottom ends it under all 201. A return ends it with none.
    auto after = before;
    for (int i = 0; i < 3; ++i) after = run();
    std::uint64_t times = 0, callers = 0;
    for (const auto& [block, exit] : after) {
        const auto old = before.contains(block) ? before.at(block) : nvm::NativeExit{};
        if (exit.callers - old.callers <= callers) continue;
        times = exit.times - old.times;
        callers = exit.callers - old.callers;
    }
    check_equal(times, std::uint64_t{3}, "ends at the bottom of the chain in three runs");
    check_equal(callers, std::uint64_t{3 * 201}, "the callers they took");
    nvm::NativeExits exits;
    exits[{4, 1}] = {9, 9};
    exits[{2, 3}] = {1, 14};
    exits[{7, 0}] = {5, 0};
    exits[{5, 5}] = {2, 3};
    check_equal(nvm::describe_native_exits(exits, 2),
                std::string("tier: native code ended 1 times with 14 callers at function 2 block 3\n"
                            "tier: native code ended 9 times with 9 callers at function 4 block 1\n"),
                "the most callers come first, and an end without any is left out");
}

NEURA_TEST(tier3, one_run_counts_every_end_of_its_chains) {
    if (!goes_on()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "chain-ends.nra"});
    nvm::TierCache cache(image, options_for(Tier3::Native));
    const auto run = [&](const Arguments& arguments) {
        run_captured(image, limits_at(2, &cache), std::nullopt, arguments);
        return cache.statistics().native_exits;
    };
    auto before = run({});
    for (int i = 0; i < 3; ++i) before = run({});
    // Three times a chain of 201 activations and, on the way back from it, one
    // of 61, each with one more activation at its end. The first run with an
    // argument reaches a function without code there and leaves native code;
    // the other ends are deoptimizations. An end under one caller belongs to
    // the library.
    for (const auto& [label, arguments] : {std::pair<std::string, Arguments>{"a run as before", {}},
                                           {"a first call at the end of a chain", {"first"}}}) {
        const auto after = run(arguments);
        std::uint64_t times = 0, callers = 0;
        for (const auto& [block, exit] : after) {
            const auto old = before.contains(block) ? before.at(block) : nvm::NativeExit{};
            if (exit.callers - old.callers <= exit.times - old.times) continue;
            times += exit.times - old.times;
            callers += exit.callers - old.callers;
        }
        check_equal(times, std::uint64_t{6}, label + ": ends");
        check_equal(callers, std::uint64_t{3 * (202 + 62)}, label + ": the callers they took");
        before = after;
    }
}

NEURA_TEST(tier3, native_code_that_goes_on_ends_where_a_limit_does) {
    const auto image = returns_image(environment);
    struct Case {
        Arguments arguments;
        std::uint64_t every;  // 1 in this many step limits
    };
    for (const auto& [arguments, every] : std::vector<Case>{{{"nest", "4", "5"}, 1}, {{"fall", "6", "1"}, 1},
                                                            {{"hold", "5", "3"}, 1},
                                                            {{"mutual", "270", "1"}, 7}, {{"nest", "262", "1"}, 61}}) {
        Pair pair(image);
        const auto label = named(arguments);
        for (int i = 0; i < 3; ++i) pair.compare(label, arguments);
        const auto whole = pair.compare(label, arguments).result;
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; steps += every) {
            pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (std::uint64_t cells = 1; cells <= whole.peak_heap_cells + 1; cells += 1 + cells / 40) {
            pair.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
        for (const std::uint32_t frames : {1, 2, 3, 4, 5, 6, 7, 8, 9, 255, 256, 257, 258, 264, 265, 266, 271, 272, 273}) {
            pair.compare(label + " with " + std::to_string(frames) + " frames", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
        }
        if (goes_on()) check(pair.counts().continued > 0, label + ": native code went on");
    }
}

NEURA_TEST(tier3, native_code_does_not_go_on_past_an_open_call_budget) {
    // `limit` runs the chain of `mutual` under a budget that some depths use
    // up on the way down, some on the way back, past the native stack.
    const auto image = returns_image(environment);
    const Narrow narrow(narrow_chain);
    for (const bool warm : {false, true}) {
        Pair pair(image);
        if (warm) {
            for (int i = 0; i < 3; ++i) pair.compare("mutual", {"mutual", "700", "3"});
        }
        unsigned finished = 0, stopped = 0;
        for (int depth = 250; depth <= 420; depth += 1 + depth % 3) {
            const Arguments arguments{"limit", std::to_string(depth), "2"};
            const auto run = pair.compare(named(arguments) + (warm ? ", warm" : ", cold"), arguments);
            ++(run.result.completed ? finished : stopped);
        }
        check(finished > 10 && stopped > 10, "the budget ends some of the runs: " + std::to_string(finished) + " and " +
                                                 std::to_string(stopped));
    }
}

NEURA_TEST(tier3, native_code_is_made_for_an_entry_that_runs_often) {
    // The runs share a cache that forms a region at the 200th arrival. The
    // code of a block where a return goes on is made then, and not at the
    // first return there.
    if (!goes_on()) return;
    const Narrow narrow(narrow_chain);
    const auto image = returns_image(environment);
    auto options = options_for(Tier3::Native);
    options.region_after = 200;
    nvm::TierCache cache(image, options);
    const auto run = [&](const Arguments& arguments, std::uint64_t steps) {
        const auto at = [&](std::uint8_t tier, nvm::TierCache* with) {
            auto limits = limits_at(tier, with);
            limits.max_steps = steps;
            return run_captured(image, limits, std::nullopt, arguments);
        };
        Pair::same(at(2, &cache), at(0, nullptr), named(arguments));
        return cache.statistics();
    };
    const std::uint64_t all = 20'000'000;
    // Runs that end on the way down make the functions native and return
    // from none of their calls.
    for (int i = 0; i < 6; ++i) run({"mutual", "2000", "1"}, 1500);
    // A run then returns some 130 times into each function without an
    // activation: too few for its code in the first run, enough in the second.
    std::vector<nvm::TierStatistics> after{cache.statistics()};
    for (int i = 0; i < 3; ++i) after.push_back(run({"mutual", "300", "1"}, all));
    const auto went_on = [&](std::size_t i) { return after[i].native.continued - after[i - 1].native.continued; };
    check(after[1].native.entered > after[0].native.entered, "the functions run in native code");
    // A call can go on too, as the one past the native stack does: that is one
    // or two here, where the returns are some 260.
    check(went_on(1) < 10, "the first returns do not go on: " + std::to_string(went_on(1)));
    check(went_on(2) > went_on(1) + 50 && after[2].native_bytes > after[1].native_bytes,
          "many returns make the code and go on in it: " + std::to_string(went_on(2)));
    check(went_on(3) > went_on(2), "every return goes on once it is made");
}

NEURA_TEST(tier3, native_code_that_goes_on_keeps_the_interval_between_clock_reads) {
    // The deadline passes while the program's first request is answered. The
    // run stops at the next clock read, at most an interval after the one
    // before the request, and at the same step as at tier 0. The request's
    // clock stands still until then, however long the code before takes to make.
    const auto image = returns_image(environment);
    nvm::TierCache cache(image, options_for(Tier3::Native));
    for (int i = 0; i < 3; ++i) run_captured(image, limits_at(2, &cache), std::nullopt, {"mutual", "400", "3"});
    const std::atomic<bool> cancelled{false};
    const auto stopped_after = [&](std::uint8_t tier, const Arguments& arguments) {
        auto limits = limits_at(tier, tier == 0 ? nullptr : &cache);
        limits.request_cancelled = &cancelled;
        std::int64_t time = 0;
        const std::function<std::int64_t()> clock = [&] { return time; };
        limits.request_deadline = 1;
        limits.request_clock = &clock;
        nvm::Execution execution(image, arguments, limits);
        const auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::HostRequest, "the program's first request");
        const auto requested = execution.steps();
        time = limits.request_deadline;
        execution.complete(nvm::HostCompletion::ok());
        std::string error;
        try {
            execution.advance();
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        check_equal(error, std::string("request deadline passed"), named(arguments) + ": the run stops at its deadline");
        return execution.steps() - requested;
    };
    for (const auto* depth : {"263", "300", "333", "700"}) {
        const Arguments arguments{"mutual", depth, "50"};
        const auto reference = stopped_after(0, arguments);
        check(reference <= interval, "tier 0 reads the clock within an interval");
        check_equal(stopped_after(2, arguments), reference, named(arguments) + ": steps after the request");
    }
}

// A clock read in a callee's loop credits the steps up to it to the callee,
// whose code runs, and not to the program that the context held last.
NEURA_TEST(tier3, a_clock_read_in_a_callee_that_allocates_credits_its_steps_to_it) {
    if (!goes_on()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "clock-callee.nra"});
    const auto names = nvr::decode_names(image);
    const std::atomic<bool> cancelled{false};
    const Arguments arguments{"40", "1500"};
    const auto run = [&](nvm::TierCache* cache) {
        auto limits = limits_at(cache ? 2 : 0, cache);
        limits.soft_heap_window = std::uint64_t{1} << 20;
        limits.request_cancelled = &cancelled;
        limits.request_deadline = std::numeric_limits<std::int64_t>::max();
        return run_captured(image, limits, std::nullopt, arguments);
    };
    const auto expected = run(nullptr);
    auto options = options_for(Tier3::Native);
    options.native_inlining = false;
    nvm::TierCache cache(image, options);
    const auto steps_of = [&](const nvm::TierStatistics& statistics) {
        std::map<std::string, std::uint64_t> steps;
        for (const auto& [block, count] : statistics.region_steps) steps[names->functions.at(block.first)] += count;
        return steps;
    };
    for (int i = 0; i < 3; ++i) Pair::same(run(&cache), expected, "clock-callee");
    const auto before = cache.statistics();
    Pair::same(run(&cache), expected, "clock-callee, warm");
    const auto after = cache.statistics();
    check(after.native.clock_reads - before.native.clock_reads > 100, "the clock is read in native code");
    std::uint64_t callee = 0;
    std::uint64_t others = 0;
    const auto earlier = steps_of(before);
    for (const auto& [name, count] : steps_of(after)) {
        const auto found = earlier.find(name);
        const auto steps = count - (found == earlier.end() ? 0 : found->second);
        (name.ends_with("fill") ? callee : others) += steps;
    }
    // Without native allocation (AddressSanitizer) each object ends the native
    // run, and more of the steps are truly those of other functions.
    check(callee > others * (nvm::Heap::native_allocation() ? 20 : 3),
          "the callee's steps are its own: " + std::to_string(callee) + " and " + std::to_string(others) + " of the others");
}

NEURA_TEST(tier3, a_request_with_time_left_stays_in_native_code_at_its_clock_reads) {
    const auto image = returns_image(environment);
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const std::atomic<bool> cancelled{false};
    for (const auto& arguments : std::vector<Arguments>{{"mutual", "40", "400"}, {"nest", "60", "200"}, {"hold", "40", "200"},
                                                        {"fall", "6", "400"}}) {
        Pair pair(image);
        for (int i = 0; i < 3; ++i) pair.compare(named(arguments), arguments);
        const auto before = pair.counts();
        const auto run = pair.compare(named(arguments) + " as a request", arguments, [&](nvm::RunLimits& limits) {
            limits.request_cancelled = &cancelled;
            limits.request_deadline = now() + 600'000'000'000;
        });
        const auto after = pair.counts();
        const auto stopped = after.budget - before.budget;
        const auto reads = after.clock_reads - before.clock_reads;
        check(stopped <= (goes_on() ? 2 : run.result.steps / most + 2), named(arguments) + ": native code does not stop for a clock read: " + std::to_string(stopped) +
                                " times in " + std::to_string(run.result.steps) + " steps");
        check(reads <= run.result.steps / most + 2, named(arguments) + ": it reads the clock once in an interval: " +
                                                        std::to_string(reads) + " times in " +
                                                        std::to_string(run.result.steps) + " steps");
        if (goes_on()) check(reads >= run.result.steps / (2 * interval), named(arguments) + ": it reads the clock: " + std::to_string(reads));
        // A step limit a few steps past a clock read, or short of one, is
        // still met at its step.
        for (std::uint64_t steps = interval - 24; steps < interval + 36; steps += 3) {
            pair.compare(named(arguments) + " as a request with " + std::to_string(steps) + " steps", arguments,
                         [&](nvm::RunLimits& limits) {
                             limits.request_cancelled = &cancelled;
                             limits.request_deadline = now() + 600'000'000'000;
                             limits.max_steps = steps;
                         });
        }
    }
    // The deadline passes in the middle of a run that would take hours.
    nvm::TierCache cache(image, options_for(Tier3::Native));
    for (int i = 0; i < 3; ++i) run_captured(image, limits_at(2, &cache), std::nullopt, {"mutual", "40", "3"});
    auto limits = limits_at(2, &cache);
    limits.max_steps = std::numeric_limits<std::uint64_t>::max();
    limits.request_cancelled = &cancelled;
    limits.request_deadline = now() + 100'000'000;
    const auto begun = now();
    std::string error;
    try {
        run_captured(image, limits, std::nullopt, {"mutual", "40", "2000000000"});
    } catch (const std::exception& thrown) {
        error = thrown.what();
    }
    check(error.find("request deadline passed") != std::string::npos, "a run in native code stops at its deadline: " + error);
    check(now() - begun < 60'000'000'000, "it stops soon after its deadline");
}

// Loops whose turns native code takes in groups: every length and place near
// the size of a group, and values that only the code after the loop reads.
NEURA_TEST(tier3, loops_taken_in_groups_leave_what_their_turns_would) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "grouped-loops.nra"});
    const std::vector<std::string> modes{"reduce", "history", "find", "trail", "clear", "fill", "mark", "narrow"};
    for (const auto& mode : modes) {
        const bool places = mode == "find" || mode == "trail";
        const auto label = [&](const Arguments& arguments) { return named(arguments); };
        for (const auto native_after : {1U, 40U}) {
            Pair pair(image, native_after);
            for (int warm = 0; warm < 2; ++warm) pair.compare(mode, {mode, "100", "-1", "60"});
            for (int length = 0; length <= 68; ++length) {
                const Arguments arguments{mode, std::to_string(length), "-1", "9"};
                pair.compare(label(arguments), arguments);
            }
            for (int place = 0; places && place < 52; ++place) {
                const Arguments arguments{mode, "52", std::to_string(place), "9"};
                pair.compare(label(arguments), arguments);
            }
            // A step limit at each step of a few turns of a group.
            const Arguments arguments{mode, "300", places ? "290" : "-1", "3"};
            const auto whole = pair.compare(label(arguments), arguments).result.steps;
            for (auto steps = whole / 2; steps < whole / 2 + 90; steps += 7) {
                pair.compare(label(arguments) + " with " + std::to_string(steps) + " steps", arguments,
                             [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
            }
        }
    }
}

NEURA_TEST(tier3, loops_taken_in_groups_keep_the_interval_between_clock_reads) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "grouped-loops.nra"});
    for (const std::string mode : {"reduce", "find", "clear", "fill", "mark"}) {
        nvm::TierCache cache(image, options_for(Tier3::Native));
        for (int warm = 0; warm < 3; ++warm) run_captured(image, limits_at(2, &cache), std::nullopt, {mode, "100", "-1", "60"});
        Arguments arguments{mode, "30000", "-1", "6"};
        struct Run {
            std::vector<std::uint64_t> reads;
            std::uint64_t steps = 0;
            std::string error;
        };
        const auto run = [&](std::uint8_t tier, std::int64_t deadline) {
            Run made;
            const std::atomic<bool> cancelled{false};
            const nvm::Execution* running = nullptr;
            const std::function<std::int64_t()> clock = [&] {
                made.reads.push_back(running ? running->steps() : 0);
                return static_cast<std::int64_t>(made.reads.back());
            };
            auto limits = limits_at(tier, tier == 0 ? nullptr : &cache);
            limits.request_cancelled = &cancelled;
            limits.request_deadline = deadline;
            limits.request_clock = &clock;
            nvm::Execution execution(image, arguments, limits);
            running = &execution;
            try {
                while (execution.advance().kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
            } catch (const std::exception& thrown) {
                made.error = thrown.what();
            }
            made.steps = execution.steps();
            return made;
        };
        const auto never = std::numeric_limits<std::int64_t>::max();
        // The most steps between two readings of which the first was made at
        // step `from` or later.
        const auto longest = [](const Run& made, std::uint64_t from) {
            std::uint64_t most_steps = 0;
            for (std::size_t i = 1; i < made.reads.size(); ++i) {
                if (made.reads[i - 1] >= from) most_steps = std::max(most_steps, made.reads[i] - made.reads[i - 1]);
            }
            return most_steps;
        };
        // The program fills its lists first, in append runs, which have an
        // interval of their own (docs/runtime/NVM.md, "A request's clock").
        // Without laps it ends once they are filled.
        arguments[3] = "0";
        const auto filled = run(0, never).steps;
        arguments[3] = "6";
        const auto whole = run(0, never);
        const auto native = run(2, never);
        check_equal(native.steps, whole.steps, mode + ": steps");
        check_equal(native.error, std::string(), mode + ": the run ends by itself");
        check(filled > 0 && filled < whole.steps, mode + ": laps follow the filling of the lists");
        for (const auto* made : {&whole, &native}) {
            const auto tier = made == &whole ? mode + ", tier 0" : mode + ", native code";
            check(longest(*made, filled) <= interval,
                  tier + ": the loops read the clock within an interval, not after " + std::to_string(longest(*made, filled)));
            check(longest(*made, 0) <= nvm::tier3::append_run_clock_interval,
                  tier + ": an append run reads the clock within its interval, not after " + std::to_string(longest(*made, 0)));
        }
        for (auto deadline = whole.steps / 10; deadline < whole.steps - whole.steps / 20; deadline += whole.steps / 10) {
            const auto label = mode + ", deadline " + std::to_string(deadline);
            const auto reference = run(0, static_cast<std::int64_t>(deadline));
            const auto stopped = run(2, static_cast<std::int64_t>(deadline));
            check_equal(reference.error, std::string("request deadline passed"), label + ": how tier 0 ends");
            check_equal(stopped.error, reference.error, label + ": how the run ends");
            check(stopped.steps <= reference.steps + interval,
                  label + ": the run stops within an interval, not at " + std::to_string(stopped.steps) + ", tier 0 at " + std::to_string(reference.steps));
        }
    }
}

NEURA_TEST(tier3, a_clock_read_in_native_code_keeps_values_and_counts) {
    // The clock is read inside a loop: with more running values than
    // registers, with floating-point values and NaN payloads, with the steps of
    // kernels that native code counts itself, and under frames that only the
    // machine stack holds. (A string hash makes too few steps to need a read;
    // its kernel's steps bring the next one nearer.)
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const std::atomic<bool> cancelled{false};
    const auto directory = backend_dir(environment) / "tier3";
    struct Case {
        const char* program;
        std::vector<Arguments> arguments;
    };
    for (const auto& [program, all] : std::vector<Case>{
             {"spill.nra", {{"100"}}},
             {"floats.nra", {{"spilled", "16"}, {"kept", "12"}, {"lengths", "60"}}},
             {"hash-string.nra", {{"short", std::string(4096, 'd')}, {std::string(63, 'a'), std::string(4097, 'e')}}},
             {"returns.nra", {{"mutual", "200", "9"}, {"mutual", "700", "3"}, {"hold", "120", "5"}, {"nest", "250", "2"}}}}) {
        const auto image = build_program({directory / program});
        std::uint64_t reads = 0;
        for (const auto& arguments : all) {
            Pair pair(image);
            const auto label = std::string(program) + " " + named(arguments);
            const Adjust request = [&](nvm::RunLimits& limits) {
                limits.request_cancelled = &cancelled;
                limits.request_deadline = now() + 600'000'000'000;
            };
            for (int i = 0; i < 3; ++i) pair.compare(label, arguments, request);
            const auto whole = pair.compare(label, arguments, request).result;
            pair.compare(label + " with concurrent collections", arguments, [&](nvm::RunLimits& limits) {
                request(limits);
                limits.gc = nvm::GCMode::Concurrent;
            });
            // A step limit near a clock read is met at its step.
            for (std::uint64_t steps = 1; steps < whole.steps; steps += 1 + whole.steps / 6) {
                pair.compare(label + " with " + std::to_string(steps) + " steps", arguments, [&](nvm::RunLimits& limits) {
                    request(limits);
                    limits.max_steps = steps;
                });
            }
            reads += pair.counts().clock_reads;
        }
        if (goes_on() && program != std::string_view("hash-string.nra")) {
            check(reads > 0, std::string(program) + ": native code reads the clock");
        }
    }
}

// A request's clock on a clock that shows steps: every reading comes at most an
// interval after the last, and a deadline or a cancellation ends the run there.
NEURA_TEST(tier3, native_code_reads_a_requests_clock_where_the_interpreter_does) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "clock-reads.nra"});
    for (const auto& arguments : std::vector<Arguments>{{"pressure", "3000"}, {"kernels", "3000"}, {"uneven", "3000"}, {"five", "3000"}}) {
        Pair pair(image);
        for (int i = 0; i < 3; ++i) pair.compare(named(arguments), arguments);
        const auto watched = [&](std::uint8_t tier, nvm::TierCache* cache, auto... rest) {
            Watched run;
            run.run(image, limits_at(tier, cache), arguments, rest...);
            return run;
        };
        const auto reference = watched(0, nullptr);
        const auto interpreted = watched(2, &pair.interpreted);
        const auto native = watched(2, &pair.native);
        const auto label = named(arguments);
        const std::atomic<bool> never{false};
        const std::function<std::int64_t()> clock = destructive_clock;
        pair.compare(label + " as a request", arguments, [&](nvm::RunLimits& limits) {
            limits.request_cancelled = &never;
            limits.request_clock = &clock;
        });
        check(reference.finished && interpreted.finished && native.finished, label + ": the runs finish");
        check_equal(native.steps, reference.steps, label + ": steps");
        // The interpreter of tier 3's IR has the dispatcher read the clock at
        // the Budget where machine code reads it in place. (The dispatcher
        // runs the last blocks of an interval of `pressure` one at a time.)
        if (goes_on() && arguments[0] != "pressure") {
            check(native.reads == interpreted.reads, label + ": machine code reads the clock at the interpreter's steps");
            check(pair.counts().clock_reads > 0, label + ": native code reads the clock");
        }
        // The interval is met but for the steps of one kernel call.
        const std::uint64_t kernel = arguments[0] == "kernels" ? 4 : 0;
        for (std::size_t i = 1; i < native.reads.size(); ++i) {
            check(native.reads[i] <= native.reads[i - 1] + interval + kernel, label + ": reading " + std::to_string(i) + " is late");
        }
        check(native.steps <= native.reads.back() + interval + kernel, label + ": the clock is read to the end");
        // A deadline and a cancellation end the run at the next reading.
        const auto middle = static_cast<std::int64_t>(reference.steps / 2);
        for (auto* cache : {&pair.native, &pair.interpreted}) {
            const auto late = watched(2, cache, middle);
            check_equal(late.error, std::string("request deadline passed"), label);
            check(late.steps >= static_cast<std::uint64_t>(middle) && late.steps <= middle + interval + kernel, label + ": it ends at its deadline");
            Watched stopped;
            stopped.cancelled_after = 4;
            stopped.run(image, limits_at(2, cache), arguments);
            check_equal(stopped.error, std::string("request cancelled"), label);
            check_equal(stopped.reads.size(), std::size_t{4}, label + ": no reading after the cancellation");
            check(stopped.steps <= stopped.reads.back() + interval + kernel, label + ": it ends at its cancellation");
            // Tier 0 stopped at the same step has the same frames and heap.
            for (const Watched* ended : {&late, static_cast<const Watched*>(&stopped)}) {
                Watched same;
                same.stop(image, limits_at(0), arguments, ended->steps);
                const auto at = label + " stopped at step " + std::to_string(ended->steps);
                check_equal(same.error, std::string("request cancelled"), at);
                check_equal(same.steps, ended->steps, at + ": steps");
                check(!same.frames.empty(), at + ": there are frames");
                check_same_frames(ended->frames, same.frames, at);
                check(same.heap == ended->heap, at + ": the heap is tier 0's");
            }
        }
    }
}

// What a slice may run bounds the room that a clock reading gives.
NEURA_TEST(tier3, a_clock_reading_does_not_lengthen_a_slice_of_a_request) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "clock-reads.nra"});
    for (const auto& arguments : std::vector<Arguments>{{"pressure", "3000"}, {"uneven", "3000"}}) {
        Pair pair(image);
        for (int i = 0; i < 3; ++i) pair.compare(named(arguments), arguments);
        for (const std::uint64_t slice : {std::uint64_t{64}, interval - 1, 3 * interval + 7}) {
            Watched native;
            native.run(image, limits_at(2, &pair.native), arguments, std::numeric_limits<std::int64_t>::max(), slice);
            const auto label = named(arguments) + " in slices of " + std::to_string(slice);
            check(native.finished, label + ": the run finishes");
            // A kernel call, as in reading the arguments, is not divided.
            std::uint64_t last = 0;
            for (const auto steps : native.slices) {
                check(steps - last <= slice + 4, label + ": one of " + std::to_string(steps - last) + " steps");
                last = steps;
            }
        }
    }
}

NEURA_TEST(tier3, native_code_that_goes_on_agrees_with_the_shadow_oracle) {
    if (nvm::tier_ceiling() < 2) return;
    const auto image = returns_image(environment);
    for (const auto& arguments : std::vector<Arguments>{{"mutual", "400", "4"}, {"nest", "300", "4"}, {"nest", "4", "60"},
                                                    {"hold", "300", "3"}, {"hold", "4", "40"}}) {
        nvm::TierCache cache(image, options_for(Tier3::Native));
        const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments);
        nvm::TierShadowHooks hooks;
        std::vector<std::string> reports;
        hooks.report = [&](const std::string& text) { reports.push_back(text); };
        hooks.notice = hooks.report;
        hooks.every_heap = true;
        auto limits = limits_at(2, &cache);
        limits.tier_shadow = &hooks;
        for (int i = 0; i < 2; ++i) {
            Pair::same(run_captured(image, limits, std::nullopt, arguments), reference, named(arguments) + " under the oracle");
        }
        check(reports.empty(), "the oracle saw no difference" + (reports.empty() ? "" : ": " + reports.front()));
    }
}

// The last return of main ends the run in native code, with main's status, as
// it ends at tier 0: without a scheduler and beside one, where the end of
// main's own task is the run's.
NEURA_TEST(tier3, a_run_ends_in_native_code) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "run-end.nra"});
    const auto tasks = build_program({backend_dir(environment) / "tier3" / "run-end-tasks.nra"});
    for (const auto* each : {&image, &tasks}) {
        for (const auto& arguments : std::vector<Arguments>{{"3"}, {"4"}}) {
            Pair pair(*each);
            const auto label = named(arguments) + (each == &tasks ? ", with tasks" : "");
            for (int i = 0; i < 3; ++i) pair.compare(label, arguments);
            const auto before = pair.counts();
            const auto whole = pair.compare(label, arguments).result;
            check_equal(whole.status, arguments.front() == "3" ? 1 : 0, label + " status");
            if (goes_on()) check_equal(pair.counts().finished - before.finished, std::uint64_t{1}, label + ": runs finished in native code");
            // A limit of the run's own count is the last one it does not reach.
            for (const auto steps : {whole.steps - 1, whole.steps, whole.steps + 1}) {
                pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                             [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
            }
            pair.compare(label + " profiled", arguments, [](nvm::RunLimits& limits) { limits.profile = true; });
            nvm::TierCache cache(*each, options_for(Tier3::Native));
            for (int i = 0; i < 3; ++i) {
                nvm::TierShadowHooks hooks;
                std::string report;
                hooks.report = [&](const std::string& text) { report += text; };
                hooks.every_heap = true;
                auto limits = limits_at(2, &cache);
                limits.tier_shadow = &hooks;
                const auto reference = run_captured(*each, limits_at(0), std::nullopt, arguments);
                Pair::same(run_captured(*each, limits, std::nullopt, arguments), reference, label + " beside a shadow");
                check(report.empty(), label + ": no difference: " + report);
            }
        }
    }
}

// A run beside a scheduler that has one frame from its start to its end: that
// frame is the most it holds. With its scope still open, the return is tier
// 1's, which refuses it.
NEURA_TEST(tier3, the_only_frame_of_a_run_ends_in_native_code) {
    const auto image_with = [](const std::string& last) {
        return nvr::load(nvr::encode(decompiler::assemble("nvr 1.14 profile 1\nentry 0\n\n"
            "type 0 text\ntype 1 array 0\ntype 2 signed 32\ntype 3 unsigned 64\n"
            "constant 0 type 2 bytes 07000000\ntransferable-layouts [ ]\n\ngraph 0 inputs 0 outputs [ ]\n\n"
            "function 0 parameters 1 result 2 frame [ 1 3 3 3 ]\n"
            "  block 0 graph 0 selector 0 inputs [ ]\n"
            "    exit scheduler scope-enter target 0 arguments [ ] result 1 resume 1 assign [ ]\n"
            "  block 1 graph 0 selector 0 inputs [ ]\n    exit " + last + "\n"
            "  block 2 graph 0 selector 0 inputs [ ]\n    exit return arguments [ constant:2:0 ] assign [ ]\n")));
    };
    const auto closed = image_with("scheduler scope-exit target 0 arguments [ ] result - resume 2 assign [ ]");
    const auto open = image_with("continue resume 2 assign [ ]");
    Pair ends(closed), refused(open);
    for (int i = 0; i < 4; ++i) {
        const auto before = ends.counts();
        const auto whole = ends.compare("one frame", {}).result;
        check(whole.completed && whole.status == 7, "the run completes");
        check(whole.peak_heap_cells > 0, "the frame is counted");
        if (i == 3 && goes_on()) check_equal(ends.counts().finished - before.finished, std::uint64_t{1}, "runs finished in native code");
        const auto trap = refused.compare("with the scope open", {}).result.trap;
        check(trap.detail.starts_with("return leaves an open scope"), "the return traps: " + trap.detail);
    }
}

// The last return comes in the middle of native code, after blocks it has
// counted and a call that wrote the count to the run: every step is counted
// once. The third function only gives the run a scheduler.
NEURA_TEST(tier3, the_steps_before_the_last_return_are_counted_once) {
    const auto image_with = [](const std::string& third) {
        const std::string block = " graph 0 selector 0 inputs [ ]\n    exit ";
        return nvr::load(nvr::encode(decompiler::assemble("nvr 1.14 profile 1\nentry 0\n\n"
            "type 0 text\ntype 1 array 0\ntype 2 signed 32\ntype 3 unsigned 64\n"
            "constant 0 type 2 bytes 07000000\ntransferable-layouts [ ]\n\ngraph 0 inputs 0 outputs [ ]\n\n"
            "function 0 parameters 1 result 2 frame [ 1 3 2 ]\n"
            "  block 0" + block + "continue resume 1 assign [ ]\n"
            "  block 1" + block + "continue resume 2 assign [ ]\n"
            "  block 2" + block + "continue resume 3 assign [ ]\n"
            "  block 3" + block + "call target 1 arguments [ ] result 2 resume 4 assign [ ]\n"
            "  block 4" + block + "continue resume 5 assign [ ]\n"
            "  block 5" + block + "return arguments [ constant:2:0 ] assign [ ]\n\n"
            "function 1 parameters 0 result 2 frame [ ]\n"
            "  block 0" + block + "continue resume 1 assign [ ]\n"
            "  block 1" + block + "return arguments [ constant:2:0 ] assign [ ]\n" + (third.empty() ? "" : "\n"
            "function 2 parameters 0 result 2 frame [ 3 ]\n"
            "  block 0" + block + third + "\n"
            "  block 1" + block + "scheduler scope-exit target 0 arguments [ ] result - resume 2 assign [ ]\n"
            "  block 2" + block + "return arguments [ constant:2:0 ] assign [ ]\n"))));
    };
    for (const std::string third : {"", "scheduler scope-enter target 0 arguments [ ] result 0 resume 1 assign [ ]"}) {
        const auto image = image_with(third);
        Pair pair(image);
        const std::string label = third.empty() ? "without a scheduler" : "beside a scheduler";
        for (int i = 0; i < 4; ++i) {
            const auto before = pair.counts();
            const auto whole = pair.compare(label, {}).result;
            check(whole.completed && whole.status == 7, label + ": the run completes");
            check_equal(whole.steps, std::uint64_t{8}, label + ": steps");
            if (i == 3 && goes_on()) {
                check_equal(pair.counts().finished - before.finished, std::uint64_t{1}, label + ": runs finished in native code");
                check_equal(pair.counts().entered - before.entered, std::uint64_t{1}, label + ": entries");
                check(pair.counts().steps - before.steps >= 4, label + ": the callee and the blocks after it are native");
            }
        }
        for (const std::uint64_t steps : {7, 8, 9}) {
            pair.compare(label + " with " + std::to_string(steps) + " steps", {},
                         [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
    }
}

// --- Where a chain ends: the machine stack ---------------------------------------------------

namespace {

std::vector<Arguments> deep_calls(const std::string& depth) {
    return {{"mutual", depth, "2"}, {"method", depth, "2"}, {"value", depth, "2"}, {"build", depth, "2"}, {"loop", depth, "2"},
            {"wide", depth, "2"},   {"read", depth, "2"},   {"fall", depth, "2"},  {"grow", depth, "4"},
            {"sway", depth, "2"},   {"real", depth, "2"}};
}

// A collection looks at every frame: with thousands of them, one comes after
// thousands of cells, not hundreds.
Adjust with_deep_frames(const Adjust& adjust = {}) {
    return [adjust](nvm::RunLimits& limits) {
        limits.soft_heap_window = 8192;
        if (adjust) adjust(limits);
    };
}

#ifdef __linux__
// Runs `body` on a thread with a stack of `bytes`, and throws here what it throws.
// (On memory of the caller's, if it gives any.)
void on_stack_of(std::size_t bytes, const std::function<void()>& body, void* memory = nullptr) {
    struct Work {
        const std::function<void()>& body;
        std::exception_ptr error;
    } work{body, nullptr};
    pthread_attr_t attributes;
    check(::pthread_attr_init(&attributes) == 0 && ::pthread_attr_setstacksize(&attributes, bytes) == 0, "a stack size");
    if (memory != nullptr) check(::pthread_attr_setstack(&attributes, memory, bytes) == 0, "a stack's place");
    pthread_t thread{};
    const int error = ::pthread_create(&thread, &attributes, [](void* argument) -> void* {
        auto& mine = *static_cast<Work*>(argument);
        try {
            mine.body();
        } catch (...) {
            mine.error = std::current_exception();
        }
        return nullptr;
    }, &work);
    ::pthread_attr_destroy(&attributes);
    check(error == 0, "a thread");
    ::pthread_join(thread, nullptr);
    if (work.error) std::rethrow_exception(work.error);
}

// Runs `body` as a server runs a request that may wait: on a stack of its own.
void on_request_stack(const std::function<void()>& body) {
    struct Work {
        const std::function<void()>& body;
        std::exception_ptr error;
    } work{body, nullptr};
    server::http::RequestStack stack;
    stack.prepare([](void* argument) noexcept {
        auto& mine = *static_cast<Work*>(argument);
        try {
            mine.body();
        } catch (...) {
            mine.error = std::current_exception();
        }
    }, &work);
    check(stack.resume(), "the call ends");
    if (work.error) std::rethrow_exception(work.error);
}
#endif

} // namespace

NEURA_TEST(tier3, a_chain_takes_at_most_half_of_the_stack_it_runs_on) {
    namespace bounds = util::stack_bounds;
    constexpr std::uintptr_t kib = 1024, mib = 1024 * kib;
    const std::uintptr_t low = 512 * mib;
    const bounds::Bounds none, thread{low, low + 8 * mib}, request{low * 2, low * 2 + 8 * mib};
    check_equal(bounds::floor_of(low + 8 * mib - 64, none, thread), low + 4 * mib - 32, "half of a thread's stack");
    check_equal(bounds::floor_of(low + 100 * kib, none, thread), low + 50 * kib, "half of what is left of it");
    check_equal(bounds::floor_of(low + 6 * mib, none, {low - 100 * mib, low + 8 * mib}), low + 2 * mib, "no more of a large one");
    check_equal(bounds::floor_of(low * 2 + 8 * mib - 64, request, thread), low * 2 + 7 * mib - 64, "a request's stack");
    check_equal(bounds::floor_of(low * 2 + 64 * kib, request, thread), low * 2 + 32 * kib, "the end of a request's stack");
    check_equal(bounds::floor_of(low * 3, request, thread), low * 3 - 256 * kib, "a stack nobody knows");
    // Chains inside chains, as the callbacks of host services make them,
    // never reach the end.
    auto here = low + 8 * mib;
    for (int i = 0; i < 100; ++i) {
        const auto next = bounds::floor_of(here - 1, none, thread);
        check(next > low && next < here, "a chain inside " + std::to_string(i) + " others has a floor above the stack's end");
        here = next + 1;
        if (here - low < 4) break;
    }
    // The stack this runs on: its bounds are known, and hold a chain.
    if (!jit::native::supported()) return;
    const auto mine = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    const auto floor = bounds::chain_floor();
    check(floor < mine && mine - floor > 512 * kib && mine - floor <= 4 * mib + 4 * kib,
          "a chain of this thread has " + std::to_string(mine - floor) + " bytes");
#ifdef __linux__
    for (const std::uintptr_t size : {256 * kib, 1 * mib, 64 * mib}) {
        on_stack_of(size, [&] {
            const auto top = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
            const auto room = top - bounds::chain_floor();
            check(room > size / 4 || room > 3 * mib, "a small thread's chain: " + std::to_string(room) + " bytes of " + std::to_string(size));
            check(room <= size / 2 + 4 * kib && room <= 4 * mib + 4 * kib, "it leaves half: " + std::to_string(room));
        });
    }
    if (!server::http::RequestStack::supported()) return;
    on_request_stack([&] {
        const auto top = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
        const auto room = top - bounds::chain_floor();
        check(room > 512 * kib && room <= mib + 4 * kib, "a request's chain: " + std::to_string(room) + " bytes");
    });
    check(bounds::chain_floor() <= mine && mine - bounds::chain_floor() > 512 * kib, "the thread's own bounds are back");
#endif
}

NEURA_TEST(tier3, calls_nest_as_deep_as_the_machine_stack_allows) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    for (const auto& arguments : deep_calls("9000")) {
        Pair pair(image);
        const auto label = named(arguments);
        const auto reference = pair.compare(label, arguments, with_deep_frames());
        for (int i = 0; i < 2; ++i) pair.against(reference, label, arguments, with_deep_frames());
        const auto before = pair.counts();
        pair.against(reference, label + " once more", arguments, with_deep_frames());
        const auto continued = pair.counts().continued - before.continued;
        const bool ends = !reference.result.completed;  // a trap ends the chain it is in
        if (goes_on() && !ends) check(continued < 200, label + ": the chain keeps its activations: " + std::to_string(continued) + " went on");
        pair.compare(label + " with concurrent collections", arguments,
                     with_deep_frames([](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; }));
        pair.compare(label + " profiled", arguments, with_deep_frames([](nvm::RunLimits& limits) { limits.profile = true; }));
        // The frame limit, inside the chain, at its end and past it.
        std::vector<std::uint32_t> limits{257, 4500, 8999, 9000, 9001, 9002, 9003};
        if (arguments[0] == "sway") {
            // The chains of small calls take 9,306 to 9,312 frames in the
            // first round and 9,314 to 9,320 in the second, when nothing has
            // to grow: the limit is met in each of them.
            limits = {257, 4500, 9002, 9100};
            for (std::uint32_t frames = 9305; frames <= 9320; ++frames) limits.push_back(frames);
        }
        bool enough = false;  // for the run to complete: it is then the run without a limit
        for (const auto frames : limits) {
            const auto adjust = with_deep_frames([&](nvm::RunLimits& limits) { limits.max_frames = frames; });
            const auto with = label + " with " + std::to_string(frames) + " frames";
            if (enough) pair.against(reference, with, arguments, adjust);
            else enough = pair.compare(with, arguments, adjust).result.completed;
        }
    }
    // Deeper than the default frame limit.
    Pair pair(image);
    const Arguments deeper{"mutual", "12000", "2"};
    const auto reference = pair.compare("past the frame limit", deeper, with_deep_frames());
    check(!reference.result.completed, "the frame limit ends the run");
    for (int i = 0; i < 2; ++i) pair.against(reference, "past the frame limit", deeper, with_deep_frames());
}

// An activation holds the frames of what is inlined in it as well (`nested`),
// and may be no larger than its return address and a word (`bare`): every
// frame limit up to and past the depth of the innermost frame.
NEURA_TEST(tier3, the_frame_limit_counts_the_frames_inlined_in_a_chain) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    for (const std::string kind : {"nested", "bare"}) {
        const Arguments arguments{kind, "40", "12"};
        Pair pair(image);
        for (int i = 0; i < 3; ++i) check(pair.compare(kind, arguments).result.completed, "the run completes");
        if (goes_on() && kind == "nested") check(pair.native.statistics().native_inlined > 0, "functions are inlined");
        std::uint32_t completed = 0;
        for (std::uint32_t frames = 1; frames <= 64; ++frames) {
            completed += pair.compare(kind + " with " + std::to_string(frames) + " frames", arguments,
                                      [&](nvm::RunLimits& limits) { limits.max_frames = frames; }).result.completed;
        }
        check(completed > 5 && completed < 25, "limits on both sides of the depth: " + std::to_string(completed));
    }
}

// The caches as the runs of a program leave them: short chains bring the
// arrivals, the deep one, which is the reference, the rest. That a deep chain
// repeated is still the same run, calls_nest_as_deep_as_the_machine_stack_allows
// shows. (A sway's second chain starts only deep, in the last run.)
static Captured compare_prepared(Pair& pair, Arguments arguments) {
    const auto depth = std::exchange(arguments[1], "9");
    for (int i = 0; i < 3; ++i) pair.compare(named(arguments), arguments, with_deep_frames());
    arguments[1] = depth;
    return pair.compare(named(arguments), arguments, with_deep_frames());
}

NEURA_TEST(tier3, step_and_cell_limits_stop_a_deep_chain_where_tier_0_stops) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    for (const auto& arguments : deep_calls("9000")) {
        Pair pair(image);
        const auto label = named(arguments);
        const auto whole = compare_prepared(pair, arguments);
        const auto& reference = whole.result;
        // On the way down and back.
        for (std::uint64_t part = 1; part < 8; ++part) {
            const auto steps = reference.steps * part / 8 + part;
            pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                         with_deep_frames([&](nvm::RunLimits& limits) { limits.max_steps = steps; }));
            const auto cells = reference.peak_heap_cells * part / 8 + part;
            pair.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                         with_deep_frames([&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; }));
        }
    }
}

#ifdef __linux__
// The same results as at tier 0 on the stacks of small threads and of requests.
NEURA_TEST(tier3, deep_calls_run_on_a_small_stack) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    for (const auto& arguments : deep_calls("9000")) {
        Pair pair(image);
        const auto label = named(arguments);
        const auto reference = compare_prepared(pair, arguments);
        const auto compare = [&](const std::string& where) {
            const auto before = pair.counts();
            pair.against(reference, label + where, arguments, with_deep_frames());
            return reference.result.completed ? pair.counts().continued - before.continued : 0;
        };
        std::vector<std::size_t> sizes{256, 512, 1024};
#ifndef __SANITIZE_ADDRESS__
        // (The runtime's own frames are several times as large with a sanitizer.)
        sizes.insert(sizes.begin(), 64);
#endif
        for (const auto kib : sizes) {
            on_stack_of(kib << 10, [&] {
                const auto continued = compare(" on a stack of " + std::to_string(kib) + " KiB");
                // The widest frames do not fit.
                if (goes_on() && kib == 256 && arguments[0] == "wide") {
                    check(continued > 0, label + ": the chain ends where the stack is spent");
                }
            });
        }
        if (server::http::RequestStack::supported()) on_request_stack([&] { compare(" on a request's stack"); });
    }
}

// A run goes on on another thread: its chains nest by the stack they are on
// now, not by the one of an earlier entry.
NEURA_TEST(tier3, a_run_that_changes_its_thread_nests_by_the_new_stack) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    constexpr std::uint64_t depth = 3000, rounds = 12;
    const Arguments arguments{"method", std::to_string(depth), std::to_string(rounds)};
    const auto label = named(arguments);
    const auto reference = run_captured(image, limits_at(0), std::nullopt, arguments).result;
    check(reference.completed, label + ": the run completes");
    nvm::TierCache cache(image, options_for(Tier3::Native));
    // Two stacks, one below the other: a floor of the upper one leaves the
    // lower one no room. The first native code runs on the upper one.
    constexpr std::size_t size = std::size_t{1} << 20;
    void* const memory = ::mmap(nullptr, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(memory != MAP_FAILED, "two stacks");
    const auto on = [&](bool upper, const std::function<void()>& body) {
        on_stack_of(size, body, static_cast<char*>(memory) + (upper ? size : 0));
    };
    on(true, [&] {
        for (int i = 0; i < 3; ++i) run_captured(image, limits_at(2, &cache), std::nullopt, arguments);
    });
    const auto continued = [&] { return cache.statistics().native.continued; };
    for (const bool upper_first : {false, true}) {
        const auto before = continued();
        {
            nvm::Execution execution(image, arguments, limits_at(2, &cache));
            const auto until = [&](std::uint64_t steps) {
                while (execution.steps() < steps) {
                    const auto event = execution.advance_slice(steps - execution.steps());
                    if (!event) continue;
                    if (event->kind != nvm::Event::Kind::HostRequest) break;
                    execution.complete(nvm::HostCompletion::ok());
                }
            };
            for (std::uint64_t part = 1; part <= 4; ++part) {
                const auto steps = part == 4 ? reference.steps : reference.steps * part / 4;
                on((part % 2 == 1) == upper_first, [&] { until(steps); });
            }
            check_equal(execution.steps(), reference.steps, label + ": steps on two threads in turn");
        }
        // A slice ends at most one chain. Without a chain on either stack
        // half of all returns would go on one by one.
        if (goes_on()) {
            check(continued() - before < 5 * depth, label + ": each stack holds its chains: " + std::to_string(continued() - before) + " went on");
        }
    }
    ::munmap(memory, 2 * size);
}
#endif

namespace {
// One run at tier 2 with a cache of its own, against tier 0.
nvm::TierStatistics in_a_fresh_cache(const nvr::Image& image, const Arguments& arguments) {
    const auto limits = [](std::uint8_t tier, nvm::TierCache* cache) {
        auto made = limits_at(tier, cache);
        with_deep_frames()(made);
        return made;
    };
    const auto reference = run_captured(image, limits(0, nullptr), std::nullopt, arguments);
    check(reference.result.completed, named(arguments) + ": the run completes");
    nvm::TierCache cache(image);
    Pair::same(run_captured(image, limits(2, &cache), std::nullopt, arguments), reference, named(arguments));
    return cache.statistics();
}
} // namespace

// The innermost call is the only one that is not inlined (`value`, `build`),
// or the only one of its function (`ended`): it is rare, and without code it
// ends the whole chain. It gets its code once the chains have lost enough.
NEURA_TEST(tier3, a_cold_call_at_the_end_of_deep_chains_gets_its_code) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    constexpr std::uint64_t depth = 4000;
    // The rounds of a run, and those by which the code is there: `ended`, whose
    // cold function is one more, takes longest. More rounds would only repeat
    // chains that have it, at tier 0 and under the verifier at some cost.
    struct Case {
        std::string kind;
        std::uint64_t rounds, within;
    };
    for (const auto& [kind, rounds, within] : std::vector<Case>{{"value", 100, 75}, {"build", 100, 75}, {"ended", 200, 150}}) {
        const Arguments arguments{kind, std::to_string(depth), std::to_string(rounds)};
        const auto counts = in_a_fresh_cache(image, arguments).native;
        if (!goes_on() || nvm::tier_eager() || nvm::tier3_after() != 0) continue;
        check(counts.continued < depth * within,
              named(arguments) + ": the chains keep their activations: " + std::to_string(counts.continued) + " went on");
    }
}

// Many cold functions, each called at the end of a few chains: their code
// would cost more than the chains lose.
NEURA_TEST(tier3, many_cold_calls_at_the_ends_of_deep_chains_are_not_compiled_at_once) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls-many-ends.nra"});
    for (const std::string depth : {"200", "1000", "4000"}) {
        const Arguments arguments{depth, "10"};
        const auto counts = in_a_fresh_cache(image, arguments);
        if (!goes_on() || nvm::tier_eager() || nvm::tier3_after() != 0) continue;
        check(counts.native_programs <= 2, named(arguments) + ": " + std::to_string(counts.native_programs) + " functions were compiled");
        // Only machine code goes on after such an end.
        if (counts.native_mode != "native") continue;
        check(counts.native.continued > 0, named(arguments) + ": chains end at cold calls");
    }
}

#ifdef __linux__
NEURA_TEST(tier3, a_request_stack_gives_back_the_memory_of_a_deep_call) {
    using server::http::RequestStack;
    if (!RequestStack::supported()) return;
    const auto resident = [](const void* low, std::size_t bytes) {
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        const auto from = reinterpret_cast<std::uintptr_t>(low) / page * page;
        std::vector<unsigned char> pages(bytes / page);
        check(::mincore(reinterpret_cast<void*>(from), pages.size() * page, pages.data()) == 0, "the pages of a stack");
        return static_cast<std::size_t>(std::count_if(pages.begin(), pages.end(), [](auto state) { return (state & 1U) != 0; })) * page;
    };
    struct Work {
        std::size_t depth;
        const char* top;
    } work{0, nullptr};
    // As a chain of native calls: a return address at least every 2 KiB. Which
    // byte of a frame is written is known only at run time, so that a compiler
    // keeps all of it.
    static const std::function<int(std::size_t)> down = [](std::size_t depth) -> int {
        volatile char frame[1024];
        const auto byte = depth % sizeof frame;
        frame[byte] = static_cast<char>(depth);
        return depth == 0 ? 0 : down(depth - 1) + frame[byte];
    };
    RequestStack stack;
    const auto call = [&](std::size_t depth) {
        work.depth = depth;
        stack.prepare([](void* argument) noexcept {
            auto& mine = *static_cast<Work*>(argument);
            mine.top = static_cast<const char*>(__builtin_frame_address(0));
            (void)down(mine.depth);
        }, &work);
        check(stack.resume(), "the call ends");
    };
    // (The page that is looked at counts, though it takes no memory.)
    constexpr std::size_t kib = 1024, seen = 1024 * kib, few = 8 * kib;
    const auto below = [&] { return resident(work.top - RequestStack::kept_bytes - seen, seen); };
    for (int i = 0; i < 3; ++i) {
        call(10);
        stack.trim();
        check(below() <= few, "a flat call: " + std::to_string(below()));
        call(700);
        check(below() > 400 * kib, "a deep call: " + std::to_string(below()));
        stack.trim();
        check(below() <= few, "after a deep call: " + std::to_string(below()));
        check(resident(work.top - 8 * kib, 8 * kib) > 0, "the top is kept");
    }
}

// Whichever word of the page below the kept part a call left something in: what
// lies below is given back. With nothing there, it stays.
NEURA_TEST(tier3, a_request_stack_sees_every_word_of_the_page_it_looks_at) {
    using server::http::RequestStack;
    if (!RequestStack::supported()) return;
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    RequestStack stack;
    const char* inside = nullptr; // In the stack's highest page.
    stack.prepare([](void* argument) noexcept {
        *static_cast<const char**>(argument) = static_cast<const char*>(__builtin_frame_address(0));
    }, &inside);
    check(stack.resume(), "the call ends");
    const auto top = (reinterpret_cast<std::uintptr_t>(inside) + page - 1) / page * page;
    auto* const looked = reinterpret_cast<volatile std::uint64_t*>(top - RequestStack::kept_bytes - page);
    auto* const below = reinterpret_cast<volatile char*>(top - RequestStack::kept_bytes - 2 * page);
    const auto words = page / sizeof(std::uint64_t);
    for (std::size_t word = 0; word <= words; ++word) {
        *below = 1;
        // One bit of it, another each time; and no word at the end.
        if (word < words) looked[word] = std::uint64_t{1} << (word % 64);
        stack.trim();
        check((*below == 0) == (word < words), "after a value in word " + std::to_string(word));
        if (word < words) check(looked[word] == 0, "the page itself is given back, word " + std::to_string(word));
    }
}
#endif

NEURA_TEST(tier3, a_deadline_inside_a_deep_chain_is_seen_in_time) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-calls.nra"});
    for (const auto& arguments : std::vector<Arguments>{{"mutual", "9000", "2"}, {"loop", "5000", "2"}, {"build", "9000", "2"}}) {
        const auto label = named(arguments);
        nvm::TierCache cache(image, options_for(Tier3::Native));
        for (int i = 0; i < 3; ++i) run_captured(image, limits_at(2, &cache), std::nullopt, arguments);
        Watched whole;
        whole.run(image, limits_at(2, &cache), arguments);
        check(whole.finished && whole.reads.size() > 10, label + ": the clock is read all along the chain: " + std::to_string(whole.reads.size()));
        for (std::size_t i = 1; i < whole.reads.size(); ++i) {
            check(whole.reads[i] - whole.reads[i - 1] <= interval, label + ": an interval at most between two readings");
        }
        for (std::uint64_t at = interval / 2; at < whole.steps; at += whole.steps / 7) {
            Watched late;
            late.run(image, limits_at(2, &cache), arguments, static_cast<std::int64_t>(at));
            check_equal(late.error, std::string("request deadline passed"), label + ": the run stops at its deadline");
            check(late.steps >= at && late.steps - at <= interval, label + ": it stops within an interval: " + std::to_string(late.steps) +
                                                                      " for " + std::to_string(at));
            // Every frame and the heap are those of a run at tier 0 stopped there.
            Watched reference;
            reference.stop(image, limits_at(0), arguments, late.steps);
            check(late.frames.size() == reference.frames.size() && late.heap == reference.heap, label + ": the state at its end");
            for (std::size_t i = 0; i < late.frames.size(); ++i) {
                check(late.frames[i].function == reference.frames[i].function && late.frames[i].block == reference.frames[i].block &&
                          late.frames[i].return_block == reference.frames[i].return_block,
                      label + ": frame " + std::to_string(i));
            }
        }
    }
}

// Recursions that keep no frames of the run while they go down: the clock is
// read in them as often as elsewhere, and a run that a deadline or a
// cancellation ends there has the frames and the heap it has at tier 0.
NEURA_TEST(tier3, a_deadline_or_a_cancellation_inside_a_recursion_is_seen_in_time) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "watched-recursion.nra"});
    const auto limits = [](std::uint8_t tier, nvm::TierCache* cache = nullptr) {
        auto deep = limits_at(tier, cache);
        deep.max_frames = 100'000;
        return deep;
    };
    for (const std::string kind : {"count", "spread", "rotate", "total", "grow"}) {
        const Arguments arguments{kind};
        nvm::TierCache cache(image, options_for(Tier3::Native));
        for (int i = 0; i < 3; ++i) run_captured(image, limits(2, &cache), std::nullopt, arguments);
        const auto same_state = [&](const Watched& run, const std::string& label) {
            Watched reference;
            reference.stop(image, limits(0), arguments, run.steps);
            check(run.frames.size() == reference.frames.size() && run.heap == reference.heap, label + ": the state at its end");
            for (std::size_t i = 0; i < run.frames.size() && i < reference.frames.size(); ++i) {
                check(run.frames[i].function == reference.frames[i].function && run.frames[i].block == reference.frames[i].block &&
                          run.frames[i].return_block == reference.frames[i].return_block,
                      label + ": frame " + std::to_string(i));
            }
        };
        Watched whole;
        whole.run(image, limits(2, &cache), arguments);
        check(whole.finished && whole.reads.size() > 5, kind + ": the clock is read: " + std::to_string(whole.reads.size()));
        for (std::size_t i = 1; i < whole.reads.size(); ++i) {
            check(whole.reads[i] - whole.reads[i - 1] <= interval, kind + ": an interval at most between two readings");
        }
        check(whole.steps - whole.reads.back() <= interval, kind + ": and after the last one");
        for (std::uint64_t at = interval / 2; at < whole.steps; at += whole.steps / 9) {
            Watched late;
            late.run(image, limits(2, &cache), arguments, static_cast<std::int64_t>(at));
            const auto label = kind + " with a deadline at " + std::to_string(at);
            if (whole.reads.back() < at) {
                check(late.finished, label + ": no reading is left to see it");
                continue;
            }
            check_equal(late.error, std::string("request deadline passed"), label);
            check(late.steps >= at && late.steps - at <= interval, label + ": it stops at " + std::to_string(late.steps));
            same_state(late, label);
        }
        for (std::size_t reading = 1; reading <= whole.reads.size(); reading += 1 + whole.reads.size() / 9) {
            Watched stopped;
            stopped.cancelled_after = reading;
            stopped.run(image, limits(2, &cache), arguments);
            const auto label = kind + " cancelled at reading " + std::to_string(reading);
            check(stopped.steps - whole.reads[reading - 1] <= interval, label + ": it stops at " + std::to_string(stopped.steps));
            if (!stopped.finished) same_state(stopped, label);
        }
    }
}

// Native frames are written to the run's stack only where something reads
// it. Here many are at once: more than the stack has headers for at first,
// each with its own block and size. Tier 1 goes on in them where a step limit
// ends native code, and a small heap has them hold the roots of a collection.
NEURA_TEST(tier3, many_native_frames_are_written_to_the_stack_at_once) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "deep-frames.nra"});
    for (const auto& arguments : std::vector<Arguments>{{"1", "2"}, {"9", "4"}, {"40", "6"}, {"41", "1"}, {"300", "50"}}) {
        Pair pair(image);
        const auto label = named(arguments);
        Captured whole;
        for (int i = 0; i < 4; ++i) whole = pair.compare(label, arguments);
        check(whole.result.completed, label + ": the run completes");
        const auto stride = std::max<std::uint64_t>(1, whole.result.steps / 25) | 1;
        for (std::uint64_t steps = whole.result.steps / 3; steps < whole.result.steps; steps += stride) {
            pair.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (const auto cells : {whole.result.peak_heap_cells, whole.result.peak_heap_cells - 1,
                                 whole.result.peak_heap_cells * 3 / 4, whole.result.peak_heap_cells / 2}) {
            pair.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                         [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
    }
}

} // namespace neura::testing
