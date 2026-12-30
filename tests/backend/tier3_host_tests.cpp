// Host requests served from inside native code (HostService::in_place;
// docs/runtime/NVM.md, "Host requests in native code"): a run whose services
// allow it is observably the run whose requests leave native code, and the
// run at tier 0: the same requests with the same numbers and arguments, the
// same steps, heap cells and outcome, wherever a limit is reached, an answer
// is refused, the run is cancelled, or a service throws. Part of the `tier3`
// suite (backend-tier3).
#include "jit/tier3_native.hpp"
#include "graph_test_support.hpp"

#include "backend/converter.hpp"
#include "cli/source_loader.hpp"
#include "nvm/app_services.hpp"
#include "nvm/providers.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_frame_liveness.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/names.hpp"

#include <atomic>
#include <cfenv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <thread>
#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

using nvm::HostCompletion;
using nvm::HostRequest;
using nvm::HostValue;
using Kind = nvr::TypeKind;

nvm::TierOptions eager(nvm::TierOptions::Tier3 tier3) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = tier3;
    options.native_after = 1;
    return options;
}

HostValue word(std::uint64_t bits) { return {bits, {}, {}}; }
HostValue text(std::string bytes) { return {0, std::move(bytes), {}}; }

// Answers in views (HostService::answer_views) for a service that gives a
// HostCompletion. The views refer to that completion, which is overwritten
// and freed when the next call begins, as the buffer of a connection is.
struct ViewedAnswer {
    std::unique_ptr<HostCompletion> held;
    // An answer without views: the call is declined, and answer() gives it.
    std::optional<HostCompletion> declined;

    ~ViewedAnswer() { reuse(); }
    static void scribble(HostValue& value) {
        std::ranges::fill(value.bytes, '#');
        for (auto& element : value.elements) scribble(element);
    }
    void reuse() {
        if (held) scribble(held->value);
        held.reset();
    }

    bool give(HostCompletion completion, bool tuple, nvm::HostViewAnswer& answer) {
        check(answer.count == 0 && answer.texts.empty() && answer.bytes.empty() && answer.success && !answer.tuple &&
                  !answer.utf8 && answer.parts[0].bytes.empty() && answer.parts[8].bytes.empty(),
              "nothing is left in the views");
        const bool fields = completion.success && tuple && !completion.value.elements.empty();
        if (completion.exit_status || completion.value.elements.size() > answer.parts.size()) {
            declined = std::move(completion);
            return false;
        }
        held = std::make_unique<HostCompletion>(std::move(completion));
        const auto view = [&](const HostValue& value, nvm::HostView& part) {
            part.bits = value.bits;
            part.bytes = value.bytes;
            for (const auto& element : value.elements) answer.texts.push_back(element.bytes);
            part.texts = answer.texts;
        };
        answer.success = held->success;
        answer.tuple = fields;
        answer.count = fields ? held->value.elements.size() : held->value == HostValue{} ? 0 : 1;
        for (std::size_t i = 0; i < answer.count; ++i) view(fields ? held->value.elements[i] : held->value, answer.parts[i]);
        return true;
    }
};

// The services of fixtures/native-host. What each answers depends only on how many
// requests came before it in the run.
struct TestHost {
    // Called before each request is answered, with its number in the run; an
    // answer it gives replaces the service's.
    std::function<std::optional<HostCompletion>(std::uint64_t, const HostRequest&)> before;
    bool overlapping;
    std::vector<HostRequest> requests;
    nvm::HostRegistry registry;
    std::vector<std::unique_ptr<nvm::FunctionService>> services;
    std::vector<nvm::FunctionService::Viewer> viewers;
    // Unset when some requests do not come here, so that a request in views
    // could not tell its number: these services then keep to copies, whose
    // numbers show that the requests in views before them were counted.
    bool complete = true;
    // Of the requests in views, some are declined at once. answer() then gets
    // them as they are, with the number the run gave them.
    bool declining = false;
    ViewedAnswer viewed; // The last one, whichever service gave it.
    std::map<std::string, std::uint32_t, std::less<>> imports; // of the image that runs

    // With `overlaps`, services that a run with tasks starts without waiting;
    // they answer at once all the same.
    explicit TestHost(bool overlaps = false) : overlapping(overlaps) {
        const nvm::HostType error{Kind::Unsigned, 32};
        const nvm::HostType byte_list(Kind::List, std::vector<nvm::HostType>{{Kind::Unsigned, 8}});
        const nvm::HostType texts(Kind::List, std::vector<nvm::HostType>{{Kind::Text}});
        const nvm::HostType found(Kind::Object, std::vector<nvm::HostType>{{Kind::Bool}, {Kind::Text}});
        add({"test.native.lookup", 1, {{Kind::Text}}, found, error}, [](std::uint64_t at, const HostRequest& request) {
            if (at % 7 == 3) return HostCompletion::failed(word(at));
            HostValue answer;
            answer.elements = {word(at % 2), text(at % 2 ? request.arguments.at(0).bytes + "!" : "")};
            return HostCompletion::ok(std::move(answer));
        });
        add({"test.native.read", 1, {{Kind::Signed, 32}}, byte_list, error}, [](std::uint64_t at, const HostRequest&) {
            if (at % 11 == 9) return HostCompletion::failed(word(at));
            return HostCompletion::ok(text(std::string(at % 5 == 4 ? 0 : 3 + at % 6, static_cast<char>('a' + at % 26))));
        });
        add({"test.native.count", 1, {{Kind::Signed, 64}, texts}, {Kind::Signed, 64}, error},
            [](std::uint64_t at, const HostRequest& request) {
                if (at % 4 == 1) return HostCompletion::failed(word(at));
                return HostCompletion::ok(word(request.arguments.at(1).elements.size() * 1000 - request.arguments.at(0).bits));
            });
        add({"test.native.write", 1, {{Kind::Text}, {Kind::Bool}}, {Kind::Void}, error},
            [](std::uint64_t at, const HostRequest&) {
                return at % 5 == 2 ? HostCompletion::failed(word(at)) : HostCompletion::ok();
            });
        add({"test.native.join", 1, {texts, {Kind::Text}, byte_list, {Kind::Text}}, {Kind::Signed, 64}, error},
            [](std::uint64_t at, const HostRequest& request) {
                return HostCompletion::ok(word(at + request.arguments.at(1).bytes.size()));
            });
        add({"neura.process.exit", 1, {{Kind::Signed, 32}}, {Kind::Void}, error},
            [](std::uint64_t, const HostRequest& request) {
                return HostCompletion::terminate(static_cast<std::int32_t>(request.arguments.at(0).bits));
            });
    }

    void add(nvm::HostSignature signature, std::function<HostCompletion(std::uint64_t, const HostRequest&)> answer) {
        const nvm::FunctionService::Handler handler = [this, answer = std::move(answer)](const HostRequest& request) {
            viewed.reuse();
            if (viewed.declined) return *std::exchange(viewed.declined, std::nullopt);
            const std::uint64_t at = requests.size();
            requests.push_back(request);
            requests.back().callbacks = nullptr;
            if (before) {
                if (auto replaced = before(at, request)) return *replaced;
            }
            return answer(at, request);
        };
        viewers.push_back([this, handler, name = signature.name, tuple = signature.success.kind == Kind::Object](
                              std::span<const nvm::HostView> arguments, nvm::HostViewAnswer& answer) {
            if (declining && requests.size() % 3 == 1) return false;
            HostRequest request;
            request.sequence = requests.size(); // Every request of a run comes here.
            request.import = imports.at(name);
            for (const auto& argument : arguments) {
                HostValue value{argument.bits, std::string(argument.bytes), {}};
                for (const auto element : argument.texts) value.elements.push_back(text(std::string(element)));
                request.arguments.push_back(std::move(value));
            }
            return viewed.give(handler(request), tuple, answer);
        });
        services.push_back(overlapping
            ? std::make_unique<nvm::FunctionService>(std::move(signature), handler, handler, false)
            : std::make_unique<nvm::FunctionService>(std::move(signature), handler));
        registry.add(*services.back());
    }

    void in_place(bool allowed, bool views = false) {
        for (std::size_t i = 0; i < services.size(); ++i) {
            services[i]->set_in_place(allowed);
            services[i]->set_views(views && complete ? viewers[i] : nvm::FunctionService::Viewer{});
        }
    }
};

struct Ended {
    nvm::RunResult result;
    std::string error;  // what the run threw
    std::vector<HostRequest> requests;
    int rounding = FE_TONEAREST;
};

void check_same(const Ended& actual, const Ended& expected, const std::string& label) {
    check_equal(actual.error, expected.error, label + " exception");
    if (expected.error.empty()) check_same_run(actual.result, expected.result, label);
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
    for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i) {
        check_same_request(actual.requests[i], expected.requests[i], label + " request " + std::to_string(i));
    }
}

using Adjust = std::function<void(nvm::RunLimits&)>;
using Runner = std::function<nvm::RunResult(const nvr::Image&, const nvm::Bindings&, std::span<const std::string>,
                                            const nvm::RunLimits&)>;

struct Bench {
    explicit Bench(nvr::Image source, bool overlapping = false)
        : image(std::move(source)), native(image, eager(nvm::TierOptions::Tier3::Native)),
          interpreted(image, eager(nvm::TierOptions::Tier3::Interp)), host(overlapping) {}

    nvr::Image image;
    nvm::TierCache native;
    nvm::TierCache interpreted;
    TestHost host;
    std::size_t rounds = 8;
    bool views = false;  // Requests in place are in views.
    std::vector<std::string> arguments;  // in place of the rounds, when there are any
    // Reset before each run.
    std::function<void()> prepare;

    Ended run(std::uint8_t tier, nvm::TierCache* cache, bool in_place, const Adjust& adjust = {}, const Runner& runner = {}) {
        nvm::RunLimits limits;
        limits.max_steps = 20'000'000;
        limits.tier = tier;
        limits.tier_cache = cache;
        limits.soft_heap_window = 256;
        if (adjust) adjust(limits);
        host.requests.clear();
        host.in_place(in_place, views);
        host.imports.clear();
        for (std::uint32_t i = 0; i < image.imports.size(); ++i) host.imports[image.imports[i].name] = i;
        if (prepare) prepare();
        const auto bindings = nvm::bind(image, host.registry);
        const auto given = arguments.empty() ? std::vector<std::string>(rounds, "x") : arguments;
        Ended ended;
        try {
            ended.result = runner ? runner(image, bindings, given, limits) : nvm::run(image, bindings, given, limits);
        } catch (const std::exception& error) {
            ended.error = error.what();
        }
        ended.rounding = std::fegetround();
        std::fesetround(FE_TONEAREST);
        ended.requests = host.requests;
        return ended;
    }

    // Tier 0 against native code and the IR interpreter, each with its
    // requests leaving, in place, and in place in views, all or some of them.
    // Returns the run at tier 0.
    Ended compare(const std::string& label, const Adjust& adjust = {}) {
        const auto reference = run(0, nullptr, false, adjust);
        check_same(run(0, nullptr, true, adjust), reference, label + ", tier 0 in place");
        for (const std::string how : {" leaving", " in place", " in views", " partly in views"}) {
            host.declining = how == " partly in views";
            views = host.declining || how == " in views";
            check_same(run(2, &native, how != " leaving", adjust), reference, label + ", native" + how);
            check_same(run(2, &interpreted, how != " leaving", adjust), reference, label + ", interpreted" + how);
        }
        views = host.declining = false;
        return reference;
    }

