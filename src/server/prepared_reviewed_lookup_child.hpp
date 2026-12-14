#pragma once

#ifdef __linux__
#include "nvm/reactor_wakeup.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/reviewed_scoped_lookup_worker.hpp"
#include "server/reviewed_lookup_credit_wire.hpp"
#include "server/worker_mux_socket.hpp"

#include <poll.h>
#include <sys/random.h>

namespace neura::server {

// Finite private prepared-role adapter. Only the diagnostic executable
// dispatches this role; installed entry points remain v1/V2/V3 unchanged.
// The sealed-image launcher authenticates Ready, with its existing kernel
// confinement still applied before this object observes guest execution.
class PreparedReviewedLookupChild final : public worker::PreparedScopedFixture {
public:
    using Clock=ReviewedScopedLookupWorker::Clock;
    static constexpr worker::MuxLimits limits{2,2048,4096,8,16,1,256};
    static constexpr std::size_t packet_bytes=1024, pump_bytes=43;
    static constexpr worker::MuxLimits limits_for(reviewed_lookup_wire::Mode mode) {
        auto result=limits;
        if (reviewed_lookup_wire::uses_credit_control(mode)) {
            result.slots=reviewed_lookup_credit::slot+1;
            result.channel_bytes+=result.stream_bytes;
            result.channel_frames+=result.stream_frames;
        }
        return result;
    }

    PreparedReviewedLookupChild(int fd,std::shared_ptr<const nvr::Image> image,std::size_t request_limit,
                                reviewed_lookup_wire::Mode mode=reviewed_lookup_wire::Mode::Historical)
        : socket_(fd,worker::PeerRole::Worker,limits_for(mode),packet_bytes,pump_bytes), worker_(std::move(image),mode), mode_(mode) {
        if (request_limit!=worker::MuxClock::anchor_count) throw std::invalid_argument("wrong reviewed V4 anchor count");
    }

    int wake_descriptor() const override { return wake_.watch().descriptor(); }

    void check_ready(Clock::time_point deadline) override {
        if (!worker_.prepare_until(deadline)) throw std::runtime_error("reviewed V4 exact App custody did not reach Ready");
    }

    bool run(Clock::time_point watchdog) override {
        using namespace std::chrono_literals;
        namespace ctl=reviewed_lookup_credit;
        const auto started=Clock::now();
        soft_wall_=std::min(watchdog,started+ctl::child_initial);
        hard_wall_=mode_==reviewed_lookup_wire::Mode::EscrowWallLease ?
            std::min(watchdog,started+ctl::hard_wall) : soft_wall_;
        if (!send_anchors(soft_wall_)) return false;
        while (Clock::now()<soft_wall_ && Clock::now()<hard_wall_) {
            if (challenge_ && Clock::now()>=challenge_due_) return false;
            const auto read=socket_.read_once();
            if (read==worker::MuxIo::Closed) {
                // EOF alone isn't a graceful exit. Wire retirement and exact
                // App Completed(0) are separate required observations.
                return !credit_.route && !challenge_ &&
                    std::ranges::none_of(keys_,[](const auto& key){return key.has_value();}) &&
                    worker_.drain_idle_until(std::min(soft_wall_,hard_wall_))==ReviewedScopedLookupApp::Drain::Completed;
            }
            if (bad(read)) return false;
            if (const auto key=socket_.received()) {
                const auto frame=socket_.pop(*key);
                if (!frame || !accept(*key,*frame,socket_.received_deadline())) return false;
            }
            if (!worker_.step()) return false;
            if (!socket_.writing()) {
                if (credit_.route) {
                    if (!pump_credit()) return false;
                } else if (worker_.pump([&](const worker::MuxPacket& p){return socket_.queue(p);})
                           ==ReviewedScopedLookupWorker::Pump::Failed) return false;
            }
            const auto wrote=socket_.write_once();
            if (bad(wrote)) return false;
            if (credit_.route && credit_.emitted==4 && socket_.retire(*credit_.route)) credit_={};
            for (auto& key:keys_) {
                if (key && worker_.retire(*key,[&](const auto& exact){return socket_.retire(exact);})) key.reset();
            }
            if (read!=worker::MuxIo::Progress && wrote!=worker::MuxIo::Progress) {
                pollfd await{socket_.descriptor(),static_cast<short>(POLLIN|(socket_.writing()?POLLOUT:0)),0};
                if (::poll(&await,1,1)<0 && errno!=EINTR) return false;
            }
        }
        return false;
    }

private:
    static bool bad(worker::MuxIo status) {
        return status==worker::MuxIo::Protocol || status==worker::MuxIo::Error || status==worker::MuxIo::Closed;
    }

