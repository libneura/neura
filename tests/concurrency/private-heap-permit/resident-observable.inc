// Included by live-read.cpp to use the audited native fixture transform and
// the same allocation fence as the FIFO ownership proof.
namespace resident_observable {
namespace pt = nvm::parallel_trace;
using Stream = pt::ObservableChannelStream;
using Step = nvm::ObservableEvent::Kind;
constexpr auto policy = Stream::Policy::ResidentChannels;
constexpr std::size_t capacity = 8;

pt::Manifest manifest(std::span<const std::uint8_t> image, unsigned variant) {
    util::Sha256 hash;
    hash.update("resident FIFO pure q1 plus canonical i32 observable channel protocol v1");
    hash.update(std::array{static_cast<std::uint8_t>(variant)});
    hash.update(image);
    return hash.finish();
}

using Receiver = std::pair<std::uint64_t, nvm::Execution::ObservableReceiverDebug>;
std::optional<Receiver> parked(const nvm::Execution& execution) {
    for (const auto& task : execution.debug_snapshot().threads) {
        if (auto wait = execution.observable_receiver_debug(task.id)) {
            check(wait->channel == 1 && wait->queue_size == 1 && wait->queue_position == 0 &&
                  wait->matching_entries == 1 && wait->registered_generation == wait->queue_generation &&
                  wait->queue_generation != 0 && !wait->cancelled, "wrong actual authoritative receiver");
            return Receiver{task.id, *wait};
        }
    }
    return {};
}

enum class End { Complete, Diverge, AbandonRollback, AbandonCapacity, AbandonStartup, CommitAfterRollback };

template<class Call> void refuse(Call f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; }
    throw std::runtime_error("unclosed or wrong resident observable archive escaped");
}

