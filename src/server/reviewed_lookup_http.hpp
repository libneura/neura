#pragma once

#ifdef __linux__
#include "server/connection_lifecycle.hpp"
#include "server/http_listener.hpp"
#include "server/prepared_reviewed_lookup_relay.hpp"

#include <atomic>
#include <condition_variable>

namespace neura::server {

namespace private_lookup { class OwnerProbe; }

// Private, finite trusted App only. This does NOT change v1, install any
// route, or make a shared App heap an isolation boundary. No listener owned
// here: the sole relay owner supplies accepted plain IPv4 loopback sockets.
class ReviewedLookupHttp final {
public:
    using Relay = PreparedReviewedLookupRelay;
    using Clock = Relay::Clock;
    using Exchange = Relay::Exchange;
    using Gate = ConnectionLifecycle<2,2>;
    enum class Failure { None, WireOrRuntime, UnsupportedAssignedLoss };
    struct Snapshot {
        Gate::Snapshot host;
        Relay::AdmissionSnapshot relay;
        std::size_t posted, complete, locally_retired, lost_assigned, lost_unbound, writer_ops, aborted_before_receive;
        bool physical_debt, failed;
        Failure cause;
        std::size_t aborted_at_permit,capacity_refusals;
    };

    ReviewedLookupHttp(const worker::PreparedMuxImage& image, std::string catalog, std::string_view pin,
                       Clock::time_point startup)
        : relay_(image,std::move(catalog),pin,startup) {}

    pid_t pid() const { return relay_.pid(); }
    std::uint64_t incarnation() const { return relay_.incarnation(); }

    // Internal explicit quiescent VM-credit operation. While an authority
    // exchange is in flight, no HTTP owner may add a new post/body to the
    // relay. The lock is not held across transport operations.
    std::optional<nvm::Execution::ScopedAppCredit> renew_idle_credit(std::uint64_t credit,Clock::time_point cutoff) {
        return with_idle_control([&]{return relay_.renew_idle_credit(credit,cutoff);});
    }

    bool renew_idle_wall(std::chrono::milliseconds duration,Clock::time_point cutoff) {
        return with_idle_control([&]{return relay_.renew_idle_wall(duration,cutoff);});
    }

    // Caller joins all connection owners before destroying this service.
    // Called by each originating connection thread. Neither an HTTP
    // interface nor a TCP descriptor enters the reactor's handoff queue.
    void serve(http::AcceptedConnection connection,std::string_view authority,std::stop_token close) {
        if (connection.secure() || connection.peer_address()!="127.0.0.1") return;
        auto transport=gate_.admit_transport();
        if (!transport) return;
        try {
            (void)std::move(connection).serve_observed([&](const auto& head,auto& body,auto& writer,
                                                           auto deadline,const auto& disconnected) {
                auto request=admit_http_request(*transport);
                if (!request) { respond_empty(writer,503); return; }
                serve_request(head,body,writer,deadline,disconnected,authority);
            },close);
        } catch (const DiscardTransport&) {
            // Intentional private path: do not return an unstarted writer to
            // serve_connection, which would attempt an unrelated HTTP 500.
        }
    }

    bool tick() {
        if (failed_) return false;
        for (std::size_t i=0;i<flights_.size();++i) {
            auto& f=flights_[i];
            if (!f) {
                std::unique_lock lock(mutex_);
                if (posts_[i]) f.emplace(posts_[i]);
            }
            if (f && !observe(*f)) return fail_closed();
        }
        if (reviewed_lookup_wire::uses_permit(relay_.mode_)) {
            // Finish the inner turn before fail_closed() may take the
            // post lock or call abandonment on the relay.
            const auto one_turn=[&] {
                Relay::OwnerTurn turn(relay_);
                if (!turn.read() || !turn.commit([&](auto key){return decide_permit(key);})) return false;
                return held_grant_flush_ ? true : turn.flush();
            };
            if (!one_turn()) return fail_closed();
        } else if (!relay_.tick()) return fail_closed();
        for (auto& f:flights_) if (f && !observe(*f)) return fail_closed();
        return true;
    }

    void begin_drain() {
        close_host_admission();
        relay_.begin_drain();
    }

    bool reap_drained(Clock::time_point cutoff) {
        if (failed_ || std::ranges::any_of(flights_,[](const auto& f){return f.has_value();})) return false;
        {
            const std::lock_guard lock(mutex_);
            if (accepting_ || std::ranges::any_of(posts_,[](const auto& row){return bool(row);})) return false;
        }
        return relay_.drained() && relay_.reap_drained(cutoff);
    }

