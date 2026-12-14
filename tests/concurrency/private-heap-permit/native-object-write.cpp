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
        bool withdraw = false, std::uint64_t cap = 100'000) {
    auto limits = settings();
    limits.max_steps = cap;
    Run out;
    out.evidence.verify_native_stores = native;
    out.evidence.verify_native_scalar_object_stores = native;
    out.evidence.withdraw_first_native_owner = withdraw;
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
    require(argc == 2, "expected a compiler-produced ordinary scalar object writer image");
    std::ifstream in(argv[1], std::ios::binary);
    const auto image = nvr::load(std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), {}));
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
