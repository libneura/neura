#include "tier1.hpp"
#include "environment.hpp"

#ifndef NEURA_WASM_RUNTIME
#include "tier3.hpp"
#include "jit/tier3_native.hpp"
#endif

#include "lift/lift.hpp"

#include <cmath>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <limits>
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace neura::nvm {
namespace {

std::uint64_t microseconds(std::chrono::steady_clock::duration duration) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
}

// The reason a block stays on tier 0, without the details that differ from
// block to block, for the statistics.
std::string reason_class(const std::string& rejection) {
    if (rejection.rfind("hint: ", 0) == 0) return "hint: " + reason_class(rejection.substr(6));
    const auto colon = rejection.find(": ");
    if (rejection.rfind("not lowered: ", 0) == 0 || rejection.rfind("not recognized: ", 0) == 0) {
        return rejection;
    }
    return colon == std::string::npos ? rejection : rejection.substr(0, colon);
}

} // namespace

#ifndef NEURA_WASM_RUNTIME
std::uint8_t tier_ceiling() {
    static const std::uint8_t ceiling = [] {
        require_bound_environment("NEURA_TIER");
        const char* text = std::getenv("NEURA_TIER");
        if (text && std::strcmp(text, "0") == 0) return std::uint8_t{0};
        if (text && std::strcmp(text, "1") == 0) return std::uint8_t{1};
        return std::uint8_t{2};
    }();
    return ceiling;
}

namespace {

// NEURA_TIER_CHECK: 1 or 2, or 0 for any other value.
int tier_check_mode() {
    static const int mode = [] {
        require_bound_environment("NEURA_TIER_CHECK");
        const char* text = std::getenv("NEURA_TIER_CHECK");
        if (text && std::strcmp(text, "1") == 0) return 1;
        if (text && std::strcmp(text, "2") == 0) return 2;
        return 0;
    }();
    return mode;
}

} // namespace

bool tier_check_enabled() { return tier_check_mode() == 1; }

bool tier_shadow_enabled() { return tier_check_mode() == 2; }

bool tier_shadow_heap_always() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER_CHECK_HEAP");
        const char* text = std::getenv("NEURA_TIER_CHECK_HEAP");
        return text && std::strcmp(text, "1") == 0;
    }();
    return enabled;
}
#else
std::uint8_t tier_ceiling() { return 2; }
bool tier_check_enabled() { return false; }
bool tier_shadow_enabled() { return false; }
bool tier_shadow_heap_always() { return false; }
#endif

std::string describe_native_exits(const NativeExits& exits, std::size_t most) {
    std::vector<std::pair<std::pair<std::uint32_t, std::uint32_t>, NativeExit>> sorted;
    for (const auto& exit : exits) {
        if (exit.second.callers != 0) sorted.push_back(exit);
    }
    // The map's order, by function and block, decides between equals.
    std::ranges::stable_sort(sorted, std::greater<>(), [](const auto& exit) { return exit.second.callers; });
    std::string out;
    for (std::size_t i = 0; i < sorted.size() && i < most; ++i) {
        const auto& [block, exit] = sorted[i];
        out += "tier: native code ended " + std::to_string(exit.times) + " times with " + std::to_string(exit.callers) +
               " callers at function " + std::to_string(block.first) + " block " + std::to_string(block.second) + "\n";
    }
    return out;
}

