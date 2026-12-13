// The QUIC provider (src/nvm/quic_provider.cpp),
// driven through the real PendingRequests driver: both peers in one process
// over loopback. Registered with CTest as host-quic-provider in TLS builds;
// argv[1] is the pinned openssl command, used to make a certificate.
//
// - A stream with a write pending (blocked by the peer's flow-control
//   window) refuses a second write with Busy, and still accepts a read.
// - A pending read whose connection another caller closes completes with
//   NotFound, the closed-handle code.
// - A closed connection's ID stays refused after a new connection reused
//   its slot; the new ID has the same slot and a new generation.
// - Live connections are serviced on every driver check (BackgroundWork):
//   data a completed write accepted reaches the peer while only the peer's
//   read is pending.
// - Both sides report the peer's address; a client's session ticket resumes
//   a later connection on both sides, and tickets that are not a session, are
//   truncated or name another ALPN protocol are refused.
// - Held handshakes: floods of silent clients (OpenSSL clients driven here
//   until they have sent their Initial after the server's Retry, then never
//   again) hold at most 8 handshakes per source and 64 in all, each freed
//   at the handshake timeout without an accept call, and an honest client is
//   still accepted within that timeout plus a margin.
// - Stream release: thousands of sequential streams, each released by both
//   sides once done, leave no stream held and memory within a bound that
//   separates them from unreleased streams; a released stream
//   answers NotFound, pending operations included; at the open-stream limit
//   (4 here, through connect version 2 and listen version 3) open_stream
//   answers StreamLimit and accept_stream waits, quietly, until a release,
//   or, blocking, answers StreamLimit at once.
// - The stream lifetime limit: past it a connection's open_stream and
//   accept_stream answer StreamLifetime, pending accepts included, and the
//   peer, given no more stream credit, finds its opens refused once its
//   credit is spent; limits out of their bounds are refused at the call.
// - Lowered handshake limits (listen version 3) hold that many handshakes.
// Winsock before anything that may include windows.h, in the order of
// src/platform/windows.hpp.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

#include "nvm/provider_internal.hpp"
#include "nvm/driver.hpp"

#include <openssl/err.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <utility>
#include <vector>
#include <string>
#include <thread>

using namespace neura::nvm;
using namespace neura::nvm::provider;
namespace fs = std::filesystem;

namespace {

class LiveClock final : public TaskClock {
public:
    std::int64_t now() override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
    }
    void wait_until(std::int64_t deadline) override {
        std::this_thread::sleep_until(start_ + std::chrono::nanoseconds(deadline));
    }

private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

constexpr std::int64_t seconds = 1'000'000'000;
constexpr std::int64_t slot_mask = (std::int64_t{1} << 24) - 1;

HostValue text(std::string value) { return HostValue{0, std::move(value), {}}; }
HostValue texts(std::vector<std::string> values) {
    HostValue list;
    for (auto& value : values) list.elements.push_back(text(std::move(value)));
    return list;
}
HostValue number(std::int64_t value) { return scalar(static_cast<std::uint64_t>(value)); }

// A service's name, with "@<version>" after it from version 2 on.
std::string key_of(const HostSignature& signature) {
    return signature.version > 1 ? signature.name + "@" + std::to_string(signature.version) : signature.name;
}

struct Fixture {
    StandardServices::Tables tables;
    Capabilities capabilities;
    std::vector<ResolvedPath> prefixes;
    std::map<std::string, FunctionService::Handler> call;
    std::map<std::string, FunctionService::Begin> begin;
    BackgroundWork* background = nullptr;
    LiveClock clock;
    PendingRequests pending{clock};
    std::uint64_t sequence = 0;
    std::map<std::uint64_t, HostCompletion> done;

    Fixture() {
        capabilities.net = true;
        capabilities.fs = true;
        const QuicAdder add = [&](HostSignature signature, FunctionService::Handler handler, BackgroundWork* work) {
            call[key_of(signature)] = std::move(handler);
            background = work;
        };
        const QuicOverlapAdder overlap = [&](HostSignature signature, FunctionService::Handler handler,
                                             FunctionService::Begin start, BackgroundWork* work) {
            call[key_of(signature)] = std::move(handler);
            begin[key_of(signature)] = std::move(start);
            background = work;
        };
        add_quic_services(add, overlap, tables, capabilities, prefixes);
        assert(background != nullptr);
        pending.add_background(background);
    }
    ~Fixture() { close_quic(tables); }

    HostCompletion now(const std::string& name, std::vector<HostValue> args) {
        return call.at("neura.net.quic." + name)(HostRequest{0, 0, std::move(args)});
    }

    // Starts an overlapping request; returns its sequence number.
    std::uint64_t start(const std::string& name, std::vector<HostValue> args) {
        const auto id = sequence++;
        HostRequest request{id, 0, std::move(args)};
        request.now = clock.now();
        pending.add(id, begin.at("neura.net.quic." + name)(request), true);
        return id;
    }

    // Runs driver checks until every listed request has completed.
    void until(std::initializer_list<std::uint64_t> wanted) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        const auto complete = [&] {
            for (const auto id : wanted) if (!done.contains(id)) return false;
            return true;
        };
        while (!complete()) {
            assert(std::chrono::steady_clock::now() < deadline && "driver did not complete the requests");
            for (auto& answer : pending.wait(std::nullopt)) done.emplace(answer.sequence, answer.completion);
        }
    }

    // How many times the driver's wait returned within `milliseconds` while
    // nothing completes: a pending operation that made the driver spin would
    // give thousands.
    int wakeups(int milliseconds) {
        const auto end = clock.now() + std::int64_t{milliseconds} * 1'000'000;
        int count = 0;
        while (clock.now() < end) {
            for (auto& answer : pending.wait(end)) done.emplace(answer.sequence, answer.completion);
            ++count;
        }
        return count;
    }

    HostCompletion take(std::uint64_t id) {
        until({id});
        auto answer = done.at(id);
        done.erase(id);
        return answer;
    }
};

void expect_code(const HostCompletion& completion, std::uint32_t code, const char* what) {
    if (completion.success || completion.value.bits != code) {
        std::cerr << what << ": expected error " << code << ", got "
                  << (completion.success ? std::string("success") : std::to_string(completion.value.bits)) << '\n';
        std::exit(1);
    }
}

// The line std::system runs for `openssl <arguments>`, with its output
// discarded. The program path is quoted: on Windows the job passes one with
// mixed separators (D:\...\server-components/openssl/bin/openssl.exe), and
// cmd.exe ends an unquoted command name at the first '/', which it reads as
// a switch. std::system runs `cmd /c <line>` there, and when the line starts
// with a quote and holds more than two, cmd strips its first and last quote,
// so the whole line gets one more pair of quotes around it. `-subj /CN=...`
// is passed as written: the pinned openssl is a native program, and only an
// MSYS build would rewrite an argument that starts with '/'.
std::string openssl_command(const std::string& openssl, const std::string& arguments) {
#ifdef _WIN32
    return "\"\"" + openssl + "\" " + arguments + " > NUL 2>&1\"";
#else
    return "\"" + openssl + "\" " + arguments + " >/dev/null 2>&1";
#endif
}

// The process's resident memory in bytes, where it is read (Linux); 0
// elsewhere.
std::int64_t resident_bytes() {
#ifdef __linux__
    std::ifstream statm("/proc/self/statm");
    std::int64_t size = 0;
    std::int64_t resident = 0;
    if (statm >> size >> resident) return resident * 4096;
#endif
    return 0;
}

std::int64_t first_int(const HostCompletion& completion) {
    assert(completion.success);
    return as_int64(completion.value.elements.at(0));
}

// Whether a datagram waits on `socket`, without waiting.
bool readable(int socket) {
#ifdef _WIN32
    WSAPOLLFD item{static_cast<SOCKET>(socket), POLLRDNORM, 0};
    return ::WSAPoll(&item, 1, 0) > 0 && (item.revents & POLLRDNORM) != 0;
#else
    pollfd item{socket, POLLIN, 0};
    return ::poll(&item, 1, 0) > 0 && (item.revents & POLLIN) != 0;
#endif
}

// A failed check that names its numbers, also where the run cannot be
// watched (an assert's message loses them, and a buffered stdout is lost at
// the abort).
void require(bool holds, const std::string& what) {
    if (holds) return;
    std::cout << std::flush;
    std::cerr << "FAIL " << what << '\n' << std::flush;
    std::exit(1);
}

void require_equal(std::int64_t expected, std::int64_t actual, const std::string& what) {
    require(expected == actual, what + ": expected " + std::to_string(expected) + ", got " + std::to_string(actual));
}

// An OpenSSL QUIC client from `local` (a numeric IPv4 address) to
// 127.0.0.1:`port`, which only the caller drives (SSL_connect), so it goes
// silent when the caller stops. Null when `local` cannot be bound (macOS has
// only 127.0.0.1 by default).
struct SilentClient {
    SSL_CTX* context = nullptr;
    SSL* ssl = nullptr;
    int socket = -1;
    SilentClient() = default;
    SilentClient(const SilentClient&) = delete;
    SilentClient& operator=(const SilentClient&) = delete;
    ~SilentClient() {
        if (ssl) SSL_free(ssl);
        if (context) SSL_CTX_free(context);
        if (socket >= 0) BIO_closesocket(socket);
    }
};

