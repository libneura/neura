#pragma once

#include "concurrent_edge_cards.hpp"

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
    explicit ConcurrentObjectMarkProbe(Id capacity) : cards_(std::make_unique<Index>(capacity)) {}
    ConcurrentObjectMarkProbe(const ConcurrentObjectMarkProbe&) = delete;
    ~ConcurrentObjectMarkProbe() {
        finish();
        std::fprintf(stderr,
            "gc-object-shadow: epochs=%zu verified=%zu overlaps=%zu before_images=%zu fallback=%zu task_overlaps=%zu suspended_roots=%zu\n",
            epochs_, verified_, overlaps_, copied_, fallbacks_, task_overlaps_, suspended_roots_);
    }

    bool active() const { return cards_ != nullptr; }
    void publish(std::uint64_t handle, std::span<const Id> edges) {
        if (cards_ && cards_->publish(edges) != handle) fallback();
    }
    void write(std::uint64_t handle, std::span<const Id> edges, bool typed_mutation, bool on_child) {
        if (!cards_) return;
        if (handle > UINT32_MAX || !cards_->replace(static_cast<Id>(handle), edges)) {
            fallback();
            return;
        }
        if (typed_mutation) observe_mutator(on_child);
    }
    void retire(std::uint64_t handle, bool from_program, bool on_child = false) {
        if (!cards_) return;
        if (handle > UINT32_MAX || !cards_->retire(static_cast<Id>(handle))) {
            fallback();
            return;
        }
        if (from_program) observe_mutator(on_child);
    }
    void start(std::span<const Id> roots, std::vector<Id> serial, std::size_t suspended) {
        if (!cards_) return;
        try {
            auto ticket = cards_->begin(roots);
            if (!ticket) { fallback(); return; }
            job_ = std::make_unique<Work>(std::move(ticket), std::move(serial), suspended);
            job_->worker = std::jthread([job = job_.get()] {
                try {
                    job->first = job->ticket->step(1);
                } catch (...) { job->failed = true; }
                job->started.count_down();
                if (job->first != Index::Mark::Pending) return;
                job->resume.acquire();
                try {
                    while (job->ticket->step(Index::max_batch) == Index::Mark::Pending) {}
                } catch (...) { job->failed = true; }
            });
            // Diagnostic positive control: ensure the helper read at least
            // one card before the mutator starts. If not yet done, the
            // helper waits outside graph locks for a real typed mutation.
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
        allow_worker();
        if (job_->worker.joinable()) job_->worker.join();
        auto result = cards_->finish(job_->ticket);
        if (!result || job_->failed) { fallback(); return; }
        auto marked = std::move(result->reachable);
        std::ranges::sort(marked);
        if (marked != job_->expected) {
            std::fputs("gc-object-shadow: exact epoch differs from authoritative serial mark\n", stderr);
            std::abort();
        }
        ++verified_;
        copied_ += result->retained_before_images;
        if (job_->mutated && result->retained_before_images) {
            ++overlaps_;
            if (job_->on_child) ++task_overlaps_;
        }
        suspended_roots_ += job_->suspended_roots;
        job_.reset();
    }
    void fallback() {
        if (!cards_) return;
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
    struct Work {
        Work(Index::Ticket t, std::vector<Id> serial, std::size_t suspended)
            : ticket(std::move(t)), expected(std::move(serial)), suspended_roots(suspended) {}
        const Index::Ticket ticket;
        const std::vector<Id> expected;
        const std::size_t suspended_roots;
        std::latch started{1};
        std::binary_semaphore resume{0};
        Index::Mark first = Index::Mark::Cancelled;
        bool failed = false; // Helper writes; only read once it is joined.
        bool released = false, mutated = false, on_child = false; // Authority only.
        std::jthread worker; // Joined before any of the referenced members die.
    };
    void observe_mutator(bool on_child) {
        if (!job_ || job_->released || job_->first != Index::Mark::Pending) return;
        job_->mutated = true;
        job_->on_child = on_child;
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
};

} // namespace neura::nvm::detail
