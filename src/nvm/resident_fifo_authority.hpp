#pragma once

#include "nvr/image.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string>

namespace neura::nvm {

// Closed replay profile for ordinary numeric caller/child control and
// the compiler's own managed closure allocation and bootstrap.
inline bool admissible_numeric_exit(const nvr::Exit& exit) noexcept {
    using Kind = nvr::ExitKind;
    using Op = nvr::SchedulerOp;
    using State = nvr::StateOp;
    switch (exit.kind) {
    case Kind::Continue: case Kind::Call: case Kind::Return: case Kind::Trap:
        return true;
    case Kind::Scheduler:
        switch (exit.scheduler) {
        case Op::ScopeEnter: return exit.arguments.empty();
        case Op::ScopeExit: case Op::Spawn: case Op::Join: return true;
        default: return false;
        }
    case Kind::State:
        switch (exit.operation) {
        case State::AllocateObject: case State::ReadTag: case State::ReadField:
        case State::WriteField: case State::ReadLength: case State::WriteGlobal: return true;
        default: return false;
        }
    default: return false;
    }
}

struct ResidentFifoSite {
    std::uint64_t task, tick, step;
    std::uint32_t function, block;
    bool operator==(const ResidentFifoSite&) const = default;
};

struct ResidentHostProfile {
    static constexpr std::uint64_t max_tasks = 4, max_steps = 4096, max_heap = 1600, max_requests = 1;
    static constexpr std::uint64_t success = std::uint64_t{1} << 32;
    static constexpr std::uint64_t cancelled = 15;

    static bool matches(const nvr::Image& image) {
        if (image.imports.size() != 1 || !image.callbacks.empty() || image.native_library) return false;
        const auto& import = image.imports.front();
        using Kind = nvr::TypeKind;
        return import.name == "neura.test.resident_host_wait" && import.interface_version == 1 &&
            import.parameter_types.empty() && import.success_type < image.types.size() &&
            import.error_type < image.types.size() && image.types[import.success_type] == nvr::Type{Kind::Signed, 32} &&
            image.types[import.error_type] == nvr::Type{Kind::Unsigned, 32};
    }

    static bool valid_answer(std::uint64_t bits, bool noticed) noexcept {
        return (bits >= success && bits < (success << 1)) || (noticed && bits == cancelled);
    }
};

struct ResidentHostCut {
    ResidentFifoSite site;
    std::uint64_t scope, sequence;
    bool operator==(const ResidentHostCut&) const = default;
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
    enum class NativeProof : std::uint8_t { third_poll, middle_trap, adopted_poll, adopted_peer, host_peer };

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
    virtual bool numeric_adoption() const noexcept { return false; }
    virtual bool scalar_host() const noexcept { return false; }
    virtual bool scalar_host_pair() const noexcept { return false; }
    virtual void host_issue(const ResidentHostCut&) { std::terminate(); }
    virtual void host_cancel(const ResidentHostCut&) { std::terminate(); }
    virtual void host_waiting(const ResidentHostCut&) { std::terminate(); }
    virtual std::uint64_t host_settle(const ResidentHostCut&, std::optional<std::uint64_t>) { std::terminate(); }
    // The only profile implementing this is the private adopted-row tape.
    // Reserve exact A before physical escrow. A cancellation publishes no
    // operation; a later begin on the exact accepted A consumes the ticket.
    virtual void reserve_adoption(const ResidentFifoSite&) = 0;
    virtual void cancel_adoption(const ResidentFifoSite&) noexcept = 0;
    virtual void refuse_unavailable_adoption_effect() = 0;
    // Exact global-budget denial at an already selected continuation,
    // before its next block is read, charged, or turned into a visible trap.
    virtual std::optional<std::uint64_t> global_step_denial_limit() const noexcept { return {}; }
    virtual void deny_global_step(const ResidentFifoSite&, std::uint64_t) { std::terminate(); }
};

} // namespace neura::nvm