std::string describe(const TierStatistics& s) {
    const auto& steps = s.steps;
    const auto total = steps.lifted + steps.wired + steps.empty + steps.declined + steps.reference + steps.region +
                       steps.kernel + steps.list_run;
    const auto percent = [&](std::uint64_t part) {
        char text[32];
        std::snprintf(text, sizeof text, "%.1f%%", total ? 100.0 * static_cast<double>(part) / total : 0.0);
        return std::string(text);
    };
    const auto milliseconds = [](std::uint64_t us) {
        char text[32];
        std::snprintf(text, sizeof text, "%.1f ms", static_cast<double>(us) / 1000.0);
        return std::string(text);
    };
    std::string out = "tier: blocks " + std::to_string(s.blocks) + ", hinted " + std::to_string(s.hinted) +
                      ", attempted " + std::to_string(s.attempted) + ", lifted " +
                      std::to_string(s.lifted_by_hint + s.lifted_by_search) + " (" + std::to_string(s.lifted_by_hint) +
                      " by hint, " + std::to_string(s.lifted_by_search) + " by search), hints rejected " +
                      std::to_string(s.hints_rejected) + "; proving " + milliseconds(s.hint_microseconds) +
                      ", searching " + milliseconds(s.search_microseconds) + "\n";
    out += "tier: steps " + std::to_string(total) + ": tier 2 " + percent(steps.region) + " (in regions " +
           std::to_string(steps.region) + "), tier 1 " + percent(steps.lifted + steps.wired + steps.empty) +
           " (lifted " + std::to_string(steps.lifted) + ", wired " + std::to_string(steps.wired) + ", empty " +
           std::to_string(steps.empty) + "), tier 0 " + percent(steps.reference + steps.declined) + " (reference " +
           std::to_string(steps.reference) + ", declined " + std::to_string(steps.declined) + ")" +
           (steps.kernel != 0 ? ", kernel calls " + std::to_string(steps.kernel) : std::string()) +
           (steps.list_run != 0 ? ", managed list runs " + std::to_string(steps.list_run) : std::string()) + "\n";
    const auto& r = s.region_counts;
    if (s.regions != 0 || !s.region_rejections.empty()) {
        out += "tier: regions " + std::to_string(s.regions) + " (" + std::to_string(s.region_blocks) +
               " blocks, " + std::to_string(s.checks_eliminated) + " checks eliminated, " +
               std::to_string(s.refreshed) + " formed again); entered " +
               std::to_string(r.entries) + ", refused " + std::to_string(r.refused) + ", left " +
               std::to_string(r.leaves) + "; deoptimized: budget " + std::to_string(r.budget) + ", exits " +
               std::to_string(r.exits) + ", checks " + std::to_string(r.checks) + ", selectors " +
               std::to_string(r.selectors) + ", references " + std::to_string(r.references) + ", state traps " +
               std::to_string(r.state_traps) + "\n";
        for (const auto& [reason, count] : s.region_rejections) {
            out += "tier: no region " + std::to_string(count) + ": " + reason + "\n";
        }
        const auto top = [&](const std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t>& counts,
                             const char* what) {
            std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> ends;
            for (const auto& [block, count] : counts) ends.emplace_back(count, block);
            std::sort(ends.begin(), ends.end(), std::greater<>());
            for (std::size_t i = 0; i < ends.size() && i < 5; ++i) {
                out += std::string("tier: ") + what + " " + std::to_string(ends[i].first) + " times at function " +
                       std::to_string(ends[i].second.first) + " block " + std::to_string(ends[i].second.second) + "\n";
            }
        };
        top(s.region_deopts, "deoptimized");
        top(s.region_leaves, "left");
    }
    if (s.programs != 0 || !s.program_rejections.empty()) {
        out += "tier: programs " + std::to_string(s.programs) + " (" + std::to_string(s.program_blocks) +
               " blocks, " + std::to_string(s.program_stubs) + " stubs, " + std::to_string(s.program_entries) +
               " entries); calls " + std::to_string(r.calls) + ", returns " + std::to_string(r.returns) +
               ", helpers " + std::to_string(r.helpers) + ", traps in place " + std::to_string(r.traps) +
               "; steps in programs " + std::to_string(r.program_steps) + "\n";
        for (const auto& [reason, count] : s.program_rejections) {
            out += "tier: no program " + std::to_string(count) + ": " + reason + "\n";
        }
    }
    if (!s.native_mode.empty()) {
        const auto& n = s.native;
        out += "tier: native programs " + std::to_string(s.native_programs) + " (" + std::to_string(s.native_bytes) +
               " bytes of code, " + std::to_string(s.native_inlined) + " calls inlined, " +
               std::to_string(s.native_class_tests) + " dispatch sites with class tests, " +
               std::to_string(s.native_failed) + " not compiled); entered " + std::to_string(n.entered) + ", left " +
               std::to_string(n.left) + ", refused " + std::to_string(n.refused) + "; deoptimized: budget " +
               std::to_string(n.budget) + ", checks " + std::to_string(n.checks) + ", guards " +
               std::to_string(n.guards) + ", selectors " + std::to_string(n.selectors) + ", references " +
               std::to_string(n.references) + ", state traps " + std::to_string(n.state_traps) + ", exits " +
               std::to_string(n.exits) + "; traps in place " + std::to_string(n.traps) + "; steps in native code " +
               std::to_string(n.steps) + "\n";
        out += "tier: native loop preflight back-offs " + std::to_string(n.loop_preflight_backoffs) + "\n";
        out += "tier: native OSR programs " + std::to_string(s.native_osr_programs) + ", entered " +
               std::to_string(n.osr_entries) + "\n";
        out += "tier: native heap: allocations fast " + std::to_string(n.fast_allocations) + ", slow " +
               std::to_string(n.slow_allocations) + "; appends fast " + std::to_string(n.fast_appends) + ", slow " +
               std::to_string(n.slow_appends) + "; region operations " + std::to_string(n.fast_regions) + "; checks removed:";
        if (s.native_heap_checks.empty()) out += " none";
        const char* separator = " ";
        for (const auto& [kind, count] : s.native_heap_checks) {
            out += separator + kind + " " + std::to_string(count);
            separator = ", ";
        }
        out += "; hoisted " + std::to_string(s.native_heap_hoisted) + "\n";
        if (!s.native_off.empty()) out += "tier: native programs on the IR interpreter: " + s.native_off + "\n";
        out += "tier: native kernel helpers " + std::to_string(n.kernel_helpers) + "\n";
        out += "tier: native calls entered by the helper " + std::to_string(n.helper_entries) + ", from callee cells " +
               std::to_string(n.cell_entries) +
               (n.native_calls ? ", with native frames " + std::to_string(n.native_calls) : std::string()) + "\n";
        if (n.host_calls != 0) out += "tier: native host requests served in place " + std::to_string(n.host_calls) + "\n";
        if (n.host_views != 0) out += "tier: native host requests served in views " + std::to_string(n.host_views) + "\n";
        if (n.clock_reads != 0) out += "tier: native clock reads without leaving " + std::to_string(n.clock_reads) + "\n";
        if (n.finished != 0) out += "tier: runs finished in native code " + std::to_string(n.finished) + "\n";
        if (n.continued != 0) out += "tier: native activations continued without the dispatcher " + std::to_string(n.continued) + "\n";
        for (const auto& [reason, count] : s.native_rejections) {
            out += "tier: no native program " + std::to_string(count) + ": " + reason + "\n";
        }
        const auto refusals = [&](const std::string& label, const auto& counts) {
            if (counts.empty()) out += "tier: " + label + "s: none\n";
            for (const auto& [reason, count] : counts) {
                out += "tier: " + label + " " + std::to_string(count) + ": " + reason + "\n";
            }
        };
        refusals("inline refusal", s.native_inline_refusals);
        refusals("loop hoist refusal", s.native_loop_refusals);
        std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> ends;
        for (const auto& [block, count] : s.native_deopts) ends.emplace_back(count, block);
        std::sort(ends.begin(), ends.end(), std::greater<>());
        // A run cut into many budgets stops at several blocks often. The list
        // is long enough to name the blocks of its few failed checks as well.
        for (std::size_t i = 0; i < ends.size() && i < 16; ++i) {
            out += "tier: native deoptimized " + std::to_string(ends[i].first) + " times at function " +
                   std::to_string(ends[i].second.first) + " block " + std::to_string(ends[i].second.second) + "\n";
        }
        out += describe_native_exits(s.native_exits, 5);
    }
    if (!s.jit_mode.empty()) {
        if (!s.jit_off.empty() && s.jit_compiled == 0 && s.jit_failures.empty()) {
            out += s.jit_mode == "off" ? std::string("tier: jit off\n")
                                       : "tier: jit " + s.jit_mode + ", not used: " + s.jit_off + "\n";
        } else {
            std::uint64_t failed = 0;
            for (const auto& [reason, count] : s.jit_failures) failed += count;
            out += "tier: jit " + s.jit_mode + ": " + std::to_string(s.jit_compiled) + " regions compiled (" +
                   std::to_string(s.jit_bytes) + " bytes of code), " + std::to_string(failed) +
                   " on the interpreter; entries native " + std::to_string(r.native) + ", interpreted " +
                   std::to_string(r.entries - r.native) + "\n";
            for (const auto& [reason, count] : s.jit_failures) {
                out += "tier: jit fallback " + std::to_string(count) + ": " + reason + "\n";
            }
        }
    }
    for (const auto& [reason, count] : s.rejections) {
        out += "tier: not lifted " + std::to_string(count) + ": " + reason + "\n";
    }
    std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> busiest;
    for (const auto& [block, count] : s.reference_blocks) busiest.emplace_back(count, block);
    std::sort(busiest.begin(), busiest.end(), std::greater<>());
    for (std::size_t i = 0; i < busiest.size() && i < 8; ++i) {
        const auto& [count, block] = busiest[i];
        const auto reason = s.block_reasons.find(block);
        out += "tier: tier 0 steps " + std::to_string(count) + " in function " + std::to_string(block.first) +
               " block " + std::to_string(block.second) + ": " +
               (reason == s.block_reasons.end() ? std::string("below the threshold") : reason->second) + "\n";
    }
    return out;
}

