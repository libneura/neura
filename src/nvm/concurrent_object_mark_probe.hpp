#pragma once

#include "concurrent_edge_cards.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <semaphore>
#include <system_error>

namespace neura::nvm::detail {

// Native diagnostic lifetime wrapper. The authoritative serial collector
// supplies the reference mask; the helper never accesses Heap/VM state.
class ConcurrentObjectMarkProbe {
    using Index = ConcurrentEdgeCards;
public:
    using Id = Index::Id;
    static constexpr auto max_edges = Index::max_edges;
    static constexpr auto max_roots = Index::max_roots;
    static constexpr auto max_cards = Index::max_cards;
    static constexpr auto max_batch = Index::max_batch;
    static constexpr std::size_t max_concat_operands=16;
    explicit ConcurrentObjectMarkProbe(Id capacity,bool closure,bool early,bool detach,bool scalar_write,
                                       unsigned ref_write_width,bool same_ref_field)
        : cards_(std::make_unique<Index>(capacity)),closure_requested_(closure),early_enabled_(early),
          detached_enabled_(early && detach),scalar_write_enabled_(early && scalar_write),
          ref_write_width_(early ? ref_write_width : 0),same_ref_field_(early && same_ref_field) {}
    ConcurrentObjectMarkProbe(const ConcurrentObjectMarkProbe&) = delete;
    ~ConcurrentObjectMarkProbe() {
        finish();
        revoke_early(); // Shutdown owns the only early helper join.
        if (early_worker_.joinable()) early_worker_.join();
        std::fprintf(stderr,
            "gc-object-shadow: epochs=%zu verified=%zu overlaps=%zu before_images=%zu fallback=%zu task_overlaps=%zu suspended_roots=%zu array_writes=%zu array_cut_rows=%zu array_verified_overlap=%zu array_cap_fallback=%zu array_active_fallback=%zu region_array_releases=%zu region_array_verified_retire=%zu current_cut_verified=%zu current_cut_rejected=%zu current_cut_installed=%zu rooted_cut_installed=%zu rooted_cut_declined=%zu rooted_cut_pressure=%zu early_launched=%zu early_adopted=%zu early_revoked=%zu early_pending=%zu early_scalar_exits=%zu detached_submitted=%zu detached_completed=%zu early_scalar_heap_writes=%zu early_ref_rewrites=%zu early_ref_checked=%zu early_ref_revalidated=%zu\n",
            epochs_, verified_, overlaps_, copied_, fallbacks_, task_overlaps_, suspended_roots_,
            array_writes_,array_cut_rows_,array_verified_overlap_,array_cap_fallback_,array_active_fallback_,
            region_array_releases_,region_array_verified_retire_,current_cut_verified_,current_cut_rejected_,current_cut_installed_,
            rooted_cut_installed_,rooted_cut_declined_,rooted_cut_pressure_,
            early_launched_,early_adopted_,early_revoked_,early_pending_,early_scalar_exits_,
            detached_submitted_,detached_completed_,early_scalar_heap_writes_,
            early_ref_rewrites_,early_ref_checked_,early_ref_revalidated_);
    }