    // Requests served in place so far.
    std::uint64_t served() const { return native.statistics().native.host_calls; }
    std::uint64_t viewed() const { return native.statistics().native.host_views; }
    std::uint64_t exits() const { return native.statistics().native.exits; }

    void warm() {
        for (int i = 0; i < 6; ++i) {
            run(2, &native, false);
            run(2, &interpreted, false);
        }
    }
};

// The program of tests/backend/fixtures/native-host. Its services are declared in
// a library module, which only a trusted library tree may hold: a copy of the
// standard library with one more module.
nvr::Image native_host(const Environment& environment, bool optimize = true, const char* source = "main.nra",
                       bool source_map = true) {
    const auto fixtures = backend_dir(environment) / "fixtures" / "native-host";
    const auto library = fs::temp_directory_path() / ("neura-native-host-" + std::to_string(::getpid()));
    fs::remove_all(library);
    fs::create_directories(library);
    fs::copy(library_root() / "std", library / "std", fs::copy_options::recursive);
    fs::copy(fixtures / "probe", library / "std" / "probe", fs::copy_options::recursive);
    const auto main = fs::canonical(fixtures / source);
    auto program = lower_sources({main}, {main.parent_path()}, library);
    fs::remove_all(library);
    backend::BuildOptions options;
    options.optimize = optimize;
    options.source_map = source_map;
    return nvr::load(nvr::encode(backend::build(std::move(program), options).image));
}

// Whether requests are served in place at all: by machine code, unless the
// environment makes every request leave.
bool native_runs() {
    const auto* host_calls = std::getenv("NEURA_TIER3_HOST_CALLS");
    if (host_calls && std::string_view(host_calls) == "0") return false;
    return nvm::tier_ceiling() >= 2 && jit::native::supported() && !nvm::tier_check_enabled() &&
           !nvm::tier_shadow_enabled();
}

} // namespace

NEURA_TEST(tier3, host_requests_served_in_place_are_the_requests_that_leave) {
    for (const bool optimize : {true, false}) {
        Bench bench(native_host(environment, optimize));
        bench.warm();
        const auto before = bench.served();
        check_equal(before, std::uint64_t{0}, "nothing is served in place without in_place()");
        const auto exits = bench.exits();
        const auto left = bench.run(2, &bench.native, false);
        const auto leaving = bench.exits() - exits;
        const auto stayed = bench.run(2, &bench.native, true);
        check_same(stayed, left, "in place against leaving");
        check(left.requests.size() > 20, "the program makes requests");
        if (native_runs()) {
            check(bench.served() * 10 >= left.requests.size() * 7,
                  "most requests are served in place: " + std::to_string(bench.served()) + " of " +
                      std::to_string(left.requests.size()));
            check(bench.exits() - exits - leaving < leaving, "fewer deoptimizations at exits");
        }
        for (const std::size_t rounds : {0, 1, 2, 5, 13, 40}) {
            bench.rounds = rounds;
            bench.compare(std::to_string(rounds) + " rounds");
        }
    }
}

