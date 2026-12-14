#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <utility>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace neura::nvm::detail {

// Bounded snapshot-at-the-beginning edge index, not a Heap or a collector.
// One authority publishes *complete typed handle rows*. A helper sees no VM
// pointer, object payload or mutable unsynchronized edge. Root capture is the
// authority's responsibility. Results must never authorize reclamation unless
// the embedding separately proves complete roots and write/retire coverage.
class ConcurrentEdgeCards {
public:
    using Id = std::uint32_t;
    static constexpr Id max_cards = 4096;
    static constexpr std::size_t max_edges = 16;
    static constexpr std::size_t max_roots = 1024;
    static constexpr std::size_t max_batch = 64;
private:
    struct Row {
        bool live = false;
        std::uint8_t count = 0;
        std::array<Id, max_edges> edges{};
    };
    struct Card {
        std::mutex mutex;
        Row current, before;
        std::uint64_t saved_epoch = 0;
    };
    struct Store {
        explicit Store(Id cap) : cards(std::make_unique<Card[]>(cap)), capacity(cap) {}
        const std::unique_ptr<Card[]> cards;
        const Id capacity;
    };
public:
    enum class Mark { Pending, Complete, Cancelled };
    enum class ExactRewriteWidth : std::uint8_t { One, DistinctPair, SameRowPair };
    static constexpr std::size_t receipt_count(ExactRewriteWidth width) {
        return width==ExactRewriteWidth::One ? 1 : 2;
    }
    struct Result {
        // Exactly the marked snapshot IDs, in discovery order.
        std::vector<Id> reachable;
        std::size_t rows_read = 0;
        std::size_t retained_before_images = 0;
    };
    // The stronger result is available only at an unchanged owner cut.
    // Even this certificate describes copied IDs, never a permission to
    // sweep or modify a Heap.
    class CurrentCut {
    public:
        CurrentCut(CurrentCut&&)=default;
        CurrentCut(const CurrentCut&)=delete;
        std::uint64_t epoch() const { return epoch_; }
        std::uint64_t revision() const { return revision_; }
        Id frontier() const { return frontier_; }
        const Result& exact() const & { return exact_; }
        Result take() && { return std::move(exact_); }
    private:
        friend class ConcurrentEdgeCards;
        CurrentCut(std::uint64_t epoch,std::uint64_t revision,Id frontier,Result result)
            : epoch_(epoch),revision_(revision),frontier_(frontier),exact_(std::move(result)) {}
        std::uint64_t epoch_,revision_;
        Id frontier_;
        Result exact_;
    };
    // Only a historical candidate; the caller must separately validate
    // order, reachability and closure on the authoritative physical Heap.
    struct HistoricalRewrite { Id frontier; Result historical; };
    class Job {
    public:
        Job(const Job&) = delete;
        Job& operator=(const Job&) = delete;

