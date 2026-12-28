#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace neura::nvm {

// The handles whose entries a storage region released (NVR 1.7), as ascending
// ranges [first, last] of which no two touch. Most are released soon after they
// were made, so nearly every one goes to the end, or near it. The others wait
// in a list of their own, which is put in its place before anything reads the
// ranges, or once it is half as long as they are. A run releases a handle at
// most once, but adding one again changes nothing.
class ReleasedHandles {
public:
    using Range = std::pair<std::uint64_t, std::uint64_t>;

    void add(std::uint64_t handle) {
        if (ranges_.empty() || handle > ranges_.back().second + 1) {
            ranges_.emplace_back(handle, handle);
            return;
        }
        if (handle == ranges_.back().second + 1) {
            ranges_.back().second = handle;
            return;
        }
        // The first range that ends above the handle, if it is close.
        const auto near = ranges_.end() - static_cast<std::ptrdiff_t>(std::min(ranges_.size(), close));
        auto next = ranges_.end();
        while (next != near && std::prev(next)->second > handle) --next;
        if (next == near && near != ranges_.begin()) {
            late_.emplace_back(handle, handle);
            if (late_.size() >= 64 && late_.size() >= ranges_.size() / 2) settle();
            return;
        }
        // `next` is the end if the last range ends with the handle.
        if (next == ranges_.end() || next->first <= handle) return;
        if (next != ranges_.begin() && std::prev(next)->second == handle) return;
        const bool joins_next = next->first == handle + 1;
        if (next != ranges_.begin() && std::prev(next)->second + 1 == handle) {
            std::prev(next)->second = joins_next ? next->second : handle;
            if (joins_next) ranges_.erase(next);
        } else if (joins_next) {
            next->first = handle;
        } else {
            ranges_.emplace(next, handle, handle);
        }
    }

    // Whether `count` handles can be added without memory for them.
    bool has_room(std::size_t count) const noexcept {
        return ranges_.capacity() - ranges_.size() >= count && late_.capacity() - late_.size() >= count &&
               late_.size() + count < 64;
    }

    // Makes room for the next handles, as add() needs it.
    void make_room() {
        if (late_.size() >= 32) settle();
        if (late_.capacity() < 64) late_.reserve(64);
        if (ranges_.capacity() - ranges_.size() < 64) ranges_.reserve(std::max<std::size_t>(256, ranges_.capacity() * 2));
    }

    bool contains(std::uint64_t handle) const {
        const auto& all = ranges();
        const auto at = std::ranges::upper_bound(all, handle, {}, &Range::first);
        return at != all.begin() && handle <= std::prev(at)->second;
    }

    const std::vector<Range>& ranges() const {
        if (!late_.empty()) settle();
        return ranges_;
    }

    // Takes ranges in the order ranges() gives them.
    void restore(std::uint64_t first, std::uint64_t last) { ranges_.emplace_back(first, last); }

    void clear() noexcept {
        ranges_.clear();
        late_.clear();
    }

    bool operator==(const ReleasedHandles& other) const { return ranges() == other.ranges(); }

private:
    static constexpr std::size_t close = 8;

    void settle() const {
        std::ranges::sort(late_);
        std::vector<Range> all;
        all.reserve(ranges_.size() + late_.size());
        std::ranges::merge(ranges_, late_, std::back_inserter(all));
        std::size_t kept = 0;
        for (std::size_t i = 1; i < all.size(); ++i) {
            // The late ones may be in the ranges already.
            if (all[i].first <= all[kept].second + 1) all[kept].second = std::max(all[kept].second, all[i].second);
            else all[++kept] = all[i];
        }
        all.resize(kept + 1);
        ranges_ = std::move(all);
        late_.clear();
    }

    mutable std::vector<Range> ranges_;
    mutable std::vector<Range> late_;
};

} // namespace neura::nvm