// Small objects share an allowance of handles at four cells each
// (tier3::Context::object_limit). An answer adds many cells for one handle
// while no native code runs, so the allowance ends there: objects made after
// it with what was left would come before a collection that is due.
NEURA_TEST(tier3, small_objects_after_a_request_take_nothing_allowed_before_it) {
    Bench bench(native_host(environment, true, "objects.nra"));
    for (const std::size_t bytes : {0, 40, 150}) {
        bench.host.before = [bytes](std::uint64_t, const HostRequest&) {
            return std::optional(HostCompletion::ok(text(std::string(bytes, 'x'))));
        };
        bench.warm();
        bench.rounds = 60;
        for (const std::uint64_t window : {256, 300, 777, 4096}) {
            const auto ended = bench.compare(std::to_string(bytes) + " bytes, window " + std::to_string(window),
                                             [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
            check_equal(ended.requests.size(), bench.rounds, "a request each round");
        }
    }
    if (native_runs()) check(bench.native.statistics().native.steps > 0, "native code ran");
}

// Native code counts the steps of a hash itself. After a request it goes on
// with what the step limit leaves, those steps taken off: a limit in the loop
// that follows is met at its step.
NEURA_TEST(tier3, a_step_limit_after_a_request_counts_the_kernel_steps_before_it) {
    Bench bench(native_host(environment, true, "kernels.nra"));
    bench.rounds = 4;
    bench.warm();
    const auto served = bench.served();
    const auto whole = bench.run(0, nullptr, false);
    check_equal(whole.requests.size(), bench.rounds, "a request each round");
    for (auto steps = whole.result.steps * 3 / 4; steps <= whole.result.steps + 2; ++steps) {
        bench.compare(std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    if (native_runs()) check(bench.served() > served, "requests are served in place");
}

// Requests of tasks are served in place too, and change nothing the scheduler
// decides: the same turns, counts and outcomes at every quantum.
NEURA_TEST(tier3, host_requests_of_tasks_are_served_in_place) {
    Bench bench(native_host(environment, true, "tasks.nra"));
    bench.warm();
    check_equal(bench.served(), std::uint64_t{0}, "nothing is served in place without in_place()");
    // The runner a server keeps, which takes no arguments.
    nvm::ReusableRunner runner;
    const Runner kept = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                            const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    for (const std::uint64_t quantum : {1, 2, 3, 7, 40, 1'024}) {
        const auto limited = [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; };
        const auto label = "quantum " + std::to_string(quantum);
        const auto ended = bench.compare("tasks with " + label, limited);
        check(ended.result.completed && ended.result.peak_tasks == 3, "the tasks end");
        check_equal(ended.requests.size(), 3 * (bench.rounds + 4) + 1, "every request is made");
        for (const auto& request : ended.requests) check_equal(request.now, std::int64_t{0}, "no clock reading");
        const auto reference = bench.run(0, nullptr, false, limited, kept);
        for (int i = 0; i < 3; ++i) {
            const auto before = bench.served();
            check_same(bench.run(2, &bench.native, i != 1, limited, kept), reference, "a reusable runner with " + label);
            if (native_runs()) check_equal(bench.served() != before, i != 1, "served in place when allowed, " + label);
        }
    }
    if (!native_runs()) return;
    const auto before = bench.served();
    const auto requests = bench.run(2, &bench.native, true).requests.size();
    check((bench.served() - before) * 10 >= requests * 7,
          "most requests are served in place: " + std::to_string(bench.served() - before) + " of " + std::to_string(requests));
}

NEURA_TEST(tier3, host_requests_of_tasks_served_in_place_end_where_a_limit_does) {
    Bench bench(native_host(environment, true, "tasks.nra"));
    bench.warm();
    bench.rounds = 1;
    const auto whole = bench.compare("no limit");
    for (const std::uint64_t quantum : {1, 5, 1'024}) {
        const auto label = ", quantum " + std::to_string(quantum);
        const auto with = [&](const Adjust& adjust) {
            return [quantum, adjust](nvm::RunLimits& limits) {
                limits.task_quantum = quantum;
                adjust(limits);
            };
        };
        for (std::uint64_t steps = 1; steps <= whole.result.steps + 1; steps += 1 + steps / 60) {
            bench.compare(std::to_string(steps) + " steps" + label, with([&](nvm::RunLimits& limits) { limits.max_steps = steps; }));
        }
        for (std::uint64_t cells = 1; cells <= whole.result.peak_heap_cells + 1; cells += 1 + cells / 40) {
            bench.compare(std::to_string(cells) + " cells" + label, with([&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; }));
        }
        for (std::uint64_t handles = 1; handles <= 200; handles += 1 + handles / 30) {
            bench.compare(std::to_string(handles) + " handles" + label, with([&](nvm::RunLimits& limits) { limits.max_handles = handles; }));
        }
        for (std::uint64_t frames = 1; frames <= 6; ++frames) {
            bench.compare(std::to_string(frames) + " frames" + label, with([&](nvm::RunLimits& limits) { limits.max_frames = frames; }));
        }
        for (const std::uint64_t window : {1, 16, 64, 4096}) {
            bench.compare("window " + std::to_string(window) + label, with([&](nvm::RunLimits& limits) { limits.soft_heap_window = window; }));
        }
    }
}

NEURA_TEST(tier3, host_requests_of_tasks_served_in_place_stop_and_fail_as_the_reference_does) {
    Bench bench(native_host(environment, true, "tasks.nra"));
    std::atomic<bool> cancelled{false};
    bench.warm();
    bench.rounds = 1;
    bench.prepare = [&] { cancelled = false; };
    const Adjust watched = [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; };
    const auto count = bench.compare("watched", watched).requests.size();
    for (std::uint64_t at = 0; at < count; ++at) {
        const auto name = " request " + std::to_string(at);
        const auto answer = [&](std::function<std::optional<HostCompletion>()> act) {
            bench.host.before = [at, act = std::move(act)](std::uint64_t request, const HostRequest&) {
                return request == at ? act() : std::optional<HostCompletion>{};
            };
        };
        answer([&] { cancelled = true; return std::nullopt; });
        const auto stopped = bench.compare("cancelled in" + name, watched);
        check_equal(stopped.error, std::string("request cancelled"), "the run stops");
        check_equal(stopped.requests.size(), at + 1, "no request after the one that cancelled");
        answer([]() -> std::optional<HostCompletion> { throw std::runtime_error("the service failed"); });
        check_equal(bench.compare("a failure in" + name).error, std::string("the service failed"), "the run fails");
        answer([] { std::fesetround(FE_UPWARD); return std::nullopt; });
        bench.compare("rounding changed in" + name);
        answer([] { return HostCompletion::ok(text("bytes")); });
        const auto refused = bench.compare("a refused answer to" + name);
        check(!refused.result.completed && refused.result.trap.kind == nvm::TrapKind::InvalidCompletion, "it traps");
        answer([] { return HostCompletion::terminate(5); });
        bench.compare("an exit in" + name);
    }
}

// A dump asked for while a request is answered is written before the task
// goes on, and names the same tasks, blocks and slots.
NEURA_TEST(tier3, host_requests_of_tasks_served_in_place_answer_a_dump_request) {
    // Without a source map a dump names blocks by number: a request and the
    // block after it stand on one source line.
    for (const bool source_map : {true, false}) {
        Bench bench(native_host(environment, true, "tasks.nra", source_map));
        bench.warm();
        std::vector<std::pair<std::size_t, std::string>> dumps;
        nvm::TaskDumpRequest dump;
        dump.write = [&](const std::string& written) { dumps.emplace_back(bench.host.requests.size(), written); };
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request % 4 == 1) dump.requested = true;
            return std::nullopt;
        };
        for (const std::uint64_t quantum : {1, 3, 1'024}) {
            const auto with_dumps = [&](nvm::RunLimits& limits) {
                limits.task_dump = &dump;
                limits.task_quantum = quantum;
            };
            const auto reference = bench.run(0, nullptr, false, with_dumps);
            const auto expected = std::exchange(dumps, {});
            check(expected.size() > 5, "dumps were written");
            for (auto* cache : {&bench.native, &bench.interpreted}) {
                const auto served = bench.served();
                check_same(bench.run(2, cache, true, with_dumps), reference, "with dump requests");
                const auto actual = std::exchange(dumps, {});
                check_equal(actual.size(), expected.size(), "every dump is written");
                for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
                    check_equal(actual[i].first, expected[i].first, "a dump before the next request");
                    check_equal(actual[i].second, expected[i].second, "what the dump says");
                }
                if (cache == &bench.native && native_runs()) check(bench.served() > served, "requests were served in place");
            }
        }
        // A run cancelled in a request that a dump was asked for in writes the
        // dump and stops there, before any limit the program reaches next.
        std::atomic<bool> cancelled{false};
        bench.prepare = [&] { cancelled = false; };
        bench.rounds = 1;
        const auto whole = bench.run(0, nullptr, false);
        for (std::size_t at = 0; at + 1 < whole.requests.size(); ++at) {
            bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                if (request == at) cancelled = dump.requested = true;
                return std::nullopt;
            };
            for (std::uint64_t cells = 1; cells <= whole.result.peak_heap_cells; cells += 1 + cells / 25) {
                const auto label = "a dump and an end in request " + std::to_string(at) + ", " + std::to_string(cells) + " cells";
                bench.compare(label, [&](nvm::RunLimits& limits) {
                    limits.task_dump = &dump;
                    limits.request_cancelled = &cancelled;
                    limits.max_heap_cells = cells;
                });
            }
        }
    }
}

// After a request of a task the clock is read again as soon as after one
// that left: a deadline that passed meanwhile stops the run within the
// interval between two reads, not at the next request.
NEURA_TEST(tier3, a_task_reads_the_clock_soon_after_a_host_request_served_in_place) {
    Bench bench(native_host(environment, true, "late-task.nra"));
    const std::atomic<bool> cancelled{false};
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const auto steps = [&] { return bench.native.statistics().native.steps; };
    bench.rounds = 6;
    bench.warm();
    std::int64_t deadline = 0;
    const Adjust watched = [&](nvm::RunLimits& limits) {
        limits.request_cancelled = &cancelled;
        limits.request_deadline = deadline = now() + 400'000'000;
    };
    const auto before = steps();
    const auto whole = bench.compare("in time", [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; });
    check(whole.result.completed && whole.requests.size() == bench.rounds + 1, "the program ends");
    const auto round = whole.result.steps / bench.rounds;
    check(round > 4 * 1024, "a round is longer than the interval");
    if (native_runs()) check(steps() - before > whole.result.steps, "the rounds are native code");
    for (const std::uint64_t at : {1, 2, 4}) {
        // Late in one request, without the reads between the others.
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            while (request == at && now() <= deadline) {}
            return std::nullopt;
        };
        const auto name = "late in request " + std::to_string(at);
        for (const bool in_place : {false, true}) {
            const auto start = steps();
            const auto ended = bench.run(2, &bench.native, in_place, watched);
            check_equal(ended.error, std::string("request deadline passed"), name + ": the run stops");
            check_equal(ended.requests.size(), at + 1, name + ": requests");
            check(steps() - start <= round * at + 1024 + 256, name + ": it stops soon, after " +
                      std::to_string(steps() - start) + " steps of rounds of " + std::to_string(round));
        }
    }
}

// A run that something watches, or whose caller chose how its requests are
// made, has them leave: only a plain run serves them in place.
NEURA_TEST(tier3, host_requests_of_a_watched_run_with_tasks_leave_native_code) {
    Bench bench(native_host(environment, true, "tasks.nra"));
    bench.warm();
    const std::vector<std::uint8_t> modes(bench.image.imports.size(), 0);
    struct Watcher final : nvm::TaskObserver {
        void event(const nvm::TaskEvent&) override { ++events; }
        std::size_t events = 0;
    } observer;
    const std::pair<const char*, Adjust> cases[] = {
        {"with an observer", [&](nvm::RunLimits& limits) { limits.observer = &observer; }},
        {"with its caller's modes", [&](nvm::RunLimits& limits) { limits.host_modes = &modes; }},
    };
    for (const auto& [name, adjust] : cases) {
        const auto before = bench.native.statistics().native;
        const auto ended = bench.compare(name, adjust);
        check(ended.result.completed && ended.requests.size() == 3 * (bench.rounds + 4) + 1, "every request is made");
        const auto after = bench.native.statistics().native;
        check_equal(after.host_calls, before.host_calls, std::string(name) + ": none is served in place");
        if (native_runs()) check(after.steps > before.steps, std::string(name) + ": the tasks run in native code");
    }
    check(observer.events > 0, "the observer saw the runs");
}

// A service that overlaps parks its task, whatever it says of in_place().
NEURA_TEST(tier3, overlapping_host_requests_of_tasks_leave_native_code) {
    Bench bench(native_host(environment, true, "tasks.nra"), true);
    bench.warm();
    for (const std::uint64_t quantum : {1, 7, 1'024}) {
        const auto ended = bench.compare("overlapping, quantum " + std::to_string(quantum),
                                         [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
        check(ended.result.completed && ended.result.peak_tasks == 3, "the tasks end");
        // Each task asks "round 0", "round 1", ...: a parked task lets the
        // others ask before it goes on.
        check(ended.requests.at(1).arguments.at(0).bytes == "round 0", "a request parks its task");
    }
    check_equal(bench.served(), std::uint64_t{0}, "none is served in place");
    if (native_runs()) check(bench.native.statistics().native.steps > 0, "the tasks run in native code");
}

NEURA_TEST(tier3, a_host_request_served_in_place_can_end_the_run) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 9;  // the program quits in its last round
    const auto ended = bench.compare("a process exit");
    check(ended.result.completed && ended.result.status == 7, "the run ends with the status of the request");
}

NEURA_TEST(tier3, host_requests_served_in_place_end_where_a_limit_does) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 4;
    const auto whole = bench.compare("no limit");
    for (std::uint64_t steps = 1; steps <= whole.result.steps + 1; steps += 1 + steps / 60) {
        bench.compare(std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t cells = 1; cells <= whole.result.peak_heap_cells + 1; cells += 1 + cells / 40) {
        bench.compare(std::to_string(cells) + " cells", [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    for (std::uint64_t frames = 1; frames <= 6; ++frames) {
        bench.compare(std::to_string(frames) + " frames", [&](nvm::RunLimits& limits) { limits.max_frames = frames; });
    }
    for (const std::uint64_t window : {16, 64, 4096}) {
        bench.compare("window " + std::to_string(window), [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
    }
}

NEURA_TEST(tier3, host_requests_served_in_place_refuse_what_the_reference_refuses) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 3;
    const auto count = bench.run(0, nullptr, false).requests.size();
    std::size_t trapped = 0;
    const std::vector<std::pair<const char*, HostCompletion>> answers{
        {"empty", HostCompletion::ok()},
        {"a word", HostCompletion::ok(word(3))},
        {"a wide error", HostCompletion::failed(word(std::uint64_t{1} << 40))},
        {"no UTF-8", HostCompletion::ok(HostValue{0, {}, {word(1), text("\xff")}})},
        {"bytes", HostCompletion::ok(text("bytes"))},
        {"an exit", HostCompletion::terminate(3)},
    };
    for (const auto& [name, answer] : answers) {
        for (std::size_t at = 0; at < count; ++at) {
            bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                return request == at ? std::optional(answer) : std::nullopt;
            };
            const auto ended = bench.compare(std::string(name) + " at request " + std::to_string(at));
            trapped += !ended.result.completed && ended.result.trap.kind == nvm::TrapKind::InvalidCompletion;
        }
    }
    check(trapped > count, "answers of the wrong shape trap");
}

NEURA_TEST(tier3, host_requests_served_in_place_stop_when_cancelled_or_late) {
    Bench bench(native_host(environment));
    std::atomic<bool> cancelled{false};
    bench.warm();
    bench.rounds = 4;
    bench.prepare = [&] { cancelled = false; };
    const auto watched = [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; };
    const auto count = bench.compare("watched", watched).requests.size();
    for (std::size_t at = 0; at < count; ++at) {
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request == at) cancelled = true;
            return std::nullopt;
        };
        const auto ended = bench.compare("cancelled in request " + std::to_string(at), watched);
        check_equal(ended.error, std::string("request cancelled"), "the run stops");
        check_equal(ended.requests.size(), at + 1, "no request after the one that cancelled");
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request == at) throw std::runtime_error("the service failed");
            return std::nullopt;
        };
        check_equal(bench.compare("a failure in request " + std::to_string(at)).error, std::string("the service failed"),
                    "the service's exception ends the run");
    }
    // A deadline that passes while a service answers: the next request is not
    // made. The program runs fewer blocks than the interval of the clock
    // reads between two requests.
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::int64_t deadline = 0;
    for (const std::size_t at : {std::size_t{0}, count / 2, count - 2}) {
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            while (request == at && now() <= deadline) {}
            return std::nullopt;
        };
        const auto ended = bench.compare("late in request " + std::to_string(at), [&](nvm::RunLimits& limits) {
            limits.request_cancelled = &cancelled;
            limits.request_deadline = deadline = now() + 400'000'000;
        });
        check_equal(ended.error, std::string("request deadline passed"), "the run stops at its deadline");
        check_equal(ended.requests.size(), at + 1, "no request after the deadline");
    }
}

NEURA_TEST(tier3, host_requests_served_in_place_see_the_floating_point_environment_change) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 6;
    const auto count = bench.run(0, nullptr, false).requests.size();
    for (std::uint64_t at = 0; at < count; ++at) {
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request == at) std::fesetround(FE_UPWARD);
            if (request == at + 6) std::fesetround(FE_TONEAREST);
            return std::nullopt;
        };
        bench.compare("rounding changed in request " + std::to_string(at));
    }
}

NEURA_TEST(tier3, host_requests_served_in_place_answer_a_dump_request) {
    Bench bench(native_host(environment));
    bench.warm();
    std::size_t dumps = 0;
    std::vector<std::size_t> dumped_after;
    nvm::TaskDumpRequest dump;
    dump.write = [&](const std::string&) {
        ++dumps;
        dumped_after.push_back(bench.host.requests.size());
    };
    bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
        if (request % 4 == 1) dump.requested = true;
        return std::nullopt;
    };
    const auto with_dumps = [&](nvm::RunLimits& limits) { limits.task_dump = &dump; };
    const auto reference = bench.run(0, nullptr, false, with_dumps);
    const auto expected = std::exchange(dumped_after, {});
    check(!expected.empty(), "dumps were written");
    for (const bool views : {false, true}) {
        bench.views = views;
        dumped_after.clear();
        const auto actual = bench.run(2, &bench.native, true, with_dumps);
        check_same(actual, reference, "with dump requests");
        check(dumped_after == expected, "each dump is written before the next request");
    }
}

