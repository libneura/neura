// Build tests/concurrency/replay/reference-clock.nra with neura build and pass
// its .nvr to this test. For overlap coverage, pass reference-sleep.nvr too.
// Link with neura_nvm and neura_hash. No live provider.
#include "nvm/parallel_trace_reference.hpp"
#include "nvr/format.hpp"

#include <algorithm>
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

std::vector<std::uint8_t> read_image(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    return {(std::istreambuf_iterator<char>(stream)), {}};
}

void check_overlap(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 9};
    const auto recorded = ref::record_overlap(image, profile);
    check(recorded.report.requests == 3 && recorded.report.peak_pending == 2 &&
          recorded.report.outcome == 11, "both children really park and observe Cancelled");
    check(ref::replay_overlap(image, profile, recorded.bytes) == recorded.report, "overlap replay");
    check(ref::record_overlap(image, profile).bytes == recorded.bytes, "overlap capture byte stability");
    const auto concurrent = ref::record_overlap_scalar_pairs(image, profile);
    check(concurrent.workers_started == 2 && concurrent.workers_stopped == 2 &&
          concurrent.committed_both > 0, "recording committed ordinary scoped tasks from real worker pairs");
    check(concurrent.capture.bytes == recorded.bytes, "workers changed the host effect trace");
    const auto workerless = ref::replay_overlap(image, profile, concurrent.capture.bytes);
    check(workerless.scheduler_events > 0 && workerless == concurrent.capture.report &&
          workerless == recorded.report, "workers changed logical scheduler events or accounting");
    expect(ref::Failure::incomplete, [&] { ref::record_overlap_scalar_pairs(image, {100'000, 8}); });
    std::cout << "scalar replay: " << concurrent.committed_both << " completed scalar pairs, "
              << workerless.scheduler_events << " identical logical events; host record byte-identical\n";
    expect(ref::Failure::incomplete, [&] { ref::record_overlap(image, {100'000, 8}); });
    expect(ref::Failure::incomplete, [&] { ref::record_overlap(image, {1, 9}); });

    // Re-encode a structurally valid capture with bad cancellation answers.
    // The envelope's eight-byte prefix precedes the profile manifest.
    trace::Manifest manifest;
    std::copy_n(recorded.bytes.begin() + 8, manifest.size(), manifest.begin());
    const auto capture = trace::decode(recorded.bytes, manifest, profile.max_events);
    unsigned cancels = 0, pending = 0;
    trace::Journal malformed(manifest, profile.max_events);
    for (const auto& event : capture.events) {
        auto op = event.operation;
        if (op.kind == trace::Kind::intent && op.site == 2) ++pending;
        if (op.kind == trace::Kind::resolve) ++cancels;
        if (op.kind == trace::Kind::shared) check(pending == 2 && cancels == 0, "deadline follows both submissions");
        if (op.kind == trace::Kind::answer && op.site == 2) {
            check(cancels == 2, "both VM cancel notices precede first virtual delivery");
            op.result = 0;
        }
        auto ticket = malformed.reserve();
        check(ticket && ticket->commit([&]() noexcept { return op; }), "build malformed journal");
    }
    check(malformed.finish(recorded.report.outcome), "marshal invalid typed answer");
    expect(ref::Failure::diverged, [&] { ref::replay_overlap(image, profile, malformed.encode()); });
    auto truncated = recorded.bytes;
    truncated.pop_back();
    try {
        (void)ref::replay_overlap(image, profile, truncated);
        check(false, "truncated trace accepted");
    } catch (const trace::InvalidCapture&) {}
    auto changed = neura::nvr::load(image);
    const auto sleep = std::ranges::find(changed.imports, "neura.clock.sleep", &neura::nvr::Import::name);
    check(sleep != changed.imports.end(), "fixture sleep import");
    ++sleep->interface_version;
    expect(ref::Failure::unsupported, [&] { ref::record_overlap(neura::nvr::encode(changed), profile); });
    std::cout << "overlap: " << recorded.report.peak_pending << " simultaneous sleeps, "
              << cancels << " cancellation notices, status " << recorded.report.outcome << '\n';
}

int main(int argc, char** argv) {
    check(argc == 2 || argc == 3, "pass the compiled scoped clock and optional sleep fixtures");
    const auto bytes = read_image(argv[1]);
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
    expect(ref::Failure::unsupported, [&] { ref::record_overlap_scalar_pairs(bytes, profile); });
    if (argc == 3) check_overlap(argv[2]);
}
