// Tier 1 in the executor (docs/runtime/NVM.md, "Execution tiers"): a run
// that evaluates proven lifted blocks natively is observably the same as one
// that evaluates every graph by reference, whatever the image's LIFT hints
// claim, and fleets and parallel items use the lifted blocks too.
#include "graph_test_support.hpp"

#include "lift/hints.hpp"
#include "nvm/block_plan.hpp"
#include "nvm/fleet.hpp"
#include "nvm/graph_device.hpp"
#include "nvm/tier1.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

// Lifts every block the first time it runs, so that small programs exercise
// tier 1. The thresholds change only when blocks are lifted.
nvm::TierOptions eager() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    return options;
}

nvm::RunLimits tier_limits(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    return limits;
}

void check_same_capture(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
    for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i) {
        check_same_request(actual.requests[i], expected.requests[i], label);
    }
}

// Runs `image` at tier 0 and at tier 1 with a fresh cache, checks the two
// runs agree, and returns the cache's statistics.
nvm::TierStatistics compare_tiers(const nvr::Image& image, const std::string& label,
                                  const std::vector<std::string>& arguments = {}) {
    const auto reference = run_captured(image, tier_limits(0), std::nullopt, arguments);
    nvm::TierCache cache(image, eager());
    const auto lifted = run_captured(image, tier_limits(1, &cache), std::nullopt, arguments);
    check_same_capture(lifted, reference, label);
    return cache.statistics();
}

nvr::Image computation(const Environment& environment) {
    return build_program({program_path(environment, "computation")});
}

// Replaces the image's LIFT section with `section`.
nvr::Image with_section(nvr::Image image, std::vector<std::uint8_t> section) {
    lift::strip_hints(image);
    nvr::RawSection raw;
    raw.tag = lift::hint_tag;
    raw.data = std::move(section);
    image.other_sections.push_back(std::move(raw));
    std::sort(image.other_sections.begin(), image.other_sections.end(),
              [](const nvr::RawSection& a, const nvr::RawSection& b) { return a.tag < b.tag; });
    return nvr::load(nvr::encode(image));
}

const std::vector<std::uint8_t>& hint_bytes(const nvr::Image& image) {
    for (const auto& section : image.other_sections) {
        if (section.tag == lift::hint_tag) return section.data;
    }
    throw std::runtime_error("the image has no LIFT section");
}

// Flips the operation of every binary expression of a form: + and -, * and
// /, < and >=, == and !=, & and |. The structural proof fails for each, so
// no tampered hint can lift its block.
lift::ExpressionPtr tampered(const lift::ExpressionPtr& e, std::map<const lift::Expression*, lift::ExpressionPtr>& done) {
    if (!e) return e;
    if (const auto it = done.find(e.get()); it != done.end()) return it->second;
    auto copy = std::make_shared<lift::Expression>(*e);
    for (auto& operand : copy->operands) operand = tampered(operand, done);
    static const std::map<std::string, std::string> swaps{
        {"+", "-"}, {"-", "+"}, {"*", "/"}, {"/", "*"}, {"<", ">="}, {">=", "<"}, {">", "<="}, {"<=", ">"},
        {"==", "!="}, {"!=", "=="}, {"&", "|"}, {"|", "&"}, {"&&", "||"}, {"||", "&&"}};
    if (const auto it = swaps.find(copy->op); copy->kind == lift::Expression::Kind::Binary && it != swaps.end()) {
        copy->op = it->second;
    }
    return done.emplace(e.get(), copy).first->second;
}

} // namespace

NEURA_TEST(tier, pause_histogram_preserves_the_latency_threshold) {
    for (std::uint64_t us = 0; us < 128; ++us)
        check_equal(nvm::pause_upper_us(nvm::pause_bucket(us)), us, "exact short pause");
    for (unsigned shift = 7; shift < 64; ++shift) {
        const auto low = std::uint64_t{1} << shift;
        const auto high = low + (low - 1);
        check_equal(nvm::pause_upper_us(nvm::pause_bucket(low)), low == 512 ? 999 : high, "bucket start");
        check_equal(nvm::pause_upper_us(nvm::pause_bucket(high)), high, "bucket end");
    }
    for (std::uint64_t us = 512; us < 1024; ++us) {
        const auto bound = nvm::pause_upper_us(nvm::pause_bucket(us));
        check_equal(bound, std::uint64_t{us < 1000 ? 999U : 1023U}, "one millisecond boundary");
    }
}

