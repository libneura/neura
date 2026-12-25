#pragma once

#include "platform/socket.hpp"
#include "server/http_wire.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neura::server::http {

using ConnectionClock = std::chrono::steady_clock;

// The server host ends its own wait for a request past S-8 this long before the connection's deadline, and then
// answers 504. A response that starts within this margin of the deadline, or after it, is that answer: it gets
// `late_response_window` of its own to be written, on HTTP/1.1 and HTTP/2 alike, or a loaded machine that
// overruns the margin would cut it off (a reset on HTTP/2, a bare close on HTTP/1.1).
inline constexpr std::chrono::milliseconds host_deadline_margin{50};
inline constexpr std::chrono::milliseconds late_response_window{1000};

// HTTP/2 on the host's listeners (Backend030, "HTTP/2 and decision 9"),
// in builds with NEURA_ENABLE_SERVER_HTTP2; other builds speak HTTP/1.1 only.
struct Http2Settings {
    bool tls = true;        // Offer `h2` by ALPN on TLS listeners, before `http/1.1`.
    bool cleartext = false; // Accept h2c with prior knowledge on plain listeners.
    std::uint32_t max_concurrent_streams = 100; // Apps030 S-14, per connection.
};

struct ConnectionLimits {
    RequestLimits request;
    std::size_t response_bytes = 8 * 1024 * 1024; // Apps030 S-7
    std::chrono::milliseconds head_timeout{std::chrono::seconds{10}};
    std::chrono::milliseconds request_timeout{std::chrono::seconds{30}}; // Apps030 S-8
    // S-15, the pace of a request body, measured only while the connection
    // waits for the client (not while the request's worker has not taken
    // what arrived): no byte for `body_idle_timeout`, or, once it has waited
    // that long in all, fewer than `min_body_rate` bytes per second of
    // waiting (0 turns the rate off), ends the body with Stalled (408).
    std::chrono::milliseconds body_idle_timeout{std::chrono::seconds{10}};
    std::uint64_t min_body_rate = 1024;
    // Called once after each response the responder produced has been
    // written, or has failed to be written. The server host counts a
    // request as in flight until then, so a drain never cuts a response off.
    std::function<void()> response_finished{};
    Http2Settings http2{};
    // When set and true, an HTTP/2 connection sends GOAWAY, lets the streams
    // it has accepted finish, and accepts no new ones.
    const std::atomic<bool>* draining = nullptr;
};

// Woken: a read given a wake descriptor returned because that descriptor
// became readable before the stream did.
enum class StreamStatus { Ready, End, TimedOut, Failed, Woken };

// A wake descriptor: a descriptor on POSIX, a socket on Windows (where only
// sockets can be waited on together with the stream), and no_wake for none.
using WakeDescriptor = platform::native_socket;
inline constexpr WakeDescriptor no_wake = platform::invalid_socket;

// What a call that serves an accepted socket sets on it. Full: non-blocking,
// close-on-exec, and the socket options. Options: only the options, for a
// socket a ListenerSet accepted, which has the two flags already.
enum class SocketSetup { Full, Options };

struct StreamRead {
    StreamStatus status;
    std::size_t size = 0; // A Ready result contains at least one byte.
};

class ConnectionStream {
public:
    virtual ~ConnectionStream() = default;
    virtual StreamRead read(std::span<char> output, ConnectionClock::time_point deadline) = 0;
    // As read(), and also returns Woken when `wake` (a descriptor, or no_wake
    // for none) becomes readable first. The default ignores `wake`.
    virtual StreamRead read(std::span<char> output, ConnectionClock::time_point deadline, WakeDescriptor wake) {
        (void)wake;
        return read(output, deadline);
    }
    // As read(), for the first read of the request after a complete
    // response, when the next request has usually not arrived yet: a stream
    // that would try the read, find nothing and then wait may wait first.
    // The result and the deadline are those of read(). The default is read().
    virtual StreamRead read_after_response(std::span<char> output, ConnectionClock::time_point deadline) {
        return read(output, deadline);
    }
    // Ready means the whole input was sent. A failure can follow a partial write.
    virtual StreamStatus write_all(std::string_view input, ConnectionClock::time_point deadline) = 0;
    // As write_all() of the three one after another, in one piece: for a body
    // between its framing. The default joins them first.
    virtual StreamStatus write_framed(std::string_view before, std::string_view body, std::string_view after,
                                      ConnectionClock::time_point deadline) {
        std::string whole;
        whole.reserve(before.size() + body.size() + after.size());
        whole.append(before).append(body).append(after);
        return write_all(whole, deadline);
    }
    virtual void close_after_response() = 0;
};

struct BufferedResponse {
    int status = 200;
    std::string body;
    // Fields written after the status line. The connection owns framing:
    // it writes Content-Length and Connection itself and ignores any
    // Content-Length, Transfer-Encoding or Connection given here. A name
    // that is not a token or a value with CR, LF or NUL is a 500.
    std::vector<Header> headers{};
};

// Called once per complete request, in connection order. The request head
// and decoded body are valid for the duration of the call.
using BufferedResponder = std::function<BufferedResponse(const RequestHead&, std::string_view)>;