std::int64_t TierTimes::thread_cpu_ns() noexcept {
#if defined(CLOCK_THREAD_CPUTIME_ID) && !defined(NEURA_WASM_RUNTIME)
    timespec now{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) == 0)
        return static_cast<std::int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
#endif
    return -1;
}

void TierTimes::concurrent_gc(const ConcurrentStats& sample) noexcept {
    if (!concurrent_) concurrent_.emplace(ConcurrentStats{});
    auto& total = *concurrent_;
    total.started += sample.started;
    total.adopted += sample.adopted;
    total.reused += sample.reused;
    total.fallback += sample.fallback;
    total.submitted += sample.submitted;
    total.released += sample.released;
    total.cpu_ns += sample.cpu_ns;
    total.cached += sample.cached;
    total.submitted_pages += sample.submitted_pages;
    total.swept_pages += sample.swept_pages;
    total.reclaimed += sample.reclaimed;
    total.credited += sample.credited;
}

std::string TierTimes::describe(Clock::time_point end) const {
    auto spent = spent_;
    spent[static_cast<std::size_t>(current_)] += end - since_;
    const auto of = [&](Category category) { return spent[static_cast<std::size_t>(category)]; };
    const auto total = end - start_;
    const auto counted = of(Category::Load) + proving_ + searching_ + of(Category::Tier0) + of(Category::Tier1) +
                         of(Category::Regions) + of(Category::Collection) + of(Category::Host);
    const auto other = std::max(total - counted, Clock::duration::zero());
    const auto milliseconds = [](Clock::duration duration) {
        char text[32];
        std::snprintf(text, sizeof text, "%.1f",
                      std::chrono::duration<double, std::milli>(std::max(duration, Clock::duration::zero())).count());
        return std::string(text);
    };
    std::string report;
    if (auto_runs_[0] || auto_runs_[1])
        report += "tier: GC auto: serial " + std::to_string(auto_runs_[0]) +
                  ", concurrent " + std::to_string(auto_runs_[1]) + "\n";
    if (concurrent_) {
        const auto& c = *concurrent_;
        report += "tier: concurrent GC: started " + std::to_string(c.started) + ", adopted " +
                  std::to_string(c.adopted) + ", reused " + std::to_string(c.reused) + ", fallback " +
                  std::to_string(c.fallback) + ", submitted " + std::to_string(c.submitted) +
                  " bytes, released " + std::to_string(c.released) + " bytes, helper CPU " +
                  std::to_string(c.cpu_ns) + " ns, cached " + std::to_string(c.cached) + "\n";
        report += "tier: concurrent sweep: submitted " + std::to_string(c.submitted_pages) +
                  " pages, swept " + std::to_string(c.swept_pages) + " pages, reclaimed " +
                  std::to_string(c.reclaimed) + " handles, credited " + std::to_string(c.credited) + " cells\n";
    }
    if (collection_intervals_ != 0) {
        const auto percentile = [&](unsigned tail_divisor) {
            const auto rank = collection_intervals_ - collection_intervals_ / tail_divisor;
            std::uint64_t seen = 0;
            std::size_t bucket = 0;
            for (; bucket < collection_us_.size(); ++bucket) {
                seen += collection_us_[bucket];
                if (seen >= rank) break;
            }
            const auto upper = pause_upper_us(bucket);
            return std::to_string(std::min(upper, max_collection_us_));
        };
        report += "tier: collection pauses " + std::to_string(collection_intervals_) + ", p99 <= " +
                  percentile(100) + " us, max " + std::to_string(max_collection_us_) +
                  " us, background release " + std::to_string(retired_bytes_) + " bytes\n";
        report += "tier: collection percentiles: p50 <= " + percentile(2) + " us, p95 <= " +
                  percentile(20) + " us\n";
        if (collection_cpu_available_)
            report += "tier: collection owner CPU " + std::to_string(collection_cpu_ns_) + " ns\n";
        const auto nanoseconds = [](Clock::duration duration) {
            return std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
        };
        report += "tier: collection phases: mark " + nanoseconds(collection_mark_) + " ns, sweep " +
                  nanoseconds(collection_sweep_) + " ns\n";
    }
    if (verified_gc_epochs_ != 0)
        report += "tier: background mark verified " + std::to_string(verified_gc_epochs_) + " epochs\n";
    return report + "tier: time: total " + milliseconds(total) + " ms: load " + milliseconds(of(Category::Load)) +
           ", proving " + milliseconds(proving_) + ", searching " + milliseconds(searching_) + ", tier 0 " +
           milliseconds(of(Category::Tier0)) + ", tier 1 " + milliseconds(of(Category::Tier1)) + ", regions " +
           milliseconds(of(Category::Regions)) + ", collection " + milliseconds(of(Category::Collection)) +
           ", host " + milliseconds(of(Category::Host)) + ", other " + milliseconds(other) + "\n";
}

