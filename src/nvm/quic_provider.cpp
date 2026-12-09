// General QUIC connections for Std.Net.Quic (docs/runtime/NVM.md, "QUIC
// services"), on the pinned OpenSSL 4.1 QUIC stack, in builds with the TLS
// provider (NEURA_NVM_TLS). Elsewhere every call with the net capability
// answers Unsupported (13).
//
// This is milestone A1-0 of lane net-a (lead RULINGS-03): the slice that
// shows the P1 model works. Connection and stream state live here; the
// library holds immutable handles of IDs that any task may use.
//
// - IDs carry a generation: a slot freed by close and reused by a later
//   endpoint or connection gets a new generation, so the old ID never reaches
//   the new object. An unknown or stale ID answers NotFound (1), which the
//   QUIC library reports as a closed handle.
// - At most one operation per direction is pending: one accept per endpoint,
//   one accept_stream per connection, and on each stream one read and one
//   write. A second one answers Busy (17) at once and is never queued.
// - Every waiting call overlaps and can be cancelled. Its wait source is the
//   UDP socket in the direction OpenSSL asks for; its wake-up is OpenSSL's
//   next timer (SSL_get_event_timeout), so retransmissions and the idle
//   timer run although no datagram arrives.
// - Live endpoints and connections are serviced on every driver check and
//   between slices of the program's steps through BackgroundWork, whether or
//   not a call is pending on them, so data a completed write accepted is
//   always sent and acknowledgments go out.
// - Nothing calls SSL_CTX_set_max_early_data: with it set on the server,
//   0 of 3 resumptions succeeded in the lane's probe (quic_probe3), against
//   3 of 3 without it. Early data is not offered.
// - Resumption: session_ticket serializes a client connection's newest
//   resumable session (SSL_get1_session, i2d_SSL_SESSION), and connect sets
//   one parsed back (d2i_SSL_SESSION) on a new connection with its own
//   context; lane probe quic_probe7 resumed 2 of 2 that way on both sides.
// - connect and accept report the peer's address (SSL_get_peer_addr).
// - A stream is held until the program releases it (stream_release); a
//   connection holds at most its open-stream limit (1,024 by default), and
//   at that limit takes no more of the peer's streams, which withholds the
//   peer's stream credit. Over its life it takes at most its stream lifetime
//   limit (100,000 by default), opened and accepted together; past it, it
//   opens none and takes none of the peer's (StreamLimits).
// - An endpoint takes connections from the listener as they arrive (tend),
//   holds at most 64 whose handshake has not been accepted and 8 of them
//   from one source (listen version 3 sets both), refuses the rest at once,
//   and frees an unfinished handshake at its deadline, from background work
//   too.
#include "provider_internal.hpp"

#include "platform/socket.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#ifdef NEURA_NVM_TLS
#ifdef _WIN32
#include "platform/windows.hpp"

#include <mstcpip.h>
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include "tls_internal.hpp"
#include "tls_material.hpp"
#endif

namespace neura::nvm::provider {

#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
namespace {

#ifdef _WIN32
// A datagram to a port that nothing serves makes Windows fail the socket's
// next receive with WSAECONNRESET (WSAENETRESET when its time to live ran
// out), which OpenSSL's datagram BIO would take as a failure of the network
// path; POSIX reports neither on an unconnected socket. Turn both reports
// off, as socket_provider.cpp does for Std.Net UDP sockets.
void ignore_udp_resets(platform::native_socket socket) {
    for (const DWORD code : {static_cast<DWORD>(SIO_UDP_CONNRESET), static_cast<DWORD>(SIO_UDP_NETRESET)}) {
        BOOL report = FALSE;
        DWORD bytes = 0;
        ::WSAIoctl(socket, code, &report, sizeof report, nullptr, 0, &bytes, nullptr, nullptr);
    }
}
#endif


using SteadyClock = std::chrono::steady_clock;
constexpr std::int64_t none = PendingOperation::no_deadline;
constexpr std::int32_t max_read_bytes = 1 << 20;
// Slot indices take the low 24 bits of an ID and the generation the rest.
constexpr std::int64_t slot_bits = 24;
constexpr std::size_t max_slots = (std::size_t{1} << slot_bits) - 1;

// The largest serialized session connect accepts (a TLS 1.3 session with a
// ticket and a certificate chain fits well inside it).
constexpr std::size_t max_ticket_bytes = 65'536;

// Peer-reported stream and connection endings, carried in the success value
// of stream_read and stream_write so that their application codes reach the
// library (a host binding's error is a bare uint32). Fin and Stopped are
// stream_read version 2's: the FIN after the answer's bytes, and a filling
// read ended early after it consumed bytes (the code says why). IdleTimeout
// is never answered: it becomes error 12.
enum class Ending : std::int32_t {
    None = 0,
    StreamReset = 1,
    PeerClosed = 2,
    TransportClosed = 3,
    Fin = 4,
    Stopped = 5,
    IdleTimeout = 6,
};

struct Ssl {
    SSL* ssl = nullptr;
    explicit Ssl(SSL* owned = nullptr) : ssl(owned) {}
    Ssl(const Ssl&) = delete;
    Ssl& operator=(const Ssl&) = delete;
    ~Ssl() { if (ssl) SSL_free(ssl); }
};

struct Stream {
    std::unique_ptr<Ssl> ssl;
    bool reading = false;
    bool writing = false;
};

// An endpoint's UDP socket, listener and context. The endpoint and every
// connection it produced share it, so the socket is closed only when the last
// of them is gone: closing an endpoint can never leave a connection that is
// still closing or handshaking on a descriptor number another socket reuses.
struct Port {
    platform::native_socket socket = platform::invalid_socket;
    SSL_CTX* context = nullptr;
    std::unique_ptr<Ssl> listener;
    std::string alpn_wire;
    Port() = default;
    Port(const Port&) = delete;
    Port& operator=(const Port&) = delete;
    ~Port() {
        listener.reset();
        if (context) SSL_CTX_free(context);
        if (socket != platform::invalid_socket) BIO_closesocket(static_cast<int>(socket));
    }
};

struct Connection;

// A connection's stream limits (connect version 2, listen version 3).
//
// - open: the streams the program has not released (stream_release), opened
//   and accepted alike, 1 through 65,536. At the limit open_stream answers
//   StreamLimit and accept_stream takes no stream from the stack, whose queue
//   then holds the peer's further streams without granting it new stream
//   credit: OpenSSL extends a peer's MAX_STREAMS only as streams are taken
//   from its accept queue (ossl_quic_stream_map_remove_from_accept_queue).
// - lifetime: the streams the connection takes over its life, opened and
//   accepted together, 1 through 2^60. OpenSSL 4.1 keeps about 0.3 KiB of a
//   released stream that had a receive side until the connection is freed
//   (stream_release), so this bounds what a long-lived connection keeps.
//   Past it open_stream and accept_stream answer StreamLifetime, and no more
//   of the peer's streams are taken, so the peer gets no further stream
//   credit: its streams in flight wait unanswered in the accept queue, and
//   once its credit is spent its stack refuses to open more (STREAMS_BLOCKED).
//   Rejecting them (SSL_INCOMING_STREAM_POLICY_REJECT) would instead retire
//   each one's credit (ossl_quic_channel_reject_stream), granting the peer
//   new streams without end.
struct StreamLimits {
    std::size_t open = 1024;
    std::uint64_t lifetime = 100'000;
};
constexpr std::size_t max_open_streams = 65'536;
constexpr std::uint64_t max_stream_lifetime = std::uint64_t{1} << 60;

// An endpoint holds at most `handshakes` connections whose handshake has not
// been accepted (64 by default, 1 through 1,024), and at most `per_source`
// of them from one source (handshake_source; 8 by default, 1 through
// `handshakes`); further ones wait in OpenSSL's own queue, which holds 256
// and then drops new clients' Initial packets.
struct HandshakeLimits {
    std::size_t handshakes = 64;
    std::size_t per_source = 8;
};
constexpr std::size_t max_handshakes = 1'024;

// A connection taken from the listener whose handshake has not been accepted.
struct Handshake {
    std::unique_ptr<Connection> connection;
    // Taken when it was first held, plus the endpoint's handshake timeout: an
    // unfinished handshake is freed then.
    SteadyClock::time_point deadline;
    std::string source;
};

struct Endpoint {
    std::shared_ptr<Port> port;
    // An accept completes with whichever handshake finishes first, so one
    // stalled client never holds up the others; one that has not finished by
    // its deadline is freed, whether or not an accept is pending.
    std::vector<Handshake> handshaking;
    // The handshake timeout (listen version 2), or neura.net.tls.accept's
    // bound of a stalled handshake (30 seconds) when it is zero.
    std::int64_t handshake_nanos = tls_internal::default_transfer_timeout;
    HandshakeLimits limits;
    StreamLimits streams; // Given to each connection it takes.
    std::int64_t id = 0; // Its own ID, which the connections it takes record.
    bool accepting = false;
};

struct Connection {
    // A server connection keeps its endpoint's port alive (declared first, so
    // released last); a client connection owns its context and UDP socket.
    std::shared_ptr<Port> port;
    SSL_CTX* context = nullptr;
    platform::native_socket socket = platform::invalid_socket;
    std::int64_t endpoint = 0;
    std::unique_ptr<Ssl> ssl;
    // The streams the program holds: opened or accepted, and not released.
    std::map<std::uint64_t, Stream> streams;
    // Per stream type (the ID's low two bits), one past the highest stream
    // number held so far. QUIC numbers each type's streams in order, so a
    // number below it that is no longer held was released (NotFound), and
    // any other is not a stream of this connection (InvalidInput), without a
    // record of every released stream.
    std::array<std::uint64_t, 4> next_stream{};
    StreamLimits limits;
    // The streams it has taken, opened and accepted, over its life.
    std::uint64_t taken = 0;
    std::string alpn;
    // A client's SNI (empty for an IP address) and ticket binding
    // (ticket_binding), stored in each ticket it gives out.
    std::string sni;
    std::string binding;
    bool accepting = false;
    ~Connection() {
        streams.clear();
        ssl.reset();
        if (context) SSL_CTX_free(context);
        if (socket != platform::invalid_socket) BIO_closesocket(static_cast<int>(socket));
    }
};

using Object = std::variant<std::unique_ptr<Endpoint>, std::unique_ptr<Connection>>;

// Generation-checked IDs: id = generation << 24 | (slot + 1).
class Table {
public:
    std::optional<std::int64_t> insert(Object object) {
        std::size_t index;
        if (!free_.empty()) {
            index = free_.back();
            free_.pop_back();
        } else {
            if (slots_.size() >= max_slots || slots_.size() >= max_open_ids) return std::nullopt;
            index = slots_.size();
            slots_.emplace_back();
        }
        auto& slot = slots_[index];
        ++slot.generation;
        slot.object = std::move(object);
        return static_cast<std::int64_t>(slot.generation) << slot_bits | static_cast<std::int64_t>(index + 1);
    }