    bool active() const { return cards_ != nullptr; }
    void publish(std::uint64_t handle, std::span<const Id> edges) {
        revoke_early();
        if (cards_ && cards_->publish(edges) != handle) fallback();
    }
    void write(std::uint64_t handle,std::span<const Id> edges,bool typed_mutation,bool on_child,bool array,
               bool recheck=false) {
        if (recheck) {
            if (allows_ref_write() && typed_mutation && !array && handle<=UINT32_MAX &&
                cards_->replace_for_exact_recheck(early_->ticket,static_cast<Id>(handle),edges))
                ++early_ref_rewrites_;
            else fallback();
            return;
        }
        revoke_early();
        if (!cards_) return;
        bool retained_own_row=false;
        if (handle>UINT32_MAX || !cards_->replace(static_cast<Id>(handle),edges,&retained_own_row)) {
            fallback();
            return;
        }
        if (array) {
            ++array_writes_;
            if (retained_own_row) ++array_cut_rows_;
        }
        if (typed_mutation) observe_mutator(on_child,array && retained_own_row);
    }
    void array_capacity_exhausted() {
        ++array_cap_fallback_;
        if (job_) ++array_active_fallback_;
        fallback();
    }
    void retire(std::uint64_t handle,bool from_program,bool on_child=false,bool region_array=false) {
        revoke_early();
        if (!cards_) return;
        bool original_row_retained=false;
        if (handle>UINT32_MAX || !cards_->retire(static_cast<Id>(handle),&original_row_retained)) {
            fallback();
            return;
        }
        if (region_array) {
            ++region_array_releases_;
            // A preceding element write may have saved this row already.
            // Count only a precise old root in the authoritative mask,
            // then publish this witness only after that cut matches.
            if (job_ && original_row_retained &&
                std::ranges::binary_search(job_->expected,static_cast<Id>(handle)))
                ++job_->region_array_retires;
        }
        if (from_program) observe_mutator(on_child);
    }
    bool wants_current_cut() const { return cards_ && !current_attempted_ && !early_enabled_; }
    bool early_enabled() const { return early_enabled_; }
    bool early_live() const { return early_live_; }
    bool detached_enabled() const { return detached_enabled_; }
    void note_detached_submission(std::size_t bytes) { detached_submitted_=bytes; }
    void note_detached_completion(std::size_t bytes) { detached_completed_=bytes; }
    bool allows_scalar_write() const {
        return scalar_write_enabled_ && early_live_ && !early_scalar_heap_writes_;
    }
    void note_scalar_write() { ++early_scalar_heap_writes_; }
    bool allows_ref_write() const { return early_live_ && early_ref_rewrites_<ref_write_width_; }
    bool accepts_ref_destination(std::uint64_t owner,std::uint32_t field,std::uint64_t prior,std::uint64_t next) {
        if (!same_ref_field_) return true;
        if (early_ref_rewrites_==0) {
            // Tentative until the normal store and first card receipt both
            // commit. Only an accepted receipt enables the second write.
            first_ref_owner_=owner;
            first_ref_field_=field;
            first_ref_target_=prior;
            first_ref_replacement_=next;
            return true;
        }
        return owner==first_ref_owner_ && field==first_ref_field_ && prior==first_ref_replacement_ &&
               next!=first_ref_target_;
    }

    // Called for selected canonical exits, before applying any assignment.
    // A streak avoids attempting a speculative cut during ordinary object
    // construction. At most one autonomous helper is ever started per run.
    bool preview_after_scalar(bool scalar) {
        if (!early_enabled_ || !cards_) return false;
        if (early_live_) {
            if (scalar) {
                if (early_scalar_exits_==2'000'000) revoke_early();
                else ++early_scalar_exits_;
            }
            return false;
        }
        if (early_attempted_) return false;
        if (!scalar) { scalar_streak_=0; return false; }
        return ++scalar_streak_==16;
    }
    void start_early(std::span<const Id> roots) {
        if (!cards_ || early_attempted_) return;
        early_attempted_=true;
        Index::Ticket ticket;
        try {
            const auto width=same_ref_field_ ? Index::ExactRewriteWidth::SameRowPair :
                ref_write_width_==2 ? Index::ExactRewriteWidth::DistinctPair : Index::ExactRewriteWidth::One;
            ticket=cards_->begin(roots,width);
            if (!ticket) return;
            early_=std::make_shared<Early>(ticket);
            early_worker_=std::jthread([task=early_] {
                auto outcome=Index::Mark::Cancelled;
                try { outcome=task->ticket->step(Index::max_batch); } catch (...) {}
                task->outcome.store(outcome,std::memory_order_release);
            });
            early_live_=true;
            ++early_launched_;
        } catch (const std::bad_alloc&) {
            if (ticket) (void)cards_->detach(ticket);
        } catch (const std::system_error&) {
            if (ticket) (void)cards_->detach(ticket);
        }
    }
    void revoke_early() {
        if (!early_live_) return;
        early_live_=false;
        ++early_revoked_;
        if (cards_) (void)cards_->detach(early_->ticket);
    }
    template<class Commit>
    bool try_early(std::span<const Id> fresh_roots,Commit&& commit) {
        if (!early_live_) return false;
        if (early_->outcome.load(std::memory_order_acquire)!=Index::Mark::Complete || !early_scalar_exits_) {
            ++early_pending_;
            revoke_early();
            return false;
        }
        // try_lock inside finish_current; never obtain the result by
        // waiting or by advancing this helper on the owner.
        const auto validate=[&](auto frontier,const Index::Result& result) {
            try {
                if (commit(frontier,fresh_roots,std::span<const Id>(result.reachable))) {
                    early_live_=false;
                    ++early_adopted_;
                    return true;
                }
            } catch (const std::bad_alloc&) {}
            return false;
        };
        if (early_ref_rewrites_ || ref_write_width_==2) {
            auto historical=cards_->finish_after_exact_rewrite(early_->ticket,fresh_roots);
            if (historical) {
                ++early_ref_checked_;
                if (validate(historical->frontier,historical->historical)) {
                    ++early_ref_revalidated_;
                    return true;
                }
            }
        } else if (auto cut=cards_->finish_current(early_->ticket,fresh_roots)) {
            if (validate(cut->frontier(),cut->exact())) return true;
        }
        revoke_early();
        return false;
    }

