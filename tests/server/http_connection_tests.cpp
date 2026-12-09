#include "server/http_tcp.hpp"

#include <array>
#include <atomic>
#include <optional>
#include <cerrno>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#ifdef NEURA_SERVER_HTTP2_ENABLED
#include "server/http2_connection.hpp"

#include <nghttp2/nghttp2.h>
#endif
#ifdef _WIN32
#include "platform/socket.hpp"
#include "platform/windows.hpp"
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace neura::server::http;
using namespace std::chrono_literals;
using std::string;
using std::string_view;

constexpr string_view get = "GET /parts?q=bolt HTTP/1.1\r\nHost: example.test\r\n\r\n";
constexpr string_view post = "POST /parts HTTP/1.1\r\nHost: example.test\r\n";

void check(bool condition, string_view message) {
    if (!condition) throw std::runtime_error(string(message));
}

// The calls that differ on Winsock: a SOCKET closed with closesocket, char
// option values, int lengths, DWORD timeouts and WSAGetLastError.
#ifdef _WIN32
using native_socket = neura::platform::native_socket;
constexpr native_socket no_socket = neura::platform::invalid_socket;
void close_socket(native_socket socket) { ::closesocket(socket); }
bool interrupted() { return ::WSAGetLastError() == WSAEINTR; }
bool connection_reset() { return ::WSAGetLastError() == WSAECONNRESET; }
int set_int_option(native_socket socket, int level, int name, int value) {
    return ::setsockopt(socket, level, name, reinterpret_cast<const char*>(&value), sizeof value);
}
int set_timeout(native_socket socket, int name, std::chrono::milliseconds timeout) {
    const DWORD value = static_cast<DWORD>(timeout.count());
    return ::setsockopt(socket, SOL_SOCKET, name, reinterpret_cast<const char*>(&value), sizeof value);
}
int send_some(native_socket socket, string_view input) {
    return ::send(socket, input.data(), static_cast<int>(input.size()), 0);
}
int receive_some(native_socket socket, char* output, std::size_t size) {
    return ::recv(socket, output, static_cast<int>(size), 0);
}
constexpr int shut_writes = SD_SEND;
#else
using native_socket = int;
constexpr native_socket no_socket = -1;
void close_socket(native_socket socket) { ::close(socket); }
bool interrupted() { return errno == EINTR; }
bool connection_reset() { return errno == ECONNRESET; }
int set_int_option(native_socket socket, int level, int name, int value) {
    return ::setsockopt(socket, level, name, &value, sizeof value);
}
int set_timeout(native_socket socket, int name, std::chrono::milliseconds timeout) {
    const timeval value{static_cast<time_t>(timeout.count() / 1000),
                        static_cast<suseconds_t>(timeout.count() % 1000 * 1000)};
    return ::setsockopt(socket, SOL_SOCKET, name, &value, sizeof value);
}
ssize_t send_some(native_socket socket, string_view input) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    return ::send(socket, input.data(), input.size(), flags);
}
ssize_t receive_some(native_socket socket, char* output, std::size_t size) { return ::recv(socket, output, size, 0); }
constexpr int shut_writes = SHUT_WR;
#endif

