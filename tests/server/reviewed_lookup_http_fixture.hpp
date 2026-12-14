#pragma once
#include "server/reviewed_lookup_supervisor.hpp"

#include "server/reviewed_lookup_http.hpp"

#include <arpa/inet.h>
#include <charconv>
#include <sys/wait.h>

namespace neura::server::reviewed_lookup_http_test {
using Clock = ReviewedLookupHttp::Clock;
using namespace std::chrono_literals;

inline void require(bool yes,const char* text) {
    if (!yes) throw std::runtime_error(text);
}

class Client {
public:
    explicit Client(std::uint16_t port) {
        const auto descriptor=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
        require(descriptor>=0,"could not create private HTTP client");
        sockaddr_in ip{};
        ip.sin_family=AF_INET;
        ip.sin_port=htons(port);
        ip.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (::connect(descriptor,reinterpret_cast<sockaddr*>(&ip),sizeof(ip))!=0) {
            ::close(descriptor);
            throw std::runtime_error("could not connect private HTTP client");
        }
        fd_=descriptor;
    }
    Client(const Client&)=delete;
    Client& operator=(const Client&)=delete;
    ~Client() { close(); }

    void close() {
        if (fd_>=0) ::close(std::exchange(fd_,-1));
    }
    void reset() {
        const linger rst{1,0};
        require(::setsockopt(fd_,SOL_SOCKET,SO_LINGER,&rst,sizeof(rst))==0,"could not configure client reset");
        close();
    }
    void send(std::string_view target,std::string_view bytes,const std::string& authority) {
        require(buffer_.empty(),"test mixed real HTTP request lifetimes");
        auto wire="POST "+std::string(target)+" HTTP/1.1\r\nHost: "+authority+
            "\r\nContent-Length: "+std::to_string(bytes.size())+"\r\n\r\n"+std::string(bytes);
        auto remaining=std::string_view(wire);
        const auto end=Clock::now()+250ms;
        while (!remaining.empty() && Clock::now()<end) {
            const auto count=::send(fd_,remaining.data(),remaining.size(),MSG_DONTWAIT|MSG_NOSIGNAL);
            if (count>0) remaining.remove_prefix(static_cast<std::size_t>(count));
            else {
                require(count<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK),"real HTTP send failed");
                pollfd ready{fd_,POLLOUT,0};
                (void)::poll(&ready,1,1);
            }
        }
        require(remaining.empty(),"real HTTP request send timed out");
    }

    bool quiet() const {
        char one{};
        const auto seen=::recv(fd_,&one,1,MSG_DONTWAIT|MSG_PEEK);
        return seen<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR);
    }
    bool closed_without_bytes() const {
        char one{};
        const auto seen=::recv(fd_,&one,1,MSG_DONTWAIT);
        if (seen<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) return false;
        require(seen==0 && buffer_.empty(),"aborted HTTP route emitted bytes or did not cleanly close");
        return true;
    }

    std::optional<std::string> read(int expected) {
        std::array<char,256> buffer{};
        const auto n=::recv(fd_,buffer.data(),buffer.size(),MSG_DONTWAIT);
        if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return {};
        require(n>0 && static_cast<std::size_t>(n)<=1024-buffer_.size(),"real HTTP response was lost or exceeded bound");
        buffer_.append(buffer.data(),static_cast<std::size_t>(n));
        const auto split=buffer_.find("\r\n\r\n");
        if (split==std::string::npos) return {};
        const auto head=std::string_view(buffer_).substr(0,split);
        auto body=std::string_view(buffer_).substr(split+4);
        require(head.starts_with("HTTP/1.1 "+std::to_string(expected)+" "),"wrong real HTTP status");
        if (expected!=200) {
            require(head.find("\r\nContent-Length: 0")!=std::string::npos && body.empty(),
                    "linked HTTP refusal gained a body");
            buffer_.clear();
            return std::string{};
        }
        require(head.find("\r\nTransfer-Encoding: chunked")!=std::string::npos &&
                head.find("\r\nContent-Type: "+std::string(scoped_stream_wire::media))!=std::string::npos,
                "wrong real HTTP framing/media");
        std::string decoded;
        for (;;) {
            const auto stop=body.find("\r\n");
            if (stop==std::string_view::npos) return {};
            std::size_t chunk{};
            const auto n=std::from_chars(body.data(),body.data()+stop,chunk,16);
            require(stop && n.ec==std::errc{} && n.ptr==body.data()+stop && chunk<=256-decoded.size(),
                    "unbounded or malformed actual HTTP chunk");
            body.remove_prefix(stop+2);
            if (body.size()<chunk+2) return {};
            require(body.substr(chunk,2)=="\r\n","actual HTTP chunk has no terminator");
            if (!chunk) {
                require(body.size()==2,"response contained bytes from another request");
                buffer_.clear();
                return decoded;
            }
            decoded.append(body.substr(0,chunk));
            body.remove_prefix(chunk+2);
        }
    }

private:
    int fd_=-1;
    std::string buffer_;
};

