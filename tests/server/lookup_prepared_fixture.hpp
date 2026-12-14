#pragma once

// Included only by the SQL-enabled SDK native qualification executable.
#include "server/prepared_mux_worker.hpp"
#include "server/worker_mux_socket.hpp"
#include "nvm/reactor_wakeup.hpp"
#include <poll.h>
#include <sys/random.h>
#include <unistd.h>

namespace neura::server::lookup_prepared_fixture {
namespace wire = scoped_lookup_wire;
namespace worker = neura::server::worker;
using namespace std::chrono_literals;
using Clock = ScopedLookupVm::Clock;
using worker::Direction;
using worker::FrameKind;
using worker::MuxKey;
inline constexpr std::size_t route_limit = 3;
inline constexpr worker::MuxLimits limits{2,2048,4096,8,16,1,256};
inline constexpr std::uint32_t marker_code = 0x4e535603;
inline constexpr unsigned marker_call = 1, lookup_call = 2;
inline constexpr std::size_t marker_bytes = 52;

inline void require(bool valid, const char* reason) {
    if (!valid) throw std::runtime_error(reason);
}
inline bool bad(worker::MuxIo io) {
    return io == worker::MuxIo::Protocol || io == worker::MuxIo::Error || io == worker::MuxIo::Closed;
}
inline void wait(int fd, short flags) {
    pollfd io{fd,flags,0};
    const auto ret = ::poll(&io,1,1);
    require(ret >= 0 || errno == EINTR,"lookup fixture poll failed");
}

class Pipe {
public:
    struct Incoming { MuxKey key; worker::Frame frame; std::optional<worker::MuxDeadline> deadline; };
    Pipe(int fd, worker::PeerRole owner, Clock::time_point until)
        : stream(fd,owner,limits,1024,11), bound(until), outbound(owner == worker::PeerRole::Host ?
                    Direction::HostToWorker : Direction::WorkerToHost) {}
    bool begin(MuxKey key) {
        if (active_ || key.slot!=0 || key.generation!=generation_+1 || key.generation>route_limit) return false;
        active_=key;
        sequence=0;
        return true;
    }
    MuxKey key() const {
        require(active_.has_value(),"lookup fixture route not active");
        return *active_;
    }
    bool retire() {
        if (!active_ || !stream.retire(*active_)) return false;
        generation_=active_->generation;
        active_.reset();
        return true;
    }
    std::optional<Incoming> next_assignment() {
        require(!active_,"lookup fixture old route still active");
        while (Clock::now() < bound) {
            const auto progress = stream.read_once();
            if (progress == worker::MuxIo::Closed) return {};
            require(!bad(progress),"lookup fixture assignment channel failed");
            if (const auto incoming = stream.received()) {
                auto frame=stream.pop(*incoming);
                require(frame && frame->kind==FrameKind::Assign && begin(*incoming),"lookup fixture invalid new generation");
                return Incoming{*incoming,std::move(*frame),stream.received_deadline()};
            }
            if (progress != worker::MuxIo::Progress) wait(stream.descriptor(),POLLIN);
        }
        throw std::runtime_error("lookup fixture next assignment deadline");
    }
    void send(FrameKind kind, std::span<const std::uint8_t> bytes = {},
              std::optional<worker::MuxDeadline> deadline = {}) {
        require(try_queue({key(),outbound,sequence,kind,bytes,deadline}) == worker::MuxResult::Accepted,
                "lookup fixture rejected local frame");
        flush();
    }
    worker::MuxResult try_queue(const worker::MuxPacket& packet) {
        if (!active_ || packet.key != *active_ || packet.sequence != sequence || packet.direction != outbound)
            return worker::MuxResult::Protocol;
        const auto queued = stream.queue(packet);
        if (queued == worker::MuxResult::Accepted) ++sequence;
        return queued;
    }
    void flush() {
        while (stream.writing() && Clock::now() < bound) {
            const auto progress = stream.write_once();
            require(!bad(progress), "lookup fixture channel write failed");
            if (progress != worker::MuxIo::Progress) wait(stream.descriptor(),POLLOUT);
        }
        require(!stream.writing(),"lookup fixture write deadline");
    }
    Incoming read(FrameKind kind, std::optional<FrameKind> alternate = {}) {
        while (Clock::now() < bound) {
            const auto progress = stream.read_once();
            require(!bad(progress), "lookup fixture channel read failed");
            if (const auto key = stream.received()) {
                auto frame = stream.pop(*key);
                require(*key==this->key() && frame && (frame->kind==kind || frame->kind==alternate), "lookup fixture unexpected inbound frame");
                return {*key,std::move(*frame),stream.received_deadline()};
            }
            if (progress != worker::MuxIo::Progress) wait(stream.descriptor(),POLLIN);
        }
        throw std::runtime_error("lookup fixture read deadline");
    }
    worker::WorkerMuxSocket stream;
    Clock::time_point bound;
    const Direction outbound;
    std::uint64_t sequence = 0;
private:
    std::optional<MuxKey> active_;
    std::uint64_t generation_ = 0;
};

inline std::vector<std::uint8_t> mark(const ScopedAppRegistry::Receipt& receipt) {
    const auto& key = receipt.request;
    const auto& owner = receipt.owner;
    return wire::prefix({marker_call,key.slot,key.domain,key.generation,owner.task,owner.scope,receipt.sequence},
                        marker_code,marker_bytes);
}
inline wire::Admission admission(const Pipe::Incoming& frame) {
    const std::span<const std::uint8_t> body(frame.frame.body);
    require(body.size()==marker_bytes && worker::mux::read_le(body.subspan(4,4))==marker_code,
            "lookup fixture admission marker was not versioned");
    const auto id = wire::identity(body.first<52>());
    require(id.call==marker_call && id.slot<ScopedLookupProfileV4::lanes && id.domain &&
            id.generation && id.task && id.scope, "lookup fixture invalid admitted identity");
    return {frame.key,lookup_call,id.slot,id.domain,id.generation,id.task,id.scope,id.sequence};
}

inline void write_test_bytes(Pipe& pipe,std::span<const std::uint8_t> bytes) {
    require(!pipe.stream.writing(),"fixture must not overtake a pending frame");
    std::size_t offset = 0;
    while (offset < bytes.size() && Clock::now() < pipe.bound) {
        const auto n = ::send(pipe.stream.descriptor(),bytes.data()+offset,bytes.size()-offset,MSG_DONTWAIT|MSG_NOSIGNAL);
        if (n > 0) { offset += static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        require(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),"lookup fixture exact byte write failed");
        wait(pipe.stream.descriptor(),POLLOUT);
    }
    require(offset==bytes.size(),"lookup fixture exact byte write deadline");
}

inline void send_anchors(Pipe& pipe, const worker::MuxClock::Anchors& bank) {
    write_test_bytes(pipe,worker::MuxClock::encode_anchor(bank));
}

} // namespace neura::server::lookup_prepared_fixture
