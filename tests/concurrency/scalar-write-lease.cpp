#include "nvm/local_scalar_turn.hpp"
#include "nvm/machine.hpp"
#include "nvm/scalar_write_lease.hpp"

#include <array>
#include <cstdlib>
#include <string_view>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>

namespace {
using namespace neura;
using Lease = nvm::ScalarWriteLease;
using nvm::ScalarCellWrite;
using Fragment = nvm::LocalScalarFragment;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

std::shared_ptr<const Fragment> fragment() {
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 1, 0}, {nvr::TypeKind::Object, 0, 0}};
    image.graphs.push_back({2, {{nvr::Activation::Identity, 0, {{0, 1}}}}, {2}});
    nvr::Function fn;
    fn.frame_types = {0, 0, 0, 1};
    for (std::uint32_t i = 0; i < 3; ++i) {
        nvr::Block block;
        block.inputs = {{nvr::ValueKind::Slot, 0, 0}, {nvr::ValueKind::Slot, 0, 1}};
        nvr::Exit next;
        next.resume = i == 0 ? 1 : 2;
        next.poll = i != 0;
        if (i == 0)
            next.assignments = {{0, {nvr::ValueKind::Slot, 0, 1}}, {1, {nvr::ValueKind::Slot, 0, 0}}};
        else
            next.assignments = {{2, {nvr::ValueKind::Lanes, 0, 0}}};
        block.exits.push_back(std::move(next));
        fn.blocks.push_back(std::move(block));
    }
    image.functions.push_back(std::move(fn));
    const std::array<std::uint32_t, 2> cursors{0, 1};
    return Fragment::verify(image, 0, cursors);
}

constexpr std::array initial_a{Lease::Cell{1, 1, true}, Lease::Cell{0, 1, true},
                               Lease::Cell{0xfeed, 1, false}, Lease::Cell{}};
constexpr std::array initial_b{Lease::Cell{0, 1, true}, Lease::Cell{1, 1, true},
                               Lease::Cell{0x1234, 1, false}, Lease::Cell{}};

void verify_commit_and_restore(const Fragment& fragment) {
    Lease lease;
    Lease::Frame a(initial_a), b(initial_b);
    const std::array left{Fragment::Cell{0, 1}, Fragment::Cell{1, 0}};
    const std::array right{Fragment::Cell{0, 0}, Fragment::Cell{1, 1}};
    const auto aa = fragment.capture(0, left), bb = fragment.capture(0, right);
    require(aa && bb, "fixture scalar captures failed");
    const auto initial_left = a.snapshot(), initial_right = b.snapshot();
    require(initial_left && initial_right &&
            !lease.arm(a, 1, a, 1, {3, 3}) && !lease.arm(a, 2, b, 1, {3, 3}) &&
            a.snapshot() == initial_left && b.snapshot() == initial_right,
            "aliasing or stale frame revision disturbed an unarmed arena");
    const auto done = lease.arm(a, 1, b, 1, {3, 3});
    require(done.has_value(), "distinct exact revisions failed to arm");
    std::latch entered_first(1), both_wrote(2), release(1);
    std::array<bool, 2> applied{};
    std::array<std::thread::id, 2> owner{};
    bool double_ownership = false;
    const auto worker = [&](unsigned i) {
        if (i == 1) entered_first.wait();
        auto writer = lease.claim(done->at(i));
        if (i == 0) {
            double_ownership = lease.claim(done->at(1)).has_value();
            entered_first.count_down();
        }
        owner[i] = std::this_thread::get_id();
        if (writer) {
            auto moved = std::move(*writer);
            const auto step = fragment.run_on_port(i ? *bb : *aa, moved, 2);
            applied[i] = !writer->cell(0) && !writer->apply({}) && step.stop == Fragment::Stop::Poll &&
                step.attempts == 2 && step.cursor == 2 && step.rows[0].cursor == 0 && step.rows[1].cursor == 1 &&
                moved.cell(0) == i && moved.cell(2) == i && !moved.cell(3);
            both_wrote.count_down();
            release.wait();
            moved.finish(applied[i]);
            if (moved.cell(0) || moved.apply({})) std::terminate();
        } else {
            both_wrote.count_down();
            release.wait();
        }
    };
    std::jthread left_worker([&] { worker(0); }), right_worker([&] { worker(1); });
    both_wrote.wait();
    const bool held = !a.snapshot() && !b.snapshot() &&
        lease.settle(*done, Lease::Decision::Commit) == Lease::Settlement::Refused;
    release.count_down();
    left_worker.join();
    right_worker.join();
    const auto publication = lease.settle(*done, Lease::Decision::Commit);
    require(applied[0] && applied[1] && owner[0] != owner[1] && !double_ownership && held &&
            publication == Lease::Settlement::Committed && a.revision() == 2 && b.revision() == 2 &&
            (*a.snapshot())[2] == Lease::Cell{0, 1, true} && (*b.snapshot())[2] == Lease::Cell{1, 1, true},
            "independent private writes did not drive a second actual block or were visible before settlement");

    const auto before_a = a.snapshot(), before_b = b.snapshot();
    const auto again = lease.arm(a, 2, b, 2, {3, 1});
    require(again.has_value(), "fresh pair epoch failed");
    bool stale_refused = false, peer_opaque = false, restored = false;
    std::latch both_claimed(2);
    std::jthread w0([&] {
        stale_refused = !lease.claim(done->at(0));
        auto writer = lease.claim(again->at(0));
        both_claimed.count_down();
        both_claimed.wait();
        if (writer) {
            const ScalarCellWrite write{2, 1};
            restored = writer->apply(std::span(&write, 1)) && writer->cell(2) == 1;
            writer->finish(restored);
        }
    });
    std::jthread w1([&] {
        auto writer = lease.claim(again->at(1));
        both_claimed.count_down();
        both_claimed.wait();
        if (writer) {
            const ScalarCellWrite write{2, 0};
            const std::array overflow{ScalarCellWrite{0, 0}, ScalarCellWrite{1, 1}};
            peer_opaque = writer->apply(std::span(&write, 1)) && !writer->apply(overflow) &&
                writer->cell(0) == 1 && writer->cell(1) == 0 && writer->cell(2) == 0;
            writer->finish(true); // Exhaustion cannot be hidden by reporting success.
        }
    });
    w0.join();
    w1.join();
    require(stale_refused && peer_opaque && restored &&
            lease.settle(*done, Lease::Decision::Rollback) == Lease::Settlement::Refused &&
            lease.settle(*again, Lease::Decision::Commit) == Lease::Settlement::Refused &&
            !a.snapshot() && !b.snapshot() &&
            lease.settle(*again, Lease::Decision::Rollback) == Lease::Settlement::RolledBack &&
            a.snapshot() == before_a && b.snapshot() == before_b && a.revision() == 2 && b.revision() == 2,
            "stale or journal-exhausted owner exposed a partial write or advanced a revision");
}

