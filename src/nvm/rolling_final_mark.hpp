#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>

namespace neura::nvm::detail {

// Shadow only, one ordinary owner and one copied packet. Neither the
// worker nor any result refers to Heap, an object address, or mark bits.
class RollingFinalMark {
public:
    using Id=std::uint32_t;
    static constexpr Id max_handle=4096;
    static constexpr std::size_t max_edges=16,max_roots=1024;
    struct Row {
        bool live=false;
        std::uint8_t kind=0,used=0;
        std::uint32_t type=0;
        std::uint64_t length=0;
        std::array<Id,max_edges> edges{};
        bool operator==(const Row&) const=default;
    };
    using Mask=std::array<std::uint8_t,max_handle+1>;
    struct Counts {
        std::uint64_t cuts=0,posted=0,checked=0,mismatch=0,busy=0,pressure=0,poisoned=0;
        std::uint64_t root_changes=0,mask_changes=0,first=0,last=0;
    };
    static constexpr Id early_frontier=2048;
    static constexpr std::size_t early_dirty_limit=128;
    struct Premark {
        Mask roots{},members{};
        std::array<Id,early_frontier+1> parents{},ranks{};
        Id count=0;
        bool complete=false;
    };
    // The worker can use only this immutable opening packet. These
    // bounded pure routines also support deterministic native controls.
    static Premark build_premark(std::span<const Row> rows,Id frontier,std::span<const Id> roots) {
        Premark proof;
        if (!frontier || frontier>early_frontier || rows.size()<=frontier || roots.size()>max_roots) return proof;
        std::array<Id,early_frontier> queue{};
        std::size_t size=0,cursor=0;
        const auto offer=[&](Id id,Id parent) {
            if (!id || id>frontier || !rows[id].live) return false;
            if (!proof.members[id]) {
                proof.members[id]=1;
                proof.parents[id]=parent;
                queue[size++]=id;
                proof.ranks[id]=static_cast<Id>(size);
            }
            return true;
        };
        for (Id id:roots) {
            if (!offer(id,0)) return Premark{};
            proof.roots[id]=1;
        }
        while (cursor<size) {
            const auto id=queue[cursor++];
            const auto& row=rows[id];
            if (!valid(row,frontier)) return Premark{};
            for (Id h:std::span(row.edges).first(row.used))
                if (!offer(h,id)) return Premark{};
        }
        proof.count=static_cast<Id>(size);
        proof.complete=true;
        return proof;
    }

    static bool reconcile(const Premark& proof,Id opening,std::uint64_t revision,
                          std::span<const Row> before,Id frontier,std::span<const Row> now,
                          std::span<const std::uint64_t> versions,const Mask& roots,
                          std::size_t& changed,std::size_t& avoided) {
        if (!proof.complete || !opening || opening>early_frontier || opening>frontier ||
            frontier>max_handle || before.size()<=opening || now.size()<=frontier || versions.size()<=frontier)
            return false;
        for (Id id=0;id<=max_handle;++id)
            if ((proof.roots[id] && !roots[id]) || (roots[id] && !proof.members[id])) return false;
        std::size_t dirty=0;
        changed=0; avoided=0;
        for (Id id=1;id<=opening;++id) {
            if (!proof.members[id]) continue;
            const auto& row=now[id];
            const auto& old=before[id];
            if (!row.live || row.kind!=old.kind || row.type!=old.type || row.length!=old.length) return false;
            if (versions[id]>revision) {
                if (++dirty>early_dirty_limit || !valid(row,frontier)) return false;
                if (row!=old) ++changed;
                for (Id edge:std::span(row.edges).first(row.used))
                    if (!proof.members[edge] || !now[edge].live) return false;
            } else ++avoided;
            if (!proof.roots[id]) {
                const auto parent=proof.parents[id];
                if (!parent || parent>opening || !proof.members[parent] || !now[parent].live) return false;
                const auto& parent_row=now[parent];
                if (versions[parent]>revision) {
                    if (!valid(parent_row,frontier)) return false;
                    const auto edges=std::span(parent_row.edges).first(parent_row.used);
                    if (std::ranges::find(edges,id)==edges.end()) return false;
                }
            }
        }
        return true;
    }
    static constexpr Id max_plan_members=64;