// The decoded body of the request being served, read as the responder asks
// for it. The connection reads the client only inside read(), so a request is
// handed to the responder at the end of its head and its body streams.
class RequestBody {
public:
    enum class Status {
        Data,     // `data` holds at least one decoded byte, valid until the next read().
        End,      // The body is complete.
        Rejected, // The body broke a rule (S-6 or chunk syntax); `status` is the answer.
        TimedOut, // The request deadline passed.
        Stalled,  // The client sent the body too slowly (S-15); answered 408.
        Failed,   // The client closed or the stream failed.
        Woken,    // The wake descriptor became readable first; read again later.
    };
    struct Piece {
        Status status;
        std::string_view data{};
        int status_code = 0;
    };
    virtual ~RequestBody() = default;
    virtual Piece read() = 0;
    // While read() waits for the client, it also returns Woken when
    // `descriptor` becomes readable; no_wake stops that.
    virtual void wake_on(WakeDescriptor descriptor) { (void)descriptor; }
};

// S-15 for one request body. Each wait of the connection for body bytes
// lasts at most until limit(start); waited() records how it ended.
class BodyPace {
public:
    explicit BodyPace(const ConnectionLimits& limits)
        : idle_(limits.body_idle_timeout), rate_(limits.min_body_rate) {}

    // The end of a wait for body bytes that starts at `start`: the idle time
    // left since the last byte, and, with a rate, the waiting time the bytes
    // received so far have earned. At or before `start` the body is stalled.
    ConnectionClock::time_point limit(ConnectionClock::time_point start) const {
        const std::chrono::nanoseconds idle = idle_;
        auto allowance = idle - quiet_;
        if (rate_ != 0) allowance = std::min(allowance, idle + earned() - waited_);
        return start + std::max(allowance, std::chrono::nanoseconds::zero());
    }

    // A wait from `start` to `end` that brought `bytes` body bytes.
    void waited(ConnectionClock::time_point start, ConnectionClock::time_point end, std::size_t bytes) {
        const auto spent = std::max<std::chrono::nanoseconds>(end - start, std::chrono::nanoseconds::zero());
        waited_ += spent;
        quiet_ = bytes == 0 ? quiet_ + spent : std::chrono::nanoseconds::zero();
        received_ += bytes;
    }

private:
    // received / rate seconds, saturated at a day: far past any S-8.
    std::chrono::nanoseconds earned() const {
        constexpr std::uint64_t day = 86'400'000'000'000ull;
        const auto seconds = received_ / rate_;
        if (seconds >= day / 1'000'000'000ull) return std::chrono::nanoseconds(day);
        return std::chrono::nanoseconds(seconds * 1'000'000'000ull + (received_ % rate_) * 1'000'000'000ull / rate_);
    }

    std::chrono::milliseconds idle_;
    std::uint64_t rate_;
    std::uint64_t received_ = 0;
    std::chrono::nanoseconds waited_{0}; // All waiting time.
    std::chrono::nanoseconds quiet_{0};  // Waiting time since the last byte.
};

// The fields of a response where they already are: `at(source, i)` gives the
// name and the value of field `i`, valid while the source is.
struct FieldView {
    using At = std::pair<std::string_view, std::string_view> (*)(const void* source, std::size_t index);
    const void* source = nullptr;
    std::size_t count = 0;
    At at = nullptr;