class Socket {
public:
    Socket() = default;
    explicit Socket(native_socket descriptor) : descriptor_(descriptor) {
        check(descriptor_ != no_socket, "could not open TCP socket");
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : descriptor_(other.release()) {}
    Socket& operator=(Socket&& other) noexcept {
        if (descriptor_ != no_socket) close_socket(descriptor_);
        descriptor_ = other.release();
        return *this;
    }
    ~Socket() { if (descriptor_ != no_socket) close_socket(descriptor_); }

    native_socket get() const { return descriptor_; }
    native_socket release() { return std::exchange(descriptor_, no_socket); }

private:
    native_socket descriptor_ = no_socket;
};

class Loopback {
public:
    template <typename Respond>
    explicit Loopback(Respond respond, ConnectionLimits limits = {}) {
#ifdef _WIN32
        check(!neura::platform::ensure_sockets(), "could not start Winsock");
#endif
        const Socket listener(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0, "loopback bind failed");
        check(::listen(listener.get(), 1) == 0, "loopback listen failed");
        socklen_t length = sizeof address;
        check(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0, "no ephemeral port assigned");

        client_ = Socket(::socket(AF_INET, SOCK_STREAM, 0));
        check(set_timeout(client_.get(), SO_RCVTIMEO, 3s) == 0 && set_timeout(client_.get(), SO_SNDTIMEO, 3s) == 0,
              "could not set test socket deadlines");
#ifdef SO_NOSIGPIPE
        check(set_int_option(client_.get(), SOL_SOCKET, SO_NOSIGPIPE, 1) == 0, "could not suppress SIGPIPE");
#endif
        check(::connect(client_.get(), reinterpret_cast<const sockaddr*>(&address), length) == 0, "loopback connect failed");
        Socket accepted(::accept(listener.get(), nullptr, nullptr));
        check(set_int_option(accepted.get(), SOL_SOCKET, SO_SNDBUF, 4096) == 0, "could not set server send buffer");

        std::packaged_task task([socket = std::move(accepted), responder = std::move(respond), limits]() mutable {
            return serve_tcp_connection(socket.release(), responder, limits);
        });
        end_ = task.get_future();
        server_ = std::jthread(std::move(task));
    }

    void send(string_view input) const {
        while (!input.empty()) {
            const auto count = send_some(client_.get(), input);
            if (count < 0 && interrupted()) continue;
            check(count > 0, "client could not send request");
            input.remove_prefix(static_cast<std::size_t>(count));
        }
    }

    // Sends what the server still takes; false once it no longer does (a
    // flood the server ended). Safe on a thread of its own.
    bool offer(string_view input) const {
        while (!input.empty()) {
            const auto count = send_some(client_.get(), input);
            if (count < 0 && interrupted()) continue;
            if (count <= 0) return false;
            input.remove_prefix(static_cast<std::size_t>(count));
        }
        return true;
    }

    void finish_writes() const { check(::shutdown(client_.get(), shut_writes) == 0, "client half-close failed"); }

    string receive(std::size_t size) const {
        string reply(size, '\0');
        std::size_t have = 0;
        while (have < reply.size()) {
            const auto count = receive_some(client_.get(), reply.data() + have, reply.size() - have);
            if (count < 0 && interrupted()) continue;
            check(count > 0, "client did not receive the expected number of response bytes");
            have += static_cast<std::size_t>(count);
        }
        return reply;
    }

    string receive_to_close() const {
        string reply;
        std::array<char, 4096> buffer;
        for (;;) {
            const auto count = receive_some(client_.get(), buffer.data(), buffer.size());
            if (count == 0) return reply;
            if (count < 0 && interrupted()) continue;
            check(count > 0, "connection did not close cleanly");
            reply.append(buffer.data(), static_cast<std::size_t>(count));
        }
    }

    // As receive_to_close, but a reset (the server closed with input of
    // the client's unread, as after a flood) also counts as the close.
    string receive_to_close_or_reset() const {
        string reply;
        std::array<char, 4096> buffer;
        for (;;) {
            const auto count = receive_some(client_.get(), buffer.data(), buffer.size());
            if (count == 0) return reply;
            if (count < 0 && interrupted()) continue;
            if (count < 0 && connection_reset()) return reply;
            check(count > 0, "connection did not close");
            reply.append(buffer.data(), static_cast<std::size_t>(count));
        }
    }

