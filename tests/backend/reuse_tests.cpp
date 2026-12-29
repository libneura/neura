// ReusableRunner (src/nvm/machine.hpp): a run on the state an earlier run left
// is observably the run on a new state: the same requests with the same
// numbers and arguments, the same steps, heap and region cells, traps and
// outcome, whatever ran before. The programs are requests.nra and tasks.nra in
// tests/backend/reuse; each letter of their input is one operation.
#include "graph_test_support.hpp"
#include "jit/tier3_native.hpp"

#include "nvm/providers.hpp"
#include "nvm/tier1.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif
// A sanitizer keeps freed blocks for a while, so the resident memory grows.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NEURA_REUSE_TESTS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define NEURA_REUSE_TESTS_SANITIZED 1
#endif
#endif
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#include <malloc.h>
#endif

namespace neura::testing {
namespace {

using nvm::HostCompletion;
using nvm::HostRequest;
using nvm::HostValue;
using Kind = nvr::TypeKind;

struct Answered {
    nvm::RunResult result;
    std::vector<HostRequest> requests;
    std::string exception;
};

// Moves only when a run would otherwise wait.
struct RequestClock final : nvm::TaskClock {
    std::int64_t now() override { return time; }
    void wait_until(std::int64_t deadline) override { time = std::max(time, deadline); }
    bool virtual_time() const override { return true; }
    std::int64_t time = 0;
};

// Answers a request's console: its input is one line. Also its clock and its
// exit, for the program with tasks.
struct Console {
    std::string line;
    RequestClock clock;
    bool read = false;
    std::vector<HostRequest> requests;
    std::function<void(std::size_t)> arrived; // Given the number of requests so far.
    nvm::HostRegistry registry;
    std::vector<std::unique_ptr<nvm::FunctionService>> services;

    Console() {
        const nvm::HostType error{Kind::Unsigned, 32};
        const nvm::HostType bytes(Kind::List, std::vector<nvm::HostType>{{Kind::Unsigned, 8}});
        add({"neura.console.read", 2, {{Kind::Signed, 32}}, bytes, error}, [this] {
            HostValue answer;
            if (!std::exchange(read, true)) answer.bytes = line + "\n";
            return HostCompletion::ok(std::move(answer));
        });
        add({"neura.console.write_line", 1, {{Kind::Text}}, {Kind::Void}, error}, [] { return HostCompletion::ok(); });
        add({"neura.clock.monotonic", 1, {}, {Kind::Signed, 64}, error},
            [this] { return HostCompletion::ok({static_cast<std::uint64_t>(clock.time), {}, {}}); });
        // Overlaps: each request waits for its own time.
        services.push_back(std::make_unique<nvm::FunctionService>(
            nvm::HostSignature{"neura.clock.sleep", 2, {{Kind::Signed, 64}}, {Kind::Void}, error},
            [this](const HostRequest& request) {
                note(request);
                return HostCompletion::ok();
            },
            [this](const HostRequest& request) -> std::variant<HostCompletion, nvm::PendingOperation> {
                note(request);
                nvm::PendingOperation operation;
                operation.deadline = clock.time + static_cast<std::int64_t>(request.arguments.at(0).bits);
                operation.attempt = [](bool cancelled) -> std::optional<HostCompletion> {
                    if (cancelled) return HostCompletion::failed({nvm::host_error::cancelled, {}, {}});
                    return std::nullopt;
                };
                operation.expire = [] { return HostCompletion::ok(); };
                return operation;
            },
            true));
        registry.add(*services.back());
        add({"neura.process.exit", 1, {{Kind::Signed, 32}}, {Kind::Void}, error},
            [this] { return HostCompletion::terminate(static_cast<std::int32_t>(requests.back().arguments.at(0).bits)); });
    }

    void note(const HostRequest& request) {
        requests.push_back(request);
        requests.back().callbacks = nullptr;
        arrived(requests.size());
    }

    void add(nvm::HostSignature signature, std::function<HostCompletion()> answer) {
        services.push_back(std::make_unique<nvm::FunctionService>(
            std::move(signature), [this, answer = std::move(answer)](const HostRequest& request) {
                note(request);
                return answer();
            }));
        registry.add(*services.back());
    }
};

nvm::TierOptions eager() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    options.native_after = 1;
    return options;
}

// How a request is cut short. Zero: it is not.
struct Interruption {
    std::uint64_t max_steps = 0;
    std::size_t cancel_at = 0; // the host request during which the client cancels
    std::size_t throw_at = 0;  // the host request whose service throws
    bool deadline = false;     // the deadline has passed when it starts
};

struct Service {
    explicit Service(const Environment& environment, const std::string& program = "requests.nra")
        : image(build_program({backend_dir(environment) / "reuse" / program})), tier(image, eager()) {
        console.arrived = [this](std::size_t request) {
            if (request == interruption.cancel_at) cancelled = true;
            if (dump) dump->requested = true;
            if (request == interruption.throw_at) throw std::runtime_error("the service failed");
        };
    }