    template<typename T> T* find(std::int64_t id) {
        auto* slot = live(id);
        if (!slot) return nullptr;
        auto* held = std::get_if<std::unique_ptr<T>>(&*slot->object);
        return held ? held->get() : nullptr;
    }

    // Removes the object without destroying it: its ID is refused from now on.
    std::optional<Object> take(std::int64_t id) {
        auto* slot = live(id);
        if (!slot) return std::nullopt;
        auto object = std::move(slot->object);
        slot->object.reset();
        free_.push_back(static_cast<std::size_t>((id & ((std::int64_t{1} << slot_bits) - 1)) - 1));
        return object;
    }

    bool erase(std::int64_t id) {
        auto* slot = live(id);
        if (!slot) return false;
        slot->object.reset();
        free_.push_back(static_cast<std::size_t>((id & ((std::int64_t{1} << slot_bits) - 1)) - 1));
        return true;
    }

    // Whether any endpoint or connection is held.
    bool empty() const { return slots_.size() == free_.size(); }

    template<typename F> void each(F&& visit) {
        for (auto& slot : slots_) {
            if (slot.object) std::visit([&](auto& held) { visit(*held); }, *slot.object);
        }
    }

    // The live connections accepted from `endpoint`.
    std::vector<std::int64_t> children_of(std::int64_t endpoint) {
        std::vector<std::int64_t> children;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto& slot = slots_[i];
            if (!slot.object) continue;
            const auto* connection = std::get_if<std::unique_ptr<Connection>>(&*slot.object);
            if (connection && (*connection)->endpoint == endpoint) {
                children.push_back(static_cast<std::int64_t>(slot.generation) << slot_bits |
                                   static_cast<std::int64_t>(i + 1));
            }
        }
        return children;
    }

    void clear() {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].object) {
                slots_[i].object.reset();
                free_.push_back(i);
            }
        }
    }

private:
    struct Slot {
        std::uint64_t generation = 0;
        std::optional<Object> object;
    };

    Slot* live(std::int64_t id) {
        if (id <= 0) return nullptr;
        const auto index = (id & ((std::int64_t{1} << slot_bits) - 1)) - 1;
        const auto generation = static_cast<std::uint64_t>(id >> slot_bits);
        if (index < 0 || static_cast<std::size_t>(index) >= slots_.size()) return nullptr;
        auto& slot = slots_[static_cast<std::size_t>(index)];
        if (!slot.object || slot.generation != generation) return nullptr;
        return &slot;
    }

    std::vector<Slot> slots_;
    std::vector<std::size_t> free_;
};

// Expires, drops and refills an endpoint's held handshakes (defined below).
void tend(Endpoint& endpoint);

// The nanoseconds from now until the earliest deadline of a held handshake
// that has not finished; -1 when there is none.
std::int64_t nanos_until_handshake_deadline(const Endpoint& endpoint) {
    std::optional<SteadyClock::time_point> earliest;
    for (const auto& held : endpoint.handshaking) {
        if (SSL_is_init_finished(held.connection->ssl->ssl) == 1) continue;
        if (!earliest || held.deadline < *earliest) earliest = held.deadline;
    }
    if (!earliest) return -1;
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(*earliest - SteadyClock::now()).count();
    return std::max<std::int64_t>(left, 0);
}

void hold_stream(Connection& connection, std::uint64_t number, SSL* stream) {
    connection.streams[number].ssl = std::make_unique<Ssl>(stream);
    ++connection.taken;
    auto& next = connection.next_stream[number & 3];
    next = std::max(next, number + 4);
}

// The error for a stream number `connection` does not hold: NotFound for one
// it released, InvalidInput for one it never held.
std::uint32_t missing_stream(const Connection& connection, std::uint64_t number) {
    return number < connection.next_stream[number & 3] ? host_error::not_found : host_error::invalid_input;
}

bool at_stream_limit(const Connection& connection) { return connection.streams.size() >= connection.limits.open; }

// Whether the connection has taken its lifetime's streams.
bool lifetime_spent(const Connection& connection) { return connection.taken >= connection.limits.lifetime; }

// The stream limits of connect version 2 and listen version 3 at `at` and
// the next argument; the defaults when the call has none. Nothing when one
// is out of its bounds.
std::optional<StreamLimits> stream_limits_of(const std::vector<HostValue>& args, std::size_t at) {
    StreamLimits limits;
    if (args.size() <= at + 1) return limits;
    const auto open = as_int64(args.at(at));
    const auto lifetime = as_int64(args.at(at + 1));
    if (open < 1 || static_cast<std::uint64_t>(open) > max_open_streams || lifetime < 1 ||
        static_cast<std::uint64_t>(lifetime) > max_stream_lifetime) {
        return std::nullopt;
    }
    limits.open = static_cast<std::size_t>(open);
    limits.lifetime = static_cast<std::uint64_t>(lifetime);
    return limits;
}

std::int64_t nanos_until_event(SSL* ssl) {
    timeval timer{};
    int infinite = 1;
    if (!ssl || SSL_get_event_timeout(ssl, &timer, &infinite) != 1 || infinite) return -1;
    // A peer's max_idle_timeout can set a timer of up to 2^62 ms; a wait of a
    // day is re-polled, so the product below cannot overflow (TLS-OV).
    const auto seconds = std::min<std::int64_t>(static_cast<std::int64_t>(timer.tv_sec), 86'400);
    return seconds * 1'000'000'000 + static_cast<std::int64_t>(timer.tv_usec) * 1'000;
}

PosixWait::Interest interest_of(SSL* ssl, platform::native_socket socket) {
    if (!ssl || socket == platform::invalid_socket) return {};
    const bool read = SSL_net_read_desired(ssl) == 1;
    const bool write = SSL_net_write_desired(ssl) == 1;
    const auto events = read && write ? PosixWait::Events::ReadWrite
                       : write        ? PosixWait::Events::Write
                                      : PosixWait::Events::Read;
    return {static_cast<std::intptr_t>(socket), events};
}

struct QuicState final : BackgroundWork {
    Table objects;

    // A held endpoint or connection needs its events processed.
    bool live() const override { return !objects.empty(); }

    std::vector<PosixWait::Interest> interests() override {
        std::vector<PosixWait::Interest> out;
        objects.each([&](auto& object) { out.push_back(interest(object)); });
        return out;
    }

    // OpenSSL's next timer, or the earliest deadline of a held handshake,
    // which run() expires.
    std::int64_t wake_at(std::int64_t now) override {
        auto earliest = none;
        objects.each([&](auto& object) {
            const auto nanos = next_event(object);
            if (nanos >= 0) earliest = std::min(earliest, now + nanos);
        });
        return earliest;
    }

    void run() override {
        objects.each([](auto& object) {
            if (auto* ssl = handle(object)) static_cast<void>(SSL_handle_events(ssl));
            handshakes(object);
        });
    }

    static std::int64_t next_event(Connection& connection) { return nanos_until_event(handle(connection)); }
    static std::int64_t next_event(Endpoint& endpoint) {
        const auto timer = nanos_until_event(handle(endpoint));
        const auto deadline = nanos_until_handshake_deadline(endpoint);
        if (timer < 0 || deadline < 0) return std::max(timer, deadline);
        return std::min(timer, deadline);
    }

    static void handshakes(Connection&) {}
    static void handshakes(Endpoint& endpoint) {
        for (auto& held : endpoint.handshaking) static_cast<void>(SSL_handle_events(held.connection->ssl->ssl));
        tend(endpoint);
    }

    static SSL* handle(Endpoint& endpoint) {
        return endpoint.port && endpoint.port->listener ? endpoint.port->listener->ssl : nullptr;
    }
    static SSL* handle(Connection& connection) { return connection.ssl ? connection.ssl->ssl : nullptr; }

    PosixWait::Interest interest(Endpoint& endpoint) {
        return interest_of(handle(endpoint), endpoint.port ? endpoint.port->socket : platform::invalid_socket);
    }
    PosixWait::Interest interest(Connection& connection) {
        return interest_of(handle(connection), socket_of(connection));
    }

    static platform::native_socket socket_of(Connection& connection) {
        if (connection.socket != platform::invalid_socket) return connection.socket;
        return connection.port ? connection.port->socket : platform::invalid_socket;
    }
};

std::uint32_t socket_error() {
#ifdef _WIN32
    return host_error::from_wsa(platform::last_socket_error().code);
#else
    return host_error::from_errno(platform::last_socket_error().code);
#endif
}

std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> numeric_address(const std::string& host, std::int32_t port) {
    std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> address(BIO_ADDR_new(), BIO_ADDR_free);
    in_addr ipv4{};
    in6_addr ipv6{};
    const auto network_port = htons(static_cast<std::uint16_t>(port));
    if (address && ::inet_pton(AF_INET, host.c_str(), &ipv4) == 1 &&
        BIO_ADDR_rawmake(address.get(), AF_INET, &ipv4, sizeof ipv4, network_port) == 1) return address;
    if (address && ::inet_pton(AF_INET6, host.c_str(), &ipv6) == 1 &&
        BIO_ADDR_rawmake(address.get(), AF_INET6, &ipv6, sizeof ipv6, network_port) == 1) return address;
    address.reset();
    return address;
}

// ALPN protocols in wire form; empty when a name is empty or too long, or
// when there is none (QUIC requires ALPN).
std::string alpn_wire(const HostValue& names) {
    std::string wire;
    for (const auto& name : names.elements) {
        if (name.bytes.empty() || name.bytes.size() > 255) return {};
        wire.push_back(static_cast<char>(name.bytes.size()));
        wire += name.bytes;
    }
    return wire;
}

std::string selected_alpn(SSL* ssl) {
    const unsigned char* selected = nullptr;
    unsigned int length = 0;
    SSL_get0_alpn_selected(ssl, &selected, &length);
    return selected ? std::string(reinterpret_cast<const char*>(selected), length) : std::string();
}

// The peer's address of a connection as [numeric text, port], without an
// IPv6 zone (the library's addresses have none); empty and 0 when the stack
// does not report one.
std::pair<std::string, std::int32_t> peer_of(SSL* ssl) {
    std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> address(BIO_ADDR_new(), BIO_ADDR_free);
    if (!address || SSL_get_peer_addr(ssl, address.get()) != 1) return {};
    char* text = BIO_ADDR_hostname_string(address.get(), 1);
    if (!text) return {};
    std::string host(text);
    OPENSSL_free(text);
    if (const auto zone = host.find('%'); zone != std::string::npos) host.resize(zone);
    return {host, static_cast<std::int32_t>(ntohs(BIO_ADDR_rawport(address.get())))};
}

// What connect and accept answer for an established connection: [ID, ALPN,
// whether the handshake resumed a session, the peer's numeric address, port].
HostValue connection_value(std::int64_t id, const std::string& alpn, SSL* ssl) {
    const auto [host, port] = peer_of(ssl);
    return tuple_value({int64_value(id), bytes_value(alpn), scalar(SSL_session_reused(ssl) == 1 ? 1 : 0),
                        bytes_value(host), int32_value(port)});
}

// What a client's tickets are bound to: SHA-256 over the server name, the
// verification mode, the CA bundle's bytes, the client certificate's bytes
// and the offered ALPN list, each length-prefixed. A resumption skips the
// server's certificate, so a ticket is offered only to a connect whose name
// and trust configuration equal those of the handshake that verified it.
// Empty when the digest fails, which matches no ticket.
std::string ticket_binding(const std::string& name, const std::string& ca_bundle, const std::string& certificate,
                           const std::string& wire) {
    std::string input = "neura-quic-ticket-binding-1";
    for (const std::string* field : {&name, &ca_bundle, &certificate, &wire}) {
        const auto size = static_cast<std::uint64_t>(field->size());
        for (int shift = 56; shift >= 0; shift -= 8) input.push_back(static_cast<char>((size >> shift) & 0xff));
        input += *field;
    }
    input += "verify-peer"; // SSL_VERIFY_PEER with the name check: the only mode connect uses.
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(input.data(), input.size(), digest, &length, EVP_sha256(), nullptr) != 1) return {};
    return std::string(reinterpret_cast<const char*>(digest), length);
}

