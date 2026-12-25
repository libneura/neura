// Socket services beyond TCP streams (docs/runtime/NVM.md, "Socket services"):
// UDP, Unix-domain stream and datagram sockets, socket options, name
// resolution through the system resolver, and sending a file to a socket.
// They share the socket ID table of neura.net.*, so neura.net.read, write,
// accept, local_port and close work on the streams and listeners they open.
// Stream relay, file transfer, copy-avoidance send and segmented send overlap
// through readiness waits. Other waiting calls hold the scheduler for their
// timeout.

#include "provider_internal.hpp"
#if defined(__linux__) && !defined(NEURA_NUMERIC_ADDRESSES_ONLY)
#include "dns_blocking.hpp"
#endif

#include "platform/socket.hpp"
#include "sigpipe_guard.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <variant>

#ifdef _WIN32
#include "platform/text.hpp"
#include "platform/windows.hpp"

#include <mstcpip.h>

// Windows 10 2004 winsock constants are missing from older MinGW headers.
#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#define UDP_RECV_MAX_COALESCED_SIZE 3
#define UDP_COALESCED_INFO 3
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#include <span>
#include <string>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#if defined(IP_RECVIF)
#include <net/if_dl.h>
#endif
#endif
#ifdef __linux__
#include <linux/io_uring.h>
#include <linux/udp.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
#include <sys/event.h>
#define NEURA_HAS_KQUEUE 1
#endif
#ifndef IPPROTO_MPTCP
#define IPPROTO_MPTCP 262
#endif

namespace neura::nvm::provider {

namespace {

HostType address_result() { return tuple({byte_list(), text(), int32()}); }
HostType segments_result() { return tuple({byte_list(), text(), int32(), int32()}); }
// This capability check is a host observation, so replay uses its recorded
// outcome. The drivers apply a successful selection without probing again.
HostCompletion select_event_loop(std::int32_t code) {
    if (code < 1 || code > 4) return fail(host_error::invalid_input);
    if (code == 4) return HostCompletion::ok();
#ifndef _WIN32
    int descriptor = -1;
#ifdef __linux__
    if (code == 1) {
        io_uring_params parameters{};
        descriptor = static_cast<int>(::syscall(__NR_io_uring_setup, 2, &parameters));
    } else if (code == 2) {
        descriptor = ::epoll_create1(EPOLL_CLOEXEC);
    }
#endif
#ifdef NEURA_HAS_KQUEUE
    if (code == 3) descriptor = ::kqueue();
#endif
    if (descriptor >= 0) {
        ::close(descriptor);
        return HostCompletion::ok();
    }
#endif
    return fail(host_error::unsupported);
}

using SocketClock = std::chrono::steady_clock;
constexpr std::int64_t transfer_timeout = 30'000'000'000;

std::int64_t socket_time_nanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(SocketClock::now().time_since_epoch()).count();
}

SocketClock::time_point socket_deadline(std::int64_t timeout_nanos) {
    const auto now = SocketClock::now();
    const auto timeout = std::chrono::duration_cast<SocketClock::duration>(std::chrono::nanoseconds(timeout_nanos));
    return timeout > SocketClock::time_point::max() - now ? SocketClock::time_point::max() : now + timeout;
}

HostType option_numbers() { return HostType(Kind::List, std::vector<HostType>{int32()}); }
HostType option_values() { return HostType(Kind::List, std::vector<HostType>{int64()}); }

} // namespace

bool padded_ipv4(std::string_view host) {
    if (const auto colon = host.rfind(':'); colon != std::string_view::npos) {
        host.remove_prefix(colon + 1);
        host = host.substr(0, host.find('%'));
    }
    bool padded = false;
    for (int part = 0; part < 4; ++part) {
        const auto dot = host.find('.');
        const auto digits = host.substr(0, dot);
        if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) return false;
        padded |= digits.size() > 1 && digits.front() == '0';
        if (dot == std::string_view::npos) return part == 3 && padded;
        host.remove_prefix(dot + 1);
    }
    return false;
}

int strict_inet_pton(int family, const char* text, void* out) {
    const std::string_view whole(text);
    std::string_view quad = whole;
    if (family == AF_INET6) {
        const auto colon = whole.rfind(':');
        quad = colon == std::string_view::npos ? std::string_view{} : whole.substr(colon + 1);
        if (quad.find('.') == std::string_view::npos) quad = {};
    }
    for (std::size_t start = 0; start < quad.size();) {
        const auto dot = quad.find('.', start);
        const auto part = quad.substr(start, dot == std::string_view::npos ? dot : dot - start);
        if (part.size() > 1 && part.front() == '0') return 0;
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return ::inet_pton(family, text, out);
}

bool numeric_shorthand(const std::string& host) {
    if (padded_ipv4(host)) return true;
#ifdef NEURA_NUMERIC_ADDRESSES_ONLY
    // This build never asks the system's resolver, and takes only
    // strict_inet_pton's forms already.
    return false;
#else
    if (host.empty() || host.find('\0') != std::string::npos) return false;
    in_addr v4{};
    if (strict_inet_pton(AF_INET, host.c_str(), &v4) == 1) return false;
    in6_addr v6{};
    const auto zone = host.find('%');
    if (strict_inet_pton(AF_INET6, host.substr(0, zone).c_str(), &v6) == 1) return false;
    // What this C library's inet_pton takes and strict_inet_pton does not has
    // a part with a leading zero, which its resolver may read as a number too.
    if (::inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
        ::inet_pton(AF_INET6, host.substr(0, zone).c_str(), &v6) == 1) return true;
#ifdef _WIN32
    // GetAddrInfoW reads the same shorthands; with AI_NUMERICHOST it never
    // asks a name service.
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICHOST;
    addrinfo* found = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0) return false;
    ::freeaddrinfo(found);
    return true;
#else
    // The C library's resolvers read a numeric IPv4 host with inet_aton,
    // which takes the shorthands (and, in some, text after a space): what it
    // takes and inet_pton does not is a shorthand. No resolver call, so this
    // never waits.
    return ::inet_aton(host.c_str(), &v4) != 0;
#endif
#endif
}

GrantedPath granted_path(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                         const std::string& path, bool follow_last) {
    if (!capabilities.fs) return {{}, host_error::capability_denied};
    if (!usable_text(path)) return {{}, host_error::invalid_input};
    if (prefixes.empty()) {
#ifdef _WIN32
        if (const auto refused = windows_path_error(path); refused != 0) return {{}, refused};
#endif
        return {path, 0};
    }
    const auto resolved = resolve_path(path, follow_last);
    if (resolved.error != 0) return {{}, resolved.error};
    for (const auto& prefix : prefixes) {
        if (resolved.within(prefix)) return {resolved.text(), 0};
    }
    return {{}, host_error::capability_denied};
}

#ifdef _WIN32

// Winsock 2 (W14). UDP, Unix-domain streams (AF_UNIX, Windows 10 1803 and
// later), the options of the W14 table, and resolution through GetAddrInfoW.
// The sockets are blocking, as on POSIX. Windows AF_UNIX has stream sockets
// only and no abstract namespace. Linux's explicit pipe and splice v1
// services return Unsupported; splice v2 relays two streams on every host.

namespace {

HostCompletion wsa_failure() { return fail(host_error::from_wsa(::WSAGetLastError())); }

// Starts Winsock before the first socket call of the process; its failure
// code otherwise.
std::optional<std::uint32_t> start_sockets() {
    if (const auto error = platform::ensure_sockets()) return host_error::from_wsa(error.value());
    return std::nullopt;
}

bool valid_port(std::int32_t port) { return port >= 0 && port <= 65535; }

// A socket that child processes do not inherit, as FD_CLOEXEC keeps a
// descriptor from them. Overlapped, as socket() makes it.
// An IPv6 socket is dual-stack, as Linux and macOS make it by default
// (IPV6_V6ONLY 0): udp.bind("::", port) also receives IPv4 datagrams.
// Windows turns IPV6_V6ONLY on by default.
NativeSocket new_socket(int family, int type, int protocol = 0) {
    if (protocol == 0 && family != AF_UNIX && type != SOCK_RAW) {
        protocol = type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP;
    }
    const auto socket =
        ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket != invalid_native_socket && family == AF_INET6 && type != SOCK_RAW) {
        const DWORD v6_only = 0;
        ::setsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6_only), sizeof v6_only);
    }
    return socket;
}

// A numeric IPv4 or IPv6 address, "localhost", or the empty host (any
// address, for binding). Names other than localhost go through
// neura.net.resolve first, so the datagram services never block on DNS.
bool numeric_address(const std::string& host, std::int32_t port, sockaddr_storage& out, int& length) {
    if (host.find('\0') != std::string::npos || padded_ipv4(host)) return false;
    std::memset(&out, 0, sizeof out);
    const std::string text = host.empty() ? "0.0.0.0" : host == "localhost" ? "127.0.0.1" : host;
    auto* v4 = reinterpret_cast<sockaddr_in*>(&out);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&out);
    if (strict_inet_pton(AF_INET, text.c_str(), &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(static_cast<std::uint16_t>(port));
        length = sizeof(sockaddr_in);
        return true;
    }
    if (strict_inet_pton(AF_INET6, text.c_str(), &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(static_cast<std::uint16_t>(port));
        length = sizeof(sockaddr_in6);
        return true;
    }
    return false;
}

// A Unix-domain path: nothing when `out` holds it, or the error code. The
// checks and codes are those of the POSIX form off Linux: an empty or too
// long path or one with NUL is InvalidInput, and an abstract name ('@') is
// Unsupported. The path is passed in UTF-8, the code page of Neura's
// executables (W07); text that is not UTF-8 cannot name a file there and is
// Unsupported, as such a file name is.
std::optional<std::uint32_t> unix_address(const std::string& path, sockaddr_un& out, int& length) {
    std::memset(&out, 0, sizeof out);
    out.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof out.sun_path || path.find('\0') != std::string::npos) {
        return host_error::invalid_input;
    }
    if (path.front() == '@' || !platform::is_valid_utf8(path)) return host_error::unsupported;
    std::memcpy(out.sun_path, path.data(), path.size());
    length = static_cast<int>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    return std::nullopt;
}

// unix_address for a service that names a path, after the file grant's check
// (granted_path): `creating` for bind and listen, which make the name. The
// system is given the path as the program wrote it: Windows AF_UNIX takes
// the UTF-8 text, and the check resolved the same text an instant before.
std::optional<std::uint32_t> granted_unix_address(const Capabilities& capabilities,
                                                  const std::vector<ResolvedPath>& prefixes, const std::string& path,
                                                  bool creating, sockaddr_un& out, int& length) {
    if (const auto failure = unix_address(path, out, length)) return failure;
    if (const auto granted = granted_path(capabilities, prefixes, path, !creating); granted.error != 0) {
        return granted.error;
    }
    return std::nullopt;
}

// Windows refuses a connection to a Unix-domain path that does not exist
// with WSAECONNREFUSED; POSIX answers ENOENT, which is NotFound.
std::uint32_t unix_connect_error(const std::string& path, int error) {
    if (error == WSAECONNREFUSED) {
        const auto name = platform::try_to_utf16(path);
        if (name && ::GetFileAttributesW(name->c_str()) == INVALID_FILE_ATTRIBUTES) {
            const DWORD missing = ::GetLastError();
            if (missing == ERROR_FILE_NOT_FOUND || missing == ERROR_PATH_NOT_FOUND) return host_error::not_found;
        }
    }
    return host_error::from_wsa(error);
}

// Waits until `socket` has `events` or the deadline passes: 1 ready, 0 timed
// out, -1 failed (the Winsock error is set). A zero timeout waits without
// limit.
int wait_for_events(NativeSocket socket, short events, std::int64_t timeout_nanos) {
    const bool limited = timeout_nanos > 0;
    const auto deadline = socket_deadline(limited ? timeout_nanos : 0);
    for (;;) {
        int milliseconds = -1;
        if (limited) {
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return 0;
            milliseconds = timeout_milliseconds(left);
        }
        platform::PollItem entry{socket, events, 0};
        const int ready = platform::poll(std::span(&entry, 1), milliseconds);
        if (ready > 0) return 1;
        if (ready == 0) {
            if (!limited) continue;
            return 0;
        }
        if (::WSAGetLastError() != WSAEINTR) return -1;
    }
}

int wait_readable(NativeSocket socket, std::int64_t timeout_nanos) {
    return wait_for_events(socket, platform::poll_in, timeout_nanos);
}

// The sender's numeric address and port.
void sender_of(const sockaddr_storage& from, int length, std::string& address, std::int32_t& port) {
    char host[NI_MAXHOST] = {};
    char service[NI_MAXSERV] = {};
    if (::getnameinfo(reinterpret_cast<const sockaddr*>(&from), length, host, sizeof host, service, sizeof service,
                      NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
        address = host;
        port = std::atoi(service);
    }
}

// The largest datagram that UDP_RECV_MAX_COALESCED_SIZE lets the stack
// build: 65,535 bytes less the 8-byte UDP header, the value MsQuic uses.
constexpr DWORD max_coalesced_bytes = 65535 - 8;

// The socket's protocol: option 15, and the protocol that a TCP or UDP level
// option needs.
std::optional<int> protocol_of(NativeSocket socket) {
    WSAPROTOCOL_INFOW info{};
    int length = sizeof info;
    if (::getsockopt(socket, SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info), &length) != 0) {
        return std::nullopt;
    }
    return info.iProtocol;
}

struct OptionSpec {
    int level;
    int name;
};

// The option numbers of neura.net.option.set and get (W14). 1 is
// SO_EXCLUSIVEADDRUSE, because SO_REUSEADDR on Windows lets another socket
// take over a bound port; 2 (SO_REUSEPORT) and 5 (TCP_USER_TIMEOUT, whose
// TCP_MAXRT counterpart counts whole seconds) have no Windows form; 13 and
// 14 are the UDP segmentation options of Windows 10 2004; 15 is read from
// SO_PROTOCOL_INFOW (protocol_of).
std::optional<OptionSpec> option_of(std::int32_t option) {
    switch (option) {
    case 1: return OptionSpec{SOL_SOCKET, SO_EXCLUSIVEADDRUSE};
    case 3: return OptionSpec{IPPROTO_TCP, TCP_NODELAY};
    case 4: return OptionSpec{IPPROTO_TCP, TCP_FASTOPEN};
    case 6: return OptionSpec{SOL_SOCKET, SO_KEEPALIVE};
    case 7: return OptionSpec{IPPROTO_TCP, TCP_KEEPIDLE};
    case 8: return OptionSpec{IPPROTO_TCP, TCP_KEEPINTVL};
    case 9: return OptionSpec{IPPROTO_TCP, TCP_KEEPCNT};
    case 10: return OptionSpec{SOL_SOCKET, SO_RCVBUF};
    case 11: return OptionSpec{SOL_SOCKET, SO_SNDBUF};
    case 12: return OptionSpec{SOL_SOCKET, SO_BROADCAST};
    // A send of more than this many bytes leaves as datagrams of this size
    // (0 turns it off), as UDP_SEGMENT does.
    case 13: return OptionSpec{IPPROTO_UDP, UDP_SEND_MSG_SIZE};
    // Receive coalescing, a switch as UDP_GRO is: on sets the largest
    // coalesced datagram, off sets 0, and reading it gives 1 or 0.
    case 14: return OptionSpec{IPPROTO_UDP, UDP_RECV_MAX_COALESCED_SIZE};
    case 15: return OptionSpec{SOL_SOCKET, SO_PROTOCOL_INFOW};
    default: return std::nullopt;
    }
}