    static FieldView of(const std::vector<Header>& headers) {
        return {&headers, headers.size(), [](const void* from, std::size_t i) {
            const auto& header = (*static_cast<const std::vector<Header>*>(from))[i];
            return std::pair<std::string_view, std::string_view>(header.name, header.value);
        }};
    }
    std::pair<std::string_view, std::string_view> operator[](std::size_t index) const { return at(source, index); }
};

// The response of the request being served. Nothing reaches the client
// before start(). A body of known length is sent with Content-Length, any
// other with chunked transfer coding. The connection owns Content-Length,
// Transfer-Encoding and Connection, and ignores those fields in `headers`.
class ResponseWriter {
public:
    virtual ~ResponseWriter() = default;
    // Writes the status line and fields. A status outside 200 to 599, a
    // field name that is not a token, a value with a control character, or a
    // body length on 204, 205 or 304 is answered with 500 and closes the
    // connection, and start() returns Failed.
    virtual StreamStatus start(int status, const std::vector<Header>& headers,
                               std::optional<std::uint64_t> length) = 0;
    // As start(), which it calls unless overridden.
    virtual StreamStatus start_fields(int status, const FieldView& fields, std::optional<std::uint64_t> length) {
        std::vector<Header> headers;
        headers.reserve(fields.count);
        for (std::size_t i = 0; i < fields.count; ++i) {
            const auto [name, value] = fields[i];
            headers.push_back({std::string(name), std::string(value)});
        }
        return start(status, headers, length);
    }
    // Body bytes, written before write() returns (backpressure). Bytes past a
    // declared length fail. For HEAD, and for 204 and 304, nothing is sent.
    virtual StreamStatus write(std::string_view bytes) = 0;
    // Ends the body: the last chunk, or a check that the declared length was
    // sent. A response that is started and never finished closes the
    // connection without completing its body.
    virtual StreamStatus finish() = 0;
    virtual bool started() const = 0;
    // Registers the function that cancels the work behind this response (the
    // server host kills the request's worker); an empty function clears it.
    // A connection that can learn the client gave the request up (HTTP/2
    // RST_STREAM, or the connection ending) calls it once, at once if that
    // has already happened. The default never calls it.
    virtual bool supports_cancel() const { return false; }
    virtual void on_cancel(std::function<void()> cancel) { (void)cancel; }
};

// Called once per request at the end of its head, in connection order, with
// the request deadline (S-8, from the end of the head). The responder reads
// the body and writes the response; what it leaves unread of a body is read
// and discarded before the next request. A responder that returns without
// starting a response is answered with 500.
using Responder = std::function<void(const RequestHead&, RequestBody&, ResponseWriter&, ConnectionClock::time_point)>;

// A responder that reads the whole body and then calls `respond`.
Responder buffered(BufferedResponder respond, std::size_t response_bytes = 8 * 1024 * 1024);

enum class ConnectionEnd {
    PeerClosed,
    TruncatedRequest,
    HeadTimeout,
    RequestTimeout,
    RejectedRequest,
    ResponseClosed,
    StreamFailure,
};

// One HTTP/1.1 connection between waits: the head being received, the bytes
// read past the last request, and the deadline of the next head. The caller
// does the reading while a head is incomplete, so it can wait for many
// connections at once; serve_request() reads and writes its stream itself.
// serve_connection() is the blocking loop over a session.
class ConnectionSession {
public:
    enum class HeadStep {
        NeedInput, // Read into input_space(), then received(), and advance again.
        Ready,     // A complete head: call serve_request().
        Rejected,  // The head broke a rule: call reject(), then close.
        Failed,    // Close without an answer.
    };

    // `limits` outlives the session's use of them. The first head's deadline runs from `now`.
    ConnectionSession(const ConnectionLimits& limits, ConnectionClock::time_point now);
    ConnectionSession(const ConnectionSession&) = delete;
    ConnectionSession& operator=(const ConnectionSession&) = delete;

    // Makes the session that of another connection, as if constructed anew:
    // nothing received or written before can be read through it. Only its
    // memory stays.
    void restart(const ConnectionLimits& limits, ConnectionClock::time_point now);
    // Whether it holds nothing but the deadline of a head of which no byte
    // has come: restart() with the same head_started() then loses nothing.
    bool untouched() const { return unread_.empty() && decoder_.untouched(); }

    // Decodes the bytes received so far; never reads or waits. The caller
    // closes the connection (HeadTimeout) once head_deadline() has passed
    // without a Ready or Rejected head.
    HeadStep advance_head();
    std::span<char> input_space() { return buffer_; } // Only after NeedInput: overwrites what was received.
    void received(std::size_t size);                  // 1 to input_space().size() bytes now stored there.
    ConnectionEnd end_of_input();                     // The client closed while a head was awaited.
    ConnectionClock::time_point head_deadline() const { return head_deadline_; }
    ConnectionClock::time_point head_started() const { return head_deadline_ - limits_->head_timeout; }
    // Whether a response has been written and no byte of the next head received.
    bool after_response() const { return after_response_; }

    enum class BodyStep {
        Started,   // Its first byte has been received, or the request has no body.
        NeedInput, // As HeadStep's. serve_request() may come instead, and waits for it.
        Broken,    // It broke a rule: serve_request() answers.
    };
    const RequestHead& request() const { return decoder_.head(); } // From Ready until serve_request() returns.
    // Whether the body of a Ready head has begun, from the bytes received so
    // far; never reads or waits.
    BodyStep advance_body();

    ConnectionEnd reject(ConnectionStream& stream);
    // Serves the request whose head is Ready, whose S-8 deadline runs from
    // `now`. Returns how the connection ended, or nothing when it stays open:
    // the next head has begun, possibly with bytes already received, so
    // advance_head() comes next, not a read.
    std::optional<ConnectionEnd> serve_request(ConnectionStream& stream, const Responder& respond,
                                               ConnectionClock::time_point now);

private:
    void begin_head(ConnectionClock::time_point now);

    const ConnectionLimits* limits_;
    RequestDecoder decoder_;
    ConnectionClock::time_point head_deadline_;
    std::string_view unread_; // Within buffer_.
    std::optional<ReadResult> body_start_; // What advance_body() decoded, for serve_request().
    std::string pending_;     // The writer's, kept for its capacity.
    int rejection_ = 0;
    bool after_response_ = false;
    std::array<char, 16 * 1024> buffer_;
};

// Runs the exchange on one stream. The caller owns the transport. The next
// head's deadline starts when the previous response is written. The request
// deadline starts at the end of the head and bounds transport waits.
ConnectionEnd serve_connection(ConnectionStream& stream, const Responder& respond,
                               const ConnectionLimits& limits = {});
ConnectionEnd serve_connection(ConnectionStream& stream, const BufferedResponder& respond,
                               const ConnectionLimits& limits = {});

} // namespace neura::server::http