std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> ipv4_address(const char* host, int port) {
    std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> address(BIO_ADDR_new(), BIO_ADDR_free);
    in_addr raw{};
    if (!address || ::inet_pton(AF_INET, host, &raw) != 1 ||
        BIO_ADDR_rawmake(address.get(), AF_INET, &raw, sizeof raw, htons(static_cast<std::uint16_t>(port))) != 1) {
        address.reset();
    }
    return address;
}

std::unique_ptr<SilentClient> silent_client(const char* local, int port) {
    auto client = std::make_unique<SilentClient>();
    const auto from = ipv4_address(local, 0);
    const auto to = ipv4_address("127.0.0.1", port);
    require(from != nullptr && to != nullptr, "silent client: addresses");
    client->socket = BIO_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, BIO_SOCK_NONBLOCK);
    require(client->socket >= 0, "silent client: socket");
    if (BIO_bind(client->socket, from.get(), 0) != 1) return nullptr;
    client->context = SSL_CTX_new(OSSL_QUIC_client_method());
    client->ssl = client->context ? SSL_new(client->context) : nullptr;
    BIO* datagram = client->ssl ? BIO_new_dgram(client->socket, BIO_NOCLOSE) : nullptr;
    require(datagram != nullptr, "silent client: datagram BIO");
    SSL_set_bio(client->ssl, datagram, datagram);
    static const unsigned char alpn[] = {5, 's', 'p', 'i', 'k', 'e'};
    require(SSL_set_alpn_protos(client->ssl, alpn, sizeof alpn) == 0, "silent client: ALPN");
    require(SSL_set_tlsext_host_name(client->ssl, "localhost") == 1, "silent client: SNI");
    require(SSL_set1_initial_peer_addr(client->ssl, to.get()) == 1, "silent client: peer address");
    require(SSL_set_blocking_mode(client->ssl, 0) == 1, "silent client: nonblocking mode");
    // No idle timeout from this side either.
    require(SSL_set_feature_request_uint(client->ssl, SSL_VALUE_QUIC_IDLE_TIMEOUT, 0) == 1, "silent client: idle timeout 0");
    return client;
}

} // namespace