    nvr::Image image;
    nvm::TierCache tier;
    Console console;
    std::uint64_t max_heap_cells = std::uint64_t{1} << 26;
    std::uint64_t soft_heap_window = 32768;
    std::uint64_t max_tasks = nvm::RunLimits{}.max_tasks;
    std::uint64_t task_quantum = nvm::RunLimits{}.task_quantum;
    Interruption interruption;
    std::atomic<bool> cancelled = false;
    nvm::TaskDumpRequest* dump = nullptr; // Asked for a dump at each host request.

    nvm::RunLimits limits(std::uint8_t level) {
        nvm::RunLimits limits;
        limits.max_steps = interruption.max_steps ? interruption.max_steps : 20'000'000;
        limits.max_heap_cells = max_heap_cells;
        limits.soft_heap_window = soft_heap_window;
        limits.max_tasks = max_tasks;
        limits.task_quantum = task_quantum;
        limits.tier = level;
        if (level) limits.tier_cache = &tier;
        limits.request_cancelled = &cancelled;
        limits.task_dump = dump;
        if (interruption.deadline) limits.request_deadline = 1;
        return limits;
    }

    // `runner`: the state kept between requests, or a new one without it.
    Answered answer(const std::string& line, nvm::ReusableRunner* runner, std::uint8_t level = 2) {
        console.line = line;
        console.read = false;
        console.requests.clear();
        console.clock.time = 1'000'000;
        cancelled = false;
        const auto bindings = nvm::bind(image, console.registry);
        Answered answered;
        try {
            answered.result =
                runner ? runner->run(image, bindings, limits(level), &console.clock)
                       : nvm::run(image, bindings, {}, limits(level), &console.clock);
        } catch (const std::runtime_error& error) {
            answered.exception = error.what();
        }
        answered.requests = console.requests;
        return answered;
    }

    // Compares the request on `runner` with one on a new state at tier 0.
    // Returns whether the runner may keep its state: the run completed.
    bool check_request(const std::string& line, nvm::ReusableRunner& runner, const std::string& after,
                       std::uint8_t level = 2) {
        const auto label = "request " + line + " after " + after;
        const auto expected = answer(line, nullptr, 0);
        const auto actual = answer(line, &runner, level);
        check_equal(actual.exception, expected.exception, label + " exception");
        check_same_run(actual.result, expected.result, label);
        check_equal(actual.result.peak_tasks, expected.result.peak_tasks, label + " peak tasks");
        check_equal(actual.result.peak_queued_messages, expected.result.peak_queued_messages, label + " peak queued messages");
        check_equal(actual.result.peak_pending_requests, expected.result.peak_pending_requests, label + " peak pending requests");
        check_equal(actual.result.text_allocations, expected.result.text_allocations, label + " text allocations");
        check_equal(actual.result.text_bytes_copied, expected.result.text_bytes_copied, label + " text bytes");
        check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
        for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i)
            check_same_request(actual.requests[i], expected.requests[i], label + " request " + std::to_string(i));
        const bool completed = expected.exception.empty() && expected.result.completed;
        if (!completed) check_equal(runner.held().handles, std::uint64_t{0}, label + ": handles kept of a run cut short");
        check_equal(runner.check_held(), std::string(), label + ": the heap is consistent");
        return completed;
    }

    // The least heap limit under which the request completes on a new state.
    std::uint64_t least_heap_limit(const std::string& line) {
        std::uint64_t low = 1, high = 1 << 14; // Traps at `low`, completes at `high`.
        const auto before = max_heap_cells;
        const auto completes = [&](std::uint64_t cells) {
            max_heap_cells = cells;
            return answer(line, nullptr, 0).result.completed;
        };
        check(completes(high) && !completes(low), "the range holds the least heap limit of " + line);
        while (high - low > 1) {
            const auto middle = low + (high - low) / 2;
            (completes(middle) ? high : low) = middle;
        }
        max_heap_cells = before;
        return high;
    }

    // The least heap limit under which the request keeps its state: the
    // collection window is an eighth of the limit (RunLimits::soft_heap_window),
    // and a request that collects keeps nothing.
    std::uint64_t least_keeping_limit(const std::string& line) {
        const auto before = std::exchange(max_heap_cells, std::uint64_t{1} << 26);
        const auto peak = answer(line, nullptr, 0).result.peak_heap_cells;
        max_heap_cells = before;
        return 8 * peak;
    }
};

