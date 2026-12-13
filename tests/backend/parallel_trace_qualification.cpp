// Release evidence for the current bounded internal reference profile.
// Distinct logical configurations, logical event streams, and native
// topology witnesses are deliberately counted separately.
#include "nvm/parallel_trace_reference.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <tuple>

namespace {
namespace pt = neura::nvm::parallel_trace;
namespace ref = pt::reference;
using neura::util::Sha256;
enum class Route { Channel, Immediate, Parked, Rooted };
enum class Selected { None, Ready, Delivery, Cancellation };

struct Case {
    const char* name;
    Route route;
    unsigned quantum, variant;
    Selected selected;
};
constexpr std::array matrix{
    Case{"buffered-and-direct", Route::Channel, 1, 7, Selected::None},
    Case{"buffered-and-direct-alt", Route::Channel, 3, 1, Selected::None},
    Case{"two-ready-select", Route::Immediate, 1, 7, Selected::Ready},
    Case{"parked-delivery-q1", Route::Parked, 1, 7, Selected::Delivery},
    Case{"parked-delivery-q3", Route::Parked, 3, 7, Selected::Delivery},
    Case{"parked-deadline-q1", Route::Parked, 1, 2, Selected::Cancellation},
    Case{"parked-deadline-q3", Route::Parked, 3, 2, Selected::Cancellation},
    Case{"rooted-gc-deadline", Route::Rooted, 7, 2, Selected::Cancellation},
    Case{"rooted-gc-delivery", Route::Rooted, 7, 7, Selected::Delivery},
};
constexpr std::array widths{2U, 4U, 8U};

void require(bool valid, std::string_view what) {
    if (!valid) throw std::runtime_error(std::string(what));
}

ref::Profile profile(const Case& c) {
    ref::Profile result;
    result.max_steps = 100'000;
    result.max_events = 8192;
    result.overlap_quantum = c.quantum;
    result.overlap_variant = c.variant;
    result.archive_task_events = result.wide_scalar_fixture = result.archive_channel_commits = true;
    result.archive_select_commits = c.route != Route::Channel;
    result.archive_parked_selects = c.route == Route::Parked || c.route == Route::Rooted;
    result.authority_gc_fixture = c.route == Route::Rooted;
    return result;
}

std::string_view route(const Case& c) {
    switch (c.route) {
    case Route::Channel: return "queued-scalar-channel";
    case Route::Immediate: return "queued-immediate-select";
    case Route::Parked: return "escrow-peer-resume";
    case Route::Rooted: return "gc-rooted-escrow";
    }
    return "unsupported";
}

std::string_view selection_name(Selected selected) {
    switch (selected) {
    case Selected::None: return "none";
    case Selected::Ready: return "immediate-winner";
    case Selected::Delivery: return "parked-delivered";
    case Selected::Cancellation: return "parked-cancelled";
    }
    return "unsupported";
}

std::string hex(const pt::Manifest& value) {
    constexpr std::string_view alphabet = "0123456789abcdef";
    std::string result;
    result.reserve(value.size() * 2);
    for (const auto byte : value) {
        result.push_back(alphabet[byte >> 4]);
        result.push_back(alphabet[byte & 15]);
    }
    return result;
}

void number(Sha256& digest, std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes;
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
    digest.update(bytes);
}

struct Coverage {
    // Do not infer distinct coverage from repeat counts or from a manifest
    // changing when only a fixture option changed.
    std::set<pt::Manifest> manifests, archive_hashes, typed_streams, schedule_digests, projections;
    std::set<std::uint64_t> deadline_inputs, sleep_inputs;
    std::set<std::tuple<Selected, unsigned>> selection_topologies, rooted_topologies;
    std::set<std::pair<Selected, pt::Manifest>> ordinary_projections, rooted_projections;
    std::set<std::pair<Route, unsigned>> qualified_routes;
    std::uint64_t stream_records = 0, native_runs = 0;
    unsigned workerless_replays = 0, one_worker_replays = 0, width_replays = 0;
};
struct Logical {
    std::size_t events;
    pt::Manifest shape;
    unsigned sends, receives, handoffs;
};

Logical inspect(const Case& c, const ref::Recorded& recorded, Coverage& coverage) {
    pt::Manifest manifest;
    require(recorded.bytes.size() >= 8 + manifest.size(), "missing archive header");
    std::copy_n(recorded.bytes.begin() + 8, manifest.size(), manifest.begin());
    const auto decoded = pt::decode(recorded.bytes, manifest, profile(c).max_events);
    require(decoded.outcome == 11 && recorded.report.outcome == 11 && recorded.report.peak_pending == 2 &&
            recorded.report.requests == 3 && recorded.report.archived_scheduler_events != 0,
            "fixture did not return both virtual cancelled sleepers and valid typed scheduler observations");
    require(coverage.manifests.insert(manifest).second, "profile declared twice");
    coverage.schedule_digests.insert(recorded.report.scheduler_digest);
    Sha256 encoded;
    encoded.update(recorded.bytes);
    coverage.archive_hashes.insert(encoded.finish());

    Sha256 stream;
    // A projection is a multiset of typed outcomes, not a schedule digest.
    // Remove task/object IDs, ticks, profiles, and ordering; preserve
    // operation category, selected arm, completion code and result bits.
    std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>> outcomes;
    unsigned cancelled_host = 0, deadlines = 0, direct37 = 0;
    unsigned sends = 0, receives = 0, handoffs = 0;
    unsigned registrations = 0;
    std::optional<Selected> selected;
    for (const auto& event : decoded.events) {
        const auto& e = event.operation;
        for (const auto n : {event.sequence, e.task, e.site, e.occurrence, e.object, e.input, e.result,
                             static_cast<std::uint64_t>(e.kind), static_cast<std::uint64_t>(e.phase)}) number(stream, n);
        if (e.kind == pt::Kind::shared && e.site == 3) {
            ++deadlines;
            coverage.deadline_inputs.insert(e.result);
        } else if (e.kind == pt::Kind::intent && e.site == 2) {
            coverage.sleep_inputs.insert(e.input);
        } else if (e.kind == pt::Kind::answer && e.site == 2) {
            require(e.result == 15, "missing exact virtual cancellation code");
            ++cancelled_host;
            outcomes.emplace_back(static_cast<unsigned>(e.kind), e.site, e.phase, e.result);
        } else if (e.kind == pt::Kind::channel_commit) {
            const auto type = static_cast<pt::ChannelEvent>(e.site);
            sends += type == pt::ChannelEvent::buffered_send;
            receives += type == pt::ChannelEvent::buffered_receive;
            if (type == pt::ChannelEvent::handoff_send || type == pt::ChannelEvent::handoff_receive) {
                ++handoffs;
                direct37 += e.result == 37;
            }
            outcomes.emplace_back(static_cast<unsigned>(e.kind), e.site, e.phase, e.result);
        } else if (e.kind == pt::Kind::select_commit) {
            outcomes.emplace_back(static_cast<unsigned>(e.kind), e.site, e.phase, e.result);
            if (e.phase == 1) ++registrations;
            else {
                require(!selected, "selection committed twice");
                if (e.phase == 0 && e.site == 0 && e.result == 1) selected = Selected::Ready;
                else if (e.phase == 2 && e.site == 1 && e.result == 1) selected = Selected::Delivery;
                else if (e.phase == 3 && e.site == 0 && e.result == 2) selected = Selected::Cancellation;
                else require(false, "unsupported selection commitment");
            }
        }
    }
    require(deadlines == 1 && cancelled_host == 2 && direct37 == 1 && sends > 0 && receives > 0,
            "missing actual deadline, virtual completion, buffered or direct channel outcomes");
    const bool parked = c.route == Route::Rooted || c.route == Route::Parked;
    require(registrations == static_cast<unsigned>(parked) && selected.value_or(Selected::None) == c.selected,
            "missing exact selection registration or outcome");
    const auto selected_kind = static_cast<unsigned>(pt::Kind::channel_commit);
    const auto transferred_payload = [&](std::uint64_t value) {
        return std::ranges::count_if(outcomes, [&](const auto& r) {
            const auto site = static_cast<pt::ChannelEvent>(std::get<1>(r));
            return std::get<0>(r) == selected_kind && std::get<3>(r) == value &&
                   (site == pt::ChannelEvent::handoff_send || site == pt::ChannelEvent::handoff_receive);
        });
    };
    require(transferred_payload(71) == (c.selected == Selected::Delivery ? 1 : 0),
            "fixture outcome and actually published parked payload differ");
    number(stream, decoded.outcome);
    coverage.typed_streams.insert(stream.finish());
    coverage.stream_records += decoded.events.size();
    std::ranges::sort(outcomes);
    Sha256 projection;
    for (const auto& [kind, site, phase, result] : outcomes) {
        for (const auto n : {kind, site, phase, result}) number(projection, n);
    }
    number(projection, decoded.outcome);
    const auto shape = projection.finish();
    coverage.projections.insert(shape);
    if (c.route == Route::Rooted) coverage.rooted_projections.emplace(c.selected, shape);
    if (c.route == Route::Parked) coverage.ordinary_projections.emplace(c.selected, shape);
    return {decoded.events.size(), shape, sends, receives, handoffs};
}

struct Witness {
    unsigned workers, work, collections, rooted, steals;
};

Witness qualified(const Case& c, std::span<const std::uint8_t> image, const ref::Recorded& oracle,
                  unsigned width, Coverage& coverage) {
    const auto cfg = profile(c);
    const bool queued = c.route == Route::Channel || c.route == Route::Immediate;
    const auto equal = [&](const ref::Recorded& actual) {
        require(actual.bytes == oracle.bytes && actual.report == oracle.report,
                "native capture differed from workerless authority");
        require(ref::replay_overlap(image, cfg, actual.bytes) == oracle.report, "workerless re-execution diverged");
        ++coverage.workerless_replays;
    };
    Witness witness{width, 0, 0, 0, 0};
    if (queued) {
        const auto actual = ref::record_overlap_queued(image, cfg, width);
        const auto& evidence = actual.evidence;
        require(evidence.workers == width && evidence.peak_worker_leases == width &&
                evidence.applied_transitions > 0 && evidence.applied_writes > 0,
                "queued capture did not use actual worker-owned transitions at required width");
        equal(actual.capture);
        const auto again = ref::replay_overlap_queued(image, cfg, actual.capture.bytes, width);
        const auto one = ref::replay_overlap_queued(image, cfg, actual.capture.bytes, 1);
        require(again.report == oracle.report && one.report == oracle.report &&
                again.evidence.workers == width && again.evidence.peak_worker_leases == width &&
                one.evidence.workers == 1 && one.evidence.applied_transitions > 0 &&
                again.evidence.applied_transitions > 0, "queued replay evidence missing");
        witness.work = evidence.applied_transitions;
    } else {
        const bool gc = c.route == Route::Rooted;
        const auto mode = gc ? ref::EscrowMode::Overlapped : ref::EscrowMode::OverlappedLocalYield;
        const auto actual = ref::record_overlap_escrow(image, cfg, mode, width);
        equal(actual.capture);
        const auto again = ref::replay_overlap_escrow(image, cfg, actual.capture.bytes, mode, width);
        const auto one = ref::replay_overlap_escrow(image, cfg, actual.capture.bytes, ref::EscrowMode::Single);
        require(one.report == oracle.report && again.report == oracle.report &&
                one.evidence.workers == 1 && one.evidence.retired_steps > 0,
                "exclusive one-worker and original-width re-execution diverged");
        for (auto* evidence : {&actual.evidence, &again.evidence}) {
            require(evidence->workers == width && evidence->peak_initial_graphs == width &&
                    evidence->verified_initial_overlaps > 0 && evidence->authority_steps_while_leased > 0 &&
                    evidence->refilled_slots > 0 && evidence->secondary_steps > 0,
                    "full-width native work/refill evidence missing");
            if (gc) {
                require(evidence->ordinary_collections > 0 && evidence->surviving_roots > 0 &&
                        evidence->max_rooted_packets == width, "physical pressure did not collect with live rooted packets");
            } else {
                require(evidence->native_yields > 0 && evidence->verified_peer_resumes > 0,
                        "physical successor graph did not execute on a different native worker");
            }
        }
        witness.work = actual.evidence.secondary_steps;
        witness.collections = actual.evidence.ordinary_collections;
        witness.rooted = actual.evidence.max_rooted_packets;
        witness.steals = actual.evidence.verified_peer_resumes;
        coverage.selection_topologies.emplace(c.selected, width);
        if (gc) coverage.rooted_topologies.emplace(c.selected, width);
    }
    coverage.qualified_routes.emplace(c.route, width);
    ++coverage.native_runs;
    ++coverage.one_worker_replays;
    ++coverage.width_replays;
    return witness;
}
} // namespace

