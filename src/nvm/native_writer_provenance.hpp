#pragma once

#include "nvr/image.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace neura::nvm {

// Internal proof only: the full canonical output lane vector of a selected
// binary graph (not merely the assignment/store lane, and not a hash). Other
// outputs or larger graphs are outside this audited subset, never truncated.
struct WriterRowWires {
    static constexpr unsigned maximum = 256;
    std::array<std::uint64_t, maximum / 64> words{};
    unsigned count = 0;
    bool append(std::int64_t value) noexcept {
        if (count == maximum || (value != 0 && value != 1)) return false;
        if (value) words[count / 64] |= UINT64_C(1) << (count % 64);
        ++count;
        return true;
    }
    std::optional<std::uint64_t> extract(unsigned at, unsigned width) const noexcept {
        if (width > 64 || at > count || width > count - at) return {};
        std::uint64_t value = 0;
        for (unsigned bit = 0; bit < width; ++bit)
            value |= ((words[(at + bit) / 64] >> ((at + bit) % 64)) & 1U) << bit;
        return value;
    }
    bool operator==(const WriterRowWires&) const = default;
};

struct WriterCanonicalRow {
    std::uint64_t task, scope, tick, step;
    std::uint32_t function, pc, graph, selected, resume;
    nvr::ExitKind kind;
    bool poll;
    WriterRowWires wires;
    struct Effect {
        enum class Kind { Read, Write };
        Kind kind;
        std::uint64_t logical_handle;
        std::uint32_t layout, field, type;
        std::uint64_t old_word, new_word;
        bool initialized = true;
        bool operator==(const Effect&) const = default;
    };
    std::optional<Effect> effect;
    bool operator==(const WriterCanonicalRow&) const = default;
};

// One-thread diagnostics; never a scheduler chooser, general replay policy,
// provider, or way to supply graph lanes to the VM. The pregrant observer
// sees a constant-size read-only logical cut with all native workers still
// revocable. It must not reenter the VM, mutate an external target, or throw.
// No Heap/FrameStack pointer or token crosses this interface.
struct WriterProvenanceProbe {
    enum class Mode { SerialOracle, NativePregrant };
    explicit WriterProvenanceProbe(Mode mode) : mode(mode) {}
    virtual ~WriterProvenanceProbe() = default;
    const Mode mode;
    virtual void oracle_row(const WriterCanonicalRow&) {}
    virtual void oracle_effect(std::uint64_t, WriterCanonicalRow::Effect) {}
    virtual bool whole_timeline() const noexcept { return false; }
    virtual void begin(const nvr::Image&) {}
    virtual void choose(std::uint64_t task, std::uint64_t scope, std::uint64_t tick, std::uint64_t step,
                        std::uint32_t function, std::uint32_t pc, std::size_t ready) {
        (void)task; (void)scope; (void)tick; (void)step; (void)function; (void)pc; (void)ready;
    }
    virtual void operands(std::uint64_t, std::span<const std::uint64_t>) {}
    virtual void global_before(std::uint64_t, std::uint32_t, std::uint32_t, bool, std::uint64_t, std::uint64_t) {}
    virtual void finish(bool, std::uint32_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) {}
    virtual void invalidate() {}
    virtual void abandon() noexcept {}
    virtual bool failed() const noexcept { return false; }
    virtual bool pregrant(std::span<const WriterCanonicalRow>) noexcept { return false; }
    virtual bool pregrant(std::span<const WriterCanonicalRow> rows, std::size_t ready) noexcept {
        (void)ready;
        return pregrant(rows);
    }
    // Invoked only after successful sealing of every exact live loan and
    // before any legal native write. A real bounded component may commit
    // its staged journal rows here, but this observer is not an execution
    // recorder and cannot seal an archive of the entire VM.
    virtual bool publish_sealed() noexcept { return true; }
    virtual void settled(bool) noexcept {}
};

} // namespace neura::nvm
