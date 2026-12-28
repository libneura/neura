// The origin list of an http_client grant (docs/runtime/NVM.md, "HTTP client
// origins"). The resolver, socket and connect of this executable are wrapped: names
// resolve to fixed answers, and the one simulated public address connects to
// this process's loopback listener. No test reaches the public network.
#include "nvm/client_socket.hpp"
#include "nvm/http_fetch_provider.hpp"

#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstring>
#include <thread>

using namespace neura::nvm;
using namespace neura::nvm::provider;

namespace {
std::atomic<int> changing_answers{0};
std::atomic<int> connects{0};
// The last IPv6 address attempted. The attempt is refused here.
sockaddr_in6 attempted_v6{};
// The last IPv4 address and port attempted.
sockaddr_in attempted_v4{};
constexpr std::uint32_t public_address = 0x5db8d822; // 93.184.216.34
}

extern "C" int __real_getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**);
extern "C" int __wrap_getaddrinfo(const char* host, const char* port, const addrinfo* hints, addrinfo** output) {
    if (hints && (hints->ai_flags & AI_NUMERICHOST) != 0) return __real_getaddrinfo(host, port, hints, output);
    const std::string_view name(host);
    const char* numeric = nullptr;
    const char* second = nullptr; // Another answer after the first.
    if (name == "public-private.test") numeric = "::ffff:93.184.216.34", second = "10.8.0.1";
    if (name == "private-public.test") numeric = "10.8.0.1", second = "93.184.216.34";
    if (name == "public.test") numeric = "93.184.216.34";
    if (name == "local.test") numeric = "127.0.0.1";
    if (name == "mapped.test") numeric = "::ffff:127.0.0.1";
    if (name == "mapped-public.test") numeric = "::ffff:93.184.216.34";
    if (name == "mapped-private.test") numeric = "::ffff:10.8.0.1";
    if (name == "compatible.test") numeric = "::127.0.0.1";
    if (name == "zoned.test") numeric = "fe80::1%lo";
    if (name == "metadata.test") numeric = "169.254.169.254";
    if (name == "cgnat.test") numeric = "100.64.0.1";
    if (name == "unique-local.test") numeric = "fc00::1";
    if (name == "link-local.test") numeric = "fe80::1";
    if (name == "unspecified.test") numeric = "::";
    if (name == "private.test") numeric = "10.8.0.1";
    // Numeric hosts written as absolute names: a resolver that does not read
    // them as addresses may answer anything, here a public address.
    if (name == "127.0.0.2.") numeric = "93.184.216.34";
    if (name == "127.0.0.1.") numeric = "127.0.0.1";
    // The first answer is public, every later one private.
    if (name == "changing.test") numeric = changing_answers++ == 0 ? "93.184.216.34" : "10.8.0.1";
    assert(numeric);
    addrinfo numeric_hints{};
    if (hints) numeric_hints = *hints;
    numeric_hints.ai_flags |= AI_NUMERICHOST;
    const auto result = __real_getaddrinfo(numeric, port, &numeric_hints, output);
    // freeaddrinfo() of glibc frees each entry of a list on its own.
    if (result == 0 && second) return __real_getaddrinfo(second, port, &numeric_hints, &(*output)->ai_next);
    return result;
}

// An IPv6 attempt ends in __wrap_connect, so any socket serves for it, also on a
// machine without IPv6.
extern "C" int __real_socket(int, int, int);
extern "C" int __wrap_socket(int family, int type, int protocol) {
    return __real_socket(family == AF_INET6 ? AF_INET : family, type, protocol);
}

extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t length) {
    if (address->sa_family == AF_INET6) {
        assert(length == sizeof(sockaddr_in6));
        attempted_v6 = *reinterpret_cast<const sockaddr_in6*>(address);
        ++connects;
        errno = ECONNREFUSED;
        return -1;
    }
    // Of IPv4, only the public address and loopback may ever be attempted.
    assert(address->sa_family == AF_INET && length == sizeof(sockaddr_in));
    auto local = *reinterpret_cast<const sockaddr_in*>(address);
    const auto ip = ntohl(local.sin_addr.s_addr);
    assert(ip == public_address || ip == INADDR_LOOPBACK);
    ++connects;
    attempted_v4 = local;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return __real_connect(fd, reinterpret_cast<const sockaddr*>(&local), length);
}

int main() {
    assert(valid_http_client_origin("https://api.example"));
    assert(valid_http_client_origin("http://[::1]:8080/"));
    assert(!valid_http_client_origin("https://api.example/path"));
    assert(!valid_http_client_origin("ws://api.example"));
    assert(!valid_http_client_origin("https://*.example"));
    assert(!valid_http_client_origin("api.example"));

    const auto listener = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in bind_address{};
    bind_address.sin_family = AF_INET;
    bind_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(::bind(listener, reinterpret_cast<sockaddr*>(&bind_address), sizeof bind_address) == 0);
    assert(::listen(listener, 4) == 0);
    socklen_t length = sizeof bind_address;
    assert(::getsockname(listener, reinterpret_cast<sockaddr*>(&bind_address), &length) == 0);
    const auto port = std::to_string(ntohs(bind_address.sin_port));
    const auto origin = [&](std::string_view host) { return "http://" + std::string(host) + ":" + port; };
    // One service of a run, which can serve many requests.
    struct Service {
        StandardServices::Tables tables;
        FunctionService::Handler call;

        explicit Service(std::optional<std::vector<std::string>> origins, unsigned version = 2) {
            Capabilities grant;
            grant.http_client = true;
            grant.http_client_origins = std::move(origins);
            add_http_fetch_services(
                [&](HostSignature signature, FunctionService::Handler invoke, FunctionService::Begin) {
                    if (signature.version == version) call = std::move(invoke);
                },
                tables, grant);
            assert(call);
        }
        HostCompletion fetch(const std::string& url) {
            return call(HostRequest{0, 0,
                                    {
                                        bytes_value("GET"),
                                        bytes_value(url),
                                        {},
                                        bytes_value(""),
                                        int64_value(2000000000),
                                        scalar(0),
                                    }});
        }
    };
    const auto fetch = [](const std::string& url, std::optional<std::vector<std::string>> origins,
                          unsigned version = 2) { return Service(std::move(origins), version).fetch(url); };
    // Serves one response per accepted connection, `count` connections.
    const auto serve_at = [](int listener, std::vector<std::string> responses) {
        return std::jthread([listener, responses = std::move(responses)] {
            for (const auto& response : responses) {
                pollfd readable{listener, POLLIN, 0};
                assert(::poll(&readable, 1, 2500) == 1);
                const auto stream = ::accept(listener, nullptr, nullptr);
                assert(stream >= 0);
                char block[1024];
                std::string head;
                while (head.find("\r\n\r\n") == std::string::npos && head.size() < 4096) {
                    readable = {stream, POLLIN, 0};
                    assert(::poll(&readable, 1, 2500) == 1);
                    const auto count = ::recv(stream, block, sizeof block, 0);
                    assert(count > 0);
                    head.append(block, count);
                }
                assert(::send(stream, response.data(), response.size(), MSG_NOSIGNAL) ==
                       static_cast<ssize_t>(response.size()));
                ::close(stream);
            }
        });
    };
    const auto serve = [&](std::vector<std::string> responses) { return serve_at(listener, std::move(responses)); };
    // As `serve`, for a response the client may stop reading part way.
    const auto serve_partly = [&](std::string response) {
        return std::jthread([listener, response = std::move(response)] {
            pollfd readable{listener, POLLIN, 0};
            assert(::poll(&readable, 1, 2500) == 1);
            const auto stream = ::accept(listener, nullptr, nullptr);
            assert(stream >= 0);
            char block[1024];
            std::string head;
            while (head.find("\r\n\r\n") == std::string::npos && head.size() < 4096) {
                readable = {stream, POLLIN, 0};
                assert(::poll(&readable, 1, 2500) == 1);
                const auto count = ::recv(stream, block, sizeof block, 0);
                assert(count > 0);
                head.append(block, count);
            }
            for (std::size_t sent = 0; sent < response.size();) {
                const auto count = ::send(stream, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
                if (count <= 0) break;
                sent += static_cast<std::size_t>(count);
            }
            ::close(stream);
        });
    };
    const std::string ok = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    const auto permit = [&](const std::string& host, std::optional<std::vector<std::string>> origins) {
        const auto previous_connects = connects.load();
        const auto server = serve({ok});
        const auto done = fetch(origin(host), std::move(origins));
        assert(done.success && done.value.elements.size() == 4);
        assert(done.value.elements[0].bits == 200 && done.value.elements[2].bytes == "ok");
        assert(done.value.elements[3].bytes.empty());
        assert(connects == previous_connects + 1);
    };
    // A denial is status 0 with the refused origin, and opens no connection.
    const auto deny = [&](const std::string& host, std::vector<std::string> allowed) {
        const auto previous_connects = connects.load();
        const auto done = fetch(origin(host), std::move(allowed));
        assert(done.success && done.value.elements[0].bits == 0);
        assert(done.value.elements[3].bytes == origin(host) && connects == previous_connects);
    };

    // A listed name with a public answer; names match without case.
    permit("public.test", std::vector{origin("PUBLIC.test")});
    // A listed name with a non-global answer needs the numeric origin too.
    deny("local.test", {origin("local.test")});
    permit("local.test", std::vector{origin("local.test"), origin("127.0.0.1")});
    // The numeric origin must have the same scheme and port.
    deny("local.test", {origin("local.test"), "https://127.0.0.1:" + port, "http://127.0.0.1:1"});
    // A numeric origin allows exactly its address.
    permit("127.0.0.1", std::vector{origin("127.0.0.1")});
    deny("127.0.0.1", {origin("127.0.0.2")});
    // A numeric host with the trailing dot of an absolute name is that
    // address: its listed numeric origin allows exactly that address, never
    // the global answers of a lookup of the dotted name.
    {
        const auto previous_connects = connects.load();
        const auto done = fetch(origin("127.0.0.2."), std::vector{origin("127.0.0.2")});
        assert(done.success && done.value.elements[0].bits == 0);
        assert(done.value.elements[3].bytes == origin("127.0.0.2") && connects == previous_connects);
    }
    permit("127.0.0.1.", std::vector{origin("127.0.0.1")});
    permit("127.0.0.1", std::vector{origin("127.0.0.1.")});
    // An origin that names no port has the one of its scheme.
    {
        const auto previous_connects = connects.load();
        const auto done = fetch("http://127.0.0.1", std::vector{origin("127.0.0.1")});
        assert(done.success && done.value.elements[0].bits == 0);
        assert(done.value.elements[3].bytes == "http://127.0.0.1:80" && connects == previous_connects);
    }
    // Every request of a service is checked against that service's list, and
    // two services of a process have a list each.
    {
        Service first(std::vector{origin("public.test"), origin("127.0.0.2")});
        Service second(std::vector{origin("127.0.0.1")});
        const auto allowed = [&](Service& service, const std::string& host) {
            const auto server = serve({ok});
            const auto done = service.fetch(origin(host));
            assert(done.success && done.value.elements[0].bits == 200);
        };
        const auto refused = [&](Service& service, const std::string& host) {
            const auto previous_connects = connects.load();
            const auto done = service.fetch(origin(host));
            assert(done.success && done.value.elements[0].bits == 0);
            assert(done.value.elements[3].bytes == origin(host) && connects == previous_connects);
        };
        for (int round = 0; round < 3; ++round) {
            allowed(first, "public.test");
            refused(second, "public.test");
            allowed(second, "127.0.0.1");
            refused(first, "127.0.0.1");
        }
    }
    // `localhost` is a name: its loopback addresses need numeric origins.
    deny("localhost", {origin("localhost")});
    // No list keeps the unscoped grant; an empty list allows nothing.
    permit("local.test", std::nullopt);
    deny("127.0.0.1", {});
    deny("public.test", {});
    // An unlisted origin is refused before any lookup.
    deny("public.test", {origin("other.test")});
    // IPv4-mapped loopback is loopback.
    deny("mapped.test", {origin("mapped.test")});
    // An IPv6 candidate that the rule allows is attempted as it was resolved,
    // its zone included.
    const auto attempts = [&](const std::string& host, std::vector<std::string> allowed, const char* address,
                              unsigned scope = 0) {
        const auto previous_connects = connects.load();
        attempted_v6 = {};
        const auto done = fetch(origin(host), std::move(allowed));
        assert(!done.success && done.value.bits == host_error::connection_refused);
        in6_addr expected{};
        assert(::inet_pton(AF_INET6, address, &expected) == 1);
        assert(connects == previous_connects + 1 && std::memcmp(&attempted_v6.sin6_addr, &expected, 16) == 0);
        assert(attempted_v6.sin6_scope_id == scope && attempted_v6.sin6_port == bind_address.sin_port);
    };
    // The IPv4 address and its mapped form are one address to the rule,
    // whichever of them is listed, asked for or answered.
    attempts("mapped.test", {origin("mapped.test"), origin("127.0.0.1")}, "::ffff:127.0.0.1");
    attempts("mapped.test", {origin("mapped.test"), origin("[::ffff:127.0.0.1]")}, "::ffff:127.0.0.1");
    attempts("mapped-public.test", {origin("mapped-public.test")}, "::ffff:93.184.216.34");
    permit("local.test", std::vector{origin("local.test"), origin("[::ffff:127.0.0.1]")});
    attempts("[::ffff:127.0.0.1]", {origin("[::ffff:127.0.0.1]")}, "::ffff:127.0.0.1");
    deny("mapped.test", {origin("mapped.test"), origin("127.0.0.2")});
    deny("mapped-private.test", {origin("mapped-private.test"), origin("127.0.0.1")});
    // An IPv4-compatible address is not the IPv4 address in its last bytes.
    deny("compatible.test", {origin("compatible.test"), origin("127.0.0.1")});
    // A zone index takes no part in the rule.
    deny("zoned.test", {origin("zoned.test")});
    deny("zoned.test", {origin("zoned.test"), origin("[fe80::2]"), origin("127.0.0.1")});
    attempts("zoned.test", {origin("zoned.test"), origin("[fe80::1]")}, "fe80::1", ::if_nametoindex("lo"));
    // Of several answers each is checked by itself: an allowed one before it does
    // not let a private one through, and a refused one does not stop the next.
    attempts("public-private.test", {origin("public-private.test")}, "::ffff:93.184.216.34");
    permit("private-public.test", std::vector{origin("private-public.test")});
    // Every non-global range named by the rule, metadata addresses included.
    for (const auto* host : {"metadata.test", "cgnat.test", "unique-local.test", "link-local.test",
                             "unspecified.test", "private.test"})
        deny(host, {origin(host)});
    // Version 1 has no origin field: the denial is error 14.
    const auto legacy = fetch(origin("local.test"), std::vector{origin("local.test")}, 1);
    assert(!legacy.success && legacy.value.bits == host_error::capability_denied);

    // A redirect to an unlisted origin is refused at that hop.
    {
        const auto previous_connects = connects.load();
        const auto server = serve({"HTTP/1.1 302 Found\r\nLocation: " + origin("unlisted.test") +
                                   "/private\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
        const auto done = fetch(origin("127.0.0.1"), std::vector{origin("127.0.0.1")});
        assert(done.success && done.value.elements[0].bits == 0);
        assert(done.value.elements[3].bytes == origin("unlisted.test"));
        assert(connects == previous_connects + 1);
    }
    // Within one request, a same-origin redirect resolves the name again;
    // the second, private answer is refused at the second connect.
    {
        const auto previous_connects = connects.load();
        const auto server = serve({"HTTP/1.1 302 Found\r\nLocation: /again\r\nContent-Length: 0\r\n"
                                   "Connection: close\r\n\r\n"});
        const auto done = fetch(origin("changing.test"), std::vector{origin("changing.test")});
        assert(changing_answers == 2);
        assert(done.success && done.value.elements[0].bits == 0);
        assert(done.value.elements[3].bytes == origin("changing.test"));
        assert(connects == previous_connects + 1);
    }
    // Kept addresses are those of one host, as it was written, and one port. A
    // moved one is of none.
    {
        client_socket::NumericHost kept("127.0.0.1", 80);
        assert(kept && kept.is_of("127.0.0.1", 80));
        assert(!kept.is_of("127.0.0.1", 81) && !kept.is_of("127.0.0.2", 80) && !kept.is_of("localhost", 80));
        const auto taken = std::move(kept);
        assert(taken.is_of("127.0.0.1", 80) && !kept && !kept.is_of("127.0.0.1", 80));
        assert(client_socket::NumericHost("localhost", 80).is_of("localhost", 80));
        assert(!client_socket::NumericHost("public.test", 80) && !client_socket::NumericHost("010.0.0.1", 80));
        assert(!client_socket::NumericHost().is_of("", 0));
    }
    // Each request of an exchange connects to the address and the port of its
    // own URL, with a list of origins and without one.
    {
        const auto second = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in second_address{};
        second_address.sin_family = AF_INET;
        second_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(second >= 0 && ::bind(second, reinterpret_cast<sockaddr*>(&second_address), sizeof second_address) == 0);
        assert(::listen(second, 4) == 0);
        socklen_t size = sizeof second_address;
        assert(::getsockname(second, reinterpret_cast<sockaddr*>(&second_address), &size) == 0);
        const auto second_port = second_address.sin_port;
        const auto at_second = [&](std::string_view host) {
            return "http://" + std::string(host) + ":" + std::to_string(ntohs(second_port));
        };
        const auto to = [](const std::string& url) {
            return "HTTP/1.1 302 Found\r\nLocation: " + url + "/next\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        };
        // From `host` at the first listener to `url`, which has the listener
        // `last` and is attempted at `address`.
        const auto follows = [&](const std::string& host, const std::string& url, int last, in_port_t last_port,
                                 std::uint32_t address, std::optional<std::vector<std::string>> origins) {
            const auto previous_connects = connects.load();
            const auto done = [&] {
                if (last == listener) {
                    const auto server = serve({to(url), ok});
                    return fetch(origin(host), std::move(origins));
                }
                const auto server = serve({to(url)});
                const auto next = serve_at(last, {ok});
                return fetch(origin(host), std::move(origins));
            }();
            assert(done.success && done.value.elements[0].bits == 200 && done.value.elements[2].bytes == "ok");
            assert(connects == previous_connects + 2);
            assert(ntohl(attempted_v4.sin_addr.s_addr) == address && attempted_v4.sin_port == last_port);
        };
        const auto stops = [&](const std::string& host, const std::string& url, std::vector<std::string> origins) {
            const auto previous_connects = connects.load();
            const auto server = serve({to(url)});
            const auto done = fetch(origin(host), std::move(origins));
            assert(done.success && done.value.elements[0].bits == 0 && done.value.elements[3].bytes == url);
            assert(connects == previous_connects + 1);
        };
        const auto first_port = bind_address.sin_port;
        const std::string public_host = "93.184.216.34";
        // The same address and another port.
        follows("127.0.0.1", at_second("127.0.0.1"), second, second_port, INADDR_LOOPBACK, std::nullopt);
        follows("127.0.0.1", at_second("127.0.0.1"), second, second_port, INADDR_LOOPBACK,
                std::vector{origin("127.0.0.1"), at_second("127.0.0.1")});
        stops("127.0.0.1", at_second("127.0.0.1"), {origin("127.0.0.1")});
        // Another address and the same port.
        follows("127.0.0.1", origin(public_host), listener, first_port, public_address, std::nullopt);
        follows("127.0.0.1", origin(public_host), listener, first_port, public_address,
                std::vector{origin("127.0.0.1"), origin(public_host)});
        stops("127.0.0.1", origin(public_host), {origin("127.0.0.1")});
        // The same host again, and between an address and a name for it.
        follows("127.0.0.1", origin("127.0.0.1"), listener, first_port, INADDR_LOOPBACK, std::nullopt);
        follows(public_host, origin("localhost"), listener, first_port, INADDR_LOOPBACK, std::nullopt);
        follows("localhost", origin(public_host), listener, first_port, public_address, std::nullopt);
        // The absolute name of an address is that address.
        follows("localhost", origin("127.0.0.1."), listener, first_port, INADDR_LOOPBACK, std::nullopt);
        // An IPv4-mapped address must be listed as it is written.
        const auto mapped = origin("[::ffff:127.0.0.1]");
        stops(public_host, mapped, {origin(public_host)});
        stops(public_host, mapped, {origin(public_host), origin("127.0.0.1")});
        {
            const auto previous_connects = connects.load();
            attempted_v6 = {};
            const auto server = serve({to(mapped)});
            const auto done = fetch(origin(public_host), std::vector{origin(public_host), mapped});
            assert(!done.success && done.value.bits == host_error::connection_refused);
            assert(connects == previous_connects + 2 && IN6_IS_ADDR_V4MAPPED(&attempted_v6.sin6_addr));
            assert(attempted_v6.sin6_port == first_port);
        }
        // From an exchange without a thread to one that needs it.
        follows("127.0.0.1", origin("public.test"), listener, first_port, public_address, std::nullopt);
        // An https address gets a TLS handshake or nothing, also after a
        // redirect: never the request itself.
        for (const bool redirect : {false, true}) {
            const auto secure = "https://127.0.0.1:" + std::to_string(ntohs(second_port));
            std::string first_bytes;
            HostCompletion done;
            {
                const auto next = std::jthread([second, &first_bytes](std::stop_token stop) {
                    pollfd readable{second, POLLIN, 0};
                    while (::poll(&readable, 1, 10) == 0)
                        if (stop.stop_requested()) return;
                    const auto stream = ::accept(second, nullptr, nullptr);
                    assert(stream >= 0);
                    readable = {stream, POLLIN, 0};
                    char block[16];
                    if (::poll(&readable, 1, 2500) == 1) {
                        const auto count = ::recv(stream, block, sizeof block, 0);
                        if (count > 0) first_bytes.assign(block, static_cast<std::size_t>(count));
                    }
                    ::close(stream);
                });
                if (redirect) {
                    const auto server = serve({to(secure)});
                    done = fetch(origin("127.0.0.1"), std::nullopt);
                } else {
                    done = fetch(secure, std::nullopt);
                }
            }
            assert(!done.success && (first_bytes.empty() || first_bytes[0] == 0x16));
        }
        ::close(second);
        // Both addresses of `localhost` are attempted: nobody listens now.
        auto previous_connects = connects.load();
        attempted_v6 = {};
        auto done = fetch(at_second("localhost"), std::nullopt);
        assert(!done.success && done.value.bits == host_error::connection_refused);
        assert(connects == previous_connects + 2 && attempted_v4.sin_port == second_port);
        assert(IN6_IS_ADDR_LOOPBACK(&attempted_v6.sin6_addr) && attempted_v6.sin6_port == second_port);
        // A padded address is none, and is not looked up as a name either.
        previous_connects = connects.load();
        done = fetch(origin("0127.0.0.1"), std::nullopt);
        assert(!done.success && done.value.bits == host_error::not_found && connects == previous_connects);
    }
    // The bytes of a request, and the limit of its head, without a thread and
    // with one.
    {
        const auto own = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(own >= 0 && ::bind(own, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
        assert(::listen(own, 4) == 0);
        socklen_t size = sizeof address;
        assert(::getsockname(own, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        const auto at = ":" + std::to_string(ntohs(address.sin_port));
        using Fields = std::vector<std::pair<std::string, std::string>>;
        struct Sent {
            HostCompletion done;
            std::string bytes;
        };
        // What arrives of one request, up to the length expected of it.
        const auto send = [&](const std::string& method, const std::string& url, const Fields& fields,
                              const std::string& body, std::size_t expected) {
            Service service(std::nullopt);
            HostValue headers;
            for (const auto& [name, value] : fields) {
                headers.elements.push_back(bytes_value(name));
                headers.elements.push_back(bytes_value(value));
            }
            Sent sent;
            auto server = std::jthread([&](std::stop_token stop) {
                pollfd readable{own, POLLIN, 0};
                while (::poll(&readable, 1, 10) == 0)
                    if (stop.stop_requested()) return;
                const auto stream = ::accept(own, nullptr, nullptr);
                assert(stream >= 0);
                char block[4096];
                while (sent.bytes.size() < expected) {
                    readable = {stream, POLLIN, 0};
                    assert(::poll(&readable, 1, 2500) == 1);
                    const auto count = ::recv(stream, block, sizeof block, 0);
                    if (count <= 0) break;
                    sent.bytes.append(block, static_cast<std::size_t>(count));
                }
                (void)::send(stream, ok.data(), ok.size(), MSG_NOSIGNAL);
                // Anything after it.
                readable = {stream, POLLIN, 0};
                if (::poll(&readable, 1, 20) == 1) {
                    const auto count = ::recv(stream, block, sizeof block, MSG_DONTWAIT);
                    if (count > 0) sent.bytes.append(block, static_cast<std::size_t>(count));
                }
                ::close(stream);
            });
            sent.done = service.call(HostRequest{0, 0,
                                                 {bytes_value(method), bytes_value(url), std::move(headers),
                                                  bytes_value(body), int64_value(2000000000), scalar(0)}});
            server.request_stop();
            server.join();
            return sent;
        };
        for (const std::string host : {"127.0.0.1", "local.test"}) {
            const auto authority = host + at;
            const auto expected = "POST /a/b?c=d HTTP/1.1\r\nHost: " + authority +
                                  "\r\nConnection: close\r\nx-first: one two\r\naccept: text/plain\r\n"
                                  "x-first: \xe9\r\nx-empty: \r\nContent-Length: 4\r\n\r\nping";
            const auto [done, bytes] =
                send("post", "http://" + authority + "/a/b?c=d#part",
                     {{"X-First", "one two"}, {"Accept", "text/plain"}, {"x-first", "\xc3\xa9"}, {"X-Empty", ""}}, "ping",
                     expected.size());
            assert(done.success && done.value.elements[0].bits == 200 && bytes == expected);
            // The limit counts each byte of the values. What is around them:
            constexpr std::size_t limit = 16384;
            const auto head = [&](std::size_t values) {
                return "GET / HTTP/1.1\r\nHost: " + authority + "\r\nConnection: close\r\na: " +
                       std::string(8000, 'v') + "\r\nb: " + std::string(values - 8000, 'w') +
                       "\r\nContent-Length: 0\r\n\r\n";
            };
            const auto fits = limit - (head(8000).size() - 8000);
            for (const std::size_t values : {fits, fits + 1}) {
                const auto [answer, arrived] =
                    send("GET", "http://" + authority + "/",
                         {{"a", std::string(8000, 'v')}, {"b", std::string(values - 8000, 'w')}}, "",
                         values == fits ? limit : 1);
                if (values == fits) {
                    assert(answer.success && arrived.size() == limit && arrived == head(values));
                } else {
                    assert(!answer.success && answer.value.bits == 16 && arrived.empty());
                }
            }
            // Fields that are too large by themselves open no connection.
            for (const Fields& fields : {Fields{{"a", std::string(8000, 'v')}, {"b", std::string(limit - 8000, 'w')}},
                                         Fields{{std::string(8000, 'n'), "v"}, {std::string(limit - 8000, 'o'), "w"}}}) {
                const auto previous_connects = connects.load();
                const auto [answer, arrived] = send("GET", "http://" + authority + "/", fields, "", 1);
                assert(!answer.success && answer.value.bits == 16 && arrived.empty());
                assert(connects == previous_connects);
            }
        }
        ::close(own);
    }
    // Every field of a reply, in its order, also those outside ASCII, which
    // become UTF-8.
    {
        std::string fields;
        for (int i = 0; i < 20; ++i) fields += "X-Field-" + std::to_string(i) + ": value \xe9 " + std::to_string(i) + "\r\n";
        for (const unsigned version : {1U, 2U}) {
            const auto server = serve({"HTTP/1.1 201 Created\r\n" + fields + "Content-Length: 2\r\n\r\nok"});
            const auto done = fetch(origin("127.0.0.1"), std::nullopt, version);
            assert(done.success && done.value.elements.size() == (version == 1 ? 3 : 4));
            assert(done.value.elements[0].bits == 201 && done.value.elements[2].bytes == "ok");
            const auto& got = done.value.elements[1].elements;
            assert(got.size() == 42);
            for (int i = 0; i < 20; ++i) {
                assert(got[2 * i].bytes == "x-field-" + std::to_string(i));
                assert(got[2 * i + 1].bytes == "value \xc3\xa9 " + std::to_string(i));
            }
        }
    }
    // Chunked framing is bounded by the body it frames (docs/runtime/NVM.md,
    // "HTTP client services"): ordinary chunking of any count is accepted,
    // one-byte chunks with 16 KiB extensions are refused as too large.
    {
        const auto chunked = [&](const std::string& chunks) {
            const auto server = serve_partly("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n" +
                                             chunks + "0\r\n\r\n");
            return fetch(origin("127.0.0.1"), std::nullopt);
        };
        std::string chunks, expected;
        for (int chunk = 0; chunk < 3000; ++chunk) {
            chunks += "a\r\n0123456789\r\n";
            expected += "0123456789";
        }
        auto done = chunked(chunks);
        assert(done.success && done.value.elements[0].bits == 200 && done.value.elements[2].bytes == expected);
        // One-byte chunks: five framing bytes each, past the 64 KiB floor.
        chunks.clear();
        expected.clear();
        for (int chunk = 0; chunk < 20000; ++chunk) {
            chunks += "1\r\nb\r\n";
            expected += 'b';
        }
        done = chunked(chunks);
        assert(done.success && done.value.elements[0].bits == 200 && done.value.elements[2].bytes == expected);
        // One-byte chunks with maximal extensions.
        chunks.clear();
        for (int chunk = 0; chunk < 40; ++chunk) chunks += "1;x=" + std::string(16000, 'e') + "\r\nb\r\n";
        done = chunked(chunks);
        assert(!done.success && done.value.bits == 16);
    }
    // A list that does not parse allows nothing.
    {
        const auto previous_connects = connects.load();
        const auto done = fetch(origin("127.0.0.1"), std::vector<std::string>{"not an origin", origin("127.0.0.1")});
        assert(done.success && done.value.elements[0].bits == 0 && connects == previous_connects);
    }
    ::close(listener);
}
