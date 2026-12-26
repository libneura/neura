#pragma once

// Shared pieces of the standard host providers (providers.hpp). Not part of
// the NVM's public interface.

#include "providers.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "platform/file.hpp"
#include "platform/socket.hpp"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace neura::nvm {

namespace provider {
// Memory that never lies across the boundary of two pages, for an object of
// at most a page.
template <typename T> struct OnePageAllocator {
    using value_type = T;
    OnePageAllocator() = default;
    template <typename U> OnePageAllocator(const OnePageAllocator<U>&) {}
    static constexpr std::align_val_t alignment(std::size_t count) {
        return std::align_val_t{std::max(alignof(T), std::bit_ceil(count * sizeof(T)))};
    }
    T* allocate(std::size_t count) { return static_cast<T*>(::operator new(count * sizeof(T), alignment(count))); }
    void deallocate(T* at, std::size_t count) { ::operator delete(at, alignment(count)); }
    template <typename U> bool operator==(const OnePageAllocator<U>&) const { return true; }
};

// The state services share. The server's zygote makes it, and a worker forked
// from it copies every page it writes: the state is in one.
template <typename State> std::shared_ptr<State> make_service_state() {
    static_assert(sizeof(State) <= 1024);
    return std::allocate_shared<State>(OnePageAllocator<State>{});
}

// What the file and socket tables hold: a HANDLE and a SOCKET on Windows, a
// descriptor elsewhere, each with the value that means "none".
#ifdef _WIN32
using NativeFile = platform::native_file;
using NativeSocket = platform::native_socket;
inline const NativeFile invalid_native_file = reinterpret_cast<NativeFile>(static_cast<std::intptr_t>(-1));
inline constexpr NativeSocket invalid_native_socket = platform::invalid_socket;
#else
using NativeFile = int;
using NativeSocket = int;
inline constexpr NativeFile invalid_native_file = -1;
inline constexpr NativeSocket invalid_native_socket = -1;
#endif

// An upcall stub (ffi_provider.cpp); destroyed with UpcallDeleter.
struct Upcall;
struct UpcallDeleter {
    void operator()(Upcall* upcall) const;
};
// A TLS stream (tls_provider.cpp); destroyed with TlsDeleter.
struct TlsStream;
struct TlsConnectJobs;
struct FetchJobs;
struct QuicTables;
struct TlsDeleter {
    void operator()(TlsStream* stream) const;
};
} // namespace provider

