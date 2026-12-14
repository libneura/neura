#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace neura::nvr { struct Image; }

namespace neura::nvm {

struct ResidentFifoSite {
    std::uint64_t task, tick, step;
    std::uint32_t function, block;
    bool operator==(const ResidentFifoSite&) const = default;
};

struct ResidentFifoAbortedWave {
    std::uint64_t selector_tick = 0;
    struct Pending {
        std::uint64_t task = 0, expected_tick = 0;
        std::uint32_t function = 0, block = 0;
    };
    std::array<Pending, 2> unselected{};
    std::optional<ResidentFifoSite> accepted_poll;
    unsigned restored = 0;
    bool overlapped = false;
};

// Internal logical transcript authority only; pointers never enter a
// worker packet. The authority outlives its Execution; calls are serialized
// by the real VM authority.
class ResidentFifoAuthority {
public:
    enum class NativeProof : std::uint8_t { third_poll, middle_trap };

    virtual ~ResidentFifoAuthority() = default;
    virtual bool recording() const noexcept = 0;
    virtual bool failed() const noexcept = 0;
    virtual void attach(const nvr::Image&, std::span<const std::string>) = 0;
    virtual void start(std::uint64_t coordinator_incarnation) = 0;
    virtual void select(const ResidentFifoSite&, std::uint64_t scope, std::uint64_t ready) = 0;
    virtual void begin(const ResidentFifoSite&) = 0;
    virtual void native_proof(const ResidentFifoSite&, NativeProof) noexcept = 0;
    // Chosen, independently evaluated graph exit, not asserted successful
    // shared effects. UINT64_MAX denotes a checked arithmetic node fault.
    virtual void commit(std::uint64_t selection, std::span<const std::int64_t> wires,
                        std::uint64_t failed_node = 0) = 0;
    virtual void terminal(const ResidentFifoSite&, bool trapped, std::uint64_t code,
                          std::uint64_t result, const std::string& detail) = 0;
    virtual void finished() = 0;
    virtual void restored_unspent(const ResidentFifoAbortedWave&) noexcept = 0;
    virtual void abandon() noexcept = 0;
};

} // namespace neura::nvm