NEURA_TEST(tier3, only_a_plain_run_serves_host_requests_in_place) {
    if (!native_runs()) return;
    Bench bench(native_host(environment));
    bench.warm();
    const auto served = [&](const Adjust& adjust, const Runner& runner = {}) {
        const auto before = bench.served();
        const auto ended = bench.run(2, &bench.native, true, adjust, runner);
        check(ended.error.empty(), "the run ends: " + ended.error);
        return bench.served() - before;
    };
    check(served({}) > 0, "a plain run serves in place");
    check_equal(served([](nvm::RunLimits& limits) { limits.profile = true; }), std::uint64_t{0}, "a profiled run");
    std::uint64_t blocks = 0;
    check_equal(served([&](nvm::RunLimits& limits) { limits.block_observer = [&](std::uint32_t, std::uint32_t) { ++blocks; }; }),
                std::uint64_t{0}, "an observed run");
    // An execution its owner advances sees every request as an event.
    check_equal(served({}, [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string> arguments,
                               const nvm::RunLimits& limits) {
                    nvm::Execution execution(image, arguments, limits);
                    std::uint64_t events = 0;
                    for (auto event = execution.advance(); event.kind == nvm::Event::Kind::HostRequest; event = execution.advance()) {
                        ++events;
                        execution.complete(bindings.services.at(event.request.import)->invoke(event.request));
                    }
                    check_equal(events, static_cast<std::uint64_t>(bench.host.requests.size()), "every request is an event");
                    return nvm::RunResult{};
                }),
                std::uint64_t{0}, "an execution advanced by its owner");
    // The same code serves in place again for the next plain run.
    check(served({}) > 0, "a plain run after the others");
    // A service that calls back broke its promise: the run fails.
    bench.host.before = [](std::uint64_t, const HostRequest& request) -> std::optional<HostCompletion> {
        request.callbacks->call("neura.test.none", 1, {});
        return std::nullopt;
    };
    check_equal(bench.run(2, &bench.native, true).error, std::string("a callback during a host request served in place"),
                "no callback runs over native code");
}

// The check that follows an answer (the start of the next advance()) comes
// before a trap that native code raises itself: a run cancelled while a
// service answers ends as cancelled, wherever the next limit lies.
NEURA_TEST(tier3, a_cancelled_host_request_served_in_place_comes_before_the_next_trap) {
    Bench bench(native_host(environment));
    std::atomic<bool> cancelled{false};
    bench.warm();
    bench.rounds = 3;
    bench.prepare = [&] { cancelled = false; };
    const auto whole = bench.run(0, nullptr, false);
    std::size_t stopped = 0;
    for (std::size_t at = 0; at < whole.requests.size(); ++at) {
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request == at) cancelled = true;
            return std::nullopt;
        };
        for (std::uint64_t cells = 1; cells <= whole.result.peak_heap_cells; cells += 1 + cells / 25) {
            const auto ended = bench.compare("cancelled in request " + std::to_string(at) + ", " + std::to_string(cells) + " cells",
                                             [&](nvm::RunLimits& limits) {
                                                 limits.request_cancelled = &cancelled;
                                                 limits.max_heap_cells = cells;
                                             });
            stopped += ended.error == "request cancelled";
        }
    }
    check(stopped > whole.requests.size(), "runs were cancelled");
}

// The handle limit, which the limits test above leaves out: arguments,
// answers and the program's own allocations reach it.
NEURA_TEST(tier3, host_requests_served_in_place_end_where_the_handle_limit_does) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 3;
    for (std::uint64_t handles = 1; handles <= 400; handles += 1 + handles / 60) {
        bench.compare(std::to_string(handles) + " handles", [&](nvm::RunLimits& limits) { limits.max_handles = handles; });
    }
}

#ifdef __linux__
// The processor time, in nanoseconds, of every thread of the process but
// `mine` and `client`; nothing where the kernel does not count it.
std::optional<std::uint64_t> time_of_others(pid_t mine, pid_t client) {
    std::uint64_t total = 0;
    std::error_code gone;
    for (const auto& task : fs::directory_iterator("/proc/self/task", gone)) {
        const auto id = std::stol(task.path().filename().string());
        if (id == mine || id == client) continue;
        std::uint64_t spent = 0;
        if (!(std::ifstream(task.path() / "schedstat") >> spent)) return std::nullopt;
        total += spent;
    }
    return total;
}

// A request served in place can wait for a client for longer than a
// collection takes. The concurrent collector's thread goes on meanwhile, with
// copies the run made before, and nothing asks the waiting thread for
// anything; the roots are read by the run itself at its next collection. So
// what the program holds over the wait, in the frame that made the request
// and in its callers', is there after it, as at tier 0.
NEURA_TEST(tier3, a_collection_goes_on_while_a_host_request_served_in_place_waits) {
    Bench bench(native_host(environment, true, "waits.nra"));
    int ends[2];
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0, "a socket pair");
    std::atomic<pid_t> client_id{0};
    // Asked for a number of bytes, it stalls, sends half, and stalls again.
    std::thread client([&, end = ends[1]] {
        client_id = ::gettid();
        std::uint8_t wanted = 0;
        while (::read(end, &wanted, 1) == 1) {
            const std::string bytes(wanted, static_cast<char>('a' + wanted));
            for (const std::size_t part : {bytes.size() / 2, bytes.size() - bytes.size() / 2}) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                if (::write(end, bytes.data(), part) != static_cast<ssize_t>(part)) return;
            }
        }
    });
    struct Join {
        std::thread& client;
        int* ends;
        ~Join() {
            ::close(ends[0]);
            client.join();
            ::close(ends[1]);
        }
    } const join{client, ends};
    std::size_t waits = 0, worked = 0;
    bool counted = true;
    bench.host.before = [&](std::uint64_t at, const HostRequest& request) -> std::optional<HostCompletion> {
        if (request.arguments.size() != 1) return std::nullopt;  // the write at the end of a round
        const auto before = time_of_others(::gettid(), client_id);
        const auto size = static_cast<std::uint8_t>(6 + at % 7);
        std::string bytes(size, '\0');
        check(::write(ends[0], &size, 1) == 1, "the client is asked");
        check(::recv(ends[0], bytes.data(), size, MSG_WAITALL) == size, "the client answers");
        const auto after = time_of_others(::gettid(), client_id);
        ++waits;
        counted = counted && before && after;
        worked += before && after && *after > *before;
        return HostCompletion::ok(text(std::move(bytes)));
    };
    bench.rounds = 24;
    const Adjust concurrent = [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; };
    for (int i = 0; i < 3; ++i) {
        bench.run(2, &bench.native, false, concurrent);
        bench.run(2, &bench.interpreted, false, concurrent);
    }
    const auto serial = bench.run(0, nullptr, false);
    check(serial.error.empty() && serial.result.completed, "the program ends: " + serial.error);
    const auto expected = bench.compare("concurrent collection", concurrent);
    check_same(expected, serial, "concurrent against serial collection");
    waits = worked = 0;
    const auto served = bench.served();
    // Whether the thread still works when a wait begins is a matter of timing:
    // checked code (NEURA_TIER3_VERIFY=1) takes longer to reach the request,
    // the thread does not take longer to mark. Runs until one wait has seen it.
    for (int run = 0; run < 10 && (run == 0 || (counted && worked == 0)); ++run) {
        check_same(bench.run(2, &bench.native, true, concurrent), serial, "waiting in native code");
    }
    if (native_runs()) check(bench.served() - served >= waits, "the waits were in native code");
    if (counted) check(worked > 0, "the collector's thread worked in one of " + std::to_string(waits) + " waits");
    // Timing a run makes its requests leave, and tells what its collector did.
    nvm::TierTimes times(nvm::TierTimes::Clock::now());
    check_same(bench.run(2, &bench.native, true, [&](nvm::RunLimits& limits) {
        concurrent(limits);
        limits.tier_times = &times;
    }), serial, "timed");
    const auto report = times.describe(nvm::TierTimes::Clock::now());
    if (native_runs()) {
        check(report.find("tier: concurrent GC: started ") != std::string::npos && report.find(", adopted 0,") == std::string::npos,
              "collections used what the collector's thread had marked: " + report);
    }
}
#endif

NEURA_TEST(tier3, a_reused_execution_serves_host_requests_in_place) {
    Bench bench(native_host(environment));
    bench.warm();
    nvm::ReusableRunner runner;
    const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                             const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    bench.rounds = 0;  // the runner passes no arguments: five rounds
    const auto reference = bench.run(0, nullptr, false);
    for (int i = 0; i < 4; ++i) {
        const auto before = bench.served();
        bench.views = i == 2;
        const auto viewed = bench.viewed();
        check_same(bench.run(2, &bench.native, i % 2 == 0, {}, reuse), reference, "reuse " + std::to_string(i));
        if (native_runs()) check_equal(bench.viewed() != viewed, i == 2, "in views when allowed");
        if (native_runs()) check_equal(bench.served() != before, i % 2 == 0, "served in place when allowed");
    }
}

// The execution keeps the storage of its requests and answers from one request
// and one run to the next, and releases it once enough has passed through.
NEURA_TEST(tier3, a_reused_execution_leaves_nothing_of_a_request_in_the_next) {
    Bench bench(native_host(environment));
    bench.warm();
    nvm::ReusableRunner runner;
    const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                             const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    bench.rounds = 0;
    // Without a collection, after which the runner starts from a new execution.
    const Adjust roomy = [](nvm::RunLimits& limits) { limits.soft_heap_window = nvm::RunLimits{}.soft_heap_window; };
    // The longer texts reach the arguments of later requests too.
    std::size_t length = 0;
    bench.host.before = [&](std::uint64_t at, const HostRequest& request) -> std::optional<HostCompletion> {
        if (length == 0 || request.arguments.size() != 1 || request.arguments[0].bytes.empty()) return std::nullopt;
        HostValue answer;
        answer.elements = {word(1), text(std::string(length + at, 's'))};
        return HostCompletion::ok(std::move(answer));
    };
    std::vector<Ended> expected;
    const std::vector<std::size_t> lengths{0, 40, 5000, 300000};
    for (const auto each : lengths) {
        length = each;
        expected.push_back(bench.run(0, nullptr, false, roomy));
    }
    const auto before = bench.served();
    std::size_t kept = 0;
    for (const std::size_t at : {2, 0, 1, 0, 3, 0, 2, 1, 3, 3, 0}) {
        length = lengths[at];
        kept += runner.held().handles != 0;
        bench.views = !bench.views;
        check_same(bench.run(2, &bench.native, true, roomy, reuse), expected[at],
                   "after another run, texts of " + std::to_string(length));
    }
    check(kept >= 5, "runs go on from the execution of another: " + std::to_string(kept));
    if (native_runs()) check(bench.served() != before, "requests are served in place");
}

