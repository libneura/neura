#include "nvm/machine.hpp"
#include "nvm/resident_fifo_transcript.hpp"
#include "nvm/trace_file.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Transcript = nvm::ResidentFifoTranscript;
using Failure = nvm::ResidentFifoRejected;
using Phase = Transcript::Phase;

void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class F> void refuses(F fn) {
    try { fn(); } catch (const pt::InvalidCapture&) { return; } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("FIFO transcript accepted an invalid configuration or archive");
}

auto limits(bool recording) {
    nvm::RunLimits out;
    out.scheduler_execution = recording ? nvm::SchedulerExecution::ResidentScopeCohort
                                        : nvm::SchedulerExecution::ResidentScopeChannels;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.profile = true;
    out.task_quantum = 1;
    out.max_steps = 100'000;
    out.max_tasks = 32;
    return out;
}

struct Result {
    nvm::Event event;
    std::uint64_t steps, tick;
    std::vector<std::uint64_t> schedule, function_steps;
    nvm::ResidentScopeStats workers;
};

Result drive(Transcript& transcript, const std::vector<std::string>& args, unsigned slice) {
    Result out{};
    auto mode = limits(transcript.recording());
    if (const auto denial = transcript.global_step_denial_limit()) mode.max_steps = *denial;
    mode.schedule = &out.schedule;
    nvm::Execution vm(transcript.image(), args, mode, transcript);
    for (unsigned i = 0; i < 20'000; ++i) {
        const auto before = vm.steps();
        const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
        check(!slice || vm.steps() - before <= slice, "typed FIFO path exceeded the actual caller allowance");
        if (!event) continue;
        check(event->kind == nvm::Event::Kind::Completed || event->kind == nvm::Event::Kind::Trapped,
              "typed FIFO transcript exposed an external event");
        check(transcript.complete() && !transcript.failed(), "actual FIFO terminal was not recorded/replayed");
        out.event = *event;
        out.steps = vm.steps();
        out.tick = vm.tick();
        out.function_steps = vm.function_steps();
        out.workers = vm.resident_scope_stats().value();
        return out;
    }
    throw std::runtime_error("bounded FIFO replay did not terminate");
}

void same(const Result& capture, const Result& replay) {
    const auto& a = capture.event;
    const auto& b = replay.event;
    check(a.kind == b.kind && a.status == b.status && a.result == b.result && a.trap.kind == b.trap.kind &&
          a.trap.reason == b.trap.reason && a.trap.detail == b.trap.detail &&
          a.trap.function == b.trap.function && a.trap.block == b.trap.block && a.trap.callers == b.trap.callers &&
          capture.steps == replay.steps && capture.tick == replay.tick && capture.schedule == replay.schedule &&
          capture.function_steps == replay.function_steps && capture.workers.workers_started == 3 &&
          capture.workers.workers_joined == 3 && replay.workers.workers_started == 1 &&
          replay.workers.workers_joined == 1 && !replay.workers.cohorts_issued && !replay.workers.pairs_issued,
          "typed replay changed canonical charged spans, output, schedule, or worker width");
}

bool phase(const pt::Operation& row, Phase value) { return row.phase == static_cast<std::uint8_t>(value); }
std::uint64_t pc(const nvm::ResidentFifoSite& site) {
    return (std::uint64_t{site.function} << 32) | site.block;
}

std::size_t witness_row(const pt::Capture& archive, const nvm::ResidentFifoSite& proof) {
    const auto found = std::ranges::find_if(archive.events, [&](const auto& record) {
        const auto& row = record.operation;
        return phase(row, Phase::Block) && row.task == proof.task && row.site == pc(proof) &&
               row.occurrence == proof.step && row.object == proof.tick;
    });
    check(found != archive.events.end(), "the actual resident frame result is absent from typed rows");
    return static_cast<std::size_t>(found - archive.events.begin());
}