bool known_option(std::int32_t option) { return option >= 1 && option <= 15; }
bool read_only_option(std::int32_t option) { return option == 15; }

// Whether the option's level fits the socket: a TCP option of a UDP or Unix
// socket, or a UDP option of a stream, is Unsupported, as ENOPROTOOPT and
// EOPNOTSUPP are on POSIX, where Winsock answers WSAEINVAL as it does for a
// value it refuses.
bool option_fits(NativeSocket socket, const OptionSpec& spec) {
    if (spec.level != IPPROTO_TCP && spec.level != IPPROTO_UDP) return true;
    const auto protocol = protocol_of(socket);
    return !protocol || *protocol == spec.level || (*protocol == IPPROTO_MPTCP && spec.level == IPPROTO_TCP);
}

bool unsupported_option_error(int error) { return error == WSAENOPROTOOPT || error == WSAEOPNOTSUPP; }

} // namespace

void add_socket_transport_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities,
                                   const std::vector<ResolvedPath>& prefixes_in) {
    auto* sockets = &tables;
    const auto* granted = &capabilities;
    const auto* prefixes = &prefixes_in;
    const auto remember = [sockets](NativeSocket socket, bool listener, bool datagram) {
        const auto id = sockets->next_socket++;
        sockets->sockets[id] = {socket, listener, datagram};
        return HostCompletion::ok(int64_value(id));
    };
    const auto find = [sockets](const HostValue& id) -> StandardServices::Tables::Socket* {
        const auto found = sockets->sockets.find(as_int64(id));
        return found == sockets->sockets.end() || found->second.raw ? nullptr : &found->second;
    };
    const auto full = [sockets] { return sockets->sockets.size() >= max_open_ids; };
    const auto unsupported = [granted](const HostRequest&) {
        return granted->net ? fail(host_error::unsupported) : denied();
    };

    const auto udp_bind = [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& host = request.arguments.at(0).bytes;
        const auto port = as_int32(request.arguments.at(1));
        if (const auto failure = start_sockets()) return fail(*failure);
        sockaddr_storage address{};
        int length = 0;
        if (!valid_port(port) || !numeric_address(host, port, address, length)) return fail(host_error::invalid_input);
        if (full()) return fail(host_error::other);
        const auto socket = new_socket(address.ss_family, SOCK_DGRAM);
        if (socket == invalid_native_socket) return wsa_failure();
        if (request.arguments.size() == 4) {
            if (const auto failure = set_socket_options(socket, request.arguments.at(2), request.arguments.at(3))) {
                platform::close_socket(socket);
                return fail(*failure);
            }
        }
        if (::bind(socket, reinterpret_cast<sockaddr*>(&address), length) != 0) {
            const auto failure = wsa_failure();
            platform::close_socket(socket);
            return failure;
        }
        // A datagram to a port that nothing serves makes Windows fail the
        // socket's next receive with WSAECONNRESET (or WSAENETRESET when its
        // time to live ran out); an unconnected POSIX socket reports neither.
        for (const DWORD code : {static_cast<DWORD>(SIO_UDP_CONNRESET), static_cast<DWORD>(SIO_UDP_NETRESET)}) {
            BOOL report = FALSE;
            DWORD bytes = 0;
            ::WSAIoctl(socket, code, &report, sizeof report, nullptr, 0, &bytes, nullptr, nullptr);
        }
        return remember(socket, false, true);
    };
    add(signature("neura.net.udp.bind", {text(), int32()}, int64()), udp_bind);
    add({"neura.net.udp.bind", 2, {text(), int32(), option_numbers(), option_values()}, int64(), uint32()}, udp_bind);

    add(signature("neura.net.udp.send_to", {int64(), text(), int32(), byte_list()}, int32()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            auto* socket = find(request.arguments.at(0));
            const auto& host = request.arguments.at(1).bytes;
            const auto port = as_int32(request.arguments.at(2));
            const auto& bytes = request.arguments.at(3).bytes;
            sockaddr_storage address{};
            int length = 0;
            if (!socket || !socket->datagram || socket->raw || !valid_port(port) || !numeric_address(host, port, address, length)) {
                return fail(host_error::invalid_input);
            }
            const auto size = static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX));
            int sent;
            do {
                sent = ::sendto(socket->descriptor, bytes.data(), size, 0, reinterpret_cast<sockaddr*>(&address), length);
            } while (sent < 0 && ::WSAGetLastError() == WSAEINTR);
            if (sent < 0) return wsa_failure();
            return HostCompletion::ok(int32_value(sent));
        });

    // One datagram: the bytes, the sender's address text, and its port. A
    // datagram longer than the maximum is truncated to it, as on POSIX, where
    // Winsock fills the buffer and reports WSAEMSGSIZE.
    add(signature("neura.net.udp.receive_from", {int64(), int32(), int64()}, address_result()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            auto* socket = find(request.arguments.at(0));
            const auto max = as_int32(request.arguments.at(1));
            const auto timeout = as_int64(request.arguments.at(2));
            if (!socket || !socket->datagram || socket->raw || max < 1 || timeout < 0) return fail(host_error::invalid_input);
            const int ready = wait_readable(socket->descriptor, timeout);
            if (ready == 0) return fail(host_error::timed_out);
            if (ready < 0) return wsa_failure();
            std::string bytes(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes), '\0');
            sockaddr_storage from{};
            int length = sizeof from;
            int got;
            int error = 0;
            do {
                length = sizeof from;
                got = ::recvfrom(socket->descriptor, bytes.data(), static_cast<int>(bytes.size()), 0,
                                 reinterpret_cast<sockaddr*>(&from), &length);
                error = got < 0 ? ::WSAGetLastError() : 0;
            } while (got < 0 && error == WSAEINTR);
            if (got < 0 && error == WSAEMSGSIZE) got = static_cast<int>(bytes.size());
            if (got < 0) return fail(host_error::from_wsa(error));
            bytes.resize(static_cast<std::size_t>(got));
            std::string address;
            std::int32_t port = 0;
            sender_of(from, length, address, port);
            return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), bytes_value(std::move(address)),
                                                   int32_value(port)}));
        });

    add(signature("neura.net.unix.connect", {text()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& path = request.arguments.at(0).bytes;
        sockaddr_un address{};
        int length = 0;
        if (const auto failure = granted_unix_address(*granted, *prefixes, path, false, address, length)) {
            return fail(*failure);
        }
        if (const auto failure = start_sockets()) return fail(*failure);
        if (full()) return fail(host_error::other);
        const auto socket = new_socket(AF_UNIX, SOCK_STREAM);
        if (socket == invalid_native_socket) return wsa_failure();
        int result;
        int error = 0;
        do {
            result = ::connect(socket, reinterpret_cast<sockaddr*>(&address), length);
            error = result != 0 ? ::WSAGetLastError() : 0;
        } while (result != 0 && error == WSAEINTR);
        if (result != 0) {
            platform::close_socket(socket);
            return fail(unix_connect_error(path, error));
        }
        return remember(socket, false, false);
    });

    add(signature("neura.net.unix.listen", {text()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        sockaddr_un address{};
        int length = 0;
        if (const auto failure =
                granted_unix_address(*granted, *prefixes, request.arguments.at(0).bytes, true, address, length)) {
            return fail(*failure);
        }
        if (const auto failure = start_sockets()) return fail(*failure);
        if (full()) return fail(host_error::other);
        const auto socket = new_socket(AF_UNIX, SOCK_STREAM);
        if (socket == invalid_native_socket) return wsa_failure();
        if (::bind(socket, reinterpret_cast<sockaddr*>(&address), length) != 0 || ::listen(socket, 128) != 0) {
            const auto failure = wsa_failure();
            platform::close_socket(socket);
            return failure;
        }
        return remember(socket, true, false);
    });

    // Windows AF_UNIX has no datagram sockets.
    add(signature("neura.net.unix.datagram", {text()}, int64()), unsupported);
    add(signature("neura.net.unix.send_to", {int64(), text(), byte_list()}, int32()), unsupported);
    add(signature("neura.net.unix.receive_from", {int64(), int32(), int64()}, address_result()), unsupported);

    add(signature("neura.net.option.set", {int64(), int32(), int64()}, void_type()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        if (!socket || socket->pipe) return fail(host_error::invalid_input);
        const auto error = set_socket_option(socket->descriptor, as_int32(request.arguments.at(1)),
                                             as_int64(request.arguments.at(2)));
        return error ? fail(*error) : HostCompletion::ok();
    });

    add(signature("neura.net.option.get", {int64(), int32()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        const auto option = as_int32(request.arguments.at(1));
        if (!socket || !known_option(option)) return fail(host_error::invalid_input);
        const auto spec = option_of(option);
        if (!spec || !option_fits(socket->descriptor, *spec)) return fail(host_error::unsupported);
        if (option == 15) {
            const auto protocol = protocol_of(socket->descriptor);
            if (!protocol) return wsa_failure();
            return HostCompletion::ok(int64_value(*protocol));
        }
        // Some options are a one-byte BOOLEAN, which fills the low byte.
        DWORD number = 0;
        int length = sizeof number;
        if (::getsockopt(socket->descriptor, spec->level, spec->name, reinterpret_cast<char*>(&number), &length) != 0) {
            return unsupported_option_error(::WSAGetLastError()) ? fail(host_error::unsupported) : wsa_failure();
        }
        if (option == 14) number = number != 0 ? 1 : 0;
        return HostCompletion::ok(int64_value(static_cast<std::int32_t>(number)));
    });

    add(signature("neura.net.resolve", {text(), int32()}, text_list()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& host = request.arguments.at(0).bytes;
        const auto family = as_int32(request.arguments.at(1));
        if (!usable_text(host) || (family != 0 && family != 4 && family != 6)) return fail(host_error::invalid_input);
        if (const auto failure = start_sockets()) return fail(*failure);
        // Text that is not UTF-8 names no host.
        const auto name = platform::try_to_utf16(host);
        if (!name || numeric_shorthand(host)) return fail(host_error::not_found);
        ADDRINFOW hints{};
        hints.ai_family = family == 4 ? AF_INET : family == 6 ? AF_INET6 : AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        ADDRINFOW* found = nullptr;
        if (const int code = ::GetAddrInfoW(name->c_str(), nullptr, &hints, &found); code != 0) {
            return fail(code == WSAHOST_NOT_FOUND ? host_error::not_found : host_error::other);
        }
        HostValue list;
        for (const auto* entry = found; entry != nullptr; entry = entry->ai_next) {
            char text_form[NI_MAXHOST] = {};
            if (::getnameinfo(entry->ai_addr, static_cast<socklen_t>(entry->ai_addrlen), text_form, sizeof text_form,
                              nullptr, 0, NI_NUMERICHOST) != 0) {
                continue;
            }
            const std::string address = text_form;
            const bool seen = std::any_of(list.elements.begin(), list.elements.end(),
                                          [&](const HostValue& value) { return value.bytes == address; });
            if (!seen) list.elements.push_back(bytes_value(address));
        }
        ::FreeAddrInfoW(found);
        return HostCompletion::ok(std::move(list));
    });

    // A datagram, or with option 14 several coalesced datagrams of one size,
    // and that size: the bytes, the sender's address and port, and the
    // segment size (UDP_COALESCED_INFO, or the byte count when the stack did
    // not coalesce). WSARecvMsg is Winsock's recvmsg.
    add(signature("neura.net.udp.receive_segments", {int64(), int32(), int64()}, segments_result()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            auto* socket = find(request.arguments.at(0));
            const auto max = as_int32(request.arguments.at(1));
            const auto timeout = as_int64(request.arguments.at(2));
            if (!socket || !socket->datagram || socket->raw || max < 1 || timeout < 0) return fail(host_error::invalid_input);
            GUID guid = WSAID_WSARECVMSG;
            LPFN_WSARECVMSG receive_message = nullptr;
            DWORD returned = 0;
            if (::WSAIoctl(socket->descriptor, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof guid,
                           &receive_message, sizeof receive_message, &returned, nullptr, nullptr) != 0 ||
                receive_message == nullptr) {
                return wsa_failure();
            }
            const int ready = wait_readable(socket->descriptor, timeout);
            if (ready == 0) return fail(host_error::timed_out);
            if (ready < 0) return wsa_failure();
            std::string bytes(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes), '\0');
            sockaddr_storage from{};
            WSABUF data{static_cast<ULONG>(bytes.size()), bytes.data()};
            alignas(WSACMSGHDR) char control[WSA_CMSG_SPACE(sizeof(DWORD))] = {};
            WSAMSG message{};
            DWORD got = 0;
            int error = 0;
            do {
                message = WSAMSG{};
                message.name = reinterpret_cast<sockaddr*>(&from);
                message.namelen = sizeof from;
                message.lpBuffers = &data;
                message.dwBufferCount = 1;
                message.Control = WSABUF{sizeof control, control};
                got = 0;
                error = receive_message(socket->descriptor, &message, &got, nullptr, nullptr) != 0 ? ::WSAGetLastError()
                                                                                                    : 0;
            } while (error == WSAEINTR);
            if (error == WSAEMSGSIZE) {
                got = static_cast<DWORD>(bytes.size());
            } else if (error != 0) {
                return fail(host_error::from_wsa(error));
            }
            bytes.resize(static_cast<std::size_t>(got));
            std::int32_t segment = static_cast<std::int32_t>(got);
            for (auto* header = WSA_CMSG_FIRSTHDR(&message); header; header = WSA_CMSG_NXTHDR(&message, header)) {
                if (header->cmsg_level == IPPROTO_UDP && header->cmsg_type == UDP_COALESCED_INFO) {
                    DWORD size = 0;
                    std::memcpy(&size, WSA_CMSG_DATA(header), sizeof size);
                    if (size > 0) segment = static_cast<std::int32_t>(size);
                }
            }
            std::string address;
            std::int32_t port = 0;
            sender_of(from, message.namelen, address, port);
            return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), bytes_value(std::move(address)),
                                                   int32_value(port), int32_value(segment)}));
        });

    // Ask Winsock for MPTCP by protocol number. A host with no protocol
    // provider answers Unsupported; a TCP fallback would silently ignore
    // the caller's transport choice.
    const auto mptcp_failure = [] {
        const auto error = ::WSAGetLastError();
        if (error == WSAEPROTONOSUPPORT || error == WSAESOCKTNOSUPPORT || error == WSAEPROTOTYPE ||
            error == WSAEINVAL || error == WSAEOPNOTSUPP || error == WSAEAFNOSUPPORT) {
            return fail(host_error::unsupported);
        }
        return fail(host_error::from_wsa(error));
    };
    const auto mptcp_listen = [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto port = as_int32(request.arguments.at(1));
        if (const auto failure = start_sockets()) return fail(*failure);
        sockaddr_storage address{};
        int length = 0;
        if (!valid_port(port) || !numeric_address(request.arguments.at(0).bytes, port, address, length)) {
            return fail(host_error::invalid_input);
        }
        if (full()) return fail(host_error::other);
        const auto socket = new_socket(address.ss_family, SOCK_STREAM, IPPROTO_MPTCP);
        if (socket == invalid_native_socket) return mptcp_failure();
        if (request.arguments.size() == 4) {
            if (const auto failure = set_socket_options(socket, request.arguments.at(2), request.arguments.at(3))) {
                platform::close_socket(socket);
                return fail(*failure);
            }
        }
        if (::bind(socket, reinterpret_cast<sockaddr*>(&address), length) != 0 || ::listen(socket, 128) != 0) {
            const auto failure = wsa_failure();
            platform::close_socket(socket);
            return failure;
        }
        return remember(socket, true, false);
    };
    add(signature("neura.net.mptcp.listen", {text(), int32()}, int64()), mptcp_listen);
    add({"neura.net.mptcp.listen", 2, {text(), int32(), option_numbers(), option_values()}, int64(), uint32()},
        mptcp_listen);

    add(signature("neura.net.mptcp.connect", {text(), int32(), int64()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto port = as_int32(request.arguments.at(1));
        const auto timeout = as_int64(request.arguments.at(2));
        if (const auto failure = start_sockets()) return fail(*failure);
        sockaddr_storage address{};
        int length = 0;
        if (!valid_port(port) || timeout < 0 ||
            !numeric_address(request.arguments.at(0).bytes, port, address, length)) {
            return fail(host_error::invalid_input);
        }
        if (full()) return fail(host_error::other);
        const auto socket = new_socket(address.ss_family, SOCK_STREAM, IPPROTO_MPTCP);
        if (socket == invalid_native_socket) return mptcp_failure();
        const auto close_with = [socket](HostCompletion completion) {
            platform::close_socket(socket);
            return completion;
        };
        if (!platform::set_nonblocking(socket)) return close_with(wsa_failure());
        if (::connect(socket, reinterpret_cast<sockaddr*>(&address), length) != 0) {
            const int error = ::WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS) {
                return close_with(fail(host_error::from_wsa(error)));
            }
            const int ready = wait_for_events(socket, platform::poll_out, timeout);
            if (ready == 0) return close_with(fail(host_error::timed_out));
            if (ready < 0) return close_with(wsa_failure());
            int problem = 0;
            int size = sizeof problem;
            if (::getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&problem), &size) != 0) {
                return close_with(wsa_failure());
            }
            if (problem != 0) return close_with(fail(host_error::from_wsa(problem)));
        }
        if (!platform::set_nonblocking(socket, false)) return close_with(wsa_failure());
        return remember(socket, false, false);
    });

    // splice(2) and its pipes are Linux's.
    add(signature("neura.net.pipe", {}, tuple({int64(), int64()})), unsupported);
    add(signature("neura.net.splice", {int64(), int64(), int64()}, int64()), unsupported);

}