// neura.app.config writes its answer over the kept one. Against a service that
// builds every answer anew, the program sees the same: also in an answer it
// still holds when it asks again, and after a value that was longer.
NEURA_TEST(tier3, configuration_lookups_write_over_nothing_the_program_holds) {
    struct Exchange final : nvm::ServerExchange {
        explicit Exchange(std::vector<HostRequest>& requests) : requests(requests) {}
        std::optional<nvm::ServerRequest> next() override { return std::nullopt; }
        std::uint32_t read_body(std::size_t, std::string&) override { return 0; }
        std::uint32_t respond(std::uint32_t, const nvm::HeaderPairs&, std::string_view, bool) override { return 0; }
        std::uint32_t write_body(std::string_view) override { return 0; }
        std::uint32_t close_body() override { return 0; }
        std::optional<std::string> config(std::string_view key) override {
            std::string value;
            if (!config_into(key, value)) return std::nullopt;
            return value;
        }
        // As the server host does, straight into the kept text; without a
        // value it leaves something there, which must not reach the program.
        bool config_into(std::string_view key, std::string& value) override {
            const auto at = requests.size();
            requests.push_back({});
            requests.back().arguments = {text(std::string(key))};
            if (key == "long") value.assign(length, 'l');
            else if (key == "short") value = "s";
            else if (key == "empty") value.clear();
            else if (key == "latin") value = "caf\xc3\xa9\xff";
            // As an environment variable that is set again between two lookups.
            else if (key == "changing") value = "now " + std::to_string(at);
            else {
                value = "a value the host refused";
                return false;
            }
            return true;
        }
        std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string&) override { return 0; }
        void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
        std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override { return 0; }
        std::vector<HostRequest>& requests;
        std::size_t length = 40;
    };
    for (const bool granted : {true, false}) {
        Bench bench(native_host(environment, true, "config.nra"));
        bench.host.complete = false;
        Exchange exchange(bench.host.requests);
        nvm::ApplicationServices services(&exchange, false, granted);
        nvm::HostRegistry provided;
        services.register_all(provided);
        auto* over = provided.find("neura.app.config", 1);
        check(over->in_place(), "the lookup is served in place");
        nvm::FunctionService anew(over->signature(), [&](const HostRequest& request) {
            if (!granted) return HostCompletion::failed(word(nvm::host_error::capability_denied));
            auto value = exchange.config(request.arguments.at(0).bytes);
            if (value && !nvr::valid_utf8(*value)) return HostCompletion::failed(word(nvm::host_error::invalid_input));
            HostValue answer;
            answer.elements = {word(value ? 1 : 0), text(value.value_or(""))};
            return HostCompletion::ok(std::move(answer));
        });
        anew.set_in_place(true);
        bench.host.registry.add(*over);
        bench.warm();
        nvm::ReusableRunner runner;
        const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                                 const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
        const Adjust roomy = [](nvm::RunLimits& limits) { limits.soft_heap_window = nvm::RunLimits{}.soft_heap_window; };
        bench.rounds = 0;
        const auto before = bench.served();
        for (const std::size_t length : {40, 5'000, 0, 300'000, 17}) {
            exchange.length = length;
            const auto label = std::to_string(length) + " bytes" + (granted ? "" : ", no grant");
            bench.host.registry.add(anew);
            const auto expected = bench.compare(label + ", answers built anew");
            const auto calm = bench.run(0, nullptr, false, roomy);
            bench.host.requests.clear();
            const auto trace = nvm::record(bench.image, nvm::bind(bench.image, bench.host.registry), {});
            bench.host.registry.add(*over);
            check_same(bench.compare(label), expected, label + ", written over");
            for (int i = 0; i < 3; ++i) check_same(bench.run(2, &bench.native, true, roomy, reuse), calm, label + ", a reused execution");
            bench.host.requests.clear();
            const auto recorded = nvm::record(bench.image, nvm::bind(bench.image, bench.host.registry), {});
            check_equal(nvm::write_trace(recorded), nvm::write_trace(trace), label + ", trace");
            const auto replayed = nvm::replay(bench.image, recorded, {});
            check(replayed.matches, label + ", replay: " + replayed.difference);
            // Wherever a limit ends the run.
            if (length != 40) continue;
            for (std::uint64_t part = 1; part < 12; ++part) {
                const Adjust steps = [&](nvm::RunLimits& limits) { limits.max_steps = expected.result.steps * part / 12; };
                const Adjust cells = [&](nvm::RunLimits& limits) { limits.max_heap_cells = expected.result.peak_heap_cells * part / 12; };
                for (const auto& [adjust, what] : {std::pair{steps, " steps"}, std::pair{cells, " cells"}}) {
                    bench.host.registry.add(anew);
                    const auto stopped = bench.run(0, nullptr, false, adjust);
                    bench.host.registry.add(*over);
                    check_same(bench.compare(label + what, adjust), stopped, label + ", part " + std::to_string(part) + what);
                }
            }
        }
        if (native_runs()) check(bench.served() != before, "lookups are served in place");
    }
}

