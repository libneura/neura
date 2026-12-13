#include "parallel_trace_reference.hpp"

#include "nvm/machine.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <limits>

namespace neura::nvm::parallel_trace::reference {
namespace {

constexpr auto max_clock = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
constexpr std::uint64_t max_step_profile = 10'000'000;
constexpr std::size_t max_event_profile = 8192;
constexpr std::size_t max_image = std::size_t{8} << 20;

nvr::Image load(std::span<const std::uint8_t> bytes, Profile profile) {
    if (profile.max_steps == 0 || profile.max_steps > max_step_profile || profile.max_events > max_event_profile) {
        throw Error(Failure::unsupported, "unsupported reference trace budget");
    }
    nvr::LoadLimits load_limits;
    load_limits.max_image_bytes = max_image;
    auto image = nvr::load(bytes, load_limits);
    if (!image.transferable_layouts || !image.callbacks.empty() || image.native_library || image.imports.size() != 1) {
        throw Error(Failure::unsupported, "expected a scoped image with one synchronous clock import");
    }
    const auto& import = image.imports.front();
    if (import.name != "neura.clock.monotonic" || import.interface_version != 1 ||
        !import.parameter_types.empty() ||
        image.types.at(import.success_type) != nvr::Type{nvr::TypeKind::Signed, 64} ||
        image.types.at(import.error_type) != nvr::Type{nvr::TypeKind::Unsigned, 32}) {
        throw Error(Failure::unsupported, "unsupported reference trace import signature");
    }
    return image;
}

Manifest manifest(std::span<const std::uint8_t> bytes, Profile profile) {
    util::Sha256 hash;
    // Version the fixed reference scheduling/typed payload policy together.
    // This is only a same-build experiment, not a stable compatibility ID.
    hash.update("NVM reference trace profile: clock-v1 FIFO tier0 quantum16 tasks16 steps=");
    hash.update(std::to_string(profile.max_steps));
    hash.update("\n");
    hash.update(bytes);
    return hash.finish();
}

RunLimits limits(Profile profile) {
    RunLimits out;
    out.max_steps = profile.max_steps;
    out.max_tasks = 16;
    out.task_quantum = 16;
    out.tier = 0;
    return out;
}

Operation intent_of(const nvm::Event& event, std::uint64_t ordinal) {
    if (event.kind != nvm::Event::Kind::HostRequest || event.overlapping || event.started ||
        event.request.import != 0 || !event.request.arguments.empty() || event.request.sequence != ordinal) {
        throw Error(Failure::unsupported, "unsupported host boundary (requires a synchronous scalar observation)");
    }
    // Task and request IDs are those of the same deterministic reference
    // schedule. Site 1 is this profile's sole import; this is not a source
    // location or an ID that can follow a parallel schedule.
    return {event.task, 1, ordinal, event.request.import, event.tick, 0, Kind::intent, 0};
}

Operation answer_of(Operation op) {
    op.kind = Kind::answer;
    op.phase = 1;
    return op;
}

bool legal_clock(std::uint64_t value, const void*) noexcept {
    return value <= max_clock;
}

std::optional<std::uint64_t> outcome_of(const nvm::Event& event) {
    if (event.kind == nvm::Event::Kind::Completed) return static_cast<std::uint32_t>(event.status);
    if (event.kind == nvm::Event::Kind::Trapped && event.trap.kind == TrapKind::StepLimit) return step_limit;
    if (event.kind == nvm::Event::Kind::HostRequest) return std::nullopt;
    throw Error(Failure::unsupported, "unsupported terminal trap, timer, or asynchronous host event");
}

void require(const GateDecision& decision, GateStatus expected) {
    if (decision.status != expected) {
        throw Error(Failure::diverged, "reference trace diverged at event " + std::to_string(decision.sequence) +
            " (gate status " + std::to_string(static_cast<unsigned>(decision.status)) + ")");
    }
}

HostCompletion clock_answer(std::uint64_t value) {
    return HostCompletion::ok(HostValue{value, {}, {}});
}

} // namespace

Recorded record(std::span<const std::uint8_t> bytes, Profile profile, std::span<const std::uint64_t> clock) {
    const auto image = load(bytes, profile);
    Execution run(image, std::span<const std::string>{}, limits(profile));
    Journal journal(manifest(bytes, profile), profile.max_events);
    std::uint64_t ordinal = 0;
    for (;;) {
        const auto event = run.advance();
        if (const auto outcome = outcome_of(event)) {
            if (ordinal != clock.size() || !journal.finish(*outcome)) {
                journal.mark_incomplete();
                throw Error(Failure::incomplete, "unused reference observations or incomplete trace");
            }
            return {{*outcome, run.steps(), ordinal, run.peak_tasks()}, journal.encode()};
        }
        const auto intent = intent_of(event, ordinal);
        auto request = journal.reserve();
        auto response = journal.reserve();
        if (!request || !response || ordinal >= clock.size()) {
            journal.mark_incomplete();
            throw Error(Failure::incomplete, "reference observation missing or trace capacity exhausted");
        }
        auto answer = answer_of(intent);
        answer.result = clock[static_cast<std::size_t>(ordinal)];
        if (!legal_clock(answer.result, nullptr)) {
            journal.mark_incomplete();
            throw Error(Failure::unsupported, "nonrepresentable clock response");
        }
        // advance() reaches but does not answer the host boundary. Make
        // capacity and type checks before publishing any observation to the
        // execution. No separate thread can retire or publish this journal.
        if (!request->commit([&]() noexcept { return intent; }) ||
            !response->commit([&]() noexcept { return answer; })) {
            journal.mark_incomplete();
            throw Error(Failure::incomplete, "reference observation abandoned");
        }
        run.complete(clock_answer(answer.result));
        ++ordinal;
    }
}

Report replay(std::span<const std::uint8_t> bytes, Profile profile, std::span<const std::uint8_t> encoded) {
    const auto image = load(bytes, profile);
    Gate gate(encoded, manifest(bytes, profile), profile.max_events);
    Execution run(image, std::span<const std::string>{}, limits(profile));
    std::uint64_t ordinal = 0;
    for (;;) {
        const auto event = run.advance();
        if (const auto outcome = outcome_of(event)) {
            require(gate.finish(*outcome), GateStatus::complete);
            return {*outcome, run.steps(), ordinal, run.peak_tasks()};
        }
        const auto intent = intent_of(event, ordinal);
        // A separately parked task is a divergence here: the adapter runs
        // the exact FIFO reference execution, not a v5 parallel scheduler.
        require(gate.commit(intent), GateStatus::committed);
        const auto answer = gate.observe(answer_of(intent), legal_clock, nullptr);
        require(answer, GateStatus::committed);
        run.complete(clock_answer(*answer.observation));
        ++ordinal;
    }
}

} // namespace neura::nvm::parallel_trace::reference