// The bytes the process has allocated; zero where the allocator does not say.
std::size_t allocated_bytes() {
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    const auto info = ::mallinfo2();
    return info.uordblks + info.hblkhd;
#else
    return 0;
#endif
}

// The process's resident memory, which also has what the heap maps itself;
// zero where it is not read.
std::size_t resident_bytes() {
#if defined(__linux__) && !defined(NEURA_REUSE_TESTS_SANITIZED)
    std::size_t total = 0, resident = 0;
    std::ifstream("/proc/self/statm") >> total >> resident;
    return resident * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
#else
    return 0;
#endif
}

// Whether native code has the whole heap checked again and again, as
// NEURA_TIER3_VERIFY=1 asks for and a build with assertions does unasked.
bool checks_whole_heap() {
    const char* text = std::getenv("NEURA_TIER3_VERIFY");
    if (text && (std::string(text) == "1" || std::string(text) == "code")) return std::string(text) == "1";
#ifndef NDEBUG
    return true;
#else
    return false;
#endif
}

// What each letter does is in requests.nra.
const std::string operations = "lornaAbBucgGkpihfsSvx";

} // namespace

NEURA_TEST(reuse, the_last_step_of_a_reused_run_returns_this_requests_status) {
    Service service(environment);
    nvm::ReusableRunner runner;
    for (const std::string line : {"", "kkk", "k", ""}) {
        const auto expected = service.answer(line, nullptr, 0).result;
        check(expected.completed && expected.steps > 1, "the reference request returns");
        check_equal(expected.status, static_cast<std::int32_t>(line.size()), "one count per letter");
        const auto steps = expected.steps;
        for (const auto limit : {steps + 1, steps, steps - 1, steps}) {
            service.interruption.max_steps = limit;
            check_equal(service.check_request(line, runner, "the previous limit"), limit >= steps,
                        "the return uses exactly one step");
        }
        service.interruption = {};
    }
}

// Requests that need large buffers, a second chunk of a class, a second page
// of handles or long texts, before and after ones that need none of them, and
// cut short: each runs as on a new state.
NEURA_TEST(reuse, storage_of_a_request_is_gone_for_the_next) {
    Service service(environment, "storage.nra");
    const std::string letters = "qweycCpmKtTvx";
    for (const std::uint8_t level : {0, 1, 2}) {
        // Every pair on the tier that allocates in native code.
        for (const char first : level == 2 ? letters : std::string()) {
            for (const char second : letters) {
                nvm::ReusableRunner runner;
                service.check_request("q", runner, "none", level);
                service.check_request(std::string{first}, runner, "q", level);
                service.check_request(std::string{second, 'v'}, runner, std::string{first}, level);
                service.check_request("qev", runner, std::string{first, ',', second}, level);
            }
        }
        std::mt19937 random(level + 26);
        nvm::ReusableRunner runner;
        std::string before = "none";
        for (int request = 0; request < 150; ++request) {
            std::string line;
            for (auto length = 1 + random() % 4; length > 0; --length) line += letters[random() % letters.size()];
            service.interruption = {};
            switch (random() % 12) {
            case 0: service.interruption.max_steps = 100 + random() % 5000; break;
            case 1: service.interruption.cancel_at = 1 + random() % 4; break;
            case 2: service.interruption.throw_at = 1 + random() % 4; break;
            case 3: service.interruption.deadline = random() % 4 == 0; break;
            default: break;
            }
            service.check_request(line, runner, before, level);
            before = line;
        }
        service.interruption = {};
    }
}

// The arrays of static initializers join the static region while a request
// runs. The next request makes its own: one that is left from before would
// take whatever the next request has at its handle for a static array.
NEURA_TEST(reuse, static_arrays_end_with_their_request) {
    Service service(environment);
    for (const std::uint8_t level : {0, 2}) {
        for (const std::string first : {"l", "r", "ln", "gl", "kr"}) {
            for (const std::string second : {"r", "l", "n", "k", "g", "pr", "krl"}) {
                nvm::ReusableRunner runner;
                service.check_request(first, runner, "none", level);
                service.check_request(second, runner, first, level);
                service.check_request("lro", runner, first + ", " + second, level);
            }
        }
    }
}

