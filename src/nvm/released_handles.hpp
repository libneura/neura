#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <map>
#include <type_traits>
#include <utility>
#include <variant>

namespace neura::nvm {

// Released region handles as maximal, inclusive intervals. Eager merging
// keeps storage proportional to the number of intervals even when an inner
// region releases a newer handle before its enclosing region releases an older one.
class ReleasedHandles {
    using Packed = std::deque<std::pair<std::uint64_t, std::uint64_t>>;
    using Tree = std::map<std::uint64_t, std::uint64_t>;

    template <typename Intervals>
    static auto upper_bound(Intervals& intervals, std::uint64_t handle) {
        if constexpr (std::is_same_v<std::remove_const_t<Intervals>, Tree>) {
            return intervals.upper_bound(handle);
        } else {
            return std::upper_bound(intervals.begin(), intervals.end(), handle,
                                    [](auto key, const auto& interval) { return key < interval.first; });
        }
    }

    template <typename Intervals>
    bool can_shift(const Intervals& intervals, typename Intervals::const_iterator position) {
        if constexpr (std::is_same_v<Intervals, Packed>) {
            const auto distance = static_cast<std::size_t>(
                std::min(position - intervals.begin(), intervals.end() - position));
            if (distance <= 64) return true;
            // Allow a few isolated middle edits while bounding the total work
            // spent on distant moves by the peak number of packed intervals.
            const auto budget = 8 * intervals.size();
            if (shifts_ > budget || distance > budget - shifts_) return false;
            shifts_ += distance;
        }
        return true;
    }

    template <typename Intervals>
    static void insert(Intervals& intervals, typename Intervals::const_iterator position, std::uint64_t handle) {
        if constexpr (std::is_same_v<Intervals, Packed>) {
            intervals.emplace(position, handle, handle);
        } else {
            intervals.emplace_hint(position, handle, handle);
        }
    }

    template <typename Intervals>
    bool note_in(Intervals& intervals, std::uint64_t handle) {
        if (intervals.empty()) {
            insert(intervals, intervals.end(), handle);
            return true;
        }
        auto last = std::prev(intervals.end());
        if (handle >= last->first) {
            if (handle <= last->second) return true;
            if (handle - last->second == 1) {
                last->second = handle;
            } else {
                insert(intervals, intervals.end(), handle);
            }
            return true;
        }

        // handle is below the last interval's start, so a successor exists.
        const auto next = upper_bound(intervals, handle);
        const bool touches_next = next->first - handle == 1;
        if (next != intervals.begin()) {
            const auto before = std::prev(next);
            if (handle <= before->second) return true;
            if (handle - before->second == 1) {
                if (touches_next) {
                    if (!can_shift(intervals, next)) return false;
                    before->second = next->second;
                    intervals.erase(next);
                } else {
                    before->second = handle;
                }
                return true;
            }
        }
        if (touches_next) {
            if constexpr (std::is_same_v<Intervals, Packed>) {
                next->first = handle;
            } else {
                const auto hint = std::next(next);
                auto interval = intervals.extract(next);
                interval.key() = handle;
                intervals.insert(hint, std::move(interval));
            }
        } else {
            if (!can_shift(intervals, next)) return false;
            insert(intervals, next, handle);
        }
        return true;
    }

    // The first release switches from an empty tree to packed intervals.
    std::variant<Tree, Packed> intervals_;
    std::size_t shifts_ = 0;

public:
    void note(std::uint64_t handle) {
        if (auto* tree = std::get_if<Tree>(&intervals_); tree && !tree->empty()) {
            note_in(*tree, handle);
            return;
        }
        auto* packed = std::get_if<Packed>(&intervals_);
        if (!packed) packed = &intervals_.emplace<Packed>();
        if (note_in(*packed, handle)) return;

        // Convert once when distant edits exhaust their movement budget.
        // Subsequent distant releases cost O(log n).
        Tree tree;
        for (const auto& [first, last] : *packed) tree.emplace_hint(tree.end(), first, last);
        note_in(tree, handle);
        intervals_ = std::move(tree);
    }

    // Hydration checks that incoming ranges are ordered and disjoint.
    // Import them without expanding large ranges into individual handles.
    void append_sorted(std::uint64_t first, std::uint64_t last) {
        auto* packed = std::get_if<Packed>(&intervals_);
        if (!packed) packed = &intervals_.emplace<Packed>();
        if (!packed->empty() && first - packed->back().second == 1) {
            packed->back().second = last;
        } else {
            packed->emplace_back(first, last);
        }
    }

    template <typename Visitor>
    void for_each(Visitor&& visit) const {
        std::visit([&](const auto& intervals) {
            for (const auto& [first, last] : intervals) visit(first, last);
        }, intervals_);
    }

    bool contains(std::uint64_t handle) const {
        return std::visit([&](const auto& intervals) {
            const auto next = upper_bound(intervals, handle);
            return next != intervals.begin() && handle <= std::prev(next)->second;
        }, intervals_);
    }

    std::size_t size() const {
        return std::visit([](const auto& intervals) { return intervals.size(); }, intervals_);
    }

    bool operator==(const ReleasedHandles& other) const {
        return std::visit([](const auto& left, const auto& right) {
            return std::equal(left.begin(), left.end(), right.begin(), right.end(), [](const auto& a, const auto& b) {
                return a.first == b.first && a.second == b.second;
            });
        }, intervals_, other.intervals_);
    }
};

} // namespace neura::nvm