NEURA_TEST(tier, one_collection_reports_its_maximum_at_the_tail) {
    using Times = nvm::TierTimes;
    Times times(Times::Clock::now());
    const auto previous = times.enter(Times::Category::Collection);
    times.enter(previous);
    const auto report = times.describe(Times::Clock::now());
    const auto start = report.find(", max ");
    check(start != std::string::npos, "a collection maximum is reported");
    const auto maximum = report.substr(start + 6, report.find(" us", start) - (start + 6));
    check(report.find("p99.9 <= " + maximum + " us") != std::string::npos, "the p99.9 bound equals the maximum");
}

NEURA_TEST(tier, programs_match_the_reference_tier) {
    std::uint64_t lifted = 0;
    std::uint64_t hinted = 0;
    for (const auto* name : {"computation", "collections", "integers", "floats", "objects", "interfaces",
                             "control-and-updates", "closures", "generics", "recursive-enums"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto statistics = compare_tiers(image, name);
        lifted += statistics.steps.lifted;
        hinted += statistics.lifted_by_hint;
        if (nvm::tier_ceiling() >= 1) check_equal(statistics.steps.declined + statistics.steps.lifted + statistics.steps.wired +
                        statistics.steps.empty + statistics.steps.reference,
                    run_captured(image, tier_limits(0)).result.steps, std::string(name) + " steps by tier");
    }
    // NEURA_TIER=0 in the environment keeps every run on tier 0.
    if (nvm::tier_ceiling() >= 1) {
        check(lifted > 0, "tier 1 ran lifted blocks");
        check(hinted > 0, "hinted blocks were lifted");
    }
}

// A cache with helpers (TierOptions::proof_helpers, as `neura run` uses) proves
// the blocks that become due on other threads while the run goes on. The run
// is tier 0's whatever the helpers have settled when it asks, and what it
// lifts in the end is what a run that proves each block where it becomes due
// lifts: the helpers change when a block is lifted, never whether.
NEURA_TEST(tier, blocks_proved_by_helpers_beside_the_run_leave_the_run_as_it_is) {
    if (nvm::tier_ceiling() < 1) return;
    std::uint64_t lifted = 0;
    for (const auto* name : {"computation", "collections", "floats", "objects", "closures", "recursive-enums"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto reference = run_captured(image, tier_limits(0));
        for (const std::uint8_t tier : {std::uint8_t{1}, std::uint8_t{2}}) {
            nvm::TierCache inline_cache(image);
            check_same_capture(run_captured(image, tier_limits(tier, &inline_cache)), reference,
                               std::string(name) + " proved where blocks become due");
            for (const std::uint32_t helpers : {1U, 3U}) {
                nvm::TierOptions options;
                options.proof_helpers = helpers;
                const auto label = std::string(name) + " at tier " + std::to_string(tier) + " with " +
                                   std::to_string(helpers) + " helpers";
                std::uint64_t by_hint = 0;
                {
                    nvm::TierCache cache(image, options);
                    // Twice: the second run finds settled what the first queued.
                    check_same_capture(run_captured(image, tier_limits(tier, &cache)), reference, label);
                    check_same_capture(run_captured(image, tier_limits(tier, &cache)), reference, label + ", again");
                    // A third after the queue has emptied: every block the
                    // runs made due is settled by now or being settled.
                    while (cache.proofs_pending()) std::this_thread::yield();
                    check_same_capture(run_captured(image, tier_limits(tier, &cache)), reference, label + ", settled");
                    // An attempt a helper has taken off the queue may still
                    // be under way.
                    const auto patience = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (cache.statistics().lifted_by_hint < inline_cache.statistics().lifted_by_hint &&
                           std::chrono::steady_clock::now() < patience) {
                        std::this_thread::yield();
                    }
                    by_hint = cache.statistics().lifted_by_hint;
                    lifted += cache.statistics().steps.lifted + cache.statistics().steps.region;
                }
                check(by_hint > 0, label + ": the helpers lifted hinted blocks");
                check(by_hint >= inline_cache.statistics().lifted_by_hint,
                      label + ": every block lifted without helpers is lifted with them");
            }
        }
    }
    check(lifted > 0, "runs with helpers ran lifted blocks");
}

NEURA_TEST(tier, a_deferred_block_can_reuse_a_proof_only_with_the_same_inputs) {
    auto image = computation(environment);
    for (const auto& [key, hint] : lift::decode_hints(image)) {
        const auto [function, block] = key;
        auto& blocks = image.functions[function].blocks;
        auto copy = blocks[block];
        if (copy.inputs.size() != 2 || copy.inputs[0].kind != nvr::ValueKind::Slot ||
            copy.inputs[1].kind != nvr::ValueKind::Slot || copy.inputs[0].type != copy.inputs[1].type ||
            copy.inputs[0].index == copy.inputs[1].index) continue;
        // The unreachable copies exercise the cache directly. Renaming the
        // two inputs leaves their alias pattern intact. Reading one slot
        // twice instead changes the proof key, even for the same graph.
        const auto renamed = static_cast<std::uint32_t>(blocks.size());
        std::swap(copy.inputs[0], copy.inputs[1]);
        blocks.push_back(copy);
        copy.inputs[1] = copy.inputs[0];
        blocks.push_back(copy);
        const auto validated = nvr::load(nvr::encode(image));
        nvm::TierCache cache(validated, nvm::TierOptions::browser());
        check(!cache.resolve(function, block, 32).settled && cache.proofs_pending(), "fresh proof waits for idle");
        while (cache.proofs_pending()) cache.prove_one_idle();
        const auto proven = cache.lookup(function, block);
        check(proven.settled && proven.block, "the original hint proved");
        const auto reused = cache.resolve(function, renamed, 32);
        check(reused.settled && reused.block == proven.block && !cache.proofs_pending(), "reuse without queueing");
        check(cache.lookup(function, renamed).block == proven.block, "the next lookup sees the same proof");
        check(!cache.resolve(function, renamed + 1, 32).settled && cache.proofs_pending(), "alias needs its own proof");
        return;
    }
    check(false, "the fixture needs two distinct slots of the same type");
}

// A cache whose hinted blocks were proved ahead (as the server's zygote
// proves them for the workers it forks) gives the run of tier 0, and that
// run finds its hinted blocks lifted without proving one itself.
NEURA_TEST(tier, hinted_blocks_proved_ahead_are_the_proofs_a_run_would_make) {
    if (nvm::tier_ceiling() < 1) return;
    for (const auto* name : {"computation", "collections", "closures"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto reference = run_captured(image, tier_limits(0));
        nvm::TierCache lazy(image, eager());
        check_same_capture(run_captured(image, tier_limits(1, &lazy)), reference, std::string(name) + " proved as it runs");
        nvm::TierCache ahead(image, eager());
        const auto settled = ahead.prove_hints(std::chrono::steady_clock::time_point::max());
        const auto before = ahead.statistics();
        check_equal(settled, static_cast<std::size_t>(before.hinted), std::string(name) + ": every hinted block settled");
        check(before.lifted_by_hint >= lazy.statistics().lifted_by_hint,
              std::string(name) + ": no fewer blocks lifted ahead than a run lifts by hint");
        // A reusable worker seeds each assignment from the untouched
        // zygote cache. Neither hotness nor run events may cross requests.
        for (int request = 0; request < 2; ++request) {
            nvm::TierCache fresh(ahead, eager());
            check_equal(fresh.count_region(image.entry, 0), std::uint64_t{1}, "fresh region counter");
            check_same_capture(run_captured(image, tier_limits(1, &fresh)), reference, std::string(name) + " seeded");
            const auto stats = fresh.statistics();
            check(stats.steps.lifted > 0 && stats.lifted_by_hint == 0, "worker used existing proofs");
        }
        check(ahead.statistics().steps.lifted == 0, "worker left the zygote cache untouched");
        check_same_capture(run_captured(image, tier_limits(1, &ahead)), reference, std::string(name) + " proved ahead");
        check_equal(ahead.statistics().lifted_by_hint, before.lifted_by_hint, std::string(name) + ": the run proved no hint");
        // Plans prepared after the proofs, and without any: the first run
        // takes them, the later ones get none, and all are the same.
        for (const bool proved : {true, false}) {
            auto options = eager();
            options.record_statistics = false;
            nvm::TierCache prepared(image, options);
            if (proved) prepared.prove_hints(std::chrono::steady_clock::time_point::max());
            prepared.prepare_plans();
            check(prepared.prepared_plans() != nullptr, "plans prepared");
            for (const std::uint32_t tier : {2U, 1U, 2U}) {
                check_same_capture(run_captured(image, tier_limits(tier, &prepared)), reference,
                                   std::string(name) + (proved ? " prepared, proved" : " prepared, unproved"));
                check(prepared.take_prepared_plans() == nullptr, "the first run took the plans");
            }
            check(nvm::TierCache(prepared, options).prepared_plans() == nullptr, "a seeded cache has no plans");
        }
        // No time: nothing is proved, and the run is the same.
        nvm::TierCache none(image, eager());
        check_equal(none.prove_hints(std::chrono::steady_clock::time_point::min()), std::size_t{0},
                    std::string(name) + ": nothing proved without time");
        nvm::TierCache unproved(none, eager());
        check_same_capture(run_captured(image, tier_limits(1, &unproved)), reference, std::string(name) + " unproved");
        check(unproved.statistics().lifted_by_hint > 0 && none.statistics().lifted_by_hint == 0,
              "worker proved missing hints privately");
        check_same_capture(run_captured(image, tier_limits(1, &none)), reference, std::string(name) + " with no time");
    }
}

// Checks every prepared plan against the image itself.
void check_plans(const nvr::Image& image, const nvm::PreparedPlans& table, const std::string& name) {
    using Tier = nvm::BlockPlan::Tier;
    check_equal(table.first.size(), image.functions.size(), name + ": functions");
    std::size_t at = 0;
    std::size_t input = 0;
    for (std::size_t f = 0; f < image.functions.size(); ++f) {
        check_equal(table.first[f], at, name + ": a function's first plan");
        for (const auto& block : image.functions[f].blocks) {
            const auto& plan = table.plans.at(at++);
            check(plan.decoded, name + ": decoded");
            const auto exits = block.exits.size();
            check_equal(std::size_t{plan.selector_lanes}, exits == 1 ? std::size_t{0} : std::size_t{nvr::selector_lanes(exits)},
                        name + ": selector lanes");
            check_equal(plan.first_input, input, name + ": first input");
            std::vector<std::pair<std::uint32_t, std::uint32_t>> lanes;
            for (std::uint32_t i = 0; i < block.inputs.size(); ++i) {
                const auto count = nvr::lane_count(image.types[block.inputs[i].type]);
                check_equal(std::size_t{table.input_lanes.at(input++)}, std::size_t{count}, name + ": lanes of an input");
                for (std::uint32_t bit = 0; bit < count; ++bit) lanes.emplace_back(i, bit);
            }
            // Only a block that no proof can lift is out of the regions.
            using Region = nvm::BlockPlan::RegionState;
            check(plan.region_state == (plan.tier == Tier::Reference  ? Region::Settled
                                        : plan.tier == Tier::Counting ? Region::Unknown
                                                                      : Region::Counting),
                  name + ": the state of a region");
            const auto& graph = image.graphs[block.graph];
            check_equal(plan.tier == Tier::Wired, graph.nodes.empty() && !graph.outputs.empty(), name + ": wired");
            if (plan.tier != Tier::Wired) continue;
            for (std::size_t lane = 0; lane < graph.outputs.size(); ++lane) {
                const auto& source = table.wire_sources.at(plan.first_wire + lane);
                check(std::pair(source.input, source.bit) == lanes.at(graph.outputs[lane]), name + ": the source of a wire");
            }
        }
    }
    check_equal(table.plans.size(), at, name + ": plans");
    check_equal(table.input_lanes.size(), input, name + ": inputs");
}

// What prepared plans say of blocks that run by reference or are wired, which
// a cache that lifts every block at once hardly uses.
NEURA_TEST(tier, prepared_plans_serve_blocks_that_are_not_lifted) {
    if (nvm::tier_ceiling() < 1) return;
    std::uint64_t wired = 0;
    for (const auto* name : {"computation", "collections", "closures", "control-and-updates", "recursive-enums"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto reference = run_captured(image, tier_limits(0));
        nvm::TierOptions options;
        options.hint_after = options.search_after = std::numeric_limits<std::uint32_t>::max();
        {
            nvm::TierCache counting(image, options);
            check_same_capture(run_captured(image, tier_limits(1, &counting)), reference, std::string(name) + " unlifted");
            const auto steps = counting.statistics().steps;
            check(steps.reference > 0, std::string(name) + " ran blocks by reference");
            wired += steps.wired;
        }
        options.record_statistics = false;
        for (const std::uint32_t tier : {1U, 2U}) {
            nvm::TierCache cache(image, options);
            cache.prepare_plans();
            check_plans(image, *cache.prepared_plans(), name);
            check_same_capture(run_captured(image, tier_limits(tier, &cache)), reference,
                               std::string(name) + " prepared, unlifted, tier " + std::to_string(tier));
        }
    }
    check(wired > 0, "the programs ran wired blocks");
}

// Prepared plans are where a run starts: its blocks still become due, are
// lifted and get their regions.
NEURA_TEST(tier, a_run_with_prepared_plans_reaches_the_higher_tiers) {
    if (nvm::tier_ceiling() < 2) return;
    const auto image = computation(environment);
    auto options = eager();
    options.region_after = 1;
    options.record_statistics = false;
    using Tier = nvm::BlockPlan::Tier;
    for (const bool proved : {false, true}) {
        const std::string label = proved ? "proved ahead" : "not proved ahead";
        nvm::TierCache cache(image, options);
        if (proved) cache.prove_hints(std::chrono::steady_clock::time_point::max());
        cache.prepare_plans();
        const auto made = cache.prepared_plans()->plans;
        const auto& plans = cache.prepared_plans()->plans;
        check(std::none_of(made.begin(), made.end(), [](const auto& plan) { return plan.region != nullptr; }),
              label + ": no region before the run");
        check_equal(std::any_of(made.begin(), made.end(), [](const auto& plan) { return plan.tier == Tier::Lifted; }), proved,
                    label + ": lifted before the run");
        (void)run_captured(image, tier_limits(2, &cache));
        std::size_t lifted = 0;
        std::size_t regions = 0;
        for (std::size_t i = 0; i < plans.size(); ++i) {
            lifted += made[i].tier == Tier::Counting && plans[i].tier == Tier::Lifted ? 1 : 0;
            // Of the blocks the plans gave as lifted, where there are any.
            regions += (made[i].tier == Tier::Lifted || !proved) && plans[i].region != nullptr ? 1 : 0;
        }
        // With every hint proved ahead there may be nothing left to lift.
        check(proved || lifted > 0, label + ": the run lifted blocks of the prepared plans");
        check(regions > 0, label + ": the run formed regions from the prepared plans");
    }
}

NEURA_TEST(tier, plans_are_prepared_once_and_without_statistics) {
    const auto image = computation(environment);
    const auto refused = [](nvm::TierCache& cache) {
        try {
            cache.prepare_plans();
        } catch (const std::logic_error&) {
            return true;
        }
        return false;
    };
    nvm::TierCache recording(image, eager());
    check(refused(recording) && recording.prepared_plans() == nullptr, "a cache that records statistics has no plans");
    auto options = eager();
    options.record_statistics = false;
    nvm::TierCache cache(image, options);
    cache.prepare_plans();
    const auto* table = cache.prepared_plans();
    check(refused(cache) && cache.prepared_plans() == table, "a second preparation");
    check(cache.take_prepared_plans() == table, "the first plans are still there");
    check(refused(cache) && cache.prepared_plans() == table, "a preparation after a run took the plans");
}

#if defined(__linux__)
// As the server's zygote and its one-shot workers: each forked child finds
// the plans as they were made, runs with them, and leaves the parent's as
// they were.
NEURA_TEST(tier, prepared_plans_of_a_forking_process_stay_as_made) {
    if (nvm::tier_ceiling() < 1) return;
    for (const auto* name : {"computation", "collections", "closures"}) {
        const auto image = build_program({program_path(environment, name)});
        const auto reference = run_captured(image, tier_limits(0));
        auto options = eager();
        options.region_after = 1;
        options.record_statistics = false;
        nvm::TierCache cache(image, options);
        cache.prove_hints(std::chrono::steady_clock::time_point::max());
        cache.prepare_plans();
        const auto* table = cache.prepared_plans();
        const auto bytes = [](const auto& items) {
            const auto view = std::as_bytes(std::span(items));
            return std::vector<std::byte>(view.begin(), view.end());
        };
        const auto snapshot = [&] {
            return std::array{bytes(table->plans), bytes(table->first), bytes(table->input_lanes), bytes(table->wire_sources)};
        };
        const auto made = snapshot();
        for (int child = 0; child < 2; ++child) {
            const auto pid = ::fork();
            if (pid == 0) {
                int status = 1;
                try {
                    if (snapshot() != made) ::_exit(2);
                    check_same_capture(run_captured(image, tier_limits(2, &cache)), reference, name);
                    if (cache.take_prepared_plans() != nullptr) ::_exit(3);
                    // The run did write into the plans: what is compared
                    // below is not merely untouched.
                    status = bytes(table->plans) != made[0] ? 0 : 4;
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "%s: %s\n", name, error.what());
                }
                ::_exit(status);
            }
            check(pid > 0, "fork");
            int status = 0;
            check(::waitpid(pid, &status, 0) == pid && WIFEXITED(status), "the child ended");
            check_equal(WEXITSTATUS(status), 0, std::string(name) + ": a forked run with prepared plans");
            check(snapshot() == made, std::string(name) + ": the parent's plans are as made");
        }
        // Threads that ask at once: one gets them.
        std::atomic<int> taken{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&] {
                if (const auto* plans = cache.take_prepared_plans()) taken += plans == table ? 1 : 100;
            });
        }
        for (auto& thread : threads) thread.join();
        check_equal(taken.load(), 1, "one caller got the parent's plans, which no child took");
    }
}
#endif

NEURA_TEST(tier, traps_and_limits_match_the_reference_tier) {
    std::vector<std::pair<std::string, nvr::Image>> traps;
    for (const auto* name : {"overflow", "index-out-of-bounds", "deep-recursion", "endless-loop", "message-trap",
                             "nil-receiver", "use-after-destroy", "recursive-enum-depth"}) {
        traps.emplace_back(name, build_program({backend_dir(environment) / "traps" / (std::string(name) + ".nra")}));
    }
    // Checked source cannot read a field before its store: the image is forged.
    traps.emplace_back("uninitialized-field", uninitialized_field_image(environment));
    for (const auto& [name, image] : traps) {
        for (const std::uint64_t steps : {1ULL, 7ULL, 100ULL, 1'000ULL, 20'000'000ULL}) {
            auto limits0 = tier_limits(0);
            limits0.max_steps = steps;
            const auto reference = run_captured(image, limits0);
            nvm::TierCache cache(image, eager());
            auto limits1 = tier_limits(1, &cache);
            limits1.max_steps = steps;
            check_same_capture(run_captured(image, limits1), reference,
                               name + " with " + std::to_string(steps) + " steps");
            // The same from plans prepared ahead of the run.
            auto options = eager();
            options.record_statistics = false;
            for (const std::uint32_t tier : {1U, 2U}) {
                nvm::TierCache prepared(image, options);
                prepared.prove_hints(std::chrono::steady_clock::time_point::max());
                prepared.prepare_plans();
                auto limits = tier_limits(tier, &prepared);
                limits.max_steps = steps;
                check_same_capture(run_captured(image, limits), reference,
                                   name + " prepared, with " + std::to_string(steps) + " steps at tier " +
                                       std::to_string(tier));
            }
        }
    }
}

NEURA_TEST(tier, a_wrong_hint_falls_back_to_the_reference) {
    const auto image = computation(environment);
    auto hints = lift::decode_hints(image);
    check(!hints.empty(), "the program has hints");
    std::vector<lift::BlockHint> wrong;
    for (const auto& [key, form] : hints) {
        std::map<const lift::Expression*, lift::ExpressionPtr> done;
        auto changed = *form;
        for (auto& [lane, value] : changed.values) value = tampered(value, done);
        for (auto& [lane, value] : changed.order) value = tampered(value, done);
        for (auto& value : changed.schedule) value = tampered(value, done);
        changed.condition = tampered(changed.condition, done);
        // Keep only forms the swap changed: one without a binary operation
        // is still true and may lift its block.
        if (lift::encode_hints({{key.first, key.second, changed}}).data ==
            lift::encode_hints({{key.first, key.second, *form}}).data) {
            continue;
        }
        wrong.push_back({key.first, key.second, std::move(changed)});
    }
    check(!wrong.empty(), "some hints were changed");
    const auto forged = with_section(image, lift::encode_hints(std::move(wrong)).data);
    const auto statistics = compare_tiers(forged, "forged hints");
    check(statistics.hints_rejected > 0 || nvm::tier_ceiling() == 0, "the forged hints were rejected");
    check_equal(statistics.lifted_by_hint, std::uint64_t{0}, "no block lifted by a forged hint");
}

NEURA_TEST(tier, a_corrupted_section_is_ignored) {
    const auto image = computation(environment);
    const auto& bytes = hint_bytes(image);
    std::vector<std::vector<std::uint8_t>> variants;
    variants.push_back({});
    variants.emplace_back(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(bytes.size() / 2));
    auto version = bytes;
    version[0] = 2;
    variants.push_back(version);
    auto trailing = bytes;
    trailing.push_back(0);
    variants.push_back(trailing);
    auto huge = bytes;
    huge[4] = huge[5] = huge[6] = huge[7] = 0xff;
    variants.push_back(huge);
    for (std::size_t at = 8; at < bytes.size(); at += std::max<std::size_t>(1, bytes.size() / 97)) {
        auto flipped = bytes;
        flipped[at] ^= 0x5a;
        variants.push_back(std::move(flipped));
    }
    std::size_t ignored = 0;
    for (std::size_t i = 0; i < variants.size(); ++i) {
        const auto corrupted = with_section(image, variants[i]);
        ignored += lift::decode_hints(corrupted).empty() ? 1 : 0;
        compare_tiers(corrupted, "corrupted section " + std::to_string(i));
    }
    check(ignored >= 5, "malformed sections decode to no hints");
}

NEURA_TEST(tier, fleets_and_parallel_items_use_tier_1) {
    const auto image = computation(environment);
    const std::vector<std::vector<std::string>> arguments{{}, {"one"}, {"two", "three"}, {"four"}};
    std::vector<Captured> reference;
    for (const auto& member : arguments) reference.push_back(run_captured(image, tier_limits(0), std::nullopt, member));
    nvm::TierCache cache(image, eager());
    nvm::Fleet fleet(image, {tier_limits(1, &cache), nullptr, 2});
    for (const auto& member : arguments) fleet.add(image.entry, member);
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    std::size_t members = 0;
    nvm::run_fleet(fleet, nvm::bind(image, registry), [&](std::size_t member, const nvm::RunResult& result) {
        check_same_run(result, reference[member].result, "fleet member " + std::to_string(member));
        ++members;
    });
    check_equal(members, arguments.size(), "fleet members");
    check(cache.statistics().steps.lifted > 0 || nvm::tier_ceiling() == 0, "fleet members ran lifted blocks");

    // A fleet without a cache of its own shares one among its members.
    nvm::Fleet unshared(image, {tier_limits(1), nullptr, 2});
    for (const auto& member : arguments) unshared.add(image.entry, member);
    nvm::run_fleet(unshared, nvm::bind(image, registry), [&](std::size_t member, const nvm::RunResult& result) {
        check_same_run(result, reference[member].result, "unshared fleet member " + std::to_string(member));
    });

    const auto parallel = build_program({environment.source_dir / "tests" / "concurrency" / "parallel" / "map.nra"});
    const auto expected = run_captured(parallel, tier_limits(0));
    for (const std::uint32_t workers : {1U, 4U}) {
        nvm::TierCache shared(parallel, eager());
        auto limits = tier_limits(1, &shared);
        limits.parallel_workers = workers;
        check_same_capture(run_captured(parallel, limits), expected,
                           "parallel map with " + std::to_string(workers) + " workers");
        check(shared.statistics().steps.lifted > 0 || nvm::tier_ceiling() == 0, "parallel items ran lifted blocks");
    }
}

namespace {

// Declines every job. After `calls_until_done` calls it also says that it
// will decline every later job, as AutoDevice does once it is Rejected.
class DecliningDevice final : public nvm::GraphDevice {
public:
    DecliningDevice(const nvr::Image& image, std::uint64_t calls_until_done)
        : image_(image), calls_until_done_(calls_until_done) {}
    const nvr::Image& image() const override { return image_; }
    std::size_t batch_hint() const override { return std::numeric_limits<std::size_t>::max(); }
    nvm::GraphDeviceStatistics statistics() const override { return {}; }
    void evaluate(std::span<nvm::GraphJob> jobs) override {
        ++calls;
        for (auto& job : jobs) job.evaluated = false;
    }
    bool declines_every_job() const override { return calls >= calls_until_done_; }

    std::uint64_t calls = 0;

private:
    const nvr::Image& image_;
    std::uint64_t calls_until_done_;
};

} // namespace

// While a fleet offers its members' graphs to a device, the members step by
// reference. Once the device declines every job (auto mode gave up on it),
// the fleet stops offering and the members run at their tiers, with the same
// results (docs/lang/GpuExecution.md, section 10.5). The checks count device
// calls and lifted steps, not time.
NEURA_TEST(tier, a_fleet_runs_at_its_tiers_once_its_device_declines_every_job) {
    const auto image = computation(environment);
    const std::vector<std::vector<std::string>> arguments{{}, {"one"}, {"two", "three"}, {"four"}};
    std::vector<Captured> reference;
    for (const auto& member : arguments) reference.push_back(run_captured(image, tier_limits(0), std::nullopt, member));
    for (const auto window : {1U, 4'096U}) {
        for (const auto calls_until_done : {std::uint64_t{0}, std::uint64_t{3}, std::numeric_limits<std::uint64_t>::max()}) {
            const auto label = "window " + std::to_string(window) + ", device done after " +
                               (calls_until_done == std::numeric_limits<std::uint64_t>::max()
                                    ? std::string("no call")
                                    : std::to_string(calls_until_done) + " calls");
            nvm::TierCache cache(image, eager());
            DecliningDevice device(image, calls_until_done);
            nvm::Fleet fleet(image, {tier_limits(1, &cache), &device, window});
            for (const auto& member : arguments) fleet.add(image.entry, member);
            CapturingConsole console;
            nvm::HostRegistry registry;
            registry.add(console);
            std::string expected_output;
            std::size_t members = 0;
            nvm::run_fleet(fleet, nvm::bind(image, registry), [&](std::size_t member, const nvm::RunResult& result) {
                check_equal(member, members, label + " completion order");
                check_same_run(result, reference[member].result, label + " member " + std::to_string(member));
                expected_output += reference[member].output;
                ++members;
            });
            check_equal(members, arguments.size(), label + " members");
            check_equal(console.output(), expected_output, label + " console output");
            const auto lifted = cache.statistics().steps.lifted;
            if (calls_until_done == std::numeric_limits<std::uint64_t>::max()) {
                check(device.calls > 3, label + ": the fleet kept offering jobs to a device in use");
                check_equal(lifted, std::uint64_t{0}, label + ": members step by reference while a device is in use");
            } else {
                check_equal(device.calls, calls_until_done, label + ": no job is offered once the device declines all");
                check(lifted > 0 || nvm::tier_ceiling() == 0, label + ": members ran lifted blocks after the device");
            }
        }
    }
}

NEURA_TEST(tier, tier_0_lifts_nothing) {
    const auto image = computation(environment);
    nvm::TierCache cache(image, eager());
    run_captured(image, tier_limits(0, &cache));
    const auto statistics = cache.statistics();
    check_equal(statistics.attempted + statistics.steps.lifted + statistics.steps.reference, std::uint64_t{0},
                "a tier 0 run leaves the cache untouched");
}

} // namespace neura::testing