    bool wait_for_relay() { return relay_.wait_for_activity(); }
    nvm::ReactorWakeup::Watch physical_tail_watch() const {
        // An owning Watch may retain the eventfd after the provider and
        // its thread have gone. Governed generations observe debt through
        // the supervisor; they cannot export that FD retention authority.
        if (governed_host_) throw std::logic_error("governed lookup watch belongs to its supervisor");
        return relay_.physical_watch();
    }
    std::optional<private_lookup::Route> take_physical_tail() {
        if (!failed_) return {};
        return relay_.take_physical_ready();
    }

    Snapshot snapshot() {
        const auto host=gate_.snapshot();
        const std::lock_guard lock(mutex_);
        return {host,relay_.admission_snapshot(),static_cast<std::size_t>(
            std::ranges::count_if(posts_,[](const auto& row){return bool(row);})),
            complete_,locally_retired_,lost_assigned_,lost_unbound_,writer_ops_.load(),aborted_before_receive_,
            relay_.physical_debt(),failed_,cause_,aborted_at_permit_,capacity_refusals_};
    }

private:
    friend class private_lookup::OwnerProbe;
    friend class ScopedLookupVmProbe;
    friend class ReviewedLookupSupervisor;

    ReviewedLookupHttp(const worker::PreparedMuxImage& image,std::string catalog,std::string_view pin,
                       Clock::time_point startup,Relay::OwnerFactory open,Relay::Mode mode=Relay::Mode::Historical,
                       private_lookup::Owner::PhysicalBudget capacity={})
        : relay_(image,std::move(catalog),pin,startup,open,mode,capacity),governed_host_(static_cast<bool>(capacity)) {}

    bool ended_and_detached(bool failed) {
        const auto host=gate_.snapshot();
        std::lock_guard lock(mutex_);
        return (failed ? failed_ : !failed_ && relay_.reaped_) &&
            !accepting_ && pid()<0 && !host.transports && !host.requests &&
            std::ranges::none_of(posts_,[](const auto& post){return static_cast<bool>(post);}) &&
            std::ranges::none_of(flights_,[](const auto& flight){return flight.has_value();});
    }

    std::optional<Gate::Request> admit_http_request(Gate::Transport& transport) {
        if (!governed_host_) return transport.admit_request();
        std::lock_guard lock(mutex_);
        // The actual move-only request lease is the staging fence. It
        // spans body reads, the relay post and the response, and repays
        // once on every return or exception. No socket I/O under this lock.
        if (credit_exchange_) return {};
        return transport.admit_request(); // Gate owns drain/refusal counters.
    }

    void close_host_admission() {
        // When both locks are held: HTTP post mutex, then gate mutex.
        // Transport callbacks and snapshot() never acquire them in reverse
        // order; the move-only lease does not hold the gate mutex.
        std::lock_guard lock(mutex_);
        gate_.begin_drain();
        accepting_=false;
    }

    template<class Action>
    auto with_idle_control(Action&& action) -> decltype(action()) {
        {
            std::lock_guard lock(mutex_);
            if (!accepting_ || credit_exchange_ || (governed_host_ && gate_.snapshot().requests) ||
                std::ranges::any_of(posts_,[](const auto& p){return static_cast<bool>(p);})) return {};
            credit_exchange_=true;
        }
        struct Clear {
            ReviewedLookupHttp& self;
            ~Clear() {
                std::lock_guard lock(self.mutex_);
                self.credit_exchange_=false;
            }
        } clear{*this};
        auto receipt=action();
        if (relay_.failed_) fail_closed();
        return receipt;
    }

    struct DiscardTransport {};
    enum class End { Complete, Discard, Busy };
    struct Post {
        Post(nvm::ServerRequest input,std::string data,Clock::time_point due)
            : request(std::move(input)), bytes(std::move(data)), deadline(due), responder(Exchange::current_responder()) {}
        nvm::ServerRequest request;
        std::string bytes;
        const Clock::time_point deadline;
        const Exchange::Responder responder;
        std::optional<Relay::Handoff> handoff;
        std::optional<End> end;
        bool detached=false;
    };
    struct Flight {
        explicit Flight(std::shared_ptr<Post> p):post(std::move(p)) {}
        std::shared_ptr<Post> post;
        std::optional<Relay::Reservation> reservation;
        std::optional<Relay::Key> assigned;
        std::optional<Exchange::Route> origin;
        bool cancelled=false;
    };

    static void respond_empty(http::ResponseWriter& writer,int status) {
        if (writer.start(status,{},0)==http::StreamStatus::Ready) (void)writer.finish();
    }

    void finish(Flight& f,End end) {
        const std::lock_guard lock(mutex_);
        for (std::size_t i=0;i<posts_.size();++i) {
            if (posts_[i]!=f.post) continue;
            f.post->end=end;
            posts_[i].reset();
            flights_[i].reset();
            changed_.notify_all();
            return;
        }
        throw std::logic_error("reviewed HTTP exact post ownership disappeared");
    }

