#pragma once

#ifdef __linux__
#include "server/reviewed_scoped_lookup_wire.hpp"

namespace neura::server {

// A request's host-side handoff between the authenticated reactor and its one
// originating responder. Keep one per *admitted* request (under the caller's
// transport/request caps), not per connection. Never put writer/parser pointers
// in the exchange. Construct only after transport and App admission are verified.
class ScopedHttpOwnerExchange final : public std::enable_shared_from_this<ScopedHttpOwnerExchange> {
public:
    using Lease = ScopedStreamLease;
    using Clock = Lease::Clock;
    using Message = scoped_stream_wire::Message;
    struct Route {
        std::uint64_t incarnation;
        worker::MuxKey outer;
        ScopedAppRegistry::Key request;
        ScopedAppRegistry::Origin origin;
        bool operator==(const Route&) const = default;
    };
    enum class Flush { Idle, Backpressure, Queued };

    // Captured by the originating responder at admission, not whichever
    // thread sees the exchange first. A numeric thread ID can be reused.
    class Responder {
    public:
        Responder(const Responder&) = default;
    private:
        friend class ScopedHttpOwnerExchange;
        explicit Responder(std::shared_ptr<const Lease::OwnerIdentity> token) : token_(std::move(token)) {}
        std::shared_ptr<const Lease::OwnerIdentity> token_;
    };
    static Responder current_responder() { return Responder{Lease::identity()}; }

    class Writer {
    public:
        Writer(Writer&&) noexcept = default;
        Writer& operator=(Writer&&) = delete;
        ~Writer() {
            if (owner_) owner_->detach();
        }

        // The callback receives the exact immutable offer and performs
        // physical writer work with its bounded deadline/cancel behavior,
        // outside all locks. Do not move/destroy or concurrently access this
        // handle in the callback. False means no write was authorized.
        template<class Write>
        bool write_next(Write&& physical_write) {
            if (!owner_) return false;
            const auto offer = owner_->lease_.take();
            if (!offer || !owner_->lease_.authorize(offer->receipt)) return false;
            bool success;
            try { success = physical_write(*offer); }
            catch (...) {
                (void)owner_->lease_.complete(offer->receipt, false);
                throw;
            }
            if (!owner_->lease_.complete(offer->receipt, success))
                throw std::logic_error("owned responder failed to release physical write");
            return true;
        }
    private:
        friend class ScopedHttpOwnerExchange;
        explicit Writer(std::shared_ptr<ScopedHttpOwnerExchange> owner) : owner_(std::move(owner)) {}
        std::shared_ptr<ScopedHttpOwnerExchange> owner_;
    };

    static std::shared_ptr<ScopedHttpOwnerExchange> make(Route route, const Responder& responder, Clock::time_point due,
            std::uint32_t last_call, std::uint64_t minimum_sequence) {
        return make_for_profile(route,responder,due,last_call,minimum_sequence,scoped_stream_wire::duplex_call_limit);
    }

    static std::shared_ptr<ScopedHttpOwnerExchange> make_reviewed_v4(Route route,const Responder& responder,
            Clock::time_point due,std::uint32_t last_call,std::uint64_t minimum_sequence) {
        return make_for_profile(route,responder,due,last_call,minimum_sequence,reviewed_lookup_wire::call_limit);
    }

    // The authenticated request is handed back to the already-identified
    // responder. It may bind once, and only on the recorded responder thread.
    std::optional<Writer> bind_responder(const Route& route) {
        const std::lock_guard lock(mutex_);
        if (responder_.token_ != Lease::identity() || route != route_ || stopped_ ||
            Clock::now() >= due_ || !lease_.claim_writer()) return {};
        return Writer{shared_from_this()};
    }

    // The reactor has already paired the wire head/chunk/end with its
    // matching typed Call. Calls may skip earlier non-writer operations.
    bool offer(const Route& route, const Message& message, std::string_view bytes) {
        const std::lock_guard lock(mutex_);
        const auto& receipt = message.receipt;
        const auto kind = receipt.kind;
        if (!on_reactor() || route != route_ || stopped_ || outstanding_ || finished_ ||
            receipt.request != route_.request || receipt.scope != route_.origin || !message.success ||
            message.call <= call_ || message.call > call_limit_ ||
            receipt.sequence <= sequence_ || Clock::now() >= due_ ||
            (!opened_ && kind != Lease::Kind::Open) || (opened_ && kind == Lease::Kind::Open) ||
            (kind != Lease::Kind::Open && kind != Lease::Kind::Chunk && kind != Lease::Kind::Finish) ||
            (kind == Lease::Kind::Chunk ? bytes.empty() || bytes.size() > Lease::chunk_limit : !bytes.empty()))
            return false;
        if (!lease_.publish({receipt, std::string(bytes)})) return false;
        call_ = message.call;
        sequence_ = receipt.sequence;
        outstanding_ = receipt;
        return true;
    }

