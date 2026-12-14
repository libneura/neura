#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace neura::nvm {

// Checked scalar ledger for the single VM owner. The caller supplies the
// canonical lifetime charge. A committed consume must be paired with the
// same increment of that counter; a renewal never rewrites the counter.
class ScopedRequestEscrow {
public:
    static constexpr std::size_t capacity = 8;
    enum class Mint { Granted, Capacity, Invalid };
    struct Snapshot {
        std::uint64_t charged, hard, window, root, reserved;
        std::size_t live;
    };

    explicit ScopedRequestEscrow(std::uint64_t hard) : hard_(hard) {}

    bool renew(std::uint64_t charged, std::uint64_t credit, std::uint64_t root) {
        if (live_ || charged > hard_ || !root || credit < root || credit > hard_ - charged) return false;
        window_ = charged + credit;
        root_ = root;
        return true;
    }

    Snapshot snapshot(std::uint64_t charged) const { return {charged, hard_, window_, root_, reserved_, live_}; }

    Mint reserve(std::uint64_t charged, std::uint64_t scope, std::uint64_t quota) {
        if (!scope || !quota || !valid(charged)) return Mint::Invalid;
        Entry* free = nullptr;
        for (auto& entry : entries_) {
            if (entry.scope == scope) return Mint::Invalid;
            if (!entry.scope && !free) free = &entry;
        }
        if (!free || quota > window_ - charged - root_ - reserved_) return Mint::Capacity;
        *free = {scope, quota};
        reserved_ += quota;
        ++live_;
        return Mint::Granted;
    }

    bool can_consume(std::uint64_t charged, std::uint64_t scope, std::uint64_t cost) const {
        if (!valid(charged)) return false;
        if (!scope) return cost <= root_;
        for (const auto& entry : entries_)
            if (entry.scope == scope) return cost <= entry.left;
        return false;
    }

    bool consume(std::uint64_t charged, std::uint64_t scope, std::uint64_t cost) {
        if (!can_consume(charged, scope, cost)) return false;
        if (!scope) {
            root_ -= cost;
            return true;
        }
        for (auto& entry : entries_) if (entry.scope == scope) {
            entry.left -= cost;
            reserved_ -= cost;
            return true;
        }
        return false;
    }

    bool release(std::uint64_t scope) {
        if (!scope) return false;
        for (auto& entry : entries_) if (entry.scope == scope) {
            reserved_ -= entry.left;
            entry = {};
            --live_;
            return true;
        }
        return false;
    }

private:
    bool valid(std::uint64_t charged) const {
        return window_ && window_ <= hard_ && charged <= window_ &&
               root_ <= window_ - charged && reserved_ <= window_ - charged - root_;
    }
    struct Entry { std::uint64_t scope = 0, left = 0; };
    const std::uint64_t hard_;
    std::uint64_t window_ = 0, root_ = 0, reserved_ = 0;
    std::size_t live_ = 0;
    std::array<Entry, capacity> entries_{};
};

} // namespace neura::nvm