#else

namespace {

HostCompletion errno_failure() { return fail(host_error::from_errno(errno)); }

bool valid_port(std::int32_t port) { return port >= 0 && port <= 65535; }

int new_socket(int family, int type, int protocol = 0) {
    const int descriptor = ::socket(family, type, protocol);
    if (descriptor < 0) return descriptor;
    ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return descriptor;
}

// A numeric IPv4 or IPv6 address, "localhost", or the empty host (any
// address, for binding). Names other than localhost go through
// neura.net.resolve first, so the datagram services never block on DNS.
bool numeric_address(const std::string& host, std::int32_t port, sockaddr_storage& out, socklen_t& length) {
    if (host.find('\0') != std::string::npos || padded_ipv4(host)) return false;
    std::memset(&out, 0, sizeof out);
    const std::string text = host.empty() ? "0.0.0.0" : host == "localhost" ? "127.0.0.1" : host;
    auto* v4 = reinterpret_cast<sockaddr_in*>(&out);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&out);
    if (strict_inet_pton(AF_INET, text.c_str(), &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(static_cast<std::uint16_t>(port));
        length = sizeof(sockaddr_in);
        return true;
    }
    if (strict_inet_pton(AF_INET6, text.c_str(), &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(static_cast<std::uint16_t>(port));
        length = sizeof(sockaddr_in6);
        return true;
    }
    return false;
}

// A Unix-domain address. On Linux a path that starts with '@' names the
// abstract namespace; the '@' becomes the leading NUL byte.
bool unix_address(const std::string& path, sockaddr_un& out, socklen_t& length) {
    std::memset(&out, 0, sizeof out);
    out.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof out.sun_path) return false;
#ifdef __linux__
    if (path.front() == '@') {
        if (path.find('\0') != std::string::npos) return false;
        std::memcpy(out.sun_path + 1, path.data() + 1, path.size() - 1);
        length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
        return true;
    }
#endif
    if (path.find('\0') != std::string::npos || path.front() == '@') return false;
    std::memcpy(out.sun_path, path.data(), path.size());
    length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    return true;
}

// Why unix_address refused a path: an abstract name off Linux is
// Unsupported (Std.Net.Core.UnixAddr), anything else InvalidInput.
HostCompletion unix_address_failure(const std::string& path) {
#ifndef __linux__
    if (!path.empty() && path.front() == '@' && path.size() < sizeof(sockaddr_un::sun_path) &&
        path.find('\0') == std::string::npos) {
        return fail(host_error::unsupported);
    }
#endif
    (void)path;
    return fail(host_error::invalid_input);
}

// unix_address for a service that names a path, with the file grant's check
// for a pathname socket; an abstract name needs only the network grant.
// `creating` for bind and listen, which make the name, so its final component
// is not followed. This is the one place the socket services check a path.
// Under prefixes the path is resolved once and walked from the directory
// above the prefix without following a link (check_path_at, as the file
// services do); `held` keeps that directory open, and the system is given
// the name below it through the descriptor (CheckedPath::descriptor_path), so
// a directory replaced by a link after the check is not followed. Where no
// such form exists or it is too long for sun_path, the system is given the
// resolved text, whose components it then looks up again. A connect or
// send_to follows a link put in place of the final component itself, as
// connect(2) has no form that refuses one.
std::optional<HostCompletion> granted_unix_address(const Capabilities& capabilities,
                                                   const std::vector<ResolvedPath>& prefixes,
                                                   const std::string& path, bool creating, sockaddr_un& out,
                                                   socklen_t& length, CheckedPath& held) {
    if (!unix_address(path, out, length)) return unix_address_failure(path);
    if (path.front() == '@') return std::nullopt;
    if (prefixes.empty()) {
        const auto granted = granted_path(capabilities, prefixes, path, !creating);
        if (granted.error != 0) return fail(granted.error);
        return std::nullopt;
    }
    held = check_path_at(capabilities, prefixes, path, !creating);
    if (held.error != 0) return fail(held.error);
    sockaddr_un resolved{};
    socklen_t resolved_length = 0;
    const auto through = held.descriptor_path();
    if (!through.empty() && unix_address(through, resolved, resolved_length)) {
        out = resolved;
        length = resolved_length;
        return std::nullopt;
    }
    const auto granted = granted_path(capabilities, prefixes, path, !creating);
    if (granted.error != 0) return fail(granted.error);
    if (granted.path != path && unix_address(granted.path, resolved, resolved_length)) {
        out = resolved;
        length = resolved_length;
    }
    return std::nullopt;
}

std::string unix_path(const sockaddr_un& address, socklen_t length) {
    const auto offset = offsetof(sockaddr_un, sun_path);
    if (length <= offset) return {};
    const auto size = static_cast<std::size_t>(length) - offset;
#ifdef __linux__
    if (address.sun_path[0] == '\0') return "@" + std::string(address.sun_path + 1, size - 1);
#else
    // No abstract namespace: a path that starts with NUL is an unnamed
    // sender, which BSD systems report with a zeroed address.
    if (address.sun_path[0] == '\0') return {};
#endif
    return std::string(address.sun_path, strnlen(address.sun_path, size));
}

// Waits for input: 1 ready, 0 timed out, -1 failed. Zero waits without limit.
int wait_readable(int descriptor, std::int64_t timeout_nanos) {
    const bool limited = timeout_nanos > 0;
    const auto deadline = socket_deadline(limited ? timeout_nanos : 0);
    for (;;) {
        int milliseconds = -1;
        if (limited) {
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return 0;
            milliseconds = timeout_milliseconds(left);
        }
        pollfd entry{descriptor, POLLIN, 0};
        const int ready = ::poll(&entry, 1, milliseconds);
        if (ready >= 0 || errno != EINTR) return ready;
    }
}

struct OptionSpec {
    int level;
    int name;
};

// The option numbers of neura.net.option.set and get.
std::optional<OptionSpec> option_of(std::int32_t option) {
    switch (option) {
    case 1: return OptionSpec{SOL_SOCKET, SO_REUSEADDR};
#ifdef SO_REUSEPORT
    case 2: return OptionSpec{SOL_SOCKET, SO_REUSEPORT};
#endif
    case 3: return OptionSpec{IPPROTO_TCP, TCP_NODELAY};
#ifdef TCP_FASTOPEN
    case 4: return OptionSpec{IPPROTO_TCP, TCP_FASTOPEN};
#endif
#ifdef TCP_USER_TIMEOUT
    case 5: return OptionSpec{IPPROTO_TCP, TCP_USER_TIMEOUT};
#endif
    case 6: return OptionSpec{SOL_SOCKET, SO_KEEPALIVE};
#ifdef TCP_KEEPIDLE
    case 7: return OptionSpec{IPPROTO_TCP, TCP_KEEPIDLE};
#elif defined(TCP_KEEPALIVE)
    case 7: return OptionSpec{IPPROTO_TCP, TCP_KEEPALIVE};
#endif
#ifdef TCP_KEEPINTVL
    case 8: return OptionSpec{IPPROTO_TCP, TCP_KEEPINTVL};
#endif
#ifdef TCP_KEEPCNT
    case 9: return OptionSpec{IPPROTO_TCP, TCP_KEEPCNT};
#endif
    case 10: return OptionSpec{SOL_SOCKET, SO_RCVBUF};
    case 11: return OptionSpec{SOL_SOCKET, SO_SNDBUF};
    case 12: return OptionSpec{SOL_SOCKET, SO_BROADCAST};
#ifdef UDP_SEGMENT
    // UDP generic segmentation: a send of more than this many bytes leaves
    // as datagrams of this size (0 turns it off).
    case 13: return OptionSpec{IPPROTO_UDP, UDP_SEGMENT};
#endif
#ifdef UDP_GRO
    // UDP receive coalescing: neura.net.udp.receive_segments may return
    // several datagrams of one size at once.
    case 14: return OptionSpec{IPPROTO_UDP, UDP_GRO};
#endif
#ifdef SO_PROTOCOL
    // The socket's protocol number (6 TCP, 17 UDP, 262 MPTCP); read only.
    case 15: return OptionSpec{SOL_SOCKET, SO_PROTOCOL};
#endif
    default: return std::nullopt;
    }
}

bool known_option(std::int32_t option) { return option >= 1 && option <= 15; }
bool read_only_option(std::int32_t option) { return option == 15; }

// Waits until `descriptor` has `events` or the deadline passes: 1 ready, 0
// timed out, -1 failed. A zero timeout waits without limit.
int wait_for_events(int descriptor, short events, std::int64_t timeout_nanos) {
    const bool limited = timeout_nanos > 0;
    const auto deadline = socket_deadline(limited ? timeout_nanos : 0);
    for (;;) {
        int milliseconds = -1;
        if (limited) {
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return 0;
            milliseconds = timeout_milliseconds(left);
        }
        pollfd entry{descriptor, events, 0};
        const int ready = ::poll(&entry, 1, milliseconds);
        if (ready >= 0 || errno != EINTR) return ready;
    }
}

#ifndef NEURA_NUMERIC_ADDRESSES_ONLY
HostCompletion resolve_addresses(const std::string& host, std::int32_t family, std::size_t limit) {
    HostValue list;
    addrinfo hints{};
    hints.ai_family = family == 4 ? AF_INET : family == 6 ? AF_INET6 : AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (const int code = ::getaddrinfo(host.c_str(), nullptr, &hints, &found); code != 0) {
        return fail(code == EAI_NONAME ? host_error::not_found : host_error::other);
    }
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(found, ::freeaddrinfo);
    for (const auto* entry = found; entry != nullptr; entry = entry->ai_next) {
        char text_form[NI_MAXHOST] = {};
        if (::getnameinfo(entry->ai_addr, entry->ai_addrlen, text_form, sizeof text_form, nullptr, 0,
                          NI_NUMERICHOST) != 0) {
            continue;
        }
        const std::string address = text_form;
        const bool seen = std::any_of(list.elements.begin(), list.elements.end(),
                                      [&](const HostValue& value) { return value.bytes == address; });
        if (!seen) {
            if (list.elements.size() >= limit) return fail(host_error::other);
            list.elements.push_back(bytes_value(address));
        }
    }
    return HostCompletion::ok(std::move(list));
}

#ifdef __linux__
// Workers own the input and the resolver list. The driver alone observes
// the capability, the deadline and any logical retirement of the request.
std::variant<HostCompletion, PendingOperation> begin_resolve(const HostRequest& request, BlockingPool& pool,
                                                            bool granted, std::int64_t deadline) {
    if (!granted) return denied();
    if (!pool.belongs_to_current_process()) return fail(host_error::unsupported);
    const auto& host = request.arguments.at(0).bytes;
    const auto family = as_int32(request.arguments.at(1));
    if (host.size() > max_tcp_dns_host_bytes || !usable_text(host) || (family != 0 && family != 4 && family != 6))
        return fail(host_error::invalid_input);
    if (numeric_shorthand(host)) return fail(host_error::not_found);
    if (deadline != PendingOperation::no_deadline && request.now >= deadline) return fail(host_error::timed_out);
    struct Lookup {
        std::optional<BlockingPool::Ticket> ticket;
        ~Lookup() { if (ticket) ticket->cancel(); }
    };
    auto lookup = std::make_shared<Lookup>();
    auto submitted = pool.submit([](HostValue input) {
        return resolve_addresses(input.bytes, as_int32(input), max_tcp_dns_addresses);
    }, HostValue{static_cast<std::uint64_t>(family), host});
    if (!submitted.ticket) return fail(host_error::busy);
    lookup->ticket = std::move(submitted.ticket);
    PendingOperation op;
    op.wait_source = lookup->ticket->wait_source();
    op.deadline = deadline;
    op.expire = [lookup] {
        lookup->ticket->cancel();
        return fail(host_error::timed_out);
    };
    op.attempt = [lookup](bool cancelled) -> std::optional<HostCompletion> {
        if (cancelled) lookup->ticket->cancel();
        auto result = lookup->ticket->take();
        if (!result) return std::nullopt;
        if (result->outcome == BlockingPool::Outcome::Completed && result->answer)
            return std::move(*result->answer);
        if (result->outcome == BlockingPool::Outcome::Cancelled) return fail(host_error::cancelled);
        if (result->outcome == BlockingPool::Outcome::Stopped) return fail(host_error::busy);
        return fail(host_error::other);
    };
    return op;
}
#endif
#endif

} // namespace

