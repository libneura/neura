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
#include <span>
#include <thread>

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
    explicit RollingFinalMark(bool report=false)
        : incarnation_(mint_incarnation()),report_(report),active_(incarnation_!=0),
          worker_(active_ ? std::thread([this]{run();}) : std::thread{}) {}
    RollingFinalMark(const RollingFinalMark&)=delete;
    ~RollingFinalMark() {
        close();
        if (report_)
            std::fprintf(stderr,"gc-rolling-final: cuts=%llu posted=%llu checked=%llu mismatch=%llu busy=%llu pressure=%llu poisoned=%llu root_changes=%llu mask_changes=%llu first=%llu last=%llu\n",
                         number(counts_.cuts),number(counts_.posted),number(counts_.checked),
                         number(counts_.mismatch),number(counts_.busy),number(counts_.pressure),number(counts_.poisoned),
                         number(counts_.root_changes),number(counts_.mask_changes),number(counts_.first),number(counts_.last));
    }
    bool active() const { return active_; }
    const Counts& counts() const { return counts_; }
    void poison() { if (active_) { active_=false; ++counts_.poisoned; } }
    void publish(std::uint64_t id,const Row& row) {
        if (!active_) return;
        if (frontier_==max_handle || id!=frontier_+1 || !valid(row,static_cast<Id>(id)) || !bump()) {
            poison(); return;
        }
        current_[++frontier_]=row;
    }
    void rewrite(std::uint64_t id,const Row& row) {
        if (!active_) return;
        if (!id || id>frontier_ || !current_[id].live || !valid(row,frontier_) || !bump()) {
            poison(); return;
        }
        current_[id]=row;
    }
    void retire(std::uint64_t id) {
        if (!active_) return;
        if (!id || id>frontier_ || !current_[id].live || !bump()) { poison(); return; }
        current_[id]=Row{}; // Issued tombstone, distinct from a live empty leaf.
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
        if (!active_) return false;
        if (!eligible) { ++counts_.pressure; return false; }
        if (slot_!=Slot::Idle) { ++counts_.busy; return false; }
        if (physical_frontier!=frontier_ || roots.size()>max_roots ||
            std::ranges::any_of(roots,[&](Id root){return !root || root>frontier_;})) {
            poison(); return false;
        }

        Mask marked{},seen{},rootset{};
        Id previous=0;
        const auto receive=[&](std::uint64_t id,const Row& row,bool is_marked) {
            if (id<=previous || id>frontier_ || !valid(row,frontier_) || row!=current_[id]) return false;
            previous=static_cast<Id>(id);
            seen[id]=1;
            marked[id]=is_marked;
            return true;
        };
        if (!census(receive)) { poison(); return false; }
        for (Id id=1;id<=frontier_;++id)
            if (seen[id]!=current_[id].live) { poison(); return false; }
        for (const auto root:roots) rootset[root]=1;
        if (counts_.posted) {
            counts_.root_changes+=(rootset!=last_roots_);
            counts_.mask_changes+=(marked!=last_mask_);
        }
        last_roots_=rootset;
        last_mask_=marked;
        pending_.stamp={incarnation_,counts_.cuts,revision_,frontier_};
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
        active_=false;
    }
private:
    struct Stamp {
        std::uint64_t incarnation=0,cut=0,revision=0;
        Id frontier=0;
        bool operator==(const Stamp&) const=default;
    };
    struct Packet {
        Stamp stamp;
        std::array<Row,max_handle+1> rows{};
        std::array<Id,max_roots> roots{};
        std::size_t root_count=0;
        Mask oracle{};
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
    void take_ready() {
        if (slot_!=Slot::Ready) return;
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
            const bool equal=assess(pending_);
            lock.lock();
            equal_=equal;
            result_=pending_.stamp;
            slot_=Slot::Ready;
        }
    }

    const std::uint64_t incarnation_;
    const bool report_;
    bool active_;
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
    std::thread worker_;
};
} // namespace neura::nvm::detail
