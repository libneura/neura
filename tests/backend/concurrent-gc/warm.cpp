// Run fresh VM executions against one loaded image and one tier cache.
// The measured interval includes host setup and any in-run GC telemetry.
// Loading, warmup and the harness report are outside the measured interval.
#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/tier1.hpp"
#include "nvr/format.hpp"

#include <chrono>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

#ifdef __linux__
#include <cerrno>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace neura;
using Clock = std::chrono::steady_clock;

#ifdef __linux__
// A small launcher avoids counting the Python benchmark driver's resident
// pages in the child's peak before exec. Time only fork through wait.
int measure(char** command) {
    const auto start = Clock::now();
    const auto child = fork();
    if (child == -1) throw std::runtime_error("cannot fork benchmark");
    if (child == 0) {
        execv(command[0], command);
        _exit(127);
    }
    int status = 0;
    rusage usage{};
    while (wait4(child, &status, 0, &usage) == -1) {
        if (errno != EINTR) throw std::runtime_error("cannot wait for benchmark");
    }
    const auto end = Clock::now();
    const auto ns = [](timeval t) { return t.tv_sec * 1'000'000'000LL + t.tv_usec * 1000LL; };
    std::cerr << "process: elapsed " << std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()
              << " ns, cpu " << ns(usage.ru_utime) + ns(usage.ru_stime)
              << " ns, peak RSS " << usage.ru_maxrss << " KiB\n";
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

struct Outcome {
    nvm::RunResult run;
    std::string output;
};

Outcome execute(const nvr::Image& image, nvm::RunLimits limits, std::span<const std::string> args) {
    nvm::StringSink out, err;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(out);
    nvm::StandardServices services(out, err, input, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    auto result = nvm::run(image, nvm::bind(image, registry), args, limits);
    if (!err.contents().empty()) throw std::runtime_error(err.contents());
    return {std::move(result), out.contents()};
}

// Alternate policies and successful/trapping executions in one embedding.
// Keep the cache alive across every teardown. Every VM needs fresh worker
// state, its own mark plane and the exact serial outcome.
void test_handles(const nvr::Image& image, nvm::RunLimits limits, unsigned runs) {
    limits.max_heap_cells = 7500;
    limits.gc = nvm::GCMode::Serial;
    const auto normal = execute(image, limits, {});
    const auto maximum = limits.max_handles;
    // More names than the maximum live cohort, fewer than the total
    // allocations. Sweeping must never recycle names to escape this trap.
    limits.max_handles = 5000;
    const auto trapped = execute(image, limits, {});
    if (!normal.run.completed || normal.run.status || trapped.run.completed ||
        trapped.run.trap.kind != nvm::TrapKind::HandleLimit)
        throw std::runtime_error("expected a normal and a trapping reference");
    for (unsigned i = 0; i < runs; ++i) {
        const bool fail = (i % 4) < 2;
        limits.max_handles = fail ? 5000 : maximum;
        limits.gc = (i % 2) == 0 ? nvm::GCMode::Concurrent : nvm::GCMode::Serial;
        const auto& expected = fail ? trapped : normal;
        const auto actual = execute(image, limits, {});
        const auto& a = expected.run;
        const auto& b = actual.run;
        if (a.completed != b.completed || a.status != b.status || a.steps != b.steps ||
            a.host_requests != b.host_requests || a.peak_heap_cells != b.peak_heap_cells ||
            a.peak_stack_cells != b.peak_stack_cells || expected.output != actual.output ||
            (fail && (a.trap.kind != b.trap.kind || a.trap.detail != b.trap.detail ||
                      a.trap.function != b.trap.function || a.trap.block != b.trap.block ||
                      a.trap.callers != b.trap.callers)))
            throw std::runtime_error("cross-execution state after GC policy switch");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 3) throw std::runtime_error("expected image and mode");
#ifdef __linux__
        if (std::string_view(argv[1]) == "--measure") return measure(argv + 2);
#endif
        const bool instrument = std::string_view(argv[1]) != "--no-tier-stats";
        if (!instrument) {
            if (argc < 5) throw std::runtime_error("expected image, mode and heap cells");
            ++argv;
            --argc;
        }
        std::ifstream file(argv[1], std::ios::binary);
        if (!file) throw std::runtime_error("cannot open benchmark image");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = neura::nvr::load(bytes);
        const std::string mode = argv[2];
        neura::nvm::RunLimits limits;
        neura::nvm::TierCache cache(image);
        limits.tier_cache = &cache;
        if (mode == "test-handles") {
            test_handles(image, limits, 64);
            limits.tier = 0;
            limits.tier_cache = nullptr;
            test_handles(image, limits, 4);
            return 0;
        }
        if (argc < 4 || (mode != "auto" && mode != "serial" && mode != "concurrent"))
            throw std::runtime_error("expected auto, serial or concurrent and heap cells");
        limits.gc = mode == "auto" ? neura::nvm::GCMode::Auto :
                    mode == "concurrent" ? neura::nvm::GCMode::Concurrent : neura::nvm::GCMode::Serial;
        limits.max_heap_cells = std::stoull(argv[3]);
        const std::vector<std::string> args(argv + 4, argv + argc);
        const auto warmup = execute(image, limits, args);
        if (!warmup.run.completed || warmup.run.status != 0) throw std::runtime_error("warmup failed");
        const auto cpu = std::clock();
        const auto start = Clock::now();
        neura::nvm::TierTimes times(start);
        if (instrument) limits.tier_times = &times;
        const auto sample = execute(image, limits, args);
        const auto end = Clock::now();
        const auto ticks = std::clock() - cpu;
        if (!sample.run.completed || sample.run.status != 0 || sample.output != warmup.output ||
            sample.run.steps != warmup.run.steps || sample.run.host_requests != warmup.run.host_requests)
            throw std::runtime_error("warm execution differs from warmup");
        std::cout << sample.output;
        if (instrument) std::cerr << times.describe(end);
        std::cerr << "warm: elapsed " << std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()
                  << " ns, cpu " << static_cast<long long>(ticks * (1e9 / CLOCKS_PER_SEC)) << " ns\n"
                  << "stats: steps " << sample.run.steps << ", peak heap cells " << sample.run.peak_heap_cells
                  << ", host requests " << sample.run.host_requests << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