void add_socket_transport_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities,
                                   const std::vector<ResolvedPath>& prefixes_in) {
    auto* sockets = &tables;
    const auto* granted = &capabilities;
    const auto* prefixes = &prefixes_in;
    const auto remember = [sockets](int descriptor, bool listener, bool datagram) {
        const auto id = sockets->next_socket++;
        sockets->sockets[id] = {descriptor, listener, datagram};
        return HostCompletion::ok(int64_value(id));
    };
    const auto find = [sockets](const HostValue& id) -> StandardServices::Tables::Socket* {
        const auto found = sockets->sockets.find(as_int64(id));
        return found == sockets->sockets.end() || found->second.raw ? nullptr : &found->second;
    };
    const auto full = [sockets] { return sockets->sockets.size() >= max_open_ids; };

    // Datagram reception shared by UDP and Unix datagram sockets: the bytes,
    // the sender's address text, and its port (0 for a Unix sender).
    const auto receive_from = [=](const HostRequest& request, bool unix_socket) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        const auto max = as_int32(request.arguments.at(1));
        const auto timeout = as_int64(request.arguments.at(2));
        if (!socket || !socket->datagram || socket->raw || max < 1 || timeout < 0) return fail(host_error::invalid_input);
        const int ready = wait_readable(socket->descriptor, timeout);
        if (ready == 0) return fail(host_error::timed_out);
        if (ready < 0) return errno_failure();
        std::string bytes(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes), '\0');
        sockaddr_storage from{};
        socklen_t length = sizeof from;
        ssize_t got;
        do {
            got = ::recvfrom(socket->descriptor, bytes.data(), bytes.size(), 0, reinterpret_cast<sockaddr*>(&from),
                             &length);
        } while (got < 0 && errno == EINTR);
        if (got < 0) return errno_failure();
        bytes.resize(static_cast<std::size_t>(got));
        std::string address;
        std::int32_t port = 0;
        if (unix_socket) {
            address = unix_path(reinterpret_cast<const sockaddr_un&>(from), length);
        } else {
            char host[NI_MAXHOST] = {};
            char service[NI_MAXSERV] = {};
            if (::getnameinfo(reinterpret_cast<const sockaddr*>(&from), length, host, sizeof host, service,
                              sizeof service, NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
                address = host;
                port = std::atoi(service);
            }
        }
        return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), bytes_value(std::move(address)),
                                               int32_value(port)}));
    };

    const auto udp_bind = [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& host = request.arguments.at(0).bytes;
        const auto port = as_int32(request.arguments.at(1));
        sockaddr_storage address{};
        socklen_t length = 0;
        if (!valid_port(port) || !numeric_address(host, port, address, length)) return fail(host_error::invalid_input);
        if (full()) return fail(host_error::other);
        const int descriptor = new_socket(address.ss_family, SOCK_DGRAM);
        if (descriptor < 0) return errno_failure();
        if (request.arguments.size() == 4) {
            if (const auto failure = set_socket_options(descriptor, request.arguments.at(2), request.arguments.at(3))) {
                platform::close_socket(descriptor);
                return fail(*failure);
            }
        }
        if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, false, true);
    };
    add(signature("neura.net.udp.bind", {text(), int32()}, int64()), udp_bind);
    add({"neura.net.udp.bind", 2, {text(), int32(), option_numbers(), option_values()}, int64(), uint32()}, udp_bind);

    add(signature("neura.net.udp.send_to", {int64(), text(), int32(), byte_list()}, int32()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            auto* socket = find(request.arguments.at(0));
            const auto& host = request.arguments.at(1).bytes;
            const auto port = as_int32(request.arguments.at(2));
            const auto& bytes = request.arguments.at(3).bytes;
            sockaddr_storage address{};
            socklen_t length = 0;
            if (!socket || !socket->datagram || socket->raw || !valid_port(port) || !numeric_address(host, port, address, length)) {
                return fail(host_error::invalid_input);
            }
            ssize_t sent;
            do {
                sent = ::sendto(socket->descriptor, bytes.data(), bytes.size(), 0,
                                reinterpret_cast<sockaddr*>(&address), length);
            } while (sent < 0 && errno == EINTR);
            if (sent < 0) return errno_failure();
            return HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
        });

    add(signature("neura.net.udp.receive_from", {int64(), int32(), int64()}, address_result()),
        [=](const HostRequest& request) { return receive_from(request, false); });

    add(signature("neura.net.unix.connect", {text()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        sockaddr_un address{};
        socklen_t length = 0;
        CheckedPath held;
        if (auto failure =
                granted_unix_address(*granted, *prefixes, request.arguments.at(0).bytes, false, address, length,
                                     held)) {
            return *failure;
        }
        if (full()) return fail(host_error::other);
        const int descriptor = new_socket(AF_UNIX, SOCK_STREAM);
        if (descriptor < 0) return errno_failure();
        int result;
        do {
            result = ::connect(descriptor, reinterpret_cast<sockaddr*>(&address), length);
        } while (result != 0 && errno == EINTR);
        if (result != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, false, false);
    });

    add(signature("neura.net.unix.listen", {text()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        sockaddr_un address{};
        socklen_t length = 0;
        CheckedPath held;
        if (auto failure =
                granted_unix_address(*granted, *prefixes, request.arguments.at(0).bytes, true, address, length,
                                     held)) {
            return *failure;
        }
        if (full()) return fail(host_error::other);
        const int descriptor = new_socket(AF_UNIX, SOCK_STREAM);
        if (descriptor < 0) return errno_failure();
        if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0 || ::listen(descriptor, 128) != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, true, false);
    });

    add(signature("neura.net.unix.datagram", {text()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& path = request.arguments.at(0).bytes;
        sockaddr_un address{};
        socklen_t length = 0;
        // An empty path is an unbound socket, which names no file.
        CheckedPath held;
        if (!path.empty()) {
            if (auto failure = granted_unix_address(*granted, *prefixes, path, true, address, length, held)) {
                return *failure;
            }
        }
        if (full()) return fail(host_error::other);
        const int descriptor = new_socket(AF_UNIX, SOCK_DGRAM);
        if (descriptor < 0) return errno_failure();
        if (!path.empty() && ::bind(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, false, true);
    });

    add(signature("neura.net.unix.send_to", {int64(), text(), byte_list()}, int32()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        sockaddr_un address{};
        socklen_t length = 0;
        if (!socket || !socket->datagram || socket->raw) return fail(host_error::invalid_input);
        CheckedPath held;
        if (auto failure =
                granted_unix_address(*granted, *prefixes, request.arguments.at(1).bytes, false, address, length,
                                     held)) {
            return *failure;
        }
        const auto& bytes = request.arguments.at(2).bytes;
        ssize_t sent;
        do {
            sent = ::sendto(socket->descriptor, bytes.data(), bytes.size(), 0, reinterpret_cast<sockaddr*>(&address),
                            length);
        } while (sent < 0 && errno == EINTR);
        if (sent < 0) return errno_failure();
        return HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
    });

    add(signature("neura.net.unix.receive_from", {int64(), int32(), int64()}, address_result()),
        [=](const HostRequest& request) { return receive_from(request, true); });

    add(signature("neura.net.option.set", {int64(), int32(), int64()}, void_type()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        if (!socket || socket->pipe) return fail(host_error::invalid_input);
        const auto error = set_socket_option(socket->descriptor, as_int32(request.arguments.at(1)),
                                             as_int64(request.arguments.at(2)));
        return error ? fail(*error) : HostCompletion::ok();
    });

    add(signature("neura.net.option.get", {int64(), int32()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        auto* socket = find(request.arguments.at(0));
        const auto option = as_int32(request.arguments.at(1));
        if (!socket || !known_option(option)) return fail(host_error::invalid_input);
        const auto spec = option_of(option);
        if (!spec) return fail(host_error::unsupported);
        int number = 0;
        socklen_t length = sizeof number;
        if (::getsockopt(socket->descriptor, spec->level, spec->name, &number, &length) != 0) {
            return errno == ENOPROTOOPT || errno == EOPNOTSUPP ? fail(host_error::unsupported) : errno_failure();
        }
        return HostCompletion::ok(int64_value(number));
    });

    add(signature("neura.net.resolve", {text(), int32()}, text_list()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& host = request.arguments.at(0).bytes;
        const auto family = as_int32(request.arguments.at(1));
        if (!usable_text(host) || (family != 0 && family != 4 && family != 6)) return fail(host_error::invalid_input);
        if (numeric_shorthand(host)) return fail(host_error::not_found);
#ifdef NEURA_NUMERIC_ADDRESSES_ONLY
        HostValue list;
        sockaddr_storage address{};
        socklen_t length = 0;
        if (!numeric_address(host, 0, address, length)) return fail(host_error::unsupported);
        char text_form[NI_MAXHOST] = {};
        ::getnameinfo(reinterpret_cast<sockaddr*>(&address), length, text_form, sizeof text_form, nullptr, 0,
                      NI_NUMERICHOST);
        list.elements.push_back(bytes_value(text_form));
        return HostCompletion::ok(std::move(list));
#else
        return resolve_addresses(host, family, std::numeric_limits<std::size_t>::max());
#endif
    });

    // A datagram, or with UDP_GRO (option 14) several coalesced datagrams of
    // one size, and that size: the bytes, the sender's address and port, and
    // the segment size (the byte count when the kernel did not coalesce).
    add(signature("neura.net.udp.receive_segments", {int64(), int32(), int64()}, segments_result()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            auto* socket = find(request.arguments.at(0));
            const auto max = as_int32(request.arguments.at(1));
            const auto timeout = as_int64(request.arguments.at(2));
            if (!socket || !socket->datagram || socket->raw || max < 1 || timeout < 0) return fail(host_error::invalid_input);
            const int ready = wait_readable(socket->descriptor, timeout);
            if (ready == 0) return fail(host_error::timed_out);
            if (ready < 0) return errno_failure();
            std::string bytes(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes), '\0');
            sockaddr_storage from{};
            iovec vector{bytes.data(), bytes.size()};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
            msghdr message{};
            message.msg_name = &from;
            message.msg_namelen = sizeof from;
            message.msg_iov = &vector;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof control;
            ssize_t got;
            do {
                got = ::recvmsg(socket->descriptor, &message, 0);
            } while (got < 0 && errno == EINTR);
            if (got < 0) return errno_failure();
            bytes.resize(static_cast<std::size_t>(got));
            std::int32_t segment = static_cast<std::int32_t>(got);
#ifdef UDP_GRO
            for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
                if (header->cmsg_level == IPPROTO_UDP && header->cmsg_type == UDP_GRO) {
                    int size = 0;
                    std::memcpy(&size, CMSG_DATA(header), sizeof size);
                    if (size > 0) segment = size;
                }
            }
#endif
            char host[NI_MAXHOST] = {};
            char service[NI_MAXSERV] = {};
            std::string address;
            std::int32_t port = 0;
            if (::getnameinfo(reinterpret_cast<const sockaddr*>(&from), message.msg_namelen, host, sizeof host, service,
                              sizeof service, NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
                address = host;
                port = std::atoi(service);
            }
            return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), bytes_value(std::move(address)),
                                                   int32_value(port), int32_value(segment)}));
        });

    // Multipath TCP (Linux 5.6 and later): a listener or a connection made
    // with IPPROTO_MPTCP, numeric addresses only. The streams are ordinary
    // entries of the socket table. A kernel without MPTCP, or with it turned
    // off (net.mptcp.enabled), answers unsupported.
    const auto mptcp_socket = [](int family) {
#ifdef __linux__
        const int descriptor = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_MPTCP);
        return descriptor;
#else
        (void)family;
        errno = EPROTONOSUPPORT;
        return -1;
