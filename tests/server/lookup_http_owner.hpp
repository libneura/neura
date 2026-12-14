#pragma once

#include "server/connection_lifecycle.hpp"
#include "server/http_listener.hpp"
#include "server/scoped_http_owner_exchange.hpp"

#include <arpa/inet.h>
#include <charconv>
#include <cerrno>
#include <future>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <thread>

namespace neura::server::lookup_http_fixture {

// Two test-only loopback connections. A responder stages exactly one known
// byte, then waits for independently authenticated App admission. Neither
// borrowed HTTP interface leaves its owner's call. This is deliberately not
// a request-stream credit protocol or an installed host profile.
using Gate = ConnectionLifecycle<2,2>;
using Exchange = ScopedHttpOwnerExchange;
using Clock = Exchange::Clock;
using namespace std::chrono_literals;

inline void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Owner {
public:
    struct Staged {
        Exchange::Responder responder;
        Clock::time_point deadline;
        char body;
    };

    Owner(http::ListenerSet& listener,Gate& gate,std::uint32_t lane,Clock::time_point cutoff,
          bool expect_reset=false)
        : expect_reset_(expect_reset), ready_(staged_.get_future()), reset_ready_(reset_.get_future()) {
        const auto port=listener.endpoints().front().port;
        const auto authority="127.0.0.1:"+std::to_string(port);
        const auto target=lane==0?"/?lookup":"/?peer";
        client_=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        require(client_>=0,"V4 HTTP could not open loopback client");
        try {
            sockaddr_in address{};
            address.sin_family=AF_INET;
            address.sin_port=htons(port);
            address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
            const auto connecting=::connect(client_,reinterpret_cast<const sockaddr*>(&address),sizeof(address));
            require(connecting==0 || errno==EINPROGRESS,"V4 HTTP loopback connect refused");
            if (connecting!=0) {
                require(wait(POLLOUT,cutoff),"V4 HTTP loopback connect timed out");
                int status=-1;
                socklen_t len=sizeof(status);
                require(::getsockopt(client_,SOL_SOCKET,SO_ERROR,&status,&len)==0 && status==0,
                        "V4 HTTP loopback connect failed");
            }
            auto accepted=listener.accept_until(cutoff);
            auto transport=gate.admit_transport();
            require(accepted.status==http::AcceptStatus::Accepted && accepted.connection &&
                    !accepted.connection->secure() && transport.has_value(),"V4 HTTP transport admission failed");
            thread_=std::jthread([this,connection=std::move(*accepted.connection),lease=std::move(*transport),
                                  target=std::string(target),authority](std::stop_token stop) mutable {
                std::optional<Exchange::Route> lost;
                try {
                    (void)std::move(connection).serve_observed([&](const auto& head,auto& body,auto& writer,
                                                                  auto deadline,const auto& failed) {
                        auto request=lease.admit_request();
                        require(request.has_value(),"V4 HTTP responder did not own a request lease");
                        respond(head,body,writer,deadline,failed,stop,target,authority);
                    },stop);
                } catch (const PeerReset& reset) {
                    lost=reset.route;
                } catch (...) { failed_=true; }
                // The request, writer and accepted socket have unwound before
                // releasing the transport lease or notifying the Unix reactor.
                lease.close();
                if (lost) reset_.set_value(*lost);
            });
            send("POST "+std::string(target)+" HTTP/1.1\r\nHost: "+authority+
                 "\r\nContent-Length: 1\r\n\r\n"+static_cast<char>('c'+lane),cutoff);
        } catch (...) {
            close();
            throw;
        }
    }

    ~Owner() { close(); }
    Owner(const Owner&)=delete;
    Owner& operator=(const Owner&)=delete;

    std::optional<Staged> take_ready() {
        require(!failed_,"V4 HTTP responder failed before staging one byte");
        if (ready_.valid() && ready_.wait_for(0s)==std::future_status::ready) return ready_.get();
        return {};
    }

    void dispatch(std::shared_ptr<Exchange> exchange, Exchange::Route route) {
        require(!failed_ && !binding_.exchange(std::make_shared<const Binding>(Binding{std::move(exchange),route})),
                "V4 HTTP duplicate or dead responder dispatch");
    }

    bool healthy() const { return !failed_; }
    unsigned writer_attempts() const { return writer_attempts_; }

    void reset_client() {
        require(expect_reset_ && client_>=0,"V4 HTTP reset asked for the wrong live client");
        const linger abortive{1,0};
        require(::setsockopt(client_,SOL_SOCKET,SO_LINGER,&abortive,sizeof(abortive))==0,
                "V4 HTTP could not configure a real loopback client reset");
        // Do NOT call close(): that asks the *server* to stop and would
        // satisfy TcpFailureProbe without an independently observed RST.
        ::close(std::exchange(client_,-1));
    }

    std::optional<Exchange::Route> take_reset() {
        require(!failed_,"V4 HTTP request failed without its expected reset receipt");
        if (reset_ready_.valid() && reset_ready_.wait_for(0s)==std::future_status::ready) return reset_ready_.get();
        return {};
    }

    bool connected_and_quiet() const {
        char byte{};
        ssize_t observed;
        do { observed=::recv(client_,&byte,1,MSG_DONTWAIT|MSG_PEEK); }
        while (observed<0 && errno==EINTR);
        return observed<0 && (errno==EAGAIN || errno==EWOULDBLOCK);
    }

    bool try_prefix(std::string_view prefix) {
        read_some();
        const auto head=checked_header();
        if (!head) return false;
        std::array<char,16> hex{};
        const auto digits=std::to_chars(hex.data(),hex.data()+hex.size(),prefix.size(),16);
        require(digits.ec==std::errc{},"V4 HTTP test chunk prefix exceeds format");
        const auto frame=std::string(hex.data(),digits.ptr)+"\r\n"+std::string(prefix)+"\r\n";
        const auto body=std::string_view(received_).substr(*head+4);
        require(frame.starts_with(body),"B sent wrong prefix or advanced past its withheld ACK");
        return body==frame;
    }

    bool try_response(std::string_view expected) {
        if (observed_finish_) return true;
        read_some();
        const auto head=checked_header();
        if (!head || !received_.ends_with("0\r\n\r\n")) return false;
        require(decode_chunks(std::string_view(received_).substr(*head+4))==expected,
                "V4 HTTP peer received wrong actual App bytes");
        observed_finish_=true;
        return true;
    }

    void expect_response(std::string_view expected, Clock::time_point cutoff) {
        do {
            if (try_response(expected)) return;
        } while (wait(POLLIN,cutoff));
        throw std::runtime_error("V4 HTTP response missed physical chunked end before cutoff");
    }

private:
    struct Binding { std::shared_ptr<Exchange> exchange; Exchange::Route route; };
    struct PeerReset { Exchange::Route route; };

    void read_some() {
        std::array<char,512> fragment{};
        const auto got=::recv(client_,fragment.data(),fragment.size(),MSG_DONTWAIT);
        if (got<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return;
        require(got>0 && static_cast<std::size_t>(got)<=1024-received_.size(),
                "V4 HTTP client closed or exceeded the bounded response before physical finish");
        received_.append(fragment.data(),static_cast<std::size_t>(got));
    }

    std::optional<std::size_t> checked_header() const {
        const auto head=received_.find("\r\n\r\n");
        if (head==std::string::npos) return {};
        require(received_.starts_with("HTTP/1.1 200 ") &&
                received_.substr(0,head).find("Transfer-Encoding: chunked")!=std::string::npos,
                "V4 HTTP did not send real chunked 200");
        return head;
    }

    void respond(const http::RequestHead& head,http::RequestBody& body,http::ResponseWriter& writer,
                 Clock::time_point deadline,const http::TcpFailureProbe& disconnected,std::stop_token stop,
                 std::string_view target,std::string_view authority) {
        require(head.method=="POST" && head.target==target &&
                head.framing==http::BodyFraming::ContentLength && head.content_length==1 && !head.expect_continue &&
                std::count_if(head.headers.begin(),head.headers.end(),[&](const auto& h) {
                    return h.name=="host" && h.value==authority;
                })==1,"V4 HTTP request was outside exact loopback profile");
        const auto one=body.read();
        require(one.status==http::RequestBody::Status::Data && one.data.size()==1,"V4 HTTP staged body not one real byte");
        const auto value=one.data.front();
        require(body.read().status==http::RequestBody::Status::End,"V4 HTTP body boundary did not end");
        const auto due=deadline-http::host_deadline_margin;
        require(Clock::now()<due && !disconnected(),"V4 HTTP request expired during body read");
        staged_.set_value({Exchange::current_responder(),due,value});
        std::shared_ptr<const Binding> binding;
        while (Clock::now()<due && !disconnected()) {
            if ((binding=binding_.load())) break;
            std::this_thread::sleep_for(1ms);
        }
        require(static_cast<bool>(binding),"V4 HTTP missing authenticated App owner");
        auto owner=binding->exchange->bind_responder(binding->route);
        require(owner.has_value(),"V4 HTTP lost original responder affinity");
        struct Clear {
            http::ResponseWriter& writer;
            ~Clear() { writer.on_cancel({}); }
        } clear{writer};
        writer.on_cancel([this] { failed_=true; });
        while (Clock::now()<due && !failed_) {
            if (disconnected()) {
                if (expect_reset_ && !stop.stop_requested() && Clock::now()<due && !writer.started() &&
                    !writer_attempts_) {
                    // Returning unstarted would make serve_connection attempt
                    // a synthetic 500. Unwind the lost connection instead.
                    throw PeerReset{binding->route};
                }
                break;
            }
            bool finished=false;
            bool okay=true;
            const auto written=owner->write_next([&](const Exchange::Lease::Offer& offer) {
                using Kind=Exchange::Lease::Kind;
                ++writer_attempts_;
                auto result=http::StreamStatus::Failed;
                switch (offer.receipt.kind) {
                case Kind::Open:
                    result=writer.start(200,{{"Content-Type",std::string(scoped_stream_wire::media)}},std::nullopt);
                    break;
                case Kind::Chunk: result=writer.write(offer.bytes); break;
                case Kind::Finish:
                    result=writer.finish();
                    finished=result==http::StreamStatus::Ready;
                    break;
                }
                okay=result==http::StreamStatus::Ready;
                return okay;
            });
            require(okay,"V4 HTTP physical writer failed");
            if (finished) return;
            if (!written) std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("V4 HTTP responder stopped before its exact writer Finish");
    }

    bool wait(short flags,Clock::time_point cutoff) const {
        while (Clock::now()<cutoff) {
            pollfd state{client_,flags,0};
            const auto found=::poll(&state,1,5);
            if (found>0) return (state.revents&(flags|POLLERR|POLLHUP))!=0;
            require(found>=0 || errno==EINTR,"V4 HTTP client poll failed");
        }
        return false;
    }

    void send(std::string_view payload,Clock::time_point cutoff) const {
        while (!payload.empty() && Clock::now()<cutoff) {
            const auto n=::send(client_,payload.data(),payload.size(),MSG_DONTWAIT|MSG_NOSIGNAL);
            if (n>0) payload.remove_prefix(static_cast<std::size_t>(n));
            else if (n<0 && errno==EINTR) continue;
            else if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK) && wait(POLLOUT,cutoff)) continue;
            else break;
        }
        require(payload.empty(),"V4 HTTP client request did not physically send");
    }

    static std::string decode_chunks(std::string_view wire) {
        std::string result;
        while (true) {
            const auto cr=wire.find("\r\n");
            require(cr!=std::string_view::npos && cr>0,"V4 HTTP invalid chunk line");
            std::size_t count=0;
            const auto digits=std::from_chars(wire.data(),wire.data()+cr,count,16);
            require(digits.ec==std::errc{} && digits.ptr==wire.data()+cr &&
                    count<=Exchange::Lease::chunk_limit && count<=Exchange::Lease::bytes_limit-result.size(),
                    "V4 HTTP unexpected chunk quantity");
            wire.remove_prefix(cr+2);
            if (!count) {
                require(wire=="\r\n","V4 HTTP unexpected bytes following physical finish");
                return result;
            }
            require(wire.size()>=count+2 && wire.substr(count,2)=="\r\n","V4 HTTP incomplete chunk");
            result.append(wire.substr(0,count));
            wire.remove_prefix(count+2);
        }
    }

    void close() {
        thread_.request_stop();
        if (client_>=0) ::close(std::exchange(client_,-1));
        if (thread_.joinable()) thread_.join();
    }

    const bool expect_reset_;
    int client_ = -1;
    // Read and bounded only by the fixture's reactor-side client observer.
    std::string received_;
    bool observed_finish_ = false;
    std::promise<Staged> staged_;
    std::future<Staged> ready_;
    std::promise<Exchange::Route> reset_;
    std::future<Exchange::Route> reset_ready_;
    std::atomic<std::shared_ptr<const Binding>> binding_;
    std::atomic<bool> failed_{false};
    std::atomic<unsigned> writer_attempts_{0};
    std::jthread thread_;
};

} // namespace neura::server::lookup_http_fixture
