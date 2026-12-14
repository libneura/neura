#pragma once

#ifdef __linux__
#include "server/prepared_reviewed_lookup_child.hpp"
#include "server/reviewed_lookup_host_leg.hpp"
#include "server/scoped_http_owner_exchange.hpp"

#include <atomic>

namespace neura::server {

// Finite private NLR4 host relay. This source has no listener or HTTP
// responder. Its caller holds each real responder capability and supplies
// only a bounded staged request. It owns one child and one real SQLite
// provider leg; a Return, a writer finish, wire retirement and physical
// provider debt are distinct observations.
class PreparedReviewedLookupRelay final {
public:
    using Clock=worker::Clock;
    using Key=worker::MuxKey;
    using Frame=worker::FrameKind;
    using Exchange=ScopedHttpOwnerExchange;
    using Lease=ScopedStreamLease;
    using Lookup=ReviewedLookupHostLeg;
    using Mode=reviewed_lookup_wire::Mode;
    struct Handoff { Exchange::Route route; std::shared_ptr<Exchange> exchange; };
    enum class Terminal { Complete, Cancelled, AbortedBeforeReceive, AbortedAtPermit, AdmissionCapacity };
    struct Receipt { Key key; Terminal terminal; };

    // Host-owned pre-Assign identity; deliberately not an NWM2 key. Never
    // reuse a nonce, even when no wire generation was consumed.
    struct Reservation {
        std::uint64_t incarnation,nonce;
        std::uint32_t slot;
        bool operator==(const Reservation&) const = default;
    };
    enum class BeforeAssign { Abandoned, Expired, Unavailable };
    struct ReservationReceipt { Reservation reservation; BeforeAssign terminal; };
    struct AdmissionSnapshot {
        std::size_t reserved,assigned,anchors_committed,bound,settled_abort_credits;
        std::size_t capacity_pending,capacity_acks;
    };
    // A lost assignment is not a Done, nor eligible to be replayed.
    struct LostAssignment {
        Reservation reservation;
        Key key;
        bool bound;
    };

    PreparedReviewedLookupRelay(const worker::PreparedMuxImage& image,std::string catalog,std::string_view pin,
                                Clock::time_point startup,Mode mode=Mode::Historical)
        : PreparedReviewedLookupRelay(image,std::move(catalog),pin,startup,
            [](std::uint64_t id,std::string bytes,std::string_view digest) {
                return private_lookup::Owner(id,std::move(bytes),digest);
            },mode) {}
    ~PreparedReviewedLookupRelay() { if (!reaped_) abandon(); }
    PreparedReviewedLookupRelay(const PreparedReviewedLookupRelay&)=delete;
    PreparedReviewedLookupRelay& operator=(const PreparedReviewedLookupRelay&)=delete;

    // Finite VM credit renewal only. Neither this control session nor its
    // challenge changes the separate process hard watchdog or anchor bank.
    std::optional<nvm::Execution::ScopedAppCredit> renew_idle_credit(std::uint64_t credit,Clock::time_point cutoff) {
        require_owner();
        namespace ctl=reviewed_lookup_credit;
        const auto now=Clock::now();
        if (!reviewed_lookup_wire::uses_credit_control(mode_) || failed_ || draining_ || reaped_ || turn_active_ || cutoff<=now ||
            cutoff>cap_ || cutoff-now>ctl::challenge_lifetime || !credit || credit>nvm::Execution::max_scoped_app_credit ||
            socket_.writing() || std::ranges::any_of(lanes_,[](const auto& lane) {
                return lane.reservation || lane.key || lane.receipt || lane.before_assign || lane.lost;
            }) || lookup_.physical_debt()) return {};
        if (physical_capacity_) {
            const auto cut=physical_capacity_->snapshot();
            constexpr auto slot=static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations);
            if (cut.retained[slot] || cut.reserved[slot]) return {};
        }
        // From the first accepted control, ambiguity is incarnation-fatal.
        // No retry, data Assign, writer callback or evidence published early.
        turn_active_=true;
        struct ExactControl {
            PreparedReviewedLookupRelay& relay;
            bool accepted=false;
            ~ExactControl() {
                relay.turn_active_=false;
                if (!accepted) { relay.fail(); relay.abandon(); }
            }
        } owner{*this};
        const auto probe=credit_exchange(ctl::Control::ProbeLease,{},ctl::probe_bytes,cutoff);
        if (!probe) return {};
        const auto challenge=ctl::parse_probe(*probe,control_generation_);
        if (!challenge || Clock::now()>=cutoff) return {};
        const auto ack=credit_exchange(ctl::Control::GrantCredit,
            worker::MuxDeadline{credit,scoped_stream_wire::credit_device,*challenge},ctl::ack_bytes,cutoff);
        if (hold_credit_ack_for_test_ && ack) {
            held_valid_ack_for_test_=ctl::parse_ack(*ack,control_generation_,*challenge,charged_floor_,credit).has_value();
            std::this_thread::sleep_until(cutoff);
        }
        if (!ack || Clock::now()>=cutoff) return {};
        // Private fixture can use an actual prior response at the validator
        // boundary, to make stale-identification failure deterministic.
        const auto& checked=stale_credit_ack_for_test_ ? *stale_credit_ack_for_test_ : *ack;
        const auto authenticated=ctl::parse_ack(checked,control_generation_,*challenge,charged_floor_,credit);
        if (remember_credit_ack_for_test_ && authenticated) remembered_credit_ack_for_test_=*ack;
        if (!authenticated) return {};
        charged_floor_=authenticated->charged;
        owner.accepted=true;
        return authenticated;
    }