    // Read-only exact rooted proof against the owner-checked physical
    // rows. Rank is a traversal witness, never an allocation/handle order.
    static bool prove_ranked_cut(const Premark& proof,Id frontier,std::span<const Row> physical,const Mask& fresh) {
        if (!proof.complete || proof.count>max_plan_members || !frontier || frontier>max_handle ||
            physical.size()<=frontier || proof.members[0] || fresh[0]) return false;
        std::array<bool,max_plan_members+1> ranks{};
        Id counted=0;
        for (Id id=1;id<=max_handle;++id) {
            if (fresh[id] && !proof.members[id]) return false;
            if (!proof.members[id]) continue;
            if (id>frontier || id>early_frontier || !valid(physical[id],frontier)) return false;
            const auto rank=proof.ranks[id];
            if (!rank || rank>proof.count || ranks[rank]) return false;
            ranks[rank]=true;
            ++counted;
            const auto edges=std::span(physical[id].edges).first(physical[id].used);
            for (Id h:edges)
                if (physical[h].live && !proof.members[h]) return false;
            if (fresh[id]) continue;
            const auto p=proof.parents[id];
            if (!p || p>frontier || p>early_frontier || !proof.members[p] || !proof.ranks[p] ||
                proof.ranks[p]>=rank || !valid(physical[p],frontier)) return false;
            const auto parent_edges=std::span(physical[p].edges).first(physical[p].used);
            if (std::ranges::find(parent_edges,id)==parent_edges.end()) return false;
        }
        return counted==proof.count;
    }

    // A test harness may latch the worker after it claims the immutable
    // packet. No live Heap or result is accessible through this callback.
    using WorkerLatch=void(*)(void*) noexcept;
    explicit RollingFinalMark(bool report=false,bool early=false,bool preflight=false,
                              WorkerLatch test_latch=nullptr,void* test_context=nullptr)
        : incarnation_(mint_incarnation()),report_(report),early_enabled_(early),
          preflight_enabled_(early && preflight),active_(incarnation_!=0),
          test_latch_(test_latch),test_context_(test_context),
          worker_(active_ ? std::thread([this]{run();}) : std::thread{}) {}
    RollingFinalMark(const RollingFinalMark&)=delete;
    ~RollingFinalMark() {
        close();
        if (report_ && preflight_enabled_)
            std::fprintf(stderr,"gc-rolling-preflight: checked=%llu prepared=%llu agreed=%llu declined=%llu\n",
                         number(preflight_checked_),number(preflight_prepared_),number(preflight_agreed_),
                         number(preflight_declined_));
        if (report_ && early_enabled_)
            std::fprintf(stderr,"gc-rolling-early: armed=%llu examined=%llu matched=%llu declined=%llu stale=%llu changed=%llu avoided=%llu\n",
                         number(armed_),number(examined_),number(matched_),number(declined_),number(stale_),
                         number(changed_),number(avoided_));
        if (report_)
            std::fprintf(stderr,"gc-rolling-final: cuts=%llu posted=%llu checked=%llu mismatch=%llu busy=%llu pressure=%llu poisoned=%llu root_changes=%llu mask_changes=%llu first=%llu last=%llu\n",
                         number(counts_.cuts),number(counts_.posted),number(counts_.checked),
                         number(counts_.mismatch),number(counts_.busy),number(counts_.pressure),number(counts_.poisoned),
                         number(counts_.root_changes),number(counts_.mask_changes),number(counts_.first),number(counts_.last));
    }
    bool active() const { return active_; }
    const Counts& counts() const { return counts_; }
    bool preflight_enabled() const { return preflight_enabled_; }
    std::uint64_t agreed_preflights() const { return preflight_agreed_; }
    std::uint64_t matched_premarks() const { return matched_; }
    std::uint64_t discarded_premarks() const { return stale_; }
    void poison() { if (active_) { active_=false; ++counts_.poisoned; } }
    bool matches_owner_row(std::uint64_t id,const Row& row) const {
        return active_ && id && id<=frontier_ && current_[id]==row;
    }
    void publish(std::uint64_t id,const Row& row) {
        if (!active_) return;
        if (frontier_==max_handle || id!=frontier_+1 || !valid(row,static_cast<Id>(id)) || !bump()) {
            poison(); return;
        }
        current_[++frontier_]=row;
        if (early_enabled_) row_revision_[frontier_]=revision_;
    }
    void rewrite(std::uint64_t id,const Row& row) {
        if (!active_) return;
        if (!id || id>frontier_ || !current_[id].live || !valid(row,frontier_) || !bump()) {
            poison(); return;
        }
        current_[id]=row;
        if (early_enabled_) row_revision_[id]=revision_;
    }
    void retire(std::uint64_t id) {
        if (!active_) return;
        if (!id || id>frontier_ || !current_[id].live || !bump()) { poison(); return; }
        current_[id]=Row{}; // Issued tombstone, distinct from a live empty leaf.
        if (early_enabled_) row_revision_[id]=revision_;
    }