#endif
    };
    const auto mptcp_failure = [] {
        return errno == EPROTONOSUPPORT || errno == EINVAL || errno == ENOPROTOOPT || errno == EAFNOSUPPORT
            ? fail(host_error::unsupported) : errno_failure();
    };

    const auto mptcp_listen = [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto port = as_int32(request.arguments.at(1));
        sockaddr_storage address{};
        socklen_t length = 0;
        if (!valid_port(port) || !numeric_address(request.arguments.at(0).bytes, port, address, length)) {
            return fail(host_error::invalid_input);
        }
        if (full()) return fail(host_error::other);
        const int descriptor = mptcp_socket(address.ss_family);
        if (descriptor < 0) return mptcp_failure();
        const int one = 1;
        ::setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (request.arguments.size() == 4) {
            if (const auto failure = set_socket_options(descriptor, request.arguments.at(2), request.arguments.at(3))) {
                ::close(descriptor);
                return fail(*failure);
            }
        }
        if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0 || ::listen(descriptor, 128) != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, true, false);
    };
    add(signature("neura.net.mptcp.listen", {text(), int32()}, int64()), mptcp_listen);
    add({"neura.net.mptcp.listen", 2, {text(), int32(), option_numbers(), option_values()}, int64(), uint32()},
        mptcp_listen);

    add(signature("neura.net.mptcp.connect", {text(), int32(), int64()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto port = as_int32(request.arguments.at(1));
        const auto timeout = as_int64(request.arguments.at(2));
        sockaddr_storage address{};
        socklen_t length = 0;
        if (!valid_port(port) || timeout < 0 ||
            !numeric_address(request.arguments.at(0).bytes, port, address, length)) {
            return fail(host_error::invalid_input);
        }
        if (full()) return fail(host_error::other);
        const int descriptor = mptcp_socket(address.ss_family);
        if (descriptor < 0) return mptcp_failure();
        const int flags = ::fcntl(descriptor, F_GETFL);
        ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
        if (::connect(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0) {
            if (errno != EINPROGRESS) {
                const auto failure = errno_failure();
                ::close(descriptor);
                return failure;
            }
            const int ready = wait_for_events(descriptor, POLLOUT, timeout);
            int error = 0;
            socklen_t size = sizeof error;
            if (ready <= 0 || ::getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
                if (ready > 0) errno = error;
                const auto failure = ready == 0 ? fail(host_error::timed_out) : errno_failure();
                ::close(descriptor);
                return failure;
            }
        }
        ::fcntl(descriptor, F_SETFL, flags);
        return remember(descriptor, false, false);
    });

    // A pipe for neura.net.splice: its read end and its write end, as two
    // entries of the socket table.
    add(signature("neura.net.pipe", {}, tuple({int64(), int64()})), [=](const HostRequest&) {
        if (!granted->net) return denied();
#ifdef __linux__
        if (sockets->sockets.size() + 2 > max_open_ids) return fail(host_error::other);
        int ends[2];
        if (::pipe2(ends, O_CLOEXEC) != 0) return errno_failure();
        const auto read_end = remember(ends[0], false, false);
        sockets->sockets[as_int64(read_end.value)].pipe = true;
        const auto write_end = remember(ends[1], false, false);
        sockets->sockets[as_int64(write_end.value)].pipe = true;
        return HostCompletion::ok(tuple_value({read_end.value, write_end.value}));
#else
        return fail(host_error::unsupported);
#endif
    });

    // Moves up to `count` bytes from one entry to another inside the kernel
    // with splice(2): a stream socket into a pipe's write end, or a pipe's
    // read end into a stream socket (or another pipe). The bytes never reach
    // the NVM. Returns the count moved; 0 at the end of the input. Waits for
    // the input to be readable and the output writable.
    add(signature("neura.net.splice", {int64(), int64(), int64()}, int64()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
#ifdef __linux__
        auto* from = find(request.arguments.at(0));
        auto* to = find(request.arguments.at(1));
        const auto count = as_int64(request.arguments.at(2));
        if (!from || !to || from == to || count < 1 || (!from->pipe && !to->pipe) || from->listener ||
            to->listener || from->datagram || to->datagram) {
            return fail(host_error::invalid_input);
        }
        const auto chunk = static_cast<std::size_t>(std::min<std::int64_t>(count, 1 << 30));
        for (;;) {
            const auto moved = ::splice(from->descriptor, nullptr, to->descriptor, nullptr, chunk,
                                        SPLICE_F_MOVE | SPLICE_F_NONBLOCK);
            if (moved >= 0) return HostCompletion::ok(int64_value(moved));
            if (errno == EINTR) continue;
            if (errno != EAGAIN) return errno_failure();
            // Both sides must be ready; waiting on either alone could spin.
            if (wait_for_events(from->descriptor, POLLIN, 0) < 0 || wait_for_events(to->descriptor, POLLOUT, 0) < 0) {
                return errno_failure();
            }
        }
#else
        (void)request;
        return fail(host_error::unsupported);
#endif
    });

}

#endif

std::optional<std::uint32_t> set_socket_option(NativeSocket socket, std::int32_t option, std::int64_t value) {
    if (!known_option(option) || read_only_option(option) || value < 0 || value > INT32_MAX) {
        return host_error::invalid_input;
    }
    const auto spec = option_of(option);
    if (!spec) return host_error::unsupported;
#ifdef _WIN32
    if (!option_fits(socket, *spec)) return host_error::unsupported;
    const DWORD number = option == 14 && value != 0 ? max_coalesced_bytes : static_cast<DWORD>(value);
    if (::setsockopt(socket, spec->level, spec->name, reinterpret_cast<const char*>(&number), sizeof number) != 0) {
        const int error = ::WSAGetLastError();
        return unsupported_option_error(error) ? host_error::unsupported : host_error::from_wsa(error);
    }
#else
    const int number = static_cast<int>(value);
    if (::setsockopt(socket, spec->level, spec->name, &number, sizeof number) != 0) {
        return errno == ENOPROTOOPT || errno == EOPNOTSUPP ? host_error::unsupported : host_error::from_errno(errno);
    }
#endif
    return std::nullopt;
}

std::optional<std::uint32_t> set_socket_options(NativeSocket socket, const HostValue& options, const HostValue& values) {
    if (options.elements.size() != values.elements.size() || options.elements.size() > 15) {
        return host_error::invalid_input;
    }
    for (std::size_t index = 0; index < options.elements.size(); ++index) {
        if (const auto error = set_socket_option(socket, as_int32(options.elements[index]),
                                                 as_int64(values.elements[index]))) {
            return error;
        }
    }
    return std::nullopt;
}

namespace {

#ifdef _WIN32
using AddressLength = int;
HostCompletion socket_failure() { return wsa_failure(); }
#else
using AddressLength = socklen_t;
HostCompletion socket_failure() { return errno_failure(); }
#endif

struct ScopedSocket {
    NativeSocket descriptor;
    ~ScopedSocket() {
        if (descriptor != invalid_native_socket) platform::close_socket(descriptor);
    }
};

constexpr int stream_send_flags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

constexpr int nonblocking_flags =
#ifdef MSG_DONTWAIT
    MSG_DONTWAIT;
#else
    0;
#endif

// Transfer waits can also wake on a previous MSG_ZEROCOPY completion. A
// relay target is not necessarily passed through net.read/write readiness,
// so consume its notices here as well as in the ordinary stream provider.
void drain_transfer_notices(NativeSocket descriptor) {
#if defined(__linux__) && defined(SO_ZEROCOPY)
    int enabled = 0;
    socklen_t length = sizeof enabled;
    if (::getsockopt(descriptor, SOL_SOCKET, SO_ZEROCOPY, &enabled, &length) != 0 || !enabled) return;
    alignas(cmsghdr) std::array<char, 512> control{};
    msghdr notice{};
    notice.msg_control = control.data();
    for (int count = 0; count < 64; ++count) {
        notice.msg_controllen = control.size();
        notice.msg_flags = 0;
        if (::recvmsg(descriptor, &notice, MSG_ERRQUEUE | MSG_DONTWAIT) < 0) break;
    }
#else
    (void)descriptor;
#endif
}

// Winsock has no MSG_DONTWAIT. Switch only for the duration of one scheduler
// attempt, as neura.net.read/write do; no outstanding operation owns a buffer.
struct NonblockingAttempt {
    explicit NonblockingAttempt(NativeSocket socket) : descriptor(socket) {
#ifdef _WIN32
        ready = platform::set_nonblocking(descriptor);
#else
        drain_transfer_notices(descriptor);
#endif
    }
    ~NonblockingAttempt() {
#ifdef _WIN32
        if (ready) platform::set_nonblocking(descriptor, false);
#endif
    }
    NativeSocket descriptor;
    bool ready = true;
};

// Adapt a nonblocking attempt for programs without tasks. Task images use
// begin() directly, so waiting here never blocks their scheduler.
HostCompletion finish_socket_operation(std::variant<HostCompletion, PendingOperation> started,
                                       std::int64_t started_at) {
    if (auto* done = std::get_if<HostCompletion>(&started)) return std::move(*done);
    auto& operation = std::get<PendingOperation>(started);
    for (;;) {
        const auto interest = std::get<PosixWait>(operation.wait_source).current();
        const short events = interest.events == PosixWait::Events::Read ? platform::poll_in : platform::poll_out;
        platform::PollItem item{static_cast<NativeSocket>(interest.descriptor), events, 0};
        int timeout = -1;
        if (operation.deadline != PendingOperation::no_deadline) {
            const auto remaining = operation.deadline - (socket_time_nanos() - started_at);
            if (remaining <= 0) return operation.expire();
            timeout = static_cast<int>(std::min<std::int64_t>(1 + (remaining - 1) / 1'000'000, INT_MAX));
        }
        const auto ready = platform::poll(std::span(&item, 1), timeout);
        if (ready < 0 && !platform::last_socket_error().interrupted()) {
            return socket_failure();
        }
        if (ready > 0) {
            if (operation.deadline != PendingOperation::no_deadline &&
                socket_time_nanos() - started_at >= operation.deadline) return operation.expire();
            if (auto done = operation.attempt(false)) return std::move(*done);
        }
    }
}

bool connected_stream(const StandardServices::Tables::Socket* socket) {
    return socket && !socket->pipe && !socket->listener && !socket->datagram;
}

std::optional<HostCompletion> nonblocking_failure();

std::optional<HostCompletion> read_datagram(NativeSocket socket, std::size_t max) {
    std::string bytes(max, '\0');
    sockaddr_storage from{};
    AddressLength length = sizeof from;
    auto got = ::recvfrom(socket, bytes.data(), static_cast<int>(bytes.size()), nonblocking_flags,
                          reinterpret_cast<sockaddr*>(&from), &length);
#ifdef _WIN32
    if (got < 0 && ::WSAGetLastError() == WSAEMSGSIZE) got = static_cast<int>(bytes.size());
#endif
    if (got < 0) return nonblocking_failure();
    bytes.resize(static_cast<std::size_t>(got));
    char address[NI_MAXHOST] = {};
    if (::getnameinfo(reinterpret_cast<sockaddr*>(&from), length, address, sizeof address,
                      nullptr, 0, NI_NUMERICHOST) != 0) {
        return fail(host_error::other);
    }
    return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), bytes_value(address), int32_value(0)}));
}

HostCompletion raw_open(StandardServices::Tables& table, std::int32_t family, std::int32_t protocol) {
    if ((family != 4 && family != 6) || protocol < 0 || protocol > 255) return fail(host_error::invalid_input);
    if (table.sockets.size() >= max_open_ids) return fail(host_error::other);
#ifdef _WIN32
    if (const auto failure = start_sockets()) return fail(*failure);
#endif
    const auto descriptor = new_socket(family == 4 ? AF_INET : AF_INET6, SOCK_RAW, protocol);
    if (descriptor == invalid_native_socket) return socket_failure();
#ifdef _WIN32
    // Winsock requires a local bind before receive. It explicitly forbids
    // binding a raw TCP socket. Preserve that socket's permitted send path.
    if (protocol != IPPROTO_TCP) {
        sockaddr_storage address{};
        AddressLength size = 0;
        numeric_address(family == 4 ? "0.0.0.0" : "::", 0, address, size);
        if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address), size) != 0) {
            const auto failure = socket_failure();
            platform::close_socket(descriptor);
            return failure;
        }
    }
#endif
    const auto id = table.next_socket++;
    table.sockets[id] = {descriptor, false, true, false, true};
    return HostCompletion::ok(int64_value(id));
}

// Preserve the native distinction between EAGAIN and an actual ETIMEDOUT:
// both map to typed TimedOut, but only readiness backpressure should park.
std::optional<HostCompletion> nonblocking_failure() {
    const auto error = platform::last_socket_error();
    if (error.would_block() || error.interrupted()) return std::nullopt;
    return socket_failure();
}

// Reads up to `size` bytes of `file` at `offset` without moving the file's
// position, as pread does: the count read, 0 at the end of the file, or
// nothing with `error` set.
std::optional<std::size_t> read_file_at(NativeFile file, std::int64_t offset, char* data, std::size_t size,
                                        std::uint32_t& error) {
#ifdef _WIN32
    // Files are opened synchronously: a read at the OVERLAPPED offset
    // completes in the call but moves the handle's position, so restore it.
    LARGE_INTEGER position{};
    if (!::SetFilePointerEx(file, LARGE_INTEGER{}, &position, FILE_CURRENT)) {
        error = host_error::from_win32(::GetLastError());
        return std::nullopt;
    }
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(static_cast<std::uint64_t>(offset));
    at.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(offset) >> 32);
    DWORD got = 0;
    const bool read = ::ReadFile(file, data, static_cast<DWORD>(size), &got, &at) != 0;
    const auto code = read ? ERROR_SUCCESS : ::GetLastError();
    ::SetFilePointerEx(file, position, nullptr, FILE_BEGIN);
    if (!read && code != ERROR_HANDLE_EOF) {
        error = host_error::from_win32(code);
        return std::nullopt;
    }
    return static_cast<std::size_t>(got);
#else
    if constexpr (sizeof(off_t) < sizeof(std::int64_t)) {
        if (offset > static_cast<std::int64_t>(std::numeric_limits<off_t>::max())) {
            error = host_error::invalid_input;
            return std::nullopt;
        }
    }
    for (;;) {
        const auto got = ::pread(file, data, size, static_cast<off_t>(offset));
        if (got >= 0) return static_cast<std::size_t>(got);
        if (errno != EINTR) {
            error = host_error::from_errno(errno);
            return std::nullopt;
        }
    }
#endif
}

#ifdef __linux__
// sendfile(2) has no MSG_DONTWAIT: switch the socket's open file description
// to O_NONBLOCK for one scheduler attempt and restore it, as Winsock sockets
// are switched in NonblockingAttempt. Nothing else uses the descriptor then.
struct NonblockingDescription {
    explicit NonblockingDescription(int descriptor) : descriptor(descriptor), flags(::fcntl(descriptor, F_GETFL)) {
        ready = flags >= 0 && ((flags & O_NONBLOCK) != 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0);
    }
    ~NonblockingDescription() {
        if (ready && (flags & O_NONBLOCK) == 0) ::fcntl(descriptor, F_SETFL, flags);
    }
    int descriptor;
    int flags;
    bool ready = false;
};
#endif

// One neura.net.send_file request: a transfer from a file to a connected
// stream without blocking the scheduler. Linux moves the bytes in the kernel
// with sendfile(2) on the socket made nonblocking for the attempt. Elsewhere,
// and for a file sendfile refuses (EINVAL, ENOSYS), each attempt reads at
// most 64 KiB at the offset and sends without blocking; bytes read but not
// accepted stay in `buffer`. Either way `sent` is exactly the prefix the
// socket accepted.
//
// Version 3 (`prefix`) completes with that prefix as soon as the socket
// would block after progress or the attempt budget is spent, so it only ever
// waits with nothing sent: its deadline is a no-progress deadline, and the
// library continues from the returned count. Versions 1 and 2 keep the 0.3.0
// shape (the whole transfer, a count that is short at the end of the file)
// for saved images: they wait under one 30-second deadline for the whole
// call and then return the prefix.
struct FileTransfer {
    static constexpr std::size_t chunk = 64 * 1024;
    // Yield to other tasks after this much in one attempt. Version 1 and 2
    // stay pending: the socket is still writable, so the wait returns at once.
    static constexpr std::int64_t attempt_budget = 1024 * 1024;

    std::int64_t socket_id;
    std::int64_t file_id;
    SocketReference target;
    NativeFile file;
    std::int64_t offset;
    std::int64_t count;
    bool prefix;
    std::int64_t sent = 0;
    std::string buffer{};
    std::size_t used = 0;
#ifdef __linux__
    bool kernel_copy = true;
#endif

    HostCompletion finish(std::uint32_t error) const {
        return sent > 0 ? HostCompletion::ok(int64_value(sent)) : fail(error);
    }
    HostCompletion finish(const HostCompletion& failure) const {
        return sent > 0 ? HostCompletion::ok(int64_value(sent)) : failure;
    }
    // The socket would block: version 3 reports any progress of this call.
    std::optional<HostCompletion> blocked() const {
        if (prefix && sent > 0) return HostCompletion::ok(int64_value(sent));
        return std::nullopt;
    }

    std::optional<HostCompletion> attempt(const StandardServices::Tables& table, bool cancelled) {
        // The IDs never recur, so a closed file or socket cannot be confused
        // with one opened later. The socket descriptor stays held.
        const auto held = table.files.find(file_id);
        if (!table.sockets.contains(socket_id) || held == table.files.end() || held->second.descriptor != file) {
            return finish(host_error::invalid_input);
        }
        if (cancelled) return finish(host_error::cancelled);
        NonblockingAttempt nonblocking(target.descriptor);
        if (!nonblocking.ready) return finish(socket_failure());
        const auto started = sent;
        while (sent < count) {
            if (sent - started >= attempt_budget) return prefix ? HostCompletion::ok(int64_value(sent)) : blocked();
#ifdef __linux__
            if (kernel_copy && used == buffer.size()) {
                NonblockingDescription description(target.descriptor);
                if (!description.ready) return finish(socket_failure());
                if constexpr (sizeof(off_t) < sizeof(std::int64_t)) {
                    if (offset + sent > static_cast<std::int64_t>(std::numeric_limits<off_t>::max()))
                        return finish(host_error::invalid_input);
                }
                auto position = static_cast<off_t>(offset + sent);
                const auto want = static_cast<std::size_t>(
                    std::min<std::int64_t>(count - sent, attempt_budget - (sent - started)));
                // sendfile has no MSG_NOSIGNAL: a peer that has gone would
                // raise SIGPIPE, which ends `neura run` and native executables.
                ssize_t moved = 0;
                {
                    [[maybe_unused]] SocketWrites protection;
                    moved = ::sendfile(target.descriptor, file, &position, want);
                }
                if (moved > 0) {
                    sent += moved;
                    continue;
                }
                if (moved == 0) break; // The end of the file.
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return blocked();
                if (errno != EINVAL && errno != ENOSYS) return finish(host_error::from_errno(errno));
                kernel_copy = false; // This file needs the buffered copy.
            }
#endif
            if (used == buffer.size()) {
                buffer.resize(static_cast<std::size_t>(std::min<std::int64_t>(count - sent, chunk)));
                std::uint32_t error = 0;
                const auto got = read_file_at(file, offset + sent, buffer.data(), buffer.size(), error);
                if (!got) return finish(error);
                buffer.resize(*got);
                used = 0;
                if (*got == 0) break; // The end of the file.
            }
            const auto written = ::send(target.descriptor, buffer.data() + used, static_cast<int>(buffer.size() - used),
                                        stream_send_flags | nonblocking_flags);
            if (written < 0) {
                if (auto failure = nonblocking_failure()) return finish(*failure);
                return blocked();
            }
            if (written == 0) return finish(host_error::connection_reset);
            used += static_cast<std::size_t>(written);
            sent += written;
        }
        return HostCompletion::ok(int64_value(sent));
    }
};

