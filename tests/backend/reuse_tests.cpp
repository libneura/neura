// ReusableRunner (src/nvm/machine.hpp): a run on the state an earlier run left
// is observably the run on a new state: the same requests with the same
// numbers and arguments, the same steps, heap and region cells, traps and
// outcome, whatever ran before. The program is tests/backend/reuse/requests.nra;
// each letter of its input is one operation.
#include "graph_test_support.hpp"

#include "nvm/providers.hpp"
#include "nvm/tier1.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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

// Answers a request's console: its input is one line.
struct Console {
    std::string line;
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
    }

    void add(nvm::HostSignature signature, std::function<HostCompletion()> answer) {
        services.push_back(std::make_unique<nvm::FunctionService>(
            std::move(signature), [this, answer = std::move(answer)](const HostRequest& request) {
                requests.push_back(request);
                requests.back().callbacks = nullptr;
                arrived(requests.size());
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
            if (request == interruption.throw_at) throw std::runtime_error("the service failed");
        };
    }

    nvr::Image image;
    nvm::TierCache tier;
    Console console;
    std::uint64_t max_heap_cells = std::uint64_t{1} << 26;
    std::uint64_t soft_heap_window = 32768;
    Interruption interruption;
    std::atomic<bool> cancelled = false;

    nvm::RunLimits limits(std::uint8_t level) {
        nvm::RunLimits limits;
        limits.max_steps = interruption.max_steps ? interruption.max_steps : 20'000'000;
        limits.max_heap_cells = max_heap_cells;
        limits.soft_heap_window = soft_heap_window;
        limits.tier = level;
        if (level) limits.tier_cache = &tier;
        limits.request_cancelled = &cancelled;
        if (interruption.deadline) limits.request_deadline = 1;
        return limits;
    }

    // `runner`: the state kept between requests, or a new one without it.
    Answered answer(const std::string& line, nvm::ReusableRunner* runner, std::uint8_t level = 2) {
        console.line = line;
        console.read = false;
        console.requests.clear();
        cancelled = false;
        const auto bindings = nvm::bind(image, console.registry);
        Answered answered;
        try {
            answered.result =
                runner ? runner->run(image, bindings, limits(level)) : nvm::run(image, bindings, {}, limits(level));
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

// What each letter does is in requests.nra.
const std::string operations = "lornaAbBucgGkpihfsSvx";

} // namespace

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

// Each operation after each other one, with the static arrays made for the
// first time by the first request, by the second, and by both.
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

// No state is kept of an image with tasks.
NEURA_TEST(reuse, requests_with_tasks_run_on_a_new_state) {
    Service service(environment, "tasks.nra");
    nvm::ReusableRunner runner;
    for (const std::string line : {"", "abc", "abcdefghij", "a"}) {
        service.check_request(line, runner, "another");
        check_equal(runner.held().handles, std::uint64_t{0}, "handles kept of a request with tasks");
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

} // namespace neura::testing
