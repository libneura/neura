#include "nvm/machine.hpp"
#include "nvm/trace.hpp"
#include "nvr/format.hpp"

#include <atomic>
#include <cstdlib>
#include <new>
#include <fstream>
#include <iostream>

namespace { std::atomic<bool> allocation_fence{false}; }
void* operator new(std::size_t bytes) {
    if (allocation_fence.load(std::memory_order_acquire)) std::abort();
    if (auto* value = std::malloc(bytes ? bytes : 1)) return value;
    throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { ::operator delete(value); }
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* value) noexcept { ::operator delete(value); }
void operator delete[](void* value, std::size_t) noexcept { ::operator delete(value); }

namespace {
using namespace neura;
using Kind = nvm::Event::Kind;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Run {
    nvm::ReferencePairReservationEvidence evidence;
    nvm::Event end;
    std::vector<std::uint64_t> schedule, functions;
    std::uint64_t steps = 0, tick = 0, peak = 0, stack = 0, collections = 0;
};

nvm::RunLimits settings() {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = 1;
    limits.max_heap_cells = 400;
    limits.max_tasks = 8;
    limits.profile = true;
    return limits;
}

Run run(const nvr::Image& image, unsigned mode, bool native, unsigned slice,
        bool withdraw = false, std::uint64_t cap = 100'000, unsigned width = 2, unsigned start_limit = 8,
        unsigned heap_cells = 400, bool projected = false, bool revoke_projection = false,
        bool snapshot = false, bool stale_snapshot = false) {
    auto limits = settings();
    limits.max_steps = cap;
    limits.max_heap_cells = heap_cells;
    Run out;
    out.evidence.verify_native_stores = native;
    out.evidence.verify_native_scalar_object_stores = native;
    out.evidence.native_scalar_object_width = width;
    out.evidence.native_worker_start_limit = start_limit;
    out.evidence.withdraw_first_native_owner = withdraw;
    out.evidence.use_worker_writer_projection = projected;
    out.evidence.witness_worker_writer_projection = projected;
    out.evidence.refuse_first_worker_writer_projection = revoke_projection;
    out.evidence.use_worker_writer_snapshot = snapshot;
    out.evidence.refuse_first_writer_snapshot = stale_snapshot;
    out.evidence.allocation_fence = &allocation_fence;
    if (native) limits.reference_pair_reservation = &out.evidence;
    limits.schedule = &out.schedule;
    const std::vector<std::string> args(mode, "case");
    nvm::Execution vm(image, args, limits);
    for (unsigned i = 0; i < 10'000; ++i) {
        const auto begin = vm.steps();
        const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
        require(!slice || vm.steps() - begin <= slice, "ordinary native writes exceeded caller slice");
        if (!event) continue;
        require(event->kind == Kind::Completed || event->kind == Kind::Trapped, "compiled host-free process requested host work");
        out.end = *event;
        out.steps = vm.steps();
        out.tick = vm.tick();
        out.peak = vm.peak_heap_cells();
        out.stack = vm.peak_stack_cells();
        out.collections = vm.collections();
        out.functions = vm.function_steps();
        return out;
    }
    throw std::runtime_error("ordinary field writer did not finish");
}

void parity(const Run& a, const Run& b) {
    require(a.end.kind == b.end.kind && a.end.result == b.end.result && a.end.status == b.end.status &&
            a.end.trap.kind == b.end.trap.kind && a.end.trap.reason == b.end.trap.reason &&
            a.end.trap.function == b.end.trap.function && a.end.trap.block == b.end.trap.block &&
            a.end.trap.detail == b.end.trap.detail && a.end.trap.callers == b.end.trap.callers &&
            a.steps == b.steps && a.tick == b.tick && a.schedule == b.schedule &&
            a.peak == b.peak && a.stack == b.stack && a.collections == b.collections &&
            a.functions == b.functions,
            "native object writers changed the canonical reference execution");
}
}