        // Any helper may call this, but concurrent attempts on the same job
        // serialize. Never enter with an authority/card lock held. Zero is
        // a nonblocking-work inspection under the bounded job lock.
        Mark step(std::size_t allowance) {
            std::scoped_lock driver(driver_);
            if (stop_.load(std::memory_order_acquire)) return Mark::Cancelled;
            if (done_) return Mark::Complete;
            const auto limit = std::min(allowance, max_batch);
            for (std::size_t n = 0; n < limit && cursor_ < work_.size(); ++n) {
                if (stop_.load(std::memory_order_acquire)) return Mark::Cancelled;
                const auto id = work_[cursor_++];
                auto row = at_beginning(id);
                ++rows_read_;
                // An expired root/edge is allowed but cannot mark a
                // tombstone. Even a subsequently retired live row is
                // marked if it was live at this exact epoch cut.
                if (!row.live) continue;
                reachable_.push_back(id);
                for (std::size_t edge = 0; edge < row.count; ++edge) offer(row.edges[edge]);
            }
            if (stop_.load(std::memory_order_acquire)) return Mark::Cancelled;
            done_ = cursor_ == work_.size();
            return done_ ? Mark::Complete : Mark::Pending;
        }
    private:
        friend class ConcurrentEdgeCards;
        Job(std::shared_ptr<Store> store,Id frontier,std::uint64_t epoch,std::uint64_t revision,
            std::span<const Id> roots,std::span<const Id> normalized,ExactRewriteWidth width)
            : store_(std::move(store)),frontier_(frontier),epoch_(epoch),revision_(revision),
              rewrite_width_(width),cut_roots_(normalized.begin(),normalized.end()),marked_(static_cast<std::size_t>(frontier)+1,false) {
            work_.reserve(frontier);
            // Defer root-card reads to the helper. No graph row is touched
            // on start, even when the root packet names many live entries.
            for (const auto root : roots) offer(root);
        }
        void offer(Id id) {
            if (id && id <= frontier_ && !marked_[id]) {
                marked_[id] = true;
                work_.push_back(id);
            }
        }
        Row at_beginning(Id id) const {
            auto& card = store_->cards[id - 1];
            std::scoped_lock lock(card.mutex);
            return card.saved_epoch == epoch_ ? card.before : card.current;
        }
        // Must finish or cancel under the owner before enabling the next
        // epoch. No lock acquisition from Job ever nests Card then Job.
        void abandon() {
            stop_.store(true, std::memory_order_release);
            std::scoped_lock join_current_batch(driver_);
            discard_work();
            std::vector<Id>{}.swap(reachable_);
        }
        // Caller holds driver_. A stale ticket can never retain the backing
        // graph or private mark scratch after completion/cancellation.
        void discard_work() {
            store_.reset();
            std::vector<std::uint8_t>{}.swap(marked_);
            std::vector<Id>{}.swap(work_);
            std::vector<Id>{}.swap(cut_roots_);
        }
        std::shared_ptr<Store> store_;
        const Id frontier_;
        const std::uint64_t epoch_,revision_;
        const ExactRewriteWidth rewrite_width_;
        std::vector<Id> cut_roots_; // Owner-generated normalized roots, not a worker-owned root packet.
        std::vector<std::uint8_t> marked_;
        std::vector<Id> work_;
        std::vector<Id> reachable_;
        std::size_t cursor_ = 0, rows_read_ = 0;
        bool done_ = false;
        // Ordered receipts. The explicit same-row mode owns only the first image.
        // These receipts are owner-only; the copied visitor never reads them.
        std::array<Id,2> rewritten_rows_{};
        std::size_t rewrites_=0;
        std::atomic<bool> stop_{false};
        std::mutex driver_;
    };
    using Ticket = std::shared_ptr<Job>;

    explicit ConcurrentEdgeCards(Id capacity) : store_(std::make_shared<Store>(checked_capacity(capacity))) {}
    ConcurrentEdgeCards(const ConcurrentEdgeCards&) = delete;
    ConcurrentEdgeCards& operator=(const ConcurrentEdgeCards&) = delete;
    ~ConcurrentEdgeCards() { if (active_) active_->abandon(); }

