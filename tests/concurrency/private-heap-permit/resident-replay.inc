// Included by live-read.cpp so the diagnostic uses the same checked NVR
// transform and allocation fences as the resident FIFO implementation test.
namespace resident_replay {
namespace pt = nvm::parallel_trace;
constexpr std::size_t capacity = 16;
constexpr std::uint64_t channel = 1;

void fold(util::Sha256& hash, std::uint64_t value) {
    std::array<std::uint8_t, 8> data;
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
    hash.update(data);
}

pt::Manifest manifest(std::span<const std::uint8_t> image, unsigned input, bool host) {
    util::Sha256 hash;
    hash.update(host ?
        "resident-fifo-root-migration-to-virtual-monotonic-and-channel; profile 1; tier0 q1 cap=100000" :
        "resident-fifo-root-migration-to-ordinary-channel; profile 1; tier0 q1 cap=100000; no imports");
    fold(hash, input);
    hash.update(image);
    return hash.finish();
}

// The capture source below is controlled rather than a live clock. Its
// only API is a bounded observation, with a counter to prove replay never
// calls it. A replay Audit never receives a pointer to this source.
struct VirtualCaptureSource {
    std::uint64_t sample;
    unsigned reads = 0;
    std::uint64_t read() {
        if (reads++ != 0) throw pt::InvalidCapture("unexpected second source call");
        return sample;
    }
};

class Audit final : public nvm::ChannelCommitObserver {
public:
    explicit Audit(pt::Journal& journal) {
        credits_.reserve(capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            auto credit = journal.reserve();
            check(credit.has_value(), "cannot reserve resident replay archive");
            credits_.push_back(std::move(*credit));
        }
    }
    explicit Audit(pt::Gate& gate) : gate_(&gate) {}

    // Execution::advance_slice has produced an actual pending VM request.
    // Intent, identity, and typed result legality are checked before the
    // caller is allowed to complete that suspended request.
    std::uint64_t answer(const nvm::Event& event, VirtualCaptureSource* source) {
        ++host_boundaries;
        if (host_boundaries != 1 || event.kind != nvm::Event::Kind::HostRequest || event.task != 0 ||
            event.overlapping || event.started || event.request.import != 0 || event.request.sequence != 0 ||
            !event.request.arguments.empty() || event.request.callbacks)
            throw pt::InvalidCapture("unexpected actual monotonic request identity");
        verify_resident_progress();
        pt::Operation operation{event.task, 70, event.request.sequence, event.request.import,
                                event.tick, 0, pt::Kind::intent, 0};
        emit(operation);
        operation.kind = pt::Kind::answer;
        operation.phase = 1;
        if (gate_) {
            if (source) throw pt::InvalidCapture("replay must not be given a capture source");
            const auto checked = gate_->observe(operation, legal, nullptr);
            if (checked.status != pt::GateStatus::committed || !checked.observation)
                throw pt::InvalidCapture("resident virtual result identity/type refused at " +
                                         std::to_string(checked.sequence));
            ++cursor_;
            return *checked.observation;
        }
        if (!source) throw pt::InvalidCapture("missing controlled capture observation");
        operation.result = source->read();
        if (!legal(operation.result, nullptr)) throw pt::InvalidCapture("controlled source value is outside this profile");
        emit(operation);
        return operation.result;
    }

    bool checks_plain_handoff(std::uint64_t id) const override { return id == channel; }
    void before_plain_handoff(const nvm::PlainHandoffClaim& e) override {
        check(e.channel == channel && !candidate_ && e.sender == 0 && e.receiver != 0 &&
              e.receiver < UINT32_MAX && e.tick <= UINT32_MAX && e.value == expected,
              "root did not publish the exact worker-derived payload");
        verify_resident_progress();
        candidate_ = e;
        try {
            emit({e.sender, e.arrival, cursor_, e.channel, (e.tick << 32) | e.receiver,
                  e.value, pt::Kind::channel_claim, 0});
        } catch (const pt::InvalidCapture&) {
            rejected_before_effect = true;
            throw;
        }
    }

    void committed(const nvm::ChannelCommit& e) override {
        check(candidate_ && !committed_ && e.kind == nvm::ChannelCommit::Kind::HandOffSend &&
              e.channel == channel && e.task == candidate_->sender && e.peer == candidate_->receiver &&
              e.tick == candidate_->tick && e.value == candidate_->value, "unrepresented channel publication");
        committed_ = true;
        emit({e.task, static_cast<unsigned>(pt::ChannelEvent::handoff_send), cursor_, e.channel,
              (e.tick << 32) | e.peer, e.value, pt::Kind::channel_commit, 0});
    }