struct StandardServices::Tables {
    struct File {
        provider::NativeFile descriptor = provider::invalid_native_file;
        bool readable = false;
        bool writable = false;
    };
    struct Socket {
        provider::NativeSocket descriptor = provider::invalid_native_socket;
        bool listener = false;
        // A UDP or Unix datagram socket (socket_provider.cpp).
        bool datagram = false;
        // One end of a pipe of neura.net.pipe, for neura.net.splice.
        bool pipe = false;
        // A raw IP socket, which only accepts raw send/receive operations.
        bool raw = false;
    };
    std::map<std::int64_t, File> files;
    std::int64_t next_file = 1;
    std::map<std::int64_t, Socket> sockets;
    std::int64_t next_socket = 1;
    std::shared_ptr<BlockingPool> dns_pool;
    // Separate bounded pool for blocking file I/O so slow disk/FUSE stalls
    // cannot starve network DNS resolution.
    std::shared_ptr<BlockingPool> fs_pool;
    // TLS streams of neura.net.tls.*, numbered on their own.
    std::map<std::int64_t, std::unique_ptr<provider::TlsStream, provider::TlsDeleter>> tls;
    std::int64_t next_tls = 1;
    // Accepted connections handed off to another task and not adopted yet
    // (handoff_provider.cpp): (kind, ID) to the ID of the listener that
    // accepted them. The only kind is 0, a socket of `sockets`.
    std::map<std::pair<std::int32_t, std::int64_t>, std::int64_t> unadopted;
    // eBPF programs and maps of neura.net.ebpf.* (ebpf_provider.cpp, Linux).
    struct EbpfObject {
        struct Attachment {
            // The target (a cgroup directory or a map) or, for a link, the link.
            int descriptor = -1;
            int attach_type = 0;
            // Whether the provider opened the target and closes it.
            bool owned = true;
            bool link = false;
            // The map's ID when the target is a map (SkMsg), or 0.
            std::int64_t map = 0;
            // The file a cgroup or namespace target named (st_dev, st_ino),
            // which a second attachment to it repeats.
            std::uint64_t device = 0;
            std::uint64_t inode = 0;
        };
        int descriptor = -1;
        bool program = false;
        // A program's attach point (0 SockOps, 1 SkMsg, 2 SkLookup) or a map's kind.
        std::int32_t kind = 0;
        std::int32_t key_size = 0;
        std::vector<Attachment> attachments;
    };
    std::map<std::int64_t, EbpfObject> ebpf;
    std::int64_t next_ebpf = 1;
    // Native memory and libraries of Std.DynamicForeign. Arena 0 is the
    // global arena, released at the end of the run.
    using Upcall = provider::Upcall;
    struct Arena {
        std::vector<void*> blocks;
        std::vector<void*> libraries;
        // Upcall stubs whose arena this is; closing it disables them.
        std::vector<Upcall*> upcalls;
    };
    struct Native {
        std::map<std::int64_t, Arena> arenas;
        std::int64_t next_arena = 1;
        Arena global;
        // Library handles by ID; ID 0 is the process's default lookup.
        std::map<std::int64_t, void*> libraries;
        std::int64_t next_library = 1;
        // The image's embedded shared object, if any, and its library ID
        // once loaded.
        const std::string* embedded_object = nullptr;
        std::int64_t embedded_id = 0;
        // Every upcall stub of the run. Stubs stay allocated until the run
        // ends, so a call through a disabled stub is detected, not a crash.
        std::vector<std::unique_ptr<Upcall, provider::UpcallDeleter>> upcalls;
    };
    Native native;
    std::shared_ptr<provider::TlsConnectJobs> tls_connect_jobs;
    // The run's HTTP exchanges (http_fetch_provider.cpp), from its first one.
    std::shared_ptr<provider::FetchJobs> fetch_jobs;
    // The tables whose fetch_jobs this state uses instead (share_exchanges).
    Tables* exchanges_of = nullptr;
    // QUIC endpoints and connections of neura.net.quic.* (quic_provider.cpp).
    std::shared_ptr<provider::QuicTables> quic;
};

namespace provider {

using Kind = nvr::TypeKind;

inline HostType void_type() { return HostType(Kind::Void); }
inline HostType boolean() { return HostType(Kind::Bool); }
inline HostType int32() { return HostType(Kind::Signed, 32); }
inline HostType int64() { return HostType(Kind::Signed, 64); }
inline HostType uint32() { return HostType(Kind::Unsigned, 32); }
inline HostType text() { return HostType(Kind::Text); }
inline HostType byte_list() { return HostType(Kind::List, std::vector<HostType>{HostType(Kind::Unsigned, 8)}); }
inline HostType text_list() { return HostType(Kind::List, std::vector<HostType>{text()}); }
inline HostType tuple(std::vector<HostType> fields) { return HostType(Kind::Object, std::move(fields)); }

// A version 1 signature with a uint32 error.
inline HostSignature signature(std::string name, std::vector<HostType> parameters, HostType success) {
    return HostSignature{std::move(name), 1, std::move(parameters), std::move(success), uint32()};
}

inline HostValue scalar(std::uint64_t bits) { return HostValue{bits, {}, {}}; }
inline HostValue int32_value(std::int32_t value) { return scalar(static_cast<std::uint32_t>(value)); }
inline HostValue int64_value(std::int64_t value) { return scalar(static_cast<std::uint64_t>(value)); }
inline HostValue bytes_value(std::string bytes) { return HostValue{0, std::move(bytes), {}}; }
inline HostValue tuple_value(std::vector<HostValue> elements) { return HostValue{0, {}, std::move(elements)}; }

inline std::int32_t as_int32(const HostValue& value) {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(value.bits));
}
inline std::int64_t as_int64(const HostValue& value) { return static_cast<std::int64_t>(value.bits); }
inline bool as_bool(const HostValue& value) { return value.bits != 0; }

inline HostCompletion fail(std::uint32_t code) { return HostCompletion::failed(scalar(code)); }
inline HostCompletion denied() { return fail(host_error::capability_denied); }

// Text that the operating system can take as a C string.
inline bool usable_text(const std::string& text) {
    return !text.empty() && text.find('\0') == std::string::npos;
}

