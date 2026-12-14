#pragma once

#include "lookup_prepared_fixture.hpp"
#include "server/scoped_stream_wire.hpp"

namespace neura::server::lookup_overlap_fixture {
using namespace lookup_prepared_fixture;
namespace stream_wire = neura::server::scoped_stream_wire;
using Lease=ScopedStreamLease;

class Channel {
public:
    Channel(int fd,worker::PeerRole side)
        : socket(fd,side,limits,1024,11),
          dir(side==worker::PeerRole::Host?Direction::HostToWorker:Direction::WorkerToHost) {}
    bool send(MuxKey key,FrameKind kind,std::span<const std::uint8_t> body={},
              std::optional<worker::MuxDeadline> deadline={}) {
        return queue({key,dir,sequence.at(key.slot),kind,body,deadline})==worker::MuxResult::Accepted;
    }
    worker::MuxResult queue(const worker::MuxPacket& p) {
        if (p.key.slot>=sequence.size() || p.key.generation!=1 || p.direction!=dir ||
            p.sequence!=sequence[p.key.slot]) return worker::MuxResult::Protocol;
        const auto queued=socket.queue(p);
        if (queued==worker::MuxResult::Accepted) ++sequence[p.key.slot];
        else require(queued==worker::MuxResult::Backpressure,"overlap invalid local frame");
        return queued;
    }
    std::optional<Pipe::Incoming> read() {
        const auto state=socket.read_once();
        if (state==worker::MuxIo::Closed) { eof=true; return {}; }
        require(!bad(state),"overlap socket inbound failure");
        if (const auto key=socket.received()) {
            auto frame=socket.pop(*key);
            require(frame && key->slot<sequence.size() && key->generation==1,"overlap invalid new route");
            return Pipe::Incoming{*key,std::move(*frame),socket.received_deadline()};
        }
        return {};
    }
    void write() { require(!bad(socket.write_once()),"overlap socket outbound failure"); }
    void idle() {
        wait(socket.descriptor(),static_cast<short>(POLLIN|(socket.writing()?POLLOUT:0)));
    }
    worker::WorkerMuxSocket socket;
    const Direction dir;
    std::array<std::uint64_t,2> sequence{};
    bool eof=false;
};

inline worker::MuxClock::Anchors anchors(Channel& channel,Clock::time_point until,std::uint64_t& sampled) {
    std::uint64_t seed{};
    require(::getrandom(&seed,sizeof(seed),GRND_NONBLOCK)==sizeof(seed),"overlap anchor entropy failed");
    worker::MuxClock::Anchors bank;
    seed=(seed&0x00ff'ffff'ffff'ffffULL)+1;
    for (auto& token:bank) token=seed++;
    const auto now=worker::MuxClock::now();
    require(now.has_value(),"overlap no monotonic sample");
    sampled=*now;
    const auto data=worker::MuxClock::encode_anchor(bank);
    std::size_t offset=0;
    while (offset<data.size() && Clock::now()<until) {
        const auto n=::send(channel.socket.descriptor(),data.data()+offset,data.size()-offset,MSG_DONTWAIT|MSG_NOSIGNAL);
        if (n>0) { offset+=static_cast<std::size_t>(n); continue; }
        if (n<0 && errno==EINTR) continue;
        require(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK),"overlap anchor write failed");
        wait(channel.socket.descriptor(),POLLOUT);
    }
    require(offset==data.size(),"overlap anchor write deadline");
    return bank;
}

} // namespace neura::server::lookup_overlap_fixture