    void finish(std::span<const std::uint64_t> schedule, std::uint64_t steps) {
        check(committed_ && !rejected_before_effect && !schedule.empty(), "missing resident replay effects");
        util::Sha256 ordered;
        for (const auto task : schedule) fold(ordered, task);
        const auto digest = ordered.finish();
        for (unsigned part = 0; part < 4; ++part) {
            std::uint64_t word = 0;
            for (unsigned byte = 0; byte < 8; ++byte) word |= std::uint64_t{digest[part * 8 + byte]} << (8 * byte);
            emit({0, 71, part, 0, schedule.size(), word, pt::Kind::shared, 0});
        }
        emit({0, 72, 0, 0, steps, schedule.size(), pt::Kind::terminal, 0});
    }

    std::uint64_t parked_receiver() const {
        check(rejected_before_effect && candidate_ && !committed_, "unexpected channel effect was already published");
        return candidate_->receiver;
    }
    void release() { credits_.clear(); }

    const nvm::ReferencePairReservationEvidence* native_ = nullptr;
    std::uint32_t expected = 0;
    bool rejected_before_effect = false;
    unsigned host_boundaries = 0, host_completions = 0;

private:
    static bool legal(std::uint64_t value, const void*) noexcept {
        // Fixture-only nonnegative signed-i64 nanoseconds restricted to a
        // small range; larger and negative representations fail closed.
        return value <= 255;
    }
    void verify_resident_progress() const {
        if (native_ && (native_->scalar_fragment_grants == 0 ||
                        native_->scalar_root_packet_migrations < native_->native_scalar_width ||
                        (native_->native_scalar_width > 1 && native_->scalar_stolen_continuations == 0)))
            throw pt::InvalidCapture("observable boundary preceded actual rooted resident progress at width " +
                                     std::to_string(native_->native_scalar_width) + ": grants " +
                                     std::to_string(native_->scalar_fragment_grants) + ", migrated " +
                                     std::to_string(native_->scalar_root_packet_migrations) + ", steals " +
                                     std::to_string(native_->scalar_stolen_continuations));
    }
    void emit(const pt::Operation& op) {
        if (gate_) {
            const auto match = gate_->commit(op);
            if (match.status != pt::GateStatus::committed)
                throw pt::InvalidCapture("resident replay diverged at record " + std::to_string(match.sequence));
        } else if (cursor_ == credits_.size() || !credits_[cursor_].commit([&]() noexcept { return op; })) {
            throw pt::InvalidCapture("resident replay archive incomplete");
        }
        ++cursor_;
    }
    pt::Gate* gate_ = nullptr;
    std::vector<pt::Journal::Ticket> credits_;
    std::size_t cursor_ = 0;
    std::optional<nvm::PlainHandoffClaim> candidate_;
    bool committed_ = false;
};

struct Evidence {
    unsigned grants, migrations, steals, starts;
};

static std::uint32_t independent_payload(unsigned variant) {
    // Every pair of inserted graphs XORs bits 0/1 before the real store.
    // Across 32 iterations the stored operand alternates 16 times each.
    std::uint64_t sum = 0;
    for (std::uint64_t i = 0; i < 12; ++i) {
        const auto original = 7 + 2 * i;
        sum += 2 * (1099511627776ULL + i) + 2 + 16 * (original + (original ^ 3)) + 496;
    }
    return static_cast<std::uint32_t>(sum % 65521) + variant * 17;
}

Evidence run(const nvr::Image& image, unsigned variant, unsigned width, Audit& audit, bool host,
             VirtualCaptureSource* source = nullptr, bool* parked = nullptr) {
    if (variant > 1 || (width != 0 && width != 1 && width != 2 && width != 4 && width != 8))
        throw pt::InvalidCapture("unsupported resident replay configuration");
    if (!image.transferable_layouts || image.imports.size() != static_cast<unsigned>(host) ||
        image.native_library || !image.callbacks.empty() || (!host && source))
        throw pt::InvalidCapture("fixture cannot expose unapproved live effects");
    if (host) {
        const auto& imported = image.imports.front();
        if (imported.name != "neura.clock.monotonic" || imported.interface_version != 1 ||
            !imported.parameter_types.empty() || image.types.at(imported.success_type) != nvr::Type{nvr::TypeKind::Signed, 64} ||
            image.types.at(imported.error_type) != nvr::Type{nvr::TypeKind::Unsigned, 32})
            throw pt::InvalidCapture("incompatible monotonic signature");
    }
    nvm::ReferencePairReservationEvidence evidence;
    evidence.verify_native_scalar_fragments = evidence.verify_native_scalar_steal = true;
    evidence.native_scalar_width = width;
    evidence.allocation_fence = &native_allocation_fence;
    auto limits = settings(1, 100'000);
    limits.tier_check_off = "resident private scoped channel proof";
    limits.channel_commit_observer = &audit;
    if (width) limits.reference_pair_reservation = &evidence;
    std::vector<std::uint64_t> schedule;
    limits.schedule = &schedule;
    audit.native_ = width ? &evidence : nullptr;
    audit.expected = independent_payload(variant);
    const std::array<std::string, 1> arguments{"offset"};
    nvm::Execution execution(image, std::span(arguments).first(variant), limits);
    try {
        for (;;) {
            const auto event = execution.advance_slice(host ? 96 : 24);
            if (!event) continue;
            if (host && event->kind == nvm::Event::Kind::HostRequest) {
                const auto reading = audit.answer(*event, source);
                // Return the captured observation into the real suspended
                // VM, not a second lookup or substitute application value.
                execution.complete(nvm::HostCompletion::ok({reading, {}, {}}));
                audit.expected += static_cast<std::uint32_t>(reading);
                ++audit.host_completions;
                continue;
            }
            if (event->kind != nvm::Event::Kind::Completed || event->status != 0)
                throw pt::InvalidCapture(event->kind == nvm::Event::Kind::Trapped ?
                    nvm::describe(event->trap, image) : "unexpected external/suspended resident fixture state");
            check(audit.host_boundaries == static_cast<unsigned>(host) &&
                  audit.host_completions == static_cast<unsigned>(host), "incomplete actual host request lifecycle");
            audit.finish(schedule, execution.steps());
            if (width)
                check(evidence.native_worker_starts == width && evidence.native_worker_joins == width &&
                      evidence.scalar_peak_wave == width && evidence.scalar_fragment_grants > 1 &&
                      evidence.scalar_root_packet_migrations == width * evidence.scalar_fragment_grants &&
                      evidence.scalar_stolen_continuations == (width / 2) * evidence.scalar_fragment_grants,
                      "resident path was not exercised as configured");
            return {evidence.scalar_fragment_grants, evidence.scalar_root_packet_migrations,
                    evidence.scalar_stolen_continuations, evidence.native_worker_starts};
        }
    } catch (const pt::InvalidCapture&) {
        if (parked && audit.rejected_before_effect) {
            const auto id = audit.parked_receiver();
            const auto snapshot = execution.debug_snapshot();
            const auto found = std::ranges::find(snapshot.threads, id, &nvm::DebugThread::id);
            *parked = found != snapshot.threads.end() &&
                      found->state.starts_with("parked: receive on channel 1 (0 of 0 queued");
        }
        throw;
    }
}

std::vector<std::uint8_t> encode(const pt::Capture& capture) {
    pt::Journal journal(capture.manifest, capacity);
    for (const auto& e : capture.events) {
        auto credit = journal.reserve();
        check(credit && credit->commit([&]() noexcept { return e.operation; }), "could not seal modified fixture trace");
    }
    check(journal.finish(capture.outcome), "could not finish modified fixture trace");
    return journal.encode();
}

template<class Test> void refuse(Test test) {
    try { test(); }
    catch (const pt::InvalidCapture&) { return; }
    throw std::logic_error("invalid resident archive or configuration was accepted");
}

void verify(const nvr::Image& compiled, bool host = false) {
    const auto image = fifo_scalar_image(compiled);
    const auto raw = nvr::encode(image);
    std::vector<std::uint8_t> zero_profile;
    unsigned archives = 0, native_runs = 0, replayed = 0, steals = 0, blocked = 0, refused_completions = 0;
    unsigned record_source_calls = 0, replayed_host_results = 0;
    constexpr std::array<std::uint64_t, 2> samples{37, 119};
    for (unsigned variant : {0U, 1U}) {
        const auto identity = manifest(raw, variant, host);
        std::vector<std::uint8_t> oracle;
        for (unsigned width : {0U, 1U, 2U, 4U, 8U}) {
            pt::Journal journal(identity, capacity);
            Audit audit(journal);
            VirtualCaptureSource source{samples[variant]};
            const auto actual = run(image, variant, width, audit, host, host ? &source : nullptr);
            record_source_calls += source.reads;
            audit.release();
            check(journal.finish(0), "resident archive did not finish");
            const auto bytes = journal.encode();
            if (!width) {
                oracle = bytes;
                ++archives;
                continue;
            }
            check(actual.starts == width && bytes == oracle, "resident width changed logical archive identity");
            ++native_runs;
            steals += actual.steals;
            for (const auto target : {0U, 1U, 2U, 4U, 8U}) {
                pt::Gate gate(bytes, identity, capacity);
                Audit replay(gate);
                const auto proof = run(image, variant, target, replay, host);
                replayed_host_results += replay.host_completions;
                check(proof.starts == target && gate.finish(0).status == pt::GateStatus::complete,
                      "resident capture failed width replay");
                ++replayed;
            }
        }
        const auto trace = pt::decode(oracle, identity, capacity);
        const unsigned claim = host ? 2 : 0;
        check(trace.events.size() == 7 + claim && trace.events[claim].operation.kind == pt::Kind::channel_claim &&
              trace.events[claim + 1].operation.kind == pt::Kind::channel_commit &&
              trace.events[claim].operation.result == independent_payload(variant) + (host ? samples[variant] : 0),
              "missing actual result claim and commit");
        if (host) {
            const auto& intent = trace.events[0].operation;
            const auto& answer = trace.events[1].operation;
            check(intent.kind == pt::Kind::intent && answer.kind == pt::Kind::answer &&
                  answer.result == samples[variant] && intent.occurrence == answer.occurrence &&
                  intent.input == answer.input && intent.object == answer.object,
                  "archive did not retain exact submitted and completed host observation");
        }
        if (variant == 0) zero_profile = oracle;
        else {
            refuse([&] { (void)pt::Gate(zero_profile, identity, capacity); });
            for (auto alteration : {0U, 1U, 2U}) {
                auto out = trace;
                if (alteration == 0 && host) {
                    // This result is legal and must actually be returned to
                    // the VM, which then proposes a different handoff.
                    out.events[1].operation.result = samples[0];
                } else if (alteration == 0) out.events[claim].operation.result = independent_payload(0);
                else if (alteration == 1) std::swap(out.events[claim], out.events[claim + 1]);
                else out.events.erase(out.events.begin() + claim);
                for (auto width : {0U, 8U}) {
                    pt::Gate gate(encode(out), identity, capacity);
                    Audit replay(gate);
                    bool parked = false;
                    refuse([&] { (void)run(image, variant, width, replay, host, nullptr, &parked); });
                    check(parked && replay.host_completions == static_cast<unsigned>(host),
                          "rejected resident trace changed the canonical waiting receiver");
                    ++blocked;
                }
            }
            if (host) {
                for (auto alteration : {0U, 1U, 2U, 3U}) {
                    auto out = trace;
                    if (alteration == 0) out.events[0].operation.object = 1; // incompatible import identity
                    else if (alteration == 1) out.events[1].operation.result = UINT64_MAX; // invalid signed i64 observation
                    else if (alteration == 2) ++out.events[1].operation.occurrence;
                    else out.events.erase(out.events.begin() + 1);
                    pt::Gate gate(encode(out), identity, capacity);
                    Audit replay(gate);
                    refuse([&] { (void)run(image, variant, 8, replay, host); });
                    check(replay.host_boundaries == 1 && replay.host_completions == 0 &&
                          !replay.rejected_before_effect, "unrepresentable host observation completed or reached channel");
                    ++refused_completions;
                }
                // Structurally valid NVR with a different service name must
                // fail before a VM request or external dispatch is possible.
                auto foreign = image;
                foreign.imports.front().name = "neura.clock.unapproved";
                foreign = nvr::load(nvr::encode(foreign));
                pt::Gate gate(oracle, identity, capacity);
                Audit replay(gate);
                refuse([&] { (void)run(foreign, variant, 8, replay, true); });
                check(replay.host_boundaries == 0, "unapproved import reached an actual VM host request");
            }
            pt::Gate gate(oracle, identity, capacity);
            Audit replay(gate);
            refuse([&] { (void)run(image, variant, 3, replay, host); });
        }
    }
    check(archives == 2 && native_runs == 8 && replayed == 40 && blocked == 6 && steals > 0,
          "partial resident channel replay matrix");
    check(record_source_calls == (host ? 10u : 0u) && replayed_host_results == (host ? 40u : 0u) &&
          refused_completions == (host ? 4u : 0u), "partial virtual observation re-execution");
    std::cout << (host ? "resident_virtual_host_distinct_outcomes=" : "resident_channel_distinct_outcomes=") << archives << " native_recordings=" << native_runs
              << " cross_width_reexecutions=" << replayed << " proven_native_steals=" << steals
              << " precommit_refusals_preserving_waiter=" << blocked
              << " controlled_record_source_calls=" << record_source_calls
              << " replayed_actual_host_completions=" << replayed_host_results
              << " refusals_before_host_completion=" << refused_completions
              << " replay_source_calls=0 live_effect_dispatches=0 m6=not-qualified\n";
}
} // namespace resident_replay