// The poll timeout, in milliseconds, for a positive nanosecond timeout:
// rounded up and capped; -1 waits without limit.
int timeout_milliseconds(std::int64_t nanos);
// Whether `descriptor` has data to read or has reached its end, without
// waiting.
//
// On Windows it takes a HANDLE (W17): a console is readable when a key press
// other than a modifier or lock key is pending (the input records before it,
// such as key releases, modifier keys, focus, menu, mouse and buffer-size
// events, which a console read would not deliver, are removed so the handle
// stops being signaled); a pipe when PeekNamedPipe sees bytes or a broken
// pipe (the end of input); a disk file or another character device always.
// A handle that cannot be asked counts as readable, so the read reports the
// failure. The SOCKET overload asks WSAPoll with a timeout of 0; a socket
// that WSAPoll refuses also counts as readable, as poll(2) reports POLLNVAL.
bool readable_now(NativeFile descriptor);
#ifdef _WIN32
bool readable_now(NativeSocket socket);

// The syntax refusals of the Windows file-system host (W09), for a path as a
// program gives it: invalid_input for a drive-relative "X:name", a ':' inside
// a component, a reserved device name, a component that ends in a dot or a
// space, one of <>"|?* or a control character, and the "\\?\" and "\\.\"
// device namespaces; 0 when the text may be passed on. resolve_path applies
// it; a service that takes a path without prefixes applies it itself.
std::uint32_t windows_path_error(std::string_view path);
#endif

// A file-system path that a service other than the file services names: a
// pathname Unix-domain socket, an eBPF attach target. `path` is the text to
// hand to the system, or `error` says why the file grant refuses it.
struct GrantedPath {
    std::string path;
    std::uint32_t error = 0;
};
// The file grant's check for such a path, made before any system call uses
// it: without the fs capability CapabilityDenied; text the system cannot take
// InvalidInput; under --allow-fs prefixes the path is resolved (resolve_path,
// the resolver of the file services) and must lie within a prefix, or the
// answer is CapabilityDenied whether or not the path exists. `follow_last` is
// false for a name the call creates (a socket bind) and true for one it
// opens or reaches (a connect). With prefixes, `path` is the resolved text.
GrantedPath granted_path(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                         const std::string& path, bool follow_last);

// Some systems accept leading zeroes in a dotted quad, including the
// dotted suffix of IPv6 addresses. Std.Net.Core.Ipv4Addr rejects them.
bool padded_ipv4(std::string_view host);

// Whether the system's resolver would read `host` as a numeric address that
// the library's parsers (Std.Net.Core.IpAddr) do not accept: the inet_aton
// shorthands such as "127.1", "2130706433", "0x7f.0.0.1" or "0177.0.0.1".
// The address services treat such text as a host name, which no name
// service answers (NotFound), so a program that checked a host with the
// library reaches only what it checked. The forms strict_inet_pton takes, an
// IPv6 address with a "%zone" included, are numeric addresses as before.
bool numeric_shorthand(const std::string& host);

// inet_pton with one reading on every host. C libraries differ on an IPv4
// part written with a leading zero: glibc refuses "0177.0.0.1", macOS reads
// it as 177.0.0.1, and inet_aton reads it as the octal 127.0.0.1. Such text
// is not an address here, alone or at the end of an IPv6 address, as it is
// none to Std.Net.Core.IpAddr. Every provider parses with this.
int strict_inet_pton(int family, const char* text, void* out);

using Adder = std::function<void(HostSignature, FunctionService::Handler)>;
// Adds version 1 and cancellable version 2, or a later version alone.
using OverlapAdder = std::function<void(HostSignature, FunctionService::Handler, FunctionService::Begin)>;

// The task clock reading `nanos` after `now`, without overflow.
inline std::int64_t deadline_after(std::int64_t now, std::int64_t nanos) {
    return nanos > INT64_MAX - now ? INT64_MAX - 1 : now + nanos;
}
// The steady-clock point `nanos` (at least 0) after `now`, or the clock's
// last point when the sum would pass it: a timeout near INT64_MAX means no
// practical limit, not an overflow.
inline std::chrono::steady_clock::time_point steady_deadline(std::chrono::steady_clock::time_point now,
                                                             std::int64_t nanos) {
    using Clock = std::chrono::steady_clock;
    const auto span = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(nanos));
    return span > Clock::time_point::max() - now ? Clock::time_point::max() : now + span;
}
inline HostCompletion cancelled_answer() { return fail(host_error::cancelled); }

