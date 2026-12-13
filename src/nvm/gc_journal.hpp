#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>

namespace neura::nvm::detail {

// Single-mutator snapshot-at-the-beginning (SATB) deletion log. Only pass
// initialized, typed reference slots, before the overwrite. No VM addresses
// cross this boundary. The log is diagnostic: serial tracing and sweeping
// remain authoritative, even for a complete log.
class GcJournal {
public:
    static constexpr std::size_t default_capacity = 1024;
    static constexpr std::size_t max_capacity = 4096;

    struct Counts {
        std::uint64_t epochs = 0;
        std::uint64_t writes = 0;    // Active record attempts, including nil and the overflow.
        std::uint64_t recorded = 0;  // Includes records subsequently discarded on rejection.
        std::uint64_t overflows = 0;
        std::uint64_t rejected = 0;
        std::uint64_t completed = 0;
    };

    // Allocate at most once. Zero capacity (or failure to allocate) leaves
    // the probe disabled, with no recording or epoch accounting.
    explicit GcJournal(std::size_t capacity = default_capacity) noexcept
        : handles_(capacity ? new (std::nothrow) std::uint64_t[std::min(capacity, max_capacity)] : nullptr),
          capacity_(handles_ ? std::min(capacity, max_capacity) : 0) {}

    GcJournal(const GcJournal&) = delete;
    GcJournal& operator=(const GcJournal&) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] const Counts& counts() const noexcept { return counts_; }
    [[nodiscard]] bool active() const noexcept { return state_ == State::Recording; }
    [[nodiscard]] bool complete() const noexcept { return active() || state_ == State::Finished; }

    void begin_epoch() noexcept {
        if (!capacity_) return;
        reject(); // Abandoning an unfenced epoch is not a successful finish.
        size_ = 0;
        state_ = State::Recording;
        ++counts_.epochs;
    }

    bool record(std::uint64_t old_handle) noexcept {
        if (!active()) return false;
        ++counts_.writes;
        if (!old_handle) return true;
        if (size_ == capacity_) {
            ++counts_.overflows;
            reject();
            return false;
        }
        handles_[size_++] = old_handle;
        ++counts_.recorded;
        return true;
    }

    // Unsupported writes and overflow both invalidate the whole epoch.
    // Never expose a partial prefix as a usable set of additional roots.
    void reject() noexcept {
        if (!active()) return;
        size_ = 0;
        state_ = State::Inactive;
        ++counts_.rejected;
    }

    bool finish_epoch() noexcept {
        if (active()) {
            state_ = State::Finished;
            ++counts_.completed;
        }
        return complete();
    }

    // Mutator-local view, invalidated by the next mutation or epoch change.
    // Copy handles into owned storage before any background handoff.
    [[nodiscard]] std::span<const std::uint64_t> entries() const noexcept {
        return {handles_.get(), size_};
    }

private:
    enum class State { Inactive, Recording, Finished };

    std::unique_ptr<std::uint64_t[]> handles_;
    std::size_t capacity_;
    std::size_t size_ = 0;
    State state_ = State::Inactive;
    Counts counts_;
};

} // namespace neura::nvm::detail