int main(int argc, char** argv) {
    // Every progress line reaches the log at once, even when a check aborts.
    std::cout.setf(std::ios::unitbuf);
    // Registered only in builds with the TLS provider, which serves QUIC.
    assert(argc == 2);
    // A directory of this run's own, named by the steady clock, which needs
    // no process ID call: the test also builds on Windows.
    const auto dir = fs::temp_directory_path() /
                     ("neura-quic-provider-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const auto cert = (dir / "cert.pem").string();
    const auto key = (dir / "key.pem").string();
    const auto command = openssl_command(argv[1], "req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "
                                         "-days 2 -subj /CN=localhost -addext subjectAltName=DNS:localhost -keyout \"" +
                                         key + "\" -out \"" + cert + "\"");
    assert(std::system(command.c_str()) == 0);
    const auto client_cert = (dir / "client.pem").string();
    const auto client_key = (dir / "client.key").string();
    const auto client_command = openssl_command(argv[1], "req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 "
                                                "-nodes -days 2 -subj /CN=quic-client -keyout \"" + client_key +
                                                "\" -out \"" + client_cert + "\"");
    assert(std::system(client_command.c_str()) == 0);
    {
        Fixture f;
        const auto listened = f.now("listen", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                               texts({"spike"}), number(30 * seconds), int32_value(1200), text("")});
        assert(listened.success);
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto connect_args = [&] {
            return std::vector<HostValue>{text("127.0.0.1"), int32_value(port), number(10 * seconds),
                                          text("localhost"), texts({"spike"}), text(cert), number(30 * seconds), int32_value(1200), text(""), text(""), text("")};
        };
        const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
        const auto quiet_accept = f.wakeups(300);
        std::cout << "  (accept with no client: " << quiet_accept << " driver wakeups in 300 ms)\n";
        assert(quiet_accept < 40 && f.done.empty());
        const auto connecting = f.start("connect", connect_args());
        const auto client = first_int(f.take(connecting));
        const auto server = first_int(f.take(accepting));

        // A stream the client opens and writes to, accepted by the server.
        const auto opened = f.now("open_stream", {number(client), scalar(1)});
        assert(opened.success);
        const auto stream = as_int64(opened.value);
        assert(f.take(f.start("stream_write", {number(client), number(stream), text("x"), scalar(0),
                                                number(10 * seconds)})).success);
        // Only the server's accept is pending now: the write above was
        // accepted into OpenSSL's buffer, and servicing sends it.
        const auto accepted = f.take(f.start("accept_stream", {number(server), number(10 * seconds)}));
        assert(accepted.success && as_int64(accepted.value.elements.at(0)) == stream);
        std::cout << "PASS a completed write reaches the peer while only the peer waits\n";

        // At the driver: an accept_stream and reads on two
        // streams are pending at once; the client then makes all three ready
        // before the driver checks again, and one check completes all three.
        const auto second_open = f.now("open_stream", {number(client), scalar(1)});
        assert(second_open.success);
        const auto second = as_int64(second_open.value);
        assert(f.take(f.start("stream_write", {number(client), number(second), text("y"), scalar(0),
                                                number(10 * seconds)})).success);
        assert(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})).success);
        for (const auto id : {stream, second}) {
            const auto first_bytes = f.take(f.start("stream_read", {number(server), number(id), int32_value(16),
                                                                    number(10 * seconds)}));
            assert(first_bytes.success);
        }
        const auto waiting_accept = f.start("accept_stream", {number(server), number(10 * seconds)});
        const auto waiting_first = f.start("stream_read", {number(server), number(stream), int32_value(16),
                                                           number(10 * seconds)});
        const auto waiting_second = f.start("stream_read", {number(server), number(second), int32_value(16),
                                                            number(10 * seconds)});
        for (auto& answer : f.pending.poll()) f.done.emplace(answer.sequence, answer.completion);
        assert(f.done.empty() && "nothing is ready before the client writes");
        const auto client_write = [&](std::int64_t id, const char* bytes) {
            HostRequest request{900, 0, {number(client), number(id), text(bytes), scalar(0), number(seconds)}};
            const auto started = f.begin.at("neura.net.quic.stream_write")(request);
            assert(std::holds_alternative<HostCompletion>(started) && std::get<HostCompletion>(started).success);
        };
        client_write(stream, "1");
        client_write(second, "2");
        const auto third_open = f.now("open_stream", {number(client), scalar(1)});
        assert(third_open.success);
        client_write(as_int64(third_open.value), "3");
        // The client flushes what it buffered (a new stream's first data is sent
        // by event processing, which a driver check would run), and the
        // datagrams reach the server's socket before the next check.
        for (int i = 0; i < 3; ++i) {
            f.background->run();
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const auto one_pass = f.pending.poll();
        if (one_pass.size() != 3) {
            std::cerr << "one driver check completed " << one_pass.size() << " of the 3 pending requests:";
            for (const auto& answer : one_pass) {
                std::cerr << ' ' << (answer.sequence == waiting_accept ? "accept" : answer.sequence == waiting_first
                    ? "first" : "second");
            }
            std::cerr << '\n';
            return 1;
        }
        for (const auto& answer : one_pass) {
            assert(answer.completion.success);
            assert(answer.sequence == waiting_accept || answer.sequence == waiting_first ||
                   answer.sequence == waiting_second);
        }
        std::cout << "PASS accept_stream and two reads pending together complete in one driver check\n";

        // An idle connection with a read pending on each side is quiet.
        const auto idle_server = f.start("stream_read", {number(server), number(second), int32_value(16),
                                                         number(10 * seconds)});
        const auto idle_client = f.start("stream_read", {number(client), number(second), int32_value(16),
                                                         number(10 * seconds)});
        const auto quiet_idle = f.wakeups(300);
        std::cout << "  (idle connection, a read pending on each side: " << quiet_idle << " wakeups in 300 ms)\n";
        assert(quiet_idle < 40 && !f.done.contains(idle_server) && !f.done.contains(idle_client));
        f.pending.cancel(idle_server);
        f.pending.cancel(idle_client);
        expect_code(f.take(idle_server), host_error::cancelled, "cancelled idle read");
        expect_code(f.take(idle_client), host_error::cancelled, "cancelled idle read");

        // A write larger than the peer's stream window stays pending; a second
        // write on that stream is refused at once, a read is not.
        const std::string big(2 * 1024 * 1024, 'b');
        const auto blocked = f.start("stream_write", {number(client), number(stream), text(big), scalar(0),
                                                      number(10 * seconds)});
        for (auto& answer : f.pending.poll()) f.done.emplace(answer.sequence, answer.completion);
        assert(!f.done.contains(blocked));
        expect_code(std::get<HostCompletion>(f.begin.at("neura.net.quic.stream_write")(
                        HostRequest{999, 0, {number(client), number(stream), text("y"), scalar(0), number(seconds)}})),
                    host_error::busy, "second write on a stream with a write pending");
        const auto client_read = f.start("stream_read", {number(client), number(stream), int32_value(16),
                                                         number(10 * seconds)});
        // While the peer's window fills, acknowledgments wake the driver; once
        // it is full and acknowledged, the blocked write is quiet.
        const auto filling = f.wakeups(1000);
        const auto quiet_blocked = f.wakeups(300);
        std::cout << "  (write blocked by flow control: " << filling << " wakeups while the window filled, then "
                  << quiet_blocked << " in 300 ms)\n";
        assert(quiet_blocked < 40 && !f.done.contains(blocked));
        std::size_t received = 0;
        while (received < big.size()) {
            const auto chunk = f.take(f.start("stream_read", {number(server), number(stream), int32_value(1 << 20),
                                                              number(10 * seconds)}));
            if (!chunk.success) {
                std::cerr << "server read failed with " << chunk.value.bits << " after " << received << " bytes\n";
                return 1;
            }
            received += chunk.value.elements.at(0).bytes.size();
        }
        const auto written = f.take(blocked);
        assert(written.success && as_int32(written.value.elements.at(0)) == static_cast<std::int32_t>(big.size()));
        std::cout << "PASS one pending write per stream; a read in the other direction runs meanwhile\n";

        // stream_read version 2: a filling read completes only with `maximum`
        // bytes or at the FIN, which it marks with ending 4; one ended early
        // answers the bytes it consumed with ending 5 and the reason.
        const auto fill = [&](std::int64_t id, std::int32_t maximum, std::int64_t timeout) {
            return f.start("stream_read@2", {number(server), number(id), int32_value(maximum), number(timeout),
                                             scalar(1)});
        };
        const auto ending = [](const HostCompletion& answer) { return as_int32(answer.value.elements.at(1)); };
        const auto fill_open = f.now("open_stream", {number(client), scalar(1)});
        assert(fill_open.success);
        const auto filled_stream = as_int64(fill_open.value);
        const auto client_sends = [&](std::int64_t id, const char* bytes, bool fin) {
            assert(f.take(f.start("stream_write", {number(client), number(id), text(bytes), scalar(fin ? 1 : 0),
                                                    number(10 * seconds)})).success);
        };
        client_sends(filled_stream, "ab", false);
        assert(as_int64(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})).value.elements.at(0))
               == filled_stream);
        const auto five = fill(filled_stream, 5, 10 * seconds);
        for (int i = 0; i < 5; ++i) f.wakeups(20);
        assert(!f.done.contains(five) && "a filling read waits for all its bytes");
        client_sends(filled_stream, "cdefgh", false);
        const auto first_five = f.take(five);
        assert(first_five.success && first_five.value.elements.at(0).bytes == "abcde" && ending(first_five) == 0);
        client_sends(filled_stream, "ij", true);
        const auto to_fin = f.take(fill(filled_stream, 100, 10 * seconds));
        assert(to_fin.success && to_fin.value.elements.at(0).bytes == "fghij" && ending(to_fin) == 4);
        expect_code(std::get<HostCompletion>(f.begin.at("neura.net.quic.stream_read@2")(
                        HostRequest{902, 0, {number(server), number(filled_stream), int32_value((1 << 20) + 1),
                                             number(seconds), scalar(1)}})),
                    host_error::invalid_input, "a filling read of more than 1 MiB");
        const auto prefix_open = f.now("open_stream", {number(client), scalar(1)});
        assert(prefix_open.success);
        const auto prefix_stream = as_int64(prefix_open.value);
        client_sends(prefix_stream, "xy", false);
        assert(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})).success);
        const auto expired = f.take(fill(prefix_stream, 10, seconds / 2));
        assert(expired.success && expired.value.elements.at(0).bytes == "xy" && ending(expired) == 5 &&
               as_int64(expired.value.elements.at(2)) == host_error::timed_out);
        client_sends(prefix_stream, "q", false);
        const auto cancelled = fill(prefix_stream, 10, 10 * seconds);
        for (int i = 0; i < 5; ++i) f.wakeups(20);
        f.pending.cancel(cancelled);
        const auto cancelled_answer = f.take(cancelled);
        assert(cancelled_answer.success && cancelled_answer.value.elements.at(0).bytes == "q" &&
               ending(cancelled_answer) == 5 && as_int64(cancelled_answer.value.elements.at(2)) == host_error::cancelled);
        const auto nothing = fill(prefix_stream, 10, 10 * seconds);
        f.pending.cancel(nothing);
        expect_code(f.take(nothing), host_error::cancelled, "a cancelled filling read that consumed nothing");
        std::cout << "PASS stream_read version 2 fills under one timeout, marks the FIN, and answers a prefix it "
                     "consumed before its timeout or a cancel\n";

        // finish waits until the peer acknowledged every byte, or its
        // deadline: acknowledged true for a small write the peer's
        // transport acknowledges; false when the data cannot all be sent
        // within the deadline because the peer's window is closed.
        const auto acked_open = f.now("open_stream", {number(client), scalar(1)});
        assert(acked_open.success);
        const auto acked = f.take(f.start("stream_write", {number(client), number(as_int64(acked_open.value)),
                                                           text("z"), scalar(1), number(5 * seconds)}));
        assert(acked.success && as_bool(acked.value.elements.at(3)));
        const auto stuck_open = f.now("open_stream", {number(client), scalar(1)});
        assert(stuck_open.success);
        const auto stuck = f.take(f.start("stream_write", {number(client), number(as_int64(stuck_open.value)),
                                                           text(std::string(3 * 1024 * 1024, 's')), scalar(1),
                                                           number(seconds / 2)}));
        if (!stuck.success || as_bool(stuck.value.elements.at(3))) {
            std::cerr << "stuck finish: success=" << stuck.success << " value=" << stuck.value.bits;
            if (stuck.success) std::cerr << " sent=" << as_int32(stuck.value.elements.at(0)) << " acknowledged="
                                         << as_bool(stuck.value.elements.at(3));
            std::cerr << '\n';
            return 1;
        }
        std::cout << "PASS finish reports whether the peer acknowledged everything before its deadline\n";

        // A pending read whose connection is closed by another caller.
        const auto orphan = f.start("stream_read", {number(server), number(stream), int32_value(16),
                                                    number(10 * seconds)});
        assert(f.now("close", {number(server), number(9), text("closing"), number(2 * seconds)}).success);
        expect_code(f.take(orphan), host_error::not_found, "pending read of a closed connection");
        std::cout << "PASS a pending read ends when another caller closes its connection\n";

        // The client's own read ends once the peer is gone (idle or close),
        // or is cancelled here; either way it is answered.
        f.pending.cancel(client_read);
        const auto client_read_answer = f.take(client_read);
        std::cout << "  (the client's read ended: " << (client_read_answer.success ? "success" : "error " +
                     std::to_string(client_read_answer.value.bits)) << ")\n";

        // A closed ID never reaches the object that reuses its slot.
        const auto closed_client = f.now("close", {number(client), number(0), text(""), number(2 * seconds)});
        if (!closed_client.success) {
            std::cerr << "client close failed with " << closed_client.value.bits << '\n';
            return 1;
        }
        const auto reconnect = f.start("connect", connect_args());
        const auto again = first_int(f.take(reconnect));
        assert((again & slot_mask) == (client & slot_mask) && again != client);
        expect_code(f.now("open_stream", {number(client), scalar(1)}), host_error::not_found,
                    "stale connection ID after its slot was reused");
        assert(f.now("open_stream", {number(again), scalar(1)}).success);
        std::cout << "PASS a reused slot gets a new generation; the stale ID is refused\n";
        assert(f.now("close", {number(endpoint), number(0), text(""), number(2 * seconds)}).success);

        // A client that sends its first flight and stops: the endpoint's
        // pending accept stays quiet instead of spinning.
        const auto second_listen = f.now("listen", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                                    texts({"spike"}), number(30 * seconds), int32_value(1200), text("")});
        assert(second_listen.success);
        const auto second_endpoint = as_int64(second_listen.value.elements.at(0));
        const auto second_port = as_int32(second_listen.value.elements.at(1));
        const auto stalled_accept = f.start("accept", {number(second_endpoint), number(10 * seconds)});
        {
            HostRequest stalled{901, 0, {text("127.0.0.1"), int32_value(second_port), number(10 * seconds),
                                         text("localhost"), texts({"spike"}), text(cert), number(30 * seconds), int32_value(1200), text(""), text(""), text("")}};
            stalled.now = f.clock.now();
            // Never added to the driver: the client's Initial is sent and nothing follows.
            auto never_driven = f.begin.at("neura.net.quic.connect")(stalled);
            assert(std::holds_alternative<PendingOperation>(never_driven));
            const auto quiet_handshake = f.wakeups(300);
            std::cout << "  (accept with a stalled client handshake: " << quiet_handshake << " wakeups in 300 ms)\n";
            assert(quiet_handshake < 40 && !f.done.contains(stalled_accept));

            // A good client meanwhile is accepted although the stalled one is
            // still in its handshake.
            const auto good = f.start("connect", {text("127.0.0.1"), int32_value(second_port), number(10 * seconds),
                                                   text("localhost"), texts({"spike"}), text(cert), number(30 * seconds), int32_value(1200), text(""), text(""), text("")});
            const auto good_client = first_int(f.take(good));
            const auto good_server = first_int(f.take(stalled_accept));
            const auto good_stream = f.now("open_stream", {number(good_client), scalar(1)});
            assert(good_stream.success);
            assert(f.take(f.start("stream_write", {number(good_client), number(as_int64(good_stream.value)), text("g"),
                                                   scalar(0), number(10 * seconds)})).success);
            const auto arrived = f.take(f.start("accept_stream", {number(good_server), number(10 * seconds)}));
            assert(arrived.success && as_int64(arrived.value.elements.at(0)) == as_int64(good_stream.value));
            std::cout << "PASS a good client is accepted while a stalled client is still in its handshake\n";

            // A stream number is resolved inside the connection it is given with: a stream that is live on the
            // good client is refused on `again`, which has opened one stream only, and the connection is found.
            const auto own_stream = f.now("open_stream", {number(good_client), scalar(1)});
            assert(own_stream.success);
            const auto own = as_int64(own_stream.value);
            assert(own != as_int64(good_stream.value));
            expect_code(f.take(f.start("stream_write", {number(again), number(own), text("z"), scalar(0),
                                                        number(2 * seconds)})),
                        host_error::invalid_input, "a write on another connection's stream");
            expect_code(f.take(f.start("stream_read", {number(again), number(own), int32_value(1), number(0)})),
                        host_error::invalid_input, "a read of another connection's stream");
            assert(f.take(f.start("stream_write", {number(good_client), number(own), text("z"), scalar(0),
                                                   number(10 * seconds)})).success);
            std::cout << "PASS a stream number is looked up in the connection it is given with\n";

            // Closing the endpoint while one of its connections is closing and
            // an accept is pending: the closing connection
            // keeps the shared socket until it ends, the accept is refused.
            const auto closing = f.start("close", {number(good_server), number(3), text("bye"), number(2 * seconds)});
            const auto waiting = f.start("accept", {number(second_endpoint), number(10 * seconds)});
            assert(f.now("close", {number(second_endpoint), number(0), text(""), number(2 * seconds)}).success);
            expect_code(f.take(waiting), host_error::not_found, "accept pending when its endpoint closed");
            const auto ended = f.take(closing);
            assert(ended.success);
            assert(f.now("close", {number(good_client), number(0), text(""), number(2 * seconds)}).success);
            std::cout << "PASS closing an endpoint under a closing connection and a pending accept\n";
        }
    }
    {
        // Mutual TLS, and the idle timeout requested as a transport parameter.
        Fixture f;
        const auto listened = f.now("listen", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                               texts({"spike"}), number(30 * seconds), int32_value(1350),
                                               text(client_cert)});
        assert(listened.success);
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto connect_with = [&](std::int64_t idle, std::string certificate, std::string private_key) {
            return f.start("connect", {text("127.0.0.1"), int32_value(port), number(10 * seconds), text("localhost"),
                                       texts({"spike"}), text(cert), number(idle), int32_value(1350),
                                       text(std::move(certificate)), text(std::move(private_key)), text("")});
        };
        // Without a client certificate the server refuses the handshake: no connection is accepted.
        const auto refused_accept = f.start("accept", {number(endpoint), number(seconds)});
        const auto anonymous = connect_with(30 * seconds, "", "");
        expect_code(f.take(refused_accept), host_error::timed_out, "accept of a client without a certificate");
        // TLS 1.3 lets the client complete before the server checks its
        // certificate. Once the server's refusal arrives, opening a stream
        // reports the closed connection with its transport code, 0x100 plus
        // the TLS alert (certificate_required, 116), never Busy.
        const auto anonymous_answer = f.take(anonymous);
        if (anonymous_answer.success) {
            const auto refused_client = first_int(anonymous_answer);
            HostCompletion opened_after = f.now("open_stream@2", {number(refused_client), scalar(1)});
            for (int tries = 0; opened_after.success && as_int32(opened_after.value.elements.at(1)) == 0 && tries < 200;
                 ++tries) {
                static_cast<void>(f.wakeups(10));
                opened_after = f.now("open_stream@2", {number(refused_client), scalar(1)});
            }
            if (!opened_after.success || as_int64(opened_after.value.elements.at(0)) != -1 ||
                as_int32(opened_after.value.elements.at(1)) != 3 ||
                as_int64(opened_after.value.elements.at(2)) != 0x100 + 116) {
                std::cerr << "open_stream v2 after the refusal: success=" << opened_after.success;
                if (opened_after.success) {
                    std::cerr << " stream=" << as_int64(opened_after.value.elements.at(0))
                              << " ending=" << as_int32(opened_after.value.elements.at(1))
                              << " code=" << as_int64(opened_after.value.elements.at(2));
                } else {
                    std::cerr << " error=" << opened_after.value.bits;
                }
                std::cerr << '\n';
                return 1;
            }
            expect_code(f.now("open_stream", {number(refused_client), scalar(1)}), host_error::connection_reset,
                        "open_stream v1 on a connection the server refused");
            assert(f.now("close", {number(refused_client), number(0), text(""), number(seconds / 10)}).success);
        } else {
            std::cout << "  (the refusal reached the client's connect: error " << anonymous_answer.value.bits << ")\n";
            assert(anonymous_answer.value.bits == host_error::connection_reset);
        }
        std::cout << "PASS a client the server refused for want of a certificate sees the closed connection and its "
                     "TLS alert, not Busy\n";
        // With one that chains to the client CA, it is accepted.
        const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
        const auto mutual = connect_with(300'000'000, client_cert, client_key);
        const auto client = first_int(f.take(mutual));
        const auto server = first_int(f.take(accepting));
        (void)server;
        std::cout << "PASS mutual TLS: a client without a certificate is refused, one with a trusted one accepted\n";
        assert(f.now("close", {number(client), number(0), text(""), number(2 * seconds)}).success);

        // The idle timeout: a client asks for 300 ms and its server then goes
        // silent (a separate provider that nobody drives any more, as a peer
        // that vanished). OpenSSL keeps a live peer from going idle, so only a
        // silent one shows the timeout. The client's pending read reports
        // TimedOut well before the read's own 20-second limit; RFC 9000
        // section 10.1 lets the stack raise a short timeout to three probe
        // timeouts.
        Fixture g;
        const auto silent_listen = g.now("listen", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                                    texts({"spike"}), number(30 * seconds), int32_value(1200),
                                                    text("")});
        assert(silent_listen.success);
        const auto silent_port = as_int32(silent_listen.value.elements.at(1));
        const auto silent_accept = g.start("accept", {number(as_int64(silent_listen.value.elements.at(0))),
                                                      number(10 * seconds)});
        const auto idle_connect = f.start("connect", {text("127.0.0.1"), int32_value(silent_port),
                                                      number(10 * seconds), text("localhost"), texts({"spike"}),
                                                      text(cert), number(300'000'000), int32_value(1200), text(""),
                                                      text(""), text("")});
        const auto handshake_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!(f.done.contains(idle_connect) && g.done.contains(silent_accept))) {
            assert(std::chrono::steady_clock::now() < handshake_deadline);
            for (auto& answer : f.pending.poll()) f.done.emplace(answer.sequence, answer.completion);
            for (auto& answer : g.pending.poll()) g.done.emplace(answer.sequence, answer.completion);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto idle_client = first_int(f.take(idle_connect));
        const auto idle_opened = f.now("open_stream", {number(idle_client), scalar(1)});
        assert(idle_opened.success);
        const auto started = std::chrono::steady_clock::now();
        const auto idle_read = f.take(f.start("stream_read", {number(idle_client), number(as_int64(idle_opened.value)),
                                                              int32_value(16), number(20 * seconds)}));
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                  started).count();
        std::cout << "  (the silent peer's connection ended after " << waited << " ms)\n";
        expect_code(idle_read, host_error::timed_out, "read on a connection whose peer went silent");
        assert(waited < 15'000);
        std::cout << "PASS a requested idle timeout ends a quiet connection\n";
        assert(f.now("close", {number(endpoint), number(0), text(""), number(2 * seconds)}).success);
    }
    {
        // Session tickets and resumption without early data, and the peer
        // address both sides report.
        Fixture f;
        const auto listened = f.now("listen", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                               texts({"spike"}), number(30 * seconds), int32_value(1200), text("")});
        assert(listened.success);
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto connect_with = [&](std::string ticket, std::vector<std::string> alpn) {
            return f.start("connect", {text("127.0.0.1"), int32_value(port), number(10 * seconds), text("localhost"),
                                       texts(std::move(alpn)), text(cert), number(30 * seconds), int32_value(1200),
                                       text(""), text(""), text(std::move(ticket))});
        };
        const auto established = [&](std::uint64_t connecting) {
            const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
            const auto client = f.take(connecting);
            const auto server = f.take(accepting);
            assert(client.success && server.success);
            return std::pair{client.value, server.value};
        };
        const auto [first_client, first_server] = established(connect_with("", {"spike"}));
        // [ID, ALPN, resumed, peer address, peer port]
        assert(first_client.elements.size() == 5 && first_client.elements.at(1).bytes == "spike");
        assert(!as_bool(first_client.elements.at(2)) && !as_bool(first_server.elements.at(2)));
        assert(first_client.elements.at(3).bytes == "127.0.0.1" && as_int32(first_client.elements.at(4)) == port);
        assert(first_server.elements.at(3).bytes == "127.0.0.1" && as_int32(first_server.elements.at(4)) > 0);
        std::cout << "PASS both sides report the peer's address; a first handshake is not resumed\n";
        const auto client = as_int64(first_client.elements.at(0));
        const auto server = as_int64(first_server.elements.at(0));
        // A server connection holds no ticket.
        const auto server_ticket = f.now("session_ticket", {number(server)});
        assert(server_ticket.success && !as_bool(server_ticket.value.elements.at(0)));
        // One exchange, then the client holds the server's NewSessionTicket.
        const auto opened = f.now("open_stream", {number(client), scalar(1)});
        assert(opened.success);
        assert(f.take(f.start("stream_write", {number(client), number(as_int64(opened.value)), text("t"), scalar(0),
                                                number(10 * seconds)})).success);
        assert(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})).success);
        HostCompletion held = f.now("session_ticket", {number(client)});
        for (int tries = 0; held.success && !as_bool(held.value.elements.at(0)) && tries < 100; ++tries) {
            static_cast<void>(f.wakeups(10));
            held = f.now("session_ticket", {number(client)});
        }
        assert(held.success && as_bool(held.value.elements.at(0)));
        const auto ticket = held.value.elements.at(1).bytes;
        assert(!ticket.empty() && as_int64(held.value.elements.at(2)) > 0 &&
               as_int64(held.value.elements.at(2)) <= 604'800 && as_int64(held.value.elements.at(3)) > 0 &&
               held.value.elements.at(4).bytes == "spike");
        std::cout << "  (ticket: " << ticket.size() << " bytes, lifetime " << as_int64(held.value.elements.at(2))
                  << " s)\n";
        assert(f.now("close", {number(client), number(0), text(""), number(2 * seconds)}).success);
        // A second connection with the ticket resumes, on both sides.
        const auto [second_client, second_server] = established(connect_with(ticket, {"spike"}));
        assert(as_bool(second_client.elements.at(2)) && as_bool(second_server.elements.at(2)));
        std::cout << "PASS a connection with the session ticket resumes on both sides\n";
        assert(f.now("close", {number(as_int64(second_client.elements.at(0))), number(0), text(""),
                               number(2 * seconds)}).success);
        // Bytes that are not a session and a truncated session are refused
        // before any socket.
        expect_code(f.take(connect_with("not a session", {"spike"})), host_error::invalid_input, "garbage ticket");
        expect_code(f.take(connect_with(ticket.substr(0, ticket.size() / 2), {"spike"})), host_error::invalid_input,
                    "truncated ticket");
        std::cout << "PASS tickets that are not a session or are cut short are refused\n";
        // A ticket is offered only to a connect with the same name, CA bundle,
        // client certificate and ALPN list as the handshake that issued it;
        // any other connect runs a full handshake, which verifies the server
        // under its own configuration.
        const auto unresumed = [&](std::uint64_t connecting, const char* what) {
            const auto [other_client, other_server] = established(connecting);
            if (as_bool(other_client.elements.at(2)) || as_bool(other_server.elements.at(2))) {
                std::cerr << "FAIL resumed: " << what << "\n";
                std::exit(1);
            }
            assert(f.now("close", {number(as_int64(other_client.elements.at(0))), number(0), text(""),
                                   number(2 * seconds)}).success);
        };
        unresumed(connect_with(ticket, {"spike", "other"}), "another ALPN list");
        const auto both = (dir / "both.pem").string();
        {
            std::ofstream out(both, std::ios::binary);
            out << std::ifstream(cert, std::ios::binary).rdbuf() << std::ifstream(client_cert, std::ios::binary).rdbuf();
        }
        unresumed(f.start("connect", {text("127.0.0.1"), int32_value(port), number(10 * seconds), text("localhost"),
                                      texts({"spike"}), text(both), number(30 * seconds),
                                      int32_value(1200), text(""), text(""), text(ticket)}),
                  "another CA bundle");
        {
            // The same ticket under a name the server's certificate does not
            // carry (a relabelled ticket): the full handshake refuses it.
            const auto accepting = f.start("accept", {number(endpoint), number(2 * seconds)});
            expect_code(f.take(f.start("connect", {text("127.0.0.1"), int32_value(port), number(10 * seconds),
                                                   text("wrong.test"), texts({"spike"}), text(cert),
                                                   number(30 * seconds), int32_value(1200), text(""), text(""),
                                                   text(ticket)})),
                        host_error::permission_denied, "ticket offered under another server name");
            static_cast<void>(f.take(accepting));
        }
        // The honest connect still resumes.
        {
            const auto [again_client, again_server] = established(connect_with(ticket, {"spike"}));
            assert(as_bool(again_client.elements.at(2)) && as_bool(again_server.elements.at(2)));
            assert(f.now("close", {number(as_int64(again_client.elements.at(0))), number(0), text(""),
                                   number(2 * seconds)}).success);
        }
        std::cout << "PASS a ticket resumes only under its own name, CA bundle and ALPN list\n";
        assert(f.now("close", {number(endpoint), number(0), text(""), number(2 * seconds)}).success);

        // A server that cannot use the ticket (a new endpoint, so new ticket
        // keys) makes a full handshake instead; one whose certificate the
        // client does not trust is still refused with 2, ticket or not.
        const auto relisten = [&](const std::string& certificate, const std::string& private_key) {
            const auto again = f.now("listen", {text("127.0.0.1"), int32_value(0), text(certificate),
                                                text(private_key), texts({"spike"}), number(30 * seconds),
                                                int32_value(1200), text("")});
            assert(again.success);
            return std::pair{as_int64(again.value.elements.at(0)), as_int32(again.value.elements.at(1))};
        };
        const auto connect_to = [&](std::int32_t to, std::string with) {
            return f.start("connect", {text("127.0.0.1"), int32_value(to), number(10 * seconds), text("localhost"),
                                       texts({"spike"}), text(cert), number(30 * seconds), int32_value(1200),
                                       text(""), text(""), text(std::move(with))});
        };
        {
            const auto [fresh, fresh_port] = relisten(cert, key);
            const auto accepting = f.start("accept", {number(fresh), number(10 * seconds)});
            const auto full = f.take(connect_to(fresh_port, ticket));
            const auto full_server = f.take(accepting);
            assert(full.success && full_server.success);
            assert(!as_bool(full.value.elements.at(2)) && !as_bool(full_server.value.elements.at(2)));
            assert(f.now("close", {number(as_int64(full.value.elements.at(0))), number(0), text(""),
                                   number(2 * seconds)}).success);
            assert(f.now("close", {number(fresh), number(0), text(""), number(2 * seconds)}).success);
        }
        {
            const auto [untrusted, untrusted_port] = relisten(client_cert, client_key);
            const auto refused = f.start("accept", {number(untrusted), number(seconds)});
            expect_code(f.take(connect_to(untrusted_port, ticket)), host_error::permission_denied,
                        "ticket offered to a server whose certificate is not trusted");
            static_cast<void>(f.take(refused));
            assert(f.now("close", {number(untrusted), number(0), text(""), number(2 * seconds)}).success);
        }
        std::cout << "PASS a server that cannot resume makes a full handshake, and an untrusted one is refused\n";

        // Program-supplied session bytes reach d2i_SSL_SESSION
        // (SessionTicket.create is public): a ticket with one byte flipped,
        // at every 32nd position, is refused or used, never more.
        {
            const auto [mutated, mutated_port] = relisten(cert, key);
            int refused = 0;
            int used = 0;
            for (std::size_t at = 0; at < ticket.size(); at += 32) {
                auto flipped = ticket;
                flipped[at] = static_cast<char>(flipped[at] ^ 0x5a);
                const auto accepting = f.start("accept", {number(mutated), number(2 * seconds)});
                const auto answer = f.take(connect_to(mutated_port, flipped));
                const auto server_answer = f.take(accepting);
                if (answer.success) {
                    ++used;
                    assert(f.now("close", {number(as_int64(answer.value.elements.at(0))), number(0), text(""),
                                           number(2 * seconds)}).success);
                } else {
                    ++refused;
                }
                if (server_answer.success) {
                    assert(f.now("close", {number(as_int64(server_answer.value.elements.at(0))), number(0),
                                           text(""), number(2 * seconds)}).success);
                }
            }
            std::cout << "  (flipped tickets: " << refused << " refused, " << used << " connected)\n";
            assert(refused + used > 0);
            assert(f.now("close", {number(mutated), number(0), text(""), number(2 * seconds)}).success);
        }
        std::cout << "PASS tickets with a flipped byte are refused or used, never more\n";
    }
    {
        // Stream release, and the open-stream limit, 4 on both sides.
        Fixture f;
        const auto listened = f.now("listen@3", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                                 texts({"spike"}), number(30 * seconds), int32_value(1200), text(""),
                                                 number(0), number(64), number(8), number(4), number(100'000)});
        assert(listened.success);
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
        const auto client = first_int(f.take(f.start("connect@2", {text("127.0.0.1"), int32_value(port),
                                                                   number(10 * seconds), text("localhost"),
                                                                   texts({"spike"}), text(cert), number(30 * seconds),
                                                                   int32_value(1200), text(""), text(""), text(""),
                                                                   number(4), number(100'000)})));
        const auto server = first_int(f.take(accepting));
        const auto held = [&](std::int64_t connection) { return quic_streams_for_testing(f.tables, connection); };
        const auto release = [&](std::int64_t connection, std::int64_t stream) {
            return f.now("stream_release", {number(connection), number(stream)});
        };
        // One stream: the client writes "x" with FIN and releases it once
        // acknowledged; the server reads it to the FIN and releases it.
        const auto one_stream = [&] {
            const auto opened = f.now("open_stream", {number(client), scalar(1)});
            assert(opened.success);
            const auto stream = as_int64(opened.value);
            const auto written = f.take(f.start("stream_write", {number(client), number(stream), text("x"),
                                                                 scalar(1), number(10 * seconds)}));
            assert(written.success);
            assert(release(client, stream).success);
            const auto arrived = f.take(f.start("accept_stream", {number(server), number(10 * seconds)}));
            assert(arrived.success && as_int64(arrived.value.elements.at(0)) == stream);
            const auto read = f.take(f.start("stream_read@2", {number(server), number(stream), int32_value(16),
                                                               number(10 * seconds), scalar(1)}));
            assert(read.success && read.value.elements.at(0).bytes == "x" && as_int32(read.value.elements.at(1)) == 4);
            assert(release(server, stream).success);
            return stream;
        };
        for (int i = 0; i < 200; ++i) static_cast<void>(one_stream());
        const auto before = resident_bytes();
        const auto started = std::chrono::steady_clock::now();
        constexpr int many = 5000;
        for (int i = 0; i < many; ++i) {
            static_cast<void>(one_stream());
            assert(held(client) == 0 && held(server) == 0);
        }
        const auto grew = resident_bytes() - before;
        std::cout << "  (" << many << " more streams in "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
                         .count()
                  << " ms: resident memory grew " << grew / 1024 << " KiB; streams held: client " << held(client)
                  << ", server " << held(server) << ")\n";
#if !defined(__SANITIZE_ADDRESS__)
#if defined(__has_feature)
#if !__has_feature(address_sanitizer)
#define NEURA_TEST_RSS_BOUND
#endif
#else
#define NEURA_TEST_RSS_BOUND
#endif
#endif
#ifdef NEURA_TEST_RSS_BOUND
        // Unreleased, the same 5,000 streams grew it by about 27 MiB. Released,
        // OpenSSL 4.1 still keeps about 0.3 KiB of each (a stream with a
        // receive side is collected only after an acknowledged STOP_SENDING),
        // which this bound allows; it separates release from no release.
        assert(grew < 4 * 1024 * 1024);
#endif
        std::cout << "PASS " << many << " sequential streams released by both sides leave none held, memory within 4 MiB\n";

        // Use after release: NotFound (Closed in the library), also for a
        // second release and for an operation pending at the release; a
        // number the connection never held stays InvalidInput.
        const auto released = one_stream();
        expect_code(release(server, released), host_error::not_found, "a second release");
        expect_code(f.take(f.start("stream_read", {number(server), number(released), int32_value(16),
                                                   number(seconds)})),
                    host_error::not_found, "a read of a released stream");
        expect_code(f.take(f.start("stream_write", {number(client), number(released), text("z"), scalar(0),
                                                    number(seconds)})),
                    host_error::not_found, "a write to a released stream");
        expect_code(f.take(f.start("stream_read", {number(server), number(released + 400), int32_value(16),
                                                   number(seconds)})),
                    host_error::invalid_input, "a read of a stream never held");
        const auto opened = f.now("open_stream", {number(client), scalar(1)});
        assert(opened.success);
        const auto pending_stream = as_int64(opened.value);
        assert(f.take(f.start("stream_write", {number(client), number(pending_stream), text("p"), scalar(0),
                                               number(10 * seconds)})).success);
        assert(as_int64(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})).value.elements.at(0))
               == pending_stream);
        assert(f.take(f.start("stream_read", {number(server), number(pending_stream), int32_value(16),
                                              number(10 * seconds)})).success);
        const auto orphan = f.start("stream_read", {number(server), number(pending_stream), int32_value(16),
                                                    number(10 * seconds)});
        for (auto& answer : f.pending.poll()) f.done.emplace(answer.sequence, answer.completion);
        assert(!f.done.contains(orphan));
        assert(release(server, pending_stream).success);
        expect_code(f.take(orphan), host_error::not_found, "a read pending when its stream was released");
        assert(release(client, pending_stream).success);
        std::cout << "PASS a released stream answers NotFound, also to a read pending at its release\n";

        // The open-stream limit, 4 on both sides.
        std::vector<std::int64_t> mine;
        for (int i = 0; i < 4; ++i) {
            const auto next = f.now("open_stream", {number(client), scalar(1)});
            assert(next.success);
            mine.push_back(as_int64(next.value));
            assert(f.take(f.start("stream_write", {number(client), number(mine.back()), text("q"), scalar(0),
                                                   number(10 * seconds)})).success);
        }
        expect_code(f.now("open_stream", {number(client), scalar(1)}), host_error::stream_limit,
                    "open_stream at the open-stream limit");
        // A fifth stream, sent after the client released one of its own.
        assert(release(client, mine.front()).success);
        const auto fifth_open = f.now("open_stream", {number(client), scalar(1)});
        assert(fifth_open.success);
        const auto fifth = as_int64(fifth_open.value);
        assert(f.take(f.start("stream_write", {number(client), number(fifth), text("5"), scalar(0),
                                               number(10 * seconds)})).success);
        std::vector<std::int64_t> theirs;
        for (int i = 0; i < 4; ++i) {
            const auto next = f.take(f.start("accept_stream", {number(server), number(10 * seconds)}));
            assert(next.success);
            theirs.push_back(as_int64(next.value.elements.at(0)));
        }
        assert(held(server) == 4);
        // A blocking accept_stream (no tasks) cannot wait for a release.
        const auto blocked_from = std::chrono::steady_clock::now();
        expect_code(f.now("accept_stream", {number(server), number(0)}), host_error::stream_limit,
                    "a blocking accept_stream at the open-stream limit");
        assert(std::chrono::steady_clock::now() - blocked_from < std::chrono::seconds(1));
        const auto waiting = f.start("accept_stream", {number(server), number(10 * seconds)});
        const auto quiet = f.wakeups(300);
        std::cout << "  (accept_stream at the limit with a stream queued: " << quiet << " wakeups in 300 ms)\n";
        assert(quiet < 40 && !f.done.contains(waiting) && held(server) == 4);
        assert(release(server, theirs.front()).success);
        const auto taken = f.take(waiting);
        assert(taken.success && as_int64(taken.value.elements.at(0)) == fifth && held(server) == 4);
        std::cout << "PASS at the open-stream limit open_stream answers StreamLimit and accept_stream waits for a "
                     "release\n";
        assert(f.now("close", {number(client), number(0), text(""), number(seconds)}).success);
        assert(f.now("close", {number(endpoint), number(0), text(""), number(seconds)}).success);
    }
    {
        // The stream lifetime limit: 6 on the server's side of the first
        // connection, 2 on the client's side of the second.
        Fixture f;
        const auto listen_args = [&](std::int64_t total, std::int64_t per_source, std::int64_t open,
                                     std::int64_t lifetime) {
            return std::vector<HostValue>{text("127.0.0.1"), int32_value(0), text(cert), text(key), texts({"spike"}),
                                          number(30 * seconds), int32_value(1200), text(""), number(0),
                                          number(total), number(per_source), number(open), number(lifetime)};
        };
        const auto listened = f.now("listen@3", listen_args(64, 8, 1024, 6));
        assert(listened.success);
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto connect_args = [&](std::int64_t open, std::int64_t lifetime) {
            return std::vector<HostValue>{text("127.0.0.1"), int32_value(port), number(10 * seconds),
                                          text("localhost"), texts({"spike"}), text(cert), number(30 * seconds),
                                          int32_value(1200), text(""), text(""), text(""), number(open),
                                          number(lifetime)};
        };
        // Limits out of their bounds are refused before any socket.
        for (const auto& [open, lifetime] : std::vector<std::pair<std::int64_t, std::int64_t>>{
                 {0, 10}, {65'537, 10}, {4, 0}, {4, (std::int64_t{1} << 60) + 1}}) {
            expect_code(f.now("connect@2", connect_args(open, lifetime)), host_error::invalid_input,
                        "connect with a stream limit out of bounds");
        }
        for (const auto& [total, per_source] : std::vector<std::pair<std::int64_t, std::int64_t>>{
                 {0, 1}, {1'025, 8}, {64, 0}, {8, 9}}) {
            expect_code(f.now("listen@3", listen_args(total, per_source, 1024, 6)), host_error::invalid_input,
                        "listen with a handshake limit out of bounds");
        }
        expect_code(f.now("listen@3", listen_args(64, 8, 1024, 0)), host_error::invalid_input,
                    "listen with a stream lifetime limit out of bounds");
        std::cout << "PASS stream and handshake limits out of their bounds are refused\n";

        const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
        const auto client = first_int(f.take(f.start("connect", {text("127.0.0.1"), int32_value(port),
                                                                 number(10 * seconds), text("localhost"),
                                                                 texts({"spike"}), text(cert), number(30 * seconds),
                                                                 int32_value(1200), text(""), text(""), text("")})));
        const auto server = first_int(f.take(accepting));
        const auto open_and_write = [&](std::int64_t connection) {
            const auto opened = f.now("open_stream", {number(connection), scalar(1)});
            if (!opened.success) return std::pair{opened, std::int64_t{-1}};
            const auto stream = as_int64(opened.value);
            assert(f.take(f.start("stream_write", {number(connection), number(stream), text("a"), scalar(0),
                                                   number(10 * seconds)})).success);
            return std::pair{opened, stream};
        };
        // The server takes 6 of the client's streams, releasing each, so its
        // open-stream limit is never near.
        for (int i = 0; i < 6; ++i) {
            const auto [opened, stream] = open_and_write(client);
            assert(opened.success);
            const auto taken = f.take(f.start("accept_stream", {number(server), number(10 * seconds)}));
            assert(taken.success && as_int64(taken.value.elements.at(0)) == stream);
            assert(f.now("stream_release", {number(server), number(stream)}).success);
        }
        // A seventh arrives; the server's accept refuses it at once, started
        // or blocking, and its own open is refused too.
        const auto [seventh_open, seventh] = open_and_write(client);
        assert(seventh_open.success);
        const auto refused_from = std::chrono::steady_clock::now();
        expect_code(f.take(f.start("accept_stream", {number(server), number(10 * seconds)})),
                    host_error::stream_lifetime, "an accept_stream past the stream lifetime limit");
        expect_code(f.now("accept_stream", {number(server), number(0)}), host_error::stream_lifetime,
                    "a blocking accept_stream past the stream lifetime limit");
        assert(std::chrono::steady_clock::now() - refused_from < std::chrono::seconds(1));
        expect_code(f.now("open_stream", {number(server), scalar(1)}), host_error::stream_lifetime,
                    "open_stream past the stream lifetime limit, counting accepted streams");
        assert(quic_streams_for_testing(f.tables, server) == 0);
        std::cout << "PASS past the server's stream lifetime limit its accept_stream and open_stream answer "
                     "StreamLifetime\n";

        // What the client observes: its seventh stream is never answered
        // (no data, no reset), and since the server takes no more of its
        // streams it grants no more stream credit, so the client's opens
        // stop at the peer's stream limit, Busy.
        const auto unanswered = f.start("stream_read", {number(client), number(seventh), int32_value(16),
                                                        number(10 * seconds)});
        static_cast<void>(f.wakeups(300));
        assert(!f.done.contains(unanswered));
        f.pending.cancel(unanswered);
        expect_code(f.take(unanswered), host_error::cancelled, "the read of an unanswered stream");
        int more = 0;
        for (;;) {
            const auto [opened, stream] = open_and_write(client);
            if (!opened.success) {
                expect_code(opened, host_error::busy, "the client's open once the server withholds credit");
                break;
            }
            ++more;
            assert(more < 1'000 && "the server kept granting stream credit");
        }
        // Still refused after the server's acknowledgments had time to grant
        // credit, had it granted any.
        for (int i = 0; i < 10; ++i) {
            f.background->run();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        expect_code(f.now("open_stream", {number(client), scalar(1)}), host_error::busy,
                    "the client's open after a pause");
        std::cout << "  (the client opened " << more << " more streams past the seventh before its opens were "
                  << "refused)\n";
        std::cout << "PASS the peer of a connection past its stream lifetime limit gets no reply on its new streams "
                     "and no more stream credit\n";
        assert(f.now("close", {number(client), number(0), text(""), number(seconds)}).success);

        // A client with lifetime limit 2: an accept_stream pending when its
        // own opens spend the limit completes at once.
        const auto second_accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
        const auto limited = first_int(f.take(f.start("connect@2", connect_args(1024, 2))));
        static_cast<void>(f.take(second_accepting));
        const auto parked = f.start("accept_stream", {number(limited), number(10 * seconds)});
        for (auto& answer : f.pending.poll()) f.done.emplace(answer.sequence, answer.completion);
        assert(!f.done.contains(parked));
        for (int i = 0; i < 2; ++i) {
            const auto opened = f.now("open_stream", {number(limited), scalar(i == 0 ? 1 : 0)});
            assert(opened.success);
            assert(f.now("stream_release", {number(limited), number(as_int64(opened.value))}).success);
        }
        expect_code(f.now("open_stream", {number(limited), scalar(1)}), host_error::stream_lifetime,
                    "a client's open_stream past its stream lifetime limit");
        expect_code(f.take(parked), host_error::stream_lifetime,
                    "an accept_stream pending when the connection's opens spent its lifetime");
        std::cout << "PASS a client's own opens spend its stream lifetime limit, and a pending accept_stream then "
                     "answers StreamLifetime\n";
        assert(f.now("close", {number(limited), number(0), text(""), number(seconds)}).success);
        assert(f.now("close", {number(endpoint), number(0), text(""), number(seconds)}).success);
    }
    {
        // Held handshakes (listen version 2, handshake timeout 2 s, idle
        // timeout 0 on both sides). Silent clients are OpenSSL clients driven
        // twice: their Initial, then their Initial after the server's Retry,
        // which makes the server hold their handshake; then never again.
        //
        // The flood is driven by state, not by time: after each round the
        // driver runs until every client of the batch has the server's answer
        // waiting (the Retry, then the server's Initial or its refusal), so a
        // coarse sleep (about 15.6 ms on Windows) changes how long the flood
        // takes, not what the server holds. NEURA_QUIC_TEST_PAUSE_MS sets the
        // pause between driver runs (0: yield), to imitate such a machine.
        Fixture f;
        const auto handshake = 2 * seconds;
        const auto listened = f.now("listen@2", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                                 texts({"spike"}), number(0), int32_value(1200), text(""),
                                                 number(handshake)});
        require(listened.success, "listen@2 for the flood");
        const auto endpoint = as_int64(listened.value.elements.at(0));
        const auto port = as_int32(listened.value.elements.at(1));
        const auto held = [&] { return static_cast<std::int64_t>(quic_handshakes_for_testing(f.tables, endpoint)); };
        const int pause_ms = [] {
            const char* text = std::getenv("NEURA_QUIC_TEST_PAUSE_MS");
            return text ? std::atoi(text) : 0;
        }();
        if (pause_ms > 0) std::cout << "  (a pause of " << pause_ms << " ms between driver runs)\n";
        const auto pause = [&] {
            if (pause_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
            } else {
                std::this_thread::yield();
            }
        };
        const auto pump = [&](int milliseconds) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
            while (std::chrono::steady_clock::now() < end) {
                f.background->run();
                pause();
            }
        };
        // Drives `clients` (SSL_connect, twice in all) in batches of sixteen
        // (a burst of all their Initials would overflow the server socket's
        // receive buffer, which holds about 46 on Linux), running the driver
        // after each round until each client of the batch has an answer
        // waiting. A client still without one after 300 ms is driven again,
        // so OpenSSL retransmits a datagram a small buffer dropped; after 3 s
        // the run fails with the counts. Then runs the driver until `count`
        // (the held handshakes) is the same for three runs in a row.
        const auto drive = [&](std::vector<std::unique_ptr<SilentClient>>& clients, const std::string& what,
                               const std::function<std::int64_t()>& count) {
            for (std::size_t first = 0; first < clients.size(); first += 16) {
                const auto last = std::min(first + 16, clients.size());
                for (int round = 0; round < 2; ++round) {
                    for (std::size_t at = first; at < last; ++at) {
                        ERR_clear_error();
                        static_cast<void>(SSL_connect(clients[at]->ssl));
                    }
                    const auto began = std::chrono::steady_clock::now();
                    auto nudged = began;
                    for (;;) {
                        f.background->run();
                        std::size_t waiting = 0;
                        for (std::size_t at = first; at < last; ++at) waiting += readable(clients[at]->socket) ? 0 : 1;
                        if (waiting == 0) break;
                        const auto now = std::chrono::steady_clock::now();
                        require(now - began < std::chrono::seconds(3),
                                what + ": " + std::to_string(waiting) + " of clients " + std::to_string(first) + " to " +
                                    std::to_string(last - 1) + " have no answer to round " + std::to_string(round + 1) +
                                    " after 3 s");
                        if (now - nudged >= std::chrono::milliseconds(300)) {
                            nudged = now;
                            for (std::size_t at = first; at < last; ++at) {
                                if (readable(clients[at]->socket)) continue;
                                ERR_clear_error();
                                static_cast<void>(SSL_connect(clients[at]->ssl));
                            }
                        }
                        pause();
                    }
                }
            }
            auto before = count();
            for (int same = 0; same < 3;) {
                f.background->run();
                const auto now = count();
                same = now == before ? same + 1 : 0;
                before = now;
            }
        };
        // Starts `count` silent clients, each from local[i % local.size()],
        // and drives them; empty when an address cannot be bound.
        const auto flood = [&](std::vector<std::string> local, int count) {
            const auto started = std::chrono::steady_clock::now();
            std::vector<std::unique_ptr<SilentClient>> clients;
            for (int i = 0; i < count; ++i) {
                auto client = silent_client(local[static_cast<std::size_t>(i) % local.size()].c_str(), port);
                if (!client) return std::vector<std::unique_ptr<SilentClient>>{};
                clients.push_back(std::move(client));
            }
            drive(clients, std::to_string(count) + " silent clients from " + local.front(), held);
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            std::cout << "  (" << count << " silent clients from " << local.front() << " driven in " << took << " ms)\n";
            // The first handshakes held must not have expired yet.
            require(took < handshake / 1'000'000, "the flood of " + std::to_string(count) + " took " +
                                                      std::to_string(took) + " ms, more than the handshake timeout");
            return clients;
        };
        // An honest client: connects (idle timeout 0, each attempt within
        // `limit`) while an accept is pending, again after each failure,
        // until the accept completes; answers the milliseconds that took.
        const auto honest = [&](std::int64_t limit) {
            const auto started = std::chrono::steady_clock::now();
            const auto accepting = f.start("accept", {number(endpoint), number(10 * seconds)});
            std::int64_t client = -1;
            int attempts = 0;
            while (!f.done.contains(accepting)) {
                ++attempts;
                const auto connecting = f.start("connect", {text("127.0.0.1"), int32_value(port), number(limit),
                                                            text("localhost"), texts({"spike"}), text(cert), number(0),
                                                            int32_value(1200), text(""), text(""), text("")});
                const auto answer = f.take(connecting);
                if (answer.success) {
                    client = first_int(answer);
                    break;
                }
                for (auto& done : f.pending.poll()) f.done.emplace(done.sequence, done.completion);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            const auto accepted = f.take(accepting);
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            if (!accepted.success) {
                std::cerr << "the honest client was not accepted: error " << accepted.value.bits << " after " << waited
                          << " ms and " << attempts << " connects\n";
                std::exit(1);
            }
            require(f.now("close", {number(first_int(accepted)), number(0), text(""), number(seconds / 10)}).success,
                    "closing the accepted honest connection");
            if (client >= 0) {
                require(f.now("close", {number(client), number(0), text(""), number(seconds / 10)}).success,
                        "closing the honest client");
            }
            std::cout << "  (honest client accepted after " << waited << " ms, " << attempts << " connect(s))\n";
            return waited;
        };
        // The bound every honest client meets: the handshake timeout plus a
        // margin for a loaded machine.
        const std::int64_t within_ms = handshake / 1'000'000 + 4'000;
        const auto expired = [&] {
            // Without an accept call: the background work wakes at the
            // deadline and frees every held handshake, without spinning.
            const auto quiet = f.wakeups(static_cast<int>(handshake / 1'000'000) + 500);
            std::cout << "  (" << quiet << " driver wakeups until the deadline passed)\n";
            require_equal(0, held(), "handshakes held after the deadline");
            require(quiet < 60, "driver wakeups until the deadline: expected fewer than 60, got " + std::to_string(quiet));
        };
        // From another loopback address where it can be bound: one source
        // holds 8 handshakes at most, and the rest of its flood is refused.
        for (const int count : {66, 200}) {
            auto clients = flood({"127.0.0.2"}, count);
            if (clients.empty()) {
                std::cout << "  (127.0.0.2 cannot be bound here: the flood of " << count << " from another address "
                          << "is skipped)\n";
                break;
            }
            std::cout << "  (" << count << " silent clients from 127.0.0.2: " << held() << " handshakes held)\n";
            require_equal(8, held(), std::to_string(count) + " silent clients from 127.0.0.2: handshakes held");
            const auto waited = honest(10 * seconds);
            require(waited < within_ms, "honest client after the flood from 127.0.0.2: expected under " +
                                            std::to_string(within_ms) + " ms, took " + std::to_string(waited));
            expired();
            std::cout << "PASS " << count << " silent clients from one other address hold 8 handshakes, and an "
                         "honest client is accepted\n";
        }
        // From the honest client's own address: the deadline frees the source.
        {
            auto clients = flood({"127.0.0.1"}, 66);
            std::cout << "  (66 silent clients from 127.0.0.1: " << held() << " handshakes held)\n";
            require_equal(8, held(), "66 silent clients from 127.0.0.1: handshakes held");
            const auto waited = honest(seconds / 2);
            require(waited < within_ms, "honest client after the flood from 127.0.0.1: expected under " +
                                            std::to_string(within_ms) + " ms, took " + std::to_string(waited));
            expired();
            std::cout << "PASS 66 silent clients from the honest client's address are freed at the handshake "
                         "timeout, and the honest client is then accepted\n";
        }
        // From 66 addresses, where they can be bound: 64 held in all.
        {
            std::vector<std::string> sources;
            for (int last = 10; last < 76; ++last) sources.push_back("127.0.0." + std::to_string(last));
            auto clients = flood(sources, 66);
            if (clients.empty()) {
                std::cout << "  (127.0.0.10 to .75 cannot be bound here: the total limit is not checked)\n";
            } else {
                std::cout << "  (66 silent clients from 66 addresses: " << held() << " handshakes held)\n";
                require_equal(64, held(), "66 silent clients from 66 addresses: handshakes held");
                const auto waited = honest(10 * seconds);
                require(waited < within_ms, "honest client after the flood from 66 addresses: expected under " +
                                                std::to_string(within_ms) + " ms, took " + std::to_string(waited));
                expired();
                std::cout << "PASS 66 silent clients from 66 addresses hold 64 handshakes, and an honest client "
                             "is accepted once they expire\n";
            }
        }
        require(f.now("close", {number(endpoint), number(0), text(""), number(seconds)}).success, "closing the endpoint");

        // Lowered handshake limits (listen version 3): 4 in total, 2 per
        // source.
        const auto lowered = f.now("listen@3", {text("127.0.0.1"), int32_value(0), text(cert), text(key),
                                                texts({"spike"}), number(0), int32_value(1200), text(""),
                                                number(handshake), number(4), number(2), number(1024),
                                                number(100'000)});
        require(lowered.success, "listen@3 with lowered handshake limits");
        const auto small = as_int64(lowered.value.elements.at(0));
        const auto small_port = as_int32(lowered.value.elements.at(1));
        const auto small_held = [&] { return static_cast<std::int64_t>(quic_handshakes_for_testing(f.tables, small)); };
        const auto small_flood = [&](std::vector<std::string> local, int count) {
            std::vector<std::unique_ptr<SilentClient>> clients;
            for (int i = 0; i < count; ++i) {
                auto client = silent_client(local[static_cast<std::size_t>(i) % local.size()].c_str(), small_port);
                if (!client) return std::vector<std::unique_ptr<SilentClient>>{};
                clients.push_back(std::move(client));
            }
            drive(clients, std::to_string(count) + " silent clients to the lowered endpoint", small_held);
            return clients;
        };
        {
            auto clients = small_flood({"127.0.0.1"}, 10);
            std::cout << "  (10 silent clients from 127.0.0.1, limits 4 and 2: " << small_held() << " held)\n";
            require_equal(2, small_held(), "10 silent clients from 127.0.0.1, limits 4 and 2: handshakes held");
        }
        pump(static_cast<int>(handshake / 1'000'000) + 300);
        require_equal(0, small_held(), "handshakes held by the lowered endpoint after the deadline");
        {
            std::vector<std::string> sources;
            for (int last = 10; last < 20; ++last) sources.push_back("127.0.0." + std::to_string(last));
            auto clients = small_flood(sources, 10);
            if (clients.empty()) {
                std::cout << "  (127.0.0.10 to .19 cannot be bound here: the lowered total is not checked)\n";
            } else {
                std::cout << "  (10 silent clients from 10 addresses, limits 4 and 2: " << small_held() << " held)\n";
                require_equal(4, small_held(), "10 silent clients from 10 addresses, limits 4 and 2: handshakes held");
            }
        }
        std::cout << "PASS lowered handshake limits, 4 in total and 2 per source, hold 2 from one source and 4 in "
                     "all\n";
        require(f.now("close", {number(small), number(0), text(""), number(seconds)}).success,
                "closing the lowered endpoint");
    }
    fs::remove_all(dir);
    return 0;
}