    // IDs are monotonic and never reused; exhausted capacity requires the
    // embedding to reject this index, not evict a name that a helper holds.
    std::optional<Id> publish(std::span<const Id> edges) {
        require_owner();
        if (high_==store_->capacity || !valid_row(edges) || revision_==UINT64_MAX) {
            invalidate();
            return {};
        }
        const auto id = high_ + 1;
        auto& card = store_->cards[id - 1];
        std::scoped_lock lock(card.mutex);
        card.current = row(edges);
        high_=id;
        ++revision_;
        return id;
    }
    bool replace(Id id, std::span<const Id> edges, bool* retained_own_row = nullptr) {
        require_owner();
        if (retained_own_row) *retained_own_row=false;
        if (!valid_row(edges)) {
            invalidate();
            return false;
        }
        return change(id, row(edges),retained_own_row);
    }
    // Each admitted rewrite belongs to a fixed one- or two-receipt plan.
    // This path is explicitly historical and never a CurrentCut.
    // No revision rebasing or waiting for an in-flight helper row read.
    bool replace_for_exact_recheck(const Ticket& ticket,Id id,std::span<const Id> edges) {
        require_owner();
        if (!ticket || active_!=ticket ||
            ticket->rewrites_>=receipt_count(ticket->rewrite_width_) ||
            revision_==UINT64_MAX || revision_<ticket->rewrites_ ||
            revision_-ticket->rewrites_!=ticket->revision_ || high_!=ticket->frontier_ ||
            !id || id>high_ || !valid_row(edges)) return false;
        const bool reuse_first=ticket->rewrites_==1 && ticket->rewrite_width_==ExactRewriteWidth::SameRowPair;
        const bool already_rewritten=std::ranges::find(ticket->rewritten_rows_,id)!=ticket->rewritten_rows_.end();
        if (reuse_first!=already_rewritten) return false;
        auto& card=store_->cards[id-1];
        std::unique_lock lock(card.mutex,std::try_to_lock);
        if (!lock || !card.current.live || (card.saved_epoch==epoch_)!=reuse_first ||
            std::ranges::equal(edges,std::span(card.current.edges).first(card.current.count))) return false;
        if (reuse_first) {
            // The original before-image is read-only on the second
            // successful mutation. Do not rebase, restore, or overwrite it.
            if (retained_!=1 || !card.before.live ||
                std::ranges::equal(edges,std::span(card.before.edges).first(card.before.count))) return false;
        } else {
            card.before=card.current;
            card.saved_epoch=epoch_;
            ++retained_;
        }
        card.current=row(edges);
        ++revision_;
        ticket->rewritten_rows_[ticket->rewrites_++]=id;
        return true;
    }
    bool retire(Id id,bool* original_row_retained=nullptr) {
        require_owner();
        if (original_row_retained) *original_row_retained=false;
        return change(id,{},nullptr,original_row_retained);
    }
    Ticket begin(std::span<const Id> roots,ExactRewriteWidth width=ExactRewriteWidth::One) {
        require_owner();
        if ((width!=ExactRewriteWidth::One && width!=ExactRewriteWidth::DistinctPair &&
             width!=ExactRewriteWidth::SameRowPair) ||
            active_ || roots.size() > max_roots || epoch_ == UINT64_MAX ||
            std::ranges::any_of(roots, [&](Id h) { return h > high_; })) return {};
        // All allocations happen before publication; a failed begin leaves
        // barrier state untouched. The owner must fall back if it cannot
        // represent a required edge/graph in the bounded index.
        std::array<Id,max_roots> normalized{};
        const auto exact=normalize(roots,normalized);
        Ticket job(new Job(store_,high_,epoch_+1,revision_,roots,exact,width));
        job->reachable_.reserve(high_);
        ++epoch_;
        retained_ = 0;
        active_ = job;
        return job;
    }
    // Required when the caller takes an unrepresented mutation path.
    // A bounded failure cannot leave a usable partial mark behind.
    void invalidate() {
        require_owner();
        if (active_) {
            active_->abandon();
            active_.reset();
        }
    }
    bool cancel(const Ticket& ticket) {
        require_owner();
        if (!ticket || active_ != ticket) return false;
        invalidate();
        return true;
    }
    // Revoke consumption without waiting for an in-flight copied-row
    // read. The caller must retain/join its bounded task independently;
    // that task's shared ticket owns only the copied Store. It may see a
    // later row after this revocation, but no result can be consumed.
    bool detach(const Ticket& ticket) {
        require_owner();
        if (!ticket || active_!=ticket) return false;
        ticket->stop_.store(true,std::memory_order_release);
        active_.reset();
        return true;
    }