// Each attempt runs on the scheduler thread without a handoff between
// peek, send and consume. Other pending reads cannot consume the peeked
// prefix in the middle of an attempt. Holding references also prevents close
// from recycling a descriptor. Embedders must not concurrently read the
// runtime-owned descriptors (the same rule as neura.net.read).
// Linux's private splice pipe cannot be cancelled safely after consuming
// input: an unsent suffix would disappear when that pipe closes. Use the
// bounded copy path until stream state can retain that suffix across calls.
std::optional<HostCompletion> relay_stream(NativeSocket from, NativeSocket to, std::int64_t count) {
    const auto size = static_cast<int>(std::min<std::int64_t>(count, 64 * 1024));
    std::string buffer(static_cast<std::size_t>(size), '\0');
    const auto offered = ::recv(from, buffer.data(), size, MSG_PEEK | nonblocking_flags);
    if (offered < 0) return nonblocking_failure();
    if (offered == 0) return HostCompletion::ok(int64_value(0));
#ifdef _WIN32
    const auto sent = ::send(to, buffer.data(), static_cast<int>(offered), stream_send_flags | nonblocking_flags);
#else
    const auto sent = send_without_waiting(to, buffer.data(), static_cast<std::size_t>(offered), stream_send_flags);
#endif
    if (sent < 0) return nonblocking_failure();
    // Exactly this prefix remains readable: no scheduler operation or other
    // runtime descriptor consumer runs between the peek and this receive.
    std::int64_t consumed = 0;
    while (consumed < sent) {
        const auto got = ::recv(from, buffer.data(), static_cast<int>(sent - consumed), nonblocking_flags);
        if (got < 0 && platform::last_socket_error().interrupted()) continue;
        if (got <= 0) return fail(host_error::connection_reset);
        consumed += got;
    }
    return HostCompletion::ok(int64_value(sent));
}

std::optional<HostCompletion> send_zerocopy(NativeSocket descriptor, const std::string& bytes) {
    if (bytes.empty()) return HostCompletion::ok(int32_value(0));
    if (bytes.size() > INT32_MAX) return fail(host_error::invalid_input);
#ifdef _WIN32
    // A readiness-driven send has no outstanding OVERLAPPED referencing a
    // caller buffer when cancellation destroys the pending operation.
    // Copy avoidance is a hint; keep the send/count contract on Winsock.
    const int sent = ::send(descriptor, bytes.data(), static_cast<int>(bytes.size()), 0);
    if (sent < 0) return nonblocking_failure();
    return HostCompletion::ok(int32_value(sent));
#elif defined(__linux__) && defined(MSG_ZEROCOPY) && defined(SO_ZEROCOPY)
    const int enable = 1;
    if (::setsockopt(descriptor, SOL_SOCKET, SO_ZEROCOPY, &enable, sizeof enable) != 0) {
        return errno == ENOPROTOOPT || errno == EOPNOTSUPP ? fail(host_error::unsupported) : socket_failure();
    }
    // The private immutable range can be unmapped after send: the kernel
    // retains pinned pages, and no mutable Neura heap storage is shared.
    void* staging = ::mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (staging == MAP_FAILED) return socket_failure();
    std::memcpy(staging, bytes.data(), bytes.size());
    const auto sent = ::send(descriptor, staging, bytes.size(), MSG_ZEROCOPY | stream_send_flags | nonblocking_flags);
    const auto error = errno;
    ::munmap(staging, bytes.size());
    if (sent < 0) {
        errno = error;
        if (platform::last_socket_error().would_block() || platform::last_socket_error().interrupted()) {
            return std::nullopt;
        }
        return fail(host_error::from_errno(error));
    }
    return HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
#else
    // The send contract remains usable when the platform has no copy-avoidance hint.
    const auto sent = send_without_waiting(descriptor, bytes.data(), bytes.size(), stream_send_flags);
    if (sent < 0) return nonblocking_failure();
    return HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
#endif
}

// A typed setsockopt wrapper for the multicast configuration. Winsock
// declares optval as const char*, POSIX as const void*.
template<typename Value>
bool set_native_option(NativeSocket socket, int level, int option, const Value& value) {
    return ::setsockopt(socket, level, option, reinterpret_cast<const char*>(&value), sizeof value) == 0;
}

std::optional<HostCompletion> send_segments(NativeSocket descriptor, sockaddr_storage& target, AddressLength length,
                             const std::string& bytes, int segment) {
    if (bytes.empty()) return HostCompletion::ok(int32_value(0));
    auto* address = reinterpret_cast<sockaddr*>(&target);
#if defined(_WIN32) || defined(UDP_SEGMENT)
    if (bytes.size() <= 65507) {
#ifdef _WIN32
        DWORD original = 0;
        int size = sizeof original;
        const DWORD segment_size = static_cast<DWORD>(segment);
        if (::getsockopt(descriptor, IPPROTO_UDP, UDP_SEND_MSG_SIZE, reinterpret_cast<char*>(&original), &size) == 0 &&
            set_native_option(descriptor, IPPROTO_UDP, UDP_SEND_MSG_SIZE, segment_size)) {
            const int sent = ::sendto(descriptor, bytes.data(), static_cast<int>(bytes.size()),
                                      nonblocking_flags, address, length);
            const int error = sent < 0 ? ::WSAGetLastError() : 0;
            if (!set_native_option(descriptor, IPPROTO_UDP, UDP_SEND_MSG_SIZE, original)) return socket_failure();
            if (sent >= 0) return HostCompletion::ok(int32_value(sent));
            if (error != WSAEINVAL && error != WSAEMSGSIZE) {
                ::WSASetLastError(error);
                return nonblocking_failure();
            }
        }
#else
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(std::uint16_t))> control{};
        iovec data{const_cast<char*>(bytes.data()), bytes.size()};
        msghdr message{};
        message.msg_name = address;
        message.msg_namelen = length;
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        auto* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = IPPROTO_UDP;
        header->cmsg_type = UDP_SEGMENT;
        header->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
        const auto segment_size = static_cast<std::uint16_t>(segment);
        std::memcpy(CMSG_DATA(header), &segment_size, sizeof segment_size);
        const auto sent = ::sendmsg(descriptor, &message, nonblocking_flags);
        if (sent >= 0) return HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
        if (errno != EINVAL && errno != EMSGSIZE && errno != ENOPROTOOPT && errno != EOPNOTSUPP) {
            return nonblocking_failure();
        }
#endif
    }
#endif
    std::size_t total = 0;
    while (total < bytes.size() && total / static_cast<std::size_t>(segment) < 64) {
        const auto count = std::min<std::size_t>(static_cast<std::size_t>(segment), bytes.size() - total);
        const auto sent = ::sendto(descriptor, bytes.data() + total, static_cast<int>(count), nonblocking_flags, address, length);
        if (sent < 0) {
            if (total > 0) return HostCompletion::ok(int32_value(static_cast<int>(total)));
            return nonblocking_failure();
        }
        if (static_cast<std::size_t>(sent) != count) return fail(host_error::other);
        total += count;
    }
    return HostCompletion::ok(int32_value(static_cast<std::int32_t>(total)));
}

constexpr std::uint16_t mdns_port = 5353;

// RFC 6762 section 11 deems multicast-destination responses on-link even
// across overlay subnets; its source-subnet test applies to unicast replies.
// Neura deliberately applies the stricter source-subnet admission policy to
// multicast too. Match only addresses configured on the ingress interface;
// a route or an address assigned to another interface is not sufficient.
class MdnsLinks {
public:
    struct Subnet {
        unsigned int interface_index;
        std::uint32_t address;
        std::uint32_t mask;
    };
    std::vector<Subnet> subnets;

    bool allows(in_addr source, unsigned int ingress) const {
        const auto host = ntohl(source.s_addr);
        if (ingress == 0 || host == 0 || (host & 0xf0000000U) == 0xe0000000U || host == 0xffffffffU) return false;
        return std::any_of(subnets.begin(), subnets.end(), [&](const auto& subnet) {
            return subnet.interface_index == ingress &&
                   (source.s_addr & subnet.mask) == (subnet.address & subnet.mask);
        });
    }

    std::optional<HostCompletion> load() {
        subnets.clear();
#ifdef _WIN32
        const ScopedSocket probe{new_socket(AF_INET, SOCK_DGRAM)};
        if (probe.descriptor == invalid_native_socket) return socket_failure();
        std::vector<INTERFACE_INFO> interfaces(16);
        DWORD returned = 0;
        while (::WSAIoctl(probe.descriptor, SIO_GET_INTERFACE_LIST, nullptr, 0, interfaces.data(),
                          static_cast<DWORD>(interfaces.size() * sizeof(INTERFACE_INFO)), &returned,
                          nullptr, nullptr) != 0) {
            const auto code = ::WSAGetLastError();
            if (code != WSAEFAULT) return fail(host_error::from_wsa(code));
            if (interfaces.size() >= 8192) return fail(host_error::other);
            interfaces.resize(interfaces.size() * 2);
        }
        if (returned % sizeof(INTERFACE_INFO) != 0 || returned / sizeof(INTERFACE_INFO) > interfaces.size()) {
            return fail(host_error::other);
        }
        interfaces.resize(returned / sizeof(INTERFACE_INFO));
        for (const auto& entry : interfaces) {
            const auto& address = entry.iiAddress.AddressIn;
            const auto& mask = entry.iiNetmask.AddressIn;
            if ((entry.iiFlags & IFF_UP) == 0 || address.sin_family != AF_INET || mask.sin_family != AF_INET ||
                (ntohl(address.sin_addr.s_addr) >> 24) == 0) continue;
            // Winsock sets IP_MULTICAST_IF from an IPv4 address and reads
            // it back as a host-order index, as reported in IN_PKTINFO.
            // Match each address's own netmask, including secondary addresses.
            if (!set_native_option(probe.descriptor, IPPROTO_IP, IP_MULTICAST_IF, address.sin_addr)) continue;
            DWORD index = 0;
            int size = sizeof index;
            if (::getsockopt(probe.descriptor, IPPROTO_IP, IP_MULTICAST_IF,
                             reinterpret_cast<char*>(&index), &size) != 0 ||
                size != static_cast<int>(sizeof index) || index == 0) continue;
            subnets.push_back({index, address.sin_addr.s_addr, mask.sin_addr.s_addr});
        }
        return std::nullopt;
#else
        ifaddrs* addresses = nullptr;
        if (::getifaddrs(&addresses) != 0) return socket_failure();
        for (const auto* entry = addresses; entry; entry = entry->ifa_next) {
            if (!entry->ifa_addr || !entry->ifa_netmask || entry->ifa_addr->sa_family != AF_INET ||
                (entry->ifa_flags & IFF_UP) == 0) continue;
            const auto index = ::if_nametoindex(entry->ifa_name);
            if (index == 0) continue;
            const auto* address = reinterpret_cast<const sockaddr_in*>(entry->ifa_addr);
            const auto* mask = reinterpret_cast<const sockaddr_in*>(entry->ifa_netmask);
            subnets.push_back({index, address->sin_addr.s_addr, mask->sin_addr.s_addr});
        }
        ::freeifaddrs(addresses);
        return std::nullopt;
#endif
    }
};

// The wildcard bind also admits unicast traffic. Read the IP destination
// from the ancillary data, since this querier requests multicast replies.
class MdnsReceiver {
public:
    explicit MdnsReceiver(NativeSocket socket) : socket_(socket) {}

    std::optional<HostCompletion> enable() {
        if (const auto failure = links_.load()) return failure;
#ifdef _WIN32
        const DWORD enabled = 1;
        if (!set_native_option(socket_, IPPROTO_IP, IP_PKTINFO, enabled)) return socket_failure();
        GUID guid = WSAID_WSARECVMSG;
        DWORD returned = 0;
        if (::WSAIoctl(socket_, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof guid, &receive_message_,
                       sizeof receive_message_, &returned, nullptr, nullptr) != 0) return socket_failure();
        if (!receive_message_) return fail(host_error::unsupported);
#elif defined(IP_RECVDSTADDR) && defined(IP_RECVIF)
        const int enabled = 1;
        if (!set_native_option(socket_, IPPROTO_IP, IP_RECVDSTADDR, enabled) ||
            !set_native_option(socket_, IPPROTO_IP, IP_RECVIF, enabled)) return socket_failure();
#elif defined(IP_PKTINFO)
        const int enabled = 1;
        if (!set_native_option(socket_, IPPROTO_IP, IP_PKTINFO, enabled)) return socket_failure();
#else
        return fail(host_error::unsupported);
#endif
#if defined(__linux__) && defined(IP_MULTICAST_ALL)
        const int only_joined_groups = 0;
        if (!set_native_option(socket_, IPPROTO_IP, IP_MULTICAST_ALL, only_joined_groups) && errno != ENOPROTOOPT) {
            return socket_failure();
        }
#endif
        return std::nullopt;
    }