// A session to resume, from the bytes `session_ticket` gave. Err (nullopt)
// when they do not parse as a resumable TLS 1.3 session. A null session when
// it parses but is not for this connect: its SNI is not `name`'s, its
// binding (ticket_binding) is not `binding`, or it negotiated none of the
// ALPN protocols offered now; the connect then runs a full handshake. The
// bytes hold a resumption secret and the server's identity as first
// verified: a session resumes without the server's certificate, so only a
// session this provider issued for the same name and trust is offered.
std::optional<std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>> session_of(const std::string& bytes,
                                                                                    const std::string& name,
                                                                                    const std::string& binding,
                                                                                    const std::string& wire) {
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> none(nullptr, SSL_SESSION_free);
    if (bytes.empty()) return none;
    if (bytes.size() > max_ticket_bytes) return std::nullopt;
    const auto* cursor = reinterpret_cast<const unsigned char*>(bytes.data());
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> session(
        d2i_SSL_SESSION(nullptr, &cursor, static_cast<long>(bytes.size())), SSL_SESSION_free);
    if (!session || cursor != reinterpret_cast<const unsigned char*>(bytes.data()) + bytes.size()) return std::nullopt;
    if (SSL_SESSION_is_resumable(session.get()) != 1 || SSL_SESSION_get_protocol_version(session.get()) != TLS1_3_VERSION) {
        return std::nullopt;
    }
    // The SNI session_ticket stored (OpenSSL itself records it only when the
    // server acknowledged it): none for an IP address.
    const char* hostname = SSL_SESSION_get0_hostname(session.get());
    const std::string sni = numeric_address(name, 0) ? std::string() : name;
    if ((hostname ? std::string(hostname) : std::string()) != sni) return none;
    void* stored = nullptr;
    std::size_t stored_length = 0;
    if (binding.empty() || SSL_SESSION_get0_ticket_appdata(session.get(), &stored, &stored_length) != 1 ||
        stored_length != binding.size() || !stored || CRYPTO_memcmp(stored, binding.data(), binding.size()) != 0) {
        return none;
    }
    const unsigned char* alpn = nullptr;
    std::size_t length = 0;
    SSL_SESSION_get0_alpn_selected(session.get(), &alpn, &length);
    for (std::size_t at = 0; alpn && length > 0 && at < wire.size();) {
        const auto size = static_cast<unsigned char>(wire[at]);
        if (size == length && wire.compare(at + 1, size, reinterpret_cast<const char*>(alpn), length) == 0) {
            return session;
        }
        at += 1 + size;
    }
    return none;
}