#ifndef NEURA_WASM_RUNTIME
bool tier_eager() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER_EAGER");
        const char* text = std::getenv("NEURA_TIER_EAGER");
        return text && std::strcmp(text, "1") == 0;
    }();
    return enabled;
}

bool tier_exits_enabled() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER_EXITS");
        const char* text = std::getenv("NEURA_TIER_EXITS");
        return text && std::strcmp(text, "1") == 0;
    }();
    return enabled;
}

bool tier_programs_enabled() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER_PROGRAMS");
        const char* text = std::getenv("NEURA_TIER_PROGRAMS");
        return text && std::strcmp(text, "1") == 0;
    }();
    return enabled;
}

TierOptions::Tier3 tier3_environment() {
    static const TierOptions::Tier3 mode = [] {
        require_bound_environment("NEURA_TIER3");
        const char* text = std::getenv("NEURA_TIER3");
        // Unset is the default, native tier 3 where native code is available
        // (tier3_environment_implicit); anything unrecognized is off.
        if (!text) return TierOptions::Tier3::Native;
        if (std::strcmp(text, "interp") == 0) return TierOptions::Tier3::Interp;
        if (std::strcmp(text, "native") == 0) return TierOptions::Tier3::Native;
        return TierOptions::Tier3::Off;
    }();
    return mode;
}

bool tier3_environment_implicit() {
    static const bool implicit = (require_bound_environment("NEURA_TIER3"), std::getenv("NEURA_TIER3") == nullptr);
    return implicit;
}

std::uint32_t tier3_after() {
    static const std::uint32_t value = [] {
        require_bound_environment("NEURA_TIER3_AFTER");
        const char* text = std::getenv("NEURA_TIER3_AFTER");
        if (!text || *text == '\0') return std::uint32_t{0};
        std::uint64_t number = 0;
        for (const char* c = text; *c != '\0'; ++c) {
            if (*c < '0' || *c > '9' || number > 1'000'000) return std::uint32_t{0};
            number = number * 10 + static_cast<std::uint64_t>(*c - '0');
        }
        return static_cast<std::uint32_t>(number);
    }();
    return value;
}
#endif

TierCache::TierCache(const nvr::Image& image, TierOptions options)
    : TierCache(image, options, lift::decode_hints(image)) {}

TierCache::TierCache(const TierCache& proofs, TierOptions options)
    : TierCache(proofs.image_, options, proofs.hints_) {
    const std::lock_guard lock(proofs.mutex_);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const auto& source = proofs.entries_[i];
        if (source.state != Entry::State::Settled || !source.lowered) continue;
        entries_[i].lowered = source.lowered;
        entries_[i].state = Entry::State::Settled;
        fast_lowered_[i].store(source.lowered.get(), std::memory_order_release);
    }
}

