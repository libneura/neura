#pragma once

#include "server/http_wire.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace neura::server::http {

// The limits on how many requests run and wait at once (S-1, S-3, S-16), for
// a server that learns of a request before a thread is there to serve it. It
// asks when the request could run, so the requests in its own queues count as
// those of a thread per connection do. Every call may come from any thread.
class Admission {
public:
    enum class Verdict : std::uint8_t {
        Handler,  // Undecided: the handler finds out itself, as for a request it reads from a connection's thread.
        Admitted, // The request holds a slot, which the handler gives back.
        Refused,  // The handler answers 503.
    };
    // A request that waits for a slot.
    class Waiter {
    public:
        // Called once, with Admitted or Refused, by a thread that must not be
        // held up and may hold the limits' lock: no call back into Admission.
        virtual void decided(Verdict verdict) noexcept = 0;

    protected:
        ~Waiter() = default;
    };

    virtual ~Admission() = default;
    // Once per complete head, whatever becomes of the request. Paired with
    // ConnectionLimits::response_finished or abandon().
    virtual void received() = 0;
    // For a request that could run now. Nothing: it waits in S-3, and
    // `waiter` (and `peer`) stay valid until decided() or withdraw().
    virtual std::optional<Verdict> admit(const RequestHead& head, const std::string& peer, Waiter& waiter) = 0;
    // Ends a wait. False when decided() has been called already.
    virtual bool withdraw(Waiter& waiter) = 0;
    // A received request that never reaches the handler; its slot, if
    // `verdict` is Admitted, is free again.
    virtual void abandon(const std::string& peer, Verdict verdict) = 0;
};

} // namespace neura::server::http