void verify_abandoned_and_failed() {
    Lease owner;
    Lease::Frame a(initial_a), b(initial_b);
    const auto prior_a = a.snapshot(), prior_b = b.snapshot();
    const auto active = owner.arm(a, 1, b, 1, {2, 2});
    require(active.has_value(), "abandon case couldn't arm");
    std::latch changed(1), let_return(1);
    bool worker_wrote = false;
    std::jthread running([&] {
        auto writer = owner.claim(active->at(0));
        const ScalarCellWrite delta{2, 1};
        worker_wrote = writer && writer->apply(std::span(&delta, 1)) && writer->cell(2) == 1;
        changed.count_down();
        let_return.wait();
        // The original raw dormant word and uninitialized flag must return.
    });
    changed.wait();
    const bool cancelled_pending = owner.abandon(*active);
    const auto early = owner.settle(*active, Lease::Decision::Rollback);
    bool cannot_take = false;
    std::jthread refused([&] { cannot_take = !owner.claim(active->at(1)); });
    refused.join();
    let_return.count_down();
    running.join();
    require(cancelled_pending && cannot_take && worker_wrote && early == Lease::Settlement::Refused &&
            owner.settle(*active, Lease::Decision::Commit) == Lease::Settlement::Refused &&
            owner.settle(*active, Lease::Decision::Rollback) == Lease::Settlement::RolledBack &&
            a.snapshot() == prior_a && b.snapshot() == prior_b,
            "abandoned pair was reused before acknowledgment or lost raw original state");

    const auto failed = owner.arm(a, 1, b, 1, {2, 2});
    require(failed.has_value(), "rollback must retain old revisions");
    bool refused_batch = false, completed_peer = false;
    std::latch first_claimed(1), peer_claimed(1);
    std::jthread bad([&] {
        auto writer = owner.claim(failed->at(0));
        first_claimed.count_down();
        peer_claimed.wait();
        const std::array invalid{ScalarCellWrite{0, 0}, ScalarCellWrite{3, 1}}; // opaque slot
        refused_batch = writer && !writer->apply(invalid) && writer->cell(0) == 1 && !writer->cell(3);
        if (writer) writer->finish(false);
    });
    std::jthread peer([&] {
        first_claimed.wait();
        auto writer = owner.claim(failed->at(1));
        peer_claimed.count_down();
        const ScalarCellWrite write{0, 1};
        completed_peer = writer && writer->apply(std::span(&write, 1));
        if (writer) writer->finish(completed_peer);
    });
    bad.join();
    peer.join();
    require(refused_batch && completed_peer &&
            owner.settle(*failed, Lease::Decision::Commit) == Lease::Settlement::Refused &&
            owner.settle(*failed, Lease::Decision::Rollback) == Lease::Settlement::RolledBack &&
            a.snapshot() == prior_a && b.snapshot() == prior_b,
            "invalid opaque write partially affected a numeric slot or exposed valid peer writes");
}
// Isolated process check: ownership violation must terminate before
// executing another line, even with a native owner physically held.
[[noreturn]] void outstanding_destruction(bool destroy_frame) {
    std::set_terminate([] { std::_Exit(42); });
    auto* lease = new Lease;
    auto* left = new Lease::Frame(initial_a);
    auto* right = new Lease::Frame(initial_b);
    const auto grant = lease->arm(*left, 1, *right, 1, {1, 1});
    if (!grant) std::_Exit(1);
    std::latch running(1), held(1);
    std::jthread worker([&] {
        auto writer = lease->claim(grant->at(0));
        if (!writer) std::_Exit(1);
        running.count_down();
        held.wait();
    });
    running.wait();
    if (destroy_frame) delete left;
    else delete lease;
    std::_Exit(0);
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--destroy-frame") outstanding_destruction(true);
    if (argc == 2 && std::string_view(argv[1]) == "--destroy-batch") outstanding_destruction(false);
    require(argc == 1, "unexpected scalar write lease argument");
    const auto plan = fragment();
    require(plan != nullptr, "could not verify scalar two-row model fixture");
    verify_commit_and_restore(*plan);
    verify_abandoned_and_failed();
    require(nvm::detail::probe_opaque_scalar_frame_window(), "actual opaque FrameStack window failed");
    std::cout << "disjoint_native_writers=2 dependent_scalar_rows=2 pair_retirement=1 "
                 "stale_exhausted_partial_abandon_restore=1 dormant_bits_exact=1 "
                 "publication_while_leased=0 actual_disjoint_frame_arenas=2 scheduler_wiring=0\n";
    return 0;
} catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
}