#ifndef _WIN32
// A path argument checked against the fs capability and the prefixes once,
// for a service to use without resolving it again: the services hand
// `directory` and `name` to the *at calls. Without prefixes they are
// AT_FDCWD and the argument. Under prefixes the argument is resolved by
// resolve_path and checked; `directory` is then opened by walking the
// resolved components from the directory above the granted prefix, each
// with O_NOFOLLOW, so a component replaced by a link after the check is
// refused (capability_denied) instead of followed, and `name` is the last
// resolved component, which a service opens without following
// (`restricted`; nofollow_failure gives the code of such an open). `name`
// is "." for the root itself under the prefix "/".
class CheckedPath {
public:
    CheckedPath() = default;
    CheckedPath(CheckedPath&& other) noexcept
        : directory(std::exchange(other.directory, AT_FDCWD)), name(std::move(other.name)), error(other.error),
          restricted(other.restricted) {}
    CheckedPath& operator=(CheckedPath&& other) noexcept {
        if (this != &other) {
            if (directory >= 0) ::close(directory);
            directory = std::exchange(other.directory, AT_FDCWD);
            name = std::move(other.name);
            error = other.error;
            restricted = other.restricted;
        }
        return *this;
    }
    ~CheckedPath() {
        if (directory >= 0) ::close(directory);
    }

    // For a caller that must pass a path, not a descriptor, such as bind(2)
    // and connect(2) of a Unix-domain socket: the name below the verified
    // directory through that directory's descriptor, "/proc/self/fd/N/name"
    // on Linux, so that the name is looked up from the checked directory
    // and its ancestors are not resolved again. macOS has no such form: the
    // text is the directory's current path (F_GETPATH) and the name, so its
    // ancestors are resolved again at the call; empty where neither exists.
    // Without prefixes, the argument. Valid while this object lives.
    std::string descriptor_path() const;

    int directory = AT_FDCWD;
    std::string name;
    std::uint32_t error = 0;
    bool restricted = false;
};
// With `walk` false, only the capability and prefix check: the result holds
// the error and no directory, for a service that checks every path it takes
// before it uses any of them.
CheckedPath check_path_at(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                          const std::string& path, bool follow_last, bool walk = true);
// openat(2) with O_CLOEXEC, retried after EINTR.
int retry_openat(int directory, const char* name, int flags);
// The code of a failed open of `name` in `directory` with O_NOFOLLOW: a link
// where the resolution saw none was put there after the check and answers
// capability_denied.
std::uint32_t nofollow_failure(int directory, const char* name, int error);
#endif

void add_fs_services(const Adder& add, const OverlapAdder& overlap, StandardServices::Tables& tables,
                     const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes);
// The QUIC services (src/nvm/quic_provider.cpp). Each service shares the
// provider's background work; every waiting one is cancellable at version 1.
using QuicAdder = std::function<void(HostSignature, FunctionService::Handler, BackgroundWork*)>;
using QuicOverlapAdder =
    std::function<void(HostSignature, FunctionService::Handler, FunctionService::Begin, BackgroundWork*)>;
void add_quic_services(const QuicAdder& add, const QuicOverlapAdder& overlap, StandardServices::Tables& tables,
                       const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes);
void close_quic(StandardServices::Tables& tables);
// A test seam: how many connections an endpoint holds in their handshake
// (quic_provider.cpp, HandshakeLimits); -1 for an ID that is not a live
// endpoint, and in a build without QUIC.
std::int64_t quic_handshakes_for_testing(StandardServices::Tables& tables, std::int64_t endpoint);
// A test seam: how many streams a connection holds (not released); -1 for
// an ID that is not a live connection.
std::int64_t quic_streams_for_testing(StandardServices::Tables& tables, std::int64_t connection);
void add_net_services(const Adder& add, const OverlapAdder& overlap, StandardServices::Tables& tables,
                      const Capabilities& capabilities);