// A kept state ends with none of its runs, so the cache gets what the run
// before counted when the next one starts.
NEURA_TEST(reuse, a_kept_state_hands_its_native_exits_to_the_cache) {
    if (nvm::tier_ceiling() < 2 || !jit::native::supported() || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "reuse" / "deep.nra"});
    nvm::TierOptions options;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    options.native_after = 1;
    nvm::TierCache cache(image, options);
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    const auto bindings = nvm::bind(image, registry);
    nvm::RunLimits limits;
    limits.tier = 2;
    limits.tier_cache = &cache;
    nvm::ReusableRunner runner;
    const auto callers = [&] {
        std::uint64_t most = 0;
        for (const auto& [block, exit] : cache.statistics().native_exits) most = std::max(most, exit.callers);
        return most;
    };
    for (int i = 0; i < 10; ++i) check(runner.run(image, bindings, limits).completed, "the run completes");
    check(runner.held().handles != 0, "the state is kept");
    const auto before = callers();
    for (int i = 0; i < 10; ++i) runner.run(image, bindings, limits);
    // Each run ends native code once under main and the chain of 201 calls.
    check_equal(callers() - before, std::uint64_t{10 * 202}, "the callers of ten runs");
}

// Each operation after each other one, with the static arrays made for the
// first time by the first request, by the second, and by both.
// An early second build waits for the steps of ended runs. A kept state has
// them counted when it starts over.
NEURA_TEST(reuse, a_kept_state_counts_its_steps_for_the_early_second_builds) {
    if (nvm::tier_shadow_enabled()) return;
    Service service(environment);
    nvm::ReusableRunner runner;
    constexpr auto steps_for_one = nvm::TierCache::steps_per_rebuilt_operation;
    std::uint64_t ended = 0, last = 0;
    // Few enough steps that no build has drawn on them.
    while (ended < 3 * steps_for_one) {
        ended += last;
        last = service.answer("lo", &runner).result.steps;
        check(last != 0 && runner.held().handles != 0, "the state is kept");
    }
    check(service.tier.pays_for_early_rebuild(1), "the steps of the requests before the last are counted");
    check(!service.tier.pays_for_early_rebuild((ended + last) / steps_for_one + 1), "and none twice");
}

NEURA_TEST(reuse, every_pair_of_requests_runs_as_on_a_new_state) {
    Service service(environment);
    for (const char first : operations) {
        for (const char second : operations) {
            for (const auto& [before, after] : {std::pair{std::string{first}, std::string{second}},
                                                std::pair{std::string{'l', first}, std::string{second, 'r'}},
                                                std::pair{std::string{first, 'o'}, std::string{'n', second}}}) {
                nvm::ReusableRunner runner;
                service.check_request(before, runner, "none");
                service.check_request(after, runner, before);
            }
        }
    }
}

// The request after one that trapped, reached its step or heap limit or its
// deadline, was cancelled, or lost its service.
NEURA_TEST(reuse, a_request_cut_short_leaves_nothing) {
    Service service(environment);
    std::vector<Interruption> cuts{{.cancel_at = 1}, {.cancel_at = 2}, {.throw_at = 1}, {.throw_at = 3}, {.deadline = true}};
    for (const std::uint64_t steps : {1, 60, 250, 600, 1000, 2000}) cuts.push_back({.max_steps = steps});
    // Under a limit that the last of the requests cut short exceeds, and
    // under one that none reaches.
    for (const std::uint64_t cells : {service.least_keeping_limit("lo"), std::uint64_t{1} << 26}) {
        service.max_heap_cells = cells;
        for (const auto& cut : cuts) {
            for (const std::string first : {"lrgk", "gkrn", "lox", "lkG"}) {
                for (const std::string second : {"r", "nk", "lp"}) {
                    nvm::ReusableRunner runner;
                    service.interruption = {};
                    service.check_request("lo", runner, "none");
                    check(runner.held().handles != 0, "the state is kept before a request that is cut short");
                    service.interruption = cut;
                    service.check_request(first, runner, "lo");
                    service.interruption = {};
                    service.check_request(second, runner, first + " cut short");
                    service.check_request("rl", runner, second);
                }
            }
        }
    }
}

// The least heap limit a request completes under is the same after another
// one: at each limit around it both states trap, or neither.
NEURA_TEST(reuse, the_least_heap_limit_is_the_same) {
    Service service(environment);
    // The second request drops a long chain and makes another at its limit: an
    // object of the first chain that something still named would count. It
    // needs enough for the first request to keep its state under that limit.
    for (const std::string first : {"l", "lo", "lk"}) {
        for (const std::string second : {"GG", "GGG", "GGkG", "GGr"}) {
            const auto least = service.least_heap_limit(second);
            check(least - 4 >= service.least_keeping_limit(first), "the limits of " + second + " let " + first + " keep its state");
            for (auto cells = least - 4; cells < least + 12; ++cells) {
                service.max_heap_cells = cells;
                nvm::ReusableRunner runner;
                service.check_request(first, runner, "none");
                check(runner.held().handles != 0, "the state is kept of " + first + " under " + std::to_string(cells) + " cells");
                service.check_request(second, runner, first + " under " + std::to_string(cells) + " cells");
            }
        }
    }
}