    // A discarded datagram leaves the buffer empty. Incomplete ancillary or
    // payload data cannot prove the datagram is an intact multicast response.
    std::optional<HostCompletion> receive(in_addr group, std::string& bytes) const {
        sockaddr_in source{};
        std::size_t size = 0;
        bool multicast = false;
        unsigned int ingress = 0;
#ifdef _WIN32
        WSABUF data{static_cast<ULONG>(bytes.size()), bytes.data()};
        alignas(WSACMSGHDR) char control[WSA_CMSG_SPACE(sizeof(IN_PKTINFO))] = {};
        WSAMSG message{};
        message.name = reinterpret_cast<sockaddr*>(&source);
        message.namelen = sizeof source;
        message.lpBuffers = &data;
        message.dwBufferCount = 1;
        message.Control = WSABUF{sizeof control, control};
        DWORD got = 0;
        if (receive_message_(socket_, &message, &got, nullptr, nullptr) != 0) {
            const auto error = ::WSAGetLastError();
            if (error != WSAEINTR && error != WSAEMSGSIZE && error != WSAEWOULDBLOCK) {
                return fail(host_error::from_wsa(error));
            }
            bytes.clear();
            return std::nullopt;
        }
        size = got;
        if ((message.dwFlags & (MSG_TRUNC | MSG_CTRUNC)) == 0 && message.namelen >= static_cast<int>(sizeof source)) {
            for (auto* header = WSA_CMSG_FIRSTHDR(&message); header; header = WSA_CMSG_NXTHDR(&message, header)) {
                if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_PKTINFO &&
                    header->cmsg_len >= WSA_CMSG_LEN(sizeof(IN_PKTINFO))) {
                    IN_PKTINFO info{};
                    std::memcpy(&info, WSA_CMSG_DATA(header), sizeof info);
                    multicast = info.ipi_addr.s_addr == group.s_addr;
                    ingress = info.ipi_ifindex;
                    break;
                }
            }
        }
#elif (defined(IP_RECVDSTADDR) && defined(IP_RECVIF)) || defined(IP_PKTINFO)
#if defined(IP_RECVDSTADDR) && defined(IP_RECVIF)
        using Destination = in_addr;
        constexpr int message_type = IP_RECVDSTADDR;
#else
        using Destination = in_pktinfo;
        constexpr int message_type = IP_PKTINFO;
#endif
        iovec data{bytes.data(), bytes.size()};
#if defined(IP_RECVDSTADDR) && defined(IP_RECVIF)
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(Destination)) + CMSG_SPACE(sizeof(sockaddr_dl))] = {};
#else
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(Destination))] = {};
#endif
        msghdr message{};
        message.msg_name = &source;
        message.msg_namelen = sizeof source;
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        const auto got = ::recvmsg(socket_, &message, 0);
        if (got < 0) {
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return socket_failure();
            bytes.clear();
            return std::nullopt;
        }
        size = static_cast<std::size_t>(got);
        if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0 && message.msg_namelen >= sizeof source) {
            for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
                if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == message_type &&
                    header->cmsg_len >= CMSG_LEN(sizeof(Destination))) {
                    Destination info{};
                    std::memcpy(&info, CMSG_DATA(header), sizeof info);
#if defined(IP_RECVDSTADDR) && defined(IP_RECVIF)
                    multicast = info.s_addr == group.s_addr;
#else
                    multicast = info.ipi_addr.s_addr == group.s_addr;
                    ingress = static_cast<unsigned int>(info.ipi_ifindex);
#endif
                }
#if defined(IP_RECVDSTADDR) && defined(IP_RECVIF)
                if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_RECVIF &&
                    header->cmsg_len >= CMSG_LEN(offsetof(sockaddr_dl, sdl_data))) {
                    sockaddr_dl info{};
                    const auto payload = header->cmsg_len - CMSG_LEN(0);
                    std::memcpy(&info, CMSG_DATA(header), std::min<std::size_t>(payload, sizeof info));
                    ingress = info.sdl_index;
                }
#endif
            }
        }
#else
        (void)group;
#endif
        if (multicast && source.sin_family == AF_INET && source.sin_port == htons(mdns_port) &&
            links_.allows(source.sin_addr, ingress)) {
            bytes.resize(size);
        } else {
            bytes.clear();
        }
        return std::nullopt;
    }

private:
    NativeSocket socket_;
    MdnsLinks links_;
#ifdef _WIN32
    LPFN_WSARECVMSG receive_message_ = nullptr;
#endif
};

HostCompletion multicast_exchange(const std::string& bytes, std::int64_t window, const std::string& interface_address) {
    if (window <= 0 || window > 5'000'000'000LL || bytes.size() < 12 || bytes.size() > 9000 ||
        (!interface_address.empty() && !usable_text(interface_address))) {
        return fail(host_error::invalid_input);
    }
#ifdef _WIN32
    if (const auto error = start_sockets()) return fail(*error);
#endif
    ip_mreq group{};
    strict_inet_pton(AF_INET, "224.0.0.251", &group.imr_multiaddr);
    if (!interface_address.empty() && strict_inet_pton(AF_INET, interface_address.c_str(), &group.imr_interface) != 1) {
        return fail(host_error::invalid_input);
    }
    const ScopedSocket socket{new_socket(AF_INET, SOCK_DGRAM)};
    if (socket.descriptor == invalid_native_socket) return socket_failure();
    if (!platform::set_nonblocking(socket.descriptor)) return socket_failure();
    MdnsReceiver receiver(socket.descriptor);
    if (const auto failure = receiver.enable()) return *failure;
    const int enabled = 1;
    if (!set_native_option(socket.descriptor, SOL_SOCKET, SO_REUSEADDR, enabled)) return socket_failure();
#if defined(SO_REUSEPORT) && !defined(_WIN32)
    if (!set_native_option(socket.descriptor, SOL_SOCKET, SO_REUSEPORT, enabled)) return socket_failure();
#endif
    sockaddr_in bound{};
    bound.sin_family = AF_INET;
    bound.sin_port = htons(mdns_port);
    if (::bind(socket.descriptor, reinterpret_cast<sockaddr*>(&bound), sizeof bound) != 0) return socket_failure();
    if (!set_native_option(socket.descriptor, IPPROTO_IP, IP_ADD_MEMBERSHIP, group)) return socket_failure();
    if (!interface_address.empty() && !set_native_option(socket.descriptor, IPPROTO_IP, IP_MULTICAST_IF, group.imr_interface)) {
        return socket_failure();
    }
#ifdef _WIN32
    const DWORD ttl = 255;
#else
    const unsigned char ttl = 255;
#endif
    if (!set_native_option(socket.descriptor, IPPROTO_IP, IP_MULTICAST_TTL, ttl)) return socket_failure();
    auto target = bound;
    target.sin_addr = group.imr_multiaddr;
    const auto sent = ::sendto(socket.descriptor, bytes.data(), static_cast<int>(bytes.size()), 0,
                                reinterpret_cast<sockaddr*>(&target), sizeof target);
    if (sent < 0) return socket_failure();
    if (static_cast<std::size_t>(sent) != bytes.size()) return fail(host_error::other);

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    HostValue packets;
    std::size_t remaining = 1 << 20;
    while (packets.elements.size() < 256 && remaining >= 12) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        const auto left = window - elapsed;
        if (left <= 0) break;
        const int ready = wait_readable(socket.descriptor, left);
        if (ready == 0) break;
        if (ready < 0) return socket_failure();
        std::string received(std::min<std::size_t>(9000, remaining), '\0');
        if (const auto failure = receiver.receive(group.imr_multiaddr, received)) return *failure;
        if (received.size() < 12 || received[0] != 0 || received[1] != 0 ||
            (static_cast<unsigned char>(received[2]) & 0x80) == 0) {
            continue;
        }
        remaining -= received.size();
        packets.elements.push_back(bytes_value(std::move(received)));
    }
    return HostCompletion::ok(std::move(packets));
}

} // namespace

std::optional<std::pair<std::string, std::int32_t>> socket_address_text(const void* address, std::size_t length) {
    const auto& storage = *static_cast<const sockaddr_storage*>(address);
    if (storage.ss_family == AF_UNIX) {
        const auto& local = *static_cast<const sockaddr_un*>(address);
#ifdef _WIN32
        (void)length;
        return std::pair{std::string(local.sun_path, strnlen(local.sun_path, sizeof local.sun_path)), 0};
#else
        return std::pair{unix_path(local, static_cast<socklen_t>(length)), 0};
#endif
    }
    char host[NI_MAXHOST] = {};
    char port[NI_MAXSERV] = {};
    if (::getnameinfo(static_cast<const sockaddr*>(address), static_cast<AddressLength>(length), host, sizeof host,
                      port, sizeof port, NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return std::nullopt;
    }
    return std::pair{std::string(host), static_cast<std::int32_t>(std::atoi(port))};
}

void add_socket_services(const Adder& add, const OverlapAdder& overlap, StandardServices::Tables& tables,
                         const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes) {
    add_socket_transport_services(add, tables, capabilities, prefixes);
    auto* table = &tables;
    const auto* granted = &capabilities;
    const auto find = [table](const HostValue& id, bool raw = false) -> StandardServices::Tables::Socket* {
        const auto found = table->sockets.find(as_int64(id));
        return found == table->sockets.end() || found->second.raw != raw ? nullptr : &found->second;
    };

    add(signature("neura.net.shutdown", {int64(), int32()}, void_type()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto* socket = find(request.arguments.at(0));
        const auto how = as_int32(request.arguments.at(1));
        if (!connected_stream(socket) || how < 0 || how > 2) return fail(host_error::invalid_input);
#ifdef _WIN32
        constexpr int directions[] = {SD_RECEIVE, SD_SEND, SD_BOTH};
#else
        constexpr int directions[] = {SHUT_RD, SHUT_WR, SHUT_RDWR};
#endif
        if (::shutdown(socket->descriptor, directions[how]) != 0) return socket_failure();
        return HostCompletion::ok();
    });

    const auto local_address = [=](const HostRequest& request, bool raw) {
        if (!granted->net || (raw && !granted->raw)) return denied();
        const auto* socket = find(request.arguments.at(0), raw);
        if (!socket || socket->pipe) return fail(host_error::invalid_input);
        sockaddr_storage bound{};
        AddressLength length = sizeof bound;
        if (::getsockname(socket->descriptor, reinterpret_cast<sockaddr*>(&bound), &length) != 0) {
            return socket_failure();
        }
        auto text = socket_address_text(&bound, static_cast<std::size_t>(length));
        if (!text) return fail(host_error::other);
        return HostCompletion::ok(tuple_value({bytes_value(std::move(text->first)), int32_value(text->second)}));
    };
    add(signature("neura.net.local_address", {int64()}, tuple({text(), int32()})),
        [=](const HostRequest& request) { return local_address(request, false); });
    add(signature("neura.net.raw.local_address", {int64()}, tuple({text(), int32()})),
        [=](const HostRequest& request) { return local_address(request, true); });

    add(signature("neura.net.raw.open", {int32(), int32()}, int64()), [=](const HostRequest& request) {
        if (!granted->net || !granted->raw) return denied();
        return raw_open(*table, as_int32(request.arguments.at(0)), as_int32(request.arguments.at(1)));
    });
    add(signature("neura.net.raw.send_to", {int64(), text(), byte_list()}, int32()), [=](const HostRequest& request) {
        if (!granted->net || !granted->raw) return denied();
        const auto* socket = find(request.arguments.at(0), true);
        const auto& text = request.arguments.at(1).bytes;
        const auto& bytes = request.arguments.at(2).bytes;
        sockaddr_storage to{};
        AddressLength length = 0;
        if (!socket || !usable_text(text) || !numeric_address(text, 0, to, length) ||
            bytes.size() > 65535) {
            return fail(host_error::invalid_input);
        }
        decltype(::sendto(socket->descriptor, bytes.data(), 0, 0, nullptr, 0)) sent;
        do {
            sent = ::sendto(socket->descriptor, bytes.data(), static_cast<int>(bytes.size()), 0,
                             reinterpret_cast<sockaddr*>(&to), length);
        } while (sent < 0 && platform::last_socket_error().interrupted());
        return sent < 0 ? socket_failure() : HostCompletion::ok(int32_value(static_cast<std::int32_t>(sent)));
    });
    const FunctionService::Begin begin_raw_read = [=](const HostRequest& request)
        -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net || !granted->raw) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto* socket = find(request.arguments.at(0), true);
        const auto max = as_int32(request.arguments.at(1));
        const auto timeout = as_int64(request.arguments.at(2));
        if (!socket || max < 1 || timeout < 0) return fail(host_error::invalid_input);
        const auto held = hold_socket(socket->descriptor);
        if (!held) return socket_failure();
        const auto attempt = [=](bool cancelled) -> std::optional<HostCompletion> {
            if (!table->sockets.contains(id)) return fail(host_error::invalid_input);
            if (cancelled) return cancelled_answer();
            NonblockingAttempt nonblocking(held->descriptor);
            if (!nonblocking.ready) return socket_failure();
            return read_datagram(held->descriptor, std::min<std::size_t>(max, max_read_bytes));
        };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        operation.wait_source = PosixWait{{static_cast<std::intptr_t>(held->descriptor), PosixWait::Events::Read}};
        operation.attempt = attempt;
        if (timeout > 0) {
            operation.deadline = deadline_after(request.now, timeout);
            operation.expire = [] { return fail(host_error::timed_out); };
        }
        return operation;
    };
    overlap(signature("neura.net.raw.receive_from", {int64(), int32(), int64()}, address_result()),
            [=](const HostRequest& request) {
                const auto started_at = socket_time_nanos();
                return finish_socket_operation(begin_raw_read(request), started_at);
            }, begin_raw_read);

    // Sends up to `count` bytes of an open file from `offset` to a connected
    // stream (FileTransfer); needs both the net and the fs groups. It stops at
    // the end of the file, leaves the file position unchanged and parks on
    // socket readiness for at most 30 seconds: with nothing sent in version 3,
    // for the whole call in versions 1 and 2.
    const auto begin_file_transfer = [=](const HostRequest& request, bool prefix)
        -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net || !granted->fs) return denied();
        const auto socket_id = as_int64(request.arguments.at(0));
        const auto file_id = as_int64(request.arguments.at(1));
        const auto* socket = find(request.arguments.at(0));
        const auto file = table->files.find(file_id);
        const auto offset = as_int64(request.arguments.at(2));
        const auto count = as_int64(request.arguments.at(3));
        if (!connected_stream(socket) || file == table->files.end() || !file->second.readable ||
            offset < 0 || count < 0) {
            return fail(host_error::invalid_input);
        }
        // Positions past INT64_MAX cannot be named: stop the count there.
        const auto length = std::min(count, std::numeric_limits<std::int64_t>::max() - offset);
        if (length == 0) return HostCompletion::ok(int64_value(0));
        const auto held = hold_socket(socket->descriptor);
        if (!held) return socket_failure();
        auto transfer = std::make_shared<FileTransfer>(
            FileTransfer{socket_id, file_id, *held, file->second.descriptor, offset, length, prefix});
        const auto attempt = [=](bool cancelled) { return transfer->attempt(*table, cancelled); };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        // FileTransfer keeps its duplicate open through every attempt. Closing
        // the logical ID is still observed by the provider, not by the reactor.
        operation.wait_source = PosixWait{{static_cast<std::intptr_t>(held->descriptor), PosixWait::Events::Write},
                                          {}, held->owner};
        operation.attempt = attempt;
        operation.deadline = deadline_after(request.now, transfer_timeout);
        operation.expire = [transfer] { return transfer->finish(host_error::timed_out); };
        return operation;
    };
    for (const bool prefix : {false, true}) {
        const FunctionService::Begin begin = [=](const HostRequest& request) {
            return begin_file_transfer(request, prefix);
        };
        overlap({"neura.net.send_file", prefix ? 3u : 1u, {int64(), int64(), int64(), int64()}, int64(), uint32()},
                [=](const HostRequest& request) {
                    const auto started_at = socket_time_nanos();
                    return finish_socket_operation(begin(request), started_at);
                }, begin);
    }

    const FunctionService::Begin begin_relay = [=](const HostRequest& request)
        -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net) return denied();
        const auto from_id = as_int64(request.arguments.at(0));
        const auto to_id = as_int64(request.arguments.at(1));
        const auto* from = find(request.arguments.at(0));
        const auto* to = find(request.arguments.at(1));
        const auto count = as_int64(request.arguments.at(2));
        if (!connected_stream(from) || !connected_stream(to) || from == to || count < 0) {
            return fail(host_error::invalid_input);
        }
        if (count == 0) return HostCompletion::ok(int64_value(0));
        const auto input = hold_socket(from->descriptor);
        const auto output = hold_socket(to->descriptor);
        if (!input || !output) return socket_failure();
        auto interest = std::make_shared<PosixWait::Interest>();
        const auto attempt = [=](bool cancelled) -> std::optional<HostCompletion> {
            if (!table->sockets.contains(from_id) || !table->sockets.contains(to_id)) {
                return fail(host_error::invalid_input);
            }
            if (cancelled) return cancelled_answer();
            NonblockingAttempt source(input->descriptor), target(output->descriptor);
            if (!source.ready || !target.ready) return socket_failure();
            // Probe source first to choose the wait that can make progress.
            char byte;
            const auto available = ::recv(input->descriptor, &byte, 1, MSG_PEEK | nonblocking_flags);
            *interest = {static_cast<std::intptr_t>(input->descriptor), PosixWait::Events::Read};
            if (available < 0) {
                if (platform::last_socket_error().would_block() || platform::last_socket_error().interrupted()) {
                    return std::nullopt;
                }
                return socket_failure();
            }
            if (available == 0) return HostCompletion::ok(int64_value(0));
            *interest = {static_cast<std::intptr_t>(output->descriptor), PosixWait::Events::Write};
            return relay_stream(input->descriptor, output->descriptor, count);
        };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        operation.wait_source = PosixWait{{}, [interest] { return *interest; }};
        operation.attempt = attempt;
        operation.deadline = deadline_after(request.now, transfer_timeout);
        operation.expire = [] { return fail(host_error::timed_out); };
        return operation;
    };
    overlap({"neura.net.splice", 2, {int64(), int64(), int64()}, int64(), uint32()},
            [=](const HostRequest& request) {
                const auto started_at = socket_time_nanos();
                return finish_socket_operation(begin_relay(request), started_at);
            }, begin_relay);

    const FunctionService::Begin begin_zerocopy = [=](const HostRequest& request)
        -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto* socket = find(request.arguments.at(0));
        if (!connected_stream(socket)) return fail(host_error::invalid_input);
        const auto& bytes = request.arguments.at(1).bytes;
        const bool continuation = request.arguments.size() == 3;
        if (bytes.size() > INT32_MAX) return fail(host_error::invalid_input);
        const auto now = socket_time_nanos();
        auto expires_at = continuation ? as_int64(request.arguments.at(2)) : 0;
        if (expires_at == 0) expires_at = now + transfer_timeout;
        if (expires_at > now + transfer_timeout) return fail(host_error::invalid_input);
        if (expires_at <= now) return fail(host_error::timed_out);
        const auto held = hold_socket(socket->descriptor);
        if (!held) return socket_failure();
        const auto data = std::make_shared<const std::string>(bytes);
        const auto attempt = [=](bool cancelled) -> std::optional<HostCompletion> {
            if (!table->sockets.contains(id)) return fail(host_error::invalid_input);
            if (cancelled) return cancelled_answer();
            if (socket_time_nanos() >= expires_at) return fail(host_error::timed_out);
            NonblockingAttempt nonblocking(held->descriptor);
            if (!nonblocking.ready) return socket_failure();
            auto result = send_zerocopy(held->descriptor, *data);
            if (continuation && result && result->success) {
                return HostCompletion::ok(tuple_value({std::move(result->value), int64_value(expires_at)}));
            }
            return result;
        };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        operation.wait_source = PosixWait{{static_cast<std::intptr_t>(held->descriptor), PosixWait::Events::Write}};
        operation.attempt = attempt;
        operation.deadline = deadline_after(request.now, expires_at - now);
        operation.expire = [] { return fail(host_error::timed_out); };
        return operation;
    };
    const auto invoke_zerocopy = [=](const HostRequest& request) {
        const auto started_at = socket_time_nanos();
        return finish_socket_operation(begin_zerocopy(request), started_at);
    };
    overlap(signature("neura.net.send_zerocopy", {int64(), byte_list()}, int32()),
            invoke_zerocopy, begin_zerocopy);
    overlap({"neura.net.send_zerocopy", 3, {int64(), byte_list(), int64()},
             tuple({int32(), int64()}), uint32()}, invoke_zerocopy, begin_zerocopy);

    const FunctionService::Begin begin_segments = [=](const HostRequest& request)
        -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto* socket = find(request.arguments.at(0));
        const auto& text = request.arguments.at(1).bytes;
        const auto port = as_int32(request.arguments.at(2));
        const auto& bytes = request.arguments.at(3).bytes;
        const auto segment = as_int32(request.arguments.at(4));
        sockaddr_storage target{};
        AddressLength length = 0;
        if (!socket || !socket->datagram || socket->raw || !usable_text(text) || !valid_port(port) ||
            !numeric_address(text, port, target, length) || segment < 1 || segment > 65507 || bytes.size() > INT32_MAX) {
            return fail(host_error::invalid_input);
        }
        const auto held = hold_socket(socket->descriptor);
        if (!held) return socket_failure();
        const auto data = std::make_shared<const std::string>(bytes);
        auto attempt = [=](bool cancelled) mutable -> std::optional<HostCompletion> {
            if (!table->sockets.contains(id)) return fail(host_error::invalid_input);
            if (cancelled) return cancelled_answer();
            NonblockingAttempt nonblocking(held->descriptor);
            if (!nonblocking.ready) return socket_failure();
            return send_segments(held->descriptor, target, length, *data, segment);
        };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        operation.wait_source = PosixWait{{static_cast<std::intptr_t>(held->descriptor), PosixWait::Events::Write}};
        operation.attempt = attempt;
        operation.deadline = deadline_after(request.now, transfer_timeout);
        operation.expire = [] { return fail(host_error::timed_out); };
        return operation;
    };
    overlap(signature("neura.net.udp.send_segmented", {int64(), text(), int32(), byte_list(), int32()}, int32()),
            [=](const HostRequest& request) {
                const auto started_at = socket_time_nanos();
                return finish_socket_operation(begin_segments(request), started_at);
            }, begin_segments);
    add(signature("neura.runtime.event_loop", {int32()}, void_type()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        return select_event_loop(as_int32(request.arguments.at(0)));
    });
    add(signature("neura.net.mdns.exchange", {byte_list(), int64(), text()},
                  HostType(Kind::List, std::vector<HostType>{byte_list()})), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        return multicast_exchange(request.arguments.at(0).bytes, as_int64(request.arguments.at(1)),
                                  request.arguments.at(2).bytes);
    });
}


