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

pt::Manifest manifest(std::span<const std::uint8_t> image, unsigned input) {
    util::Sha256 hash;
    hash.update("resident-fifo-root-migration-to-ordinary-channel; profile 1; tier0 q1 cap=100000; no imports");
    fold(hash, input);
    hash.update(image);
    return hash.finish();
}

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

    bool checks_plain_handoff(std::uint64_t id) const override { return id == channel; }
    void before_plain_handoff(const nvm::PlainHandoffClaim& e) override {
        check(e.channel == channel && !candidate_ && e.sender == 0 && e.receiver != 0 &&
              e.receiver < UINT32_MAX && e.tick <= UINT32_MAX && e.value == expected,
              "root did not publish the exact worker-derived payload");
        if (native_) {
            check(native_->scalar_fragment_grants > 0 &&
                  native_->scalar_root_packet_migrations >= native_->native_scalar_width &&
                  (native_->native_scalar_width == 1 || native_->scalar_stolen_continuations > 0),
                  "resident effects callback did not follow actual rooted worker progress");
        }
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

private:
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

Evidence run(const nvr::Image& image, unsigned variant, unsigned width, Audit& audit, bool* parked = nullptr) {
    if (variant > 1 || (width != 0 && width != 1 && width != 2 && width != 4 && width != 8))
        throw pt::InvalidCapture("unsupported resident replay configuration");
    if (!image.transferable_layouts || !image.imports.empty() || image.native_library || !image.callbacks.empty())
        throw pt::InvalidCapture("fixture cannot expose live effects");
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
            const auto event = execution.advance_slice(24);
            if (!event) continue;
            if (event->kind != nvm::Event::Kind::Completed || event->status != 0)
                throw pt::InvalidCapture(event->kind == nvm::Event::Kind::Trapped ?
                    nvm::describe(event->trap, image) : "unexpected external/suspended resident fixture state");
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

void verify(const nvr::Image& compiled) {
    const auto image = fifo_scalar_image(compiled);
    const auto raw = nvr::encode(image);
    std::vector<std::uint8_t> zero_profile;
    unsigned archives = 0, native_runs = 0, replayed = 0, steals = 0, blocked = 0;
    for (unsigned variant : {0U, 1U}) {
        const auto identity = manifest(raw, variant);
        std::vector<std::uint8_t> oracle;
        for (unsigned width : {0U, 1U, 2U, 4U, 8U}) {
            pt::Journal journal(identity, capacity);
            Audit audit(journal);
            const auto actual = run(image, variant, width, audit);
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
                const auto proof = run(image, variant, target, replay);
                check(proof.starts == target && gate.finish(0).status == pt::GateStatus::complete,
                      "resident capture failed width replay");
                ++replayed;
            }
        }
        const auto trace = pt::decode(oracle, identity, capacity);
        check(trace.events.size() == 7 && trace.events[0].operation.kind == pt::Kind::channel_claim &&
              trace.events[1].operation.kind == pt::Kind::channel_commit &&
              trace.events[0].operation.result == independent_payload(variant), "missing actual result claim and commit");
        if (variant == 0) zero_profile = oracle;
        else {
            refuse([&] { (void)pt::Gate(zero_profile, identity, capacity); });
            auto old = trace;
            old.events[0].operation.result = independent_payload(0);
            for (auto alteration : {0U, 1U, 2U}) {
                auto out = old;
                if (alteration == 1) std::swap(out.events[0], out.events[1]);
                else if (alteration == 2) out.events.erase(out.events.begin());
                for (auto width : {0U, 8U}) {
                    pt::Gate gate(encode(out), identity, capacity);
                    Audit replay(gate);
                    bool parked = false;
                    refuse([&] { (void)run(image, variant, width, replay, &parked); });
                    check(parked, "rejected resident trace changed the canonical waiting receiver");
                    ++blocked;
                }
            }
            pt::Gate gate(oracle, identity, capacity);
            Audit replay(gate);
            refuse([&] { (void)run(image, variant, 3, replay); });
        }
    }
    check(archives == 2 && native_runs == 8 && replayed == 40 && blocked == 6 && steals > 0,
          "partial resident channel replay matrix");
    std::cout << "resident_channel_distinct_outcomes=" << archives << " native_recordings=" << native_runs
              << " cross_width_reexecutions=" << replayed << " proven_native_steals=" << steals
              << " precommit_refusals_preserving_waiter=" << blocked << " live_effect_dispatches=0 m6=not-qualified\n";
}
} // namespace resident_replay