    bool renew_idle_wall(std::chrono::milliseconds duration,Clock::time_point cutoff) {
        require_owner();
        namespace ctl=reviewed_lookup_credit;
        const auto sent_floor=Clock::now();
        if (mode_!=Mode::EscrowWallLease || failed_ || draining_ || reaped_ || turn_active_ ||
            duration<=std::chrono::milliseconds::zero() || duration>scoped_stream_wire::lease_window ||
            cutoff<=sent_floor || cutoff>=cap_ || cutoff-sent_floor>ctl::challenge_lifetime ||
            socket_.writing() || std::ranges::any_of(lanes_,[](const auto& lane) {
                return lane.reservation || lane.key || lane.receipt || lane.before_assign || lane.lost;
            }) || lookup_.physical_debt() || total_assigned_>=worker::MuxClock::anchor_count) return false;
        if (physical_capacity_) {
            const auto cut=physical_capacity_->snapshot();
            constexpr auto slot=static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations);
            if (cut.retained[slot] || cut.reserved[slot]) return false;
        }
        const auto next_wall=sent_floor+duration;
        if (next_wall<=cap_ || next_wall>hard_cap_) return false;
        turn_active_=true;
        struct ExactControl {
            PreparedReviewedLookupRelay& relay;
            bool accepted=false;
            ~ExactControl() {
                relay.turn_active_=false;
                if (!accepted) { relay.fail(); relay.abandon(); }
            }
        } owner{*this};
        const auto probe=credit_exchange(ctl::Control::ProbeLease,{},ctl::probe_bytes,cutoff);
        if (!probe) return false;
        const auto challenge=ctl::parse_probe(*probe,control_generation_);
        if (!challenge || Clock::now()>=cutoff) return false;
        const auto ns=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
        const auto ack=credit_exchange(ctl::Control::CommitLease,
            worker::MuxDeadline{ns,scoped_stream_wire::lease_device,*challenge},ctl::wall_bytes,cutoff);
        if (!ack) return false;
        if (hold_wall_ack_for_test_) {
            held_valid_wall_ack_for_test_=ctl::parse_wall_ack(*ack,control_generation_,*challenge,ns,bank_).has_value();
            std::this_thread::sleep_until(cutoff);
        }
        if (Clock::now()>=cutoff) return false;
        const auto& checked=stale_wall_ack_for_test_ ? *stale_wall_ack_for_test_ : *ack;
        const auto replacement=ctl::parse_wall_ack(checked,control_generation_,*challenge,ns,bank_);
        if (!replacement) return false;
        if (remember_wall_ack_for_test_) remembered_wall_ack_for_test_=*ack;
        // Our pre-send start is earlier than the child's challenge sample:
        // this locally authorized end cannot outlive the child's lease.
        bank_=*replacement;
        anchor_=0; // Index only; cumulative assigned-attempt count does not reset.
        cap_=next_wall;
        owner.accepted=true;
        return true;
    }

    std::optional<Reservation> reserve(nvm::ServerRequest request,std::string staged_body,
                                        const Exchange::Responder& responder,Clock::time_point original_deadline) {
        require_owner();
        using namespace std::chrono_literals;
        const auto now=Clock::now();
        if (failed_ || draining_ || turn_active_ || next_reservation_==UINT64_MAX || original_deadline<=now || original_deadline-now>2s ||
            original_deadline>cap_-100ms || request.target.size()>256 ||
            !std::ranges::all_of(request.target,[](unsigned char c){return c>=0x21 && c<=0x7e && c!='#';})) return {};
        const auto length=BodylessAppExchange::bounded_ingress_size(request);
        if (!length || *length!=staged_body.size()) return {};
        if (total_assigned_+admission_snapshot().reserved>=bank_.size()) return {};
        auto wire=worker::encode_assign(request);
        if (wire.empty() || wire.size()>PreparedReviewedLookupChild::packet_bytes-worker::mux_prefix-worker::frame_header_bytes)
            return {};
        for (std::uint32_t i=0;i<lanes_.size();++i) {
            auto& lane=lanes_[i];
            if (lane.reservation || lane.receipt || lane.before_assign || lane.generation==UINT64_MAX) continue;
            lane.reservation=Reservation{incarnation_,next_reservation_++,i};
            lane.responder=responder;
            lane.deadline=original_deadline;
            lane.assign=std::move(wire);
            lane.staged=std::move(staged_body);
            return lane.reservation;
        }
        return {};
    }

    std::optional<Key> assigned_key(Reservation reservation) const {
        require_owner();
        if (reservation.slot>=lanes_.size()) return {};
        const auto& lane=lanes_[reservation.slot];
        return lane.reservation==reservation ? lane.key : std::nullopt;
    }

    bool abandon_reservation(Reservation exact) {
        require_owner();
        if (failed_ || exact.slot>=lanes_.size()) return false;
        auto& lane=lanes_[exact.slot];
        if (lane.reservation!=exact || lane.key) return false;
        retire_unassigned(lane,Clock::now()>=lane.deadline ? BeforeAssign::Expired : BeforeAssign::Abandoned);
        return true;
    }

    std::optional<ReservationReceipt> take_before_assign(Reservation exact) {
        require_owner();
        if (exact.slot>=lanes_.size()) return {};
        auto& receipt=lanes_[exact.slot].before_assign;
        if (!receipt || receipt->reservation!=exact) return {};
        return std::exchange(receipt,{});
    }

    AdmissionSnapshot admission_snapshot() const {
        require_owner();
        AdmissionSnapshot result{0,0,total_assigned_,0,settled_abort_credits_,0,capacity_acks_};
        for (const auto& lane:lanes_) {
            if (lane.key) {
                ++result.assigned;
                if (lane.handoff) ++result.bound;
            if (lane.capacity_refusal && !lane.capacity_acked) ++result.capacity_pending;
            }
            else if (lane.reservation) ++result.reserved;
        }
        return result;
    }

    std::optional<Handoff> take_handoff(Key key) {
        require_owner();
        auto* lane=find(key);
        if (failed_ || !lane || !lane->handoff || lane->exposed || lane->stopped) return {};
        lane->exposed=true;
        return lane->handoff;
    }

    // The private negotiated early scope is *strictly* before the first
    // BodyEnd queue commitment, not merely before a marker is observed.
    // Eligibility is checked once against the exact active reservation.
    bool abort_before_receive(Reservation exact) {
        require_owner();
        if (mode_!=Mode::PreReceiveAbort || failed_ || exact.slot>=lanes_.size()) return false;
        auto& lane=lanes_[exact.slot];
        if (lane.reservation!=exact || !lane.key || lane.body_end || lane.marker || lane.handoff ||
            lane.stopped || Clock::now()>=lane.deadline) return false;
        lane.ingress_abort=true;
        return true;
    }

    // The current finite profile supports only the proved exact Lookup wait
    // before any output. An authenticated owner loss at any other live phase
    // poisons this private worker; no partial fallback or synthetic Finish.
    bool cancel(const Exchange::Route& owner) {
        require_owner();
        auto* lane=find(owner.outer);
        if (failed_ || !lane || !lane->handoff || lane->handoff->route!=owner) return false;
        if (lane->stopped) return true;
        const auto pending=routes_.lookup_custody(owner.outer);
        if (!pending || lane->frame || lane->finished ||
            !lookup_.request_cancel(owner.outer,pending->identity)) { fail(); abandon(); return false; }
        (void)lane->handoff->exchange->cancel(owner);
        lane->stopped=true;
        return true;
    }

    std::optional<Receipt> take_receipt(Key key) {
        require_owner();
        if (key.slot>=lanes_.size()) return {};
        auto& result=lanes_[key.slot].receipt;
        if (!result || result->key!=key) return {};
        return std::exchange(result,{});
    }

    std::optional<LostAssignment> take_lost(Reservation exact) {
        require_owner();
        if (exact.slot>=lanes_.size()) return {};
        auto& entry=lanes_[exact.slot].lost;
        if (!entry || entry->reservation!=exact) return {};
        return std::exchange(entry,{});
    }

    bool tick() {
        require_owner();
        if (reaped_) return false;
        OwnerTurn turn(*this);
        // Historical roles still commit eligible controls in the same
        // reactor turn. Each phase runs at most once and nothing here may
        // re-enter the relay while an existing exchange lock is held.
        return turn.read() && turn.commit() && turn.flush();
    }

    // Optional bounded wait for the reactor owner. Provider/socket progress
    // wakes this directly. The writer handoff currently needs short local
    // ticks; this private finite relay is not a production readiness loop.
    bool wait_for_activity() {
        require_owner();
        if (failed_ || reaped_) return false;
        const auto events=static_cast<short>(POLLIN|(socket_.writing()?POLLOUT:0));
        pollfd ready[]{{socket_.descriptor(),events,0},{provider_watch_.descriptor(),POLLIN,0}};
        if (::poll(ready,2,1)>=0 || errno==EINTR) return true;
        fail();
        abandon();
        return false;
    }

    // A private HTTP owner can disappear after Assign but before the
    // reviewed exact pending-lookup cancel boundary. There is no legal
    // per-route cancellation frame in that phase. Reap this incarnation
    // without replaying an effect or discarding independent provider debt.
    void stop_unsupported_crossing() {
        require_owner();
        fail();
        abandon();
    }

    void begin_drain() {
        require_owner();
        draining_=true;
        const auto now=Clock::now();
        for (auto& lane:lanes_)
            if (lane.reservation && !lane.key)
                retire_unassigned(lane,now>=lane.deadline ? BeforeAssign::Expired : BeforeAssign::Abandoned);
    }
    bool drained() {
        require_owner();
        return draining_ && !failed_ && !socket_.writing() &&
            std::ranges::none_of(lanes_,[](const auto& l){return l.reservation.has_value();}) && !lookup_.physical_debt();
    }
    bool reap_drained(Clock::time_point cutoff) {
        require_owner();
        if (reaped_) return true;
        if (!drained()) return false;
        if (::shutdown(socket_.descriptor(),SHUT_WR)!=0 || !process_.reap_until(std::min(cutoff,cap_))) {
            fail(); abandon(); return false;
        }
        reaped_=true;
        return true;
    }

    // Retain access to independent physical accounting even after a wire
    // failure. The real Owner still holds its single ticket until completion.
    bool physical_debt() { require_owner(); return lookup_.physical_debt(); }
    nvm::ReactorWakeup::Watch physical_watch() const { require_owner(); return provider_watch_; }
    std::optional<private_lookup::Route> take_physical_ready() {
        require_owner();
        return lookup_.take_physical_ready();
    }
    pid_t pid() const { require_owner(); return process_.pid(); }
    std::uint64_t incarnation() const { require_owner(); return incarnation_; }