void add_seqpacket_services(const Adder& add, const OverlapAdder& cancellable, StandardServices::Tables& tables,
                            const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes_in) {
    const auto listen_signature = signature("neura.net.unix.seqpacket.listen", {text()}, int64());
    const auto connect_signature = signature("neura.net.unix.seqpacket.connect", {text()}, int64());
    const auto receive_signature =
        signature("neura.net.unix.seqpacket.receive", {int64(), int32(), int64()}, tuple({byte_list(), boolean()}));
    auto* table = &tables;
    const auto* granted = &capabilities;
    [[maybe_unused]] const auto* prefixes = &prefixes_in;
#ifdef _WIN32
    // Windows AF_UNIX serves streams only.
    const FunctionService::Handler unsupported = [=](const HostRequest&) {
        return granted->net ? fail(host_error::unsupported) : denied();
    };
    const FunctionService::Begin unsupported_begin =
        [=](const HostRequest& request) -> std::variant<HostCompletion, PendingOperation> {
        return unsupported(request);
    };
    const FunctionService::Handler receive_unsupported = [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto found = table->sockets.find(as_int64(request.arguments.at(0)));
        return found == table->sockets.end() ? fail(host_error::invalid_input) : fail(host_error::unsupported);
    };
    const FunctionService::Begin receive_unsupported_begin =
        [=](const HostRequest& request) -> std::variant<HostCompletion, PendingOperation> {
        return receive_unsupported(request);
    };
    add(listen_signature, unsupported);
    // The POSIX names and versions, cancellable as there: both are on the
    // list in trace.cpp (cancellable_table), which the POSIX backend test
    // host.cancellable_services_are_classified checks.
    cancellable(connect_signature, unsupported, unsupported_begin);
    cancellable(receive_signature, receive_unsupported, receive_unsupported_begin);
#else
    const auto remember = [table](int descriptor, bool listener) {
        const auto id = table->next_socket++;
        table->sockets[id] = {descriptor, listener, false};
        return HostCompletion::ok(int64_value(id));
    };
    const auto full = [table] { return table->sockets.size() >= max_open_ids; };
    // A sequenced-packet socket, or the failure of socket(2): a system
    // without SOCK_SEQPACKET for AF_UNIX (macOS answers EPROTONOSUPPORT) is
    // Unsupported.
    const auto open_socket = [](int& descriptor) -> std::optional<HostCompletion> {
        descriptor = new_socket(AF_UNIX, SOCK_SEQPACKET);
        if (descriptor >= 0) return std::nullopt;
        if (errno == EPROTONOSUPPORT || errno == ESOCKTNOSUPPORT || errno == EPROTOTYPE || errno == EAFNOSUPPORT ||
            errno == EOPNOTSUPP) {
            return fail(host_error::unsupported);
        }
        return errno_failure();
    };

    add(listen_signature, [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto& path = request.arguments.at(0).bytes;
        sockaddr_un address{};
        socklen_t length = 0;
        CheckedPath held;
        if (auto failure = granted_unix_address(*granted, *prefixes, path, true, address, length, held)) {
            return *failure;
        }
        if (full()) return fail(host_error::other);
        int descriptor = -1;
        if (auto failure = open_socket(descriptor)) return *failure;
        if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address), length) != 0 || ::listen(descriptor, 128) != 0) {
            const auto failure = errno_failure();
            ::close(descriptor);
            return failure;
        }
        return remember(descriptor, true);
    });

    // A Unix-domain connect does not wait for the peer to accept: it
    // completes at once, and a listener whose queue is full answers busy (17)
    // at once (EAGAIN) rather than waiting. So the request never pends, and a
    // cancel has nothing to stop.
    const FunctionService::Begin begin_connect =
        [=](const HostRequest& request) -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net) return denied();
        const auto& path = request.arguments.at(0).bytes;
        sockaddr_un address{};
        socklen_t length = 0;
        CheckedPath held;
        if (auto failure = granted_unix_address(*granted, *prefixes, path, false, address, length, held)) {
            return *failure;
        }
        if (full()) return fail(host_error::other);
        int descriptor = -1;
        if (auto failure = open_socket(descriptor)) return *failure;
        const int flags = ::fcntl(descriptor, F_GETFL);
        ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
        int result;
        do {
            result = ::connect(descriptor, reinterpret_cast<sockaddr*>(&address), length);
        } while (result != 0 && errno == EINTR);
        if (result != 0) {
            const auto failure = errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS
                                     ? fail(host_error::busy)
                                     : errno_failure();
            ::close(descriptor);
            return failure;
        }
        ::fcntl(descriptor, F_SETFL, flags);
        return remember(descriptor, false);
    };
    cancellable(connect_signature, [=](const HostRequest& request) {
        return finish_socket_operation(begin_connect(request), socket_time_nanos());
    }, begin_connect);

    // One record per request, through recvmsg: MSG_TRUNC in msg_flags says
    // that the record was longer than the buffer, whose rest the kernel
    // discards. The end of the connection reads as an empty, whole record,
    // and so does a zero-length record from a peer that sends one.
    const FunctionService::Begin begin_receive =
        [=](const HostRequest& request) -> std::variant<HostCompletion, PendingOperation> {
        if (!granted->net) return denied();
        const auto id = as_int64(request.arguments.at(0));
        const auto found = table->sockets.find(id);
        const auto max = as_int32(request.arguments.at(1));
        const auto timeout = as_int64(request.arguments.at(2));
        if (found == table->sockets.end() || found->second.raw || found->second.listener || found->second.datagram ||
            found->second.pipe || max < 1 || timeout < 0) {
            return fail(host_error::invalid_input);
        }
        int type = 0;
        socklen_t type_length = sizeof type;
        if (::getsockopt(found->second.descriptor, SOL_SOCKET, SO_TYPE, &type, &type_length) != 0 ||
            type != SOCK_SEQPACKET) {
            return fail(host_error::invalid_input);
        }
        const auto held = hold_socket(found->second.descriptor);
        if (!held) return errno_failure();
        const auto count = std::min(static_cast<std::size_t>(max), max_read_bytes);
        const auto attempt = [=](bool cancelled) -> std::optional<HostCompletion> {
            if (!table->sockets.contains(id)) return fail(host_error::invalid_input);
            std::string bytes(count, '\0');
            iovec part{bytes.data(), bytes.size()};
            msghdr message{};
            message.msg_iov = &part;
            message.msg_iovlen = 1;
            ssize_t got;
            do {
                got = ::recvmsg(held->descriptor, &message, MSG_DONTWAIT);
            } while (got < 0 && errno == EINTR);
            if (got >= 0) {
                bytes.resize(std::min(static_cast<std::size_t>(got), count));
                const bool truncated = (message.msg_flags & MSG_TRUNC) != 0;
                return HostCompletion::ok(tuple_value({bytes_value(std::move(bytes)), scalar(truncated ? 1 : 0)}));
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) return errno_failure();
            if (cancelled) return cancelled_answer();
            return std::nullopt;
        };
        if (auto done = attempt(false)) return *done;
        PendingOperation operation;
        operation.wait_source = PosixWait{{static_cast<std::intptr_t>(held->descriptor), PosixWait::Events::Read},
                                          {}, held->owner};
        operation.attempt = attempt;
        if (timeout > 0) {
            operation.deadline = deadline_after(request.now, timeout);
            operation.expire = [] { return fail(host_error::timed_out); };
        }
        return operation;
    };
    cancellable(receive_signature, [=](const HostRequest& request) {
        const auto started_at = socket_time_nanos();
        return finish_socket_operation(begin_receive(request), started_at);
    }, begin_receive);
#endif
}

} // namespace neura::nvm::provider

namespace neura::nvm {

void StandardServices::attach_post_fork_dns_pool([[maybe_unused]] std::shared_ptr<BlockingPool> pool) {
#if defined(__linux__) && !defined(NEURA_NUMERIC_ADDRESSES_ONLY)
    if (!pool || !pool->belongs_to_current_process() || tables_->dns_pool)
        throw std::invalid_argument("provide exactly one DNS pool created after the last fork");
    // The registry already holds service pointers. Install the asynchronous
    // entry in place, retaining the v1 synchronous handler and cancel policy.
    for (const auto& service : services_) {
        if (service->signature().name != "neura.net.resolve" || service->signature().version != 1) continue;
        service->begin_ = [this](const HostRequest& request) {
            return provider::begin_resolve(request, *tables_->dns_pool, capabilities_.net, request_deadline_);
        };
        break;
    }
    tables_->dns_pool = std::move(pool);
#else
    throw std::invalid_argument("asynchronous TCP DNS is not supported by this build");
#endif
}

} // namespace neura::nvm