    ConnectionEnd end() { return end_.get(); }

private:
    std::future<ConnectionEnd> end_;
    std::jthread server_;
    Socket client_; // Close before joining the server, including if a test fails.
};

BufferedResponse unexpected_request(const RequestHead&, string_view) { throw std::runtime_error("request reached responder"); }

string ok(string_view body, bool head = false, bool close = false) {
    string reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    if (close) reply += "Connection: close\r\n";
    reply += "\r\n";
    if (!head) reply += body;
    return reply;
}

void check_error(string_view response, string_view status) {
    check(response.starts_with("HTTP/1.1 " + string(status) + " ") &&
          response.ends_with("\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"), "wrong reject response");
}

void pipeline() {
    std::vector<string> requests;
    Loopback client([&](const RequestHead& head, string_view body) {
        check(body == (head.method == "POST" ? "bolt" : ""), "body crossed a pipeline boundary");
        requests.push_back(head.method + " " + head.target);
        return BufferedResponse{200, head.target};
    });
    const string wire = string(post) + "Content-Length: 4\r\n\r\nbolt" + string(get) +
        "HEAD /parts/7 HTTP/1.1\r\nHost: example.test\r\n\r\n" +
        "GET /last HTTP/1.1\r\nHost: example.test\r\nConnection: close\r\n\r\n" + string(get);
    client.send(wire);
    client.finish_writes();
    check(client.receive_to_close() == ok("/parts") + ok("/parts?q=bolt") + ok("/parts/7", true) + ok("/last", false, true),
          "pipelined responses were not ordered or HEAD sent a body");
    check(client.end() == ConnectionEnd::ResponseClosed, "Connection: close did not end the exchange");
    check(requests == std::vector<string>{"POST /parts", "GET /parts?q=bolt", "HEAD /parts/7", "GET /last"},
          "pipelined requests were dispatched out of order or after close");
}

void continue_and_chunked() {
    string body(32769, 'x');
    body[4] = '\0';
    ConnectionLimits limits;
    limits.request.body_bytes = body.size();
    Loopback client([&](const RequestHead& head, string_view received) {
        check(head.framing == BodyFraming::Chunked && received == body, "responder received the wrong decoded body");
        return BufferedResponse{200, "received"};
    }, limits);
    client.send(post.substr(0, 22));
    client.send(string(post.substr(22)) + "Transfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n");
    constexpr string_view interim = "HTTP/1.1 100 Continue\r\n\r\n";
    check(client.receive(interim.size()) == interim, "server did not flush 100 before the client sent a body");
    client.send("8000\r\n" + body.substr(0, 32768));
    client.send("\r\n1\r\nx\r\n0\r\n\r\n");
    client.finish_writes();
    check(client.receive_to_close() == ok("received"), "chunked request did not receive a final response");
    check(client.end() == ConnectionEnd::PeerClosed, "clean EOF between requests was reported as an error");
}

void rejection() {
    struct Case { string wire; string_view status; RequestLimits limits; };
    const Case cases[] = {
        {string(get), "431", {get.size() - 1, 4}},
        {string(post) + "Content-Length: 5\r\nExpect: 100-continue\r\n\r\n", "413", {1024, 4}},
        {string(post) + "Transfer-Encoding: chunked\r\n\r\n2\r\nab\r\n3\r\n", "413", {1024, 4}},
        {string(post) + "Transfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n", "400", {}},
        {string(post) + "Upgrade: websocket\r\n\r\n", "501", {}},
    };
    for (const auto& fixture : cases) {
        Loopback client(unexpected_request, {fixture.limits});
        client.send(fixture.wire + string(get));
        client.finish_writes();
        check_error(client.receive_to_close(), fixture.status);
        check(client.end() == ConnectionEnd::RejectedRequest, "bad request did not close the connection");
    }

    Loopback queued(unexpected_request, {{1024, 4}});
    queued.send(string(post) + "Content-Length: 32768\r\n\r\n" + string(32768, 'x') + string(get));
    queued.finish_writes();
    check_error(queued.receive_to_close(), "413");
    check(queued.end() == ConnectionEnd::RejectedRequest, "unread TCP data prevented a clean rejection");
}

void truncated() {
    for (const auto& incomplete : {
         string("GET /parts HTTP/1.1\r\nHost:"), string(post) + "Content-Length: 4\r\n\r\nabc",
         string(post) + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n"}) {
        Loopback client(unexpected_request);
        client.send(incomplete);
        client.finish_writes();
        check(client.receive_to_close().empty(), "truncated request should close with no reply");
        check(client.end() == ConnectionEnd::TruncatedRequest, "EOF did not identify a truncated request");
    }
}

void timeouts() {
    class SplitHead final : public ConnectionStream {
    public:
        StreamRead read(std::span<char> output, ConnectionClock::time_point deadline) override {
            deadlines.push_back(deadline);
            if (deadlines.size() > 2) return {StreamStatus::TimedOut};
            output[0] = deadlines.size() == 1 ? 'G' : 'E';
            return {StreamStatus::Ready, 1};
        }
        StreamStatus write_all(string_view, ConnectionClock::time_point) override {
            throw std::runtime_error("head timeout wrote a response");
        }
        void close_after_response() override { throw std::runtime_error("head timeout performed a response close"); }
        std::vector<ConnectionClock::time_point> deadlines;
    } split;
    check(serve_connection(split, unexpected_request) == ConnectionEnd::HeadTimeout, "read timeout did not close the head");
    check(split.deadlines.size() == 3 && split.deadlines[0] == split.deadlines[1] && split.deadlines[1] == split.deadlines[2],
          "a partial head reset its absolute read deadline");

    ConnectionLimits limits;
    limits.head_timeout = 100ms;
    Loopback head(unexpected_request, limits);
    head.send("GET /pa");
    check(head.receive_to_close().empty(), "monotonic head timeout should close with no reply");
    check(head.end() == ConnectionEnd::HeadTimeout, "TCP read did not honor the head deadline");

    limits.head_timeout = 3s;
    limits.request_timeout = 50ms;
    Loopback body(unexpected_request, limits);
    body.send(string(post) + "Content-Length: 3\r\n\r\na");
    check_error(body.receive_to_close(), "504");
    body.finish_writes();
    check(body.end() == ConnectionEnd::RequestTimeout, "body read did not honor the request deadline");

    // The server host's 504 for a request past S-8 starts after the
    // connection's deadline when the host is slow to see its own (50 ms
    // earlier): it still reaches the client whole.
    const Responder late = [](const RequestHead&, RequestBody&, ResponseWriter& writer,
                              ConnectionClock::time_point deadline) {
        std::this_thread::sleep_until(deadline + 100ms);
        const string answer = "{\"error\":\"timeout\"}";
        if (writer.start(504, {}, answer.size()) != StreamStatus::Ready) return;
        if (writer.write(answer) != StreamStatus::Ready) return;
        (void)writer.finish();
    };
    limits.request_timeout = 50ms;
    Loopback past(late, limits);
    past.send(get);
    past.finish_writes();
    const auto reply = past.receive_to_close();
    check(reply.starts_with("HTTP/1.1 504 ") && reply.ends_with("\r\n\r\n{\"error\":\"timeout\"}"),
          "a response started past the deadline did not reach the client: " + reply);
}

#ifdef NEURA_SERVER_HTTP2_ENABLED
// The frames of an HTTP/2 connection's server side, as a client reads them.
struct Http2Frame {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t stream = 0;
    string payload;
};

Http2Frame next_frame(const Loopback& client) {
    const auto header = client.receive(9);
    Http2Frame frame;
    const auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(header[i]); };
    const std::size_t length = (std::size_t{byte(0)} << 16) | (std::size_t{byte(1)} << 8) | byte(2);
    frame.type = byte(3);
    frame.flags = byte(4);
    frame.stream = ((std::uint32_t{byte(5)} & 0x7f) << 24) | (std::uint32_t{byte(6)} << 16) |
                   (std::uint32_t{byte(7)} << 8) | byte(8);
    if (length > 0) frame.payload = client.receive(length);
    return frame;
}

// The :status of a response header block, through nghttp2's own HPACK inflater.
string status_of(string_view block) {
    nghttp2_hd_inflater* inflater = nullptr;
    check(nghttp2_hd_inflate_new(&inflater) == 0, "no HPACK inflater");
    string status;
    auto input = reinterpret_cast<const std::uint8_t*>(block.data());
    auto left = block.size();
    for (;;) {
        nghttp2_nv field{};
        int flags = 0;
        const auto used = nghttp2_hd_inflate_hd3(inflater, &field, &flags, input, left, 1);
        check(used >= 0, "response header block does not decode");
        input += used;
        left -= static_cast<std::size_t>(used);
        if (flags & NGHTTP2_HD_INFLATE_EMIT) {
            const string_view name(reinterpret_cast<const char*>(field.name), field.namelen);
            if (name == ":status") status.assign(reinterpret_cast<const char*>(field.value), field.valuelen);
        }
        if (flags & NGHTTP2_HD_INFLATE_FINAL) break;
        if (used == 0 && left == 0) break;
    }
    nghttp2_hd_inflate_end_headers(inflater);
    nghttp2_hd_inflate_del(inflater);
    return status;
}

// The HTTP/2 counterpart of the late 504 in `timeouts`: the server host's
// answer for a request past S-8 starts after the stream's deadline when the
// host is slow to see its own (host_deadline_margin earlier). It must reach
// the client as HEADERS and DATA, not as RST_STREAM INTERNAL_ERROR (PR 60,
// server-host-h2c test_limits).
void http2_late_answer() {
    const Responder late = [](const RequestHead&, RequestBody&, ResponseWriter& writer,
                              ConnectionClock::time_point deadline) {
        std::this_thread::sleep_until(deadline + 100ms);
        const string answer = "{\"error\":\"timeout\"}";
        if (writer.start(504, {}, answer.size()) != StreamStatus::Ready) return;
        if (writer.write(answer) != StreamStatus::Ready) return;
        (void)writer.finish();
    };
    ConnectionLimits limits;
    limits.http2.cleartext = true;
    limits.request_timeout = 50ms;
    Loopback client(late, limits);
    // The preface, an empty SETTINGS, and HEADERS for stream 1 (END_STREAM |
    // END_HEADERS): GET http://example.test/ from static-table indices and
    // one literal (RFC 7541 appendix A).
    const string block = string("\x82\x86\x84\x01\x0c", 5) + "example.test";
    string request(http2_client_preface);
    request += string("\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9);
    request += string{static_cast<char>(0), static_cast<char>(0), static_cast<char>(block.size()), '\x01', '\x05',
                      '\x00', '\x00', '\x00', '\x01'};
    request += block;
    client.send(request);
    string status;
    string body;
    for (bool ended = false; !ended;) {
        const auto frame = next_frame(client);
        if (frame.type == 4 && !(frame.flags & 1)) {
            client.send(string("\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9)); // SETTINGS ACK
        }
        if (frame.stream != 1) continue;
        check(frame.type != 3, "the late 504 became RST_STREAM");
        if (frame.type == 1) status = status_of(frame.payload);
        if (frame.type == 0) body += frame.payload;
        ended = (frame.type == 0 || frame.type == 1) && (frame.flags & 1);
    }
    check(status == "504", "the late answer's status is " + status);
    check(body == "{\"error\":\"timeout\"}", "the late answer's body is " + body);
}

// Scripted HTTP/2 peers: floods and stalls must each end the connection
// within a bound (the head timeout, the request timeout, or a frame budget),
// and invalid request fields must be refused as HTTP/1.1 refuses them.
string h2_frame(std::uint8_t type, std::uint8_t flags, std::uint32_t stream, string_view payload = {}) {
    string frame;
    const auto length = payload.size();
    frame += static_cast<char>((length >> 16) & 0xff);
    frame += static_cast<char>((length >> 8) & 0xff);
    frame += static_cast<char>(length & 0xff);
    frame += static_cast<char>(type);
    frame += static_cast<char>(flags);
    for (int shift = 24; shift >= 0; shift -= 8) frame += static_cast<char>((stream >> shift) & 0xff);
    frame += payload;
    return frame;
}

string be32(std::uint32_t value) {
    string bytes;
    for (int shift = 24; shift >= 0; shift -= 8) bytes += static_cast<char>((value >> shift) & 0xff);
    return bytes;
}

constexpr std::uint8_t end_stream = 0x1;
constexpr std::uint8_t end_headers = 0x4;

// GET / for example.test (static-table indices and one literal), and the
// same as POST with :method POST (index 3).
const string get_block = string("\x82\x86\x84\x01\x0c", 5) + "example.test";
const string post_block = string("\x83\x86\x84\x01\x0c", 5) + "example.test";

string h2_start() { return string(http2_client_preface) + h2_frame(4, 0, 0); }

// A literal field without indexing (RFC 7541, 6.2.2), name and value raw.
string literal_field(string_view name, string_view value) {
    string field(1, '\0');
    field += static_cast<char>(name.size());
    field += name;
    field += static_cast<char>(value.size());
    field += value;
    return field;
}

struct Http2Close {
    std::vector<Http2Frame> frames;
    std::optional<std::uint32_t> goaway; // The error code of the last GOAWAY.
};

// Reads until the server closes (the client's 3 s receive timeout fails a
// server that does not) and splits what arrived into frames.
Http2Close read_to_close(const Loopback& client) {
    const auto bytes = client.receive_to_close_or_reset();
    Http2Close result;
    std::size_t at = 0;
    while (bytes.size() - at >= 9) {
        const auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(bytes[at + i]); };
        const std::size_t length = (std::size_t{byte(0)} << 16) | (std::size_t{byte(1)} << 8) | byte(2);
        if (bytes.size() - at - 9 < length) break;
        Http2Frame frame;
        frame.type = byte(3);
        frame.flags = byte(4);
        frame.stream = ((std::uint32_t{byte(5)} & 0x7f) << 24) | (std::uint32_t{byte(6)} << 16) |
                       (std::uint32_t{byte(7)} << 8) | byte(8);
        frame.payload = bytes.substr(at + 9, length);
        at += 9 + length;
        if (frame.type == 7 && frame.payload.size() >= 8) {
            std::uint32_t code = 0;
            for (int i = 4; i < 8; ++i) code = (code << 8) | static_cast<std::uint8_t>(frame.payload[i]);
            result.goaway = code;
        }
        result.frames.push_back(std::move(frame));
    }
    return result;
}

ConnectionLimits h2_limits() {
    ConnectionLimits limits;
    limits.http2.cleartext = true;
    limits.head_timeout = 300ms;
    limits.request_timeout = 20s;
    return limits;
}

// A responder that reads the request body to its end or failure, and
// answers 200 if it ended.
void read_body_then_answer(const RequestHead&, RequestBody& body, ResponseWriter& writer, ConnectionClock::time_point) {
    for (;;) {
        const auto piece = body.read();
        if (piece.status == RequestBody::Status::Data || piece.status == RequestBody::Status::Woken) continue;
        if (piece.status != RequestBody::Status::End) return;
        break;
    }
    if (writer.start(200, {}, 0) == StreamStatus::Ready) (void)writer.finish();
}

void http2_stalled_header_blocks() {
    // A header block left open, then silence: the connection ends at the
    // head timeout, even while another stream's responder is running (it
    // waits for a body that never comes, within a 20 s request timeout).
    {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start() + h2_frame(1, end_headers, 1, post_block) + h2_frame(1, end_stream, 3, get_block));
        const auto closed = read_to_close(client);
        check(client.end() == ConnectionEnd::HeadTimeout, "an open header block did not end at the head timeout");
        check(closed.goaway == 0u, "an open header block's connection ends with GOAWAY(NO_ERROR)");
    }
    // CONTINUATION frames that never end the block, sent slower than the
    // head timeout allows: the same.
    {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start() + h2_frame(1, end_stream, 1, string_view(get_block).substr(0, 3)));
        std::jthread drip([&] {
            for (int i = 0; i < 6 && client.offer(h2_frame(9, 0, 1)); ++i) std::this_thread::sleep_for(100ms);
        });
        (void)read_to_close(client);
        check(client.end() == ConnectionEnd::HeadTimeout, "a CONTINUATION drip did not end at the head timeout");
    }
    // More CONTINUATION frames than nghttp2 accepts: the connection ends at once.
    {
        Loopback client(read_body_then_answer, h2_limits());
        string flood = h2_start() + h2_frame(1, end_stream, 1, string_view(get_block).substr(0, 3));
        for (int i = 0; i < 64; ++i) flood += h2_frame(9, 0, 1);
        (void)client.offer(flood);
        (void)read_to_close(client);
        check(client.end() != ConnectionEnd::HeadTimeout, "a CONTINUATION flood waited for the head timeout");
    }
    // A protocol error inside a header block (a SETTINGS frame where a
    // CONTINUATION must follow) while a responder runs: GOAWAY, then the
    // connection closes at once instead of waiting for the responder.
    {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start() + h2_frame(1, end_headers, 1, post_block) +
                    h2_frame(1, end_stream, 3, string_view(get_block).substr(0, 3)) + h2_frame(4, 0, 0));
        const auto closed = read_to_close(client);
        check(closed.goaway == 1u, "a protocol error mid-block is GOAWAY(PROTOCOL_ERROR)");
        check(client.end() != ConnectionEnd::HeadTimeout, "a protocol error mid-block waited for a timeout");
    }
}

