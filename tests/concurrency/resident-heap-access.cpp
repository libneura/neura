#include "nvm/heap.hpp"
#include "nvm/resident_heap_access.hpp"

#include <array>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>

using neura::nvm::Heap;
using neura::nvm::ResidentHeapAccess;
using neura::nvr::TypeKind;

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << "line " << __LINE__ << ": " << #expr << '\n'; std::abort(); } \
} while (false)

void paired_custody() {
    bool invalid_width = false;
    try { ResidentHeapAccess unsupported(3); }
    catch (const std::invalid_argument&) { invalid_width = true; }
    CHECK(invalid_width);

    using Ticket = ResidentHeapAccess::FrameTicket;
    using Source = ResidentHeapAccess::Source;
    ResidentHeapAccess gate(2);
    Heap heap;
    unsigned effects = 0;
    const auto allocate = [&] {
        auto access = gate.try_heap();
        if (!access) return false;
        ++effects;
        return heap.create_object(0, 2) != 0;
    };
    const std::array<Source, 2> first{{{11, 1, 7, 2, 9}, {12, 1, 8, 3, 4}}};
    const std::array<Source, 2> next{{{11, 2, 9, 2, 10}, {12, 2, 10, 3, 5}}};
    std::optional<std::array<Ticket, 2>> offered, renewed;
    std::optional<Ticket> solo;
    std::latch left_bound(1), start_right(1), right_bound(1);
    std::latch solo_ready(1), solo_owned(1), solo_release(1), solo_returned(1);
    std::latch pair_ready(1), two_owned(2), release_left(1), release_right(1);
    std::latch left_returned(1), right_returned(1);
    std::latch next_ready(1), left_cancel_seen(1), right_next_owned(1), right_next_release(1);

    std::jthread left([&] {
        auto enrollment = gate.enroll_worker(0);
        CHECK(enrollment && !gate.enroll_worker(1)); // The second lane cannot alias this physical worker.
        left_bound.count_down();
        solo_ready.wait();
        {
            auto hold = enrollment->claim(*solo);
            CHECK(hold);
            solo_owned.count_down();
            solo_release.wait();
        }
        solo_returned.count_down();
        pair_ready.wait();
        CHECK(!enrollment->claim((*offered)[1]));
        {
            auto own = enrollment->claim((*offered)[0]);
            CHECK(own && !gate.try_heap());
            two_owned.count_down();
            release_left.wait();
        }
        left_returned.count_down();
        next_ready.wait();
        CHECK(!enrollment->claim((*offered)[0]) && !enrollment->claim((*renewed)[0]));
        left_cancel_seen.count_down();
    });

    std::jthread right([&] {
        start_right.wait();
        auto enrollment = gate.enroll_worker(1);
        CHECK(enrollment);
        right_bound.count_down();
        pair_ready.wait();
        CHECK(!enrollment->claim((*offered)[0]));
        {
            auto own = enrollment->claim((*offered)[1]);
            CHECK(own && !gate.try_heap());
            two_owned.count_down();
            release_right.wait();
        }
        right_returned.count_down();
        next_ready.wait();
        CHECK(!enrollment->claim((*offered)[1]));
        auto own = enrollment->claim((*renewed)[1]);
        CHECK(own && !gate.try_heap());
        right_next_owned.count_down();
        right_next_release.wait();
    });

    left_bound.wait();
    // Neither an incomplete pool nor an invalid pair can publish the first
    // frame as a partial side effect or block a legitimate heap allocation.
    CHECK(!gate.offer_frame_pair(first) && allocate() && effects == 1);
    start_right.count_down();
    right_bound.wait();
    auto duplicate = first;
    duplicate[1].task = duplicate[0].task;
    auto invalid = first;
    invalid[1].queue_generation = 0;
    CHECK(!gate.offer_frame_pair(duplicate) && !gate.offer_frame_pair(invalid) &&
          !gate.offer_frame(first[0]) && !gate.offer_detached(0, next[0], {}) &&
          allocate() && effects == 2);
    {
        auto heap_access = gate.try_heap();
        CHECK(heap_access && !gate.offer_frame_pair(first));
    }
    solo = gate.offer_solo_frame(0, next[0]);
    CHECK(solo && !gate.offer_frame_pair(first) && !gate.offer_solo_frame(1, next[1]) &&
          !gate.try_heap() && !gate.retire_solo_frame(*solo));
    solo_ready.count_down();
    solo_owned.wait();
    CHECK(!gate.offer_frame_pair(first) && !gate.try_heap() && !gate.revoke_offered_frame(*solo));
    solo_release.count_down();
    solo_returned.wait();
    CHECK(!gate.offer_frame_pair(first) && !gate.try_heap() &&
          gate.retire_solo_frame(*solo) && !gate.retire_solo_frame(*solo));

    offered = gate.offer_frame_pair(first);
    CHECK(offered && !gate.offer_frame_pair(next) && !allocate() &&
          !gate.retire_frame_pair(*offered) && effects == 2 && heap.last_handle() == 2);
    pair_ready.count_down();
    two_owned.wait();
    CHECK(!allocate() && !gate.revoke_offered_frame((*offered)[0]) &&
          !gate.revoke_offered_frame((*offered)[1]) && !gate.close());

    release_left.count_down();
    left_returned.wait();
    // The left side having returned cannot authorize the shared heap while
    // the right side still owns its frame or force partial pair retirement.
    CHECK(!allocate() && !gate.retire_frame_pair(*offered) &&
          !gate.retire_frame((*offered)[0]) && !gate.retire_solo_frame((*offered)[0]) &&
          !gate.offer_solo_frame(0, next[0]) && heap.last_handle() == 2);
    release_right.count_down();
    right_returned.wait();
    CHECK(!allocate() && !gate.retire_solo_frame((*offered)[1]) &&
          !gate.retire_frame_pair({(*offered)[1], (*offered)[0]}));
    // This is the exact post-restore boundary for both frame owners.
    CHECK(gate.retire_frame_pair(*offered) && !gate.retire_frame_pair(*offered));
    CHECK(allocate() && effects == 3);

    renewed = gate.offer_frame_pair(next);
    CHECK(renewed && gate.revoke_offered_frame((*renewed)[0]) && !allocate() &&
          !gate.retire_frame_pair(*renewed) && !gate.retire_frame_pair(*offered));
    next_ready.count_down();
    left_cancel_seen.wait();
    right_next_owned.wait();
    CHECK(!allocate() && !gate.retire_frame_pair(*renewed) && heap.last_handle() == 3);
    right_next_release.count_down();
    right.join();
    left.join();
    CHECK(!allocate() && !gate.quiescent_after_worker_exit() && gate.retire_frame_pair(*renewed));
    CHECK(allocate() && effects == 4 && heap.last_handle() == 4 &&
          gate.quiescent_after_worker_exit() && gate.close());
}

