// Returns and calls between native activations (State::tier3_go_on;
// docs/runtime/NVM.md, "Execution tiers"): where an activation ends at a
// return into a caller that has none, or at a callee past the native depth,
// the run goes on in the native code there without a round of the
// dispatcher. It is observably the run at tier 0, wherever a limit is
// reached, a request's deadline passes or a check fails. Part of the `tier3`
// suite (backend-tier3).
#include "jit/tier3_native.hpp"
#include "graph_test_support.hpp"

#include "backend/converter.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"

#include <atomic>
#include <chrono>
#include <functional>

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
        const auto run = [&](std::uint8_t tier, nvm::TierCache* cache) {
            auto limits = limits_at(tier, cache);
            if (adjust) adjust(limits);
            return run_captured(image, limits, std::nullopt, arguments);
        };
        auto reference = run(0, nullptr);
        same(run(2, &native), reference, label + ", native");
        same(run(2, &interpreted), reference, label + ", interpreted");
        same(run(2, &silent), reference, label + ", native without statistics");
        return reference;
    }

    nvm::NativeCounts counts() const { return native.statistics().native; }
};

std::string named(const Arguments& arguments) {
    std::string label;
    for (const auto& argument : arguments) label += (label.empty() ? "" : " ") + argument;
    return label;
}

nvr::Image returns_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "returns.nra"});
}

} // namespace

NEURA_TEST(tier3, a_return_past_the_native_depth_goes_on_in_native_code) {
    const auto image = returns_image(environment);
    for (const auto& arguments : std::vector<Arguments>{
             {"mutual", "700", "3"}, {"nest", "700", "3"}, {"nest", "3", "40"}, {"mutual", "255", "3"},
             {"mutual", "256", "3"}, {"mutual", "257", "3"}, {"mutual", "258", "3"}, {"fall", "5", "9"},
             {"fall", "6", "9"}, {"hold", "4", "30"}, {"hold", "300", "3"}}) {
        for (const std::uint32_t native_after : {1U, 3U, 40U}) {
            Pair pair(image, native_after);
            const auto label = named(arguments) + " native after " + std::to_string(native_after);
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
    // 700 calls deep: one activation nests 256 calls. The caller of each
    // call past them has none when the callee returns.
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
    // up on the way down, some on the way back, past the native depth.
    const auto image = returns_image(environment);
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
    // A call can go on too, as the one past the native depth does: that is one
    // or two here, where the returns are some 260.
    check(went_on(1) < 10, "the first returns do not go on: " + std::to_string(went_on(1)));
    check(went_on(2) > went_on(1) + 50 && after[2].native_bytes > after[1].native_bytes,
          "many returns make the code and go on in it: " + std::to_string(went_on(2)));
    check(went_on(3) > went_on(2), "every return goes on once it is made");
}

NEURA_TEST(tier3, native_code_that_goes_on_keeps_the_interval_between_clock_reads) {
    // The deadline passes while the program's first request is answered. The
    // run stops at the next clock read, at most 1024 steps after the one
    // before the request, and at the same step as at tier 0.
    const auto image = returns_image(environment);
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    nvm::TierCache cache(image, options_for(Tier3::Native));
    for (int i = 0; i < 3; ++i) run_captured(image, limits_at(2, &cache), std::nullopt, {"mutual", "400", "3"});
    const std::atomic<bool> cancelled{false};
    const auto stopped_after = [&](std::uint8_t tier, const Arguments& arguments) {
        auto limits = limits_at(tier, tier == 0 ? nullptr : &cache);
        limits.request_cancelled = &cancelled;
        limits.request_deadline = now() + 300'000'000;
        nvm::Execution execution(image, arguments, limits);
        const auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::HostRequest, "the program's first request");
        const auto requested = execution.steps();
        while (now() <= limits.request_deadline) {}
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
        check(reference <= 1024, "tier 0 reads the clock within 1024 steps");
        check_equal(stopped_after(2, arguments), reference, named(arguments) + ": steps after the request");
    }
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
        check(stopped <= run.result.steps / 1000 + 2,
              named(arguments) + ": native code stops once for a clock read: " + std::to_string(stopped) + " times in " +
                  std::to_string(run.result.steps) + " steps");
        // A step limit a few steps past a clock read, or short of one, is
        // still met at its step.
        for (std::uint64_t steps = 1000; steps < 1060; steps += 3) {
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

} // namespace neura::testing
