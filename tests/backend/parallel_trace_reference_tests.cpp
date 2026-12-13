// Build tests/concurrency/replay/reference-clock.nra with neura build and pass
// its .nvr to this test. For overlap coverage, pass reference-sleep.nvr too.
// Link with neura_nvm and neura_hash. No live provider.
#include "nvm/parallel_trace_reference.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <charconv>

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

void check_authoritative_events(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 256, 1, 0, true};
    const auto serial = ref::record_overlap(image, profile);
    const auto paired = ref::record_overlap_scalar_pairs(image, profile);
    check(paired.committed_both > 0 && paired.capture.bytes == serial.bytes,
          "scalar workers changed authoritative archive order");
    check(ref::replay_overlap(image, profile, paired.capture.bytes) == serial.report,
          "workerless replay did not verify authoritative operations");
    check(serial.report.outcome == 11 && serial.report.peak_pending == 2,
          "archived application must observe both virtual cancellations");

    trace::Manifest manifest;
    std::copy_n(serial.bytes.begin() + 8, manifest.size(), manifest.begin());
    const auto archive = trace::decode(serial.bytes, manifest, profile.max_events);
    std::array<unsigned, 8> counts{};
    std::vector<trace::Operation> ops;
    unsigned typed = 0;
    for (const auto& [sequence, op] : archive.events) {
        (void)sequence;
        ops.push_back(op);
        if (op.kind == trace::Kind::scheduler) {
            ++counts.at(op.site);
            check(op.occurrence == typed++, "selected lifecycle events have one monotonic identity sequence");
        }
    }
    auto count = [&](trace::SchedulerEvent kind) { return counts[static_cast<unsigned>(kind)]; };
    check(typed > 0 && typed == serial.report.archived_scheduler_events && ops.size() == typed + 9 &&
          count(trace::SchedulerEvent::spawn) == 2 && count(trace::SchedulerEvent::start) == 3 &&
          count(trace::SchedulerEvent::park) > 0 && count(trace::SchedulerEvent::wake) > 0 &&
          count(trace::SchedulerEvent::finish) == 2 && count(trace::SchedulerEvent::cancel_scope) == 1 &&
          count(trace::SchedulerEvent::deadline) == 1,
          "missing authoritative lifecycle or deadline coverage");

    auto with_ops = [&](const std::vector<trace::Operation>& mutant) {
        trace::Journal journal(manifest, mutant.size());
        for (const auto& op : mutant) {
            auto ticket = journal.reserve();
            check(ticket && ticket->commit([&]() noexcept { return op; }), "rebuild fixture envelope");
        }
        check(journal.finish(archive.outcome), "complete edited archive");
        return journal.encode();
    };
    const auto first_spawn = std::ranges::find_if(ops, [](const auto& op) {
        return op.kind == trace::Kind::scheduler && op.site == static_cast<unsigned>(trace::SchedulerEvent::spawn);
    });
    check(first_spawn != ops.end(), "find task creation");
    const auto spawn_index = first_spawn - ops.begin();
    check(spawn_index > 0, "there are events before task creation");
    auto wrong_child = ops;
    ++wrong_child[spawn_index].object;
    expect(ref::Failure::diverged, [&] { ref::replay_overlap(image, profile, with_ops(wrong_child)); });

    auto reordered = ops;
    std::swap(reordered[spawn_index - 1], reordered[spawn_index]);
    expect(ref::Failure::diverged, [&] { ref::replay_overlap(image, profile, with_ops(reordered)); });

    auto missing = ops;
    missing.erase(missing.begin() + spawn_index);
    expect(ref::Failure::diverged, [&] { ref::replay_overlap(image, profile, with_ops(missing)); });

    auto premature = ops;
    const auto answer = std::ranges::find_if(premature, [](const auto& op) {
        return op.kind == trace::Kind::answer && op.site == 2;
    });
    check(answer != premature.end(), "find virtual cancellation delivery");
    std::rotate(premature.begin() + spawn_index, answer, answer + 1);
    expect(ref::Failure::diverged, [&] { ref::replay_overlap(image, profile, with_ops(premature)); });

    auto invalid_type = ops;
    invalid_type[spawn_index].site = 999;
    try {
        (void)with_ops(invalid_type);
        check(false, "invalid typed lifecycle event accepted");
    } catch (const trace::InvalidCapture&) {}

    auto limited = profile;
    limited.max_events = archive.events.size() - 1;
    expect(ref::Failure::incomplete, [&] { ref::record_overlap(image, limited); });

    auto old = profile;
    old.archive_task_events = false;
    const auto host_only = ref::record_overlap(image, old);
    check(host_only.report.archived_scheduler_events == 0 &&
          ref::replay_overlap(image, old, host_only.bytes) == host_only.report, "host-only profile remains compatible");
    for (bool old_input : {false, true}) {
        try {
            (void)ref::replay_overlap(image, old_input ? profile : old,
                                     old_input ? host_only.bytes : paired.capture.bytes);
            check(false, "profile without required scheduler semantics accepted");
        } catch (const trace::InvalidCapture&) {}
    }
    std::cout << "typed overlap: " << typed << " authoritative records + 9 virtual host records; "
              << count(trace::SchedulerEvent::spawn) << " spawns, " << count(trace::SchedulerEvent::finish)
              << " finishes; workerless replay and four semantic negative cases passed\n";
}

