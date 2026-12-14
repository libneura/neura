#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>

namespace neura::nvm {

// Released region handles as maximal, inclusive intervals. Eager merging
// keeps storage proportional to the number of intervals even when an inner
// region releases a newer handle before its enclosing region releases an older one.
class ReleasedHandles {
public:
    void note(std::uint64_t handle) {
        if (intervals_.empty()) {
            intervals_.emplace_hint(intervals_.end(), handle, handle);
            return;
        }
        auto last = std::prev(intervals_.end());
        if (handle >= last->first) {
            if (handle <= last->second) return;
            if (handle - last->second == 1) {
                last->second = handle;
            } else {
                intervals_.emplace_hint(intervals_.end(), handle, handle);
            }
            return;
        }

        // handle is below the last interval's start, so a successor exists.
        const auto next = intervals_.upper_bound(handle);
        if (next != intervals_.begin()) {
            const auto before = std::prev(next);
            if (handle <= before->second) return;
            if (handle - before->second == 1) {
                before->second = handle;
                if (next->first - handle == 1) {
                    before->second = next->second;
                    intervals_.erase(next);
                }
                return;
            }
        }
        if (next->first - handle == 1) {
            const auto hint = std::next(next);
            auto interval = intervals_.extract(next);
            interval.key() = handle;
            intervals_.insert(hint, std::move(interval));
        } else {
            intervals_.emplace_hint(next, handle, handle);
        }
    }

    bool contains(std::uint64_t handle) const {
        const auto next = intervals_.upper_bound(handle);
        return next != intervals_.begin() && handle <= std::prev(next)->second;
    }

    std::size_t size() const { return intervals_.size(); }

    bool operator==(const ReleasedHandles&) const = default;

private:
    std::map<std::uint64_t, std::uint64_t> intervals_;
};

} // namespace neura::nvm