void add_ffi_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities);
void close_files(StandardServices::Tables& tables);
void close_native(StandardServices::Tables& tables);
// The target triple this runner was built for.
std::string native_triple();
// Loads a shared object held in memory and returns its handle, or nullptr.
void* load_embedded_object(const std::string& object);
void close_sockets(StandardServices::Tables& tables);
// UDP, Unix-domain sockets, options, resolution and send_file, over the same
// socket table.
std::optional<std::uint32_t> set_socket_option(NativeSocket socket, std::int32_t option, std::int64_t value);
std::optional<std::uint32_t> set_socket_options(NativeSocket socket, const HostValue& options, const HostValue& values);
// A pending socket operation owns a descriptor/reference through its last attempt.
struct SocketReference {
    NativeSocket descriptor;
    std::shared_ptr<void> owner;
};
std::optional<SocketReference> hold_socket(NativeSocket descriptor);
#ifndef _WIN32
// send() for the one call of a pending operation, which must not wait: it
// stores what the socket takes now and returns the count, or fails with
// EAGAIN when the socket takes nothing. MSG_DONTWAIT is added to `flags`.
// Linux takes that flag as "do not wait" on a socket in blocking mode. Darwin
// does not on the sending side: a stream send with more bytes than the
// socket's buffer has room for stores what fits and then waits for room for
// the rest, unless the socket itself is in non-blocking mode. There the open
// file description is switched for the one call and back, as Winsock sockets
// are; the sockets of the table stay in blocking mode between calls.
long long send_without_waiting(NativeSocket socket, const void* data, std::size_t size, int flags);
#endif
// The text of a socket address of `length` bytes (a sockaddr_storage): the
// numeric address and port, or a Unix-domain path (`@` and the name for a
// Linux abstract one, empty when unnamed) and port 0. Nothing when the
// address cannot be formatted. neura.net.local_address and neura.net.accept
// version 3 answer with it.
std::optional<std::pair<std::string, std::int32_t>> socket_address_text(const void* address, std::size_t length);
// neura.net.unix.seqpacket.*: Unix-domain SOCK_SEQPACKET sockets, on Linux;
// Unsupported elsewhere. `cancellable` adds a service as it is given, at its
// own version, overlapping and cancellable.
// A pathname socket also needs the file grant for its path (granted_path);
// `prefixes` must outlive the services.
void add_seqpacket_services(const Adder& add, const OverlapAdder& cancellable, StandardServices::Tables& tables,
                            const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes);
void add_socket_services(const Adder& add, const OverlapAdder& overlap, StandardServices::Tables& tables,
                         const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes);
// TLS client and server streams (OpenSSL when built with NEURA_NVM_TLS).
void add_tls_services(const Adder& add, const OverlapAdder& cancellable, StandardServices::Tables& tables,
                      const Capabilities& capabilities,
                      const std::vector<ResolvedPath>& prefixes);
void close_tls(StandardServices::Tables& tables);
// neura.net.ebpf.* (ebpf and net groups; Linux, Unsupported elsewhere).
void add_ebpf_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities,
                       const std::vector<ResolvedPath>& prefixes);

// The most attachments one eBPF program holds; another is refused (Other).
inline constexpr std::size_t max_ebpf_attachments = 64;

// The cgroup directory (target 0) or network namespace file (target 2) of
// neura.net.ebpf.prog_attach, opened: the descriptor and the file's identity,
// or the error. The path needs the file grant as a Unix socket path does:
// under prefixes it is walked with check_path_at and opened from the checked
// directory; it is
// opened without blocking (a FIFO cannot stall the call) and must be a
// cgroup v2 directory or an nsfs file (4 otherwise). A /proc/<pid>/ns link,
// which resolves to no path, is checked at its own place in procfs. Linux
// only.
struct EbpfTarget {
    int descriptor = -1;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint32_t error = 0;
};
EbpfTarget open_ebpf_target(const Capabilities& capabilities, const std::vector<ResolvedPath>& prefixes,
                            const std::string& path, std::int32_t target);

// Why a program may not take `candidate`: Other when it holds
// max_ebpf_attachments already, AlreadyExists when it is attached to the same
// map or file already; nothing when it may.
std::optional<std::uint32_t> ebpf_attachment_refusal(const StandardServices::Tables::EbpfObject& program,
                                                     const StandardServices::Tables::EbpfObject::Attachment& candidate);
void close_ebpf(StandardServices::Tables& tables);
// The hand-off of accepted connections between tasks (neura.net.handoff.*).
void add_handoff_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities);

} // namespace provider
} // namespace neura::nvm