int main() {
    ResidentHeapAccess guard;
    Heap heap;
    const ResidentHeapAccess::Source first{0, 1, 1, 0, 0};
    const ResidentHeapAccess::Source cancelled{0, 1, 2, 0, 1};
    const ResidentHeapAccess::Source copied{1, 2, 3, 1, 12};
    const ResidentHeapAccess::Source fresh{1, 3, 4, 1, 12};
    std::optional<ResidentHeapAccess::FrameTicket> frame, revoked;
    std::optional<ResidentHeapAccess::DetachedTicket> detached, replacement;
    std::latch enrolled(1), borrow_offer(1), borrowed(1), return_borrow(1), borrow_returned(1);
    std::latch revoked_offer(1), observed_revocation(1);
    std::latch copied_offer(1), copied_claimed(1), allocated_while_copied(1), copied_returned(1);
    std::latch fresh_offer(1);
    unsigned allocations = 0;
    std::uint64_t copied_result = 0;

    const auto allocate = [&]() -> std::uint64_t {
        auto permission = guard.try_heap();
        if (!permission) return 0;
        // The actual unpublished managed object allocation is after the
        // same admission check a future authority allocation would use.
        ++allocations;
        return heap.create_object(0, 2);
    };

    CHECK(!guard.enroll_worker() && !guard.offer_frame(first));
    std::jthread resident([&] {
        auto registration = guard.enroll_worker();
        CHECK(registration && !guard.enroll_worker() && !guard.try_heap());
        enrolled.count_down();
        borrow_offer.wait();
        {
            auto access = registration->claim(*frame);
            CHECK(access && !registration->claim(*frame) && !guard.try_heap());
            borrowed.count_down();
            return_borrow.wait();
        }
        borrow_returned.count_down();
        revoked_offer.wait();
        CHECK(!registration->claim(*frame) && !registration->claim(*revoked));
        observed_revocation.count_down();

        copied_offer.wait();
        {
            auto input = registration->claim(*detached);
            CHECK(input && !registration->claim(*detached));
            CHECK(!guard.try_heap());
            CHECK(input->operands().size() == 3 && input->operands()[0].bits == 255 &&
                  input->operands()[1].bits == 1 && input->operands()[2].bits == ~std::uint64_t{0});
            // Separate pure work begins before the actual authority
            // allocation and completes from the same sealed inputs after
            // its synchronization point. No timing assumption is needed.
            const auto partial = input->operands()[0].bits + input->operands()[1].bits;
            copied_claimed.count_down();
            allocated_while_copied.wait();
            CHECK(input->operands()[0].bits == 255 && !guard.try_heap());
            copied_result = partial + input->operands()[2].bits;
        }
        copied_returned.count_down();

        fresh_offer.wait();
        CHECK(!registration->claim(*detached));
        auto input = registration->claim(*replacement);
        CHECK(input && input->operands().empty());
    });

    enrolled.wait();
    CHECK(!guard.quiescent_after_worker_exit());
    std::jthread outsider([&] { CHECK(!guard.enroll_worker() && !guard.try_heap()); });
    outsider.join();

    {
        auto outer = guard.try_heap();
        CHECK(outer && !guard.offer_frame(first) && !guard.close());
        const auto handle = allocate(); // Nested authority tenure is valid.
        CHECK(handle && heap.find(handle) && allocations == 1);
    }
    auto untrusted_stamp = first;
    untrusted_stamp.frame_epoch = 0;
    CHECK(!guard.offer_frame(untrusted_stamp));
    frame = guard.offer_frame(first);
    CHECK(frame && !guard.retire_frame(*frame) && !guard.close());
    CHECK(allocate() == 0 && allocations == 1 && heap.last_handle() == 1);
    borrow_offer.count_down();
    borrowed.wait();
    CHECK(allocate() == 0 && allocations == 1 && !guard.revoke_offered_frame(*frame) &&
          !guard.retire_frame(*frame) && !guard.offer_detached(0, copied, {}));
    return_borrow.count_down();
    borrow_returned.wait();
    // A returned native callback does not imply physical restore. The
    // authority cannot mutate the heap until it explicitly retires custody.
    CHECK(allocate() == 0 && allocations == 1 && !guard.close());
    CHECK(guard.retire_frame(*frame) && !guard.retire_frame(*frame));

    revoked = guard.offer_frame(cancelled);
    CHECK(revoked && guard.revoke_offered_frame(*revoked));
    CHECK(allocate() == 0 && allocations == 1 && !guard.revoke_offered_frame(*revoked));
    revoked_offer.count_down();
    observed_revocation.wait();
    CHECK(guard.retire_frame(*revoked));

    const std::array<ResidentHeapAccess::Scalar, 1> object{{{{TypeKind::Object, 0, 0}, 1}}};
    const std::array<ResidentHeapAccess::Scalar, 1> float_lane{{{{TypeKind::Float, 64, 0}, 1}}};
    const std::array<ResidentHeapAccess::Scalar, 1> invalid_bool{{{{TypeKind::Bool, 0, 0}, 2}}};
    const std::array<ResidentHeapAccess::Scalar, ResidentHeapAccess::max_operands + 1> excess{};
    CHECK(!guard.offer_detached(0, copied, object) && !guard.offer_detached(0, copied, float_lane) &&
          !guard.offer_detached(0, copied, invalid_bool) && !guard.offer_detached(0, copied, excess) &&
          !guard.offer_detached(copied.task, copied, {}));
    auto words = std::to_array<ResidentHeapAccess::Scalar>({
        {{TypeKind::Signed, 8, 0}, ~std::uint64_t{0}},
        {{TypeKind::Bool, 0, 0}, 1},
        {{TypeKind::Unsigned, 64, 0}, ~std::uint64_t{0}},
    });
    {
        auto canonical = guard.try_heap();
        CHECK(canonical);
        detached = guard.offer_detached(0, copied, words);
        CHECK(detached && !guard.accept_detached(*detached, copied) && !guard.offer_frame(first));
        words[0].bits = 1;
        copied_offer.count_down();
        copied_claimed.wait();
        CHECK(!guard.discard_detached(*detached) && !guard.close());
        const auto handle = allocate();
        CHECK(handle && heap.find(handle) && allocations == 2); // Real allocation while resident holds detached copy.
        allocated_while_copied.count_down();
    }
    copied_returned.wait();
    CHECK(copied_result == 255);
    CHECK(!guard.accept_detached(*detached, fresh) && guard.discard_detached(*detached));
    replacement = guard.offer_detached(0, fresh, {});
    CHECK(replacement && !guard.discard_detached(*detached) && !guard.accept_detached(*replacement, fresh));
    fresh_offer.count_down();
    resident.join();

    CHECK(!guard.quiescent_after_worker_exit()); // The returned scalar ticket still needs retirement.
    CHECK(guard.accept_detached(*replacement, fresh) && !guard.accept_detached(*replacement, fresh));
    CHECK(guard.quiescent_after_worker_exit());
    CHECK(guard.close() && !guard.try_heap() && !guard.offer_frame(first) && heap.last_handle() == 2);

    ResidentHeapAccess different_run;
    std::latch foreign_ready(1), foreign_offer(1);
    std::optional<ResidentHeapAccess::FrameTicket> local;
    std::jthread second([&] {
        auto enrollment = different_run.enroll_worker();
        CHECK(enrollment);
        foreign_ready.count_down();
        foreign_offer.wait();
        CHECK(!enrollment->claim(*frame) && enrollment->claim(*local));
    });
    foreign_ready.wait();
    local = different_run.offer_frame(first); // Same numerical source, same first serial, different run.
    CHECK(local && !different_run.revoke_offered_frame(*frame));
    foreign_offer.count_down();
    second.join();
    CHECK(different_run.retire_frame(*local) && different_run.close());

    paired_custody();
    std::cout << "resident heap guards denied effects during raw custody; two real W1 allocations permitted, "
                 "including one under sealed scalar overlap; W2 pair fences tested with real native owners and "
                 "no partial retirement or handle mint; stale/foreign/cancellation paths retired\n";
}