void check_queued_archive(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 4096, 1, 7, true, true};
    const auto serial = ref::record_overlap(image, profile);
    for (unsigned width : {2, 4, 8}) {
        const auto capture = ref::record_overlap_queued(image, profile, width);
        check(capture.capture.bytes == serial.bytes && capture.capture.report == serial.report &&
              capture.evidence.workers == width && capture.evidence.peak_worker_leases == width, "queued capture changed serial authority order or host effects");
        const auto workerless = ref::replay_overlap(image, profile, capture.capture.bytes);
        check(workerless == serial.report && workerless.outcome == 11 && workerless.peak_pending == 2 &&
              workerless.archived_scheduler_events > 0 && workerless.requests == 3,
              "queued archive failed workerless virtual cancellation replay");
        std::array<unsigned, 2> transitions{};
        std::array<unsigned, 2> writes{};
        unsigned index = 0;
        for (const unsigned replay_width : {1U, width}) {
            const auto restored = ref::replay_overlap_queued(image, profile, capture.capture.bytes, replay_width);
            check(restored.report == serial.report && restored.evidence.workers == replay_width &&
                  restored.evidence.applied_transitions > 0 && restored.evidence.applied_writes > 0 &&
                  restored.evidence.peak_worker_leases == replay_width,
                  "queued replay changed authoritative events or did not apply native worker deltas");
            transitions[index] = restored.evidence.applied_transitions;
            writes[index] = restored.evidence.applied_writes;
            ++index;
        }
        std::cout << "queued typed profile: captured width=" << width
                  << " transitions=" << capture.evidence.applied_transitions
                  << " writes=" << capture.evidence.applied_writes
                  << " peak_worker_leases=" << capture.evidence.peak_worker_leases
                  << " workerless_replay=match"
                  << " replay_width_1_transitions=" << transitions[0]
                  << " replay_original_width_transitions=" << transitions[1]
                  << " replay_width_1_writes=" << writes[0]
                  << " replay_original_width_writes=" << writes[1]
                  << " typed_records=" << serial.report.archived_scheduler_events
                  << " live_provider_effects=0\n";
        if (width == 4) {
            // Keep checksum and record shape valid; only the virtual
            // cancellation outcome is impossible under the typed profile.
            trace::Manifest manifest;
            std::copy_n(capture.capture.bytes.begin() + 8, manifest.size(), manifest.begin());
            const auto archived = trace::decode(capture.capture.bytes, manifest, profile.max_events);
            trace::Journal wrong(manifest, archived.events.size());
            unsigned altered = 0;
            for (const auto& event : archived.events) {
                auto op = event.operation;
                if (op.kind == trace::Kind::answer && op.site == 2) {
                    op.result = 0;
                    ++altered;
                }
                auto ticket = wrong.reserve();
                check(ticket && ticket->commit([&]() noexcept { return op; }), "construct wrong-effect trace");
            }
            check(altered == 2 && wrong.finish(archived.outcome), "archive altered cancellation outcomes");
            expect(ref::Failure::diverged, [&] { ref::replay_overlap_queued(image, profile, wrong.encode(), 1); });
        }
        expect(ref::Failure::unsupported, [&] { ref::record_overlap_queued(image, profile, 1); });
        expect(ref::Failure::unsupported, [&] { ref::replay_overlap_queued(image, profile, capture.capture.bytes, 3); });
        auto host_only = profile;
        host_only.archive_task_events = false;
        expect(ref::Failure::unsupported, [&] { ref::record_overlap_queued(image, host_only, width); });
    }
}

