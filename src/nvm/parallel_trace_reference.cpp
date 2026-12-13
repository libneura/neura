#include "parallel_trace_reference.hpp"

#include "nvm/machine.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <limits>

namespace neura::nvm::parallel_trace::reference {
namespace {

constexpr auto max_clock = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
constexpr std::uint64_t max_step_profile = 10'000'000;
constexpr std::size_t max_event_profile = 8192;
constexpr std::size_t max_image = std::size_t{8} << 20;

nvr::Image load(std::span<const std::uint8_t> bytes, Profile profile, bool overlap = false) {
    if (profile.max_steps == 0 || profile.max_steps > max_step_profile || profile.max_events > max_event_profile) {
        throw Error(Failure::unsupported, "unsupported reference trace budget");
    }
    if (profile.overlap_quantum == 0 || profile.overlap_quantum > (profile.authority_gc_fixture ? 32U : 16U) || profile.overlap_variant > 7 ||
        (!overlap && (profile.overlap_quantum != 1 || profile.overlap_variant != 0 || profile.archive_task_events)) ||
        (profile.wide_scalar_fixture && !profile.archive_task_events) ||
        (profile.archive_channel_commits && (!overlap || !profile.wide_scalar_fixture)) ||
        (profile.archive_select_commits && !profile.archive_channel_commits) ||
        (profile.archive_parked_selects && !profile.archive_select_commits) ||
        (profile.authority_gc_fixture && !profile.archive_parked_selects)) {
        throw Error(Failure::unsupported, "unsupported overlap fixture variation");
    }
    nvr::LoadLimits load_limits;
    load_limits.max_image_bytes = max_image;
    auto image = nvr::load(bytes, load_limits);
    if (!image.transferable_layouts || !image.callbacks.empty() || image.native_library || image.imports.size() != (overlap ? 2U : 1U)) {
        throw Error(Failure::unsupported, "unsupported scoped reference trace image profile");
    }
    constexpr nvr::Type sint{nvr::TypeKind::Signed, 64};
    constexpr nvr::Type uint{nvr::TypeKind::Unsigned, 32};
    bool monotonic = false;
    bool sleep = false;
    for (const auto& import : image.imports) {
        const bool error_matches = image.types.at(import.error_type) == uint;
        if (import.name == "neura.clock.monotonic" && import.interface_version == 1 &&
            import.parameter_types.empty() && image.types.at(import.success_type) == sint &&
            error_matches && !monotonic) {
            monotonic = true;
        } else if (overlap && import.name == "neura.clock.sleep" && import.interface_version == 2 &&
                   import.parameter_types.size() == 1 && image.types.at(import.parameter_types[0]) == sint &&
                   image.types.at(import.success_type) == nvr::Type{nvr::TypeKind::Void} && error_matches && !sleep) {
            sleep = true;
        } else {
            throw Error(Failure::unsupported, "unsupported reference trace import signature");
        }
    }
    if (!monotonic || overlap != sleep) throw Error(Failure::unsupported, "missing clock or sleep interface");
    if (profile.authority_gc_fixture) {
        for (const auto& function : image.functions)
            for (const auto& block : function.blocks)
                for (const auto& exit : block.exits)
                    if (exit.operation == nvr::StateOp::RegisterSoftCell)
                        throw Error(Failure::unsupported, "observable soft-reference collection is not virtualized");
    }
    return image;
}

Manifest manifest(std::span<const std::uint8_t> bytes, Profile profile, bool overlap = false) {
    util::Sha256 hash;
    // Version the fixed reference scheduling/typed payload policy together.
    // This is only a same-build experiment, not a stable compatibility ID.
    hash.update(overlap ? "NVM reference trace profile: sleep-v2 two-pending FIFO tier0 quantum1 tasks16 steps=" :
                         "NVM reference trace profile: clock-v1 FIFO tier0 quantum16 tasks16 steps=");
    hash.update(std::to_string(profile.max_steps));
    hash.update("\n");
    // The default profile retains its original manifest domain. Bind
    // every non-default scheduling or input choice before hashing the image.
    if (overlap && (profile.overlap_quantum != 1 || profile.overlap_variant != 0)) {
        hash.update("variant=");
        hash.update(std::to_string(profile.overlap_variant));
        hash.update(";quantum=");
        hash.update(std::to_string(profile.overlap_quantum));
        hash.update("\n");
    }
    if (profile.archive_task_events) hash.update("typed-authoritative-task-events-v1\n");
    if (profile.wide_scalar_fixture) hash.update("wide-scalar-fixture-v1\n");
    if (profile.archive_channel_commits) hash.update("scalar-channel-commits-v1\n");
    if (profile.archive_select_commits) hash.update("immediate-buffered-select-v1\n");
    if (profile.archive_parked_selects) hash.update("ordinary-parked-select-v1\n");
    if (profile.authority_gc_fixture) hash.update("ordinary-authority-gc-v1; max-heap-cells=2400\n");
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
            return {{*outcome, run.steps(), ordinal, run.peak_tasks(), run.peak_pending_requests()}, journal.encode()};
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
            return {*outcome, run.steps(), ordinal, run.peak_tasks(), run.peak_pending_requests()};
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

namespace {
constexpr unsigned overlap_events = 9;
constexpr std::uint64_t cancelled_code = 15;
constexpr std::uint64_t max_virtual_time = 60'000'000'000;

// Each fixture can contain exactly two outstanding sleep operations. The
// logical key is the origin task + request ordinal, not an address or FD.
struct Sleep {
    std::uint64_t task = 0;
    std::uint64_t sequence = 0;
    std::uint64_t import = 0;
    std::uint64_t duration = 0;
    bool cancelled = false;
    bool delivered = false;
};

std::optional<SchedulerEvent> archive_kind(TaskEvent::Kind kind) {
    using Local = TaskEvent::Kind;
    switch (kind) {
    case Local::Spawn: return SchedulerEvent::spawn;
    case Local::Start: return SchedulerEvent::start;
    case Local::Park: return SchedulerEvent::park;
    case Local::Wake: return SchedulerEvent::wake;
    case Local::Finish: return SchedulerEvent::finish;
    case Local::Cancel: return SchedulerEvent::cancel_scope;
    case Local::DeadlineExpired: return SchedulerEvent::deadline;
    case Local::Send:
    case Local::Receive:
    case Local::Close:
    case Local::HostRequest:
    case Local::HostCompletion:
        // Adapter host records already cover the virtual provider boundaries.
        // Channel events are digest evidence only, not trace semantics.
        return std::nullopt;
    }
    throw Error(Failure::unsupported, "unknown scheduler observer event");
}

// The callback runs synchronously in the authoritative dispatcher, not in
// scalar helpers. Omitted events still contribute to same-build evidence.
template<typename Sink>
class SchedulerObserver final : public TaskObserver {
public:
    SchedulerObserver(bool archive, Sink& sink) : archive_(archive), sink_(sink) {}

    void event(const TaskEvent& event) override {
        number(static_cast<unsigned>(event.kind));
        number(event.tick);
        number(event.task);
        number(event.other);
        number(event.detail.size());
        digest.update(event.detail);
        number(event.where.size());
        digest.update(event.where);
        ++count;
        if (!archive_) return;
        if (const auto kind = archive_kind(event.kind)) {
            // Other identifies the child (spawn) or scope/timer (cancel or
            // deadline), not a pointer or worker. No payload for lifecycle.
            sink_(Operation{event.task, static_cast<std::uint64_t>(*kind), archived, event.other, event.tick,
                            0, Kind::scheduler, 0});
            ++archived;
        }
    }

    util::Sha256 digest;
    std::uint64_t count = 0;
    std::uint64_t archived = 0;

private:
    bool archive_;
    Sink& sink_;

    void number(std::uint64_t value) {
        std::array<std::uint8_t, 8> bytes;
        for (auto& byte : bytes) {
            byte = static_cast<std::uint8_t>(value);
            value >>= 8;
        }
        digest.update(bytes);
    }
};

template<typename Sink>
class ScalarChannelObserver final : public ChannelCommitObserver {
public:
    ScalarChannelObserver(Sink& sink, bool allow_select, bool allow_park)
        : sink_(sink), allow_select_(allow_select), allow_park_(allow_park) {}
    bool allows_parked_select() const override { return allow_park_; }
    void parked_select(const ParkedSelectCommit& event) override {
        using Stage = ParkedSelectCommit::Stage;
        if (!allow_park_ || event.tick > UINT32_MAX || event.right_channel > UINT32_MAX ||
            event.left_channel == event.right_channel || event.arm > 1) {
            throw Error(Failure::unsupported, "unrepresented parked select commitment");
        }
        if ((event.stage == Stage::Registered && registrations != 0) ||
            (event.stage != Stage::Registered && (registrations != 1 || selections != 0))) {
            throw Error(Failure::unsupported, "parked select profile supports only one registered selection");
        }
        const auto phase = static_cast<std::uint8_t>(event.stage);
        const auto outcome = event.stage == Stage::Registered ? 0U : event.stage == Stage::Delivered ? 1U : 2U;
        sink_(Operation{event.task, event.arm, event.generation, event.left_channel,
                        (event.tick << 32) | event.right_channel, outcome, Kind::select_commit, phase});
        if (event.stage == Stage::Registered) ++registrations;
        else ++selections;
    }
    bool allows_immediate_select() const override { return allow_select_ && !allow_park_; }
    void selected(std::uint64_t tick, std::uint64_t task, std::uint32_t arm,
                  std::uint64_t winner, std::uint64_t loser) override {
        if (!allow_select_ || tick > UINT32_MAX || loser > UINT32_MAX || arm > 1 || winner == loser)
            throw Error(Failure::unsupported, "unrepresented committed select");
        sink_(Operation{task, arm, selections++, winner, (tick << 32) | loser, 1, Kind::select_commit, 0});
    }
    void committed(const ChannelCommit& event) override {
        using Local = ChannelCommit::Kind;
        ChannelEvent type;
        switch (event.kind) {
        case Local::BufferedSend: type = ChannelEvent::buffered_send; break;
        case Local::BufferedReceive: type = ChannelEvent::buffered_receive; break;
        case Local::HandOffSend: type = ChannelEvent::handoff_send; break;
        case Local::HandOffReceive: type = ChannelEvent::handoff_receive; break;
        case Local::CancelledSend: type = ChannelEvent::cancelled_send; break;
        case Local::CancelledReceive: type = ChannelEvent::cancelled_receive; break;
        case Local::Unsupported:
            throw Error(Failure::unsupported, "unrepresented channel transfer type");
        default: throw Error(Failure::unsupported, "unknown channel transfer");
        }
        const auto peer = event.peer == UINT64_MAX ? UINT32_MAX : event.peer;
        if (event.tick > UINT32_MAX || event.task >= UINT32_MAX || peer > UINT32_MAX ||
            (peer == UINT32_MAX && event.peer != UINT64_MAX))
            throw Error(Failure::unsupported, "channel observation exceeds bounded IDs");
        sink_(Operation{event.task, static_cast<std::uint64_t>(type), count, event.channel,
                        (event.tick << 32) | peer, event.value, Kind::channel_commit, 0});
        ++count;
    }
    std::uint64_t count = 0, selections = 0, registrations = 0;
private:
    Sink& sink_;
    const bool allow_select_;
    const bool allow_park_;
};

template<typename Observe>
Report overlap_run(const nvr::Image& image, Profile profile, Observe observe,
                   ScalarPairEvidence* pairs = nullptr) {
    SchedulerObserver observer(profile.archive_task_events, observe);
    ScalarChannelObserver channels(observe, profile.archive_select_commits, profile.archive_parked_selects);
    auto run_limits = limits(profile);
    run_limits.max_pending_requests = 2;
    if (profile.authority_gc_fixture) run_limits.max_heap_cells = 2400;
    run_limits.task_quantum = profile.overlap_quantum;
    run_limits.jit = jit::Mode::Off;
    run_limits.observer = &observer;
    if (profile.archive_channel_commits) run_limits.channel_commit_observer = &channels;
    run_limits.scalar_pair_evidence = pairs;
    std::vector<std::uint8_t> modes;
    for (const auto& import : image.imports) modes.push_back(import.name == "neura.clock.sleep" ? 2 : 0);
    run_limits.host_modes = &modes;
    const std::array<std::string, 8> arguments{
        profile.overlap_variant & 1U ? "1" : "0",
        profile.overlap_variant & 2U ? "1" : "0",
        profile.overlap_variant & 4U ? "1" : "0",
        "wide",
        "channels",
        "select",
        "parked",
        "gc-pressure",
    };
    const auto args = std::span(arguments).first(profile.authority_gc_fixture ? 8 : profile.archive_parked_selects ? 7 : profile.archive_select_commits ? 6 : profile.archive_channel_commits ? 5 :
        profile.wide_scalar_fixture ? 4 : profile.overlap_variant ? 3 : 0);
    Execution run(image, args, run_limits);
    std::array<Sleep, 2> sleeps{};
    unsigned submitted = 0, delivered = 0;
    std::uint64_t sequence = 0;
    bool initial_clock = false, expired = false;
    for (;;) {
        const auto event = run.advance();
        switch (event.kind) {
        case nvm::Event::Kind::HostRequest: {
            const auto& req = event.request;
            if (event.started || req.sequence != sequence || req.import >= modes.size()) {
                throw Error(Failure::unsupported, "unsupported started or misidentified request");
            }
            if (modes[req.import] == 0) {
                if (initial_clock || submitted != 0 || event.overlapping || !req.arguments.empty() || event.task != 0) {
                    throw Error(Failure::unsupported, "expected root clock read before both sleeps");
                }
                const Operation intent{event.task, 1, sequence, req.import, event.tick, 0, Kind::intent, 0};
                observe(intent);
                auto answer = answer_of(intent); // initial virtual time is exactly zero
                run.complete(clock_answer(observe(answer)));
                initial_clock = true;
            } else {
                if (!initial_clock || expired || !event.overlapping || submitted == sleeps.size() ||
                    req.arguments.size() != 1 || event.task == 0 ||
                    (submitted && event.task == sleeps[0].task)) {
                    throw Error(Failure::unsupported, "requires exactly two overlapping child sleeps");
                }
                const auto& arg = req.arguments[0];
                if (arg.bits == 0 || arg.bits > max_virtual_time || !arg.elements.empty() || !arg.bytes.empty()) {
                    throw Error(Failure::unsupported, "unrepresentable virtual sleep duration");
                }
                observe(Operation{event.task, 2, sequence, req.import, arg.bits, event.tick, Kind::intent, 0});
                sleeps[submitted++] = {event.task, sequence, req.import, arg.bits};
            }
            ++sequence;
            break;
        }
        case nvm::Event::Kind::Cancel: {
            const auto found = std::ranges::find(sleeps, event.sequence, &Sleep::sequence);
            if (!expired || found == sleeps.end() || found->cancelled || found->delivered) {
                throw Error(Failure::unsupported, "unexpected or duplicate virtual cancel notice");
            }
            observe(Operation{found->task, 2, found->sequence, found->import, event.tick, 0, Kind::resolve, 1});
            found->cancelled = true;
            break;
        }
        case nvm::Event::Kind::Poll:
        case nvm::Event::Kind::Waiting: {
            if (expired) {
                if (event.timer) throw Error(Failure::unsupported, "second virtual timer is unsupported");
                bool progressed = false;
                // One virtual delivery per driver boundary, in request order.
                for (auto& sleep : sleeps) {
                    if (!sleep.cancelled || sleep.delivered) continue;
                    const auto code = observe(Operation{sleep.task, 2, sleep.sequence, sleep.import,
                                                         event.tick, cancelled_code, Kind::answer, 2});
                    run.deliver(sleep.sequence, HostCompletion::failed(HostValue{code, {}, {}}));
                    sleep.delivered = true;
                    ++delivered;
                    progressed = true;
                    break;
                }
                if (event.kind == nvm::Event::Kind::Waiting && !progressed) {
                    throw Error(Failure::incomplete, "waiting without a recorded legal virtual completion");
                }
            } else if (event.kind == nvm::Event::Kind::Waiting) {
                // Expire the advertised scope deadline, only after both
                // sleeps parked and before either sleep could succeed.
                if (submitted != sleeps.size() || !event.timer || event.deadline <= 0 ||
                    static_cast<std::uint64_t>(event.deadline) >= std::min(sleeps[0].duration, sleeps[1].duration)) {
                    throw Error(Failure::unsupported, "expected one scope deadline before both sleep wake times");
                }
                const auto when = static_cast<std::uint64_t>(event.deadline);
                observe(Operation{0, 3, 0, 0, event.tick, when, Kind::shared, 0});
                if (run.advance_clock(event.deadline) == 0) {
                    throw Error(Failure::incomplete, "virtual clock advance expired no deadline");
                }
                expired = true;
            }
            break;
        }
        case nvm::Event::Kind::Trapped:
        case nvm::Event::Kind::Completed:
            if (!expired || submitted != sleeps.size() || delivered != submitted) {
                const std::string outcome = event.kind == nvm::Event::Kind::Trapped
                    ? std::string(describe(event.trap.kind)) : std::to_string(event.status);
                throw Error(Failure::incomplete, "execution ended before both virtual outcomes were delivered: " +
                    outcome + " at step " + std::to_string(run.steps()));
            }
            if (profile.archive_parked_selects && (channels.registrations != 1 || channels.selections != 1)) {
                throw Error(Failure::incomplete, "run ended without a completed parked select");
            }
            if (const auto outcome = outcome_of(event)) {
                return {*outcome, run.steps(), sequence, run.peak_tasks(), run.peak_pending_requests(),
                        observer.count, observer.digest.finish(), observer.archived, channels.count, channels.selections, channels.registrations};
            }
            throw Error(Failure::unsupported, "unsupported overlap terminal outcome");
        }
    }
}

bool equals_observation(std::uint64_t value, const void* expected) noexcept {
    return value == *static_cast<const std::uint64_t*>(expected);
}

Recorded record_overlap_impl(std::span<const std::uint8_t> bytes, Profile profile, ScalarPairEvidence* pairs) {
    const auto image = load(bytes, profile, true);
    Journal journal(manifest(bytes, profile, true), profile.max_events);
    // Pre-reserve the whole supported budget before running. In the typed
    // profile a callback runs after its authoritative transition; it must
    // always have a preallocated slot or discard this private capture.
    const auto budget = profile.archive_task_events ? profile.max_events : overlap_events;
    std::vector<Journal::Ticket> credits;
    credits.reserve(budget);
    if (budget < overlap_events) {
        throw Error(Failure::incomplete, "not enough capacity for minimum overlap records");
    }
    for (std::size_t index = 0; index < budget; ++index) {
        auto ticket = journal.reserve();
        if (!ticket) {
            journal.mark_incomplete();
            throw Error(Failure::incomplete, "not enough trace capacity for both submission-to-cancellation lifetimes");
        }
        credits.push_back(std::move(*ticket));
    }
    unsigned count = 0;
    Report report{};
    try {
        report = overlap_run(image, profile, [&](const Operation& op) {
            if (count == credits.size() || !credits[count++].commit([&]() noexcept { return op; })) {
                throw Error(Failure::incomplete, "overlap event budget exhausted");
            }
            return op.result;
        }, pairs);
    } catch (const std::invalid_argument& error) {
        throw Error(Failure::unsupported, error.what());
    }
    credits.clear(); // Return unused pre-reserved records before sealing.
    if (!journal.finish(report.outcome)) throw Error(Failure::incomplete, "overlap events left incomplete");
    return {report, journal.encode()};
}

} // namespace

Recorded record_overlap(std::span<const std::uint8_t> bytes, Profile profile) {
    return record_overlap_impl(bytes, profile, nullptr);
}

ScalarPairCapture record_overlap_scalar_pairs(std::span<const std::uint8_t> bytes, Profile profile) {
    ScalarPairEvidence evidence;
    Recorded capture;
    try {
        capture = record_overlap_impl(bytes, profile, &evidence);
    } catch (const std::invalid_argument&) {
        throw Error(Failure::unsupported, "scalar-pair recording requires the explicit native Tier 0 profile");
    }
    if (!evidence.pairs || !evidence.both_committed_pairs ||
        evidence.workers_started != 2 || evidence.workers_stopped != 2) {
        throw Error(Failure::unsupported, "scalar-pair recording did not commit both candidates with a joined worker pair: " +
            std::to_string(evidence.pairs) + " pairs, " + std::to_string(evidence.both_committed_pairs) +
            " both committed, " + std::to_string(evidence.workers_started) + " started, " +
            std::to_string(evidence.workers_stopped) + " stopped");
    }
    return {std::move(capture), evidence.pairs, evidence.both_committed_pairs,
            evidence.workers_started, evidence.workers_stopped};
}

namespace {

Report replay_overlap_impl(std::span<const std::uint8_t> bytes, Profile profile, std::span<const std::uint8_t> encoded,
                           ScalarPairEvidence* workers) {
    const auto image = load(bytes, profile, true);
    Gate gate(encoded, manifest(bytes, profile, true), profile.max_events);
    Report report{};
    try {
        report = overlap_run(image, profile, [&](const Operation& op) {
            if (op.kind == Kind::answer) {
                const auto answer = gate.observe(op, equals_observation, &op.result);
                require(answer, GateStatus::committed);
                return *answer.observation;
            }
            require(gate.commit(op), GateStatus::committed);
            return op.result;
        }, workers);
    } catch (const std::invalid_argument& error) {
        throw Error(Failure::unsupported, error.what());
    }
    require(gate.finish(report.outcome), GateStatus::complete);
    return report;
}

ScalarPairEvidence queued_probe(Profile profile, unsigned workers, bool recording) {
    if (!profile.archive_task_events ||
        (workers != 2 && workers != 4 && workers != 8 && (recording || workers != 1))) {
        throw Error(Failure::unsupported, "queued replay evidence needs the typed overlap profile and a supported width");
    }
    ScalarPairEvidence evidence;
    evidence.queued_workers = workers;
    // An explicit diagnostic wall-time wait ensures a completed proposal
    // reaches authority, without changing any ticks or effect order.
    evidence.verify_wait_for_result = true;
    evidence.verify_initial_worker_barrier = profile.wide_scalar_fixture;
    return evidence;
}

QueuedEvidence verify_queue(const ScalarPairEvidence& evidence) {
    if (evidence.workers_started != evidence.queued_workers || evidence.workers_stopped != evidence.queued_workers ||
        !evidence.queued_jobs || !evidence.acquired_jobs || !evidence.worker_transitions || !evidence.worker_writes ||
        evidence.acquired_jobs > evidence.queued_jobs || evidence.worker_transitions > evidence.blocks_committed ||
        !evidence.peak_worker_leases || evidence.peak_worker_leases > evidence.queued_workers) {
        throw Error(Failure::unsupported, "queued replay did not apply a verified worker delta with a joined pool");
    }
    return {evidence.queued_workers, evidence.queued_jobs, evidence.acquired_jobs, evidence.worker_transitions,
            evidence.worker_writes, evidence.peak_worker_leases};
}

} // namespace

Report replay_overlap(std::span<const std::uint8_t> bytes, Profile profile, std::span<const std::uint8_t> encoded) {
    return replay_overlap_impl(bytes, profile, encoded, nullptr);
}

QueuedCapture record_overlap_queued(std::span<const std::uint8_t> bytes, Profile profile, unsigned workers) {
    auto evidence = queued_probe(profile, workers, true);
    auto captured = record_overlap_impl(bytes, profile, &evidence);
    return {std::move(captured), verify_queue(evidence)};
}

QueuedReplay replay_overlap_queued(std::span<const std::uint8_t> bytes, Profile profile,
                                   std::span<const std::uint8_t> encoded, unsigned workers) {
    auto evidence = queued_probe(profile, workers, false);
    const auto report = replay_overlap_impl(bytes, profile, encoded, &evidence);
    return {report, verify_queue(evidence)};
}

namespace {

ScalarPairEvidence escrow_probe(Profile profile, EscrowMode mode, unsigned width) {
    if (!profile.archive_parked_selects ||
        (mode != EscrowMode::Single && mode != EscrowMode::Dual && mode != EscrowMode::Overlapped &&
         mode != EscrowMode::OverlappedLocalYield)) {
        throw Error(Failure::unsupported, "escrow proof needs the exact typed park/wake overlap profile");
    }
    ScalarPairEvidence evidence;
    evidence.exclusive_scalar_lease = true;
    evidence.dual_scalar_escrow = mode == EscrowMode::Dual;
    evidence.overlapping_scalar_escrows = mode == EscrowMode::Overlapped || mode == EscrowMode::OverlappedLocalYield;
    evidence.verify_escrow_overlap = evidence.overlapping_scalar_escrows;
    evidence.yield_overlapping_scalar_prefixes = mode == EscrowMode::OverlappedLocalYield;
    evidence.verify_scalar_steal = evidence.yield_overlapping_scalar_prefixes;
    if (width != 0 && (!evidence.overlapping_scalar_escrows || (width != 2 && width != 4 && width != 8))) {
        throw Error(Failure::unsupported, "overlapped escrow accepts only real widths 2, 4 or 8");
    }
    evidence.overlap_worker_count = width ? width : 2;
    return evidence;
}

EscrowEvidence verify_escrow(const ScalarPairEvidence& evidence) {
    const auto dual = evidence.dual_scalar_escrow;
    const auto overlap = evidence.overlapping_scalar_escrows;
    const auto workers = overlap ? evidence.overlap_worker_count : dual ? 2U : 1U;
    if (evidence.workers_started != workers || evidence.workers_stopped != workers ||
        !evidence.leases_issued || evidence.leases_issued != evidence.leases_settled ||
        !evidence.steps_retired || evidence.steps_reserved != evidence.steps_retired + evidence.steps_returned ||
        !evidence.worker_writes ||
        (dual && (!evidence.dual_waves || evidence.leases_issued != 2 * evidence.dual_waves ||
                  !evidence.secondary_frames_dispatched || !evidence.secondary_steps_retired)) ||
        (overlap && (evidence.leases_issued <= workers || evidence.dual_waves ||
                     evidence.peak_overlapping_escrows != workers || evidence.peak_overlap_graphs != workers ||
                     !evidence.refilled_escrow_slots || !evidence.independent_turns ||
                     !evidence.overlap_verified || !evidence.overlap_frames_dispatched ||
                     !evidence.secondary_steps_retired ||
                     evidence.escrow_packets_registered != evidence.escrow_packets_unpinned)) ||
        (evidence.verify_scalar_steal &&
         (!evidence.overlap_native_yields || !evidence.overlap_native_steals || !evidence.overlap_verified_steals)) ||
        (!dual && !overlap && (evidence.dual_waves || evidence.secondary_steps_retired))) {
        throw Error(Failure::unsupported, "escrow replay did not retire and settle all real worker leases: " +
            std::to_string(evidence.leases_issued) + " issued, " + std::to_string(evidence.leases_settled) +
            " settled, " + std::to_string(evidence.dual_waves) + " waves, " +
            std::to_string(evidence.steps_retired) + " retired, " +
            std::to_string(evidence.secondary_steps_retired) + " secondary steps, " +
            std::to_string(evidence.worker_writes) + " writes, " +
            std::to_string(evidence.independent_turns) + " authority steps while leased, " +
            std::to_string(evidence.overlap_verified) + " verified initial overlap waves, " +
            std::to_string(evidence.peak_overlapping_escrows) + " peak leases, " +
            std::to_string(evidence.peak_overlap_graphs) + " peak observed graphs, " +
            std::to_string(evidence.refilled_escrow_slots) + " independent refills, " +
            std::to_string(evidence.overlap_native_yields) + " native yields, " +
            std::to_string(evidence.overlap_native_steals) + " native steals, " +
            std::to_string(evidence.overlap_verified_steals) + " verified peer resumes");
    }
    return {workers, evidence.leases_issued, evidence.dual_waves, evidence.steps_retired,
            evidence.secondary_steps_retired, evidence.steps_returned, evidence.worker_writes,
            evidence.independent_turns, evidence.overlap_verified, evidence.overlap_frames_dispatched,
            evidence.peak_overlapping_escrows, evidence.peak_overlap_graphs, evidence.refilled_escrow_slots,
            evidence.escrow_ordinary_collections, evidence.escrow_ordinary_surviving_roots,
            evidence.escrow_ordinary_max_rooted_packets, evidence.overlap_native_yields,
            evidence.overlap_native_steals, evidence.overlap_verified_steals};
}

} // namespace

EscrowCapture record_overlap_escrow(std::span<const std::uint8_t> image, Profile profile, EscrowMode mode,
                                    unsigned width) {
    auto evidence = escrow_probe(profile, mode, width);
    auto capture = record_overlap_impl(image, profile, &evidence);
    return {std::move(capture), verify_escrow(evidence)};
}

EscrowReplay replay_overlap_escrow(std::span<const std::uint8_t> image, Profile profile,
                                   std::span<const std::uint8_t> bytes, EscrowMode mode, unsigned width) {
    auto evidence = escrow_probe(profile, mode, width);
    auto report = replay_overlap_impl(image, profile, bytes, &evidence);
    return {std::move(report), verify_escrow(evidence)};
}

} // namespace neura::nvm::parallel_trace::reference