inline void composed(const worker::PreparedMuxImage& image,std::string catalog,const std::string& pin,
                     std::uint64_t after_loss=0) {
    ReviewedLookupHttp service(image,std::move(catalog),pin,Clock::now()+1s);
    const auto pid=service.pid();
    const auto incarnation=service.incarnation();
    require(pid>0 && incarnation>after_loss,"reviewed App has no new authenticated incarnation before loopback bind");
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&]() {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "private HTTP transport was not accepted");
        return std::jthread([&,owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { service.serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+700ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"an originating HTTP owner failed");
            if (pump) require(service.tick() && service.wait_for_relay(),"private HTTP reactor failed");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client a(port);
    auto owner_a=accept();
    a.send("/?lookup",std::string_view("a\0z",3),authority);
    until([&]{return service.snapshot().relay.assigned==1;},"A was not assigned to the authenticated App");

    // Keep the real A wire generation live while a different real connection
    // posts then resets. Delay only host dispatch, not SQL or physical I/O.
    // This cancellation is before Assign and must spend no wire credit.
    {
        Client dropped(port);
        auto owner_drop=accept();
        dropped.send("/?lookup","r",authority);
        until([&]{return service.snapshot().posted==2;},"unassigned owner never posted",false);
        dropped.reset();
        until([&]{return service.snapshot().host.transports==1;},"reset owner retained its transport",false);
        owner_drop.join();
        require(service.tick(),"local reset damaged the live sibling");
        const auto still=service.snapshot();
        require(still.relay.anchors_committed==1 && still.relay.assigned==1 && still.locally_retired==1 &&
                service.pid()==pid && service.incarnation()==incarnation,
                "pre-Assign reset spent an anchor or cancelled the live sibling");
    }

    Client b(port);
    auto owner_b=accept();
    b.send("/?peer","de",authority);
    until([&]{return service.snapshot().posted==2;},"B never posted beside live A",false);
    std::optional<std::string> first,peer;
    bool overlapped=false;
    until([&]{
        const auto s=service.snapshot();
        overlapped |= s.relay.assigned==2 && s.host.transports==2;
        if (!first) first=a.read(200);
        if (!peer) peer=b.read(200);
        return first && peer && s.complete==2 && s.host.requests==0;
    },"two real HTTP responses failed to finish");
    require(overlapped &&
            ((*first=="/?lookup:11:3:219:value:-42|done" && *peer=="/?peer:12:2:201:no-lookup|done") ||
             (*first=="/?lookup:12:3:219:value:-42|done" && *peer=="/?peer:11:2:201:no-lookup|done")),
            "actual overlapping HTTP responses did not match separately routed App results");

    b.send("/?peer",std::string(65,'f'),authority); // same physical TCP owner, new request
    std::optional<std::string> successor;
    until([&]{
        if (!successor) successor=b.read(200);
        const auto s=service.snapshot();
        return successor && s.complete==3 && s.host.requests==0 && s.host.transports==2;
    },"same HTTP connection did not complete a third admitted scope");
    require(*successor=="/?peer:13:65:204:no-lookup|done" && service.pid()==pid &&
            service.incarnation()==incarnation,"HTTP successor started a new App/PID or lost persistent state");
    const auto settled=service.snapshot();
    require(!settled.posted && !settled.relay.reserved && !settled.relay.assigned &&
            settled.relay.anchors_committed==3 && !settled.physical_debt && settled.locally_retired==1,
            "actual HTTP completion retained a route, reservation or SQL debt");

    service.begin_drain();
    b.send("/?peer","refused",authority);
    std::optional<std::string> refusal;
    until([&]{
        if (!refusal) refusal=b.read(503);
        return refusal.has_value();
    },"drain did not refuse a next request on keep-alive",false);
    a.close();
    b.close();
    owner_a.request_stop();
    owner_b.request_stop();
    owner_a.join();
    owner_b.join();
    const auto end=service.snapshot();
    require(!failed_owner && !end.host.transports && !end.host.requests && end.host.drain_request_refusals==1 &&
            end.relay.anchors_committed==3 && service.reap_drained(Clock::now()+500ms) && service.pid()<0 &&
            ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
            "private HTTP drain retained an owner or did not reap exact Completed(0) App");
}

inline void assigned_owner_loss(ReviewedLookupHttp& service,auto read_held,auto release,unsigned (*reads)()) {
    const auto pid=service.pid();
    const auto incarnation=service.incarnation();
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&]() {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "loss test did not accept a loopback connection");
        return std::jthread([&,owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { service.serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+450ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"loss fixture origin worker failed unexpectedly");
            if (pump) require(service.tick() && service.wait_for_relay(),"host relay failed before assigned reset");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client b(port);
    auto owner_b=accept();
    b.send("/?lookup","b",authority);
    until([&]{return read_held() && service.snapshot().physical_debt;},
          "live B did not retain an actual host-only SQLite operation before reset");
    const auto before=service.snapshot();
    require(pid>0 && incarnation && before.relay.assigned==1 && before.relay.bound==1 &&
            before.relay.anchors_committed==1 && !before.writer_ops && reads()==1 && b.quiet(),
            "the pending SQL owner already spent a writer or lost its exact custody");

    Client a(port);
    auto owner_a=accept();
    a.send("/?peer","a",authority);
    until([&]{return service.snapshot().relay.assigned==2;},"A never got an actual Assign");
    const auto crossing=service.snapshot();
    require(crossing.relay.bound==1 && crossing.relay.anchors_committed==2 &&
            crossing.host.requests==2 && crossing.physical_debt && !crossing.writer_ops && a.quiet() && b.quiet(),
            "A passed the supported pre-writer lookup boundary before its actual reset");
    // Pause only host dispatch at the checked local Assign commitment
    // boundary. Real TCP reset unwinds exactly the assigned A owner.
    a.reset();
    until([&]{return service.snapshot().host.requests==1;},"TCP reset did not unwind original assigned A",false);
    owner_a.join();
    require(!service.tick(),"crossed cancellation pretended to be ordinary isolated success");
    const auto failed=service.snapshot();
    require(failed.cause==ReviewedLookupHttp::Failure::UnsupportedAssignedLoss &&
            failed.lost_assigned==2 && failed.lost_unbound==1 && !failed.locally_retired &&
            !failed.posted && !failed.relay.assigned && !failed.relay.reserved &&
            failed.relay.anchors_committed==2 && !failed.complete && !failed.writer_ops &&
            service.pid()<0 && service.incarnation()==incarnation && failed.physical_debt &&
            ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
            "unsupported route did not reap before discarding both exact assignments and retaining physical debt");
    // B's live TCP peer sees a close without headers, not an invented
    // fallback status, writer Finish, or retry in a replacement process.
    until([&]{return b.closed_without_bytes();},"surviving TCP peer saw fake response or no close",false);
    owner_b.join();

    const auto physical=service.physical_tail_watch();
    release();
    std::optional<private_lookup::Route> retired;
    until([&]{
        pollfd ready{physical.descriptor(),POLLIN,0};
        if (::poll(&ready,1,0)<=0) return false;
        retired=service.take_physical_tail();
        return retired.has_value();
    },"reaped App did not retire its real SQLite physical ticket",false);
    const auto terminal=service.snapshot();
    require(retired && retired->process==incarnation && retired->slot==0 && retired->generation==1 &&
            retired->task && retired->scope && !service.take_physical_tail() &&
            !terminal.physical_debt && !terminal.host.requests && !terminal.host.transports && reads()==1 &&
            !service.tick() && !service.reap_drained(Clock::now()+20ms) && !failed_owner,
            "faulted worker reused old provider or writer authority");
}


inline void ingress_abort_contract() {
    namespace wire=reviewed_lookup_wire;
    using F=worker::FrameKind;
    using D=worker::Direction;
    wire::Routes routes(wire::Mode::PreReceiveAbort);
    const worker::MuxKey a{0,1};
    const auto now=Clock::now();
    require(routes.begin(a,now+1s,5,now),"could not admit exact abort ledger row");
    const auto call=wire::credit::encode_credit({1,0,5});
    const auto fence=worker::encode_head({499,{},0});
    const auto good_head=worker::encode_head({200,{},0});
    const auto frame=[&](D direction,F kind,std::span<const std::uint8_t> data={}) {
        return routes.observe({a,direction,0,kind,data},now);
    };
    require(!routes.enqueue({a,D::HostToWorker,1,F::Cancel,{}},now,
                [](const auto&){return false;}) && !routes.snapshot(a)->stopped,
            "backpressured Cancel committed state");
    require(frame(D::HostToWorker,F::Cancel) && !frame(D::HostToWorker,F::BodyEnd) &&
            !routes.enqueue({a,D::WorkerToHost,0,F::Call,call},now,[](const auto&){return true;}) &&
            frame(D::WorkerToHost,F::Call,call) && !frame(D::HostToWorker,F::Return,call) && !frame(D::WorkerToHost,F::Call,call) &&
            !frame(D::WorkerToHost,F::Head,good_head) && frame(D::WorkerToHost,F::Head,fence) &&
            !frame(D::WorkerToHost,F::Call,call) && !frame(D::HostToWorker,F::BodyEnd) &&
            frame(D::HostToWorker,F::Return,call) && !frame(D::HostToWorker,F::Return,call) &&
            !frame(D::HostToWorker,F::BodyChunk,std::array<std::uint8_t,1>{0}) &&
            frame(D::HostToWorker,F::BodyEnd) && frame(D::WorkerToHost,F::BodyEnd) &&
            frame(D::WorkerToHost,F::Done) && routes.retire(a,[](auto){return true;}),
            "abort fence, single crossed credit or bounded terminal order failed");
    require(routes.begin({0,2},now+1s,5,now) && !frame(D::WorkerToHost,F::Call,call) &&
            !frame(D::WorkerToHost,F::Head,fence),
            "old generation was accepted into a replacement route");
    wire::Routes historical;
    require(historical.begin(a,now+1s,5,now) &&
            historical.observe({a,D::HostToWorker,1,F::Cancel,{}},now) &&
            !historical.observe({a,D::WorkerToHost,0,F::Head,fence},now),
            "historical wire ledger accepted the new early-abort fence");
}

inline void ingress_owner_abort(ReviewedLookupHttp& service,auto read_held,auto release,unsigned (*reads)()) {
    ingress_abort_contract();
    const auto pid=service.pid();
    const auto incarnation=service.incarnation();
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&]() {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "pre-Receive abort could not accept an HTTP connection");
        return std::jthread([&,owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { service.serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+450ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"an originating HTTP owner failed");
            if (pump) require(service.tick() && service.wait_for_relay(),"pre-Receive abort poisoned authenticated worker");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client b(port);
    auto owner_b=accept();
    b.send("/?lookup","b",authority);
    until([&]{return read_held() && service.snapshot().physical_debt;},
          "actual B did not retain its SQL operation");
    require(reads()==1 && b.quiet(),"B crossed its deliberate physical SQL wait");

    Client a(port);
    auto owner_a=accept();
    a.send("/?peer","a",authority);
    until([&]{return service.snapshot().relay.assigned==2;},"A never committed Assign");
    const auto before=service.snapshot();
    require(before.relay.bound==1 && before.relay.anchors_committed==2 && before.host.requests==2 &&
            before.physical_debt && !before.writer_ops && a.quiet(),
            "A was not on the exact assigned, pre-Receive boundary");
    a.reset();
    until([&]{return service.snapshot().host.requests==1;},"actual A reset did not detach its owner",false);
    owner_a.join();
    until([&]{return service.snapshot().aborted_before_receive==1;},"no exact typed abort retirement");
    const auto after=service.snapshot();
    require(!after.failed && !after.lost_assigned && !after.locally_retired &&
            !after.writer_ops && after.relay.assigned==1 && after.relay.bound==1 && after.relay.anchors_committed==2 &&
            after.relay.settled_abort_credits==1 && after.posted==1 && after.physical_debt &&
            service.pid()==pid && service.incarnation()==incarnation && b.quiet(),
            "A early abort woke a VM, lost a credit or damaged the admitted sibling");

    // B still owns its original route and one actual SQL ticket. As
    // there are exactly two worker slots, C must use A's retired slot
    // at its next validated generation, not start another process.
    Client c(port);
    auto owner_c=accept();
    c.send("/?peer","de",authority);
    std::optional<std::string> peer,lookup;
    until([&]{
        if (!peer) peer=c.read(200);
        const auto state=service.snapshot();
        return peer && state.complete==1 && state.host.requests==1;
    },"real C successor did not finish before releasing B");
    const auto held=service.snapshot();
    require(*peer=="/?peer:11:2:201:no-lookup|done" && held.physical_debt &&
            held.relay.anchors_committed==3 && held.relay.assigned==1 && held.writer_ops==4 &&
            service.pid()==pid && service.incarnation()==incarnation && b.quiet(),
            "C did not reuse clean generation or A ran application initialization");
    release();
    until([&]{
        if (!lookup) lookup=b.read(200);
        const auto state=service.snapshot();
        return lookup && state.complete==2 && !state.host.requests;
    },"original B did not finish after its physical release");
    require(*lookup=="/?lookup:12:1:98:value:-42|done" && reads()==1 && service.pid()==pid &&
            service.incarnation()==incarnation,"original sibling changed or received another route's response");
    b.close();c.close();
    owner_b.request_stop();owner_c.request_stop();
    owner_b.join();owner_c.join();
    service.begin_drain();
    const auto finished=service.snapshot();
    require(!failed_owner && !finished.physical_debt && !finished.posted &&
            !finished.relay.assigned && !finished.relay.reserved && !finished.host.transports && !finished.host.requests &&
            finished.relay.anchors_committed==3 && finished.aborted_before_receive==1 && finished.writer_ops==8 &&
            service.reap_drained(Clock::now()+500ms) && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
            "negotiated abort left child or provider debt after structured drain");
}

inline void controlled_permit_contract() {
    namespace wire=reviewed_lookup_wire;
    using D=worker::Direction;
    using F=worker::FrameKind;
    using K=wire::PermitKind;
    const auto now=Clock::now();
    const auto preamble=[&](wire::Routes& ledger,worker::MuxKey key,std::uint64_t nonce) {
        const auto credit=wire::credit::encode_credit({1,0,1});
        return ledger.begin(key,now+1s,1,now,nonce) &&
               ledger.observe({key,D::WorkerToHost,0,F::Call,credit},now) &&
               ledger.observe({key,D::HostToWorker,0,F::Return,credit},now) &&
               ledger.observe({key,D::HostToWorker,0,F::BodyChunk,std::array<std::uint8_t,1>{1}},now) &&
               ledger.observe({key,D::HostToWorker,0,F::BodyEnd,{}},now);
    };
    const worker::MuxKey a{0,1}, c{0,2};
    const wire::PermitMessage marker{K::Marker,{2,0,7,1,14,21,3},2,1001,0,a};
    const auto mark=wire::encode_permit(marker);
    const auto allow=wire::encode_permit(wire::permit_as(marker,K::Grant,2));
    const auto deny=wire::encode_permit(wire::permit_as(marker,K::Abort,2));
    const auto settled=wire::encode_permit(wire::permit_as(marker,K::Settled,3));
    const auto ack=wire::encode_permit(wire::permit_as(marker,K::Ack,3));
    const auto inert=worker::encode_head({wire::abort_envelope_status,{},0});
    wire::Routes history;
    require(preamble(history,a,0) && !history.observe({a,D::WorkerToHost,0,F::Call,mark},now),
            "old role accepted controlled Permit marker");
    wire::Routes permit(wire::Mode::ControlledPermit);
    require(preamble(permit,a,1001) && permit.observe({a,D::WorkerToHost,0,F::Call,mark},now),
            "exact controlled Permit marker was not registered");
    const auto parked=permit.snapshot(a);
    require(parked && !permit.enqueue({a,D::HostToWorker,0,F::Return,allow},now,[](const auto&){return false;}) &&
            permit.snapshot(a)==parked && !permit.observe({a,D::WorkerToHost,0,F::Head,inert},now) &&
            !permit.observe({a,D::HostToWorker,0,F::Return,deny},now+1s) &&
            permit.observe({a,D::HostToWorker,0,F::Return,deny},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,allow},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,deny},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,ack},now) &&
            permit.observe({a,D::WorkerToHost,1,F::Call,settled},now),
            "failed queue changed disposition or invalid frame became authority");
    auto wrong=wire::permit_as(marker,K::Ack,3); wrong.nonce++;
    auto wrong_task=wrong; wrong_task.nonce=marker.nonce; wrong_task.permit.task++;
    auto wrong_sequence=wrong_task; wrong_sequence.permit.task=marker.permit.task; wrong_sequence.receive_sequence++;
    require(!permit.observe({a,D::HostToWorker,1,F::Return,wire::encode_permit(wrong)},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,wire::encode_permit(wrong_task)},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,wire::encode_permit(wrong_sequence)},now) &&
            !permit.observe({a,D::WorkerToHost,0,F::Head,inert},now) &&
            permit.observe({a,D::HostToWorker,1,F::Return,ack},now) &&
            !permit.observe({a,D::HostToWorker,1,F::Return,ack},now) &&
            permit.observe({a,D::WorkerToHost,0,F::Head,inert},now) &&
            permit.observe({a,D::WorkerToHost,0,F::BodyEnd,{}},now) &&
            permit.observe({a,D::WorkerToHost,0,F::Done,{}},now) && permit.retire(a,[](auto){return true;}),
            "old/wrong terminal ACK authorized structural closure");
    require(preamble(permit,c,1002) && !permit.observe({a,D::HostToWorker,1,F::Return,ack},now) &&
            !permit.observe({c,D::HostToWorker,1,F::Return,ack},now) &&
            !permit.observe({c,D::WorkerToHost,1,F::Call,mark},now),
            "stale Permit route changed fresh generation");
    auto fresh=marker; fresh.outer=c; fresh.nonce=1002; fresh.permit.generation=2;
    require(permit.observe({c,D::WorkerToHost,0,F::Call,wire::encode_permit(fresh)},now) &&
            !permit.observe({c,D::HostToWorker,1,F::Return,ack},now) &&
            permit.observe({c,D::HostToWorker,1,F::Return,wire::encode_permit(wire::permit_as(fresh,K::Grant,2))},now) &&
            !permit.observe({c,D::HostToWorker,1,F::Return,wire::encode_permit(wire::permit_as(fresh,K::Abort,2))},now),
            "fresh Grant could be overwritten or stale Ack accepted");
}

