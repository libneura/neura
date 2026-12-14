#include "nvm/resident_host_wait_probe.hpp"
#include "nvm/resident_fifo_transcript.hpp"
#include "nvm/host.hpp"
#include "nvr/format.hpp"

#include <array>
#include <fstream>
#include <iostream>
#include <thread>

namespace {
using namespace neura;
using Kind = nvm::Event::Kind;
using Probe = nvm::detail::ResidentHostWaitProbe;
using Tape = nvm::ResidentFifoTranscript;
namespace pt = nvm::parallel_trace;
constexpr Tape::Policy host_policy = Tape::Policy::ScalarHost;
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
bool refuses(nvm::Execution& vm, std::uint64_t sequence, const nvm::HostCompletion& answer) {
    try { vm.deliver(sequence, answer); }
    catch (const std::logic_error&) { return true; }
    return false;
}
struct Run {
    std::uint64_t steps, tick, collections, peak, requests;
    std::vector<std::uint64_t> functions;
    nvm::TrapKind trap;
    bool operator==(const Run&) const = default;
};

Run drive(nvm::Execution& vm, Probe* probe, std::size_t mode, std::size_t slice, Tape* tape = nullptr) {
    const bool replay = tape && !tape->recording();
    const auto settle = [&](std::uint64_t seq, const nvm::HostCompletion& local) {
        if (replay) {
            // No source outside the sequencer is authorized, even for the right sequence.
            check(refuses(vm, seq, local), "replay accepted a live copied reply");
            const auto deny_virtual = [&](std::uint64_t stale) {
                try { Probe::settle_virtual(vm, stale); }
                catch (const std::logic_error&) { return; }
                throw std::runtime_error("replay accepted a stale or duplicate virtual sequence");
            };
            deny_virtual(seq ^ 1);
            Probe::settle_virtual(vm, seq);
            deny_virtual(seq);
        } else vm.deliver(seq, local);
    };
    const auto next = [&] {
        for (std::size_t i = 0; i != 5000; ++i) {
            const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
            if (event && event->kind != Kind::Poll) return *event;
        }
        throw std::runtime_error("did not reach the next real host boundary");
    };
    const auto first = next();
    const auto verify = [](const nvm::Event& issue) {
        check(issue.kind == Kind::HostRequest && issue.task && issue.overlapping && !issue.started &&
              !issue.request.import && issue.request.arguments.empty() && !issue.request.callbacks,
              "unexpected ordinary scalar HostWait issue");
    };
    verify(first);
    const auto id = first.request.sequence;
    if (probe) {
        check(probe->parked == 1 && !probe->notices && !probe->ready && !probe->selected,
              "the provider event escaped before one exact strict park");
        check(refuses(vm, id + 1, nvm::HostCompletion::ok({7, {}, {}})), "stale sequence spent the live request");
        bool wrong_thread = false;
        std::thread wrong([&] { wrong_thread = refuses(vm, id, nvm::HostCompletion::ok({7, {}, {}})); });
        wrong.join();
        check(wrong_thread && probe->parked == 1 && !probe->ready, "alien thread committed copied completion");
    }
    if (mode == 3) {
        const auto trapped = next();
        check(trapped.kind == Kind::Trapped && trapped.trap.kind == nvm::TrapKind::RequestLimit,
              "second pending host issue exceeded the one-request cap without canonical denial");
        if (probe) check(probe->parked == 1 && !probe->ready && !probe->selected && probe->abandoned == 1,
                         "real resource trap did not revoke only the original parked native receipt");
        vm.deliver(id, nvm::HostCompletion::ok({7, {}, {}})); // Late physical reply to terminal run.
        check(refuses(vm, id, nvm::HostCompletion::ok()), "duplicate terminal answer survived");
        std::cout << "resident HostWait one-request cap: step=" << vm.steps() << " tick=" << vm.tick() << '\n';
        return {vm.steps(), vm.tick(), vm.collections(), vm.peak_heap_cells(), vm.peak_pending_requests(),
                vm.function_steps(), trapped.trap.kind};
    }
    const auto before_gc = vm.collections();
    const auto pending = next();
    if (mode == 0) check(pending.kind == Kind::Waiting, "a normal host child did not remain parked");
    else {
        check(pending.kind == Kind::Cancel && pending.sequence == id, "wrong canonical cancellation notice");
        check(next().kind == Kind::Waiting, "cancellation woke the task before the copied response");
    }
    check(vm.collections() > before_gc, "no ordinary collector ran with the host frame still parked");
    if (probe) {
        check(probe->notices == (mode != 0) && !probe->ready && !probe->selected,
              "cancellation must not grant readiness");
        const auto step = vm.steps(), tick = vm.tick();
        check(refuses(vm, id, nvm::HostCompletion::ok({1, "not a scalar", {}})) &&
              vm.steps() == step && vm.tick() == tick && !probe->ready,
              "unsupported copied shape published a partial result");
    }
    const auto good = mode == 1 ? nvm::HostCompletion::failed({15, {}, {}})
                               : nvm::HostCompletion::ok({7, {}, {}});
    const auto step = vm.steps(), tick = vm.tick();
    settle(id, good);
    check(vm.steps() == step && vm.tick() == tick && refuses(vm, id, good), "delivery was charged or duplicated");
    if (probe) check(probe->ready == 1 && !probe->selected, "result did not wait for canonical selection");
    const auto second = next();
    verify(second);
    check(second.request.sequence != id && refuses(vm, id, good), "old result authorized a successor wait");
    if (probe) check(probe->parked == 2 && probe->ready == 1 && probe->selected == 1 &&
                     probe->stale_waits_refused == 1, "exact fresh strict successor did not spend the return once");
    if (tape) check(next().kind == Kind::Waiting, "second host wait never reached its actual settlement point");
    settle(second.request.sequence, nvm::HostCompletion::ok({2, {}, {}}));
    const auto done = next();
    check(done.kind == Kind::Completed && done.status == 0, "actual scoped result or parked managed Box changed");
    if (probe) check(probe->ready == 2 && probe->selected == 2 && probe->stale_waits_refused == 2 &&
                     probe->abandoned == 0 && probe->cancelled_results == (mode == 1) &&
                     probe->ready_after_cancel == (mode == 2), "strict run did not retire both copied receipts");
    std::cout << "real owned HostWait mode=" << mode << " slice=" << slice
              << " steps=" << vm.steps() << " tick=" << vm.tick() << " collections=" << vm.collections() << '\n';
    return {vm.steps(), vm.tick(), vm.collections(), vm.peak_heap_cells(), vm.peak_pending_requests(),
            vm.function_steps(), {}};
}
template<class F>
void refused(F&& action, nvm::ResidentFifoRejected::Reason wanted) {
    try { action(); }
    catch (const nvm::ResidentFifoRejected& problem) {
        check(problem.reason() == wanted, "resident tape applied the wrong failure classification");
        return;
    }
    throw std::runtime_error("invalid resident host tape action was accepted");
}

std::vector<std::uint8_t> reseal(const pt::Capture& capture) {
    pt::Journal journal(capture.manifest, capture.events.size());
    for (const auto& item : capture.events) {
        auto slot = journal.reserve();
        check(slot && slot->commit([&]() noexcept { return item.operation; }), "cannot rewrite audit tape");
    }
    check(journal.finish(capture.outcome), "cannot close audit tape");
    return journal.encode();
}

void trace_cases(std::span<const std::uint8_t> raw) {
    using Reason = nvm::ResidentFifoRejected::Reason;
    using Phase = Tape::Phase;
    const auto is_phase = [](const pt::Event& row, Phase phase) {
        return row.operation.phase == static_cast<std::uint8_t>(phase);
    };
    for (std::size_t mode = 0; mode < 3; ++mode) {
        const std::vector<std::string> args(mode, "case");
        Tape tape(raw, args, Tape::max_records, host_policy);
        Probe native;
        auto capture = Probe::start(tape.image(), args, native, &tape);
        const auto expected = drive(*capture, &native, mode, 7, &tape);
        const auto bytes = tape.encode();
        const auto archive = pt::decode(bytes, tape.manifest(), Tape::max_records);
        const auto count = [&](Phase phase) {
            return std::ranges::count_if(archive.events, [&](const pt::Event& row) { return is_phase(row, phase); });
        };
        check(tape.complete() && count(Phase::HostIssue) == 2 && count(Phase::HostAnswer) == 2 &&
              count(Phase::HostCancel) == (mode != 0) && native.selected == 2 &&
              capture->resident_scope_stats()->workers_joined == 1, "not two real checked scalar settlements");
        for (std::size_t slice : {0, 1, 7}) {
            Tape playback(raw, args, bytes, host_policy);
            Probe replay;
            auto vm = Probe::start(playback.image(), args, replay, &playback);
            check(drive(*vm, &replay, mode, slice, &playback) == expected && playback.complete() &&
                  replay.selected == 2 && playback.incarnation() != tape.incarnation() &&
                  vm->resident_scope_stats()->workers_joined == 1,
                  "fresh actual W1 virtual replay changed VM outcomes");
        }
        std::cout << "single resident host tape: mode=" << mode << " rows=" << archive.events.size()
                  << " issues=2 answers=2 notices=" << count(Phase::HostCancel)
                  << " fresh virtual W1=3 steps=" << expected.steps << '\n';
        if (mode != 0) continue;

        // A third journal slot cannot be borrowed from later turns or spent
        // after the request has already reached a provider.
        const auto issue = std::ranges::find_if(archive.events, [&](const pt::Event& row) {
            return is_phase(row, Phase::HostIssue);
        });
        const auto before_issue = static_cast<std::size_t>(issue - archive.events.begin());
        Tape short_tape(raw, args, before_issue + 2, host_policy);
        Probe short_proof;
        auto short_vm = Probe::start(short_tape.image(), args, short_proof, &short_tape);
        refused([&] { (void)short_vm->advance(); }, Reason::Incomplete);
        check(short_tape.last_phase() == Phase::HostIssue && short_proof.parked == 0 &&
              !short_proof.ready && !short_vm->peak_pending_requests(),
              "short journal published a real host issue");
        refused([&] { (void)short_tape.encode(); }, Reason::Incomplete);

        // An exact live wait cannot settle until its real driver boundary.
        Tape early_tape(raw, args, Tape::max_records, host_policy);
        Probe early;
        auto vm = Probe::start(early_tape.image(), args, early, &early_tape);
        const auto request = vm->advance();
        check(request.kind == Kind::HostRequest && early.parked == 1, "early refusal did not hold the real request");
        const auto steps = vm->steps(), tick = vm->tick();
        refused([&] { vm->deliver(request.request.sequence, nvm::HostCompletion::ok({7, {}, {}})); }, Reason::Incomplete);
        check(vm->steps() == steps && vm->tick() == tick && !early.ready && !early.selected,
              "unrecorded answer changed canonical ownership");
        refused([&] { (void)early_tape.encode(); }, Reason::Incomplete);

        // Corrupt only the virtual typed value. It remains a legal scalar
        // shape, but will diverge when its independently run consumer reads it.
        auto changed = archive;
        const auto response = std::ranges::find_if(changed.events, [&](const pt::Event& row) {
            return is_phase(row, Phase::HostAnswer);
        });
        response->operation.result ^= 1;
        Tape diverged(raw, args, reseal(changed), host_policy);
        Probe hit;
        auto different = Probe::start(diverged.image(), args, hit, &diverged);
        refused([&] { (void)drive(*different, &hit, mode, 7, &diverged); }, Reason::Mismatch);
        check(hit.ready == 1 && hit.selected == 1 && diverged.last_phase() == Phase::Block,
              "ordinary guest did not independently detect changed stored word");

        // A syntactically valid answer inserted before the real waiting
        // boundary cannot pull the providerless VM past an unrelated turn.
        changed = archive;
        const auto first_answer = std::ranges::find_if(changed.events, [&](const pt::Event& row) {
            return is_phase(row, Phase::HostAnswer);
        });
        auto moved = *first_answer;
        changed.events.erase(first_answer);
        moved.operation.object = issue->operation.input;
        moved.operation.input = issue->operation.result;
        changed.events.insert(changed.events.begin() + static_cast<std::ptrdiff_t>(before_issue + 1), moved);
        Tape overtook(raw, args, reseal(changed), host_policy);
        Probe not_yet;
        auto not_ready = Probe::start(overtook.image(), args, not_yet, &overtook);
        check(not_ready->advance().kind == Kind::HostRequest, "misordered environmental event changed the actual issue");
        refused([&] {
            while (not_ready->advance().kind == Kind::Poll) {}
        }, Reason::Mismatch);
        check(not_yet.parked == 1 && !not_yet.ready && !not_yet.selected &&
              overtook.last_phase() == Phase::Selected, "typed answer overtook the actual Waiting boundary");

        changed = archive;
        const auto stale = std::ranges::find_if(changed.events, [&](const pt::Event& row) {
            return is_phase(row, Phase::HostAnswer);
        });
        ++stale->operation.occurrence;
        try {
            Tape illegal(raw, args, reseal(changed), host_policy);
            check(false, "stale virtual wait reached VM attach");
        } catch (const pt::InvalidCapture&) {}
        changed = archive;
        const auto illegal_answer = std::ranges::find_if(changed.events, [&](const pt::Event& row) {
            return is_phase(row, Phase::HostAnswer);
        });
        illegal_answer->operation.result = nvm::ResidentHostProfile::cancelled; // no actual notice
        try {
            Tape illegal(raw, args, reseal(changed), host_policy);
            check(false, "cancelled virtual answer without notice reached VM attach");
        } catch (const pt::InvalidCapture&) {}

        Tape abandoned(raw, args, Tape::max_records, host_policy);
        Probe unsolved;
        {
            auto abandoned_vm = Probe::start(abandoned.image(), args, unsolved, &abandoned);
            check(abandoned_vm->advance().kind == Kind::HostRequest && unsolved.parked == 1,
                  "abandon probe did not retain the actual owned wait");
        }
        check(unsolved.abandoned == 1 && !unsolved.ready && abandoned.failed(),
              "destroyed host wait could still seal a resident tape");
        refused([&] { (void)abandoned.encode(); }, Reason::Incomplete);

        changed = archive;
        changed.events.pop_back();
        try {
            Tape unsealed(raw, args, reseal(changed), host_policy);
            check(false, "incomplete virtual archive reached VM attach");
        } catch (const pt::InvalidCapture&) {}
    }

    // Neither a real overlapping resource trap nor real checked arithmetic
    // overflow after a host park is a supported terminal of this policy.
    for (std::size_t n : {3u, 4u}) {
        const std::vector<std::string> args(n, "case");
        Tape tape(raw, args, Tape::max_records, host_policy);
        Probe native;
        auto vm = Probe::start(tape.image(), args, native, &tape);
        const std::vector<std::uint8_t> modes{2};
        nvm::RunLimits reference_limits;
        reference_limits.tier = 0;
        reference_limits.jit = jit::Mode::Off;
        reference_limits.host_modes = &modes;
        reference_limits.task_quantum = 1;
        reference_limits.max_tasks = nvm::ResidentHostProfile::max_tasks;
        reference_limits.max_steps = nvm::ResidentHostProfile::max_steps;
        reference_limits.max_heap_cells = nvm::ResidentHostProfile::max_heap;
        reference_limits.max_pending_requests = nvm::ResidentHostProfile::max_requests;
        nvm::Execution reference(tape.image(), args, reference_limits);
        check(reference.advance().kind == Kind::HostRequest, "reference trap case did not issue the real host wait");
        auto expected = reference.advance();
        for (unsigned j = 0; expected.kind == Kind::Poll && j < 6000; ++j) expected = reference.advance();
        check(expected.kind == Kind::Trapped && (n == 3 ? expected.trap.kind == nvm::TrapKind::RequestLimit :
            expected.trap.kind == nvm::TrapKind::GraphOverflow || (expected.trap.kind == nvm::TrapKind::Program &&
                expected.trap.reason == static_cast<std::uint32_t>(nvr::TrapReason::Arithmetic))),
            "reference did not reach checked resource/arithmetic failure");
        const auto issue = vm->advance();
        check(issue.kind == Kind::HostRequest && native.parked == 1, "trap control did not actually park");
        refused([&] {
            for (unsigned count = 0; count < 6000; ++count) {
                const auto event = vm->advance_slice(1);
                check(!event || event->kind == Kind::Poll, "closed trap escaped as ordinary or terminal event");
            }
        }, Reason::Incomplete);
        check(tape.last_phase() == Phase::Trapped && !native.ready && !native.selected && tape.last_cut() &&
              tape.last_cut()->function == expected.trap.function && tape.last_cut()->block == expected.trap.block &&
              vm->steps() == reference.steps() && vm->tick() == reference.tick(),
              "canonical resource/overflow trap synthesized a host completion or changed its exact site");
        std::cout << "host tape refused canonical trap: type=" << static_cast<unsigned>(expected.trap.kind)
                  << " reason=" << expected.trap.reason << " steps=" << reference.steps()
                  << " tick=" << reference.tick() << '\n';
        refused([&] { (void)tape.encode(); }, Reason::Incomplete);
        vm.reset();
        check(native.abandoned == 1, "abort did not drain the outstanding resident strict receipt");
    }
}

struct PeerRun {
    Run ledger;
    std::vector<std::array<std::uint64_t, 3>> boundary;
    bool operator==(const PeerRun&) const = default;
};

PeerRun drive_peer(nvm::Execution& vm, Probe* proof, Tape* tape, bool cancelled, unsigned slice,
                   bool require_retirement = true) {
    std::optional<std::uint64_t> sequence;
    std::vector<std::array<std::uint64_t, 3>> order;
    std::uint64_t parked_collections = 0;
    unsigned notices = 0, replies = 0;
    bool peer_overlap_cut = false;
    for (unsigned i = 0; i < 6000; ++i) {
        const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
        if (!event) continue;
        order.push_back({static_cast<std::uint64_t>(event->kind), vm.tick(), vm.steps()});
        switch (event->kind) {
        case Kind::HostRequest:
            check(!sequence && event->overlapping && event->task && !event->started,
                  "expected the one scoped ordinary host request");
            sequence = event->request.sequence;
            parked_collections = vm.collections();
            break;
        case Kind::Poll:
            if (proof && proof->poll_peers > proof->retired_peers && !proof->ready) peer_overlap_cut = true;
            break;
        case Kind::Cancel:
            check(sequence && event->sequence == *sequence && cancelled && notices++ == 0,
                  "unexpected resident peer-mode host notice");
            break;
        case Kind::Waiting:
            check(sequence && !replies && notices == cancelled && vm.collections() > parked_collections,
                  "did not reach actual pending host Waiting after natural collection");
            if (proof && tape && tape->recording() && require_retirement)
                check(peer_overlap_cut && proof->retired_peers && !proof->ready && proof->first_peer_task &&
                      proof->first_host_task && proof->first_peer_task != proof->first_host_task &&
                      proof->first_peer_step < vm.steps(),
                      "no useful physical peer retired before the still-pending host answer");
            if (tape && !tape->recording()) Probe::settle_virtual(vm, *sequence);
            else vm.deliver(*sequence, cancelled ? nvm::HostCompletion::failed({15, {}, {}}) :
                                                  nvm::HostCompletion::ok({7, {}, {}}));
            ++replies;
            break;
        case Kind::Completed:
            check(!event->status && replies == 1 && notices == cancelled, "resident peer output changed");
            return {{vm.steps(), vm.tick(), vm.collections(), vm.peak_heap_cells(), vm.peak_pending_requests(),
                     vm.function_steps(), {}}, std::move(order)};
        default:
            throw std::runtime_error("unexpected resident peer terminal");
        }
    }
    throw std::runtime_error("resident peer fixture did not terminate");
}

void peer_cases(std::span<const std::uint8_t> raw, nvm::RunLimits reference_limits) {
    constexpr auto policy = Tape::Policy::ScalarHostPair;
    using Reason = nvm::ResidentFifoRejected::Reason;
    for (bool cancelled : {false, true}) {
        const std::vector<std::string> args(cancelled, "cancel");
        Tape tape(raw, args, Tape::max_records, policy);
        nvm::Execution reference(tape.image(), args, reference_limits);
        const auto expected = drive_peer(reference, nullptr, nullptr, cancelled, 1);
        Probe capture;
        auto native = Probe::start(tape.image(), args, capture, &tape);
        check(drive_peer(*native, &capture, &tape, cancelled, 0) == expected && tape.complete() &&
              tape.host_peer() && tape.host_peer()->task == capture.first_peer_task &&
              tape.host_peer()->step == capture.first_peer_step && capture.notices == cancelled &&
              capture.ready == 1 && capture.selected == 1 &&
              native->resident_scope_stats()->workers_started == 2 &&
              native->resident_scope_stats()->workers_joined == 2,
              "actual W2 resident capture is not reference-equivalent");
        const auto encoded = tape.encode();
        for (unsigned slice : {0, 1, 7}) {
            Tape playback(raw, args, encoded, policy);
            Probe replay;
            auto vm = Probe::start(playback.image(), args, replay, &playback);
            check(drive_peer(*vm, &replay, &playback, cancelled, slice) == expected && playback.complete() &&
                  replay.ready == 1 && replay.selected == 1 && !replay.poll_peers && !replay.retired_peers &&
                  playback.incarnation() != tape.incarnation() &&
                  vm->resident_scope_stats()->workers_started == 1 &&
                  vm->resident_scope_stats()->workers_joined == 1,
                  "fresh W1 no-effect execution changed actual Poll order or result");
        }
        std::cout << "host resident W2 to W1: cancelled=" << cancelled << " retained=" << capture.poll_peers
                  << " retired=" << capture.retired_peers << " first=" << capture.first_peer_step
                  << " host_task=" << capture.first_host_task << " peer_task=" << capture.first_peer_task
                  << " steps=" << expected.ledger.steps << " polls=" << std::ranges::count_if(expected.boundary,
                      [](const auto& event) { return event[0] == static_cast<unsigned>(Kind::Poll); }) << '\n';
    }

    // The same ordinary scope can cancel before either sibling owns a
    // runnable turn. The serial oracle still sees the true host notice and
    // payload, but there is no admissible physical peer and no W2 archive.
    const std::vector<std::string> cancelled_input(2, "pre-cancel");
    Tape no_peer(raw, cancelled_input, Tape::max_records, policy);
    nvm::Execution cancelled_reference(no_peer.image(), cancelled_input, reference_limits);
    const auto cancelled_result = drive_peer(cancelled_reference, nullptr, nullptr, true, 1);
    Probe cancelled_proof;
    auto cancelled_vm = Probe::start(no_peer.image(), cancelled_input, cancelled_proof, &no_peer);
    refused([&] { (void)drive_peer(*cancelled_vm, &cancelled_proof, &no_peer, true, 0, false); }, Reason::Incomplete);
    check(no_peer.last_phase() == Tape::Phase::Completed && !cancelled_proof.poll_peers &&
          !cancelled_proof.retired_peers && cancelled_proof.notices == 1 && cancelled_proof.ready == 1 &&
          cancelled_proof.selected == 1 && cancelled_vm->steps() == cancelled_result.ledger.steps &&
          cancelled_vm->tick() == cancelled_result.ledger.tick &&
          cancelled_vm->resident_scope_stats()->pair_cancel_refusals > 0,
          "cancelled ordinary peers did not refuse native admission at their real canonical scope");
    refused([&] { (void)no_peer.encode(); }, Reason::Incomplete);
    std::cout << "canonical pre-cancellation refused native siblings without changing charged steps\n";

    // Try to change the actual provider frontier at the exact Poll that holds
    // one detached peer. This closed tape refuses it before root/wake/queue/credit.
    Tape invalid(raw, {}, Tape::max_records, policy);
    Probe proof;
    auto vm = Probe::start(invalid.image(), {}, proof, &invalid);
    const auto issue = vm->advance();
    check(issue.kind == Kind::HostRequest && proof.parked == 1, "revocation control did not park the real host");
    bool attempted = false;
    for (unsigned i = 0; i < 6000; ++i) {
        const auto event = vm->advance();
        check(event.kind == Kind::Poll, "revocation control missed the actual Poll frontier");
        if (proof.poll_peers <= proof.retired_peers) continue;
        const auto steps = vm->steps(), tick = vm->tick(), retired = proof.retired_peers, revoked = proof.revoked_peers;
        refused([&] { vm->deliver(issue.request.sequence, nvm::HostCompletion::ok({7, {}, {}})); }, Reason::Incomplete);
        check(vm->steps() == steps && vm->tick() == tick && proof.retired_peers == retired &&
              proof.revoked_peers == revoked + 1 && !proof.ready && !proof.selected,
              "changed frontier spent a peer or published a host wake");
        attempted = true;
        break;
    }
    check(attempted, "no actual copied peer was revoked");
    refused([&] { (void)invalid.encode(); }, Reason::Incomplete);
    vm.reset();
    check(proof.abandoned == 1, "revoked tape left a live host receipt after teardown");
    std::cout << "mandatory Poll frontier refusal left canonical task state unspent\n";
}

}