TierCache::TierCache(const nvr::Image& image, TierOptions options, lift::HintTable hints)
    : image_(image), types_(image), proven_transfers_(nvr::proven_transfers(image)), options_(options),
      hints_(std::move(hints)) {
    for (const auto& t : image_.types) {
        if (t.kind == nvr::TypeKind::Aggregate) {
            has_aggregates_ = true;
            break;
        }
    }
    for (std::size_t i = 0; i < image_.constants.size(); ++i) {
        if (nvr::is_reference(image_.types[image_.constants[i].type].kind)) ref_const_indices_.push_back(i);
    }
    for (std::size_t i = 0; i < image_.globals.size(); ++i) {
        if (nvr::is_reference(image_.types[image_.globals[i].type].kind)) ref_global_indices_.push_back(i);
    }
#ifdef NEURA_WASM_RUNTIME
    if (options_.tier3 != TierOptions::Tier3::Environment && options_.tier3 != TierOptions::Tier3::Off) {
        throw std::invalid_argument("the browser runtime has no tier 3");
    }
    options_.tier3 = TierOptions::Tier3::Off;
    if (options_.programs == TierOptions::Programs::Environment) options_.programs = TierOptions::Programs::On;
    programs_apart_from_tier3_ = programs();
#else
    if (options_.tier3 == TierOptions::Tier3::Environment) {
        options_.tier3 = tier3_environment();
        tier3_implicit_ = tier3_environment_implicit();
    }
    if (options_.tier3 == TierOptions::Tier3::Native) {
        if (!jit::native::supported()) {
            machine_code_off_ = "no tier 3 code generator for this platform";
        } else if (const auto available = jit::availability(jit::Mode::On); !available.enabled) {
            machine_code_off_ = available.error;
        } else {
            machine_code_ = true;
            waiting_graphs_ = std::make_shared<tier3::WaitingGraphs>(options_.waiting_graph_instructions);
        }
        // The default is native tier 3 only where there is native code: a
        // platform without it runs as it did before tier 3, and says
        // nothing about it. (A run's own --jit=off is handled by the
        // execution, which knows it: tier3_implicit().)
        if (tier3_implicit_ && !machine_code_) {
            tier3_implicit_ = false;
            machine_code_off_.clear();
            options_.tier3 = TierOptions::Tier3::Off;
        }
    }
    // Whether programs form without tier 3's help (NEURA_TIER_PROGRAMS=1 or
    // a caller's option): they still do when a default tier 3 is turned off
    // for a run.
    programs_apart_from_tier3_ = options_.programs == TierOptions::Programs::Environment
                                     ? tier_programs_enabled()
                                     : options_.programs == TierOptions::Programs::On;
    if (options_.programs == TierOptions::Programs::Environment) {
        options_.programs = tier_programs_enabled() || options_.tier3 != TierOptions::Tier3::Off
                                ? TierOptions::Programs::On
                                : TierOptions::Programs::Off;
    }
    if (tier_check_enabled()) options_.checkable = true;
    if (tier_eager() || tier3_after() != 0) {
        options_.hint_after = 1;
        options_.search_after = 1;
        options_.minimum_proof_work = std::uint64_t{1} << 32;
        options_.search_budget = std::chrono::milliseconds(60'000);
        options_.region_after = 1;
        options_.native_after = tier3_after() != 0 ? tier3_after() : 1;
    }
#endif
    first_entry_.reserve(image.functions.size());
    std::size_t total = 0;
    for (const auto& function : image.functions) {
        first_entry_.push_back(total);
        total += function.blocks.size();
    }
    entries_ = std::vector<Entry>(total);
    fast_lowered_ = std::make_unique<std::atomic<const lift::LoweredBlock*>[]>(total);
    counts_ = std::make_unique<CountPage[]>((total + CountPage::size - 1) / CountPage::size);
    region_counts_ = std::make_unique<CountPage[]>((total + CountPage::size - 1) / CountPage::size);
    regions_ = std::vector<RegionEntry>(total);
    fast_regions_ = std::make_unique<std::atomic<const tier2::Region*>[]>(total);
    programs_ = std::vector<RegionEntry>(image.functions.size());
    fast_programs_ = std::make_unique<std::atomic<const tier2::Region*>[]>(image.functions.size());
    settled_proofs_ = std::vector<std::uint64_t>(image.functions.size());
    pending_proofs_ = std::vector<std::uint32_t>(image.functions.size());
#ifndef NEURA_WASM_RUNTIME
    // A function has at most five programs over its life: the first and four
    // refreshes (TierCache::program).
    native_capacity_ = 5 * image.functions.size() + 8;
    native_arrivals_ = std::make_unique<std::atomic<std::uint64_t>[]>(native_capacity_);
    native_programs_ = std::make_unique<std::atomic<const tier3::Program*>[]>(native_capacity_ * tier3::variant_count);
    dispatch_records_ = std::make_unique<std::atomic<tier3::DispatchRecord*>[]>(native_capacity_);
    checked_starts_ = std::make_unique<std::atomic<std::uint32_t>[]>(image.functions.size());
    call_exits_ = std::make_unique<CallExits[]>(2 * image.functions.size());
    find_wide_entries();
#endif
    statistics_.blocks = total;
    statistics_.hinted = hints_.size();
}

#ifndef NEURA_WASM_RUNTIME
void TierCache::find_wide_entries() {
    const auto& functions = image_.functions;
    std::vector<std::uint32_t> entries;
    for (const auto& function : functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Spawn) {
                    entries.push_back(exit.target);
                }
            }
        }
    }
    if (entries.empty()) return;
    // Whether the task may not be done with this exit when its turn ends.
    const auto waits = [](const nvr::Exit& exit) {
        if (exit.kind == nvr::ExitKind::Host) return true;
        if (exit.kind != nvr::ExitKind::Scheduler) return false;
        switch (exit.scheduler) {
        case nvr::SchedulerOp::ScopeExit: case nvr::SchedulerOp::Join: case nvr::SchedulerOp::ChannelSend:
        case nvr::SchedulerOp::ChannelReceive: case nvr::SchedulerOp::TimerWait: case nvr::SchedulerOp::Select:
        case nvr::SchedulerOp::GuardEnter: case nvr::SchedulerOp::ParallelStart: case nvr::SchedulerOp::ParallelFinish:
        case nvr::SchedulerOp::RequestWait: return true;
        default: return false;
        }
    };
    // For each function visited, the slots that every way through it needs:
    // the least over the ways from its start to its first wait, and over those
    // to a return without one. On each way the widest call counts. A way that
    // ends in a trap does not. A function still being visited needs its own
    // slots and returns: a recursion counts it once. What a function inside a
    // recursion has can be too little then, by which entry came first. Its
    // tasks start small and a run finds out, as without this.
    constexpr auto no_way = std::numeric_limits<std::size_t>::max();
    struct Need {
        std::size_t wait = no_way, result = no_way;
        bool seen = false;
    };
    std::vector<Need> needs(functions.size());
    const auto measure = [&](std::uint32_t index) {
        const auto& blocks = functions[index].blocks;
        std::vector<std::size_t> reached(blocks.size(), no_way);
        std::vector<std::uint32_t> work{0};
        reached[0] = 0;
        std::size_t wait = no_way, result = no_way;
        while (!work.empty()) {
            const auto block = work.back();
            work.pop_back();
            const auto need = reached[block];
            for (const auto& exit : blocks[block].exits) {
                auto next = need;
                if (exit.kind == nvr::ExitKind::Trap || exit.kind == nvr::ExitKind::MessageTrap) continue;
                if (exit.kind == nvr::ExitKind::Return) {
                    result = std::min(result, need);
                    continue;
                }
                if (waits(exit)) {
                    wait = std::min(wait, need);
                    continue;
                }
                if (exit.kind == nvr::ExitKind::Call) {
                    const auto& callee = needs[exit.target];
                    if (callee.wait != no_way) wait = std::min(wait, std::max(need, callee.wait));
                    next = std::max(need, callee.result);  // No way on, if it has none.
                }
                if (next >= reached[exit.resume]) continue;
                reached[exit.resume] = next;
                work.push_back(exit.resume);
            }
        }
        // More than enough is as good as the sum, and cannot overflow.
        const auto own = functions[index].frame_types.size();
        const auto with_own = [&](std::size_t need) {
            return need == no_way ? no_way : std::min(small_stack_slots + 1, own + need);
        };
        needs[index].wait = with_own(wait);
        needs[index].result = with_own(result);
    };
    struct Visit {
        std::uint32_t function;
        std::vector<std::uint32_t> callees;
        std::size_t next = 0;
    };
    std::vector<Visit> visits;
    const auto visit = [&](std::uint32_t index) {
        needs[index] = {no_way, std::min(small_stack_slots + 1, functions[index].frame_types.size()), true};
        Visit made{index, {}};
        for (const auto& block : functions[index].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::Call) made.callees.push_back(exit.target);
            }
        }
        visits.push_back(std::move(made));
    };
    wide_entries_.resize(functions.size());
    for (const auto entry : entries) {
        if (!needs[entry].seen) visit(entry);
        while (!visits.empty()) {
            auto& top = visits.back();
            if (top.next < top.callees.size()) {
                if (const auto callee = top.callees[top.next++]; !needs[callee].seen) visit(callee);
                continue;
            }
            measure(top.function);
            visits.pop_back();
        }
        const auto need = std::min(needs[entry].wait, needs[entry].result);
        wide_entries_[entry] = need != no_way && need > small_stack_slots;
    }
}
#endif

