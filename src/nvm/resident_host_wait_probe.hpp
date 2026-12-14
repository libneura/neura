#pragma once

#include "nvm/machine.hpp"

#ifndef NEURA_WASM_RUNTIME
namespace neura::nvm::detail {

// Internal test facade for one provider-free, closed one-worker execution.
// The caller supplies local copied answers; nothing binds a service or clock.
struct ResidentHostWaitProbe {
    std::uint64_t parked = 0, notices = 0, ready = 0, selected = 0;
    std::uint64_t stale_waits_refused = 0, abandoned = 0;
    std::uint64_t cancelled_results = 0, ready_after_cancel = 0;
    std::uint64_t poll_peers = 0, retired_peers = 0, revoked_peers = 0;
    std::uint64_t first_peer_task = 0, first_host_task = 0, first_peer_step = 0;
    static std::unique_ptr<Execution> start(const nvr::Image&, std::span<const std::string>, ResidentHostWaitProbe&,
                                            ResidentFifoAuthority* tape = nullptr);
    static void settle_virtual(Execution&, std::uint64_t sequence);
};

} // namespace neura::nvm::detail
#endif