    bool accept(worker::MuxKey key,const worker::Frame& frame,const std::optional<worker::MuxDeadline>& grant) {
        if (key.slot==reviewed_lookup_credit::slot && reviewed_lookup_wire::uses_credit_control(mode_))
            return accept_credit(key,frame,grant);
        if (key.slot>=keys_.size() || credit_.route || challenge_) return false;
        if (frame.kind!=worker::FrameKind::Assign) {
            // WorkerMuxSocket already validated NWM2 direction/key/sequence;
            // the reviewed ledger then validates each exact typed Call/Return.
            return !grant && keys_[key.slot]==key &&
                worker_.input({key,worker::Direction::HostToWorker,0,frame.kind,frame.body});
        }
        if (!grant || keys_[key.slot] || total_assigned_>=worker::MuxClock::anchor_count) return false;
        const auto request=worker::decode_assign(frame.body);
        const auto before=Clock::now();
        const auto at=worker::MuxClock::now();
        if (!request || !at) return false;
        const auto due=worker::MuxClock::anchored_due(start_,*at,bank_,*grant);
        if (!due || *due<=*at || *due-*at>2'000'000'000ULL) return false;
        const auto original_due=before+std::chrono::nanoseconds(*due-*at);
        if ((mode_==reviewed_lookup_wire::Mode::EscrowWallLease && original_due>=soft_wall_) ||
            !worker_.assigned(key,*request,original_due,reviewed_lookup_wire::uses_permit(mode_) ? grant->time_inode : 0))
            return false;
        keys_[key.slot]=key;
        ++total_assigned_;
        return true;
    }

    struct CreditTurn {
        std::optional<worker::MuxKey> route;
        std::uint64_t nonce=0,amount=0;
        Clock::time_point due{};
        bool probe=false,received=false,wall=false;
        unsigned emitted=0;
        std::vector<std::uint8_t> reply;
    };

    bool accept_credit(worker::MuxKey key,const worker::Frame& frame,const std::optional<worker::MuxDeadline>& grant) {
        namespace ctl=reviewed_lookup_credit;
        using F=worker::FrameKind;
        const auto now=Clock::now();
        if (std::ranges::any_of(keys_,[](const auto& lane){return lane.has_value();})) return false;
        if (frame.kind==F::Assign) {
            if (credit_.route) return false;
            const auto op=scoped_stream_wire::decode_control(frame,grant,true);
            if (op==ctl::Control::ProbeLease && !challenge_) {
                credit_.probe=true;
                credit_.due=now+ctl::challenge_lifetime;
            } else if ((op==ctl::Control::GrantCredit ||
                        (op==ctl::Control::CommitLease && mode_==reviewed_lookup_wire::Mode::EscrowWallLease)) &&
                       challenge_ && grant && grant->time_inode==challenge_ &&
                       challenged_gen_!=UINT64_MAX && key.generation==challenged_gen_+1 && now<challenge_due_ &&
                       now<soft_wall_ && now<hard_wall_) {
                credit_.nonce=std::exchange(challenge_,0);
                credit_.amount=grant->bound_ns;
                credit_.wall=op==ctl::Control::CommitLease;
                credit_.due=std::min(challenge_due_,soft_wall_);
            } else return false;
            credit_.route=key;
            return true;
        }
        if (credit_.route!=key || frame.kind!=F::BodyEnd || grant || !frame.body.empty() ||
            credit_.received || now>=credit_.due) return false;
        credit_.received=true;
        return true;
    }

    bool realize_credit() {
        namespace ctl=reviewed_lookup_credit;
        if (!worker_.idle_credit_boundary()) return true; // Bound by the already fixed control deadline.
        if (credit_.probe) {
            if (::getrandom(&challenge_,sizeof(challenge_),GRND_NONBLOCK)!=sizeof(challenge_) || !challenge_)
                return false;
            challenged_gen_=credit_.route->generation;
            challenge_at_=Clock::now();
            challenge_due_=credit_.due;
            credit_.reply=ctl::probe(challenged_gen_,challenge_);
        } else if (credit_.wall) {
            const auto now=Clock::now();
            const auto successor=challenge_at_+std::chrono::nanoseconds(credit_.amount);
            const auto sample=worker::MuxClock::now();
            if (now>=soft_wall_ || now>=hard_wall_ || successor<=soft_wall_ || successor>hard_wall_ ||
                !sample || bank_tail_>UINT64_MAX-bank_.size()) return false;
            worker::MuxClock::Anchors bank;
            for (std::size_t i=0;i<bank.size();++i) bank[i]=bank_tail_+1+i;
            auto reply=ctl::wall_ack(credit_.route->generation,credit_.nonce,credit_.amount,bank);
            // Both values change at the canonical idle boundary. An old
            // request has no waiter here; only new generations see the bank.
            bank_=bank;
            bank_tail_=bank.back();
            start_=*sample;
            soft_wall_=successor;
            credit_.reply=std::move(reply);
        } else {
            const auto renewed=worker_.renew_idle_credit(credit_.route->generation,credit_.amount);
            if (!renewed || Clock::now()>=credit_.due) return false;
            credit_.reply=ctl::ack(*renewed,credit_.nonce);
        }
        return true;
    }

    bool pump_credit() {
        using F=worker::FrameKind;
        if (Clock::now()>=credit_.due) return false;
        if (!credit_.received || credit_.emitted==4) return true;
        if (credit_.reply.empty() && (!realize_credit() || Clock::now()>=credit_.due)) return false;
        if (credit_.reply.empty()) return true;
        auto send=[&](F kind,std::span<const std::uint8_t> body={}) {
            const auto result=socket_.queue({*credit_.route,worker::Direction::WorkerToHost,credit_.emitted,kind,body});
            if (result==worker::MuxResult::Accepted) ++credit_.emitted;
            return result==worker::MuxResult::Accepted || result==worker::MuxResult::Backpressure;
        };
        switch (credit_.emitted) {
        case 0: return send(F::Head,worker::encode_head({200,{},static_cast<std::int64_t>(credit_.reply.size())}));
        case 1: return send(F::BodyChunk,credit_.reply);
        case 2: return send(F::BodyEnd);
        case 3: return send(F::Done);
        default: return false;
        }
    }

    bool send_anchors(Clock::time_point cutoff) {
        std::uint64_t seed{};
        if (::getrandom(&seed,sizeof(seed),GRND_NONBLOCK)!=sizeof(seed)) return false;
        seed=(seed&0x00ff'ffff'ffff'ffffULL)+1;
        for (auto& token:bank_) token=seed++;
        bank_tail_=bank_.back();
        const auto now=worker::MuxClock::now();
        if (!now) return false;
        start_=*now;
        const auto bytes=worker::MuxClock::encode_anchor(bank_);
        std::size_t sent=0;
        while (sent<bytes.size() && Clock::now()<cutoff) {
            const auto n=::send(socket_.descriptor(),bytes.data()+sent,bytes.size()-sent,MSG_DONTWAIT|MSG_NOSIGNAL);
            if (n>0) { sent+=static_cast<std::size_t>(n); continue; }
            if (n<0 && errno==EINTR) continue;
            if (n>=0 || (errno!=EAGAIN && errno!=EWOULDBLOCK)) return false;
            pollfd await{socket_.descriptor(),POLLOUT,0};
            if (::poll(&await,1,1)<0 && errno!=EINTR) return false;
        }
        return sent==bytes.size();
    }

    worker::WorkerMuxSocket socket_;
    ReviewedScopedLookupWorker worker_;
    const reviewed_lookup_wire::Mode mode_;
    nvm::ReactorWakeup wake_{1};
    std::array<std::optional<worker::MuxKey>,2> keys_{};
    worker::MuxClock::Anchors bank_{};
    std::uint64_t start_=0,challenge_=0,challenged_gen_=0,bank_tail_=0;
    Clock::time_point challenge_due_{},challenge_at_{},soft_wall_{},hard_wall_{};
    CreditTurn credit_;
    std::size_t total_assigned_=0;
};

} // namespace neura::server
#endif