TierCache::~TierCache() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    proof_queued_.notify_all();
    for (auto& helper : helpers_) helper.join();
#ifndef NEURA_WASM_RUNTIME
    if (tier_exits_enabled()) std::fputs(describe_native_exits(statistics_.native_exits, 20).c_str(), stderr);
#endif
}

void TierCache::await_proofs(std::uint32_t function) {
    if (options_.proof_helpers == 0) return;
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            if (pending_proofs_[function] == 0) return;
            const bool queued = std::any_of(proof_queue_.begin(), proof_queue_.end(),
                                            [&](const QueuedProof& proof) { return proof.function == function; });
            if (!queued) {
                // Every one of them is with a helper.
                proof_settled_.wait(lock);
                continue;
            }
        }
        prove_queued(function);
    }
}

void TierCache::proof_helper() {
    std::unique_lock lock(mutex_);
    for (;;) {
        // The last helper to run out of proofs leaves no buffers behind.
        if (proof_queue_.empty() && idle_helpers_ + 1 == helpers_.size()) graph_proofs_.release_buffers();
        ++idle_helpers_;
        proof_queued_.wait(lock, [&] { return stopping_ || !proof_queue_.empty(); });
        --idle_helpers_;
        if (stopping_) return;
        lock.unlock();
        prove_one_idle();
        lock.lock();
    }
}

TierCache::Entry& TierCache::entry(std::uint32_t function, std::uint32_t block) {
    return entries_[first_entry_[function] + block];
}

const TierCache::Entry& TierCache::entry(std::uint32_t function, std::uint32_t block) const {
    return entries_[first_entry_[function] + block];
}

bool TierCache::hinted(std::uint32_t function, std::uint32_t block) const {
    return hints_.contains({function, block});
}

std::uint64_t TierCache::threshold(std::uint32_t function, std::uint32_t block) const {
    const std::lock_guard lock(mutex_);
    const std::uint64_t base = hints_.contains({function, block}) ? options_.hint_after : options_.search_after;
    return std::max(base, entry(function, block).next_attempt);
}

TierCache::Resolution TierCache::lookup(std::uint32_t function, std::uint32_t block) const {
    const auto* fast = fast_lowered_[first_entry_[function] + block].load(std::memory_order_acquire);
    if (fast != nullptr) {
        const auto* settled_null = reinterpret_cast<const lift::LoweredBlock*>(std::uintptr_t{1});
        return {fast == settled_null ? nullptr : fast, true};
    }
    const std::lock_guard lock(mutex_);
    const auto& found = entry(function, block);
    if (found.state != Entry::State::Settled) return {nullptr, false};
    return {found.lowered.get(), true};
}

TierCache::Resolution TierCache::resolve(std::uint32_t function, std::uint32_t block, std::uint64_t runs) {
    if (const auto* fast = fast_lowered_[first_entry_[function] + block].load(std::memory_order_acquire); fast != nullptr) {
        const auto* settled_null = reinterpret_cast<const lift::LoweredBlock*>(std::uintptr_t{1});
        return {fast == settled_null ? nullptr : fast, true};
    }
    if (!options_.defer_proofs && options_.proof_helpers == 0) return resolve_now(function, block, runs);
    const std::lock_guard lock(mutex_);
    auto& found = entry(function, block);
    if (found.state == Entry::State::Settled) return {found.lowered.get(), true};
    if (runs < found.next_attempt) return {nullptr, false, found.next_attempt};
    if (!found.queued && found.state != Entry::State::Lifting) {
        proof_queue_.push_back({function, block, runs});
        found.queued = true;
        ++pending_proofs_[function];
#ifndef NEURA_WASM_RUNTIME
        if (options_.proof_helpers != 0) {
            // A helper that waits takes it; one more is started while the
            // queue holds more than the waiting ones can take.
            if (proof_queue_.size() > idle_helpers_ && helpers_.size() < options_.proof_helpers) {
                helpers_.emplace_back([this] { proof_helper(); });
            } else {
                proof_queued_.notify_one();
            }
        }
#endif
    }
    // The next visit can see the result published by the idle callback.
    return {nullptr, false, runs};
}

bool TierCache::proofs_pending() const {
    const std::lock_guard lock(mutex_);
    return !proof_queue_.empty();
}

std::optional<std::chrono::steady_clock::duration> TierCache::prove_one_idle() { return prove_queued(nvr::absent); }

std::optional<std::chrono::steady_clock::duration> TierCache::prove_queued(std::uint32_t function) {
    QueuedProof proof;
    {
        const std::lock_guard lock(mutex_);
        const auto at = function == nvr::absent
                            ? proof_queue_.begin()
                            : std::find_if(proof_queue_.begin(), proof_queue_.end(),
                                           [&](const QueuedProof& queued) { return queued.function == function; });
        if (at == proof_queue_.end()) return std::nullopt;
        proof = *at;
        proof_queue_.erase(at);
        entry(proof.function, proof.block).queued = false;
        last_idle_proof_ = {proof.function, proof.block};
    }
    const auto runs = count_of(first_entry_[proof.function] + proof.block).load(std::memory_order_relaxed);
    const auto start = std::chrono::steady_clock::now();
    const auto settled = resolve_now(proof.function, proof.block, std::max(runs, proof.runs)).settled;
    const auto elapsed = std::chrono::steady_clock::now() - start;
    {
        const std::lock_guard lock(mutex_);
        if (settled) ++settled_proofs_[proof.function];
        --pending_proofs_[proof.function];
    }
    proof_settled_.notify_all();
    return elapsed;
}