int select_alpn(SSL*, const unsigned char** out, unsigned char* out_length, const unsigned char* offered,
                unsigned int offered_length, void* argument) {
    const auto& wire = static_cast<Port*>(argument)->alpn_wire;
    unsigned char* chosen = nullptr;
    if (SSL_select_next_proto(&chosen, out_length, reinterpret_cast<const unsigned char*>(wire.data()),
                              static_cast<unsigned int>(wire.size()), offered, offered_length) !=
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = chosen;
    return SSL_TLSEXT_ERR_OK;
}

// The idle timeout (nanoseconds; zero: none) and the largest UDP payload this
// side asks for, as QUIC transport parameters. On a listener they apply to
// every connection it accepts (lane probe quic_probe5: a listener's values
// reached the client as the server's transport parameters).
bool request_transport(SSL* ssl, std::int64_t idle_nanos, std::int32_t payload) {
    if (idle_nanos < 0 || payload < 1200 || payload > 65527) return false;
    const auto idle_ms = static_cast<std::uint64_t>(idle_nanos / 1'000'000 + (idle_nanos % 1'000'000 != 0 ? 1 : 0));
    return SSL_set_feature_request_uint(ssl, SSL_VALUE_QUIC_IDLE_TIMEOUT, idle_ms) == 1 &&
           SSL_set_feature_request_uint(ssl, SSL_VALUE_QUIC_UDP_PAYLOAD_SIZE_MAX,
                                        static_cast<std::uint64_t>(payload)) == 1;
}

bool verify_identity(SSL* ssl, const std::string& name) {
    auto* parameters = SSL_get0_param(ssl);
    X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (numeric_address(name, 0)) return X509_VERIFY_PARAM_set1_ip_asc(parameters, name.c_str()) == 1;
    return SSL_set_tlsext_host_name(ssl, name.c_str()) == 1 && SSL_set1_dnsname(ssl, name.c_str()) == 1;
}

// The code for a failed SSL call on `ssl`, part of `connection`.
std::uint32_t failure_of(SSL* connection) {
    if (connection && SSL_get_verify_result(connection) != X509_V_OK) return host_error::permission_denied;
    return host_error::connection_reset;
}

// How a connection that OpenSSL reports terminating or terminated ended, as
// ending_of reports it; nothing while it is open. A server that refuses a
// client's certificate does so after a TLS 1.3 client has completed its own
// handshake, so a client learns of the refusal only here, as a transport
// close whose code is 0x100 plus the TLS alert (RFC 9001 section 4.8).
std::optional<std::pair<Ending, std::int64_t>> closed_ending(SSL* connection) {
    SSL_CONN_CLOSE_INFO info{};
    if (!connection || SSL_get_conn_close_info(connection, &info, sizeof info) != 1) return std::nullopt;
    if ((info.flags & SSL_CONN_CLOSE_FLAG_LOCAL) != 0 && info.error_code == OSSL_QUIC_LOCAL_ERR_IDLE_TIMEOUT) {
        return std::pair{Ending::IdleTimeout, std::int64_t{-1}};
    }
    const bool transport = (info.flags & SSL_CONN_CLOSE_FLAG_TRANSPORT) != 0;
    return std::pair{transport ? Ending::TransportClosed : Ending::PeerClosed,
                     static_cast<std::int64_t>(info.error_code)};
}

// How a stream or connection ended, from the peer's side, as [kind, code].
std::pair<Ending, std::int64_t> ending_of(SSL* connection, SSL* stream, bool reading) {
    const int state = reading ? SSL_get_stream_read_state(stream) : SSL_get_stream_write_state(stream);
    if (state == SSL_STREAM_STATE_RESET_REMOTE) {
        std::uint64_t code = 0;
        const int known = reading ? SSL_get_stream_read_error_code(stream, &code)
                                  : SSL_get_stream_write_error_code(stream, &code);
        return {Ending::StreamReset, known == 1 ? static_cast<std::int64_t>(code) : -1};
    }
    // The idle timer ending the connection here is reported as TimedOut.
    return closed_ending(connection).value_or(std::pair{Ending::None, std::int64_t{-1}});
}

HostValue ending_value(HostValue first, Ending ending, std::int64_t code) {
    return tuple_value({std::move(first), int32_value(static_cast<std::int32_t>(ending)), int64_value(code)});
}

// The source a held handshake counts against: the peer's IPv4 address
// (also when IPv4-mapped), or the /64 prefix of its IPv6 address, since one
// host commonly holds a whole /64. Empty when the stack reports none; such
// connections share one source.
std::string handshake_source(SSL* ssl) {
    std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> address(BIO_ADDR_new(), BIO_ADDR_free);
    if (!address || SSL_get_peer_addr(ssl, address.get()) != 1) return {};
    const int family = BIO_ADDR_family(address.get());
    // BIO_ADDR_rawaddress does not bound its output by its length argument,
    // so only the IP families, of at most 16 bytes, reach it.
    if (family != AF_INET && family != AF_INET6) return {};
    unsigned char raw[16];
    std::size_t length = 0;
    if (BIO_ADDR_rawaddress(address.get(), nullptr, &length) != 1 || length > sizeof raw ||
        BIO_ADDR_rawaddress(address.get(), raw, &length) != 1) {
        return {};
    }
    constexpr unsigned char mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (family == AF_INET6 && length == 16 && std::memcmp(raw, mapped, sizeof mapped) == 0) {
        return std::string(reinterpret_cast<const char*>(raw) + 12, 4);
    }
    if (family == AF_INET6 && length == 16) return "6" + std::string(reinterpret_cast<const char*>(raw), 8);
    return std::string(reinterpret_cast<const char*>(raw), length);
}

// Refuses a connection taken from the listener: an immediate
// CONNECTION_CLOSE, which the stack sends in the handshake as a transport
// close with APPLICATION_ERROR (RFC 9000 section 10.2.3), so the client's
// connect fails at once rather than at its timeout; then it is freed.
void refuse(SSL* incoming) {
    SSL_SHUTDOWN_EX_ARGS close_args{0, "too many handshakes from this address"};
    static_cast<void>(SSL_set_blocking_mode(incoming, 0));
    static_cast<void>(SSL_shutdown_ex(incoming, SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK, &close_args,
                                      sizeof close_args));
    static_cast<void>(SSL_handle_events(incoming));
    SSL_free(incoming);
}

void tend(Endpoint& endpoint) {
    auto* listener = endpoint.port && endpoint.port->listener ? endpoint.port->listener->ssl : nullptr;
    if (!listener) return;
    const auto now = SteadyClock::now();
    // A handshake that failed, or has not finished by its deadline, frees
    // its slot. A finished one waits for an accept.
    std::erase_if(endpoint.handshaking, [&](const Handshake& held) {
        auto* ssl = held.connection->ssl->ssl;
        if (closed_ending(ssl)) return true;
        return SSL_is_init_finished(ssl) != 1 && now >= held.deadline;
    });
    const auto lifetime = std::chrono::nanoseconds(endpoint.handshake_nanos);
    while (endpoint.handshaking.size() < endpoint.limits.handshakes) {
        SSL* incoming = SSL_accept_connection(listener, SSL_ACCEPT_CONNECTION_NO_BLOCK);
        if (!incoming) break;
        auto source = handshake_source(incoming);
        const auto same = std::count_if(endpoint.handshaking.begin(), endpoint.handshaking.end(),
                                        [&](const Handshake& held) { return held.source == source; });
        if (static_cast<std::size_t>(same) >= endpoint.limits.per_source) {
            refuse(incoming);
            continue;
        }
        auto connection = std::make_unique<Connection>();
        connection->port = endpoint.port;
        connection->ssl = std::make_unique<Ssl>(incoming);
        connection->endpoint = endpoint.id;
        connection->limits = endpoint.streams;
        static_cast<void>(SSL_set_blocking_mode(incoming, 0));
        static_cast<void>(SSL_set_default_stream_mode(incoming, SSL_DEFAULT_STREAM_MODE_NONE));
        endpoint.handshaking.push_back(Handshake{std::move(connection), now + lifetime, std::move(source)});
    }
}

// One overlapping operation: attempt it until it finishes, starting from
// the state the caller prepared. `retry` returns the completion or nothing.
struct Operation {
    std::function<std::optional<HostCompletion>()> retry;
    std::function<HostCompletion(std::uint32_t)> settle; // Ends it early (cancel, deadline, closed).
    std::function<PosixWait::Interest()> interest;
    std::function<SSL*()> engine;                        // Whose timers bound the wait.
    // A wake-up besides the engine's timers, in nanoseconds from now (-1:
    // none): an accept's earliest handshake deadline.
    std::function<std::int64_t()> timer;
    // Whether OpenSSL already reports what the operation waits for. Another
    // operation or the background work can process the datagram that made it
    // ready, so the socket alone cannot be trusted to wake it.
    std::function<bool()> progress;
};

// The nanoseconds until the operation's next timer: the engine's, or its own
// when sooner; -1 when there is none.
std::int64_t next_timer(const Operation& operation) {
    const auto engine = nanos_until_event(operation.engine());
    const auto own = operation.timer ? operation.timer() : -1;
    if (engine < 0 || own < 0) return std::max(engine, own);
    return std::min(engine, own);
}

// Whether `ssl` reports any of `events` now, without processing events.
bool reports(SSL* ssl, std::uint64_t events) {
    if (!ssl) return true; // Gone: the attempt reports it.
    SSL_POLL_ITEM item{};
    item.desc = SSL_as_poll_descriptor(ssl);
    item.events = events;
    timeval zero{};
    std::size_t ready = 0;
    // A failed poll leaves the operation to its socket and timers; it never makes it busy-wait.
    if (SSL_poll(&item, 1, sizeof item, &zero, SSL_POLL_FLAG_NO_HANDLE_EVENTS, &ready) != 1) return false;
    return ready > 0 && (item.revents & events) != 0;
}

PendingOperation pending_of(std::shared_ptr<Operation> operation, std::int64_t now, std::int64_t timeout) {
    PendingOperation pending;
    pending.wait_source = PosixWait{{}, [operation] { return operation->interest(); }};
    if (timeout > 0) pending.deadline = deadline_after(now, timeout);
    pending.attempt = [operation](bool cancelled) -> std::optional<HostCompletion> {
        if (auto done = operation->retry()) return done;
        if (cancelled) return operation->settle(host_error::cancelled);
        return std::nullopt;
    };
    pending.expire = [operation] { return operation->settle(host_error::timed_out); };
    pending.wake_at = [operation](std::int64_t at) {
        if (operation->progress && operation->progress()) return at;
        const auto nanos = next_timer(*operation);
        return nanos < 0 ? none : at + nanos;
    };
    return pending;
}

// The same operation without tasks: wait on the socket and OpenSSL's timers
// here, up to the timeout (zero: none).
HostCompletion run_blocking(const std::shared_ptr<Operation>& operation, std::int64_t timeout) {
    const auto start = SteadyClock::now();
    for (;;) {
        if (auto done = operation->retry()) return *done;
        auto wait_ms = -1;
        if (timeout > 0) {
            const auto spent = std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - start).count();
            if (spent >= timeout) return operation->settle(host_error::timed_out);
            wait_ms = timeout_milliseconds(timeout - spent);
        }
        const auto timer = next_timer(*operation);
        if (timer >= 0) {
            const auto timer_ms = timeout_milliseconds(std::max<std::int64_t>(timer, 1'000'000));
            wait_ms = wait_ms < 0 ? timer_ms : std::min(wait_ms, timer_ms);
        }
        const auto interest = operation->interest();
        if (interest.descriptor < 0) {
            if (wait_ms != 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        short events = interest.events == PosixWait::Events::Write ? platform::poll_out
                     : interest.events == PosixWait::Events::ReadWrite ? static_cast<short>(platform::poll_in | platform::poll_out)
                                                                         : platform::poll_in;
        platform::PollItem item{static_cast<platform::native_socket>(interest.descriptor), events, 0};
        const auto ready = platform::poll(std::span(&item, 1), wait_ms);
        if (ready < 0 && !platform::last_socket_error().interrupted()) return operation->settle(socket_error());
    }
}

class Services {
public:
    Services(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
             std::shared_ptr<QuicState> state)
        : granted_(&capabilities), prefixes_(&prefixes), state_(std::move(state)) {}

    HostCompletion listen(const HostRequest& request) {
        if (!granted_->net) return denied();
        const auto& args = request.arguments;
        const auto& host = args.at(0).bytes;
        const auto port = as_int32(args.at(1));
        auto certificate = args.at(2).bytes;
        auto key = args.at(3).bytes;
        const tls_material::Cleansed scrub_key(key); // Holds the key file's contents once read.
        const auto idle = as_int64(args.at(5));
        const auto payload = as_int32(args.at(6));
        auto client_ca = args.at(7).bytes;
        // Version 2's handshake timeout; zero, and version 1, take the
        // default bound. At most a day, so a deadline never overflows.
        const auto handshake = args.size() > 8 ? as_int64(args.at(8)) : 0;
        if (handshake < 0) return fail(host_error::invalid_input);
        auto endpoint = std::make_unique<Endpoint>();
        // Version 3's handshake limits (in total, then per source) and the
        // stream limits of the connections it accepts.
        if (args.size() > 10) {
            const auto total = as_int64(args.at(9));
            const auto per_source = as_int64(args.at(10));
            if (total < 1 || static_cast<std::uint64_t>(total) > max_handshakes || per_source < 1 ||
                per_source > total) {
                return fail(host_error::invalid_input);
            }
            endpoint->limits = {static_cast<std::size_t>(total), static_cast<std::size_t>(per_source)};
        }
        const auto streams = stream_limits_of(args, 11);
        if (!streams) return fail(host_error::invalid_input);
        endpoint->streams = *streams;
        if (handshake > 0) endpoint->handshake_nanos = std::min<std::int64_t>(handshake, 86'400 * 1'000'000'000LL);
        endpoint->port = std::make_shared<Port>();
        auto& shared = *endpoint->port;
        shared.alpn_wire = alpn_wire(args.at(4));
        if (port < 0 || port > 65535 || !usable_text(host) || shared.alpn_wire.empty()) {
            return fail(host_error::invalid_input);
        }
        if (const auto error = tls_material::read(*granted_, *prefixes_, certificate)) return fail(error);
        if (const auto error = tls_material::read(*granted_, *prefixes_, key)) return fail(error);
        if (const auto error = tls_material::read(*granted_, *prefixes_, client_ca)) return fail(error);
        const auto address = numeric_address(host, port);
        if (!address) return fail(host_error::invalid_input);
#ifdef _WIN32
        if (const auto error = platform::ensure_sockets()) return fail(host_error::from_wsa(error.value()));
#endif
        const int descriptor = BIO_socket(BIO_ADDR_family(address.get()), SOCK_DGRAM, IPPROTO_UDP, BIO_SOCK_NONBLOCK);
        if (descriptor < 0) return fail(socket_error());
        shared.socket = static_cast<platform::native_socket>(descriptor);
        platform::set_no_inherit(shared.socket);
#ifdef _WIN32
        ignore_udp_resets(shared.socket);
#endif
        if (BIO_bind(descriptor, address.get(), BIO_SOCK_REUSEADDR) != 1) return fail(socket_error());
        shared.context = SSL_CTX_new(OSSL_QUIC_server_method());
        if (!shared.context || !tls_material::identity(shared.context, certificate, key)) {
            return fail(host_error::invalid_input);
        }
        SSL_CTX_set_alpn_select_cb(shared.context, select_alpn, &shared);
        // Mutual TLS: a client must present a certificate that chains to the
        // given CA file, or its handshake fails.
        if (!client_ca.empty()) {
            if (!tls_material::trust(shared.context, client_ca)) return fail(host_error::invalid_input);
            SSL_CTX_set_verify(shared.context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        }
        // Partial writes, so a write reports exactly the prefix OpenSSL took.
        SSL_CTX_set_mode(shared.context, SSL_MODE_ENABLE_PARTIAL_WRITE);
        shared.listener = std::make_unique<Ssl>(SSL_new_listener(shared.context, 0));
        BIO* datagram = shared.listener->ssl ? BIO_new_dgram(descriptor, BIO_NOCLOSE) : nullptr;
        if (!datagram) return fail(host_error::other);
        SSL_set_bio(shared.listener->ssl, datagram, datagram);
        if (!request_transport(shared.listener->ssl, idle, payload)) return fail(host_error::invalid_input);
        if (SSL_set_blocking_mode(shared.listener->ssl, 0) != 1 || SSL_listen(shared.listener->ssl) != 1) {
            return fail(host_error::other);
        }
        const auto bound = local_port(shared.socket);
        if (bound < 0) return fail(socket_error());
        auto* held = endpoint.get();
        const auto id = state_->objects.insert(std::move(endpoint));
        if (!id) return fail(host_error::other);
        held->id = *id;
        return HostCompletion::ok(tuple_value({int64_value(*id), int32_value(bound)}));
    }

    std::variant<HostCompletion, PendingOperation> accept(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto timeout = as_int64(request.arguments.at(1));
        auto* endpoint = state_->objects.find<Endpoint>(id);
        if (!endpoint) return fail(host_error::not_found);
        if (timeout < 0) return fail(host_error::invalid_input);
        if (endpoint->accepting) return fail(host_error::busy);
        endpoint->accepting = true;
        auto state = state_;
        auto operation = std::make_shared<Operation>();
        const auto release = [state, id] {
            if (auto* live = state->objects.find<Endpoint>(id)) live->accepting = false;
        };
        operation->engine = [state, id]() -> SSL* {
            auto* live = state->objects.find<Endpoint>(id);
            return live ? QuicState::handle(*live) : nullptr;
        };
        operation->interest = [state, id]() -> PosixWait::Interest {
            auto* live = state->objects.find<Endpoint>(id);
            return live ? state->interest(*live) : PosixWait::Interest{};
        };
        operation->settle = [release](std::uint32_t code) {
            release();
            return fail(code);
        };
        // Ready when a new connection is queued, or a handshaking one finished
        // or failed, which the listener's event processing may have done.
        operation->progress = [state, id]() {
            auto* live = state->objects.find<Endpoint>(id);
            if (!live) return true;
            for (const auto& held : live->handshaking) {
                auto* ssl = held.connection->ssl->ssl;
                if (SSL_is_init_finished(ssl) == 1 || reports(ssl, SSL_POLL_EVENT_EC)) return true;
            }
            return live->handshaking.size() < live->limits.handshakes &&
                   reports(QuicState::handle(*live), SSL_POLL_EVENT_IC | SSL_POLL_EVENT_EL);
        };
        // The earliest handshake deadline, which a retry expires.
        operation->timer = [state, id]() -> std::int64_t {
            auto* live = state->objects.find<Endpoint>(id);
            return live ? nanos_until_handshake_deadline(*live) : -1;
        };
        operation->retry = [state, id, release]() -> std::optional<HostCompletion> {
            auto* live = state->objects.find<Endpoint>(id);
            if (!live) return fail(host_error::not_found);
            static_cast<void>(SSL_handle_events(QuicState::handle(*live)));
            tend(*live);
            // The first connection, in arrival order, whose handshake finished.
            // A failed one is dropped; the endpoint keeps listening.
            for (auto at = live->handshaking.begin(); at != live->handshaking.end();) {
                auto* ssl = at->connection->ssl->ssl;
                ERR_clear_error();
                const int done = SSL_accept(ssl);
                if (done == 1) {
                    auto connection = std::move(at->connection);
                    live->handshaking.erase(at);
                    connection->alpn = selected_alpn(connection->ssl->ssl);
                    const auto alpn = connection->alpn;
                    auto* established = connection->ssl->ssl;
                    const auto inserted = state->objects.insert(std::move(connection));
                    release();
                    if (!inserted) return fail(host_error::other);
                    return HostCompletion::ok(connection_value(*inserted, alpn, established));
                }
                const int reason = SSL_get_error(ssl, done);
                if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) {
                    ++at;
                } else {
                    at = live->handshaking.erase(at);
                }
            }
            return std::nullopt;
        };
        if (blocking) return run_blocking(operation, timeout);
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, timeout);
    }

    std::variant<HostCompletion, PendingOperation> connect(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto& args = request.arguments;
        const auto& host = args.at(0).bytes;
        const auto port = as_int32(args.at(1));
        const auto timeout = as_int64(args.at(2));
        const auto& name = args.at(3).bytes;
        const auto wire = alpn_wire(args.at(4));
        auto ca_bundle = args.at(5).bytes;
        const auto idle = as_int64(args.at(6));
        const auto payload = as_int32(args.at(7));
        auto client_certificate = args.at(8).bytes;
        auto client_key = args.at(9).bytes;
        const tls_material::Cleansed scrub_key(client_key); // Holds the key file's contents once read.
        const auto& ticket = args.at(10).bytes;
        const auto limits = stream_limits_of(args, 11); // Version 2's.
        if (!limits) return fail(host_error::invalid_input);
        if (port < 1 || port > 65535 || timeout < 0 || !usable_text(host) || !usable_text(name) || wire.empty() ||
            client_certificate.empty() != client_key.empty()) {
            return fail(host_error::invalid_input);
        }
        if (const auto error = tls_material::read(*granted_, *prefixes_, ca_bundle)) return fail(error);
        if (const auto error = tls_material::read(*granted_, *prefixes_, client_certificate)) return fail(error);
        if (const auto error = tls_material::read(*granted_, *prefixes_, client_key)) return fail(error);
        // A session to resume (no early data: the provider never offers it),
        // only when it was issued for this name and trust configuration.
        auto binding = ticket_binding(name, ca_bundle, client_certificate, wire);
        auto parsed = session_of(ticket, name, binding, wire);
        if (!parsed) return fail(host_error::invalid_input);
        auto session = std::move(*parsed);
        const auto peer = numeric_address(host, port);
        if (!peer) return fail(host_error::invalid_input);
#ifdef _WIN32
        if (const auto error = platform::ensure_sockets()) return fail(host_error::from_wsa(error.value()));
#endif
        auto connection = std::make_shared<std::unique_ptr<Connection>>(std::make_unique<Connection>());
        auto& owned = **connection;
        owned.limits = *limits;
        owned.binding = std::move(binding);
        if (!numeric_address(name, 0)) owned.sni = name;
        owned.context = SSL_CTX_new(OSSL_QUIC_client_method());
        if (!owned.context) return fail(host_error::other);
        SSL_CTX_set_verify(owned.context, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_mode(owned.context, SSL_MODE_ENABLE_PARTIAL_WRITE);
        if (!tls_material::trust(owned.context, ca_bundle)) return fail(host_error::permission_denied);
        if (!client_certificate.empty() && !tls_material::identity(owned.context, client_certificate, client_key)) {
            return fail(host_error::invalid_input);
        }
        owned.ssl = std::make_unique<Ssl>(SSL_new(owned.context));
        auto* ssl = owned.ssl->ssl;
        if (!ssl || !verify_identity(ssl, name) ||
            SSL_set_alpn_protos(ssl, reinterpret_cast<const unsigned char*>(wire.data()),
                                static_cast<unsigned int>(wire.size())) != 0 ||
            SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE) != 1 ||
            SSL_set1_initial_peer_addr(ssl, peer.get()) != 1 || !request_transport(ssl, idle, payload) ||
            (session && SSL_set_session(ssl, session.get()) != 1)) {
            return fail(host_error::invalid_input);
        }
        const int descriptor = BIO_socket(BIO_ADDR_family(peer.get()), SOCK_DGRAM, IPPROTO_UDP, BIO_SOCK_NONBLOCK);
        if (descriptor < 0) return fail(socket_error());
        owned.socket = static_cast<platform::native_socket>(descriptor);
        platform::set_no_inherit(owned.socket);
#ifdef _WIN32
        ignore_udp_resets(owned.socket);
#endif
        BIO* datagram = BIO_new_dgram(descriptor, BIO_NOCLOSE);
        if (!datagram) return fail(host_error::other);
        SSL_set_bio(ssl, datagram, datagram);
        if (SSL_set_blocking_mode(ssl, 0) != 1) return fail(host_error::other);
        auto state = state_;
        auto operation = std::make_shared<Operation>();
        operation->engine = [connection]() -> SSL* { return *connection ? (*connection)->ssl->ssl : nullptr; };
        operation->interest = [connection]() -> PosixWait::Interest {
            return *connection ? interest_of((*connection)->ssl->ssl, (*connection)->socket) : PosixWait::Interest{};
        };
        operation->settle = [connection](std::uint32_t code) {
            connection->reset();
            return fail(code);
        };
        operation->retry = [state, connection]() -> std::optional<HostCompletion> {
            if (!*connection) return fail(host_error::other);
            auto* ssl = (*connection)->ssl->ssl;
            ERR_clear_error();
            const int done = SSL_connect(ssl);
            if (done != 1) {
                const int reason = SSL_get_error(ssl, done);
                if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) return std::nullopt;
                const auto code = failure_of(ssl);
                connection->reset();
                return fail(code);
            }
            // A TLS 1.3 client completes before the server has checked its
            // certificate, and OpenSSL 4.1 does not expose the handshake's
            // confirmation (HANDSHAKE_DONE). A refusal already processed is
            // reported here; a later one reaches the next operation
            // (closed_ending).
            static_cast<void>(SSL_handle_events(ssl));
            (*connection)->alpn = selected_alpn(ssl);
            if ((*connection)->alpn.empty() || closed_ending(ssl)) {
                connection->reset();
                return fail(host_error::connection_reset);
            }
            const auto alpn = (*connection)->alpn;
            auto* established = (*connection)->ssl->ssl;
            const auto id = state->objects.insert(std::move(*connection));
            if (!id) return fail(host_error::other);
            return HostCompletion::ok(connection_value(*id, alpn, established));
        };
        if (blocking) return run_blocking(operation, timeout);
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, timeout);
    }

    // Opens a stream. Busy (17) only at the peer's stream limit; at this
    // side's, StreamLimit (26) while the connection holds its open-stream
    // limit, and StreamLifetime (27) once it has taken its lifetime's
    // streams. On a connection that ended, version 1 answers 11
    // (ConnectionReset), or 12 (TimedOut) after the idle timeout; version 2
    // answers stream -1 with the ending and code a read would report
    // ([stream, ending, code]).
    HostCompletion open_stream(const HostRequest& request, bool version2) {
        if (!granted_->net) return denied();
        auto* connection = state_->objects.find<Connection>(as_int64(request.arguments.at(0)));
        if (!connection) return fail(host_error::not_found);
        const bool bidirectional = as_bool(request.arguments.at(1));
        auto* ssl = connection->ssl->ssl;
        static_cast<void>(SSL_handle_events(ssl));
        const auto opened = [version2](std::int64_t number, Ending ending, std::int64_t code) {
            if (!version2) return HostCompletion::ok(int64_value(number));
            return HostCompletion::ok(ending_value(int64_value(number), ending, code));
        };
        if (!closed_ending(ssl)) {
            if (lifetime_spent(*connection)) return fail(host_error::stream_lifetime);
            if (at_stream_limit(*connection)) return fail(host_error::stream_limit);
        }
        SSL* stream = SSL_new_stream(ssl, SSL_STREAM_FLAG_NO_BLOCK | (bidirectional ? 0 : SSL_STREAM_FLAG_UNI));
        if (!stream) {
            // A connection that ended, or else the peer's stream limit (this
            // side's are checked above).
            const auto ended = closed_ending(ssl);
            if (!ended) return fail(host_error::busy);
            if (ended->first == Ending::IdleTimeout) return fail(host_error::timed_out);
            if (!version2) return fail(host_error::connection_reset);
            return opened(-1, ended->first, ended->second);
        }
        const auto number = SSL_get_stream_id(stream);
        hold_stream(*connection, number, stream);
        return opened(static_cast<std::int64_t>(number), Ending::None, -1);
    }

    // The newest resumable session of a client connection, serialized for a
    // later connect: [held, bytes, lifetime in seconds (at most seven days),
    // issue time in seconds since the epoch, ALPN]. A server connection, and a
    // client whose server has not yet sent a ticket, hold none.
    HostCompletion session_ticket(const HostRequest& request) {
        if (!granted_->net) return denied();
        auto* connection = state_->objects.find<Connection>(as_int64(request.arguments.at(0)));
        if (!connection) return fail(host_error::not_found);
        auto* ssl = connection->ssl->ssl;
        const auto none = HostCompletion::ok(
            tuple_value({scalar(0), bytes_value(""), int64_value(0), int64_value(0), bytes_value("")}));
        if (SSL_is_server(ssl) == 1) return none;
        // A NewSessionTicket the stack has received but not yet processed.
        static_cast<void>(SSL_handle_events(ssl));
        std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> live(SSL_get1_session(ssl), SSL_SESSION_free);
        if (!live || SSL_SESSION_is_resumable(live.get()) != 1) return none;
        // A copy carries what the ticket is bound to: the SNI and the binding
        // (session_of checks both); the connection's own session is unchanged.
        std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> session(SSL_SESSION_dup(live.get()), SSL_SESSION_free);
        if (!session || connection->binding.empty() ||
            (!connection->sni.empty() && SSL_SESSION_set1_hostname(session.get(), connection->sni.c_str()) != 1) ||
            SSL_SESSION_set1_ticket_appdata(session.get(), connection->binding.data(), connection->binding.size()) != 1) {
            return none;
        }
        const auto lifetime = std::min<unsigned long>(SSL_SESSION_get_ticket_lifetime_hint(session.get()), 604'800);
        const int size = i2d_SSL_SESSION(session.get(), nullptr);
        if (lifetime == 0 || size <= 0 || static_cast<std::size_t>(size) > max_ticket_bytes) return none;
        std::string bytes(static_cast<std::size_t>(size), '\0');
        auto* cursor = reinterpret_cast<unsigned char*>(bytes.data());
        if (i2d_SSL_SESSION(session.get(), &cursor) != size) return none;
        const unsigned char* alpn = nullptr;
        std::size_t length = 0;
        SSL_SESSION_get0_alpn_selected(session.get(), &alpn, &length);
        return HostCompletion::ok(tuple_value({scalar(1), bytes_value(std::move(bytes)),
                                               int64_value(static_cast<std::int64_t>(lifetime)),
                                               int64_value(static_cast<std::int64_t>(SSL_SESSION_get_time_ex(session.get()))),
                                               bytes_value(alpn ? std::string(reinterpret_cast<const char*>(alpn), length)
                                                                : std::string())}));
    }

    std::variant<HostCompletion, PendingOperation> accept_stream(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto timeout = as_int64(request.arguments.at(1));
        auto* connection = state_->objects.find<Connection>(id);
        if (!connection) return fail(host_error::not_found);
        if (timeout < 0) return fail(host_error::invalid_input);
        if (connection->accepting) return fail(host_error::busy);
        connection->accepting = true;
        auto state = state_;
        auto operation = connection_operation(id);
        operation->settle = [state, id](std::uint32_t code) {
            if (auto* live = state->objects.find<Connection>(id)) live->accepting = false;
            return fail(code);
        };
        // At the open-stream limit only the connection's end is awaited; a
        // release brings the connection below it, and the driver's next
        // check then finds the queued stream. Past the lifetime limit it
        // completes at once, also when a local open spent it meanwhile.
        operation->progress = [state, id]() {
            auto* live = state->objects.find<Connection>(id);
            if (!live || lifetime_spent(*live)) return true;
            const auto events = at_stream_limit(*live) ? SSL_POLL_EVENT_EC : SSL_POLL_EVENT_IS | SSL_POLL_EVENT_EC;
            return reports(live->ssl->ssl, events);
        };
        operation->retry = [state, id]() -> std::optional<HostCompletion> {
            auto* live = state->objects.find<Connection>(id);
            if (!live) return fail(host_error::not_found);
            auto* ssl = live->ssl->ssl;
            static_cast<void>(SSL_handle_events(ssl));
            // Past the lifetime limit no stream is taken, so the peer gets
            // no more stream credit.
            const bool spent = lifetime_spent(*live);
            SSL* incoming =
                spent || at_stream_limit(*live) ? nullptr : SSL_accept_stream(ssl, SSL_ACCEPT_STREAM_NO_BLOCK);
            if (!incoming) {
                SSL_CONN_CLOSE_INFO info{};
                if (SSL_get_conn_close_info(ssl, &info, sizeof info) == 1) {
                    live->accepting = false;
                    const bool idle = (info.flags & SSL_CONN_CLOSE_FLAG_LOCAL) != 0 &&
                                      info.error_code == OSSL_QUIC_LOCAL_ERR_IDLE_TIMEOUT;
                    return fail(idle ? host_error::timed_out : host_error::connection_reset);
                }
                if (spent) {
                    live->accepting = false;
                    return fail(host_error::stream_lifetime);
                }
                return std::nullopt;
            }
            const auto number = SSL_get_stream_id(incoming);
            const bool bidirectional = SSL_get_stream_type(incoming) == SSL_STREAM_TYPE_BIDI;
            hold_stream(*live, number, incoming);
            live->accepting = false;
            return HostCompletion::ok(
                tuple_value({int64_value(static_cast<std::int64_t>(number)), scalar(bidirectional ? 1 : 0)}));
        };
        // A blocking wait at the open-stream limit would wait for a release
        // that only this caller can make: StreamLimit instead.
        if (blocking) {
            if (auto done = operation->retry()) return *done;
            if (at_stream_limit(*connection)) {
                connection->accepting = false;
                return fail(host_error::stream_limit);
            }
            return run_blocking(operation, timeout);
        }
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, timeout);
    }

    // Version 1 answers the first bytes that arrive, up to `maximum`, and
    // empty bytes at FIN. Version 2 adds `fill`: a filling read completes
    // only when it holds `maximum` bytes (at most 1 MiB) or at the FIN, so
    // one timeout bounds an exact-length read. Version 2 marks the FIN with
    // ending 4 after the bytes before it, and a filling read never drops
    // what it consumed: ended early by its timeout, a cancel, a failure or
    // the peer, it answers those bytes, with ending 5 and the error code in
    // the first three cases and the peer's ending in the last.
    std::variant<HostCompletion, PendingOperation> stream_read(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto& args = request.arguments;
        const auto id = as_int64(args.at(0));
        const auto number = static_cast<std::uint64_t>(as_int64(args.at(1)));
        const auto maximum = as_int32(args.at(2));
        const auto timeout = as_int64(args.at(3));
        const bool version2 = args.size() > 4;
        const bool fill = version2 && as_bool(args.at(4));
        auto* connection = state_->objects.find<Connection>(id);
        if (!connection) return fail(host_error::not_found);
        const auto found = connection->streams.find(number);
        if (found == connection->streams.end()) return fail(missing_stream(*connection, number));
        if (maximum < 1 || timeout < 0 || (fill && maximum > max_read_bytes)) {
            return fail(host_error::invalid_input);
        }
        if (found->second.reading) return fail(host_error::busy);
        found->second.reading = true;
        auto state = state_;
        auto buffer = std::make_shared<std::string>(static_cast<std::size_t>(std::min(maximum, max_read_bytes)), '\0');
        auto filled = std::make_shared<std::size_t>(0);
        const auto release = [state, id, number] {
            if (auto* live = state->objects.find<Connection>(id)) {
                if (auto at = live->streams.find(number); at != live->streams.end()) at->second.reading = false;
            }
        };
        const auto answer = [buffer, filled](Ending ending, std::int64_t code) {
            return HostCompletion::ok(ending_value(bytes_value(buffer->substr(0, *filled)), ending, code));
        };
        // Ends the read with `code`, or with the bytes a filling read consumed.
        const auto stop = [release, filled, answer](std::uint32_t code) {
            release();
            if (*filled > 0) return answer(Ending::Stopped, static_cast<std::int64_t>(code));
            return fail(code);
        };
        auto operation = connection_operation(id);
        operation->settle = stop;
        operation->progress = stream_progress(state, id, number, SSL_POLL_EVENT_R | SSL_POLL_EVENT_ER);
        operation->retry = [state, id, number, buffer, filled, fill, version2, release, answer,
                            stop]() -> std::optional<HostCompletion> {
            auto* live = state->objects.find<Connection>(id);
            if (!live) return stop(host_error::not_found);
            auto at = live->streams.find(number);
            if (at == live->streams.end()) return stop(host_error::not_found);
            auto* ssl = live->ssl->ssl;
            auto* stream = at->second.ssl->ssl;
            static_cast<void>(SSL_handle_events(ssl));
            for (;;) {
                std::size_t got = 0;
                ERR_clear_error();
                const int status = SSL_read_ex(stream, buffer->data() + *filled, buffer->size() - *filled, &got);
                if (status == 1) {
                    *filled += got;
                    if (fill && *filled < buffer->size()) continue;
                    release();
                    return answer(Ending::None, -1);
                }
                const int reason = SSL_get_error(stream, status);
                if (reason == SSL_ERROR_ZERO_RETURN) {
                    release();
                    return answer(version2 ? Ending::Fin : Ending::None, -1);
                }
                if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) return std::nullopt;
                const auto [ending, code] = ending_of(ssl, stream, true);
                if (ending == Ending::None) return stop(failure_of(ssl));
                if (ending == Ending::IdleTimeout) return stop(host_error::timed_out);
                release();
                return answer(ending, code);
            }
        };
        if (blocking) return run_blocking(operation, timeout);
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, timeout);
    }

    std::variant<HostCompletion, PendingOperation> stream_write(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto& args = request.arguments;
        const auto id = as_int64(args.at(0));
        const auto number = static_cast<std::uint64_t>(as_int64(args.at(1)));
        auto data = std::make_shared<std::string>(args.at(2).bytes);
        const bool fin = as_bool(args.at(3));
        const auto timeout = as_int64(args.at(4));
        auto* connection = state_->objects.find<Connection>(id);
        if (!connection) return fail(host_error::not_found);
        const auto found = connection->streams.find(number);
        if (found == connection->streams.end()) return fail(missing_stream(*connection, number));
        if (timeout < 0 || data->size() > INT_MAX) {
            return fail(host_error::invalid_input);
        }
        if (found->second.writing) return fail(host_error::busy);
        found->second.writing = true;
        auto state = state_;
        auto sent = std::make_shared<std::size_t>(0);
        auto concluded = std::make_shared<bool>(false);
        const auto release = [state, id, number] {
            if (auto* live = state->objects.find<Connection>(id)) {
                if (auto at = live->streams.find(number); at != live->streams.end()) at->second.writing = false;
            }
        };
        const auto answer = [sent](Ending ending, std::int64_t code, bool acknowledged) {
            return HostCompletion::ok(tuple_value({int32_value(static_cast<std::int32_t>(*sent)),
                                                   int32_value(static_cast<std::int32_t>(ending)), int64_value(code),
                                                   scalar(acknowledged ? 1 : 0)}));
        };
        auto operation = connection_operation(id);
        // An early end reports the prefix OpenSSL accepted, as a cancelled or
        // timed-out neura.net.write does; with nothing accepted, the code. A
        // finish whose FIN is queued but whose data the peer has not yet
        // acknowledged ends with acknowledged false.
        operation->settle = [release, sent, concluded, answer](std::uint32_t code) {
            release();
            if (*concluded || *sent > 0) return answer(Ending::None, -1, false);
            return fail(code);
        };
        const auto writable = stream_progress(state, id, number, SSL_POLL_EVENT_W | SSL_POLL_EVENT_EW);
        operation->progress = [state, id, number, concluded, writable]() {
            if (!*concluded) return writable();
            auto* live = state->objects.find<Connection>(id);
            if (!live) return true;
            const auto at = live->streams.find(number);
            if (at == live->streams.end()) return true;
            std::uint64_t used = 0;
            return SSL_get_stream_write_buf_used(at->second.ssl->ssl, &used) != 1 || used == 0 ||
                   reports(live->ssl->ssl, SSL_POLL_EVENT_EC) || reports(at->second.ssl->ssl, SSL_POLL_EVENT_EW);
        };
        operation->retry = [state, id, number, data, fin, sent, concluded, release,
                            answer]() -> std::optional<HostCompletion> {
            auto* live = state->objects.find<Connection>(id);
            if (!live) return fail(host_error::not_found);
            auto at = live->streams.find(number);
            if (at == live->streams.end()) return fail(host_error::not_found);
            auto* ssl = live->ssl->ssl;
            auto* stream = at->second.ssl->ssl;
            static_cast<void>(SSL_handle_events(ssl));
            while (*sent < data->size()) {
                std::size_t accepted = 0;
                ERR_clear_error();
                const int status = SSL_write_ex(stream, data->data() + *sent, data->size() - *sent, &accepted);
                if (status == 1) {
                    *sent += accepted;
                    continue;
                }
                const int reason = SSL_get_error(stream, status);
                if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) return std::nullopt;
                const auto [ending, code] = ending_of(ssl, stream, false);
                release();
                if (ending == Ending::None) return fail(failure_of(ssl));
                if (ending == Ending::IdleTimeout) return fail(host_error::timed_out);
                return answer(ending, code, false);
            }
            if (!fin) {
                release();
                return answer(Ending::None, -1, false);
            }
            if (!*concluded) {
                if (SSL_stream_conclude(stream, 0) != 1) {
                    release();
                    return fail(failure_of(ssl));
                }
                *concluded = true;
            }
            // finish: wait until the stream's send buffer is empty, i.e. the
            // peer acknowledged every byte, or the peer ended the stream.
            std::uint64_t used = 0;
            if (SSL_get_stream_write_buf_used(stream, &used) == 1 && used != 0) {
                const auto [ending, code] = ending_of(ssl, stream, false);
                if (ending == Ending::None) return std::nullopt;
                release();
                if (ending == Ending::IdleTimeout) return fail(host_error::timed_out);
                return answer(ending, code, false);
            }
            release();
            return answer(Ending::None, -1, true);
        };
        if (blocking) return run_blocking(operation, timeout);
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, timeout);
    }

    // Releases a stream the program has let go: its entry and OpenSSL's
    // stream object are freed at once, so its number answers NotFound from
    // then on, pending operations included. OpenSSL still delivers a send
    // side the program finished, and resets one it did not (RESET_STREAM)
    // and stops a receive side before its FIN (STOP_SENDING), both with
    // code 0. OpenSSL 4.1 keeps part of a freed stream's state (about 0.3
    // KiB) until the connection is freed when the stream had a receive side:
    // its collection waits for an acknowledged STOP_SENDING, which a receive
    // side that saw its FIN never sends (qsm_ready_for_gc). A released stream
    // answers NotFound, and a number the connection never held InvalidInput.
    // A connection's stream lifetime limit bounds what it keeps that way.
    HostCompletion stream_release(const HostRequest& request) {
        if (!granted_->net) return denied();
        auto* connection = state_->objects.find<Connection>(as_int64(request.arguments.at(0)));
        if (!connection) return fail(host_error::not_found);
        const auto number = static_cast<std::uint64_t>(as_int64(request.arguments.at(1)));
        const auto found = connection->streams.find(number);
        if (found == connection->streams.end()) return fail(missing_stream(*connection, number));
        connection->streams.erase(found);
        static_cast<void>(SSL_handle_events(connection->ssl->ssl));
        return HostCompletion::ok(scalar(1));
    }

    // Closes a connection: it leaves the table at once, so every operation
    // on its ID, pending or later, answers NotFound; then CONNECTION_CLOSE
    // with the code and reason is sent, after the streams' buffered data
    // (SSL_shutdown_ex flushes streams first). Completes with true once
    // OpenSSL reports the connection terminated, or with false when the
    // timeout passes first. An endpoint closes at once with the connections
    // it accepted, which share its socket.
    std::variant<HostCompletion, PendingOperation> close(const HostRequest& request, bool blocking) {
        if (!granted_->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto code = as_int64(request.arguments.at(1));
        const auto& reason = request.arguments.at(2).bytes;
        const auto timeout = as_int64(request.arguments.at(3));
        // The reason may be empty; it travels in CONNECTION_CLOSE, so it is bounded and has no NUL.
        if (code < 0 || timeout < 0 || reason.size() > 1024 || reason.find('\0') != std::string::npos) {
            return fail(host_error::invalid_input);
        }
        if (state_->objects.find<Endpoint>(id)) {
            for (const auto child : state_->objects.children_of(id)) state_->objects.erase(child);
            state_->objects.erase(id);
            return HostCompletion::ok(scalar(1));
        }
        auto taken = state_->objects.take(id);
        if (!taken) return fail(host_error::not_found);
        auto closing = std::make_shared<std::unique_ptr<Connection>>(
            std::move(std::get<std::unique_ptr<Connection>>(*taken)));
        auto state = state_;
        auto words = std::make_shared<std::string>(reason);
        auto operation = std::make_shared<Operation>();
        operation->engine = [closing]() -> SSL* { return *closing ? (*closing)->ssl->ssl : nullptr; };
        operation->interest = [state, closing]() -> PosixWait::Interest {
            return *closing ? state->interest(**closing) : PosixWait::Interest{};
        };
        operation->progress = [closing]() {
            return !*closing || reports((*closing)->ssl->ssl, SSL_POLL_EVENT_ECD);
        };
        operation->settle = [closing](std::uint32_t) {
            closing->reset();
            return HostCompletion::ok(scalar(0)); // The timeout passed first: released without termination.
        };
        operation->retry = [closing, words, code]() -> std::optional<HostCompletion> {
            if (!*closing) return HostCompletion::ok(scalar(0));
            auto* ssl = (*closing)->ssl->ssl;
            SSL_SHUTDOWN_EX_ARGS close_args{static_cast<std::uint64_t>(code), words->c_str()};
            static_cast<void>(SSL_handle_events(ssl));
            if (SSL_shutdown_ex(ssl, SSL_SHUTDOWN_FLAG_NO_BLOCK, &close_args, sizeof close_args) != 1) {
                return std::nullopt;
            }
            closing->reset();
            return HostCompletion::ok(scalar(1));
        };
        const auto bound = timeout > 0 ? timeout : 2 * 1'000'000'000LL;
        if (blocking) return run_blocking(operation, bound);
        if (auto done = operation->retry()) return *done;
        return pending_of(operation, request.now, bound);
    }

private:
    // Whether a stream's direction (R or W) or its connection reports progress.
    static std::function<bool()> stream_progress(std::shared_ptr<QuicState> state, std::int64_t id,
                                                 std::uint64_t number, std::uint64_t events) {
        return [state, id, number, events]() {
            auto* live = state->objects.find<Connection>(id);
            if (!live) return true;
            const auto at = live->streams.find(number);
            if (at == live->streams.end()) return true;
            return reports(at->second.ssl->ssl, events) || reports(live->ssl->ssl, SSL_POLL_EVENT_EC);
        };
    }

    std::shared_ptr<Operation> connection_operation(std::int64_t id) {
        auto state = state_;
        auto operation = std::make_shared<Operation>();
        operation->engine = [state, id]() -> SSL* {
            auto* live = state->objects.find<Connection>(id);
            return live ? live->ssl->ssl : nullptr;
        };
        operation->interest = [state, id]() -> PosixWait::Interest {
            auto* live = state->objects.find<Connection>(id);
            return live ? state->interest(*live) : PosixWait::Interest{};
        };
        return operation;
    }

    static std::int32_t local_port(platform::native_socket socket) {
        sockaddr_storage address{};
#ifdef _WIN32
        int length = sizeof address;
#else
        socklen_t length = sizeof address;
#endif
        if (::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0) return -1;
        if (address.ss_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in&>(address).sin_port);
        if (address.ss_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6&>(address).sin6_port);
        return -1;
    }

    const Capabilities* granted_;
    const std::vector<ResolvedPath>* prefixes_;
    std::shared_ptr<QuicState> state_;
};

} // namespace
#endif