nvm::ReferencePairReservationEvidence drive(const nvr::Image& image, unsigned variant, unsigned width,
                                            Stream& stream, End outcome = End::Complete) {
    std::array<std::string, 1> arguments{"offset"};
    auto limits = settings(1, 100'000);
    limits.tier_check_off = "exact bounded resident observable authority";
    limits.observable_stream = &stream;
    nvm::ReferencePairReservationEvidence proof;
    proof.verify_native_scalar_fragments = true;
    proof.verify_native_scalar_steal = width > 1;
    proof.native_scalar_width = width;
    proof.allocation_fence = &native_allocation_fence;
    proof.rollback_first = outcome == End::AbandonRollback || outcome == End::CommitAfterRollback;
    proof.reject_capacity_first = outcome == End::AbandonCapacity;
    if (outcome == End::AbandonStartup) proof.native_worker_start_limit = 1;
    if (width) limits.reference_pair_reservation = &proof;
    nvm::Execution vm(image, std::span(arguments).first(variant), limits);

    std::optional<Receiver> original;
    for (unsigned turn = 0; turn < 10'000 && !original; ++turn) {
        check(!vm.advance_slice(1), "resident test got an external action before the ordinary wait");
        original = parked(vm);
    }
    check(original.has_value(), "real channel receiver did not reach its registered wait");

    const auto check_progress = [&] {
        if (!width) return;
        check(proof.native_worker_starts == width && proof.scalar_fragment_grants > 1 &&
              proof.scalar_peak_wave == width && proof.scalar_root_packet_migrations >= width * proof.scalar_fragment_grants &&
              proof.scalar_graph_steps > 0,
              "observable fixture did not execute its selected native FIFO workers");
        if (width > 1) check(proof.scalar_stolen_continuations > 0 && proof.scalar_local_continuations > 0 &&
                             proof.scalar_stale_steal_claim_refusals > 0,
                             "observable fixture did not demonstrate a real peer steal and rejection of the stale claim");
    };

    try {
        for (unsigned turn = 0; turn < 10'000; ++turn) {
            if (const auto event = vm.advance_slice(96)) {
                check((outcome == End::Complete || outcome == End::CommitAfterRollback) &&
                      event->kind == nvm::Event::Kind::Completed && !event->status &&
                      stream.state() == pt::State::complete, "unexpected effect or premature scope terminal");
                check_progress();
                check(!parked(vm), "completed run retained the transferred receiver");
                if (outcome == End::CommitAfterRollback)
                    check(proof.forced_rollbacks == 1 && proof.returned_steps > 0,
                          "first losing reservation was not refunded before later real computation");
                if (width) check(proof.native_worker_joins == width, "resident native threads did not retire cleanly");
                return proof;
            }
            const bool rolled_back = outcome == End::AbandonRollback && proof.forced_rollbacks;
            const bool capacity_missed = outcome == End::AbandonCapacity && proof.capacity_refusals;
            const bool startup_failed = outcome == End::AbandonStartup && proof.native_worker_starts == 1 && proof.returned_steps;
            if (rolled_back || capacity_missed || startup_failed) {
                check(parked(vm) == original && stream.state() == pt::State::open,
                      "losing native grant touched the actual queue or ended the observable run");
                refuse([&] { (void)stream.encode(); });
                if (startup_failed) check(proof.native_worker_joins == 1 && !proof.scalar_fragment_grants,
                                          "partially started native pool did not terminate without publishing");
                if (rolled_back) check(proof.forced_rollbacks == 1 && proof.returned_steps > 0,
                                        "lost FIFO reservation did not refund credit");
                return proof; // VM destruction abandons the real observed prefix.
            }
        }
    } catch (const pt::InvalidCapture&) {
        check(outcome == End::Diverge && stream.failed() && parked(vm) == original,
              "wrong canonical record touched actual queue or fired another effect");
        check_progress();
        refuse([&] { (void)stream.encode(); });
        return proof;
    }
    throw std::runtime_error("resident observable fixture did not finish within its bound");
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal j(c.manifest, capacity);
    for (const auto& e : c.events) {
        auto t = j.reserve();
        check(t && t->commit([&]() noexcept { return e.operation; }), "could not structurally reseal bad resident receipt");
    }
    check(j.finish(c.outcome), "could not finalize bad resident receipt");
    return j.encode();
}

void incompatible(const nvr::Image& image, const pt::Manifest& mf) {
    for (unsigned scenario = 0; scenario < 7; ++scenario) {
        Stream declined(mf, capacity, scenario == 0 ? Stream::Policy::ChannelsOnly : policy);
        nvm::ReferencePairReservationEvidence proof;
        proof.verify_native_scalar_fragments = scenario != 1;
        proof.verify_native_stores = scenario == 1;
        proof.verify_native_join_park = scenario == 2;
        proof.verify_native_join_reissue = scenario == 2;
        nvm::PreparedSpawnEvidence spawn;
        nvm::ScalarPairEvidence other;
        auto limits = settings(scenario == 5 ? 2 : 1, 100'000);
        limits.tier_check_off = "test exclusive resident observable admission";
        limits.observable_stream = &declined;
        limits.reference_pair_reservation = &proof;
        if (scenario == 3) limits.prepared_spawn_evidence = &spawn;
        if (scenario == 4) limits.scalar_pair_evidence = &other;
        if (scenario == 6) limits.verify_concurrent_object_mark = true;
        bool refused = false;
        try { nvm::Execution vm(image, {}, limits); }
        catch (const std::invalid_argument&) { refused = true; }
        check(refused && declined.state() == pt::State::open && !proof.native_worker_starts,
              "incompatible worker policy was admitted or attached a journal before refusal");
    }
}

void verify(const nvr::Image& compiled) {
    const auto image = fifo_scalar_image(compiled);
    const auto raw = nvr::encode(image);
    incompatible(image, manifest(raw, 0));
    unsigned captures = 0, replays = 0, steals = 0, stale = 0, rejected = 0;
    for (unsigned variant : {0u, 1u}) {
        const auto mf = manifest(raw, variant);
        Stream workerless(mf, capacity, policy);
        drive(image, variant, 0, workerless);
        const auto oracle = workerless.encode();
        for (unsigned width : {2u, 4u, 8u}) {
            Stream native(mf, capacity, policy);
            const auto witness = drive(image, variant, width, native);
            ++captures;
            steals += witness.scalar_stolen_continuations;
            stale += witness.scalar_stale_steal_claim_refusals;
            const auto bytes = native.encode();
            check(bytes == oracle, "same logical archive diverged on real native capture");
            Stream one(bytes, mf, capacity, policy);
            const auto single = drive(image, variant, 1, one);
            check(single.native_worker_starts == 1 && single.scalar_stolen_continuations == 0,
                  "replay did not actually execute at exactly one native worker");
            ++replays;
        }
        const auto decoded = pt::decode(oracle, mf, capacity);
        check(decoded.events.size() == 2, "pure workers created guest-visible effects outside the canonical wait and handoff");
        const auto& wait = decoded.events[0].operation;
        const auto& give = decoded.events[1].operation;
        check(wait.kind == pt::Kind::observable_commit && wait.phase == static_cast<unsigned>(Step::ReceiveWait) &&
              give.kind == pt::Kind::observable_commit && give.phase == static_cast<unsigned>(Step::HandoffSend) &&
              give.input == wait.task && give.occurrence == wait.occurrence && give.object == wait.object &&
              give.result == resident_replay::independent_payload(variant),
              "actual canonical handoff did not depend on correct independently-derived worker result");
        for (unsigned mutation = 0; mutation < 4; ++mutation) {
            auto bad = decoded;
            auto& receipt = bad.events[1].operation;
            if (mutation == 0) ++receipt.occurrence;
            else if (mutation == 1) receipt.result ^= 1;
            else if (mutation == 2) ++receipt.input;
            else bad.events.erase(bad.events.begin() + 1);
            Stream refused(seal(bad), mf, capacity, policy);
            (void)drive(image, variant, 8, refused, End::Diverge);
            ++rejected;
        }
        // One successful receive registration fits but a later canonical
        // handoff does not. Native progress is still completed by this cut.
        Stream short_capacity(mf, 1, policy);
        (void)drive(image, variant, 8, short_capacity, End::Diverge);
        Stream after_rollback(oracle, mf, capacity, policy);
        (void)drive(image, variant, 1, after_rollback, End::CommitAfterRollback);
        for (auto loss : {End::AbandonRollback, End::AbandonCapacity, End::AbandonStartup}) {
            Stream incomplete(mf, capacity, policy);
            (void)drive(image, variant, 8, incomplete, loss);
            check(incomplete.failed(), "abandoned native reservation prefix remained open");
            refuse([&] { (void)incomplete.encode(); });
        }
    }
    std::cout << "canonical_native_captures=" << captures << " true_single_worker_replays=" << replays
              << " real_peer_steals=" << steals << " stale_claims_refused=" << stale
              << " wrong_or_missing_receipts_precommit=" << rejected
              << " short_handoff_capacity=2 losing_grant_prefixes_refused=6 fallback_rollback_replays=2 "
                 "invalid_mode_admissions=7 m6=not-qualified\n";
}
} // namespace resident_observable