// Any sequence of requests on one runner: with the default limits, with some
// cut short, with a window that some requests fill and so collect, and with a
// heap limit that some reach.
NEURA_TEST(reuse, requests_after_any_others_run_as_the_first) {
    Service service(environment);
    struct Setting {
        const char* name;
        std::uint64_t cells, window;
        bool interrupted;
    };
    for (const auto& setting : {Setting{"default", std::uint64_t{1} << 26, 32768, false},
                                Setting{"interrupted", std::uint64_t{1} << 26, 32768, true},
                                Setting{"small window", std::uint64_t{1} << 26, 600, false},
                                Setting{"heap limit", 5000, 32768, true}}) {
        service.max_heap_cells = setting.cells;
        service.soft_heap_window = setting.window;
        std::mt19937 random(20261222);
        nvm::ReusableRunner runner;
        std::string before = "none";
        std::size_t kept = 0;
        for (int request = 0; request < 500; ++request) {
            std::string line;
            for (auto length = 1 + random() % 4; length > 0; --length) line += operations[random() % operations.size()];
            service.interruption = {};
            if (setting.interrupted) {
                switch (random() % 8) {
                case 0: service.interruption.max_steps = 100 + random() % 2000; break;
                case 1: service.interruption.cancel_at = 1 + random() % 4; break;
                case 2: service.interruption.throw_at = 1 + random() % 4; break;
                case 3: service.interruption.deadline = random() % 4 == 0; break;
                default: break;
                }
            }
            service.check_request(line, runner, std::string(setting.name) + " " + before);
            kept += runner.held().handles != 0;
            before = line;
        }
        check(kept > 10, std::string("requests whose state was kept: ") + setting.name);
    }
}

// A request whose regions ended keeps its state: the numbers of the regions,
// and the handles their release took back, start again with the next one.
NEURA_TEST(reuse, a_request_with_regions_keeps_its_state) {
    Service service(environment);
    for (const std::uint8_t level : {0, 2}) {
        for (const std::string first : {"b", "a", "u", "B", "lb", "rab", "nBu"}) {
            for (const std::string second : {"b", "a", "ur", "n", "gku", "lSv"}) {
                nvm::ReusableRunner runner;
                service.check_request(first, runner, "none", level);
                check(runner.held().handles != 0, "the state is kept after request " + first);
                service.check_request(second, runner, first, level);
                service.check_request(first, runner, first + ", " + second, level);
                check(runner.held().handles != 0, "the state is kept after a third request, " + first);
            }
        }
    }
}

// Neither the count of regions nor the released handles of a request reach the
// next: a dead handle is told from a released one by them (ReleasedStorage).
NEURA_TEST(reuse, the_regions_of_a_request_are_its_own) {
    Service service(environment);
    for (const std::string line : {"b", "a", "u", "lbg"}) {
        nvm::ReusableRunner fresh;
        service.check_request(line, fresh, "none");
        const auto alone = fresh.held();
        check(alone.regions != 0 && alone.released != 0, "request " + line + " enters regions");
        nvm::ReusableRunner runner;
        for (const std::string before : {"B", "nab"}) {
            service.check_request(before, runner, "another");
            service.check_request(line, runner, before);
            check_equal(runner.held().regions, alone.regions, "regions of request " + line + " after " + before);
            check_equal(runner.held().released, alone.released, "released handles of request " + line + " after " + before);
        }
        service.check_request("k", runner, line);
        check(runner.held().handles != 0, "the state is kept after a request without regions");
        check_equal(runner.held().regions, std::uint64_t{0}, "regions of a request without any");
        check_equal(runner.held().released, std::uint64_t{0}, "released handles of a request without regions");
    }
}

// What a request with large regions grew goes with it: 12,000 rounds of small
// regions take more handles than a window has cells, and one wide array takes
// more cells.
NEURA_TEST(reuse, large_regions_do_not_stay_with_the_runner) {
    Service service(environment);
    for (const std::uint8_t level : {0, 2}) {
        for (const std::string large : {"M", "m"}) {
            nvm::ReusableRunner runner;
            service.check_request("B", runner, "none", level);
            check(runner.held().handles != 0, "500 rounds stay within the window");
            service.check_request(large, runner, "B", level);
            check_equal(runner.held().handles, std::uint64_t{0}, "handles kept after request " + large);
            service.check_request("buvp", runner, large, level);
            check(runner.held().handles != 0, "the state is kept again after request " + large);
        }
    }
}