inline void controlled_owner_abort(ReviewedLookupHttp& service,auto read_held,auto release,unsigned (*reads)(),
                                   auto hold,auto probe,bool queued_grant) {
    controlled_permit_contract();
    const auto pid=service.pid();
    const auto incarnation=service.incarnation();
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&]() {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "controlled Permit could not accept an HTTP connection");
        return std::jthread([&,owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { service.serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+450ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"an originating HTTP owner failed");
            if (pump) require(service.tick() && service.wait_for_relay(),"controlled Permit poisoned authenticated worker");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client b(port);
    auto owner_b=accept();
    b.send("/?lookup","b",authority);
    until([&]{return read_held() && service.snapshot().physical_debt;},
          "actual B did not retain its SQL operation");
    require(reads()==1 && b.quiet(),"B crossed its deliberate physical SQL wait");

    hold(service,std::optional<std::uint32_t>{1},queued_grant);
    Client a(port);
    auto owner_a=accept();
    a.send("/?lookup","a",authority);
    until([&]{
        const auto [key,parked,committed]=probe(service);
        return key && (queued_grant ? committed : parked);
    },"A did not reach the selected real Permit boundary");
    const auto a_key=std::get<0>(probe(service));
    const auto before=service.snapshot();
    require(a_key && a_key->generation==1 && a_key->slot==1 &&
            before.relay.bound==(queued_grant?2u:1u) && before.relay.anchors_committed==2 &&
            before.host.requests==2 && before.physical_debt && !before.writer_ops && a.quiet() && reads()==1,
            "A did not reach real parked Permit custody with untouched SQLite/writer");
    a.reset();
    until([&]{return service.snapshot().host.requests==1;},"actual A reset did not detach its owner",false);
    owner_a.join();
    if (queued_grant) {
        require(std::get<2>(probe(service)) && !service.tick(),"queued Grant was retracted rather than failing closed");
        const auto failed=service.snapshot();
        require(failed.failed && failed.cause==ReviewedLookupHttp::Failure::UnsupportedAssignedLoss &&
                failed.lost_assigned==2 && !failed.aborted_at_permit && !failed.writer_ops &&
                failed.physical_debt && reads()==1 && service.pid()<0 &&
                ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
                "queued Grant failure forged a reply, leaked a child or repaid B's physical debt");
        b.close();
        owner_b.request_stop();
        owner_b.join();
        release();
        bool retired=false;
        until([&]{
            if (const auto receipt=service.take_physical_tail()) {
                require(receipt->generation==1 && receipt->slot==0 && !retired,"wrong B physical retirement");
                retired=true;
            }
            return retired && !service.snapshot().physical_debt;
        },"expected real B physical retirement after fallback",false);
        require(!failed_owner && !service.take_physical_tail() && !service.tick() &&
                !service.reap_drained(Clock::now()+20ms),"poisoned role admitted or replayed old work");
        return;
    }
    until([&]{return service.snapshot().aborted_at_permit==1;},"no real scoped Abort retirement");
    const auto after=service.snapshot();
    require(!after.failed && !after.lost_assigned && !after.locally_retired && !after.aborted_before_receive &&
            !after.writer_ops && after.relay.assigned==1 && after.relay.bound==1 && after.relay.anchors_committed==2 &&
            !after.relay.settled_abort_credits && after.posted==1 && after.physical_debt && reads()==1 &&
            service.pid()==pid && service.incarnation()==incarnation && b.quiet(),
            "A Permit Abort authorized a provider/writer or damaged the live B");
    hold(service,std::optional<std::uint32_t>{},false);

    // B still owns its original route and one actual SQL ticket. As
    // there are exactly two worker slots, C must use A's retired slot
    // at its next validated generation, not start another process.
    Client c(port);
    auto owner_c=accept();
    c.send("/?peer","de",authority);
    std::optional<std::string> peer,lookup;
    bool reused=false;
    until([&]{
        const auto key=std::get<0>(probe(service));
        if (key) {
            require(key->slot==a_key->slot && key->generation==a_key->generation+1,"C did not reuse only A generation");
            reused=true;
        }
        if (!peer) peer=c.read(200);
        const auto state=service.snapshot();
        return peer && state.complete==1 && state.host.requests==1;
    },"real C successor did not finish before releasing B");
    const auto held=service.snapshot();
    require(reused && *peer=="/?peer:11:2:201:no-lookup|done" && held.physical_debt &&
            held.relay.anchors_committed==3 && held.relay.assigned==1 && held.writer_ops==4 &&
            service.pid()==pid && service.incarnation()==incarnation && b.quiet(),
            "C did not reuse clean generation or A consumed guest state after Permit");
    release();
    until([&]{
        if (!lookup) lookup=b.read(200);
        const auto state=service.snapshot();
        return lookup && state.complete==2 && !state.host.requests;
    },"original B did not finish after its physical release");
    require(*lookup=="/?lookup:12:1:98:value:-42|done" && reads()==1 && service.pid()==pid &&
            service.incarnation()==incarnation,"original sibling changed or received another route's response");
    b.close();c.close();
    owner_b.request_stop();owner_c.request_stop();
    owner_b.join();owner_c.join();
    service.begin_drain();
    const auto finished=service.snapshot();
    require(!failed_owner && !finished.physical_debt && !finished.posted &&
            !finished.relay.assigned && !finished.relay.reserved && !finished.host.transports && !finished.host.requests &&
            finished.relay.anchors_committed==3 && finished.aborted_at_permit==1 && finished.writer_ops==8 &&
            service.reap_drained(Clock::now()+500ms) && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
            "negotiated abort left child or provider debt after structured drain");
}

inline void capacity_wire_contract() {
    namespace wire=reviewed_lookup_wire;
    using F=worker::FrameKind;
    using D=worker::Direction;
    using K=wire::CapacityKind;
    const auto now=Clock::now();
    const worker::MuxKey a{0,1}, newer{0,2};
    const auto bytes=wire::credit::encode_credit({1,0,1});
    const auto setup=[&](wire::Routes& wire,worker::MuxKey key,std::uint64_t token) {
        return wire.begin(key,now+1s,1,now,token) &&
               wire.observe({key,D::WorkerToHost,0,F::Call,bytes},now) &&
               wire.observe({key,D::HostToWorker,0,F::Return,bytes},now) &&
               wire.observe({key,D::HostToWorker,0,F::BodyChunk,std::array<std::uint8_t,1>{42}},now) &&
               wire.observe({key,D::HostToWorker,0,F::BodyEnd,{}},now);
    };
    const wire::CapacityMessage refused{K::Refused,{2,0,7,1,4,5,0},101,a};
    auto ack=refused;
    ack.kind=K::Ack;
    const auto refusal=wire::encode_capacity(refused);
    const auto ack_bytes=wire::encode_capacity(ack);
    const auto inert=worker::encode_head({wire::abort_envelope_status,{},0});
    wire::Routes old(wire::Mode::ControlledPermit);
    require(setup(old,a,101) && !old.observe({a,D::WorkerToHost,0,F::Call,refusal},now),
            "old controlled Permit role accepted distinct capacity refusal");
    wire::Routes routes(wire::Mode::EscrowCapacity);
    require(setup(routes,a,101) && !routes.observe({a,D::HostToWorker,0,F::Return,ack_bytes},now) &&
            routes.observe({a,D::WorkerToHost,0,F::Call,refusal},now),
            "capacity requires real typed Call before Ack");
    const auto pending=routes.snapshot(a);
    auto wrong=ack; ++wrong.attempted_receive.sequence;
    auto stale=ack; ++stale.nonce;
    const wire::PermitMessage unrelated{wire::PermitKind::Grant,{2,0,7,1,4,5,1},2,101,0,a};
    require(pending && pending->waiting && pending->stopped &&
            !routes.enqueue({a,D::HostToWorker,0,F::Return,ack_bytes},now,[](const auto&){return false;}) &&
            routes.snapshot(a)==pending &&
            !routes.observe({a,D::WorkerToHost,0,F::Head,inert},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,wire::encode_permit(unrelated)},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,wire::encode_capacity(wrong)},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,wire::encode_capacity(stale)},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,ack_bytes},now+1s) &&
            routes.observe({a,D::HostToWorker,0,F::Return,ack_bytes},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,ack_bytes},now) &&
            routes.observe({a,D::WorkerToHost,0,F::Head,inert},now) &&
            routes.observe({a,D::WorkerToHost,0,F::BodyEnd,{}},now) &&
            routes.observe({a,D::WorkerToHost,0,F::Done,{}},now) && routes.retire(a,[](auto){return true;}),
            "capacity backpressure/mismatched Ack forged framing or altered the deadline");
    auto next=refused; next.outer=newer; next.nonce=102; next.attempted_receive.generation=2;
    require(setup(routes,newer,102) && routes.observe({newer,D::WorkerToHost,0,F::Call,wire::encode_capacity(next)},now) &&
            !routes.observe({a,D::HostToWorker,0,F::Return,ack_bytes},now) &&
            !routes.observe({newer,D::HostToWorker,0,F::Return,ack_bytes},now),
            "stale capacity receipt retired a fresh exact route");
}