void check_bounded_replay_qualification(const char* image_path) {
    std::ifstream stream(image_path, std::ios::binary);
    require(stream.good(), "missing installed-SDK replay fixture");
    const std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(stream)), {});
    require(!image.empty(), "empty installed-SDK replay fixture");
    Coverage coverage;
    std::vector<std::pair<Logical, std::array<Witness, widths.size()>>> rows;
    for (const auto& c : matrix) {
        try {
            const auto oracle = ref::record_overlap(image, profile(c));
            const auto logical = inspect(c, oracle, coverage);
            std::array<Witness, widths.size()> witnesses;
            for (unsigned i = 0; i < widths.size(); ++i) witnesses[i] = qualified(c, image, oracle, widths[i], coverage);
            rows.emplace_back(logical, witnesses);
        } catch (const std::exception& e) {
            throw std::runtime_error(std::string(c.name) + ": " + e.what());
        }
    }
    require(rows.size() == matrix.size() && coverage.manifests.size() == matrix.size() &&
            coverage.archive_hashes.size() == matrix.size() && coverage.typed_streams.size() >= 6 &&
            coverage.projections.size() >= 4 && coverage.schedule_digests.size() >= 6 &&
            coverage.deadline_inputs == std::set<std::uint64_t>{5'000'000, 17'000'000} &&
            coverage.sleep_inputs == std::set<std::uint64_t>{3'000'000'000, 7'000'000'000, 9'000'000'000},
            "incomplete fixture, semantic outcome, scheduling, or deadline coverage");
    require(coverage.rooted_projections.size() == 2 &&
            std::ranges::includes(coverage.ordinary_projections, coverage.rooted_projections),
            "collection-pressure cases did not preserve ordinary delivery and cancellation outcomes");
    require(coverage.native_runs == matrix.size() * widths.size() &&
            coverage.workerless_replays == coverage.native_runs && coverage.one_worker_replays == coverage.native_runs &&
            coverage.width_replays == coverage.native_runs && coverage.qualified_routes.size() == 4 * widths.size() &&
            coverage.selection_topologies.size() == 2 * widths.size() && coverage.rooted_topologies.size() == 2 * widths.size(),
            "incomplete required physical topology coverage");

    // Emit success only after every row and width qualifies. Reference
    // capture vs width is multiplicity of evidence, not distinct workloads.
    Sha256 sdk_image;
    sdk_image.update(image);
    std::cout << "{\"schema\":\"nvm-bounded-replay-qualification-v1\",\"general_parallel_m6\":\"not-qualified\","
              << "\"image_sha256\":\"" << hex(sdk_image.finish()) << '\"'
              << ",\"logical_profiles\":" << coverage.manifests.size()
              << ",\"distinct_encoded_archives\":" << coverage.archive_hashes.size()
              << ",\"distinct_typed_streams_without_manifest\":" << coverage.typed_streams.size()
              << ",\"distinct_operation_outcome_projections\":" << coverage.projections.size()
              << ",\"distinct_scheduler_digests\":" << coverage.schedule_digests.size()
              << ",\"distinct_virtual_deadline_values\":" << coverage.deadline_inputs.size()
              << ",\"distinct_virtual_sleep_inputs\":" << coverage.sleep_inputs.size()
              << ",\"gc_cross_outcome_width_witnesses\":" << coverage.rooted_topologies.size()
              << ",\"records_across_reference_profiles\":" << coverage.stream_records
              << ",\"native_recordings\":" << coverage.native_runs
              << ",\"workerless_reexecutions\":" << coverage.workerless_replays
              << ",\"one_worker_reexecutions\":" << coverage.one_worker_replays
              << ",\"original_width_reexecutions\":" << coverage.width_replays
              << ",\"platforms_tested_by_this_invocation\":1,\"live_provider_effects\":0,\"rows\":[";
    for (unsigned i = 0; i < rows.size(); ++i) {
        const auto& [logical, witnesses] = rows[i];
        const auto& c = matrix[i];
        if (i) std::cout << ',';
        std::cout << "{\"scenario\":\"" << c.name << "\",\"route\":\"" << route(c)
                  << "\",\"select_outcome\":\"" << selection_name(c.selected)
                  << "\",\"quantum\":" << c.quantum << ",\"input_variant\":" << c.variant
                  << ",\"outcome_projection_sha256\":\"" << hex(logical.shape) << '\"'
                  << ",\"records\":" << logical.events << ",\"buffered_sends\":" << logical.sends
                  << ",\"buffered_receives\":" << logical.receives << ",\"direct_handoffs\":" << logical.handoffs
                  << ",\"native_evidence\":[";
        for (unsigned j = 0; j < witnesses.size(); ++j) {
            const auto& w = witnesses[j];
            if (j) std::cout << ',';
            std::cout << "{\"width\":" << w.workers << ",\"verified_worker_operations\":" << w.work
                      << ",\"ordinary_collections\":" << w.collections << ",\"rooted_packets\":" << w.rooted
                      << ",\"physical_peer_resumptions\":" << w.steals << '}';
        }
        std::cout << "]}";
    }
    std::cout << "]}\n";
}
