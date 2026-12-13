// Build tests/concurrency/replay/reference-clock.nra with neura build and pass
// its .nvr to this test. Link with neura_nvm and neura_hash. No live provider.
#include "nvm/parallel_trace_reference.hpp"
#include "nvr/format.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>

namespace trace = neura::nvm::parallel_trace;
namespace ref = trace::reference;

void check(bool pass, const char* what) {
    if (!pass) {
        std::cerr << what << '\n';
        std::abort();
    }
}

template<typename F>
void expect(ref::Failure expected, F fn) {
    try {
        fn();
    } catch (const ref::Error& error) {
        check(error.kind == expected, error.what());
        return;
    }
    check(false, "expected reference adapter failure");
}

int main(int argc, char** argv) {
    check(argc == 2, "pass the compiled scoped clock fixture");
    std::ifstream stream(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(stream)), {});
    check(!bytes.empty(), "fixture image");
    const ref::Profile profile{100'000, 6};
    const std::array<std::uint64_t, 3> observations{19, 23, 37};

    const auto captured = ref::record(bytes, profile, observations);
    check(captured.report.requests == 3 && captured.report.outcome == 37 && captured.report.peak_tasks == 3, "both children observed and root used virtual clock");
    const auto replayed = ref::replay(bytes, profile, captured.bytes);
    check(replayed == captured.report, "scope and scalar replay succeeded");
    check(ref::record(bytes, profile, observations).bytes == captured.bytes, "repeat reference capture uses stable identities");
    const auto changed_clock = ref::record(bytes, profile, std::array<std::uint64_t, 3>{17, 19, 41});
    check(ref::replay(bytes, profile, changed_clock.bytes).outcome == 41, "new virtual clock controls program result");

    expect(ref::Failure::incomplete, [&] { ref::record(bytes, {100'000, 5}, observations); });
    expect(ref::Failure::incomplete, [&] { ref::record(bytes, profile, std::span(observations).first(2)); });
    expect(ref::Failure::unsupported, [&] {
        ref::record(bytes, profile, std::array<std::uint64_t, 3>{19, 23, std::numeric_limits<std::uint64_t>::max()});
    });
    auto unknown = neura::nvr::load(bytes);
    unknown.imports.at(0).name = "neura.unknown.not-supported";
    expect(ref::Failure::unsupported, [&] { ref::record(neura::nvr::encode(unknown), profile, observations); });

    bool incompatible = false;
    try {
        (void)ref::replay(bytes, {100'001, 6}, captured.bytes);
    } catch (const trace::InvalidCapture&) {
        incompatible = true;
    }
    check(incompatible, "cannot replay under a changed step limit");

    // Locate a step bound after at least one real host boundary, before
    // completion. This avoids coupling the fixture to compiler block counts.
    std::optional<std::uint64_t> interrupted_at;
    for (auto step = captured.report.steps / 2; step < captured.report.steps; ++step) {
        for (unsigned supplied : {1, 2, 3}) {
            try {
                const auto interrupted = ref::record(bytes, {step, 6}, std::span(observations).first(supplied));
                if (interrupted.report.outcome != ref::step_limit) continue;
                check(interrupted.report.requests == supplied, "step trap followed real observations");
                check(ref::replay(bytes, {step, 6}, interrupted.bytes) == interrupted.report, "step-limit replay");
                interrupted_at = step;
                break;
            } catch (const ref::Error& error) {
                check(error.kind == ref::Failure::incomplete, "known record failure while searching bounded limit");
            }
        }
        if (interrupted_at) break;
    }
    check(interrupted_at.has_value(), "hit step limit after at least one request");
    std::cout << "scoped reference runs: " << replayed.requests << " observations, status " << replayed.outcome
              << ", " << replayed.steps << " steps; replayed step trap at budget " << *interrupted_at << '\n';
}