inline void capacity_owner_refusal(ReviewedLookupHttp& service,auto read_held,auto release,unsigned (*reads)(),auto pause_ack) {
    capacity_wire_contract();
    const auto pid=service.pid();
    const auto incarnation=service.incarnation();
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&]() {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "escrow Capacity could not accept an HTTP connection");
        return std::jthread([&,owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { service.serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+450ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"an originating HTTP owner failed");
            if (pump) require(service.tick() && service.wait_for_relay(),"escrow Capacity poisoned authenticated worker");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client b(port);
    auto owner_b=accept();
    b.send("/?lookup","b",authority);
    until([&]{return read_held() && service.snapshot().physical_debt;},
          "exact capacity B did not hold actual pinned SQLite work");
    require(reads()==1 && b.quiet(),"B unexpectedly crossed its physical hold");

    pause_ack(service,true);
    Client a(port);
    auto owner_a=accept();
    a.send("/?lookup","a",authority);
    until([&]{return service.snapshot().relay.capacity_pending==1;},"A did not publish a real typed denial after input");
    const auto pending=service.snapshot();
    require(pending.posted==2 && pending.host.requests==2 && pending.relay.assigned==2 &&
            pending.relay.bound==1 && pending.relay.anchors_committed==2 &&
            !pending.relay.capacity_acks && !pending.capacity_refusals && !pending.writer_ops &&
            pending.physical_debt && reads()==1 && a.quiet() && b.quiet(),
            "capacity denial fabricated Grant/output or prematurely retired an owner");
    pause_ack(service,false);
    until([&]{return service.snapshot().capacity_refusals==1 && a.closed_without_bytes();},
          "A exact Ack/Done did not close the original TCP owner without output");
    owner_a.join();
    const auto refused=service.snapshot();
    require(refused.relay.capacity_acks==1 && !refused.relay.capacity_pending &&
            !refused.failed && !refused.lost_assigned && !refused.writer_ops &&
            refused.relay.assigned==1 && refused.relay.bound==1 && refused.host.requests==1 &&
            refused.posted==1 && refused.physical_debt && reads()==1 && b.quiet() &&
            service.pid()==pid && service.incarnation()==incarnation,
            "typed denial lost same child, released B debt, or published client output");

    // B still owns the sole physical lookup. A's slot must accept a new
    // generation, but a second full VM allowance still cannot be minted.
    {
        Client second(port);
        auto owner_second=accept();
        second.send("/?lookup","y",authority);
        until([&]{return service.snapshot().capacity_refusals==2 && second.closed_without_bytes();},
              "recycled A slot did not produce its own new closure");
        owner_second.join();
    }
    require(service.snapshot().relay.capacity_acks==2 && service.snapshot().physical_debt &&
            !service.snapshot().writer_ops && reads()==1,"fresh refusal replayed old receipt or consumed the B job");
    release();
    std::optional<std::string> lookup,peer;
    until([&]{
        if (!lookup) lookup=b.read(200);
        const auto state=service.snapshot();
        return lookup && state.complete==1 && !state.physical_debt && !state.host.requests;
    },"real B did not flush its signed output and retire physical debt");
    require(*lookup=="/?lookup:11:1:98:value:-42|done" && reads()==1 && service.pid()==pid,
            "rejected input mutated the actual App or B's exact bytes");
    // A real later completion on the same incarnation proves healthy
    // admission after B's canonical scope closure, not a fresh App launch.
    b.send("/?peer","de",authority);
    until([&]{
        if (!peer) peer=b.read(200);
        return peer && service.snapshot().complete==2 && !service.snapshot().host.requests;
    },"later C could not use the genuinely unused bounded escrow");
    require(*peer=="/?peer:12:2:201:no-lookup|done" && service.pid()==pid && service.incarnation()==incarnation,
            "later real writer did not preserve same-App state");
    b.close();
    owner_b.request_stop();
    owner_b.join();
    service.begin_drain();
    const auto end=service.snapshot();
    require(!failed_owner && !end.physical_debt && !end.posted && !end.relay.assigned && !end.relay.reserved &&
            !end.host.transports && !end.host.requests && end.relay.anchors_committed==4 &&
            end.capacity_refusals==2 && end.relay.capacity_acks==2 && end.writer_ops==8 &&
            service.reap_drained(Clock::now()+500ms) && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
            "authenticated capacity closure leaked a worker, writer or route");
}

inline void supervised_physical_debt(ReviewedLookupSupervisor& supervisor,auto read_held,auto release,unsigned (*reads)()) {
    auto old=supervisor.start(Clock::now()+1s);
    require(old && !supervisor.start(Clock::now()+1s),"supervisor did not enforce one running child");
    const auto pid=old->pid();
    const auto incarnation=old->incarnation();
    const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
    http::ListenerLimits bounds;
    bounds.connections=2;
    bounds.http.http2={false,false,1};
    bounds.http.head_timeout=1200ms;
    bounds.http.request_timeout=1700ms;
    bounds.http.body_idle_timeout=1200ms;
    bounds.http.min_body_rate=0;
    bounds.http.request={1024,256};
    bounds.http.response_bytes=512;
    http::ListenerSet listener(std::span(&endpoint,1),bounds);
    const auto port=listener.endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    std::atomic<bool> failed_owner=false;
    auto accept=[&](std::shared_ptr<ReviewedLookupHttp> target) {
        auto socket=listener.accept_until(Clock::now()+250ms);
        require(socket.status==http::AcceptStatus::Accepted && socket.connection.has_value(),
                "loss test did not accept a loopback connection");
        return std::jthread([&,target=std::move(target),owned=std::move(*socket.connection)](std::stop_token stop) mutable {
            try { target->serve(std::move(owned),authority,stop); }
            catch (...) { failed_owner=true; }
        });
    };
    auto until=[&](const auto& service,auto condition,const char* message,bool pump=true) {
        const auto cutoff=Clock::now()+450ms;
        while (Clock::now()<cutoff) {
            if (condition()) return;
            require(!failed_owner,"loss fixture origin worker failed unexpectedly");
            if (pump) require(service->tick() && service->wait_for_relay(),"host relay failed before assigned reset");
            else std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error(message);
    };
    Client b(port);
    auto owner_b=accept(old);
    b.send("/?lookup","b",authority);
    until(old,[&]{return read_held() && supervisor.snapshot().blocking_retained==1;},
          "old SQLite operation did not hold the supervisor lease");
    const auto retained=supervisor.snapshot();
    require(retained.active==incarnation && !retained.retired && !retained.blocking_reserved &&
            retained.provider_retained==1 && reads()==1 && b.quiet(),
            "old physical job not charged under exact incarnation");
    Client a(port);
    auto owner_a=accept(old);
    a.send("/?peer","a",authority);
    until(old,[&]{return old->snapshot().relay.assigned==2;},"old A did not commit its outer Assign");
    require(old->snapshot().relay.bound==1 && a.quiet(),"old A crossed beyond exact unsupported loss cut");
    a.reset();
    until(old,[&]{return old->snapshot().host.requests==1;},"old A owner did not retire",false);
    owner_a.join();
    require(!old->tick(),"old unsupported loss did not fail closed");
    until(old,[&]{return b.closed_without_bytes();},"old B had output or no close after reap",false);
    owner_b.join();
    require(old->pid()<0 && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD &&
            old->snapshot().lost_assigned==2 && !old->snapshot().writer_ops &&
            !supervisor.retire_failed(incarnation+1) && supervisor.retire_failed(incarnation) &&
            !supervisor.retire_failed(incarnation),"incorrect supervised old process retirement");
    old.reset(); // No caller is needed to keep the dead child's physical tail charged.
    require(supervisor.snapshot().retired==incarnation && !supervisor.snapshot().active &&
            supervisor.snapshot().blocking_retained==1 && !supervisor.collect_retired(incarnation),
            "exact process reap or loss of caller refunded the SQLite slot");

    auto fresh=supervisor.start(Clock::now()+1s);
    require(fresh && fresh->pid()>0 && fresh->incarnation()>incarnation && !supervisor.start(Clock::now()+1s) &&
            supervisor.snapshot().retired==incarnation && supervisor.snapshot().blocking_retained==1,
            "replacement did not preserve one live child plus one exact reaped tail");
    const auto fresh_pid=fresh->pid();
    Client c(port);
    auto owner_c=accept(fresh);
    c.send("/?lookup","c",authority);
    std::optional<std::string> busy;
    until(fresh,[&]{
        if (!busy) busy=c.read(200);
        return busy && fresh->snapshot().complete==1 && !fresh->snapshot().host.requests;
    },"fresh child did not return its own actual Busy result");
    const auto held=supervisor.snapshot();
    require(*busy=="/?lookup:11:1:99:error:17|done" && reads()==1 && held.active==fresh->incarnation() &&
            held.retired==incarnation && held.blocking_retained==1 && held.provider_retained==1 &&
            !held.blocking_reserved && !fresh->snapshot().physical_debt &&
            !supervisor.collect_retired(fresh->incarnation()),
            "fresh route stole old physical credit or consumed stale output");

    release();
    std::optional<private_lookup::Route> receipt;
    until(fresh,[&]{
        receipt=supervisor.collect_retired(incarnation);
        return receipt.has_value();
    },"supervisor did not see exact old physical completion",false);
    require(receipt->process==incarnation && receipt->slot==0 && receipt->generation==1 &&
            receipt->task && receipt->scope && !supervisor.collect_retired(incarnation) &&
            !supervisor.snapshot().retired && !supervisor.snapshot().blocking_retained,
            "old physical credit did not retire exactly once");
    c.send("/?lookup","d",authority);
    std::optional<std::string> answer;
    until(fresh,[&]{
        if (!answer) answer=c.read(200);
        return answer && fresh->snapshot().complete==2 && !fresh->snapshot().host.requests;
    },"replacement could not use repaid capacity for its actual signed result");
    require(*answer=="/?lookup:12:1:100:value:-42|done" && reads()==2 && fresh->pid()==fresh_pid &&
            fresh->snapshot().relay.anchors_committed==2 && fresh->snapshot().writer_ops==8 &&
            !supervisor.snapshot().blocking_retained && !supervisor.snapshot().provider_retained,
            "replacement replayed old work, lost its own App state or leaked the physical budget");
    c.close();
    owner_c.request_stop();
    owner_c.join();
    fresh->begin_drain();
    require(!failed_owner && fresh->reap_drained(Clock::now()+500ms) &&
            ::waitpid(fresh_pid,nullptr,WNOHANG)==-1 && errno==ECHILD &&
            !supervisor.snapshot().retired && !supervisor.snapshot().blocking_retained,
            "replacement did not structurally drain and reap");
}

} // namespace neura::server::reviewed_lookup_http_test