void check_channel_archive(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 4096, 1, 7, true, true, true};
    const auto oracle = ref::record_overlap(image, profile);
    check(oracle.report.archived_channel_commits == 8 && oracle.report.outcome == 11,
          "reference run did not observe eight successful outcomes and three correct task results");
    for (const auto width : {2U, 4U, 8U}) {
        const auto captured = ref::record_overlap_queued(image, profile, width);
        check(captured.capture.bytes == oracle.bytes && captured.capture.report == oracle.report &&
              captured.evidence.applied_transitions > 0, "queued scalar delta changed channel truth");
        check(ref::replay_overlap(image, profile, captured.capture.bytes) == oracle.report &&
              ref::replay_overlap_queued(image, profile, captured.capture.bytes, 1).report == oracle.report &&
              ref::replay_overlap_queued(image, profile, captured.capture.bytes, width).report == oracle.report,
              "cross-width replay did not reproduce actual channel outcomes");
    }

    trace::Manifest manifest;
    std::copy_n(oracle.bytes.begin() + 8, manifest.size(), manifest.begin());
    const auto captured = trace::decode(oracle.bytes, manifest, profile.max_events);
    std::array<unsigned, 7> coverage{};
    std::vector<trace::Operation> records;
    std::vector<std::size_t> channel_indices;
    for (const auto& event : captured.events) {
        if (event.operation.kind == trace::Kind::channel_commit) {
            const auto& op = event.operation;
            check(op.occurrence == channel_indices.size(), "channel occurrence ordering");
            ++coverage.at(op.site);
            channel_indices.push_back(records.size());
        }
        records.push_back(event.operation);
    }
    auto count = [&](trace::ChannelEvent type) { return coverage[static_cast<unsigned>(type)]; };
    check(count(trace::ChannelEvent::buffered_send) == 3 && count(trace::ChannelEvent::buffered_receive) == 3 &&
          count(trace::ChannelEvent::handoff_send) + count(trace::ChannelEvent::handoff_receive) == 1 &&
          count(trace::ChannelEvent::cancelled_receive) == 1, "required typed channel outcome families absent");

    auto edit = [&](unsigned action) {
        auto mutated = records;
        if (action == 0) {
            auto& transfer = mutated[channel_indices.front()];
            check(transfer.result == 37, "direct handoff retained the copied scalar");
            ++transfer.result;
        } else if (action == 1) {
            mutated.erase(mutated.begin() + channel_indices.back());
        } else {
            std::swap(mutated[channel_indices.front()], mutated[channel_indices.back()]);
        }
        trace::Journal journal(manifest, mutated.size());
        for (const auto& op : mutated) {
            auto ticket = journal.reserve();
            check(ticket && ticket->commit([&]() noexcept { return op; }), "form semantically invalid channel archive");
        }
        check(journal.finish(captured.outcome), "seal invalid ordering fixture");
        return journal.encode();
    };
    for (unsigned action = 0; action < 3; ++action) {
        expect(ref::Failure::diverged, [&] { ref::replay_overlap_queued(image, profile, edit(action), 1); });
    }
    auto too_short = profile;
    too_short.max_events = captured.events.size() - 1;
    expect(ref::Failure::incomplete, [&] { ref::record_overlap(image, too_short); });
    auto no_channel_records = profile;
    no_channel_records.archive_channel_commits = false;
    try {
        (void)ref::replay_overlap(image, no_channel_records, oracle.bytes);
        check(false, "older profile accepted an archive with required channel commitments");
    } catch (const trace::InvalidCapture&) {}
    auto unsupported = profile;
    unsupported.overlap_variant = 6; // Fixture attempts a Close not covered by this profile.
    expect(ref::Failure::unsupported, [&] { ref::record_overlap(image, unsupported); });
    std::cout << "typed channel proof: 3 buffered sends, 3 buffered receives, 1 direct handoff, "
                 "1 cancelled receiver; widths 2/4/8 record and workerless/1/original replay passed\n";
}