    bool prepare_current_cut(std::span<const Id> roots,std::size_t suspended) {
        if (!wants_current_cut()) return false;
        current_attempted_=true;
        start(roots,{},suspended,true);
        return job_!=nullptr;
    }

    bool closure_requested() const { return closure_requested_; }
    void decline_rooted_cut(bool pressure=false) {
        ++rooted_cut_declined_;
        if (pressure) ++rooted_cut_pressure_;
    }

    template<class Commit>
    bool try_rooted_cut(std::span<const Id> fresh_roots,Commit&& commit) {
        if (!job_ || !job_->unsealed_current || job_->first==Index::Mark::Pending) {
            decline_rooted_cut();
            return false; // The ordinary serial path can still seal a historical witness.
        }
        if (job_->worker.joinable()) job_->worker.join(); // First bounded batch already signaled completion.
        auto current=cards_->finish_current(job_->ticket,fresh_roots);
        if (current && !job_->failed) {
            try {
                const auto frontier=current->frontier();
                // Keep discovery order. Earlier actual edges must witness
                // the root ancestry of every later declared live node.
                if (commit(frontier,fresh_roots,std::span<const Id>(current->exact().reachable))) {
                    ++rooted_cut_installed_;
                    ++verified_;
                    suspended_roots_+=job_->suspended_roots;
                    job_.reset();
                    return true;
                }
            } catch (const std::bad_alloc&) {
                // Scratch failure is before the first mark write.
            }
        }
        decline_rooted_cut();
        fallback();
        return false;
    }

    template<class Install>
    void seal_current_cut(std::span<const Id> fresh_roots,std::vector<Id> serial,Install&& install) {
        if (!job_ || !job_->unsealed_current) { fallback(); return; }
        if (!cards_->still_current(job_->ticket,fresh_roots)) { ++current_cut_rejected_; fallback(); return; }
        job_->expected=std::move(serial);
        job_->unsealed_current=false;
        // Do not wait for a second batch just to prove the stronger cut.
        // Large jobs remain ordinary historical comparators and can
        // overlap the mutator only after the real serial sweep.
        if (job_->first==Index::Mark::Pending) return;
        if (job_->worker.joinable()) job_->worker.join();
        auto candidate=cards_->finish_current(job_->ticket,fresh_roots);
        if (!candidate || job_->failed) { ++current_cut_rejected_; fallback(); return; }
        const auto frontier=candidate->frontier();
        auto marked=std::move(*candidate).take().reachable;
        std::ranges::sort(marked);
        if (marked!=job_->expected) { ++current_cut_rejected_; fallback(); return; }
        // Exact card/owner authorization is necessary but not sufficient:
        // the Heap independently checks the whole physical serial mask.
        if (!install(frontier,std::span<const Id>(marked))) { ++current_cut_rejected_; fallback(); return; }
        ++current_cut_installed_;
        ++current_cut_verified_;
        ++verified_;
        suspended_roots_+=job_->suspended_roots;
        job_.reset();
    }