// An answer that both breaks a rule and does not fit traps as a copied one
// does, for the reason that comes first there, at every limit of cells.
NEURA_TEST(tier3, refused_answers_in_views_trap_for_the_reason_of_copied_ones) {
    Bench bench(native_host(environment));
    bench.warm();
    bench.rounds = 2;
    std::vector<HostValue> answers;
    for (const auto& bytes : {std::string("plain"), std::string(40, 'l') + "\xff", std::string("\xc3"), std::string(700, 'l')}) {
        HostValue answer;
        for (const std::uint64_t bits : {1, 2}) {
            answer.elements = {word(bits), text(bytes)};
            answers.push_back(answer);
        }
        answer.elements = {word(1), {3, bytes, {}}};
        answers.push_back(answer);
        answer.elements = {word(1), {0, {}, {text(bytes)}}};
        answers.push_back(answer);
        answer.elements = {word(1), text(bytes), word(0)};
        answers.push_back(answer);
    }
    const auto whole = bench.run(0, nullptr, false).result;
    std::set<nvm::TrapKind> traps;
    for (std::size_t i = 0; i < answers.size(); ++i) {
        bench.host.before = [&](std::uint64_t at, const HostRequest& request) -> std::optional<HostCompletion> {
            if (at != 1 && request.arguments.size() == 1 && !request.arguments[0].bytes.empty()) return HostCompletion::ok(answers[i]);
            return std::nullopt;
        };
        for (std::uint64_t cells = 1; cells < whole.peak_heap_cells + 60; cells += 3) {
            const auto ended = bench.compare("answer " + std::to_string(i) + ", " + std::to_string(cells) + " cells",
                                             [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
            if (!ended.result.completed) traps.insert(ended.result.trap.kind);
        }
    }
    check(traps.contains(nvm::TrapKind::HeapLimit) && traps.contains(nvm::TrapKind::InvalidCompletion), "both reasons occur");
}

// A request may copy no more cells than the heap may hold. A text that the
// arguments name more than once counts each time, so a program whose heap fits
// can still ask for too much, and does so at the same limits in views.
NEURA_TEST(tier3, arguments_in_views_count_against_the_limit_as_copied_ones) {
    Bench bench(native_host(environment, true, "shared.nra"));
    bench.warm();
    bench.rounds = 3;
    const auto whole = bench.compare("no limit").result;
    check(whole.completed, "without a limit");
    std::uint64_t refused = 0, cells = 1;
    for (bool completed = false; !completed; ++cells) {
        const auto ended = bench.compare(std::to_string(cells) + " cells",
                                         [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        completed = ended.result.completed;
        refused += !completed && cells > whole.peak_heap_cells;
    }
    check(refused > 30, "the arguments are refused although the heap fits: " + std::to_string(refused));
}

// The services of a server image, over an exchange whose buffers are written
// over and freed as soon as the next call begins, or the run ends: answered in
// views, copied, outside native code and at tier 0, a request is the same run
// and the client is sent the same, whatever the request holds.
struct RequestScript {
    nvm::ServerRequest request;
    std::vector<std::string> body;
    std::uint32_t body_error = 0;  // after the body, instead of its end
    std::uint32_t respond_error = 0;
    std::map<std::string, std::string, std::less<>> config;
};

struct ScriptedExchange final : nvm::ServerExchange {
    const RequestScript* script = nullptr;
    bool views = true;  // of the request, bodies and configuration values; without, as a worker's
    std::size_t piece = 0, offset = 0;
    std::vector<std::string> sent;
    std::unique_ptr<nvm::ServerRequest> request;
    std::unique_ptr<std::vector<char>> buffer;

    void begin(const RequestScript& next, bool in_views) {
        reuse();
        script = &next;
        views = in_views;
        piece = offset = 0;
        sent.clear();
    }
    void reuse() {
        if (request) {
            for (auto* text : {&request->request_id, &request->method, &request->target, &request->peer, &request->scheme})
                std::ranges::fill(*text, '#');
            for (auto& [name, value] : request->headers) {
                std::ranges::fill(name, '#');
                std::ranges::fill(value, '#');
            }
        }
        request.reset();
        if (buffer) std::ranges::fill(*buffer, '#');
        buffer.reset();
    }
    std::string_view lend(std::string_view bytes) {
        buffer = std::make_unique<std::vector<char>>(bytes.begin(), bytes.end());
        return {buffer->data(), buffer->size()};
    }
    std::optional<nvm::ServerRequest> next() override { return script->request; }
    std::optional<nvm::ServerRequestView> peek_next() override {
        reuse();
        if (!views) return std::nullopt;
        request = std::make_unique<nvm::ServerRequest>(script->request);
        return nvm::ServerRequestView(*request);
    }
    std::uint32_t take(std::size_t max, std::string_view& out) {
        reuse();
        if (piece == script->body.size()) {
            out = {};
            return script->body_error;
        }
        const auto& from = script->body[piece];
        out = lend(std::string_view(from).substr(offset, max));
        offset += out.size();
        if (offset == from.size()) {
            ++piece;
            offset = 0;
        }
        return 0;
    }
    std::uint32_t read_body(std::size_t max, std::string& out) override {
        std::string_view bytes;
        const auto code = take(max, bytes);
        out = bytes;
        return code;
    }
    bool view_body(std::size_t max, std::string_view& out, std::uint32_t& code) override {
        if (!views) return false;
        code = take(max, out);
        return true;
    }
    std::uint32_t respond(std::uint32_t status, const nvm::HeaderPairs& headers, std::string_view body, bool complete) override {
        reuse();
        auto line = "respond " + std::to_string(status) + (complete ? " complete" : " head");
        for (const auto& [name, value] : headers) line += "\n" + name + ": " + value;
        sent.push_back(line + "\n\n" + std::string(body));
        return script->respond_error;
    }
    std::uint32_t write_body(std::string_view bytes) override {
        reuse();
        sent.push_back("write " + std::string(bytes));
        return 0;
    }
    std::uint32_t close_body() override {
        reuse();
        sent.push_back("close");
        return 0;
    }
    std::optional<std::string> config(std::string_view key) override {
        reuse();
        sent.push_back("config " + std::string(key));
        const auto found = script->config.find(key);
        return found == script->config.end() ? std::nullopt : std::optional(found->second);
    }
    std::optional<std::string_view> view_config(std::string_view key, std::string& storage) override {
        check(storage.empty(), "nothing of an earlier value");
        if (!views) return ServerExchange::view_config(key, storage);
        const auto value = config(key);
        return value ? std::optional(lend(*value)) : std::nullopt;
    }
    std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string&) override { return 0; }
    void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
    std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override { return 0; }
};

// `service` as it is without views, and outside native code unless `in_place`.
class PlainService final : public nvm::HostService {
public:
    PlainService(nvm::HostService& service, bool in_place) : service_(service), in_place_(in_place) {}
    const nvm::HostSignature& signature() const override { return service_.signature(); }
    HostCompletion invoke(const HostRequest& request) override { return service_.invoke(request); }
    void answer(const HostRequest& request, HostCompletion& completion) override { service_.answer(request, completion); }
    bool in_place() const override { return in_place_; }

private:
    nvm::HostService& service_;
    bool in_place_;
};

RequestScript random_request(std::mt19937_64& random) {
    const auto below = [&](std::uint64_t limit) { return random() % limit; };
    const auto any = [&](std::size_t longest) {
        static constexpr std::string_view parts[] = {"a", "/", "?x=1", " ", "caf\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x98\x80", "Z-9"};
        static constexpr std::string_view broken[] = {"\xff", "\xc3", "\xed\xa0\x80", "\xc0\x80", "\xf4\x90\x80\x80", "\r\n", std::string_view("\0", 1)};
        std::string text;
        const auto wanted = below(4) == 0 ? 0 : below(longest);
        while (text.size() < wanted) text += parts[below(std::size(parts))];
        if (below(60) == 0) text += broken[below(std::size(broken))];
        return text;
    };
    RequestScript script;
    auto& request = script.request;
    request.kind = below(4) == 0 ? 2 : 1;
    request.request_id = any(20);
    request.method = below(3) != 0 ? "GET" : any(8);
    request.target = any(below(20) == 0 ? 20'000 : 60);
    request.peer = any(20);
    request.scheme = "http";
    request.body_length = static_cast<std::int64_t>(random());
    request.deadline = static_cast<std::int64_t>(random());
    for (auto count = below(below(12) == 0 ? 120 : 9); count != 0; --count) {
        request.headers.emplace_back(below(80) == 0 ? any(9) : "x-" + std::to_string(below(1000)), any(below(30) == 0 ? 5'000 : 40));
    }
    for (auto count = below(4); count != 0; --count) {
        std::string piece(1 + below(below(6) == 0 ? 9'000 : 200), '\0');
        for (auto& byte : piece) byte = static_cast<char>(random());
        script.body.push_back(std::move(piece));
    }
    if (below(6) == 0) script.body_error = nvm::host_error::connection_reset;
    if (below(12) == 0) script.respond_error = nvm::host_error::timed_out;
    if (below(2) == 0) script.config["GET"] = any(300);
    if (below(3) == 0) script.config["sql." + request.target] = any(30);
    return script;
}

struct ServerBench {
    explicit ServerBench(const Environment& environment)
        : bench(native_host(environment, true, "server.nra")), services(&exchange, true, true) {
        bench.arguments = {"x", "x"};
        services.register_all(provided);
        for (const auto* service : provided.all()) {
            auto& own = *provided.find(service->signature().name, service->signature().version);
            check(!own.in_views() || own.in_place(), "in views only in place");
            for (const bool in_place : {false, true}) {
                plain.push_back(std::make_unique<PlainService>(own, in_place && own.in_place()));
                (in_place ? copied : leaving).add(*plain.back());
            }
            bench.host.registry.add(own);  // The bench binds its registry before a run.
        }
    }

    struct Sent {
        Ended ended;
        std::vector<std::string> sent;
    };
    Sent run(const RequestScript& script, std::uint8_t tier, nvm::TierCache* cache, const nvm::HostRegistry& registry,
             bool views, const Adjust& adjust = {}, const Runner& runner = {}) {
        exchange.begin(script, views);
        services.reset(&exchange, http_server, app, response_bytes);
        const Runner ours = [&](const nvr::Image& image, const nvm::Bindings&, std::span<const std::string> arguments,
                                const nvm::RunLimits& limits) {
            const auto bindings = nvm::bind(image, registry);
            return runner ? runner(image, bindings, arguments, limits) : nvm::run(image, bindings, arguments, limits);
        };
        Sent made{bench.run(tier, cache, false, adjust, ours), {}};
        exchange.reuse();
        made.sent = exchange.sent;
        return made;
    }
    void same(const Sent& actual, const Sent& expected, const std::string& label) {
        check_same(actual.ended, expected.ended, label);
        check(actual.sent == expected.sent, label + ": the exchange sees the same");
    }
    Sent compare(const RequestScript& script, const std::string& label, const Adjust& adjust = {}) {
        const auto reference = run(script, 0, nullptr, leaving, false, adjust);
        for (auto* cache : {&bench.native, &bench.interpreted}) {
            same(run(script, 2, cache, copied, false, adjust), reference, label + ", copied");
            same(run(script, 2, cache, provided, true, adjust), reference, label + ", in views");
            same(run(script, 2, cache, provided, false, adjust), reference, label + ", some in views");
        }
        return reference;
    }
    Bench bench;
    ScriptedExchange exchange;
    nvm::ApplicationServices services;
    nvm::HostRegistry provided, leaving, copied;
    std::vector<std::unique_ptr<PlainService>> plain;
    bool http_server = true, app = true;
    std::uint64_t response_bytes = nvm::default_response_bytes;
};

RequestScript plain_request() {
    RequestScript script;
    script.request = {1, "id-1", "GET", "/caf\xc3\xa9?q=1", {{"host", "localhost"}, {"accept", ""}, {"x-long", std::string(90, 'v')}},
                      9, "127.0.0.1", "http", 1234567890123456789};
    script.body = {"first ", std::string("\xff\x00z", 3)};
    script.config = {{"GET", "a value"}};
    return script;
}

NEURA_TEST(tier3, server_requests_in_views_are_the_copied_ones) {
    ServerBench server(environment);
    const auto usual = plain_request();
    for (int i = 0; i < 6; ++i) server.compare(usual, "warm");
    const auto viewed = server.bench.viewed();
    const auto whole = server.compare(usual, "a request");
    check(whole.ended.result.completed && whole.sent.size() >= 3, "the request is answered: " + whole.ended.error);
    if (native_runs()) check(server.bench.viewed() - viewed >= 12, "its calls are in views");
    // Without a grant, with a small response limit, and out of order.
    for (int variant = 0; variant < 4; ++variant) {
        server.http_server = variant != 0;
        server.app = variant != 1;
        server.response_bytes = variant == 2 ? 3 : nvm::default_response_bytes;
        server.bench.arguments.assign(variant == 3 ? 1 : 2, "x");
        server.compare(usual, "variant " + std::to_string(variant));
    }
    server.http_server = server.app = true;
    server.bench.arguments = {"x", "x"};
    std::mt19937_64 random(20261230);
    for (int i = 0; i < 400; ++i) {
        const auto label = "random request " + std::to_string(i);
        const auto script = random_request(random);
        const auto reference = server.compare(script, label);
        const auto cells = 1 + random() % (reference.ended.result.peak_heap_cells + 8);
        const auto steps = 1 + random() % (reference.ended.result.steps + 8);
        const auto window = 1 + random() % 5'000;
        server.compare(script, label + ", cells", [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        server.compare(script, label + ", steps", [&](nvm::RunLimits& limits) {
            limits.max_steps = steps;
            limits.soft_heap_window = window;
        });
    }
}

NEURA_TEST(tier3, server_requests_in_views_end_where_a_limit_does) {
    ServerBench server(environment);
    const auto script = plain_request();
    for (int i = 0; i < 6; ++i) server.compare(script, "warm");
    const auto whole = server.compare(script, "no limit").ended.result;
    for (std::uint64_t cells = 1; cells <= whole.peak_heap_cells + 1; ++cells) {
        server.compare(script, std::to_string(cells) + " cells", [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    bool completed = false;
    for (std::uint64_t handles = 1; !completed; ++handles) {
        completed = server.compare(script, std::to_string(handles) + " handles", [&](nvm::RunLimits& limits) {
            limits.max_handles = handles;
        }).ended.result.completed;
    }
    for (std::uint64_t steps = 1; steps <= whole.steps; steps += 1 + whole.steps / 150) {
        server.compare(script, std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t window = 1; window <= 1024; window *= 2) {
        server.compare(script, "window " + std::to_string(window), [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
    }
}

// A reused execution goes from request to request, some in views and some
// copied, each with its own buffers. A recording of either kind replays, and
// both are the same bytes.
NEURA_TEST(tier3, server_requests_in_views_leave_nothing_for_the_next_and_record_the_same) {
    ServerBench server(environment);
    server.bench.arguments.clear();  // a reusable runner passes none
    server.bench.rounds = 0;
    auto usual = plain_request();
    for (int i = 0; i < 6; ++i) server.compare(usual, "warm");
    nvm::ReusableRunner runner;
    const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                             const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    const Adjust roomy = [](nvm::RunLimits& limits) { limits.soft_heap_window = nvm::RunLimits{}.soft_heap_window; };
    std::mt19937_64 random(7);
    std::size_t kept = 0;
    for (int i = 0; i < 200; ++i) {
        auto script = random_request(random);
        const std::string mark = "only-in-" + std::to_string(i) + ";";
        script.request.target += mark;
        script.request.headers.emplace_back("x-mark", mark);
        script.body.push_back(mark);
        script.config["GET"] = mark;
        const auto label = "request " + std::to_string(i);
        const auto reference = server.run(script, 0, nullptr, server.leaving, false, roomy);
        kept += runner.held().handles != 0;
        const auto made = server.run(script, 2, &server.bench.native, i % 3 == 0 ? server.copied : server.provided, i % 4 != 0, roomy, reuse);
        server.same(made, reference, label);
        for (const auto& line : made.sent) {
            for (auto at = line.find("only-in-"); at != line.npos; at = line.find("only-in-", at + 1)) {
                check_equal(line.substr(at, mark.size()), mark, label + ": nothing of another request");
            }
        }
        if (i % 10 != 0) continue;
        std::vector<std::string> traces;
        for (const auto* registry : {&server.leaving, &server.provided}) {
            server.exchange.begin(script, true);
            server.services.reset(&server.exchange, true, true);
            const auto trace = nvm::record(server.bench.image, nvm::bind(server.bench.image, *registry), {});
            traces.push_back(nvm::write_trace(trace));
            const auto replayed = nvm::replay(server.bench.image, trace, {});
            check(replayed.matches, label + ", replay: " + replayed.difference);
            check_equal(trace.steps, made.ended.result.steps, label + ": steps of the recording");
        }
        check_equal(traces[1], traces[0], label + ": the recordings are the same bytes");
    }
    check(kept > 100, "requests go on from the execution of another: " + std::to_string(kept));
}

// What the storage of the requests holds is bounded by what has passed since
// it was last released, not by the largest request there ever was. A service
// sees it as the capacity of the text it is given.
NEURA_TEST(tier3, a_reused_execution_releases_the_storage_of_a_large_request) {
    if (!native_runs()) return;
    Bench bench(native_host(environment));
    bench.warm();
    nvm::ReusableRunner runner;
    const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                             const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    bench.rounds = 0;
    const Adjust roomy = [](nvm::RunLimits& limits) { limits.soft_heap_window = std::uint64_t{1} << 22; };
    constexpr std::size_t large = 60'000;
    std::size_t length = 0, capacity = 0, passed = 0;
    bench.host.before = [&](std::uint64_t, const HostRequest& request) -> std::optional<HostCompletion> {
        for (const auto& argument : request.arguments) {
            passed += argument.bytes.size();
            capacity = std::max(capacity, argument.bytes.capacity());
        }
        // Only lookup's answers grow: a request for one text.
        if (request.arguments.size() != 1 || request.arguments[0].bytes.empty()) return std::nullopt;
        HostValue answer;
        answer.elements = {word(1), text(std::string(length, 's'))};
        passed += length;
        return HostCompletion::ok(std::move(answer));
    };
    const auto run = [&](std::size_t each) {
        length = each;
        capacity = 0;
        const auto ended = bench.run(2, &bench.native, true, roomy, reuse);
        check(ended.error.empty() && runner.held().handles != 0, "the execution is kept: " + ended.error);
        return capacity;
    };
    check(run(large) >= large, "a large text is passed");
    check(run(1'000) >= large, "its storage is used again");
    passed = 0;
    while (passed < 2 * 256 * 1024) run(1'000);
    const auto left = run(1'000);
    check(left < large / 4, "storage of " + std::to_string(left) + " bytes is left after " + std::to_string(passed) + " more");
}

// --- Loops around requests -------------------------------------------------------------------

// The passes that move, merge or leave out checks and reads of a loop, and
// the code generator's choice of registers, slots and block order, with a
// request in every turn (fixtures/native-host/loops.nra).
struct LoopCase {
    const char* mode;
    // A start and an end, and whether the run traps. The program is warmed
    // up with the first.
    struct Range {
        std::int64_t start, end;
        bool traps;
    };
    std::vector<Range> ranges;
};

const std::vector<LoopCase>& loop_cases() {
    static const std::vector<LoopCase> cases{
        {"index",
         {{0, 30, false}, {3, 31, true}, {-1, 10, true}, {-2147483648LL, 3, true}, {29, 33, true}, {5, 4, true}, {4, 4, false}}},
        {"late", {{3, 20, true}, {0, 20, true}, {7, 20, true}}},
        {"walk", {{0, 60, false}, {38, 60, false}, {0, 1, false}, {5, 0, false}}},
        {"bytes", {{0, 50, false}, {-3, 9, false}, {2, 2, false}}},
    };
    return cases;
}

void set_range(Bench& bench, const LoopCase& loop, const LoopCase::Range& range) {
    bench.arguments = {loop.mode, std::to_string(range.start), std::to_string(range.end), "20"};
}

NEURA_TEST(tier3, loops_around_requests_in_place_keep_their_checks_reads_and_exits) {
    for (const bool optimize : {true, false}) {
        const auto image = native_host(environment, optimize, "loops.nra");
        for (const auto& loop : loop_cases()) {
            Bench bench(image);
            set_range(bench, loop, loop.ranges.front());
            bench.warm();
            for (const auto& range : loop.ranges) {
                set_range(bench, loop, range);
                const auto label = std::string(loop.mode) + " from " + std::to_string(range.start) + " to " +
                                   std::to_string(range.end) + (optimize ? "" : ", not optimized");
                const auto ended = bench.compare(label);
                check_equal(!ended.result.completed, range.traps, label + " traps");
            }
            set_range(bench, loop, loop.ranges.front());
            const auto before = bench.served();
            const auto requests = bench.run(2, &bench.native, true).requests.size();
            if (native_runs()) {
                check((bench.served() - before) * 10 >= requests * 7,
                      std::string(loop.mode) + ": most requests are served in place: " + std::to_string(bench.served() - before) +
                          " of " + std::to_string(requests));
            }
        }
    }
}

NEURA_TEST(tier3, loops_around_requests_in_place_stop_inside_a_request) {
    std::atomic<bool> cancelled{false};
    for (const auto& loop : loop_cases()) {
        Bench bench(native_host(environment, true, "loops.nra"));
        set_range(bench, loop, loop.ranges.front());
        bench.warm();
        bench.prepare = [&] { cancelled = false; };
        const auto watched = [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; };
        const auto count = bench.compare(std::string(loop.mode) + ", watched", watched).requests.size();
        check(count > 1, std::string(loop.mode) + " makes requests in its loop");
        for (const std::size_t at : {std::size_t{0}, std::size_t{1}, count / 2, count - 1}) {
            const auto label = std::string(loop.mode) + ", request " + std::to_string(at);
            bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                if (request == at) cancelled = true;
                return std::nullopt;
            };
            check_equal(bench.compare(label + " cancels", watched).error, std::string("request cancelled"), label + " stops the run");
            // No service of the fixture answers with three elements.
            bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                if (request != at) return std::nullopt;
                return HostCompletion::ok(HostValue{0, {}, {word(1), word(1), word(1)}});
            };
            const auto refused = bench.compare(label + " has a refused answer");
            check(!refused.result.completed && refused.result.trap.kind == nvm::TrapKind::InvalidCompletion, label + " traps");
            bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                if (request == at) throw std::runtime_error("the service failed");
                return std::nullopt;
            };
            check_equal(bench.compare(label + " throws").error, std::string("the service failed"), label + " ends the run");
        }
    }
}

NEURA_TEST(tier3, loops_around_requests_in_place_keep_their_references_over_collections_and_limits) {
    for (const auto& loop : loop_cases()) {
        Bench bench(native_host(environment, true, "loops.nra"));
        set_range(bench, loop, loop.ranges.front());
        bench.warm();
        const auto whole = bench.compare(loop.mode);
        // A small window collects inside most requests and allocations.
        for (const std::uint64_t window : {1, 8, 40, 300}) {
            bench.compare(std::string(loop.mode) + ", window " + std::to_string(window),
                          [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
        }
        for (std::uint64_t part = 1; part <= 24; ++part) {
            const auto cells = whole.result.peak_heap_cells * part / 24 + part % 3;
            bench.compare(std::string(loop.mode) + ", " + std::to_string(cells) + " cells", [&](nvm::RunLimits& limits) {
                limits.max_heap_cells = cells;
                limits.soft_heap_window = 8;
            });
            const auto steps = whole.result.steps * part / 24 + part % 5;
            bench.compare(std::string(loop.mode) + ", " + std::to_string(steps) + " steps",
                          [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
    }
}

// --- Frames while a request is made --------------------------------------------------

// Under NEURA_TIER3_TEST_POISON_REQUESTS=1 the runs have overwritten slots.
void check_poisoned([[maybe_unused]] const std::string& label) {
#ifdef NEURA_TEST_FRAME_HOOKS
    if (std::getenv("NEURA_TIER3_TEST_POISON_REQUESTS") == nullptr || !native_runs() || nvm::tier3::verify_enabled()) return;
    check(nvm::tier3::poisoned_slots().exchange(0) != 0, label + ": slots are overwritten around requests");
#endif
}

// How the run can read `slot` of `function` from `block` on before it writes
// it: through every way on, or through every one but those of a kind.
enum class Without { Nothing, Arguments, Answers, Errors, Both };

bool read_later(const nvr::Function& function, std::uint32_t block, std::uint32_t slot, Without without) {
    const auto reads = [&](const nvr::Value& value) { return value.kind == nvr::ValueKind::Slot && value.index == slot; };
    std::vector<bool> seen(function.blocks.size());
    std::vector<std::uint32_t> work{block};
    while (!work.empty()) {
        const auto at = work.back();
        work.pop_back();
        if (seen[at]) continue;
        seen[at] = true;
        if (std::ranges::any_of(function.blocks[at].inputs, reads)) return true;
        for (const auto& exit : function.blocks[at].exits) {
            const bool request = exit.kind == nvr::ExitKind::Host;
            if (!(request && without == Without::Arguments) && std::ranges::any_of(exit.arguments, reads)) return true;
            if (std::ranges::any_of(exit.assignments, [&](const auto& a) { return reads(a.value); })) return true;
            if (std::ranges::any_of(exit.assignments, [&](const auto& a) { return a.slot == slot; })) continue;
            if (request) {
                if (slot != exit.result_slot && without != Without::Answers && without != Without::Both) work.push_back(exit.resume);
                if (slot != exit.error_slot && without != Without::Errors && without != Without::Both) work.push_back(exit.error_resume);
            } else if (exit.kind == nvr::ExitKind::Continue || exit.kind == nvr::ExitKind::State || exit.kind == nvr::ExitKind::Call) {
                if (slot != exit.result_slot) work.push_back(exit.resume);
            }
        }
    }
    return false;
}

// frames.nra with one request whose error has a way of its own: it returns a
// local that nothing else reads after the request. The library joins both ways
// of a request again before the program sees its outcome, so compiled code has
// no slot that only one of them reads.
nvr::Image with_error_way(const Environment& environment) {
    auto image = native_host(environment, true, "frames.nra", false);
    // The shape of a block that selects nothing.
    std::optional<nvr::Block> plain;
    for (const auto& function : image.functions) {
        for (const auto& block : function.blocks) {
            if (block.inputs.empty() && block.exits.size() == 1 && !plain) plain = block;
        }
    }
    check(plain.has_value(), "a block without inputs");
    for (auto& function : image.functions) {
        for (std::uint32_t b = 0; b < function.blocks.size(); ++b) {
            if (function.blocks[b].exits.size() != 1 || function.blocks[b].exits[0].kind != nvr::ExitKind::Host) continue;
            const auto exit = function.blocks[b].exits[0];
            for (std::uint32_t slot = 0; slot < function.frame_types.size(); ++slot) {
                const auto reads = [&](const nvr::Value& value) { return value.kind == nvr::ValueKind::Slot && value.index == slot; };
                const bool computed_with = std::ranges::any_of(function.blocks, [&](const auto& block) {
                    return std::ranges::any_of(block.inputs, reads);
                });
                if (function.frame_types[slot] != function.result_type || !function.more_results.empty() || !computed_with ||
                    image.types[function.result_type].kind != Kind::Signed || slot == exit.result_slot ||
                    read_later(function, b, slot, Without::Nothing)) {
                    continue;
                }
                auto way = *plain;
                nvr::Exit leave;
                leave.kind = nvr::ExitKind::Return;
                nvr::Value value;
                value.kind = nvr::ValueKind::Slot;
                value.type = function.result_type;
                value.index = slot;
                leave.arguments = {value};
                way.exits = {leave};
                function.blocks[b].exits[0].error_resume = static_cast<std::uint32_t>(function.blocks.size());
                function.blocks.push_back(way);
                return nvr::load(nvr::encode(image));
            }
        }
    }
    check(false, "a request over a local that nothing reads later");
    return image;
}

// A request reads its arguments and nothing else of a frame, so a sparse run
// leaves out every scalar that no way on from it reads
// (tier3_frame_liveness.hpp). fixtures/native-host/frames.nra has a local for
// each way on, and the runs end in every way a request can.
NEURA_TEST(tier3, a_request_needs_only_the_slots_its_ways_on_read) {
    std::atomic<bool> cancelled{false};
    for (const std::string mode : {"paths", "caller", "visited", "error way"}) {
        const bool own_way = mode == "error way";
        Bench bench(own_way ? with_error_way(environment) : native_host(environment, true, "frames.nra"));
        bench.arguments = {own_way ? "paths" : mode, "9"};
        bench.warm();
        bench.prepare = [&] { cancelled = false; };
        const auto whole = bench.compare(mode);
        const auto count = whole.requests.size();
        check(count > 1, mode + " makes requests");
        for (std::uint64_t steps = 1; steps <= whole.result.steps + 1; steps += 1 + steps / 40) {
            bench.compare(mode + ", " + std::to_string(steps) + " steps",
                          [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (std::uint64_t cells = 1; cells <= whole.result.peak_heap_cells + 1; cells += 1 + cells / 20) {
            bench.compare(mode + ", " + std::to_string(cells) + " cells",
                          [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
        bench.compare(mode + ", profiled", [](nvm::RunLimits& limits) { limits.profile = true; });
        for (std::size_t at = 0; at < count; ++at) {
            const auto label = mode + ", request " + std::to_string(at);
            const auto replaced = [&](std::function<std::optional<HostCompletion>()> answer) {
                bench.host.before = [&, answer = std::move(answer)](std::uint64_t request, const HostRequest&) {
                    return request == at ? answer() : std::nullopt;
                };
            };
            replaced([] { return HostCompletion::failed(word(7)); });
            bench.compare(label + " fails");
            replaced([] { return HostCompletion::ok(HostValue{0, {}, {word(1), word(1), word(1)}}); });
            const auto refused = bench.compare(label + " has a refused answer");
            check_equal(static_cast<int>(refused.result.trap.kind), static_cast<int>(nvm::TrapKind::InvalidCompletion),
                        label + " traps");
            replaced([&]() -> std::optional<HostCompletion> { cancelled = true; return std::nullopt; });
            check_equal(bench.compare(label + " cancels", [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; }).error,
                        std::string("request cancelled"), label + " stops the run");
            replaced([]() -> std::optional<HostCompletion> { throw std::runtime_error("the service failed"); });
            check_equal(bench.compare(label + " throws").error, std::string("the service failed"), label + " ends the run");
        }
        bench.host.before = {};
        check_poisoned(mode);
    }
}

// A callback runs over the frames that wait at the request, makes requests of
// its own, and leaves those frames as they were.
NEURA_TEST(tier3, a_callback_runs_over_frames_that_wait_at_a_request) {
    auto image = native_host(environment, true, "frames.nra");
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image has names");
    const auto visited = static_cast<std::uint32_t>(
        std::ranges::find_if(names->functions, [](const auto& name) { return name.ends_with(".visited"); }) - names->functions.begin());
    check(visited < image.functions.size(), "the callback is a function of the image");
    image.callbacks.push_back({"neura.test.visit", 1, visited});
    image = nvr::load(nvr::encode(image));
    for (const auto* mode : {"paths", "caller"}) {
        Bench bench(image);
        bench.arguments = {mode, "9"};
        int depth = 0;
        std::vector<std::uint64_t> results;
        bench.prepare = [&] { depth = 0; results.clear(); };
        bench.host.before = [&](std::uint64_t, const HostRequest& request) -> std::optional<HostCompletion> {
            if (depth >= 2) return std::nullopt;
            ++depth;
            const auto result = request.callbacks->call("neura.test.visit", 1, {word(bench.host.requests.size())});
            --depth;
            results.push_back(result ? result->bits : ~std::uint64_t{0});
            return std::nullopt;
        };
        bench.warm();
        const auto compare = [&](const std::string& label, const Adjust& adjust = {}) {
            const auto reference = bench.run(0, nullptr, false, adjust);
            const auto expected = results;
            check_same(bench.run(2, &bench.native, false, adjust), reference, label);
            check(results == expected, label + ": the callbacks' results");
            return reference;
        };
        const auto whole = compare(std::string(mode) + " with callbacks");
        check(results.size() > 8, "requests call back");
        for (std::uint64_t steps = 1; steps <= whole.result.steps + 1; steps += 1 + steps / 60) {
            compare(std::string(mode) + " with callbacks, " + std::to_string(steps) + " steps",
                    [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (const std::uint64_t window : {1, 16, 64}) {
            compare(std::string(mode) + " with callbacks, window " + std::to_string(window),
                    [&](nvm::RunLimits& limits) { limits.soft_heap_window = window; });
        }
        check_poisoned(mode);
    }
}

// The states of both images omit what no way on reads, and the verifier
// refuses each kind of slot that one does read.
NEURA_TEST(tier3, the_verifier_refuses_a_state_without_a_slot_read_after_a_request) {
    if (!native_runs() || !nvm::tier3::passes_enabled() || nvm::tier3::verify_enabled()) return;
    namespace t3 = nvm::tier3;
    std::map<std::string, std::size_t> refused;
    std::size_t omitted = 0;
    for (const auto& image : {native_host(environment, true, "frames.nra"), with_error_way(environment)}) {
        Bench bench(image);
        bench.arguments = {"paths", "9"};
        bench.warm();
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto resolved = bench.native.program(function, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            const auto* code = bench.native.native_code(*resolved.region, t3::Variant::SparseFrames);
            const auto* start = start_graph(image, code);
            if (!start) continue;
            const auto& ir = start->ir;
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), violations.empty() ? "" : violations.front());
            std::vector<bool> seen(ir.states.size());
            for (const auto& block : ir.blocks) {
                for (const auto id : block.insts) {
                    const auto s = ir.insts[id].state;
                    // The other steps write a complete frame.
                    if (s == t3::none || seen[s] || ir.states[s].caller != t3::none || !t3::detail::precommit_deopt(ir.insts[id])) {
                        continue;
                    }
                    seen[s] = true;
                    const auto& state = ir.states[s];
                    const auto& body = image.functions[state.function];
                    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot) {
                        const auto needed = [&](Without without) { return read_later(body, state.block, slot, without); };
                        if (state.slots[slot].kind == t3::StateSlot::Kind::Dead) {
                            ++omitted;
                            check(!needed(Without::Nothing), "slot " + std::to_string(slot) + " is omitted and read later");
                            continue;
                        }
                        const auto kind = image.types[body.frame_types[slot]].kind;
                        if ((kind != Kind::Bool && kind != Kind::Unsigned && kind != Kind::Signed) || !needed(Without::Nothing)) continue;
                        const char* reader = !needed(Without::Arguments) ? "the request"
                                           : !needed(Without::Answers)   ? "the answer's way on"
                                           : !needed(Without::Errors)    ? "the error's way on"
                                           : !needed(Without::Both)      ? "both ways on"
                                                                         : "neither";
                        ++refused[reader];
                        auto dropped = ir;
                        dropped.states[s].slots[slot] = {t3::StateSlot::Kind::Dead, 0};
                        dropped.states[s].flags[slot] = {};
                        const auto at = "V3: %" + std::to_string(id) + " ";
                        check(std::ranges::any_of(t3::verify(image, dropped), [&](const std::string& violation) {
                                  return violation.starts_with(at) && violation.ends_with("omits a scalar needed at its frame continuation");
                              }), "slot " + std::to_string(slot) + ", read by " + reader);
                    }
                }
            }
        }
    }
    for (const auto* reader : {"the request", "the answer's way on", "the error's way on", "both ways on"}) {
        check(refused[reader] != 0, std::string("a state has a slot read only by ") + reader);
    }
    check(omitted != 0, "a state omits a slot");
}

// --- Going on after a return, around requests ------------------------------------------------

// The callers of a call that left native code go on in it one after the
// other (State::tier3_go_on) and make requests of their own there
// (fixtures/native-host/chain.nra). A request in such a caller is answered,
// refused, cancelled, late or failed as at tier 0.
NEURA_TEST(tier3, callers_that_go_on_in_native_code_make_requests_as_the_reference_does) {
    Bench bench(native_host(environment, true, "chain.nra"));
    std::atomic<bool> cancelled{false};
    bench.prepare = [&] { cancelled = false; };
    bench.warm();
    const auto continued = [&] { return bench.native.statistics().native.continued; };
    bench.rounds = 3;
    const auto before = continued();
    const auto served = bench.served();
    const auto whole = bench.compare("no limit");
    if (native_runs()) {
        check(bench.served() > served, "requests are served in place");
        check(continued() - before > 2 * 3 * 7 / 2, "callers go on: " + std::to_string(continued() - before));
    }
    const Adjust concurrent = [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; };
    for (int i = 0; i < 3; ++i) check_same(bench.compare("concurrent collection", concurrent), whole, "the collector's mode");
    const Adjust watched = [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; };
    const auto count = whole.requests.size();
    for (std::uint64_t at = 0; at < count; ++at) {
        const auto name = " request " + std::to_string(at);
        const auto answer = [&](const std::function<void()>& act) {
            bench.host.before = [&, act](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
                if (request == at) act();
                return std::nullopt;
            };
        };
        answer([&] { cancelled = true; });
        check_equal(bench.compare("cancelled in" + name, watched).error, std::string("request cancelled"), "the run stops");
        answer([] { throw std::runtime_error("the service failed"); });
        check_equal(bench.compare("a failure in" + name).error, std::string("the service failed"), "the run fails");
        answer([] { std::fesetround(FE_UPWARD); });
        bench.compare("rounding changed in" + name);
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            return request == at ? std::optional(HostCompletion::ok(text("bytes"))) : std::nullopt;
        };
        bench.compare("a refused answer to" + name);
    }
    bench.host.before = nullptr;
    bench.rounds = 1;
    const auto one = bench.compare("one round");
    for (std::uint64_t steps = 1; steps <= one.result.steps + 1; ++steps) {
        bench.compare(std::to_string(steps) + " steps", [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    for (std::uint64_t cells = 1; cells <= one.result.peak_heap_cells + 1; cells += 1 + cells / 40) {
        bench.compare(std::to_string(cells) + " cells", [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    for (std::uint64_t handles = 1; handles <= 120; ++handles) {
        bench.compare(std::to_string(handles) + " handles", [&](nvm::RunLimits& limits) { limits.max_handles = handles; });
    }
}

// An execution that is used again starts from the image's state, whether the
// run before it ended or stopped in a caller that had gone on.
NEURA_TEST(tier3, a_reused_execution_goes_on_in_native_code) {
    Bench bench(native_host(environment, true, "chain.nra"));
    std::atomic<bool> cancelled{false};
    bench.prepare = [&] { cancelled = false; };
    bench.warm();
    nvm::ReusableRunner runner;
    const Runner reuse = [&](const nvr::Image& image, const nvm::Bindings& bindings, std::span<const std::string>,
                             const nvm::RunLimits& limits) { return runner.run(image, bindings, limits); };
    const Adjust watched = [&](nvm::RunLimits& limits) { limits.request_cancelled = &cancelled; };
    bench.rounds = 0;  // the runner passes no arguments: five rounds
    const auto reference = bench.run(0, nullptr, false, watched);
    check(reference.error.empty() && reference.requests.size() > 8, "the program ends: " + reference.error);
    for (std::uint64_t i = 0; i < 12; ++i) {
        const auto before = bench.native.statistics().native.continued;
        bench.host.before = nullptr;
        check_same(bench.run(2, &bench.native, i % 3 != 0, watched, reuse), reference, "reuse " + std::to_string(i));
        if (native_runs()) check(bench.native.statistics().native.continued > before, "the reused run goes on");
        bench.host.before = [&](std::uint64_t request, const HostRequest&) -> std::optional<HostCompletion> {
            if (request == i) cancelled = true;
            return std::nullopt;
        };
        const auto stopped = bench.run(0, nullptr, false, watched);
        check_same(bench.run(2, &bench.native, i % 3 != 0, watched, reuse), stopped, "stopped " + std::to_string(i));
    }
}

} // namespace neura::testing