    bool decide_permit(Relay::Key key) {
        const auto owned=std::ranges::find_if(flights_,[&](const auto& flight){
            return flight && flight->reservation && flight->reservation->slot==key.slot &&
                relay_.assigned_key(*flight->reservation)==key;
        });
        if (owned==flights_.end()) return relay_.fail();
        auto& flight=**owned;
        std::lock_guard lock(mutex_);
        const auto& post=*flight.post;
        // A real disconnect recorded by the original owner wins only until
        // the Grant queue accepts; the queue never physically writes here.
        if (Clock::now()>=post.deadline) return relay_.fail();
        if (paused_permit_slot_==key.slot && !post.detached) return false; // Diagnostic fixture only.
        const auto committed=relay_.commit_permit_decision(*flight.reservation,key,post.detached);
        if (committed && !post.detached && paused_grant_flush_slot_==key.slot) held_grant_flush_=key;
        return committed;
    }

    bool observe(Flight& f) {
        using namespace std::chrono_literals;
        auto& p=*f.post;
        bool detached, accepting;
        {
            const std::lock_guard lock(mutex_);
            detached=p.detached;
            accepting=accepting_;
        }
        if (!f.reservation) {
            if (!accepting || detached || Clock::now()>=p.deadline) {
                ++locally_retired_;
                finish(f,End::Discard);
                return true;
            }
            f.reservation=relay_.reserve(std::move(p.request),std::move(p.bytes),p.responder,p.deadline);
            if (!f.reservation) { finish(f,End::Busy); return true; }
        }
        if (!f.assigned) f.assigned=relay_.assigned_key(*f.reservation);
        if (!f.assigned) {
            if (detached || !accepting || Clock::now()>=p.deadline)
                (void)relay_.abandon_reservation(*f.reservation);
            if (relay_.take_before_assign(*f.reservation)) {
                ++locally_retired_;
                finish(f,End::Discard);
            }
            return true;
        }
        if (auto receipt=relay_.take_receipt(*f.assigned)) {
            if (receipt->terminal==Relay::Terminal::Complete) {
                ++complete_;
                finish(f,End::Complete);
            } else {
                if (receipt->terminal==Relay::Terminal::AbortedBeforeReceive) ++aborted_before_receive_;
                if (receipt->terminal==Relay::Terminal::AbortedAtPermit) ++aborted_at_permit_;
                if (receipt->terminal==Relay::Terminal::AdmissionCapacity) ++capacity_refusals_;
                // No HTTP control-writer policy. A private authenticated
                // wire refusal unwinds the client transport without output.
                finish(f,End::Discard);
            }
            return true;
        }
        if (!f.origin) {
            if (auto handoff=relay_.take_handoff(*f.assigned)) {
                f.origin=handoff->route;
                const std::lock_guard lock(mutex_);
                if (!p.detached) p.handoff=std::move(handoff);
                changed_.notify_all();
            }
        }
        if (!f.cancelled && (detached || Clock::now()>=p.deadline)) {
            if (detached && !f.origin && relay_.waiting_for_permit(*f.reservation)) {
                f.cancelled=true; // Wait for the real marker; owner bit stays latched.
                return true;
            }
            if (!f.origin && relay_.abort_before_receive(*f.reservation)) {
                f.cancelled=true;
                return true;
            }
            if (!f.origin || !relay_.cancel(*f.origin)) {
                cause_=Failure::UnsupportedAssignedLoss;
                return false;
            }
            f.cancelled=true;
        }
        return true;
    }

    bool fail_closed() {
        // No attribution, retry or false completions for an unsupported
        // crossed phase. Exact child termination precedes waking owners.
        close_host_admission();
        relay_.stop_unsupported_crossing();
        relay_.begin_drain();
        failed_=true;
        if (cause_==Failure::None) cause_=Failure::WireOrRuntime;
        const std::lock_guard lock(mutex_);
        for (std::size_t i=0;i<posts_.size();++i) if (auto& post=posts_[i]) {
            auto end=End::Discard;
            if (const auto& f=flights_[i]; f && f->reservation) {
                if (const auto lost=relay_.take_lost(*f->reservation)) {
                    if (f->assigned && *f->assigned!=lost->key)
                        throw std::logic_error("reviewed HTTP loss did not match the committed route");
                    ++lost_assigned_;
                    if (!lost->bound) ++lost_unbound_;
                } else if (f->assigned) {
                    const auto settled=relay_.take_receipt(*f->assigned);
                    if (settled && settled->terminal==Relay::Terminal::Complete) {
                        ++complete_;
                        end=End::Complete;
                    }
                } else if (relay_.take_before_assign(*f->reservation)) ++locally_retired_;
            }
            post->end=end;
            post.reset();
        }
        for (auto& f:flights_) f.reset();
        changed_.notify_all();
        return false;
    }

