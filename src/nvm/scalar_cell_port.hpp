#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace neura::nvm {

// One numeric write in a local block's simultaneous assignment batch.
// A port must check capacity and ownership before changing any cell.
struct ScalarCellWrite {
    std::uint32_t slot;
    std::uint64_t bits;
};

// Shared bounded row validation and undo for exclusive typed storage.
// The authority must wait for physical worker return before rollback.
template<std::size_t Capacity>
class ScalarCellUndo {
public:
    struct Word { std::uint64_t bits; std::uint8_t initialized; };
    explicit ScalarCellUndo(std::size_t limit = 0) noexcept : limit_(limit) {}
    bool failed() const noexcept { return failed_; }
    static bool fits(unsigned width, std::uint64_t bits) noexcept {
        return width && width <= 64 && (width == 64 || bits < (std::uint64_t{1} << width));
    }

    template<typename Width, typename Load, typename Store>
    bool apply(std::span<const ScalarCellWrite> writes, Width width, Load load, Store store) noexcept {
        if (failed_) return false;
        if (writes.size() > Capacity) return fail();
        std::array<bool, Capacity> touched{};
        std::size_t added = 0;
        for (auto write : writes) {
            if (write.slot >= Capacity || !fits(width(write.slot), write.bits)) return fail();
            if (!original_[write.slot] && !std::exchange(touched[write.slot], true)) ++added;
        }
        if (limit_ > Capacity || added > limit_ - dirty_) return fail();
        for (auto write : writes) {
            if (!original_[write.slot]) {
                original_[write.slot] = load(write.slot);
                ++dirty_;
            }
            store(write.slot, Word{write.bits, 1});
        }
        return true;
    }

    template<typename Store>
    void rollback(Store store) const noexcept {
        for (std::size_t i = 0; i < Capacity; ++i)
            if (original_[i]) store(i, *original_[i]);
    }
private:
    bool fail() noexcept { failed_ = true; return false; }
    std::array<std::optional<Word>, Capacity> original_{};
    std::size_t limit_, dirty_ = 0;
    bool failed_ = false;
};

} // namespace neura::nvm