// What each letter does is in tasks.nra. Those of `ending` end the run in the
// middle of a scope or a trap, or collect, and leave no state.
const std::string task_operations = "jcugtaoinskpmKGxXfd";
const std::string ending = "GxXfd";

// Each operation with tasks after each other one, on every tier.
NEURA_TEST(reuse, every_pair_of_requests_with_tasks_runs_as_on_a_new_state) {
    Service service(environment, "tasks.nra");
    for (const std::uint8_t level : {0, 1, 2}) {
        for (const char first : task_operations) {
            for (const char second : task_operations) {
                nvm::ReusableRunner runner;
                service.check_request(std::string{first}, runner, "none", level);
                check_equal(runner.held().handles != 0, ending.find(first) == std::string::npos,
                            std::string("the state is kept after request ") + first);
                service.check_request(std::string{second, 'p'}, runner, std::string{first}, level);
                service.check_request("jkp", runner, std::string{first, ',', second}, level);
            }
        }
    }
}

// Tasks, their channels, guards and timers, at the ends that a limit, a
// deadline, a client that leaves or a failing service gives the run.
NEURA_TEST(reuse, a_request_with_tasks_cut_short_leaves_nothing) {
    Service service(environment, "tasks.nra");
    std::vector<Interruption> cuts{{.cancel_at = 1}, {.cancel_at = 2}, {.throw_at = 1}, {.throw_at = 3}, {.deadline = true}};
    for (const std::uint64_t steps : {1, 60, 250, 600, 1000, 2000, 5000}) cuts.push_back({.max_steps = steps});
    for (const auto& cut : cuts) {
        for (const std::string first : {"jcg", "uta", "onk", "cio"}) {
            for (const std::string second : {"cj", "gap", "to"}) {
                nvm::ReusableRunner runner;
                service.interruption = {};
                service.check_request("aukc", runner, "none");
                check(runner.held().handles != 0, "the state is kept before a request that is cut short");
                service.interruption = cut;
                service.check_request(first, runner, "aukc");
                service.interruption = {};
                service.check_request(second, runner, first + " cut short");
                service.check_request("kp", runner, second);
            }
        }
    }
}

// The frames and records of tasks are heap cells: at each limit around the
// least one that a request needs, both states trap, or neither.
NEURA_TEST(reuse, the_least_heap_limit_of_a_request_with_tasks_is_the_same) {
    Service service(environment, "tasks.nra");
    // Each second request needs a larger limit than the first one does to
    // keep its state: many tasks that hold their own objects.
    for (const std::string first : {"i", "a", "u"}) {
        for (const std::string second : {"nnnj", "gcj"}) {
            const auto least = service.least_heap_limit(second);
            for (auto cells = least - 4; cells < least + 12; ++cells) {
                service.max_heap_cells = cells;
                const auto label = " under " + std::to_string(cells) + " cells";
                nvm::ReusableRunner runner;
                service.check_request(first, runner, "none" + label);
                service.check_request(second, runner, first + label);
                service.check_request(first, runner, second + label);
            }
        }
    }
}

NEURA_TEST(reuse, requests_with_tasks_after_any_others_run_as_the_first) {
    Service service(environment, "tasks.nra");
    for (const bool interrupted : {false, true}) {
        std::mt19937 random(20261224);
        nvm::ReusableRunner runner;
        std::string before = "none";
        std::size_t kept = 0;
        for (int request = 0; request < 400; ++request) {
            std::string line;
            for (auto length = 1 + random() % 4; length > 0; --length) {
                line += task_operations[random() % (task_operations.size() - (request % 4 ? ending.size() : 0))];
            }
            service.interruption = {};
            if (interrupted) {
                switch (random() % 8) {
                case 0: service.interruption.max_steps = 100 + random() % 4000; break;
                case 1: service.interruption.cancel_at = 1 + random() % 4; break;
                case 2: service.interruption.throw_at = 1 + random() % 4; break;
                default: break;
                }
            }
            service.check_request(line, runner, before);
            kept += runner.held().handles != 0;
            before = line;
        }
        check(kept > 100, "requests with tasks whose state was kept");
    }
}

// The most host requests at once are those of the request itself, not of an
// earlier one on the same state.
NEURA_TEST(reuse, pending_requests_are_counted_for_each_request) {
    Service service(environment, "tasks.nra");
    for (const std::uint8_t level : {0, 1, 2}) {
        nvm::ReusableRunner runner;
        check_equal(service.answer("s", &runner, level).result.peak_pending_requests, std::uint64_t{3}, "three at once");
        check(runner.held().handles != 0, "the state is kept");
        check_equal(service.answer("j", &runner, level).result.peak_pending_requests, std::uint64_t{0}, "none after three");
    }
}