    bool can_arm() const {
        return early_enabled_ && active_ && frontier_ && frontier_<=early_frontier &&
               counts_.cuts<UINT64_MAX && last_armed_!=counts_.cuts+1;
    }
    bool arm(std::span<const Id> roots) {
        if (!can_arm() || roots.size()>max_roots ||
            std::ranges::any_of(roots,[&](Id h){return !h || h>frontier_ || !current_[h].live;}))
            return false;
        std::unique_lock lock(mutex_,std::try_to_lock);
        if (!lock) return false;
        take_ready();
        if (slot_==Slot::Ready && pending_.early && pending_.stamp.cut<=counts_.cuts) discard_early();
        if (slot_!=Slot::Idle) return false;
        last_armed_=counts_.cuts+1;
        ++armed_;
        pending_.stamp={incarnation_,last_armed_,revision_,frontier_};
        pending_.early=true;
        pending_.root_count=roots.size();
        std::ranges::copy(roots,pending_.roots.begin());
        std::copy_n(current_.begin(),frontier_+1,pending_.rows.begin());
        submitted_=pending_.stamp;
        slot_=Slot::Queued;
        lock.unlock();
        wake_.notify_one();
        return true;
    }

    // Returns whether this cut consumed its ready receipt, even if
    // preflight refused it. The caller never runs a second typed census
    // for that same cut, and always performs the ordinary serial mark.
    template<class FreshRoots,class Census>
    bool before_serial(std::uint64_t physical_frontier,FreshRoots&& fresh_roots,Census&& census) {
        if (!preflight_enabled_ || !active_ || plan_ || counts_.cuts==UINT64_MAX) return false;
        std::unique_lock lock(mutex_,std::try_to_lock);
        if (!lock || slot_!=Slot::Ready || !pending_.early) return false;
        if (result_!=submitted_ || result_.incarnation!=incarnation_ || result_.cut!=counts_.cuts+1) {
            discard_early(); return false;
        }
        const Stamp candidate=result_;
        slot_=Slot::Idle;
        ++counts_.cuts;
        ++preflight_checked_;
        // Witness data cannot be changed by the sleeping worker until the
        // owner posts a different immutable packet under this same lock.
        const auto roots=fresh_roots();
        Mask marked{},rootset{};
        if (!roots || !capture_cut(physical_frontier,roots->ids(),census,marked,rootset,true)) {
            poison();
            ++preflight_declined_;
        } else if (prove_ranked_cut(witness_,frontier_,current_,rootset)) {
            plan_=Plan{candidate,revision_,frontier_,witness_.members};
            ++preflight_prepared_;
        } else ++preflight_declined_;
        return true;
    }

    // One immediate compare from the owner between ordinary mark/sweep.
    // A plan encloses IDs and a mask only; it cannot perform any heap write.
    template<class Canonical>
    bool compare_serial(std::uint64_t physical_frontier,Canonical&& canonical) {
        if (!plan_) return false;
        auto plan=std::exchange(plan_,std::nullopt);
        Mask actual{};
        if (!active_ || plan->source.incarnation!=incarnation_ || plan->source.cut!=counts_.cuts ||
            plan->revision!=revision_ || plan->frontier!=frontier_ || physical_frontier!=frontier_ ||
            !canonical(actual) || plan->members!=actual) {
            ++counts_.mismatch;
            return false;
        }
        ++preflight_agreed_;
        return true;
    }