    void start(std::span<const Id> roots,std::vector<Id> serial,std::size_t suspended,bool current=false) {
        if (!cards_) return;
        try {
            auto ticket = cards_->begin(roots);
            if (!ticket) { fallback(); return; }
            job_ = std::make_unique<Work>(std::move(ticket),std::move(serial),suspended,current);
            job_->worker = std::jthread([job = job_.get()] {
                try {
                    job->first=job->ticket->step(job->unsealed_current ? Index::max_batch : 1);
                } catch (...) { job->failed = true; }
                job->started.count_down();
                if (job->first != Index::Mark::Pending) return;
                job->resume.acquire();
                try {
                    while (job->ticket->step(Index::max_batch) == Index::Mark::Pending) {}
                } catch (...) { job->failed = true; }
            });
            // Existing opt-in diagnostic handshake: one bounded initial
            // batch. The first current-cut trial can use up to 64 rows; no
            // second batch is required for a current-cut receipt. An
            // incomplete helper parks outside graph locks for mutation.
            job_->started.wait();
            ++epochs_;
        } catch (const std::bad_alloc&) {
            fallback();
        } catch (const std::system_error&) {
            fallback();
        }
    }
    void finish() {
        if (!job_) return;
        if (job_->unsealed_current) { fallback(); return; } // Trap/oom before authoritative receipt.
        allow_worker();
        if (job_->worker.joinable()) job_->worker.join();
        auto result = cards_->finish(job_->ticket);
        if (!result || job_->failed) { fallback(); return; }
        if (!matches(std::move(result->reachable))) return;
        ++verified_;
        copied_ += result->retained_before_images;
        if (job_->mutated && result->retained_before_images) {
            ++overlaps_;
            if (job_->on_child) ++task_overlaps_;
        }
        if (job_->array_cut_overlap) ++array_verified_overlap_;
        region_array_verified_retire_+=job_->region_array_retires;
        suspended_roots_ += job_->suspended_roots;
        job_.reset();
    }
    void fallback() {
        if (!cards_) return;
        revoke_early();
        ++fallbacks_;
        cards_->invalidate();
        if (job_) {
            allow_worker();
            if (job_->worker.joinable()) job_->worker.join();
            job_.reset();
        }
        cards_.reset();
    }
private:
    bool matches(std::vector<Id> marked) {
        std::ranges::sort(marked);
        if (marked==job_->expected) return true;
        std::fputs("gc-object-shadow: exact epoch differs from authoritative serial mark\n",stderr);
        std::abort();
    }
    struct Work {
        Work(Index::Ticket t,std::vector<Id> serial,std::size_t suspended,bool current)
            : ticket(std::move(t)),expected(std::move(serial)),suspended_roots(suspended),unsealed_current(current) {}
        const Index::Ticket ticket;
        std::vector<Id> expected; // Authority only, filled after serial mark for current-cut trials.
        const std::size_t suspended_roots;
        std::latch started{1};
        std::binary_semaphore resume{0};
        Index::Mark first = Index::Mark::Cancelled;
        bool failed = false; // Helper writes; only read once it is joined.
        std::size_t region_array_retires=0; // Authority only; part of the same verified epoch.
        bool unsealed_current; // Helper only reads it before publishing the first-batch latch.
        bool released = false, mutated = false, on_child = false, array_cut_overlap = false; // Authority only.
        std::jthread worker; // Joined before any of the referenced members die.
    };
    void observe_mutator(bool on_child,bool exact_array_cut=false) {
        if (!job_ || job_->released || job_->first != Index::Mark::Pending) return;
        job_->mutated = true;
        job_->on_child = on_child;
        job_->array_cut_overlap=exact_array_cut;
        allow_worker();
    }
    void allow_worker() {
        if (job_->released) return;
        job_->released = true;
        job_->resume.release();
    }

    std::unique_ptr<Index> cards_;
    std::unique_ptr<Work> job_;
    std::size_t epochs_ = 0, verified_ = 0, overlaps_ = 0, copied_ = 0, fallbacks_ = 0;
    std::size_t task_overlaps_ = 0, suspended_roots_ = 0;
    std::size_t array_writes_=0,array_cut_rows_=0,array_verified_overlap_=0,array_cap_fallback_=0,array_active_fallback_=0;
    std::size_t region_array_releases_=0,region_array_verified_retire_=0,current_cut_verified_=0,current_cut_rejected_=0;
    std::size_t current_cut_installed_=0;
    bool current_attempted_=false;
    const bool closure_requested_,early_enabled_,detached_enabled_,scalar_write_enabled_;
    const unsigned ref_write_width_;
    const bool same_ref_field_;
    std::uint64_t first_ref_owner_=0,first_ref_target_=0,first_ref_replacement_=0;
    std::uint32_t first_ref_field_=0;
    std::size_t early_ref_rewrites_=0,early_ref_checked_=0,early_ref_revalidated_=0;
    std::size_t detached_submitted_=0,detached_completed_=0,early_scalar_heap_writes_=0;
    std::size_t rooted_cut_installed_=0,rooted_cut_declined_=0,rooted_cut_pressure_=0;
    struct Early {
        explicit Early(Index::Ticket job) : ticket(std::move(job)) {}
        const Index::Ticket ticket;
        std::atomic<Index::Mark> outcome{Index::Mark::Pending};
    };
    std::shared_ptr<Early> early_;
    std::jthread early_worker_;
    std::size_t scalar_streak_=0,early_launched_=0,early_adopted_=0,early_revoked_=0,early_pending_=0,early_scalar_exits_=0;
    bool early_attempted_=false,early_live_=false;
};

} // namespace neura::nvm::detail