private:
    friend class ReviewedLookupHttp;
    friend class ReviewedLookupSupervisor;
    friend class ScopedLookupVmProbe;

    // The reactor thread owns all three phases. read() observes ingress;
    // commit() may accept one packet into the bounded sequenced socket
    // queue; flush() issues at most one nonblocking send. Queue acceptance
    // is the disposition boundary, not physical delivery and not peer ACK.
    // The historical path always calls all three together; no new writer,
    // provider or admission authority can be supplied by a turn observer.
    class OwnerTurn final {
    public:
        explicit OwnerTurn(PreparedReviewedLookupRelay& owner) : owner_(owner) {
            owner_.require_owner();
            if (owner_.turn_active_) throw std::logic_error("reviewed relay owner turn re-entered");
            owner_.turn_active_=true;
        }
        OwnerTurn(const OwnerTurn&)=delete;
        OwnerTurn& operator=(const OwnerTurn&)=delete;
        ~OwnerTurn() {
            // Only after helper locals (including any exchange locks)
            // have unwound, with no caller callback under those locks.
            if (owner_.failed_) owner_.abandon();
            owner_.turn_active_=false;
        }
        bool read() {
            return run(Phase::New,Phase::Read,[&]{ return owner_.read_turn(); });
        }
        bool commit() { return commit([](Key){return false;}); }
        template<class Disposition>
        bool commit(Disposition&& disposition) {
            return run(Phase::Read,Phase::Committed,[&]{ return owner_.commit_turn(disposition); });
        }
        bool flush() {
            return run(Phase::Committed,Phase::Flushed,[&]{ return owner_.flush_turn(); });
        }
    private:
        enum class Phase { New, Read, Committed, Flushed, Failed };
        template<class F>
        bool run(Phase expected,Phase finished,F&& call) {
            owner_.require_owner();
            if (phase_!=expected || owner_.failed_) return false;
            phase_=Phase::Failed;
            if (!call()) return false;
            phase_=finished;
            return true;
        }

        PreparedReviewedLookupRelay& owner_;
        Phase phase_=Phase::New;
    };

    bool read_turn() {
        if (failed_ || Clock::now()>=cap_) return fail();
        // Local expiry is independent of NWM2 backpressure or another
        // lane's writer. No anchor, frame sequence or wire generation exists
        // for a reservation until its Assign queue accepts.
        const auto now=Clock::now();
        for (auto& lane:lanes_)
            if (lane.reservation && !lane.key && now>=lane.deadline) retire_unassigned(lane,BeforeAssign::Expired);
        // This is only an exact physical notification. Productive/terminal
        // Return is still taken through the typed owned provider leg below.
        (void)lookup_.take_physical_ready();
        if (bad(socket_.read_once())) return fail();
        if (const auto key=socket_.received()) {
            const auto frame=socket_.pop(*key);
            if (!frame || socket_.received_deadline() || !input(*key,*frame)) return fail();
        }
        return true;
    }

    template<class Disposition>
    bool commit_turn(Disposition& disposition) {
        if (!socket_.writing()) {
            for (std::size_t i=0;i<lanes_.size();++i) {
                const auto index=(cursor_+i)%lanes_.size();
                auto& lane=lanes_[index];
                if (!lane.reservation) continue;
                if (output(lane,disposition)) { cursor_=(index+1)%lanes_.size(); break; }
                if (failed_) return false;
            }
        }
        return true;
    }

    bool flush_turn() {
        return !bad(socket_.write_once()) || fail();
    }

    using OwnerFactory=Lookup::OwnerFactory;

    bool waiting_for_permit(Reservation exact) {
        require_owner();
        if (!reviewed_lookup_wire::uses_permit(mode_) || failed_ || exact.slot>=lanes_.size()) return false;
        const auto& lane=lanes_[exact.slot];
        return lane.reservation==exact && lane.key && lane.body_end && !lane.marker_echo &&
               Clock::now()<lane.deadline;
    }

    // Only the originating HTTP arbiter calls this during queue commit,
    // while serializing the recorded detach bit under its own mutex.
    // No socket send, teardown, arbitrary callback or writer under that lock.
    bool commit_permit_decision(Reservation exact,Key key,bool detached) {
        require_owner();
        auto* lane=find(key);
        if (!turn_active_ || !lane || !waiting_for_permit(exact) || !lane->permit_marker || !lane->responder)
            return false;
        namespace wire=reviewed_lookup_wire;
        const auto& marker=*lane->permit_marker;
        std::optional<Handoff> grant;
        if (!detached) {
            const auto& id=marker.permit;
            Exchange::Route owner{incarnation_,key,{id.domain,id.generation,id.slot},{id.task,id.scope}};
            auto exchange=Exchange::make_reviewed_v4(owner,*lane->responder,lane->deadline,id.call,id.sequence);
            if (!exchange) return fail();
            grant=Handoff{owner,std::move(exchange)};
        }
        const auto kind=detached ? wire::PermitKind::Abort : wire::PermitKind::Grant;
        if (!queue(*lane,Frame::Return,wire::encode_permit(wire::permit_as(marker,kind,marker.marker_call)))) return false;
        lane->marker_echo=true;
        lane->permit_abort=lane->stopped=detached;
        lane->handoff=std::move(grant);
        return true;
    }

    PreparedReviewedLookupRelay(const worker::PreparedMuxImage& image,std::string catalog,std::string_view pin,
                                Clock::time_point startup,OwnerFactory open,Mode mode=Mode::Historical,
                                private_lookup::Owner::PhysicalBudget capacity={})
        : started_(Clock::now()),
          hard_cap_(started_+(mode==Mode::EscrowWallLease ?
                              reviewed_lookup_credit::hard_wall : reviewed_lookup_credit::host_initial)),
          cap_(started_+reviewed_lookup_credit::host_initial),
          process_(mode==Mode::PreReceiveAbort
            ?worker::PreparedMuxProcess::start_reviewed_lookup_abort(image,std::min(startup,cap_))
            :mode==Mode::EscrowWallLease
            ?worker::PreparedMuxProcess::start_reviewed_lookup_wall(image,std::min(startup,cap_))
            :mode==Mode::EscrowRenewal
            ?worker::PreparedMuxProcess::start_reviewed_lookup_renewal(image,std::min(startup,cap_))
            :mode==Mode::EscrowCapacity
            ?worker::PreparedMuxProcess::start_reviewed_lookup_capacity(image,std::min(startup,cap_))
            :mode==Mode::ControlledPermit
            ?worker::PreparedMuxProcess::start_reviewed_lookup_permit(image,std::min(startup,cap_))
            :worker::PreparedMuxProcess::start_reviewed_lookup_worker(image,std::min(startup,cap_))),
          bank_(process_.receive_anchors(std::min(startup,cap_))),
          socket_(process_.release_socket(),worker::PeerRole::Host,PreparedReviewedLookupChild::limits_for(mode),
                  PreparedReviewedLookupChild::packet_bytes,PreparedReviewedLookupChild::pump_bytes),
          incarnation_(next_incarnation()),mode_(mode),routes_(mode),
          lookup_(routes_,incarnation_,std::move(catalog),pin,open,capacity),physical_capacity_(std::move(capacity)),
          provider_watch_(lookup_.physical_watch()) {}

    using Direction=worker::Direction;
    using Result=worker::MuxResult;
    using Identity=scoped_lookup_wire::Identity;
    struct Lane {
        std::optional<Reservation> reservation;
        std::optional<ReservationReceipt> before_assign;
        std::optional<Key> key;
        std::optional<Receipt> receipt;
        std::optional<LostAssignment> lost;
        std::optional<Exchange::Responder> responder;
        std::optional<Handoff> handoff;
        std::optional<reviewed_lookup_wire::credit::Credit> credit;
        std::optional<Identity> marker;
        std::optional<reviewed_lookup_wire::PermitMessage> permit_marker,permit_terminal;
        std::optional<reviewed_lookup_wire::CapacityMessage> capacity_refusal;
        bool capacity_acked=false;
        std::optional<Lease::Kind> frame;
        std::vector<std::uint8_t> assign;
        std::string staged,offered;
        Clock::time_point deadline{};
        std::size_t sent=0;
        std::uint64_t generation=0,sequence=0,anchor_nonce=0;
        bool permit_abort=false,permit_ack=false;
        bool echoed=false,body_end=false,marker_echo=false,exposed=false;
        bool stopped=false,finished=false,diagnostic=false,ingress_abort=false;
    };
    std::optional<std::vector<std::uint8_t>> credit_exchange(scoped_stream_wire::Control op,
            std::optional<worker::MuxDeadline> grant,std::size_t expected,Clock::time_point cutoff) {
        namespace ctl=reviewed_lookup_credit;
        if (control_generation_==UINT64_MAX) return {};
        const Key key{ctl::slot,control_generation_+1};
        unsigned outgoing=0,incoming=0;
        std::vector<std::uint8_t> payload;
        payload.reserve(expected);
        const auto command=scoped_stream_wire::encode_control(op);
        while (Clock::now()<cutoff) {
            if (outgoing<2 && !socket_.writing()) {
                const auto send=outgoing==0 ?
                    socket_.queue({key,Direction::HostToWorker,0,Frame::Assign,command,grant}) :
                    socket_.queue({key,Direction::HostToWorker,1,Frame::BodyEnd,{}});
                if (send==Result::Accepted) {
                    if (outgoing==0) control_generation_=key.generation;
                    ++outgoing;
                } else if (send!=Result::Backpressure) return {};
            }
            const auto wrote=socket_.write_once();
            const auto read=socket_.read_once();
            if (bad(wrote) || bad(read)) return {};
            if (const auto received=socket_.received()) {
                if (*received!=key || socket_.received_deadline() || outgoing!=2) return {};
                const auto frame=socket_.pop(key);
                if (!frame) return {};
                if (incoming==0) {
                    const auto head=worker::decode_head(frame->body);
                    if (frame->kind!=Frame::Head || !head || !head->headers.empty() || head->status!=200 ||
                        head->body_length!=static_cast<std::int64_t>(expected)) return {};
                } else if (incoming==1) {
                    if (frame->kind!=Frame::BodyChunk || frame->body.size()!=expected) return {};
                    payload=frame->body;
                } else if (incoming==2) {
                    if (frame->kind!=Frame::BodyEnd || !frame->body.empty()) return {};
                } else {
                    if (frame->kind!=Frame::Done || !frame->body.empty() ||
                        Clock::now()>=cutoff || !socket_.retire(key)) return {};
                    return payload;
                }
                ++incoming;
            }
            if (wrote!=worker::MuxIo::Progress && read!=worker::MuxIo::Progress) {
                pollfd ready{socket_.descriptor(),static_cast<short>(POLLIN|(socket_.writing()?POLLOUT:0)),0};
                if (::poll(&ready,1,1)<0 && errno!=EINTR) return {};
            }
        }
        return {};
    }

    void retire_unassigned(Lane& lane,BeforeAssign terminal) {
        if (!lane.reservation || lane.key) throw std::logic_error("reviewed relay tried to retire assigned work locally");
        const auto receipt=ReservationReceipt{*lane.reservation,terminal};
        const auto retained_generation=lane.generation;
        lane=Lane{};
        lane.generation=retained_generation;
        lane.before_assign=receipt;
    }
    // A recycled PID cannot authenticate an old responder receipt.
    static std::uint64_t next_incarnation() {
        static std::atomic<std::uint64_t> next{1};
        auto id=next.load(std::memory_order_relaxed);
        while (id!=UINT64_MAX)
            if (next.compare_exchange_weak(id,id+1,std::memory_order_relaxed)) return id;
        throw std::runtime_error("reviewed host relay incarnation space exhausted");
    }
    void require_owner() const {
        if (owner_!=std::this_thread::get_id()) throw std::logic_error("reviewed prepared relay used off owner");
    }
    // A writer ACK callback may fail while holding its exchange lock.
    // Defer real teardown until control returns to the outer reactor turn.
    bool fail() { failed_=true; return false; }
    void abandon() {
        if (abandoned_) return;
        abandoned_=true;
        const auto now=Clock::now();
        for (auto& lane:lanes_) {
            if (lane.reservation && !lane.key)
                retire_unassigned(lane,now>=lane.deadline ? BeforeAssign::Expired : BeforeAssign::Unavailable);
            if (lane.handoff) (void)lane.handoff->exchange->cancel(lane.handoff->route);
        }
        lookup_.disconnect();
        (void)::shutdown(socket_.descriptor(),SHUT_RDWR);
        process_.terminate();
        socket_.discard_connection();
        // Only after exact process reap and wire discard. This incarnation
        // can never host another request. The detached provider still owns
        // any physical debt independent of these lost route receipts.
        routes_=reviewed_lookup_wire::Routes{};
        for (auto& lane:lanes_) if (lane.key) {
            const auto entry=LostAssignment{lane.reservation.value(),*lane.key,lane.handoff.has_value()};
            lane=Lane{};
            lane.lost=entry;
        }
    }
    static bool bad(worker::MuxIo state) {
        return state==worker::MuxIo::Closed || state==worker::MuxIo::Error || state==worker::MuxIo::Protocol;
    }
    Lane* find(Key key) {
        if (key.slot>=lanes_.size()) return nullptr;
        auto& lane=lanes_[key.slot];
        return lane.key==key?&lane:nullptr;
    }

    bool queue(Lane& lane,Frame kind,std::span<const std::uint8_t> bytes={}) {
        auto result=Result::Protocol;
        const auto accepted=routes_.enqueue({*lane.key,Direction::HostToWorker,lane.sequence,kind,bytes},Clock::now(),
            [&](const auto& p) { result=socket_.queue(p); return result==Result::Accepted; });
        if (accepted) { ++lane.sequence; return true; }
        if (result!=Result::Backpressure) return fail();
        return false;
    }

    template<class Disposition>
    bool output(Lane& lane,Disposition& disposition) {
        namespace wire=reviewed_lookup_wire;
        if (!lane.key) {
            const auto mono=worker::MuxClock::now();
            const auto now=Clock::now();
            if (now>=lane.deadline) { retire_unassigned(lane,BeforeAssign::Expired); return true; }
            const auto remain=std::chrono::duration_cast<std::chrono::nanoseconds>(lane.deadline-now).count();
            if (!mono || remain<=0 || static_cast<std::uint64_t>(remain)>INT64_MAX-*mono || anchor_>=bank_.size())
                return fail();
            const auto grant=worker::MuxClock::remaining(bank_[anchor_],*mono+static_cast<std::uint64_t>(remain));
            if (!grant) {
                if (Clock::now()>=lane.deadline) { retire_unassigned(lane,BeforeAssign::Expired); return true; }
                return fail();
            }
            const Key key{lane.reservation->slot,lane.generation+1};
            auto proposed=routes_;
            const auto nonce=reviewed_lookup_wire::uses_permit(mode_) ? grant->time_inode : 0;
            if (!proposed.begin(key,lane.deadline,lane.staged.size(),now,nonce)) return fail();
            if (Clock::now()>=lane.deadline) { retire_unassigned(lane,BeforeAssign::Expired); return true; }
            const auto queued=socket_.queue({key,Direction::HostToWorker,0,Frame::Assign,lane.assign,grant});
            if (queued==Result::Backpressure) return false;
            if (queued!=Result::Accepted) return fail();
            // This successful queue is the point of no return. A deadline
            // racing after it is an assigned-route problem, never a local
            // release/refund or a right to recycle this wire generation.
            routes_=std::move(proposed);
            ++anchor_;
            ++total_assigned_;
            lane.sequence=1;
            lane.key=key;
            lane.generation=key.generation;
            lane.anchor_nonce=nonce;
            return true;
        }
        if (lane.ingress_abort) {
            if (!lane.stopped) {
                if (!queue(lane,Frame::Cancel)) return false;
                lane.stopped=true;
                if (lane.echoed) lane.credit.reset(); // Already ordered before Cancel.
                lane.echoed=false;
                std::string{}.swap(lane.staged);
                return true;
            }
            if (!lane.diagnostic) return false; // Child's fence follows all published credits.
            if (lane.credit) {
                if (!queue(lane,Frame::Return,wire::credit::encode_credit(*lane.credit))) return false;
                lane.credit.reset();
                ++settled_abort_credits_;
                return true;
            }
            if (!lane.body_end) return lane.body_end=queue(lane,Frame::BodyEnd);
            return false;
        }
        if (lane.capacity_refusal) {
            if (Clock::now()>=lane.deadline) return fail();
            if (lane.capacity_acked || pause_capacity_ack_) return false;
            auto ack=*lane.capacity_refusal;
            ack.kind=wire::CapacityKind::Ack;
            if (!queue(lane,Frame::Return,wire::encode_capacity(ack))) return false;
            lane.capacity_acked=true;
            ++capacity_acks_;
            return true;
        }
        if (lane.permit_abort) {
            if (Clock::now()>=lane.deadline) return fail();
            if (lane.permit_terminal && !lane.permit_ack) {
                const auto& terminal=*lane.permit_terminal;
                if (!queue(lane,Frame::Return,wire::encode_permit(
                        wire::permit_as(terminal,wire::PermitKind::Ack,terminal.permit.call)))) return false;
                lane.permit_ack=true;
                return true;
            }
            return false;
        }
        if (const auto current=routes_.lookup_custody(*lane.key)) {
            const auto result=lookup_.pump(*lane.key,lane.sequence,[&](const auto& p){return socket_.queue(p);});
            if (result==Lookup::Pump::Invalid || result==Lookup::Pump::Idle) return fail();
            if (result==Lookup::Pump::CancelQueued || result==Lookup::Pump::CancellationPending) {
                lane.stopped=true;
                if (lane.handoff) (void)lane.handoff->exchange->cancel(lane.handoff->route);
                return true;
            }
            return result==Lookup::Pump::ReturnQueued;
        }
        if (!lane.stopped && !lane.finished && Clock::now()>=lane.deadline) return fail();
        if (lane.credit) {
            if (!lane.echoed) return lane.echoed=queue(lane,Frame::Return,wire::credit::encode_credit(*lane.credit));
            const auto count=std::min<std::size_t>(lane.credit->maximum,lane.staged.size()-lane.sent);
            if (!count) return fail();
            const auto bytes=std::span(reinterpret_cast<const std::uint8_t*>(lane.staged.data()+lane.sent),count);
            if (!queue(lane,Frame::BodyChunk,bytes)) return false;
            lane.sent+=count;
            lane.credit.reset();
            lane.echoed=false;
            return true;
        }
        if (!lane.body_end && lane.sent==lane.staged.size()) {
            if (!queue(lane,Frame::BodyEnd)) return false;
            lane.body_end=true;
            std::string{}.swap(lane.staged);
            return true;
        }
        if (lane.permit_marker && !lane.marker_echo) return disposition(*lane.key);
        if (lane.marker && !lane.marker_echo) return commit_historical_marker(lane);
        if (!lane.frame || !lane.handoff || lane.stopped) return false;
        auto& handoff=*lane.handoff;
        const auto flushed=handoff.exchange->flush(handoff.route,[&](const auto& ack) {
            if (!ack.success || ack.receipt.kind!=lane.frame) return fail();
            return queue(lane,Frame::Return,wire::stream::encode(ack));
        });
        if (flushed!=Exchange::Flush::Queued) return false;
        lane.finished=*lane.frame==Lease::Kind::Finish;
        lane.frame.reset();
        lane.offered.clear();
        return true;
    }

    bool commit_historical_marker(Lane& lane) {
        // Do not mark an echo committed until the actual buffered packet
        // and its sequence have been accepted. Partial physical writes
        // are resumed by WorkerMuxSocket, never by reissuing this decision.
        if (!queue(lane,Frame::Return,reviewed_lookup_wire::encode_admission(*lane.marker))) return false;
        lane.marker_echo=true;
        return true;
    }

    bool input(Key key,const worker::Frame& frame) {
        namespace wire=reviewed_lookup_wire;
        auto* lane=find(key);
        const worker::MuxPacket p{key,Direction::WorkerToHost,0,frame.kind,frame.body};
        if (!lane || !routes_.observe(p,Clock::now())) return false;
        if (frame.kind==Frame::Call) {
            if (const auto credit=wire::credit::decode_credit(p.body)) {
                if (lane->credit) return false;
                lane->credit=credit;
                return true;
            }
            if (reviewed_lookup_wire::uses_permit(mode_)) {
                if (!lane->permit_marker) {
                    if (reviewed_lookup_wire::uses_escrow(mode_)) {
                        if (const auto refused=wire::decode_capacity(p.body)) {
                            if (!lane->body_end || !lane->responder || lane->capacity_refusal || lane->marker_echo ||
                                lane->handoff || lane->frame || routes_.lookup_custody(key)) return false;
                            lane->capacity_refusal=refused; // Ledger matched nonce, phase and exact dynamic Call ID.
                            lane->stopped=true;
                            return true;
                        }
                    }
                    const auto permit=wire::decode_permit(p.body);
                    if (!permit || permit->kind!=wire::PermitKind::Marker || permit->nonce!=lane->anchor_nonce ||
                        !lane->body_end || !lane->responder || lane->handoff || lane->marker_echo) return false;
                    lane->permit_marker=permit;
                    return true;
                }
                if (lane->permit_abort) {
                    const auto message=wire::decode_permit(p.body);
                    if (!message || message->kind!=wire::PermitKind::Settled || lane->permit_terminal ||
                        !lane->marker_echo || lane->handoff || lane->frame || routes_.lookup_custody(key)) return false;
                    lane->permit_terminal=message;
                    return true;
                }
                if (!lane->marker_echo || !lane->handoff) return false;
            } else if (!lane->marker) {
                const auto id=wire::admission(p.body);
                if (!id || !lane->responder) return false;
                Exchange::Route owner{incarnation_,key,
                    {id->domain,id->generation,id->slot},{id->task,id->scope}};
                auto exchange=Exchange::make_reviewed_v4(owner,*lane->responder,lane->deadline,id->call,id->sequence);
                if (!exchange) return false;
                lane->marker=id;
                lane->handoff=Handoff{owner,std::move(exchange)};
                return true;
            }
            if (p.body.size()==wire::lookup::call_bytes)
                return lookup_.accept(p)!=Lookup::Intake::Invalid;
            const auto m=wire::stream::decode_bounded(p.body,wire::call_limit);
            return lane->frame && m && lane->handoff && lane->handoff->exchange->offer(lane->handoff->route,*m,lane->offered);
        }
        if (frame.kind==Frame::Head) {
            if (lane->frame) return false;
            if (lane->stopped) {
                if (lane->capacity_refusal && (!lane->capacity_acked || lane->handoff)) return false;
                if (lane->permit_abort && (!lane->permit_terminal || !lane->permit_ack || lane->handoff)) return false;
                lane->diagnostic=true;
                return true; // Never an HTTP writer grant.
            }
            lane->frame=Lease::Kind::Open;
            return true;
        }
        if (frame.kind==Frame::BodyChunk) {
            if (lane->frame || lane->stopped) return false;
            lane->offered.assign(p.body.begin(),p.body.end());
            lane->frame=Lease::Kind::Chunk;
            return true;
        }
        if (frame.kind==Frame::BodyEnd) {
            if (lane->frame) return false;
            if (!lane->stopped) lane->frame=Lease::Kind::Finish;
            return true;
        }
        if (frame.kind!=Frame::Done || lane->frame || !(lane->finished || (lane->stopped && lane->diagnostic)) ||
            !routes_.retire(key,[&](Key exact){return socket_.retire(exact);})) return false;
        const auto terminal=lane->ingress_abort ? Terminal::AbortedBeforeReceive :
                            lane->permit_abort ? Terminal::AbortedAtPermit :
                            lane->capacity_refusal ? Terminal::AdmissionCapacity :
                            lane->stopped ? Terminal::Cancelled : Terminal::Complete;
        *lane=Lane{};
        lane->generation=key.generation;
        lane->receipt=Receipt{key,terminal};
        return true;
    }

    const std::thread::id owner_=std::this_thread::get_id();
    const Clock::time_point started_,hard_cap_;
    Clock::time_point cap_;
    worker::PreparedMuxProcess process_;
    worker::MuxClock::Anchors bank_;
    worker::WorkerMuxSocket socket_;
    const std::uint64_t incarnation_;
    const Mode mode_;
    reviewed_lookup_wire::Routes routes_;
    Lookup lookup_;
    const private_lookup::Owner::PhysicalBudget physical_capacity_;
    const nvm::ReactorWakeup::Watch provider_watch_;
    std::array<Lane,scoped_stream_wire::lanes> lanes_{};
    std::size_t anchor_=0,total_assigned_=0,cursor_=0,settled_abort_credits_=0,capacity_acks_=0;
    bool pause_capacity_ack_=false; // Fixture owner only; no profile, guest or CLI input.
    std::uint64_t next_reservation_=1,control_generation_=0,charged_floor_=0;
    bool hold_credit_ack_for_test_=false,held_valid_ack_for_test_=false,remember_credit_ack_for_test_=false;
    std::optional<std::vector<std::uint8_t>> remembered_credit_ack_for_test_,stale_credit_ack_for_test_;
    bool hold_wall_ack_for_test_=false,held_valid_wall_ack_for_test_=false,remember_wall_ack_for_test_=false;
    std::optional<std::vector<std::uint8_t>> remembered_wall_ack_for_test_,stale_wall_ack_for_test_;
    bool failed_=false,draining_=false,reaped_=false,abandoned_=false,turn_active_=false;
};

} // namespace neura::server
#endif