std::size_t TierCache::prove_hints(std::chrono::steady_clock::time_point deadline) {
    // The table is ordered by function and block and does not change.
    std::size_t settled = 0;
    for (const auto& [at, form] : hints_) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        const auto [function, block] = at;
        if (function >= image_.functions.size() || block >= image_.functions[function].blocks.size()) continue;
        if (resolve_now(function, block, options_.hint_after).settled) ++settled;
    }
    // The caller hands the cache on by forking, or runs what is now proven.
    graph_proofs_.release_buffers();
    return settled;
}

TierCache::Resolution TierCache::resolve_now(std::uint32_t function, std::uint32_t block, std::uint64_t runs) {
    const auto& decoded = image_.functions.at(function).blocks.at(block);
    const auto& graph = image_.graphs.at(decoded.graph);
    const auto budget = std::chrono::steady_clock::duration(options_.search_budget);
    Key key;
    // What this attempt tries: a form whose structure is proven and whose
    // overflow analysis ran out of work before (`retry`), else the hint
    // unless it failed, else a search once the block has run search_after
    // times, while the image's search budget lasts.
    std::shared_ptr<const lift::LiftedForm> retry;
    const lift::LiftedForm* hint = nullptr;
    bool search = false;
    std::chrono::steady_clock::time_point deadline;
    std::uint64_t edges = 0;
    for (const auto& node : graph.nodes) edges += node.edges.size();
    {
        std::unique_lock lock(mutex_);
        auto& found = entry(function, block);
        if (found.state == Entry::State::Settled) return {found.lowered.get(), true};
        // Another thread is lifting the block; ask again later.
        if (found.state == Entry::State::Lifting) return {nullptr, false, std::max<std::uint64_t>(runs * 2, 2)};
        if (runs < found.next_attempt) return {nullptr, false, found.next_attempt};
        key = {decoded.graph, lift::lift_key(image_, decoded)};
        for (;;) {
            if (const auto it = accepted_.find(key); it != accepted_.end()) {
                found.lowered = it->second;
                found.state = Entry::State::Settled;
                fast_lowered_[first_entry_[function] + block].store(found.lowered.get(), std::memory_order_release);
                statistics_.block_reasons.erase({function, block});
                proof_settled_.notify_all();
                return {found.lowered.get(), true};
            }
            // Another thread is lifting a block with this graph and key: its
            // result is this block's too. A helper waits for it, with the
            // block marked as being lifted; a thread that runs the image
            // asks again later.
            if (!lifting_.contains(key)) break;
            if (options_.proof_helpers == 0) return {nullptr, false, std::max<std::uint64_t>(runs * 2, 2)};
            found.state = Entry::State::Lifting;
            proof_settled_.wait(lock);
            found.state = Entry::State::Unknown;
        }
        retry = found.retry;
        if (retry) {
            hint = retry.get();
        } else if (const auto it = hints_.find({function, block}); it != hints_.end() && !found.hint_failed) {
            hint = it->second.get();
        }
        const auto searched = searched_.find(key);
        const bool searchable = !retry && searched == searched_.end() && search_spent_ < budget;
        search = searchable && runs >= options_.search_after;
        if (!hint && !search) {
            if (searchable) return {nullptr, false, options_.search_after};
            found.state = Entry::State::Settled;
            fast_lowered_[first_entry_[function] + block].store(
                reinterpret_cast<const lift::LoweredBlock*>(std::uintptr_t{1}), std::memory_order_release);
            const auto reason = searched != searched_.end() ? "as its graph and key: " + searched->second
                                                            : std::string("search budget spent");
            ++statistics_.rejections[reason];
            if (!found.hint_failed) statistics_.block_reasons[{function, block}] = reason;
            return {nullptr, true};
        }
        if (!retry && !found.attempted) {
            found.attempted = true;
            ++statistics_.attempted;
        }
        found.state = Entry::State::Lifting;
        lifting_.insert(key);
        // A search's time, unlike the proof's work, is wall time: whether a
        // search finishes can differ between runs. That changes only which
        // blocks run lifted, never what a run does.
        // An unhinted graph's search starts over after a timeout. Once a
        // block is hot, allow one useful attempt before backing off. Keep
        // the per-image and per-attempt caps (including browser slices).
        auto allowed = std::chrono::nanoseconds(runs * edges * options_.search_picoseconds / 1000);
        if (search && !hint && options_.search_picoseconds && runs >= 2000) {
            allowed = std::max(allowed, std::chrono::nanoseconds{12'000'000});
        }
        auto limit = std::min(budget - search_spent_,
                              std::chrono::duration_cast<std::chrono::steady_clock::duration>(allowed));
        if (options_.attempt_search.count() > 0) {
            limit = std::min(limit, std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                        options_.attempt_search));
        }
        deadline = std::chrono::steady_clock::now() + limit;
    }

    // The overflow analysis may use a fixed minimum of work, and beyond it
    // work in proportion to the steps the block has run times its edges
    // (TierOptions): a graph that needs more is proven only once the
    // block has run often enough for the lifted form to repay the proof, and
    // a run that ends sooner never pays for it. The proof found does not
    // depend on the work allowed, only whether one is found.
    auto work = std::max<std::uint64_t>(options_.minimum_proof_work,
                                        runs * edges / std::max<std::uint64_t>(options_.steps_per_work, 1));
    // An attempt bounded below its allowance cannot be given more later.
    const bool bounded = options_.attempt_work != 0 && work >= options_.attempt_work;
    if (bounded) work = options_.attempt_work;

    // Prove the hint or the retried form, or search. Both run outside the
    // lock; other threads meanwhile run the block on tier 0.
    lift::LiftResult result;
    std::chrono::steady_clock::duration time{};
    std::string hint_rejection;
    const auto start = std::chrono::steady_clock::now();
#ifdef NEURA_WASM_RUNTIME
    if (hint && !retry && options_.defer_proofs) {
        result = graph_proofs_.idle_hint(image_, function, block, *hint, work);
    } else
