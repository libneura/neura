#pragma once

#ifdef __linux__
#include "nvm/reactor_wakeup.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/reviewed_scoped_lookup_worker.hpp"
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

    PreparedReviewedLookupChild(int fd,std::shared_ptr<const nvr::Image> image,std::size_t request_limit,
                                reviewed_lookup_wire::Mode mode=reviewed_lookup_wire::Mode::Historical)
        : socket_(fd,worker::PeerRole::Worker,limits,packet_bytes,pump_bytes), worker_(std::move(image),mode), mode_(mode) {
        if (request_limit!=worker::MuxClock::anchor_count) throw std::invalid_argument("wrong reviewed V4 anchor count");
    }

    int wake_descriptor() const override { return wake_.watch().descriptor(); }

    void check_ready(Clock::time_point deadline) override {
        if (!worker_.prepare_until(deadline)) throw std::runtime_error("reviewed V4 exact App custody did not reach Ready");
    }

    bool run(Clock::time_point watchdog) override {
        using namespace std::chrono_literals;
        const auto cutoff=std::min(watchdog,Clock::now()+4s);
        if (!send_anchors(cutoff)) return false;
        while (Clock::now()<cutoff) {
            const auto read=socket_.read_once();
            if (read==worker::MuxIo::Closed) {
                // EOF alone isn't a graceful exit. Wire retirement and exact
                // App Completed(0) are separate required observations.
                return std::ranges::none_of(keys_,[](const auto& key){return key.has_value();}) &&
                    worker_.drain_idle_until(cutoff)==ReviewedScopedLookupApp::Drain::Completed;
            }
            if (bad(read)) return false;
            if (const auto key=socket_.received()) {
                const auto frame=socket_.pop(*key);
                if (!frame || !accept(*key,*frame,socket_.received_deadline())) return false;
            }
            if (!worker_.step()) return false;
            if (!socket_.writing() && worker_.pump([&](const worker::MuxPacket& p){return socket_.queue(p);})
                                      ==ReviewedScopedLookupWorker::Pump::Failed) return false;
            const auto wrote=socket_.write_once();
            if (bad(wrote)) return false;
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
        if (key.slot>=keys_.size()) return false;
        if (frame.kind!=worker::FrameKind::Assign) {
            // WorkerMuxSocket already validated NWM2 direction/key/sequence;
            // the reviewed ledger then validates each exact typed Call/Return.
            return !grant && keys_[key.slot]==key &&
                worker_.input({key,worker::Direction::HostToWorker,0,frame.kind,frame.body});
        }
        if (!grant || keys_[key.slot]) return false;
        const auto request=worker::decode_assign(frame.body);
        const auto before=Clock::now();
        const auto at=worker::MuxClock::now();
        if (!request || !at) return false;
        const auto due=worker::MuxClock::anchored_due(start_,*at,bank_,*grant);
        if (!due || *due<=*at || *due-*at>2'000'000'000ULL ||
            !worker_.assigned(key,*request,before+std::chrono::nanoseconds(*due-*at),
                reviewed_lookup_wire::uses_permit(mode_) ? grant->time_inode : 0)) return false;
        keys_[key.slot]=key;
        return true;
    }

    bool send_anchors(Clock::time_point cutoff) {
        std::uint64_t seed{};
        if (::getrandom(&seed,sizeof(seed),GRND_NONBLOCK)!=sizeof(seed)) return false;
        seed=(seed&0x00ff'ffff'ffff'ffffULL)+1;
        for (auto& token:bank_) token=seed++;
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
    std::uint64_t start_=0;
};

} // namespace neura::server
#endif
