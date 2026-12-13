#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace neura::nvm {

// Scratch storage for one WriteElement, *not* a managed allocation. Only
// canonical scalar slot words from one verified private fixed array may enter
// this packet. Ownership of the packet moves from authority to worker and
// back via the queue; it contains no Heap, Ref, handle, or frame address.
//
// The full preimage remains immutable. Publishing the worker-written image
// requires the authority to authorize the original typed operation and
// compare every live word, not just the selected cell.
class PrivateArrayTransaction {
public:
    static constexpr std::size_t max_cells = 16;

    explicit PrivateArrayTransaction(std::span<const std::uint64_t> words) noexcept {
        if (words.empty() || words.size() > max_cells) return;
        size_ = words.size();
        std::ranges::copy(words, before_.begin());
        after_ = before_;
    }

    PrivateArrayTransaction(const PrivateArrayTransaction&) = delete;
    PrivateArrayTransaction& operator=(const PrivateArrayTransaction&) = delete;
    PrivateArrayTransaction(PrivateArrayTransaction&&) = delete;
    PrivateArrayTransaction& operator=(PrivateArrayTransaction&&) = delete;

    void write(std::size_t index, std::uint64_t value) noexcept {
        if (state_ != State::Prepared || index >= size_) {
            state_ = State::Consumed;
            return;
        }
        index_ = index;
        after_[index] = value;
        state_ = State::Written;
    }

    // The image verifier/owner and collection checks must already have
    // succeeded. consume neither mutates live state nor synthesizes a trap.
    // Even a failed comparison consumes the packet; retry uses reference
    // execution or a fresh reservation for a new observation.
    std::optional<std::uint64_t> consume(std::span<const std::uint64_t> live,
                                         std::size_t index, std::uint64_t expected) noexcept {
        const bool written = state_ == State::Written;
        state_ = State::Consumed;
        if (!written || live.size() != size_ || index != index_ ||
            !std::ranges::equal(live, std::span(before_).first(size_))) return std::nullopt;
        for (std::size_t i = 0; i < size_; ++i)
            if (after_[i] != (i == index ? expected : before_[i])) return std::nullopt;
        return after_[index];
    }

    // Evidence-only fault injection, never selected on the default path.
    bool verify_corrupt_unwritten_word() noexcept {
        if (state_ != State::Written || size_ < 2) return false;
        after_[index_ == 0 ? 1 : 0] ^= 1U;
        return true;
    }

private:
    enum class State { Prepared, Written, Consumed };
    State state_ = State::Prepared;
    std::size_t index_ = 0;
    std::size_t size_ = 0;
    std::array<std::uint64_t, max_cells> before_{};
    std::array<std::uint64_t, max_cells> after_{};
};

} // namespace neura::nvm