    std::optional<Result> finish(const Ticket& ticket) {
        require_owner();
        if (!ticket || active_ != ticket) return {};
        std::unique_lock fence(ticket->driver_, std::try_to_lock);
        if (!fence || !ticket->done_) return {};
        Result result{std::move(ticket->reachable_), ticket->rows_read_, retained_};
        ticket->discard_work();
        active_.reset();
        return result;
    }
    bool still_current(const Ticket& ticket,std::span<const Id> roots) const {
        require_owner();
        if (!ticket || active_!=ticket || revision_!=ticket->revision_ || roots.size()>max_roots ||
            std::ranges::any_of(roots,[&](Id id){return id>high_;})) return false;
        std::array<Id,max_roots> normalized{};
        return std::ranges::equal(normalize(roots,normalized),ticket->cut_roots_);
    }
    std::optional<CurrentCut> finish_current(const Ticket& ticket,std::span<const Id> roots) {
        if (!still_current(ticket,roots)) return {};
        const auto epoch=ticket->epoch_;
        auto match=finish(ticket);
        if (!match) return {};
        return CurrentCut(epoch,revision_,ticket->frontier_,std::move(*match));
    }
    std::optional<HistoricalRewrite> finish_after_exact_rewrite(const Ticket& ticket,std::span<const Id> roots) {
        require_owner();
        if (!ticket || active_!=ticket || ticket->rewrites_!=receipt_count(ticket->rewrite_width_) ||
            retained_!=(ticket->rewrite_width_==ExactRewriteWidth::SameRowPair ? 1 : ticket->rewrites_) ||
            revision_<ticket->rewrites_ ||
            revision_-ticket->rewrites_!=ticket->revision_ || high_!=ticket->frontier_ || roots.size()>max_roots ||
            std::ranges::any_of(roots,[&](Id id){return id>high_;})) return {};
        std::array<Id,max_roots> normalized{};
        if (!std::ranges::equal(normalize(roots,normalized),ticket->cut_roots_)) return {};
        auto historical=finish(ticket);
        if (!historical) return {};
        return HistoricalRewrite{ticket->frontier_,std::move(*historical)};
    }
private:
    static std::span<const Id> normalize(std::span<const Id> roots,std::array<Id,max_roots>& output) {
        std::size_t used=0;
        for (auto id:roots) if (id) output[used++]=id;
        auto known=std::span(output).first(used);
        std::ranges::sort(known);
        const auto unique=std::ranges::unique(known);
        return known.first(static_cast<std::size_t>(unique.begin()-known.begin()));
    }
    static Id checked_capacity(Id capacity) {
        if (capacity == 0 || capacity > max_cards) throw std::invalid_argument("invalid concurrent edge card capacity");
        return capacity;
    }
    void require_owner() const {
        if (owner_ != std::this_thread::get_id()) throw std::logic_error("concurrent edge cards require their authority");
    }
    bool valid_row(std::span<const Id> edges) const {
        return edges.size() <= max_edges && std::ranges::none_of(edges, [&](Id h) { return h > high_; });
    }
    static Row row(std::span<const Id> edges) {
        Row r;
        r.live = true;
        r.count = static_cast<std::uint8_t>(edges.size());
        std::ranges::copy(edges, r.edges.begin());
        return r;
    }
    bool change(Id id,Row replacement,bool* retained_own_row=nullptr,bool* original_row_retained=nullptr) {
        if (!id || id>high_) return false;
        if (revision_==UINT64_MAX) { invalidate(); return false; }
        auto& card = store_->cards[id - 1];
        std::scoped_lock lock(card.mutex);
        if (!card.current.live) return false;
        if (active_ && id<=active_->frontier_) {
            if (card.saved_epoch!=epoch_) {
                card.before=card.current;
                card.saved_epoch=epoch_;
                ++retained_;
                if (retained_own_row) *retained_own_row=true;
            }
            if (original_row_retained) *original_row_retained=true;
        }
        card.current=replacement;
        ++revision_;
        return true;
    }
    const std::shared_ptr<Store> store_;
    const std::thread::id owner_ = std::this_thread::get_id();
    Ticket active_;
    Id high_ = 0;
    std::uint64_t epoch_=0,revision_=0;
    std::size_t retained_ = 0;
};

} // namespace neura::nvm::detail