void check_select_archive(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 4096, 1, 7, true, true, true, true};
    const auto oracle = ref::record_overlap(image, profile);
    check(oracle.report.archived_select_commits == 1 && oracle.report.archived_channel_commits == 12 &&
          oracle.report.outcome == 11, "only one select arm may consume either queued value");
    for (const auto width : {2U, 4U, 8U}) {
        const auto capture = ref::record_overlap_queued(image, profile, width);
        check(capture.capture.bytes == oracle.bytes && capture.capture.report == oracle.report &&
              capture.evidence.applied_transitions > 0 &&
              ref::replay_overlap(image, profile, capture.capture.bytes) == oracle.report &&
              ref::replay_overlap_queued(image, profile, capture.capture.bytes, 1).report == oracle.report &&
              ref::replay_overlap_queued(image, profile, capture.capture.bytes, width).report == oracle.report,
              "queued replay changed the select decision or losing receive");
    }
    trace::Manifest manifest;
    std::copy_n(oracle.bytes.begin() + 8, manifest.size(), manifest.begin());
    const auto archive = trace::decode(oracle.bytes, manifest, profile.max_events);
    std::vector<trace::Operation> ops;
    std::size_t selected = 0;
    for (const auto& event : archive.events) {
        const auto& op = event.operation;
        if (op.kind == trace::Kind::select_commit) {
            check(selected == 0 && op.site == 0, "the ready first arm commits once");
            selected = ops.size();
        }
        ops.push_back(op);
    }
    check(selected > 0 && selected + 1 < ops.size(), "select has source and later observations");
    const auto winner = ops[selected].object;
    const auto loser = static_cast<std::uint32_t>(ops[selected].input);
    check(ops[selected - 1].kind == trace::Kind::channel_commit && ops[selected - 1].object == winner &&
          ops[selected - 1].result == 41, "select follows exactly one winning dequeue");
    check(std::ranges::any_of(std::span(ops).subspan(selected + 1), [&](const auto& op) {
        return op.kind == trace::Kind::channel_commit && op.object == loser &&
               op.site == static_cast<unsigned>(trace::ChannelEvent::buffered_receive) && op.result == 59;
    }), "losing queue remains intact for a later ordinary receive");
    for (unsigned fault = 0; fault < 3; ++fault) {
        auto edited = ops;
        if (fault == 0) edited[selected].site = 1;
        if (fault == 1) edited.erase(edited.begin() + selected);
        if (fault == 2) std::swap(edited[selected], edited[selected - 1]);
        trace::Journal journal(manifest, edited.size());
        for (const auto& op : edited) {
            auto ticket = journal.reserve();
            check(ticket && ticket->commit([&]() noexcept { return op; }), "construct edited select archive");
        }
        check(journal.finish(archive.outcome), "seal edited select archive");
        expect(ref::Failure::diverged, [&] { ref::replay_overlap_queued(image, profile, journal.encode(), 1); });
    }
    auto duplicate = profile;
    duplicate.overlap_variant = 5;
    expect(ref::Failure::unsupported, [&] { ref::record_overlap(image, duplicate); });
    std::cout << "typed select: one winning dequeue (41), losing buffer intact (59), "
                 "widths 2/4/8 plus workerless/1/original replay passed\n";
}