// Where each task stands when a dump is written depends on every turn before
// it, and so on what the scheduler counts. An earlier request, with tasks or
// without, moves none of it.
NEURA_TEST(reuse, the_turns_of_tasks_are_counted_for_each_request) {
    Service service(environment, "tasks.nra");
    std::string written;
    nvm::TaskDumpRequest dump;
    dump.on_trap = true;
    dump.write = [&](const std::string& text) { written += text + "--\n"; };
    service.dump = &dump;
    std::size_t several = 0;
    for (const std::uint8_t level : {0, 2}) {
        for (const std::uint64_t quantum : {256, 7, 3}) {
            service.task_quantum = quantum;
            for (const std::string second : {"pjp", "gp", "cs", "pf"}) {
                dump.requested = false;
                written.clear();
                service.answer(second, nullptr, level);
                const auto expected = std::exchange(written, {});
                several += expected.find("task 2") != std::string::npos;
                for (const std::string first : {"p", "k", "kpk", "kkkkkpp", "j", "ta", "gc"}) {
                    nvm::ReusableRunner runner;
                    service.answer(first, &runner, level);
                    check(runner.held().handles != 0, "the state is kept after request " + first);
                    dump.requested = false;
                    written.clear();
                    service.answer(second, &runner, level);
                    check_equal(written, expected, "the dumps of request " + second + " after " + first + " at quantum " +
                                                       std::to_string(quantum) + ", tier " + std::to_string(level));
                }
            }
        }
    }
    check(several >= 6, "dumps show several tasks: " + std::to_string(several));
}

// The scheduler of a kept state is a new one again, member by member, after
// every operation, whether it stays in place or is made anew, and also after
// a request that was cut short before.
NEURA_TEST(reuse, a_scheduler_that_starts_over_equals_a_new_one) {
    Service service(environment, "tasks.nra");
    std::set<std::string> changed;
    const auto check_new = [&](nvm::ReusableRunner& runner, const std::string& after) {
        const auto [before, left] = runner.check_start_over();
        check_equal(left, std::string(), "what request " + after + " leaves in the scheduler");
        std::istringstream names(before);
        for (std::string name; names >> name;) changed.insert(name);
    };
    std::vector<std::string> requests{"p", "k", "kpkp"};
    for (const char operation : task_operations) {
        if (ending.find(operation) == std::string::npos) requests.push_back({operation});
    }
    for (const std::uint8_t level : {0, 2}) {
        for (const std::uint64_t quantum : {256, 3}) {
            service.task_quantum = quantum;
            for (const auto& request : requests) {
                nvm::ReusableRunner runner;
                service.check_request(request, runner, "none", level);
                check(runner.held().handles != 0, "the state is kept after request " + request);
                check_new(runner, request);
                service.check_request("kp", runner, request, level);
                check_new(runner, "kp after " + request);
            }
        }
    }
    service.task_quantum = nvm::RunLimits{}.task_quantum;
    // Trapped, out of steps, cancelled, past its deadline, a failing service.
    const std::vector<std::pair<std::string, Interruption>> cuts{
        {"kf", {}},    {"kd", {}},    {"kpkp", {.max_steps = 200}}, {"kjp", {.max_steps = 600}}, {"kpkp", {.cancel_at = 2}},
        {"kjp", {.cancel_at = 2}}, {"kp", {.deadline = true}},      {"kj", {.deadline = true}},  {"kpkp", {.throw_at = 2}}};
    for (const std::string first : {"kp", "j"}) {
        for (const auto& [request, cut] : cuts) {
            nvm::ReusableRunner runner;
            service.check_request(first, runner, "none");
            service.interruption = cut;
            check(!service.check_request(request, runner, first), "request " + request + " is cut short");
            service.interruption = {};
            for (const std::string clean : {"kp", "p", "j", "kp"}) {
                service.check_request(clean, runner, request + " cut short");
                check(runner.held().handles != 0, "the state is kept after request " + clean);
                check_new(runner, clean + " after " + request + " cut short");
            }
        }
    }
    // The requests did change what is compared.
    for (const std::string name : {"next_id", "peak_live", "polls", "ticks", "next_scope", "next_channel", "next_timer",
                                   "next_guard", "peak_queued", "peak_requests", "root.result", "root.state",
                                   "root.join_slot", "root.selects", "root.armed_timers"}) {
        check(changed.contains(name), "a request changes " + name);
    }
}