int main(int argc, char** argv) try {
    using namespace neura;
    check(argc == 2 || argc == 3, "expected installed SDK compiled media");
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), {});
    const auto image = nvr::load(raw);
    const std::vector<std::uint8_t> modes{2};
    nvm::RunLimits limits;
    limits.jit = jit::Mode::Off;
    limits.tier = 0;
    limits.task_quantum = 1;
    limits.max_tasks = 4;
    limits.max_steps = 4096;
    limits.max_heap_cells = 1600;
    limits.max_pending_requests = 1;
    limits.host_modes = &modes;
    limits.profile = true;
    for (std::size_t mode = 0; mode <= 3; ++mode) for (std::size_t slice : {0, 1, 7}) {
        const std::vector<std::string> args(mode, "case");
        nvm::Execution reference(image, args, limits);
        Probe proof;
        auto resident = Probe::start(image, args, proof);
        const auto expected = drive(reference, nullptr, mode, slice);
        check(expected == drive(*resident, &proof, mode, slice), "reference/resident ledger or GC diverged");
        const auto stats = resident->resident_scope_stats();
        check(stats && stats->workers_started == 1 && stats->workers_joined == 1,
              "did not drain one actual native worker");
    }
    // Exercise settlement while the parent's own frame remains live and
    // provisionally selected across an advance_slice boundary.
    const auto settle_beside_parent = [&](nvm::Execution& vm, Probe* proof) -> Run {
        const auto first = vm.advance();
        check(first.kind == Kind::HostRequest && first.task != 0, "did not park an actual child");
        for (unsigned i = 0; i < 30; ++i) {
            const auto event = vm.advance_slice(1);
            check(!event || event->kind == Kind::Poll, "parent failed to obtain its own running frame");
            const auto before = vm.debug_position();
            if (event || before.task || !before.depth) continue;
            if (proof) {
                bool refused = false;
                try { (void)vm.advance_clock(1); }
                catch (const std::invalid_argument&) { refused = true; }
                check(refused, "private copied host scope admitted an external clock");
            }
            vm.deliver(first.request.sequence, nvm::HostCompletion::ok({7, {}, {}}));
            const auto after = vm.debug_position();
            check(before.task == after.task && before.function == after.function && before.depth == after.depth &&
                  before.block == after.block && (!proof || (proof->ready == 1 && !proof->selected)),
                  "completion displaced the running parent's real frame");
            const auto second = vm.advance();
            check(second.kind == Kind::HostRequest && second.task != first.task, "did not retire and issue the next child");
            vm.deliver(second.request.sequence, nvm::HostCompletion::ok({2, {}, {}}));
            const auto done = vm.advance();
            check(done.kind == Kind::Completed && done.status == 0 && (!proof || proof->selected == 2),
                  "early reply did not retire both children in canonical order");
            std::cout << "settled alongside live parent at " << before.function << ':' << before.block << '\n';
            return {vm.steps(), vm.tick(), vm.collections(), vm.peak_heap_cells(), vm.peak_pending_requests(),
                    vm.function_steps(), {}};
        }
        throw std::runtime_error("no live parent FrameStack cut reached");
    };
    Probe early;
    auto resident = Probe::start(image, {}, early);
    nvm::Execution reference(image, std::span<const std::string>{}, limits);
    check(settle_beside_parent(*resident, &early) == settle_beside_parent(reference, nullptr),
          "early settlement changed live authority accounting");
    Probe dropped;
    {
        auto resident = Probe::start(image, {}, dropped);
        check(resident->advance().kind == Kind::HostRequest && dropped.parked == 1, "destroy did not hold a real native wait");
    }
    check(dropped.abandoned == 1 && !dropped.ready && !dropped.selected, "destroy did not revoke the exact parked wait");
    limits.scheduler_execution = nvm::SchedulerExecution::ResidentScope;
    try {
        nvm::Execution rejected(image, {}, limits);
        (void)rejected.advance();
        check(false, "generic resident mode admitted an effectful image");
    } catch (const std::invalid_argument&) {}
    trace_cases(raw);
    if (argc == 3) {
        std::ifstream peer_media(argv[2], std::ios::binary);
        const std::vector<std::uint8_t> peer_bytes((std::istreambuf_iterator<char>(peer_media)), {});
        limits.scheduler_execution = nvm::SchedulerExecution::Reference;
        peer_cases(peer_bytes, limits);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