void check_parked_select_archive(const char* path) {
    const auto image = read_image(path);
    for (const bool delivered : {true, false}) {
        const ref::Profile profile{100'000, 4096, 1, delivered ? 7U : 2U, true, true, true, true, true};
        const auto oracle = ref::record_overlap(image, profile);
        check(oracle.report.outcome == 11 && oracle.report.archived_select_registrations == 1 &&
              oracle.report.archived_select_commits == 1, "parked select must commit exactly one outcome");
        for (const auto width : {2U, 4U, 8U}) {
            const auto capture = ref::record_overlap_queued(image, profile, width);
            check(capture.capture.bytes == oracle.bytes && capture.capture.report == oracle.report &&
                  capture.evidence.applied_transitions > 0 &&
                  ref::replay_overlap(image, profile, capture.capture.bytes) == oracle.report &&
                  ref::replay_overlap_queued(image, profile, capture.capture.bytes, 1).report == oracle.report &&
                  ref::replay_overlap_queued(image, profile, capture.capture.bytes, width).report == oracle.report,
                  "queued replay changed a parked select registration or commitment");
        }
        trace::Manifest manifest;
        std::copy_n(oracle.bytes.begin() + 8, manifest.size(), manifest.begin());
        const auto archive = trace::decode(oracle.bytes, manifest, profile.max_events);
        std::vector<trace::Operation> ops;
        std::size_t wait = 0, resolved = 0;
        for (const auto& event : archive.events) {
            const auto& op = event.operation;
            if (op.kind == trace::Kind::select_commit) {
                if (op.phase == 1) wait = ops.size();
                else resolved = ops.size();
            }
            ops.push_back(op);
        }
        check(wait > 0 && resolved > wait, "exact parked registration precedes resolution");
        const auto& registration = ops[wait];
        const auto& completion = ops[resolved];
        const auto right = static_cast<std::uint32_t>(completion.input);
        check(registration.task == completion.task && registration.occurrence == completion.occurrence &&
              registration.object == completion.object && static_cast<std::uint32_t>(registration.input) == right &&
              (completion.input >> 32) >= (registration.input >> 32) &&
              completion.phase == (delivered ? 2 : 3) && completion.site == (delivered ? 1U : 0U) &&
              completion.result == (delivered ? 1U : 2U), "parked select resolved a wrong task/arm/generation");
        const auto after = std::span(ops).subspan(resolved + 1);
        auto transfers = [&](std::uint64_t channel, std::uint64_t value, trace::ChannelEvent kind) {
            return std::ranges::count_if(after, [&](const auto& op) {
                return op.kind == trace::Kind::channel_commit && op.object == channel && op.result == value &&
                       op.site == static_cast<unsigned>(kind);
            });
        };
        check(transfers(completion.object, 83, trace::ChannelEvent::buffered_receive) == 1 &&
              transfers(right, 97, trace::ChannelEvent::buffered_receive) == 1 &&
              transfers(right, 71, trace::ChannelEvent::handoff_send) == (delivered ? 1 : 0),
              "loser or cancelled registration lost or duplicated a value");
        for (unsigned fault = 0; fault < 4; ++fault) {
            auto edited = ops;
            if (fault == 0) ++edited[wait].occurrence;
            if (fault == 1) edited.erase(edited.begin() + wait);
            if (fault == 2) std::swap(edited[wait], edited[resolved]);
            if (fault == 3) {
                edited[resolved].phase = delivered ? 3 : 2;
                edited[resolved].result = delivered ? 2 : 1;
            }
            trace::Journal journal(manifest, edited.size());
            for (const auto& op : edited) {
                auto ticket = journal.reserve();
                check(ticket && ticket->commit([&]() noexcept { return op; }), "construct invalid parked select archive");
            }
            check(journal.finish(archive.outcome), "seal edited parked select trace");
            expect(ref::Failure::diverged, [&] { ref::replay_overlap_queued(image, profile, journal.encode(), 1); });
        }
        auto too_short = profile;
        too_short.max_events = ops.size() - 1;
        expect(ref::Failure::incomplete, [&] { ref::record_overlap(image, too_short); });
        if (!delivered) {
            auto duplicate = profile;
            duplicate.overlap_variant = 0;
            expect(ref::Failure::unsupported, [&] { ref::record_overlap(image, duplicate); });
        }
        std::cout << "typed parked select: "
                  << (delivered ? "right-arm handoff delivered 71 once" : "scope cancelled without consuming either arm")
                  << "; both registrations retired; no stale receive of 83 or 97; widths 2/4/8 verified\n";
    }
}

void check_escrow_archive(const char* path) {
    const auto image = read_image(path);
    unsigned captures = 0, dual_replays = 0, single_lease_replays = 0, workerless_replays = 0;
    unsigned waves = 0, secondary_steps = 0, returned = 0, writes = 0;
    for (const auto quantum : {1U, 3U}) {
        for (const auto variant : {2U, 7U}) {
            const ref::Profile profile{100'000, 4096, quantum, variant, true, true, true, true, true};
            const auto oracle = ref::record_overlap(image, profile);
            for (unsigned repetition = 0; repetition < 4; ++repetition) {
                const auto dual = ref::record_overlap_escrow(image, profile, ref::EscrowMode::Dual);
                check(dual.capture.bytes == oracle.bytes && dual.capture.report == oracle.report &&
                      dual.evidence.workers == 2 && dual.evidence.waves > 0 && dual.evidence.secondary_steps > 0,
                      "dual escrow changed authoritative operations or did not retire a secondary packet");
                const auto workerless = ref::replay_overlap(image, profile, dual.capture.bytes);
                const auto one = ref::replay_overlap_escrow(image, profile, dual.capture.bytes, ref::EscrowMode::Single);
                const auto again = ref::replay_overlap_escrow(image, profile, dual.capture.bytes, ref::EscrowMode::Dual);
                check(workerless == oracle.report && one.report == oracle.report && again.report == oracle.report &&
                      one.evidence.workers == 1 && one.evidence.retired_steps > 0 &&
                      again.evidence.workers == 2 && again.evidence.secondary_steps > 0,
                      "escrow replay topology changed authoritative events or failed to use real worker leases");
                check(workerless.outcome == 11 && workerless.archived_select_registrations == 1 &&
                      workerless.archived_select_commits == 1 && workerless.requests == 3,
                      "expected one parked selection and one terminal outcome with virtual clock only");
                ++captures;
                ++dual_replays;
                ++workerless_replays;
                ++single_lease_replays;
                waves += dual.evidence.waves;
                secondary_steps += dual.evidence.secondary_steps;
                returned += dual.evidence.returned_steps;
                writes += dual.evidence.applied_writes;
            }
        }
    }
    check(captures == 16 && secondary_steps >= captures && writes >= captures,
          "coverage of dual escrow capture was vacuous");
    std::cout << "typed fixed dual escrow: " << captures << " captures, " << waves << " paired waves, "
              << secondary_steps << " accepted secondary steps, " << returned << " returned step credits, "
              << writes << " installed writes, " << workerless_replays << " workerless / "
              << dual_replays << " fixed-pair / " << single_lease_replays
              << " separate single-lease replays; no live effects\n";
}

void check_overlapped_escrow_archive(const char* path) {
    const auto image = read_image(path);
    for (unsigned width : {2U, 4U, 8U}) {
        unsigned captures = 0, authority_steps = 0, verified = 0, dispatched = 0, secondary_steps = 0;
        unsigned one_replays = 0, async_replays = 0, workerless_replays = 0, refills = 0;
        for (const auto quantum : {1U, 3U}) {
            for (const auto variant : {2U, 7U}) {
                const ref::Profile profile{100'000, 4096, quantum, variant, true, true, true, true, true};
                const auto oracle = ref::record_overlap(image, profile);
                for (unsigned repetition = 0; repetition < 2; ++repetition) {
                    const auto overlap = ref::record_overlap_escrow(image, profile, ref::EscrowMode::Overlapped, width);
                    check(overlap.capture.bytes == oracle.bytes && overlap.capture.report == oracle.report &&
                          overlap.evidence.workers == width && overlap.evidence.peak_escrows == width &&
                          overlap.evidence.peak_initial_graphs == width && overlap.evidence.refilled_slots > 0 &&
                          overlap.evidence.authority_steps_while_leased > 0 && overlap.evidence.overlapping_frames_dispatched > 0,
                          "wide escrow capture changed host/authority semantics or its evidence was vacuous");
                    const auto workerless = ref::replay_overlap(image, profile, overlap.capture.bytes);
                    ++workerless_replays;
                    const auto one = ref::replay_overlap_escrow(image, profile, overlap.capture.bytes,
                                                                ref::EscrowMode::Single);
                    ++one_replays;
                    const auto same = ref::replay_overlap_escrow(image, profile, overlap.capture.bytes,
                                                                  ref::EscrowMode::Overlapped, width);
                    ++async_replays;
                    check(workerless == oracle.report && one.report == oracle.report && same.report == oracle.report &&
                          one.evidence.workers == 1 && same.evidence.workers == width &&
                          same.evidence.peak_initial_graphs == width && same.evidence.refilled_slots > 0 &&
                          same.evidence.verified_initial_overlaps > 0 && same.evidence.secondary_steps > 0,
                          "overlap archive differed across the three execution comparators");
                    ++captures;
                    authority_steps += overlap.evidence.authority_steps_while_leased;
                    verified += overlap.evidence.verified_initial_overlaps;
                    dispatched += overlap.evidence.overlapping_frames_dispatched;
                    secondary_steps += overlap.evidence.secondary_steps;
                    refills += overlap.evidence.refilled_slots;
                }
                expect(ref::Failure::unsupported, [&] {
                    ref::replay_overlap_escrow(image, profile, oracle.bytes, ref::EscrowMode::Overlapped, 1);
                });
            }
        }
        check(captures == 8 && one_replays == captures && async_replays == captures && workerless_replays == captures &&
              authority_steps >= captures && verified >= captures && dispatched >= captures &&
              secondary_steps >= captures && refills >= captures, "wide escrow corpus was vacuous");
        std::cout << "typed overlapped escrow width=" << width << ": " << captures << " captures, "
                  << authority_steps << " authority steps, " << verified << " full-width overlap witnesses, "
                  << refills << " independent refills, " << dispatched << " restored dispatches, " << secondary_steps
                  << " secondary steps, " << workerless_replays << " workerless / " << one_replays << " single-lease / "
                  << async_replays << " original-width native replays, zero live effects\n";
    }
}

void check_escrow_gc_archive(const char* path) {
    const auto image = read_image(path);
    const ref::Profile profile{100'000, 8192, 7, 2, true, true, true, true, true, true};
    const auto oracle = ref::record_overlap(image, profile);
    check(oracle.report.outcome == 11 && oracle.report.requests == 3,
          "root values and later virtual select did not survive");
    for (const auto width : {2U, 4U, 8U}) {
        const auto record = ref::record_overlap_escrow(image, profile, ref::EscrowMode::Overlapped, width);
        check(record.capture.bytes == oracle.bytes && record.capture.report == oracle.report &&
              record.evidence.ordinary_collections > 0 && record.evidence.surviving_roots > 0 &&
              record.evidence.max_rooted_packets == width, "ordinary authority GC did not preserve full-width packet roots");
        const auto same = ref::replay_overlap_escrow(image, profile, record.capture.bytes, ref::EscrowMode::Overlapped, width);
        const auto one = ref::replay_overlap_escrow(image, profile, record.capture.bytes, ref::EscrowMode::Single);
        check(ref::replay_overlap(image, profile, record.capture.bytes) == oracle.report &&
              same.report == oracle.report && one.report == oracle.report &&
              same.evidence.ordinary_collections > 0 && same.evidence.max_rooted_packets == width &&
              same.evidence.surviving_roots > 0 && one.evidence.workers == 1,
              "GC pressure changed a typed archive outcome or failed to witness rooted escrow replay");
        std::cout << "typed ordinary authority GC width=" << width << " capture/replay sweeps "
                  << record.evidence.ordinary_collections << '/' << same.evidence.ordinary_collections
                  << ", validated root appearances " << record.evidence.surviving_roots << '/'
                  << same.evidence.surviving_roots << ", peak rooted packets " << width
                  << "; workerless and separate single-lease replay matched\n";
    }
    auto wrong = profile;
    wrong.authority_gc_fixture = false;
    try {
        (void)ref::replay_overlap(image, wrong, oracle.bytes);
        check(false, "different heap-limit profile accepted GC fixture archive");
    } catch (const trace::InvalidCapture&) {}
}

void check_peer_steal_archive(const char* path) {
    const auto image = read_image(path);
    unsigned cases = 0, record_resumes = 0, replay_resumes = 0;
    for (const auto width : {2U, 4U, 8U}) {
        for (const auto variant : {2U, 7U}) {
            // Distinct actual delivery vs scope cancellation and quantum.
            const auto quantum = variant == 2 ? 3U : 1U;
            const ref::Profile profile{100'000, 4096, quantum, variant, true, true, true, true, true};
            const auto oracle = ref::record_overlap(image, profile);
            const auto capture = ref::record_overlap_escrow(image, profile, ref::EscrowMode::OverlappedLocalYield, width);
            check(capture.capture.bytes == oracle.bytes && capture.capture.report == oracle.report &&
                  capture.evidence.peak_escrows == width && capture.evidence.native_yields > 0 &&
                  capture.evidence.peer_steals > 0 && capture.evidence.verified_peer_resumes > 0,
                  "native local yield or peer resume was vacuous or altered the typed archive");
            const auto same = ref::replay_overlap_escrow(image, profile, capture.capture.bytes,
                                                         ref::EscrowMode::OverlappedLocalYield, width);
            const auto single = ref::replay_overlap_escrow(image, profile, capture.capture.bytes, ref::EscrowMode::Single);
            check(ref::replay_overlap(image, profile, capture.capture.bytes) == oracle.report &&
                  single.report == oracle.report && single.evidence.workers == 1 &&
                  same.report == oracle.report && same.evidence.verified_peer_resumes > 0,
                  "peer-resumed archive did not replay in original, single-lease and workerless modes");
            ++cases;
            record_resumes += capture.evidence.verified_peer_resumes;
            replay_resumes += same.evidence.verified_peer_resumes;
            std::cout << "typed native peer-resume width=" << width << " quantum=" << quantum
                      << " outcome=" << (variant == 2 ? "virtual scope cancellation" : "direct parked-select handoff")
                      << ": capture/replay yields " << capture.evidence.native_yields << '/' << same.evidence.native_yields
                      << ", steals " << capture.evidence.peer_steals << '/' << same.evidence.peer_steals
                      << ", witnessed successor graphs " << capture.evidence.verified_peer_resumes << '/'
                      << same.evidence.verified_peer_resumes << '\n';
        }
    }
    check(cases == 6 && record_resumes >= cases && replay_resumes >= cases, "peer-resume matrix coverage absent");
}

void check_overlap_corpus(const char* path, unsigned repeats) {
    const auto image = read_image(path);
    constexpr unsigned variants = 8;
    constexpr std::array<unsigned, 4> quanta{1, 2, 3, 7};
    unsigned captures = 0, replayed = 0, joined_workers = 0, evaluated_pairs = 0, committed_pairs = 0;
    unsigned deadlines = 0, notices = 0, completions = 0;
    std::uint64_t logical_events = 0;
    std::set<trace::Manifest> shapes, archive_digests;
    std::set<std::uint64_t> deadline_values, sleep_inputs;
    std::set<std::pair<std::uint64_t, std::uint64_t>> cancel_tick_order;
    for (const auto quantum : quanta) {
        for (unsigned variant = 0; variant < variants; ++variant) {
            const ref::Profile profile{100'000, 9, quantum, variant};
            const auto serial = ref::record_overlap(image, profile);
            trace::Manifest manifest;
            std::copy_n(serial.bytes.begin() + 8, manifest.size(), manifest.begin());
            const auto archive = trace::decode(serial.bytes, manifest, profile.max_events);
            std::array<std::uint64_t, 2> cancel_ticks{};
            unsigned cancel_count = 0, deadline_count = 0, answer_count = 0;
            for (const auto& event : archive.events) {
                const auto& op = event.operation;
                if (op.kind == trace::Kind::shared && op.site == 3) {
                    deadline_values.insert(op.result);
                    ++deadline_count;
                }
                if (op.kind == trace::Kind::intent && op.site == 2) sleep_inputs.insert(op.input);
                if (op.kind == trace::Kind::resolve && op.site == 2) cancel_ticks.at(cancel_count++) = op.input;
                if (op.kind == trace::Kind::answer && op.site == 2) {
                    check(op.result == 15, "invalid sleep cancellation code");
                    ++answer_count;
                }
            }
            check(cancel_count == 2 && answer_count == 2 && deadline_count == 1 && archive.events.size() == 9,
                  "wrong virtual deadline, cancellation or completion count");
            cancel_tick_order.emplace(cancel_ticks[0], cancel_ticks[1]);
            neura::util::Sha256 digest;
            digest.update(serial.bytes);
            archive_digests.insert(digest.finish());
            try {
                for (unsigned repetition = 0; repetition < repeats; ++repetition) {
                    const auto actual = ref::record_overlap_scalar_pairs(image, profile);
                    const auto replay = ref::replay_overlap(image, profile, actual.capture.bytes);
                    check(actual.capture.bytes == serial.bytes && serial.report == actual.capture.report &&
                          replay == serial.report, "workerless replay or observable semantics changed");
                    check(replay.outcome == 11 && replay.peak_pending == 2 && replay.requests == 3,
                          "both cancelled child results reach the application");
                    check(actual.committed_both > 0 && actual.workers_started == 2 && actual.workers_stopped == 2,
                          "a required corpus case fell back to serial");
                    shapes.insert(replay.scheduler_digest);
                    evaluated_pairs += actual.pairs;
                    committed_pairs += actual.committed_both;
                    joined_workers += actual.workers_started;
                    logical_events += replay.scheduler_events;
                    deadlines += deadline_count;
                    notices += cancel_count;
                    completions += answer_count;
                    ++captures;
                    ++replayed;
                }
            } catch (const std::exception& error) {
                throw std::runtime_error("corpus quantum=" + std::to_string(quantum) + ", variant=" +
                                         std::to_string(variant) + ": " + error.what());
            }

            // Quantum and input fixture choices are profile identity, not
            // arbitrary extra run/replay configuration.
            auto wrong = profile;
            wrong.overlap_variant ^= 1U;
            try {
                (void)ref::replay_overlap(image, wrong, serial.bytes);
                check(false, "wrong fixture variant was accepted");
            } catch (const trace::InvalidCapture&) {}
            wrong = profile;
            wrong.overlap_quantum = quantum == 1 ? 2 : 1;
            try {
                (void)ref::replay_overlap(image, wrong, serial.bytes);
                check(false, "wrong scheduler quantum was accepted");
            } catch (const trace::InvalidCapture&) {}
        }
    }
    const auto configs = quanta.size() * variants;
    check(captures == configs * repeats && captures == replayed && archive_digests.size() == configs &&
          committed_pairs >= captures && joined_workers == 2 * captures && notices == 2 * captures,
          "partial corpus qualification counters");
    check(shapes.size() > 1 && deadline_values == std::set<std::uint64_t>{5'000'000, 17'000'000} &&
          sleep_inputs == std::set<std::uint64_t>{3'000'000'000, 7'000'000'000, 9'000'000'000} &&
          cancel_tick_order.size() > 1, "required timing/ordering diversity not exercised");
    std::cout << "internal_scalar_replay_corpus"
              << " configurations=" << configs
              << " quanta=" << quanta.size()
              << " input_variants=" << variants
              << " repeats_per_configuration=" << repeats
              << " captures=" << captures
              << " workerless_replays=" << replayed
              << " worker_starts_and_joins=" << joined_workers
              << " evaluated_pairs=" << evaluated_pairs
              << " both_committed_pairs=" << committed_pairs
              << " logical_events=" << logical_events
              << " distinct_event_digests=" << shapes.size()
              << " distinct_archives=" << archive_digests.size()
              << " virtual_deadlines=" << deadlines
              << " distinct_deadline_values=" << deadline_values.size()
              << " distinct_sleep_inputs=" << sleep_inputs.size()
              << " cancellation_notices=" << notices
              << " cancellation_outcomes=" << completions
              << " distinct_cancel_tick_pairs=" << cancel_tick_order.size()
              << " live_provider_dispatches=0 general_parallel_qualification=not_run\n";
}

void check_bounded_replay_qualification(const char* image_path);

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--qualification") {
        try {
            check_bounded_replay_qualification(argv[2]);
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "bounded replay qualification refused: " << error.what() << '\n';
            return 1;
        }
    }
    check(argc >= 2 && argc <= 4, "pass scoped clock, optional sleep and optional corpus repetitions");
    if (argc == 4) {
        unsigned repeats = 0;
        const std::string_view argument(argv[3]);
        const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), repeats);
        check(parsed.ec == std::errc{} && parsed.ptr == argument.data() + argument.size() &&
              repeats >= 1 && repeats <= 64, "corpus repetitions must be between 1 and 64");
        check_overlap_corpus(argv[2], repeats);
        return 0;
    }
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
    if (argc == 3) {
        check_overlap(argv[2]);
        check_authoritative_events(argv[2]);
        check_queued_archive(argv[2]);
        check_channel_archive(argv[2]);
        check_select_archive(argv[2]);
        check_parked_select_archive(argv[2]);
        check_escrow_archive(argv[2]);
        check_overlapped_escrow_archive(argv[2]);
        check_escrow_gc_archive(argv[2]);
        check_peer_steal_archive(argv[2]);
    }
}