struct QuicTables {
#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
    std::shared_ptr<QuicState> state = std::make_shared<QuicState>();
#endif
};

void close_quic(StandardServices::Tables& tables) {
#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
    if (!tables.quic) return;
    auto& state = *tables.quic->state;
    // The run ended: every connection still open is closed as close() would,
    // after its streams' buffered data, so a program that wrote and ended
    // without closing still delivers what OpenSSL accepted. Two seconds in all
    // bound it; then everything is released.
    std::vector<SSL*> open;
    state.objects.each([&](auto& object) {
        if constexpr (std::is_same_v<std::decay_t<decltype(object)>, Connection>) {
            if (object.ssl && object.ssl->ssl) open.push_back(object.ssl->ssl);
        }
    });
    const auto deadline = SteadyClock::now() + std::chrono::seconds(2);
    while (!open.empty() && SteadyClock::now() < deadline) {
        state.run();
        std::erase_if(open, [](SSL* ssl) {
            return SSL_shutdown_ex(ssl, SSL_SHUTDOWN_FLAG_NO_BLOCK, nullptr, 0) == 1;
        });
        if (!open.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    state.objects.clear();
#else
    (void)tables;
#endif
}

std::int64_t quic_handshakes_for_testing(StandardServices::Tables& tables, std::int64_t endpoint) {
#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
    if (!tables.quic) return -1;
    auto* live = tables.quic->state->objects.find<Endpoint>(endpoint);
    return live ? static_cast<std::int64_t>(live->handshaking.size()) : -1;
#else
    (void)tables;
    (void)endpoint;
    return -1;
#endif
}

std::int64_t quic_streams_for_testing(StandardServices::Tables& tables, std::int64_t connection) {
#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
    if (!tables.quic) return -1;
    auto* live = tables.quic->state->objects.find<Connection>(connection);
    return live ? static_cast<std::int64_t>(live->streams.size()) : -1;
#else
    (void)tables;
    (void)connection;
    return -1;
#endif
}

void add_quic_services(const QuicAdder& add, const QuicOverlapAdder& overlap, StandardServices::Tables& tables,
                       const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes) {
    if (!tables.quic) tables.quic = std::make_shared<QuicTables>();
    const auto* granted = &capabilities;
    const HostType endpoint_result = tuple({int64(), int32()});
    const HostType connection_result = tuple({int64(), text(), boolean(), text(), int32()});
    const HostType ticket_result = tuple({boolean(), byte_list(), int64(), int64(), text()});
    const HostType stream_result = tuple({int64(), boolean()});
    const HostType read_result = tuple({byte_list(), int32(), int64()});
    const HostType write_result = tuple({int32(), int32(), int64(), boolean()});
    const auto listen_signature = signature("neura.net.quic.listen",
                                            {text(), int32(), text(), text(), text_list(), int64(), int32(), text()},
                                            endpoint_result);
    const HostSignature listen_bounded_signature{"neura.net.quic.listen", 2,
                                                 {text(), int32(), text(), text(), text_list(), int64(), int32(),
                                                  text(), int64()},
                                                 endpoint_result, uint32()};
    // Version 3 adds the handshake limits, in total and per source, and the
    // open-stream and stream lifetime limits of its connections.
    const HostSignature listen_limited_signature{"neura.net.quic.listen", 3,
                                                 {text(), int32(), text(), text(), text_list(), int64(), int32(),
                                                  text(), int64(), int64(), int64(), int64(), int64()},
                                                 endpoint_result, uint32()};
    const auto accept_signature = signature("neura.net.quic.accept", {int64(), int64()}, connection_result);
    const auto connect_signature = signature("neura.net.quic.connect",
                                             {text(), int32(), int64(), text(), text_list(), text(), int64(), int32(),
                                              text(), text(), byte_list()},
                                             connection_result);
    // Version 2 adds the open-stream and stream lifetime limits.
    const HostSignature connect_limited_signature{"neura.net.quic.connect", 2,
                                                  {text(), int32(), int64(), text(), text_list(), text(), int64(),
                                                   int32(), text(), text(), byte_list(), int64(), int64()},
                                                  connection_result, uint32()};
    const auto ticket_signature = signature("neura.net.quic.session_ticket", {int64()}, ticket_result);
    const auto open_signature = signature("neura.net.quic.open_stream", {int64(), boolean()}, int64());
    const HostSignature open_ending_signature{"neura.net.quic.open_stream", 2, {int64(), boolean()},
                                              tuple({int64(), int32(), int64()}), uint32()};
    const auto accept_stream_signature = signature("neura.net.quic.accept_stream", {int64(), int64()}, stream_result);
    const auto read_signature = signature("neura.net.quic.stream_read", {int64(), int64(), int32(), int64()},
                                          read_result);
    const HostSignature fill_signature{"neura.net.quic.stream_read", 2,
                                       {int64(), int64(), int32(), int64(), boolean()}, read_result, uint32()};
    const auto write_signature = signature("neura.net.quic.stream_write",
                                           {int64(), int64(), byte_list(), boolean(), int64()}, write_result);
    const auto close_signature = signature("neura.net.quic.close", {int64(), int64(), text(), int64()}, boolean());
    const auto release_signature = signature("neura.net.quic.stream_release", {int64(), int64()}, boolean());
#if defined(NEURA_NVM_TLS) && !defined(OPENSSL_NO_QUIC)
    auto state = tables.quic->state;
    auto services = std::make_shared<Services>(capabilities, prefixes, state);
    BackgroundWork* background = state.get();
    add(listen_signature, [services](const HostRequest& request) { return services->listen(request); }, background);
    add(listen_bounded_signature, [services](const HostRequest& request) { return services->listen(request); },
        background);
    add(listen_limited_signature, [services](const HostRequest& request) { return services->listen(request); },
        background);
    add(open_signature, [services](const HostRequest& request) { return services->open_stream(request, false); },
        background);
    add(open_ending_signature,
        [services](const HostRequest& request) { return services->open_stream(request, true); }, background);
    add(ticket_signature, [services](const HostRequest& request) { return services->session_ticket(request); },
        background);
    add(release_signature, [services](const HostRequest& request) { return services->stream_release(request); },
        background);
    const auto waiting = [&](HostSignature service,
                             std::variant<HostCompletion, PendingOperation> (Services::*start)(const HostRequest&,
                                                                                                bool)) {
        overlap(std::move(service),
            [services, start](const HostRequest& request) {
                return std::get<HostCompletion>(((*services).*start)(request, true));
            },
            [services, start](const HostRequest& request) { return ((*services).*start)(request, false); },
            background);
    };
    waiting(accept_signature, &Services::accept);
    waiting(connect_signature, &Services::connect);
    waiting(connect_limited_signature, &Services::connect);
    waiting(accept_stream_signature, &Services::accept_stream);
    waiting(read_signature, &Services::stream_read);
    waiting(fill_signature, &Services::stream_read);
    waiting(write_signature, &Services::stream_write);
    waiting(close_signature, &Services::close);
#else
    (void)prefixes;
    const auto unsupported = [granted](const HostRequest&) {
        return granted->net ? fail(host_error::unsupported) : denied();
    };
    const auto begin_unsupported = [unsupported](const HostRequest& request)
        -> std::variant<HostCompletion, PendingOperation> { return unsupported(request); };
    add(listen_signature, unsupported, nullptr);
    add(listen_bounded_signature, unsupported, nullptr);
    add(listen_limited_signature, unsupported, nullptr);
    add(open_signature, unsupported, nullptr);
    add(open_ending_signature, unsupported, nullptr);
    add(ticket_signature, unsupported, nullptr);
    add(release_signature, unsupported, nullptr);
    for (auto service : {accept_signature, connect_signature, connect_limited_signature, accept_stream_signature,
                         read_signature, fill_signature, write_signature, close_signature}) {
        overlap(std::move(service), unsupported, begin_unsupported, nullptr);
    }
#endif
    (void)granted;
}

} // namespace neura::nvm::provider