std::vector<std::uint8_t> reseal(const pt::Capture& capture) {
    pt::Journal envelope(capture.manifest, capture.events.size());
    for (const auto& event : capture.events) {
        auto reserved = envelope.reserve();
        check(reserved && reserved->commit([&]() noexcept { return event.operation; }),
              "cannot construct a valid adversarial envelope");
    }
    check(envelope.finish(capture.outcome), "could not finish adversarial envelope");
    return envelope.encode();
}

void mismatch(std::span<const std::uint8_t> raw, const std::vector<std::string>& args, const pt::Capture& altered,
              std::size_t ordinal, Phase cut_phase, bool before_charge = false) {
    Transcript replay(raw, args, reseal(altered));
    nvm::Execution vm(replay.image(), args, limits(false), replay);
    try { (void)vm.advance(); }
    catch (const Failure& err) {
        const auto& cut = replay.last_cut();
        check(err.reason() == Failure::Reason::Mismatch && cut && replay.last_phase() == cut_phase &&
              replay.committed() == ordinal && replay.failed() && !replay.complete(),
              "changed typed record did not fail at its exact precommit boundary");
        if (cut_phase == Phase::Selected)
            check(vm.steps() == cut->step && vm.tick() + 1 == cut->tick,
                  "selected task was committed before replay eligibility");
        else
            check(vm.steps() + before_charge == cut->step && vm.tick() == cut->tick &&
                  vm.resident_scope_stats()->workers_joined == 0, "changed row escaped charge or terminal fence");
        refuses([&] { (void)vm.advance(); });
        return;
    }
    throw std::runtime_error("VM accepted a tampered typed FIFO record");
}

void incomplete(std::span<const std::uint8_t> raw, std::size_t capacity, unsigned slice, bool require_unwitnessed,
                std::span<const pt::Operation> selected_wave = {}) {
    const std::vector<std::string> args;
    Transcript transcript(raw, args, capacity);
    nvm::Execution vm(transcript.image(), args, limits(true), transcript);
    try {
        for (unsigned i = 0; i < 10'000; ++i) {
            const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
            if (event) throw std::runtime_error("incomplete capture returned a terminal");
        }
    } catch (const Failure& err) {
        check(err.reason() == Failure::Reason::Incomplete && transcript.failed() && !transcript.complete(),
              "missing proof/capacity was reported as a replay divergence");
        if (require_unwitnessed) {
            check(transcript.last_phase() == Phase::Completed && vm.steps() > 500 &&
                  !transcript.third_poll() && !vm.resident_scope_stats()->cohorts_issued,
                  "single-step VM claimed a real three-worker capture");
        } else {
            check(transcript.committed() == capacity && transcript.last_cut(), "journal failure spent past capacity");
            const auto before = transcript.last_phase() == Phase::Block ? 1U : 0U;
            check(vm.steps() + before == transcript.last_cut()->step,
                  "journal exhaustion charged or published the refused transition");
        }
        if (!selected_wave.empty()) {
            const auto& cut = *transcript.last_cut();
            const auto& wave = transcript.abandoned_wave();
            const auto& middle = selected_wave[1];
            check(transcript.last_phase() == Phase::Selected && cut.task == middle.task &&
                  cut.tick == middle.occurrence && cut.step == middle.input &&
                  vm.tick() + 1 == cut.tick && vm.steps() == cut.step && wave && wave->overlapped &&
                  wave->restored == 2 && wave->selector_tick == selected_wave[0].occurrence &&
                  wave->accepted_poll && wave->accepted_poll->task == selected_wave[0].task &&
                  wave->accepted_poll->tick == vm.tick() && wave->accepted_poll->step == vm.steps(),
                  "incomplete middle selection did not preserve the actual first poll and restore the exact suffix");
            for (std::size_t lane = 0; lane < wave->unselected.size(); ++lane) {
                const auto& pending = wave->unselected[lane];
                const auto& expected = selected_wave[lane + 1];
                check(pending.task == expected.task && pending.expected_tick == expected.occurrence &&
                      ((std::uint64_t(pending.function) << 32) | pending.block) == expected.site &&
                      pending.expected_tick > vm.tick(), "a restored task cohort was not the exact uncharged B/C");
            }
        }
        refuses([&] { (void)transcript.encode(); });
        refuses([&] { (void)vm.advance(); });
        return;
    }
    throw std::runtime_error("incomplete capture did not refuse");
}