    // Queue is the reactor's bounded, nonblocking frame enqueue (not a write,
    // not a callback into the responder). It must return false on
    // backpressure without accepting the frame, and must not re-enter us or
    // throw after accepting. Holding this mutex orders enqueue vs revocation.
    template<class Queue>
    Flush flush(const Route& route, Queue&& queue) {
        const std::lock_guard lock(mutex_);
        if (!on_reactor() || route != route_ || stopped_ || !outstanding_) return Flush::Idle;
        if (Clock::now() >= due_) { stop_locked(); return Flush::Idle; }
        if (!ack_) {
            ack_ = lease_.collect();
            if (!ack_) return Flush::Idle;
            if (ack_->receipt != outstanding_) throw std::logic_error("wrong responder acknowledgment");
        }
        const Message message{call_, ack_->receipt, ack_->success};
        if (!queue(message)) return Flush::Backpressure;
        ack_.reset();
        outstanding_.reset();
        if (!message.success) stop_locked();
        else if (message.receipt.kind == Lease::Kind::Open) opened_ = true;
        else if (message.receipt.kind == Lease::Kind::Finish) finished_ = true;
        return Flush::Queued;
    }

    bool cancel(const Route& route) {
        const std::lock_guard lock(mutex_);
        if (!on_reactor() || route != route_ || stopped_ || finished_) return false;
        stop_locked();
        return true;
    }

    bool owns_physical(const Route& route, const Lease::Receipt& receipt) const {
        const std::lock_guard lock(mutex_);
        return on_reactor() && route == route_ && receipt.request == route_.request &&
            receipt.scope == route_.origin && lease_.owns_physical(receipt);
    }

private:
    static std::shared_ptr<ScopedHttpOwnerExchange> make_for_profile(Route route, const Responder& responder, Clock::time_point due,
            std::uint32_t last_call, std::uint64_t minimum_sequence,std::uint32_t call_limit) {
        // The settled initial Receive can be sequence zero. This is an
        // exclusive lower bound: each actual writer offer must be newer.
        if (responder.token_ == Lease::identity() || !route.incarnation || route.outer.slot >= scoped_stream_wire::lanes || !route.outer.generation ||
            !route.request.domain || !route.request.generation || route.request.slot >= scoped_stream_wire::lanes ||
            !route.origin.task || !route.origin.scope || !last_call ||
            last_call >= call_limit || due <= Clock::now()) return {};
        return std::shared_ptr<ScopedHttpOwnerExchange>(
            new ScopedHttpOwnerExchange(route, responder, due, last_call, minimum_sequence,call_limit));
    }

    ScopedHttpOwnerExchange(Route route, const Responder& responder, Clock::time_point due,
                            std::uint32_t call, std::uint64_t sequence,std::uint32_t call_limit)
        : route_(route), due_(due), call_limit_(call_limit), reactor_(Lease::identity()), responder_(responder), lease_(route.request, due),
          call_(call), sequence_(sequence) {}
    bool on_reactor() const { return reactor_ == Lease::identity(); }
    void stop_locked() {
        stopped_ = true;
        lease_.disconnect();
        ack_.reset();
        outstanding_.reset();
    }
    void detach() {
        const std::lock_guard lock(mutex_);
        // A real Finish can outlive abandonment of the responder handle;
        // preserve its queued/cached success until exact transport enqueue.
        // Otherwise departure vetoes uncommitted ACKs and all future offers.
        if (lease_.terminal() != Lease::Terminal::Complete) stop_locked();
    }

    const Route route_;
    const Clock::time_point due_;
    const std::uint32_t call_limit_;
    const std::shared_ptr<const Lease::OwnerIdentity> reactor_;
    const Responder responder_;
    Lease lease_;
    mutable std::mutex mutex_;
    std::uint32_t call_;
    std::uint64_t sequence_;
    std::optional<Lease::Receipt> outstanding_;
    std::optional<Lease::Ack> ack_;
    bool opened_ = false, finished_ = false, stopped_ = false;
};

} // namespace neura::server
#endif