void http2_control_floods() {
    // Each flood: the frame, sent 5,000 times by a client that keeps reading.
    const std::pair<string_view, string> floods[] = {
        {"PING", h2_frame(6, 0, 0, string(8, 'p'))},
        {"SETTINGS", h2_frame(4, 0, 0)},
        {"PRIORITY", h2_frame(2, 0, 3, be32(0) + string(1, '\x10'))},
        {"tiny WINDOW_UPDATE", h2_frame(8, 0, 0, be32(1))},
    };
    for (const auto& [name, frame] : floods) {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start());
        std::jthread sender([&client, frame = frame] {
            string batch;
            for (int i = 0; i < 100; ++i) batch += frame;
            for (int i = 0; i < 50 && client.offer(batch); ++i) {}
        });
        const auto closed = read_to_close(client);
        check(closed.goaway == static_cast<std::uint32_t>(NGHTTP2_ENHANCE_YOUR_CALM),
              string(name) + " flood did not end with GOAWAY(ENHANCE_YOUR_CALM): " +
                  (closed.goaway ? std::to_string(*closed.goaway) : string("no GOAWAY")) + ", " +
                  std::to_string(closed.frames.size()) + " frames, end " + std::to_string(static_cast<int>(client.end())));
    }
    // Empty DATA frames on an open request stream.
    {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start() + h2_frame(1, end_headers, 1, post_block));
        std::jthread sender([&client] {
            string batch;
            for (int i = 0; i < 100; ++i) batch += h2_frame(0, 0, 1);
            for (int i = 0; i < 50 && client.offer(batch); ++i) {}
        });
        const auto closed = read_to_close(client);
        check(closed.goaway == static_cast<std::uint32_t>(NGHTTP2_ENHANCE_YOUR_CALM),
              "an empty DATA flood did not end with GOAWAY(ENHANCE_YOUR_CALM)");
    }
    // A WINDOW_UPDATE of zero on the connection is a connection error.
    {
        Loopback client(read_body_then_answer, h2_limits());
        client.send(h2_start() + h2_frame(8, 0, 0, be32(0)));
        const auto closed = read_to_close(client);
        check(closed.goaway == 1u, "a zero WINDOW_UPDATE is GOAWAY(PROTOCOL_ERROR)");
    }
    // A few control frames, as browsers send, are served.
    {
        Loopback client(read_body_then_answer, h2_limits());
        string polite = h2_start();
        for (int i = 0; i < 20; ++i) polite += h2_frame(6, 0, 0, string(8, 'p')) + h2_frame(8, 0, 0, be32(1));
        polite += h2_frame(1, end_headers | end_stream, 1, get_block);
        client.send(polite);
        bool answered = false;
        while (!answered) {
            const auto frame = next_frame(client);
            check(frame.type != 7, "a few control frames ended the connection");
            answered = frame.type == 1 && frame.stream == 1 && status_of(frame.payload) == "200";
        }
    }
}