void verify(std::span<const std::uint8_t> raw, bool overflow) {
    const std::vector<std::string> args = overflow ? std::vector<std::string>{"overflow"} : std::vector<std::string>{};
    Transcript capture(raw, args, Transcript::max_records);
    const auto w3 = drive(capture, args, overflow ? 17U : 0U);
    const auto bytes = capture.encode();
    const auto rows = pt::decode(bytes, capture.manifest(), Transcript::max_records);
    const auto proof = overflow ? capture.middle_trap() : capture.third_poll();
    check(proof && w3.workers.cohorts_overlapped && w3.schedule[proof->tick - 1] == proof->task,
          "archive is not tied to an actual strict three-worker result");
    const auto native_row = witness_row(rows, *proof);
    const auto& terminal = rows.events.back().operation;
    check(std::ranges::count_if(rows.events, [](const auto& event) { return phase(event.operation, Phase::Block); }) ==
          static_cast<std::ptrdiff_t>(w3.steps), "archive dropped or duplicated a logical block charge");
    if (overflow) {
        check(w3.event.kind == nvm::Event::Kind::Trapped &&
              (w3.event.trap.kind == nvm::TrapKind::Program || w3.event.trap.kind == nvm::TrapKind::GraphOverflow) &&
              w3.workers.cohort_middle_traps == 1 && w3.workers.cohort_unspent_on_trap == 1 &&
              w3.workers.stopped_claims == 2 && native_row + 2 == rows.events.size() &&
              phase(terminal, Phase::Trapped) && terminal.task == proof->task &&
              terminal.occurrence == proof->step && terminal.site == pc(*proof),
              "actual middle fault or unspent suffix was replaced by inferred replay data");
    } else {
        check(w3.event.kind == nvm::Event::Kind::Completed && !w3.event.status && w3.workers.cohorts_retired &&
              phase(terminal, Phase::Completed), "ordinary distinct three-worker wave did not complete");
        std::vector<pt::Operation> choices;
        for (std::size_t r = 0; r < native_row; ++r)
            if (phase(rows.events[r].operation, Phase::Selected)) choices.push_back(rows.events[r].operation);
        check(choices.size() >= 3, "third worker's actual choices are missing");
        const auto last = std::span(choices).last(3);
        for (std::size_t i = 0; i < last.size(); ++i) for (std::size_t j = 0; j < i; ++j)
            check(last[i].task != last[j].task && (last[i].site >> 32) != (last[j].site >> 32) &&
                  last[i].occurrence == last[j].occurrence + i - j,
                  "typed distinct-function cohort does not represent three consecutive real FIFO choices");
        const auto middle = static_cast<std::size_t>(std::ranges::find_if(rows.events, [&](const auto& e) {
            return e.operation == last[1];
        }) - rows.events.begin());
        check(middle < native_row, "distinct wave lacks an actual middle selection");
        incomplete(raw, middle, 0, false, last);
    }
    for (unsigned slice : {0U, 1U, 7U}) {
        Transcript replay(raw, args, bytes);
        const auto w1 = drive(replay, args, slice);
        same(w3, w1);
        check(replay.incarnation() != capture.incarnation() && !replay.third_poll() && !replay.middle_trap(),
              "W1 replay did not execute independently of the physical W3 witness");
    }

    Transcript q2_refused(raw, args, bytes);
    auto q2_mode = limits(false);
    q2_mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeCohortQ2;
    q2_mode.task_quantum = 2;
    refuses([&] { nvm::Execution invalid(q2_refused.image(), args, q2_mode, q2_refused); });
    check(!q2_refused.incarnation() && !q2_refused.failed(), "q2 attached to an existing q1 replay archive");
    q2_mode.scheduler_execution = nvm::SchedulerExecution::ResidentScopeQ2HelperBridge;
    refuses([&] { nvm::Execution invalid(q2_refused.image(), args, q2_mode, q2_refused); });
    check(!q2_refused.incarnation() && !q2_refused.failed(),
          "q2 helper bridge attached to an existing q1 replay archive");

    auto old_w3 = limits(true), old_reference = limits(false);
    old_reference.scheduler_execution = nvm::SchedulerExecution::Reference;
    const auto legacy = nvm::record(capture.image(), {}, args, old_w3);
    check(nvm::write_trace(legacy) == nvm::write_trace(nvm::record(capture.image(), {}, args, old_reference)) &&
          nvm::replay(capture.image(), legacy, args, old_reference).matches,
          "new v5 adapter changed legacy recordings");

    auto changed = rows;
    const auto first_select = static_cast<std::size_t>(std::ranges::find_if(changed.events, [](const auto& event) {
        return phase(event.operation, Phase::Selected);
    }) - changed.events.begin());
    check(first_select < changed.events.size(), "FIFO choice test is vacuous");
    auto& ready = changed.events[first_select].operation.result;
    ready = ready == 1 ? 2 : 1;
    mismatch(raw, args, changed, first_select, Phase::Selected);
    changed = rows;
    changed.events[native_row].operation.result ^= 1;
    mismatch(raw, args, changed, native_row, Phase::Block);
    // Preserve archive shape while substituting a different real site for
    // a normal block, so the exact live VM rejects before logical charge.
    changed = rows;
    const auto identity_row = static_cast<std::size_t>(std::ranges::find_if(changed.events, [](const auto& event) {
        return phase(event.operation, Phase::Block) && event.operation.input != UINT64_MAX;
    }) - changed.events.begin());
    auto& block_identity = changed.events.at(identity_row).operation;
    const auto before_pc = block_identity.site;
    const auto exit_index = static_cast<std::uint32_t>(block_identity.input);
    for (std::uint32_t function = 0; function < capture.image().functions.size(); ++function) {
        const auto& fn = capture.image().functions[function];
        for (std::uint32_t cursor = 0; cursor < fn.blocks.size(); ++cursor) {
            const auto replacement = (std::uint64_t(function) << 32) | cursor;
            const auto& exits = fn.blocks[cursor].exits;
            if (replacement != before_pc && exit_index < exits.size() &&
                static_cast<unsigned>(exits[exit_index].kind) == (block_identity.input >> 32))
                block_identity.site = replacement;
        }
    }
    check(block_identity.site != before_pc, "no shape-compatible alternate real block site");
    mismatch(raw, args, changed, identity_row, Phase::Block, true);
    changed = rows;
    ++changed.events.back().operation.result;
    mismatch(raw, args, changed, changed.events.size() - 1, overflow ? Phase::Trapped : Phase::Completed);
    changed = rows;
    changed.events.erase(changed.events.begin() + static_cast<std::ptrdiff_t>(native_row));
    refuses([&] { Transcript invalid(raw, args, reseal(changed)); });
    changed = rows;
    changed.events.pop_back();
    refuses([&] { Transcript invalid(raw, args, reseal(changed)); });
    refuses([&] { Transcript wrong(raw, {"different argument"}, bytes); });
    std::cout << "typed_fifo overflow=" << overflow << " logical_rows=" << rows.events.size()
              << " canonical_steps=" << w3.steps << " typed_native_commit=" << native_row
              << " physical_workers=3 fresh_w1=3 unspent=" << w3.workers.cohort_unspent_on_trap
              << " mismatch_precommit=4 malformed_preattach=3 legacy_exact=1 general_m6=not-qualified\n";
}
void verify_global_step_denial(std::span<const std::uint8_t> raw) {
    constexpr auto policy = Transcript::Policy::GlobalStepDenial;
    constexpr auto cap = Transcript::denial_limit;
    const std::vector<std::string> args;
    Transcript capture(raw, args, Transcript::max_records, policy);
    const auto w3 = drive(capture, args, 0);
    const auto bytes = capture.encode();
    const auto archive = pt::decode(bytes, capture.manifest(), Transcript::max_records);
    const auto& denied = archive.events.back().operation;
    const auto proof = capture.third_poll();
    const auto ordinal = archive.events.size() - 1;
    const auto attempted = (std::uint64_t{w3.event.trap.function} << 32) | w3.event.trap.block;
    const auto charged = std::ranges::count_if(archive.events, [](const auto& event) {
        return phase(event.operation, Phase::Block);
    });
    check(proof && proof->step <= cap && witness_row(archive, *proof) < ordinal &&
          w3.workers.cohorts_overlapped && w3.workers.cohorts_retired && w3.workers.workers_joined == 3 &&
          w3.event.kind == nvm::Event::Kind::Trapped && w3.event.trap.kind == nvm::TrapKind::StepLimit &&
          w3.event.trap.detail.starts_with("1024 steps") && w3.steps == cap && charged == cap &&
          phase(denied, Phase::GlobalStepDenied) && denied.site == attempted && denied.site == pc(*capture.last_cut()) &&
          denied.occurrence == cap && denied.object == w3.tick && denied.input == cap && denied.result == 1 &&
          std::ranges::count_if(archive.events, [](const auto& event) {
              return phase(event.operation, Phase::GlobalStepDenied);
          }) == 1,
          "global denial was not the real uncharged terminal after a native cohort");

    for (unsigned slice : {0U, 1U, 7U}) {
        Transcript replay(raw, args, bytes, policy);
        same(w3, drive(replay, args, slice));
        check(!replay.third_poll() && replay.incarnation() != capture.incarnation(),
              "denial replay did not use an independent real one-worker execution");
    }
    auto canonical = limits(false);
    canonical.scheduler_execution = nvm::SchedulerExecution::Reference;
    canonical.max_steps = cap;
    const auto legacy = nvm::record(capture.image(), {}, args, canonical);
    auto uncaptured = limits(true);
    uncaptured.max_steps = cap;
    check(legacy.steps == cap && legacy.trap.kind == w3.event.trap.kind &&
          legacy.trap.function == w3.event.trap.function && legacy.trap.block == w3.event.trap.block &&
          legacy.trap.detail == w3.event.trap.detail &&
          nvm::write_trace(legacy) == nvm::write_trace(nvm::record(capture.image(), {}, args, uncaptured)),
          "global-budget capture changed the established resource trap or legacy bytes");

    // Closed policy/trust is checked independently of the guest or its root.
    refuses([&] { Transcript wrong_profile(raw, args, bytes); });
    refuses([&] { Transcript wrong_args(raw, {"resource"}, Transcript::max_records, policy); });
    Transcript wrong_limits(raw, args, bytes, policy);
    refuses([&] { nvm::Execution invalid(wrong_limits.image(), args, limits(false), wrong_limits); });
    check(!wrong_limits.incarnation() && !wrong_limits.failed(), "wrong budget entered real replay");
    auto corrupted = archive;
    ++corrupted.events.back().operation.input;
    refuses([&] { Transcript invalid(raw, args, reseal(corrupted), policy); });
    corrupted = archive;
    ++corrupted.events.back().operation.result;
    refuses([&] { Transcript invalid(raw, args, reseal(corrupted), policy); });
    corrupted = archive;
    corrupted.events.back().operation.phase = static_cast<std::uint8_t>(Phase::Trapped);
    refuses([&] { Transcript invalid(raw, args, reseal(corrupted), policy); });
    corrupted = archive;
    corrupted.events.pop_back();
    refuses([&] { Transcript invalid(raw, args, reseal(corrupted), policy); });

    // A syntactically valid event at a different live code location must not
    // inject a trap or spend an extra step. The actual VM rejects it at the
    // denial cut, before exposing terminal state or joining its worker.
    corrupted = archive;
    const auto other = (attempted == 0) ? (std::uint64_t{1} << 32) : 0;
    corrupted.events.back().operation.site = other;
    Transcript wrong_site(raw, args, reseal(corrupted), policy);
    auto replay_limits = limits(false);
    replay_limits.max_steps = cap;
    {
        nvm::Execution vm(wrong_site.image(), args, replay_limits, wrong_site);
        bool refused = false;
        try { static_cast<void>(vm.advance()); }
        catch (const Failure& failure) {
            refused = failure.reason() == Failure::Reason::Mismatch &&
                wrong_site.last_phase() == Phase::GlobalStepDenied && wrong_site.committed() == ordinal &&
                wrong_site.last_cut() && pc(*wrong_site.last_cut()) == attempted && vm.steps() == cap &&
                vm.tick() == w3.tick && vm.resident_scope_stats()->workers_joined == 0 && !wrong_site.complete();
        }
        check(refused, "changed live resource site escaped the pre-trap replay gate");
        refuses([&] { static_cast<void>(vm.advance()); });
    }
    Transcript no_credit(raw, args, ordinal, policy);
    auto recording_limits = limits(true);
    recording_limits.max_steps = cap;
    {
        nvm::Execution vm(no_credit.image(), args, recording_limits, no_credit);
        bool refused = false;
        try { static_cast<void>(vm.advance()); }
        catch (const Failure& failure) {
            refused = failure.reason() == Failure::Reason::Incomplete &&
                no_credit.last_phase() == Phase::GlobalStepDenied && no_credit.committed() == ordinal &&
                no_credit.third_poll() && vm.steps() == cap && vm.tick() == w3.tick &&
                vm.resident_scope_stats()->workers_joined == 0 && !no_credit.complete();
        }
        check(refused, "short capture journal consumed the resource or exposed an unrecorded trap");
        refuses([&] { (void)no_credit.encode(); });
    }
    Transcript unwitnessed(raw, args, Transcript::max_records, policy);
    {
        nvm::Execution vm(unwitnessed.image(), args, recording_limits, unwitnessed);
        bool refused = false;
        try {
            for (unsigned slice = 0; slice <= cap; ++slice)
                check(!vm.advance_slice(1), "unwitnessed budget capture exposed a terminal");
        } catch (const Failure& failure) {
            refused = failure.reason() == Failure::Reason::Incomplete &&
                unwitnessed.last_phase() == Phase::GlobalStepDenied && !unwitnessed.third_poll() &&
                vm.steps() == cap && !vm.resident_scope_stats()->cohorts_issued;
        }
        check(refused, "native-coverage-free run sealed a multicore budget denial");
        refuses([&] { (void)unwitnessed.encode(); });
    }
    std::cout << "typed_global_denial cap=" << cap << " charged_blocks=" << charged
              << " native_overlap=" << w3.workers.cohorts_overlapped << " native_witness_step=" << proof->step
              << " denied_task=" << denied.task << " tick=" << denied.object << " site=" << (denied.site >> 32)
              << ':' << static_cast<std::uint32_t>(denied.site) << " fresh_w1=3 live_mismatch=1 "
              << "short_capacity=1 unwitnessed_refused=1 malformed_preattach=4 legacy_exact=1\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected real installed SDK FIFO fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "cannot read compiled FIFO fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(file)), {});
    verify(raw, false);
    verify(raw, true);
    verify_global_step_denial(raw);
    for (const auto capacity : {0U, 1U, 16U}) incomplete(raw, capacity, 0, false);
    incomplete(raw, Transcript::max_records, 1, true);
    Transcript incompatible(raw, {}, 64);
    refuses([&] { nvm::Execution refused(incompatible.image(), {}, limits(false), incompatible); });
    auto q2 = limits(true);
    q2.scheduler_execution = nvm::SchedulerExecution::ResidentScopeCohortQ2;
    q2.task_quantum = 2;
    refuses([&] { nvm::Execution refused(incompatible.image(), {}, q2, incompatible); });
    check(!incompatible.incarnation() && !incompatible.failed(), "incompatible or q2 recorder touched actual ownership");
    Transcript abandoned(raw, {}, Transcript::max_records);
    {
        nvm::Execution vm(abandoned.image(), {}, limits(true), abandoned);
        check(!vm.advance_slice(1), "abandonment fixture was already terminal");
    }
    refuses([&] { (void)abandoned.encode(); });
    check(abandoned.failed(), "abandonment trace remained sealable");
    std::cout << "capacity_precommit=4 abandoned_wave_suffix=2 unwitnessed_incomplete=1 abandoned_incomplete=1\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