// The settings of the tasks belong to a kept state: another one is made for a
// request under other limits.
NEURA_TEST(reuse, a_request_with_tasks_runs_under_its_own_limits) {
    Service service(environment, "tasks.nra");
    nvm::ReusableRunner runner;
    for (const std::uint64_t tasks : {1000, 3, 1000, 2, 1000}) {
        service.max_tasks = tasks;
        for (const std::string line : {"j", "n", "c", "j"}) {
            service.check_request(line, runner, "another under " + std::to_string(tasks) + " tasks");
        }
    }
    service.max_tasks = nvm::RunLimits{}.max_tasks;
    for (const std::uint64_t quantum : {256, 1, 7, 256}) {
        service.task_quantum = quantum;
        for (const std::string line : {"j", "cg", "n"}) {
            service.check_request(line, runner, "another at quantum " + std::to_string(quantum));
        }
    }
}

// What a runner keeps does not grow with the number of requests it served.
NEURA_TEST(reuse, ten_thousand_requests_hold_what_one_does) {
    Service service(environment);
    nvm::ReusableRunner runner;
    const auto first = service.answer("lo", &runner).result;
    const auto held = runner.held();
    check(held.handles != 0, "the state is kept after a request with static arrays");
    for (int i = 0; i < 10'000; ++i) {
        const auto result = service.answer("lo", &runner).result;
        if (i % 1000 != 999) continue;
        check_same_run(result, first, "request " + std::to_string(i + 2));
        check_equal(runner.held().handles, held.handles, "handles after request " + std::to_string(i + 2));
        check_equal(runner.held().static_handles, held.static_handles, "static region after request " + std::to_string(i + 2));
    }
}

// A request that needs a second chunk of a class ends the rewinding of the
// pool (Heap::save_pool_for_reuse), which would forget that chunk each time.
NEURA_TEST(reuse, requests_that_need_a_second_chunk_hold_what_the_first_ones_do) {
    for (const std::string program : {"storage.nra", "tasks.nra"}) {
        Service service(environment, program);
        nvm::ReusableRunner runner;
        const auto serve = [&](int count) {
            for (int i = 0; i < count; ++i) {
                check(service.answer("K", &runner).result.completed, program + ": the request completes");
                check(runner.held().handles != 0, program + ": the state is kept");
            }
        };
        // The first ones also make the code and the plans, which stay.
        serve(2000);
        const auto bytes = resident_bytes();
        serve(1000);
        const auto now = resident_bytes();
        check(now <= bytes + 8 * 1024 * 1024, program + ": a thousand more requests hold " + std::to_string(now) +
                                                    " bytes, the first ones " + std::to_string(bytes));
    }
}

// The same with tasks: their stacks, channels, guards and timers go with each
// request, and what a request grew that collected goes with its state.
NEURA_TEST(reuse, ten_thousand_requests_with_tasks_hold_what_the_first_ones_do) {
    Service service(environment, "tasks.nra");
    nvm::ReusableRunner runner;
    std::string kept;
    // With the heap checked, the request of the many lists takes several times
    // as long as all others of a round, and only `large` serves it.
    const bool lists_in_rounds = !checks_whole_heap();
    for (const char operation : task_operations)
        if ((operation != 'm' || lists_in_rounds) && ending.find(operation) == std::string::npos) kept += operation;
    const auto round = [&] {
        for (const char operation : kept) {
            const auto answered = service.answer(std::string{operation}, &runner);
            check(answered.result.completed, std::string("request ") + operation + " completes");
        }
        // The last one is the same in each round, so what it left is too.
        service.answer("j", &runner);
    };
    // Now and then the many lists and a request that collects.
    const auto large = [&] {
        check(service.answer("m", &runner).result.completed, "request m completes");
        service.answer("G", &runner);
    };
    // The first rounds make the code and the plans, which stay. An early second
    // build waits for the steps that pay for it: here they are there at once.
    service.tier.note_run_steps(std::uint64_t{1} << 40);
    for (int i = 0; i < 100; ++i) {
        if (i % 50 == 49) large();
        round();
    }
    const auto held = runner.held();
    const auto bytes = allocated_bytes();
    check(held.handles != 0, "the state is kept after requests with tasks");
    for (int i = 0; i < 850; ++i) {
        if (i % 50 == 49) {
            large();
            check_equal(runner.held().handles, std::uint64_t{0}, "handles kept of a request that collected");
        }
        round();
    }
    check_equal(runner.held().handles, held.handles, "handles after ten thousand requests with tasks");
    check_equal(runner.held().static_handles, held.static_handles, "static region after ten thousand requests with tasks");
    const auto now = allocated_bytes();
    check(now <= bytes + 64 * 1024, "ten thousand requests with tasks hold " + std::to_string(now) + " bytes, the first ones " +
                                         std::to_string(bytes));
}

} // namespace neura::testing