    // Owner only, after actual serial marking and before any marks or
    // handles are cleared. Census is a fresh complete physical snapshot
    // visitor; a null row is unsupported, not a leaf. One busy slot skips
    // this cut without overwriting its immutable historic oracle.
    template<class Census>
    bool seal(bool eligible,std::uint64_t physical_frontier,std::span<const Id> roots,Census&& census) {
        if (counts_.cuts==UINT64_MAX) { poison(); return false; }
        ++counts_.cuts;
        std::unique_lock lock(mutex_,std::try_to_lock);
        if (!lock) { ++counts_.busy; return false; }
        take_ready();
        bool candidate=slot_==Slot::Ready && pending_.early;
        if (candidate && (!active_ || !eligible || result_!=submitted_ ||
                          result_.incarnation!=incarnation_ || result_.cut!=counts_.cuts)) {
            discard_early();
            candidate=false;
        }
        if (!active_) return false;
        if (!eligible) { ++counts_.pressure; return false; }
        if (slot_!=Slot::Idle && !candidate) { ++counts_.busy; return false; }
        Mask marked{},rootset{};
        if (!capture_cut(physical_frontier,roots,census,marked,rootset,false)) { poison(); return false; }
        if (candidate) {
            ++examined_;
            std::size_t changed=0,avoided=0;
            if (reconcile(witness_,pending_.stamp.frontier,pending_.stamp.revision,pending_.rows,
                          frontier_,current_,row_revision_,rootset,changed,avoided)) {
                if (witness_.members==marked) {
                    ++matched_;
                    changed_+=changed;
                    avoided_+=avoided;
                } else ++counts_.mismatch;
                slot_=Slot::Idle;
                return true; // Shadow result only; canonical sweep still runs.
            }
            ++declined_;
            slot_=Slot::Idle;
        }
        if (counts_.posted) {
            counts_.root_changes+=(rootset!=last_roots_);
            counts_.mask_changes+=(marked!=last_mask_);
        }
        last_roots_=rootset;
        last_mask_=marked;
        pending_.stamp={incarnation_,counts_.cuts,revision_,frontier_};
        pending_.early=false;
        pending_.root_count=roots.size();
        std::ranges::copy(roots,pending_.roots.begin());
        std::copy_n(current_.begin(),frontier_+1,pending_.rows.begin());
        pending_.oracle=marked;
        submitted_=pending_.stamp;
        if (!counts_.posted++) counts_.first=counts_.cuts;
        counts_.last=counts_.cuts;
        slot_=Slot::Queued;
        lock.unlock();
        wake_.notify_one();
        return true;
    }
    void observe() {
        std::unique_lock lock(mutex_,std::try_to_lock);
        if (lock) take_ready();
    }
    // Only at shutdown or in a native test. Never waits at a mark cut.
    void close() {
        if (!worker_.joinable()) return;
        {
            std::scoped_lock lock(mutex_);
            closing_=true;
        }
        wake_.notify_one();
        worker_.join();
        take_ready();
        if (slot_==Slot::Ready && pending_.early) discard_early();
        active_=false;
    }
private:
    struct Stamp {
        std::uint64_t incarnation=0,cut=0,revision=0;
        Id frontier=0;
        bool operator==(const Stamp&) const=default;
    };
    struct Plan {
        Stamp source;
        std::uint64_t revision;
        Id frontier;
        Mask members;
    };
    template<class Census>
    bool capture_cut(std::uint64_t physical_frontier,std::span<const Id> roots,Census&& census,
                     Mask& marked,Mask& rootset,bool require_empty) const {
        if (physical_frontier!=frontier_ || roots.size()>max_roots ||
            std::ranges::any_of(roots,[&](Id root){return !root || root>frontier_;})) {
            return false;
        }

        Mask seen{};
        Id previous=0;
        const auto receive=[&](std::uint64_t id,const Row& row,bool is_marked) {
            if ((require_empty && is_marked) || id<=previous || id>frontier_ || !valid(row,frontier_) || row!=current_[id]) return false;
            previous=static_cast<Id>(id);
            seen[id]=1;
            marked[id]=is_marked;
            return true;
        };
        if (!census(receive)) return false;
        for (Id id=1;id<=frontier_;++id)
            if (seen[id]!=current_[id].live) return false;
        for (const auto root:roots) rootset[root]=1;
        return true;
    }
    struct Packet {
        Stamp stamp;
        std::array<Row,max_handle+1> rows{};
        std::array<Id,max_roots> roots{};
        std::size_t root_count=0;
        Mask oracle{};
        bool early=false;
    };
    enum class Slot { Idle,Queued,Running,Ready };
    static std::uint64_t mint_incarnation() {
        static std::atomic<std::uint64_t> next{1};
        auto id=next.load(std::memory_order_relaxed);
        while (id!=UINT64_MAX)
            if (next.compare_exchange_weak(id,id+1,std::memory_order_relaxed)) return id;
        return 0;
    }
    static unsigned long long number(std::uint64_t n) { return static_cast<unsigned long long>(n); }
    static bool valid(const Row& row,Id frontier) {
        if (!row.live || row.used>max_edges) return false;
        return std::ranges::all_of(std::span(row.edges).first(row.used),[&](Id id){return id && id<=frontier;});
    }
    bool bump() {
        if (revision_==UINT64_MAX) return false;
        ++revision_;
        return true;
    }
    static bool assess(const Packet& job) {
        std::array<Id,max_handle> todo{};
        Mask visited{},found{};
        std::size_t size=0,cursor=0;
        const auto offer=[&](Id id) {
            if (!id || id>job.stamp.frontier) return false;
            if (!visited[id]) { visited[id]=1; todo[size++]=id; }
            return true;
        };
        for (Id id:std::span(job.roots).first(job.root_count))
            if (!offer(id)) return false;
        while (cursor<size) {
            const Id id=todo[cursor++];
            const auto& row=job.rows[id];
            if (!row.live) continue; // Known, issued tombstone.
            if (!valid(row,job.stamp.frontier)) return false;
            found[id]=1;
            for (Id child:std::span(row.edges).first(row.used))
                if (!offer(child)) return false;
        }
        return found==job.oracle;
    }
    void discard_early() { ++stale_; slot_=Slot::Idle; }
    void take_ready() {
        if (slot_!=Slot::Ready || pending_.early) return;
        if (result_!=submitted_ || result_.incarnation!=incarnation_ || !equal_)
            ++counts_.mismatch;
        ++counts_.checked;
        slot_=Slot::Idle;
    }
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock,[&]{return closing_ || slot_==Slot::Queued;});
            if (slot_!=Slot::Queued) return;
            slot_=Slot::Running;
            lock.unlock();
            if (test_latch_) test_latch_(test_context_);
            bool equal=false;
            if (pending_.early)
                witness_=build_premark(pending_.rows,pending_.stamp.frontier,
                                       std::span(pending_.roots).first(pending_.root_count));
            else equal=assess(pending_);
            lock.lock();
            equal_=equal;
            result_=pending_.stamp;
            slot_=Slot::Ready;
        }
    }

    const std::uint64_t incarnation_;
    const bool report_,early_enabled_,preflight_enabled_;
    std::optional<Plan> plan_;
    std::uint64_t preflight_checked_=0,preflight_prepared_=0,preflight_agreed_=0,preflight_declined_=0;
    bool active_;
    std::uint64_t last_armed_=0,armed_=0,examined_=0,matched_=0,declined_=0,stale_=0,changed_=0,avoided_=0;
    std::array<std::uint64_t,max_handle+1> row_revision_{};
    Premark witness_;
    Id frontier_=0;
    std::uint64_t revision_=0;
    Counts counts_;
    std::array<Row,max_handle+1> current_{};
    Mask last_roots_{},last_mask_{};
    std::mutex mutex_;
    std::condition_variable wake_;
    Slot slot_=Slot::Idle;
    bool closing_=false,equal_=false;
    Stamp submitted_,result_;
    Packet pending_;
    const WorkerLatch test_latch_;
    void* const test_context_;
    std::thread worker_;
};
} // namespace neura::nvm::detail