#endif
    if (hint) {
        result = lift::lift_and_prove(image_, function, block, hint, std::chrono::steady_clock::time_point::max(),
                                      &graph_proofs_, work);
    } else {
        result = lift::lift_and_prove(image_, function, block, nullptr, deadline, &graph_proofs_, work);
        // A search abandoned for time decides nothing either: it is tried
        // again later while the image's search budget lasts.
        if (!result.block && result.rejection.find("out of time") != std::string::npos) result.exhausted = true;
    }
    time = std::chrono::steady_clock::now() - start;

    // Whoever waits for this attempt looks again once the lock is free.
    struct Settled {
        std::condition_variable& waiting;
        ~Settled() { waiting.notify_all(); }
    } settled{proof_settled_};
    const std::lock_guard lock(mutex_);
    lifting_.erase(key);
    (hint ? hint_spent_ : search_spent_) += time;
    const auto spent = [&](Resolution resolution) {
        (hint ? resolution.proving : resolution.searching) = time;
        return resolution;
    };
    auto& found = entry(function, block);
#ifdef NEURA_WASM_RUNTIME
    if (graph_proofs_.idle_pending()) {
        // Keep just one continuation, even when more work arrived while
        // this block was being interpreted between idle turns.
        found.state = Entry::State::Unknown;
        found.queued = true;
        proof_queue_.push_front({function, block, runs});
        ++pending_proofs_[function];
        return spent({nullptr, false, runs});
    }
#endif
    // A bounded attempt that ran out of work is resumed by the next one
    // where it stopped (GraphProofs keeps the partial analysis), so it is
    // tried again at the block's next visit while each attempt settles more
    // of the graph. One that settled nothing more is final.
    bool resume = false;
    if (bounded && result.exhausted && result.rejection == lift::exhausted_work) {
        if (result.progress > found.bounded_progress) {
            found.bounded_progress = result.progress;
            resume = true;
        } else {
            result.exhausted = false;
            result.rejection = "the proof needs more work than one bounded attempt allows";
        }
    }
    const bool by_hint = retry ? found.from_hint : hint != nullptr;
    if (result.block) {
        found.state = Entry::State::Settled;
        found.retry.reset();
        found.lowered = result.block;
        fast_lowered_[first_entry_[function] + block].store(found.lowered.get(), std::memory_order_release);
        accepted_.emplace(key, result.block);
        statistics_.block_reasons.erase({function, block});
        ++(by_hint ? statistics_.lifted_by_hint : statistics_.lifted_by_search);
        return spent({found.lowered.get(), true});
    }
    if (result.exhausted) {
        // Not decided: try again once the block has run eight times as
        // often, with the form whose structure is proven, if any.
        found.state = Entry::State::Unknown;
        found.retry = result.form;
        if (!retry) found.from_hint = hint != nullptr;
        ++statistics_.deferred;
        statistics_.block_reasons[{function, block}] =
            "deferred after " + std::to_string(runs) + " runs: the proof or search needs more work";
        // The analysis's work grows about in proportion to the nodes it
        // settles, so the share it reached says how much more the rest
        // needs: the next attempt waits until the block's allowance has
        // grown that much (at least eightfold), so a run too short to repay
        // the proof does not pay for attempts that cannot finish.
        const auto share = std::max(result.progress, 1.0 / 256);
        const auto factor = std::clamp<std::uint64_t>(static_cast<std::uint64_t>(std::ceil(2.0 / share)), 8, 512);
        found.next_attempt = resume ? runs + 1 : std::max<std::uint64_t>(runs * factor, 256);
        return spent({nullptr, false, found.next_attempt});
    }
    // A failure is final for its source: a failed hint is not tried again
    // (the block may still be searched for), and a failed search is not
    // repeated for any block with its graph and key.
    found.retry.reset();
    const auto reason = (by_hint ? "hint: " : "") + result.rejection;
    ++statistics_.rejections[reason_class(reason)];
    statistics_.block_reasons[{function, block}] = reason;
    if (by_hint) {
        found.hint_failed = true;
        ++statistics_.hints_rejected;
        // Only a wrong form leaves a search something to find: a graph's
        // overflow verdict, or an operation without a lowering, holds for
        // any form the search could find.
        const bool wrong_form = result.rejection == "structural proof failed" ||
                                result.rejection.rfind("not lowered: ill-typed form", 0) == 0;
        const bool searchable = wrong_form && searched_.find(key) == searched_.end() && search_spent_ < budget;
        if (searchable) {
            found.state = Entry::State::Unknown;
            found.next_attempt = std::max<std::uint64_t>(runs + 1, options_.search_after);
            return spent({nullptr, false, found.next_attempt});
        }
    } else {
        searched_.emplace(key, reason_class(result.rejection));
    }
    found.state = Entry::State::Settled;
    fast_lowered_[first_entry_[function] + block].store(
        reinterpret_cast<const lift::LoweredBlock*>(std::uintptr_t{1}), std::memory_order_release);
    return spent({nullptr, true});
}

void TierCache::add_reference_steps(std::uint32_t function, std::uint32_t block, std::uint64_t steps) {
    if (!options_.record_statistics) return;
    const std::lock_guard lock(mutex_);
    statistics_.reference_blocks[{function, block}] += steps;
}

void TierCache::add_steps(const TierSteps& steps) {
    if (!options_.record_statistics) return;
    const std::lock_guard lock(mutex_);
    statistics_.steps.lifted += steps.lifted;
    statistics_.steps.wired += steps.wired;
    statistics_.steps.empty += steps.empty;
    statistics_.steps.declined += steps.declined;
    statistics_.steps.reference += steps.reference;
    statistics_.steps.region += steps.region;
    statistics_.steps.kernel += steps.kernel;
    statistics_.steps.list_run += steps.list_run;
}

CompileActivity TierCache::compile_activity() const {
    const std::lock_guard lock(mutex_);
    return {statistics_.attempted, statistics_.jit_compiled, statistics_.native_programs,
            statistics_.native_failed, native_lazy_entries_, statistics_.native_osr_programs,
            statistics_.native_bytes};
}

TierStatistics TierCache::statistics() const {
    const std::lock_guard lock(mutex_);
    auto copy = statistics_;
    copy.hint_microseconds = microseconds(hint_spent_);
    copy.search_microseconds = microseconds(search_spent_);
    return copy;
}

} // namespace neura::nvm