// A client that never reads what it asked for: the response's writes stop
// at the request timeout, and the connection ends.
void http2_client_never_reads() {
    const Responder large = [](const RequestHead&, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (writer.start(200, {}, std::nullopt) != StreamStatus::Ready) return;
        const string chunk(64 * 1024, 'x');
        for (int i = 0; i < 512; ++i) {
            if (writer.write(chunk) != StreamStatus::Ready) return;
        }
        (void)writer.finish();
    };
    auto limits = h2_limits();
    limits.request_timeout = 500ms;
    Loopback client(large, limits);
    // The largest windows, so only the transport holds the response back.
    string start(http2_client_preface);
    start += h2_frame(4, 0, 0, string("\x00\x04", 2) + be32(0x7fffffff));
    start += h2_frame(8, 0, 0, be32(0x7fffffff - 65535));
    start += h2_frame(1, end_headers | end_stream, 1, get_block);
    client.send(start);
    const auto end = client.end();
    check(end == ConnectionEnd::StreamFailure || end == ConnectionEnd::RequestTimeout,
          "a client that never reads did not end the connection");
}

// Invalid request fields: CR or NUL in a value resets the stream (HTTP/1.1
// answers 400); a value that is not UTF-8 is answered 400. Neither reaches
// the responder.
void http2_invalid_fields() {
    for (const auto& value : {string("a\rb"), string("a\0b", 3), string(" a")}) {
        std::atomic<bool> called{false};
        const Responder flag = [&](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                   ConnectionClock::time_point deadline) {
            called = true;
            read_body_then_answer(head, body, writer, deadline);
        };
        Loopback client(flag, h2_limits());
        client.send(h2_start() + h2_frame(1, end_headers | end_stream, 1, get_block + literal_field("x-a", value)));
        for (;;) {
            const auto frame = next_frame(client);
            if (frame.stream != 1) continue;
            check(frame.type == 3, "an invalid field was not reset");
            check(frame.payload == be32(1), "an invalid field's reset is PROTOCOL_ERROR");
            break;
        }
        check(!called, "a request with an invalid field reached the responder");
    }
    Loopback client(read_body_then_answer, h2_limits());
    client.send(h2_start() + h2_frame(1, end_headers | end_stream, 1, get_block + literal_field("x-a", "caf\xff")));
    for (;;) {
        const auto frame = next_frame(client);
        if (frame.stream != 1) continue;
        check(frame.type == 1 && status_of(frame.payload) == "400", "a value that is not UTF-8 was not answered 400");
        break;
    }
}
#endif

