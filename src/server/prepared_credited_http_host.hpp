#pragma once

#ifdef __linux__
#include "server/prepared_credited_ingress.hpp"

#include <atomic>
#include <iosfwd>

namespace neura::server {

// Internal entry for the explicitly approved cold-request worker only.
// No install/default selection, caller-supplied listener address, provider
// extension, replacement, or response from outside the connection owner.
class PrivateCreditedHttpHost {
public:
    using Service=PreparedCreditedIngress;
    class Window {
    public:
        // The operator starts the same finite admission clock before pinning.
        static Window begin() { return Window(Service::Clock::now()+Service::Lifecycle::normal_lifetime); }

    private:
        friend class PrivateCreditedHttpHost;
        explicit Window(Service::Clock::time_point deadline) : deadline_(deadline) {}
        Service::Clock::time_point deadline_;
    };
    struct Control {
        std::atomic<bool>& stopping;
        std::atomic<bool>& inspect;
    };

    // The sole caller owns process signal/protection setup and these
    // flags for the entire run. Reports are written only on the host
    // owner thread. The entry returns after transport owners and the
    // supervised prepared child have reached their existing terminal path.
    static int run(Service::Approval approved,Window window,Control control,std::ostream& status);
};

} // namespace neura::server
#endif