int main(int argc, char** argv) try {
    require(argc == 2 || argc == 3, "expected a compiler-produced ordinary scalar object writer image");
    std::ifstream in(argv[1], std::ios::binary);
    const auto image = nvr::load(std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), {}));
    if (argc == 3) {
        if (std::string_view(argv[2]) == "--worker-snapshot") {
            for (const auto width : {3U, 4U}) {
                const auto execute = [&](unsigned mode, bool native, unsigned slice, bool stale = false,
                                         std::uint64_t cap = 100'000, bool snapshot = true) {
                    return run(image, mode, native, slice, false, cap, width, 8, 400, native, false,
                               native && snapshot, stale);
                };
                const auto reference = execute(0, false, 0);
                const auto chosen = execute(0, true, 0);
                parity(reference, chosen);
                const auto& proof = chosen.evidence;
                require(chosen.end.kind == Kind::Completed && !chosen.end.status && chosen.collections &&
                        proof.native_grants && proof.native_writes == width * proof.native_grants &&
                        proof.native_writer_snapshot_stores == proof.native_writes &&
                        proof.native_writer_computed_rhs == proof.native_writes &&
                        proof.native_writer_projection_rows > proof.native_writes &&
                        proof.native_writer_projection_overlaps >= proof.native_grants &&
                        proof.native_worker_starts == width && proof.native_worker_joins == width,
                        "actual worker read-dependent RHS did not lead to canonical private field mutation");
                const auto no_snapshot = execute(0, true, 0, false, 100'000, false);
                parity(reference, no_snapshot);
                require(!no_snapshot.evidence.native_writes, "unqualified managed read was not left to reference");
                const auto stale = execute(0, true, 0, true);
                parity(reference, stale);
                require(stale.evidence.native_writer_snapshot_stale_refusals == 1 &&
                        stale.evidence.returned_steps >= 4 * width && stale.evidence.native_writer_snapshot_stores,
                        "stale read capability did not abort the armed cohort before any writes");
                for (const auto mode : {1U, 2U, 3U, 4U}) {
                    const auto refused = execute(mode, true, 0);
                    parity(execute(mode, false, 0), refused);
                    require(!refused.evidence.native_writes, "cancelled, aliased, trapped or foreign read committed a private write");
                    if (mode == 2) require(refused.evidence.native_scalar_object_alias_refusals,
                                           "actual aliased object read did not meet the ownership guard");
                    if (mode == 3) require(refused.end.kind == Kind::Trapped && refused.end.trap.reason == 1 &&
                                           refused.evidence.native_writer_projection_waves &&
                                           refused.evidence.native_scalar_object_trap_refusals,
                                           "actual checked read-dependent trap did not return to the oracle");
                    if (mode == 4) require(refused.end.kind == Kind::Completed && !refused.end.status &&
                                           refused.evidence.native_writer_snapshot_refusals,
                                           "read of a different live backing was not refused");
                    std::cout << "ordinary snapshot refusal width=" << width << " mode=" << mode
                              << " foreign/refused=" << refused.evidence.native_writer_snapshot_refusals
                              << " alias=" << refused.evidence.native_scalar_object_alias_refusals
                              << " traps=" << refused.evidence.native_scalar_object_trap_refusals
                              << " steps=" << refused.steps << " ticks=" << refused.tick << '\n';
                }
                const auto tiny = execute(0, true, 3 * width);
                parity(execute(0, false, 3 * width), tiny);
                require(!tiny.evidence.native_writes && tiny.evidence.budget_refusals,
                        "small slice committed part of a read-dependent turn");
                for (const auto cap : {240U, 355U, 551U}) {
                    const auto limited = execute(0, true, 0, false, cap);
                    parity(execute(0, false, 0, false, cap), limited);
                    require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                            "read snapshot changed cumulative budget termination");
                }
                std::cout << "ordinary worker snapshot width=" << width << " writes=" << proof.native_writes
                          << " snapshot_rhs=" << proof.native_writer_snapshot_stores
                          << " native_rows=" << proof.native_writer_projection_rows
                          << " overlaps=" << proof.native_writer_projection_overlaps << " retired=" << proof.retired_steps
                          << " refunded=" << stale.evidence.returned_steps << " steps=" << chosen.steps
                          << " ticks=" << chosen.tick << " gc=" << chosen.collections << '\n';
            }
            return 0;
        }
        if (std::string_view(argv[2]) == "--worker-prefix") {
            for (const auto width : {3U, 4U}) {
                const auto execute = [&](unsigned mode, bool native, unsigned slice, bool withdraw = false,
                                         std::uint64_t cap = 100'000, bool revoke = false) {
                    return run(image, mode, native, slice, withdraw, cap, width, 8, 400, native, revoke);
                };
                const auto reference = execute(0, false, 0);
                const auto chosen = execute(0, true, 0);
                parity(reference, chosen);
                const auto& proof = chosen.evidence;
                require(chosen.end.kind == Kind::Completed && !chosen.end.status && chosen.collections &&
                        proof.native_grants && proof.native_writes == width * proof.native_grants &&
                        proof.native_writer_computed_rhs == proof.native_writes &&
                        proof.native_writer_projection_rows > proof.native_writes &&
                        proof.native_writer_projection_overlaps >= proof.native_grants &&
                        proof.native_writer_projection_waves >= proof.native_grants &&
                        proof.native_worker_starts == width && proof.native_worker_joins == width,
                        "actual checked WriteField RHS was not exclusively computed by independent native prefix workers");
                const auto revoked = execute(0, true, 0, false, 100'000, true);
                parity(reference, revoked);
                require(revoked.evidence.native_writer_projection_revoked == 1 &&
                        revoked.evidence.native_writer_computed_rhs, "unspent dropped worker projection changed the run");
                const auto withdrawn = execute(0, true, 0, true);
                parity(reference, withdrawn);
                require(withdrawn.evidence.lost_owner_aborts == 1 && withdrawn.evidence.returned_steps > 3 * width &&
                        withdrawn.evidence.native_writer_computed_rhs,
                        "losing a ready writer allowed a partial computed store or wrong credits");
                for (const auto mode : {1U, 2U, 3U, 4U}) {
                    const auto refused = execute(mode, true, 0);
                    parity(execute(mode, false, 0), refused);
                    require(!refused.evidence.native_writes, "unsupported prefix committed any native write");
                    if (mode == 2) require(refused.evidence.native_scalar_object_alias_refusals,
                                           "missing actual heap publication refusal");
                    if (mode == 3) require(refused.end.kind == Kind::Trapped && refused.end.trap.reason == 1 &&
                                           refused.evidence.native_writer_projection_waves &&
                                           refused.evidence.native_scalar_object_trap_refusals &&
                                           refused.evidence.native_scalar_object_prefix_refusals,
                                           "actual checked worker RHS trap was not left to canonical execution");
                }
                const auto tiny = execute(0, true, 3 * width);
                parity(execute(0, false, 3 * width), tiny);
                require(!tiny.evidence.native_writes && tiny.evidence.budget_refusals,
                        "insufficient slice accepted a partial computed turn");
                for (const auto cap : {150U, 245U, 411U}) {
                    const auto limited = execute(0, true, 0, false, cap);
                    parity(execute(0, false, 0, false, cap), limited);
                    require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                            "worker preparation changed actual global budget termination");
                }
                std::cout << "worker checked RHS width=" << width << " writes=" << proof.native_writes
                          << " native_rhs=" << proof.native_writer_computed_rhs
                          << " native_rows=" << proof.native_writer_projection_rows
                          << " overlapping_prefixes=" << proof.native_writer_projection_overlaps
                          << " retired=" << proof.retired_steps << " refunded=" << withdrawn.evidence.returned_steps
                          << " steps=" << chosen.steps << " ticks=" << chosen.tick << " gc=" << chosen.collections << '\n';
            }
            return 0;
        }
        const bool two_backings = std::string_view(argv[2]) == "--two-backing";
        if (std::string_view(argv[2]) == "--field-list" || two_backings) {
            // The pointer callback and two object allocations increase the
            // real frame/heap footprint. Run both oracles at the same budget.
            const auto execute = [&](unsigned mode, bool native, unsigned slice, bool withdraw = false,
                                     std::uint64_t cap = 100'000, unsigned width = 2) {
                return run(image, mode, native, slice, withdraw, cap, width, 8, two_backings ? 720 : 400);
            };
            for (const auto width : {3U, 4U}) {
                const auto ordinary = execute(0, false, 0);
                const auto native = execute(0, true, 0, false, 100'000, width);
                parity(ordinary, native);
                const auto& proof = native.evidence;
                require(native.end.kind == Kind::Completed && !native.end.status && native.collections &&
                        proof.native_grants && proof.native_grants == proof.both_live_borrows &&
                        proof.native_scalar_object_second_words == proof.native_grants * width &&
                        proof.native_writes == 2 * proof.native_scalar_object_second_words &&
                        proof.native_scalar_object_second_backings == (two_backings ?
                            proof.native_scalar_object_second_words : 0) &&
                        proof.native_scalar_object_peak_width == width &&
                        proof.retired_steps > proof.native_writes &&
                        proof.native_worker_starts == width && proof.native_worker_joins == width,
                        "the compiler fixture did not actually issue independent complete two-field writer claims");
                const auto revoked = execute(0, true, 0, true, 100'000, width);
                parity(ordinary, revoked);
                require(revoked.evidence.lost_owner_aborts == 1 && revoked.evidence.returned_steps > 3 * width &&
                        revoked.evidence.native_scalar_object_second_words != 0,
                        "partial ownership loss spent something before the full multi-field grant");
                for (unsigned mode = 1; mode <= (two_backings ? 6U : 5U); ++mode) {
                    const auto refused = execute(mode, true, 0, false, 100'000, width);
                    parity(execute(mode, false, 0), refused);
                    require(!refused.evidence.native_writes, "invalid actual ordinary task turn was partly published");
                    if (mode == 2) require(refused.evidence.native_scalar_object_alias_refusals &&
                                           refused.evidence.native_scalar_object_prefix_refusals,
                                           "the ordinary incoming heap alias did not invalidate the whole prefix");
                    if (mode == 3) require(refused.end.kind == Kind::Trapped && refused.end.trap.reason == 1 &&
                                           refused.evidence.native_scalar_object_trap_refusals &&
                                           refused.evidence.native_scalar_object_prefix_refusals,
                                           "an actual arithmetic fault after the second field was not left to reference");
                    if (mode == 6) require(refused.end.kind == Kind::Completed && !refused.end.status &&
                                           refused.evidence.native_scalar_object_published_refusals,
                                           "the real retained second backing was not rejected before native writes");
                    if (two_backings)
                        std::cout << "ordinary two-backing refusal width=" << width << " mode=" << mode
                                  << " retains=" << refused.evidence.native_scalar_object_published_refusals
                                  << " steps=" << refused.steps << " ticks=" << refused.tick << '\n';
                }
                const auto sliced = execute(0, true, 3 * width, false, 100'000, width);
                parity(execute(0, false, 3 * width), sliced);
                require(!sliced.evidence.native_writes && sliced.evidence.budget_refusals,
                        "a short logical budget allowed a partial multi-field effect");
                for (const auto cap : {200U, 355U, 541U}) {
                    const auto limited = execute(0, true, 0, false, cap, width);
                    parity(execute(0, false, 0, false, cap), limited);
                    require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                            "field-list claims changed cumulative budget termination");
                }
                std::cout << "ordinary " << (two_backings ? "two-backing" : "same-object") << " list width="
                          << width << " waves=" << proof.native_grants
                          << " writes=" << proof.native_writes << " second=" << proof.native_scalar_object_second_words
                          << " rows=" << proof.native_scalar_object_min_rows << ".." << proof.native_scalar_object_max_rows
                          << " retired=" << proof.retired_steps << " refunded=" << revoked.evidence.returned_steps
                          << " steps=" << native.steps << " ticks=" << native.tick << " gc=" << native.collections << '\n';
            }
            return 0;
        }
        if (std::string_view(argv[2]) == "--bounded-turn") {
            for (const auto width : {3U, 4U}) {
                const auto ordinary = run(image, 0, false, 0);
                const auto native = run(image, 0, true, 0, false, 100'000, width);
                parity(ordinary, native);
                const auto& proof = native.evidence;
                require(native.end.kind == Kind::Completed && !native.end.status && native.collections &&
                        proof.native_grants && proof.native_grants == proof.both_live_borrows &&
                        proof.native_writes == proof.native_grants * width &&
                        proof.native_scalar_object_peak_width == width &&
                        proof.native_scalar_object_min_rows < proof.native_scalar_object_max_rows &&
                        proof.native_scalar_object_max_rows > 3 && proof.native_scalar_object_max_rows <= 8 &&
                        proof.retired_steps > 3 * proof.native_writes &&
                        proof.native_worker_starts == width && proof.native_worker_joins == width,
                        "no real mixed-length canonical turn with additional scalar rows");
                const auto revoked = run(image, 0, true, 0, true, 100'000, width);
                parity(ordinary, revoked);
                require(revoked.evidence.lost_owner_aborts == 1 && revoked.evidence.returned_steps > 3 * width &&
                        revoked.evidence.native_writes, "middle owner withdrawal did not return the full variable credit");
                for (const auto slice : {1U, 3U * width, 31U}) {
                    const auto sliced = run(image, 0, true, slice, false, 100'000, width);
                    parity(run(image, 0, false, slice), sliced);
                    require((slice != 31U && !sliced.evidence.native_writes && sliced.evidence.budget_refusals) ||
                            (slice == 31U && sliced.evidence.native_writes),
                            "the caller slice did not bound the whole actual prefix");
                }
                for (const auto mode : {1U, 2U, 3U, 4U}) {
                    const auto refused = run(image, mode, true, 0, false, 100'000, width);
                    parity(run(image, mode, false, 0), refused);
                    require(!refused.evidence.native_writes, "unsupported actual prefix impermissibly stored");
                    if (mode == 2) require(refused.evidence.native_scalar_object_prefix_refusals &&
                                           refused.evidence.native_scalar_object_alias_refusals,
                                           "missing middle alias refusal");
                    if (mode == 3) require(refused.end.kind == Kind::Trapped && refused.end.trap.reason == 1 &&
                                           refused.evidence.native_scalar_object_prefix_refusals &&
                                           refused.evidence.native_scalar_object_trap_refusals,
                                           "missing real middle arithmetic trap");
                }
                for (const auto cap : {196U, 323U, 449U}) {
                    const auto limited = run(image, 0, true, 0, false, cap, width);
                    parity(run(image, 0, false, 0, false, cap), limited);
                    require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                            "longer native turns changed global budget termination");
                }
                std::cout << "ordinary bounded object turns width=" << width << " waves=" << proof.native_grants
                          << " writes=" << proof.native_writes << " rows=" << proof.native_scalar_object_min_rows
                          << ".." << proof.native_scalar_object_max_rows << " retired=" << proof.retired_steps
                          << " refunded=" << revoked.evidence.returned_steps << " steps=" << native.steps
                          << " ticks=" << native.tick << " gc=" << native.collections << '\n';
            }
            return 0;
        }
        require(std::string_view(argv[2]) == "--cohort", "unknown ordinary writer profile test");
        for (const unsigned width : {3U, 4U}) {
            for (unsigned mode = 0; mode < 4; ++mode) for (const auto slice : {0U, 1U, 17U}) {
                const auto ref = run(image, mode, false, slice);
                const auto native = run(image, mode, true, slice, false, 100'000, width);
                parity(ref, native);
                const auto& proof = native.evidence;
                if (!mode && (!slice || proof.native_grants)) {
                    require(native.end.kind == Kind::Completed && !native.end.status && native.collections &&
                            proof.native_grants && proof.native_scalar_object_peak_width == width &&
                            proof.native_grants == proof.both_live_borrows &&
                            proof.native_writes == width * proof.native_grants &&
                            proof.retired_steps == 3 * width * proof.native_grants &&
                            proof.native_worker_starts == width && proof.native_worker_joins == width,
                            "no real disjoint scalar-object cohort of the advertised physical width");
                }
                if (mode == 1 || slice == 1)
                    require(!proof.native_writes, "cancelled or too short a slice did not refuse the cohort");
                if (mode == 2)
                    require(proof.native_scalar_object_alias_refusals && proof.native_scalar_object_prefix_refusals &&
                            !proof.native_writes, "a real middle backing alias did not abort the current whole prefix");
                if (mode == 3)
                    require(native.end.kind == Kind::Trapped && native.end.trap.reason == 1 && !proof.native_writes &&
                            proof.native_scalar_object_trap_refusals && proof.native_scalar_object_prefix_refusals,
                            "a real prospective middle trap let some prefix writes commit");
                std::cout << "ordinary scalar-object cohort width=" << width << " mode=" << mode << " slice=" << slice
                          << " waves=" << proof.native_grants << " words=" << proof.native_writes
                          << " prefix_refused=" << proof.native_scalar_object_prefix_refusals
                          << " alias_refused=" << proof.native_scalar_object_alias_refusals
                          << " trap_refused=" << proof.native_scalar_object_trap_refusals
                          << " steps=" << native.steps << " ticks=" << native.tick << " gc=" << native.collections << '\n';
            }
            const auto revoked = run(image, 0, true, 0, true, 100'000, width);
            parity(run(image, 0, false, 0), revoked);
            require(revoked.evidence.lost_owner_aborts == 1 && revoked.evidence.returned_steps == 3 * width &&
                    revoked.evidence.native_scalar_object_peak_width == width,
                    "withdrawing one middle physical owner failed to preserve the whole prefix and its credits");
            const auto partial = run(image, 0, true, 0, false, 100'000, width, width - 1);
            parity(run(image, 0, false, 0), partial);
            require(partial.evidence.native_worker_starts == width - 1 &&
                    partial.evidence.native_worker_joins == width - 1 &&
                    !partial.evidence.native_writes && partial.evidence.returned_steps == partial.evidence.reserved_steps,
                    "partial native startup leaked a worker or committed a partial prefix");
            for (const auto cap : {120U, 186U, 261U}) {
                const auto limited = run(image, 0, true, 17, false, cap, width);
                parity(run(image, 0, false, 17, false, cap), limited);
                require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                        "the wider prefix bypassed the cumulative reference step budget");
            }
        }
        for (const auto invalid : {1U, 5U}) {
            nvm::ReferencePairReservationEvidence evidence;
            evidence.verify_native_stores = evidence.verify_native_scalar_object_stores = true;
            evidence.native_scalar_object_width = invalid;
            auto limits = settings();
            limits.reference_pair_reservation = &evidence;
            bool refused = false;
            try { nvm::Execution unsupported(image, {}, limits); }
            catch (const std::invalid_argument&) { refused = true; }
            require(refused && !evidence.native_worker_starts && !evidence.reservations, "invalid cohort width was not refused at admission");
        }
        return 0;
    }
    for (unsigned mode = 0; mode < 4; ++mode) for (const auto slice : {0U, 1U, 6U, 11U}) {
        const auto reference = run(image, mode, false, slice);
        const auto native = run(image, mode, true, slice);
        parity(reference, native);
        const auto& proof = native.evidence;
        if (mode == 0 && (slice == 0 || proof.native_grants)) {
            require(native.end.kind == Kind::Completed && native.end.status == 0 && native.collections &&
                    proof.native_scalar_object_grants && proof.native_scalar_object_grants == proof.native_grants &&
                    proof.native_grants == proof.both_live_borrows && proof.native_writes == 2 * proof.native_grants &&
                    proof.native_writes == proof.verified_untouched_neighbors && proof.native_grants == proof.zero_words &&
                    proof.native_grants == proof.high_words && proof.retired_steps == 6 * proof.native_grants &&
                    proof.native_worker_starts == 2 && proof.native_worker_joins == 2,
                    "the ordinary rooted writers never acquired two real independent native stores");
        } else {
            require(!proof.native_scalar_object_grants && !proof.native_writes, "an excluded source or allowance spent a native write");
            if (mode == 0) require(proof.budget_refusals != 0, "no real short-slice refusal");
            if (mode == 2) require(proof.native_scalar_object_alias_refusals, "no real inbound object publication found");
            if (mode == 3) require(native.end.kind == Kind::Trapped && native.end.trap.reason == 1,
                                   "actual overflowing poll suffix was not left to the reference authority");
            if (mode == 3 && slice == 0) require(proof.native_scalar_object_trap_refusals != 0,
                                               "ordinary trap did not test pre-grant suffix refusal");
        }
        std::cout << "ordinary object stores mode=" << mode << " slice=" << slice << " dual=" << proof.native_grants
                  << " alias_refused=" << proof.native_scalar_object_alias_refusals
                  << " trap_refused=" << proof.native_scalar_object_trap_refusals << " steps=" << native.steps
                  << " ticks=" << native.tick << " gc=" << native.collections << '\n';
    }
    const auto normal = run(image, 0, false, 11);
    const auto revoked = run(image, 0, true, 11, true);
    parity(normal, revoked);
    require(revoked.evidence.lost_owner_aborts == 1 && revoked.evidence.returned_steps == 6 &&
            revoked.evidence.native_scalar_object_grants,
            "loss of one strict native owner did not abort before both writes, preserving all credits");
    for (const auto cap : {100U, 160U, 260U}) {
        const auto limited = run(image, 0, true, 11, false, cap);
        parity(run(image, 0, false, 11, false, cap), limited);
        require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit,
                "early step budget was not canonical");
    }
    auto limits = settings();
    const auto tape = nvm::record(image, {}, {}, limits);
    require(nvm::replay(image, tape, {}, limits).matches, "ordinary reference tape changed");
    nvm::ReferencePairReservationEvidence evidence;
    evidence.verify_native_stores = evidence.verify_native_scalar_object_stores = true;
    limits.reference_pair_reservation = &evidence;
    unsigned refused = 0;
    try { (void)nvm::record(image, {}, {}, limits); } catch (const std::invalid_argument&) { ++refused; }
    try { (void)nvm::replay(image, tape, {}, limits); } catch (const std::invalid_argument&) { ++refused; }
    require(refused == 2 && !evidence.reservations && !evidence.native_worker_starts,
            "unsupported tape attachment touched the native writer");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