    void serve_request(const http::RequestHead& head,http::RequestBody& body,http::ResponseWriter& writer,
                       Clock::time_point deadline,const http::TcpFailureProbe& disconnected,std::string_view authority) {
        using namespace std::chrono_literals;
        bool host=false;
        for (const auto& h:head.headers) {
            if (h.name=="host" && h.value==authority && !host) host=true;
            else if (h.name!="content-length" && h.name!="connection") { respond_empty(writer,421); return; }
        }
        if (!host || head.method!="POST" || (head.target!="/?lookup" && head.target!="/?peer") ||
            head.expect_continue || head.framing!=http::BodyFraming::ContentLength ||
            !head.content_length || head.content_length>256) { respond_empty(writer,421); return; }
        std::string staged;
        staged.reserve(head.content_length);
        for (;;) {
            const auto part=body.read();
            if (part.status==http::RequestBody::Status::End) break;
            if (part.status!=http::RequestBody::Status::Data ||
                part.data.size()>head.content_length-staged.size()) throw DiscardTransport{};
            staged.append(part.data);
        }
        const auto due=deadline-http::host_deadline_margin;
        if (staged.size()!=head.content_length || Clock::now()>=due || disconnected()) throw DiscardTransport{};
        nvm::ServerRequest input;
        input.method="POST"; input.scheme="http"; input.peer="127.0.0.1";
        input.target=head.target; input.body_length=-1;
        // Never send arbitrary request metadata or authorization headers
        // across this profile. It has one immutable synthetic SQL catalog.
        input.headers.emplace_back("content-length",std::to_string(staged.size()));
        auto post=std::make_shared<Post>(std::move(input),std::move(staged),due);
        bool posted=false;
        {
            const std::lock_guard lock(mutex_);
            if (accepting_ && !credit_exchange_) for (auto& slot:posts_) if (!slot) {
                slot=post;
                posted=true;
                break;
            }
        }
        if (!posted) { respond_empty(writer,503); return; }
        struct Detach {
            ReviewedLookupHttp& self; Post& post;
            ~Detach() {
                const std::lock_guard lock(self.mutex_);
                if (!post.end) post.detached=true;
                self.changed_.notify_all();
            }
        } detach{*this,*post};
        std::optional<Exchange::Writer> owner;
        bool finished=false;
        for (;;) {
            if (disconnected() || Clock::now()>=due) throw DiscardTransport{};
            std::optional<Relay::Handoff> binding;
            std::optional<End> end;
            {
                std::unique_lock lock(mutex_);
                if (!post->handoff && !post->end)
                    changed_.wait_until(lock,std::min(due,Clock::now()+1ms));
                binding=std::exchange(post->handoff,{});
                end=post->end;
            }
            if (end) {
                if (*end==End::Complete && finished) return;
                if (*end==End::Busy && !writer.started()) { respond_empty(writer,503); return; }
                throw DiscardTransport{};
            }
            if (binding) {
                auto granted=binding->exchange->bind_responder(binding->route);
                if (owner || !granted) throw DiscardTransport{};
                owner.emplace(std::move(*granted));
            }
            if (!owner || finished) continue;
            bool success=true;
            (void)owner->write_next([&](const auto& offer) {
                using Kind=Exchange::Lease::Kind;
                writer_ops_.fetch_add(1,std::memory_order_relaxed);
                auto written=http::StreamStatus::Failed;
                switch (offer.receipt.kind) {
                case Kind::Open:
                    written=writer.start(200,{{"Content-Type",std::string(scoped_stream_wire::media)}},std::nullopt);
                    break;
                case Kind::Chunk: written=writer.write(offer.bytes); break;
                case Kind::Finish: written=writer.finish(); finished=written==http::StreamStatus::Ready; break;
                }
                return success=written==http::StreamStatus::Ready;
            });
            if (!success) throw DiscardTransport{};
        }
    }

    Relay relay_;
    Gate gate_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::array<std::shared_ptr<Post>,2> posts_;
    std::array<std::optional<Flight>,2> flights_;
    std::size_t complete_=0,locally_retired_=0,lost_assigned_=0,lost_unbound_=0,aborted_before_receive_=0;
    std::atomic<std::size_t> writer_ops_{0};
    const bool governed_host_=false;
    bool accepting_=true,failed_=false,credit_exchange_=false;
    // Reachable only by the fixture's private friend, never a policy flag.
    std::optional<std::uint32_t> paused_permit_slot_,paused_grant_flush_slot_;
    std::optional<Relay::Key> held_grant_flush_;
    std::size_t aborted_at_permit_=0,capacity_refusals_=0;
    Failure cause_=Failure::None;
};
} // namespace neura::server
#endif