void response_limit() {
    const string large(256 * 1024, 'x');
    const auto responder = [&](const RequestHead&, string_view) { return BufferedResponse{200, large}; };
    ConnectionLimits limits;
    limits.response_bytes = large.size();
    Loopback exact(responder, limits);
    exact.send(get);
    exact.finish_writes();
    check(exact.receive_to_close() == ok(large), "partial socket writes lost buffered response bytes at S-7");
    check(exact.end() == ConnectionEnd::PeerClosed, "buffered response did not close cleanly");

    --limits.response_bytes;
    Loopback over(responder, limits);
    over.send(get);
    over.finish_writes();
    check_error(over.receive_to_close(), "500");
    check(over.end() == ConnectionEnd::ResponseClosed, "oversized response did not end the exchange");
}

} // namespace

int main() {
    constexpr std::pair<string_view, void (*)()> suites[] = {
        {"keep-alive pipeline", pipeline},
        {"continue and chunked", continue_and_chunked},
        {"rejection", rejection},
        {"truncation", truncated},
        {"deadlines", timeouts},
        {"response limit", response_limit},
#ifdef NEURA_SERVER_HTTP2_ENABLED
        {"HTTP/2 late answer", http2_late_answer},
        {"HTTP/2 stalled header blocks", http2_stalled_header_blocks},
        {"HTTP/2 control floods", http2_control_floods},
        {"HTTP/2 client that never reads", http2_client_never_reads},
        {"HTTP/2 invalid fields", http2_invalid_fields},
#endif
    };
    for (const auto& [name, run] : suites) {
        try {
            run();
        } catch (const std::exception& error) {
            std::cerr << name << ": " << error.what() << '\n';
            return 1;
        }
    }
}
